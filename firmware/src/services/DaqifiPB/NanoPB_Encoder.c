#define LOG_LVL LOG_LEVEL_DEBUG
#define LOG_MODULE LOG_MODULE_ENCODER
/*! @file NanoPB_Encoder.c
 *
 * This file implements the functions to manage the NanoPB encoder
 */

#include "libraries/nanopb/pb_encode.h"

#include "state/data/BoardData.h"
#include "Util/Logger.h"

#include "DaqifiOutMessage.pb.h"
#include "encoder.h"
#include "NanoPB_Encoder.h"
#include "services/daqifi_settings.h"
#include "services/wifi_services/wifi_manager.h"
#include "HAL/TimerApi/TimerApi.h"
#include "state/board/BoardConfig.h"
#include "HAL/DIO.h"
#include "services/streaming.h"   /* #730: timebase helpers */
#include "FreeRTOS.h"
#include "task.h"                 /* #1054: taskENTER_CRITICAL for the CalM/CalB reads */
#ifndef min
#define min(x,y) ((x) <= (y) ? (x) : (y))
#endif // min

#ifndef max
#define max(x,y) ((x) >= (y) ? (x) : (y))
#endif // max
/* Worst-case encoded size for one streaming PB message (length-delimited).
 * Computed at compile time from proto constants. Used as a pre-check before
 * popping samples from the queue to avoid consuming data that can't encode.
 *
 * varint worst case: 5 bytes for uint32, 5 bytes for sint32 (zigzag)
 * tag sizes: field 1-15 = 1 byte, field 16-2047 = 2 bytes
 */
#define PB_VARINT32_MAX     5U  /* max bytes for a 32-bit varint */
#define PB_TAG1_SIZE        1U  /* tag byte for fields 1-15 */
#define PB_TAG2_SIZE        2U  /* tag bytes for fields 16-2047 */

/* Derive sizes from generated struct to stay in sync with .proto/.options */
#define PB_DIO_DATA_MAX  (sizeof(((DaqifiOutMessage*)0)->digital_data.bytes))
#define PB_DIO_DIR_MAX   (sizeof(((DaqifiOutMessage*)0)->digital_port_dir.bytes))
#define PB_AIN_MAX_COUNT (sizeof(((DaqifiOutMessage*)0)->analog_in_data) / \
                          sizeof(((DaqifiOutMessage*)0)->analog_in_data[0]))

#define STREAMING_MSG_MAX_SIZE (                                              \
    PB_VARINT32_MAX +                            /* length-delimited prefix */\
    PB_TAG1_SIZE + PB_VARINT32_MAX +             /* field 1: uint32 ts */     \
    PB_TAG1_SIZE + PB_VARINT32_MAX +             /* field 2: packed length */ \
    (PB_AIN_MAX_COUNT * PB_VARINT32_MAX) +       /* field 2: sint32 values */\
    PB_TAG1_SIZE + 1 + PB_DIO_DATA_MAX +         /* field 5: digital_data */ \
    PB_TAG2_SIZE + 1 + PB_DIO_DIR_MAX +          /* field 37: port_dir */    \
    PB_TAG2_SIZE + PB_VARINT32_MAX               /* field 76: ain mask (#62) */\
)

/**
 * @brief Estimate buffer size needed for encoding selected fields.
 *
 * Returns a conservative upper bound by summing the C struct sizes of
 * the selected fields. Used by Nanopb_Encode() (metadata path) to
 * pre-check buffer capacity before encoding. Overestimates are safe;
 * the actual encoded protobuf will always be smaller.
 */

static int Nanopb_EncodeLength(const NanopbFlagsArray* fields) {
    int i;
    int len = 0;
    DaqifiOutMessage* out = NULL;  // sizeof only — never dereferenced

    for (i = 0; i < fields->Size; i++) {
        switch (fields->Data[i]) {
            case DaqifiOutMessage_msg_time_stamp_tag:
                len += sizeof (out->msg_time_stamp);
                break;

            case DaqifiOutMessage_analog_in_data_tag:
                len += sizeof (out->analog_in_data_count);
                len += sizeof (out->analog_in_data);
                break;

            case DaqifiOutMessage_analog_in_data_float_tag:
                len += sizeof (out->analog_in_data_float_count);
                len += sizeof (out->analog_in_data_float);
                break;

            case DaqifiOutMessage_analog_in_data_ts_tag:
                len += sizeof (out->analog_in_data_ts_count);
                len += sizeof (out->analog_in_data_ts);
                break;

            case DaqifiOutMessage_digital_data_tag:
                len += sizeof (out->digital_data);
                break;

            case DaqifiOutMessage_digital_data_ts_tag:
                len += sizeof (out->digital_data_ts_count);
                len += sizeof (out->digital_data_ts);
                break;
            case DaqifiOutMessage_analog_out_data_tag:
                len += sizeof (out->analog_out_data_count);
                len += sizeof (out->analog_out_data);
                break;

            case DaqifiOutMessage_device_status_tag:
                len += sizeof (out->device_status);
                break;

            case DaqifiOutMessage_pwr_status_tag:
                len += sizeof (out->pwr_status);
                break;

            case DaqifiOutMessage_batt_status_tag:
                len += sizeof (out->batt_status);
                break;

            case DaqifiOutMessage_temp_status_tag:
                len += sizeof (out->temp_status);
                break;

            case DaqifiOutMessage_timestamp_freq_tag:
                len += sizeof (out->timestamp_freq);
                break;

            /* #730 streaming timebase */
            case DaqifiOutMessage_stream_timer_freq_tag:
                len += sizeof (out->stream_timer_freq);
                break;

            case DaqifiOutMessage_timestamp_ticks_per_sample_tag:
                len += sizeof (out->timestamp_ticks_per_sample);
                break;

            case DaqifiOutMessage_actual_rate_millihz_tag:
                len += sizeof (out->actual_rate_millihz);
                break;

            case DaqifiOutMessage_analog_in_port_num_tag:
                len += sizeof (out->analog_in_port_num);
                break;

            case DaqifiOutMessage_analog_in_port_num_priv_tag:
                len += sizeof (out->analog_in_port_num_priv);
                break;

            case DaqifiOutMessage_analog_in_port_type_tag:
                break;

            case DaqifiOutMessage_analog_in_port_av_rse_tag:
                len += sizeof (out->analog_in_port_av_rse);
                break;

            case DaqifiOutMessage_analog_in_port_rse_tag:
                len += sizeof (out->analog_in_port_rse);
                break;

            case DaqifiOutMessage_analog_in_port_enabled_tag:
                len += sizeof (out->analog_in_port_enabled);
                break;

            case DaqifiOutMessage_analog_in_port_av_range_tag:
                len += sizeof (out->analog_in_port_av_range);
                len += sizeof (out->analog_in_port_av_range_count);
                break;

            case DaqifiOutMessage_analog_in_port_av_range_priv_tag:
                len += sizeof (out->analog_in_port_av_range_priv_count);
                len += sizeof (out->analog_in_port_av_range_priv);
                break;

            case DaqifiOutMessage_analog_in_port_range_tag:
                len += sizeof (out->analog_in_port_range);
                len += sizeof (out->analog_in_port_range_count);
                break;

            case DaqifiOutMessage_analog_in_port_range_priv_tag:
                len += sizeof (out->analog_in_port_range_priv);
                len += sizeof (out->analog_in_port_range_priv_count);
                break;

            case DaqifiOutMessage_analog_in_res_tag:
                len += sizeof (out->analog_in_res);
                break;

            case DaqifiOutMessage_analog_in_res_priv_tag:
                len += sizeof (out->analog_in_res_priv);
                break;

            case DaqifiOutMessage_analog_in_int_scale_m_tag:
                len += sizeof (out->analog_in_int_scale_m);
                len += sizeof (out->analog_in_int_scale_m_count);
                break;

            case DaqifiOutMessage_analog_in_int_scale_m_priv_tag:
                len += sizeof (out->analog_in_int_scale_m_priv);
                len += sizeof (out->analog_in_int_scale_m_priv_count);
                break;

            case DaqifiOutMessage_analog_in_cal_m_tag:
                len += sizeof (out->analog_in_cal_m);
                len += sizeof (out->analog_in_cal_m_count);
                break;

            case DaqifiOutMessage_analog_in_cal_b_tag:
                len += sizeof (out->analog_in_cal_b);
                len += sizeof (out->analog_in_cal_b_count);
                break;

            case DaqifiOutMessage_analog_in_cal_m_priv_tag:
                len += sizeof (out->analog_in_cal_m_priv);
                len += sizeof (out->analog_in_cal_m_priv_count);
                break;

            case DaqifiOutMessage_analog_in_cal_b_priv_tag:
                len += sizeof (out->analog_in_cal_b_priv_count);
                len += sizeof (out->analog_in_cal_b_priv);
                break;

            case DaqifiOutMessage_digital_port_num_tag:
                len += sizeof (out->digital_port_num);
                break;

            case DaqifiOutMessage_digital_port_dir_tag:
                len += sizeof (out->digital_port_dir);
                break;

            case DaqifiOutMessage_analog_out_res_tag:
                len += sizeof (out->analog_out_res);
                break;

            case DaqifiOutMessage_ip_addr_tag:
                len += sizeof (out->ip_addr);
                break;

            case DaqifiOutMessage_net_mask_tag:
                len += sizeof (out->net_mask);
                break;

            case DaqifiOutMessage_gateway_tag:
                len += sizeof (out->gateway);
                break;

            case DaqifiOutMessage_primary_dns_tag:
                len += sizeof (out->primary_dns);
                break;

            case DaqifiOutMessage_secondary_dns_tag:
                len += sizeof (out->secondary_dns.bytes);
                break;

            case DaqifiOutMessage_mac_addr_tag:
                len += sizeof (out->mac_addr);
                break;

            case DaqifiOutMessage_ip_addr_v6_tag:
                len += sizeof (out->ip_addr_v6);
                break;

            case DaqifiOutMessage_sub_pre_length_v6_tag:
                len += sizeof (out->sub_pre_length_v6);
                break;

            case DaqifiOutMessage_gateway_v6_tag:
                len += sizeof (out->gateway_v6);
                break;

            case DaqifiOutMessage_primary_dns_v6_tag:
                len += sizeof (out->primary_dns_v6);
                break;

            case DaqifiOutMessage_secondary_dns_v6_tag:
                len += sizeof (out->secondary_dns_v6);
                break;

            case DaqifiOutMessage_eui_64_tag:
                len += sizeof (out->eui_64);
                break;

            case DaqifiOutMessage_host_name_tag:
                len += sizeof (out->host_name);
                break;

            case DaqifiOutMessage_device_port_tag:
                len += sizeof (out->device_port);
                break;

            case DaqifiOutMessage_friendly_device_name_tag:
                len += sizeof (out->friendly_device_name);
                break;

            case DaqifiOutMessage_ssid_tag:
                len += sizeof (out->ssid);
                break;

            case DaqifiOutMessage_wifi_security_mode_tag:
                len += sizeof (out->wifi_security_mode);
                break;

            case DaqifiOutMessage_wifi_inf_mode_tag:
                len += sizeof (out->wifi_inf_mode);
                break;

            case DaqifiOutMessage_av_ssid_tag:
                len += sizeof (out->av_ssid_count);
                len += sizeof (out->av_ssid);
                break;

            case DaqifiOutMessage_av_ssid_strength_tag:
                len += sizeof (out->av_ssid_strength_count);
                len += sizeof (out->av_ssid_strength);
                break;

            case DaqifiOutMessage_av_wifi_security_mode_tag:
                len += sizeof (out->av_wifi_security_mode_count);
                len += sizeof (out->av_wifi_security_mode);
                break;

            case DaqifiOutMessage_av_wifi_inf_mode_tag:
                len += sizeof (out->av_wifi_inf_mode_count);
                len += sizeof (out->av_wifi_inf_mode);
                break;

            case DaqifiOutMessage_device_pn_tag:
                len += sizeof (out->device_pn);
                break;

            case DaqifiOutMessage_device_hw_rev_tag:
                len += sizeof (out->device_hw_rev);
                break;

            case DaqifiOutMessage_device_fw_rev_tag:
                len += sizeof (out->device_fw_rev);
                break;

            case DaqifiOutMessage_device_sn_tag:
                len += sizeof (out->device_sn);
                break;

            case DaqifiOutMessage_digital_port_logged_tag:
                len += sizeof (out->has_digital_port_logged);
                len += sizeof (out->digital_port_logged);
                break;

            default:
                // Skip unknown fields
                break;
        }
    }

    return len;
}

/**
 * @brief Encodes a DaqifiOutMessage into the provided buffer.
 *
 * This helper function handles the encoding of the DaqifiOutMessage structure into
 * the provided buffer. It updates the buffer offset to track the position for
 * the next encoding operation.
 *
 * @param message        Pointer to the DaqifiOutMessage to encode.
 * @param pBuffer        Pointer to the output buffer.
 * @param buffSize       Total size of the output buffer.
 * @param pBuffOffset    Pointer to the current buffer offset (will be updated).
 * @return true          If encoding was successful.
 * @return false         If encoding failed due to insufficient buffer space or other errors.
 */
static bool encode_message_to_buffer(DaqifiOutMessage* message, uint8_t* pBuffer, size_t buffSize, uint32_t* pBuffOffset) {
    pb_ostream_t stream = pb_ostream_from_buffer(pBuffer + *pBuffOffset, buffSize - *pBuffOffset);
    if (!pb_encode_delimited(&stream, DaqifiOutMessage_fields, message)) {
        return false;
    }
    *pBuffOffset += stream.bytes_written;
    return true;
}

static size_t Nanopb_EncodeImpl(tBoardData* state,
        const NanopbFlagsArray* fields,
        const NanopbSdSession* pSession,
        uint8_t* pBuffer, size_t buffSize);

size_t Nanopb_Encode(tBoardData* state,
        const NanopbFlagsArray* fields,
        uint8_t* pBuffer, size_t buffSize) {
    return Nanopb_EncodeImpl(state, fields, NULL, pBuffer, buffSize);
}

size_t Nanopb_EncodeSdHeader(tBoardData* state,
        const NanopbFlagsArray* fields,
        const NanopbSdSession* session,
        uint8_t* pBuffer, size_t buffSize) {
    return Nanopb_EncodeImpl(state, fields, session, pBuffer, buffSize);
}

/* #1377: digital_port_logged is a property of a SESSION, so only the SD header
 * (the one encode that has one) carries it; any other field list leaves it
 * absent. has_ is set so that false is encoded too -- absent means firmware
 * older than #1377, which a reader must be able to tell from "no DIO". */
static void encode_digital_port_logged(DaqifiOutMessage* message,
        const NanopbSdSession* pSession) {
    if (pSession != NULL) {
        message->has_digital_port_logged = true;
        message->digital_port_logged = pSession->digitalPortLogged;
    }
}

/* pSession: NULL encodes analog_in_port_enabled from the runtime config
 * (SYSInfo) and leaves digital_port_logged absent; non-NULL encodes both from
 * the session instead (#1377: the SD header describes the session that was
 * started, not the live config). */
static size_t Nanopb_EncodeImpl(tBoardData* state,
        const NanopbFlagsArray* fields,
        const NanopbSdSession* pSession,
        uint8_t* pBuffer, size_t buffSize) {

    if (pBuffer == NULL || buffSize == 0) {
        LOG_E("NanoPB: NULL buffer or zero size");
        return 0;
    }

    const tBoardConfig* pBoardConfig = BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    AInRuntimeArray* pRuntimeAInChannels = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);
    AInModRuntimeArray *pRuntimeAInModules = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_MODULES);
    DIORuntimeArray* pRuntimeDIOChannels = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_CHANNELS);

    DaqifiOutMessage message = DaqifiOutMessage_init_default;
    uint32_t bufferOffset = 0;
    size_t i = 0;
    if (buffSize < Nanopb_EncodeLength(fields)) {
        LOG_D("NanoPB: buffer too small (%u < needed)", (unsigned)buffSize);
        return 0;
    }
    if (pBuffer == NULL) {
        LOG_E("NanoPB: NULL buffer");
        return 0;
    }

    for (i = 0; i < fields->Size; i++) {
        switch (fields->Data[i]) {
            case DaqifiOutMessage_msg_time_stamp_tag:
                message.msg_time_stamp = state->StreamTrigStamp;
                break;
            case DaqifiOutMessage_analog_in_data_tag:
            {
                // Initialize the analog input data processing

                uint32_t queueSize = AInSampleList_Size(); //takes approx 3us
                size_t maxDataIndex = (sizeof (message.analog_in_data) / sizeof (message.analog_in_data[0])) - 1;
                AInPublicSampleList_t *pPublicSampleList;
                while (queueSize > 0) {
                    // Retrieve the next sample from the queue

                    if (!AInSampleList_PopFront(&pPublicSampleList)) { //takes approx 4.2us
                        break;
                    }

                    if (pPublicSampleList == NULL)
                        break;

                    queueSize--;

                    // Compact sample: iterate packed values via channelCount.
                    // Clamp to MAX_AIN_PUBLIC_CHANNELS as a defensive bound
                    // against memory-corruption / desync edge cases.
                    uint32_t sampleTimestamp = pPublicSampleList->Timestamp;
                    uint16_t n = pPublicSampleList->channelCount;
                    if (n > MAX_AIN_PUBLIC_CHANNELS) {
                        n = MAX_AIN_PUBLIC_CHANNELS;
                    }
                    for (uint16_t j = 0; j < n; j++) {
                        if (!(pPublicSampleList->validMask & (1U << j)))
                            continue;
                        if (message.analog_in_data_count > maxDataIndex)
                            break;  // Array full
                        // Use sequential packing
                        message.analog_in_data[message.analog_in_data_count] = pPublicSampleList->Values[j];
                        // #368 diag: log first encoded sample value once per
                        // session.  If WriteValues was 0xFFF (4095) but here
                        // we see something else, memory corruption between
                        // sample-pool slots and encoder read.
                        LOG_E_SESSION(LOG_SESSION_VALUES_AT_ENCODE,
                            "diag368-slow: analog_in_data[%d]=0x%08x j=%d listVal=0x%08x",
                            (int)message.analog_in_data_count,
                            (unsigned)message.analog_in_data[message.analog_in_data_count],
                            (int)j,
                            (unsigned)pPublicSampleList->Values[j]);
                        message.analog_in_data_count++;
                    }

                     AInSampleList_FreeToPool(pPublicSampleList);

                    if (message.analog_in_data_count > 0) {
                        message.msg_time_stamp = sampleTimestamp;
                        if (!encode_message_to_buffer(&message, pBuffer, buffSize, &bufferOffset)) { //takes 248 us
                            LOG_E("NanoPB: encode_message_to_buffer failed");
                            return 0; // Return 0 if encoding fails
                        }

                        // Check if buffer has enough space for another message
                        if (bufferOffset + Nanopb_EncodeLength(fields) > buffSize) {
                            return bufferOffset; // Stop if the buffer is full
                        }

                    }
                    message.analog_in_data_count = 0;
                }

                break;
            }

            case DaqifiOutMessage_analog_in_data_float_tag:
                message.analog_in_data_float_count = 0;
                break;
            case DaqifiOutMessage_analog_in_data_ts_tag:
                message.analog_in_data_ts_count = 0;
                break;
            case DaqifiOutMessage_digital_data_tag:
            {
                DIOSample DIOdata;

                if (DIOSampleList_PopFront(&state->DIOSamples, &DIOdata)) {
                    memcpy(
                            message.digital_data.bytes,
                            &DIOdata.Values,
                            sizeof (message.digital_data.bytes));
                    message.digital_data.size =
                            sizeof (message.digital_data.bytes);
                }
                break;
            }
            case DaqifiOutMessage_digital_data_ts_tag:
                message.digital_data_ts_count = 0;
                break;
            case DaqifiOutMessage_analog_out_data_tag:
                message.analog_out_data_count = 0;
                break;
            case DaqifiOutMessage_device_status_tag:
            {
                //01 : USB connected
                //02 : wifi connected
                //04 : TCP Client Connected
                volatile uint32_t flag = 0;
                if (UsbCdc_GetSettings()->isCdcHostConnected == 0) {//usb com not connected
                    flag &= ~0x00000001;
                } else { //usb com connected
                    flag |= 0x00000001;
                }
                wifi_tcp_server_context_t *wifiTcpCntxt = wifi_manager_GetTcpServerContext();
                if (wifiTcpCntxt != NULL) {
                    if (wifiTcpCntxt->serverSocket == -1) {//server socket is -1 WiFi is not connected
                        flag &= ~0x00000002;
                    } else {//server socket is non negative if WiFi is not connected
                        flag |= 0x00000002;
                    }
                    if (wifiTcpCntxt->client.clientSocket == -1) { //no tcp client is connected
                        flag &= ~0x00000004;
                    } else { //tcp client connected
                        flag |= 0x00000004;
                    }
                }
                /* #814: 0x100 -- one or more channels are AT A RAIL right
                 * now. Live per-frame state, not a sticky latch, and
                 * deliberately bit 8 rather than 3 so 0x08-0x80 stay free for
                 * connection-state growth. A consumer that does not know the
                 * bit ignores it, so this is backward compatible.
                 *
                 * It exists because a railed sample is indistinguishable from
                 * a real reading once it leaves the device: a genuine
                 * full-scale value and a clamped one are the same number on
                 * the wire. Riding the status word means a plot can mark the
                 * affected span as it happens, which an on-device counter
                 * alone can never do. Shares its meaning with the Gloor IAQ
                 * board so the apps parse one convention (#814).
                 *
                 * The cumulative view is SYST:STR:STATS? ClippedSamples /
                 * ClippedChannelMask -- deliberately folded into the existing
                 * stats reply rather than given new SCPI commands. */
                if (Streaming_IsClipping()) {
                    flag |= 0x00000100;
                }
                message.device_status = flag;
            }
                break;
            case DaqifiOutMessage_pwr_status_tag:
                message.pwr_status = state->PowerData.powerState;
                break;
            case DaqifiOutMessage_batt_status_tag:
                /* #564: chargePct is now tri-state (-1 = UNKNOWN until the VBATT
                 * ADC validates). Clamp the sentinel to 0 so it never encodes as
                 * a bogus large value (streaming implies POWERED_UP, where it's
                 * known, so this is defensive). */
                message.batt_status = (state->PowerData.chargePct < 0)
                                        ? 0 : (uint32_t)state->PowerData.chargePct;
                break;
            case DaqifiOutMessage_temp_status_tag:
                break;
            case DaqifiOutMessage_timestamp_freq_tag:
                // timestamp timer running frequency
                message.timestamp_freq = TimerApi_FrequencyGet(
                        pBoardConfig->StreamingConfig.TSTimerIndex);
                break;

            /* #730 streaming timebase (with timestamp_freq, field 16). That field
             * alone is not enough to
             * predict the stamps: the trigger and the timestamp counter run
             * different prescales, and the requested rate is quantized into an
             * integer period register. These three close that gap so a client
             * never assumes a clock or a ratio. */
            case DaqifiOutMessage_stream_timer_freq_tag:
                message.stream_timer_freq = TimerApi_FrequencyGet(
                        pBoardConfig->StreamingConfig.TimerIndex);
                break;

            case DaqifiOutMessage_timestamp_ticks_per_sample_tag:
            case DaqifiOutMessage_actual_rate_millihz_tag:
            {
                /* Both derive from the configured trigger period. Reported as
                 * 0 when no rate has been configured yet, so a client can tell
                 * "unconfigured" from a real value. Computed by the streaming
                 * module so these can never disagree with the stamps the
                 * deferred task actually emits (#717 gStreamPeriodTicks). */
                const StreamingRuntimeConfig* cfg = BoardRunTimeConfig_Get(
                        BOARDRUNTIME_STREAMING_CONFIGURATION);
                uint32_t clockPeriod = (cfg != NULL) ? cfg->ClockPeriod : 0u;
                bool configured = Streaming_IsRateConfigured();
                if (fields->Data[i] ==
                        DaqifiOutMessage_timestamp_ticks_per_sample_tag) {
                    message.timestamp_ticks_per_sample = configured
                            ? Streaming_TimestampTicksPerSample(clockPeriod) : 0u;
                } else {
                    message.actual_rate_millihz = configured
                            ? Streaming_ActualRateMilliHz(clockPeriod) : 0u;
                }
                break;
            }
            case DaqifiOutMessage_analog_in_port_num_tag:
            {
                /**
                 * @brief Counts public analog input channels for the MC12bADC module.
                 *
                 * This tag counts the number of public analog input channels and stores
                 * the result in `analog_in_port_num`. All channels from other module types
                 * are counted as public.
                 */
                message.analog_in_port_num = 0;

                if (pBoardConfig == NULL || pBoardConfig->AInChannels.Size == 0 || pBoardConfig->AInModules.Size == 0) {
                    break;
                }

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    if (AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x])) {
                        message.analog_in_port_num++;
                    }
                }

                break;
            }

            case DaqifiOutMessage_analog_in_port_num_priv_tag:
            {
                /**
                 * @brief Counts private analog input channels for the MC12bADC module.
                 *
                 * This tag counts the number of private (non-public) analog input channels
                 * in the `MC12bADC` module and stores the result in `analog_in_port_num_priv`.
                 * Only channels marked as private (`IsPublic == false`) are counted. Channels
                 * from other module types are ignored.
                 */
                message.analog_in_port_num_priv = 0;

                if (pBoardConfig == NULL || pBoardConfig->AInChannels.Size == 0 || pBoardConfig->AInModules.Size == 0) {
                    break;
                }

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    if (!AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x])) {
                        message.analog_in_port_num_priv++;
                    }
                }

                break;
            }
            case DaqifiOutMessage_analog_in_port_type_tag:
                break;
            case DaqifiOutMessage_analog_in_port_av_rse_tag:
                break;
            case DaqifiOutMessage_analog_in_port_rse_tag:
            {
                /**
                 * @brief Encodes the analog input channels as single-ended (RSE) or differential.
                 *
                 * Each bit in `analog_in_port_rse` represents whether the corresponding analog input
                 * channel is configured as differential or single-ended:
                 * - Bit 1 (set) = Differential
                 * - Bit 0 (clear) = Single-ended (RSE)
                 */
                uint32_t x = 0;
                uint32_t data = 0;
                for (x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    data |=
                            (pRuntimeAInChannels->Data[x].IsDifferential << x);
                }
                int2PBByteArray(
                        data,
                        (pb_bytes_array_t*) & message.analog_in_port_rse,
                        sizeof (message.analog_in_port_rse.bytes));
                break;
            }
            case DaqifiOutMessage_analog_in_port_enabled_tag:
            {
                /**
                 * @brief Encodes the enabled state of analog input channels.
                 *
                 * This tag sets a bit for each channel in `analog_in_port_enabled`, where
                 * each bit indicates whether the corresponding channel is enabled (1) or
                 * disabled (0).
                 */
                uint32_t data = 0;
                if (pSession != NULL) {
                    data = pSession->ainEnabledMask;
                } else {
                    for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                        data |=
                                (pRuntimeAInChannels->Data[x].IsEnabled << x);
                    }
                }
                int2PBByteArray(
                        data,
                        (pb_bytes_array_t*) & message.analog_in_port_enabled,
                        sizeof (message.analog_in_port_enabled.bytes));
                break;
            }
            /* #1086 (the Range half of #904/#1054): the three range cases
             * below each read a module's Range, a 64-bit double -- two 32-bit
             * loads on PIC32MZ (CLAUDE.md atomicity rules) -- and the
             * CONF:ADC:RANGe setter on the other SCPI transport can land
             * between them. That setter's store is atomic (#1086), which does
             * not stop a reader straddling a completed store, so each read
             * takes its own minimal critical section. Only the AD7609 slot
             * has a runtime writer; the MC12b reads take the section anyway,
             * so the rule holds per field rather than per today's writers.
             *
             * Unlike the calibration cases below (#1054), the CONVERSION into
             * the message stays INSIDE the section rather than being done on
             * a snapshot afterwards. The reason is the FPU, not atomicity:
             * this function is reached on the UDP discovery path from
             * lWDRV_WINC_Tasks (tasks.c:169 -> WDRV_WINC_Tasks ->
             * m2m_wifi_handle_events -> hif_isr -> m2m_ip_cb ->
             * SocketEventCallback's SOCKET_MSG_RECVFROM, wifi_manager.c:778
             * -> wifi_manager_FormUdpAnnouncePacketCB, app_freertos.c:172),
             * and that task never calls portTASK_USES_FLOATING_POINT(), so
             * the port does not save/restore its FPU registers across a
             * context switch (ISR_Support.h:138-152). These message fields
             * are float, so the assignment is an ldc1 + cvt.s.d + swc1
             * sequence; holding the value in an FP register (XC32 v4.60 -O2
             * picks callee-saved $f20) while interrupts are on lets a
             * preempting FPU task leave garbage behind it -- the PR #369
             * failure mode. Keeping the store inside the section retires all
             * three instructions with interrupts masked; because
             * taskEXIT_CRITICAL() is an opaque call and `message` escapes to
             * pb_encode(), the store is ordered before it by the language,
             * not by instruction scheduling. Cost checked in the generated
             * asm (XC32 v4.60 -O2): the section is 4 instructions for the
             * av_range case and 8 for a loop iteration (the extra ones are
             * the element-address arithmetic) -- straight-line, no loop, no
             * I/O, so still O(1) per mcu-hygiene section 7.
             *
             * That makes every range ENTRY untorn. It does not make one
             * message's entries a coherent SET: each channel re-reads its
             * module's Range, so a store landing mid-loop can leave two
             * AD7609 channels advertising different ranges in one message.
             * That was already true before this change and is not introduced
             * here; closing it would mean holding one section across the
             * whole channel loop. */
            case DaqifiOutMessage_analog_in_port_av_range_tag:
            {
                /**
                 * @brief Encodes the available range settings for analog input modules.
                 *
                 * This tag stores the supported voltage ranges for each analog input module,
                 * indicating the possible ranges a module can operate within (e.g., 0-5V, +/-10V).
                 */
                // #1086: untorn 64-bit read, and no FP value live outside the
                // section -- see the note above this case.
                taskENTER_CRITICAL();
                message.analog_in_port_av_range[0] =
                        (float) pRuntimeAInModules->Data[AIn_MC12bADC].Range;
                taskEXIT_CRITICAL();
                message.analog_in_port_av_range_count = 1;
                message.analog_in_port_range_count = 0;
                break;
            }

            case DaqifiOutMessage_analog_in_port_av_range_priv_tag:
                message.analog_in_port_av_range_priv_count = 0;
                break;
            case DaqifiOutMessage_analog_in_port_range_tag:
            {
                /**
                 * @brief Encodes the range values for public analog input channels.
                 *
                 * This tag stores the input voltage ranges for each public analog input channel in
                 * `analog_in_port_range`. Channels from the `AIn_MC12bADC` module are checked for
                 * public status, while channels from other module types are automatically considered public.
                 */
                uint32_t chan = 0;
                const uint32_t max_range_count = sizeof (message.analog_in_port_range) / sizeof (message.analog_in_port_range[0]);

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    if (AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x]) && chan < max_range_count) {
                        // Get range from appropriate module
                        // #1086: each branch's read is untorn -- see the note above analog_in_port_av_range_tag.
                        if (pBoardConfig->AInChannels.Data[x].Type == AIn_MC12bADC) {
                            taskENTER_CRITICAL();
                            message.analog_in_port_range[chan++] =
                                    (float) pRuntimeAInModules->Data[AIn_MC12bADC].Range;
                            taskEXIT_CRITICAL();
                        } else if (pBoardConfig->AInChannels.Data[x].Type == AIn_AD7609) {
                            taskENTER_CRITICAL();
                            message.analog_in_port_range[chan++] =
                                    (float) pRuntimeAInModules->Data[AIn_AD7609].Range;
                            taskEXIT_CRITICAL();
                        }
                    }
                }

                message.analog_in_port_range_count = chan;
                break;

            }
            case DaqifiOutMessage_analog_in_port_range_priv_tag:
            {
                /**
                 * @brief Encodes the current range settings for private analog input channels.
                 *
                 * This tag stores the actual, active range configuration for each private analog input channel,
                 * indicating the voltage range currently being used by private channels.
                 */
                uint32_t chan = 0;
                const uint32_t max_range_count = sizeof (message.analog_in_port_range_priv) / sizeof (message.analog_in_port_range_priv[0]);

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    if (!AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x]) && chan < max_range_count) {
                        // Get range from appropriate module
                        // #1086: each branch's read is untorn -- see the note above analog_in_port_av_range_tag.
                        if (pBoardConfig->AInChannels.Data[x].Type == AIn_MC12bADC) {
                            taskENTER_CRITICAL();
                            message.analog_in_port_range_priv[chan++] =
                                    (float) pRuntimeAInModules->Data[AIn_MC12bADC].Range;
                            taskEXIT_CRITICAL();
                        } else if (pBoardConfig->AInChannels.Data[x].Type == AIn_AD7609) {
                            taskENTER_CRITICAL();
                            message.analog_in_port_range_priv[chan++] =
                                    (float) pRuntimeAInModules->Data[AIn_AD7609].Range;
                            taskEXIT_CRITICAL();
                        }
                    }
                }

                message.analog_in_port_range_priv_count = chan;
                break;
            }
            case DaqifiOutMessage_analog_in_res_tag:
            {
                /**
                 * @brief Encodes the resolution of the analog input channels.
                 *
                 * Not "in bits" despite the older wording here: this is the raw
                 * code COUNT (4096 for NQ1's 12-bit MC12b, 262144 for NQ3's
                 * 18-bit AD7609). Consumers scale as
                 * raw / resolution * portRange * calM + calB, so the units
                 * matter — daqifi-core's DaqifiDevice.PopulateAnalogChannels
                 * treats a 0 as "assume 65535".
                 *
                 * NQ3 (#697): this was commented out, so the field stayed 0 —
                 * nanopb STATIC SINGULAR UINT32 has no presence bit — and every
                 * AD7609 sample came out ~4x low on the host with no error
                 * surfaced. The value was correct in board config all along
                 * (NQ3BoardConfig.c .Resolution = 262144); it simply never
                 * reached the wire.
                 */

                switch (pBoardConfig->BoardVariant) {
                    case 1:
                        message.analog_in_res = pBoardConfig->AInModules.Data[AIn_MC12bADC].Config.MC12b.Resolution;
                        break;
                    case 2:
                        /* NQ2 / AD7173 stays unencoded. The board config DOES
                         * exist — NQ2BoardConfig.c carries .Type = AIn_AD7173
                         * with .Resolution = 16777216 (24-bit) — but it is
                         * ex="true" (excluded) in every configuration, and
                         * AIn_AD7173 is commented out of AInType (AInConfig.h),
                         * which is why that file compiles nowhere today.
                         * Restoring NQ2 means restoring the enum entry AND the
                         * build inclusion together; note the enum entry would
                         * shift AIn_AD7609, so the case 3 line below must be
                         * re-checked at the same time. */
                        break;
                    case 3:
                        message.analog_in_res = pBoardConfig->AInModules.Data[AIn_AD7609].Config.AD7609.Resolution;
                        break;
                    default:
                        break;
                }

                break;
            }
            case DaqifiOutMessage_analog_in_res_priv_tag:
            {
                /**
                 * @brief Encodes the resolution of private analog input channels.
                 *
                 * This tag stores the resolution as a CODE COUNT, not a bit width (the MC12b
                 * emits 4096 for its 12-bit converter), for private analog input channels,
                 * based on the ADC configuration for the MC12b module.
                 */

                message.analog_in_res_priv = pBoardConfig->AInModules.Data[AIn_MC12bADC].Config.MC12b.Resolution;

                break;
            }
            case DaqifiOutMessage_analog_in_int_scale_m_tag:
            {
                /**
                 * @brief Encodes the internal scale factor (m) for public analog input channels.
                 *
                 * This tag stores the internal scaling factor (m) for each public analog input channel
                 * in the MC12b module.
                 */
                message.analog_in_int_scale_m_count = 0;

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    // InternalScale is MC12b-specific, only encode for public MC12b channels
                    if (pBoardConfig->AInChannels.Data[x].Type == AIn_MC12bADC &&
                            AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x])) {

                        if (message.analog_in_int_scale_m_count < sizeof (message.analog_in_int_scale_m) / sizeof (message.analog_in_int_scale_m[0])) {
                            message.analog_in_int_scale_m[message.analog_in_int_scale_m_count++] = pBoardConfig->AInChannels.Data[x].Config.MC12b.InternalScale;
                        }
                    }
                }

                break;
            }
            case DaqifiOutMessage_analog_in_int_scale_m_priv_tag:

            {
                /**
                 * @brief Encodes the internal scale factor (m) for private analog input channels.
                 *
                 * This tag stores the internal scaling factor (m) for each private analog input channel
                 * in the MC12b module.
                 */
                message.analog_in_int_scale_m_priv_count = 0;

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    // InternalScale is MC12b-specific, only encode for private MC12b channels
                    if (pBoardConfig->AInChannels.Data[x].Type == AIn_MC12bADC &&
                            !AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x])) {

                        if (message.analog_in_int_scale_m_priv_count < sizeof (message.analog_in_int_scale_m_priv) / sizeof (message.analog_in_int_scale_m_priv[0])) {
                            message.analog_in_int_scale_m_priv[message.analog_in_int_scale_m_priv_count++] = pBoardConfig->AInChannels.Data[x].Config.MC12b.InternalScale;
                        }
                    }
                }

                break;
            }
            /* #1054 (the read half of #904): the four calibration cases below
             * each read one 64-bit double per channel -- two 32-bit loads on
             * PIC32MZ (CLAUDE.md atomicity rules) -- and a calibration writer
             * on another task (CONF:ADC:chanCALM/chanCALB, LOADcal/USECal) can
             * land between them. #1048 makes the writes atomic, which does not
             * stop a reader straddling a completed write, so each read copies
             * its value under its own minimal critical section and the store
             * into the message happens outside it.
             *
             * That makes every cal_m[] and cal_b[] ENTRY untorn. It does not
             * make cal_m[i] and cal_b[i] a coherent PAIR: they are separate
             * tags filled by separate loops, so a writer can still land
             * between the two. That was already true before this change and
             * follows from the wire reporting slope and offset as independent
             * fields; it is not introduced here, and closing it would mean
             * holding the whole channel array across both loops. */
            case DaqifiOutMessage_analog_in_cal_m_tag:

            {
                /**
                 * @brief Encodes the calibration factor (m) for public analog input channels.
                 *
                 * This tag stores the calibration factor (m) for each public analog input channel
                 * across all modules.
                 */
                message.analog_in_cal_m_count = 0;

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    // CalM applies to all public channels regardless of type
                    if (AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x])) {
                        if (message.analog_in_cal_m_count < sizeof (message.analog_in_cal_m) / sizeof (message.analog_in_cal_m[0])) {
                            // #1054: untorn 64-bit read -- see the note above analog_in_cal_m_tag.
                            taskENTER_CRITICAL();
                            double calM = pRuntimeAInChannels->Data[x].CalM;
                            taskEXIT_CRITICAL();
                            message.analog_in_cal_m[message.analog_in_cal_m_count++] = calM;
                        }
                    }
                }

                break;
            }
            case DaqifiOutMessage_analog_in_cal_b_tag:
            {
                /**
                 * @brief Encodes the calibration factor (b) for public analog input channels.
                 *
                 * This tag stores the calibration factor (b) for each public analog input channel
                 * across all modules.
                 */
                message.analog_in_cal_b_count = 0;

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    // CalB applies to all public channels regardless of type
                    if (AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x])) {
                        if (message.analog_in_cal_b_count < sizeof (message.analog_in_cal_b) / sizeof (message.analog_in_cal_b[0])) {
                            // #1054: untorn 64-bit read -- see the note above analog_in_cal_m_tag.
                            taskENTER_CRITICAL();
                            double calB = pRuntimeAInChannels->Data[x].CalB;
                            taskEXIT_CRITICAL();
                            message.analog_in_cal_b[message.analog_in_cal_b_count++] = calB;
                        }
                    }
                }

                break;
            }
            case DaqifiOutMessage_analog_in_cal_m_priv_tag:
            {
                /**
                 * @brief Encodes the calibration factor (m) for private analog input channels.
                 *
                 * This tag stores the calibration factor (m) for each private analog input channel
                 * in the MC12b module.
                 */
                message.analog_in_cal_m_priv_count = 0;

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    // CalM applies to all private channels regardless of type
                    if (!AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x])) {
                        if (message.analog_in_cal_m_priv_count < sizeof (message.analog_in_cal_m_priv) / sizeof (message.analog_in_cal_m_priv[0])) {
                            // #1054: untorn 64-bit read -- see the note above analog_in_cal_m_tag.
                            taskENTER_CRITICAL();
                            double calM = pRuntimeAInChannels->Data[x].CalM;
                            taskEXIT_CRITICAL();
                            message.analog_in_cal_m_priv[message.analog_in_cal_m_priv_count++] = calM;
                        }
                    }
                }

                break;
            }
            case DaqifiOutMessage_analog_in_cal_b_priv_tag:
            {
                /**
                 * @brief Encodes the calibration factor (b) for private analog input channels.
                 *
                 * This tag stores the calibration factor (b) for each private analog input channel
                 * in the MC12b module.
                 */
                message.analog_in_cal_b_priv_count = 0;

                for (uint32_t x = 0; x < pBoardConfig->AInChannels.Size; x++) {
                    // CalB applies to all private channels regardless of type
                    if (!AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[x])) {
                        if (message.analog_in_cal_b_priv_count < sizeof (message.analog_in_cal_b_priv) / sizeof (message.analog_in_cal_b_priv[0])) {
                            // #1054: untorn 64-bit read -- see the note above analog_in_cal_m_tag.
                            taskENTER_CRITICAL();
                            double calB = pRuntimeAInChannels->Data[x].CalB;
                            taskEXIT_CRITICAL();
                            message.analog_in_cal_b_priv[message.analog_in_cal_b_priv_count++] = calB;
                        }
                    }
                }

                break;
            }
            case DaqifiOutMessage_digital_port_num_tag:
            {
                /**
                 * @brief Encodes the number of digital ports.
                 *
                 * This tag stores the total number of digital input/output ports available on the device.
                 */
                message.digital_port_num = pBoardConfig->DIOChannels.Size;

                break;
            }
            case DaqifiOutMessage_digital_port_dir_tag:
            {
                /**
                 * @brief Encodes the direction of digital ports.
                 *
                 * This tag stores the direction (input or output) for each digital port, where each bit
                 * represents the direction of a specific digital port.
                 */
                uint32_t data = 0;

                for (uint32_t x = 0; x < pBoardConfig->DIOChannels.Size; x++) {
                    data |= (pRuntimeDIOChannels->Data[x].IsInput << x);
                }

                int2PBByteArray(data, (pb_bytes_array_t*) & message.digital_port_dir, sizeof (message.digital_port_dir.bytes));

                break;
            }
            case DaqifiOutMessage_analog_out_res_tag:
            {
                /**
                 * @brief Encodes the resolution of analog output channels.
                 *
                 * This tag stores the resolution (in bits) for the analog output channels based
                 * on the DAC configuration for the active board variant.
                 */

                switch (pBoardConfig->BoardVariant) {
                    case 1:
                        // No analog output on board variant 1
                        break;
                    case 2:
                        //message.analog_out_res = pBoardConfig->AInModules.Data[1].Config.AD7173.Resolution;
                        break;
                    case 3:
                        //message.analog_out_res = pBoardConfig->AInModules.Data[1].Config.AD7609.Resolution;
                        break;
                    default:
                        break;
                }

                break;
            }

            case DaqifiOutMessage_ip_addr_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                memcpy(message.ip_addr.bytes, wifiSettings->ipAddr.v, 4);
                message.ip_addr.size = 4;
                break;
            }
            case DaqifiOutMessage_net_mask_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                memcpy(message.net_mask.bytes, wifiSettings->ipMask.v, 4);
                message.net_mask.size = 4;
                break;
            }
            case DaqifiOutMessage_gateway_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                memcpy(message.gateway.bytes, wifiSettings->gateway.v, 4);
                message.gateway.size = 4;
                break;
            }
            case DaqifiOutMessage_primary_dns_tag:
            {
                break;
            }
            case DaqifiOutMessage_secondary_dns_tag:
            {
                break;
            }
            case DaqifiOutMessage_mac_addr_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                memcpy(message.mac_addr.bytes, wifiSettings->macAddr.addr, 6);
                message.mac_addr.size = 6;

                break;
            }
            case DaqifiOutMessage_ip_addr_v6_tag:
            {
                break;
            }
            case DaqifiOutMessage_sub_pre_length_v6_tag:
                break;
            case DaqifiOutMessage_gateway_v6_tag:
                break;
            case DaqifiOutMessage_primary_dns_v6_tag:
                break;
            case DaqifiOutMessage_secondary_dns_v6_tag:
                break;
            case DaqifiOutMessage_eui_64_tag:
                break;

            case DaqifiOutMessage_host_name_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                // #1351: the bare default host name, as the WINC will suffix
                // it, written straight into the field (no stack buffer).
                const char *host = wifi_manager_ReportedName(wifiSettings->hostName,
                        message.host_name, sizeof(message.host_name));
                if (host != message.host_name) {
                    size_t len = min(strlen(host), WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN);
                    memcpy(message.host_name, host, len);
                    message.host_name[len] = '\0';
                }
                break;
            }
            case DaqifiOutMessage_device_port_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                message.device_port = wifiSettings->tcpPort;

                break;
            }
            case DaqifiOutMessage_friendly_device_name_tag:
            {
                // #14: emit the user-defined friendly name (empty when unset).
                const char* friendlyName = daqifi_settings_GetFriendlyName();
                size_t len = min(strlen(friendlyName),
                        sizeof (message.friendly_device_name) - 1);
                memcpy(message.friendly_device_name, friendlyName, len);
                message.friendly_device_name[len] = '\0';
                break;
            }
            case DaqifiOutMessage_ssid_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                // #1266/#1351: report the name the WINC will use (see
                // wifi_manager_ReportedName), empty before the MAC is known.
                // The suffixed form is written straight into the field: no
                // stack buffer, since streaming_Task runs this encoder too.
                const char *ssid = wifi_manager_ReportedName(wifiSettings->ssid,
                        message.ssid, sizeof(message.ssid));
                if (ssid != message.ssid) {
                    size_t len = min(strlen(ssid), WDRV_WINC_MAX_SSID_LEN);
                    memcpy(message.ssid, ssid, len);
                    message.ssid[len] = '\0';
                }

                break;
            }
            case DaqifiOutMessage_wifi_security_mode_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                message.wifi_security_mode = wifiSettings->securityMode;

                break;
            }
            case DaqifiOutMessage_wifi_inf_mode_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                message.wifi_inf_mode = wifiSettings->networkMode;
                break;
            }
            case DaqifiOutMessage_av_ssid_tag:
            {
                //                uint8_t index;
                //                WifiSettings* wifiSettings = &state->wifiSettings;
                message.av_ssid_count = 0;
                //                for(index=0;index<wifiSettings->av_num;index++)
                //                {
                //                    size_t len = min(strlen(wifiSettings->av_ssid[index]), WDRV_WINC_MAX_SSID_LEN);
                //                    memcpy(message.av_ssid[index], wifiSettings->av_ssid[index], len);
                //                    message.av_ssid[index][len] = '\0';
                //                    message.av_ssid_count++;
                //                }
                break;
            }
            case DaqifiOutMessage_av_ssid_strength_tag:
            {
                //                uint8_t index;
                //                WifiSettings* wifiSettings = &state->wifiSettings;
                message.av_ssid_strength_count = 0;
                //                for(index=0;index<wifiSettings->av_num;index++)
                //                {
                //                    message.av_ssid_strength[index] = wifiSettings->av_ssid_str[index];
                //                    message.av_ssid_strength_count++;
                //                }
                break;
            }
            case DaqifiOutMessage_av_wifi_security_mode_tag:
            {
                //                uint8_t index;
                //                WifiSettings* wifiSettings = &state->wifiSettings;
                message.av_wifi_security_mode_count = 0;
                //                for(index=0;index<wifiSettings->av_num;index++)
                //                {
                //                    message.av_wifi_security_mode[index] = wifiSettings->av_securityMode[index];
                //                    message.av_wifi_security_mode_count++;
                //                }
                break;
            }
            case DaqifiOutMessage_av_wifi_inf_mode_tag:
            {
                message.av_wifi_inf_mode_count = 0;

                break;
            }
            case DaqifiOutMessage_device_pn_tag:
            {
                snprintf(message.device_pn, 6, "Nq%d", pBoardConfig->BoardVariant);
                break;
            }
            case DaqifiOutMessage_device_hw_rev_tag:
                memcpy(&message.device_hw_rev,
                        pBoardConfig->boardHardwareRev,
                        strlen(pBoardConfig->boardHardwareRev));
                break;
            case DaqifiOutMessage_device_fw_rev_tag:
                memcpy(&message.device_fw_rev,
                        pBoardConfig->boardFirmwareRev,
                        strlen(pBoardConfig->boardFirmwareRev));
                break;
            case DaqifiOutMessage_device_sn_tag:
                message.device_sn = pBoardConfig->boardSerialNumber;
                break;
            case DaqifiOutMessage_digital_port_logged_tag:
                encode_digital_port_logged(&message, pSession);
                break;
            default:
                // Skip unknown fields
                break;
        }
    }
    if (encode_message_to_buffer(&message, pBuffer, buffSize, &bufferOffset)) {
        return bufferOffset;
    } else {
        return 0;
    }
}

void int2PBByteArray(const size_t integer,
        pb_bytes_array_t* byteArray,
        size_t maxArrayLen) {
    size_t y = 0;
    uint8_t dataByte = 0;
    byteArray->size = 0;
    for (y = 0; y < maxArrayLen; y++) {
        dataByte = (uint8_t) (integer >> y * 8);
        if (dataByte != 0) {
            byteArray->bytes[y] = dataByte;
        }
        byteArray->size++;
    }
}

/* =========================================================================
 * Fast-path streaming protobuf encoder
 * =========================================================================
 *
 * WHY THIS EXISTS:
 * ----------------
 * DaqifiOutMessage has dozens of fields (see DaqifiOutMessage.proto), but
 * streaming only uses 5 of them (timestamp, analog data, the analog
 * valid-channel mask #62, digital data, digital port direction).
 * The standard nanopb pb_encode_delimited() must iterate ALL the field
 * descriptors twice (sizing pass + encoding pass) even when only a few have
 * data. This took 248us per encode on PIC32MZ@200MHz (measured when the
 * message had 65 fields).
 *
 * This fast encoder writes protobuf wire-format bytes directly for just
 * the streaming fields, reducing encode time to ~10-20us (~15x speedup).
 *
 * WHY NOT A SEPARATE PROTO MESSAGE:
 * ---------------------------------
 * An alternative would be defining a small `DaqifiStreamMessage` with
 * only the streaming fields. nanopb would iterate a handful of descriptors
 * instead of all of them, taking ~30-50us. However:
 *   - Still requires zero-initializing and populating a struct (~100 bytes)
 *   - Still has per-field function pointer dispatch overhead
 *   - Adds a second message type for clients to handle
 *   - The streaming fields are stable (timestamp + ADC + DIO), so the
 *     maintenance cost of direct encoding is low
 * The fast encoder avoids all struct overhead by writing directly from
 * the sample queue values to the output buffer.
 *
 * WIRE FORMAT PRODUCED:
 * ---------------------
 * Each call produces one or more length-delimited protobuf messages,
 * each compatible with DaqifiOutMessage decoders:
 *
 *   [varint: inner_message_length]     <- length-delimited framing
 *   [0x08] [varint: timestamp]         <- field 1: msg_time_stamp (uint32)
 *   [0x12] [varint: packed_len]        <- field 2: analog_in_data tag + length
 *     [zigzag varint] [zigzag varint]... <- packed sint32 channel values
 *   [0x2A] [varint: len] [bytes]       <- field 5: digital_data (optional)
 *   [0xAA 0x02] [varint: len] [bytes]  <- field 37: digital_port_dir (optional)
 *   [0xE0 0x04] [varint: mask]         <- field 76: analog_in_data_mask (#62),
 *                                         ONLY on a short analog_in_data
 *
 * Fields use the same tag numbers as DaqifiOutMessage, so any client
 * decoding DaqifiOutMessage will correctly parse these messages. Fields
 * not present (e.g., device_status, network info) are simply absent,
 * which protobuf handles natively.
 *
 * ENCODING APPROACH:
 * ------------------
 * Uses nanopb's public low-level encoding API:
 *   - pb_encode_tag()    : write field tag (field number + wire type)
 *   - pb_encode_varint() : write unsigned variable-length integer
 *   - pb_encode_svarint(): write signed zigzag-encoded varint
 *   - pb_encode_string() : write length-prefixed byte array
 *   - PB_OSTREAM_SIZING  : null stream that counts bytes without writing
 *
 * The two-pass pattern (size then encode) matches how nanopb implements
 * pb_encode_delimited() internally, but only touches the 2-5 streaming
 * fields instead of all of them.
 *
 * WHEN TO MODIFY THIS CODE:
 * -------------------------
 * If the streaming message format changes (new fields added to the
 * streaming path, field types changed, or tag numbers reassigned),
 * update encode_streaming_fields() to match. The field tags are
 * defined in DaqifiOutMessage.pb.h as DaqifiOutMessage_*_tag macros.
 *
 * For metadata/config messages (device info, network config, etc.),
 * continue using Nanopb_Encode() which handles all 65 fields via the
 * standard nanopb API.
 *
 * THREAD SAFETY:
 * --------------
 * Nanopb_EncodeStreamingFast() is called only from streaming_Task
 * (priority 2). It pops samples from the lock-free sample queue and
 * DIO queue. No shared mutable state beyond the queues themselves.
 *
 * PERFORMANCE (PIC32MZ@200MHz, measured):
 * ----------------------------------------
 * Old (nanopb 0.3.9, 65-field iteration): 248us per encode
 * New (direct wire encoding):              ~10-20us per encode
 * Throughput ceilings (USB, NQ1):
 *   1ch:  5kHz -> 18kHz  (3.6x improvement)
 *   16ch: 3kHz -> 5kHz   (1.7x improvement)
 * ========================================================================= */

/**
 * @brief Encode streaming fields to a pb_ostream_t.
 *
 * Writes the protobuf wire format for streaming-specific fields only.
 * Works with both sizing streams (PB_OSTREAM_SIZING) and real buffer
 * streams (pb_ostream_from_buffer). Call once with a sizing stream to
 * get the encoded size, then again with a real stream to write bytes.
 *
 * @param stream    nanopb output stream (sizing or buffer-backed)
 * @param timestamp Sample set timestamp (ISR trigger time from hardware timer)
 * @param ainData   Array of raw ADC values (sint32, zigzag-encoded on wire)
 * @param ainCount  Number of values in ainData (the VALID channels this tick;
 *                  equals ainEnabledCount unless a channel missed its sample)
 * @param ainValidMask  Bit j set = the j-th ENABLED channel is in ainData (#62)
 * @param ainEnabledCount  Number of enabled channels; tag 76 is emitted only
 *                  when ainCount differs from it
 * @param dioData   Digital I/O sample bytes (2 bytes, LSB=ch0), or NULL
 * @param dioSize   Size of dioData (0 if no DIO data)
 * @param dioDir    Digital port direction bitmap bytes, or NULL
 * @param dioDirSize Size of dioDir (0 if no direction data)
 * @return true on success, false if stream write failed
 */
static bool encode_streaming_fields(pb_ostream_t *stream,
        uint32_t timestamp,
        const int32_t* ainData, size_t ainCount,
        uint32_t ainValidMask, size_t ainEnabledCount,
        const uint8_t* dioData, size_t dioSize,
        const uint8_t* dioDir, size_t dioDirSize) {

    /* Field 1: msg_time_stamp (uint32, wire type 0 = varint)
     * Proto3: zero-valued fields are omitted (not encoded on wire). */
    if (timestamp != 0) {
        if (!pb_encode_tag(stream, PB_WT_VARINT, DaqifiOutMessage_msg_time_stamp_tag))
            return false;
        if (!pb_encode_varint(stream, (uint32_t)timestamp))
            return false;
    }

    /* Field 2: analog_in_data (packed repeated sint32, wire type 2 = length-delimited)
     *
     * Proto3 packs repeated scalar fields by default. The packed format is:
     *   [tag] [varint: total_payload_bytes] [zigzag_val1] [zigzag_val2] ...
     *
     * Each sint32 value is zigzag-encoded: (n << 1) ^ (n >> 31), then
     * varint-encoded. This makes small negative values compact (e.g., -1 = 1 byte).
     *
     * We need the packed payload size BEFORE writing it (for the length prefix),
     * so we use a sizing sub-stream to calculate it first. */
    if (ainCount > 0) {
        /* Sub-sizing pass: count bytes for all zigzag varints */
        pb_ostream_t sizestream = PB_OSTREAM_SIZING;
        for (size_t i = 0; i < ainCount; i++) {
            if (!pb_encode_svarint(&sizestream, (int32_t)ainData[i]))
                return false;
        }

        /* Write: [tag 2, wire type 2] [payload length] [zigzag values...] */
        if (!pb_encode_tag(stream, PB_WT_STRING, DaqifiOutMessage_analog_in_data_tag))
            return false;
        if (!pb_encode_varint(stream, (uint32_t)sizestream.bytes_written))
            return false;
        for (size_t i = 0; i < ainCount; i++) {
            if (!pb_encode_svarint(stream, (int32_t)ainData[i]))
                return false;
        }
    }

    /* Field 76: analog_in_data_mask (uint32, varint) -- #62.
     * Emitted ONLY when analog_in_data is short (a channel had no valid
     * sample this tick, e.g. a T1 ARDY miss), so a client can tell WHICH
     * channels are present instead of misassigning values. A message with a
     * full analog_in_data omits it, so that wire is byte-for-byte what it was
     * before this field existed, and a client that has never heard of tag 76
     * skips it as an unknown field. A message with NO analog_in_data (the
     * standalone DIO message) carries no tag 76 either. ainCount > 0 with
     * ainCount != ainEnabledCount implies a non-zero mask: ainCount is the
     * popcount of ainValidMask by construction in the caller. */
    if (ainCount > 0 && ainCount != ainEnabledCount) {
        if (!pb_encode_tag(stream, PB_WT_VARINT, DaqifiOutMessage_analog_in_data_mask_tag))
            return false;
        if (!pb_encode_varint(stream, ainValidMask))
            return false;
    }

    /* Field 5: digital_data (bytes, wire type 2 = length-delimited)
     * 2-byte bitmap: bit N = digital channel N value (LSB = ch0). */
    if (dioData != NULL && dioSize > 0) {
        if (!pb_encode_tag(stream, PB_WT_STRING, DaqifiOutMessage_digital_data_tag))
            return false;
        if (!pb_encode_string(stream, dioData, dioSize))
            return false;
    }

    /* Field 37: digital_port_dir (bytes, wire type 2 = length-delimited)
     * 2-byte bitmap: bit N = 1 if channel N is input, 0 if output.
     * Tag 37 requires 2 bytes on wire: (37 << 3 | 2) = 298 = 0xAA 0x02. */
    if (dioDir != NULL && dioDirSize > 0) {
        if (!pb_encode_tag(stream, PB_WT_STRING, DaqifiOutMessage_digital_port_dir_tag))
            return false;
        if (!pb_encode_string(stream, dioDir, dioDirSize))
            return false;
    }

    return true;
}

/**
 * @brief Encode a single length-delimited streaming message to a buffer.
 *
 * Produces one protobuf message with a varint length prefix, suitable for
 * concatenation in a stream (the standard protobuf delimited format used
 * by all DAQiFi clients).
 *
 * Uses two passes:
 *   1. Sizing pass (PB_OSTREAM_SIZING) — counts inner message bytes
 *   2. Encoding pass — writes [varint length] [message bytes] to buffer
 *
 * @param pBuffer   Output buffer
 * @param buffSize  Available space in output buffer
 * @param timestamp Sample set timestamp
 * @param ainData   ADC channel values array, or NULL if no AIN data
 * @param ainCount  Number of AIN values (0 if no AIN data)
 * @param ainValidMask  Valid-channel bitmask (#62); see encode_streaming_fields
 * @param ainEnabledCount  Number of enabled channels (#62)
 * @param dioData   Digital I/O sample bytes, or NULL
 * @param dioSize   Size of dioData
 * @param dioDir    Digital port direction bytes, or NULL
 * @param dioDirSize Size of dioDir
 * @return Bytes written to pBuffer, or 0 on error
 */
static size_t encode_streaming_msg_delimited(
        uint8_t* pBuffer, size_t buffSize,
        uint32_t timestamp,
        const int32_t* ainData, size_t ainCount,
        uint32_t ainValidMask, size_t ainEnabledCount,
        const uint8_t* dioData, size_t dioSize,
        const uint8_t* dioDir, size_t dioDirSize) {

    /* Pass 1: calculate inner message size without writing */
    pb_ostream_t sizestream = PB_OSTREAM_SIZING;
    if (!encode_streaming_fields(&sizestream, timestamp,
            ainData, ainCount, ainValidMask, ainEnabledCount,
            dioData, dioSize, dioDir, dioDirSize)) {
        LOG_E_SESSION(LOG_SESSION_NANOPB_FAIL, "NanoPB: streaming size pass failed");
        return 0;
    }

    /* Pass 2: write [varint length prefix] [message bytes] to buffer */
    pb_ostream_t stream = pb_ostream_from_buffer(pBuffer, buffSize);
    if (!pb_encode_varint(&stream, (uint32_t)sizestream.bytes_written)) {
        LOG_E_SESSION(LOG_SESSION_NANOPB_FAIL, "NanoPB: varint encode failed");
        return 0;
    }
    if (!encode_streaming_fields(&stream, timestamp,
            ainData, ainCount, ainValidMask, ainEnabledCount,
            dioData, dioSize, dioDir, dioDirSize)) {
        LOG_E_SESSION(LOG_SESSION_NANOPB_FAIL, "NanoPB: streaming encode failed");
        return 0;
    }

    return stream.bytes_written;
}

/**
 * @brief #1567: one digital sample in a message of its own, with its own stamp.
 *
 * @return false when the encode produced nothing: the sample was already
 *         popped, so it is destroyed, and it is booked here (#970).
 */
static bool encode_dio_standalone(uint8_t* pBuffer, size_t buffSize,
        uint32_t* pOffset, const DIOSample* sample,
        const uint8_t* dioDir, size_t dioDirSize) {
    uint8_t dioValues[2];
    memcpy(dioValues, &sample->Values, sizeof(dioValues));
    size_t written = encode_streaming_msg_delimited(
        pBuffer + *pOffset, buffSize - *pOffset,
        sample->Timestamp, NULL, 0, 0, 0,
        dioValues, sizeof(dioValues), dioDir, dioDirSize);
    if (written == 0) {
        /* #970: a popped DIO sample cannot be put back, so a zero return
         * destroys it. This arm once had no else at all: no counter, no log. */
        Streaming_ReportEncoderSampleLoss(1u);
        LOG_E_SESSION(LOG_SESSION_PB_DIO_DESTROYED,
            "PB: standalone DIO encode produced 0 bytes - sample destroyed");
        return false;
    }
    *pOffset += (uint32_t)written;
    Streaming_NoteDioEncoded(sample->statsEpoch);  // #1390: committed
    return true;
}

/**
 * @brief #1567: send the queued digital samples that no analog set will claim.
 *
 * With `bounded`, only those stamped before `before` (the stamp of the analog
 * set about to be encoded): their own analog set was dropped, or already went
 * out before they were queued. Without it, all of them -- for when the analog
 * queue is empty. Each goes out alone with its own stamp. Stops early, leaving
 * the rest queued, when a message would not fit.
 *
 * @return false when an encode failed (the sample is booked as destroyed).
 */
static bool encode_dio_backlog(tBoardData* state, bool bounded, uint32_t before,
        uint8_t* pBuffer, size_t buffSize, uint32_t* pOffset,
        const uint8_t* dioDir, size_t dioDirSize) {
    DIOSample sample;
    while (DIOSampleList_PeekFront(&state->DIOSamples, &sample)) {
        /* Wrap-safe "stamped before": stamps are a free-running 32-bit count. */
        if (bounded && (int32_t)(sample.Timestamp - before) >= 0) {
            return true;
        }
        if (buffSize - *pOffset < STREAMING_MSG_MAX_SIZE) {
            return true;                /* the rest goes in the next call */
        }
        if (!DIOSampleList_PopFront(&state->DIOSamples, &sample)) {
            return true;
        }
        if (!encode_dio_standalone(pBuffer, buffSize, pOffset, &sample,
                                   dioDir, dioDirSize)) {
            return false;
        }
    }
    return true;
}

/**
 * @brief Fast-path protobuf encoder for streaming data.
 *
 * Encodes one length-delimited PB message per queued sample set, each with
 * its own timestamp. This preserves per-ISR-trigger timing fidelity — the
 * client receives one message per acquisition with the exact hardware
 * timestamp from the streaming timer.
 *
 * Data flow:
 *   1. Pop all queued AInPublicSampleList_t entries from the sample queue
 *   2. For each sample set: extract enabled channel values + timestamp
 *   3. Encode as a length-delimited DaqifiOutMessage (fast wire-format path)
 *   4. Append to output buffer (may contain multiple delimited messages)
 *   5. Each sample set carries the digital sample of its own tick, matched
 *      by timestamp (#1567); a digital sample with no analog set goes out
 *      alone, with its own stamp
 *
 * Called from: streaming_Task (priority 2) in the encode loop.
 * Replaces: Nanopb_Encode() for the streaming hot path only.
 *
 * @param state     Board data (provides DIO sample queue, stream trigger stamp)
 * @param fields    NanopbFlagsArray indicating which field tags to encode
 *                  (typically: msg_time_stamp, analog_in_data, digital_data,
 *                  digital_port_dir — set up in streaming.c). Field 76
 *                  (analog_in_data_mask) is not flag-driven: it is emitted
 *                  per message, only when that message's analog_in_data is
 *                  short.
 * @param pBuffer   Output buffer for encoded protobuf messages
 * @param buffSize  Available space in output buffer
 * @return Total bytes written (may contain multiple delimited messages), or 0 on error
 */
size_t Nanopb_EncodeStreamingFast(tBoardData* state,
        const NanopbFlagsArray* fields,
        uint8_t* pBuffer, size_t buffSize) {

    if (pBuffer == NULL || buffSize == 0) {
        LOG_E("NanoPB: NULL buffer or zero size");
        return 0;
    }

    /* Parse flags to determine which streaming fields are present */
    bool hasAIN = false, hasDIO = false;
    for (size_t i = 0; i < fields->Size; i++) {
        switch (fields->Data[i]) {
            case DaqifiOutMessage_analog_in_data_tag: hasAIN = true; break;
            case DaqifiOutMessage_digital_data_tag:   hasDIO = true; break;
        }
    }

    /* Prepare DIO data upfront */
    const tBoardConfig* pBoardConfig = BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    DIORuntimeArray* pRuntimeDIOChannels = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_CHANNELS);

    uint8_t dioDir[2] = {0};
    size_t dioDirSize = 0;

    if (hasDIO) {
        /* Build port direction bitmap (1=input per channel) */
        uint32_t dirData = 0;
        for (uint32_t x = 0; x < pBoardConfig->DIOChannels.Size && x < MAX_DIO_CHANNEL; x++) {
            dirData |= ((uint32_t)pRuntimeDIOChannels->Data[x].IsInput << x);
        }
        for (size_t y = 0; y < sizeof(dioDir); y++) {
            dioDir[y] = (uint8_t)(dirData >> (y * 8));
        }
        dioDirSize = sizeof(dioDir);
    }

    uint32_t bufferOffset = 0;

    /* Encode one PB message per sample set (ISR trigger).
     * Each sample set has its own timestamp that must be preserved.
     *
     * #1567: a set carries the digital sample of ITS OWN tick. A tick queues
     * its analog set and then its digital sample, both stamped with the tick's
     * trigStamp (streaming.c, DIO_StreamingTrigger), so the two are matched by
     * stamp, not by position: either queue can drop a sample (the digital one
     * holds 256, the analog one ~1100), and a position match would then pair
     * every later set with another tick's digital value. This used to pop ONE
     * digital sample per call and put it in the call's first message, so after
     * a backlog each digital value rode in a later tick's message, with that
     * tick's stamp. */
    if (hasAIN) {
        _Static_assert(MAX_AIN_PUBLIC_CHANNELS < 32,
                       "#62: the valid-mask shift needs chCount < 32");
        uint32_t queueSize = AInSampleList_Size();
        AInPublicSampleList_t *pPublicSampleList;

        while (queueSize > 0) {
            /* #1567: digital samples stamped before this set have no set of
             * their own left; they go out first, alone, so order is kept. */
            if (hasDIO) {
                AInPublicSampleList_t *pFront = NULL;
                if (!AInSampleList_PeekFront(&pFront) || pFront == NULL) break;
                if (!encode_dio_backlog(state, true, pFront->Timestamp,
                        pBuffer, buffSize, &bufferOffset,
                        dioDir, dioDirSize)) {
                    return bufferOffset;
                }
            }

            /* Check buffer space BEFORE consuming a sample from the queue.
             * If we pop first and then can't encode, the sample is lost. */
            if (buffSize - bufferOffset < STREAMING_MSG_MAX_SIZE) {
                LOG_I("[PB] Buffer full at %u/%u bytes, %u samples deferred",
                      (unsigned)bufferOffset, (unsigned)buffSize, (unsigned)queueSize);
                break;  /* Leave remaining samples queued for next call */
            }

            if (!AInSampleList_PopFront(&pPublicSampleList)) break;
            if (pPublicSampleList == NULL) break;
            queueSize--;

            /* Collect valid channel values from compact sample.
             * Clamp to MAX_AIN_PUBLIC_CHANNELS as defensive bound. */
            int32_t values[MAX_AIN_PUBLIC_CHANNELS];
            size_t count = 0;
            uint32_t timestamp = pPublicSampleList->Timestamp;
            uint16_t chCount = pPublicSampleList->channelCount;
            if (chCount > MAX_AIN_PUBLIC_CHANNELS) {
                chCount = MAX_AIN_PUBLIC_CHANNELS;
            }

            for (uint16_t j = 0; j < chCount; j++) {
                if (!(pPublicSampleList->validMask & (1U << j)))
                    continue;
                if (count >= MAX_AIN_PUBLIC_CHANNELS)
                    break;
                values[count] = pPublicSampleList->Values[j];
                // #368 diag (fast path): log first encoded value per session
                LOG_E_SESSION(LOG_SESSION_VALUES_AT_ENCODE,
                    "diag368-fast: values[%d]=0x%08x j=%d listVal=0x%08x mask=0x%04x cnt=%d",
                    (int)count,
                    (unsigned)values[count],
                    (int)j,
                    (unsigned)pPublicSampleList->Values[j],
                    (unsigned)pPublicSampleList->validMask,
                    (int)chCount);
                count++;
            }

            /* #62: capture before the list returns to the pool. Bit j is the
             * j-th enabled channel; mask off bits at or above chCount so a
             * stale high bit can never claim a channel that is not enabled.
             * chCount <= MAX_AIN_PUBLIC_CHANNELS (clamped above), so the
             * shift below is defined (asserted just before this loop). */
            uint32_t validMaskForMsg = pPublicSampleList->validMask &
                    ((1u << chCount) - 1u);
            /* #1390: likewise captured before the free; noted only once this
             * sample's message is actually written below. */
            const uint8_t ainStatsEpoch = pPublicSampleList->statsEpoch;

            AInSampleList_FreeToPool(pPublicSampleList);

            /* #1567: this tick's own digital sample, if it is next in line.
             * Absent when it was dropped, or not queued yet. */
            DIOSample dioSample = {0};
            uint8_t dioValues[2] = {0};
            size_t dioS = 0;
            if (hasDIO &&
                    DIOSampleList_PeekFront(&state->DIOSamples, &dioSample) &&
                    dioSample.Timestamp == timestamp &&
                    DIOSampleList_PopFront(&state->DIOSamples, &dioSample)) {
                memcpy(dioValues, &dioSample.Values, sizeof(dioValues));
                dioS = sizeof(dioValues);
            }

            if (count > 0) {
                const uint8_t* dioV = (dioS > 0) ? dioValues : NULL;
                const uint8_t* dioD = (dioS > 0 && dioDirSize > 0) ? dioDir : NULL;
                size_t dioDS = (dioS > 0) ? dioDirSize : 0;

                size_t written = encode_streaming_msg_delimited(
                    pBuffer + bufferOffset, buffSize - bufferOffset,
                    timestamp, values, count,
                    validMaskForMsg, chCount,
                    dioV, dioS, dioD, dioDS);

                if (written == 0) {
                    LOG_E("[PB] Encode failed: buf=%u off=%u max=%u ch=%u",
                          (unsigned)buffSize, (unsigned)bufferOffset,
                          (unsigned)STREAMING_MSG_MAX_SIZE, (unsigned)count);
                    /* #970: this message's samples are ALREADY DESTROYED. The
                     * AIN sample was popped at the top of this iteration and
                     * freed to the pool above, before the serializer result was
                     * known, so exactly one AIN sample dies here -- plus the DIO
                     * sample when this is the message carrying it (dioS > 0).
                     * Book them, because the caller cannot: this returns a
                     * NON-ZERO bufferOffset whenever an earlier message
                     * succeeded, so streaming.c's `encoded == 0` arm is not even
                     * reached. That is why the removed generic increment was
                     * never a substitute for reporting here. */
                    Streaming_ReportEncoderSampleLoss((dioS > 0) ? 2u : 1u);
                    return bufferOffset > 0 ? bufferOffset : 0;
                }
                bufferOffset += written;
                Streaming_NoteAinEncoded(ainStatsEpoch);       // #1390: committed
                if (dioS > 0) {
                    Streaming_NoteDioEncoded(dioSample.statsEpoch);  // #1390: rode in this message
                }
            } else if (dioS > 0) {
                /* #593: a digital-only session enqueues an EMPTY analog set
                 * every tick, which encodes nothing, so its digital sample
                 * goes out alone (it was destroyed here once, silently). The
                 * room check above covers this message too. */
                if (!encode_dio_standalone(pBuffer, buffSize, &bufferOffset,
                        &dioSample, dioDir, dioDirSize)) {
                    return bufferOffset;
                }
            }
        }
    }

    /* #1567: with the analog queue empty, the digital samples still queued
     * belong to no set that is coming (theirs was dropped or already sent), so
     * they go out alone. With sets still queued (the loop stopped for room),
     * only those stamped before the next set do. */
    if (hasDIO) {
        AInPublicSampleList_t *pFront = NULL;
        bool setsLeft = AInSampleList_PeekFront(&pFront) && pFront != NULL;
        (void)encode_dio_backlog(state, setsLeft,
                setsLeft ? pFront->Timestamp : 0u,
                pBuffer, buffSize, &bufferOffset, dioDir, dioDirSize);
    }

    return bufferOffset;
}
