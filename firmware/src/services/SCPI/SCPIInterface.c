#define LOG_LVL LOG_LEVEL_SCPI
#define LOG_MODULE LOG_MODULE_SCPI

#include "SCPIInterface.h"
#include "SCPICmdGate.h"
#include "StreamIfaceChoice.h"  /* #1536: who chose the interface, host-tested */
#include "ScpiBoundedWrite.h"  /* #1098: pure bounded-write decision, host-tested */
#include "semphr.h"  // #347: mutex for SysInfoGet static buffer


//// General
#include <stdlib.h>
#include <string.h>
#include <math.h>   /* #1144: isfinite, for the capabilities JSON number helper */
//
//// Harmony
//#include "system_config.h"
//#include "system_definitions.h"
//
//// 3rd Party
//#include "HAL/NVM/DaqifiSettings.h"
#include "HAL/Power/PowerApi.h"
#include "HAL/Power/PowerSetGate.h"
#include "HAL/UI/UI.h"
#include "services/DaqifiPB/DaqifiOutMessage.pb.h"
#include "services/DaqifiPB/NanoPB_Encoder.h"
//#include "Util/StringFormatters.h"
#include "Util/SpiBusHealth.h"
#include "Util/TestHooks.h"   /* #1486: HOOK_X() build switches */
#include "Util/AdcDiagStale.h"
#include "app_freertos.h"   /* #589 app_SDCard_SpiOwnedByWifi (reaches here
                              * transitively via PowerApi.h -> definitions.h;
                              * named explicitly so it does not depend on that) */
#include "Util/Logger.h"
#include "Util/CrashRecord.h"
#include "state/data/BoardData.h"
#include "state/board/BoardConfig.h"
#include "version.h"   /* #1767: DAQIFI_BUILD_KIND_STR */
#include "services/daqifi_settings.h"
#include "Util/CRC32.h"
#include "Util/DoubleFmt.h"   /* #1364: CapJsonDouble renders through it */
#include "state/runtime/BoardRuntimeConfig.h"
#include "state/board/AInConfig.h"  // For MAX_AIN_PUBLIC_CHANNELS
#include "peripheral/gpio/plib_gpio.h"
#include "HAL/BQ24297/BQ24297.h"
#include "HAL/ADC.h"
#include "HAL/ADC/AdcThreshold.h"
#include "HAL/DIO.h"
#include "HAL/DioProbe.h"
#include "SCPIADC.h"
#include "SCPIDAC.h" 
#include "SCPIDIO.h"
#include "SCPILAN.h"
#include "services/wifi_services/wifi_manager.h"
#include "driver/winc/include/drv/driver/m2m_hif.h"  /* #1592 hif_fault_arm */
#include "SCPIStorageSD.h"
#include "../sd_card_services/sd_card_manager.h"

/* SD write metrics accessed via sd_card_manager API */
#include "../streaming.h"
#if READ_LOOP_PROFILE
#include "peripheral/coretimer/plib_coretimer.h"  // #251: CORETIMER_FrequencyGet()
#endif
#include "../Capabilities.h"
#include "Util/StreamingBufferPool.h"
#include "state/data/AInSample.h"
#include "../../HAL/TimerApi/TimerApi.h"
#include "../UsbCdc/UsbCdc.h"
#include "config/default/driver/usb/usbhs/src/plib_usbhs_header.h"
#include "Util/CoherentPool.h"
#include "state/data/AInSample.h"  // For AInSampleList_PoolCapacity
#include "services/wifi_services/wifi_tcp_server.h"  // For WIFI_CIRCULAR_BUFF_SIZE
#include "services/wifi_services/iperf2/iperf2.h"   // #377 iperf2 control
#include "config/default/driver/winc/include/dev/wdrv_winc_spi.h"  // For WDRV_WINC_SPI_SetBuffer/IdleForSwap
#include "config/default/WincIdleGate.h"  // For SYST:WINC:GATE? debug accessor
#ifndef DAQIFI_WINC_SPI_PATCHED
#error "wdrv_winc_spi.h was overwritten by Harmony/MCC! Re-apply DAQiFi patches. See wiki: Harmony-Driver-Patches"
#endif

//
// SCPI STATus:OPERation condition register bit assignments (IEEE 488.2 Sec 11.6.1)
#define OPER_MEASURING   (1 << 4)   // Bit 4: streaming/measuring active
#define OPER_SD_LOGGING  (1 << 10)  // Bit 10: SD card logging active
/* Bit 11: the previous session's SD close did not finish inside STR:STOP's
 * bounded wait, so the SD manager is STILL FINALISING. #783.
 *
 * Reported rather than waited out. Bench-measured 2026-08-14: after a 195 s
 * torture-rotation fill the drain refused every SD command for over 100 s and
 * then recovered on its own -- so a wait long enough to cover it would block
 * the SCPI task for minutes, which is far worse than the condition it hides.
 * A client polls this bit instead and knows both that waiting is the right
 * move and when it is over. */
#define OPER_SD_FINALIZING (1 << 11)

// SCPI STATus:QUEStionable condition register bit assignments
// These must match the QUES_BIT_* defines in streaming.c
/* Bit 0 is IEEE 488.2's VOLTAGE summary bit, which is exactly what this means:
 * a channel is sitting at a rail, so the voltage being reported is not a
 * trustworthy measurement (#814). Derived live in SCPI_SyncQuesBits from
 * Streaming_IsClipping() rather than latched in gQuesBits -- same treatment as
 * QUES_ANALOG_LIMIT, and the reason a stopped stream reports it as clear. */
#define QUES_VOLT_CLIPPED   (1 << 0)   // Bit 0: a channel is at a rail right now (#814)
#define QUES_DATA_LOSS      (1 << 4)   // Bit 4: windowed sample loss >= 5%
#define QUES_USB_OVERFLOW   (1 << 8)   // Bit 8: USB buffer overflow
#define QUES_WIFI_OVERFLOW  (1 << 9)   // Bit 9: WiFi buffer overflow
#define QUES_SD_OVERFLOW    (1 << 10)  // Bit 10: SD write failure
#define QUES_ENCODER_FAIL   (1 << 11)  // Bit 11: Encoder failure
#define QUES_TRANSPORT_DOWN (1 << 12)  // Bit 12: all configured transports down >grace (#397 auto-stop)
#define QUES_SPI_BUS_FAULT  (1 << 13)  // Bit 13: shared SPI4 bus jammed (#589 — suspect SD card)
#define QUES_ANALOG_LIMIT   (1 << 14)  // Bit 14: an ADC digital-comparator threshold has tripped (#670)
#define QUES_WINC_NO_BUFFERS (1 << 7)  // Bit 7: the WINC was reset for having no TX buffers (#1592)
#define QUES_ALL_BITS       (QUES_DATA_LOSS | QUES_USB_OVERFLOW | QUES_WIFI_OVERFLOW | \
                             QUES_SD_OVERFLOW | QUES_ENCODER_FAIL | QUES_TRANSPORT_DOWN | \
                             QUES_SPI_BUS_FAULT | QUES_ANALOG_LIMIT | \
                             QUES_VOLT_CLIPPED | QUES_WINC_NO_BUFFERS)

#define UNUSED(x) (void)(x)
//
#define SCPI_IDN1 "DAQiFi"
// SCPI_IDN2 (model) is constructed dynamically from BoardConfig.BoardVariant
// SCPI_IDN3 (serial number) is constructed dynamically from BoardConfig.boardSerialNumber (#436)
#define SCPI_IDN4 "01-02"

// File-scope IDN strings: built once by SCPI_InitIdentification() pre-scheduler
// and then read-only.  libscpi stores these as raw pointers in every per-
// transport SCPI context, so the storage must outlive every context.  Module-
// scope avoids the data race that function-static buffers would have when
// CreateSCPIContext() is called concurrently from USB and WiFi tasks (#441
// Qodo finding) — the writes happen before any SCPI task spawns.
static char gIdnModel[8]   = "Nq?";  // Filled from BoardConfig.BoardVariant
static char gIdnSerial[17] = "0";    // 16 hex digits of uint64 + null

// Declare force bootloader RAM flag location. Reserves the WHOLE 16-byte
// D-cache line for itself, not just its own 4 bytes: PIC32MZ's D-cache is
// write-back and not hardware-coherent, so an ordinary cached (KSEG0)
// global sharing this line (as gLogLevels formerly did, at
// FORCE_BOOTLOADER_FLAG_ADDR + 4) could be written after the flag, and a
// later write-back of that dirty line would silently restore the flag's
// old value over the magic SCPI_ForceBootloader() just wrote -- turning a
// bootloader-entry request back into a normal boot (#1083). Only word 0 is
// read or written; words 1-3 are padding that must never be touched, so
// nothing else can ever be link-placed into this line -- the same
// construct as PowerApi.c's reboot-handoff block, one cache line below at
// POWER_REBOOT_HANDOFF_ADDR.
static volatile uint32_t sForceBootloaderLine[4]
    __attribute__((persistent, coherent, address(FORCE_BOOTLOADER_FLAG_ADDR)));
#define force_bootloader_flag sForceBootloaderLine[0]
// Compile-time backstop for the size half of the same guarantee (belt to
// tools/lint/force_bootloader_cacheline.py's braces): sizeof() cannot see
// the `persistent`/`coherent` attributes, so the lint script still owns
// that half; this only catches the array shrinking back down.
_Static_assert(sizeof(sForceBootloaderLine) >= 16,
    "sForceBootloaderLine must reserve the full 16-byte D-cache line (#1083)");
// A correctly-SIZED 16-byte object at a MISALIGNED address still spans two
// cache lines, leaving room for a cached object in the gap before the next
// aligned boundary -- the identical hazard under a different cause. Both
// asserts are needed; neither implies the other.
_Static_assert(((FORCE_BOOTLOADER_FLAG_ADDR) & 0xFu) == 0,
    "FORCE_BOOTLOADER_FLAG_ADDR must be 16-byte aligned to a D-cache line (#1083)");

const NanopbFlagsArray fields_info = {
    .Size = 62,
    .Data =
    {
        DaqifiOutMessage_msg_time_stamp_tag,
        DaqifiOutMessage_device_status_tag,
        DaqifiOutMessage_pwr_status_tag,
        DaqifiOutMessage_batt_status_tag,
        DaqifiOutMessage_temp_status_tag,
        DaqifiOutMessage_timestamp_freq_tag,
        /* #730 streaming timebase */
        DaqifiOutMessage_stream_timer_freq_tag,
        DaqifiOutMessage_timestamp_ticks_per_sample_tag,
        DaqifiOutMessage_actual_rate_millihz_tag,
        DaqifiOutMessage_analog_in_port_num_tag,
        DaqifiOutMessage_analog_in_port_num_priv_tag,
        DaqifiOutMessage_analog_in_port_type_tag,
        DaqifiOutMessage_analog_in_port_av_rse_tag,
        DaqifiOutMessage_analog_in_port_rse_tag,
        DaqifiOutMessage_analog_in_port_enabled_tag,
        DaqifiOutMessage_analog_in_port_av_range_tag,
        DaqifiOutMessage_analog_in_port_av_range_priv_tag,
        DaqifiOutMessage_analog_in_port_range_tag,
        DaqifiOutMessage_analog_in_port_range_priv_tag,
        DaqifiOutMessage_analog_in_res_tag,
        DaqifiOutMessage_analog_in_res_priv_tag,
        DaqifiOutMessage_analog_in_int_scale_m_tag,
        DaqifiOutMessage_analog_in_int_scale_m_priv_tag,
        DaqifiOutMessage_analog_in_cal_m_tag,
        DaqifiOutMessage_analog_in_cal_b_tag,
        DaqifiOutMessage_analog_in_cal_m_priv_tag,
        DaqifiOutMessage_analog_in_cal_b_priv_tag,
        DaqifiOutMessage_digital_port_num_tag,
        DaqifiOutMessage_digital_port_type_tag,
        DaqifiOutMessage_digital_port_dir_tag,
        DaqifiOutMessage_analog_out_port_num_tag,
        DaqifiOutMessage_analog_out_port_type_tag,
        DaqifiOutMessage_analog_out_res_tag,
        DaqifiOutMessage_analog_out_port_av_range_tag,
        DaqifiOutMessage_analog_out_port_range_tag,
        DaqifiOutMessage_ip_addr_tag,
        DaqifiOutMessage_net_mask_tag,
        DaqifiOutMessage_gateway_tag,
        DaqifiOutMessage_primary_dns_tag,
        DaqifiOutMessage_secondary_dns_tag,
        DaqifiOutMessage_mac_addr_tag,
        DaqifiOutMessage_ip_addr_v6_tag,
        DaqifiOutMessage_sub_pre_length_v6_tag,
        DaqifiOutMessage_gateway_v6_tag,
        DaqifiOutMessage_primary_dns_v6_tag,
        DaqifiOutMessage_secondary_dns_v6_tag,
        DaqifiOutMessage_eui_64_tag,
        DaqifiOutMessage_host_name_tag,
        DaqifiOutMessage_device_port_tag,
        DaqifiOutMessage_friendly_device_name_tag,
        DaqifiOutMessage_ssid_tag,
        DaqifiOutMessage_ssid_strength_tag,
        DaqifiOutMessage_wifi_security_mode_tag,
        DaqifiOutMessage_wifi_inf_mode_tag,
        DaqifiOutMessage_av_ssid_tag,
        DaqifiOutMessage_av_ssid_strength_tag,
        DaqifiOutMessage_av_wifi_security_mode_tag,
        DaqifiOutMessage_av_wifi_inf_mode_tag,
        DaqifiOutMessage_device_pn_tag,
        DaqifiOutMessage_device_hw_rev_tag,
        DaqifiOutMessage_device_fw_rev_tag,
        DaqifiOutMessage_device_sn_tag,
    }
};

const NanopbFlagsArray fields_discovery = {
    .Size = 37,
    .Data =
    {
        DaqifiOutMessage_msg_time_stamp_tag,
        DaqifiOutMessage_device_status_tag,
        DaqifiOutMessage_pwr_status_tag,
        DaqifiOutMessage_batt_status_tag,
        DaqifiOutMessage_temp_status_tag,
        DaqifiOutMessage_analog_in_port_num_tag,
        DaqifiOutMessage_analog_in_port_num_priv_tag,
        DaqifiOutMessage_analog_in_port_type_tag,
        DaqifiOutMessage_analog_in_port_av_range_tag,
        DaqifiOutMessage_analog_in_port_av_range_priv_tag,
        DaqifiOutMessage_analog_in_res_tag,
        DaqifiOutMessage_analog_in_res_priv_tag,
        DaqifiOutMessage_digital_port_num_tag,
        DaqifiOutMessage_digital_port_type_tag,
        DaqifiOutMessage_analog_out_port_num_tag,
        DaqifiOutMessage_analog_out_port_type_tag,
        DaqifiOutMessage_analog_out_res_tag,
        DaqifiOutMessage_analog_out_port_av_range_tag,
        DaqifiOutMessage_ip_addr_tag,
        DaqifiOutMessage_net_mask_tag,
        DaqifiOutMessage_gateway_tag,
        DaqifiOutMessage_primary_dns_tag,
        DaqifiOutMessage_secondary_dns_tag,
        DaqifiOutMessage_mac_addr_tag,
        DaqifiOutMessage_ip_addr_v6_tag,
        DaqifiOutMessage_sub_pre_length_v6_tag,
        DaqifiOutMessage_gateway_v6_tag,
        DaqifiOutMessage_primary_dns_v6_tag,
        DaqifiOutMessage_secondary_dns_v6_tag,
        DaqifiOutMessage_eui_64_tag,
        DaqifiOutMessage_host_name_tag,
        DaqifiOutMessage_device_port_tag,
        DaqifiOutMessage_friendly_device_name_tag,
        DaqifiOutMessage_device_pn_tag,
        DaqifiOutMessage_device_hw_rev_tag,
        DaqifiOutMessage_device_fw_rev_tag,
        DaqifiOutMessage_device_sn_tag,
    }
};

/**
 * Helper function to allow us to know which user interface the command originated from
 */
static microrl_t* SCPI_GetMicroRLClient(scpi_t* context) {
    UsbCdcData_t * pRunTimeUsbSettings = UsbCdc_GetSettings();

    wifi_tcp_server_context_t * pRunTimeServerData = wifi_manager_GetTcpServerContext();

    if (&pRunTimeUsbSettings->scpiContext == context) {
        return &pRunTimeUsbSettings->console;
    } else if (&pRunTimeServerData->client.scpiContext == context) {
        return &pRunTimeServerData->client.console;

    }
    return NULL;
}

/**
 * Helper function to detect which interface initiated a SCPI command
 * Used for single-interface streaming to prevent bandwidth overload
 */
static StreamingInterface SCPI_GetInterface(scpi_t* context) {
    UsbCdcData_t * pRunTimeUsbSettings = UsbCdc_GetSettings();
    wifi_tcp_server_context_t * pRunTimeServerData = wifi_manager_GetTcpServerContext();

    if (&pRunTimeUsbSettings->scpiContext == context) {
        return StreamingInterface_USB;
    } else if (&pRunTimeServerData->client.scpiContext == context) {
        return StreamingInterface_WiFi;
    }

    // Default to USB if interface cannot be determined
    // Multi-interface streaming (All) is available but not used by default
    return StreamingInterface_USB;
}

/* #852: the OPER/QUES condition registers are written by TWO tasks.
 *
 * Every writer below is a SCPI command callback, and the SAME command table
 * serves both transports: app_USBDeviceTask (priority 7) and app_WifiTask
 * (priority 2) each run SCPI_Input() on their own context. Device state
 * (streaming, SD logging) is global, so the helpers deliberately fan out and
 * write BOTH contexts from whichever task observed the change.
 *
 * libscpi implements that write as a read-modify-write --
 * `SCPI_RegSetBits(ctx, n, bits)` is `SCPI_RegSet(ctx, n, SCPI_RegGet(ctx, n)
 * | bits)` (ieee488.c:247/256) -- and SCPI_RegSet then cascades
 * CONDition -> EVENt -> STB with a further RMW at each level. A preemption
 * between the get and the set therefore loses the other task's bit, and
 * STAT:OPER:COND? reports a state the device is not in, in either direction.
 * The reachable direction on this scheduler is WiFi-interrupted-by-USB: the
 * pri-2 WifiTask is mid-RMW when a USB SCPI command becomes runnable at
 * pri 7, USB completes a whole RMW, and the WifiTask then stores its stale
 * value over the top of it.
 *
 * A critical section is NOT the fix. SCPI_RegSet may call
 * `writeControl(context, SCPI_CTRL_SRQ, ...)` (ieee488.c:180), a transport
 * callback -- I/O under masked interrupts is worse than the race it removes.
 * A mutex has neither problem: interrupts stay enabled, and FreeRTOS mutexes
 * carry priority inheritance, so a pri-7 waiter lifts the pri-2 holder rather
 * than inverting behind it.
 *
 * Legal at every call site: all fifteen trace up to one of eight SCPI
 * command-table callbacks, so none is reachable from an ISR, from
 * _Streaming_Deferred_Interrupt_Task, or from streaming_Task -- streaming.c
 * has no call into the SCPI layer at all, it only exposes
 * Streaming_GetQuesBits() for this file to poll.
 *
 * Held region: register accesses, plus the SD/streaming state reads inside
 * SCPI_SyncOperSdBitLocked(). None of those takes this mutex or blocks, so
 * there is no lock cycle and no unbounded hold. The QUES side evaluates its
 * inputs before taking the lock (SCPI_ComputeQuesBits).
 *
 * NOT covered, deliberately (#866). libscpi's own writers that the command
 * table reaches DIRECTLY still RMW their own context's registers without this
 * lock, so a fan-out cascade into the FOREIGN context can still race one of
 * them on that context's own task. Two flavours, and the second is easy to
 * overlook:
 *
 *   - STB / ESR: SCPI_ErrorPush (~170 sites), *CLS, *ESR?, *OPC, *ESE, *SRE,
 *     the ENABle setters. Lowest impact -- STB's only consumer here is SRQ,
 *     and both transports' control callbacks are no-ops (UsbCdc.c
 *     SCPI_USB_Control, wifi_tcp_server.c SCPI_TCP_Control just return OK).
 *   - OPER / QUES EVENt: STATus:PRESet (SCPI_StatusPreset writes
 *     SCPI_REG_QUES <- 0, minimal.c:211) and *CLS (clears every group's event
 *     register, ieee488.c:266). Those are plain stores; the cascade's event
 *     step is an RMW, so a PRESet racing a sync on the other transport can
 *     have its clear silently undone. The wrappers below guard the event
 *     registers only on the paths THIS file owns.
 *
 * The CONDition registers are fully covered: SCPI_REG_OPERC and SCPI_REG_QUESC
 * have no writer anywhere outside the three helpers below.
 *
 * Closing either flavour means editing the SCPI command table's .callback
 * column or patching libscpi. Tracked in #866 rather than smuggled in here.
 */
static StaticSemaphore_t gScpiStatusMutexStorage;
static SemaphoreHandle_t gScpiStatusMutex = NULL;

void SCPI_StatusLock_Init(void) {
    /* Idempotent, and guarded exactly like SCPI_ResponseBuf_Init immediately
     * above. The scheduler IS already running by the time app_SystemInit
     * calls this -- it runs inside the priority-1 APP_FREERTOS_Tasks task --
     * but the intended callers (app_SystemInit, then each transport's
     * CreateSCPIContext) are sequential: the transport tasks are created
     * later in the same app_SystemInit body. The critical section costs a
     * few cycles once and catches a future concurrent caller. */
    taskENTER_CRITICAL();
    if (gScpiStatusMutex == NULL) {
        gScpiStatusMutex = xSemaphoreCreateMutexStatic(&gScpiStatusMutexStorage);
    }
    taskEXIT_CRITICAL();
}

/* Returns true when the lock is held and must be given back.
 *
 * A NULL handle means SCPI_StatusLock_Init() has not run. That cannot happen
 * for a real call site -- every one is a SCPI command callback, and no
 * command can dispatch before CreateSCPIContext() built the context it
 * dispatches on, which initialises the lock. The fall-through exists only for
 * a future misuse, and it performs the update UNLOCKED rather than skipping
 * it: an unprotected write may lose a bit (the pre-#852 behaviour), whereas a
 * skipped write leaves the register permanently wrong -- the #691 class of
 * bug, and strictly the worse of the two.
 *
 * portMAX_DELAY is deliberate rather than a bounded wait. With
 * INCLUDE_vTaskSuspend 1 (FreeRTOSConfig.h) it blocks indefinitely and the
 * take cannot report failure, which is the behaviour we want here: the
 * held region does no I/O, no allocation and no nested take, so it is
 * bounded by a handful of register writes, and configUSE_MUTEXES 1 gives
 * priority inheritance so a pri-2 holder is lifted rather than left behind
 * a pri-7 waiter. A timeout would only add a branch that reintroduces the
 * very race the lock removes, on a path that cannot reach it. */
static bool SCPI_StatusLock_Take(void) {
    if (gScpiStatusMutex == NULL) {
        return false;
    }
    return (xSemaphoreTake(gScpiStatusMutex, portMAX_DELAY) == pdTRUE);
}

static void SCPI_StatusLock_Give(bool held) {
    if (held) {
        xSemaphoreGive(gScpiStatusMutex);
    }
}

/**
 * Set or clear OPERC bits on both USB and WiFi SCPI contexts.
 * Device state (streaming, SD logging) is global, so both contexts
 * must reflect the same condition register values.
 *
 * The _Locked forms require the status lock to be held already; the plain
 * forms take it. The mutex is NOT recursive -- never call a plain form from
 * inside a locked region.
 */
static void SCPI_SetOperBitsLocked(scpi_reg_val_t bits) {
    UsbCdcData_t* usb = UsbCdc_GetSettings();
    if (usb) SCPI_RegSetBits(&usb->scpiContext, SCPI_REG_OPERC, bits);
    wifi_tcp_server_context_t* wifi = wifi_manager_GetTcpServerContext();
    if (wifi) SCPI_RegSetBits(&wifi->client.scpiContext, SCPI_REG_OPERC, bits);
}

static void SCPI_SetOperBits(scpi_reg_val_t bits) {
    const bool held = SCPI_StatusLock_Take();
    SCPI_SetOperBitsLocked(bits);
    SCPI_StatusLock_Give(held);
}

/** Clear OPERC bits on both USB and WiFi SCPI contexts. Lock held. */
static void SCPI_ClearOperBitsLocked(scpi_reg_val_t bits) {
    UsbCdcData_t* usb = UsbCdc_GetSettings();
    if (usb) SCPI_RegClearBits(&usb->scpiContext, SCPI_REG_OPERC, bits);
    wifi_tcp_server_context_t* wifi = wifi_manager_GetTcpServerContext();
    if (wifi) SCPI_RegClearBits(&wifi->client.scpiContext, SCPI_REG_OPERC, bits);
}

/** Clear OPERC bits on both USB and WiFi SCPI contexts. Takes the lock. */
static void SCPI_ClearOperBits(scpi_reg_val_t bits) {
    const bool held = SCPI_StatusLock_Take();
    SCPI_ClearOperBitsLocked(bits);
    SCPI_StatusLock_Give(held);
}

/**
 * Snapshot the device-global QUESC bits.
 *
 * Deliberately evaluated OUTSIDE the status lock: these are the only foreign
 * calls on the QUES sync path, and hoisting them keeps the held region to
 * register accesses. The value is a snapshot either way -- taking the lock
 * first would not make it any fresher.
 */
static scpi_reg_val_t SCPI_ComputeQuesBits(void) {
    uint32_t bits = Streaming_GetQuesBits();
    // The analog-limit bit (#670) is derived from the comparator latch state
    // rather than stored in gQuesBits: the trip ISR only touches its own latch,
    // and the condition persists until CONF:ADC:THREshold:CLEar (not stream stop).
    if (AdcThreshold_AnyLatched()) { bits |= QUES_ANALOG_LIMIT; }
    /* #814: also derived rather than stored. The streaming protobuf frames do
     * not carry device_status (the fast encoder emits only timestamp, analog,
     * digital and port-dir to keep the hot path small), and a mid-stream
     * SYST:SYSInfoPB? reply arrives buried in streaming frames -- so on this
     * platform the status word is not a practical carrier for a live signal.
     * The QUES condition register is: it is small, it is the register that
     * already means 'this measurement is suspect', and it is queryable at any
     * time with STAT:QUES:COND?. */
    if (Streaming_IsClipping()) { bits |= QUES_VOLT_CLIPPED; }
    /* #1592: derived too. Set from the first WINC reset for want of TX
     * buffers (WincZeroGrantResets) until STATS:CLEar: WiFi was dead for
     * seconds, and a client that saw its connection drop can tell why. */
    if (wifi_manager_GetWincZeroGrantResets() != 0U) { bits |= QUES_WINC_NO_BUFFERS; }
    /* Every QUES_* bit is <= bit 14, so the narrowing to scpi_reg_val_t
     * (uint16_t) cannot drop one. */
    return (scpi_reg_val_t)bits;
}

/**
 * Publish the QUESC bits computed by SCPI_ComputeQuesBits to both SCPI
 * contexts. Reached from SCPI_SyncQuesBits (the stop path and the stats
 * commands) and directly from the two QUES query wrappers, which hold the
 * lock across this write and their own read.
 *
 * Uses a single SCPI_RegSet (read-modify-write) instead of separate
 * clear+set to avoid a transient 0-state that would latch a spurious
 * 1->0 event in the QUES event register.
 *
 * Requires the status lock to be held (#852) -- that RMW is exactly the one
 * the lock exists to serialise.
 */
static void SCPI_SyncQuesBitsLocked(scpi_reg_val_t bits) {
    UsbCdcData_t* usb = UsbCdc_GetSettings();
    wifi_tcp_server_context_t* wifi = wifi_manager_GetTcpServerContext();
    // Replace streaming-related QUES bits in a single write to avoid
    // spurious event register transitions from a clear+set sequence.
    if (usb) {
        scpi_reg_val_t val = SCPI_RegGet(&usb->scpiContext, SCPI_REG_QUESC);
        val = (val & ~QUES_ALL_BITS) | bits;
        SCPI_RegSet(&usb->scpiContext, SCPI_REG_QUESC, val);
    }
    if (wifi) {
        scpi_reg_val_t val = SCPI_RegGet(&wifi->client.scpiContext, SCPI_REG_QUESC);
        val = (val & ~QUES_ALL_BITS) | bits;
        SCPI_RegSet(&wifi->client.scpiContext, SCPI_REG_QUESC, val);
    }
}

/** Compute the QUESC bits and publish them to both contexts under the lock. */
static void SCPI_SyncQuesBits(void) {
    const scpi_reg_val_t bits = SCPI_ComputeQuesBits();
    const bool held = SCPI_StatusLock_Take();
    SCPI_SyncQuesBitsLocked(bits);
    SCPI_StatusLock_Give(held);
}

/**
 * Triggers a board reset
 */
static scpi_result_t SCPI_Reset(scpi_t * context) {
    // Send notification that reset is occurring
    // This gives connected clients a chance to know what happened
    if (context->interface && context->interface->write) {
        const char* msg = "System reset initiated\r\n";
        context->interface->write(context, msg, strlen(msg));
    }
    
    // Ensure the message is sent before reset
    if (context->interface && context->interface->flush) {
        context->interface->flush(context);
    }
    
    // Reset the WINC chip via GPIO toggle BEFORE the PIC32 soft reset.
    // RCON_SoftwareReset() only resets the PIC32 — the WINC keeps running
    // with stale state and ends up out-of-sync with the freshly-booted
    // driver (#383). Firing DEINIT drives WDRV_WINC_Deinitialize +
    // wifi_manager_FixWincResetState (CHIP_EN/RESET_N GPIO toggle).
    //
    // Surface failure: if the event queue is uninitialized or saturated,
    // we'll proceed with the PIC32 reset even though the WINC won't have
    // been reset.  Better than wedging — the user's reboot still
    // happens, and the LOG_E gives them a breadcrumb.
    if (!wifi_manager_Deinit()) {
        LOG_E("SYST:REboot: wifi_manager_Deinit failed, WINC may not "
              "be reset before PIC32 reboot");
    }

    // Actively pump wifi_manager_ProcessStateNoTcpRx() during the 500 ms
    // settle — not just sleep.  Reason: TCP-SCPI dispatch runs on
    // app_WifiTask (post-#353), the same task that drains the WiFi event
    // queue.  A passive vTaskDelay there blocks the queue and DEINIT
    // never gets processed before RCON_SoftwareReset() reboots the chip.
    //
    // NoTcpRx variant skips the deferred TCP-rx drain so we don't
    // re-enter SCPI_Input() on the same scpiContext when *RST itself
    // arrived over TCP.
    {
        TickType_t start = xTaskGetTickCount();
        while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(500)) {
            wifi_manager_ProcessStateNoTcpRx();
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    // #1071: have the next boot restore the power state instead of coming
    // back in STANDBY with WiFi and the front end unpowered, for
    // SYSTem:REboot only. *RST shares this callback but keeps the boot it
    // always had: IEEE 488.2 defines *RST as a known state independent of the
    // device's past-use history, and #1071 asks only for SYSTem:REboot.
    // SCPI_IsCmd is libscpi's test for a callback bound to several patterns.
    // It checks the table entry the parser matched, so the client's spelling
    // does not matter, and if the pattern ever stopped matching, the reboot
    // would fail safe to the pre-#1071 STANDBY boot.
    const bool restorePower = SCPI_IsCmd(context, "SYSTem:REboot");

    // Allow time for message transmission and any pending operations
    vTaskDelay(100 / portTICK_PERIOD_MS);

    // #1071 (Qodo /agentic_review finding on PR #1081): snapshot the power
    // state and reset as one step. Every writer of requestedPowerState and
    // powerState is task code (Button_Tasks, the power state machine, a SCPI
    // callback on the other transport), and this critical section stops the
    // scheduler switching to any of them, so no power request can land
    // between the snapshot and the reset. Armed any earlier (the original
    // #1071 placement), a power-down posted in that gap was replaced on the
    // next boot by the power-up it followed. Power_ArmRebootRestore() ends
    // with a SYNC, so its stores are in SRAM before the reset — the settle
    // delay above no longer sits between the stores and the reset.
    // RCON_SoftwareReset() disables interrupts itself and never returns; the
    // exit below is only for the unreachable fallback.
    taskENTER_CRITICAL();
    if (restorePower) {
        Power_ArmRebootRestore();
    }
    RCON_SoftwareReset();
    taskEXIT_CRITICAL();

    // If we get here, the reset didn't work
    SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
    return SCPI_RES_ERR;
}

/**
 * Placeholder for un-implemented SCPI commands.
 *
 * These stay registered rather than being deleted: SCPI_Help enumerates them under
 * its "Not Implemented:" heading, which is how a caller discovers that a command is
 * planned-but-absent rather than simply unknown. Deleting them would answer -113
 * ("Undefined header") for free, but would also delete that record.
 *
 * @param context The SCPI context
 * @return always SCPI_RES_ERR
 */
static scpi_result_t SCPI_NotImplemented(scpi_t * context) {
    /* Safe to dereference: libscpi reaches this callback THROUGH param_list.cmd
     * (processCommand, parser.c), so it cannot be NULL here. */
    LOG_E("SCPI: '%s' is registered but not implemented",
          context->param_list.cmd->pattern);

    /* Pushed explicitly rather than left to parser.c's default. Pushing sets
     * cmd_error (error.c), and parser.c only supplies its own -200 when that flag
     * is clear -- so the queue still holds exactly one -200, unchanged for callers.
     *
     * What changes is that the explanation no longer goes out on the wire. The old
     * body wrote a bare "Not Implemented!" onto the interface, which is neither a
     * SCPI response nor terminated, so it ran straight into the transport's own
     * error line and a client read "Not Implemented!**ERROR: -200, ...". Per the
     * project rule, an error travels as a code and is explained via SYST:LOG?,
     * never as data in the response stream. */
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return SCPI_RES_ERR;
}

/**
 * Prints a list of available commands
 * (Forward declared so it can reference scpi_commands)
 * @param context The SCPI context
 * @return SCPI_RES_OK
 */
scpi_result_t SCPI_Help(scpi_t* context);

/**
 * SCPI Callback: Clears the settings saved in memory, but does not overwrite the current in-memory values
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */

// #347: Shared SCPI response scratch buffer. Any SCPI callback needing
// ≥256 B of scratch should use this instead of a stack local — keeps
// WifiTask's 1024-word stack safe on the TCP path (see SCPI_ResponseBuf_Take
// docs and issue #347 for the underlying stack-overflow story).
// Statically allocated mutex (configSUPPORT_STATIC_ALLOCATION=1) so there's
// no heap-allocation failure path.
_Static_assert(SCPI_RESPONSE_BUF_SIZE >= DaqifiOutMessage_size,
               "SCPI_RESPONSE_BUF_SIZE must hold the largest SCPI response");
/* Aligned to 8 bytes so callers can safely cast the pointer to any
 * scratch struct (e.g. DaqifiSettings, which contains uint32_t /
 * uint64_t fields).  PIC32MZ MIPS32 traps unaligned word accesses. */
static uint8_t gScpiRespBuf[SCPI_RESPONSE_BUF_SIZE] __attribute__((aligned(8)));
static StaticSemaphore_t gScpiRespMutexStorage;
static SemaphoreHandle_t gScpiRespMutex = NULL;

void SCPI_ResponseBuf_Init(void) {
    // Idempotent: if SCPI_ResponseBuf_Init is called more than once (e.g.
    // directly from app boot AND implicitly from the first CreateSCPIContext),
    // the second call is a no-op.
    //
    // The check-and-create pair is guarded by a critical section. Today's
    // first call is direct from app_SystemInit; each transport's later,
    // idempotent re-call (via CreateSCPIContext) finds the mutex already
    // created, because app_SystemInit runs to completion, sequentially,
    // before app_TasksCreate() spawns the USB/WiFi tasks that make those
    // calls (see SCPI_InitIdentification()'s comment for the same ordering
    // argument). The scheduler is already running throughout this:
    // app_SystemInit executes inside the priority-1 APP_FREERTOS_Tasks boot
    // task, not before vTaskStartScheduler(). taskENTER_CRITICAL is not a
    // no-op either way -- vTaskEnterCritical() disables interrupts
    // unconditionally; it's vTaskExitCritical() that only re-enables them
    // once the scheduler is running (see UserEdge.c's edge_IpcGuardEnter()
    // comment for the same FreeRTOS detail). So this is an ordinary, working
    // critical section, and the guard catches any future misuse where
    // SCPI_ResponseBuf_Init is invoked genuinely concurrently.
    taskENTER_CRITICAL();
    if (gScpiRespMutex == NULL) {
        gScpiRespMutex = xSemaphoreCreateMutexStatic(&gScpiRespMutexStorage);
    }
    taskEXIT_CRITICAL();
}

void SCPI_InitIdentification(void) {
    // #441 Qodo finding: CreateSCPIContext is called from both
    // UsbCdc_Initialize (USB task) and wifi_tcp_server_Initialize (WiFi
    // task) — concurrent snprintf() into shared gIdn* buffers would race
    // and libscpi stores the raw pointers, so corruption would persist in
    // the *IDN? response.  We avoid that race by populating the strings
    // sequentially in app_SystemInit, AFTER InitBoardConfig sets the
    // silicon serial AND BEFORE any of those transport tasks are created
    // (their xTaskCreate calls happen later in the same app_SystemInit
    // body).  The scheduler is technically running by this point — we're
    // inside the priority-1 APP_FREERTOS_Tasks boot task — but no higher-
    // priority task has reached CreateSCPIContext yet because none have
    // been created.
    const tBoardConfig* pBoardConfig = BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    if (pBoardConfig != NULL) {
        snprintf(gIdnModel, sizeof(gIdnModel), "Nq%d", pBoardConfig->BoardVariant);
        // SCPI 1999.0 §10.14.1 requires a real per-unit identifier.  Use the
        // silicon serial (DEVSN1:DEVSN0) the rest of the firmware already
        // exposes via SYST:SN? and the streaming CSV metadata header.
        snprintf(gIdnSerial, sizeof(gIdnSerial), "%016llX",
                 (unsigned long long)pBoardConfig->boardSerialNumber);
    }
    // pBoardConfig == NULL leaves the file-scope defaults ("Nq?", "0") in
    // place — same fallback as before, but now no concurrent-write hazard.
}

uint8_t* SCPI_ResponseBuf_Take(void) {
    // gScpiRespMutex is NULL only if SCPI_ResponseBuf_Init() was not called
    // before any SCPI dispatch — that would be a programming error. Defensive
    // NULL return keeps the device alive (caller returns SCPI_RES_ERR) rather
    // than dereferencing a NULL handle.
    if (gScpiRespMutex == NULL) {
        return NULL;
    }
    if (xSemaphoreTake(gScpiRespMutex, portMAX_DELAY) != pdTRUE) {
        return NULL;
    }
    return gScpiRespBuf;
}

/* #943: bounded-wait variant of SCPI_ResponseBuf_Take, added for
 * SYST:STOR:SD:BENCHmark's per-chunk take. That callback takes and gives the
 * shared buffer once per 512 B chunk (#347 / #350) so other SCPI callbacks can
 * interleave; with an unbounded take there, the callback had no deadline of
 * its own, which is half of what #943 is about.
 *
 * Deliberately a SEPARATE function rather than a timeout parameter added to
 * SCPI_ResponseBuf_Take. Every other call site is a short one-shot info /
 * help / settings / LAN callback for which "block until the buffer is free"
 * is the correct behaviour, and none of them has an error path that a
 * spurious timeout should start exercising. Adding a variant leaves all of
 * them byte-for-byte unchanged.
 *
 * Returns NULL both when the mutex does not exist and when the wait expires,
 * so a caller's existing NULL branch covers both. Nothing needs to tell them
 * apart today; a caller that did would have to test gScpiRespMutex itself.
 *
 * Pairing is the same as SCPI_ResponseBuf_Take: a non-NULL return MUST be
 * matched by exactly one SCPI_ResponseBuf_Give, a NULL return by none.
 *
 * timeoutMs == 0 polls. pdMS_TO_TICKS truncates, so any value below one tick
 * period (1 ms at configTICK_RATE_HZ 1000) also degenerates to a poll --
 * callers wanting a real wait must pass at least 1 ms.
 */
uint8_t* SCPI_ResponseBuf_TakeTimeout(uint32_t timeoutMs) {
    if (gScpiRespMutex == NULL) {
        return NULL;
    }
    if (xSemaphoreTake(gScpiRespMutex, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
        return NULL;
    }
    return gScpiRespBuf;
}

/* #1787: the give alone does not hand the buffer to a task waiting for it.
 * A waiter raises the holder to its own priority (inheritance), and FreeRTOS
 * lowers the holder again only once it holds NO mutex
 * (FreeRTOS_tasks.c xTaskPriorityDisinherit: "Only disinherit if no other
 * mutexes are held"). WifiTask runs every TCP command inside
 * gProcessStateMutex (wifi_manager.c wifi_manager_ProcessStateImpl, taken
 * before wifi_tcp_server_ProcessReceivedBuff and given after it), so after a
 * USB wait it stays at USB's priority 7 through the give. The woken USB task
 * is then only EQUAL, not higher, so the give does not switch to it, and the
 * next queued TCP command takes the buffer again in the same tick. On
 * hardware that starved a USB query for 30.7 s while ~31 queued TCP commands
 * of ~1 s each took the buffer one after another.
 *
 * taskYIELD() lets a ready task of equal priority run first; it runs before
 * the yielding task resumes and takes the buffer. With no waiter it returns
 * at once. Never called from a critical section or an ISR (SCPI callbacks
 * only, on the USB and WiFi tasks). */
void SCPI_ResponseBuf_Give(void) {
    if (gScpiRespMutex != NULL) {
        xSemaphoreGive(gScpiRespMutex);
        taskYIELD();
    }
}

/* fw#1635: the #1353 gate's refusal, for the two STREAM_OK callbacks that gate
 * part of their own input (SCPI_SysInfoGet, SCPI_SetEcho): the same -221, the
 * same MidStreamRefusals count and the same one-shot log line as
 * SCPI_DispatchEnter's, so the client sees no difference. DispatchEnter keeps
 * its own copy because the host tests compile it extracted on its own.
 * Pushing the error sets cmd_error, so processCommand adds no -108. */
static void SCPI_RefuseMidStream(scpi_t * context) {
    Streaming_NoteMidStreamRefusal();
    LOG_E_SESSION(LOG_SESSION_MIDSTREAM_REFUSED,
                  "%.40s refused: not allowed mid-stream (stop first)",
                  context->param_list.cmd->pattern);
    SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);
}

static scpi_result_t SCPI_SysInfoGet(scpi_t * context) {
    int param1;
    tBoardData * pBoardData = BoardData_Get(BOARDDATA_ALL_DATA, 0);
    bool counted = false;

    /* fw#1635: STREAM_OK so a client can discover a board that is recording,
     * over a transport that does NOT carry the stream. On the one that does,
     * the binary reply would be followed by libscpi's CRLF (the #1403 framing
     * gate lets it through after a payload), and a protobuf reader there would
     * take 0x0D as the next frame's length. So it is refused there exactly as
     * an untagged row is -- and also while another task is starting a session
     * whose interface is not settled yet (the error-echo predicate's rule).
     * When it does pass, the write is counted in flight when the predicate
     * says so, so a START cannot arm this transport underneath it. */
    const bool mayWrite = (SCPI_GetInterface(context) == StreamingInterface_WiFi)
            ? Streaming_BeginWifiErrorEcho(&counted)
            : Streaming_BeginUsbErrorEcho(&counted);
    if (!mayWrite) {
        SCPI_RefuseMidStream(context);
        return SCPI_RES_ERR;
    }

    // #876: an unparseable argument rejects; absent means the default (0).
    param1 = 0;
    if (SCPI_OptionalParamInt32(context, &param1) == SCPI_OPT_BAD) {
        if (counted) {
            Streaming_ExitGatedCommand();
        }
        return SCPI_RES_ERR;
    }

    uint8_t* buf = SCPI_ResponseBuf_Take();
    if (buf == NULL) {
        if (counted) {
            Streaming_ExitGatedCommand();
        }
        return SCPI_RES_ERR;
    }

    size_t count = Nanopb_Encode(
            pBoardData,
            (const NanopbFlagsArray *) &fields_info,
            buf, DaqifiOutMessage_size);
    scpi_result_t result = SCPI_RES_OK;
    if (count < 1) {
        result = SCPI_RES_ERR;
    } else {
        /* #1413: binary, so its last byte says nothing about the line. */
        (void) SCPI_WriteBinary(context, buf, count);
    }

    SCPI_ResponseBuf_Give();
    if (counted) {
        Streaming_ExitGatedCommand();
    }
    return result;
}


/* #1689 (PR #1715 audit r1, finding 0): what a callback returns when its
 * reply may have come back short. A short reply is an error (SCPI_RES_ERR, and
 * libscpi queues -200) -- unless it is the #1689 cut, which has already queued
 * its one -400 for the message, or, for a TCP client that has left, has
 * deliberately queued nothing (SCPI_ReplyCut). Used by every callback that
 * turns a short write into an error: SYST:LOG?, SYSTem:INFo? text, HELP,
 * SYST:LOG:CMDH? and both SYST:LOG:LEV writers.
 *
 * PR #1715 audit r5: an incomplete reply after a cut is a LOSS. The callback
 * abandons the rest of its reply, so a -400 still only owed (the cut write
 * was a bare line end, SYSTem:INFo?'s "\r\n" after an open line) falls due
 * here: nothing later in the message would ever be offered to show the
 * loss, and the message's own line end would otherwise settle it as whole.
 * A callback whose cut bare line end was in fact its last write also
 * reports a -400 -- the loud side of an ambiguity it cannot resolve. */
static scpi_result_t SCPI_ShortReplyResult(scpi_t * context, bool complete) {
    if (!complete && context->reply_cut) {
        SCPI_ReplyCutLoss(context);
    }
    return (complete || context->reply_cut) ? SCPI_RES_OK : SCPI_RES_ERR;
}

/* #947: total budget SCPI_SysInfoTextGet may spend INSIDE its hold of the
 * shared SCPI response buffer. See SysInfoText_Write below for the derivation
 * and for why a budget exists at all on top of the short-write check. */
#define SCPI_SYSINFO_WRITE_BUDGET_MS    2000U

/* #947: one guarded transport write for SCPI_SysInfoTextGet.
 *
 * THE BUG. SCPI_SysInfoTextGet holds gScpiRespMutex (the single shared 2048 B
 * SCPI response scratch, #347) from one take at entry to one give at exit, and
 * emits its reply as ~90 separate interface->write calls in between (37 written
 * out in the source, plus one or two per enabled ADC channel and one per DIO
 * bit). On BOTH transports interface->write is SCPI_WriteWithRetry
 * (SCPI_USB_Write / SCPI_TCP_Write), which against a host that has stopped
 * reading spins SCPI_WRITE_MAX_RETRIES(200) x SCPI_WRITE_RETRY_DELAY_MS(5)
 * ~= 1 s before giving up and returning short. That bound is PER CALL, and
 * every return value here was discarded -- so a stalled host bought ~90
 * consecutive 1 s waits, ~90 s of held mutex, and every other SCPI callback on
 * EITHER transport (the 16 OTHER SCPI_ResponseBuf_Take/TakeTimeout sites
 * across SCPIInterface.c, SCPILAN.c and SCPIStorageSD.c) queued behind it for
 * the same ~90 s.
 *
 * THE FIX, in two parts, both enforced here so no call site can forget one:
 *   1. Short write => abort. SCPI_WriteWithRetry leaves its loop only on
 *      completion or on exhausting the retry count, so a short return means the
 *      full ~1 s budget was already spent and the transport is not draining.
 *      Continuing to the next section would buy another ~1 s for bytes that are
 *      equally undeliverable. Abort instead: worst case becomes ONE retry
 *      budget, not ninety.
 *   2. Cumulative deadline. (1) alone does not actually bound the hold: a write
 *      that COMPLETES on its last allowed retry returns full length and never
 *      trips it, so a transport draining at exactly the trickle rate that lets
 *      each write finish just inside its ~1 s budget still reaches ~90 s with
 *      (1) in place. A host that drains normally spends microseconds per write
 *      here (the write
 *      is a memcpy into the transport's multi-kilobyte circular buffer), so
 *      SCPI_SYSINFO_WRITE_BUDGET_MS is three orders of magnitude above the
 *      healthy cost and cannot fire on a healthy host. The check is BEFORE the
 *      write, so the true worst-case hold is budget + one retry budget ~= 3 s.
 *
 * startTick is sampled AFTER the take, so this budget bounds the HOLD only and
 * the (unbounded, portMAX_DELAY) wait for the buffer spends none of it. That is
 * deliberately the opposite of #943's SD:BENCHmark deadline, which is sampled
 * before its take because there the wait and the write are two stages of one
 * per-chunk progress deadline. Here the wait is somebody else's hold, and
 * charging it to this callback's budget would make SYSTem:INFo? abort for a
 * reason that has nothing to do with its own transport.
 *
 * REJECTED: the shape #947 also offered, "take, snprintf into the shared
 * buffer, GIVE, then write". It is unsafe as stated. SCPI_WriteWithRetry
 * re-reads `data` on every retry -- writeFn(data + written, len - written) --
 * across vTaskDelay sleeps. With the mutex already given back, a peer SCPI
 * callback on the other transport takes gScpiRespBuf and snprintf's over it
 * while this write is still mid-retry, so the tail of our reply goes out as
 * somebody else's bytes: real torn output, on the wire, replacing a latency
 * problem with a correctness one. Making it safe needs a private per-chunk copy
 * of every section, which is exactly the response-sized stack allocation the
 * shared buffer exists to prevent (#347 -- app_WifiTask has ~2.9 KB of
 * headroom). Keeping the single take/give pair and shrinking what happens
 * between them costs nothing and moves no lock.
 *
 * Byte-for-byte unchanged against a healthy host: every write completes first
 * try, neither guard fires, and the same bytes go out in the same order.
 *
 * @return true if the whole of [data, data+len) reached the transport.
 */
static bool SysInfoText_Write(scpi_t * context, TickType_t startTick,
                              const char * data, size_t len) {
    /* Unsigned tick subtraction, so this is correct across the 32-bit
     * xTaskGetTickCount wrap (same idiom as the stale-rail age below). */
    if ((xTaskGetTickCount() - startTick) >=
            pdMS_TO_TICKS(SCPI_SYSINFO_WRITE_BUDGET_MS)) {
        return false;
    }
    return (context->interface->write(context, data, len) == len);
}

/* Capture-by-name on `context` and `startTick`, which every call site has in
 * scope, so each of the ~37 source-level writes stays a single legible line
 * instead of a three-line if/goto. #undef'd immediately after the function so
 * it cannot leak into an unrelated callback that has no such deadline. */
#define SYSINFO_WRITE_OR_ABORT(d, l)                                          \
    do {                                                                      \
        if (!SysInfoText_Write(context, startTick, (d), (l))) {               \
            goto __stalled_exit;                                              \
        }                                                                     \
    } while (0)

/**
 * SCPI Callback: Returns system information in human-readable text format
 * @return SCPI_RES_OK on success
 */
static scpi_result_t SCPI_SysInfoTextGet(scpi_t * context) {
    const tBoardConfig* pBoardConfig = BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    tBoardData * pBoardData = BoardData_Get(BOARDDATA_ALL_DATA, 0);
    wifi_manager_settings_t * pWifiSettings = BoardData_Get(BOARDDATA_WIFI_SETTINGS, 0);
    AInRuntimeArray * pAInConfig = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);
    DIORuntimeArray * pDIOConfig = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_CHANNELS);

    // Check for NULL pointers to prevent crashes (before taking the shared
    // buffer so we don't need to release it on this early return).
    if (!pBoardData || !pBoardConfig) {
        const char* err = !pBoardData ? "ERROR: BoardData not available\r\n"
                                      : "ERROR: BoardConfig not available\r\n";
        context->interface->write(context, err, strlen(err));
        return SCPI_RES_ERR;
    }

    // #347: use shared SCPI response scratch buffer (was stack-local char[256]).
    char* buffer = (char*)SCPI_ResponseBuf_Take();
    if (buffer == NULL) {
        return SCPI_RES_ERR;
    }

    /* #947: start the held-mutex budget HERE, after the take — see
     * SysInfoText_Write. Every write below goes through SYSINFO_WRITE_OR_ABORT,
     * which jumps to __stalled_exit on the first write the transport cannot
     * take; nothing in this function may call context->interface->write
     * directly once the buffer is held. */
    TickType_t startTick = xTaskGetTickCount();

    // Header with device identification
    snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "=== DAQiFi Nyquist%d | HW:%s FW:%s ===\r\n",
        pBoardConfig->BoardVariant, pBoardConfig->boardHardwareRev, pBoardConfig->boardFirmwareRev);
    SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
    
    // Network Section
    const char* netHeader = "[Network]\r\n";
    SYSINFO_WRITE_OR_ABORT(netHeader, strlen(netHeader));
    
    // WiFi status - check actual driver state
    wifi_status_t wifiStatus = wifi_manager_GetWiFiStatus();
    
    if ((wifiStatus == WIFI_STATUS_CONNECTED || wifiStatus == WIFI_STATUS_DISCONNECTED) && pWifiSettings) {
        // WiFi is enabled - show configuration regardless of connection status
        char ipStr[16];
        snprintf(ipStr, sizeof(ipStr), "%d.%d.%d.%d", 
            (uint8_t)(pWifiSettings->ipAddr.Val & 0xFF),
            (uint8_t)((pWifiSettings->ipAddr.Val >> 8) & 0xFF),
            (uint8_t)((pWifiSettings->ipAddr.Val >> 16) & 0xFF),
            (uint8_t)((pWifiSettings->ipAddr.Val >> 24) & 0xFF));
        
        char nameBuf[WIFI_MANAGER_REPORTED_NAME_LEN];  // #1351
        snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  2.4GHz: On | Mode: %s | SSID: %s\r\n", 
            pWifiSettings->networkMode == WIFI_MANAGER_NETWORK_MODE_AP ? "AP" : "STA",
            wifi_manager_ReportedName(pWifiSettings->ssid, nameBuf, sizeof(nameBuf)));
        SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
        
        snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  IP: %s | Port: %d | Security: %s\r\n", 
            ipStr, pWifiSettings->tcpPort,
            pWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_OPEN ? "Open" : "WPA");
        SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
    } else {
        const char* wifiOff = "  2.4GHz: Off\r\n";
        SYSINFO_WRITE_OR_ABORT(wifiOff, strlen(wifiOff));
    }
    
    // Connectivity Section
    const char* connHeader = "[Connectivity]\r\n";
    SYSINFO_WRITE_OR_ABORT(connHeader, strlen(connHeader));
    bool hasUSBPower = (pBoardData->PowerData.externalPowerSource == USB_100MA_EXT_POWER ||
                        pBoardData->PowerData.externalPowerSource == USB_500MA_EXT_POWER);
    bool vbusDetected = UsbCdc_IsVbusDetected();
    /* Read VBUS level directly from USB hardware register */
    USBHS_VBUS_LEVEL vbusLevel = PLIB_USBHS_VBUSLevelGet(USBHS_ID_0);
    const char* vbusLevelStr = "Unknown";
    switch (vbusLevel) {
        case USBHS_VBUS_SESSION_END: vbusLevelStr = "None"; break;
        case USBHS_VBUS_BELOW_AVALID: vbusLevelStr = "Low"; break;
        case USBHS_VBUS_BELOW_VBUSVALID: vbusLevelStr = "Medium"; break;
        case USBHS_VBUS_VALID: vbusLevelStr = "Valid"; break;
        default: break;
    }
    snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  USB: %s | WiFi: %s | Ext power: %s | VBUS: %s (HW: %s)\r\n",
        hasUSBPower ? "Connected" : "Disconnected",
        wifiStatus == WIFI_STATUS_CONNECTED ? "Connected" :
        (wifiStatus == WIFI_STATUS_DISCONNECTED ? "Disconnected" : "Disabled"),
        pBoardData->PowerData.externalPowerSource != NO_EXT_POWER ? "Present" : "None",
        vbusDetected ? "Yes" : "No",
        vbusLevelStr);
    SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
    
    // Power Section
    const char* powHeader = "[Power]\r\n";
    SYSINFO_WRITE_OR_ABORT(powHeader, strlen(powHeader));
    const char* powerState = "Unknown";
    switch(pBoardData->PowerData.powerState) {
        case POWERED_UP: powerState = "Run"; break;
        case POWERED_UP_EXT_DOWN: powerState = "Partial"; break;
        case STANDBY: powerState = "Standby"; break;
        default: powerState = "Unknown"; break;
    }
    
    // Only show shutdown status if a shutdown is actually requested
    const char* shutdownStatus = "";
    if (pBoardData->PowerData.requestedPowerState == DO_POWER_DOWN) {
        shutdownStatus = pBoardData->PowerData.shutdownNotified ? " | Shutdown: Ready" : " | Shutdown: Pending";
    }
    
    snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  State: %s (%d) | USB: %s%s\r\n", 
        powerState,
        pBoardData->PowerData.powerState,
        pBoardData->PowerData.USBSleep ? "Sleep" : "Active",
        shutdownStatus);
    SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
    
    // Display battery info appropriately based on monitoring state
    if (pBoardData->PowerData.powerState == STANDBY) {
        // Battery monitoring inactive in STANDBY - but BQ24297 still reports charge status
        const char* chargeStatus = "Off";
        if (pBoardData->PowerData.BQ24297Data.status.otg) {
            chargeStatus = "OTG";
        } else if (pBoardData->PowerData.BQ24297Data.status.chgEn) {
            // Charge enabled, check actual status
            switch(pBoardData->PowerData.BQ24297Data.status.chgStat) {
                case 0: chargeStatus = "Off"; break;      // No charge
                case 1: chargeStatus = "Pre"; break;      // Precharge
                case 2: chargeStatus = "Fast"; break;     // Fast charge
                case 3: chargeStatus = "Done"; break;     // Charge complete
                default: chargeStatus = "?"; break;
            }
        }
        snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  Battery: -- (--) [--] | Charging: %s\r\n", chargeStatus);
    } else {
        // Battery monitoring active - show actual values
        const char* chargeStatus = "Off";
        if (pBoardData->PowerData.BQ24297Data.status.otg) {
            chargeStatus = "OTG";
        } else if (pBoardData->PowerData.BQ24297Data.status.chgEn) {
            // Charge enabled, check actual status
            switch(pBoardData->PowerData.BQ24297Data.status.chgStat) {
                case 0: chargeStatus = "Off"; break;      // No charge
                case 1: chargeStatus = "Pre"; break;      // Precharge
                case 2: chargeStatus = "Fast"; break;     // Fast charge
                case 3: chargeStatus = "Done"; break;     // Charge complete
                default: chargeStatus = "?"; break;
            }
        }
        snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  Battery: %.2fV (%d%%) %s | Charging: %s\r\n", 
            pBoardData->PowerData.battVoltage, 
            pBoardData->PowerData.chargePct,
            pBoardData->PowerData.battLow ? "[Low]" : "[Ok]",
            chargeStatus);
    }
    SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
    
    // Status Section
    const char* statHeader = "[Status]\r\n";
    SYSINFO_WRITE_OR_ABORT(statHeader, strlen(statHeader));
    
    // Channel status - separate user and internal ADCs by channel ID
    // User channels have IDs 0-15, internal monitoring channels have IDs >= 248
    int userAdcEnabled = 0, internalAdcEnabled = 0, dioInputs = 0;
    int userAdcTotal = 0, internalAdcTotal = 0;

    const tBoardConfig* pBoardConfigForAdc = BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    const AInArray* pBoardConfigAInChannels = pBoardConfigForAdc ? &pBoardConfigForAdc->AInChannels : NULL;

    if (pAInConfig && pBoardConfigAInChannels) {
        for (int i = 0; i < pAInConfig->Size; i++) {
            // Check channel ID from board config
            uint8_t channelId = pBoardConfigAInChannels->Data[i].DaqifiAdcChannelId;

            if (channelId >= ADC_CHANNEL_3_3V) {
                // Internal monitoring channel (ID >= 248)
                // Exclude temperature sensor (doesn't work per silicon errata)
                if (channelId != ADC_CHANNEL_TEMP) {
                    internalAdcTotal++;
                    if (pAInConfig->Data[i].IsEnabled) {
                        internalAdcEnabled++;
                    }
                }
            } else {
                // User ADC channel (ID 0-15 for NQ1, 0-7 for NQ3)
                userAdcTotal++;
                if (pAInConfig->Data[i].IsEnabled) {
                    userAdcEnabled++;
                }
            }
        }
    }
    
    if (pDIOConfig) {
        for (int i = 0; i < pDIOConfig->Size; i++) {
            if (pDIOConfig->Data[i].IsInput) dioInputs++;
        }
    }
    
    // Display separated ADC counts
    snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  User ADC: %d/%d | Internal ADC: %d/%d | DIO: %d/%d inputs\r\n", 
        userAdcEnabled, userAdcTotal,
        internalAdcEnabled, internalAdcTotal,
        dioInputs, pDIOConfig ? (int)pDIOConfig->Size : 0);
    SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
    
    // Show which specific user ADC channels are enabled
    if (userAdcEnabled > 0 && pAInConfig && pBoardConfigAInChannels) {
        SYSINFO_WRITE_OR_ABORT("  Enabled user ch: ", 19);
        bool first = true;
        for (int i = 0; i < pAInConfig->Size; i++) {
            uint8_t channelId = pBoardConfigAInChannels->Data[i].DaqifiAdcChannelId;
            // Only show user channels (ID < 248, not internal monitoring)
            if (channelId < ADC_CHANNEL_3_3V && pAInConfig->Data[i].IsEnabled) {
                /* Braced deliberately: SYSINFO_WRITE_OR_ABORT can transfer
                 * control, which must not hide inside a braceless if. */
                if (!first) {
                    SYSINFO_WRITE_OR_ABORT(",", 1);
                }
                snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "%d", channelId);
                SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
                first = false;
            }
        }
        SYSINFO_WRITE_OR_ABORT("\r\n", 2);
    }
    
    // DIO pin states
    if (pDIOConfig && pDIOConfig->Size > 0) {
        // Read current DIO states including both inputs and outputs
        DIOSample sample;
        uint32_t channelMask = 0xFFFF; // Read all 16 channels
        
        if (DIO_ReadSampleByMask(&sample, channelMask)) {
            // Debug: show raw value
            snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  DIO raw: %u (0x%04X)\r\n", sample.Values, sample.Values);
            SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
            
            SYSINFO_WRITE_OR_ABORT("  DIO state: ", 13);
            // Display the state of each pin
            for (int i = 0; i < pDIOConfig->Size && i < 16; i++) {
                if (i == 8) {
                    SYSINFO_WRITE_OR_ABORT(" ", 1); // Space between bytes
                }
                SYSINFO_WRITE_OR_ABORT((sample.Values & (1 << i)) ? "1" : "0", 1);
            }
            SYSINFO_WRITE_OR_ABORT("\r\n", 2);
        }
    }
    
    // Get streaming configuration
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
        BOARDRUNTIME_STREAMING_CONFIGURATION);
    
    // Streaming and sampling - cannot be active in STANDBY
    bool canStream = (pBoardData->PowerData.powerState != STANDBY);
    snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  Streaming: %s\r\n",
        (canStream && pRunTimeStreamConfig && pRunTimeStreamConfig->IsEnabled) ? "Active" : 
        (!canStream ? "Disabled" : "Idle"));
    SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
    
    // Battery Diagnostics Section
    const char* battDiagHeader = "\r\n[Battery Diagnostics]\r\n";
    SYSINFO_WRITE_OR_ABORT(battDiagHeader, strlen(battDiagHeader));
    
    // Battery voltage and charge from ADC
    if (pBoardData->PowerData.powerState == STANDBY) {
        // Battery monitoring inactive in STANDBY
        const char* adcInactive = "  ADC: -- | --\r\n";
        SYSINFO_WRITE_OR_ABORT(adcInactive, strlen(adcInactive));
    } else {
        snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  ADC: %d%% | %.2fV\r\n",
            pBoardData->PowerData.chargePct,
            pBoardData->PowerData.battVoltage);
        SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
    }
    
    // BQ24297 status - get fresh data
    tBQ24297Data * pBQ24297Data = &pBoardData->PowerData.BQ24297Data;
    if (pBQ24297Data->initComplete) {
        // UpdateBatteryStatus (not bare UpdateStatus) so batPresent is
        // recomputed live, not the boot-time value (stale-global audit).
        BQ24297_UpdateBatteryStatus();
        
        // Battery detection and charging
        const char* chgStatStr[] = {"Not Charging", "Pre-charge", "Fast Charge", "Charge Done"};
        snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  BQ24297: Battery %s | Charging: %s\r\n",
            pBQ24297Data->status.batPresent ? "Present" : "Not Present",
            (pBQ24297Data->status.chgStat < 4) ? chgStatStr[pBQ24297Data->status.chgStat] : "Unknown");
        SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
        
        // Power conditions with clear explanations
        snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  vsysStat: %d (Battery >3.0V: %s) | pgStat: %d (Ext power: %s)\r\n",
            pBQ24297Data->status.vsysStat,
            pBQ24297Data->status.vsysStat ? "No" : "Yes",
            pBQ24297Data->status.pgStat,
            pBQ24297Data->status.pgStat ? "Yes" : "No");
        SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
        
        // NTC and current limit
        const char* ntcStr[] = {"Ok", "Hot", "Cold (Battery disconnected?)", "Hot/Cold"};
        const char* iLimStr[] = {"100mA", "150mA", "500mA", "900mA", "1A", "1.5A", "2A", "3A"};
        
        // Read OTG GPIO pin state for debugging
        bool otgGpioState = BATT_MAN_OTG_Get();
        
        snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  NTC: %s | Current limit: %s | OTG: %s (GPIO: %s)\r\n",
            (pBQ24297Data->status.ntcFault < 4) ? ntcStr[pBQ24297Data->status.ntcFault] : "Fault",
            (pBQ24297Data->status.inLim < 8) ? iLimStr[pBQ24297Data->status.inLim] : "Unknown",
            pBQ24297Data->status.otg ? "On" : "Off",
            otgGpioState ? "High" : "Low");
        SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
        
        // Read REG01 and REG07 for detailed status
        uint8_t reg01 = 0, reg07 = 0;
        bool reg01Ok = BQ24297_Read_I2C(0x01, &reg01);
        bool reg07Ok = BQ24297_Read_I2C(0x07, &reg07);

        // BATFET status (REG07 bit 5: 0=enabled, 1=disabled)
        bool batfetEnabled = reg07Ok && !(reg07 & 0x20);

        // REG01 breakdown: [7:6]=watchdog, [5]=OTG, [4]=CHG_CONFIG, [3:1]=SYS_MIN, [0]=reserved
        if (reg01Ok && reg07Ok) {
            snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  BATFET: %s | REG01: 0x%02X (OTG=%d, CHG=%d) | REG07: 0x%02X\r\n",
                batfetEnabled ? "Enabled" : "Disabled!",
                reg01,
                (reg01 >> 5) & 1,  // OTG bit
                (reg01 >> 4) & 1,  // Charge enable bit
                reg07);
        } else {
            snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  BATFET: %s | REG01: %s | REG07: %s\r\n",
                reg07Ok ? (batfetEnabled ? "Enabled" : "Disabled!") : "ERR",
                reg01Ok ? "OK" : "ERR",
                reg07Ok ? "OK" : "ERR");
        }
        SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
        
        // Power-up readiness - the key diagnostic info
        bool canPowerUp = (!pBQ24297Data->status.vsysStat || pBQ24297Data->status.pgStat);
        snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  >>> Power-up ready: %s %s\r\n",
            canPowerUp ? "Yes" : "No",
            canPowerUp ? "" : "(Battery <3.0V and no external power)");
        SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
    } else {
        SYSINFO_WRITE_OR_ABORT("  BQ24297: Not initialized\r\n", 28);
    }

    // Voltage Rail Monitoring Section - only when powered up
    if (pBoardData->PowerData.powerState != STANDBY) {
        const char* voltHeader = "\r\n[Voltage Rails]\r\n";
        SYSINFO_WRITE_OR_ABORT(voltHeader, strlen(voltHeader));

        // Read latest ADC samples for internal monitoring channels
        // Use ADC_ConvertToVoltage for proper conversion based on channel type and config
        // NOTE: PIC32MZ internal temperature sensor (ADC_CHANNEL_TEMP) is not functional
        //       due to silicon errata. Temperature monitoring is not available on this device.
        AInRuntimeArray* pAInRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);

        if (pAInRuntimeConfig && pBoardConfigAInChannels) {
            double volt3_3 = 0, volt5 = 0, volt10 = 0, voltSys = 0, vBatt = 0, v2_5Ref = 0, v5Ref = 0;
            bool found3_3 = false, found5 = false, found10 = false, foundSys = false;
            bool foundBatt = false, found2_5Ref = false, found5Ref = false;

            // Get the actual count of available samples (not runtime config size)
            size_t* pAInLatestSize = BoardData_Get(BOARDDATA_AIN_LATEST_SIZE, 0);
            size_t sampleCount = pAInLatestSize ? *pAInLatestSize : 0;

            // Iterate through available samples.  Use ConvertToVoltageByIndex
            // (passing the loop index `i` directly) instead of ConvertToVoltage
            // (which does a linear channel-ID lookup internally) — avoids
            // O(N²) work in the rail-monitoring path.
            // We do NOT gate on sample timestamp here: monitoring channels are
            // populated by ADC_Tasks polling (HAL/ADC.c:320), which doesn't
            // touch BOARDDATA_STREAMING_TIMESTAMP.  Pre-#379, the streaming
            // timer ran at boot and incidentally updated that timestamp; post-
            // #379 (which correctly only starts the timer when streaming is
            // enabled), monitoring samples have Timestamp=0 between boot and
            // first stream start.  The sample VALUES are valid regardless —
            // ADC reads via ADC_HandleAD7609Interrupt / MC12bADC_EosInterrupt
            // populate Value independently of any timer.  See #460.
            for (size_t i = 0; i < sampleCount; i++) {
                AInSample* sample = BoardData_Get(BOARDDATA_AIN_LATEST, i);
                if (!sample) continue;

                // Convert raw ADC value to voltage using ADC layer function
                double voltage = ADC_ConvertToVoltageByIndex(i, sample->Value);
                uint8_t sampleChannelId = sample->Channel;

                // Store voltage for the appropriate rail
                if (sampleChannelId == ADC_CHANNEL_3_3V) {
                    volt3_3 = voltage;
                    found3_3 = true;
                } else if (sampleChannelId == ADC_CHANNEL_5V) {
                    volt5 = voltage;
                    found5 = true;
                } else if (sampleChannelId == ADC_CHANNEL_10V) {
                    volt10 = voltage;
                    found10 = true;
                } else if (sampleChannelId == ADC_CHANNEL_VSYS) {
                    voltSys = voltage;
                    foundSys = true;
                } else if (sampleChannelId == ADC_CHANNEL_VBATT) {
                    vBatt = voltage;
                    foundBatt = true;
                } else if (sampleChannelId == ADC_CHANNEL_2_5VREF) {
                    v2_5Ref = voltage;
                    found2_5Ref = true;
                } else if (sampleChannelId == ADC_CHANNEL_5VREF) {
                    v5Ref = voltage;
                    found5Ref = true;
                }
                // ADC_CHANNEL_TEMP intentionally not processed - PIC32MZ temperature sensor
                // does not function per silicon errata
            }

            // Display voltage rails with proper string formatting
            // Initialize strings to empty to ensure well-defined behavior
            char str3_3[20] = {0}, str5[20] = {0}, str10[20] = {0};
            char strSys[20] = {0}, strBatt[20] = {0}, str2_5Ref[20] = {0}, str5Ref[20] = {0};

            if (found3_3) {
                snprintf(str3_3, sizeof(str3_3), "%.2fV", volt3_3);
            } else {
                strcpy(str3_3, "--");
            }

            if (found5) {
                snprintf(str5, sizeof(str5), "%.2fV", volt5);
            } else {
                strcpy(str5, "--");
            }

            if (found10) {
                snprintf(str10, sizeof(str10), "%.2fV", volt10);
            } else {
                strcpy(str10, "--");
            }
            /* #1485: the 10V monitor does not follow its rail, which standby
             * turns off (it read above its powered value there), so in
             * standby its number would be a silent wrong value. */
            {
                const tPowerData *pPw = BoardData_Get(BOARDDATA_POWER_DATA, 0);
                if (pPw != NULL && pPw->powerState == STANDBY) {
                    strcpy(str10, "NA");
                }
            }

            if (foundSys) {
                snprintf(strSys, sizeof(strSys), "%.2fV", voltSys);
            } else {
                strcpy(strSys, "--");
            }

            if (foundBatt) {
                snprintf(strBatt, sizeof(strBatt), "%.2fV", vBatt);
            } else {
                strcpy(strBatt, "--");
            }

            if (found2_5Ref) {
                snprintf(str2_5Ref, sizeof(str2_5Ref), "%.2fV", v2_5Ref);
            } else {
                strcpy(str2_5Ref, "--");
            }

            if (found5Ref) {
                snprintf(str5Ref, sizeof(str5Ref), "%.2fV", v5Ref);
            } else {
                strcpy(str5Ref, "--");
            }

            // Display power rails
            snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  +3.3V: %s | +5V: %s | +10V: %s\r\n",
                str3_3, str5, str10);
            SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));

            snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  VSYS: %s | VBATT: %s\r\n",
                strSys, strBatt);
            SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));

            // Display reference voltages
            snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "  2.5V Ref: %s | 5V Ref: %s\r\n",
                str2_5Ref, str5Ref);
            SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));

            // Stale data indicator: all monitoring channels are scanned
            // together by MODULE7, so a single age applies to all rails.
            uint32_t lastDiagTick = ADC_GetLastDiagScanTick();
            if (lastDiagTick > 0) {
                uint32_t ageTicks = xTaskGetTickCount() - lastDiagTick;
                uint32_t ageSec = ageTicks / configTICK_RATE_HZ;
                // Show the stale line when the snapshot is stale by age; the
                // threshold is shared with SYSTem:DIAGnostic:ADC? (#1485).
                if (AdcDiag_IsStale((long)ageSec, false)) {
                    StreamingRuntimeConfig *pStrmCfg = BoardRunTimeConfig_Get(
                            BOARDRUNTIME_STREAMING_CONFIGURATION);
                    bool diagOff = pStrmCfg->Running && !pStrmCfg->OnboardDiagEnabled;
                    snprintf(buffer, SCPI_RESPONSE_BUF_SIZE,
                             "  * Stale: last update %lus ago%s\r\n",
                             (unsigned long)ageSec,
                             diagOff ? " (diag scanning disabled)" : "");
                    SYSINFO_WRITE_OR_ABORT(buffer, strlen(buffer));
                }
            }
        } else {
            SYSINFO_WRITE_OR_ABORT("  Voltage monitoring unavailable\r\n", 34);
        }
    }

    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;

    /* #947: the transport would not take a section of the reply. Whatever was
     * already handed to it stays on the wire, so the client sees a reply
     * truncated at a section boundary (or mid-line, inside the channel/DIO
     * loops) followed by the transport's own "**ERROR: -200" line. That is
     * accepted: the bytes we are abandoning are undeliverable by definition --
     * the transport just refused them for a full ~1 s retry budget -- and this
     * is a human-readable diagnostic query, not a parsed data path. The
     * alternative, spending ~1 s per remaining section on bytes nobody can
     * read, is what #947 is.
     *
     * Give BEFORE SCPI_ExecutionError, not after. ErrorPush -> SCPI_ErrorEmit
     * -> context->interface->error emits the error line through the SAME
     * retry-bounded transport write (error.c:193, wifi_tcp_server.c
     * SCPI_TCP_Error), so calling it while still holding gScpiRespMutex would
     * add another ~1 s to the hold this whole change exists to shrink. Outside
     * the hold it costs only this task's own time. */
__stalled_exit:
    SCPI_ResponseBuf_Give();
    if (!context->reply_cut) {     /* #1689: a cut has reported itself */
        SCPI_ExecutionError(context,
                "SYSTem:INFo?: transport write stalled, reply truncated");
    }
    return SCPI_ShortReplyResult(context, false);
}

#undef SYSINFO_WRITE_OR_ABORT

/**
 * Gets the system log
 *
 * #1248: a dump cut short by a stalled transport answers -200, so a host can
 * tell "the log ended" from "the log was cut off". The records that did not go
 * out stay in the ring for the next SYSTem:LOG?.
 *
 * ⛔ The -200 is pushed with SCPI_ErrorPush, NOT SCPI_ExecutionError: the
 * latter LOG_E's its reason, and on a full ring that record would overwrite
 * the tail -- the unsent record the truncation just kept. SCPI_ErrorPush is
 * not log-free either (the transport error callbacks, SCPI_USB_Error and
 * SCPI_TCP_Error, LOG_E every error they emit), which is why the push sits
 * INSIDE the LogMessageDumpBegin/End bracket: records this task logs there
 * are not buffered.
 *
 * @param context
 * @return SCPI_RES_OK, or SCPI_RES_ERR with -200 queued if truncated
 */
static scpi_result_t SCPI_SysLogGet(scpi_t * context) {
    /* #1190: a crash record that survived the last reset is reported as one
     * "CRASH ..." line ahead of the log, until SYSTem:LOG:CLEar discards it.
     * Read-only: dumping does not consume it. */
    bool complete = true;
    CrashRecordView crash;
    /* The snapshot read is log-free; the transport WRITE below is not (a stalled
     * write retries and its error callback LOG_E's), so the write sits inside the
     * dump bracket with the dump's own writes: those records are not buffered
     * and cannot overwrite the unread ring entries this dump is about to send. */
    bool haveCrash = CrashRecord_Read(&crash);
    bool bracketed = LogMessageDumpBegin();
    if (haveCrash) {
        char line[CRASH_LINE_MAX];   /* worst-case line is 146 bytes (#1190 r3) */
        size_t n = CrashRecord_Format(line, sizeof(line), &crash);
        if (context->interface->write(context, line, n) != n) {
            complete = false;
        }
    }
    if (complete) {
        complete = LogMessageDump(context);
    }
    /* #1689: a cut has queued its own -400 (or, for a departed TCP client,
     * nothing); the records it did not send are still in the ring. */
    if (!complete && !context->reply_cut) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    }
    if (bracketed) {
        LogMessageDumpEnd();
    }
    return SCPI_ShortReplyResult(context, complete);
}

/**
 * Tests the logging system by adding test messages
 * @param context
 * @return 
 */
static scpi_result_t SCPI_SysLogTest(scpi_t * context) {
#ifdef CRASH_RECORD_TEST_HOOK
    /* #1190 test builds only (-DCRASH_RECORD_TEST_HOOK=1): SYSTem:LOG:TEST <n>
     * forces crash-capture path n (1 overflow hook, 2 general exception, 3
     * malloc failure) and the build then resets. Not compiled into a shipped
     * image, and registers no new pattern. */
    int32_t crashPath = 0;
    if (SCPI_ParamInt32(context, &crashPath, FALSE) && crashPath != 0) {
        CrashRecord_TestFire(crashPath);
    }
#endif
    // Add test messages to the log (task context)
    LOG_D("Test log message 1");
    LOG_E("Test error message");
    LOG_I("Test info message");

    // Add some more to test the buffer limits
    for (int i = 0; i < 5; i++) {
        LOG_D("Test message %d", i);
    }

    context->interface->write(context, "Added test log messages\n", 24);

    return SCPI_RES_OK;
}

/**
 * Clears the log buffer
 * @param context
 * @return 
 */
static scpi_result_t SCPI_SysLogClear(scpi_t * context) {

    LogMessageClear();
    CrashRecord_Clear();   /* #1190: the persisted crash record is part of the log */
    context->interface->write(context, "Log cleared\n", 12);
    return SCPI_RES_OK;
}

/* #1098: total budget the SYST:LOG:LEVel* dump loops may spend INSIDE their
 * hold of the shared SCPI response buffer. Same value and same two-guard
 * algebra as SCPI_SYSINFO_WRITE_BUDGET_MS (#947) and SCPI_HELP_WRITE_BUDGET_MS
 * (#1004). */
#define SCPI_LOGLEVEL_WRITE_BUDGET_MS   2000U

/* #1098: one bounded transport write for the SYST:LOG:LEVel* dump replies.
 *
 * WHY THIS EXISTS. Moving these callbacks off their stack buffers onto the
 * shared response buffer (#347) is what #1098 is for, but it also puts their
 * writes INSIDE a hold of gScpiRespMutex that the stack-local versions never
 * took. The two dump callbacks emit one line per module, so against a host that
 * has stopped reading, each of LOG_MODULE_COUNT writes can spend
 * SCPI_WRITE_MAX_RETRIES(200) x SCPI_WRITE_RETRY_DELAY_MS(5) ~= 1 s inside
 * SCPI_WriteWithRetry -- ~10 s of held mutex, with every other SCPI callback on
 * BOTH transports queued behind it (they wait portMAX_DELAY). That would be a
 * regression INTRODUCED by the fix, so the fix carries its bound with it rather
 * than leaving it for a follow-up.
 *
 * TWO guards, because neither alone bounds the hold -- the same algebra as #947
 * and #1004:
 *   (1) short write -> latch. SCPI_WriteWithRetry has no resend path, so a
 *       short write means those bytes are already dropped and the remaining
 *       budget buys nothing.
 *   (2) cumulative deadline, checked BEFORE each write. Guard (1) never fires
 *       for a transport draining at exactly the trickle rate that lets every
 *       write finish just inside its own ~1 s budget, so guard (1) alone still
 *       reaches ~10 s. One startTick sampled after the take bounds the hold at
 *       BUDGET + one write budget (~3 s) regardless of drain pattern.
 *
 * Shape follows ScpiHelpWrite (#1004) rather than SysInfoText_Write (#947):
 * the gating lives INSIDE the helper and latches through `ok`, so the call
 * sites need no early return and no goto and cannot skip the single
 * SCPI_ResponseBuf_Give() on the way out. Per #1004 this is deliberately a
 * per-site helper rather than one shared generic one.
 *
 * Deliberately does NOT push a SCPI error itself: SCPI_ErrorPush emits through
 * the same retry-bounded transport (SCPI_ErrorEmit), which would add another
 * ~1 s to the very hold this exists to shrink. The callers return SCPI_RES_ERR
 * after their Give and libscpi pushes SCPI_ERROR_EXECUTION_ERROR once the
 * callback has returned -- i.e. outside the hold.
 *
 * SCPI_SysLogLevelSet does NOT use this: it emits a single line, so its hold is
 * one write budget (~1 s), the same as every other single-write shared-buffer
 * site (SCPI_SysInfoGet). The guards exist for the LOOPS.
 *
 * @param context   libscpi context (supplies the transport write fn)
 * @param ok        in/out latch; false on entry short-circuits the write, and
 *                  is cleared here on the first incomplete or over-budget write
 * @param startTick tick sampled once by the caller right after the take
 * @param data      bytes to write
 * @param len       number of bytes
 */
static void SysLogLevelWrite(scpi_t * context, bool * ok, TickType_t startTick,
                             const char * data, size_t len) {
    /* #1098: the DECISION lives in ScpiBoundedWrite.h, which is pure and
     * dependency-free, so tests/host compiles and calls THE REAL predicates
     * instead of a parallel copy of them. That is not a style preference: with
     * the deadline and the latch inline here, deleting the deadline check was
     * measured to leave the ENTIRE host suite green, because the Makefile guard
     * only proved the call sites NAME this helper and the test only proved its
     * own re-implementation was self-consistent.
     *
     * What stays here is what a host cannot run: the transport write, the log
     * wording, and this site's budget constant. */
    switch (ScpiBoundedWrite_Decide(*ok, (uint32_t)xTaskGetTickCount(),
                                    (uint32_t)startTick,
                                    (uint32_t)pdMS_TO_TICKS(
                                            SCPI_LOGLEVEL_WRITE_BUDGET_MS))) {
        case SCPI_BOUNDED_WRITE_SKIP:
            return;
        case SCPI_BOUNDED_WRITE_EXPIRED:
            *ok = false;
            LOG_E("LOG:LEV: write budget %u ms exhausted - reply truncated",
                  (unsigned)SCPI_LOGLEVEL_WRITE_BUDGET_MS);
            return;
        case SCPI_BOUNDED_WRITE_PROCEED:
        default:
            break;
    }
    size_t written = context->interface->write(context, data, len);
    if (ScpiBoundedWrite_IsShort(written, len)) {
        *ok = false;
        LOG_E("LOG:LEV: transport dropped %u of %u bytes - reply truncated",
              (unsigned)(len - written), (unsigned)len);
    }
}

/**
 * Sets the runtime log level for a module.
 * Usage: SYST:LOG:LEVel <module_name>,<level>
 *   module_name: POWER, WIFI, SD, USB, SCPI, ADC, DAC, STREAM, ENCODER, GENERAL
 *   level: 0=NONE, 1=ERROR, 2=INFO, 3=DEBUG
 * Example: SYST:LOG:LEV STREAM,2
 */
static scpi_result_t SCPI_SysLogLevelSet(scpi_t * context) {
    const char* moduleName;
    size_t moduleLen;
    int32_t level;

    if (!SCPI_ParamCharacters(context, &moduleName, &moduleLen, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (!SCPI_ParamInt32(context, &level, TRUE)) {
        return SCPI_RES_ERR;
    }

    LogModule_t module;
    if (!Logger_FindModule(moduleName, moduleLen, &module)) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    if (level < LOG_LEVEL_NONE || level > LOG_LEVEL_DEBUG) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }

    uint8_t ceiling = Logger_GetCeiling(module);
    Logger_SetLevel(module, (uint8_t)level);
    uint8_t actual = Logger_GetLevel(module);

    /* #1098: format the confirmation into the shared SCPI response scratch
     * buffer (#347) instead of a stack-local char[80]. Storage location only
     * -- the same bytes go out, in the same order, with the same return value.
     * The longest line this can produce is "GENERAL: 3 (ceiling 3)\r\n" (24 B),
     * which fits both the old 80 B array and SCPI_RESPONSE_BUF_SIZE without
     * truncation, so the clamp below never fires today; it is kept because the
     * old code had it and it is the correct discipline either way.
     *
     * Take/Give contract (SCPIInterface.h): a non-NULL Take MUST be matched by
     * exactly one Give on every exit path; a NULL Take by none. The take is
     * deliberately here, after the Logger_SetLevel above, rather than at entry
     * -- everything before it is parameter validation that needs no buffer, and
     * #947 is about shrinking what happens inside the hold, not widening it.
     *
     * Consequence of that placement: on a NULL take the level HAS already been
     * set but we return SCPI_RES_ERR, where the old code always returned OK.
     * That is the right way round -- the setter's job is done, and the error
     * reports only that we could not echo it. Take returns NULL solely when
     * gScpiRespMutex does not exist, i.e. before CreateSCPIContext has run,
     * which no SCPI callback can observe (SCPIInterface.h:145-148). */
    char* buf = (char*)SCPI_ResponseBuf_Take();
    if (buf == NULL) {
        /* #1098: report, don't just return. Project rule (CLAUDE.md): every
         * error goes through the log, and the client learns it via SYST:LOG?
         * plus the SCPI error queue. Safe to push here precisely BECAUSE the
         * take failed -- nothing is held, so SCPI_ErrorPush's own transport
         * write cannot extend a hold (contrast SysLogLevelWrite above). */
        LOG_E("LOG:LEV set: response buffer unavailable");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }
    int len = snprintf(buf, SCPI_RESPONSE_BUF_SIZE, "%s: %d (ceiling %d)\r\n",
                       Logger_GetModuleName(module), actual, ceiling);
    if (len > 0) {
        context->interface->write(context, buf,
                ((size_t)len < SCPI_RESPONSE_BUF_SIZE - 1)
                        ? (size_t)len : SCPI_RESPONSE_BUF_SIZE - 1);
    }
    SCPI_ResponseBuf_Give();

    return SCPI_RES_OK;
}

/**
 * Queries the runtime log level for a module.
 * Usage: SYST:LOG:LEVel? <module_name>
 *   If no parameter given, dumps all modules.
 */
static scpi_result_t SCPI_SysLogLevelGet(scpi_t * context) {
    const char* moduleName;
    size_t moduleLen;

    const bool haveName = SCPI_ParamCharacters(context, &moduleName, &moduleLen, FALSE);
    /* #876: a CHARACTER parameter, so the integer helper does not apply. The
     * only way SCPI_Parameter fails with a token present is a malformed
     * separator, which queues an error -- that is a reject, not "dump all". */
    if (!haveName && SCPI_ParamErrorOccurred(context)) {
        return SCPI_RES_ERR;
    }
    if (haveName && moduleLen > 0) {
        LogModule_t module;
        if (!Logger_FindModule(moduleName, moduleLen, &module)) {
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            return SCPI_RES_ERR;
        }
        SCPI_ResultInt32(context, Logger_GetLevel(module));
    } else {
        /* No parameter — dump all modules.
         *
         * #1098: one take BEFORE the loop, the same shared buffer reused for
         * every line, one give AFTER it -- the SCPI_SysInfoTextGet shape, not a
         * take/give per iteration. Per-iteration pairing would block on the
         * mutex LOG_MODULE_COUNT times for one query and would let a peer
         * callback interleave its own reply between our lines; the single hold
         * is both cheaper and the only one that keeps the dump contiguous.
         * ("Give, then write" is not a third option -- SCPI_WriteWithRetry
         * re-reads its data across retries, so a peer could overwrite the
         * shared buffer mid-write; see the REJECTED note on SysInfoText_Write.)
         *
         * COST, stated plainly: this hold now spans LOG_MODULE_COUNT (10)
         * writes where the old stack buffer held no shared lock at all. Against
         * a host that has stopped reading, each interface->write can spend
         * SCPI_WRITE_MAX_RETRIES(200) x SCPI_WRITE_RETRY_DELAY_MS(5) ~= 1 s, so
         * the worst-case hold is ~10 s. That is the inherent trade #347's
         * shared buffer makes and every one of its ~17 call sites pays; it is
         * an order of magnitude under the ~90 writes that made the same shape
         * worth guarding in SCPI_SysInfoTextGet (#947), and #947 deliberately
         * did not retrofit its short-write/deadline guards to the other sites.
         * If that bound is ever tightened it should be tightened for all of
         * them at once, not for this one callback. */
        char* buf = (char*)SCPI_ResponseBuf_Take();
        if (buf == NULL) {
            /* #1098: see SCPI_SysLogLevelSet -- nothing held, so pushing the
             * error here cannot extend a hold. */
            LOG_E("LOG:LEV?: response buffer unavailable");
            SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
            return SCPI_RES_ERR;
        }
        /* #1098: sampled AFTER the take, so the budget bounds the HOLD only --
         * the unbounded (portMAX_DELAY) wait for the buffer is somebody else's
         * hold and spends none of it. Same placement and reason as #947. */
        TickType_t startTick = xTaskGetTickCount();
        bool ok = true;
        for (int i = 0; i < LOG_MODULE_COUNT; i++) {
            int len = snprintf(buf, SCPI_RESPONSE_BUF_SIZE,
                               "%s: %d (ceiling %d)\r\n",
                               Logger_GetModuleName((LogModule_t)i),
                               Logger_GetLevel((LogModule_t)i),
                               Logger_GetCeiling((LogModule_t)i));
            if (len > 0) {
                SysLogLevelWrite(context, &ok, startTick, buf,
                        ((size_t)len < SCPI_RESPONSE_BUF_SIZE - 1)
                                ? (size_t)len : SCPI_RESPONSE_BUF_SIZE - 1);
            }
        }
        SCPI_ResponseBuf_Give();
        if (!ok) {
            /* Give FIRST, then report: libscpi pushes
             * SCPI_ERROR_EXECUTION_ERROR for a SCPI_RES_ERR return after the
             * callback returns, i.e. outside the hold. */
            return SCPI_ShortReplyResult(context, false);
        }
    }
    return SCPI_RES_OK;
}

/**
 * Sets all modules to the same runtime log level.
 * Usage: SYST:LOG:LEVel:ALL <level>
 *   level: 0=NONE, 1=ERROR, 2=INFO, 3=DEBUG
 */
static scpi_result_t SCPI_SysLogLevelAllSet(scpi_t * context) {
    int32_t level;

    if (!SCPI_ParamInt32(context, &level, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (level < LOG_LEVEL_NONE || level > LOG_LEVEL_DEBUG) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }

    Logger_SetAllLevels((uint8_t)level);

    /* Echo result showing actual levels (may differ due to ceilings).
     *
     * #1098: the SCPI_SysLogLevelGet dump shape exactly -- one take before the
     * loop, the shared buffer reused per line, one give after. Same reasoning
     * and the same ~10-write hold cost; see the comment there. As in
     * SCPI_SysLogLevelSet, a NULL take returns SCPI_RES_ERR after the levels
     * have already been applied -- the set succeeded, only the echo failed. */
    char* buf = (char*)SCPI_ResponseBuf_Take();
    if (buf == NULL) {
        /* #1098: see SCPI_SysLogLevelSet -- nothing held, so pushing the error
         * here cannot extend a hold. */
        LOG_E("LOG:LEV:ALL: response buffer unavailable");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }
    /* #1098: sampled AFTER the take -- see SCPI_SysLogLevelGet. */
    TickType_t startTick = xTaskGetTickCount();
    bool ok = true;
    for (int i = 0; i < LOG_MODULE_COUNT; i++) {
        int len = snprintf(buf, SCPI_RESPONSE_BUF_SIZE, "%s: %d\r\n",
                           Logger_GetModuleName((LogModule_t)i),
                           Logger_GetLevel((LogModule_t)i));
        if (len > 0) {
            SysLogLevelWrite(context, &ok, startTick, buf,
                    ((size_t)len < SCPI_RESPONSE_BUF_SIZE - 1)
                            ? (size_t)len : SCPI_RESPONSE_BUF_SIZE - 1);
        }
    }
    SCPI_ResponseBuf_Give();
    return SCPI_ShortReplyResult(context, ok);
}

/**
 * Gets the external power source type
 * @param context
 * @return
 */
static scpi_result_t SCPI_PowerSourceGet(scpi_t * context) {
    tPowerData *pPowerData = BoardData_Get(
            BOARDDATA_POWER_DATA,
            0);
    SCPI_ResultInt32(context, (int) (pPowerData->externalPowerSource));
    return SCPI_RES_OK;
}

/**
 * Gets the battery level
 * Returns -1 if device is in standby (battery monitoring inactive)
 * @param context
 * @return 
 */
static scpi_result_t SCPI_BatteryLevelGet(scpi_t * context) {
    tPowerData *pPowerData = BoardData_Get(
            BOARDDATA_POWER_DATA,
            0);
    
    /* #1485: in standby no monitor converts, so chargePct is frozen. Answer
     * from a fresh VBATT sample (Power_StandbyHealthSample), by the powered
     * path's own map, or -1 when no fresh sample could be taken -- never a
     * synthesized value. chargePct itself is not written here: the power
     * task's decisions keep reading what they read before. */
    if (pPowerData->powerState == STANDBY) {
        int16_t pct = -1;
        if (Power_StandbyHealthSample()) {
            const AInSample *pVb = BoardData_Get(BOARDDATA_AIN_LATEST,
                    ADC_FindChannelIndex(ADC_CHANNEL_VBATT));
            if (pVb != NULL) {
                pct = Power_ChargePctFromVoltage(ADC_ConvertToVoltage(pVb));
            }
        }
        SCPI_ResultInt32(context, (int) pct);
    } else {
        SCPI_ResultInt32(context, (int) (pPowerData->chargePct));
    }
    
    return SCPI_RES_OK;
}

/**
 * Gets the power state
 * Returns 0 for standby/off, 1 for any powered state
 * @param context
 * @return 
 */
static scpi_result_t SCPI_GetPowerState(scpi_t * context) {
    tPowerData *pPowerData = BoardData_Get(
            BOARDDATA_POWER_DATA,
            0);
    // Return actual power state enum value
    // 0 = STANDBY (CPU on but standby, powers off if disconnected)
    // 1 = POWERED_UP (fully powered)
    // 2 = POWERED_UP_EXT_DOWN (partial power, low battery mode)
    SCPI_ResultInt32(context, (int)pPowerData->powerState);
    return SCPI_RES_OK;
}

/**
 * Sets the power state
 * @param context
 * @return 
 */

/* #1481: set while SYST:POW:STAT 0 has committed to a power-down but not yet
 * posted it -- the #400 WiFi de-init runs BEFORE the post. Raised only inside
 * PowerSet_Commit, lowered only by PowerSet_PostDown together with the post,
 * both under a critical section (two tasks run the handler). */
static volatile uint32_t sScpiPowerDownInFlight = 0u;

/* #1481 audit r4: SYST:POW:STAT 0's waits block the task they run on. On the
 * USB task that is the task that sends the USB ring, so a USB+SD stream
 * running into the power-down overflowed it: USB packets were dropped (and
 * counted in usbDroppedBytes) while SD kept them. So each step of both waits
 * -- the 500 ms WiFi de-init pump and the wait for Power_Down() -- pumps the
 * ring when it runs on the USB task. UsbCdc_PumpWrite() is cross-task safe
 * (SCPI_RestoreIdleSdBuffers pumps it from a wait the same way); off the USB
 * task, the USB task keeps pumping it itself. */
static void SCPI_PowerWaitPumpUsb(void) {
    if (UsbCdc_CallerIsUsbTask()) {
        UsbCdc_PumpWrite();
    }
}

/* #1481: wait (bounded by POWER_SET_DOWN_WAIT_MS) while the power-down is
 * still COMPLETING -- posted or in flight -- so SYST:POW:STAT 0 answers only
 * once Power_Down() has run and a following POW 1 can no longer be erased.
 * `downsAtCapture` is Power_DownCount() read in the critical section that
 * posted (or decided to await) the down; the request, the flag and the
 * counter are then read together under one critical section per poll. The
 * power task (priority 7, 100 ms loop) reaches the flip and Power_Down()
 * taking only the BQ24297 I2C mutex, per transaction, and never waits on the
 * WiFi task; the SCPI dispatch holds none of it -- only its per-transport
 * ScpiCmdGate flag -- so this yielding wait cannot deadlock it.
 *
 * WiFi is pumped ONLY when this runs on app_WifiTask (a TCP command,
 * post-#353): that task is the one that drains the WiFi queue and flushes TCP
 * TX, so it must keep doing so while it waits. Any other caller just sleeps --
 * the WiFi task runs on its own, and pumping from a second task contends for
 * gProcessStateMutex, whose 250 ms timeout logs an error per miss.
 * -> the outcome when the wait ended. */
static PowerSetDownOutcome SCPI_PowerAwaitDown(scpi_t * context,
        const tPowerData * pPowerData, uint32_t downsAtCapture) {
    const bool onWifiTask =
            (SCPI_GetInterface(context) == StreamingInterface_WiFi);
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        taskENTER_CRITICAL();
        const PowerSetDownOutcome outcome = PowerSet_DownOutcome(
                pPowerData->requestedPowerState,
                sScpiPowerDownInFlight != 0u,
                Power_DownCount(), downsAtCapture);
        taskEXIT_CRITICAL();
        if (outcome != POWER_SET_DOWN_COMPLETING ||
                (xTaskGetTickCount() - start) >=
                pdMS_TO_TICKS(POWER_SET_DOWN_WAIT_MS)) {
            return outcome;
        }
        if (onWifiTask) {
            wifi_manager_ProcessStateNoTcpRx();
        }
        SCPI_PowerWaitPumpUsb();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

/* #1481: SYST:POW:STAT 0's answer, from where the power-down stands. A down
 * still COMPLETING at the bound is committed -- nothing but a newer physical
 * request can stop it (PowerSetGate.h) -- so it answers OK: -200 would report
 * a failure for a power-down that then happens. -200 only when it was
 * cancelled. */
static scpi_result_t SCPI_PowerDownAnswer(scpi_t * context,
                                          PowerSetDownOutcome outcome) {
    switch (outcome) {
        case POWER_SET_DOWN_DONE:
            return SCPI_RES_OK;
        case POWER_SET_DOWN_COMPLETING:
            LOG_I("SYST:POW:STAT 0: standby still completing after %u ms",
                  (unsigned)POWER_SET_DOWN_WAIT_MS);
            return SCPI_RES_OK;
        case POWER_SET_DOWN_CANCELLED:
        default:
            LOG_E("SYST:POW:STAT 0: standby was cancelled by a newer "
                  "power-up request before it completed");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
    }
}

/* #1481: the committed SYST:POW:STAT 0 path -- WiFi de-init, post, wait.
 * Deliberately has no early exit, so the post -- which also lowers
 * sScpiPowerDownInFlight -- runs on every outcome: a leaked flag would refuse
 * every later POW 1 until reboot. */
static PowerSetDownOutcome SCPI_PowerDownCommitted(scpi_t * context,
        tPowerData * pPowerData) {
    // #400: when transitioning from POWERED_UP* → STANDBY, clean up WiFi
    // BEFORE PowerAndUITask runs Power_Down (which kills the WINC's 3.3V
    // rail). Without this, app_WifiTask sees the power-state change only
    // AFTER rails drop, calls wifi_manager_Deinit on a chip that no longer
    // has power, gets stuck in WDRV_WINC_Status==SYS_STATUS_BUSY forever,
    // and every subsequent POW:STAT 1 cycle never recovers WiFi (all
    // SYST:COMM:LAN:* queries return -200 "WiFi not ready" indefinitely).
    //
    // Mirrors SCPI_Reset's pattern (above): wifi_manager_Deinit() just
    // queues an event; we must pump wifi_manager_ProcessState() actively
    // because if this SCPI command arrived over TCP it's running on
    // app_WifiTask itself (post-#353) — sleeping there would deadlock
    // the queue. 500 ms is enough for healthy WDRV_WINC_Deinitialize
    // (~50 ms) plus margin for a busy HIF queue.
    if (pPowerData->powerState == POWERED_UP ||
        pPowerData->powerState == POWERED_UP_EXT_DOWN) {
        if (!wifi_manager_Deinit()) {
            LOG_E("SYST:POW:STAT 0: wifi_manager_Deinit failed; "
                  "WINC may wedge if rails drop before chip is idle");
        }
        // NoTcpRx variant: skips the deferred TCP-rx drain so we don't
        // re-enter SCPI_Input() on the same scpiContext when this SCPI
        // command itself arrived over TCP.  Mirrors SCPI_Reset.
        TickType_t start = xTaskGetTickCount();
        while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(500)) {
            wifi_manager_ProcessStateNoTcpRx();
            SCPI_PowerWaitPumpUsb();
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    uint32_t downsAtPost;
    taskENTER_CRITICAL();
    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    downsAtPost = Power_DownCount();
    taskEXIT_CRITICAL();
    /* #454: latch the per-VBUS-session auto-promote suppression so the
     * Standby handler doesn't immediately re-promote.
     *
     * ⛔ #1092 r6: FROM A FRESH PHY READ, THE SAME RULE AS THE BUTTON.
     * It was an unconditional `true`, and the asymmetry was not
     * defensible once the button path had a better rule: both commands
     * mean "go to STANDBY", and the question each needs answered is the
     * same one -- was VBUS present when the power-off was asked for?
     * One rule is also one thing to reason about when the next
     * poster appears, which is how #1084 happened (a poster that
     * forgot the latch entirely).
     *
     * The observable delta is small and in the safe direction: on
     * battery this used to latch, and the standby re-arm then cleared
     * it on the next pass anyway, so the only behaviour that changes is
     * within that one window -- where NOT latching is what #454 asks
     * for. With USB present, which is the case this latch exists for
     * and the case a USB-CDC client is in by definition, the fresh read
     * returns true and nothing changes at all.
     *
     * The latch also still clears when VBUS goes away. */
    pPowerData->autoPromotedThisVbusSession = Power_IsVbusPresentFresh();

    /* No BoardData_Set(BOARDDATA_POWER_DATA, ...) here: pPowerData IS the
     * stored struct (BoardData_Get), so that call only memcpys it onto itself
     * -- and the power task (priority 7) can preempt the copy, run Power_Down(),
     * and have the copy write the stale request back (#1481 r3). */
    return SCPI_PowerAwaitDown(context, pPowerData, downsAtPost);
}

static scpi_result_t SCPI_SetPowerState(scpi_t * context) {
    int param1;

    tPowerData * pPowerData = BoardData_Get(
            BOARDDATA_POWER_DATA,
            0);

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    // Validate input: accept 0 (standby), 1 (powered up), or 2 (powered up ext down)
    if (param1 < 0 || param1 > 2) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    // #1481: decide and commit as ONE step -- this handler runs on two tasks
    // (USB CDC, and the WiFi task for TCP). See PowerSetGate.h.
    // The counter is read in the same section, for a POW 0 that awaits a
    // power-down someone else posted: its advance is that down's completion.
    uint32_t downsAtDecide;
    taskENTER_CRITICAL();
    const PowerSetDecision decision = PowerSet_Commit(
            param1, pPowerData->powerState, &pPowerData->requestedPowerState,
            &sScpiPowerDownInFlight);
    downsAtDecide = Power_DownCount();
    taskEXIT_CRITICAL();

    switch (decision) {
        case POWER_SET_NOOP:
            return SCPI_RES_OK;
        case POWER_SET_REFUSE_PENDING:
            // Loud instead of lost: the pending transition would run anyway.
            LOG_E("SYST:POW:STAT %d refused: another power transition is "
                  "still pending; retry once it has completed", param1);
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        case POWER_SET_AWAIT_DOWN:
            // A power-down (any poster) is already committed or pending: post
            // nothing more, and answer once it has completed. This is still an
            // explicit POW 0, so it latches the #454 suppression from a fresh
            // VBUS read exactly as the committed path does: a button down
            // posted on battery latched false, and USB arriving before it
            // completes would otherwise auto-promote the board straight back.
            pPowerData->autoPromotedThisVbusSession = Power_IsVbusPresentFresh();
            return SCPI_PowerDownAnswer(context,
                    SCPI_PowerAwaitDown(context, pPowerData, downsAtDecide));
        case POWER_SET_APPLY:
        default:
            break;
    }

    if (param1 != 0) {
        // PowerSet_Commit posted the up-request. No BoardData_Set: it would
        // only copy the stored struct onto itself, racily (see above).
        return SCPI_RES_OK;
    }

    // POW 0 committed and raised sScpiPowerDownInFlight; the committed path
    // lowers it with the post.
    return SCPI_PowerDownAnswer(context,
                                SCPI_PowerDownCommitted(context, pPowerData));
}

/**
 * SCPI Callback: Get auto external power switching state
 * Command: SYST:POW:AUTO:EXT?
 * Returns: 1 if enabled, 0 if disabled
 */
static scpi_result_t SCPI_GetAutoExtPower(scpi_t * context) {
    tPowerData * pPowerData = BoardData_Get(
            BOARDDATA_POWER_DATA,
            0);
    
    SCPI_ResultInt32(context, pPowerData->autoExtPowerEnabled ? 1 : 0);
    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Set auto external power switching state
 * Command: SYST:POW:AUTO:EXT 0|1
 * 0 = Disable automatic external power switching (manual control only)
 * 1 = Enable automatic external power switching based on battery level
 */
static scpi_result_t SCPI_SetAutoExtPower(scpi_t * context) {
    int param1;
    
    tPowerData * pPowerData = BoardData_Get(
            BOARDDATA_POWER_DATA,
            0);
    
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    
    // Validate input: accept 0 or 1
    if (param1 < 0 || param1 > 1) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    
    pPowerData->autoExtPowerEnabled = (param1 != 0);
    LOG_D("Auto external power switching %s",
          pPowerData->autoExtPowerEnabled ? "enabled" : "disabled");

    /* #1494: no BoardData_Set(BOARDDATA_POWER_DATA, ...) here. pPowerData IS
     * the stored struct (BoardData_Get), so that call only memcpys it onto
     * itself, and the power task (priority 7) can preempt the copy and have
     * it write a stale field back over its own update (as #1481 r3 found in
     * SCPI_SetPowerState). The field stores above are single bools. */
    return SCPI_RES_OK;
}

/**
 * #454 SCPI: SYSTem:POWer:AUTOOn 0|1
 * When enabled, the device auto-transitions STANDBY → POWERED_UP
 * whenever VBUS is detected (at boot or on cable insertion mid-session).
 * Runtime-only; use :SAVE to persist to NVM.
 */
static scpi_result_t SCPI_SetAutoPowerOnUsb(scpi_t * context) {
    int param1;
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (param1 < 0 || param1 > 1) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    tPowerData *pPowerData = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    pPowerData->autoPowerOnUsb = (param1 != 0);
    /* Re-arm the per-session latch so toggling 0→1 with USB already
     * plugged in triggers the auto-promote on the next Power_Tasks
     * call instead of waiting for the next VBUS rising-edge. */
    pPowerData->autoPromotedThisVbusSession = false;
    /* #1494: no BoardData_Set(BOARDDATA_POWER_DATA, ...) here. pPowerData IS
     * the stored struct (BoardData_Get), so that call only memcpys it onto
     * itself, and the power task (priority 7) can preempt the copy and have
     * it write a stale field back over its own update (as #1481 r3 found in
     * SCPI_SetPowerState). The field stores above are single bools. */
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetAutoPowerOnUsb(scpi_t * context) {
    tPowerData *pPowerData = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    SCPI_ResultInt32(context, pPowerData->autoPowerOnUsb ? 1 : 0);
    return SCPI_RES_OK;
}

/* #1153: daqifi_settings_Update() callback for SCPI_SaveAutoPowerOnUsb
 * below. No failure path of its own -- a failed load falls back to
 * factory defaults, exactly as the pre-#1153 code did -- so this always
 * asks Update() to save. */
static DaqifiSettingsUpdateDecision SaveAutoPowerOnUsbUpdateFn(
        DaqifiSettings* settings, bool loaded, void* context) {
    (void)context;
    if (!loaded) {
        daqifi_settings_LoadFactoryDeafult(DaqifiSettings_TopLevelSettings, settings);
    }
    /* Set autoPowerOnUsb from PowerData runtime explicitly (don't rely on
     * SaveToNvm's auto-capture — that path would also affect unrelated
     * saves like CONF:VOLT:SAVE). */
    tPowerData *pPwr = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    if (pPwr != NULL) {
        settings->settings.topLevelSettings.autoPowerOnUsb = pPwr->autoPowerOnUsb;
    }
    return DAQIFI_SETTINGS_UPDATE_SAVE;
}

static scpi_result_t SCPI_SaveAutoPowerOnUsb(scpi_t * context) {
    /* Use shared SCPI response buffer instead of stack-local —
     * DaqifiSettings is ~500 bytes (union includes WiFi settings),
     * and WiFi-task stack peak is ~780 words / 3120 bytes already.
     * Pattern matches the SCPI buffer-discipline rule (#347).
     */
    DaqifiSettings *pSettings = (DaqifiSettings *)SCPI_ResponseBuf_Take();
    if (pSettings == NULL) {
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }
    /* #1153: load, apply, and save as ONE sequence under the NVM mutex, so
     * a concurrent transport's own TopLevelSettings load-modify-save
     * cannot land between this load and this save. */
    bool ok = daqifi_settings_Update(DaqifiSettings_TopLevelSettings,
            pSettings, SaveAutoPowerOnUsbUpdateFn, NULL);
    SCPI_ResponseBuf_Give();
    return ok ? SCPI_RES_OK : SCPI_RES_ERR;
}

static scpi_result_t SCPI_LoadAutoPowerOnUsb(scpi_t * context) {
    DaqifiSettings *pSettings = (DaqifiSettings *)SCPI_ResponseBuf_Take();
    if (pSettings == NULL) {
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }
    memset(pSettings, 0, sizeof(*pSettings));
    if (!daqifi_settings_LoadFromNvm(DaqifiSettings_TopLevelSettings, pSettings)) {
        SCPI_ResponseBuf_Give();
        return SCPI_RES_ERR;
    }
    tPowerData *pPowerData = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    pPowerData->autoPowerOnUsb = pSettings->settings.topLevelSettings.autoPowerOnUsb;
    pPowerData->autoPromotedThisVbusSession = false;  // re-arm
    /* #1494: no BoardData_Set(BOARDDATA_POWER_DATA, ...) here. pPowerData IS
     * the stored struct (BoardData_Get), so that call only memcpys it onto
     * itself, and the power task (priority 7) can preempt the copy and have
     * it write a stale field back over its own update (as #1481 r3 found in
     * SCPI_SetPowerState). The field stores above are single bools. */
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

// OTG control functions are disabled - see command table for explanation
#if 0
/**
 * SCPI Callback: Control OTG mode
 * Command: SYST:POW:OTG 0|1
 * 0 = Disable OTG
 * 1 = Enable OTG
 * 
 * NOTE: This command is currently disabled because:
 * - When external power is present, OTG is automatically disabled every second for safety
 * - Manual OTG control only works on battery power
 * - The power management system (Power_Tasks) overrides manual settings
 * To enable manual control, would need to modify BQ24297_SetPowerMode() behavior
 */
static scpi_result_t SCPI_SetOTGMode(scpi_t * context) {
    int param;
    
    if (!SCPI_ParamInt32(context, &param, TRUE)) {
        return SCPI_RES_ERR;
    }
    
    if (param != 0 && param != 1) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    
    if (param == 1) {
        LOG_D("SCPI: Manually enabling OTG mode");
        BQ24297_EnableOTG();
    } else {
        LOG_D("SCPI: Manually disabling OTG mode");
        BQ24297_DisableOTG(true);
    }
    
    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Get OTG status
 * Query: SYST:POW:OTG?
 * Returns: 0 (disabled) or 1 (enabled)
 */
static scpi_result_t SCPI_GetOTGMode(scpi_t * context) {
    bool otg_enabled = BQ24297_IsOTGEnabled();
    SCPI_ResultInt32(context, otg_enabled ? 1 : 0);
    return SCPI_RES_OK;
}
#endif

/**
 * SCPI Callback: Dump all BQ24297 registers for debugging
 * Command: SYSTem:POWer:BQ:REGisters?
 * Returns: All 11 registers (REG00-REG0A) in hex format with decoded fields
 */
static scpi_result_t SCPI_GetBQRegisters(scpi_t * context) {
    // Read all registers including REG0A, tracking I2C errors
    // Skip REG09 in the loop — it's a latched register that needs double-read protocol
    uint8_t regs[11] = {0};
    bool regOk[11] = {false};
    int errCount = 0;
    for (int i = 0; i < 11; i++) {
        if (i == 9) { regOk[i] = false; continue; }  // REG09 handled separately below
        regOk[i] = BQ24297_Read_I2C(i, &regs[i]);
        if (!regOk[i]) errCount++;
    }

    // Read REG09 through centralized reader (accumulates faults properly)
    uint8_t reg09Latched = 0, reg09Current = 0;
    if (!BQ24297_ReadFaultReg(&reg09Latched, &reg09Current)) {
        regOk[9] = false;
        errCount++;
    } else {
        regOk[9] = true;
        regs[9] = reg09Latched;  // Use latched for the "regs" display
    }

    // If all reads failed, I2C bus is down
    if (errCount == 11) {
        scpi_printf(context, "I2C error: all register reads failed (0xFF)\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    // REG00: Input Source Control
    if (!regOk[0]) {
        scpi_printf(context, "REG00=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context, "REG00=0x%02X HIZ=%d VINDPM=%d ILIM=%d\r\n",
            regs[0], (regs[0] >> 7) & 0x01, (regs[0] >> 3) & 0x0F, regs[0] & 0x07);
    }

    // REG01: Power-On Config
    if (!regOk[1]) {
        scpi_printf(context, "REG01=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context, "REG01=0x%02X OTG=%d CHG=%d SYS_MIN=%d\r\n",
            regs[1], (regs[1] >> 5) & 0x01, (regs[1] >> 4) & 0x01, (regs[1] >> 1) & 0x07);
    }

    // REG02: Charge Current Control
    if (!regOk[2]) {
        scpi_printf(context, "REG02=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context, "REG02=0x%02X ICHG=%d BCOLD=%d\r\n",
            regs[2], (regs[2] >> 2) & 0x3F, regs[2] & 0x01);
    }

    // REG03: Pre-Charge/Termination Current
    if (!regOk[3]) {
        scpi_printf(context, "REG03=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context, "REG03=0x%02X IPRECHG=%d ITERM=%d\r\n",
            regs[3], (regs[3] >> 4) & 0x0F, regs[3] & 0x0F);
    }

    // REG04: Charge Voltage Control
    if (!regOk[4]) {
        scpi_printf(context, "REG04=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context, "REG04=0x%02X VREG=%d BATLOWV=%d VRECHG=%d\r\n",
            regs[4], (regs[4] >> 2) & 0x3F, (regs[4] >> 1) & 0x01, regs[4] & 0x01);
    }

    // REG05: Charge Termination/Timer Control
    if (!regOk[5]) {
        scpi_printf(context, "REG05=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context, "REG05=0x%02X EN_TERM=%d WDOG=%d EN_TIMER=%d\r\n",
            regs[5], (regs[5] >> 7) & 0x01, (regs[5] >> 4) & 0x03, (regs[5] >> 3) & 0x01);
    }

    // REG06: Boost Voltage/Thermal Regulation
    if (!regOk[6]) {
        scpi_printf(context, "REG06=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context, "REG06=0x%02X BOOSTV=%d BHOT=%d TREG=%d\r\n",
            regs[6], (regs[6] >> 4) & 0x0F, (regs[6] >> 2) & 0x03, regs[6] & 0x03);
    }

    // REG07: Misc Operation Control
    if (!regOk[7]) {
        scpi_printf(context, "REG07=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context, "REG07=0x%02X DPDM=%d TMR2X=%d BATFET=%d INT=%d\r\n",
            regs[7], (regs[7] >> 7) & 0x01, (regs[7] >> 6) & 0x01,
            (regs[7] >> 5) & 0x01, regs[7] & 0x03);
    }

    // REG08: System Status (key register for DPDM result)
    if (!regOk[8]) {
        scpi_printf(context, "REG08=ERR (I2C read failed)\r\n");
    } else {
        const char* vbusStr[] = {"Unknown", "USB_SDP", "Adapter", "OTG"};
        const char* chgStr[] = {"NotChg", "PreChg", "FastChg", "Done"};
        scpi_printf(context, "REG08=0x%02X VBUS=%s CHG=%s DPM=%d PG=%d THERM=%d VSYS=%d\r\n",
            regs[8], vbusStr[(regs[8] >> 6) & 0x03], chgStr[(regs[8] >> 4) & 0x03],
            (regs[8] >> 3) & 0x01, (regs[8] >> 2) & 0x01,
            (regs[8] >> 1) & 0x01, regs[8] & 0x01);
    }

    // REG09: Fault Status — values from centralized reader (faults accumulated)
    if (!regOk[9]) {
        scpi_printf(context, "REG09=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context, "REG09=0x%02X (latched) WDOG_FLT=%d OTG_FLT=%d CHG_FLT=%d BAT_FLT=%d NTC=%d\r\n",
            reg09Latched, (reg09Latched >> 7) & 0x01, (reg09Latched >> 6) & 0x01,
            (reg09Latched >> 4) & 0x03, (reg09Latched >> 3) & 0x01, reg09Latched & 0x03);
        scpi_printf(context, "REG09=0x%02X (current) WDOG_FLT=%d OTG_FLT=%d CHG_FLT=%d BAT_FLT=%d NTC=%d\r\n",
            reg09Current, (reg09Current >> 7) & 0x01, (reg09Current >> 6) & 0x01,
            (reg09Current >> 4) & 0x03, (reg09Current >> 3) & 0x01, reg09Current & 0x03);
    }

    // REG0A: Vendor/Part/Revision (read-only)
    // PN[2:0] bits [7:5]: 001=BQ24296, 011=BQ24297
    // Rev[2:0] bits [2:0]: device revision
    if (!regOk[10]) {
        scpi_printf(context, "REG0A=ERR (I2C read failed)\r\n");
    } else {
        uint8_t pn = (regs[10] >> 5) & 0x07;
        uint8_t rev = regs[10] & 0x07;
        const char* pnStr = (pn == 3) ? "BQ24297" :
                             (pn == 1) ? "BQ24296" : "UNKNOWN";
        scpi_printf(context, "REG0A=0x%02X PN=%d (%s) REV=%d%s\r\n",
            regs[10], pn, pnStr, rev,
            (pn != 3) ? " WARNING: expected BQ24297 (PN=3)" : "");
    }

    if (errCount > 0) {
        scpi_printf(context, "WARNING: %d register(s) returned I2C error\r\n", errCount);
    }

    return SCPI_RES_OK;
}

#if HOOK_BQ_ILIM()
/**
 * SCPI Callback: Set BQ24297 ILIM (input current limit)
 * Command: SYSTem:POWer:BQ:ILIM <value>
 * Values: 0=100mA, 1=150mA, 2=500mA, 3=900mA, 4=1A, 5=1.5A, 6=2A, 7=3A
 */
static scpi_result_t SCPI_SetBQILim(scpi_t * context) {
    int32_t ilim;

    if (!SCPI_ParamInt32(context, &ilim, TRUE)) {
        return SCPI_RES_ERR;
    }

    if (ilim < 0 || ilim > ILim_3000) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    bool success = BQ24297_SetIINLIM((uint8_t)ilim);
    if (!success) {
        LOG_E("SCPI_SetBQILim: I2C write failed for ILIM=%d", (int)ilim);
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    // Verify by reading back
    uint8_t readback;
    if (!BQ24297_Read_I2C(0x00, &readback)) {
        LOG_E("SCPI_SetBQILim: readback failed for REG00");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    uint8_t actual = readback & 0x07;
    uint8_t hiz = (readback >> 7) & 0x01;
    if (actual != (uint8_t)ilim || hiz != 0) {
        LOG_E("SCPI_SetBQILim: verify failed: wrote ILIM=%d, read ILIM=%d HIZ=%d (REG00=0x%02X)",
                 (int)ilim, actual, hiz, readback);
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    // Prevent IINLIM state machine from overriding the manual setting
    tPowerData* pPower = (tPowerData*)BoardData_Get(BOARDDATA_POWER_DATA, 0);
    if (pPower == NULL) {
        LOG_E("SCPI_SetBQILim: power data not available to lock IINLIM state");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }
    pPower->BQ24297Data.iinlimState = IINLIM_STATE_SETTLED;

    scpi_printf(context, "ILIM=%d HIZ=%d Readback=0x%02X OK\r\n", actual, hiz, readback);
    return SCPI_RES_OK;
}
#endif

#if HOOK_BQ_DPDM()
/**
 * SCPI Callback: Force DPDM detection
 * Command: SYSTem:POWer:BQ:DPDM
 * Triggers BQ24297 to re-run D+/D- detection.
 *
 * This is a diagnostic-only command. The detection result (VBUS type from
 * REG08) is printed to the user and then discarded — it does NOT update
 * the BQ24297 status struct or reset the IINLIM state machine. Therefore
 * no automatic current switching occurs based on the result. To change
 * IINLIM after forced DPDM, use SYST:POW:BQ:ILIM manually.
 *
 * WARNING: Forcing DPDM while connected via USB will disrupt communication.
 * DPDM re-detection temporarily resets IINLIM (potentially to 100mA),
 * which can cause VBUS sag and USB disconnect on the host side.
 * A physical cable replug is required to recover USB and restart the
 * IINLIM state machine. Only use when debugging wall charger behavior.
 */
static scpi_result_t SCPI_ForceDPDM(scpi_t * context) {
    // Read REG07
    uint8_t reg7;
    if (!BQ24297_Read_I2C(0x07, &reg7)) {
        scpi_printf(context, "I2C error: cannot read REG07\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    // Set DPDM_EN bit (bit 7) to force detection
    if (!BQ24297_Write_I2C(0x07, reg7 | 0x80)) {
        scpi_printf(context, "I2C error: cannot write REG07\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    // Wait for detection to complete (poll bit 7)
    int timeout = 20;  // 2 seconds max
    uint8_t status = 0;
    bool i2cOk = true;
    do {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (!BQ24297_Read_I2C(0x07, &status)) { i2cOk = false; break; }
        timeout--;
    } while ((status & 0x80) && timeout > 0);

    if (!i2cOk) {
        scpi_printf(context, "I2C error during DPDM polling\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    if (timeout <= 0 && (status & 0x80)) {
        scpi_printf(context, "DPDM timeout\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    // Read result from REG08
    uint8_t reg8;
    const char* vbusStr[] = {"Unknown", "USB_SDP", "Adapter", "OTG"};

    if (!BQ24297_Read_I2C(0x08, &reg8)) {
        scpi_printf(context, "DPDM complete but REG08 read failed\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    uint8_t vbusStat = (reg8 >> 6) & 0x03;
    scpi_printf(context, "DPDM complete: VBUS=%s (%d), REG08=0x%02X\r\n",
             vbusStr[vbusStat], vbusStat, reg8);
    return SCPI_RES_OK;
}
#endif

/**
 * SCPI Callback: Clear accumulated BQ24297 faults
 * Command: SYSTem:POWer:BQ:FAULT:CLEar
 */
static scpi_result_t SCPI_ClearBQFaults(scpi_t * context) {
    (void)context;
    BQ24297_ClearAccumulatedFaults();
    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Comprehensive BQ24297 diagnostics report
 * Command: SYSTem:POWer:BQ:DIAGnostics?
 * Returns: Multi-section human-readable diagnostic dump
 */
static scpi_result_t SCPI_GetBQDiagnostics(scpi_t * context) {
    tPowerData* pPower = (tPowerData*)BoardData_Get(
            BOARDDATA_POWER_DATA,
            0);
    if (pPower == NULL) {
        LOG_E("SCPI_GetBQDiagnostics: power data not available");
        scpi_printf(context, "Power data not available\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }
    tBQ24297Data* pBQ = &pPower->BQ24297Data;

    // Refresh cached status from hardware. Use UpdateBatteryStatus (not the
    // bare UpdateStatus) so batPresent/chargeAllowed are recomputed from live
    // NTC+voltage — they are otherwise only computed once at boot, so this
    // diagnostic would print a stale battery-presence after a runtime
    // insert/remove (stale-global audit). The ChargeEnable re-enforce inside
    // only fires when chargeAllowed actually changes, so steady-state polling
    // has no side effect.
    BQ24297_UpdateBatteryStatus();

    // --- [Battery] ---
    scpi_printf(context, "[Battery]\r\n");
    scpi_printf(context, "  Voltage: %.2fV | Charge: %d%% | Low: %s\r\n",
        pPower->battVoltage, pPower->chargePct,
        pPower->battLow ? "Yes" : "No");
    scpi_printf(context, "  Present: %s | Charge allowed: %s\r\n",
        pBQ->status.batPresent ? "Yes" : "No",
        pBQ->chargeAllowed ? "Yes" : "No");

    // --- [BQ24297 Registers] ---
    scpi_printf(context, "[BQ24297 Registers]\r\n");

    // Read raw registers for fields not in status struct
    uint8_t reg00, reg01, reg07, reg08;
    bool reg00Ok = BQ24297_Read_I2C(0x00, &reg00);
    bool reg01Ok = BQ24297_Read_I2C(0x01, &reg01);
    bool reg07Ok = BQ24297_Read_I2C(0x07, &reg07);
    bool reg08Ok = BQ24297_Read_I2C(0x08, &reg08);

    // Read REG09 through centralized reader (accumulates faults properly)
    uint8_t reg09Latched = 0, reg09Current = 0;
    bool reg09Ok = BQ24297_ReadFaultReg(&reg09Latched, &reg09Current);
    uint8_t reg09 = reg09Ok ? reg09Current : 0xFF;

    const char* iinlimStr[] = {"100mA","150mA","500mA","900mA","1A","1.5A","2A","3A"};
    if (!reg00Ok) {
        scpi_printf(context, "  REG00=ERR (I2C read failed)\r\n");
    } else {
        uint8_t vindpm = (reg00 >> 3) & 0x0F;
        uint8_t iinlim = reg00 & 0x07;
        scpi_printf(context,
            "  REG00=0x%02X (Input):  HIZ=%d | VINDPM=%dmV (%d) | IINLIM=%s (%d)\r\n",
            reg00, (reg00 >> 7) & 1, 3880 + vindpm * 80, vindpm,
            iinlimStr[iinlim], iinlim);
    }

    if (!reg01Ok) {
        scpi_printf(context, "  REG01=ERR (I2C read failed)\r\n");
    } else {
        uint8_t sysMin = (reg01 >> 1) & 0x07;
        scpi_printf(context,
            "  REG01=0x%02X (Config): OTG=%d | CHG=%d | SYS_MIN=%dmV (%d)\r\n",
            reg01, (reg01 >> 5) & 1, (reg01 >> 4) & 1, 3000 + sysMin * 100, sysMin);
    }

    if (!reg07Ok) {
        scpi_printf(context, "  REG07=ERR (I2C read failed)\r\n");
    } else {
        scpi_printf(context,
            "  REG07=0x%02X (Misc):   DPDM=%d | BATFET=%s (%d)\r\n",
            reg07, (reg07 >> 7) & 1,
            (reg07 & 0x20) ? "Disabled" : "Enabled", (reg07 >> 5) & 1);
    }

    const char* vbusStr[] = {"Unknown","USB_SDP","Adapter","OTG"};
    const char* chgStr[] = {"Not charging","Pre-charge","Fast charge","Charge done"};
    if (!reg08Ok) {
        scpi_printf(context, "  REG08=ERR (I2C read failed)\r\n");
    } else {
        uint8_t vbusStat = (reg08 >> 6) & 0x03;
        uint8_t chgStat = (reg08 >> 4) & 0x03;
        scpi_printf(context,
            "  REG08=0x%02X (Status): VBUS=%s (%d) | Charge=%s (%d) | PG=%d | DPM=%d | THERM=%d | VSYS=%d\r\n",
            reg08, vbusStr[vbusStat], vbusStat, chgStr[chgStat], chgStat,
            (reg08 >> 2) & 1, (reg08 >> 3) & 1, (reg08 >> 1) & 1, reg08 & 1);
    }

    const char* chgFaultStr[] = {"Normal","Input fault","Thermal","Timer"};
    const char* ntcFaultStr[] = {"Ok","Hot","Cold","Hot/Cold"};
    if (!reg09Ok) {
        scpi_printf(context, "  REG09=ERR (I2C read failed)\r\n");
    } else {
        uint8_t chgFault = (reg09 >> 4) & 0x03;
        uint8_t ntcFault = reg09 & 0x03;
        scpi_printf(context,
            "  REG09=0x%02X (Faults): Watchdog=%d | OTG=%d | CHG=%s (%d) | BAT=%d | NTC=%s (%d)\r\n",
            reg09, (reg09 >> 7) & 1, (reg09 >> 6) & 1,
            chgFaultStr[chgFault], chgFault, (reg09 >> 3) & 1,
            (ntcFault < 4) ? ntcFaultStr[ntcFault] : "Fault", ntcFault);
    }

    // --- [Accumulated Faults] ---
    {
        const char* chgFaultAccStr[] = {"Normal","Input fault","Thermal","Timer"};
        const char* ntcFaultAccStr[] = {"Ok","Hot","Cold","Hot/Cold"};
        uint8_t chgA = (uint8_t)pBQ->status.chgFaultAccum;
        uint8_t ntcA = (uint8_t)pBQ->status.ntcFaultAccum;
        scpi_printf(context, "[Accumulated Faults]\r\n");
        scpi_printf(context, "  Watchdog=%d | OTG=%d | CHG=%s (%d) | BAT=%d | NTC=%s (%d)\r\n",
            pBQ->status.watchdog_faultAccum ? 1 : 0,
            pBQ->status.otg_faultAccum ? 1 : 0,
            (chgA < 4) ? chgFaultAccStr[chgA] : "Unknown", chgA,
            pBQ->status.bat_faultAccum ? 1 : 0,
            (ntcA < 4) ? ntcFaultAccStr[ntcA] : "Unknown", ntcA);
    }

    // --- [GPIO] ---
    scpi_printf(context, "[GPIO]\r\n");
    scpi_printf(context, "  STAT (RH11): %d (%s) [%s]\r\n",
        (int)BATT_MAN_STAT_Get(),
        BATT_MAN_STAT_Get() ? "Not charging" : "Charging",
        (TRISH >> 11) & 1 ? "Input" : "Output");
    scpi_printf(context, "  OTG  (RK5):  %d (%s) [%s]\r\n",
        (int)BATT_MAN_OTG_Get(),
        BATT_MAN_OTG_Get() ? "HIGH" : "LOW",
        (TRISK >> 5) & 1 ? "Input" : "Output");
    scpi_printf(context, "  INT  (RA4):  %d [%s]\r\n",
        (int)BATT_MAN_INT_Get(),
        (TRISA >> 4) & 1 ? "Input" : "Output");

    // --- [IINLIM State Machine] ---
    scpi_printf(context, "[IINLIM State Machine]\r\n");
    const char* iinlimStateStr[] = {"IDLE","WAIT_DPDM","WAIT_USB","SETTLED"};
    uint8_t stateIdx = (uint8_t)pBQ->iinlimState;
    scpi_printf(context, "  State: %s (%d) | Last VBUS: %s\r\n",
        stateIdx < 4 ? iinlimStateStr[stateIdx] : "UNKNOWN", stateIdx,
        pBQ->iinlimLastVbus ? "Yes" : "No");

    // --- [Power] ---
    scpi_printf(context, "[Power]\r\n");
    const char* powerStateStr[] = {"STANDBY","POWERED_UP","POWERED_UP_EXT_DOWN"};
    const char* extPowerStr[] = {"NONE","UNKNOWN","CHARGER_1A","CHARGER_2A","USB_100MA","USB_500MA"};
    uint8_t ps = (uint8_t)pPower->powerState;
    uint8_t ep = (uint8_t)pPower->externalPowerSource;
    scpi_printf(context, "  State: %s (%d) | Ext power: %s (%d)\r\n",
        ps < 3 ? powerStateStr[ps] : "UNKNOWN", ps,
        ep < 6 ? extPowerStr[ep] : "UNKNOWN", ep);

    USBHS_VBUS_LEVEL vbusLevel = PLIB_USBHS_VBUSLevelGet(USBHS_ID_0);
    const char* vbusLevelName;
    switch (vbusLevel) {
        case USBHS_VBUS_SESSION_END:      vbusLevelName = "SessionEnd"; break;
        case USBHS_VBUS_BELOW_AVALID:     vbusLevelName = "BelowAValid"; break;
        case USBHS_VBUS_BELOW_VBUSVALID:  vbusLevelName = "BelowVBUSValid"; break;
        case USBHS_VBUS_VALID:            vbusLevelName = "Valid"; break;
        default:                          vbusLevelName = "Unknown"; break;
    }
    scpi_printf(context, "  VBUS: %s | Level: %s (0x%02X) | USB configured: %s\r\n",
        UsbCdc_IsVbusDetected() ? "Yes" : "No",
        vbusLevelName,
        (unsigned)vbusLevel,
        UsbCdc_IsConfigured() ? "Yes" : "No");

    return SCPI_RES_OK;
}

#if HOOK_TEST_PATTERN()
static scpi_result_t SCPI_SetTestPattern(scpi_t * context) {
    int32_t pattern;
    if (!SCPI_ParamInt32(context, &pattern, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (pattern < 0 || pattern > 6) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    Streaming_SetTestPattern((uint32_t)pattern);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetTestPattern(scpi_t * context) {
    SCPI_ResultInt32(context, (int32_t)Streaming_GetTestPattern());
    return SCPI_RES_OK;
}
#endif

#if HOOK_STREAM_BENCHMARK()
static scpi_result_t SCPI_SetBenchmarkMode(scpi_t * context) {
    int32_t val;
    if (!SCPI_ParamInt32(context, &val, TRUE)) return SCPI_RES_ERR;
    if (val < 0 || val > BENCHMARK_PIPELINE) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    // Block changes while streaming
    StreamingRuntimeConfig* pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    /* #844: `||`, not `&&` -- this guard was the one holdout from the form
     * every other stream-state guard uses (#116 and its mirrors all say so
     * explicitly). IsEnabled and Running are set in SEPARATE steps at start,
     * so an `&&` test reads false for the whole interval between them, and
     * SYST:STR:BENCH lands in it: the START has already committed the rate
     * that benchmark mode admitted, and flipping the mode there leaves the
     * session running with a benchmark-only rate while reporting itself as a
     * normal capped session. Refusing in the transition window costs nothing
     * -- SYST:STR:THRoughput restores the mode through
     * Streaming_TestModeRestore (#1504), not through this callback. */
    /* Test and store in ONE critical section. The `||` above closes the window
     * on START's side; this closes it on THIS side. Without it the sequence
     * inverts: this task reads the flags as idle, a START on the OTHER SCPI
     * transport preempts it (USB is pri 7, WiFi pri 2, so either can preempt
     * the other) and arms a session, and the write below then lands on a
     * RUNNING stream -- the very state the guard exists to refuse. A guard
     * that only reads is half a guard.
     *
     * The SCPI error is raised outside the section (the #759 pattern). */
    bool rejectStreaming = false;
    taskENTER_CRITICAL();
    if (pStreamCfg->IsEnabled || pStreamCfg->Running) {
        rejectStreaming = true;
    } else {
        Streaming_SetBenchmarkMode((uint32_t)val);
    }
    taskEXIT_CRITICAL();

    if (rejectStreaming) {
        SCPI_ExecutionError(context, "SYST:STR:BENCH: cannot change while streaming");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetBenchmarkMode(scpi_t * context) {
    SCPI_ResultInt32(context, (int32_t)Streaming_GetBenchmarkMode());
    return SCPI_RES_OK;
}
#endif

/**
 * Self-contained throughput benchmark.
 * Syntax: SYST:STR:THRoughput <freq>,<duration_sec>
 *
 * Uses current interface (SYST:STR:INT), format (SYST:STR:FOR), and
 * enabled channels. Enables benchmark mode (uncapped freq) and test
 * pattern 2 (midscale) automatically. Streams for <duration_sec>,
 * stops, and returns all stats in the response.
 *
 * Example: SYST:STR:THRoughput 5000,10
 *   → streams at 5kHz for 10s, returns results
 */
// Shared streaming-buffer setup (partition + DMA pool + sample pool).  Defined
// near SCPI_MemAutoBalance; forward-declared here for the throughput bench, the
// WiFi finder, and SCPI_StartStreaming, which all route through it.
typedef enum {
    PREP_LAYOUT_STREAM = 0,   /* a stream: START, SYST:MEM:AUTO */
    PREP_LAYOUT_IDLE,         /* no stream being set up (#1279) */
    PREP_LAYOUT_MEASURE       /* a link measurement: THRoughput, WIFI:FIND (#1714) */
} PrepLayout;
static bool PrepareStreamingBuffers(uint32_t poolCount, size_t sampleElemSize,
                                    PrepLayout layout);

// #520/Qodo: PrepareStreamingBuffers() quiesces SD by forcing WRITE->NONE so
// f_write can't be mid-DMA during the coherent-pool reset (see
// SCPI_QuiesceAndResetCoherentPool).  SCPI_StartStreaming re-enables SD after
// (it may be streaming TO the card), but the WiFi finder and THR benchmark do
// NOT target SD — so they must save the user's prior SD mode before the prepare
// and restore it after, or running either command would silently disable SD
// logging.  (BoardRunTimeConfig_Get never returns NULL — it indexes a static
// array; no NULL check per the project invariant.)
static sd_card_manager_mode_t SaveSdMode(void) {
    sd_card_manager_settings_t* pSd =
            BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    return pSd->mode;
}
/* Defined below, next to the START refusal paths that are its other callers.
 * Declared here because the two direct-poke session paths (SYST:STR:THRoughput
 * and SYST:STR:WIFI:FINd?) need it at their teardown -- see #870 at those call
 * sites. */
static void SCPI_ClearStreamingOperBits(StreamingRuntimeConfig *cfg);

static void RestoreSdMode(sd_card_manager_mode_t savedMode) {
    sd_card_manager_settings_t* pSd =
            BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    if (pSd->mode != savedMode) {
        pSd->mode = savedMode;
        sd_card_manager_UpdateSettings(pSd);
    }
}

// StreamingRuntimeConfig.Frequency is uint64_t — non-atomic on PIC32MZ, so the
// benchmark/finder paths read/write it through a critical section per the
// project atomicity rule (docs/MCU_REFERENCE.md / Compliance ID 8).  These run in SCPI task
// context (one-shot commands, not a hot ISR path) so the latency cost is nil.
static inline uint64_t StreamFreq_Get(const StreamingRuntimeConfig* c) {
    taskENTER_CRITICAL();
    uint64_t f = c->Frequency;
    taskEXIT_CRITICAL();
    return f;
}
static inline void StreamFreq_Set(StreamingRuntimeConfig* c, uint64_t f) {
    taskENTER_CRITICAL();
    c->Frequency = f;
    taskEXIT_CRITICAL();
}

/* #850: the shared refusal. SCPI_StartStreaming does NOT go through the
 * runner (it must parse before claiming -- see its wrapper), so without this
 * the two refusal sites would drift apart and an operator could not tell them
 * apart in the log.
 *
 * #977: STREAM_START_CLAIM_BUSY now also means "a guarded config change holds
 * the interlocked claim", so the wording names both holders. Which one it was
 * is logged by Streaming_BeginSessionStart one line earlier (streaming.c), the
 * same arrangement SCPI_RejectCfgClaim uses on the other side. The error code
 * is unchanged: -200, which is what the arm-time cfgChanging refusal this
 * supersedes already answered -- the difference is that the refusal now lands
 * before PrepareStreamingBuffers instead of after it. */
static scpi_result_t SCPI_RefuseSessionStartBusy(scpi_t * context,
                                                 const char *what) {
    /* 105 characters at the longest `what` this is called with
     * ("SYSTem:STReam:THRoughput", 24), against Logger.c's usable 125.
     * "on the other SCPI transport" was dropped to fit rather than "Retry.":
     * the remedy is the actionable half, and WHICH transport holds it is in
     * the Streaming_Begin* line this one follows. */
    LOG_E("%s refused (#850/#977): another session start or config change is "
          "in flight. Retry.", what);
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return SCPI_RES_ERR;
}

/* #1506: no session starts while an iperf2 run is active -- the mirror of
 * Iperf2_RefuseIfStreaming, which refuses every iperf2 start while a session
 * is live.
 *
 * CALL IT WITH THE SESSION-START CLAIM HELD. While it is held the #1358
 * dispatch gate refuses every SYST:WIFI:IPERF:* command (all untagged), and an
 * iperf2 command already in its callback is counted in flight, so the claim is
 * BUSY. No run can therefore begin between this read and the session arming.
 *
 * NOT COVERED: the end of a run. Iperf2_IsActive() reads false as soon as the
 * run ends, but the WiFi hard reset that follows it (MaybeAutoReset, on by
 * default) is queued and runs later on the WifiTask, so a session started in
 * that short window can still lose its WiFi to the reset. The same holds for
 * every other queued WiFi teardown (LAN:APPLY, LAN:HRESet, the HIF-layer
 * reset).
 *
 * Every session, not only a WiFi one, so the pair is symmetric:
 * Iperf2_RefuseIfStreaming refuses whatever the interface, and an SD session
 * shares SPI4 with the WINC as well. */
static bool SCPI_RefuseSessionStartIfIperf(scpi_t * context, const char *what) {
    if (!Iperf2_IsActive()) {
        return false;
    }
    LOG_E("%.40s refused (#1506): an iperf2 run is active. "
          "SYST:WIFI:IPERF:STOP first.", what);
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return true;
}

/* --- #850: the session-start claim runner ---------------------------------
 *
 * Every command that arms a streaming session runs its body through here, so
 * two of them can never be in flight at once. Rationale and the list of arm
 * sites: the StreamingStartClaim block comment in streaming.h.
 *
 * The claim is taken and released in ONE place, with the command body passed
 * in. That is the property #857's SCPI_MemRunClaimed established and the
 * reason this is a runner rather than a take/release pair pasted into three
 * functions: SCPI_StartStreaming alone has more than twenty return sites, and
 * a claim released at only nineteen of them would wedge every subsequent
 * START until reboot. Each body keeps its own error returns and cannot leak
 * the claim.
 *
 * `body` and `what` are deliberately not NULL-checked: every caller is a
 * three-line wrapper in this file passing a named static function and a string
 * literal, so a NULL is a compile-time impossibility rather than a runtime
 * one. Same reasoning, and the same statement of it, as SCPI_MemRunClaimed.
 */
/* #1120: tentative (no-initializer) forward declarations, so the runner below
 * can take the stop pin itself. This is legal C: a file-scope static may have
 * any number of declarations without an initializer, and they all name the
 * same object as the one initialized definition. (#1201: this used to defer
 * the argument to "the #938 block further down", which was FindMeasureStep's
 * own copy of these declarations -- #1201 deleted that block, because the
 * function no longer reads either global, so the argument is stated here
 * instead of pointed at.) Needed here because
 * SCPI_RunSessionStartClaimed is defined earlier in this file than the
 * definitions next to SCPI_StartStreaming's #861 guard, and must observe the
 * same stop-requested generation they do. */
static volatile uint32_t gStreamStopGen;
static volatile uint32_t gStreamStopsActive;

/* #1201: "has a stop been requested since this command pinned?" -- the ONE
 * implementation of the three-term test.
 *
 * It existed TWICE before this, copy-pasted: in SCPI_StartStreamingClaimed off
 * its pinned locals, and in FindMeasureStep off the sweep's basis. Both are
 * replaced by a call to this. Two sites that had NO copy gain one -- the
 * SYSTem:STReam:THRoughput arm, and the finder's post-observation check -- and
 * those two facts are related rather than coincidental: a test that has to be
 * re-typed to be reused is a test that does not get reused. Writing it once is
 * most of why the two missing sites are cheap to add.
 *
 * Returns THE ANSWER, and through *outStopInFlight the one refinement both
 * existing callers need: whether the stop is still RUNNING, as opposed to
 * having begun and finished inside the window. Only the log message
 * distinguishes those, so it is an out-param while the predicate's answer is
 * the return value -- the same split FindMeasureStep's own *outStopRequested
 * already uses, and it keeps the call reading as the predicate it is.
 *
 * ⛔ CALL IT WITH A CRITICAL SECTION ALREADY HELD. It deliberately does not
 * take one itself, and that is the one property this factoring must not
 * "tidy": at the arm sites the reads have to be inside the SAME section that
 * publishes IsEnabled, which is what makes the answer USABLE rather than
 * merely atomic -- a stop cannot then slip between the test and the publish. A
 * section acquired in here would make each call atomic and reopen precisely
 * that window, so a caller holding none gets a correct value of a useless
 * instant. Each load is individually atomic on PIC32MZ anyway
 * (docs/MCU_REFERENCE.md, "Atomicity & Concurrency Rules", first bullet); the
 * section exists to make the PAIR describe ONE INSTANT, which is #969's fix.
 *
 * The three terms, each covering a case the other two cannot -- the full
 * argument lives at gStreamStopsActive's definition and is not restated here:
 *   pinnedActive        a stop was ALREADY RUNNING when this command pinned,
 *                       and finished before this check. The other two miss it:
 *                       the count is back to zero and the generation was
 *                       bumped BEFORE the pin, so it compares equal.
 *   gStreamStopsActive  a stop is running RIGHT NOW, so it will clear
 *                       IsEnabled after we publish it.
 *   gStreamStopGen      a stop began and ended entirely inside the window --
 *                       the original #861 case.
 * Term order and short-circuiting are kept exactly as both copies had them, so
 * this is a textual no-op at the two existing sites rather than a rewrite that
 * happens to agree. */
static inline bool StopRequestedSince(uint32_t pinnedGen, bool pinnedActive,
                                      bool *outStopInFlight) {
    const bool inFlight = pinnedActive || (gStreamStopsActive != 0u);
    *outStopInFlight = inFlight;
    return inFlight || (gStreamStopGen != pinnedGen);
}

static scpi_result_t SCPI_RunSessionStartClaimed(scpi_t * context,
                                                 scpi_result_t (*body)(scpi_t *,
                                                                       uint32_t,
                                                                       bool),
                                                 const char *what) {
    /* #1120: THE STOP PIN IS TAKEN HERE, AS THIS RUNNER'S FIRST ACTION, and
     * passed to `body` as real parameters.
     *
     * It must precede Streaming_BeginSessionStart() because that call can
     * itself REFUSE: once the claim is held a call on the other transport
     * already answers -200, so the claim is an observable effect of this
     * command, and a stop landing during claim acquisition would be invisible
     * to any pin taken later. That is #973's conclusion, reached for the
     * finder; taking the pin in the runner gives it to every body routed
     * through here instead of to one of them.
     *
     * One critical section, because the pair has to describe a single instant
     * rather than two.
     *
     * What remains ahead of this line is the gap between the registered
     * callback's entry and this statement, and that is not a window to be
     * closed: a preemption there orders the stop before this command did
     * anything at all, which is what "before" means. Same non-window
     * SCPI_StartStreaming documents at its own pin.
     *
     * ⭐ This REPLACES #973's file-scope mailbox
     * (gWifiFindPinStopGen/gWifiFindPinStopActive/gWifiFindPinOwner, deleted
     * by this change). A mailbox written outside the #850 claim is clobberable
     * by a concurrent call on the other transport, which is why it needed an
     * owner stamp and a refusal path; a stack-resident pin threaded as an
     * argument has no cross-transport clobber hazard to guard against, so both
     * the stamp and the refusal go away rather than being re-derived for the
     * next command added here. */
    uint32_t stopGenPinned;
    bool     stopActivePinned;
    taskENTER_CRITICAL();
    stopGenPinned    = gStreamStopGen;
    stopActivePinned = (gStreamStopsActive != 0u);
    taskEXIT_CRITICAL();

    if (Streaming_BeginSessionStart() != STREAM_START_CLAIM_OK) {
        return SCPI_RefuseSessionStartBusy(context, what);
    }
    if (SCPI_RefuseSessionStartIfIperf(context, what)) {
        Streaming_EndSessionStart();
        return SCPI_RES_ERR;
    }
    scpi_result_t result = body(context, stopGenPinned, stopActivePinned);
    Streaming_EndSessionStart();
    return result;
}

/* #850: the session-start claim is taken by the SCPI_RunThroughputBench wrapper
 * below, which is the only caller of this body. */
static scpi_result_t SCPI_RunThroughputBenchClaimed(scpi_t * context,
                                                    uint32_t stopGenPinned,
                                                    bool stopActivePinned) {
    /* #1201 + #1226: the pin #1120 made available is ACTED ON at this
     * command's arm, through the shared StopRequestedSince() predicate.
     *
     * TWO ISSUES CONVERGED HERE and both reasons are kept, because they are
     * different hazards that happen to need the same test:
     *   #1226  a POWER-OFF advances gStreamStopGen to cancel any arm still in
     *          its setup window. Without this check a benchmark that was in
     *          setup when the button was pressed arms in STANDBY with the
     *          rails off and samples for up to 60 s.
     *   #1201  a SYST:STR:STOP that completes in the same window was lost, so
     *          the bench streamed for up to its full duration after the
     *          operator asked it to stop, and the command returned OK.
     * #1226 implemented the three terms inline here, which was the THIRD
     * copy of them in this file; main's own comment anticipated that "#1201 /
     * PR #1215 generalises the same check into one StopRequestedSince()
     * predicate", and that is what this is. The predicate is unchanged by the
     * merge -- only this call site stops carrying its own copy.
     *
     * ⭐ THIS IS A BEHAVIOUR CHANGE AT THIS COMMAND'S ARM, taken on purpose,
     * and this file already contains the rule for when that is allowed. The
     * #868/#891/#895 comment at the arm below declines to inherit the finder's
     * inputs-present test and the finder's split refusal token "by symmetry",
     * on the ground that each would be a NEW refusal on a command that has
     * always accepted the case, and so belongs at this command's own front
     * door as a deliberate change. That rule is honoured, not bypassed: this
     * IS that deliberate change, made because a stop is categorically unlike
     * the other two.
     *
     * Why categorically. #891 was declined here because this command's output
     * is the sample and byte count it measured, which stays TRUE of a run with
     * nothing enabled -- empty, not wrong. A stop is not a consistency
     * failure, it is an explicit operator instruction, and the failure it
     * leaves is not an empty measurement: the bench goes on to stream AFTER
     * the operator asked it to stop. No reading of "the counts are still true"
     * excuses that. So the symmetry argument that declined #891 does not reach
     * this, which is exactly why this one is taken and those two stay
     * declined. */

    int32_t freq, duration;
    if (!SCPI_ParamInt32(context, &freq, TRUE)) return SCPI_RES_ERR;
    if (!SCPI_ParamInt32(context, &duration, TRUE)) return SCPI_RES_ERR;

    if (freq < 1 || freq > 100000 || duration < 1 || duration > 60) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }

    StreamingRuntimeConfig* pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    if (pStreamCfg->Running) {
        SCPI_ExecutionError(context, "SYST:STR:THR: streaming already active");
        return SCPI_RES_ERR;
    }

    // Check power state
    const tPowerData *pPowerState = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    if (pPowerState == NULL ||
        (pPowerState->powerState != POWERED_UP && pPowerState->powerState != POWERED_UP_EXT_DOWN)) {
        LOG_E("Throughput benchmark rejected: device must be powered up");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }

    // Save previous state to restore after benchmark.  Frequency/ClockPeriod
    // are saved too: this command pokes them below and a later no-arg
    // SYST:STR:START reuses cfg->Frequency, so leaving the bench rate behind
    // would silently become the next stream's rate (Qodo #521, same class as
    // the WiFi finder).
    StreamingTestMode savedTestMode;            // #1504: mode, pattern AND forced flag
    Streaming_TestModeSave(&savedTestMode);
    uint64_t savedFrequency = StreamFreq_Get(pStreamCfg);   // Frequency is uint64_t — no truncation
    uint32_t savedClockPeriod = pStreamCfg->ClockPeriod;
    /* #730/#733: this path restores ClockPeriod below, so the rate-configured
     * flag must be restored with it — otherwise a benchmark on a fresh boot
     * leaves it set over the meaningless boot default. */
    bool savedRateConfigured = Streaming_IsRateConfigured();

    // Enable benchmark mode + test pattern
    Streaming_SetBenchmarkMode(BENCHMARK_NOCAP);
    Streaming_SetTestPattern(2);  // midscale

    // Clear stats
    Streaming_ClearStats();
    AInSampleList_PoolResetMaxUsed();

    // Save SD mode: PrepareStreamingBuffers quiesces SD (WRITE->NONE) and THR
    // doesn't stream to SD, so restore it on every exit below (Qodo #521).
    sd_card_manager_mode_t savedSdMode = SaveSdMode();

    /* #868: hoisted out of the block below so the arm point re-checks the
     * enabled-channel set against the SAME board config and runtime array the
     * mapping was built from, rather than against a second lookup.  (They are
     * singleton accessors, so a second lookup would return the same pointers;
     * using one pair is what makes that visible instead of assumed.)  The
     * later `pBoardConfig` fetch this replaces was that second lookup. */
    volatile AInRuntimeArray* pRtAin =
        BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);
    const tBoardConfig* pBoardConfig = BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    uint64_t mappingSelAtBuild = 0;

    // Establish the buffer partition + sample pool that the cfg-poke start
    // below does NOT do on its own (this was a latent bug — THR relied on a
    // prior STR:START having partitioned; standalone it streamed 0 bytes, the
    // same #520 failure mode).  Shared helper, same path as StartStreaming.
    {
        Streaming_BuildChannelMapping(pBoardConfig, (const AInRuntimeArray*)pRtAin);
        /* #868: the enabled-channel set this mapping -- and the sample-pool
         * partition sized from its count, carved just below -- was built from.
         * Read back FROM the mapping, never recomputed here: a recompute
         * samples the runtime config a second time, and a preemption in
         * between would record the NEW set as this mapping's provenance and
         * defeat the arm-point check (the #846 reasoning, verbatim from
         * SCPI_StartStreamingClaimed). */
        mappingSelAtBuild = Streaming_GetChannelMappingSelection();
        const AInChannelMapping* chMap = Streaming_GetChannelMapping();
        uint8_t ec = (chMap != NULL) ? chMap->count : 0u;
        const bool dioInSet = Streaming_SessionLogsDio();   /* #1570 */
        MemoryConfig* mcfg = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
        if (!PrepareStreamingBuffers(mcfg->samplePoolCount,
                                     AInSampleList_StreamElementSize(ec, dioInSet),
                                     PREP_LAYOUT_MEASURE)) {
            Streaming_TestModeRestore(&savedTestMode);
            StreamFreq_Set(pStreamCfg, savedFrequency);     // no-op here (poke is later), kept for consistency
            pStreamCfg->ClockPeriod = savedClockPeriod;
            Streaming_RestoreRateConfigured(savedRateConfigured);   /* #730 */
            RestoreSdMode(savedSdMode);
            SCPI_ExecutionError(context, "SYST:STR:THR: buffer prepare failed");
            return SCPI_RES_ERR;
        }
        /* #1570: after the quiesce above, so no set of an earlier session
         * is ever read with this session's layout. */
        Streaming_SetDioInSet(dioInSet);
        /* #1621/#1641 (fw#1643 r1): the ring metrics cover THIS session, as
         * at START -- after the re-partition, before the first arm. */
        sd_card_manager_ResetRingMetrics();
        UsbCdc_ResetRingMetrics();
    }

    // Set frequency and start
    uint32_t clkFreq = TimerApi_FrequencyGet(pBoardConfig->StreamingConfig.TimerIndex);
    // PIC32MZ type-B timer counts 0..PR inclusive (PR+1 cycles per match).
    uint32_t periodCycles = (clkFreq + freq - 1) / freq;
    if (periodCycles < 2) periodCycles = 2;
    /* #847: this is an ARM, so it observes the config-change claim exactly as
     * SCPI_StartStreaming's does -- and, like #848 made START do, it makes ALL
     * of its shared-config writes inside the SAME critical section as the
     * claim test. Checking the claim only at the publish, with ClockPeriod and
     * Frequency already written above it, leaves a refused arm having mutated
     * the config anyway and then restoring saved values over whatever else
     * moved (Qodo). Frequency is uint64_t, so the section is what makes that
     * store atomic too -- assigned directly here rather than through
     * StreamFreq_Set, which would merely nest another critical section.
     *
     * On the refused path nothing was written, so the "failed to start" branch
     * below restores values that never changed -- correct, and a no-op.
     *
     * The refusal leaves IsEnabled false, so Streaming_Stop() does nothing
     * (Running is already false) and Streaming_Start() skips its
     * `if (IsEnabled)` session setup: RUNNING STAYS FALSE, which is the
     * condition that branch tests. Streaming_Start() does still drain the
     * sample queues and invalidate BOARDDATA_AIN_LATEST on the way through --
     * NOT "the same work a STOP does" (Streaming_Stop is itself a no-op when
     * Running is false); it is the same work the NEXT successful start would
     * do, and with no session running it can only discard stale samples. */
    bool cfgBusy;
    bool mappingMoved = false;
    bool stopInFlight = false;
    bool stopRequested = false;
    taskENTER_CRITICAL();
    /* #1201/#1226: computed FIRST, ahead of cfgBusy, matching the ordering
     * both other arms use -- so a stop or power-off that landed anywhere in
     * this command's window is reported as itself rather than folded into
     * whichever consistency check also happens to be true at the time. Inside
     * this section, not before it, for the reason StopRequestedSince states:
     * the answer is only usable if nothing can slip between the test and the
     * publish below. #1226's inline three-term copy is replaced by the
     * predicate; the terms and their order are identical, so this is a
     * textual change at this site and not a behavioural one. */
    stopRequested = StopRequestedSince(stopGenPinned, stopActivePinned,
                                       &stopInFlight);
    cfgBusy = Streaming_ConfigChangeInProgress();
    if (!cfgBusy) {
        /* #868: the enabled-channel set moved after this command built its
         * mapping and partitioned the sample pool from that mapping's count.
         * Streaming_ConfigChangeInProgress() above does NOT cover it: that
         * catches only a change in flight AT THIS INSTANT (the #847
         * setter-side hazard), and a change that already COMPLETED -- claim
         * taken and released inside this command's build-to-arm window --
         * leaves it reading false.  Same fingerprint, same reasoning and same
         * placement as SCPI_StartStreamingClaimed's #846 check: computed HERE,
         * inside the section that publishes IsEnabled, because computing it
         * outside would only shrink the window rather than close it.
         *
         * Refuse rather than rebuild, for the same reason START does: the
         * sample pool above was already carved from the OLD mapping's count,
         * so a mapping rebuilt here would describe a set the partition was not
         * sized for -- worse than the stale mapping it replaced.
         *
         * #891 deliberately adds NO inputs-present test here, though the WiFi
         * finder's arm now has one.  The difference is what each command
         * promises: the finder refuses at its front door when no ADC channel
         * is enabled, so an arm-time re-check RESTORES an invariant it already
         * advertises, and its OUTPUT is a recommended rate -- derived from a
         * stream that would carry no channels, i.e. wrong rather than empty.
         * This benchmark has never had such a front door, and its output is
         * the sample/byte count it measured, which stays true of a run with
         * nothing enabled.  Refusing here would therefore be a NEW refusal on
         * a command that has always accepted this, so if it is ever wanted it
         * belongs at this command's front door as a deliberate behaviour
         * change -- not inherited from the finder's arm by symmetry.
         *
         * #895 likewise changes NOTHING here, for reasons of the same shape.
         * It splits the finder's single refusal token in two -- START_REFUSED
         * when the sweep's first arm was withheld, START_FAIL when a later
         * one was -- because a five-field reply reporting one token for both
         * cannot be told apart by a client, and the finder's own front door
         * already refuses the empty-input case outright, so its reply
         * contract is where the inconsistency showed.  This command has no
         * reason token to split: its output is the sample and byte counts it
         * measured, a refused arm simply ends the run, and the counts
         * themselves already say whether anything was measured.  Adding a
         * token here would be new reply syntax on a command nothing asked to
         * change -- again a deliberate behaviour change belonging at its own
         * front door, not inherited by symmetry. */
        /* #1570 audit: a BENCH change in the window moves the DIO layout. */
        mappingMoved = (Streaming_ComputeChannelSelection(
                                pBoardConfig, (const AInRuntimeArray*)pRtAin)
                        != mappingSelAtBuild) || Streaming_DioLayoutMoved();
    }
    if (!cfgBusy && !mappingMoved && !stopRequested) {
        pStreamCfg->ClockPeriod = periodCycles - 1;
        pStreamCfg->Frequency = (uint64_t)freq;
        pStreamCfg->IsEnabled = true;
    }
    taskEXIT_CRITICAL();

    /* #868: this call armed nothing -- no refusal reason reaches the writes
     * above -- so every "did WE arm it?" test below is this, not cfgBusy
     * alone.  Getting that wrong would disarm a concurrent session's
     * IsEnabled on the mapping-moved path. */
    const bool armRefused = cfgBusy || mappingMoved || stopRequested;

    /* Only pump the state machine if we actually armed. On the refused path
     * Streaming_UpdateState() would call Streaming_Stop(), and if a concurrent
     * session were running that would STOP SOMEONE ELSE'S STREAM. */
    if (!armRefused) {
        Streaming_UpdateState();
    }

    /* Verify streaming actually started -- and treat the refusal as its OWN
     * reason rather than inferring it from Running. Inferring was wrong: a
     * concurrent session that armed after this command's front-door check
     * leaves Running true, and the benchmark would then adopt that session as
     * its own and stop it after the dwell (Qodo). */
    if (armRefused || !pStreamCfg->Running) {
        /* #1201: stopRequested is named FIRST when it fired, even if another
         * cause is also true -- same precedence the other two arms use, and
         * for the same reason: it is the one cause of the set that is an
         * explicit operator instruction rather than a consistency failure. */
        /* log_budget: max=78 -- #1201 BRINGS THIS SITE UNDER THE CHECK. It
         * was listed in tools/lint/log_budget-baseline.txt as an unresolvable
         * %s, and the baseline matches by format-string TEXT, so the two
         * longer strings #1201 adds here would have ridden that waiver
         * unmeasured. They fit (78 + the 22-byte prefix = 100 of 125), but
         * that was luck until it was bounded. The baseline entry is removed in
         * the same change, which is what its own header asks for: it exists to
         * stop the count growing AND to shrink as sites are fixed. */
        LOG_E("Throughput benchmark: %s",
              stopRequested
                      ? (stopInFlight
                         ? "refused, a stop/power-off is in flight (#1201/#1226)"
                         : "refused, a stop/power-off completed in setup (#1201/#1226)")
                      : cfgBusy ? "refused, a streaming config change is in flight (#847)"
                      : mappingMoved
                      ? "refused, the enabled-channel set moved after the mapping was built (#868)"
                      : "streaming failed to start");
        if (!armRefused) {
            /* Disarm only what THIS call armed. On either refused path
             * IsEnabled was never set here, and a concurrent session may own
             * it. */
            pStreamCfg->IsEnabled = false;
        }
        Streaming_TestModeRestore(&savedTestMode);
        StreamFreq_Set(pStreamCfg, savedFrequency);
        pStreamCfg->ClockPeriod = savedClockPeriod;
        /* #730/#733 Qodo: Streaming_Start may already have marked the rate
         * configured before the start failed — restore on THIS path too, or a
         * failed benchmark leaves the flag set over the period it just put
         * back. Every exit from this function restores the same four things. */
        Streaming_RestoreRateConfigured(savedRateConfigured);
        RestoreSdMode(savedSdMode);
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }

    // Wait for duration
    vTaskDelay(pdMS_TO_TICKS(duration * 1000));

    /* #1201: did a stop land DURING THE DWELL? Read here -- after the dwell,
     * before the first teardown statement -- for the same reason the finder's
     * post-observation read sits where it does: a read taken after the
     * teardown could not tell an operator's stop apart from this function's
     * own, and a read taken before the dwell is the arm check, which has
     * already passed.
     *
     * ⭐ IT CANNOT SELF-TRIGGER, and that is a property of the teardown
     * below, not of this placement. Only SCPI_PerformStreamingStop() and the
     * power-down path advance gStreamStopGen; this function's teardown pokes
     * IsEnabled and calls Streaming_UpdateState() directly and reaches
     * neither, which is the same reason a START's own teardown of a previous
     * session does not refuse itself. Reading before the teardown makes the
     * placement robust to that changing, rather than relying on it.
     *
     * One critical section, for the pair, and that is ALL it is for -- the
     * same note the finder's site carries: there is no publish of IsEnabled
     * here to make the answer actionable, because this is judging a run that
     * has already finished rather than deciding whether to arm.
     *
     * The pinnedActive term is NECESSARILY FALSE here -- a stop already
     * running at this command's entry is caught by the arm check above, which
     * refuses -- so of the three terms only the live count and the generation
     * delta can fire. Unlike pinnedActive, the LIVE COUNT genuinely can: a
     * stop issued during the dwell and still parked in its SD close is in
     * flight at this moment, which is why the message below distinguishes the
     * two. Noted so a reader does not conclude the first term is doing work it
     * cannot do. */
    bool dwellStopInFlight = false;
    bool dwellStopped;
    taskENTER_CRITICAL();
    dwellStopped = StopRequestedSince(stopGenPinned, stopActivePinned,
                                      &dwellStopInFlight);
    taskEXIT_CRITICAL();

    // Stop
    pStreamCfg->IsEnabled = false;
    Streaming_UpdateState();
    /* #1055 r1 finding 3: THIS IS A TERMINATING PATH, so it emits.
     * Before #982 the summary printed inline in Streaming_Stop(), so
     * every stop produced one. Moving the emission out left this path
     * only FLAGGING that a summary is owed, with nothing emitting it
     * until some LATER session's Streaming_Start() backstop -- which may
     * never come. That is a regression against pre-#982 behaviour, not a
     * deferral. Emitting here restores it.
     *
     * Straight away, with no SD-idle wait: unlike SYST:STR:STOP these
     * paths never arm SD logging, so there is no stop-time teardown whose
     * Streaming_ReportSdDiscard() this would need to wait for -- the
     * reason #982 deferred the emission in the first place does not apply.
     *
     * The ARM sites in these same functions deliberately do NOT emit:
     * their Streaming_UpdateState() starts a session, and Streaming_Start()
     * already carries the backstop that flushes the PREVIOUS session's
     * summary before clearing its counters. */
    Streaming_EmitSessionSummary();
    /* #870: repair OPER after a run that never set it.
     *
     * This path deliberately never sets OPER_MEASURING -- it arms by poking
     * IsEnabled rather than through SCPI_StartStreamingClaimed. That was
     * harmless while the STOP path cleared the bits unconditionally. It is not
     * any more: a STOP on another transport, parked in the SD close, can have
     * this run publish IsEnabled=true underneath it, and the STOP's now
     * CONDITIONAL clear then skips. Nothing else would clear bit 4, so the
     * device would report MEASURING with nothing streaming once this run ends
     * -- the precise error the conditional clear exists to prevent, arrived at
     * from the other side (codex pre-merge audit).
     *
     * Unlike a START, this path is NOT interlocked against that window: it
     * runs no buffer partition and no SCPI_QuiesceAndResetCoherentPool, so it
     * is not gated on the same SD-idle condition the STOP is waiting on.
     *
     * The helper clears only when nothing is live, so a genuinely concurrent
     * session keeps its bits. On the ordinary path the bits are already clear
     * and this is a no-op. */
    SCPI_ClearStreamingOperBits(pStreamCfg);

    // Restore previous state
    Streaming_TestModeRestore(&savedTestMode);
    StreamFreq_Set(pStreamCfg, savedFrequency);
    pStreamCfg->ClockPeriod = savedClockPeriod;
    Streaming_RestoreRateConfigured(savedRateConfigured);   /* #730 */
    RestoreSdMode(savedSdMode);

    /* #1201: a stop during the dwell DISCARDS the measurement instead of
     * reporting it as a completed run.
     *
     * ⛔ WHAT WAS WRONG. The stop executed -- sampling really did end -- and
     * this command printed its whole result block and returned OK anyway, so
     * the numbers described a run the operator had cancelled. Measured on this
     * lane's board (#1201 image, crc32 BD809517, 12/12 attempts): the reply
     * was always a result block with no wire error, carrying TotalSamples
     * 333-393 and SamplesPerSec 66-78, against a matched unraced baseline on
     * the same image of 24999 / 4999. About 1.4% of the requested samples
     * survived and the command still called it a success. A client has no way
     * to tell that from a device that is simply slow, which is the whole
     * defect: a cancelled benchmark reads as a catastrophic one.
     *
     * Placed AFTER the teardown and the restore above, so every exit from
     * this function still restores the same six things and the stop is
     * honoured rather than raced -- and BEFORE Streaming_GetStats() below,
     * which is the computation that must not happen, not merely a print that
     * must not be made. There is nothing to suppress downstream because
     * nothing downstream runs.
     *
     * An ERROR, not a zeroed result block: #861's rule is that a refusal must
     * be distinguishable from a measurement, and a result block of zeroes is
     * exactly the thing a client cannot distinguish. THRoughput's error channel
     * is the WIRE (it pushes on the live context, unlike WIFI:FINd?, whose
     * push is queue-only to protect its five-field reply -- #965), so this
     * reaches the caller as **ERROR: -200 and the result block is absent. */
    if (dwellStopped) {
        /* ⛔ ITS OWN MARKER (#1230), DISTINCT FROM THE ARM'S (#1226) ABOVE.
         * These issue pairs are a CROSS-REPO CONTRACT, not decoration: the
         * companion test in daqifi-python-test-suite decides WHICH window
         * caught a stop by matching them, and its own comment says the
         * surrounding sentence may be reworded while the marker may not.
         *
         * This is written down because the merge that produced this function
         * broke it twice over, silently and invisibly to any firmware-only
         * review -- the expectation that broke lives in the other repo.
         * Folding #1226 into the predicate rewrote the ARM's marker from
         * (#1201/#861) to (#1201/#1226), which (a) removed (#1201/#861) from
         * this file entirely, so the companion's MARK_THR_ARM matched nothing
         * and the arm refusal became undetectable, and (b) left this new site
         * reusing (#1201/#1226), so the arm and the dwell reported as one
         * window. The guard below is what makes that a BUILD failure instead
         * of a test that quietly stops discriminating.
         */
        /* log_budget: max=62 -- both candidate strings below are exactly 62
         * bytes and the fixed prefix is 41, so the worst case is 103 of
         * Logger's 125. Bounded rather than left as a bare %s for the reason
         * this gate exists: the remedy is written last in these messages, so
         * a truncation eats the actionable half and the line still reads as
         * complete. */
        LOG_E("Throughput benchmark: result discarded - %s",
              dwellStopInFlight
                  ? "a stop is still in flight on the other transport (#1201/#1230)"
                  : "a stop was issued and completed during the dwell (#1201/#1230)");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }

    // Collect and report results
    StreamingStats s;
    Streaming_GetStats(&s);

    uint32_t durationMs = duration * 1000;
    uint32_t samplesPerSec = (durationMs > 0) ?
        (uint32_t)((s.totalSamplesStreamed * 1000ULL) / durationMs) : 0;
    uint32_t bytesPerSec = (durationMs > 0) ?
        (uint32_t)((s.totalBytesStreamed * 1000ULL) / durationMs) : 0;

    scpi_printf(context, "Freq=%d\r\n", (int)freq);
    scpi_printf(context, "Duration=%d\r\n", (int)duration);
    scpi_printf(context, "TotalSamples=%llu\r\n", (unsigned long long)s.totalSamplesStreamed);
    scpi_printf(context, "TotalBytes=%llu\r\n", (unsigned long long)s.totalBytesStreamed);
    scpi_printf(context, "SamplesPerSec=%u\r\n", (unsigned)samplesPerSec);
    scpi_printf(context, "BytesPerSec=%u\r\n", (unsigned)bytesPerSec);
    scpi_printf(context, "QueueDropped=%u\r\n", (unsigned)s.queueDroppedSamples);
    // #499: split sub-counters — QueueDropped is their sum (kept for back-compat).
    //   PoolExhausted = sample pool depth too shallow for the rate.
    //   QueueOverflow = streaming_Task drain too slow (queue full while pool has slots).
    scpi_printf(context, "PoolExhausted=%u\r\n", (unsigned)s.poolExhaustedSamples);
    scpi_printf(context, "QueueOverflow=%u\r\n", (unsigned)s.queueOverflowSamples);
    scpi_printf(context, "UsbDropped=%u\r\n", (unsigned)s.usbDroppedBytes);
    scpi_printf(context, "WifiDropped=%u\r\n", (unsigned)s.wifiDroppedBytes);
    scpi_printf(context, "SdDropped=%u\r\n", (unsigned)s.sdDroppedBytes);
    scpi_printf(context, "EncoderFail=%u\r\n", (unsigned)s.encoderFailures);

    uint64_t totalAttempted = s.totalSamplesStreamed + s.queueDroppedSamples;
    uint32_t lossPct = totalAttempted > 0
        ? (uint32_t)((s.queueDroppedSamples * 100ULL) / totalAttempted) : 0;
    scpi_printf(context, "LossPercent=%u\r\n", (unsigned)lossPct);
    scpi_printf(context, "PoolMaxUsed=%u\r\n", (unsigned)AInSampleList_PoolMaxUsed());

    return SCPI_RES_OK;
}

static scpi_result_t SCPI_RunThroughputBench(scpi_t * context) {
    return SCPI_RunSessionStartClaimed(context, SCPI_RunThroughputBenchClaimed,
                                       "SYSTem:STReam:THRoughput");
}

// =====================================================================
// #520: device-side WiFi throughput finder (fast AIMD link-rate probe)
// =====================================================================
//
// SYSTem:STReam:WIFI:FINd? [startHz][,maxHz]
//   -> <recommendedHz>,<recommendedKBps>,<reason>,<ceilingHz>,<ceilingKBps>
//   recommendedHz      = soak-confirmed clean rate, clamped to the bench wire
//                        ceiling (WIFI_BENCH_CEILING_KBPS) — the rate to stream.
//                        0 when no clean soak streak locked.
//   recommendedKBps    = when recommendedHz > 0: the locked rate's wire rate,
//                        scaled by the same bench clamp (KBps * capHz /
//                        recommendedHz) when the clamp fires. When recommendedHz
//                        is 0: whatever the last clean-but-unconfirmed soak
//                        iteration measured, or 0 if none was clean -- it is
//                        never cleared on a streak reset. Read it as a
//                        recommendation only when recommendedHz > 0 (#1239).
//   reason             = START_REFUSED | START_FAIL | NO_LINK | NO_CLEAN_SOAK |
//                        BENCH_CAP | LINK_SATURATED | HIT_MAX | NO_SAMPLES |
//                        LINK_STALLED
//                        #895 splits what used to be one START_FAIL token in
//                        two: START_REFUSED = the sweep never measured
//                        anything, its FIRST step's arm was withheld;
//                        START_FAIL = a LATER step's was, so the reply
//                        describes a partial sweep. Same five fields either
//                        way; a first-step refusal reads 0,0,START_REFUSED,0,0.
//                        NO_LINK is "no step was sustainable" (lastGoodHz == 0).
//                        NO_SAMPLES (#1339, appended; the tokens above and
//                        their conditions are unchanged) = every measured step
//                        delivered nothing and its scans weren't completing.
//                        It is the one case of NO_LINK where the cause is
//                        known: NO arm was refused, lastGoodHz is 0, and EVERY
//                        step that ran was DRY (zero samples, no queue drop,
//                        at least one stale scan tick). A zero-sample step is
//                        never scored clean either way, so the climb trips
//                        twice at the start rate. A sweep with a mix of dry
//                        and lossy steps, any step that streamed a sample, or
//                        a zero-sample step without that evidence (labelled
//                        LOSSY), keeps NO_LINK. A sweep that streamed clean
//                        steps first and ran dry only higher up reads as the
//                        usual saturation tokens, since a dry step is a trip.
//                        The per-step cause is also in SYSTem:LOG? (a dry
//                        step line ends in NO_SAMPLES, samp=0).
//                        LINK_STALLED (#1492, appended; the tokens above and
//                        their conditions are unchanged) = a TCP-issued sweep
//                        ended early because the WiFi module had been handed
//                        data and no byte of it was confirmed delivered for
//                        FIND_LINK_STALL_MS: the link was down, or the client
//                        had stopped reading or gone. The step in progress is
//                        discarded; the ceiling fields describe the steps
//                        finished before it. A client that still isn't reading
//                        may not get this line (the write gives up after
//                        ~1 s); the cause is also in SYSTem:LOG?. Never
//                        reported for a USB-issued sweep.
//   ceilingHz/KBps     = raw arc/refine ceiling (the pre-soak, pre-clamp
//                        overestimate) — kept unclamped for diagnostics/testing.
//
// Climbs the streaming rate from a conservative start and locks the ceiling
// only when the buffer that actually fills is essentially FULL (high-water mark
// >= FIND_BUF_FULL_PCT of capacity), giving the buffer full room to absorb WiFi
// jitter before calling a ceiling.
//
// WHICH buffer fills (EMPIRICAL, #520 HW 2026-05-31): originally we hypothesized
// the SAMPLE POOL (last buffer to fill if backpressure propagates upstream).
// Hardware first refuted that — the pool sat at ~1% while the WiFi ring pegged
// full and dropped 1.17 MB — because the encoder used an all-or-nothing
// no-retry write that DROPPED at the ring instead of back-pressuring upstream,
// wasting the pool's absorption capacity.  That was fixed (#520 backpressure):
// solo WiFi/USB now route through Streaming_WriteWithRetry, so the encoder HOLDS
// samples while the ring is full and the pool fills as designed — the SINGLE
// drop point is now pool exhaustion (verified: at over-rate SamplePoolMaxUsed
// hit capacity, drops = PoolExhausted, WifiDropped ~0).  So the pool hypothesis
// is now CORRECT and we gauge the sample-pool high-water mark.  Note the WiFi
// ring level is NOT a ceiling signal post-fix: it sits near-full at the link
// rate (the encoder keeps it full, the WINC drains it) — that's normal, not
// saturation.  A jitter swell the ring + lower pool absorb never drives the
// pool high-water near full.  Actual loss (QueueDropped / WiFi / window) is a
// hard secondary trip.
//
// Reported rate = highest rate whose pool stayed below full, minus a margin
// (FIND_BACKOFF).  Structure mirrors SCPI_RunThroughputBench.
#define FIND_DEFAULT_START_HZ   1000u   // conservative baseline
#define FIND_DEFAULT_MAX_HZ     20000u  // backstop; not clamped to the ADC caps
/* #939: highest startHz/maxHz accepted. It is the largest rate an existing
 * caller sends (test_891), NOT a measured hang boundary. FINd? 40000,40000 hung
 * the board with and without a TCP client; 25000,25000 without one answered
 * (AIN0, n = 1 each); nothing between was measured. */
#define FIND_ARG_MAX_HZ         25000
#define FIND_SETTLE_MS          500u    // prime + let the pipeline reach steady state
#define FIND_DWELL_MS           3000u   // observation window — long enough for the
                                        // buffer to actually fill at a near-ceiling
                                        // rate (slow fill needs room to reveal itself)
#define FIND_OCC_SAMPLES        6u      // ring-occupancy samples across the dwell
                                        // (high-water = max over these)
#define FIND_BUF_FULL_PCT       95u     // buffer high-water >= this % of capacity
                                        // => buffer full => ceiling (user 2026-05-31)
#define FIND_INTERSTEP_MS       300u    // settle between rate changes (WINC is touchy)
#define FIND_BACKOFF_NUM        9u      // recommended = lastGood * 9/10 (-10% margin)
#define FIND_BACKOFF_DEN        10u
#define FIND_RESOLUTION_HZ      500u    // binary-refine stops when bracket <= this
// Soak-confirm stage (#520, 2026-06-01): the 3 s arc dwell OVERESTIMATES — a rate
// clean for 3 s can drop over a longer window, and the WiFi ceiling is a bimodal
// CLIFF (a rate is 0% one run, catastrophic the next).  So after the −10% backoff,
// SOAK 20 s and walk the rate down −2% per lossy soak until a soak is fully clean.
// This is the acceptance gate that corrects the overestimate.
#define FIND_SOAK_MS            60000u  // soak-confirm dwell — 60s (20s overestimated:
                                        // 1481Hz passed a 20s soak but lost 4.8% over 60s,
                                        // 2026-06-01). Long enough to expose slow/bimodal loss.
#define FIND_SOAK_START_NUM     8u      // start soak at ceiling × 0.8 (−20%). The SOAK is the
#define FIND_SOAK_START_DEN     10u     // correctness gate, not this factor — a fixed derate
                                        // can't cover the link's drift (ceiling swung 1000↔1750
                                        // this session) anyway; that's runtime AIMD's job. So
                                        // this is just modest margin + fast soak convergence.
                                        // 0.7 was needlessly conservative (962 vs a clean 1400).
#define FIND_SOAK_CLEAN_STREAK  2u      // require N consecutive clean 60s soaks at the SAME rate
                                        // before locking — one clean soak can be a bimodal fluke.
#define FIND_SOAK_STEP_NUM      49u     // −2% walk-down per lossy soak (×49/50); resets the streak
#define FIND_SOAK_STEP_DEN      50u
#define FIND_SOAK_MAX_ITERS     12u     // bound total soaks (≤12 × 60s) so a flaky link can't spin
#define FIND_SOAK_MIN_HZ        100u    // absolute floor — below this, report NO_CLEAN_SOAK

/* #1492: a TCP-issued sweep ends once the WiFi module has held data for this
 * long with no byte confirmed. The connection generation alone misses two
 * clients. One sent another command mid-sweep and then left: that command
 * completes the only armed receive and stays unread while the sweep holds
 * WifiTask, so no receive is left to report the disconnect, and the generation
 * moves only if a new client arrives on the same socket number and is adopted
 * (wifi_tcp_server_AdmitAccepted). The other stays connected and stops reading.
 * 10 s is about three times the longest gap between confirmations measured over
 * a healthy sweep (under 3.3 s, one board, one good link). */
#define FIND_LINK_STALL_MS      10000u

/* BEGIN #1492 stall clock -- compiled as is by tests/host/test_1492_stall_clock.c.
 * "Held" means handed to the module and not confirmed since: bytes waiting in
 * our own ring do not count, because a slow sweep can sit below the ring's
 * flush threshold for a long time on a healthy link. */
typedef struct {
    uint32_t handed;      /* sends handed over when a confirmation was last seen */
    uint32_t confirmed;   /* confirmations seen so far */
    uint32_t since;       /* tick the clock started; meaningful while running */
    bool     running;
    bool     tripped;     /* latched: the sweep is over */
} FindStallClock;

static inline void FindStallClockInit(FindStallClock* c, uint32_t handed,
                                      uint32_t confirmed) {
    c->handed = handed;
    c->confirmed = confirmed;
    c->since = 0u;
    c->running = false;
    c->tripped = false;
}

static inline bool FindStallClockUpdate(FindStallClock* c, uint32_t now,
                                        uint32_t handed, uint32_t confirmed,
                                        uint32_t inFlight, uint32_t limit) {
    if (confirmed != c->confirmed) {
        c->confirmed = confirmed;
        c->handed = handed;
        c->running = false;
    }
    if (!c->running && (inFlight > 0u || handed != c->handed)) {
        c->running = true;
        c->since = now;
    }
    if (c->running && (now - c->since) >= limit) {
        c->tripped = true;
    }
    return c->tripped;
}
/* END #1492 stall clock */

/* #868: what the sweep's channel mapping and sample-pool partition were built
 * from, carried into every measurement step so each arm can re-check it.
 *
 * The finder is the worse of #846's two uncovered arm sites precisely because
 * this basis is established ONCE, outside the loop, and then armed against
 * many times: between two steps IsEnabled and Running are both false, so every
 * "reject while streaming" guard reads false and a CONF:ADC:CHANnel from the
 * other SCPI transport is accepted and its config claim released.  The stale
 * window is therefore the whole inter-step gap, repeated once per rate --
 * not the microseconds a START is exposed for. */
typedef struct {
    const tBoardConfig*    pBoardConfig;
    const AInRuntimeArray* pRuntimeChannels;
    uint64_t               mappingSelAtBuild;
    /* #938/#973: the sweep's stop-request pin -- generation and "a stop is
     * running right now", read together in one critical section at command
     * DISPATCH (#1120: by SCPI_RunSessionStartClaimed, ahead of the #850
     * session-start claim), not at basis build -- the values reach
     * SCPI_WifiFindRateClaimed as parameters. It lives in the basis, not in
     * FindMeasureStep,
     * because a per-step re-pin cannot see a stop that began and ended
     * between two steps; see that function's header. */
    uint32_t               stopGenAtBuild;
    bool                   stopActiveAtBuild;
    /* #1492: the TCP client that issued the sweep, when one did. Its stream
     * output is bound to this connection (wifi_tcp_server_BindStream), and
     * once the connection is gone every later arm is refused and an
     * observation in progress is discarded, so the sweep ends instead of
     * running on -- holding the WiFi task -- for a client that left. A
     * USB-issued sweep has issuerTcp false and none of this applies. */
    bool                   issuerTcp;
    uint32_t               issuerGeneration;
    /* #1492: the sweep's one stall clock. It carries across steps, so a link
     * that dies late in one step is still caught in the next. */
    FindStallClock*        stall;
} FindStepBasis;

/* #1492: the issuing TCP client has left (disconnected, timed out, or its slot
 * was taken by another client). Two aligned volatile loads, no blocking, so it
 * is safe inside a critical section. Never true for a USB-issued sweep. */
static inline bool FindIssuerGone(const FindStepBasis* basis) {
    return basis->issuerTcp &&
           !wifi_tcp_server_ConnIsCurrent(basis->issuerGeneration);
}

/* #1492: how often a dwell looks for its issuer leaving. A soak dwell is 60 s;
 * without this the sweep would notice only between steps, holding the WiFi
 * task -- and so every later client's commands -- for up to a minute. */
#define FIND_ISSUER_POLL_MS     100u

/* #1492: has the issuer's link confirmed nothing for FIND_LINK_STALL_MS while
 * the WiFi module held data for it? Advances the sweep's stall clock, so it
 * belongs to the wait loop only. Never true for a USB-issued sweep. */
static bool FindLinkStalled(const FindStepBasis* basis) {
    if (!basis->issuerTcp) {
        return false;
    }
    wifi_tcp_server_sendProgress_t p;
    wifi_tcp_server_GetSendProgress(&p);
    return FindStallClockUpdate(basis->stall, (uint32_t)xTaskGetTickCount(),
                                p.handed, p.confirmed, p.inFlight,
                                (uint32_t)pdMS_TO_TICKS(FIND_LINK_STALL_MS));
}

/* #1492: wait `ticks`, in slices of at most FIND_ISSUER_POLL_MS, and return
 * true as soon as the issuer is gone or its link has stalled (the rest of the
 * wait is skipped). */
static bool FindWaitWhileIssuerPresent(const FindStepBasis* basis,
                                       TickType_t ticks) {
    const TickType_t slice = (pdMS_TO_TICKS(FIND_ISSUER_POLL_MS) > 0)
                           ? pdMS_TO_TICKS(FIND_ISSUER_POLL_MS) : 1;
    while (ticks > 0) {
        const TickType_t d = (ticks < slice) ? ticks : slice;
        vTaskDelay(d);
        ticks -= d;
        if (FindIssuerGone(basis) || FindLinkStalled(basis)) {
            return true;
        }
    }
    return false;
}

/* #1201: FindMeasureStep's own tentative forward declarations of
 * gStreamStopGen/gStreamStopsActive USED TO BE HERE, and are gone because it
 * no longer touches either global: it asks StopRequestedSince() instead, which
 * is declared with the runner near the top of this file and carries the only
 * copy of the three-term test. The declarations the runner needs are still
 * there, next to it. Removed rather than left harmless -- a declaration whose
 * comment says it is "needed because FindMeasureStep must observe the same
 * generation" would be a false statement about this function once it stopped
 * doing so. */

// One measurement cycle for SCPI_WifiFindRate: start streaming at `freq`, dwell,
// observe the sample-pool high-water mark (the last-to-fill buffer — see header),
// tear down cleanly, and return whether the buffers SATURATED at this rate.
// Returns false on start failure (NOT "saturated") — that case is signaled via
// *outStartFailed, which callers must check first.
// Outputs the measured wire KB/s.  *outStartFailed is set if the stream never
// went Running, if the arm was refused, or (#1201) if a stop landed during the
// dwell, which makes the observation unscoreable rather than clean (caller
// aborts in all three cases).  Factored (#520,
// 2026-05-31) so the coarse AIMD climb and the binary-search refinement share
// one code path.  wRingCap is used only for the diagnostic log line.
// `basis` is the sweep's #868 channel-mapping provenance and is required --
// the sole caller passes the address of its own local, so it is never NULL and
// is not tested for it.
// *outDry (#1339) is true when the step was DRY: zero samples, no queue drop,
// at least one stale scan tick. It is meaningful only when the step was scored
// (not *outStartFailed). The caller folds it into "did any scored step NOT
// read dry" to pick NO_SAMPLES over NO_LINK. A zero-sample step is never
// scored clean whether or not it is dry.
// *outStopRequested (#965) is set true only when the failure's cause was
// specifically a stop -- the #938 pin at the arm, or (#1201) the same test
// repeated at the end of the observation, which discards a measurement a stop
// cut short instead of scoring it clean. Never for cfgBusy/mappingMoved/
// inputsGone, and never on the "armed but never ran" or freq==0 producers.
// It is how the caller learns WHICH cause fired without widening this
// function's return shape: *outStartFailed alone (pre-existing) tells the
// caller only THAT the step failed, and callers still read SYSTem:LOG? for
// the human-readable cause. This one extra bit exists solely so the caller
// can queue a real SCPI error for the stopRequested cause specifically -- see
// the caller's own comment for why that cause, and only that cause, gets one.
static bool FindMeasureStep(StreamingRuntimeConfig* cfg,
                            const FindStepBasis* basis, uint32_t clkFreq,
                            uint32_t wRingCap, uint32_t freq, uint32_t obsMs,
                            uint32_t* outKBps, bool* outStartFailed,
                            bool* outStopRequested, bool* outDry) {
    *outStopRequested = false;
    *outDry = false;   /* #1339: set at the end, only for a scored step */
    /* #938: THE STOP PIN IS THE SWEEP'S, NOT THIS STEP'S. It is taken once,
     * under one critical section, where the caller builds `basis` -- the same
     * place, and for the same reason, as the #868 channel-mapping provenance
     * that sits beside it in that struct -- and every step compares against
     * that one instant.
     *
     * An earlier revision pinned it HERE instead, once per call, arguing that
     * "each call to this function IS one arm attempt, so before this attempt
     * does anything is this line". That is true of the ARM and false of the
     * STOP, and the difference is what an unsteered adversarial leg found: a
     * stop that begins AND ENDS inside an inter-step gap bumps the generation
     * and returns the active count to zero, so a per-step re-pin adopts the
     * already-bumped generation as its own baseline and the next step arms
     * over an operator stop that has already completed. A pin can only see a
     * stop it overlaps; calling each iteration a new arm attempt does not
     * make it a new operator request.
     *
     * The sweep pin SUBSUMES the per-step one rather than joining it, which is
     * why the per-step pin is gone rather than kept alongside: every bump a
     * per-step pin could catch is also a bump since the sweep's. It closes the
     * torn-read window a previous round fixed here too, and closes it by
     * construction rather than by pairing -- the pair is still read under one
     * critical section, but at an instant that precedes every stop this sweep
     * can race, so no step can pin a value a racing stop has already moved.
     *
     * The precedent is immediately next door. #868 refuses a step whose
     * enabled-channel set moved since the mapping was built, and its own
     * comment names the case explicitly: a change that "has already completed,
     * typically during a previous inter-step gap". A stop completed in that
     * same gap is the identical shape, and until this change it was the one
     * such event the sweep looked straight past.
     *
     * A refusal aborts the sweep -- the caller breaks on *outStartFailed --
     * which is the honest outcome for an explicit operator stop: the points
     * already measured were taken before it, and climbing on afterwards would
     * answer a question the operator has withdrawn.
     *
     * NOTE THE ASYMMETRY WITH SCPI_StartStreaming, which takes the same two
     * pins as separate loads several lines apart and therefore still carries
     * the torn-read window. That is pre-existing (#861) and sits on the
     * primary START path, so it is filed as #969 rather than changed here;
     * this site is deliberately STRICTER than the one whose placement it
     * mirrors. */
    if (freq == 0u) {
        /* #938: logs, like every other *outStartFailed producer in this
         * function -- see the reason chain below. Unreachable from the three
         * call sites as they stand (the climb clamps freq >= 1, the refine's
         * midpoint is >= lastGoodHz >= 1, the soak's candidate is >=
         * FIND_SOAK_MIN_HZ), so this stays the div-by-zero guard it was. It is
         * given a line anyway so "every path that reports a start failure names
         * its cause in SYSTem:LOG?" is a property of the SOURCE rather than of
         * an argument about reachability -- and the argument is exactly what a
         * future fourth call site would invalidate without touching this
         * function. */
        LOG_E("WIFI:FIND: step called with freq 0 - nothing to measure (#938)");
        *outStartFailed = true; *outKBps = 0; return false;   // guard div-by-zero (Qodo)
    }
    // 64-bit intermediate so clkFreq + freq - 1 can't wrap uint32_t (Qodo pass-8
    // hardening; the real values — ~100 MHz clk + <=100 kHz freq — never overflow).
    uint32_t periodCycles = (uint32_t)(((uint64_t)clkFreq + freq - 1u) / freq);
    if (periodCycles < 2) periodCycles = 2;

    Streaming_ClearStats();
    /* #847: same arm-time claim observation as SCPI_StartStreaming and
     * SYST:STR:THRoughput, and like them ALL the shared-config writes happen
     * inside the SAME critical section as the claim test -- a refused arm must
     * not have mutated ClockPeriod/Frequency on its way to refusing (Qodo).
     * Frequency is uint64_t, so the section is also what makes that store
     * atomic; assigned directly rather than through StreamFreq_Set, which
     * would nest a second critical section for no benefit.
     *
     * A held claim leaves IsEnabled false, so Streaming_Start() skips its
     * `if (IsEnabled)` setup and Running stays false -- exactly what the
     * start-failure branch just below tests. It unwinds and reports through
     * *outStartFailed, so no new exit path is introduced. (Streaming_Start
     * still drains the sample queues on the way through: the same work the
     * next successful start would do, harmless with nothing running.) */
    bool cfgBusy;
    bool mappingMoved = false;
    bool inputsGone = false;
    bool stopInFlight = false;
    bool stopRequested = false;
    bool issuerLeft = false;
    taskENTER_CRITICAL();
    /* #1492: the issuing TCP client is gone -- nothing to arm for. */
    issuerLeft = FindIssuerGone(basis);
    /* #938: same three-way split SCPI_StartStreamingClaimed uses -- see
     * gStreamStopsActive's declaration below for why all three terms are
     * each needed. The two PINNED terms are the SWEEP's, not this step's:
     * see this function's header for why a per-step re-pin loses a stop that
     * began and ended in an inter-step gap. Computed first, ahead of cfgBusy,
     * matching that function's ordering, so a stop that landed anywhere in
     * this sweep is reported as itself and not folded into whichever
     * consistency check also happens to be true. */
    stopRequested = StopRequestedSince(basis->stopGenAtBuild,
                                       basis->stopActiveAtBuild,
                                       &stopInFlight);
    cfgBusy = Streaming_ConfigChangeInProgress();
    if (!cfgBusy) {
        /* #868: the enabled-channel set moved since the sweep built its
         * mapping and partitioned the sample pool from that mapping's count.
         * The claim test above cannot see it -- that catches only a change in
         * flight at this instant, and the change this catches has already
         * completed and released its claim, typically during a previous
         * inter-step gap.  Computed inside the section that publishes
         * IsEnabled for the same reason START's is: outside would shrink the
         * window, not close it.
         *
         * Refusing aborts the sweep (the caller breaks on *outStartFailed),
         * which is the honest outcome: the points already measured describe a
         * different channel set, so the remaining ones would not be comparable
         * to them.  Rebuilding the mapping here instead would need the sample
         * pool re-partitioned with it -- a mid-sweep teardown the WINC is
         * documented to dislike (#425/#467/#517) -- and would silently change
         * the basis of a measurement already in progress. */
        const uint64_t selNow = Streaming_ComputeChannelSelection(
                basis->pBoardConfig, basis->pRuntimeChannels);
        /* #1570 audit: a BENCH change in the window moves the DIO layout. */
        mappingMoved = (selNow != basis->mappingSelAtBuild) ||
                       Streaming_DioLayoutMoved();
        /* #891: the same mask is also the command's OTHER admission test, and
         * that one the comparison above cannot stand in for.  The front door
         * refused the sweep when no public ADC channel was enabled, but the
         * front door and the mapping build below it are not one step: a
         * CONF:ADC:CHANnel 0 landing between them leaves the mapping recording
         * selection 0, so at every arm the comparison above is SATISFIED --
         * and correctly so, the mapping does still describe the live set.  The
         * provenance invariant holds; the inputs-present one is the one that
         * broke, which is why it needs a test of its own rather than a
         * widening of #868's.
         *
         * An empty mask is exactly the front door's `totalEnabled == 0`: both
         * are (IsEnabled && AInChannel_IsPublic) over the same channel array,
         * and the mask's MAX_AIN_PUBLIC_CHANNELS packing bound cannot make the
         * two disagree at zero (that bound only stops the walk once a bit has
         * been set).  Read from the value already computed above, so this adds
         * a comparison to the critical section and not a second walk.
         *
         * Without it the sweep measures a session with no analog channels in
         * it.  No channel data means no back-pressure, so neither trip fires,
         * the climb runs to hardMax and the command reports a recommended rate
         * it never measured -- clean-looking output that is entirely wrong,
         * which is the shape this family of fixes exists to stop.
         *
         * Ordered ahead of mappingMoved in the reason chain below, the way
         * SCPI_StartStreamingClaimed orders its own two: when a disable lands
         * between steps both are true, and "no ADC channels are enabled" is
         * the more actionable of the two statements. */
        inputsGone = (selNow == 0u);
    }
    if (!cfgBusy && !mappingMoved && !inputsGone && !stopRequested &&
        !issuerLeft) {
        cfg->ClockPeriod = periodCycles - 1;
        cfg->Frequency = (uint64_t)freq;
        cfg->IsEnabled = true;
    }
    taskEXIT_CRITICAL();
    /* #868/#891/#938: this step armed nothing on any of the four refusals, so
     * every "did WE arm it?" test below is this rather than cfgBusy alone. */
    const bool armRefused = cfgBusy || mappingMoved || inputsGone || stopRequested ||
                            issuerLeft;
    /* Only pump the state machine if we actually armed -- on the refused path
     * Streaming_UpdateState() would Streaming_Stop() a concurrent session. */
    if (!armRefused) {
        Streaming_UpdateState();
    }
    /* The refusal is its OWN reason, not an inference from Running: a
     * concurrent session leaves Running true, and this step would otherwise
     * adopt it as its own and measure/stop it (Qodo). */
    if (armRefused || !cfg->Running) {
        if (armRefused) {
            /* #868/#891/#895/#938: the sweep reports one of TWO tokens for a
             * refusal -- START_REFUSED when this was the first step and
             * nothing had been measured yet, START_FAIL otherwise -- and
             * neither of them says which of the four causes fired.  That
             * split is about WHERE in the sweep it happened, not WHY, so the
             * cause still goes in the log, which is where this project puts
             * error detail (SYSTem:LOG?).  Same order as the tests above, so
             * the message always names the reason that actually withheld the
             * arm -- stopRequested first, matching SCPI_StartStreamingClaimed's
             * precedence: it is the only one of the four that is an explicit
             * operator instruction rather than a consistency failure. */
            /* #965: same precedence as the message above -- if stopRequested
             * fired at all it is reported as the cause, even when cfgBusy/
             * mappingMoved/inputsGone also happen to be true, because it is
             * the one deliberate operator instruction of the four. */
            /* #1492: an issuer that left takes precedence, and queues no
             * error: the TCP transport's error queue now serves the NEXT
             * client, which must not read this sweep's -200. */
            *outStopRequested = stopRequested && !issuerLeft;
            LOG_E("WIFI:FIND %u Hz: arm refused - %s", (unsigned)freq,
                  issuerLeft
                      ? "the TCP client that issued this sweep is gone (#1492)"
                      : stopRequested
                      ? (stopInFlight ? "a stop is still in flight on the other transport (#938/#861)"
                                      : "a stop was issued and completed after this sweep began (#938/#861)")
                      : cfgBusy ? "a streaming config change is in flight (#847)"
                      : inputsGone
                      ? "no ADC channels are enabled (#891)"
                      : "the enabled-channel set moved after the mapping was built (#868)");
        } else {
            /* #938: the OTHER *outStartFailed producer, and until this line it
             * was the one case this function reported without naming a cause
             * -- the asymmetry #895's reason chain recorded and this issue is
             * about. The arm went through (this step published IsEnabled with
             * no stop pending, no config claim held, and both the mapping and
             * the input set still matching), and Streaming_UpdateState()
             * nevertheless left Running false.
             *
             * Streaming_Start() sets Running only under `if (IsEnabled)`, and
             * Streaming_Stop() ahead of it always leaves Running false, so
             * that arm is always evaluated -- meaning with a successful
             * publish behind us there is exactly one way to be here:
             * something cleared IsEnabled after taskEXIT_CRITICAL above and
             * before the `!cfg->Running` test just made. (Two sub-windows,
             * one statement: before Streaming_Start's IsEnabled test, or
             * after it, in which case the clearing stop's own
             * Streaming_UpdateState put Running back to false. Both are the
             * same sentence, which is why the message states it once.)
             * The message says THAT, the observable, and not "a stop raced
             * us", because this function cannot tell which writer it was. A
             * stop on the other transport is the reachable one -- the
             * post-publish window SCPI_StartStreamingClaimed's own #861
             * comment records as irreducible, since the publish and the state
             * pump cannot be made one atomic step (the pump starts a timer and
             * a task) -- but naming it here would print a guess as a fact. The
             * pinned guard above catches the half of that race which IS
             * attributable; this line stops the other half from being
             * silent. */
            LOG_E("WIFI:FIND %u Hz: armed but never ran - IsEnabled was "
                  "cleared after the arm (#938)", (unsigned)freq);
        }
        // Clean teardown so the start-fail path leaves IsEnabled=false like the
        // normal path (the finder's exit assumes streaming is stopped) (Qodo #521).
        // Skipped when refused: IsEnabled was never set here, and a concurrent
        // session may own it.
        if (!armRefused) {
            cfg->IsEnabled = false;
            Streaming_UpdateState();
            /* #1055 r1 finding 3: THIS IS A TERMINATING PATH, so it emits.
             * Before #982 the summary printed inline in Streaming_Stop(), so
             * every stop produced one. Moving the emission out left this path
             * only FLAGGING that a summary is owed, with nothing emitting it
             * until some LATER session's Streaming_Start() backstop -- which may
             * never come. That is a regression against pre-#982 behaviour, not a
             * deferral. Emitting here restores it.
             *
             * Straight away, with no SD-idle wait: unlike SYST:STR:STOP these
             * paths never arm SD logging, so there is no stop-time teardown whose
             * Streaming_ReportSdDiscard() this would need to wait for -- the
             * reason #982 deferred the emission in the first place does not apply.
             *
             * The ARM sites in these same functions deliberately do NOT emit:
             * their Streaming_UpdateState() starts a session, and Streaming_Start()
             * already carries the backstop that flushes the PREVIOUS session's
             * summary before clearing its counters. */
            Streaming_EmitSessionSummary();
        }
        *outStartFailed = true; *outKBps = 0;
        return false;   // not "saturated" — start failure is signaled via *outStartFailed
    }

    // Prime to steady state, THEN zero the pool high-water mark so the dwell's
    // peak reflects this rate (not the priming transient).  Observe across the
    // dwell; the pool's running-max captures the peak whenever it occurs.
    /* #1492: the settle and the dwell wait in slices and stop early once
     * the issuing TCP client is gone or its link has stalled; the observation
     * is then discarded below. */
    bool issuerLeftInDwell =
        FindWaitWhileIssuerPresent(basis, pdMS_TO_TICKS(FIND_SETTLE_MS));
    AInSampleList_PoolResetMaxUsed();
    uint32_t occMax = 0;   // WiFi-ring high-water mark across the dwell
    TickType_t stepTicks = pdMS_TO_TICKS(obsMs) / FIND_OCC_SAMPLES;  // convert then divide — less truncation (Qodo)
    if (stepTicks == 0) stepTicks = 1;   // never busy-spin on a zero-tick delay (Qodo)
    for (uint32_t i = 0; i < FIND_OCC_SAMPLES && !issuerLeftInDwell; i++) {
        issuerLeftInDwell = FindWaitWhileIssuerPresent(basis, stepTicks);
        uint32_t occ = wifi_tcp_server_GetCircularBufferAvailable();
        if (occ > occMax) occMax = occ;
    }
    uint32_t poolPeak = AInSampleList_PoolMaxUsed();
    uint32_t poolCap = (uint32_t)AInSampleList_PoolCapacity();

    StreamingStats s;
    Streaming_GetStats(&s);

    /* #1201: THE SECOND HALF OF THE STOP CHECK -- taken HERE, at the end of
     * the observed window, because until now this step checked for a stop only
     * at its arm and a stop landing after that was not merely unreported, it
     * read as a CLEAN measurement.
     *
     * The mechanism: a stop clears IsEnabled, the session ends, and every
     * metric the verdict below is computed from then stays at zero -- no pool
     * high-water, no dropped samples, no window loss. `tripped` comes out
     * false, which this function returns as "this rate is sustainable". On the
     * final soak step that sets soakClean, so the whole query answers OK and
     * recommends a rate derived from a measurement that was cancelled partway
     * through. Clean-looking output that is entirely wrong, which is the shape
     * this family of fixes exists to stop.
     *
     * PLACED AT THE END OF THE OBSERVATION, NOT AFTER THE TEARDOWN, and the
     * difference matters. The window this must cover is exactly the span over
     * which the numbers in `s` were accumulated; a stop arriving during our
     * OWN teardown, after the data was collected, invalidates nothing and must
     * not fail a measurement that completed. So the read goes between the last
     * statistic and the first teardown statement.
     *
     * One critical section, for the pair, and that is ALL it is for here --
     * stated because the other two call sites' sections do more. There they
     * also contain the publish of IsEnabled, which is what makes the answer
     * actionable; there is no publish here, because this step is judging data
     * it already holds rather than deciding whether to arm. Do not read this
     * site as carrying the stronger property.
     *
     * The predicate's pinnedActive term is NECESSARILY FALSE by the time we
     * get here -- a stop already running at the sweep's pin would have been
     * caught by the arm check above, which refuses -- so of the three terms
     * only the live count and the generation delta can fire at this site. The
     * shared predicate is still the right thing to call: the degenerate term
     * costs one test, and a hand-written two-term copy here is exactly the
     * duplication #1201 is removing. Noted so a reader does not conclude the
     * third term is doing work it cannot do. */
    bool stopAfterObsInFlight = false;
    bool stopAfterObs;
    taskENTER_CRITICAL();
    stopAfterObs = StopRequestedSince(basis->stopGenAtBuild,
                                      basis->stopActiveAtBuild,
                                      &stopAfterObsInFlight);
    taskEXIT_CRITICAL();

    // Clean teardown BEFORE evaluating / changing rate (WINC dislikes mid-
    // stream transitions — #425/#467/#517).
    cfg->IsEnabled = false;
    Streaming_UpdateState();
    /* #1055 r1 finding 3: THIS IS A TERMINATING PATH, so it emits.
     * Before #982 the summary printed inline in Streaming_Stop(), so
     * every stop produced one. Moving the emission out left this path
     * only FLAGGING that a summary is owed, with nothing emitting it
     * until some LATER session's Streaming_Start() backstop -- which may
     * never come. That is a regression against pre-#982 behaviour, not a
     * deferral. Emitting here restores it.
     *
     * Straight away, with no SD-idle wait: unlike SYST:STR:STOP these
     * paths never arm SD logging, so there is no stop-time teardown whose
     * Streaming_ReportSdDiscard() this would need to wait for -- the
     * reason #982 deferred the emission in the first place does not apply.
     *
     * The ARM sites in these same functions deliberately do NOT emit:
     * their Streaming_UpdateState() starts a session, and Streaming_Start()
     * already carries the backstop that flushes the PREVIOUS session's
     * summary before clearing its counters. */
    Streaming_EmitSessionSummary();
    /* #870: same repair as SYST:STR:THRoughput -- see the comment there. This
     * path also arms by poking IsEnabled, never sets OPER_MEASURING, and is
     * not interlocked against a STOP parked in the SD close. */
    SCPI_ClearStreamingOperBits(cfg);

    /* #1201: a stop during the dwell discards the measurement instead of
     * scoring it. Placed AFTER the teardown above so the session is torn down
     * and the OPER bits repaired exactly as on every other path out of this
     * function -- the stop is honoured, not raced -- and before the verdict
     * below, which is the thing that must not be computed from these numbers.
     *
     * NO NEW REPORTING PATH IS ADDED, which is most of why this fix is small.
     * *outStartFailed and *outStopRequested already exist, all three call
     * sites already break on them, and #965's machinery already turns
     * *outStopRequested into a queued -200 without corrupting this query's
     * five-field reply. This site only has to raise the two flags the sweep
     * already knows how to read.
     *
     * WHICH TOKEN THE SWEEP THEN REPORTS is #895's rule, unchanged and not
     * overridden here: START_FAIL when an earlier step had measured
     * something, START_REFUSED when none had. The issue text says "the
     * existing START_FAIL path", and on the FIRST step it is actually
     * START_REFUSED -- correctly, because #895's token says whether the sweep
     * produced data the reply reports, and a sweep stopped during its first
     * dwell produced none. Spelled out because the discrepancy with the issue
     * is deliberate rather than an oversight. */
    /* #1492: read at the same point as the stop -- after the last statistic
     * and the teardown, before the verdict -- and ahead of it, for the arm's
     * reason: no queued error once the issuer is gone. A stalled link queues
     * none either, because its client may be gone too; a client that is still
     * there reads LINK_STALLED in the reply. */
    if (issuerLeftInDwell || FindIssuerGone(basis)) {
        /* log_budget: max=63 -- the longer string; the prefix with a 10-digit
         * freq is 49, so 112 of Logger's 125. */
        LOG_E("WIFI:FIND %u Hz: observation discarded - %s", (unsigned)freq,
              FindIssuerGone(basis)
                  ? "issuing TCP client left (#1492)"
                  : "no byte confirmed for 10 s, link stalled or client gone (#1492)");
        *outStopRequested = false;
        *outStartFailed = true;
        *outKBps = 0;
        return false;   // not "saturated" -- see *outStartFailed
    }
    if (stopAfterObs) {
        /* log_budget: max=61 -- both candidate strings below are exactly 61
         * bytes, and the prefix with a 10-digit uint32 freq is 49, so the
         * worst case is 110 of Logger's 125. The remedy is written LAST in
         * these messages, so an unbounded %s here would silently truncate
         * away the thing a reader needs. */
        LOG_E("WIFI:FIND %u Hz: observation discarded - %s", (unsigned)freq,
              stopAfterObsInFlight
                  ? "a stop is still in flight on the other transport (#1201/#938)"
                  : "a stop was issued and completed during the dwell (#1201/#938)");
        *outStopRequested = true;
        *outStartFailed = true;
        *outKBps = 0;
        return false;   // not "saturated" -- see *outStartFailed
    }

    // Primary trip: the SAMPLE POOL high-water reached ~full (>= FIND_BUF_FULL_PCT
    // of capacity).  After the #520 backpressure fix (streaming.c, solo WiFi/USB
    // now route through Streaming_WriteWithRetry) the encoder HOLDS samples while
    // the WiFi ring is full, so the ring sits near-full at the link rate as
    // normal operation — NOT a ceiling — and the POOL is the buffer that backs
    // up only when inflow exceeds drain.  So the pool high-water is the true
    // "can't keep up" signal; ring level is no longer a ceiling indicator (it's
    // full whenever the encoder is backpressuring).  A jitter swell the ring +
    // lower pool absorb never drives the pool high-water near full.
    bool poolFull = (poolCap > 0) &&
                    ((uint64_t)poolPeak * 100ULL >= (uint64_t)poolCap * FIND_BUF_FULL_PCT);
    // Hard secondary: actual loss — the pool overflowed (PoolExhausted /
    // QueueOverflow = QueueDropped, the single drop point post-fix) or a
    // transport dropped.  Use the grace-gated *Steady* counters so a startup
    // transient during settle doesn't false-trip a low rate (Qodo #521 — match
    // the grace semantics already used for wifiDroppedBytesSteady).
    bool lossy = (s.queueDroppedSamplesSteady > 0) ||
                 (s.wifiDroppedBytesSteady > 0) || (s.windowLossPercent > 0);
    /* #1339: a step that streamed NO sample measured nothing and must not be
     * scored clean. `s` was snapshotted before the teardown, i.e. before
     * Streaming_Stop() derives WindowLossPercent=100 for a never-completed
     * scan (#1301), and a tick before the first scan completes is a dry tick
     * kept out of the queue/WiFi drop counters (#745). So with no sample
     * streamed every term of `lossy` above can read zero and the step would
     * come out OK. Count it as lossy: a rate that carried no data is not
     * evidence it is sustainable.
     * Only a DRY step is CALLED dry (label, LOG_E_ONCE, NO_SAMPLES token):
     * zero samples, queueDroppedSamples == 0 and scanStaleDropped > 0, all
     * from the one snapshot. STATS:CLEar may run mid-step and zero every
     * counter in ONE critical section (Streaming_ClearStats), the same section
     * Streaming_GetStats reads under, so zero samples alone cannot tell a dry
     * step from a cleared one. A dry tick frees its pool slot and is never
     * booked as a drop, so a really dry step has no queue drop; a few drops
     * after a clear mean the stream was running. The stale count moves in the
     * timer ISR on each tick whose scan did not complete (from the 2nd tick);
     * it is the RAW count (the Steady one is gated on grace and
     * gScanFeedsUser). Zero samples without that evidence is LOSSY, NO_LINK.
     * Limit: all-or-nothing. A step that streamed even one sample is not
     * caught, because the count a healthy step reaches depends on the rate,
     * the dwell and the channel count, so no fixed minimum separates a sparse
     * step from a dry one at every rate.
     *
     * Logged at LOG_E like the other step causes (a STATIC message: LOG_E_ONCE
     * passes only the format on its ISR path, so it takes no arguments; the
     * rate is in the LOG_I step line), but ONCE per SYST:LOG? cycle
     * (LOG_E_ONCE): the per-step line below is LOG_I and carries NO_SAMPLES for
     * every dry step, so one error entry makes the cause findable without a
     * dry-heavy sweep filling the 64-entry ring with one LOG_E per step. */
    bool noSamples = (s.totalSamplesStreamed == 0);
    bool dry = noSamples && (s.scanStaleDropped > 0) &&
               (s.queueDroppedSamples == 0);
    if (dry) {
        LOG_E_ONCE(LOG_ONCE_FIND_NO_SAMPLES,
                   "WIFI:FIND: a step streamed 0 samples - not scored clean; "
                   "see samp= in the step lines (#1339)");
    }
    lossy = lossy || noSamples;   /* a zero-sample step is never clean */
    *outDry = dry;
    bool tripped = poolFull || lossy;

    // Use the ACTUAL observed dwell (stepTicks may round up vs obsMs/N) so the
    // KB/s denominator matches the real sleep time (Qodo).
    uint32_t obsActualMs = (uint32_t)(FIND_OCC_SAMPLES * stepTicks * portTICK_PERIOD_MS);
    uint32_t dwellMs = FIND_SETTLE_MS + obsActualMs;
    *outKBps = (dwellMs > 0)
        ? (uint32_t)((s.totalBytesStreamed * 1000ULL) / dwellMs / 1024ULL) : 0;

    // #520 tuning instrumentation (SCPI INFO), retrievable via SYST:LOG?.
    // ringHW=peak/cap is the trip gauge; pool is logged to confirm it stays low.
    LOG_I("WIFI:FIND %u Hz: samp=%u bytes=%u ringHW=%u/%u pool=%u/%u qd=%u wst=%u wlp=%u -> %s",
          (unsigned)freq, (unsigned)s.totalSamplesStreamed,
          (unsigned)s.totalBytesStreamed,
          (unsigned)occMax, (unsigned)wRingCap,
          (unsigned)poolPeak, (unsigned)poolCap,
          (unsigned)s.queueDroppedSamples,
          (unsigned)s.wifiDroppedBytesSteady, (unsigned)s.windowLossPercent,
          (!tripped ? "OK" : (dry ? "NO_SAMPLES" : (lossy ? "LOSSY" : "BUF_FULL"))));

    return tripped;
}

/* #973 / #1120: the finder's stop-request pin, and why there is no longer a
 * mailbox here.
 *
 * #973 established the placement that still governs: the pin must be taken
 * BEFORE Streaming_BeginSessionStart, because the claim is this command's
 * first OBSERVABLE effect (once it is held, a finder call on the other
 * transport already answers -200) and a stop racing it must land on the near
 * side of the baseline. That reasoning is unchanged and now lives at
 * SCPI_RunSessionStartClaimed, which takes the pin as its first action.
 *
 * What is GONE is how the values travelled. #973 shipped them through
 * file-scope statics (gWifiFindPinStopGen/gWifiFindPinStopActive, plus a
 * gWifiFindPinOwner stamp and a refusal path), because
 * SCPI_RunSessionStartClaimed's `body` signature was shared with
 * SCPI_RunThroughputBenchClaimed and changing it was out of scope for a
 * Size-S ticket. A mailbox written outside the #850 claim is clobberable by a
 * concurrent finder call on the other transport -- the claim serialises the
 * BODIES, not the wrappers -- so it needed an owner stamp to detect the
 * clobber and a -200 refusal to survive it.
 *
 * #1120 took the route that block itself named as the fix: thread the pinned
 * values as real per-call arguments through the runner. The finder is now
 * structurally identical to SCPI_StartStreaming/SCPI_StartStreamingClaimed,
 * which pinned into stack locals and passed them down all along, and a
 * stack-resident pin has no cross-transport clobber hazard to guard against.
 * So the mailbox, the owner stamp AND the refusal path are deleted together,
 * exactly as predicted -- the hazard is absent by construction rather than
 * detected and reported.
 *
 * The clobber-refusal was therefore the only observable behaviour removed,
 * and it could only ever fire on the race the mailbox introduced. Every other
 * input keeps the same tokens and the same #973/#938 log causes. */

/* #850: the session-start claim is taken by the SCPI_WifiFindRate wrapper
 * below, which is the only caller of this body. */
static scpi_result_t SCPI_WifiFindRateClaimed(scpi_t * context,
                                              uint32_t pinnedStopGen,
                                              bool pinnedStopActive) {
    /* #1120: the stop pin arrives as REAL PARAMETERS, taken by
     * SCPI_RunSessionStartClaimed ahead of its claim.
     *
     * This replaces #973's read-and-clear of a file-scope mailbox, and with
     * it the owner-stamp refusal that used to stand here. That refusal
     * existed because a mailbox written outside the #850 claim could be
     * clobbered by a concurrent finder call on the other transport between
     * the wrapper's write and this read; a stack-resident pin threaded as an
     * argument has no such window, so the hazard is gone by construction
     * rather than detected and refused. The finder is now structurally
     * identical to SCPI_StartStreaming/SCPI_StartStreamingClaimed, which
     * pinned into locals and passed them down all along.
     *
     * Behaviour for every input that is not that race is unchanged: same
     * refusal tokens, same #973/#938 log causes, same basis comparison
     * below. The one path that disappears is the refusal OF the race the
     * mailbox itself introduced. */

    // Optional params: startHz, maxHz (0/absent => defaults).
    int32_t startArg = 0, maxArg = 0;
    // #876: a present-but-unparseable rate (`FIND? 1000.5`) rejects instead of
    // silently running at the default -- contract at SCPI_OptionalParamInt32.
    if (SCPI_OptionalParamInt32(context, &startArg) == SCPI_OPT_BAD ||
        SCPI_OptionalParamInt32(context, &maxArg) == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    // #939: reject before anything is read or changed. 0 stays the default.
    if (startArg < 0 || startArg > FIND_ARG_MAX_HZ ||
        maxArg < 0 || maxArg > FIND_ARG_MAX_HZ) {
        LOG_E("SYST:STR:WIFI:FIND: startHz/maxHz must be 0 (default) or 1..%d (#939)",
              FIND_ARG_MAX_HZ);
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }

    StreamingRuntimeConfig* cfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    if (cfg->Running) {
        SCPI_ExecutionError(context, "SYST:STR:WIFI:FIND: streaming already active");
        return SCPI_RES_ERR;
    }

    const tPowerData* pPower = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    if (pPower == NULL ||
        (pPower->powerState != POWERED_UP && pPower->powerState != POWERED_UP_EXT_DOWN)) {
        SCPI_ExecutionError(context, "SYST:STR:WIFI:FIND: device must be powered up");
        return SCPI_RES_ERR;
    }

    if (cfg->ActiveInterface != StreamingInterface_WiFi) {
        SCPI_ExecutionError(context,
            "SYST:STR:WIFI:FIND: requires ActiveInterface=WiFi (SYST:STR:INT 1)");
        return SCPI_RES_ERR;
    }

    uint16_t type1Count = 0, totalEnabled = 0;
    bool hasAd7609 = false;
    Streaming_CountActiveChannels(&type1Count, &totalEnabled, &hasAd7609);
    (void)type1Count; (void)hasAd7609;   // raw finder no longer derives an ADC cap
    if (totalEnabled == 0) {
        SCPI_ExecutionError(context, "SYST:STR:WIFI:FIND: no ADC channels enabled");
        return SCPI_RES_ERR;
    }

    // #939: with no client, a sweep whose climb steps score clean soaks until the
    // transport auto-stop (#1072), up to 12 times, holding the sending port for
    // ~12 min (measured). A TCP caller is its own client, so it passes. This sees
    // a socket, not a reader. A TCP caller that leaves mid-sweep, or stops
    // reading for FIND_LINK_STALL_MS, is caught by #1492 below: the sweep ends
    // and its stream is not sent to a client accepted later
    // (one chip-side limit: wifi_tcp_server_WriteStream). Nothing drops a client for
    // not reading, so one that stays connected keeps the slot until the console
    // idle timeout. A USB caller's sweep still runs on for whichever TCP client
    // holds the slot.
    if (!wifi_tcp_server_HasActiveClient()) {
        SCPI_ExecutionError(context, "SYST:STR:WIFI:FIND: connect a TCP client first");
        return SCPI_RES_ERR;
    }

    // RAW-throughput finder: the climb is bounded by FIND_ARG_MAX_HZ, NOT by the
    // ADC-accuracy caps (T2 1000 Hz muxed-scan limit, ISR ceiling, etc.).
    // Those caps are a separate ADC-sampling-accuracy layer — the finder's job
    // is to measure what the WiFi transport can actually push for this packet
    // size.  The usable streaming rate is set downstream from the finder result
    // + a subsequent soak, not clamped here (a finder constrained by the caps
    // would just re-measure the caps).
    uint32_t hardMax = (maxArg > 0) ? (uint32_t)maxArg : FIND_DEFAULT_MAX_HZ;

    uint32_t freq = (startArg > 0) ? (uint32_t)startArg : FIND_DEFAULT_START_HZ;
    if (freq < 1) freq = 1;
    if (freq > hardMax) freq = hardMax;

    // Save state to restore on exit (mirrors SCPI_RunThroughputBench).
    // ALSO save Frequency/ClockPeriod: FindMeasureStep pokes them every step,
    // and a later no-argument SYST:STR:START reuses cfg->Frequency — so without
    // restoring, the finder (a query!) would silently leave the last probed
    // rate as the next stream's rate (Qodo #521 correctness bug).
    StreamingTestMode savedTestMode;            // #1504: mode, pattern AND forced flag
    Streaming_TestModeSave(&savedTestMode);
    uint64_t savedFrequency = StreamFreq_Get(cfg);      // Frequency is uint64_t — no truncation
    uint32_t savedClockPeriod = cfg->ClockPeriod;
    bool savedRateConfigured = Streaming_IsRateConfigured();   /* #730, see above */
    Streaming_SetBenchmarkMode(BENCHMARK_NOCAP);   // bypass cap to probe the link
    Streaming_SetTestPattern(3);                   // fullscale: worst-case PB size

    const tBoardConfig* pBoardConfig = BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    uint32_t clkFreq = TimerApi_FrequencyGet(pBoardConfig->StreamingConfig.TimerIndex);

    // Save SD mode: PrepareStreamingBuffers quiesces SD (WRITE->NONE) and the
    // finder doesn't stream to SD, so restore it on every exit (Qodo #521).
    sd_card_manager_mode_t savedSdMode = SaveSdMode();

    // #520: establish the WiFi buffer partition + sample-pool ourselves — the
    // cfg-poke start below (like SCPI_RunThroughputBench) does NOT, so without
    // this the pipeline has no buffers and the encoder produces 0 bytes.
    // Build the channel mapping first (sizes the sample-pool element), then
    // auto-balance-partition with the actual channel count.
    volatile AInRuntimeArray* pRtAin =
        BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);
    FindStallClock stallClock;   /* #1492 */
    {
        wifi_tcp_server_sendProgress_t p;
        wifi_tcp_server_GetSendProgress(&p);
        FindStallClockInit(&stallClock, p.handed, p.confirmed);
    }
    FindStepBasis basis = {
        .pBoardConfig     = pBoardConfig,
        .pRuntimeChannels = (const AInRuntimeArray*)pRtAin,
        .mappingSelAtBuild = 0,
        /* #973/#1120: taken at DISPATCH by SCPI_RunSessionStartClaimed and
         * received here as this function's parameters, not re-read. The #938
         * pin that used to sit at this line was inside the claim and after
         * the parse and the power/interface/channel-count gates, so a stop
         * that raced the arm had already been folded into the baseline by the
         * time it ran -- taking the pin ahead of
         * Streaming_BeginSessionStart is the fix.
         * The pair still describes one instant: they were read together in
         * one critical section, just an earlier one (the runner's, ahead of
         * its claim). */
        .stopGenAtBuild    = pinnedStopGen,
        .stopActiveAtBuild = pinnedStopActive,
        /* #1492: the issuer, not the current connection -- see
         * wifi_tcp_server_GetIssuerGeneration. */
        .issuerTcp         = wifi_tcp_server_ContextIsTcp(context),
        .issuerGeneration  = wifi_tcp_server_ContextIsTcp(context)
                             ? wifi_tcp_server_GetIssuerGeneration() : 0u,
        .stall             = &stallClock,
    };
    {
        Streaming_BuildChannelMapping(pBoardConfig, (const AInRuntimeArray*)pRtAin);
        /* #868: read the provenance back FROM the mapping rather than
         * recomputing it here -- a recompute samples the runtime config a
         * second time, and a preemption in between would record the NEW set as
         * this mapping's provenance and defeat every step's check (the #846
         * reasoning, verbatim from SCPI_StartStreamingClaimed).  It covers the
         * sample-pool partition carved just below too: that is sized from this
         * mapping's count. */
        basis.mappingSelAtBuild = Streaming_GetChannelMappingSelection();
        const AInChannelMapping* chMap = Streaming_GetChannelMapping();
        uint8_t ec = (chMap != NULL) ? chMap->count : 0u;
        const bool dioInSet = Streaming_SessionLogsDio();   /* #1570 */
        MemoryConfig* mcfg = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
        if (!PrepareStreamingBuffers(mcfg->samplePoolCount,
                                     AInSampleList_StreamElementSize(ec, dioInSet),
                                     PREP_LAYOUT_MEASURE)) {
            Streaming_TestModeRestore(&savedTestMode);
            RestoreSdMode(savedSdMode);
            SCPI_ExecutionError(context, "SYST:STR:WIFI:FIND: buffer prepare failed");
            return SCPI_RES_ERR;
        }
        /* #1570: after the quiesce above, so no set of an earlier session
         * is ever read with this session's layout. */
        Streaming_SetDioInSet(dioInSet);
        /* #1621/#1641 (fw#1643 r1): the ring metrics cover THIS session, as
         * at START -- after the re-partition, before the first arm. */
        sd_card_manager_ResetRingMetrics();
        UsbCdc_ResetRingMetrics();
    }

    /* #1492: from here to the restore below no stream byte reaches any client
     * but the issuer. Bound inside the session claim, before the first arm;
     * released at the one exit below, after the last teardown. */
    if (basis.issuerTcp) {
        wifi_tcp_server_BindStream(basis.issuerGeneration);
    }

    uint32_t lastGoodHz = 0;
    uint32_t lastGoodKBps = 0;
    bool startFailed = false;
    /* #965: latches TRUE only when the call that set startFailed also
     * reported its cause as the #938 stopRequested pin (never cfgBusy/
     * mappingMoved/inputsGone). Read once, at the reason chain below, to
     * decide whether this refusal gets a queued SCPI error -- see that
     * comment for why only this one of the four causes does. */
    bool startFailedByStop = false;
    /* #895: has ANY step completed a full arm+dwell+observe+teardown cycle?
     * This is what separates the sweep's two failure tokens (see the reason
     * chain at the end).  A step that TRIPPED counts -- FindMeasureStep did
     * real work and returned a real verdict, it just wasn't a clean one -- so
     * this is deliberately not `lastGoodHz > 0`, which would misreport a
     * refusal following the debounce's first trip as "never started". */
    bool anyStepMeasured = false;
    /* #1339: has ANY scored step NOT read dry? Together with anyStepMeasured it
     * separates NO_SAMPLES (every scored step dry) from NO_LINK. */
    bool anyStepNotDry = false;
    bool saturated = false;
    bool confirmTrip = false;   // debounce: require 2 consecutive trips to lock

    // WiFi ring capacity — informational only (logged alongside the pool gauge).
    // The trip is on the sample-pool high-water mark (see FindMeasureStep header),
    // which a backlog reaches only once the ring is full, so the ring size DOES
    // gate the result over a fixed dwell: PREP_LAYOUT_MEASURE above keeps it at
    // the pre-#1714 96 KB (#1714).
    uint8_t* wRingBuf = NULL; uint32_t wRingCap = 0;
    StreamingBufferPool_GetWifi(&wRingBuf, &wRingCap);

    // Coarse AIMD climb: geometric step up until a step trips twice in a row.
    while (freq <= hardMax) {
        uint32_t kbps = 0;
        bool sf = false;
        bool stopHit = false;
        bool dry = false;
        bool sat = FindMeasureStep(cfg, &basis, clkFreq, wRingCap, freq, FIND_DWELL_MS, &kbps, &sf, &stopHit, &dry);
        if (sf) { startFailed = true; startFailedByStop = stopHit; break; }
        /* #895: past the refusal test, so this step measured.  Set at ALL
         * THREE call sites even though sites 2 and 3 cannot reach it with the
         * flag still false (both are gated on lastGoodHz > 0, which only a
         * clean step here can set).  Uniform on purpose: the three refusal
         * CAUSES are already folded into one bool by FindMeasureStep, and
         * treating one call site as special is how the twin gets left behind
         * when the gating on 2/3 is next changed. */
        anyStepMeasured = true;
        anyStepNotDry = anyStepNotDry || !dry;   /* #1339, all three sites */

        if (!sat) {
            confirmTrip = false;   // clean step clears any pending debounce
            lastGoodHz = freq;
            lastGoodKBps = kbps;
            // Additive-ish increase: bigger steps low, finer near the top so a
            // single overshoot can't slam the WINC.
            uint32_t stepUp = (freq < hardMax / 2) ? (freq / 4 + 500) : 500;
            freq += stepUp;
            vTaskDelay(pdMS_TO_TICKS(FIND_INTERSTEP_MS));
        } else if (!confirmTrip) {
            // Debounce: WiFi saturation is bimodal — a single transient ring
            // spike at a low step shouldn't collapse the result.  Re-test the
            // SAME freq once; only lock saturation if it trips again (#520 HW
            // tuning 2026-05-31: 1/5 runs collapsed to 900 Hz on a transient).
            confirmTrip = true;
            LOG_I("WIFI:FIND %u Hz: trip - re-testing (debounce)", (unsigned)freq);
            vTaskDelay(pdMS_TO_TICKS(FIND_INTERSTEP_MS));
            // freq unchanged → loop re-measures this step
        } else {
            saturated = true;   // tripped twice in a row → real saturation
            break;              // freq holds the confirmed-saturated rate
        }
    }

    // Binary-search refinement: the coarse climb's geometric step can skip a
    // wide band (HW 2026-05-31: 5×T1 jumped 3858 -> 5322, leaving the real
    // ~5 kHz ceiling unprobed and the recommendation needlessly conservative).
    // When the climb confirmed saturation, bisect the (lastGoodHz, freq)
    // bracket — known-clean vs known-saturated — down to FIND_RESOLUTION_HZ to
    // pin the real ceiling.  A transient false-trip here only narrows toward
    // lastGoodHz (conservative, safe), so no debounce is needed in this phase.
    if (saturated && lastGoodHz > 0 && freq > lastGoodHz + FIND_RESOLUTION_HZ) {
        uint32_t lo = lastGoodHz;   // highest confirmed-clean
        uint32_t hi = freq;         // confirmed-saturated
        while (hi - lo > FIND_RESOLUTION_HZ) {
            uint32_t mid = lo + (hi - lo) / 2;
            uint32_t kbps = 0;
            bool sf = false;
            bool stopHit = false;
            bool dry = false;
            bool sat = FindMeasureStep(cfg, &basis, clkFreq, wRingCap, mid, FIND_DWELL_MS, &kbps, &sf, &stopHit, &dry);
            if (sf) {
                /* #868: PROPAGATE, don't just leave the loop. This branch used
                 * to break with startFailed still false ("keep coarse
                 * lastGood"), which sends the sweep on to the soak stage on a
                 * basis it could not verify -- and once #868 can refuse an arm
                 * here, that is a basis that has MOVED. The soak's own arm is
                 * then refused too and sets this a second later, so the common
                 * outcome was merely one wasted arm; but when the soak
                 * candidate falls below FIND_SOAK_MIN_HZ the soak loop never
                 * runs at all, and the sweep returns NO_CLEAN_SOAK for what is
                 * actually a refused arm (Qodo). All three call sites now
                 * agree: *outStartFailed means the step did not happen, and a
                 * sweep whose basis moved or is moving reports a refusal.
                 * #895: which of the two refusal tokens that is depends on
                 * whether anything had been measured yet -- from HERE it is
                 * always START_FAIL, because reaching this loop requires a
                 * clean step to have set lastGoodHz. */
                startFailed = true;
                startFailedByStop = stopHit;   /* #965, see site 1 */
                break;
            }
            anyStepMeasured = true;   /* #895, see site 1 */
            anyStepNotDry = anyStepNotDry || !dry;   /* #1339 */
            if (sat) {
                hi = mid;
            } else {
                lo = mid;
                lastGoodHz = mid;
                lastGoodKBps = kbps;
            }
            vTaskDelay(pdMS_TO_TICKS(FIND_INTERSTEP_MS));
        }
    }

    // ---- Soak-confirm stage (#520, 2026-06-01) ----------------------------
    // The arc/refine above use a 3 s dwell, which OVERESTIMATES the sustainable
    // rate (clean-for-3s != clean-for-20s; the WiFi ceiling is a bimodal cliff).
    // Start at the −10% backoff and SOAK 20 s; on any loss (pool-full or drops)
    // walk down −2% and re-soak; lock the first rate that soaks fully clean.
    // Runs on the SAME persistent stream session (never reconnect mid-find).
    uint32_t recommendedHz = 0;
    uint32_t recommendedKBps = 0;
    bool soakClean = false;
    if (!startFailed && lastGoodHz > 0) {
        uint32_t cand = (uint32_t)((uint64_t)lastGoodHz * FIND_SOAK_START_NUM / FIND_SOAK_START_DEN);
        uint32_t streak = 0;   // consecutive clean 60 s soaks at the current cand
        for (uint32_t it = 0; it < FIND_SOAK_MAX_ITERS && cand >= FIND_SOAK_MIN_HZ; it++) {
            uint32_t kbps = 0; bool sf = false;
            bool stopHit = false;
            bool dry = false;
            bool sat = FindMeasureStep(cfg, &basis, clkFreq, wRingCap, cand, FIND_SOAK_MS, &kbps, &sf, &stopHit, &dry);
            if (sf) { startFailed = true; startFailedByStop = stopHit; break; }   /* #965, see site 1 */
            anyStepMeasured = true;   /* #895, see site 1 */
            anyStepNotDry = anyStepNotDry || !dry;   /* #1339 */
            if (!sat) {                       // a clean 60 s soak
                streak++;
                recommendedKBps = kbps;       // track the clean rate's wire rate
                LOG_I("WIFI:FIND soak %u Hz CLEAN (%u/%u)",
                      (unsigned)cand, (unsigned)streak, (unsigned)FIND_SOAK_CLEAN_STREAK);
                if (streak >= FIND_SOAK_CLEAN_STREAK) {   // N in a row → lock
                    recommendedHz = cand; soakClean = true;
                    break;
                }
                // else re-soak the SAME rate to build the streak
            } else {                          // any loss → reset streak, walk down −2%
                streak = 0;
                LOG_I("WIFI:FIND soak %u Hz LOSSY -> -2%% (streak reset)", (unsigned)cand);
                cand = (uint32_t)((uint64_t)cand * FIND_SOAK_STEP_NUM / FIND_SOAK_STEP_DEN);
            }
            vTaskDelay(pdMS_TO_TICKS(FIND_INTERSTEP_MS));
        }
    }

    // Restore prior streaming config + SD mode.  cfg->IsEnabled is already
    // false here (FindMeasureStep stops streaming each step); Frequency/
    // ClockPeriod are restored so the finder leaves no side effect on a
    // subsequent no-arg SYST:STR:START (Qodo #521).
    /* #1492: every step has torn its stream down by now (each FindMeasureStep
     * clears IsEnabled before it returns), so the stream is device-wide again
     * for whatever runs next. But the step's teardown does not wait for the
     * encoder, so an iteration that began before IsEnabled cleared can still
     * be writing a packet; released now, that packet would go to whichever
     * client holds the slot -- the issuer's successor when the issuer left.
     * Wait for the encoder first, bounded like SYST:STR:STOP's identical
     * wait (#1227): once quiescent it re-checks IsEnabled and starts no
     * further packet. On timeout release anyway rather than hold the binding
     * for the device's whole next session, and say so. */
    if (basis.issuerTcp) {
        const TickType_t qStart = xTaskGetTickCount();
        while (!Streaming_TasksAreQuiescent()) {
            if ((xTaskGetTickCount() - qStart) > pdMS_TO_TICKS(200)) {
                LOG_E("WIFI:FIND: encoder not quiescent after 200 ms - "
                      "releasing the stream binding anyway (#1492)");
                break;
            }
            vTaskDelay(1);
        }
        wifi_tcp_server_UnbindStream();
    }
    Streaming_TestModeRestore(&savedTestMode);
    StreamFreq_Set(cfg, savedFrequency);
    cfg->ClockPeriod = savedClockPeriod;
    Streaming_RestoreRateConfigured(savedRateConfigured);   /* #730 */
    RestoreSdMode(savedSdMode);

    // ---- Bench-fitted WiFi cap (#522) -------------------------------------
    // Clamp the soak-confirmed recommendation to the bench-fitted WiFi cap from
    // Streaming_ComputeMaxFreqForConfig() (which includes the per-format WiFi
    // wire-rate term for the currently configured interface/format/channels).
    // The live soak measures THIS environment; the equation is the empirical
    // hard ceiling we never recommend above — this also hardens against a
    // transient-high arc spike (the 2026-06-02 overnight's miss mode).  The raw
    // arc ceiling (lastGoodHz/KBps) is reported unclamped for testing.
    bool benchClamped = false;
    if (soakClean && recommendedHz > 0) {
        // WIFI:FIND probes the WiFi path, so clamp to the WiFi transport cap
        // explicitly rather than the global ActiveInterface (which may still be
        // USB if the interface hasn't been switched) — Qodo /improve pass-6.
        uint32_t capHz = Streaming_ComputeMaxFreqForConfigIface(StreamingInterface_WiFi);
        if (capHz > 0 && recommendedHz > capHz) {
            uint32_t newKBps = (recommendedHz > 0)
                ? (uint32_t)((uint64_t)recommendedKBps * capHz / recommendedHz) : 0;
            LOG_I("WIFI:FIND bench-cap %u -> %u Hz (equation)",
                  (unsigned)recommendedHz, (unsigned)capHz);
            recommendedHz = capHz;
            recommendedKBps = newKBps;
            benchClamped = true;
        }
    }

    const char* reason;
    /* #895: the two refusal tokens are decided HERE rather than latched at the
     * call sites, and that is exact rather than approximate: once startFailed
     * is set no further FindMeasureStep call can run (site 1 breaks without
     * setting `saturated`, so site 2's gate fails; sites 2 and 3 are gated on
     * !startFailed / lastGoodHz), so anyStepMeasured is frozen at the instant
     * of the failure and reading it here is reading it then.
     *
     * The token says WHETHER the sweep produced data, never WHY it stopped:
     * all FOUR arm-refusal causes (#847 cfgBusy, #868 mappingMoved, #891
     * inputsGone, #938 stopRequested) reach here through one bool, and so do
     * the other two *outStartFailed producers -- a stream that armed but
     * never went Running, and the freq == 0 guard. Callers wanting the cause
     * read SYSTem:LOG?. (#965: `startFailedByStop`, computed alongside
     * `startFailed` at each call site, is the ONE exception -- it survives
     * past this point solely so the block below can queue a real SCPI error
     * for the stopRequested cause specifically, on top of the token+log every
     * cause already gets.)
     *
     * #938: and that instruction is now true WITHOUT QUALIFICATION. This
     * comment used to end by naming the armed-but-never-Running producer as
     * "the one case FindMeasureStep does NOT log a cause for", which left the
     * remedy documented for START_REFUSED -- read the log -- a promise the
     * code did not keep on one of its own paths. Every producer logs now; grep
     * `outStartFailed` in FindMeasureStep to check that rather than trusting
     * this sentence. */
    if (stallClock.tripped)     reason = "LINK_STALLED";  // #1492: the link confirmed nothing; not an arm refusal
    else if (startFailed && !anyStepMeasured)
                                reason = "START_REFUSED"; // refused at the first arm — nothing was measured
    else if (startFailed)       reason = "START_FAIL";    // refused mid-sweep — the fields are a partial sweep
    else if (lastGoodHz == 0)   reason = (anyStepMeasured && !anyStepNotDry)
                                    ? "NO_SAMPLES"            // #1339: every measured step was dry (0 samples + stale scans)
                                    : "NO_LINK";              // nothing sustainable, even the start freq
    else if (!soakClean)        reason = "NO_CLEAN_SOAK";  // walked to floor without a clean 20 s — link unstable
    else if (benchClamped)      reason = "BENCH_CAP";      // soak clean but clamped to bench wire ceiling
    else if (saturated)         reason = "LINK_SATURATED"; // confirmed ceiling + clean soak
    else                        reason = "HIT_MAX";        // climbed to backstop w/o saturating

    /* #965 (pre-merge audit round 1, then round 2): a stopRequested-caused
     * refusal answers START_REFUSED/START_FAIL while SYSTem:ERR? reads
     * clean -- round 1's finding. Round 1's own fix (commit 0f1a2ba12) called
     * SCPI_ErrorPush directly on the live context and was reverted, because
     * SCPI_ErrorPush is NOT queue-only in this firmware: SCPI_ErrorPushEx
     * calls SCPI_ErrorEmit (error.c:193 -> :78-84), which calls
     * context->interface->error(context, err) SYNCHRONOUSLY whenever that
     * callback is non-NULL, and BOTH transports register one (UsbCdc.c
     * .error = SCPI_USB_Error, wifi_tcp_server.c .error = SCPI_TCP_Error)
     * that formats "**ERROR: %d, \"%s\"\r\n" and writes it straight to the
     * wire. SYSTem:STReam:WIFI:FINd? is a QUERY with a five-field reply, so
     * that write corrupts this command's framing whichever side of the
     * scpi_printf below it lands on -- a real defect, not a taste call.
     *
     * Round 1's revert comment (removed here) then claimed the gap was
     * UNFIXABLE without corrupting the reply. Round 2 found that premise
     * false: context->interface is a plain, non-const pointer (types.h:428),
     * and SCPI_ErrorEmit's transport write is gated on
     * context->interface->error being non-NULL (error.c:78-84) -- nothing
     * requires that pointer to reference the real, live interface struct for
     * the duration of one push. So: swap it for a stack-local COPY of the
     * real struct with only .error nulled, push, then restore the real
     * pointer before the reply below is written. SCPI_ErrorPushEx still
     * updates the error queue, the ESR bits and context->cmd_error
     * UNCONDITIONALLY (error.c:179-199) -- none of that reads
     * context->interface -- so the queue/ESR update happens exactly as
     * before, with no transport write and no reply corruption.
     *
     * THE SECOND TRANSPORT-FACING CALLBACK. SCPI_ErrorEmit does not stop at
     * ->error: it first calls SCPI_RegSetBits(context, SCPI_REG_STB,
     * STB_QMA), and SCPI_RegSet's STB/SRE handling (ieee488.c:170-186) can
     * itself reach writeControl(context, SCPI_CTRL_SRQ, ...) ->
     * context->interface->control(...) whenever the newly-set STB bits are
     * also set in SRE. Nulling .error alone does not cover that path. It is
     * left un-nulled here -- the local copy keeps the real .control pointer
     * -- BECAUSE, not by construction, both registered .control callbacks
     * are no-ops in this firmware: SCPI_TCP_Control (wifi_tcp_server.c) and
     * SCPI_USB_Control (UsbCdc.c) both return SCPI_RES_OK with every write
     * commented out, verified at the time of this fix. If either is ever
     * made to actually write, this swap must null .control too, or move to
     * a fully-NULL local interface.
     *
     * SAFE AND BOUNDED under one critical section: SCPI_ErrorPush here
     * passes info = NULL, so SCPI_ErrorAddInternal never calls
     * SCPIDEFINE_strndup -- the whole section is one fifo_add plus a
     * handful of register writes, not an allocation.
     *
     * Scoped to stopRequested ONLY, same as round 1's reverted attempt. The
     * sibling causes (#847 cfgBusy, #868 mappingMoved, #891 inputsGone) keep
     * the pre-existing OK+token+log convention unchanged here -- unifying
     * all four onto one refusal-reporting style is a broader behaviour
     * change than this fix and stays out of this Size-S ticket. */
    if (startFailed && startFailedByStop) {
        scpi_interface_t * const realInterface = context->interface;
        scpi_interface_t queueOnlyInterface;
        taskENTER_CRITICAL();
        queueOnlyInterface = *realInterface;
        queueOnlyInterface.error = NULL;
        context->interface = &queueOnlyInterface;
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        context->interface = realInterface;
        taskEXIT_CRITICAL();
    }

    // Output: recommendedHz,recommendedKBps,reason,ceilingHz,ceilingKBps
    //   recommendedHz      = soak-confirmed clean rate, bench-clamped (0 if none)
    //   recommendedKBps    = recommendedHz > 0: its wire rate (clamp-scaled). Else the
    //                        last clean-but-unconfirmed iteration, NOT zeroed on a
    //                        streak reset -- read it only when recommendedHz > 0 (#1239)
    //   ceilingHz/KBps      = raw arc/refine ceiling (the pre-soak overestimate,
    //                         kept for diagnostics so the soak correction is visible)
    scpi_printf(context, "%u,%u,%s,%u,%u\r\n",
                (unsigned)recommendedHz, (unsigned)recommendedKBps,
                reason, (unsigned)lastGoodHz, (unsigned)lastGoodKBps);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_WifiFindRate(scpi_t * context) {
    /* #1120: no pin is taken here any more. SCPI_RunSessionStartClaimed
     * takes it as its own first action, ahead of its claim, and passes it
     * down -- so this wrapper is now the three-line shape every other
     * wrapper in this file has, and a future command routed through the
     * runner inherits the guard instead of having to remember it. */
    return SCPI_RunSessionStartClaimed(context, SCPI_WifiFindRateClaimed,
                                       "SYSTem:STReam:WIFI:FINd?");
}

// =====================================================================
// #377 iperf2 SCPI handlers
// =====================================================================

static bool Iperf2_RefuseIfStreaming(scpi_t * context) {
    StreamingRuntimeConfig* pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    /* #857: `IsEnabled || Running`, not &&. Found as the twin of the SYST:MEM:*
     * guard this PR converts -- the same defect, in the other direction: an &&
     * test reads FALSE for the whole interval between the two flags (START
     * publishes IsEnabled, then Streaming_UpdateState flips Running; stop
     * clears them in turn), so it refused only the fully-established middle of
     * a session and admitted both ends. Starting an iperf2 server or client
     * there puts a saturating TCP load on the WINC while a session arms.
     *
     * Only the test is corrected. This command is NOT converted to the
     * config-change claim, because it is not a config change: it starts a
     * network task rather than mutating a cap input or MemoryConfig, so it has
     * nothing for START's arm-time observation to protect, and taking the claim
     * would refuse unrelated setters for the length of an iperf run. */
    if (pStreamCfg->IsEnabled || pStreamCfg->Running) {
        SCPI_ExecutionError(context, "SYST:WIFI:IPERF: stop streaming first");
        return true;
    }
    return false;
}

// Optional [port=5001] arg
static scpi_result_t SCPI_Iperf2_TcpServer(scpi_t * context) {
    int32_t port = IPERF2_DEFAULT_PORT;
    // #876: an unparseable port rejects; absent keeps the default.
    if (SCPI_OptionalParamInt32(context, &port) == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (port <= 0 || port > 65535) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    if (Iperf2_RefuseIfStreaming(context)) return SCPI_RES_ERR;
    if (!Iperf2_StartTcpServer((uint16_t)port)) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_Iperf2_UdpServer(scpi_t * context) {
    int32_t port = IPERF2_DEFAULT_PORT;
    // #876: an unparseable port rejects; absent keeps the default.
    if (SCPI_OptionalParamInt32(context, &port) == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (port <= 0 || port > 65535) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    if (Iperf2_RefuseIfStreaming(context)) return SCPI_RES_ERR;
    if (!Iperf2_StartUdpServer((uint16_t)port)) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

// Common <ip>,[port=5001],[dur_s=10] parser
static bool Iperf2_ParseClientArgs(scpi_t * context, char* ipBuf,
                                   size_t ipBufLen, int32_t* port,
                                   int32_t* duration_sec) {
    size_t ipLen = 0;
    *port = IPERF2_DEFAULT_PORT;
    *duration_sec = 10;
    // #888: no second SCPI_ErrorPush here. The -109 that used to sit here
    // queued a second, usually wrong code on top of libscpi's: an unquoted
    // host argument reported -104 followed by a spurious "Missing parameter"
    // when the parameter was present. Safe to delete because SCPI_ParamCopyText
    // queues on every reachable failure exit with mandatory=TRUE -- the
    // !buffer/!copy_len -310 is unreachable (both are real addresses here),
    // SCPI_Parameter queues on each of its own reachable exits (-109 absent,
    // parser.c:713; -103 bad separator, :723; -150 unusable token, :746), and
    // the one remaining arm, a token that is not a quoted string, pushes -104
    // itself (:1267). See #885's fuller walk on ADCChanRangeSetClaimed
    // (SCPIADC.c) for why this property is the precondition for removing a push.
    //
    // The two OPTIONAL parses below are a different class: absent keeps the
    // default, and present-but-unparseable is rejected through
    // SCPI_OptionalParamInt32 (#876, merged from main), so they push exactly
    // one error themselves.
    if (!SCPI_ParamCopyText(context, ipBuf, ipBufLen, &ipLen, TRUE)) {
        return false;
    }
    // #876: unparseable port/duration rejects instead of arming on a default
    // the client never chose; absent keeps the default.
    if (SCPI_OptionalParamInt32(context, port) == SCPI_OPT_BAD ||
        SCPI_OptionalParamInt32(context, duration_sec) == SCPI_OPT_BAD) {
        return false;
    }
    if (*port <= 0 || *port > 65535 || *duration_sec < 1 ||
        *duration_sec > 3600) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return false;
    }
    return true;
}

static scpi_result_t SCPI_Iperf2_TcpClient(scpi_t * context) {
    char ipBuf[32];
    int32_t port, duration_sec;
    if (!Iperf2_ParseClientArgs(context, ipBuf, sizeof(ipBuf), &port,
                                 &duration_sec)) return SCPI_RES_ERR;
    if (Iperf2_RefuseIfStreaming(context)) return SCPI_RES_ERR;
    if (!Iperf2_StartTcpClient(ipBuf, (uint16_t)port,
                               (uint32_t)duration_sec)) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_Iperf2_UdpClient(scpi_t * context) {
    char ipBuf[32];
    int32_t port, duration_sec;
    if (!Iperf2_ParseClientArgs(context, ipBuf, sizeof(ipBuf), &port,
                                 &duration_sec)) return SCPI_RES_ERR;
    if (Iperf2_RefuseIfStreaming(context)) return SCPI_RES_ERR;
    if (!Iperf2_StartUdpClient(ipBuf, (uint16_t)port,
                               (uint32_t)duration_sec)) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

// SYST:WIFI:IPERF:TXBLast <port>,<duration_s>
// Listen+accept TX-blast for #399 — repeated-session-safe TX throughput.
// Device listens on port; on accept, sends 1400-byte chunks for duration.
// PC connects with any TCP client (iperf -c, nc, etc.) and measures bytes
// received as device's TX throughput.
static scpi_result_t SCPI_Iperf2_TxBlast(scpi_t * context) {
    int32_t port, duration_sec;
    if (!SCPI_ParamInt32(context, &port, TRUE)) return SCPI_RES_ERR;
    if (!SCPI_ParamInt32(context, &duration_sec, TRUE)) return SCPI_RES_ERR;
    /* #1506: the 3600 s ceiling is checked here as well as in
     * Iperf2_StartTxBlast (IPERF2_MAX_DURATION_S), so an over-long duration
     * answers -222 like the client commands (Iperf2_ParseClientArgs), not the
     * -200 the module's refusal used to turn into. */
    if (port <= 0 || port > 65535 || duration_sec <= 0 || duration_sec > 3600) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    if (Iperf2_RefuseIfStreaming(context)) return SCPI_RES_ERR;
    if (!Iperf2_StartTxBlast((uint16_t)port, (uint32_t)duration_sec)) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_Iperf2_Stop(scpi_t * context) {
    Iperf2_Stop();
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_Iperf2_Stats(scpi_t * context) {
    Iperf2_Stats s;
    Iperf2_GetStats(&s);
    scpi_printf(context, "Mode=%d\r\n", (int)s.mode);
    scpi_printf(context, "Active=%d\r\n", (int)(s.active ? 1 : 0));
    scpi_printf(context, "Completed=%d\r\n", (int)(s.completed ? 1 : 0));
    scpi_printf(context, "Bytes=%llu\r\n", (unsigned long long)s.bytes_transferred);
    scpi_printf(context, "DurationMs=%u\r\n", (unsigned)s.duration_ms);
    scpi_printf(context, "KBps=%u\r\n", (unsigned)s.kbps);
    scpi_printf(context, "UdpTotalPkt=%u\r\n", (unsigned)s.udp_total_pkt);
    scpi_printf(context, "UdpLostPkt=%u\r\n", (unsigned)s.udp_lost_pkt);
    scpi_printf(context, "UdpOutOfOrder=%u\r\n", (unsigned)s.udp_outoforder);
    return SCPI_RES_OK;
}

// #399 workaround — limit MAX_PENDING_TX (= WINC HIF queue depth in flight).
// 0 restores compile-time default (4), 1-4 throttle TX rate.
static scpi_result_t SCPI_Iperf2_SetMaxPending(scpi_t * context) {
    int32_t n;
    if (!SCPI_ParamInt32(context, &n, TRUE)) return SCPI_RES_ERR;
    if (n < 0 || n > 4) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    Iperf2_SetMaxPending((uint8_t)n);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_Iperf2_GetMaxPending(scpi_t * context) {
    SCPI_ResultInt32(context, (int32_t)Iperf2_GetMaxPending());
    return SCPI_RES_OK;
}

// #399 workaround toggle — auto-HRESet WiFi after every iperf2 session.
static scpi_result_t SCPI_Iperf2_SetAutoReset(scpi_t * context) {
    int32_t v;
    if (!SCPI_ParamInt32(context, &v, TRUE)) return SCPI_RES_ERR;
    Iperf2_SetAutoReset(v != 0);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_Iperf2_GetAutoReset(scpi_t * context) {
    SCPI_ResultInt32(context, Iperf2_GetAutoReset() ? 1 : 0);
    return SCPI_RES_OK;
}

// #399 diagnostic — visibility into WINC HIF state across iperf2 sessions.
// Shows current/last gCtx state plus a free-socket probe (only when IDLE).
static scpi_result_t SCPI_Iperf2_Diag(scpi_t * context) {
    Iperf2_Diag d;
    Iperf2_GetDiag(&d);
    scpi_printf(context, "Mode=%d\r\n", (int)d.mode);
    scpi_printf(context, "DataSock=%d\r\n", (int)d.data_sock);
    scpi_printf(context, "ListenSock=%d\r\n", (int)d.listen_sock);
    scpi_printf(context, "PendingTx=%u\r\n", (unsigned)d.pending_tx);
    scpi_printf(context, "AbortPending=%d\r\n", (int)(d.abort_pending ? 1 : 0));
    scpi_printf(context, "BytesConfirmed=%llu\r\n",
                (unsigned long long)d.bytes_confirmed);
    scpi_printf(context, "LastSendRc=%d\r\n", (int)d.last_send_rc);
    scpi_printf(context, "SendErrCount=%u\r\n", (unsigned)d.send_err_count);
    scpi_printf(context, "WincState=%u\r\n", (unsigned)d.winc_state);
    if (d.free_tcp_sockets == 0xFF) {
        scpi_printf(context, "FreeTcpSockets=skipped\r\n");
        scpi_printf(context, "FreeUdpSockets=skipped\r\n");
    } else {
        scpi_printf(context, "FreeTcpSockets=%u\r\n",
                    (unsigned)d.free_tcp_sockets);
        scpi_printf(context, "FreeUdpSockets=%u\r\n",
                    (unsigned)d.free_udp_sockets);
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_ClearStreamStats(scpi_t * context) {
    Streaming_ClearStats();
    // Reset WiFi TCP send tracking counters atomically
    wifi_tcp_server_context_t* pTcp = wifi_manager_GetTcpServerContext();
    if (pTcp != NULL) {
        taskENTER_CRITICAL();
        pTcp->client.wifiTcpBytesSent = 0;
        pTcp->client.wifiTcpBytesConfirmed = 0;
        pTcp->client.wifiTcpSendErrors = 0;
        pTcp->client.wifiTcpPartialSends = 0;
        pTcp->client.wifiPartialBytesMissing = 0;
        pTcp->client.wifiTcpOverBytesExtra = 0;     // #956: same epoch as the line above
        pTcp->client.wifiTcpInflightOverflow = 0;   // #956
        pTcp->client.wifiWriteBufferRejectedCalls = 0;
        pTcp->client.wifiWriteBufferRejectedBytes = 0;
        // #956: this site DELIBERATELY DOES NOT TOUCH THE IN-FLIGHT RING.
        //
        // It used to hand-roll a ring-ONLY reset (zeroing inflightHead/Tail and
        // inflightSizes while leaving tcpInFlight at its outstanding-send
        // count) -- the half-reset that ResetInflightRing()'s contract comment
        // warns desyncs head/tail for the session.  The first fix for that
        // zeroed BOTH halves.  That is worse, and a pre-merge review caught it:
        // the ring is LIVE TRANSPORT STATE owned by the send/completion pair,
        // not a statistic.  Zeroing tcpInFlight while the WINC still owes
        // completions admits sends past the physical cap, and a later old
        // completion pops a NEW send's slot or accrues false over-byte stats
        // against a zero size -- a fresh instance of the very mis-pairing #956
        // exists to remove.
        //
        // Resetting NEITHER half is correct and removes the original defect by
        // construction: there is no partial reset if there is no reset.  The
        // ring is reset only where a reset is safe -- the three socket-teardown
        // sites, after which no completion can arrive for a stale slot.
        //
        // Residual, pre-existing and NOT fixed by this change: clearing
        // wifiTcpBytesSent while a send is outstanding still lets that send's
        // completion add to Confirmed with its Sent contribution erased, a
        // permanent per-session offset docs/STREAMING_AND_ADC.md already
        // documents.  Draining
        // before clearing is the only real answer and is out of scope here.
        // #560/#475 Opt 0 — listener-health counters. Reset only on this
        // operator-initiated clear (NOT at stream start) so the slow PATH-1
        // listen-slot leak stays visible across streaming sessions.
        pTcp->socketOpenFails = 0;
        pTcp->listenFails = 0;
        pTcp->acceptFails = 0;
        pTcp->acceptRefused = 0;
        pTcp->acceptAdopted = 0;               // #1428
        pTcp->adoptLatchedAbortSkips = 0;      // #1418
        wifi_tcp_server_ClearRecvSessionDiscards();  // #1428
        pTcp->clientForceClosed = 0;
        pTcp->listenReopens = 0;
        pTcp->listenHardResets = 0;
        pTcp->client.idleClosed = 0;  // #676: idle-timeout closes (sibling listener-health counter)
        taskEXIT_CRITICAL();
        wifi_manager_ClearIpConflicts();  // #1324
    }
    wifi_manager_ClearStaLinkStats();  // #1580: device health, so CLEar only, never START
    wifi_manager_ClearWincZeroGrantStats();  // #1592: likewise
    wifi_manager_ClearWincInitFaultResets();  // #1602: likewise
    // Reset SD write metrics
    sd_card_manager_ResetWriteMetrics();
    sd_card_manager_ResetRingMetrics();   /* #1621: and the drain-gap stamp */
    UsbCdc_ResetRingMetrics();            /* #1641: the USB ring low-water */
    AInSampleList_PoolResetMaxUsed();
    SCPI_SyncQuesBits();
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetLossThreshold(scpi_t * context) {
    int32_t pct;
    if (!SCPI_ParamInt32(context, &pct, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (pct < 1 || pct > 100) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    Streaming_SetLossThreshold((uint32_t)pct);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetLossThreshold(scpi_t * context) {
    SCPI_ResultInt32(context, (int32_t)Streaming_GetLossThreshold());
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetFlowWindow(scpi_t * context) {
    int32_t size;
    if (!SCPI_ParamInt32(context, &size, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (size < 0 || (size > 0 && size < 20) || size > 10000) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    Streaming_SetFlowWindowOverride((uint32_t)size);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetFlowWindow(scpi_t * context) {
    SCPI_ResultInt32(context, (int32_t)Streaming_GetFlowWindowOverride());
    return SCPI_RES_OK;
}

/**
 * #397 SYST:STReam:CONSumer:GRACe <sec> — grace window in seconds for the
 * self-heal transport check.  Streaming auto-stops only when every
 * configured transport (USB/WiFi/SD per ActiveInterface) has been
 * unhealthy for longer than this window.  Range 5..300, default 60.
 * Runtime-only.
 */
static scpi_result_t SCPI_SetTransportGrace(scpi_t * context) {
    int32_t sec;
    if (!SCPI_ParamInt32(context, &sec, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (sec < 5 || sec > 300) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    Streaming_SetTransportGraceSec((uint32_t)sec);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetTransportGrace(scpi_t * context) {
    SCPI_ResultInt32(context, (int32_t)Streaming_GetTransportGraceSec());
    return SCPI_RES_OK;
}

/**
 * SYSTem:STReam:LOSS:GRACe <sec> — #450
 * Sets the startup-drop grace window.  Drops within `sec` seconds of
 * Streaming_Start are counted only in the existing *DroppedBytes totals;
 * drops after also accumulate in the new *DroppedBytesSteady counters.
 * Range 0..60, default 3.  Runtime-only.
 *
 * Takes effect IMMEDIATELY: the grace check reads gLossGraceSec at every
 * drop site, so mid-session changes shift the classification of
 * subsequent drops.  This matches the LOSS:THREshold pattern, where
 * tuning the threshold during a live measurement is the intended use
 * case.  If a snapshot-at-Start contract is wanted, callers should set
 * GRACe before calling SYST:STR:START.
 */
static scpi_result_t SCPI_SetLossGrace(scpi_t * context) {
    int32_t sec;
    if (!SCPI_ParamInt32(context, &sec, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (sec < 0 || sec > 60) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    if (!Streaming_SetLossGraceSec((uint32_t)sec)) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetLossGrace(scpi_t * context) {
    SCPI_ResultInt32(context, (int32_t)Streaming_GetLossGraceSec());
    return SCPI_RES_OK;
}

/**
 * STATus:QUEStionable:CONDition? wrapper that syncs streaming health
 * bits from the streaming engine before reading the register.
 */
/**
 * #691: OPER_SD_LOGGING is asserted at STR:START and was only cleared at
 * STR:STOP, so it stayed set after SD logging stopped MID-stream — the
 * #689 dir-cap firing, a disk-full, or an FS write error all drop the SD
 * manager out of WRITE mode without touching the register. A client polling
 * the status registers saw "SD logging active" while the archive copy had
 * silently stopped growing.
 *
 * Recomputed from live SD state before an OPER query instead. Only the SD
 * bit is touched: OPER_MEASURING is owned by the start/stop path.
 *
 * CLIENTS MUST POLL STATus:OPERation:CONDition? FOR THIS, NOT THE EVENt
 * REGISTER. libscpi latches only POSITIVE transitions into the event register
 * when no transition filters are configured (ieee488.c: `val = ((old_val ^
 * val) & val) | event`), and the OPER group declares SCPI_REG_NONE for both
 * ptfilt and ntfilt. An SD stop is 1->0, so it never reaches OPER/OPER:EVENt.
 * The CONDition register — which is what this fixes and what the companion
 * test asserts — does reflect it. (An earlier revision of this comment
 * claimed the 1->0 would latch; that was wrong, and Qodo caught it.)
 *
 * #852: requires the status lock to be held. Its two callers are the OPER
 * query wrappers below, and they hold it across this sync AND their own read
 * of the register, so the value a client is handed is the one this sync just
 * wrote rather than one the other transport overwrote in between. The SD /
 * streaming predicates it evaluates do not take this mutex and do not block.
 */
static void SCPI_SyncOperSdBitLocked(void) {
    const sd_card_manager_settings_t* sd =
        (const sd_card_manager_settings_t*)BoardRunTimeConfig_Get(
            BOARDRUNTIME_SD_CARD_SETTINGS);
    /* The refusal flags are belt-and-braces, not the load-bearing term.
     *
     * Correcting my own earlier comment here: it claimed a #689 dir-cap
     * refusal "leaves mode at WRITE". It does not — that path sets
     * mode = SD_CARD_MANAGER_MODE_NONE (sd_card_manager.c), and a mid-session
     * rotation re-enters OPEN_FILE and hits the same path. What I actually
     * observed on the bench was the cap firing LATER than my two fixed
     * sample points, not mode persisting; I mis-attributed the timing to a
     * state that never held. enable+WRITE alone would in fact have been
     * sufficient.
     *
     * The flags are kept because they also cover the disk-full stop and cost
     * nothing, but they are defence in depth rather than the reason this
     * works.
     *
     * Deliberately NOT sd_card_manager_IsWriteReady(): that also requires an
     * open handle in WRITE_TO_FILE state, which is briefly false during every
     * normal file rotation (#split) — it would blink the bit off and latch a
     * spurious 1->0 in the OPER EVENt register on a perfectly healthy session. */
    /* Gated on an active streaming session so a benchmark run OUTSIDE a stream
     * does not report "SD logging active" — SD mode is also WRITE during
     * SYST:STOR:SD:BENCHmark.
     *
     * Scope, stated honestly: this gate does NOT exclude a benchmark run
     * CONCURRENTLY with a stream, because the session is genuinely active then
     * (audit of #752 made this point and it is correct). During that window the
     * bit reports the benchmark's WRITE mode. That window is already outside
     * supported use — the quiescence rule says not to issue SCPI mid-stream,
     * and the benchmark additionally shares the SD ring with the stream — so it
     * is left rather than papered over with a benchmark-specific interlock. */
    /* No NULL check on sd. BoardRunTimeConfig_Get() returns NULL only for an
     * INVALID parameter (its default / NUM_OF_ELEMENTS branch); every named
     * case returns the address of a member of a static struct, and
     * BOARDRUNTIME_SD_CARD_SETTINGS is a compile-time constant naming a real
     * case. Every other callback in this file relies on the same reasoning
     * (docs/MCU_REFERENCE.md standing rule), so guarding only here would be inconsistent. */
    const bool logging = Streaming_IsActiveOnNonWifiInterface() &&
                         sd->enable &&
                         (sd->mode == SD_CARD_MANAGER_MODE_WRITE) &&
                         !sd_card_manager_StartupDirFull() &&
                         !sd_card_manager_StartupDiskFull();
    if (logging) {
        SCPI_SetOperBitsLocked(OPER_SD_LOGGING);
    } else {
        SCPI_ClearOperBitsLocked(OPER_SD_LOGGING);
    }

    /* #783: clear the finalising bit once the manager actually reaches idle.
     * Doing it HERE rather than in the stop path is what makes the bit usable:
     * this runs on every OPER query, so a client polling STAT:OPER:COND? sees
     * the bit drop by itself the moment the drain completes. Set in one place
     * (the stop path, on expiry), cleared in one place (here, on idle). */
    if (sd_card_manager_IsIdle()) {
        SCPI_ClearOperBitsLocked(OPER_SD_FINALIZING);
    }
}

/* #852: the four STATus query wrappers below hold the status lock across the
 * sync AND the register access, then format the reply outside it.
 *
 * The sync has to be inside for the obvious reason -- it is a fan-out RMW of
 * both contexts. The read has to be inside it too, for two less obvious ones:
 *
 *   - CONDition: without the lock, the other transport can rewrite the
 *     register between this task's sync and this task's read, so the client
 *     is handed a value its own query did not produce.
 *   - EVENt: libscpi's SCPI_StatusOperationEventQ / ...QuestionableEventQ
 *     (minimal.c:171/119) are themselves a read-then-clear of the event
 *     register, and the fan-out cascade CONDition -> EVENt writes that same
 *     register on the foreign context. Interleaving the two drops a latched
 *     event or resurrects a cleared one.
 *
 * The read-and-clear is spelled out here rather than delegated to libscpi
 * because libscpi emits the RESULT between its read and its clear, and
 * SCPI_ResultInt32 reaches the transport write callback. Holding a mutex
 * across a transport write would let one transport's back-pressure stall the
 * other's status queries. Value-for-value identical to the libscpi original;
 * only the ordering of the (lock-free) result write moves.
 */
static scpi_result_t SCPI_OperConditionQ(scpi_t * context) {
    scpi_reg_val_t val;
    const bool held = SCPI_StatusLock_Take();
    SCPI_SyncOperSdBitLocked();
    val = SCPI_RegGet(context, SCPI_REG_OPERC);
    SCPI_StatusLock_Give(held);
    SCPI_ResultInt32(context, (int32_t)val);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_OperEventQ(scpi_t * context) {
    scpi_reg_val_t val;
    const bool held = SCPI_StatusLock_Take();
    SCPI_SyncOperSdBitLocked();
    val = SCPI_RegGet(context, SCPI_REG_OPER);
    SCPI_RegSet(context, SCPI_REG_OPER, 0);
    SCPI_StatusLock_Give(held);
    SCPI_ResultInt32(context, (int32_t)val);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_QuesConditionQ(scpi_t * context) {
    const scpi_reg_val_t bits = SCPI_ComputeQuesBits();
    scpi_reg_val_t val;
    const bool held = SCPI_StatusLock_Take();
    SCPI_SyncQuesBitsLocked(bits);
    val = SCPI_RegGet(context, SCPI_REG_QUESC);
    SCPI_StatusLock_Give(held);
    SCPI_ResultInt32(context, (int32_t)val);
    return SCPI_RES_OK;
}

/**
 * STATus:QUEStionable[:EVENt]? wrapper that syncs streaming health
 * bits before reading (and clearing) the event register.
 */
static scpi_result_t SCPI_QuesEventQ(scpi_t * context) {
    const scpi_reg_val_t bits = SCPI_ComputeQuesBits();
    scpi_reg_val_t val;
    const bool held = SCPI_StatusLock_Take();
    SCPI_SyncQuesBitsLocked(bits);
    val = SCPI_RegGet(context, SCPI_REG_QUES);
    SCPI_RegSet(context, SCPI_REG_QUES, 0);
    SCPI_StatusLock_Give(held);
    SCPI_ResultInt32(context, (int32_t)val);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_GetStreamStats(scpi_t * context) {
    StreamingStats s;
    Streaming_GetStats(&s);
    scpi_printf(context, "TotalSamplesStreamed=%llu\r\n", (unsigned long long)s.totalSamplesStreamed);
    /* #1390: queued (so inside TotalSamplesStreamed) then discarded unsent by
     * the #533 session drain; delivered = TotalSamplesStreamed - this. Not a
     * loss term (see streaming.h). */
    scpi_printf(context, "StopDiscardedSamples=%u\r\n", (unsigned)s.stopDiscardedSamples);
    scpi_printf(context, "StopDiscardedDioSamples=%u\r\n", (unsigned)s.stopDiscardedDioSamples);
    scpi_printf(context, "TotalBytesStreamed=%llu\r\n", (unsigned long long)s.totalBytesStreamed);
    scpi_printf(context, "QueueDroppedSamples=%u\r\n", (unsigned)s.queueDroppedSamples);
    // #499: split sub-counters — QueueDroppedSamples is their sum (kept for back-compat).
    //   PoolExhaustedSamples = sample pool depth too shallow for the rate.
    //   QueueOverflowSamples = streaming_Task drain too slow (queue full while pool has slots).
    // #483: Steady = post-grace subset of QueueDroppedSamples (no per-sub-counter Steady).
    scpi_printf(context, "QueueDroppedSamplesSteady=%u\r\n", (unsigned)s.queueDroppedSamplesSteady);
    scpi_printf(context, "PoolExhaustedSamples=%u\r\n", (unsigned)s.poolExhaustedSamples);
    scpi_printf(context, "QueueOverflowSamples=%u\r\n", (unsigned)s.queueOverflowSamples);
    scpi_printf(context, "UsbDroppedBytes=%u\r\n", (unsigned)s.usbDroppedBytes);
    scpi_printf(context, "UsbDroppedBytesSteady=%u\r\n", (unsigned)s.usbDroppedBytesSteady);
    scpi_printf(context, "WifiDroppedBytes=%u\r\n", (unsigned)s.wifiDroppedBytes);
    scpi_printf(context, "WifiDroppedBytesSteady=%u\r\n", (unsigned)s.wifiDroppedBytesSteady);
    {
        // #1388: one snapshot, under the TCP write lock, of every field below.
        // wifi_tcp_server_GetStats says why the lock is needed.
        wifi_tcp_server_stats_t ws;
        wifi_tcp_server_GetStats(&ws);
        // Always print for consistent response schema
        scpi_printf(context, "WifiTcpBytesSent=%llu\r\n", (unsigned long long)ws.bytesSent);
        scpi_printf(context, "WifiTcpBytesConfirmed=%llu\r\n", (unsigned long long)ws.bytesConfirmed);
        // #1388: sends handed to the WINC whose completion has not arrived.
        // From this one reply, WifiTcpInFlight == 0 && WifiCirbufProduced ==
        // WifiCirbufConsumed means the send path holds no byte, so
        // Sent - Confirmed is final for the epoch.  A client must read an
        // absent or unparseable field as NOT JUDGEABLE (older firmware), never
        // as drained.
        scpi_printf(context, "WifiTcpInFlight=%u\r\n", (unsigned)ws.inFlight);
        scpi_printf(context, "WifiTcpSendErrors=%u\r\n", (unsigned)ws.sendErrors);
        scpi_printf(context, "WifiTcpPartialSends=%u\r\n", (unsigned)ws.partialSends);
        // #367 diag: cumulative byte shortfall across all partial sends
        scpi_printf(context, "WifiPartialBytesMissing=%u\r\n", (unsigned)ws.partialMissing);
        // #956 diag: the opposite direction of the line above (completion
        // confirmed MORE than the popped slot claimed).  Non-zero = ring
        // mis-pairing, not stream damage.  With both directions counted,
        // WifiTcpBytesSent - WifiTcpBytesConfirmed ==
        // WifiPartialBytesMissing - WifiTcpOverBytesExtra, bounded in-flight
        // residual aside -- but ONLY when WifiTcpSendErrors (printed above, from
        // the same snapshot) is 0 and no client teardown fell inside the epoch.
        // An errored completion leaves its whole send, at most WIFI_WBUFFER_SIZE,
        // on the left with nothing on the right, and a teardown strands every
        // outstanding send the same way.  An earlier revision stated the identity
        // unconditionally, which was false.  The full statement, and the bound
        // that holds with errors: wifiTcpOverBytesExtra in wifi_tcp_server.h.
        scpi_printf(context, "WifiTcpOverBytesExtra=%u\r\n", (unsigned)ws.overBytesExtra);
        // #956 diag: flush attempts refused by TcpServerFlush's authoritative
        // in-flight cap check — a count of ring overruns PREVENTED, each one an
        // attempt the pre-fix unlocked cap check would have let through.  The
        // bytes are retried, so this is not loss.  Non-zero under WiFi streaming
        // load is expected (producer contention at the cap); 0 on an idle or
        // control-only channel.
        scpi_printf(context, "WifiTcpInflightOverflow=%u\r\n", (unsigned)ws.inflightOverflow);
        // #371 diag: WriteBuffer-side rejection counters (should match wifiDroppedBytes)
        scpi_printf(context, "WifiWriteBufferRejectedCalls=%u\r\n", (unsigned)ws.rejectedCalls);
        scpi_printf(context, "WifiWriteBufferRejectedBytes=%u\r\n", (unsigned)ws.rejectedBytes);
        // #371 diag: raw circular-buffer SPSC counters — invariant: produced >= consumed,
        // and (produced - consumed) <= buf_size.  If violated, NumBytesFree underflows.
        scpi_printf(context, "WifiCirbufProduced=%u\r\n", (unsigned)ws.cirbufProduced);
        scpi_printf(context, "WifiCirbufConsumed=%u\r\n", (unsigned)ws.cirbufConsumed);
        scpi_printf(context, "WifiCirbufBufSize=%u\r\n", (unsigned)ws.cirbufBufSize);
        // #475 step 3: how long the TCP listen socket has been continuously
        // open.  0 = currently closed.  Long values combined with the
        // silent-failure log lines from #477 give operators a way to spot
        // stuck listen sockets.  See #475 for the eventual periodic-recycle
        // watchdog this enables.
        scpi_printf(context, "WifiListenUptimeSec=%u\r\n",
                    (unsigned)wifi_manager_GetListenSocketUptimeSec());
        // #560/#475 Opt 0 — listener-health counters (persist across streaming
        // sessions; reset at boot + on STATS:CLEar).  Let a client distinguish
        // "association up but TCP listener dead": WifiListenState + a nonzero
        // WifiSocketOpenFails (WINC TCP-table exhaustion) / climbing
        // WifiAcceptRefused (PATH-2 zombie) pinpoint the wedge that ADDR?/ping
        // cannot see.
        scpi_printf(context, "WifiListenState=%u\r\n", (unsigned)ws.listenState);
        scpi_printf(context, "WifiSocketOpenFails=%u\r\n", (unsigned)ws.socketOpenFails);
        scpi_printf(context, "WifiListenFails=%u\r\n", (unsigned)ws.listenFails);
        scpi_printf(context, "WifiAcceptFails=%u\r\n", (unsigned)ws.acceptFails);
        scpi_printf(context, "WifiAcceptRefused=%u\r\n", (unsigned)ws.acceptRefused);
        scpi_printf(context, "WifiClientForceClosed=%u\r\n", (unsigned)ws.clientForceClosed);
        scpi_printf(context, "WifiListenReopens=%u\r\n", (unsigned)ws.listenReopens);
        scpi_printf(context, "WifiListenHardResets=%u\r\n", (unsigned)ws.listenHardResets);
        scpi_printf(context, "WifiIdleClosed=%u\r\n", (unsigned)ws.idleClosed);  // #663/#676
        scpi_printf(context, "WifiIpConflicts=%u\r\n", (unsigned)wifi_manager_GetIpConflicts());  // #1324
        // #1592: TX buffer grants of address 0, and the WINC resets made for
        // them (since boot / STATS:CLEar, not stream START).
        scpi_printf(context, "WincZeroGrants=%lu\r\n", (unsigned long)wifi_manager_GetWincZeroGrants());
        scpi_printf(context, "WincZeroGrantResets=%lu\r\n", (unsigned long)wifi_manager_GetWincZeroGrantResets());
        // #1602: WINC resets made for a failed WINC init (since boot /
        // STATS:CLEar, not stream START).
        scpi_printf(context, "WincInitFaultResets=%lu\r\n", (unsigned long)wifi_manager_GetWincInitFaultResets());
        {
            // #1580: STA link-loss episodes (since boot / STATS:CLEar, not
            // stream START); definitions at wifi_manager_sta_link_stats_t.
            wifi_manager_sta_link_stats_t ls;
            wifi_manager_GetStaLinkStats(&ls);
            scpi_printf(context, "WifiStaDisconnects=%lu\r\n", (unsigned long)ls.disconnects);
            scpi_printf(context, "WifiStaReconnectAttempts=%lu\r\n", (unsigned long)ls.reconnectAttempts);
            scpi_printf(context, "WifiStaReconnects=%lu\r\n", (unsigned long)ls.reconnects);
            scpi_printf(context, "WifiStaLastReconnectMs=%lu\r\n", (unsigned long)ls.lastReconnectMs);
        }
        // #1428: accepts that adopted a reused held number (#1410), and RECV
        // replies the WINC driver discarded on a session-ID mismatch.
        scpi_printf(context, "WifiAcceptAdopted=%u\r\n", (unsigned)ws.acceptAdopted);
        scpi_printf(context, "WifiAdoptLatchedAbortSkips=%u\r\n", (unsigned)ws.adoptLatchedAbortSkips);  // #1418
        scpi_printf(context, "WifiRecvSessionDiscards=%u\r\n", (unsigned)ws.recvSessionDiscards);
    }
    scpi_printf(context, "UsbBytesSent=%llu\r\n", (unsigned long long)UsbCdc_GetWireBytesSent());
    /* fw#1361: host halt-clears on the data IN endpoint (host pipe recovery,
     * survived without loss); bytes of a previous opener's reply discarded at
     * a port reopen; and the port opens that discarded one. */
    scpi_printf(context, "UsbHostHaltClears=%lu\r\n", (unsigned long)UsbCdc_GetHostHaltClears());
    /* fw#1455: the same on the data OUT endpoint (the host resetting its OUT
     * pipe). Counted only; the vendor RX clear path is unchanged. */
    scpi_printf(context, "UsbHostRxHaltClears=%lu\r\n", (unsigned long)UsbCdc_GetHostRxHaltClears());
    scpi_printf(context, "UsbWriteDropBytes=%llu\r\n", (unsigned long long)UsbCdc_GetWriteDropBytes());
    scpi_printf(context, "UsbReopenAborts=%lu\r\n", (unsigned long)UsbCdc_GetReopenAborts());
    {
        /* #1449: USB device-layer events since boot and the CDC session
         * state, readable over TCP while USB is not answering. A suspend and
         * resume moves only the first two counters; a bus reset moves
         * UsbResetEvents and, once the host re-configures, UsbConfiguredEvents.
         * UsbCdcState: 0 INIT, 1 PROCESS (serving the host), 2 BEGIN_CLOSE,
         * 3 WAIT (parked until the host asserts DTR), 4 CLOSED.
         * UsbConfigured: 1 after the last CONFIGURED, 0 after a teardown. */
        UsbCdcBusEventSnapshot_t ev;
        UsbCdc_GetBusEventSnapshot(&ev);
        scpi_printf(context, "UsbSuspendEvents=%lu\r\n", (unsigned long)ev.suspendEvents);
        scpi_printf(context, "UsbResumeEvents=%lu\r\n", (unsigned long)ev.resumeEvents);
        scpi_printf(context, "UsbResetEvents=%lu\r\n", (unsigned long)ev.resetEvents);
        scpi_printf(context, "UsbConfiguredEvents=%lu\r\n", (unsigned long)ev.configuredEvents);
        scpi_printf(context, "UsbDeconfiguredEvents=%lu\r\n", (unsigned long)ev.deconfiguredEvents);
        scpi_printf(context, "UsbCdcState=%lu\r\n", (unsigned long)ev.cdcState);
        scpi_printf(context, "UsbConfigured=%u\r\n", (unsigned)(ev.configured ? 1U : 0U));
    }
    {
        /* #1449: the USB receive path, readable over TCP while USB input is
         * not answering. Read over USB, UsbReadArmed is always 0 and
         * UsbReadPendingBytes is this command's own length.
         * On a board whose input has stopped, with UsbReadArmed=1:
         *   UsbRxIrpQueued=0: the driver lost or finished the read without
         *     telling the CDC layer.
         *   =1, UsbRxPacketReady=0: no packet arrived.
         *   =1, =1, UsbRxDmaChannels=0: the arrival interrupt was lost.
         *   =1, =1, a channel set: UsbRxDmaErrors up: a DMA bus error the
         *     driver skipped; otherwise UsbRxDmaRemaining above 0: the copy
         *     never finished; 0: its completion interrupt was lost. */
        UsbCdcRxSnapshot_t rx;
        UsbCdc_GetRxSnapshot(&rx);
        scpi_printf(context, "UsbTaskPasses=%lu\r\n", (unsigned long)rx.taskPasses);
        scpi_printf(context, "UsbReadArmed=%u\r\n", (unsigned)(rx.readArmed ? 1U : 0U));
        scpi_printf(context, "UsbReadPendingBytes=%lu\r\n", (unsigned long)rx.readPendingBytes);
        scpi_printf(context, "UsbReadSubmitFails=%lu\r\n", (unsigned long)rx.readSubmitFails);
        scpi_printf(context, "UsbReadLastResult=%ld\r\n", (long)rx.readLastResult);
        scpi_printf(context, "UsbReadsCompleted=%lu\r\n", (unsigned long)rx.readsCompleted);
        scpi_printf(context, "UsbRxIrpQueued=%u\r\n", (unsigned)(rx.irpQueued ? 1U : 0U));
        scpi_printf(context, "UsbRxPacketReady=%u\r\n", (unsigned)(rx.packetReady ? 1U : 0U));
        scpi_printf(context, "UsbRxDmaChannels=%u\r\n", (unsigned)rx.rxDmaInUseMask);
        scpi_printf(context, "UsbRxDmaEnabled=%u\r\n", (unsigned)rx.rxDmaEnabledMask);
        scpi_printf(context, "UsbRxDmaRemaining=%lu\r\n", (unsigned long)rx.rxDmaRemaining);
        scpi_printf(context, "UsbRxDmaErrors=%lu\r\n", (unsigned long)rx.rxDmaErrors);
        scpi_printf(context, "UsbTxDmaErrors=%lu\r\n", (unsigned long)rx.txDmaErrors);
    }
    {
        /* #1234: USB write state, readable over TCP while USB is not
         * answering. UsbWriteStalled=1: a write waited past its timeout (the
         * #525 latch), so later waits return at once. UsbWriteInFlight=1: a
         * transfer is still waiting for its WRITE_COMPLETE, and nothing new,
         * a SCPI reply included, goes out until it completes. That
         * completion, or a DTR assert, clears the latch.
         * UsbWriteStallAgeMs: how long the latch has been set, 0 while clear. */
        bool usbStalled = false, usbInFlight = false;
        uint32_t usbStallAgeMs = 0U;
        UsbCdc_GetWriteStallState(&usbStalled, &usbInFlight, &usbStallAgeMs);
        scpi_printf(context, "UsbWriteStalled=%u\r\n", (unsigned)(usbStalled ? 1U : 0U));
        scpi_printf(context, "UsbWriteInFlight=%u\r\n", (unsigned)(usbInFlight ? 1U : 0U));
        scpi_printf(context, "UsbWriteStallAgeMs=%lu\r\n", (unsigned long)usbStallAgeMs);
    }
    scpi_printf(context, "SdDroppedBytes=%u\r\n", (unsigned)s.sdDroppedBytes);
    scpi_printf(context, "SdDroppedBytesSteady=%u\r\n", (unsigned)s.sdDroppedBytesSteady);
    {
        sd_card_write_metrics_t sdm;
        sd_card_manager_GetWriteMetricsSnapshot(&sdm);
        scpi_printf(context, "SdWriteCalls=%u\r\n", (unsigned)sdm.writeCallCount);
        scpi_printf(context, "SdWriteSectors=%u\r\n", (unsigned)sdm.writeSectorCount);
        scpi_printf(context, "SdBytesWritten=%llu\r\n", (unsigned long long)sdm.writeBytesTotal);
        scpi_printf(context, "SdWriteErrors=%u\r\n", (unsigned)sdm.writeErrors);
        scpi_printf(context, "SdWriteMaxLatencyMs=%u\r\n", (unsigned)sdm.writeMaxLatencyMs);
        scpi_printf(context, "SdWriteAlignedCopies=%u\r\n", (unsigned)sdm.writeAlignedCopies);
        /* #1621: the SD circular ring's high-water mark (SdRingMinFreeBytes=-1
         * until a write reached it), and the longest gap between drains while
         * a full sector was buffered -- the whole no-drain window (f_write +
         * f_sync, a split's close and open, scheduling), where
         * SdWriteMaxLatencyMs is one disk_write. A long card stall the ring
         * rode out shows here with SdDroppedBytes=0; one that overflowed it
         * shows SdRingMinFreeBytes near 0. NOT covered: a failed write's
         * remount discards the ring (a reset, not a drain), so that loss
         * shows only in SdDroppedBytes. */
        scpi_printf(context, "SdRingFillMaxBytes=%u\r\n", (unsigned)sdm.ringFillMaxBytes);
        scpi_printf(context, "SdRingMinFreeBytes=%ld\r\n",
                    (sdm.ringFillMaxBytes == 0u) ? -1L : (long)sdm.ringMinFreeBytes);
        scpi_printf(context, "SdRingDrainWaitMaxMs=%u\r\n", (unsigned)sdm.ringDrainWaitMaxMs);
    }
    {
        /* #1167: the card's free space during (and after) an SD session, and
         * the ms since that reading. -1/-1 before the first valid reading of
         * the stream. No SD I/O: the SD task publishes it from FatFs's in-RAM
         * free-cluster count, and the age grows while that count is
         * unavailable. */
        int64_t sdFree = -1;
        int64_t sdFreeAgeMs = -1;
        sd_card_manager_GetSessionFree(&sdFree, &sdFreeAgeMs);
        scpi_printf(context, "SdFreeBytes=%lld\r\n", (long long)sdFree);
        scpi_printf(context, "SdFreeAgeMs=%lld\r\n", (long long)sdFreeAgeMs);
    }
    scpi_printf(context, "EncoderFailures=%u\r\n", (unsigned)s.encoderFailures);
    scpi_printf(context, "EncoderFailuresSteady=%u\r\n", (unsigned)s.encoderFailuresSteady);
    scpi_printf(context, "EncoderDroppedSamples=%u\r\n", (unsigned)s.encoderDroppedSamples);
    scpi_printf(context, "EncoderDroppedSamplesSteady=%u\r\n", (unsigned)s.encoderDroppedSamplesSteady);
    scpi_printf(context, "DioDroppedSamples=%u\r\n", (unsigned)s.dioDroppedSamples);
    scpi_printf(context, "DioDroppedSamplesSteady=%u\r\n", (unsigned)s.dioDroppedSamplesSteady);
    scpi_printf(context, "EosOverruns=%u\r\n", (unsigned)s.eosOverruns);
    /* #735: iterations that ran with another tick already pending, so the
     * emitted value may belong to a later tick than its stamp. NOT loss -- the
     * sample was streamed and its value is real -- so it is excluded from the
     * loss total, like EosOverruns. Reported so a client doing absolute phase
     * alignment can tell that the stamp-to-value offset is not fixed. */
    scpi_printf(context, "CatchUpSamples=%u\r\n", (unsigned)s.catchUpSamples);
    // #1723: period matches that got no timer ISR (interrupts masked for longer
    // than a period). Each is a sample that was never taken, and every later
    // stamp is one period early. Not in SampleLossPercent (that total counts
    // samples the firmware knew about); a client judging a session as lossless
    // must check this field too.
    scpi_printf(context, "TimerTicksLost=%u\r\n", (unsigned)s.timerTicksLost);
    // #557/#563: ticks where the shared scan was armed but its EOS hadn't fired
    // by the next HW trigger (scan-busy / frozen data). Reported as its OWN
    // staleness metric — NOT folded into SampleLossPercent (the stale sample was
    // still streamed, just with frozen data; same exclusion as EosOverruns).
    // ~0 with the scan cap in place; non-zero flags over-rate / NOCAP scan-busy.
    scpi_printf(context, "ScanStaleDropped=%u\r\n", (unsigned)s.scanStaleDropped);
    // #1018: post-grace subset -- the term the session-end LOG_E summary
    // actually uses for its "(all post-grace)" total. Raw ScanStaleDropped
    // above is unchanged (still the lifetime counter).
    scpi_printf(context, "ScanStaleDroppedSteady=%u\r\n", (unsigned)s.scanStaleDroppedSteady);
    /* #814: NOT loss -- a clipped sample is delivered, it is just untrustworthy
     * as a measurement, so it is absent from every loss percentage below. The
     * mask is over sample-list SLOTS (bit j = the j-th enabled channel in this
     * session), matching validMask, not over board channel numbers. */
    scpi_printf(context, "ClippedSamples=%llu\r\n", (unsigned long long)s.clippedSamples);
    scpi_printf(context, "ClippedChannelMask=%u\r\n", (unsigned)s.clippedChannelMask);
    // #541 D-A diag: ticks where a T1 result was not ready (ARDY clear) at
    // the deferred task's direct read.  Expected 0; non-zero ticks emitted
    // that channel with its validMask bit clear.
    scpi_printf(context, "T1ArdyMisses=%u\r\n", (unsigned)s.t1ArdyMisses);
#if READ_LOOP_PROFILE
    {
        /* #251: per-tick time of the deferred task's per-channel loop -- the
         * ADC-side term of the NQ1 cap. Divide the mean by the enabled channel
         * count for a per-channel figure; T1-only vs T2-only configs separate
         * the ARDY-direct branch from the LATEST-cache branch.
         *
         * Nanoseconds, not microseconds: a one-channel loop is well under a
         * microsecond, so integer us would print 0 exactly where the T1 figure
         * is wanted. It stays an integer because every STATS consumer parses
         * integers (the python harness int-coerces, python-core skips what
         * int() rejects, daqifi-core's map is ulong.TryParse), and ns is the
         * cap model's own unit. One count is 1e9 / CORETIMER_FrequencyGet() ns
         * (7.94 ns at 126 MHz). That is the clock the BUILD targets; a unit
         * whose PLL did not switch at boot (TimerApi_ClockMatchesBuild() false)
         * would scale these by the clock ratio, as it does every SYS_TIME delay.
         *
         * Integer only, ordered so nothing wraps 64 bits: the mean is taken in
         * counts first (< 2^32, because no tick exceeds the max), kept to 1/1000
         * count, then scaled. Never sum * 1e9, which would wrap after ~146 s of
         * summed loop time. */
        const uint64_t coreHz = (uint64_t)CORETIMER_FrequencyGet();
        const uint64_t maxNs = ((uint64_t)s.readLoopMaxCycles * 1000000000ULL) / coreHz;
        uint64_t meanNs = 0u;
        if (s.readLoopCount > 0u) {
            const uint64_t meanMilliCycles =
                (s.readLoopCycles / s.readLoopCount) * 1000ULL +
                ((s.readLoopCycles % s.readLoopCount) * 1000ULL) / s.readLoopCount;
            meanNs = (meanMilliCycles * 1000000ULL) / coreHz;
        }
        scpi_printf(context, "ReadLoopMaxNs=%llu\r\n", (unsigned long long)maxNs);
        scpi_printf(context, "ReadLoopMeanNs=%llu\r\n", (unsigned long long)meanNs);
    }
#endif
    // Timer ISR tracking (#265): actual ISR entry count this session (64-bit
    // so it never wraps in practice). Compare against (TotalSamplesStreamed
    // + QueueDroppedSamples) to verify every timer event is accounted for,
    // and against (freq × duration) to see whether the timer is firing at
    // the requested rate or rate-limited.
    scpi_printf(context, "TimerISRCalls=%llu\r\n", (unsigned long long)s.timerISRCalls);
    // #367 diag: bytes sitting in WiFi circular buffer at session end (Stop)
    scpi_printf(context, "CircularBufferEndBytes=%u\r\n", (unsigned)s.circularBufferEndBytes);
    // #499 diag: sample-pool peak utilization this session.  Compare with
    // SamplePoolCount (MEM:FREE?) — if Used == Count, the pool was saturated
    // and PoolExhaustedSamples > 0 makes sense.  If Used << Count but
    // QueueOverflowSamples > 0, the queue is the bottleneck (streaming_Task
    // drain too slow), not the pool.
    scpi_printf(context, "SamplePoolMaxUsed=%u\r\n",
                (unsigned)AInSampleList_PoolMaxUsed());
#if PB_PROFILE_COUNTERS
    // #388 PB streaming profile counters (compile-time gated).  Raw cycle
    // counts at SYSCLK/2 = 100 MHz on PIC32MZ — divide by 1e8 for seconds,
    // or by 100 for microseconds.  Compare ratios across rows to identify
    // the dominant bottleneck (encoder vs writebuf-copy vs dma-copy vs
    // dma-idle).
    scpi_printf(context, "PbEncodeCycles=%llu\r\n", (unsigned long long)s.pbEncodeCycles);
    scpi_printf(context, "PbEncodeMaxCycles=%u\r\n", (unsigned)s.pbEncodeMaxCycles);
    scpi_printf(context, "PbEncodeBytesOut=%llu\r\n", (unsigned long long)s.pbEncodeBytesOut);
    scpi_printf(context, "UsbWriteBufCycles=%llu\r\n", (unsigned long long)s.usbWriteBufCycles);
    scpi_printf(context, "UsbDmaCopyCycles=%llu\r\n", (unsigned long long)s.usbDmaCopyCycles);
    scpi_printf(context, "UsbDmaPendingCycles=%llu\r\n", (unsigned long long)s.usbDmaPendingCycles);
    scpi_printf(context, "UsbDmaIdleCount=%u\r\n", (unsigned)s.usbDmaIdleCount);
#endif

    // Compute sample loss percentage (64-bit intermediate to avoid overflow)
    uint64_t totalSampleAttempts = s.totalSamplesStreamed + s.queueDroppedSamples;
    uint32_t sampleLoss = totalSampleAttempts > 0
        ? (uint32_t)((s.queueDroppedSamples * 100ULL) / totalSampleAttempts) : 0;
    scpi_printf(context, "SampleLossPercent=%u\r\n", (unsigned)sampleLoss);

    // #1249: SampleLossPercent floors to 0 below 1%, which hides up to
    // ~5,700 dropped samples on a 120 s run. SampleLossPPM is the same ratio
    // in parts per million (dropped * 1e6 / attempts), so a 0.44% loss reads
    // ~4400. SampleLossPercent is unchanged: shipped clients parse it. The
    // 64-bit product cannot overflow: queueDroppedSamples is uint32, so
    // the product is < 2^52.
    uint32_t sampleLossPpm = totalSampleAttempts > 0
        ? (uint32_t)((s.queueDroppedSamples * 1000000ULL) / totalSampleAttempts) : 0;
    scpi_printf(context, "SampleLossPPM=%u\r\n", (unsigned)sampleLossPpm);

    // Compute byte loss percentage (combined across all outputs).
    // Can exceed 100% when multiple outputs drop simultaneously.
    uint64_t totalDroppedBytes = s.usbDroppedBytes + s.wifiDroppedBytes + s.sdDroppedBytes;
    uint32_t byteLoss = s.totalBytesStreamed > 0
        ? (uint32_t)((totalDroppedBytes * 100ULL) / s.totalBytesStreamed) : 0;
    scpi_printf(context, "ByteLossPercent=%u\r\n", (unsigned)byteLoss);
    scpi_printf(context, "WindowLossPercent=%u\r\n", (unsigned)s.windowLossPercent);
    // #1353: commands refused by the mid-stream gate since START / STATS:CLEar.
    scpi_printf(context, "MidStreamRefusals=%u\r\n", (unsigned)Streaming_GetMidStreamRefusals());
    /* #1641: the USB write ring's least free space since START / STATS:CLEar
     * (-1 until a write reached it). Last, so no existing line moves. It is
     * headroom, not loss: a host read pause the ring rode out shows as a low
     * value with UsbDroppedBytes=0. SCPI replies on USB share the ring. */
    scpi_printf(context, "UsbRingMinFreeBytes=%ld\r\n", (long)UsbCdc_GetRingMinFreeBytes());

    // Sync QUES bits from streaming engine to SCPI registers on each stats query
    SCPI_SyncQuesBits();

    return SCPI_RES_OK;
}

/**
 * Quiesce the SD card before its DMA write buffer is replaced.
 * Closes the SD write file (filesystem safety) and waits for SD idle.
 * USB is assumed already waited by caller. The WINC SPI is NOT handled here:
 * "idle" is only true at the instant it is read, so SCPI_SwapCoherentDmaBuffers
 * checks it and swaps in one step (#1279 r3).
 * @return true if successful, false if a timeout occurred
 */
static bool SCPI_QuiesceSdForDmaResize(void) {
    // SD: close write file so f_write can't be mid-DMA during reset.
    // Only interrupt WRITE mode (DMA consumer). Leave READ/LIST/DELETE alone.
    {
        sd_card_manager_settings_t* pSd = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
        if (pSd && pSd->mode == SD_CARD_MANAGER_MODE_WRITE) {
            pSd->mode = SD_CARD_MANAGER_MODE_NONE;
            sd_card_manager_UpdateSettings(pSd);
        }
        int sdWait = 0;
        while (!sd_card_manager_IsIdle() && sdWait < 500) {
            vTaskDelay(pdMS_TO_TICKS(10));
            sdWait++;
        }
        if (sdWait >= 500) {
            LOG_E("SD idle timeout before DMA resize (%d ms)", sdWait * 10);
            return false;
        }
    }
    return true;
}

/* #1727: move the WiFi TCP write ring out of the coherent pool before
 * SCPI_SwapCoherentDmaBuffers resets that pool and hands it to the DMA
 * buffers. The WiFi-only text layout puts the ring there, and the reset
 * would otherwise leave a live ring, holding queued output and still taking
 * writes, inside the new SD, USB and WINC DMA buffers.
 *
 * The ring goes to its slice of the CURRENT streaming-pool partition. That
 * slice is carved for it, is disjoint from every other region, and stays
 * valid until the re-carve, which runs after the swap. In the layout that put
 * the ring in the coherent pool it is STREAMING_WIFI_MIN (1,400 B), which
 * holds the #1223 pair's whole stage (WIFI_WBUFFER_SIZE), so the pair
 * re-queues everything it staged. A no-op when the ring is in the streaming
 * pool already, so every other layout is unchanged.
 *
 * Queued output beyond that 1,400 B stage is dropped and logged (#1223), as
 * any re-partition drops it. The caller runs this after every refusal it can
 * make first (the SD quiesce), so only the swap's owner-busy refusal can
 * follow it. That leaves an idle 1,400 B ring, the size the ring has during
 * any USB stream; the next successful prepare sizes it again.
 * Refuses (false) only if there is no pool slice to move to: a ring reaches
 * the coherent pool only through a prepare whose partition succeeded, so the
 * slice exists (inferred from the install order below, not driven). */
static bool SCPI_EvacuateWifiRingFromCoherent(void) {
    uint32_t ringSize = 0u;
    const uint8_t* ring = wifi_tcp_server_WriteBufferRegion(&ringSize);
    if (!CoherentPool_Contains(ring, ringSize)) {
        return true;
    }
    uint8_t* slice = NULL;
    uint32_t sliceLen = 0u;
    StreamingBufferPool_GetWifi(&slice, &sliceLen);
    if (slice == NULL || sliceLen == 0u || CoherentPool_Contains(slice, sliceLen)) {
        LOG_E("WiFi ring in the coherent pool, no pool slice to move it to (#1727)");
        return false;
    }
    wifi_tcp_server_BeginWriteBufferSwap();
    wifi_tcp_server_SetWriteBuffer(slice, sliceLen);
    return true;
}

_Static_assert(SD_CARD_MANAGER_MIN_WBUFFER_SIZE + USBCDC_DMA_WBUFFER_MIN + WIFI_DMA_MIN
               + 3u * COHERENT_POOL_ALIGNMENT <= COHERENT_POOL_DEFAULT_SIZE,
               "the minimum DMA layout must fit the coherent pool");

/* #1279 r3/r4: reset the coherent pool, carve the three DMA buffers and install
 * ALL THREE with NO task able to run in between, and only if EVERY owner of
 * coherent-pool memory is proven idle INSIDE that same suspended span.
 *
 * Why inside the span: each owner is idle only at the instant it is read.
 * r3 re-checked the WINC SPI there and left USB outside; during the retry
 * yield DTR rose, CDC went WAIT->PROCESS and UsbCdc_BeginWrite submitted queued
 * bytes from the OLD USB staging region, which the reset then handed to the SD
 * buffer (codex r4). The owners, from every CoherentPool_Alloc caller:
 *   USB_write  UsbCdc_DmaSwapAcquire          (transfer, mid-BeginWrite, ring)
 *   SD_write   sd_card_manager_DmaSwapAcquire (state IDLE/INIT, mode NONE,
 *                                              no task mid-copy)
 *   WiFi_SPI   WDRV_WINC_SPI_IdleForSwap      (busy flags, r3)
 *   WiFi_ring  no DMA owner: a CPU-only ring (#1727), carved here when
 *              wifiRingSize != 0 and installed by the caller; a ring left
 *              from the last session was moved out before this runs
 *              (SCPI_EvacuateWifiRingFromCoherent)
 * Each Acquire's header comment carries its proof that nothing can START a
 * transfer from the old region once the scheduler is suspended.
 *
 * NOTHING in the span may block, yield or log. The Acquires take the owners'
 * mutexes with a ZERO wait (legal suspended) and hold them to Commit/Release,
 * which is how the SD buffer install moved inside the span.
 *
 * keepQueuedOutput: an idle restore must not lose reply bytes queued on the
 * USB ring; Acquire refuses (this loop retries and pumps the writer) while a
 * deliverable ring is non-empty, and discards bytes that cannot be delivered
 * (CDC not in PROCESS) at commit, atomically with the swap, so DTR rising
 * later cannot deliver a ring the re-carve is about to reset. Refuses (false)
 * with NOTHING changed if an owner stays busy for 1 s or the layout does not
 * fit. */
static bool SCPI_SwapCoherentDmaBuffers(uint32_t sdDmaSize, uint32_t usbDmaSize,
                                        uint32_t wifiDmaSize, uint32_t wifiRingSize,
                                        uint8_t** pWifiRing, bool keepQueuedOutput) {
    enum { BUSY_USB = 1u, BUSY_SD = 2u, BUSY_WINC = 4u };
    *pWifiRing = NULL;
    uint32_t allocs = (wifiRingSize != 0u) ? 4u : 3u;   /* one alignment each */
    if ((uint64_t)sdDmaSize + usbDmaSize + wifiDmaSize + wifiRingSize
            + allocs * COHERENT_POOL_ALIGNMENT > CoherentPool_TotalSize()) {
        return false;
    }
    uint32_t discarded = 0u;
    bool swapped = false;
    TickType_t start = xTaskGetTickCount();
    for (;;) {
        vTaskSuspendAll();
        bool usbHeld = UsbCdc_DmaSwapAcquire(keepQueuedOutput, &discarded);
        bool sdHeld  = usbHeld && sd_card_manager_DmaSwapAcquire();
        uint32_t busy = !usbHeld ? BUSY_USB : !sdHeld ? BUSY_SD
             : !WDRV_WINC_SPI_IdleForSwap() ? BUSY_WINC : 0u;
        if (busy == 0u) {
            CoherentPool_Reset();
            uint8_t *sdDmaBuf   = CoherentPool_Alloc("SD_write", sdDmaSize);
            uint8_t *usbDmaBuf  = CoherentPool_Alloc("USB_write", usbDmaSize);
            uint8_t *wifiDmaBuf = CoherentPool_Alloc("WiFi_SPI", wifiDmaSize);
            /* #1727: CPU-only, so no owner to acquire. The ring is installed
             * by the caller after the re-carve, and the old one was moved
             * out of this pool before the reset (SCPI_EvacuateWifiRingFromCoherent). */
            if (wifiRingSize != 0u) {
                *pWifiRing = CoherentPool_Alloc("WiFi_ring", wifiRingSize);
            }
            sd_card_manager_DmaSwapCommitAndRelease(sdDmaBuf, sdDmaSize);
            UsbCdc_DmaSwapCommitAndRelease(usbDmaBuf, usbDmaSize);
            WDRV_WINC_SPI_SetBuffer(wifiDmaBuf, wifiDmaSize);
            swapped = true;
        } else {
            if (sdHeld)  sd_card_manager_DmaSwapRelease();
            if (usbHeld) UsbCdc_DmaSwapRelease();
        }
        (void)xTaskResumeAll();
        if (swapped) {
            break;
        }
        if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(1000)) {
            LOG_E("DMA buffers not resized: owner busy 0x%x for 1 s (#1279)",
                  (unsigned)busy);
            return false;
        }
        if (busy == BUSY_USB) {
            UsbCdc_PumpWrite();   /* drain the ring / finish a transfer */
        }
        vTaskDelay(1);
    }
    if (discarded != 0u) {
        LOG_I("idle restore: discarded %u B queued with no USB host (#1279)",
              (unsigned)discarded);
    }
    return true;
}

/* #844: bumped on every accepted SYST:STR:INT store. SCPI_StartStreaming pins
 * it alongside ActiveInterface so its arm-time check catches an A->B->A
 * sequence: comparing the VALUE alone passes if the interface is put back,
 * even though the buffer partition in between was carved for B (WiFi would
 * then stream through the 1400-byte inactive ring instead of its 96 KB-plus one).
 * Written only inside the setter's critical section, so the RMW is safe;
 * 32-bit reads are atomic on PIC32MZ. Wrap is harmless -- it would take 2^32
 * interface changes inside one START. */
static volatile uint32_t gStreamIfaceGen = 0;

/* #848: bumped on every ACCEPTED SYST:STR:INT, including one that stores the
 * value the field already holds. gStreamIfaceGen deliberately does not count
 * those -- clients re-send the current interface routinely, and counting it
 * there would make START's arm-time check refuse a perfectly good start (#844).
 *
 * But SCPI_UnpublishStartInterface needs the opposite question answered: not
 * "did the selection change" but "did the user express a selection at all
 * since we published". A same-value set is invisible to the change counter,
 * and a set that names the interface START has just published IS a same-value
 * set -- so the rollback would erase an accepted SYST:STR:INT and silently
 * put the field back (adversarial audit, third pass). Two counters, because
 * the two call sites are asking two different questions. */
static volatile uint32_t gStreamIfaceSetCount = 0;

/* #848: the interface the last accepted SYST:STR:INT NAMED. The count alone
 * cannot tell a set that CONTRADICTS the start in flight ("use USB") from one
 * that AGREES with it ("use WiFi", sent while START is adopting WiFi), and the
 * two need opposite answers: contradicting must refuse the start, agreeing
 * must not -- refusing there is the false refusal #844 removed when it made
 * gStreamIfaceGen count changes only. Written in the setter's critical
 * section; only meaningful when the count has moved.
 *
 * Wrap is harmless, for the same reason gStreamIfaceGen's is: a false
 * "nobody set anything" needs 2^32 accepted SYST:STR:INT commands to land
 * INSIDE one START's window, which is seconds long (Qodo). */
static volatile StreamingInterface gStreamIfaceLastSet = StreamingInterface_USB;

/* #1536: ActiveInterface holds a value START picked by itself (see
 * StreamIfaceChoice.h), not one a SYST:STR:INT named. START's publish and
 * rollback and the setter write it in the critical section that writes
 * ActiveInterface, so the two describe one instant. The #759 fallback to USB
 * needs no write here: it replaces only an SD value, which is never adopted. */
static volatile bool gStreamIfaceAdopted = false;

/* #861: bumped by every SCPI-issued stop -- both spellings, one body.
 *
 * A stop that lands while ANOTHER transport is inside a START's PRE-ARM window
 * used to be silently lost: it clears an `IsEnabled` that is still false,
 * Streaming_UpdateState() does nothing because `Running` is false too, and the
 * caller gets OK -- and then that START reaches its arm and publishes
 * IsEnabled = true. The operator got a successful stop and the device is
 * acquiring.
 *
 * So the ARM observes this counter, exactly the way it already observes
 * gStreamIfaceGen: START pins it before its first observable effect -- ahead
 * of the #850 session-start claim, in SCPI_StartStreaming, and passes the
 * pinned value down -- re-reads it inside the critical section that publishes
 * IsEnabled, and refuses if it moved.
 *
 * Observed by the START rather than enforced by the STOP, deliberately. The
 * obvious alternative -- have the stop take the #850 session-start claim -- is
 * a bug, and a shipped-and-reverted one: it makes a stop answer -200 for the
 * length of another transport's SYSTem:STReam:THRoughput (up to 60 s), which
 * was #859's own round-1 finding. A stop must never be refusable. This shape
 * refuses the START instead, and the START is the command that can be retried.
 *
 * Written only inside the bump's critical section (both transports can be
 * stopping at once), so the read-modify-write is safe; aligned 32-bit reads
 * are atomic on PIC32MZ, so the pin and the arm-time re-read are bare loads.
 * Wrap is harmless for the same reason gStreamIfaceGen's is: it would take
 * 2^32 stops landing inside ONE start.
 *
 * THE RESIDUAL, stated so it is not rediscovered as a finding: a stop is
 * announced when its BODY runs, so the interval between a stop command's
 * callback entry and that first statement is invisible to a START racing it.
 * Both spellings have it -- SYSTem:STReam:STOP through one call, and
 * SYSTem:STReam:START 0 through its argument parse, which is the longer of
 * the two. A START that arms inside that interval returns OK and the stop
 * then stops it, so the device ends STOPPED with a start reporting success.
 *
 * That is the same irreducible boundary the pin has at the other end, and it
 * is not closable from here: a command cannot announce itself before its
 * callback runs, and announcing every START-callback entry as a possible stop
 * would refuse every concurrent START pair. It is also the SAFE direction --
 * no unwanted acquisition, and a client sees it with SYSTem:STReam:DATA? --
 * unlike the hazard this issue is about, which leaves the device acquiring
 * after the operator asked it to stop. Recorded, deliberately not chased.
 *
 * NOT bumped by START's own inline teardown of the previous session --
 * SCPI_StartStreamingClaimed writes IsEnabled = false and calls
 * Streaming_UpdateState() directly rather than calling the shared stop body --
 * because a START that bumped this would refuse itself, every time.
 *
 * #938: the WiFi rate finder (FindMeasureStep, defined earlier in this file --
 * see its own pin there) now pins and observes this the same way
 * SCPI_StartStreamingClaimed does, once per step. (#1201: this used to also
 * point at "the tentative forward declarations at its definition". Those are
 * gone -- that function reads neither global now, it asks
 * StopRequestedSince(), so there is nothing there to forward-declare and the
 * pointer would have sent a reader looking for deleted code.)
 * A stop landing in a step's PRE-ARM window is refused as itself, with a
 * cause, instead of being lost the way it was here before -- lost silently,
 * note, not as a `!Running`: pre-arm the publish happens AFTER the stop, so
 * the step went on to stream and the operator's stop simply did not happen.
 * Because the finder calls this once per rate, the refusal aborts only that
 * sweep's remaining steps -- not a global stop -- so retrying the whole sweep
 * is the expected recovery, same as retrying a refused START.
 *
 * The POST-publish window is a different thing and this pin does not close
 * it, for the reason SCPI_StartStreamingClaimed's own arm-time comment gives:
 * the publish and Streaming_UpdateState() cannot be made one atomic step. In
 * the finder that window is what produced the misleading
 * START_REFUSED/START_FAIL with an empty SYSTem:LOG? -- the step's
 * `!cfg->Running` branch, which used to report a start failure and name no
 * cause. It still reports one; it now says so in the log. Both halves are
 * #938, and only one of them is a guard.
 *
 * #1201: SYSTem:STReam:THRoughput (SCPI_RunThroughputBenchClaimed) NOW pins
 * and observes it too, at its arm, through the shared StopRequestedSince()
 * predicate. This paragraph used to record the opposite -- that the command
 * did not observe it and a stop racing its pre-arm window was "still lost",
 * tracked as its own gap so it would be a recorded line rather than something
 * to rediscover. That gap is the one #1201 closed, and the record is updated
 * here rather than left asserting a hazard that is now guarded. A stop racing
 * that command's pre-arm window refuses the arm, logs its cause, and answers
 * -200, exactly as it does for a START.
 *
 * What is still NOT guarded there, so it is not rediscovered as a finding: a
 * stop arriving during the bench's DWELL. The stop itself ends the session, so
 * the device does not keep acquiring -- the operator's instruction is carried
 * out -- but the command still prints the counts of a truncated run, and its
 * per-second figures divide those counts by the full requested duration. That
 * is a reply-shape question (this command has no refusal token to report it
 * with, which is the #895 argument two screens up), deliberately left to its
 * own ticket rather than folded in here. */
static volatile uint32_t gStreamStopGen = 0;

/* #861 (Qodo, importance 9): stops CURRENTLY IN FLIGHT, not stops completed.
 *
 * The generation alone closes only half the race. It answers "did a stop
 * happen between my pin and my arm", and a stop that is still RUNNING at the
 * arm has already bumped it -- at its first statement -- so a START that pins
 * AFTER that bump sees no movement and arms. The stop then resumes and clears
 * IsEnabled on its way out. START returned OK and the device is stopped: the
 * mirror image of this issue's own defect, and pre-existing on main for the
 * same reason (nothing there ordered the two at all).
 *
 * The safety directions differ -- a start silently lost leaves the device
 * IDLE, which a client sees with SYST:STR:DATA? -- but the interlock is two
 * lines and refusing a START while a stop is in flight is exactly the contract
 * #850 already established for STARTs: refusable, retryable.
 *
 * A COUNT, not a flag: both transports can be stopping at once. Safe from
 * leaking because SCPI_PerformStreamingStop has a single exit -- 255 lines,
 * zero `return` statements -- so the decrement cannot be skipped. A leaked
 * count would refuse every START until reboot, which is why that property is
 * stated here rather than assumed; test_861's parts 1-4 are what would catch
 * it, since they start a session repeatedly. */
static volatile uint32_t gStreamStopsActive = 0;

/* #848: did an accepted SYST:STR:INT since `pinnedSets` CONTRADICT the start
 * this call is about?
 *
 * A set that names `ifaceForStart` agrees with the start and must not refuse
 * it -- clients re-send the current interface routinely, and refusing there is
 * exactly the false refusal #844 removed. A set that names anything else is
 * the user choosing a different transport, and letting the start proceed
 * would ignore an accepted command and stream somewhere the caller did not
 * ask for (adversarial audit, fourth pass).
 *
 * "Must not refuse" holds at the PUBLISH, which carries no generation test for
 * exactly this reason. The ARM keeps one, so an agreeing set that lands in the
 * publish->arm window can still refuse the start: by then the buffer partition
 * has run, and a value that left and came back may have been carved for the
 * value in between (#844's ABA case). That is the #844/#845 direction on
 * purpose -- a retry is cheap, streaming through the wrong partition is not.
 *
 * Must be called with interrupts already disabled -- every call site is inside
 * the critical section that also tests the value, because they have to
 * describe one instant. */
static bool SCPI_StartIfaceContradicted(uint32_t pinnedSets,
                                        StreamingInterface ifaceForStart) {
    if (gStreamIfaceSetCount == pinnedSets) {
        return false;                       /* nobody set anything */
    }
    return (gStreamIfaceLastSet != ifaceForStart);
}

/* #848: release the SD logging arm behind a START that did not happen.
 *
 * Seven abort paths in SCPI_StartStreaming carried the same two lines, with
 * the UpdateSettings return DISCARDED. Qodo flagged the newest of them; fixing
 * only that one would have left six identical twins, so the class moves here.
 *
 * #851 left six of those call sites, and split what they mean in two. The four
 * AFTER the arm release the file THIS start opened. The two between the stop
 * and the arm -- the interface publish and the partition abort -- release the
 * file of the session this start just STOPPED, because START no longer arms SD
 * before that point; they are gated on `stoppedSdLoggingSession` rather than
 * on `sdLoggingRequested` and say so at the site.
 *
 * The return stays unchecked, and that is a statement about this call rather
 * than an omission. `sd_UpdateSettingsImpl` has exactly one `return false`,
 * gated on `mode != SD_CARD_MANAGER_MODE_NONE` -- the #589 arm-time refusal,
 * which exempts NONE precisely so teardown paths cannot be stranded. This
 * function always writes NONE first, so that branch is unreachable from here.
 * An earlier revision logged on it, which was dead code advertising a
 * diagnostic it could never emit (Qodo). If that exemption is ever removed,
 * this is the comment to come back to. */
/* #848: a START that has already STOPPED the previous session, and then
 * refuses, must not leave OPER claiming a session is running.
 *
 * Only SCPI_StopStreaming clears these bits, and it is not on any of these
 * paths. So after the point of no return every refusal -- the partition
 * abort, the post-partition SD claim and open, and the three arm-time
 * re-validations -- returned an error with `SYST:STR:DATA?` reading 0 and
 * `STAT:OPER:COND?` still reporting bit 4 from the session it had just torn
 * down (adversarial audit). Pre-existing on the older paths; the new ones
 * would have joined them.
 *
 * Clearing both is right: the SD arm is released alongside, so nothing is
 * logging either. Refusals BEFORE the stop deliberately do NOT call this --
 * the previous session is still running and its bits are still true. */
static void SCPI_ClearStreamingOperBits(StreamingRuntimeConfig *cfg) {
    /* Only when nothing is streaming. A START on the other transport can arm
     * a session while this one is unwinding (the concurrent-START hazard of
     * #850), and clearing then would report "not measuring" over a live
     * stream -- the opposite error, and the worse one (Qodo).
     *
     * The read is a snapshot, not a lock: SCPI_ClearOperBits cannot go inside
     * a critical section, because SCPI_RegSet may call writeControl() to
     * assert SRQ, and that is I/O. So a session arming in the microseconds
     * after this read is still mis-reported -- which is strictly better than
     * the unconditional clear, and the residue belongs to #850 rather than to
     * a wider critical section. */
    bool live;
    taskENTER_CRITICAL();
    live = (cfg != NULL) && (cfg->IsEnabled || cfg->Running);
    taskEXIT_CRITICAL();
    if (!live) {
        SCPI_ClearOperBits(OPER_MEASURING | OPER_SD_LOGGING);
    }
}

static void SCPI_ReleaseSdLoggingArm(sd_card_manager_settings_t *sd) {
    if (sd == NULL) {
        return;
    }
    sd->mode = SD_CARD_MANAGER_MODE_NONE;
    (void)sd_card_manager_UpdateSettings(sd);
}

/* #848: undo START's interface publish when the start does not happen.
 *
 * The publish has to land before PrepareStreamingBuffers (which sizes the
 * rings from ActiveInterface), and several refusal paths follow it: the
 * partition abort, the post-partition SD arm, and the three arm-time
 * re-validations. Without this, a START refused there left the interface on
 * the value it auto-detected, and because the auto-detect only adopts when
 * the stored value is USB, that leftover is then read as an EXPLICIT choice:
 * a WiFi START that failed leaves USB starts streaming to WiFi, returning OK
 * with no USB data (adversarial audit on PR #849).
 *
 * COMPARE-and-restore, not a plain store: if some other writer has moved the
 * field since our publish, that writer's choice is the current one and
 * stamping ours back over it would be the bug this function exists to
 * prevent, inverted.
 *
 * The compare tests the counters as well as the value, for the same reason
 * the publish and the arm do: comparing the value alone accepts A->B->A, so a
 * setter that deliberately moved the interface away and back would have its
 * choice rolled back by us on the way out (Qodo, importance 9).
 *
 * It tests BOTH counters, and it is STRICTER than the publish and the arm on
 * purpose. Those two ask "did a set CONTRADICT this start", and let an
 * agreeing set through. This one asks "did the user express a selection at
 * all", because an AGREEING set is precisely what the rollback would destroy:
 * the user asked for the interface START had adopted, START then failed for
 * an unrelated reason, and restoring the pre-START value would silently undo
 * an accepted command (adversarial audit). Any movement in either counter
 * means the field is not ours to put back.
 *
 * The counter is deliberately not BUMPED here -- it counts SETTER changes, and
 * START's publish does not bump it either, so the pair stays symmetric.
 * (Bumping on publish would not help the concurrent-START case in #850 and
 * would break this one: a START would then trip its own arm-time generation
 * test on its own publish.) */
static void SCPI_UnpublishStartInterface(StreamingRuntimeConfig *cfg,
                                         StreamingInterface published,
                                         StreamingInterface original,
                                         uint32_t expectedGen,
                                         uint32_t expectedSets) {
    if (published == original) {
        return;      /* nothing was adopted; nothing to undo */
    }
    taskENTER_CRITICAL();
    if (cfg->ActiveInterface == published &&
        gStreamIfaceGen == expectedGen &&
        gStreamIfaceSetCount == expectedSets) {
        cfg->ActiveInterface = original;
        gStreamIfaceAdopted = StreamIface_AdoptedAfterRestore(original); /* #1536 */
    }
    taskEXIT_CRITICAL();
}

/* #1536: the interface a START from this connection would stream on now.
 * `stored` (may be NULL) receives the value it was decided from. */
static StreamingInterface SCPI_ResolveStartInterface(scpi_t *context,
                                        const StreamingRuntimeConfig *cfg,
                                        StreamingInterface *stored) {
    /* Outside the section: SCPI_GetInterface only compares the caller's
     * context pointer against the two transports' contexts. */
    const StreamingInterface caller = SCPI_GetInterface(context);
    StreamingInterface active;
    StreamingInterface chosen;
    taskENTER_CRITICAL();
    active = cfg->ActiveInterface;
    chosen = StreamIface_ForStart(active, gStreamIfaceAdopted,
                                  cfg->IsEnabled || cfg->Running, caller);
    taskEXIT_CRITICAL();
    if (stored != NULL) {
        *stored = active;
    }
    return chosen;
}

/* #850: the session-start claim is taken by the SCPI_StartStreaming wrapper
 * below, which is the only caller of this body.
 *
 * The frequency arrives ALREADY PARSED, and that is load-bearing rather than
 * tidiness: the wrapper has to parse before it claims, because `START 0` is the
 * explicit DISABLE form -- a stop, not an arm -- and a stop must not be refused
 * because some other transport is mid-start (pre-merge audit). `freqProvided`
 * false means no argument was given and the stored Frequency is reused, which
 * is resolved further down exactly as before. */
/* ⛔ #1055 r4: THE ONE EXIT FOR "we already stopped the previous session,
 * then this start failed".
 *
 * SCPI_StartStreamingClaimed tears the previous session down early (the
 * IsEnabled=false + Streaming_UpdateState above its body's midpoint), which
 * snapshots that session's counters into the pending record. It then has
 * THIRTEEN error returns after that point. r3 added an emit to exactly ONE of
 * them -- the PrepareStreamingBuffers failure the audit named -- and left the
 * other twelve, including the SD free-space refusal, silently owing a summary
 * that nothing would emit until some later start that may never come.
 *
 * Fixing the named site and not its twelve siblings is the mistake this row
 * has now made twice (r2 finding 3 was the same shape), so this is a single
 * named exit every post-stop return goes through, and a host-side pin fails
 * the build if a bare `return SCPI_RES_ERR;` reappears after the teardown.
 *
 * Safe at every one of them: the emit is a bool read under a short critical
 * section and a return when nothing is owed, so a start that failed WITHOUT a
 * previous session to tear down pays nothing. */
static scpi_result_t SCPI_StartFailedAfterStop(void) {
    /* ⛔ #1055 r6: UN-FORCED now, and that was r5's second finding. r4 forced
     * this on the criterion "no bounded SD-idle wait AND no guaranteed later
     * flush" -- true at the time, because Streaming_Start()'s backstop only
     * runs on a SUCCESSFUL start, so a run of failing starts would withhold
     * the summary indefinitely. The cost was invisible and worse: forcing
     * consumes the record MID-DRAIN, so a teardown still reporting its
     * discards wrote them into a record nobody was waiting on, and the loss
     * was never printed or flagged.
     *
     * The criterion itself is now obsolete, not merely outweighed:
     * app_SDCardTask polls the unforced emitter every iteration and the hold
     * is bounded, so "no guaranteed later flush" is false on every path. The
     * call stays rather than being deleted -- un-forced it is a cheap read and
     * an immediate emit in the common case (a start that failed with no SD
     * session has no hold to wait on) and a correct deferral otherwise. */
    Streaming_EmitSessionSummary();
    return SCPI_RES_ERR;
}

static scpi_result_t SCPI_StartStreamingClaimed(scpi_t * context,
                                                int32_t freq,
                                                bool freqProvided,
                                                uint32_t stopGenPinned,
                                                bool stopActivePinned) {

    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    const tBoardConfig * pBoardConfig = BoardConfig_Get(
            BOARDCONFIG_ALL_CONFIG, 0);
    // Check power state first - streaming requires powered-up state
    const tPowerData *pPowerState = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    if (pPowerState == NULL) {
        LOG_E("Streaming command rejected: Power data unavailable");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }
    if (pPowerState->powerState != POWERED_UP && pPowerState->powerState != POWERED_UP_EXT_DOWN) {
        LOG_E("Streaming command rejected: Device must be powered up (SYST:POW:STAT 1)");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }

    volatile AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);
    volatile AInArray *pBoardConfigADC = BoardConfig_Get(BOARDCONFIG_AIN_CHANNELS, 0);

    // Validate ADC runtime/config pointers
    if (pRuntimeAInChannels == NULL || pBoardConfigADC == NULL) {
        LOG_E("Streaming command rejected: ADC runtime/config unavailable");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    // Defensive bound check to avoid mismatched arrays
    if (pBoardConfigADC->Size > pRuntimeAInChannels->Size) {
        LOG_E("Streaming command rejected: ADC config/runtime size mismatch (%u > %u)",
              pBoardConfigADC->Size, pRuntimeAInChannels->Size);
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    // timer running frequency
    uint32_t clkFreq = TimerApi_FrequencyGet(pBoardConfig->StreamingConfig.TimerIndex);

    uint16_t activeType1ChannelCount = 0;
    uint16_t totalEnabledPublicChannels = 0;
    Streaming_CountActiveChannels(&activeType1ChannelCount,
                                  &totalEnabledPublicChannels,
                                  NULL);
    bool hasEnabledChannels = (totalEnabledPublicChannels > 0);

    // Build channel mapping for compact sample pool (#177).
    // Must happen before pool partitioning (needs channel count for element sizing).
    Streaming_BuildChannelMapping(pBoardConfig, (const AInRuntimeArray*)pRuntimeAInChannels);
    /* #846: the enabled-channel set this mapping -- and, further down, the
     * sample-pool partition sized from its count -- was built from. Read back
     * from the mapping itself, NOT recomputed here: a recompute samples the
     * runtime config a second time, and a preemption in between would capture
     * the NEW set as this mapping's provenance and defeat the check below.
     * Re-checked against the live config in the critical section that
     * publishes IsEnabled. */
    const uint64_t mappingSelAtBuild = Streaming_GetChannelMappingSelection();

    // Check if DIO is globally enabled
    bool *pDIOGlobalEnable = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE);
    if (pDIOGlobalEnable && *pDIOGlobalEnable) {
        hasEnabledChannels = true;
    }

    if (!hasEnabledChannels) {
        LOG_E("Streaming command rejected: No ADC or DIO channels enabled");
        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);
        return SCPI_RES_ERR;
    }

    // #674: distinguish "malformed rate argument" from "no argument". Both make
    // SCPI_ParamInt32 return FALSE — it pushes -104 on a non-numeric token, but
    // that FALSE is indistinguishable from a genuinely absent parameter, so the
    // old code fell through to the no-argument branch below and restarted at the
    // STORED rate: a typo'd rate (SYST:STR:START abc) silently restarted
    // acquisition at the previous rate with only a queued error as evidence.
    // Split the read: SCPI_Parameter reports token PRESENCE (FALSE = truly
    // absent, no error pushed), and only when a token IS present do we require it
    // to be a bare integer — rejecting a non-numeric or suffixed rate (e.g.
    // "abc", "100Hz") instead of starting. Mirrors libscpi's own
    // ParamSignUInt32 number-check. A no-argument START still reuses the stored
    // Frequency (resolved further down).

    // #475 step 4 — heap-floor enforcement applied to every new-start
    // path (freq > 0 explicit, or no-argument re-start with current
    // freq).  Rationale: in #475 the symptom (TCP 9760 unreachable)
    // appeared after heap had drifted down to ~7 KB across hours of
    // streaming; WINC SDK accept() + wifi_manager event paths allocate
    // from this heap, and starting a new session when already pinched
    // accelerates the slide.
    //
    // Floor is 2500 B (lowered from 10 KB 2026-05-31 — see
    // MIN_HEAP_FREE_FOR_STREAM_START_BYTES in SCPIInterface.h for the
    // rationale + tradeoff).  Boot-idle HeapFree is ~13 KB per docs/MEMORY_ARCHITECTURE.md,
    // so the guard now only bites under severe accumulated pressure (the
    // #490 per-session leak), not on ordinary post-boot starts.
    //
    // Placed AFTER the freq==0 disable branch, but BEFORE the freq-
    // parameter branch — covers both the explicit-freq and no-argument
    // start forms.  Disable path remains always-allowed above.
    //
    // Scope-gated to WiFi-relevant interfaces: pure USB or SD streams
    // don't allocate from the FreeRTOS heap during operation (their
    // DMA + circular buffers live in the static StreamingBufferPool +
    // CoherentPool, not heap), so the #475 failure mode doesn't apply
    // to them.  ActiveInterface is checked here; the interface may not
    // yet be auto-detected at this point in the flow, but if the user
    // explicitly set WiFi via SYST:STR:INTerface (or it's already the
    // default from a prior session), we gate.  The auto-detect later
    // in this function may pick WiFi anyway — false negatives here are
    // acceptable since the floor is purely defensive.
    //
    // #1536: both the stored value AND where this START would go. A WiFi value
    // an earlier START left behind does not make a USB start a WiFi one.
    StreamingInterface currentInterfaceAtCheck;
    const StreamingInterface startInterfaceAtCheck = SCPI_ResolveStartInterface(
            context, pRunTimeStreamConfig, &currentInterfaceAtCheck);
    if (currentInterfaceAtCheck == StreamingInterface_WiFi &&
        startInterfaceAtCheck == StreamingInterface_WiFi) {
        size_t heapFreeAtStart = xPortGetFreeHeapSize();
        if (heapFreeAtStart < MIN_HEAP_FREE_FOR_STREAM_START_BYTES) {
            LOG_E("WiFi streaming start rejected: free heap %u < floor %u (#475 - bounce LAN:APPLY or reboot)",
                  (unsigned)heapFreeAtStart,
                  (unsigned)MIN_HEAP_FREE_FOR_STREAM_START_BYTES);
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        }
    }

    // Auto-detect the streaming interface BEFORE the frequency cap (#524 Qodo
    // fix): the per-interface/per-format transport cap depends on the interface,
    // so it must be resolved first or the cap is computed for the wrong one.
    // If nobody chose an interface (the default USB, or a WiFi an earlier START
    // picked by itself, #1536), adopt auto-detection; otherwise keep the user's
    // explicit choice.
    /* #848: resolve it into a LOCAL, and publish it later.
     *
     * This used to store straight into the shared runtime config, several
     * refusal paths before the session was actually armed -- and none of those
     * refusals put it back. A second START issued on a different transport
     * while a session was RUNNING therefore retargeted that live session
     * before rejecting itself: START over WiFi while a USB+SD stream runs and
     * the WiFi/SD conflict check below refuses, but ActiveInterface is already
     * WiFi, so streaming_Task stops writing USB and suppresses the SD override
     * -- an accepted, still-running session silently stops emitting because a
     * LATER start failed. PR #845 guarded SCPI_SetStreamInterface against
     * exactly this redirect; START is the other writer, and it bypassed that
     * guard by living inside START.
     *
     * Everything in the setup phase now reads ifaceForStart. The publish
     * happens at the point of no return, once the previous session (if any)
     * has been stopped -- see that site for what it verifies first. */
    StreamingInterface ifaceForStart;
    StreamingInterface ifaceAtDetect;
    uint32_t ifaceGenPinned;
    uint32_t ifaceSetsPinned;
    /* The arm compares against the state at the PUBLISH, not at the detect --
     * see the publish site. Initialised to the detect pins so a read before
     * the publish (there is none) could not be garbage. */
    uint32_t ifaceGenAtPublish = 0;
    uint32_t ifaceSetsAtPublish = 0;
    {
        /* Outside the section: SCPI_GetInterface only compares the caller's
         * context pointer against the two transports' contexts. */
        StreamingInterface detectedInterface = SCPI_GetInterface(context);
        /* Value and generation pinned TOGETHER, so the pair the publish
         * compares against describes one instant. */
        taskENTER_CRITICAL();
        ifaceAtDetect = pRunTimeStreamConfig->ActiveInterface;
        /* #1536: the rule, and why a value START left behind is not the
         * user's, are in StreamIfaceChoice.h. */
        ifaceForStart = StreamIface_ForStart(ifaceAtDetect, gStreamIfaceAdopted,
                pRunTimeStreamConfig->IsEnabled || pRunTimeStreamConfig->Running,
                detectedInterface);
        ifaceGenPinned = gStreamIfaceGen;
        ifaceSetsPinned = gStreamIfaceSetCount;
        taskEXIT_CRITICAL();
        ifaceGenAtPublish = ifaceGenPinned;
        ifaceSetsAtPublish = ifaceSetsPinned;
    }

    // #524 (Qodo): a no-argument START reuses the stored frequency — resolve it
    // here so the muxed + transport-cap validation below covers BOTH the
    // explicit-freq and no-arg restart paths. The no-arg path previously skipped
    // the cap entirely and could start an over-cap stream after interface/format/
    // channel changes, contradicting the hard-limit behavior.
    if (!freqProvided) {
        // 64-bit read needs a critical section on the 32-bit PIC32MZ bus to avoid
        // a torn read if another SCPI task writes Frequency concurrently
        // (docs/MCU_REFERENCE.md atomicity rules; Qodo /agentic_review pass-6).
        taskENTER_CRITICAL();
        uint64_t stored = pRunTimeStreamConfig->Frequency;
        taskEXIT_CRITICAL();
        if (stored > (uint64_t)INT32_MAX) stored = (uint64_t)INT32_MAX;  // clamp before narrowing (Qodo)
        freq = (int32_t)stored;
    }
    if (freq < 1) {  // reject zero/negative rate (e.g. no-arg with stored 0) before the period division (Qodo)
        LOG_E("Streaming rejected: invalid frequency %d Hz (must be >= 1)", (int)freq);
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    /* #848: the timer period this start would run at, held until the arm
     * publishes it. Zero means "not computed"; the check below enforces it. */
    uint32_t periodCycles = 0;
    {
        /* #1158: no AD7609 rate override. An earlier "NQ3 Smart Frequency
         * Management" block forced freq = 1 whenever an AD7609 channel was
         * enabled with no type-1 MC12b channel. On NQ3 that is EVERY analog
         * stream (its public analog channels are the AD7609's; its MC12b
         * channels are non-public type 2), and the same timer triggers the
         * AD7609 conversions, so it throttled NQ3's acquisition path to 1 Hz
         * silently. The rate is now bounded only by the cap computation
         * below, like every other variant. */

        // Three-constraint frequency capping (validated via benchmark testing)
        // See https://github.com/daqifi/daqifi-nyquist-firmware/issues/215
        // Bypass cap in benchmark mode to measure pure interface throughput.
        if (Streaming_GetBenchmarkMode() == BENCHMARK_OFF) {
            // #107: Type-2 (muxed MODULE7) channels now scan at the full timer
            // rate (ChannelScanFreqDiv=1, set below) — real per-tick conversions,
            // not 1 kHz held values — so the old fixed 1 kHz T2 reject (#232) is
            // removed. T2 is now bounded by the SAME per-interface/format transport
            // cap as T1 (#524), computed below. Real-ADC evidence: an 18-pass
            // overnight matrix ({1,3,5,8,11} T2 ch × OBDiag × 1–40 kHz, 2477 pts)
            // showed the mux scan never overran (EosOverruns=0) up to ≥40 kHz at any
            // channel count — the scan is never the bottleneck; the encoder/pool
            // pipeline (already modeled by #524) is. See daqifi-python-test-suite
            // benchmarks/107_t2_scan_characterization/.

            // Includes the WiFi wire-rate term when ActiveInterface==WiFi
            // (#522) on top of the ADC/ISR/tick constraints.
            /* #848: ...Iface(ifaceForStart), because ActiveInterface is no
             * longer written by the auto-detect above. Same value the old
             * store made ComputeMaxFreqForConfig() read; the difference is
             * that a refusal here now leaves the shared field untouched. */
            uint32_t maxFreq = Streaming_ComputeMaxFreqForConfigIface(ifaceForStart);
            if (freq > (int32_t)maxFreq) {
                /* #524: HARD cap — reject the over-ask with a SCPI error instead
                 * of silently lowering the rate. Silent capping left the client
                 * streaming at a different rate than it requested, unaware. The
                 * achievable max is in the LOG_E (SYST:LOG?); clients should
                 * pre-validate against current_max_rate_hz (CONF:CAP:JSON?).
                 * Benchmark mode (SYST:STR:BENCHmark) bypasses the cap entirely. */
                /* #1000 class: this rendered 130 bytes against Logger's
                  * 125-byte ceiling, so the tail was cut to "SYST:STR:BENC" --
                  * which is neither the registered SYST:STR:BENCHmark nor its
                  * only legal abbreviation SYST:STR:BENCH, so an operator who
                  * followed the printed remedy got -113. The max was also
                  * interpolated twice; once is enough. */
                /* #1039: was 127 bytes against the 125-byte ceiling, and Logger
                 * truncates the TAIL -- which is exactly where the REMEDY sat, so
                 * the one actionable clause was what the operator lost. The remedy
                 * now leads and the redundant "> max" is gone; 115 bytes. Keep the
                 * remedy FIRST if this is ever reworded.
                 */
                LOG_E("STR:START refused (#524): use <= %u Hz or "
                      "SYST:STR:BENCHmark (%d Hz, %u ch, %u T1)",
                      (unsigned)maxFreq, (int)freq,
                      (unsigned)totalEnabledPublicChannels,
                      (unsigned)activeType1ChannelCount);
                SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
                return SCPI_RES_ERR;
            }
        } else {
            // Benchmark: no frequency cap. Timer hardware limit is
            // PBCLK3/2 = 50MHz. Practical limit is when ISR overhead
            // exceeds the timer period. Let the user push until it breaks.
            if (freq > 100000) freq = 100000;  // Sanity cap at 100kHz
            LOG_I("Benchmark mode: uncapped freq=%d Hz (%u ch)",
                  (int)freq, (unsigned)totalEnabledPublicChannels);
        }

        int32_t freqLimit = (Streaming_GetBenchmarkMode() != BENCHMARK_OFF) ? 100000 : (int32_t)STREAMING_ISR_MAX_HZ;
        if (freq >= 1 && freq <= freqLimit)
        {

            // Note: Internal monitoring channels have fixed 1Hz in NQ3 runtime config

            // PIC32MZ type-B timer counts 0..PR inclusive (PR+1 cycles per match).
            // Compute the period in timer cycles, then subtract 1 for the PR value.
            // Ceiling division ensures actual freq <= requested freq (no overspeed).
            /* #848: computed here, PUBLISHED at the arm. The four rate fields
             * and the #730 configured-rate flag used to be stored right here,
             * with no refusal path after this point restoring them -- not the
             * SD aborts, not the buffer-partition abort, not the #844 arm-time
             * refusals. A refused START therefore left its rejected rate
             * committed, so CONF:CAP:JSON? reported an actual rate that had
             * never been accepted and a later NO-ARGUMENT START (which reads
             * the stored Frequency) silently ran at it.
             *
             * Publishing at the arm rather than snapshotting-and-restoring is
             * what makes that exact rather than nearly-exact: there is no
             * window in which the rejected rate is visible at all, and no
             * refusal path that has to remember to undo anything. Nothing
             * between here and the arm reads these fields -- Streaming_UpdateState
             * (timer PR, flow window), the PB encoder's ClockPeriod and the SD
             * header all run after IsEnabled is published. */
            periodCycles = (clkFreq + freq - 1) / freq;
            if (periodCycles < 2) periodCycles = 2;  // PR must be >= 1
            // #107: scan the shared MODULE7 (Type-2) mux on EVERY tick so T2 yields
            // real full-rate conversions (not 1 kHz held values). The mux scan keeps
            // up to >=40 kHz (HW-characterized); the streaming rate is bounded by the
            // #524 transport cap above, well within the scan's capability.
            // (ChannelScanFreqDiv = 1 is published with the rest of the rate.)
        } else {
            return SCPI_RES_ERR;
        }
    }

    /* #848: the arm publishes periodCycles - 1, so make the invariant that
     * feeds it a CHECKED precondition rather than a comment. The branch above
     * either assigns >= 2 or returns, so this cannot fire; keeping it means a
     * future edit that adds a path around the assignment gets a refusal
     * instead of a 0xFFFFFFFF timer period. */
    if (periodCycles < 2u) {
        LOG_E("Streaming rejected: timer period not resolved for %d Hz", (int)freq);
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }

    /* Interface_All is USB+SD (WiFi excluded by SPI bus conflict). Any
     * interface other than WiFi-only can drive SD logging when the SD
     * card is enabled and a filename is set. */
    sd_card_manager_settings_t* pSDCardSettings =
        BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    /* #844/#848: ifaceForStart is WHICH interface the setup below is being
     * done for. The whole rest of START -- sdLoggingRequested, the SD file
     * open, the buffer partition -- derives from it, so if the shared field
     * moves before the arm, that setup describes an interface the session is
     * no longer using; both the publish and the arm refuse on a mismatch. It
     * is a local rather than a read of the runtime config because the
     * auto-detect no longer stores into it -- see its declaration. */
    /* #1628: the predicate the cap uses too, so START cannot admit a rate
     * computed for a session without the log it is about to open. */
    bool sdLoggingRequested = Streaming_SdLoggingFor(
            ifaceForStart,
            pSDCardSettings != NULL && pSDCardSettings->enable,
            pSDCardSettings != NULL && pSDCardSettings->file[0] != '\0');

    /* ifaceForStart, not a fresh read: every setup-phase decision must be made
     * against the SAME interface value, or two of them can disagree. A live
     * read here could see WiFi while sdLoggingRequested one line above was
     * computed for USB, refusing a start for a conflict that does not apply to
     * the interface actually being set up (Qodo, importance 9). The arm site
     * is the one place that deliberately reads it live -- comparing against
     * this pin is the whole point there. */
    /* #1529: SD and WiFi share one SPI bus, so nothing is recorded during a WiFi
     * stream; START used to accept it and the file was simply missing later.
     * SD enabled is enough, whether or not a file is being written or a
     * name was set -- the name has a default, so ENAble 1 alone already asks
     * for a recording. Nothing has been changed or stopped yet. One check is
     * enough: the mid-stream gate (#1353) refuses SD:ENAble on the other
     * connection for as long as this START holds its claim. */
    if (ifaceForStart == StreamingInterface_WiFi &&
        pSDCardSettings != NULL && pSDCardSettings->enable) {
        /* Both ways out, because a client library that does not read the error
         * leaves SYST:LOG? as the only place to look. */
        LOG_E("STR:START over WiFi refused: SD is enabled. SD:ENAble 0 to "
              "stream, or STR:INT 2 to record to SD (#1529)");
        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);
        return SCPI_RES_ERR;
    }

    /* #703: SD:GET read / CRC / directory LIST are ASYNC — the SD task streams
     * into the SD circular buffer (static BSS in the streaming pool) using a
     * chunk size it computes ONCE up front. PrepareStreamingBuffers below
     * re-partitions that pool and pointer-swaps the SD buffer out from under an
     * in-flight op, so its stale chunk would overflow the shrunk region into
     * adjacent (live-stream) partitions — memory corruption during acquisition.
     * The prior SD-busy gate only ran for SD-*logging* streams (below); reject
     * ANY stream start while such an op is in flight. Deliberately narrower than
     * IsBusy() (see sd_card_manager_BufferOpInFlight) so it does NOT spuriously
     * reject a start during a post-stop unmount transient or a quick GET_SPACE. */
    if (sd_card_manager_BufferOpInFlight()) {
        LOG_E("Cannot start streaming - SD read/list/CRC or an aborted SD transfer in flight (#703, #1337)");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }

    /* #851: SD is ARMED after the previous session is stopped, not here.
     *
     * This block used to set `mode = WRITE`, open the file and wait up to 5 s
     * for it -- all BEFORE the stop below. streaming_Task routes to SD on the
     * MANAGER's state (`enable && mode == WRITE` and the interface is not
     * WiFi), not on the requesting START's `sdLoggingRequested`, so for that
     * whole window a session that was still running had a ready SD sink and
     * wrote its own rows into the file THIS start was opening. Two things came
     * out of that: the file's header described a different session's channel
     * set / precision, and a start that then refused had already left rows in
     * a file it returned an error for.
     *
     * The arm now happens once, after the stop and after the partition, at the
     * re-open site that already existed (PrepareStreamingBuffers quiesces SD
     * WRITE->NONE, so that site was always a fresh arm, not a "re-enable").
     * By then there is no session left to write into the file.
     *
     * What stays here is only what can refuse WITHOUT touching the manager, so
     * the two everyday "SD is unavailable" cases still refuse a start without
     * tearing down a live session. Both are ADVISORY: neither claims anything,
     * and the authoritative claim-and-open after the partition refuses on its
     * own account if either condition appears in between. They are not a
     * check-then-set -- the set they used to precede is gone.
     *
     * "Advisory here, authoritative there" is only sound because the arm
     * re-validates the PREDICATE too, not just the manager. Moving the arm
     * turned the gap between deciding `sdLoggingRequested` and acting on it
     * from a few statements into seconds, which is long enough for
     * `SYST:STOR:SD:ENAble 0` to land in it -- see the re-check at the arm.
     *
     * The cost of the move is the contract #851 names: an SD-open failure now
     * leaves the device stopped, because the previous session is already gone
     * by the time the open is attempted. That is the contract every other
     * post-teardown refusal in this function already has (#848). */
    if (sdLoggingRequested) {
        /* #589: the SD task is parked while WiFi streaming, a WiFi firmware
         * update, or the jam quarantine owns SPI4, so a WRITE armed later
         * could never be advanced -- the start would wait out its open poll
         * and then assert SD logging with no file open. Refuse with the cause
         * instead, and do it here so the refusal costs a running session
         * nothing. */
        if (app_SDCard_SpiOwnedByWifi() || SpiBusHealth_IsSdSuspended()) {
            const char *why = SD_SuspendReasonText();
            /* log_budget: max=76 */
            LOG_E("Cannot start SD logging - SD suspended: %s\r\n",
                  why ? why : "SPI4 is owned elsewhere");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        }
        /* SD is a single consumer -- don't tear down a running session for a
         * start that is going to lose the claim to a DELETE or FORMAT anyway.
         * `sd_card_manager_TryClaim()` after the partition is what actually
         * decides; this only moves the common refusal to the side of the stop
         * where it is free. */
        if (sd_card_manager_IsBusy()) {
            LOG_E("Cannot start SD logging - SD card busy with another operation");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        }
    }

    // Reset per-session counters (matches Streaming_ClearStats lifecycle)
    sd_card_manager_ResetWriteMetrics();
    sd_card_manager_ResetSessionFree();   /* #1167: -1/-1 until this stream reads it */
    {
        wifi_tcp_server_context_t* pTcp = wifi_manager_GetTcpServerContext();
        if (pTcp != NULL) {
            taskENTER_CRITICAL();
            pTcp->client.wifiTcpBytesSent = 0;
            pTcp->client.wifiTcpBytesConfirmed = 0;
            pTcp->client.wifiTcpSendErrors = 0;
            pTcp->client.wifiTcpPartialSends = 0;
            pTcp->client.wifiPartialBytesMissing = 0;
            pTcp->client.wifiTcpOverBytesExtra = 0;     // #956: same epoch as the line above
            pTcp->client.wifiTcpInflightOverflow = 0;   // #956
            // #956: like SCPI_ClearStreamStats, this site DELIBERATELY leaves
            // the in-flight ring alone.  The identical hand-rolled ring-only
            // reset lived here too; see that function for why resetting BOTH
            // halves is worse than resetting neither, and why only the
            // socket-teardown sites may reset a live ring.
            taskEXIT_CRITICAL();
        }
    }

    // Stop streaming before re-partitioning. If called from WiFi task
    // (priority 2, same as streaming task), the streaming task could
    // round-robin mid-swap and use partially-swapped buffer pointers.
    // Stopping first ensures no task is using the old buffers.
    /* #851: was the session we are stopping an SD-logging one? Its file is
     * still open at mode == WRITE -- the inline stop here does not close it
     * (SCPI_StopStreaming does; this path leaves it to the quiesce inside
     * PrepareStreamingBuffers). The two refusals between here and the arm run
     * BEFORE that quiesce, so they are the only ones that have to close it
     * themselves, and this flag is what tells them the WRITE is that session's
     * and not some other consumer's.
     *
     * `mode == WRITE` alone does NOT establish that. SYST:STOR:SD:BENCHmark
     * arms a WRITE too, and the #829 claim does not distinguish them: since
     * #925 the benchmark takes that claim, but only ACROSS ITS ARM (same shape
     * as the SD arm below), so it is released for the whole run and says
     * nothing about whose WRITE is open. A benchmark running on the other
     * transport while this start tears a session down would therefore still be
     * read as "the session we stopped" and have its file closed mid-run by the
     * two aborts below (Qodo). The #824 latch is what answers the question the
     * mode cannot: it is set only by the STREAMING arm. */
    bool stoppedSdLoggingSession = false;
    if (pRunTimeStreamConfig->IsEnabled && pRunTimeStreamConfig->Running) {
        stoppedSdLoggingSession = (pSDCardSettings != NULL) &&
                                  pSDCardSettings->enable &&
                                  (pSDCardSettings->mode ==
                                       SD_CARD_MANAGER_MODE_WRITE) &&
                                  sd_card_manager_WriteIsStreamingLog();
        pRunTimeStreamConfig->IsEnabled = false;
        Streaming_UpdateState();  // Stop timer + streaming task
    }

    /* #848: the point of no return -- publish the interface this start was set
     * up for, and not one line earlier.
     *
     * AFTER the stop above, deliberately: publishing while the previous
     * session is still Running is the bug this fixes, and the ordering is the
     * fix. From here on there is no live session to retarget, and
     * PrepareStreamingBuffers below needs the field set because it sizes the
     * rings from it (Streaming_ComputeAutoBuffers reads ActiveInterface).
     *
     * Verified against the pin taken at the auto-detect, and refused rather
     * than written if either half moved, because two other writers can land in
     * that window while IsEnabled and Running are both false:
     *   - SCPI_SetStreamInterface on the other transport. Its own guard is
     *     open (nothing is streaming), and it bumps the generation. The VALUE
     *     test alone would miss A->B->A; the generation is what makes this
     *     ABA-proof.
     *   - Streaming_SdInterfaceReleased (#759), which forces SD/USB+SD back to
     *     USB when the card goes away, and does NOT bump the generation. The
     *     value test is what catches that one -- without it this publish would
     *     write SD back over the USB that helper just chose and recreate the
     *     exact ActiveInterface=SD-with-SD-disabled pairing #759 removed.
     * Neither is reachable while the old session runs (both guard on it), but
     * a START with no previous session spends multi-second SD polls here.
     *
     * WHAT THE PIN DOES NOT COVER: another START, on the other transport,
     * inside its own pre-arm window. Its publish is visible here and does not
     * advance the generation, so this one reads it as an explicit selection
     * and adopts it -- a USB START landing inside a WiFi START's partition
     * wait streams to WiFi and returns OK. That is PRE-EXISTING (before #848
     * the store happened even earlier in START, so the window was wider) and
     * is not fixable by bookkeeping: two STARTs also re-partition the same
     * buffer pool concurrently. It needs mutual exclusion between STARTs --
     * #850, whose real answer is the serialized SCPI worker of #694. The
     * generation identifies SETTER ownership, which is what the ABA case
     * above needs; it was never a START-vs-START interlock.
     *
     * The arm-time check further down repeats both tests: this publish closes
     * detect->publish, that one closes publish->arm.
     *
     * "Point of no return" is about the PREVIOUS SESSION, which is now gone --
     * it is NOT a claim that nothing after this can refuse. Several things
     * can, so every refusal below calls SCPI_UnpublishStartInterface: a start
     * that did not happen must not leave the interface somewhere the caller
     * never asked for. */
    bool ifaceRaced = false;
    /* Captured INSIDE the section, like the arm's ifaceObserved and for the
     * same reason: re-reading ActiveInterface for the message after
     * taskEXIT_CRITICAL can print a THIRD value -- whatever a later command
     * set -- which is the wrong thing to hand someone debugging this refusal
     * (#844). */
    StreamingInterface ifaceAtPublish;
    /* WHICH of the two conditions fired. Without it the one message covers
     * both, and the contradiction case prints "pinned X, found X" -- a log
     * that reads like nothing moved, on a refusal caused by a SYST:STR:INT
     * naming a third interface (Qodo). */
    bool ifaceRacedBySet = false;
    taskENTER_CRITICAL();
    {
        /* The value may legitimately have become ifaceForStart already: a set
         * naming the interface this start is FOR agrees with it, and publishing
         * is then a no-op. Refusing there was a false refusal -- the setup was
         * computed for that same interface, so nothing about it is stale
         * (adversarial audit, fifth pass).
         *
         * No generation test HERE. Nothing has been carved for the interface
         * yet -- PrepareStreamingBuffers runs after this -- so only the value
         * the partition will read matters, and an A->B->A by the setter is
         * caught semantically by the contradiction test: if the user's last
         * expressed selection disagrees with this start, it refuses. The ARM
         * keeps the generation test, because by then the partition HAS run and
         * a value that left and came back may have been carved for the value
         * in between. */
        ifaceAtPublish = pRunTimeStreamConfig->ActiveInterface;
        if (SCPI_StartIfaceContradicted(ifaceSetsPinned, ifaceForStart)) {
            ifaceRaced = true;
            ifaceRacedBySet = true;
        } else if (ifaceAtPublish != ifaceAtDetect &&
                   ifaceAtPublish != ifaceForStart) {
            ifaceRaced = true;
        }
    }
    if (ifaceRaced) {
        /* nothing to publish */
    } else {
        pRunTimeStreamConfig->ActiveInterface = ifaceForStart;
        /* #1536: unless a SYST:STR:INT landed since the detect. It named this
         * interface (the contradiction test above passed), so it is the user's
         * choice, and the setter has already said so. */
        if (gStreamIfaceSetCount == ifaceSetsPinned) {
            gStreamIfaceAdopted = StreamIface_AdoptedAfterStart(
                    ifaceAtPublish, gStreamIfaceAdopted, ifaceForStart);
        }
        /* RE-PIN for the arm. Everything between the detect and this line has
         * just been validated by the test above, so carrying the DETECT-time
         * counters forward would make the arm refuse a start for movement this
         * publish already accepted -- an agreeing SYST:STR:INT before the
         * partition bumps the generation, the partition is then carved for the
         * very interface the user chose, and the arm failed it anyway
         * (adversarial audit, sixth pass). The arm's question is about ITS own
         * window: did anything move while the partition was being carved?
         *
         * The rollback keeps the DETECT-time pins, not these: its question is
         * whether the user expressed any selection at all since START began,
         * and an agreeing set before the publish is exactly the one it must
         * not undo. */
        ifaceGenAtPublish = gStreamIfaceGen;
        ifaceSetsAtPublish = gStreamIfaceSetCount;
    }
    taskEXIT_CRITICAL();

    if (ifaceRaced) {
        /* Mirror the other aborts: never leave a logging file open behind a
         * start that did not happen (#690).
         *
         * #851: what is released here is the SESSION WE JUST STOPPED, not our
         * own arm -- START does not arm SD until after the partition now, so
         * on this path it never took one. The stopped session's file is still
         * open and nothing else is going to close it: this path returns before
         * PrepareStreamingBuffers, whose quiesce is the close on the success
         * path, and a file left open keeps the manager busy to every later SD
         * command. Gated on the flag rather than on `sdLoggingRequested` so it
         * cannot close a WRITE some other consumer owns, and so it still fires
         * when the stopped session was logging and this start is not. */
        if (stoppedSdLoggingSession) {
            SCPI_ReleaseSdLoggingArm(pSDCardSettings);
        }
        /* All three values, because any one alone misleads: this message used
         * to print ifaceForStart under the word "was", which is the interface
         * the start WANTED, not one it ever held (Qodo). */
        if (ifaceRacedBySet) {
            /* #1000 class: kept under Logger's 125-byte ceiling. */
            LOG_E("STR:START refused (#848): SYST:STR:INT moved to %d "
                  "mid-start; set up for %d. Retry.",
                  (int)gStreamIfaceLastSet, (int)ifaceForStart);
        } else {
            /* #1000 class: the fixed text alone was 127 bytes, so this line
              * was truncated on every firing regardless of the values. */
            LOG_E("STR:START refused (#848): iface moved mid-start - setup %d, "
                  "detect %d, publish %d. Retry.",
                  (int)ifaceForStart, (int)ifaceAtDetect, (int)ifaceAtPublish);
        }
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
        return SCPI_StartFailedAfterStop();
    }

    // Partition the streaming buffer pool (auto or static per MemoryConfig) +
    // DMA coherent pool + sample pool, via the shared helper — same path used
    // by SYST:STR:THR, the WiFi finder, and SYST:MEM:AUTO (issue #229).  The
    // helper internally does the USB-DMA + task-quiescence waits (abort on
    // timeout, #486) before the destructive re-partition.
    {
        const AInChannelMapping* chMapping = Streaming_GetChannelMapping();
        uint8_t enabledChannels = chMapping->count;
        const bool dioInSet = Streaming_SessionLogsDio();   /* #1570 */
        MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
        if (!PrepareStreamingBuffers(mc->samplePoolCount,
                                     AInSampleList_StreamElementSize(enabledChannels, dioInSet),
                                     PREP_LAYOUT_STREAM)) {
            /* An SD file can still be open here -- PrepareStreamingBuffers can
             * fail BEFORE the quiesce that tears it down (its USB-DMA wait
             * times out first). Every sibling abort releases it; this one did
             * not, so a failed partition left mode==WRITE and the file open,
             * and the manager read as busy to every later SD command
             * (adversarial audit, fourth pass).
             *
             * #851: the open file is the STOPPED SESSION's, not this start's
             * -- the arm moved below the partition, so on this path START has
             * not armed anything. Same flag, same reasoning as the ifaceRaced
             * abort above. */
            if (stoppedSdLoggingSession) {
                SCPI_ReleaseSdLoggingArm(pSDCardSettings);
            }
            SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
            SCPI_ExecutionError(context, "STR:START: buffer partition failed (USB DMA / tasks not quiescent, or pool error)");
            SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
            /* #1055 r2 finding 3's emit moved into
             * SCPI_StartFailedAfterStop() at r4, with its twelve siblings. */
            return SCPI_StartFailedAfterStop();
        }
        /* #1570: after the quiesce above, so no set of an earlier session
         * is ever read with this session's layout. */
        Streaming_SetDioInSet(dioInSet);

        /* #1621: the SD ring metrics start with THIS session. The write
         * metrics were zeroed far above, before the previous session was
         * stopped, so its producer and its final drain could still land in
         * them; here it is stopped and the ring re-partitioned, and nothing
         * can write until IsEnabled is published below. */
        sd_card_manager_ResetRingMetrics();
        UsbCdc_ResetRingMetrics();   /* #1641: likewise the USB ring low-water */

        /* #851: THE SD arm. Singular now -- START used to arm once before the
         * stop and again here, and the first of those is what let the outgoing
         * session write into the incoming session's file. What is left is this
         * one, which was always a fresh arm rather than a "re-enable":
         * PrepareStreamingBuffers quiesces SD (WRITE -> NONE) before the
         * destructive re-partition, so whatever the first arm opened was closed
         * again by the time control reached here.
         *
         * Arming HERE means the file is opened with no session running -- the
         * stop is above, IsEnabled is published below -- so nothing can write
         * into it until this start is the thing writing. */
        if (sdLoggingRequested) {
            /* #851: is SD logging STILL requested? `sdLoggingRequested` was
             * decided far above, and moving the arm down here turned the gap
             * between the two from a few statements into the whole stop +
             * publish + partition -- which contains multi-second waits.
             *
             * `SYST:STOR:SD:ENAble 0` on the other transport is accepted in
             * that gap (it has no stream-state guard: it is the manual escape
             * hatch, and #759 has it release the interface rather than refuse).
             * Arming on the stale `true` then sets mode = WRITE with
             * `enable == false`, and `sd_card_manager_IsWriteReady()` requires
             * `enable` -- so the poll below spends its full 5 s and refuses, by
             * which point the previous session is already stopped. The claim
             * does not cover this: it reserves the MANAGER, not the predicate
             * (adversarial audit on PR #853).
             *
             * Refuse rather than continue without SD, because the partition is
             * already carved for an SD session: Streaming_ComputeAutoBuffers
             * reads the SAME `enable && file[0]` predicate, so a session that
             * dropped SD here would stream through SD-shaped rings. Same
             * direction as the #844 arm-time re-validations immediately below.
             *
             * A CHANGED filename keeps the predicate true and is deliberately
             * allowed through -- an accepted SYST:STOR:SD:FILE takes effect,
             * and the partition does not depend on the name.
             *
             * A snapshot, not a lock: the section pairs with
             * SCPI_StorageSDLoggingSet's critical-section write of `file` so
             * the two fields describe one instant, but nothing stops a disable
             * landing immediately after. That residue is the concurrent-command
             * class of #850/#694; what this closes is the SECONDS-wide window
             * this PR opened. */
            bool sdStillRequested;
            taskENTER_CRITICAL();
            sdStillRequested = (pSDCardSettings != NULL) &&
                               pSDCardSettings->enable &&
                               (pSDCardSettings->file[0] != '\0');
            taskEXIT_CRITICAL();
            if (!sdStillRequested) {
                SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
                SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
                LOG_E("STR:START refused (#851): SD logging was turned off "
                      "during start setup - the buffers were carved for an SD "
                      "session. Retry.");
                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
                return SCPI_StartFailedAfterStop();
            }
            /* #690 (adversarial audit): this arm passes through the #689
             * dir-file-cap guard. If there is no writable location the guard
             * refuses and IsWriteReady stays false. The OLD code only logged and
             * fell through to enable streaming with OPER_SD_LOGGING asserted but
             * NO file open — silent total data loss on an SD-only session. So:
             * clear the flags, early-exit the poll, and FAIL START with the
             * precise cause so SD-logging is never falsely asserted. */
            /* #589: re-check that SPI4 is still ours. The pre-stop check is
             * advisory and ran before a multi-second partition, and a WRITE
             * armed while the SD task is parked can never be advanced -- the
             * poll below would spend its full 5 s and then report the generic
             * "not ready" for a cause the device already knows. Name it. */
            if (app_SDCard_SpiOwnedByWifi() || SpiBusHealth_IsSdSuspended()) {
                const char *why = SD_SuspendReasonText();
                SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
                SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
                /* log_budget: max=76 */
                LOG_E("Cannot start SD logging - SD suspended: %s\r\n",
                      why ? why : "SPI4 is owned elsewhere");
                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
                return SCPI_StartFailedAfterStop();
            }
            /* #836: CLAIM rather than check-then-set. USB SCPI (pri 7) preempts
             * WiFi SCPI (pri 2) with no shared dispatch mutex, so an SCPI
             * SD:GET can arm MODE_READ and return OK in the gap between a bare
             * IsBusy() test and the `mode = WRITE` write below -- and this arm
             * would then silently overwrite it, leaving the GET caller waiting
             * forever for data that is never coming. Same interlock as
             * #829/PR #835. The claim reserves the manager WITHOUT arming
             * anything; `mode` is still written last, and the claim is released
             * once UpdateSettings has handed ownership to `mode`.
             *
             * This is the authoritative test; the pre-stop IsBusy() is only an
             * early out that saves a running session from being torn down for a
             * start that was going to lose the claim anyway. */
            if (!sd_card_manager_TryClaim()) {
                SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
                SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
                LOG_E("Cannot start SD logging - SD card busy with another operation");
                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
                return SCPI_StartFailedAfterStop();
            }
            /* #498 / #503: the disk-full gate lives INSIDE the SD task's WRITE
             * init -- one UpdateSettings(WRITE) does mount + (optional)
             * free-space check + file open in a single pass. Clear the flags
             * SYNCHRONOUSLY first: a stale `true` from a previous rejection
             * would make the early-exit poll below bail instantly and report
             * "out of space" on an attempt where space is fine (Qodo, PR #508).
             *
             * Contract: minFreeBytes == 0 skips the check; below the floor the
             * SD task routes to ERROR with startupDiskFull=true and
             * IsWriteReady never becomes true; a failed free-space QUERY falls
             * through to the open, and a failing open surfaces below. */
            sd_card_manager_ClearStartupDirFull();
            sd_card_manager_ClearStartupDiskFull();
            sd_card_manager_ClearWriteRefuseReason();   /* #1480 */
            /* #824: this WRITE is a streaming log, so its rotated split files
             * must carry the session header. Stated as an ARGUMENT of the arm,
             * not a flag set beforehand -- a flag was stealable by a concurrent
             * benchmark arm (see the header's comment). */
            pSDCardSettings->mode = SD_CARD_MANAGER_MODE_WRITE;
            /* #942: the return is CHECKED, mirroring #936/#954's SD:BENCHmark
             * twin and SD_ArmOrRefuse's contract. The #589 pre-check ~50 lines
             * above closes the common case; this closes the LOST RACE -- a WiFi
             * FW update, a WiFi-streaming start on the other transport, or a
             * bus-jam quarantine landing between that check and this arm. On
             * that path sd_UpdateSettingsImpl's #589 gate puts `mode` back to
             * MODE_NONE and arms NOTHING, so IsWriteReady() (which requires
             * mode == MODE_WRITE) can never become true: the poll below could
             * only spend its full 5 s and then report "SD file not ready",
             * blaming the media for the SD task simply not running.
             *
             * #955/#963: the release lives in BOTH arms, and on the refused arm
             * it comes AFTER the mode clear. A clear executed after the release
             * is an unowned write -- USB SCPI (pri 7) preempts WiFi SCPI (pri 2)
             * with no shared dispatch mutex, so the other transport can TryClaim
             * and arm in that gap and our store would silently kill its
             * operation. The callee already cleared `mode`, so the store here is
             * a second write of the same value, kept so the invariant is
             * provable at THIS site rather than by reading the callee -- exactly
             * as the `!benchArmed` arm in SCPIStorageSD.c states it.
             *
             * SCPI_ReleaseSdLoggingArm() is deliberately NOT used here, though
             * the open-timeout branch below does use it. That helper calls
             * sd_card_manager_UpdateSettings(), which is a TEARDOWN: mode NONE
             * is exempt from the #589 gate, so it runs on to force
             * currentProcessState = DEINIT and raise gSdTeardownRequested. That
             * is right when the arm SUCCEEDED and we own mode == WRITE. Here we
             * own nothing, and the SD task is suspended so it will not pump
             * DEINIT back out; IsBusyLocked() reports every state but IDLE/INIT
             * as busy, so the manager would read BUSY for the rest of the
             * suspension -- taking out SYST:STOR:SD:ENAble, the one escape hatch
             * that is deliberately not suspend-gated. That is the exact wedge
             * #589 exists to remove (SD_SuspendReasonText's header comment). */
            bool sdArmed = sd_card_manager_UpdateSettingsForStreamingLog(pSDCardSettings);
            if (!sdArmed) {
                /* #955: clear under the claim, THEN release. */
                pSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                sd_card_manager_ReleaseClaim();
                const char *why = SD_SuspendReasonText();
                SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
                SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
                /* #1000: the old prefix here was 88 characters against a
                 * 125-byte effective ceiling (LOG_MESSAGE_SIZE - 3, Logger.c),
                 * leaving 35 for the reason after the CRLF -- short of every
                 * SD_SuspendReasonText() return (46/58/76), all three cut.
                 * The NULL fallback ("the SD task is not accepting work", 33
                 * chars) fit the old prefix (88+33+2=123<=125) and was never
                 * the problem; it is the one case a bench repro would not
                 * have caught. This prefix is 27 characters, leaving 96: the
                 * longest reachable case (the 76-character quarantine
                 * reason) totals 105, well inside the ceiling. The #942/#589
                 * narrative moved to this comment -- it is still greppable
                 * via the LOG_E line's #1000 tag and this issue number, just
                 * not inside the 128-byte message the device actually
                 * emits. */
                LOG_E("SD log arm refused (#942): %s\r\n",
                      why ? why : "the SD task is not accepting work");
                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
                return SCPI_StartFailedAfterStop();
            }
            /* #836: armed -- ownership has handed over from the claim flag to
             * `mode`, which is MODE_WRITE and keeps IsBusy() true, so there is
             * no gap between releasing here and the manager being busy. #955:
             * the twin release lives in the refusal arm above; both must exist,
             * or the manager wedges permanently on that path. */
            sd_card_manager_ReleaseClaim();
            /* Wait for the file to be open before streaming starts, or early
             * samples are dropped while SD mounts/opens. The two startup flags
             * are polled so a rejection costs milliseconds instead of the full
             * 5 s; the pre-clear above guarantees they describe ONLY this
             * request. */
            int readyWait = 0;
            /* #1121: did THIS request's arm die while we were waiting for it?
             * Ports #988's cascade (SCPIStorageSD.c's SCPI_StorageSDBenchmark,
             * around its own IsWriteReady loop) onto this site -- grep confirms
             * these two are the ONLY `readyWait` sites in firmware/src, and this
             * was the one left uncovered when #988 shipped. `pSDCardSettings`
             * here is the exact same sd_card_manager_settings_t singleton
             * (BOARDRUNTIME_SD_CARD_SETTINGS) that function reads, so its
             * atomicity argument transfers unchanged: `mode` is a plain,
             * naturally-aligned 32-bit enum; this callback is the only writer
             * that just published MODE_WRITE a few lines above and never
             * touches it again before this loop; and `armTornDown` is a stack
             * local no other context can see -- nothing here needs a critical
             * section any more than the twin's does. Full reasoning (why the
             * latch does not `break`, why the reconciliation read after the
             * loop is needed, why it only ever ORs) lives on that function's
             * copy and is not repeated here in full to avoid a second copy
             * silently drifting from the first. */
            bool armTornDown = false;
            /* #1480 r1: set when the wait ended on a recorded refusal. The
             * manager then ended the session itself (mode NONE, teardown),
             * so the release below must not run: mode is no longer ours, and
             * the other transport may already have claimed the card (a GET
             * admitted after the refusal) -- clearing mode would cancel it. */
            bool armRefused = false;
            while (!sd_card_manager_IsWriteReady() && readyWait < 500) {
                /* #1480: a recorded policy refusal is a verdict like #690's
                 * dir-full flag, so it ends the wait too. Without it every
                 * #1124/#1367 refusal held this handler, and the USB OUT read
                 * with it, for the full 5 s. NOT the #988 teardown latch below:
                 * that one must not break (see its SD:BENCH twin). */
                if (sd_card_manager_StartupDirFull() || sd_card_manager_StartupDiskFull() ||
                    sd_card_manager_WriteArmRefused()) {
                    /* Neither startup latch -> it was the recorded refusal.
                     * Both latches clear only on a new arm, so the re-read
                     * agrees with the test above; a disagreement falls back
                     * to the release (the pre-#1480 behaviour). */
                    armRefused = !sd_card_manager_StartupDirFull() &&
                                 !sd_card_manager_StartupDiskFull();
                    break;
                }
                if (pSDCardSettings->mode != SD_CARD_MANAGER_MODE_WRITE) {
                    armTornDown = true;   /* #1121/#988: latch, keep waiting */
                }
                vTaskDelay(pdMS_TO_TICKS(10));
                readyWait++;
            }
            if (!sd_card_manager_IsWriteReady()) {
                /* #1121/#988: reconciliation read. The loop samples `mode` at
                 * the TOP of its body and then yields 10 ms before re-testing
                 * its condition, so its last observation and its exit are not
                 * the same instant -- a teardown landing in that final slice
                 * (or between the loop's IsWriteReady() and this one) is
                 * unobserved by the loop alone. `||`, never `=`: the loop's
                 * latch is already a fact ("mode left the MODE_WRITE this
                 * callback published") that a later re-arm by a different
                 * caller must not be allowed to erase. */
                armTornDown = armTornDown ||
                              (pSDCardSettings->mode != SD_CARD_MANAGER_MODE_WRITE);
                /* Sampled once, before the cascade, matching SCPIStorageSD.c's
                 * #953 arm: a second call here could observe a different owner
                 * (or none) than the one that actually steered the branch
                 * below. */
                const char *why = SD_SuspendReasonText();
                if (sd_card_manager_StartupDirFull()) {
                    /* #689: this flag means "no writable location", which covers a
                     * full directory AND a bucket that could not be created or read.
                     * Naming only fullness misdirects the operator when the real
                     * fault is the media; the SD-side LOG_E names which it was. */
                    /* #1000 twin: this prefix was "[SD] STR:START refused
                     * (#689): " (31 chars). sd_card_manager_WriteRefuseText()
                     * returns up to 98 bytes (the bucket-name-collision arm),
                     * so 31+98 = 129 against Logger's 125-byte effective
                     * ceiling -- two of its five arms were cut, including the
                     * one naming the remedy. At 25 chars the worst case is 123.
                     * The margin is only 2 bytes because those reason strings
                     * are themselves near the ceiling; a concatenation-aware
                     * guard that would catch a future reason growing past it is
                     * #1001, not this site. The sibling in SCPIStorageSD.c's
                     * SD:BENCH arm already fits at exactly 125. */
                    LOG_E("SD start refused (#689): %s",
                          sd_card_manager_WriteRefuseText());
                } else if (sd_card_manager_StartupDiskFull()) {
                    /* #851: the numbers, not just the verdict. This detail used
                     * to exist only on the pre-stop arm that this change
                     * deleted, so the surviving message would have been a bare
                     * "disk full" -- strictly less than the device knew. */
                    uint64_t freeBytes = 0, totalBytes = 0;
                    bool haveSpace = sd_card_manager_GetSpaceInfo(&freeBytes, &totalBytes);
                    /* Snapshot the 64-bit floor under critical section per
                     * docs/MCU_REFERENCE.md atomicity rules — pairs with the setter's
                     * critical-section write in SCPI_StorageSDMinFreeSet. */
                    uint64_t floor;
                    taskENTER_CRITICAL();
                    floor = pSDCardSettings->minFreeBytes;
                    taskEXIT_CRITICAL();
                    /* CHECK_DISK_FULL caches spaceResult before the rejection
                     * branch, so haveSpace SHOULD be true here. The fallback is
                     * defense-in-depth: if a future change clears
                     * spaceResultValid between the SD task's reject and this
                     * read, log "unknown" rather than a misleading 0 B. */
                    if (haveSpace) {
                        LOG_E("[SD] STR:START refused: %llu B free < %llu B floor",
                              (unsigned long long)freeBytes,
                              (unsigned long long)floor);
                    } else {
                        LOG_E("[SD] STR:START refused: disk full (space unknown), floor=%llu B",
                              (unsigned long long)floor);
                    }
                } else if (sd_card_manager_WriteRefuseReason() != SD_REFUSE_NONE) {
                    /* #1480: the SD manager refused this request's open and
                     * recorded why (pre-cleared above, so it is THIS request's).
                     * A RECORDED verdict, like the two arms above, so it ranks
                     * with them and above the live suspend reason, for #953's
                     * reason: it proves the open ran and refused, where `why`
                     * only says who owns SPI4 now. And above the #988 latch: a
                     * refusal ends the session, so the arm is torn down as its
                     * CONSEQUENCE, and "torn down - retry" misnamed the cause
                     * and offered a retry that cannot succeed. Logged in full,
                     * word-split; several reasons pass the 125-byte ceiling. */
                    sd_card_manager_LogWriteRefusal("STR:START");
                } else if (why != NULL) {
                    /* #953 (ported from SCPIStorageSD.c by #1121): a live
                     * suspend reason. Ranked above the #988 latch below for the
                     * same reason that function's copy gives -- this is the
                     * only arm that can name an OWNER and the command that
                     * clears it, and the WiFi/FW-update/quarantine teardown
                     * that tears this arm down publishes the suspension
                     * through the same app_SDCard_GracefulShutdown() call, so
                     * where both fire they almost always describe one event.
                     * Same "Cannot start SD logging - SD suspended: %s" prefix
                     * this file's other two SD_SuspendReasonText() callers
                     * already use (:4832, :5151) -- measured worst case 118
                     * bytes against Logger's 125-byte effective ceiling,
                     * unchanged by reuse here. */
                    /* log_budget: max=76 */
                    LOG_E("Cannot start SD logging - SD suspended: %s\r\n", why);
                } else if (armTornDown) {
                    /* #988 (ported by #1121): this request's arm was torn down
                     * and nothing names a cause. The state/mode pair is a
                     * breadcrumb only -- SCPIStorageSD.c's #782 pattern -- and
                     * does not steer this branch; `mode` can even read WRITE
                     * again by the time this logs, if a different caller
                     * re-armed in between. Prefixed "[SD] STR:START refused"
                     * -- the same prefix the two STR:START refusal arms just
                     * above already use -- rather than the "SD start refused"
                     * this line originally shipped with: daqifi-python-test-
                     * suite's test_861_stop_races_start_prearm.py parses the
                     * refusal log through `_first_refusal_line()`, which
                     * matches only 'STR:START refused', 'Cannot start' or
                     * 'not ready'; without this prefix that test's exact
                     * torn-down-during-the-SD-poll race (the "shape filed as
                     * #871" note in that file) fell through to a bare error
                     * code instead of this diagnosis (Qodo /agentic_review,
                     * PR #1123). 122 bytes worst case (state/mode both 8
                     * characters, CURDRIVE/GETSPACE -- verified against every
                     * string sd_card_manager_GetStateName() and
                     * sd_card_manager_GetModeName() can return, not assumed)
                     * against the same 125-byte ceiling. */
                    /* log_budget: max=8,8 */
                    LOG_E("[SD] STR:START refused: the write arm was torn down "
                          "before the file opened (SD now state=%s mode=%s) "
                          "- retry\r\n",
                          sd_card_manager_GetStateName(),
                          sd_card_manager_GetModeName());
                } else {
                    LOG_E("SD file not ready after %d ms\r\n", readyWait * 10);
                }
                /* Abort START — never enable streaming with SD logging asserted
                 * but no file open (would silently drop every sample).
                 * Not after a recorded refusal: see armRefused. */
                if (!armRefused) {
                    SCPI_ReleaseSdLoggingArm(pSDCardSettings);
                }
                SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
                SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
                return SCPI_StartFailedAfterStop();
            }
        }
    }

    /* #844: re-validate the cap against the configuration actually being armed.
     *
     * The admitting check ~340 lines above runs while IsEnabled is still false,
     * and every "reject while streaming" guard on a cap input keys off
     * `IsEnabled || Running` -- so for that whole window (which contains
     * multi-second vTaskDelay polls on the SD path) those guards read false and
     * a command on the OTHER SCPI transport can move an input to the cap. The
     * session would then arm at a rate admitted against a configuration it no
     * longer has. Every cap-input guard shares this window: CONF:ADC:CHANnel
     * (#116), USECal (#158/#270), OBDiag/SAMC, SYST:STR:FORmat, and
     * CONF:VOLTage:PRECision / :LOAD (#832).
     *
     * The recompute, the comparison and the store share ONE critical section
     * because recomputing alone would only SHRINK the window: a START hosted on
     * the WiFi task (pri 2) can be preempted by USB SCPI (pri 7) at any
     * instruction boundary. Holding interrupts off across the computation is
     * legal and affordable -- it is integer-only and non-blocking (two bounded
     * channel-array walks plus 64-bit arithmetic; no locks, logging, waits or
     * SFR writes) and runs once per START. Once IsEnabled is published the
     * ordinary guards take over, so Streaming_UpdateState() stays outside.
     *
     * Benchmark mode bypasses this exactly as it bypasses the front door; the
     * resulting asymmetry is the correct direction (benchmark turned OFF inside
     * the window means an uncapped rate now faces the real cap).
     *
     * SCOPE -- this closes the RATE hazard from START's side. Two more hazards
     * share the same window; the first is closed just below, the second is not
     * and is tracked separately, so do not read this section on its own as
     * making the window safe:
     *   - A CAP-NEUTRAL change no longer gets through: swapping AIN0 for AIN1
     *     keeps the channel count, so the recomputed cap matches and the rate
     *     check below is happy, while gChannelMapping (built ~500 lines up)
     *     still describes the old set -- CSV columns named from the live
     *     config, rows read through the stale mapping. That is caught by the
     *     separate mapping-selection comparison below (#846), which is a
     *     fingerprint test rather than a cap comparison.
     *   - The SETTER side is the same window inverted: a cap-input setter that
     *     has read the flags as idle can be PREEMPTED by a START on the other
     *     transport and store afterwards, onto a session this code just armed.
     *     The two setters this change touches (SYST:STR:BENCH, SYST:STR:INT)
     *     now test-and-store atomically; the seven older ones do not -- #847.
     *
     * Logging and the SCPI error stay OUTSIDE the section (the #759 pattern). */
    bool capRevoked = false;
    bool ifaceMoved = false;
    bool inputsGone = false;
    bool cfgChanging = false;
    bool mappingMoved = false;
    bool stopRequested = false;
    bool stopInFlight = false;
    uint32_t revalidatedMax = 0;
    uint64_t mappingSelNow = 0;
    /* Captured INSIDE the section so the refusal log names the value that
     * actually triggered the decision. Re-reading it for the message after
     * taskEXIT_CRITICAL can print a THIRD interface -- whatever a later
     * command set -- which is precisely the wrong thing to hand someone
     * debugging this refusal (Qodo). */
    StreamingInterface ifaceObserved = ifaceForStart;
    taskENTER_CRITICAL();
    /* #861: did a stop land since this START began? Read INSIDE this section,
     * because the section is what makes the answer usable: a stop cannot slip
     * between the test and the publish below, since the publish happens with
     * interrupts masked and both stop paths are task context.
     *
     * What it does NOT cover, stated so nobody reads more into it: a stop that
     * lands between taskEXIT_CRITICAL below and the Streaming_UpdateState()
     * that follows the refusal branches. There the stop's own IsEnabled=false
     * wins and the device ends up stopped -- the stop is honoured, and it is
     * START's OK that is then the wrong report. Safe direction, and closing it
     * would mean making the publish and Streaming_UpdateState one atomic step,
     * which is impossible: UpdateState starts a timer and a task. */
    /* THREE terms, and each covers a case the other two cannot (Qodo,
     * importance 10):
     *   stopActivePinned  a stop was ALREADY RUNNING when this start began,
     *                     and finished before this check. Neither of the other
     *                     two sees it: the count is back to zero, and the
     *                     generation was bumped BEFORE the pin so it compares
     *                     equal. Its teardown ran straight through this
     *                     start's setup -- the SD arm included -- so arming on
     *                     top of it is arming over a torn-down session.
     *   gStreamStopsActive a stop is running RIGHT NOW, so it will clear
     *                     IsEnabled after we publish it.
     *   gStreamStopGen    a stop began and ended entirely inside this start's
     *                     window: the original #861 case. */
    stopRequested = StopRequestedSince(stopGenPinned, stopActivePinned,
                                       &stopInFlight);
    /* The interface must still be the one everything above was set up for.
     * The rate check alone does not catch this, because the new interface's
     * cap can be perfectly happy with the requested rate: a WiFi START whose
     * ActiveInterface is switched to SD inside the window skips the SD setup
     * (sdLoggingRequested was computed false for WiFi), then admits 1000 Hz
     * against the SD cap and arms -- with the SD manager still in mode NONE.
     * streaming_Task then writes to neither SD nor WiFi, and START returns OK
     * on a session that emits nothing at all. */
    /* The other admission check START made up front: at least one input. It
     * can be taken away inside the window too -- DIO:PORT:ENABLE 0 on a
     * DIO-only session is the reachable case: SCPI_GPIOEnableSet's claim refuses
     * only while IsEnabled || Running, and IsEnabled is still false. The cap recompute below
     * cannot catch it: with zero analog channels Streaming_ComputeMaxFreqForConfig
     * returns a perfectly healthy max whatever the port's state (port on: the
     * one-channel cap, #1653; port off: the zero-channel cap, never 0), so the
     * session would arm and then emit nothing at all -- the same "START says
     * OK, nothing comes out" failure as the interface case (merge-gate audit).
     *
     * With this, the arm re-checks every admission test START performed up
     * front: inputs exist, the interface is the one that was set up, and the
     * rate is still admissible. */
    /* #847: a guarded cap-input setter is mid-flight on the other transport.
     * Its guard read the flags as idle before this section ran, so publishing
     * IsEnabled here would let its store land on the session we are about to
     * arm -- the setter-side half of the #844 window, which no amount of cap
     * re-validation below can catch (the store happens AFTER it). Tested first
     * so the refusal reasons stay mutually exclusive, and because the checks
     * below read a configuration that is being mutated right now. */
    cfgChanging = Streaming_ConfigChangeInProgress();
    if (!cfgChanging) {
        uint16_t t1Now = 0, totNow = 0;
        Streaming_CountActiveChannels(&t1Now, &totNow, NULL);
        bool dioNow = (pDIOGlobalEnable != NULL && *pDIOGlobalEnable);
        if (totNow == 0u && !dioNow) {
            inputsGone = true;
        }
        /* #846: the live enabled-channel set, to compare against the one the
         * mapping recorded. Same shape and cost as the walk immediately above
         * -- a bounded integer scan of the channel array, no locks, no logging,
         * no waits -- so it does not change what this section is allowed to be.
         * It has to be computed HERE rather than before taskENTER_CRITICAL for
         * the same reason the cap recompute is: computing it outside would only
         * shrink the window, not close it. */
        mappingSelNow = Streaming_ComputeChannelSelection(
                pBoardConfig, (const AInRuntimeArray*)pRuntimeAInChannels);
    }
    ifaceObserved = pRunTimeStreamConfig->ActiveInterface;
    if (stopRequested) {
        /* handled below; skip the rest so the reasons stay mutually exclusive.
         * First in the chain because it is the only reason here that is an
         * explicit operator instruction rather than a consistency failure: if
         * the user said STOP while this start was setting up, that is what the
         * refusal should say. The publish is a conjunction of all of them, so
         * the ordering decides only which message is logged. */
    } else if (cfgChanging || inputsGone) {
        /* handled below; skip the rest so the reasons stay mutually exclusive */
    } else if (ifaceObserved != ifaceForStart ||
        gStreamIfaceGen != ifaceGenAtPublish ||
        SCPI_StartIfaceContradicted(ifaceSetsAtPublish, ifaceForStart)) {
        /* The generation is what makes this an ABA-proof test. Comparing the
         * value alone accepts A->B->A, and the partition carved in the middle
         * of that -- PrepareStreamingBuffers reads ActiveInterface to size the
         * rings -- would be the one for B. The session would then stream over
         * A through B's buffers: WiFi on the 1400-byte inactive ring rather
         * than its 96 KB-plus one, or SD on the 4 KB inactive circular buffer, at a
         * rate the cap admitted for the real partition. */
        ifaceMoved = true;
    } else if (mappingSelNow != mappingSelAtBuild ||
               Streaming_DioLayoutMoved()) {
        /* #846: the enabled-channel set moved after the mapping was built.
         * #1570 audit: or the digital slot did -- a SYST:STR:BENCH change into
         * or out of PIPELINE since the layout was frozen above, which would
         * otherwise run a DIO-enabled session with no digital values and no
         * error (see Streaming_DioLayoutMoved).
         * Tested BEFORE the rate below because it is the stronger statement:
         * the cap comparison only sees changes that move the NUMBER of
         * channels, and the corruption this catches is worst precisely when
         * the number does not move (AIN0 swapped for AIN1 -- csv_encoder names
         * the columns from the live config at csv_encoder.c:321/:596 and reads
         * the values through the stale mapping at :381, so the header says one
         * channel and the rows carry another with every loss counter clean).
         *
         * Unconditional on benchmark mode, unlike the cap: BENCHmark buys a
         * rate the cap would refuse, not a mapping that disagrees with the
         * pool partition. A count change inside the window under BENCHmark
         * would otherwise leave the sample-pool element stride sized for the
         * old count, which this catches too.
         *
         * The refusal is deliberate: rebuilding the mapping here would leave
         * it describing a set the already-carved sample pool was not
         * partitioned for, which is worse than the stale mapping it replaces. */
        mappingMoved = true;
    } else if (Streaming_GetBenchmarkMode() == BENCHMARK_OFF) {
        revalidatedMax = Streaming_ComputeMaxFreqForConfig();
        /* freq >= 1 was validated above, so the unsigned compare is exact and,
         * unlike the front door's (int32_t) cast, cannot misread a cap above
         * INT32_MAX as negative. */
        capRevoked = ((uint32_t)freq > revalidatedMax);
    }
    if (!capRevoked && !ifaceMoved && !inputsGone && !cfgChanging &&
        !mappingMoved && !stopRequested) {
        /* #848: the rate becomes visible HERE, in the same section that
         * publishes IsEnabled, so no refusal path can leave a rejected rate
         * behind and no reader can see a rate the session is not running at.
         * All four stores plus the #730 flag are plain assignments to fields
         * nothing else writes at this point -- the section is not lengthened
         * in any way that matters. */
        pRunTimeStreamConfig->ClockPeriod = periodCycles - 1;
        pRunTimeStreamConfig->Frequency = (uint64_t)freq;
        pRunTimeStreamConfig->TSClockPeriod = 0xFFFFFFFF;
        pRunTimeStreamConfig->ChannelScanFreqDiv = 1;
        Streaming_NoteRateConfigured();   /* #730 -- a single 32-bit store */
        pRunTimeStreamConfig->IsEnabled = true;
    }
    taskEXIT_CRITICAL();

    if (stopRequested) {
        /* Same unwind as the cfgChanging branch below -- this START published
         * the interface, so it must put it back -- plus the #690 rule that a
         * start which did not happen never leaves a logging file open.
         *
         * The stop that raced us has already run Streaming_UpdateState() and
         * its own SCPI_ClearStreamingOperBits; calling it again here is a
         * no-op by construction (it tests "is anything streaming" first, #870)
         * and is kept so this branch is complete on its own, exactly like its
         * siblings.
         *
         * The SD release is NOT unconditional here, and that is the one place
         * this branch deliberately differs from those siblings (pre-merge
         * audit). This is the refusal that fires AFTER a stop has run, and a
         * stop's teardown ends with mode = NONE -- so SYSTem:STOR:SD:BENCHmark
         * is no longer refused (#854 gates on a live stream) and can arm its
         * own plain WRITE in the window. Releasing on `sdLoggingRequested`
         * alone would then close the BENCHMARK's file: it sets mode = NONE and
         * the benchmark stalls to its 10 s drain timeout reporting a truncated
         * result. `sd_card_manager_StreamingLogArmed` is the discriminator the stop
         * body already uses for exactly this question -- is the armed WRITE
         * OURS -- and it answers false for a benchmark's plain write.
         *
         * The siblings keep the unconditional form on purpose: they fire on a
         * config/interface/cap change with no preceding teardown, so the
         * window this closes does not exist for them. Their shared exposure is
         * the shared-struct-with-no-owner shape of #871 and is not changed
         * here in either direction. */
        if (sdLoggingRequested && sd_card_manager_StreamingLogArmed(pSDCardSettings)) {
            SCPI_ReleaseSdLoggingArm(pSDCardSettings);
        }
        SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
        SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
        /* Which of the two terms fired, because the operator's next move
         * differs: an in-flight stop clears by itself in at most the SD
         * finalise wait, while a completed one means the session this start
         * was setting up was deliberately ended. Fits with the longer arm at
         * 108 chars. NB the usable ceiling is 125, not the 127 this comment
         * used to claim: Logger.c clamps at LOG_MESSAGE_SIZE - 3, not - 1.
         * This message was never over it; the stated constant was. */
        LOG_E("STR:START refused (#861): %s; the device stays stopped. Retry.",
              stopInFlight ? "a stop is still in flight on the other transport"
                           : "a stop was issued during start setup");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_StartFailedAfterStop();
    }

    if (cfgChanging) {
        /* Same unwind as the inputsGone branch below: the interface WAS
         * published by this START, so it must be put back (unlike ifaceMoved,
         * where another writer owns the field). */
        if (sdLoggingRequested) {
            SCPI_ReleaseSdLoggingArm(pSDCardSettings);
        }
        SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
        SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
        /* #1000 class: this was a fixed 139-byte literal with no
          * substitutions, so it was cut identically on every firing. The
          * dropped half explained WHY: the other transport's store would
          * otherwise land on this session. */
        LOG_E("STR:START refused (#847): a config change is in flight on the "
              "other SCPI transport. Retry.");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_StartFailedAfterStop();
    }

    if (inputsGone) {
        if (sdLoggingRequested) {
            SCPI_ReleaseSdLoggingArm(pSDCardSettings);
        }
        SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
        SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
        LOG_E("STR:START refused (#844): every ADC and DIO input was disabled "
              "during start - nothing left to stream");
        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);
        return SCPI_StartFailedAfterStop();
    }

    if (ifaceMoved) {
        /* No SCPI_UnpublishStartInterface here, deliberately: this branch
         * fires BECAUSE another writer owns the field now, so restoring our
         * value would overwrite the choice that caused the refusal. Leaving
         * it is the whole point. */
        if (sdLoggingRequested) {
            SCPI_ReleaseSdLoggingArm(pSDCardSettings);
        }
        /* #1000 class: kept under Logger's 125-byte ceiling. */
        LOG_E("STR:START refused (#844): iface changed mid-start (%d -> %d); "
              "setup stale. Retry.",
              (int)ifaceForStart, (int)ifaceObserved);
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
        return SCPI_StartFailedAfterStop();
    }

    if (mappingMoved) {
        /* Same unwind as capRevoked below: this START published the interface,
         * so it must put it back, and it must never leave a logging file open
         * behind a start that did not happen (#690). */
        if (sdLoggingRequested) {
            SCPI_ReleaseSdLoggingArm(pSDCardSettings);
        }
        SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
        SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
        /* SETTINGS_CONFLICT, not EXECUTION_ERROR: this is the same family as
         * the inputsGone refusal above -- the enabled-channel set is now at
         * odds with the session being armed -- and -200 is overloaded enough
         * on this path (SD not ready, #589 SPI gate, #847) that a distinct
         * code is worth having. The log line is what names WHICH guard fired.
         *
         * Kept under Logger's usable ceiling of 125 -- LOG_MESSAGE_SIZE is
         * 128 and Logger.c clamps at LOG_MESSAGE_SIZE - 3, so the old "127
         * usable" here was wrong by two. The message is 117 chars, so it was
         * never truncated; the CONSTANT was the defect, and a sibling sized
         * against 127 would have reproduced #1000. The identical claim above
         * the #861 refusal was corrected in this branch's previous commit and
         * this twin was missed -- exactly the pattern that commit set out to
         * end. The logger truncates past the ceiling silently. */
        LOG_E("STR:START refused (#846/#1570): channel set or DIO layout "
              "changed during start; mapping and pool are stale. Retry.");
        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);
        return SCPI_StartFailedAfterStop();
    }

    if (capRevoked) {
        /* Mirror the SD aborts immediately above: never leave a logging file
         * open behind a start that did not happen (#690). */
        if (sdLoggingRequested) {
            SCPI_ReleaseSdLoggingArm(pSDCardSettings);
        }
        SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);
        SCPI_UnpublishStartInterface(pRunTimeStreamConfig, ifaceForStart,
                                     ifaceAtDetect, ifaceGenPinned,
                                     ifaceSetsPinned);
        /* #1000 class: this rendered to exactly 125 at ordinary values, i.e.
          * zero margin, and over it for wider ones. */
        LOG_E("STR:START refused (#844): config changed mid-start - %d Hz > "
              "max %u Hz. Re-read CONF:CAP:JSON?",
              (int)freq, (unsigned)revalidatedMax);
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_StartFailedAfterStop();
    }

    Streaming_UpdateState();

    // Update STATus:OPERation condition register
    SCPI_SetOperBits(OPER_MEASURING);
    if (sdLoggingRequested) {
        SCPI_SetOperBits(OPER_SD_LOGGING);
    } else {
        /* STATE, not an assertion: a START publishes what IS true of ITS
         * session, both ways round. Only setting the bit leaves a non-logging
         * session wearing the previous session's OPER_SD_LOGGING whenever
         * something skipped the clear -- and #870 made that reachable, because
         * SCPI_ClearStreamingOperBits declines to clear while a replacement
         * session is live, and it is all-or-nothing across both bits (Qodo).
         * Nothing else repairs bit 10: SCPI_SyncOperSdBit covers the
         * FINALIZING bit, not this one, so the stale value would persist
         * between commands and swallow the next genuine 0->1 SD-logging event.
         *
         * On every ordinary start this is a no-op -- the preceding stop
         * already cleared it -- so it costs nothing and closes the case the
         * conditional clear opened. Same principle as the rest of this
         * change: the session owns its own state. */
        SCPI_ClearOperBits(OPER_SD_LOGGING);
    }
    /* #783: a successful START PROVES the previous session's SD finalise
     * completed -- PrepareStreamingBuffers -> QuiesceAndResetCoherentPool
     * aborts the start unless the manager reaches idle first -- so clear the
     * finalising bit here.
     *
     * Without this the bit latches stale-true across an entire healthy
     * session: its only other clear runs when an OPER query happens to land
     * while the manager is idle, and a logging session sits in WRITE_TO_FILE,
     * never idle. A client that did not poll DURING the drain (one retrying
     * START against -200 does exactly that) would then read bit 11 mid-session
     * for hours and believe the previous stop was still finalising -- the
     * precise misreading this bit exists to prevent. */
    SCPI_ClearOperBits(OPER_SD_FINALIZING);

    return SCPI_RES_OK;
}

/* #860: the shared streaming teardown. Defined next to SCPI_StopStreaming,
 * whose body it is; forward-declared here because the START 0 disable form
 * below is the other spelling of the same stop and must perform the same
 * teardown, not a subset of it. */
static void SCPI_PerformStreamingStop(void);

/* #850 + pre-merge audit: START parses BEFORE it claims.
 *
 * This one does not use SCPI_RunSessionStartClaimed, unlike the other two arm
 * sites, because `SYST:STR:START 0` is the explicit DISABLE form -- a stop.
 * A runner that claims on entry refuses it whenever another session start is
 * in flight, so a stop could be blocked for the length of a 60 s throughput
 * benchmark on the other transport. The claim is therefore taken only once we
 * know this is actually an ARM.
 *
 * A malformed rate (`START abc`) now also fails ahead of the claim, which is a
 * side benefit rather than the goal: a garbage START no longer takes the claim
 * nor reaches Streaming_BuildChannelMapping's shared-state write.
 *
 * ERROR PRECEDENCE MOVED, deliberately. The parse used to run AFTER the power,
 * ADC-pointer and channel-count gates, so `START abc` on an unpowered device
 * reported -200 (not powered); it now reports -104 (malformed). A malformed
 * command is malformed regardless of device state, and the alternative was to
 * leave a stop refusable -- but it IS a behaviour change and the companion
 * test pins both spellings. The claim/release pair stays a single take, one
 * call, one release, so the body's twenty-plus return sites still cannot leak
 * it. */
static scpi_result_t SCPI_StartStreaming(scpi_t * context) {
    /* #861: the FIRST statement of the callback, ahead of the argument parse
     * and the #850 session-start claim, and passed down to the claimed body.
     *
     * Where the pin sits IS the definition of "before this start", so it
     * belongs before anything this command does. Two pre-merge audit rounds
     * moved it here one step at a time: first from the top of the claimed body
     * to ahead of the claim (the claim is the start's first OBSERVABLE effect
     * -- once held, a START on the other transport answers -200), then ahead
     * of the parse (the callback is already executing there, so a stop landing
     * in it is a stop issued while this START is in flight).
     *
     * What remains ahead of it is the gap between the callback's entry and
     * this line, and that one is not a window to be closed -- a preemption
     * there orders the stop before this start did anything at all, which is
     * what "before" means. The complementary hazard, a stop still RUNNING when
     * the arm is reached, is covered by gStreamStopsActive rather than by the
     * pin's position.
     *
     * BOTH READS UNDER ONE CRITICAL SECTION, mirroring the WRITER rather than
     * the other reader. The WIFI:FINd? finder's own pin has the same defect
     * and the same fix is PROPOSED for it -- see #938 and PR #965, which was
     * open and unmerged when this was written, with main's finder carrying no
     * stop pin at all. Do not read this line as the finder being fixed; check
     * that site before relying on it. (Stated in a form that stays true
     * whichever of the two merges first: an earlier draft said the finder fix
     * was "already applied", which was false and would have become a comment
     * on main asserting a race was closed where it was open.) Each load is
     * individually atomic (aligned 32-bit on PIC32MZ; docs/MCU_REFERENCE.md,
     * "Atomicity & Concurrency Rules", first bullet), so the section is not
     * there to make a load atomic -- it is there to make the PAIR describe
     * one instant.
     *
     * As two separate loads several lines apart they did NOT, and that was a
     * WIDER window than the one #965 PROPOSES to close at the finder site
     * (still open and unmerged, per the paragraph above -- this file does not
     * get to call that race closed until #965 lands) -- this fix (#969) is
     * that residual, filed against this site rather than folded into #965's
     * PR. A stop bumps gen and active together at its START,
     * under one critical section
     * (below), and finishes by decrementing active LAST. Let that stop's bump
     * land BEFORE the first load and its completion land BETWEEN the two
     * loads: stopGenPinned then already holds the bumped generation, so the
     * later re-read sees no delta, and stopActivePinned reads the
     * post-decrement zero, so the later re-read sees nothing active. Both
     * signals miss a stop that was RUNNING when this start began, and the arm
     * publishes IsEnabled over it -- silently, which is the exact shape #861
     * exists to eliminate.
     *
     * The tempting refutation (made and overturned on PR #965's own audit,
     * for its twin at the finder site) is that "generation new, active zero"
     * means the stop finished before this start began. It does not: the
     * start's zero point is the FIRST load, and in this interleaving the stop
     * was still active then. The release-last invariant proves only that the
     * stop had finished by the SECOND load, which is a weaker and different
     * claim.
     *
     * Unused on the SYSTem:STReam:START 0 disable path, which returns before
     * the claim -- that path is a stop, and a stop never observes this. */
    uint32_t stopGenPinned;
    bool stopActivePinned;
    taskENTER_CRITICAL();
    stopGenPinned = gStreamStopGen;
    stopActivePinned = (gStreamStopsActive != 0u);
    taskEXIT_CRITICAL();
    int32_t freq = 0;
    scpi_parameter_t freqParam;
    bool freqProvided = SCPI_Parameter(context, &freqParam, FALSE);
    // #674 (Qodo): a token that is PRESENT but unparseable — invalid string data,
    // not a mnemonic (e.g. `SYST:STR:START #`) — makes SCPI_Parameter return FALSE
    // with type SCPI_TOKEN_UNKNOWN, whereas a genuinely ABSENT parameter leaves
    // type SCPI_TOKEN_PROGRAM_MNEMONIC. Distinguish them so invalid-syntax garbage
    // is rejected too, instead of the number-check below only covering mnemonic
    // garbage while non-mnemonic garbage falls through to the stored-rate restart.
    // libscpi already queued -150 for the bad token; add a LOG_E and stop here.
    if (!freqProvided && freqParam.type == SCPI_TOKEN_UNKNOWN) {
        LOG_E("Streaming rejected: invalid frequency argument syntax "
              "(expected an integer Hz, e.g. SYST:STR:START 5000)");
        return SCPI_RES_ERR;
    }
    if (freqProvided) {
        if (!SCPI_ParamIsNumber(&freqParam, FALSE) ||
            !SCPI_ParamToInt32(context, &freqParam, &freq)) {
            LOG_E("Streaming rejected: malformed frequency argument "
                  "(expected an integer Hz, e.g. SYST:STR:START 5000)");
            /* #880: only push if the layer below did NOT already. It used to
             * push unconditionally, which was right while SCPI_ParamToInt32
             * could fail SILENTLY -- but a partly-consumed decimal token now
             * pushes -104 itself, so `SYST:STR:START 1.5` queued -104 TWICE
             * for one bad parameter and filled the 17-entry queue in 9
             * commands. Same guard `SCPI_OptionalParamInt32` already uses
             * (SCPIInterface.h). */
            if (!SCPI_ParamErrorOccurred(context)) {
                SCPI_ErrorPush(context, SCPI_ERROR_DATA_TYPE_ERROR);
            }
            return SCPI_RES_ERR;
        }
    }
    if (freqProvided && freq == 0) {
        /* Frequency = 0 is the explicit DISABLE form: a stop, not an arm.
         *
         * Handled HERE, ahead of the claim, and that placement is the whole
         * point (pre-merge audit). Taking the claim first made this path
         * refusable with -200 while a SYST:STR:THRoughput -- up to 60 s --
         * held the claim on the other transport, which contradicts what this
         * branch has always promised and what the interlock is FOR: #850
         * serialises session STARTS against each other, and a stop is neither.
         *
         * It also now runs ahead of the power and channel-count gates, so it
         * is unconditional in a way it previously was not. That is deliberate:
         * SYSTem:STReam:STOP has no such gates either, and stopping should not
         * depend on the device still being in a state fit to START.
         *
         * #860: it now performs the SAME TEARDOWN as SYSTem:STReam:STOP,
         * because it calls that function's body instead of re-implementing
         * three of its statements. It used to do IsEnabled,
         * Streaming_UpdateState and the USB flush and return OK, leaving SD
         * logging open in WRITE mode and OPER reading MEASURING -- a half-stop
         * reported as success. Both gaps were pre-existing (main's disable
         * branch was those same three statements) and both are closed by the
         * shared body; see SCPI_PerformStreamingStop for what it does and,
         * importantly, what it still does not.
         *
         * Always allowed, including under heap pressure (the user may be
         * trying to stop streaming as a recovery action).
         *
         * "ALLOWED" MEANS NOT REFUSED -- it does not mean the stop is
         * guaranteed to take effect. A stop issued while ANOTHER transport
         * is inside its pre-arm window clears an IsEnabled that is still
         * false, and that start then publishes IsEnabled=true on its way
         * out -- so the caller gets OK and the device streams anyway.
         * SYSTem:STReam:STOP has the identical hole and always has; both
         * predate the #850 claim, which serialises STARTS against each
         * other and never claimed to order a stop against a start. Closing
         * it needs the arm to observe a stop-requested generation, the way
         * it already observes ifaceMoved/cfgChanging -- tracked as #861,
         * because the fix belongs to STOP as much as to this branch
         * (pre-merge audit round 2). Making the two spellings identical does
         * NOT close it; it closes the difference between them. */
        SCPI_PerformStreamingStop();
        return SCPI_RES_OK;
    }

    if (Streaming_BeginSessionStart() != STREAM_START_CLAIM_OK) {
        return SCPI_RefuseSessionStartBusy(context, "SYSTem:STReam:START");
    }
    if (SCPI_RefuseSessionStartIfIperf(context, "SYSTem:STReam:START")) {
        Streaming_EndSessionStart();
        return SCPI_RES_ERR;
    }
    scpi_result_t result = SCPI_StartStreamingClaimed(context, freq,
                                                      freqProvided,
                                                      stopGenPinned,
                                                      stopActivePinned);
    Streaming_EndSessionStart();
    return result;
}

/* #860 / #1650: "is the SD card's armed WRITE a STREAMING LOG, right now?"
 * and its check-and-claim teardown now live ONCE in the SD manager --
 * sd_card_manager_StreamingLogArmed() and
 * sd_card_manager_RequestStreamingLogTeardown(), see sd_card_manager.h -- so
 * the #397 transport auto-stop in streaming.c tears the log down through the
 * same body as both spellings of stop below, rather than a copy. */

/* #860: the complete streaming teardown, shared by BOTH spellings of stop.
 *
 * SYSTem:STReam:STOP and the SYSTem:STReam:START 0 disable form are documented
 * and used as the same operation, and were not. The disable branch performed
 * three of the statements below -- IsEnabled, Streaming_UpdateState, the USB
 * flush -- and returned OK, so it left SD logging open in
 * SD_CARD_MANAGER_MODE_WRITE and OPER still reporting MEASURING. Bench-measured
 * on main: after START 0 the data flow stopped (0 bytes in 2.0 s) while
 * STAT:OPER:COND? still read 16, and only STR:STOP brought it to 0. A client
 * that stops with START 0 and polls the CONDition register -- documented as
 * CURRENT state, not a latch -- concludes the device is acquiring
 * indefinitely, and its next SD command is refused busy because the log file
 * from the previous session was never closed.
 *
 * FACTORED, not copied, and that is the fix rather than an incidental tidy-up:
 * the two spellings drifted apart precisely because the disable branch
 * re-implemented a subset of this. There is now one body, so a teardown step
 * added later cannot reach one spelling and miss the other.
 *
 * This body is SCPI_StopStreaming's with ONE added term -- the
 * sd_card_manager_WriteIsStreamingLog() test on the SD teardown, called out at
 * its own site below. Everything else is byte-identical; only the name and the
 * signature moved. That one term also changes STOP, deliberately and for the
 * better: it is the #851 twin, and without it sharing this body would give
 * START 0 a defect STOP already had (see there).
 *
 * BLOCKING, up to 5 s, but only when a STREAMING LOG is genuinely open. The
 * gate is enable && mode == WRITE && WriteIsStreamingLog() -- the last term
 * because the first two are also true of a running SYST:STOR:SD:BENCHmark,
 * which is not this body's to close. An idle device, a session with no SD
 * logging, or a device busy with a benchmark all skip it entirely, so START 0
 * as a recovery action costs what it always did.
 *
 * NOT claimed, deliberately. A stop must never be refusable because another
 * transport is mid-START (#850) -- see the disable branch's own comment -- and
 * SCPI_StopStreaming has never taken the claim either. Calling this changes
 * what the disable branch DOES, not where it sits relative to the claim.
 *
 * SCOPE. This makes the two spellings identical; it does not make either of
 * them ordered against a concurrent START. A stop issued inside another
 * transport's pre-arm window still clears an IsEnabled that is still false and
 * returns OK while that START publishes true on its way out. That is #861, it
 * is shared by both spellings, and closing it needs the ARM to observe a
 * stop-requested generation the way it already observes ifaceMoved/cfgChanging.
 * What changes here is that START 0 no longer carries that hazard PLUS two of
 * its own.
 *
 * The clear at the end now goes through SCPI_ClearStreamingOperBits, and the
 * encoder resets have moved out of this body entirely (#870). This paragraph
 * previously said the opposite -- that the clear "stays UNCONDITIONAL", because
 * the helper's `IsEnabled || Running` test "would SKIP the clear in exactly the
 * #861 interleaving above, leaving behind the stale bit this ticket is about".
 * That is recorded here rather than deleted because it was the deliberate #860
 * decision and it is WRONG, for a reason worth not re-deriving:
 *
 *   - In #861's interleaving the other transport is in its PRE-ARM window. It
 *     has not published IsEnabled yet (that store is the end of the window, not
 *     the start), and Running is false. So `live` is false and the helper
 *     clears -- byte-identical to the unconditional form, not a skip.
 *   - On the ordinary stop path IsEnabled was just cleared and Streaming_Stop()
 *     (run by Streaming_UpdateState() above) sets Running false synchronously,
 *     so `live` is false there too. Again identical.
 *   - The forms therefore differ in exactly ONE state: a START that has already
 *     published IsEnabled=true while this stop was unwinding. That is #870, and
 *     there the conditional form is the right answer -- clearing would report
 *     "not measuring" over a live stream, which the helper's own comment names
 *     as the worse error.
 *
 * So this is a behaviour change to STOP, as that paragraph said, but it is a
 * strictly-correcting one and it belongs with #870 rather than #861: #861 is
 * about a stop being LOST, this is about a lost stop DAMAGING the session that
 * replaced it. #861 remains open and is not closed by this.
 *
 * NOT extended to SYST:STR:THRoughput / SYST:STR:WIFI:FINd?, which also end a
 * session with a bare IsEnabled = false + Streaming_UpdateState(). Those two
 * are already symmetric: they arm by poking IsEnabled directly and so never
 * set OPER_MEASURING (its only setter is SCPI_StartStreamingClaimed), and they
 * save and restore the SD mode around the run themselves (RestoreSdMode).
 * Routing them through here would clear bits they never set and fight their
 * own restore. Their hazard is the stale channel mapping instead -- #868.
 *
 * #870 does change one thing for them, for the better: the encoder reset they
 * used to get only as a side effect of somebody else's preceding stop is now
 * done by Streaming_Start(), which they DO reach (they arm IsEnabled and then
 * call Streaming_UpdateState()). A THRoughput run that followed a session
 * without an intervening stop previously emitted no header at all. */
static void SCPI_PerformStreamingStop(void) {
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_SD_CARD_SETTINGS);

    /* #861: announce the stop BEFORE performing any of it.
     *
     * First, not last, and the order is the whole point. A START on the other
     * transport re-reads this counter inside the critical section that
     * publishes IsEnabled; a bump that landed after this body's
     * IsEnabled/Streaming_UpdateState work would leave a window in which that
     * arm still sees the pinned value, arms, and the stop we have just
     * performed is lost anyway -- the defect relocated, not closed.
     *
     * Reached from both spellings and only those two: SYSTem:STReam:STOP (and
     * its legacy alias) through SCPI_StopStreaming, and the
     * SYSTem:STReam:START 0 disable branch in SCPI_StartStreaming. START's own
     * teardown of the previous session does NOT come through here, which is
     * what stops a start refusing itself.
     *
     * Bumping unconditionally -- including when nothing is streaming -- is
     * deliberate: "nothing is streaming" is precisely the state a START's
     * pre-arm window presents, so a bump conditioned on a live session would
     * skip the only case this counter exists for.
     *
     * Critical section because ++ is a read-modify-write and both transports
     * can stop concurrently (USB SCPI at priority 7 preempts the WifiTask at
     * 2); a lost bump is a missed refusal. O(1), nothing called inside. */
    taskENTER_CRITICAL();
    gStreamStopGen++;
    gStreamStopsActive++;
    taskEXIT_CRITICAL();

    /* The SD-teardown question is asked TWICE -- here, and again at the act
     * point below -- and the teardown runs only if BOTH say yes. Two pre-merge
     * audit rounds each produced one direction of this, and each single answer
     * is wrong on its own.
     *
     * ASKED HERE, because asking only at the act point loses the answer
     * (Qodo). SYST:STOR:SD:BENCHmark is refused while a stream is live (#854)
     * and arms a PLAIN write, which CLEARS the streaming-log latch
     * (in sd_UpdateSettingsImpl). Clearing IsEnabled and running
     * Streaming_UpdateState() below is exactly what stops that refusal
     * refusing -- so a benchmark on the other transport can arm in the window,
     * and a predicate evaluated only afterwards reads latch=false and skips
     * closing THIS session's log. Here, the session is still live and the
     * benchmark is still refused. Same shape as #851's
     * stoppedSdLoggingSession in SCPI_StartStreamingClaimed.
     *
     * ASKED AGAIN AT THE ACT POINT, because acting only on this snapshot
     * aborts whatever took the WRITE in that same window (codex). The
     * teardown's first statement is mode = NONE, so a stale "yes" cancels the
     * benchmark that was legitimately accepted a microsecond ago -- the very
     * defect this PR exists to stop, re-entered through a narrower door. The
     * fix for one direction was the finding in the other; requiring both is
     * what holds.
     *
     *   early yes, late no   the WRITE is no longer ours -- skip. The log file
     *                        is closed by the new owner's own arm anyway
     *                        (UpdateSettings parks at DEINIT and closes).
     *   early no, late yes   a session that started AFTER ours ended -- not
     *                        ours to close, skip.
     *   both yes             nobody moved; tear down, with the bounded wait.
     *
     * What two yeses still cannot distinguish is a stop racing another
     * transport's START. That is #861, it is shared by both spellings, and it
     * is exactly what main does today on the mode alone -- not a regression
     * introduced here.
     *
     * Each read is one critical section, which is NOT the reflexive "wrap a
     * shared read" the project declines: the predicate is a composite of three
     * independently written fields whose latch half is WRITTEN under a
     * critical section in the SD manager (sd_UpdateSettingsImpl), so
     * reading the set together matches the writer's own discipline.
     * SCPI_StorageSDLoggingSet reads the benchmark's ownership flag the same
     * way for the same reason. O(1) loads, no call that can block. */
    const bool ownedSdLoggingSession =
            sd_card_manager_StreamingLogArmed(pSDCardRuntimeConfig);

    /* ⛔ #1055 r2 ADDED AN OWNERSHIP TOKEN HERE AND r2's AUDIT REFUTED IT.
     *
     * The token was "the stop that observed IsEnabled true owns the summary".
     * That is not the same thing as owning the SD TEARDOWN: WiFi can take the
     * IsEnabled token while USB claims the teardown, so WiFi emitted early and
     * USB -- the one actually waiting for the drain -- owned nothing. Ownership
     * was the wrong axis, so it is gone rather than refined.
     *
     * r3 makes it unnecessary: the counters are snapshot into gSessionRecord
     * at stop and whoever emits consumes that record exactly once, so any
     * terminating caller may emit and none of them can report wiped or
     * half-cleared data. The clear stays a read-modify-write under the lock
     * because two transports can stop concurrently.
     *
     * ⚠ THE r3 RESIDUAL IS NOW CLOSED FOR THE UNFORCED PATHS (#1055 r4+r5).
     * It read: a concurrent stop reaching the emit before this one finishes
     * its SD-idle wait consumes the record first, so discards reported after
     * that point are missing from the printed summary -- and closing it "needs
     * the teardown to signal completion, which is a larger change than this
     * round". r4 added that signal in the form the teardown already offers:
     * the unforced emitter declines while the SD hold is up and
     * sd_card_manager_IsIdle() is false, so no unforced caller -- racing or
     * not -- can consume the record before the drain is done. r5 supplied the
     * missing half, a poll in app_SDCardTask's loop, so the record is still
     * consumed exactly once when the drain finishes after every stop caller
     * has returned.
     *
     * ⚠ r6 CLOSED THE REST, AND THE PARAGRAPH THAT WAS HERE WAS ALREADY STALE
     * WHEN WRITTEN. It said the residual stayed open for
     * Streaming_FlushOwedSessionSummary() on "the paths with no bounded wait
     * and no later poll (the #397 auto-stop, and Streaming_Start()'s
     * backstop)" -- a count of two that was wrong in both directions: the
     * failed-START exit SCPI_StartFailedAfterStop() was a third forcing path,
     * and "no later poll" had stopped being true in the same round, since r5
     * added the poll that reaches all of them.
     *
     * r6 removed that function. The forced paths are gone, except
     * Streaming_Start()'s backstop, which must not wait because it is about to
     * wipe the record -- and it no longer hides that: an early consume prints
     * "SD teardown incomplete". So the ordering is now either correct or
     * LABELLED, on every path, and the undercount is no longer silent
     * anywhere. The bound (STREAMING_SD_HOLD_MAX_MS) is what makes that safe:
     * a manager parked off-idle delays the summary, it cannot withhold it. */
    if (pRunTimeStreamConfig) {
        taskENTER_CRITICAL();
        pRunTimeStreamConfig->IsEnabled = false;
        taskEXIT_CRITICAL();
    }

    /* #1227: let the encoder finish the iteration it is in before the
     * teardown below. Streaming_UpdateState() -> Streaming_Start() zeroes the
     * shared encoder buffer, and a stop running above the Stream task's
     * priority could do that between the encoder building a packet and
     * writing it, which sent the final packet as zeros. The encoder re-checks
     * IsEnabled after raising its in-critical flag, so once it is quiescent it
     * will not start another packet. Bounded, like the START path's identical
     * wait: on timeout the teardown proceeds as it always did, and says so. */
    {
        const TickType_t qStart = xTaskGetTickCount();
        while (!Streaming_TasksAreQuiescent()) {
            if ((xTaskGetTickCount() - qStart) > pdMS_TO_TICKS(200)) {
                LOG_E("Streaming stop: encoder not quiescent after 200 ms - "
                      "tearing down anyway (#1227)");
                break;
            }
            vTaskDelay(1);
        }
    }

    Streaming_UpdateState();

    // Flush any remaining USB CDC data so the host receives all streamed bytes.
    // Without this, data sitting in the circular buffer (waiting for DMA) may
    // not reach the host until the next SCPI command triggers a USB write.
    UsbCdc_FlushWriteBuffer();

    // Close SD card file if logging was enabled
    /* #860 pre-merge audit: BOTH the snapshot taken at the top of this
     * function and a fresh read here must say yes -- see the comment at the
     * snapshot for why one answer alone is wrong in either direction.
     * `sd_card_manager_WriteIsStreamingLog()` is the term that makes sharing
     * this body safe at all. The second read is a check-and-CLAIM: mode = NONE
     * is what takes the write away from whoever holds it, so testing and
     * storing separately would leave the same race one instruction wide.
     *
     * `enable && mode == WRITE` does not mean "a streaming log is open" -- it
     * means "somebody armed the shared WRITE". There are exactly two arms in
     * the tree: SCPI_StartStreamingClaimed()'s SD arm and
     * SYST:STOR:SD:BENCHmark (SCPI_StorageSDBenchmark), and both hold the #829
     * claim only across their arm (#836 / #925), never for the run, so the
     * claim does not tell them apart.
     * So on the mode alone this teardown closes a running benchmark's
     * file: it sets mode to NONE, sd_card_manager_WriteToBuffer then returns 0,
     * and the benchmark stalls to its 10 s drain timeout and reports a
     * truncated result.
     *
     * That is PRE-EXISTING on SYSTem:STReam:STOP, which has always run this
     * body -- and it is the twin site of #851, which added the latch for
     * exactly this distinction and wired it into SCPI_StartStreaming's abort
     * paths (see the comment there) without reaching here. Left alone, #860
     * would hand the same defect to a SECOND spelling, on a command whose
     * whole point is to be a safe recovery action. Both spellings are fixed
     * instead: the latch is set only by the STREAMING arm, so a benchmark's
     * WRITE is no longer mistaken for a session's.
     *
     * IT CAN OVER-NARROW, in one exotic interleaving, and an earlier revision
     * of this comment claimed it could not (audit round 6). Normally the latch
     * is set at the streaming arm, cleared by a PLAIN arm or by a mode -> NONE
     * that goes THROUGH sd_UpdateSettingsImpl's latch block,
     * and #854 keeps a benchmark out for the whole session -- so it is true
     * for the whole of any session this body is called to end. But #854 tests
     * IsEnabled/Running, which START publishes AFTER it arms SD: a benchmark
     * landing inside that window passes the test, arms PLAIN, and clears the
     * latch under a session that then goes live. A later stop reads false and
     * skips the teardown, leaving mode = WRITE and the file open.
     *
     * That session is already broken -- the stream and the benchmark are
     * sharing one file -- and main is not better, it is differently wrong: with
     * no latch term at all, main's stop tears down whichever WRITE it finds,
     * which in that same interleaving is the benchmark's. The one thing main
     * does do is leave mode = NONE, so SD commands work again afterwards. Both
     * are #871, whose ownership interlock is the only thing that distinguishes
     * these cases; the latch cannot, because the benchmark clears it before
     * this body can read it.
     *
     * It CAN be stale-true, though, and an earlier revision of this comment
     * said "cleared only by ... mode -> NONE" without that qualifier, which is
     * a false claim in a comment (audit round 5). The manager sets
     * gpSDCardSettings->mode = NONE DIRECTLY in many places that never reach
     * the clear (grep that assignment in sd_card_manager.c) -- the
     * no-writable-bucket exit in sd_card_manager_ProcessState's OPEN_FILE
     * among them -- so a session that ended by one of those routes leaves the
     * latch set. A stop landing in the two statements between a benchmark's
     * `mode = WRITE` and its UpdateSettingsForPlainWrite() would then see all
     * three terms true and claim the benchmark's write. That window is #871; it
     * exists on main too, whose predicate has no latch term at all and so hits
     * it in EVERY state rather than only the stale one. The latch narrows this,
     * it does not open it. The
     * companion test's part 2 is the guard on that direction: it asserts
     * SYST:STOR:SD:SPACe? answers straight after `START 0` on a logging
     * session, which can only happen if this block still fires. */
    /* #1650: wait for the close whoever claimed it. The #397 auto-stop can
     * claim the log first (it does not wait: it runs on the encoder task);
     * a STOP arriving while that close runs must still wait for it, or it
     * returns at once and the client's next SD command answers busy. */
    const bool claimedHere = ownedSdLoggingSession &&
            sd_card_manager_RequestStreamingLogTeardown(pSDCardRuntimeConfig);
    if (claimedHere || sd_card_manager_StreamingLogClosePending()) {
        // Claimed (mode = NONE) and the close requested (DEINIT -> UNMOUNT ->
        // close), here or by the auto-stop, through one shared call.
        // Wait for SD card manager to drain buffer, close file, and go idle
        {
            int idleWait = 0;
            while (!sd_card_manager_IsIdle() && idleWait < 500) {
                vTaskDelay(pdMS_TO_TICKS(10));
                idleWait++;
            }
            /* BOTH conditions, and neither alone is right.
             *
             * The counter alone over-reports: the loop re-tests IsIdle()
             * first, so at idleWait == 500 a drain landing in the final 10 ms
             * slice exits idle-but-at-the-limit, and calling that a timeout
             * sets bit 11 and latches a phantom 0->1 into the OPER EVENt
             * register while SD is genuinely idle.
             *
             * A fresh IsIdle() check alone ALSO over-reports, in the opposite
             * direction: the loop can exit early and idle, and an unrelated SD
             * operation starting before this line would then read as busy --
             * setting bit 11 and logging "after 5s" for a wait that never
             * expired.
             *
             * The condition being reported is "the bounded wait ran out AND
             * the close is still in flight", so test exactly that. */
            const bool sdStillBusy = (idleWait >= 500) &&
                                     !sd_card_manager_IsIdle();
            if (sdStillBusy) {
                /* #783: do not swallow this. STR:STOP still reports success --
                 * the STREAM did stop, and failing the command would be a lie
                 * about the wrong thing -- but the SD close is genuinely still
                 * in flight, and every SD command until it lands is refused as
                 * "busy". Previously that surfaced only as an error on some
                 * later, unrelated command, which reads as "the card broke"
                 * rather than "the previous stop is still finishing".
                 *
                 * Publish it instead: OPER bit 11 stays set until the manager
                 * reaches idle, so a client can poll STAT:OPER:COND? and know
                 * both that waiting is correct and when it is over.
                 * Bench-measured drains have exceeded 100 s, so a longer
                 * bounded wait here is not the answer.
                 *
                 * Cleared in three places, all meaning "the finalise is done":
                 * SCPI_SyncOperSdBit when the manager is idle, the else branch
                 * below when a later stop drains in time, and STR:START, which
                 * cannot succeed unless the manager reached idle first. */
                SCPI_SetOperBits(OPER_SD_FINALIZING);
                /* Kept under LOG_MESSAGE_SIZE (128) with the longest state
                 * name: the previous wording was 149 chars and lost its own
                 * "Poll STAT:OPER:COND?" advice to truncation. */
                /* "Streaming stop", not "StopStreaming": since #860 the
                 * SYSTem:STReam:START 0 disable form reaches this line too, and
                 * a message naming a command the caller never sent sends the
                 * next reader of SYST:LOG? looking for the wrong one. 122 chars
                 * with the longest state/mode names (CURDRIVE / GETSPACE),
                 * inside LOG_MESSAGE_SIZE (128). */
                LOG_E("[SD] Streaming stop: SD still finalising in state=%s "
                      "mode=%s; OPER bit 11 set until idle. "
                      "Poll STAT:OPER:COND?",
                      sd_card_manager_GetStateName(),
                      sd_card_manager_GetModeName());
            } else {
                SCPI_ClearOperBits(OPER_SD_FINALIZING);
            }
        }
    }

    /* #982: emit the deferred session-end loss summary HERE -- after the
     * SD-idle wait above, so it covers whatever the stop-time SD teardown
     * (UNMOUNT_DISK) reported via Streaming_ReportSdDiscard() while this
     * function was waiting. Streaming_UpdateState() above only SNAPSHOTS the
     * session's counters into the pending record (Streaming_Stop() sets
     * gSessionRecordPending -- an earlier revision of this comment named
     * gSessionSummaryPending, which has never existed since r3 replaced the
     * flag with the record); this is what actually computes and, if
     * warranted, prints it. On a non-SD session the block above is skipped
     * entirely and this is reached immediately -- same effective behaviour as
     * before this fix, one call later.
     *
     * #1055 r5: the timed-out case (sdStillBusy) is NO LONGER an undercount
     * on this path. This call is the UNFORCED emitter, which declines while
     * the SD hold is up and sd_card_manager_IsIdle() is false, and
     * app_SDCardTask's loop polls the same emitter every iteration -- so a
     * teardown that outlives the wait above gets its summary from there,
     * after the drain, instead of a short one from here. Exactly-once is the
     * record's test-and-clear, so the two cannot both print. The
     * "[SD] Streaming stop: SD still finalising" LOG_E and OPER bit 11 above
     * still record that the WAIT timed out, which is a separate fact from
     * whether the summary was complete.
     *
     * #1055 r6: there is no longer a forcing exception to name here. The only
     * caller that does not wait is Streaming_Start()'s backstop, which is
     * about to wipe the record, and it labels an incomplete teardown rather
     * than passing a short summary off as a whole one. */
    /* #1055 r3: unconditional again. The record makes this exactly-once and
     * data-correct whoever calls it, so there is no ownership test left to
     * make -- see the refuted token above. */
    Streaming_EmitSessionSummary();

    /* #870: the encoder resets that used to be here have MOVED to
     * Streaming_Start()'s enabled-session block, next to the test-pattern
     * counter reset.
     *
     * The MEASURED reason is ownership, not the race. This body was the ONLY
     * caller of either reset, so a stop was responsible for the NEXT session's
     * header -- and any path that begins a session without coming through here
     * inherited whatever the last one left behind. SYST:STR:THRoughput and
     * SYST:STR:WIFI:FINd? are exactly those paths (they poke IsEnabled and call
     * Streaming_UpdateState directly), and on 3.7.2 a session following a
     * THRoughput run emitted NO header at all. That is what the companion test
     * asserts, and it needs no race.
     *
     * The ticket's own hazard -- a START arming between Streaming_UpdateState()
     * above and this line, so the reset lands mid-stream -- is closed by the
     * move as well, but it could NOT be reproduced on hardware: both blocking
     * calls in this window interlock the racing START (recorded on #870).
     *
     * #824 (kept, still true): the SD per-file header is NOT cleared on either
     * side -- Streaming_Stop(), which Streaming_UpdateState() above ran,
     * invalidates it and the next session's encoder loop rebuilds it. */

    /* Clear STATus:OPERation -- but only if nothing is streaming, which is what
     * SCPI_ClearStreamingOperBits tests. This was an unconditional
     * SCPI_ClearOperBits; the header comment above records why the argument for
     * keeping it that way does not hold (#870), rather than repeating it here. */
    SCPI_ClearStreamingOperBits(pRunTimeStreamConfig);

    // Sync STATus:QUEStionable condition register (streaming health bits cleared in Streaming_Stop)
    SCPI_SyncQuesBits();

    /* #861: the stop is over -- release the in-flight count LAST, after every
     * statement above, so `gStreamStopsActive != 0` covers the whole body
     * including the SD finalise wait. Paired with the increment at the top;
     * this function has a single exit, so the pair cannot be broken by an
     * early return. */
    taskENTER_CRITICAL();
    if (gStreamStopsActive > 0u) {
        gStreamStopsActive--;
    }
    taskEXIT_CRITICAL();
}

/* Every registered pattern that maps to a bare stop is this and nothing else
 * -- grep the command table for SCPI_StopStreaming to see which; one of them
 * is a legacy alias kept for compatibility and deliberately not spelled out
 * here, so this comment does not put a non-canonical form into new lines.
 * The disable form SYSTem:STReam:START 0 calls the same body from
 * SCPI_StartStreaming. */
/* Upper bound on how long a power-off waits for the SD log to finalise, on top
 * of the stop's own 5 s wait. Long enough for an ordinary close/unmount, short
 * enough that a wedged card cannot hold a battery shutdown hostage. */
#define POWER_DOWN_SD_WAIT_MS 10000u

bool SCPI_StopStreamingForPowerDown(void) {
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    /* Without this the stream kept running in STANDBY with the analog rails
     * off, and the SD log was never closed: its tail was lost on USB power,
     * and on battery the card lost power mid-write. */
    /* Advance the stop generation FIRST, then look at IsEnabled (#1226 audit
     * r2/r3). A START that has not published IsEnabled yet re-checks the
     * generation in the critical section that publishes it and refuses; one
     * that already published is seen below and goes through the ordinary
     * SYST:STReam:STOP teardown. Reading IsEnabled first left a gap between the
     * read and the bump for a START to publish through. A START that pins the
     * generation after this bump sees powerState == STANDBY at its own entry
     * check: every caller publishes STANDBY before calling here.
     *
     * The throughput benchmark's arm checks the generation too (#1226; it
     * used to ignore its pin), and the shared teardown waits for the encoder
     * to finish its iteration before clearing its buffer (#1227).
     *
     * KNOWN RESIDUAL, narrow and shared with SYST:STReam:STOP, not introduced
     * here (#1226 audit r4): the ordinary teardown inherits the
     * Streaming_Start/Streaming_Stop race -- a Streaming_Start preempted
     * between its IsEnabled check and setting Running is skipped by
     * Streaming_Stop (which sees Running == false) and then sets Running with
     * IsEnabled already false. */
    taskENTER_CRITICAL();
    gStreamStopGen++;
    taskEXIT_CRITICAL();
    /* Stop on SD-log ownership too, not just IsEnabled (#1226 audit r6): a
     * session whose IsEnabled is already false can still have its streaming
     * log open in WRITE, and the sub-sector tail is only written by the close
     * this teardown requests. The #397 transport auto-stop was the known way
     * there until #1650 made it request that close itself; this keeps any
     * other route covered. */
    const sd_card_manager_settings_t* pSdCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_SD_CARD_SETTINGS);
    const bool streamingLogOpen = (pSdCfg != NULL) &&
            sd_card_manager_StreamingLogArmed(pSdCfg);
    if ((pRunTimeStreamConfig != NULL && pRunTimeStreamConfig->IsEnabled) ||
        streamingLogOpen) {
        LOG_I("[POWER] stopping stream and closing SD log before power-down");
        SCPI_PerformStreamingStop();
    }
    /* IsEnabled == false proves sampling stopped, not that the log is closed:
     * a stop on another transport clears it first and THEN waits for the SD
     * manager, and a stop whose own wait timed out leaves the close pending.
     * So wait for both, whoever started them (#1226 audit). */
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        bool stopInFlight;
        taskENTER_CRITICAL();
        stopInFlight = (gStreamStopsActive != 0u);
        taskEXIT_CRITICAL();
        if (!stopInFlight && sd_card_manager_IsIdle()) {
            return true;
        }
        if ((xTaskGetTickCount() - start) >= pdMS_TO_TICKS(POWER_DOWN_SD_WAIT_MS)) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static scpi_result_t SCPI_StopStreaming(scpi_t * context) {
    (void)context;
    SCPI_PerformStreamingStop();
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_IsStreaming(scpi_t * context) {
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    SCPI_ResultInt32(context, (int) pRunTimeStreamConfig->IsEnabled);
    return SCPI_RES_OK;
}


static scpi_result_t SCPI_SetStreamFormatClaimed(scpi_t * context);

/* #862: the claim moved ahead of SCPI_ParamInt32.
 *
 * This setter was the PARTIAL case, and it is the reason the fix enumerates
 * more sites than the issue's table lists. Its RANGE check already sat after
 * the claim, so `SYST:STR:FOR 99` mid-stream answered -200 and looked
 * compliant -- but the PARSE sat before it, so `SYST:STR:FOR banana` (or the
 * argument omitted entirely) answered its own -104/-109 and bypassed the
 * guard. Two of the three error exits obeyed the contract and one did not,
 * which no test row using a well-formed out-of-range value can see.
 *
 * Only that one case changes: idle behaviour is identical, and a mid-stream
 * out-of-range value answered -200 before and after. */
static scpi_result_t SCPI_SetStreamFormat(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "SYST:STR:FORmat");
    }
    scpi_result_t result = SCPI_SetStreamFormatClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t SCPI_SetStreamFormatClaimed(scpi_t * context) {
    int param1;

    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    /* #619: reject an encoding change while streaming. The CSV header is sent
     * ONCE per session (csvHeaderSent), but the row layout is chosen from the
     * live Encoding on every row -- so switching mid-session leaves every
     * subsequent row disagreeing with the header the client already parsed.
     *
     * That hazard is worst between the two CSV encodings: both announce
     * themselves as CSV, so a client sees columns silently shift rather than a
     * format change it could detect. It applies to any switch though, so the
     * guard covers all of them.
     *
     * Mirrors SCPI_ADCChanEnableSet's #116 guard, including its IsEnabled ||
     * Running form -- the two flags are set and cleared in separate steps at
     * start/stop, so an && test would leave a window open.
     *
     * #847: enforced by a CLAIM, not a bare read, so a START on the other SCPI
     * transport cannot arm between the guard and the store below and receive
     * the encoding change on a session whose cap was computed for the old one.
     * The claim is taken by the WRAPPER above since #862, which is also what
     * puts the parse above under it. */

    /* #801: reject an unrecognised encoding rather than quietly picking one.
     *
     * This used to fall through to Streaming_Json and return OK, so
     * `SYST:STR:FORmat 99` selected JSON while the caller believed it had
     * selected something else -- and JSON is the byte-heaviest encoding
     * (3.11x CSV per sample at 1 channel, #529) sitting on the least
     * characterised cap, so the silent choice was also the most expensive
     * one. Every sibling setter in this file already rejects out-of-range:
     * SCPI_SetStreamInterface and SCPI_SetTestPattern both push
     * ILLEGAL_PARAMETER_VALUE, and this was the odd one out.
     *
     * A range check rather than a switch because eStreamingEncoding is
     * contiguous, and because the case that matters is a client sending a
     * value THIS firmware does not know yet -- a range check stays correct
     * when a fifth encoding is appended, where an enumerated list has to be
     * remembered.
     *
     * Bounded by the enum's own COUNT rather than by naming the highest
     * encoding here, so adding one does not leave a second place to update
     * (Qodo). */
    scpi_result_t result = SCPI_RES_OK;
    if (param1 < (int)Streaming_ProtoBuffer
            || param1 >= (int)Streaming_Encoding_COUNT) {
        LOG_E("Stream format %d is not a known encoding (0=PB, 1=JSON, "
              "2=CSV, 3=CsvCompact)", param1);
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        result = SCPI_RES_ERR;
    } else {
        /* Assigned only after the range check, so a rejected set cannot leave
         * the encoding half-changed: FORmat? still reports what it reported
         * before. */
        pRunTimeStreamConfig->Encoding = (StreamingEncoding)param1;
    }

    /* #847: single release, reached by every outcome -- it lives in the
     * wrapper since #862, which extends that property to the parse failure
     * above as well. Structured this way rather than a release before each
     * `return` so a later edit cannot add a path that leaks the claim. */
    return result;
}

static scpi_result_t SCPI_GetStreamFormat(scpi_t * context) {
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    SCPI_ResultInt32(context, (int) pRunTimeStreamConfig->Encoding);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetDataPrecisionClaimed(scpi_t * context);

/* #862: the claim is the first statement, ahead of SCPI_ParamInt32, so
 * `CONF:VOLT:PREC 11` mid-stream answers -200 rather than -222 -- see the
 * ordering contract on SCPI_RejectCfgClaim (SCPIInterface.h). Its LOAD twin
 * below already behaved this way, because it takes no argument at all. */
static scpi_result_t SCPI_SetDataPrecision(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:VOLTage:PRECision");
    }
    scpi_result_t result = SCPI_SetDataPrecisionClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t SCPI_SetDataPrecisionClaimed(scpi_t * context) {
    int32_t param1;
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (param1 < 0 || param1 > 10) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    /* #832: reject while streaming, mirroring the CONF:ADC:CHANnel (#116) and
     * CONF:ADC:USECal (#158/#270) guards, and for the same reason: the session
     * cap is computed at START and precision is an INPUT to it. csv_Encode
     * reads VoltagePrecision live per buffer, so raising it mid-session would
     * make the encoder do more work per sample than the admitted rate was
     * checked against -- silently, since nothing recomputes the cap. Concretely
     * a 1xT1 CSV session admitted at 15263 Hz (precision <= 4) could be pushed
     * to precision 10, whose cap for the same config is 10589.
     *
     * Rejecting is right rather than re-capping: the cap is a hard limit at
     * START (#524), there is no mechanism to lower an already-running session,
     * and silently changing the rate under a client is what #524 removed.
     *
     * #847: the guard is a claim rather than a bare read of the two flags --
     * the store below must not be able to land on a session a concurrent START
     * armed in between, which is precisely the cap input it exists to pin. It
     * is taken by the WRAPPER above (#862), not here. */
    pRunTimeStreamConfig->VoltagePrecision = (uint8_t)param1;
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetDataPrecision(scpi_t * context) {
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    SCPI_ResultInt32(context, (int)pRunTimeStreamConfig->VoltagePrecision);
    return SCPI_RES_OK;
}

/* #1153: daqifi_settings_Update() callback shared by SCPI_SaveDataPrecision
 * and SCPI_SaveDeviceName below -- both have the identical shape (fall
 * back to factory defaults on a failed load, then always save; the field
 * each actually persists is auto-captured by SaveToNvm itself, not set
 * here). */
static DaqifiSettingsUpdateDecision LoadOrDefaultTopLevelThenSaveFn(
        DaqifiSettings* settings, bool loaded, void* context) {
    (void)context;
    if (!loaded) {
        daqifi_settings_LoadFactoryDeafult(DaqifiSettings_TopLevelSettings, settings);
    }
    return DAQIFI_SETTINGS_UPDATE_SAVE;
}

static scpi_result_t SCPI_SaveDataPrecision(scpi_t * context) {
    DaqifiSettings settings;
    // SaveToNvm captures current precision from runtime config
    // automatically. #1153: load + save as one locked sequence.
    if (!daqifi_settings_Update(DaqifiSettings_TopLevelSettings, &settings,
            LoadOrDefaultTopLevelThenSaveFn, NULL)) {
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_LoadDataPrecision(scpi_t * context) {
    DaqifiSettings settings;
    /* #832: the SAME guard as SCPI_SetDataPrecision, for the same reason —
     * this is the other way the live VoltagePrecision moves. Guarding only the
     * setter left LOAD as an unguarded twin: `CONF:VOLT:PREC 10` +
     * `CONF:VOLT:SAVE` while idle, then `CONF:VOLT:LOAD` mid-session, reaches
     * precision 10 on a stream admitted under the precision-4 cap. */
    /* #847: as a claim, held across the NVM read below -- which cannot run in
     * a critical section, so the test and the store could not otherwise be
     * made atomic with respect to a concurrent START.
     *
     * One fetch of the streaming config, used for the store below. The
     * pre-#847 code fetched it twice and NULL-checked the second, and the
     * check was dead -- but for a narrower reason than the usual shorthand:
     * BoardRunTimeConfig_Get returns NULL on its `NUM_OF_ELEMENTS`/`default`
     * arm (BoardRuntimeConfig.c:62-64), and non-NULL for every other
     * eBoardRunTimeParameter. Called with a named constant, as here, the NULL
     * arm is unreachable. Also: the SAME pointer is dereferenced above, so a
     * check placed after that would guard nothing anyway (Qodo, citing
     * PR #752). */
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONFigure:VOLTage:LOAD");
    }
    memset(&settings, 0, sizeof(DaqifiSettings));
    scpi_result_t result = SCPI_RES_OK;
    if (!daqifi_settings_LoadFromNvm(DaqifiSettings_TopLevelSettings, &settings)) {
        result = SCPI_RES_ERR;
    } else {
        uint8_t savedPrec = settings.settings.topLevelSettings.voltagePrecision;
        if (savedPrec <= 10) {
            pRunTimeStreamConfig->VoltagePrecision = savedPrec;
        }
    }
    /* Single release covering both outcomes (see SCPI_SetStreamFormat). */
    Streaming_EndConfigChange();
    return result;
}

// #14: user-definable device friendly name (emitted in the PB/JSON info
// message). Runtime cache lives in daqifi_settings; persisted into the
// TopLevelSettings NVM blob (same page as voltagePrecision) via
// SYSTem:DEVice:NAME:SAVE.
static scpi_result_t SCPI_SetDeviceName(scpi_t * context) {
    char nameBuf[FRIENDLY_DEVICE_NAME_SIZE];
    size_t nameLen = 0;
    // maxLen excludes the NUL terminator so SCPI_ParamCopyText's write at
    // index nameLen stays inside nameBuf.
    // #888: no second SCPI_ErrorPush here -- `SYST:DEVice:NAME BANANA` (an
    // unquoted name) reported -104 and then a spurious -109 "Missing
    // parameter". Same SCPI_ParamCopyText always-queues argument as the iperf2
    // client-arg parser above.
    if (!SCPI_ParamCopyText(context, nameBuf, sizeof(nameBuf), &nameLen,
            TRUE)) {
        return SCPI_RES_ERR;
    }
    // #625: reject control chars, non-ASCII, and the JSON-structural
    // characters '"' / '\\' — an unescaped name in the JSON info message
    // ("friendlyName":"%s") would otherwise emit malformed JSON. Rejecting
    // at the setter keeps every downstream encoder safe without per-encoder
    // escaping, and the cache/NVM never hold an unsafe name.
    if (!daqifi_settings_FriendlyNameIsValid(nameBuf)) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    daqifi_settings_SetFriendlyName(nameBuf);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetDeviceName(scpi_t * context) {
    SCPI_ResultText(context, daqifi_settings_GetFriendlyName());
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SaveDeviceName(scpi_t * context) {
    DaqifiSettings settings;
    // SaveToNvm captures the current friendly name from the runtime cache
    // automatically (same pattern as voltagePrecision). #1153: load + save
    // as one locked sequence (LoadOrDefaultTopLevelThenSaveFn, above).
    if (!daqifi_settings_Update(DaqifiSettings_TopLevelSettings, &settings,
            LoadOrDefaultTopLevelThenSaveFn, NULL)) {
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_LoadDeviceName(scpi_t * context) {
    DaqifiSettings settings;
    memset(&settings, 0, sizeof(DaqifiSettings));
    if (!daqifi_settings_LoadFromNvm(DaqifiSettings_TopLevelSettings,
            &settings)) {
        return SCPI_RES_ERR;
    }
    daqifi_settings_SetFriendlyName(
            settings.settings.topLevelSettings.friendlyDeviceName);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetStreamInterface(scpi_t * context) {
    int param1;
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    // Validate interface value: 0=USB, 1=WiFi, 2=SD, 3=All
    if (param1 < 0 || param1 > 3) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    sd_card_manager_settings_t* pSDCardSettings =
        BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    /* #759: test the card's state and publish the selection in ONE atomic
     * step. Checked separately, the SD-enabled test below and the store at the
     * end are ~20 lines apart, and an SD disable can land between them --
     * either SYST:STOR:SD:ENAble 0 from the other SCPI transport, or the SD
     * task's own auto-disable on a mount failure. The release helper those
     * paths call cannot see a selection that has passed its check but not yet
     * been stored, so the store lands afterwards and recreates exactly the
     * ActiveInterface = SD, SD disabled pairing this refusal exists to
     * prevent -- the #759 strand, through the one door the helper cannot
     * watch.
     *
     * Both operands are 32-bit and individually atomic on PIC32MZ; it is the
     * read-decide-write across two objects that is not.
     *
     * Logging and the SCPI error stay OUTSIDE the section. */
    bool rejectSdNotEnabled = false;
    bool rejectWifiDuringSdWrite = false;
    bool rejectStreaming = false;

    taskENTER_CRITICAL();
    if (pRunTimeStreamConfig->IsEnabled || pRunTimeStreamConfig->Running) {
        /* #844: ActiveInterface is a CAP INPUT -- Streaming_ComputeMaxFreqForConfig
         * selects the whole transport term from it -- and it was the one such
         * input with no stream-state guard at all. Without this, a running
         * session could be redirected mid-flight (SYST:STR:INT 1 on a 15 kHz
         * USB PB stream re-points it at WiFi, whose 1-channel PB cap is far
         * lower) with buffers still partitioned for the old interface: the cap
         * that admitted the session no longer describes where its bytes go.
         *
         * Inside the SAME critical section as the test-and-publish below, so
         * the refusal cannot itself race the store it guards. */
        rejectStreaming = true;
    } else if ((param1 == StreamingInterface_SD ||
         param1 == StreamingInterface_UsbAndSd) && !pSDCardSettings->enable) {
        // Cannot stream to a card that is not enabled.
        rejectSdNotEnabled = true;
    } else if (param1 == StreamingInterface_WiFi &&
               pSDCardSettings->enable &&
               pSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {
        /* WiFi+SD SPI conflict: only a risk when switching explicitly to
         * WiFi while SD is actively writing. Interface_All is USB+SD now
         * (no WiFi), so no check needed for All. */
        rejectWifiDuringSdWrite = true;
    } else {
        /* Bump ONLY on a real change. Counting a redundant write (SYST:STR:INT
         * set to the value it already has -- clients do this routinely) would
         * make START's arm-time check conclude the interface moved and refuse
         * a perfectly good start. ABA detection is unaffected: A->B->A is two
         * REAL changes and still bumps twice (Qodo). */
        StreamingInterface newIface = (StreamingInterface) param1;
        if (pRunTimeStreamConfig->ActiveInterface != newIface) {
            pRunTimeStreamConfig->ActiveInterface = newIface;
            gStreamIfaceGen++;      /* #844: see the counter's declaration */
        }
        /* #848: counts the ACCEPTANCE, not the change -- a redundant set is
         * still the user expressing a selection, and START's rollback must
         * not undo it. Same critical section, so the RMW is safe. */
        gStreamIfaceSetCount++;
        gStreamIfaceLastSet = newIface;
        gStreamIfaceAdopted = false;    /* #1536: now the user's choice, even
                                         * if it names the same value */
    }
    taskEXIT_CRITICAL();

    if (rejectStreaming) {
        LOG_E("Stream interface change rejected: streaming is active "
              "(stop streaming first)");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    if (rejectSdNotEnabled) {
        LOG_E("Cannot set SD/USB+SD interface - SD card not enabled. Use SYSTem:STORage:SD:ENAble 1");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    if (rejectWifiDuringSdWrite) {
        LOG_E("Cannot switch to WiFi while SD streaming is active (SPI bus conflict). Stop streaming first.");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetStreamInterface(scpi_t * context) {
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    SCPI_ResultInt32(context, (int) pRunTimeStreamConfig->ActiveInterface);
    return SCPI_RES_OK;
}

/* #1007: the stored streaming rate has a setter (SYSTem:STReam:START <freq>)
 * and no getter, so a client that changes it for one test cannot read the
 * prior value back to restore it. This is the first query exposed for it.
 * Returns the CURRENT stored rate. That is normally the last value START
 * published -- never revoked by STOP (deliberately out of scope, #1007) --
 * so before any START has ever run this reads the boot default, 1 Hz
 * (COMMON_STREAMING_RUNTIME_DEFAULTS, CommonRuntimeDefaults.h: "the only
 * rate legal in EVERY config").
 *
 * "CURRENT", not "last STARTed", because TWO callers borrow this field and
 * put it back, and a read landing inside either window sees the borrowed
 * value (pre-merge audit, #1014):
 *   - SYSTem:STReam:THRoughput pokes it at :2481 and restores at :2518 /
 *     :2560, with a vTaskDelay of up to 60 s (its duration argument) in
 *     between.
 *   - the WiFi finder pokes it at :2794 and restores at :3159.
 * Neither is reachable from the same transport that is blocked running it,
 * but SCPI over TCP is dispatched on app_WifiTask while USB SCPI runs on
 * its own task, so a cross-transport query DOES land in the window.
 * StreamFreq_Get's critical section gives atomicity, not ownership: it
 * cannot tell a borrowed value from the stored one.
 *
 * Consequence for the snapshot/restore use #1007 exists for: a client that
 * snapshots DURING a benchmark captures the benchmark's rate and, on
 * restore, writes it back as the device's setting -- silently, since
 * nothing here can detect it. Snapshot before starting a benchmark, not
 * during one. Making the getter refuse or flag benchmark-owned state would
 * mean giving this field real ownership semantics, which is #977's
 * territory (the session-start and config-change claims do not interlock)
 * and is deliberately not attempted in a getter this small.
 *
 * Reuses StreamFreq_Get() (above, ~line 2253) rather than re-deriving its
 * critical section: that helper already exists for exactly this field, and
 * SCPI_StartStreaming's no-arg-START path / WIFI:FINd? / SYST:STR:THRoughput
 * all go through it for their own save/restore. Frequency is uint64_t; the
 * critical section inside StreamFreq_Get is required per CLAUDE.md (64-bit
 * reads on PIC32MZ are not atomic and need one against a concurrent
 * SCPI-task writer).
 *
 * SCPI_ResultUInt64, not Int32 + a clamp: this getter's whole purpose is a
 * faithful read-back for snapshot/restore, and a clamp that silently
 * reported INT32_MAX in place of an out-of-range stored value would defeat
 * that (opus pre-merge review, #1007) -- unlike the no-arg-START internal
 * read, which clamps because it is about to retry the value as a bounded
 * int32 frequency argument, not report it verbatim. */
static scpi_result_t SCPI_GetStreamRate(scpi_t * context) {
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    SCPI_ResultUInt64(context, StreamFreq_Get(pRunTimeStreamConfig));
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetEcho(scpi_t * context) {
    microrl_t* console;
    console = SCPI_GetMicroRLClient(context);
    SCPI_ResultInt32(context, (int) console->echoOn);
    return SCPI_RES_OK;
}

/* SYSTem:IDENtify <0|1>: flash both LEDs (~1 s fast flash, ~1 s off,
 * repeating) so an operator can see which board a host is talking to. */
static scpi_result_t SCPI_SetIdentify(scpi_t * context) {
    int param1;
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (param1 < 0 || param1 > 1) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    UI_SetIdentify(param1 == 1);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetIdentify(scpi_t * context) {
    SCPI_ResultInt32(context, UI_GetIdentify() ? 1 : 0);
    return SCPI_RES_OK;
}

/* fw#1635: the row is STREAM_OK so a client can send `SYSTem:ECHO -1` to a
 * board that is still recording, but only -1 (echo and prompt off) is safe
 * mid-session. With 0 or 1, microrl writes the "DAQIFI> " prompt and every
 * echoed keystroke straight into the transport's ring (terminal_print_line ->
 * microrl_echo -> UsbCdc_WriteToBuffer), past the #1403 framing gate, so on the
 * transport carrying a stream they land inside it. Every other value is
 * therefore gated here exactly as an untagged row is in SCPI_DispatchEnter:
 * refused with -221 while a session is live, otherwise counted in flight until
 * it returns, so a START cannot arm underneath it. */
static scpi_result_t SCPI_SetEcho(scpi_t * context) {
    int param1;
    bool counted = false;
    scpi_result_t result = SCPI_RES_ERR;
    const lex_state_t * const lex = &context->param_list.lex_state;
    const size_t len = (lex->len > 0) ? (size_t)lex->len : 0u;

    /* Decided on the program data as sent, BEFORE it is parsed, exactly like
     * the gate's POW:STAT 0 exemption (SCPI_GateProgramDataIsMinusOne,
     * SCPIGateValue.h): anything but a plain -1 -- another value, an
     * out-of-range one, a bad or missing parameter -- meets the gate, so
     * mid-session it gets -221 as the untagged row did, never -200. */
    if (!SCPI_GateProgramDataIsMinusOne(lex->buffer, len)) {
        if (!Streaming_TryEnterGatedCommand()) {
            SCPI_RefuseMidStream(context);
            return SCPI_RES_ERR;
        }
        counted = true;
    }
    if (SCPI_ParamInt32(context, &param1, TRUE) &&
            (param1 >= -1) && (param1 <= 1)) {
        microrl_t * const console = SCPI_GetMicroRLClient(context);
        if (console != NULL) {
            microrl_set_echo(console, param1);
            result = SCPI_RES_OK;
        }
    }
    if (counted) {
        Streaming_ExitGatedCommand();
    }
    return result;
}
//
//static scpi_result_t SCPI_NVMRead(scpi_t * context)
//{
//    int param1;
//    if (!SCPI_ParamInt32(context, &param1, TRUE))
//    {
//        return SCPI_RES_ERR;
//    }
//    SCPI_ResultUInt32Base(context, ReadfromAddr((uint32_t)param1), 16);
//    return SCPI_RES_OK;
//}
//
//static scpi_result_t SCPI_NVMWrite(scpi_t * context)
//{
//    uint32_t param1, param2;
//    bool status = false;
//    if (!SCPI_ParamUInt32(context, &param1, TRUE))
//    {
//        return SCPI_RES_ERR;
//    }
//    if (!SCPI_ParamUInt32(context, &param2, TRUE))
//    {
//        return SCPI_RES_ERR;
//    }
//    status = WriteWordtoAddr(param1, param2);
//    if (status)
//    {
//        return SCPI_RES_OK;
//    }else
//    {
//        return SCPI_RES_ERR;
//    }
//}
//
//static scpi_result_t SCPI_NVMErasePage(scpi_t * context)
//{
//    uint32_t param1;
//    bool status = false;
//    if (!SCPI_ParamUInt32(context, &param1, TRUE))
//    {
//        return SCPI_RES_ERR;
//    }
//    
//    status = ErasePage(param1);
//    if (status)
//    {
//        return SCPI_RES_OK;
//    }else
//    {
//        return SCPI_RES_ERR;
//    }
//}
//
//

scpi_result_t SCPI_ForceBootloader(scpi_t * context) {
    force_bootloader_flag = FORCE_BOOTLOADER_FLAG_VALUE; // magic force boot value!

    vTaskDelay(10); // Be sure all operations are finished

    RCON_SoftwareReset();
    return SCPI_RES_ERR; // If we get here, the reset didn't work
}

scpi_result_t SCPI_UsbSetTransparentMode(scpi_t * context) {
    int param1;
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (param1 == 0) {
        UsbCdc_SetTransparentMode(false);
    } else {
        UsbCdc_SetTransparentMode(true);
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_GetSerialNumber(scpi_t * context) {
    tBoardConfig * pBoardConfig = BoardConfig_Get(
            BOARDCONFIG_ALL_CONFIG,
            0);

    // Return in standard SCPI hexadecimal format with #H prefix
    SCPI_ResultUInt64Base(context, pBoardConfig->boardSerialNumber, 16);
    
    return SCPI_RES_OK;
}

#if HOOK_FORCE_5V5()
scpi_result_t SCPI_Force5v5PowerStateSet(scpi_t * context) {
    tBoardRuntimeConfig * pBoardRuntimeConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_ALL_CONFIG);

    tPowerData * pPowerData = BoardData_Get(
            BOARDDATA_POWER_DATA,
            0);

    uint32_t param1;

    if (!SCPI_ParamUInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (pPowerData->powerState != POWERED_UP) {
        return SCPI_RES_ERR;
    }
    if (param1)
        pBoardRuntimeConfig->PowerWriteVars.EN_5_10V_Val = 1;
    else
        pBoardRuntimeConfig->PowerWriteVars.EN_5_10V_Val = 0;
    Power_Write();
    return SCPI_RES_OK;
}
#endif

//scpi_result_t SCPI_GetFreeRtosStats(scpi_t * context)
//{
//    char* pcWriteBuffer;
//    int len;
//    
//    pcWriteBuffer = pvPortMalloc(1000);
//    
//    if(pcWriteBuffer!=NULL){
//        // generate run-time stats string into the buffer
//        vTaskGetRunTimeStats(pcWriteBuffer);
//        
//        len = strlen(pcWriteBuffer);
//        if (len > 0){
//            context->interface->write(context, pcWriteBuffer,len);
//        }
//        
//        vPortFree(pcWriteBuffer);
//    }
//    return SCPI_RES_OK;
//}

/* #995: total time SCPI_GetCommandHistory may spend writing while it holds the
 * shared SCPI response buffer (gScpiRespMutex, #347). Generous on purpose: the
 * whole reply is at most 19 + SCPI_CMD_HISTORY_SIZE(10) x
 * (SCPI_CMD_MAX_LENGTH(128) + 6) ~= 1.4 KB against a 16 KB USB / 14 KB WiFi
 * circular buffer, so on any host that is reading at all this never fires.
 * It is a backstop for the one case the short-write latch below cannot see. */
#define SCPI_CMDHISTORY_WRITE_BUDGET_MS  2000U

/* #995: self-gating transport write for SCPI_GetCommandHistory.
 *
 * SCPI_GetCommandHistory emits its reply as up to 1 + cmdHistoryCount (<= 11)
 * separate context->interface->write() calls while holding gScpiRespMutex: it
 * formats each line into the shared response buffer, so it cannot let go of
 * the buffer between formatting a line and writing it (a peer callback granted
 * the mutex in that window would snprintf over the bytes this function is
 * about to hand to the transport).
 *
 * Both transports route write() through SCPI_WriteWithRetry, bounded per call
 * at SCPI_WRITE_MAX_RETRIES(200) x SCPI_WRITE_RETRY_DELAY_MS(5) ~ 1 s. With
 * every return value discarded, a host that stopped reading made EVERY one of
 * those 11 calls burn its own full ~1 s budget -- ~11 s of held mutex, blocking
 * every other SCPI callback on BOTH transports for the same ~11 s.
 *
 * TWO guards, because neither alone bounds the hold:
 *   (1) short write -> latch. SCPI_WriteWithRetry has no resend path, so a
 *       short write has already DROPPED those bytes; the reply is truncated at
 *       that line and the remaining ~10 s buy nothing. Once the transport
 *       buffer is full it stays full while the host is stalled.
 *   (2) cumulative deadline. Guard (1) never fires for a transport draining at
 *       exactly the trickle rate that lets each write finish just inside its
 *       own ~1 s budget -- all 11 would still run, at ~1 s apiece. Sampling
 *       one startTick and checking it before each write bounds the hold at
 *       BUDGET + one write budget (~3 s) regardless of drain pattern.
 *
 * Gating lives INSIDE the helper rather than at the call sites so the change is
 * a mechanical substitution: no early returns, no gotos, and no way to skip the
 * single SCPI_ResponseBuf_Give() on the way out.
 *
 * Deliberately does NOT push a SCPI error itself. SCPI_ErrorPush routes through
 * SCPI_ErrorEmit -> interface->error -> ANOTHER retry-bounded interface->write
 * (SCPI_USB_Error / SCPI_TCP_Error), so pushing from here would add ~1 s to the
 * hold this exists to shrink. The caller returns SCPI_RES_ERR instead and
 * libscpi's processCommand (parser.c) pushes SCPI_ERROR_EXECUTION_ERROR after
 * the callback -- and therefore after the Give.
 *
 * @param context   libscpi context (supplies the transport write fn)
 * @param ok        in/out latch; false on entry short-circuits the write, and
 *                  is cleared here on the first incomplete or over-budget write
 * @param startTick tick sampled once by the caller right after the take
 * @param data      bytes to write
 * @param len       number of bytes
 */
static void CmdHistoryWrite(scpi_t * context, bool * ok, TickType_t startTick,
                            const char * data, size_t len) {
    if (!*ok) {
        return;
    }
    /* Unsigned tick subtraction: correct across the 32-bit xTaskGetTickCount
     * wrap (~49.7 days at configTICK_RATE_HZ 1000). Same idiom as SCPI_Reset
     * and SCPI_SetPowerState above (both use this exact subtraction form). */
    if ((TickType_t)(xTaskGetTickCount() - startTick) >=
            pdMS_TO_TICKS(SCPI_CMDHISTORY_WRITE_BUDGET_MS)) {
        *ok = false;
        LOG_E("SYST:LOG:CMDH?: transport write budget (%u ms) exhausted "
              "(host not reading) - reply truncated",
              (unsigned)SCPI_CMDHISTORY_WRITE_BUDGET_MS);
        return;
    }
    size_t written = context->interface->write(context, data, len);
    if (written != len) {
        *ok = false;
        LOG_E("SYST:LOG:CMDH?: transport write dropped %u of %u bytes "
              "(host not reading) - reply truncated",
              (unsigned)(len - written), (unsigned)len);
    }
}

static scpi_result_t SCPI_GetCommandHistory(scpi_t * context) {
    UsbCdcData_t* usbSettings = UsbCdc_GetSettings();

    if (usbSettings->cmdHistoryCount == 0) {
        SCPI_ResultCharacters(context, "No command history", 18);
        return SCPI_RES_OK;
    }

    // #347: shared SCPI response scratch buffer (was stack-local char[256]).
    char* buffer = (char*)SCPI_ResponseBuf_Take();
    if (buffer == NULL) {
        return SCPI_RES_ERR;
    }

    // #995: every write below goes through CmdHistoryWrite, which latches this
    // false on the first incomplete or over-budget write and turns the rest
    // into no-ops. startTick is sampled HERE, after the take, so the budget
    // covers only the writes -- time spent blocked on the mutex is not this
    // call's to spend.
    bool writeOk = true;
    TickType_t startTick = xTaskGetTickCount();

    // Calculate starting position in circular buffer
    int startIdx = (usbSettings->cmdHistoryHead - usbSettings->cmdHistoryCount + SCPI_CMD_HISTORY_SIZE) % SCPI_CMD_HISTORY_SIZE;

    // Send header — guard against snprintf encoding errors (< 0) and
    // clamp to buffer size if the output would otherwise be truncated.
    int len = snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "Last %d commands:\r\n", usbSettings->cmdHistoryCount);
    if (len > 0) {
        size_t wlen = ((size_t)len < SCPI_RESPONSE_BUF_SIZE)
                      ? (size_t)len : (SCPI_RESPONSE_BUF_SIZE - 1);
        CmdHistoryWrite(context, &writeOk, startTick, buffer, wlen);
    }

    // Send command history
    for (int i = 0; i < usbSettings->cmdHistoryCount; i++) {
        int idx = (startIdx + i) % SCPI_CMD_HISTORY_SIZE;
        len = snprintf(buffer, SCPI_RESPONSE_BUF_SIZE, "%d: %s\r\n",
                      usbSettings->cmdHistoryCount - i,
                      usbSettings->cmdHistory[idx]);
        if (len > 0) {
            size_t wlen = ((size_t)len < SCPI_RESPONSE_BUF_SIZE)
                          ? (size_t)len : (SCPI_RESPONSE_BUF_SIZE - 1);
            CmdHistoryWrite(context, &writeOk, startTick, buffer, wlen);
        }
    }

    SCPI_ResponseBuf_Give();
    return SCPI_ShortReplyResult(context, writeOk);
}

// =============================================================================
// Dynamic Memory Configuration SCPI Callbacks
//
// All setters reject changes while streaming is active (SCPI_ERROR_EXECUTION_ERROR).
// Settings take effect at next StartStreamData. Runtime-only (not NVM-persisted,
// reset on reboot to safe defaults).
//
// Bounds:
//   SD buffer:     4096 - 131072 bytes (STREAMING_SD_CIRCULAR_MAX, #1631), multiple of 512
//   WiFi buffer:   1400 - 65536 bytes (min = SOCKET_BUFFER_MAX_LENGTH)
//   USB buffer:    4096 - 65536 bytes (min = USBCDC_WBUFFER_SIZE)
//   Sample pool:   0 (auto = DEFAULT_AIN_SAMPLE_COUNT), or 100 - MAX_AIN_SAMPLE_COUNT (10000)
// =============================================================================

/* --- #857: the SYST:MEM:* stream-state guard ------------------------------
 *
 * This family had BOTH defects #847 found in the cap-input setters, and one of
 * them with a worse payload.
 *
 * 1. The old guard tested `IsEnabled && Running`. Those two flags are set in
 *    separate steps at stream start (SCPI_StartStreaming publishes IsEnabled,
 *    then Streaming_UpdateState flips Running) and cleared in turn at stop, so
 *    an && test reads FALSE for the whole interval between them -- it refuses
 *    only the fully-established middle of a session and admits both ends. Every
 *    other stream-state guard in the tree says `IsEnabled || Running` and says
 *    why (#116, #619, #832, OBDiag, SAMC); this was the second holdout after
 *    the one PR #845 fixed. Streaming_BeginConfigChange performs the || form,
 *    so the fix here is to stop hand-rolling the test at all.
 *
 * 2. Test-then-store: the guard read the flags, then the body parsed, validated
 *    and stored, and a SYST:STR:START on the OTHER SCPI transport (USB SCPI is
 *    priority 7, WiFi SCPI priority 2) could arm in between -- the #847 window,
 *    reached through a different family. The claim closes it in both directions:
 *    the test and the take share one critical section here, and all three sites
 *    that publish IsEnabled refuse to arm while the claim is held.
 *
 * WHY THIS FAMILY IS WORSE THAN A LATE SCALAR STORE. SYST:MEM:AUTO and
 * SYST:MEM:RESet do not merely store a number. AUTO memsets the whole
 * MemoryConfig and calls PrepareStreamingBuffers, which re-partitions the
 * streaming buffer pool and swaps the sample-pool pointers
 * (StreamingBufferPool_Partition -> AInSampleList_InitializeExternal). Landing
 * that on a session armed inside the window re-carves the memory the deferred
 * task and the encoder are actively using.
 *
 * PrepareStreamingBuffers also CALLS vTaskDelay, which is exactly why the claim
 * is a flag rather than a critical section -- the whole body can hold it at task
 * priority. Note the justification is that it yields AT ALL, not that it is slow:
 * its two vTaskDelay(1) loops are bounded at 1000 ms and 100 ms and
 * SCPI_QuiesceAndResetCoherentPool has a third bounded at 500 x 10 ms, but all
 * three are conditioned on work being in flight and fall straight through on an
 * idle device ("No-op for idle callers", as the quiescence loop says of itself).
 * A single vTaskDelay with interrupts disabled is fatal at any duration, so the
 * flag is required either way -- do not read a duration into this.
 *
 * The claim is taken and released in ONE place, here, with the command body
 * passed in. Each body keeps its own error returns and cannot leak the claim,
 * which is the same property #847's per-command wrappers buy; a single runner
 * is used because all seven commands share one guard and always did.
 *
 * `body` and `what` are deliberately not NULL-checked. Every caller is a
 * three-line wrapper in this file passing a named static function and a string
 * literal, so a NULL is a compile-time impossibility rather than a runtime one,
 * and the check would be dead code -- the same reasoning the project applies to
 * BoardRunTimeConfig_Get. Stated because they are NEW parameters, and an
 * unexplained absence reads as an oversight.
 *
 * CLOSED BY #977, and the shape of the fix is worth recording because #857 got
 * as far as naming the hole and then ruled out the only fix it could see.
 *
 * What #857 left open: SYST:STR:THRoughput and the WiFi rate finder call
 * PrepareStreamingBuffers BEFORE they observe the claim (the prepare, then the
 * arm-time critical section), so a SYST:MEM:AUTO holding the claim could still
 * be re-partitioning while one of them partitioned too -- and SCPI_StartStreaming
 * has the same ordering. The old && guard admitted the identical overlap, so the
 * conversion neither introduced nor widened it.
 *
 * Why the fix #857 considered was correctly rejected: making those commands TAKE
 * this claim does not work, because they would then read their own claim at the
 * arm (Streaming_ConfigChangeInProgress) and refuse themselves unconditionally.
 * That reasoning still holds, and it is why #977 did NOT merge the two claims.
 *
 * What #977 did instead: INTERLOCK them. Streaming_BeginConfigChange now also
 * refuses while the session-start claim is held, and Streaming_BeginSessionStart
 * refuses while this one is. The two Begins exclude each other; neither takes
 * the other's claim, so nothing reads its own. Streaming_ConfigChangeInProgress
 * keeps meaning "a CONFIG change is in flight" and the three arm sites keep
 * reading it -- now as a second line of defence rather than the only one.
 *
 * So all four PrepareStreamingBuffers callers are now mutually exclusive: the
 * three arm sites through the session-start claim (#850), SYST:MEM:AUTO and
 * SYST:MEM:RESet through this one, and the two groups against each other
 * through the interlock. tools/lint/scpi_claim_path.py property 5 gates it.
 */
static scpi_result_t SCPI_MemRunClaimed(scpi_t * context,
                                        scpi_result_t (*body)(scpi_t *),
                                        const char *what) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   what);
    }
    scpi_result_t result = body(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t SCPI_SetMemSdBufClaimed(scpi_t * context) {
    /* #857: the stream-state rejection lives in this command's
     * SCPI_MemRunClaimed wrapper below, not here. */
    int32_t val;
    if (!SCPI_ParamInt32(context, &val, TRUE)) return SCPI_RES_ERR;
    // Must be 4096..STREAMING_SD_CIRCULAR_MAX (128 KB, #1631; was 64 KB) and a
    // multiple of 512 (SD sector alignment)
    if (val < STREAMING_SD_CIRCULAR_MIN || val > (int32_t)STREAMING_SD_CIRCULAR_MAX
            || (val % 512) != 0) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
    mc->sdCircularBufSize = (uint32_t)val;
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetMemSdBuf(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_SetMemSdBufClaimed,
                              "SYSTem:MEMory:SD:BUFfer");
}

static scpi_result_t SCPI_GetMemSdBuf(scpi_t * context) {
    // #494: return the ACTIVE partition size from StreamingBufferPool.
    // Uses the size-only accessor to avoid pointer-arithmetic UB if a
    // SCPI query overlaps a concurrent SBP_Partition() (PR #495 Qodo
    // pass 2 bug 1).  Pool is initialized + partitioned at boot in
    // app_freertos.c:495, so a zero return indicates a partition
    // failure path, not a "before SYST:STR:START" state — surface it
    // honestly rather than masking with MemoryConfig defaults (Qodo
    // pass 2 bug 2).
    SCPI_ResultInt32(context, (int32_t)StreamingBufferPool_SdCircularSize());
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetMemWifiBufClaimed(scpi_t * context) {
    /* #857: the stream-state rejection lives in this command's
     * SCPI_MemRunClaimed wrapper below, not here. */
    int32_t val;
    if (!SCPI_ParamInt32(context, &val, TRUE)) return SCPI_RES_ERR;
    // Min = SOCKET_BUFFER_MAX_LENGTH (1400), max = 65536
    if (val < 1400 || val > 65536) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
    mc->wifiCircularBufSize = (uint32_t)val;
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetMemWifiBuf(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_SetMemWifiBufClaimed,
                              "SYSTem:MEMory:WIFI:BUFfer");
}

static scpi_result_t SCPI_GetMemWifiBuf(scpi_t * context) {
    // #494: see SCPI_GetMemSdBuf. #1727: the ring's real size. In the
    // WiFi-only text layout the ring is in the coherent pool and the pool's
    // WiFi slice (StreamingBufferPool_WifiSize) is an idle 1,400 B.
    SCPI_ResultInt32(context, (int32_t)wifi_tcp_server_WriteBufferSize());
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetMemUsbBufClaimed(scpi_t * context) {
    /* #857: the stream-state rejection lives in this command's
     * SCPI_MemRunClaimed wrapper below, not here. */
    int32_t val;
    if (!SCPI_ParamInt32(context, &val, TRUE)) return SCPI_RES_ERR;
    // Min = USBCDC_WBUFFER_SIZE (circular buffer must hold one full USB CDC write), max = 65536
    if (val < (int32_t)USBCDC_WBUFFER_SIZE || val > 65536) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
    mc->usbCircularBufSize = (uint32_t)val;
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetMemUsbBuf(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_SetMemUsbBufClaimed,
                              "SYSTem:MEMory:USB:BUFfer");
}

static scpi_result_t SCPI_GetMemUsbBuf(scpi_t * context) {
    // #494: see SCPI_GetMemSdBuf.
    SCPI_ResultInt32(context, (int32_t)StreamingBufferPool_UsbSize());
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetMemSamplePoolClaimed(scpi_t * context) {
    /* #857: the stream-state rejection lives in this command's
     * SCPI_MemRunClaimed wrapper below, not here. */
    int32_t val;
    if (!SCPI_ParamInt32(context, &val, TRUE)) return SCPI_RES_ERR;
    // 0 = auto (DEFAULT_AIN_SAMPLE_COUNT), MIN..MAX_AIN_SAMPLE_COUNT (100-10000) = explicit
    if (val != 0 && (val < (int32_t)MIN_AIN_SAMPLE_COUNT || val > (int32_t)MAX_AIN_SAMPLE_COUNT)) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
    mc->samplePoolCount = (uint32_t)val;
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetMemSamplePool(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_SetMemSamplePoolClaimed,
                              "SYSTem:MEMory:SAMPle:POOL");
}

static scpi_result_t SCPI_GetMemSamplePool(scpi_t * context) {
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
    uint32_t effective = mc->samplePoolCount ? mc->samplePoolCount : DEFAULT_AIN_SAMPLE_COUNT;
    SCPI_ResultInt32(context, (int32_t)effective);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetMemEncoderBufClaimed(scpi_t * context) {
    /* #857: the stream-state rejection lives in this command's
     * SCPI_MemRunClaimed wrapper below, not here. */
    int32_t val;
    if (!SCPI_ParamInt32(context, &val, TRUE)) return SCPI_RES_ERR;
    // 0 = auto (ENCODER_BUFFER_DEFAULT), 1024-65536 = explicit
    if (val != 0 && (val < (int32_t)ENCODER_BUFFER_MIN || val > 65536)) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
    mc->encoderBufSize = (uint32_t)val;
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_SetMemEncoderBuf(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_SetMemEncoderBufClaimed,
                              "SYSTem:MEMory:ENCoder:BUFfer");
}

static scpi_result_t SCPI_GetMemEncoderBuf(scpi_t * context) {
    // #494: see SCPI_GetMemSdBuf.
    SCPI_ResultInt32(context, (int32_t)StreamingBufferPool_EncoderSize());
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GetMemFree(scpi_t * context) {
    size_t heapFree = xPortGetFreeHeapSize();
    size_t heapMinEver = xPortGetMinimumEverFreeHeapSize();
    size_t heapTotal = configTOTAL_HEAP_SIZE;
    uint32_t poolTotal = CoherentPool_TotalSize();
    uint32_t poolFree = CoherentPool_FreeBytes();
    size_t samplePoolCap = AInSampleList_PoolCapacity();

    scpi_printf(context, "HeapTotal=%u\r\n", (unsigned)heapTotal);
    scpi_printf(context, "HeapFree=%u\r\n", (unsigned)heapFree);
    scpi_printf(context, "HeapUsed=%u\r\n", (unsigned)(heapTotal - heapFree));
    scpi_printf(context, "HeapMinEverFree=%u\r\n", (unsigned)heapMinEver);
    /* Fragmentation visibility: HeapFree (total) can stay flat while the largest
     * contiguous free block shrinks — the failure mode behind the open/close
     * malloc-fail wedge, invisible to HeapFree alone. */
    HeapStats_t heapStats;
    vPortGetHeapStats(&heapStats);
    scpi_printf(context, "LargestFreeBlock=%u\r\n",
                (unsigned)heapStats.xSizeOfLargestFreeBlockInBytes);
    scpi_printf(context, "SmallestFreeBlock=%u\r\n",
                (unsigned)heapStats.xSizeOfSmallestFreeBlockInBytes);
    scpi_printf(context, "HeapFreeBlocks=%u\r\n",
                (unsigned)heapStats.xNumberOfFreeBlocks);
    scpi_printf(context, "CoherentPoolTotal=%u\r\n", (unsigned)poolTotal);
    scpi_printf(context, "CoherentPoolFree=%u\r\n", (unsigned)poolFree);
    scpi_printf(context, "SdCircularSize=%u\r\n",
                (unsigned)StreamingBufferPool_SdCircularSize());
    size_t elemSize = AInSampleList_PoolElementSize();
    scpi_printf(context, "SamplePoolCount=%u\r\n", (unsigned)samplePoolCap);
    /* #828: the partition and the queue can disagree. StreamingBufferPool_Partition
     * carves as many slots as the pool fits (`samplePoolCount == 0` means maximize),
     * but AInSampleList_InitializeExternal refuses to GROW the FreeRTOS sample queue
     * unless freeHeap >= needed + 1024 AND the largest free heap block holds the new
     * queue's whole block (#1349) -- and on a clamp it keeps the old queue size.
     * SamplePoolCount above is the USABLE depth; without the two fields below the
     * shortfall was announced only in a LOG_E line, so a host saw a depth that
     * silently disagreed with the partition. Clamped > 0 is NOT by itself a fault
     * (#1164): in auto mode the partition maximizes to the pool, so a healthy device
     * whose queue was never asked to grow reports Partitioned > Count with heap to
     * spare. A refused grow produces the same number, so this field cannot tell the
     * two apart -- compare SYST:MEM:SAMP:POOL? (the request) with Count instead.
     * Appended, not substituted -- MEM:FREE? is a key=value list and existing
     * keys keep their meaning.
     *
     * Partitioned == 0 is a FAULT, not a pre-stream state. The pool is partitioned at
     * boot -- StreamingBufferPool_Init (app_freertos.c) calls Partition with
     * DEFAULT_AIN_SAMPLE_COUNT -- so a healthy device reports a non-zero Partitioned
     * before it has ever streamed (equal to Count, giving ClampedSlots 0). The only
     * path that leaves gSampleCount at 0 is the "Pool too small" bail-out in
     * StreamingBufferPool_Partition, which also zeroes the buffer sizes. Read a 0 here
     * as a failed partition worth investigating. The subtraction is still guarded so
     * ClampedSlots cannot underflow if Partitioned somehow lands below Count. */
    uint32_t poolPartitioned = StreamingBufferPool_SampleCount();
    scpi_printf(context, "SamplePoolPartitioned=%u\r\n", (unsigned)poolPartitioned);
    scpi_printf(context, "SamplePoolClampedSlots=%u\r\n",
                (unsigned)((poolPartitioned > samplePoolCap)
                           ? (poolPartitioned - (uint32_t)samplePoolCap) : 0u));
    scpi_printf(context, "SampleElementBytes=%u\r\n", (unsigned)elemSize);
    scpi_printf(context, "SamplePoolBytes=%u\r\n",
                (unsigned)(samplePoolCap * elemSize));
    scpi_printf(context, "SampleNextFreeBytes=%u\r\n",
                (unsigned)(samplePoolCap * sizeof(int16_t)));
    /* #1727: the queue's items are 2-byte slot indices carved in the
     * streaming pool; its control block is static. No heap. */
    scpi_printf(context, "SampleQueueBytes=%u\r\n",
                (unsigned)(samplePoolCap * sizeof(AInSampleQueueItem_t)));
    scpi_printf(context, "SamplePoolInUse=%u\r\n",
                (unsigned)AInSampleList_PoolInUse());
    scpi_printf(context, "SamplePoolMaxUsed=%u\r\n",
                (unsigned)AInSampleList_PoolMaxUsed());
    /* #1082: the streaming pool's total byte size (STATIC_POOL_SIZE) had no
     * SCPI caller, so a host could only learn it from a "Pool partition"
     * LOG_I line -- captured only if GENERAL is at INFO when some
     * StreamingBufferPool_Partition() call runs, never for the boot-time
     * partition (GENERAL boots at ERROR). StreamingBufferPool_TotalSize()
     * has no side effects and needs no stream/repartition. Appended per the
     * #828 convention: existing keys keep their name, value and order. */
    scpi_printf(context, "StreamingPoolTotal=%u\r\n",
                (unsigned)StreamingBufferPool_TotalSize());
    /* #1727: where the WiFi TCP write ring lives and how big it is. The
     * WiFi-only text layout puts it in the coherent pool (1), every other
     * layout in the streaming pool (0). Appended per the #828 convention. */
    uint32_t wifiRingBytes = 0u;
    const uint8_t* wifiRing = wifi_tcp_server_WriteBufferRegion(&wifiRingBytes);
    if (wifiRing == NULL) {
        /* Not initialized yet (STANDBY since boot): the ring it will get, as
         * SYSTem:MEMory:WIFI:BUFfer? reports, not a 0 that reads as a fault. */
        wifiRingBytes = wifi_tcp_server_WriteBufferSize();
    }
    scpi_printf(context, "WifiRingBytes=%u\r\n", (unsigned)wifiRingBytes);
    scpi_printf(context, "WifiRingCoherent=%u\r\n",
                CoherentPool_Contains(wifiRing, wifiRingBytes) ? 1u : 0u);
    return SCPI_RES_OK;
}

/* #1727 (fw#1741 r1): a link measurement keeps the queue depth it had before
 * the static queue. The finder and THRoughput trip at 95% of
 * AInSampleList_PoolCapacity(), so their verdict is calibrated to the depth.
 * Before #1727 a larger carve was clamped to the boot queue
 * (DEFAULT_AIN_SAMPLE_COUNT) whenever the heap could not grow it, which a
 * maximized measurement carve never could. Every carved slot is usable now, so
 * without this cap a 1-channel run is ~4.6x deeper and an over-rate step would
 * score clean -- the #1714 ring pin, for slots. Both modes: a manual count
 * above the boot queue was clamped too. 0 means "as many as fit". */
static uint32_t PrepMeasurePoolCount(PrepLayout layout, uint32_t poolCount) {
    if (layout == PREP_LAYOUT_MEASURE &&
        (poolCount == 0u || poolCount > DEFAULT_AIN_SAMPLE_COUNT)) {
        return DEFAULT_AIN_SAMPLE_COUNT;
    }
    return poolCount;
}

// #520: shared streaming-buffer prepare — auto-balance partition of the
// unified pool + DMA coherent-pool re-alloc + sample-pool init.  Mirrors the
// setup SCPI_StartStreaming/SCPI_MemAutoBalance do; factored out so the WiFi
// throughput finder can establish a valid partition standalone.  Without this,
// the finder's (and SCPI_RunThroughputBench's) cfg-poke start path leaves the
// pipeline with no WiFi/encoder buffers, so the encoder produces 0 bytes
// (root cause found on HW 2026-05-31).  poolCount/sampleElemSize: 0/0 = generic
// 16ch default; or the real values after Streaming_BuildChannelMapping.
// Returns false on partition/quiesce failure (caller pushes the SCPI error).
// NOTE: duplicates SCPI_MemAutoBalance's body for now — DRY once verified.
// layout: PREP_LAYOUT_IDLE (#1279) carves the layout the device has when NO
// stream is being set up -- see SCPI_RestoreIdleSdBuffers. PREP_LAYOUT_MEASURE
// (#1714) is a stream's layout except the WiFi-only ring, kept at its pre-#1714
// size: see the comment where it is applied.
static bool PrepareStreamingBuffers(uint32_t poolCount, size_t sampleElemSize,
                                    PrepLayout layout) {
    const bool idleLayout = (layout == PREP_LAYOUT_IDLE);
    uint32_t usbSize, wifiSize, sdCircSize;
    uint32_t sdDmaSize, usbDmaSize, wifiDmaSize, encSize;
    uint32_t wifiCohRing = 0u;   /* #1727: 0 = the WiFi ring stays in the streaming pool */

    /* #703: this function re-partitions the streaming pool and pointer-swaps the
     * SD circular buffer. An in-flight async SD read/CRC/LIST op streams into
     * that same buffer using a chunk size computed once, up front — swapping it
     * out from under the op would make FileRead overflow the shrunk region into
     * adjacent partitions (memory corruption during acquisition).
     *
     * This entry check is a FAIL-FAST only: it rejects before the ~1 s of
     * vTaskDelay waits below when SD is already busy. It is NOT the correctness
     * guard — an op can still arm on the other SCPI task during those waits.
     * The actual guard is sd_card_manager_TryLockBuffer() held across the swap
     * (just before StreamingBufferPool_Partition below). Backstops the non-
     * STR:START callers (SYST:MEM:AUTO, THRoughput, WiFi rate finder); STR:START
     * itself rejects earlier with a clearer error. (WRITE is not flagged by
     * BufferOpInFlight — it's the caller's own logging setup, the intended
     * consumer of the new partition.) */
    if (sd_card_manager_BufferOpInFlight()) {
        LOG_E("PrepareStreamingBuffers: refused - SD buffer op or aborted SD transfer in flight (#703, #1337)");
        return false;
    }

    // Mirror SCPI_StartStreaming's auto-vs-explicit decision so the finder
    // measures with the SAME buffer layout the user's real stream will use:
    // if any MemoryConfig field is set (SYST:MEM:* static config), honor those
    // sizes; only auto-balance when fully in auto mode.  (SCPI_MemAutoBalance
    // forces auto by zeroing mc first — this helper does not, so it respects
    // a user's static buffers.)
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
    bool isAutoMode = (mc->sdCircularBufSize == 0 &&
                       mc->wifiCircularBufSize == 0 &&
                       mc->usbCircularBufSize == 0 &&
                       mc->encoderBufSize == 0 &&
                       mc->samplePoolCount == 0);
    /* #1279: auto-balance sizes every region for the stream being set up, so
     * it starves whatever that stream does not use -- including the SD
     * circular and SD DMA write buffer when SD is not a consumer. The idle
     * layout is the fixed-size branch below instead: with an all-zero
     * MemoryConfig those are the boot SIZES (app_freertos.c's
     * StreamingBufferPool_Init arguments, and the 64 KB SD, 16 KB USB and
     * 32 KB WiFi DMA buffers the drivers allocate at init -- the coherent
     * ORDER differs, the sizes do not), and with a static
     * SYSTem:MEMory:* config it is the user's sizes, honoured as they are for
     * a stream. */
    if (isAutoMode && !idleLayout) {
        uint32_t autoPoolCount = 0u;
        /* #1727: only a stream gets the coherent WiFi ring; a link
         * measurement keeps #1714's pool ring (the clamp below). */
        Streaming_ComputeAutoBuffers(&usbSize, &wifiSize, &sdCircSize,
                                     &sdDmaSize, &usbDmaSize, &wifiDmaSize, &encSize,
                                     sampleElemSize, &autoPoolCount,
                                     (layout == PREP_LAYOUT_STREAM) ? &wifiCohRing : NULL);
        if (autoPoolCount != 0u) {
            poolCount = autoPoolCount;   /* #1631: SD-only carves exactly the queue */
        }
        /* #1714 (fw#1722 pin3 r1): a link measurement keeps the WiFi-only ring
         * at its pre-#1714 96 KB, and the pool maximized as it was then. The
         * finder's and THRoughput's verdicts see a backlog only once the ring
         * is full (pool high-water, queue drops), so the larger ring would
         * hide up to ~61 KB of it over a fixed dwell and score an over-rate
         * step clean. The rate they report is a property of the link; a rate
         * the 96 KB ring sustains, the larger ring a real stream gets also
         * sustains. Only the WiFi-only remainder rule makes the ring exceed
         * the floor. */
        if (layout == PREP_LAYOUT_MEASURE && wifiSize > STREAMING_WIFI_WIFI_ONLY) {
            wifiSize = STREAMING_WIFI_WIFI_ONLY;
            poolCount = 0u;              /* auto mode: maximize, as before #1714 */
        }
    } else {
        usbSize   = mc->usbCircularBufSize ? mc->usbCircularBufSize : USBCDC_CIRCULAR_BUFF_SIZE;
        wifiSize  = mc->wifiCircularBufSize ? mc->wifiCircularBufSize : WIFI_CIRCULAR_BUFF_SIZE;
        sdCircSize = mc->sdCircularBufSize ? mc->sdCircularBufSize : SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE;
        sdDmaSize  = SD_CARD_MANAGER_CONF_WBUFFER_SIZE;
        usbDmaSize = USBCDC_DMA_WBUFFER_MAX;
        wifiDmaSize = WIFI_DMA_MAX;
        encSize    = mc->encoderBufSize ? mc->encoderBufSize : ENCODER_BUFFER_DEFAULT;
    }

    poolCount = PrepMeasurePoolCount(layout, poolCount);   /* #1727 (fw#1741 r1) */

    // Wait for any in-flight USB DMA write before swapping buffers; ABORT on
    // timeout rather than proceeding (#486) — swapping the write buffer while
    // a DMA transfer is live would race the SetWriteBuffer pointer.
    UsbCdcData_t* pUsb = UsbCdc_GetSettings();
    TickType_t t = xTaskGetTickCount();
    while (pUsb->writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
        if ((xTaskGetTickCount() - t) > pdMS_TO_TICKS(1000)) return false;
        vTaskDelay(1);
    }

    // Wait for streaming_Task (pri 6) + deferred ISR task (pri 9) to exit their
    // resource-touching regions before re-partitioning, so the buffer-pointer
    // swap below can't be torn-read by a task mid-iteration (#486).  ABORT on
    // timeout.  No-op for idle callers (tasks already quiescent); load-bearing
    // when StartStreaming re-partitions a just-stopped active stream.
    {
        TickType_t qStart = xTaskGetTickCount();
        while (!Streaming_TasksAreQuiescent()) {
            if ((xTaskGetTickCount() - qStart) > pdMS_TO_TICKS(100)) return false;
            vTaskDelay(1);
        }
    }

    /* #703 (Qodo TOCTOU): the BufferOpInFlight() check at function entry is only
     * fail-fast — an SD READ/LIST/CRC can arm on the OTHER SCPI task (USB pri 7
     * vs TCP pri 2) during the vTaskDelay waits above, then read the buffer with a
     * chunk size computed against the OLD partition. Take the SAME mutex those ops
     * hold before they touch the SD buffer and keep it across the re-partition +
     * pointer swap below: if an op holds it now, abort (fail-fast, no multi-second
     * block); an op that arms during the swap blocks at its own take until we
     * release, then reads from the NEW buffer size (consistent). Released on every
     * exit path after this point. */
    if (!sd_card_manager_TryLockBuffer()) {
        LOG_E("PrepareStreamingBuffers: refused - SD read/list/CRC holds the buffer lock (#703)");
        return false;
    }

    /* #1337 (#1424 audit r2): the entry check is fail-fast for an aborted
     * transfer too. Between it and the lock, an SD:GET on the other SCPI task
     * can start a read into the SD circular buffer, have the watchdog abandon
     * it, and release the lock with its DMA still pending; re-carving the pool
     * then hands memory that DMA can still write to another consumer. So it is
     * rechecked with the lock held: no read can start while we hold it, and
     * the driver records an abandoned transfer before the requester sees its
     * error, so before that operation can release the lock. */
    if (sd_card_manager_AbortedXferPending()) {
        LOG_E("PrepareStreamingBuffers: refused - aborted SD transfer still pending (#1337)");
        sd_card_manager_UnlockBuffer();
        return false;
    }

    /* #1279: UsbCdc_SetWriteBuffer below resets its ring, discarding any reply
     * still queued in it (the WiFi swap re-queues its ring's bytes since #1223,
     * but only as many as fit its staging buffer and the new slice). An idle
     * restore runs from inside an SD command, and libscpi writes each reply
     * into the ring as it is produced and flushes only at the end of the
     * message, so `*IDN?;:SYST:STOR:SD:GET "x"` (or the command's own echo)
     * would lose its earlier output. SCPI_RestoreIdleSdBuffers drains both
     * rings before calling this; this is the authoritative check, at the LAST
     * point that can still refuse -- after every wait above, immediately
     * before the re-carve, after which there is no clean way back.
     *
     * Producers, once this check passes: the OTHER transport's SCPI task is
     * gated (SCPI_RestoreIdleSdBuffers raises the SCPICmdGate before its drain
     * and this check, so no command can start there and none is still
     * executing -- ScpiCmdGate_OthersIdle); the calling task writes nothing
     * here; a live stream is excluded by the config claim; SD reply writers by
     * the buffer lock just taken. The gate is what closes the check-then-act
     * window across this function's waits (SD idle, the TCP
     * in-flight wait inside wifi_tcp_server_BeginWriteBufferSwap) -- holding both
     * wMutexes across them would block the WINC driver's own drain. The guard
     * fails closed: an idle caller that never raised the gate refuses.
     * wifi_serial_bridge also writes the USB ring outside any command; it runs
     * only in the WINC bridge state, where USB is transparent and there is no
     * TCP client (inferred from its state machine, not driven).
     *
     * #1279 r4: for the USB ring this check is FAIL-FAST ONLY. It reads 0 while
     * the CDC is not in PROCESS, yet DTR rising flips it to PROCESS at any
     * moment and the USB task then delivers the ring. The authoritative USB
     * decision is made inside SCPI_SwapCoherentDmaBuffers' suspended span
     * (UsbCdc_DmaSwapAcquire: refuse a deliverable non-empty ring, discard an
     * undeliverable one atomically with the swap).
     *
     * Idle restores only: the streaming callers re-partition with the same
     * reset and are left as they were (out of #1279's scope). */
    if (idleLayout && (!ScpiCmdGate_OthersIdle() ||
                       UsbCdc_PendingWriteBytes() != 0u ||
                       wifi_tcp_server_PendingWriteBytes() != 0u)) {
        LOG_I("PrepareStreamingBuffers: idle restore refused - transport "
              "output still queued (#1279)");
        sd_card_manager_UnlockBuffer();
        return false;
    }

    sdDmaSize &= ~(511U);
    if (sdDmaSize < 512) sdDmaSize = 512;
    sdDmaSize &= ~(COHERENT_POOL_ALIGNMENT - 1);
    usbDmaSize &= ~(COHERENT_POOL_ALIGNMENT - 1);
    wifiDmaSize &= ~(COHERENT_POOL_ALIGNMENT - 1);
    // Floor each DMA size to its minimum AFTER the alignment mask so a small
    // computed size can't round down to 0 and produce a zero-length DMA buffer
    // (Qodo #521 — defensive; current callers never compute sizes this small).
    if (sdDmaSize   < SD_CARD_MANAGER_MIN_WBUFFER_SIZE) sdDmaSize   = SD_CARD_MANAGER_MIN_WBUFFER_SIZE;
    if (usbDmaSize  < USBCDC_DMA_WBUFFER_MIN)           usbDmaSize  = USBCDC_DMA_WBUFFER_MIN;
    if (wifiDmaSize < WIFI_DMA_MIN)                     wifiDmaSize = WIFI_DMA_MIN;
    uint32_t totalDma = sdDmaSize + usbDmaSize + wifiDmaSize + wifiCohRing
                        + ((wifiCohRing != 0u) ? 4u : 3u) * COHERENT_POOL_ALIGNMENT;
    if (totalDma > CoherentPool_TotalSize()) {
        sdDmaSize = SD_CARD_MANAGER_MIN_WBUFFER_SIZE;
        usbDmaSize = USBCDC_DMA_WBUFFER_MIN;
        wifiDmaSize = WIFI_DMA_MIN;
        if (wifiCohRing != 0u) {          /* #1727: back to the pool ring */
            wifiCohRing = 0u;
            wifiSize = STREAMING_WIFI_WIFI_ONLY;
        }
    }
    /* #1279 r3: swap the coherent DMA buffers BEFORE the re-carve, so every
     * refusal up to and including this one leaves the device as it was --
     * except the WiFi ring, which #1727 must move out of the coherent pool
     * before the reset (SCPI_EvacuateWifiRingFromCoherent).
     *
     * fw#1741 r2: the evacuation runs AFTER the SD quiesce, so that refusal
     * discards nothing. It cannot run after the swap's owner checks: those
     * are made with the scheduler suspended, and the evacuation takes wMutex
     * and waits on tcpInFlight. So a swap refused after it (an owner busy for
     * 1 s) leaves an idle 1,400 B ring, and any queued TCP output beyond the
     * 1,400 B the #1223 stage keeps is dropped, logged by
     * wifi_tcp_server_SetWriteBuffer ("WiFi buffer swap: dropped N of M").
     * Those are the same bytes a successful prepare drops (#1223; uncounted,
     * #1743). */
    uint8_t* wifiCohBuf = NULL;
    if (!SCPI_QuiesceSdForDmaResize() ||
        !SCPI_EvacuateWifiRingFromCoherent() ||
        !SCPI_SwapCoherentDmaBuffers(sdDmaSize, usbDmaSize, wifiDmaSize,
                                     wifiCohRing, &wifiCohBuf, idleLayout)) {
        sd_card_manager_UnlockBuffer();
        return false;
    }
    StreamingBufferPool_Partition(usbSize, wifiSize, encSize,
                                  sdCircSize, poolCount, sampleElemSize);

    uint8_t *usbBuf, *wifiBuf, *encBuf, *sdCircBuf;
    uint32_t usbLen, wifiLen, encLen, sdCircLen;
    StreamingBufferPool_GetUsb(&usbBuf, &usbLen);
    StreamingBufferPool_GetWifi(&wifiBuf, &wifiLen);
    StreamingBufferPool_GetEncoder(&encBuf, &encLen);
    StreamingBufferPool_GetSdCircular(&sdCircBuf, &sdCircLen);
    if (usbBuf == NULL || wifiBuf == NULL || encBuf == NULL || sdCircBuf == NULL) {
        LOG_E("PrepareStreamingBuffers: partition failed USB=%u WiFi=%u enc=%u sd=%u",
              (unsigned)usbLen, (unsigned)wifiLen, (unsigned)encLen, (unsigned)sdCircLen);
        sd_card_manager_UnlockBuffer();   /* #703: release SD buffer lock on abort */
        return false;
    }
    // NOTE: the coherent DMA buffers were swapped above (all-or-nothing, #1279
    // r3); the circular-pool pointers are applied together here, after the
    // partition is known good.
    //
    // #1223: the WiFi ring's queued output (this command's own echo, when it
    // came in over TCP) is staged out of the pool BEFORE the USB swap, which
    // can hand USB the bytes it sits in, and the WiFi write lock stays held
    // until the WiFi swap re-queues it. No return may come between the two.
    // No abort path needs undoing: every one is above, before anything in the
    // rings moved.
    //
    // #1727: in the WiFi-only text layout the ring is the coherent WiFi_ring
    // just carved, and the pool's WiFi slice (STREAMING_WIFI_MIN) is idle --
    // it is where the next prepare moves the ring before its reset.
    wifi_tcp_server_BeginWriteBufferSwap();
    UsbCdc_SetWriteBuffer(usbBuf, usbLen);
    if (wifiCohBuf != NULL) {
        wifi_tcp_server_SetWriteBuffer(wifiCohBuf, wifiCohRing);
    } else {
        wifi_tcp_server_SetWriteBuffer(wifiBuf, wifiLen);
    }
    Streaming_SetEncoderBuffer(encBuf, encLen);
    sd_card_manager_SetCircularBuffer(sdCircBuf, sdCircLen);
    /* #703: swap complete — release the SD buffer lock. Any SD op that armed
     * during the swap was blocked at its read_operation take and now proceeds
     * against the new buffer size. */
    sd_card_manager_UnlockBuffer();

    /* #950: a partition that left no room for a single sample slot is a FAILED
     * partition, and the start has to be refused -- the ticket's acceptance
     * line asks for the safe state, which is no streaming session. Every
     * caller already reads `false` as "do not start" and unwinds its own arm,
     * so this one test refuses all four entry points (START, SYST:MEM:AUTO,
     * SYST:STR:THRoughput and the WiFi rate finder) rather than each growing
     * a copy.
     *
     * READ AND USE ARE ADJACENT ON PURPOSE, and an earlier revision of this
     * commit had them sixty lines apart, up beside the other partition
     * checks. That grouping reads better and was wrong at the time:
     * `PrepareStreamingBuffers` releases the SD buffer lock partway down, and
     * the session-start claim the bench and the finder hold
     * (`Streaming_BeginSessionStart`) did NOT interlock with the config-change
     * claim `SYSTem:MEMory:AUTO` takes, so an AUTO on the other transport could
     * take its claim and re-partition in between -- and the wider that gap, the
     * more of it there was to land in. #950 declined to widen a race it could
     * not close; #977 then closed it, by making each claim's Begin refuse while
     * the other is held (streaming.c), so no second caller can enter this
     * function while one is inside it.
     *
     * They stay adjacent anyway. The interlock excludes the OTHER SCPI
     * transport, not a future in-function yield: this function calls vTaskDelay
     * in three places, and a fetch sixty lines above its use would once again
     * be a value read before waits and used after them. Adjacency is cheap and
     * is the property that does not depend on the claim structure staying as it
     * is.
     *
     * It also invalidates as it refuses: returning here without that would
     * leave the PREVIOUS partition's pool live, which is the state the other
     * half of #950 fixes, because the re-carve above has already reassigned
     * that address range. The call is the same one the success path makes;
     * with these arguments it takes its own bail-out, which is where the
     * invalidation lives, so there is one implementation rather than two kept
     * in step. */
    void* sPoolMem; int16_t* sFreeMem; uint16_t* sQueueMem; uint32_t sCount; size_t sElemSz;
    StreamingBufferPool_GetSamplePool(&sPoolMem, &sFreeMem, &sQueueMem, &sCount, &sElemSz);
    AInSampleList_InitializeExternal(sPoolMem, sFreeMem, sQueueMem, sCount, sElemSz);
    if (sPoolMem == NULL || sFreeMem == NULL || sQueueMem == NULL ||
        sCount == 0 || sElemSz == 0) {
        /* #1000 class: 153 bytes of fixed text plus four substitutions, so
          * the whole remedy was cut -- an operator saw the refusal and never
          * saw SYST:MEM:AUTO. The two %p were dropped rather than the remedy:
          * a NULL pool or free-list is a partition bug rather than an operator
          * misconfiguration, and SYST:MEM:FREE? reports the partition. The
          * counts stay because they name which of the four conditions fired. */
        LOG_E("Buffer prep refused: no sample slots (count=%u elem=%u); "
              "try SYST:MEM:AUTO",
              (unsigned)sCount, (unsigned)sElemSz);
        return false;
    }
    return true;
}

/* #1279: are the SD buffers smaller than the idle layout gives them?
 *
 * Pure, on purpose: tests/host splices it out of this file and drives it with
 * the sizes the real Streaming_ComputeAutoBuffers produces for each interface.
 *
 * TWO buffers, because both collapse when a stream does not use SD and either
 * one alone throttles SD:BENCHmark. The SD circular falls to
 * STREAMING_SD_CIRCULAR_MIN (4 KB), and the SD DMA write buffer to
 * SD_CARD_MANAGER_MIN_WBUFFER_SIZE (512 B) -- and the drain extracts at most
 * one write buffer per card write (sd_card_manager.c, the #738 `wbufCap`
 * bound), so after a WiFi or USB stream every card write was ONE sector.
 *
 * `sdCircConfigured` is MemoryConfig.sdCircularBufSize: 0 in auto mode, else
 * the user's SYSTem:MEMory:SD:BUFfer, which is then the idle size -- a user who
 * asked for 4096 gets 4096, and is not re-partitioned for having asked. The
 * DMA bound is the same in both modes because PrepareStreamingBuffers' fixed
 * branch always installs SD_CARD_MANAGER_CONF_WBUFFER_SIZE, and every
 * auto-balanced layout with SD as a consumer installs more than that.
 *
 * `<`, never `!=`: a buffer LARGER than idle (an SD session's partition) is
 * not a defect, and re-carving it would only cost time. */
static bool SdIdleRestoreDue(uint32_t sdCircNow, uint32_t sdWriteBufNow,
                             uint32_t sdCircConfigured) {
    uint32_t sdCircIdle = (sdCircConfigured != 0u)
            ? sdCircConfigured : SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE;
    return (sdCircNow < sdCircIdle) ||
           (sdWriteBufNow < SD_CARD_MANAGER_CONF_WBUFFER_SIZE);
}

/* #1279: give an SD operation the idle-size SD buffers before it arms.
 *
 * Auto-balance shrinks the SD buffers for any stream SD does not consume, and
 * nothing grew them back when that stream stopped, so SD:BENCHmark measured
 * the leftover partition (~4.5x slow) until the next SD stream or a reboot.
 *
 * WHY HERE AND NOT AT STREAM STOP. A stream ends on at least six paths
 * (SYSTem:STReam:STOP, START 0, the #397 transport-dead auto-stop in the
 * streaming task, the THRoughput and WiFi-finder teardowns, a failed START),
 * one of them on the streaming task, which cannot run this: the re-partition
 * waits for that very task to go quiescent. Restoring at stop would also take
 * the config claim at the end of EVERY session, so a START sent right after a
 * STOP on the other transport would be refused -200 by the #977 interlock,
 * and it would re-carve the pool under an SD session's still-draining
 * teardown. Asking at the point of use asks about the STATE, which no stop path
 * can skip, and costs nothing unless the buffers are actually small.
 *
 * Under the config-change claim, like SYSTem:MEMory:AUTO -- this is that
 * re-partition with the idle layout -- so it cannot overlap a session start or
 * another SYSTem:MEMory:* change on the other transport, and it refuses while a
 * stream is live. The predicate is asked again under the claim so a restore
 * that the other transport just finished is not repeated.
 *
 * Also refuses while the SD manager has any mode armed: the re-partition's
 * coherent-pool quiesce forces a WRITE to NONE and waits for the manager to
 * go idle, which would cancel an armed write or time out behind a FORMAT.
 *
 * SEND QUEUED OUTPUT FIRST. The re-partition resets the USB and TCP output
 * rings (UsbCdc_SetWriteBuffer, wifi_tcp_server_SetWriteBuffer). libscpi
 * writes every reply into the ring as it is produced and flushes only at the
 * end of the message, and neither transport task drains its ring while it is
 * inside a SCPI callback, so at this point the ring can hold an earlier reply
 * of the same message (`*IDN?;:SYST:STOR:SD:BENCH 1024,0`), this command's own
 * echo (on by default for both consoles), or a reply of the other transport.
 * They are pumped out here, bounded, before the re-partition; if any are still
 * queued at the deadline (a host that is not reading, a stuck WINC) the
 * restore is refused instead, and PrepareStreamingBuffers re-checks
 * immediately before its re-carve.
 *
 * COMMAND GATE (audit r2). The checks above are check-then-act: the waits
 * before the reset yield, and the other transport's task could queue a reply
 * meanwhile. So the restore raises SCPICmdGate for its own transport first; the
 * other transport defers (not drops) new commands until it is lowered, and a
 * command already executing is waited out, bounded by the same 500 ms.
 *
 * The USB ring is pumped from either task (UsbCdc_PumpWrite is documented safe
 * cross-task). The TCP ring is pumped only off the USB task: on WifiTask --
 * the TCP command's own task -- nothing else would send it; on the USB task,
 * WifiTask's loop sends it while this waits, and pumping it here would make
 * the USB task block in the WINC driver's send().
 *
 * Returns true when the buffers are at idle size (already, or now), false when
 * they are small and could not be restored. SD:BENCHmark refuses on false,
 * because measuring the small buffers is the defect; SD:GET proceeds, because
 * a read through them is correct, only slower, and that includes a GET during
 * a live non-SD stream, which must keep working. */
bool SCPI_RestoreIdleSdBuffers(void) {
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
    if (!SdIdleRestoreDue(StreamingBufferPool_SdCircularSize(),
                          sd_card_manager_GetWriteBufferSize(),
                          mc->sdCircularBufSize)) {
        return true;
    }
    if (Streaming_BeginConfigChange() != STREAM_CFG_CLAIM_OK) {
        return false;
    }
    /* Audit r2: raise the OTHER transport's command gate BEFORE the emptiness
     * check, so a reply cannot be queued between the check and the ring reset
     * (the waits in between yield). The other transport defers new commands
     * (processed after Lower, not dropped) and a command already executing is
     * waited out below. NO `return` between Raise and the final return: the
     * gate is lowered on every path. It is lowered AFTER the claim is released
     * so a deferred STR:START cannot meet a still-held claim (false -200). */
    ScpiCmdGateTransport self = UsbCdc_CallerIsUsbTask() ? SCPI_CMD_GATE_USB
                                                         : SCPI_CMD_GATE_TCP;
    bool raised = ScpiCmdGate_Raise(self);
    bool ok = raised;
    if (ok && SdIdleRestoreDue(StreamingBufferPool_SdCircularSize(),
                               sd_card_manager_GetWriteBufferSize(),
                               mc->sdCircularBufSize)) {
        ok = !sd_card_manager_IsBusy();
        TickType_t drainStart = xTaskGetTickCount();
        while (ok) {
            /* Read FIRST: once true, no other-transport command can start, so
             * the pending counts read next include all of its output. */
            bool othersIdle = ScpiCmdGate_OthersIdle();
            bool usbQueued = (UsbCdc_PendingWriteBytes() != 0u);
            bool wifiQueued = (wifi_tcp_server_PendingWriteBytes() != 0u);
            if (othersIdle && !usbQueued && !wifiQueued) {
                break;
            }
            if ((xTaskGetTickCount() - drainStart) > pdMS_TO_TICKS(500)) {
                ok = false;
                break;
            }
            if (usbQueued) {
                UsbCdc_PumpWrite();
            }
            if (wifiQueued && !UsbCdc_CallerIsUsbTask()) {
                (void)wifi_tcp_server_TransmitBufferedData();
            }
            vTaskDelay(1);
        }
        /* The command waited out above may have armed an SD op. */
        ok = ok && !sd_card_manager_IsBusy();
        ok = ok &&
             PrepareStreamingBuffers(mc->samplePoolCount
                                         ? mc->samplePoolCount
                                         : DEFAULT_AIN_SAMPLE_COUNT,
                                     0, PREP_LAYOUT_IDLE);
        /* A true return from the re-partition means the allocations and
         * sample slots succeeded, NOT that the SD buffers got their idle
         * size: an oversubscribed static SYSTem:MEMory:* config (e.g. SD, USB
         * and WIFI buffers all 65536) makes StreamingBufferPool_Partition log
         * and fall back to its minimums (StreamingBufferPool.c:236-242),
         * including a 4 KB SD circular. Ask the predicate again, so that is
         * reported as "could not restore" and SD:BENCHmark refuses. */
        ok = ok && !SdIdleRestoreDue(StreamingBufferPool_SdCircularSize(),
                                     sd_card_manager_GetWriteBufferSize(),
                                     mc->sdCircularBufSize);
    }
    Streaming_EndConfigChange();
    if (raised) {
        ScpiCmdGate_Lower(self);
    }
    return ok;
}

static scpi_result_t SCPI_MemAutoBalanceClaimed(scpi_t * context) {
    /* #857: the stream-state rejection lives in this command's
     * SCPI_MemRunClaimed wrapper below, not here. */
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);

    // Force auto mode by zeroing mc BEFORE partitioning, so the shared helper
    // computes auto sizes regardless of any prior static config — SYST:MEM:AUTO
    // is the "balance it for me" command — and leaves mc at zero so subsequent
    // StartStreamData stays in auto mode.  poolCount/elemSize 0/0 = generic
    // 16ch default (actual channel count isn't known until StartStreamData).
    memset(mc, 0, sizeof(MemoryConfig));
    if (!PrepareStreamingBuffers(0, 0, PREP_LAYOUT_STREAM)) {
        SCPI_ExecutionError(context, "SYST:MEM:AUTO: buffer partition failed");
        return SCPI_RES_ERR;
    }
    // SCPI compliance: commands (no ?) don't return data. Use SYST:MEM:FREE?.
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_MemAutoBalance(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_MemAutoBalanceClaimed,
                              "SYSTem:MEMory:AUTO");
}

static scpi_result_t SCPI_MemResetClaimed(scpi_t * context) {
    /* #857: the stream-state rejection lives in this command's
     * SCPI_MemRunClaimed wrapper below, not here. */
    MemoryConfig* mc = BoardRunTimeConfig_Get(BOARDRUNTIME_MEMORY_CONFIG);
    memset(mc, 0, sizeof(MemoryConfig));
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_MemReset(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_MemResetClaimed,
                              "SYSTem:MEMory:RESet");
}

// =============================================================================
// Stack Profiling SCPI Callback
// =============================================================================

static scpi_result_t SCPI_GetStackStats(scpi_t * context) {
    // uxTaskGetSystemState requires configUSE_TRACE_FACILITY = 1
    UBaseType_t taskCount = uxTaskGetNumberOfTasks();
    TaskStatus_t* taskStatusArray = (TaskStatus_t*)pvPortMalloc((taskCount + 2) * sizeof(TaskStatus_t));
    if (taskStatusArray == NULL) {
        LOG_E("SYST:MEM:STACk? malloc failed for %u tasks", (unsigned)taskCount);
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    UBaseType_t actualCount = uxTaskGetSystemState(taskStatusArray, taskCount, NULL);

    for (UBaseType_t i = 0; i < actualCount; i++) {
        // usStackHighWaterMark = minimum free stack WORDS ever (on PIC32MZ, 1 word = 4 bytes)
        UBaseType_t hwm = taskStatusArray[i].usStackHighWaterMark;

        scpi_printf(context, "%s: prio=%u, hwm=%u words (%u bytes free)\r\n",
                    taskStatusArray[i].pcTaskName,
                    (unsigned)taskStatusArray[i].uxCurrentPriority,
                    (unsigned)hwm,
                    (unsigned)(hwm * sizeof(StackType_t)));
    }

    // Also report ISR stack (not tracked by FreeRTOS — would need manual measurement)
    scpi_printf(context, "ISR_Stack: configured=8192 bytes (not profiled)\r\n");

    vPortFree(taskStatusArray);
    return SCPI_RES_OK;
}

#if HOOK_DIO_PROBE()
// =============================================================================
// DIO Debug Probe SCPI Callbacks
// =============================================================================

static bool dioprobe_parse_mode(const char* str, size_t len, DioProbeMode_t* out) {
    if (len >= 3 && (str[0] == 'O' || str[0] == 'o') &&
                    (str[1] == 'F' || str[1] == 'f') &&
                    (str[2] == 'F' || str[2] == 'f')) {
        *out = DIO_PROBE_MODE_OFF;
        return true;
    }
    if (len >= 3 && (str[0] == 'T' || str[0] == 't') &&
                    (str[1] == 'O' || str[1] == 'o') &&
                    (str[2] == 'G' || str[2] == 'g')) {
        *out = DIO_PROBE_MODE_TOGGLE;
        return true;
    }
    if (len >= 3 && (str[0] == 'P' || str[0] == 'p') &&
                    (str[1] == 'U' || str[1] == 'u') &&
                    (str[2] == 'L' || str[2] == 'l')) {
        *out = DIO_PROBE_MODE_PULSE;
        return true;
    }
    return false;
}

static const char* dioprobe_mode_name(uint8_t mode) {
    switch (mode) {
        case DIO_PROBE_MODE_TOGGLE: return "TOGGLE";
        case DIO_PROBE_MODE_PULSE:  return "PULSE";
        default:                    return "OFF";
    }
}

static scpi_result_t SCPI_DioProbeModeSet(scpi_t * context) {
    int32_t probeId;
    if (!SCPI_ParamInt32(context, &probeId, TRUE)) return SCPI_RES_ERR;
    if (probeId < 0 || probeId >= DIO_PROBE_STANDARD_COUNT) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    const char* modeStr;
    size_t modeLen;
    if (!SCPI_ParamCharacters(context, &modeStr, &modeLen, TRUE)) return SCPI_RES_ERR;
    DioProbeMode_t mode;
    if (!dioprobe_parse_mode(modeStr, modeLen, &mode)) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    if (!DioProbe_Assign((uint8_t)probeId, mode)) {
        SCPI_ExecutionError(context, "SYST:DIOP:MODE: probe assign failed (channel owned?)");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_DioProbeModeGet(scpi_t * context) {
    int32_t probeId;
    if (!SCPI_ParamInt32(context, &probeId, TRUE)) return SCPI_RES_ERR;
    if (probeId < 0 || probeId >= DIO_PROBE_SLOTS) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    DioProbeSlot_t s;
    DioProbe_GetSlot((uint8_t)probeId, &s);
    SCPI_ResultText(context, dioprobe_mode_name(s.mode));
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_DioProbeClear(scpi_t * context) {
    int32_t probeId;
    if (!SCPI_ParamInt32(context, &probeId, TRUE)) return SCPI_RES_ERR;
    if (probeId < 0 || probeId >= DIO_PROBE_STANDARD_COUNT) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    DioProbe_Clear((uint8_t)probeId);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_DioProbeClearAll(scpi_t * context) {
    (void)context;
    DioProbe_ClearAll();
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_DioProbePipeline(scpi_t * context) {
    const char* modeStr;
    size_t modeLen;
    if (!SCPI_ParamCharacters(context, &modeStr, &modeLen, TRUE)) return SCPI_RES_ERR;
    DioProbeMode_t mode;
    if (!dioprobe_parse_mode(modeStr, modeLen, &mode)) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    DioProbe_SetPipeline(mode);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_DioProbeMap(scpi_t * context) {
    int32_t probeId, channel;
    if (!SCPI_ParamInt32(context, &probeId, TRUE)) return SCPI_RES_ERR;
    if (probeId < 0 || probeId >= DIO_PROBE_SLOTS) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    if (!SCPI_ParamInt32(context, &channel, TRUE)) return SCPI_RES_ERR;
    if (channel < 0 || channel > DIO_PROBE_MAX_DIO_CHANNEL) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    const char* modeStr;
    size_t modeLen;
    if (!SCPI_ParamCharacters(context, &modeStr, &modeLen, TRUE)) return SCPI_RES_ERR;
    DioProbeMode_t mode;
    if (!dioprobe_parse_mode(modeStr, modeLen, &mode)) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    if (!DioProbe_AssignToChannel((uint8_t)probeId, (uint8_t)channel, mode)) {
        SCPI_ExecutionError(context, "SYST:DIOP:ROUT: assign failed (PWM active or channel owned?)");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_DioProbeList(scpi_t * context) {
    for (uint8_t i = 0; i < DIO_PROBE_SLOTS; ++i) {
        DioProbeSlot_t s;
        DioProbe_GetSlot(i, &s);
        const char* compile = (i >= DIO_PROBE_ADHOC_FIRST) ? "yes" : "no";
        unsigned ch = (s.channel == 0xFF) ? 0xFFu : s.channel;
        scpi_printf(context, "probe %u: channel=%u mode=%s compile_time=%s\r\n",
                    (unsigned)i, ch, dioprobe_mode_name(s.mode), compile);
    }
    return SCPI_RES_OK;
}
#endif

static scpi_result_t SCPI_WincGateQ(scpi_t * context) {
    int status = 0;
    bool streaming_non_wifi = false;
    bool tcp_client = false;
    uint32_t delay_ms = 0;
    WincIdleGate_GetDebugState(&status, &streaming_non_wifi, &tcp_client, &delay_ms);
    const char* name;
    switch ((SYS_STATUS)status) {
        case SYS_STATUS_UNINITIALIZED: name = "UNINITIALIZED"; break;
        case SYS_STATUS_BUSY:          name = "BUSY";          break;
        case SYS_STATUS_READY:         name = "READY";         break;
        case SYS_STATUS_ERROR:         name = "ERROR";         break;
        default:                       name = "UNKNOWN";       break;
    }
    scpi_printf(context, "Status=%s\r\n", name);
    scpi_printf(context, "StatusValue=%d\r\n", status);
    scpi_printf(context, "StreamingNonWifi=%u\r\n", (unsigned)streaming_non_wifi);
    scpi_printf(context, "TcpClient=%u\r\n", (unsigned)tcp_client);
    scpi_printf(context, "ComputedDelayMs=%u\r\n", (unsigned)delay_ms);
    return SCPI_RES_OK;
}

/*
 * CONFigure:CAPabilities:APIVersion?
 * Returns the capability schema version byte so clients can dispatch
 * to the right parser before issuing any other capability query. See
 * Capabilities.h (DAQIFI_CAPABILITIES_VERSION) and issue #327.
 */
static scpi_result_t SCPI_CapabilitiesApiVersionGet(scpi_t * context) {
    SCPI_ResultUInt32(context, (uint32_t)DAQIFI_CAPABILITIES_VERSION);
    return SCPI_RES_OK;
}

/* -------- CONFigure:CAPabilities:JSON? emitter helpers -----------
 * Each helper emits one channel object with the schema shape
 *   { "id", "kind", "signal_type", ... }
 * Kept file-scope (not in Capabilities.c) because they're coupled
 * to the libscpi transport via scpi_printf. */

/* Design principle (see #327): emit client-actionable facts only.
 * No IC names, no module internals, no formula constants — just
 * "what can the client DO with this channel/pin/transport?" An
 * "extensions":{} escape hatch on each object reserves space for
 * vendor-specific or future fields that older clients MUST ignore.
 *
 * Chunked to stay under the 192-byte scpi_printf buffer per call. */

/* Render a double as a JSON number of bounded width, or as JSON null when it
 * has no JSON spelling. See the #1144 note at the calibration emission for
 * why both halves are load-bearing.
 *
 * FULL PRECISION, NOT %.6g. The precision here is a client-visible
 * contract: these are calibration coefficients, and a client converts raw
 * counts to volts with them. %.6g keeps six SIGNIFICANT digits, which is fine
 * for a slope like 0.0012207 but silently degrades one like 123.456789 to
 * 123.457 -- strictly WORSE than the %.6f it replaced for any value >= 1.
 * Up to 17 significant digits is the round-trip width of an IEEE-754 double,
 * and it is still bounded: the widest result is like
 * "-1.2345678901234567e-308", 24 characters.
 *
 * ⛔ BUT NOT A FIXED "%.17g" (#1364). That was this function until #1364, and
 * on this toolchain "%.17g" is not safe to emit. Measured on an NQ1: 0.09,
 * 0.13, 0.16 and even 0.5 came out as "<digits>/<digits>", for example
 * "0.09/99999999999999". The '/' is '0' - 1, a borrow the digit generation
 * dropped. That is not a JSON number, so json.loads rejected the WHOLE
 * document. 0.11 came out as "0.10999999999999999", which is valid JSON but
 * a different double. So the rendering is now daqifi_double_to_str
 * (Util/DoubleFmt.h), the libscpi getters' formatter: the shortest text that
 * reads back as exactly `v`, never anything but a plain decimal number. The
 * text is often shorter (0.1, not 0.10000000000000001), which a JSON client
 * cannot tell apart.
 *
 * #1375: that formatter used to choose among this toolchain's own `%g`
 * widths, and those are WRONG for most values needing 16-17 digits (and at
 * the range ends, #1144). Its digits now come from the vendored Ryu printer,
 * so every finite coefficient, DBL_MAX included, is rendered exactly.
 *
 * CAPJSON_DOUBLE_MIN is the smallest buffer that holds every output this
 * function can produce. Below it the function still emits valid JSON while
 * it can -- "null" needs five bytes -- and only below THAT is there nothing
 * honest left to write. */
#define CAPJSON_DOUBLE_MIN 25u
#define CAPJSON_NULL_MIN    5u   /* strlen("null") + NUL */

static void CapJsonDouble(char* out, size_t outLen, double v) {
    if (out == NULL || outLen < CAPJSON_NULL_MIN) {
        /* Not even "null" fits. Do NOT write a truncated token: a caller
         * passing a 3-byte buffer would otherwise get "nu", which is the
         * half-written literal this helper exists to prevent. Terminate if
         * there is anywhere to put a terminator and write nothing else --
         * the emission is then visibly missing a value rather than
         * carrying a corrupt one. No assert: this is unreachable from both
         * current callers (32 bytes each), and configASSERT is not
         * __DEBUG-gated on this port, so asserting here would trade a
         * caller's mistake for a field failure. */
        if (out != NULL && outLen > 0u) {
            out[0] = '\0';
        }
        return;
    }

    /* daqifi_double_to_str returns 0 when it wrote nothing: the exact
     * rendering does not fit outLen. For a finite value, anything it does
     * write is a complete JSON number, never truncated and never mangled
     * (#1364, #1375). So 0 is the one case to map to null.
     * Non-finite values never reach it: "inf"/"nan" are not JSON at any
     * width, and that function deliberately still writes them for the
     * libscpi getters. */
    size_t n = isfinite(v) ? daqifi_double_to_str(v, out, outLen) : 0u;

    /* The result IS checked, rather than cast away, because a half-written or
     * mangled number is precisely the defect this function exists to
     * prevent -- emitting one would reintroduce #1144 (or #1364) inside its
     * own fix. With outLen >= CAPJSON_DOUBLE_MIN a finite value never
     * reaches null. Below it the answer is the same as before: if no number
     * was written in full, there is no number to print, and "null" is valid
     * JSON where a broken literal is not. */
    if (n == 0u) {
        (void)snprintf(out, outLen, "null");
    }
}

static void EmitAinChannelJson(scpi_t* context,
                               const AInChannel* ch,
                               const AInRuntimeConfig* rt,
                               double moduleRangeSpan,
                               uint32_t scanOffsetTicks) {
    uint8_t id = ch->DaqifiAdcChannelId;
    bool    isTemperature     = false;
    bool    allowDifferential = false;
    bool    simultaneous      = false;   /* true = dedicated ADC, zero inter-channel skew */
    uint8_t resolutionBits    = 12;

    if (ch->Type == AIn_MC12bADC) {
        isTemperature     = ch->Config.MC12b.IsTemperatureSensor;
        allowDifferential = ch->Config.MC12b.AllowDifferential;
        simultaneous      = (ch->Config.MC12b.ChannelType == 1);
        resolutionBits    = 12;
    } else if (ch->Type == AIn_AD7609) {
        simultaneous   = true;   /* AD7609 converts all 8 channels together */
        resolutionBits = 18;
    }

    /* Terminal range depends on ADC type:
     *   - MC12b (NQ1): single-ended unipolar input, 0..span
     *   - AD7609 (NQ2/NQ3): true-differential bipolar input, ±(span/2)
     * Clients that need exact raw→volts use calibration.slope +
     * calibration.intercept regardless. */
    double rangeMin, rangeMax;
    if (ch->Type == AIn_MC12bADC) {
        rangeMin = 0.0;
        rangeMax = moduleRangeSpan;
    } else {
        rangeMin = -moduleRangeSpan / 2.0;
        rangeMax =  moduleRangeSpan / 2.0;
    }

    scpi_printf(context,
        "{\"id\":%u,\"kind\":\"analog-input\","
        "\"signal_type\":\"%s\",\"unit\":\"%s\","
        "\"resolution_bits\":%u,",
        (unsigned)id,
        isTemperature ? "temperature" : "voltage",
        isTemperature ? "Cel"         : "V",
        (unsigned)resolutionBits);

    /* #267 scan_offset_ticks — the companion fact to "simultaneous". That flag
     * says WHETHER a channel converts with the others; this says BY HOW MUCH it
     * does not. Units are timestamp-timer ticks, the same domain as
     * timing.timestamp_hz below, so a client divides by that one published rate
     * and needs to know nothing about the ADC clock.
     *
     * Per-channel rather than a parallel channel_timing_offsets[] array beside
     * "timing": the value IS a per-channel property, it belongs next to
     * "simultaneous" which a client already reads for exactly this question, and
     * a sibling array would impose an index<->channel alignment contract that
     * nothing in this schema enforces (channels[] mixes analog-input,
     * analog-output and digital-io, so the indices would not even be the
     * channel ids). Additive key — older clients ignore it, no schema_version
     * bump (see the escape-hatch note at the top of the blob).
     *
     * 0 has one meaning, "no deterministic offset applies", covering: a
     * simultaneous channel (Type 1 dedicated S&H, or AD7609) and a channel
     * the current configuration would not scan at all. The first input in
     * the scan is NOT among these (#1112 round-2, "One timing comment
     * preserves old semantics" — every scanned shared/Type-2 position,
     * including the first, carries its own nonzero acquisition aperture;
     * see MC12b_ChannelScanOffsetTicks). It describes the scan the device
     * would arm for the channel set enabled RIGHT NOW (the same scan
     * cap_terms.scan_bound_hz is computed for), so it is a fact about the
     * session a client is about to start, not a hypothetical. */
    scpi_printf(context,
        "\"simultaneous\":%s,\"differential\":%s,"
        "\"scan_offset_ticks\":%u,"
        "\"ranges\":[{\"min\":%.3f,\"max\":%.3f}],",
        simultaneous      ? "true" : "false",
        allowDifferential ? "true" : "false",
        (unsigned)scanOffsetTicks,
        rangeMin, rangeMax);

    /* #1054 (the read half of #904): CalM/CalB are 64-bit doubles -- two
     * 32-bit loads each on PIC32MZ (CLAUDE.md atomicity rules) -- and a
     * CONF:ADC:chanCALM/chanCALB setter on the OTHER SCPI transport can land
     * between them. #1048 makes the writes atomic, which does not stop a
     * reader straddling a completed write. Snapshot the pair under one
     * critical section so the advertised slope and intercept are untorn and
     * read at the same instant, then format outside it. */
    taskENTER_CRITICAL();
    double calM = rt->CalM;
    double calB = rt->CalB;
    taskEXIT_CRITICAL();

    /* #1144: these two are the only client-settable doubles in the blob
     * (CONFigure:ADC:chanCALM / chanCALB take any double), and %.6f is
     * unbounded, so their width is client-controlled. Two independent ways
     * that broke the document, both measured on an NQ1:
     *
     *   finite but huge -- chanCALB 0,1e300 made this one call need 233 of
     *   scpi_printf's 192 bytes (SCPIInterface.h:228). On overflow it writes
     *   the first 191 anyway, so the trailing "}" and "extensions":{}} never
     *   reach the wire: the object is left open and the next channel's "{"
     *   arrives after a comma. json.loads then fails at the NEXT object,
     *   pointing nowhere near the real cause.
     *
     *   non-finite -- chanCALB 0,1e400 is ACCEPTED and stored as inf (the
     *   getter reads back "inf"), and printf spells that "inf"/"nan", which
     *   is not JSON at any width. This one needs no truncation at all; the
     *   blob comes back SHORTER than clean and still will not parse.
     *
     * So bounding the width alone is not enough. CapJsonDouble caps it
     * (1e+300 is 6 characters, 24 worst case) while preserving the full
     * round-trip precision of a double -- see CapJsonDouble, where full
     * precision over 6 significant digits is a client-visible contract, not
     * a formatting preference, and where #1364 is why the width is chosen
     * by reading the text back -- and a non-finite value emits JSON null: the
     * field stays present for
     * clients that index it, and null is the honest spelling for "no
     * representable value here". Emitting a number we cannot spell, or
     * dropping the key, would both be worse.
     *
     * The %.3f "ranges" above are NOT this bug: those come from board
     * config, not from any setter, so their width is fixed at build time.
     * If a range ever becomes client-settable it acquires this defect and
     * should use this same helper. */
    /* 32 >= CAPJSON_DOUBLE_MIN (25). Two of these add 64 bytes to this
     * frame; CONF:CAP:JSON? is reachable on app_WifiTask, whose measured
     * peak is 780 of 1500 words, so 16 words of growth leaves the ~720-word
     * margin essentially unchanged. */
    char slopeText[32];
    char interceptText[32];
    CapJsonDouble(slopeText, sizeof(slopeText), calM);
    CapJsonDouble(interceptText, sizeof(interceptText), calB);

    scpi_printf(context,
        "\"calibration\":{\"model\":\"linear\","
        "\"user_override_supported\":true,"
        "\"slope\":%s,\"intercept\":%s},"
        "\"extensions\":{}}",
        slopeText, interceptText);
}

static void EmitAoutChannelJson(scpi_t* context,
                                const AOutChannel* ch,
                                const CapabilitiesAoutSummary* ao) {
    scpi_printf(context,
        "{\"id\":%u,\"kind\":\"analog-output\","
        "\"signal_type\":\"voltage\",\"unit\":\"V\","
        "\"resolution_bits\":%u,",
        (unsigned)ch->DaqifiDacChannelId,
        (unsigned)ao->resolutionBits);

    /* user_override_supported is false (#1202): since #993/#1002 every
     * CONF:DAC calibration command (CHANCALM/B, SAVE/LOAD[F]cal, USECal)
     * is routed to SCPI_NotImplemented and answers -200, so a client that
     * trusted true would be told it can do something every setter refuses. */
    scpi_printf(context,
        "\"ranges\":[{\"min\":%.3f,\"max\":%.3f}],"
        "\"calibration\":{\"model\":\"linear\","
        "\"user_override_supported\":false},"
        "\"extensions\":{}}",
        ao->moduleMinVoltage, ao->moduleMaxVoltage);
}

static void EmitDioChannelJson(scpi_t* context,
                               const DIOConfig* dio,
                               uint8_t channelIndex) {
    /* features{} only contains keys for features the pin actually
     * supports. Absent key = unavailable. Forward-compat:
     *   - new feature kinds (spi, uart, i2c, counter, trigger, …)
     *     just add a new key here and clients that know the key
     *     pick it up; older clients ignore it.
     *   - richer settings for existing features (e.g. PWM dead-time)
     *     go under the feature's own object.
     * "extensions":{} is the catch-all for vendor-specific keys. */
    scpi_printf(context,
        "{\"id\":%u,\"kind\":\"digital-io\","
        "\"features\":{\"input\":true,\"output\":true%s",
        (unsigned)channelIndex,
        dio->IsPwmCapable ? "," : "},\"extensions\":{}}");

    if (dio->IsPwmCapable) {
        /* PWM freq/res reflect OCMP HAL support
         * (HAL/DIO.c:DIO_PWMFrequencySet, 16-bit OCMP timer). The floor is
         * the one DIO:PWM:FREQ enforces (#902), not a literal. */
        scpi_printf(context,
            "\"pwm\":{\"min_freq_hz\":%u,\"max_freq_hz\":50000,"
            "\"resolution_bits\":16}},\"extensions\":{}}",
            (unsigned)DIO_PwmMinFrequencyHz());
    }
}

/*
 * CONFigure:CAPabilities:JSON?
 * Emits the unified V1 capability schema (see #327 and
 * Capabilities.h) for the current board. Includes identity,
 * per-channel capabilities, streaming, storage, power, transports,
 * and triggers blocks — enough that a client can render its UI
 * from the single query without hard-coding board variants.
 *
 * The schema version byte is DAQIFI_CAPABILITIES_VERSION; bump it
 * in Capabilities.h on breaking changes (see history comment
 * there for the evolution rules).
 *
 * Emission uses scpi_printf in chunks — each call writes directly
 * to the libscpi transport via interface->write. The 192-byte
 * per-call buffer is never exceeded because the helpers above
 * split each channel object across multiple calls.
 *
 * INVARIANT: boardFirmwareRev and boardHardwareRev come from
 * FIRMWARE_REVISION / HARDWARE_REVISION macros in version.h and
 * are version strings like "3.4.6b1" — no characters that need
 * JSON escaping (no `"`, `\`, or control chars). If a future
 * revision scheme introduces such characters, add a small JSON
 * string escaper before embedding these fields.
 */
/* #833: a fingerprint of the program image, so measurement data can tell two
 * builds of the SAME release apart.
 *
 * identity.firmware_rev is a release string ("3.7.2"), so every build between
 * two releases reports the same value -- two benchmark runs can carry an
 * identical repeatability triplet and have executed different firmware.
 *
 * CRC32 of program flash EXCLUDING the reserved settings region: the last
 * RESERVED_SETTINGS_SPACE bytes hold the NVM pages, so including them would
 * change the fingerprint every time a setting is saved.
 *
 * The length comes from the two SIZE macros, not from
 * (RESERVED_SETTINGS_ADDR - __KSEG0_PROGRAM_MEM_BASE). That subtraction is
 * correct today only because every term in the unparenthesised
 * daqifi_settings.h address macros is + or -; it would break the moment one
 * gained a parenthesis-sensitive operator. This form does not care.
 *
 * Lazy and cached: ~1.9 MB costs tens of ms -- fine once, not per query. Safe
 * straight-line because the watchdog is disabled (FWDTEN = OFF,
 * initialization.c). Erased flash reads as a stable 0xFF, so the unused tail
 * contributes a constant rather than making the value non-deterministic. */
/* Both operands are compile-time constants, so the relationship is settled
 * at build time rather than guarded at runtime: if the reserved settings
 * region ever grew to meet or exceed program flash, the length below would
 * underflow and the CRC would read far past the end of flash. Fail the
 * BUILD instead. */
_Static_assert(RESERVED_SETTINGS_SPACE < __KSEG0_PROGRAM_MEM_LENGTH,
               "#833: the reserved settings region must be smaller than"
               " program flash, or the image-CRC length underflows");

static uint32_t SCPI_FirmwareImageCrc32(void)
{
    /* volatile + a compiler barrier, NOT for atomicity -- a 32-bit aligned
     * access is already atomic on PIC32MZ, which is why the project declines
     * volatile-for-atomicity suggestions. The hazard here is ORDERING of two
     * DIFFERENT objects: USB SCPI (pri 7) and WiFi SCPI (pri 2) can both
     * reach this, and nothing stops the compiler publishing sComputed before
     * sCrc, which would let the other task read a zero CRC and report
     * 00000000 as a build fingerprint.
     *
     * No critical section: this runs for tens of ms, and disabling
     * interrupts for that long would wreck streaming. It does not need one
     * -- the function is PURE, so the worst a race can do is compute the
     * same value twice and store it twice, which is wasted work and not a
     * wrong answer. */
    static volatile uint32_t sCrc;
    static volatile bool sComputed = false;

    if (!sComputed) {
        const uint8_t *image = (const uint8_t *)__KSEG0_PROGRAM_MEM_BASE;
        const size_t len = (size_t)(__KSEG0_PROGRAM_MEM_LENGTH
                                    - RESERVED_SETTINGS_SPACE);
        uint32_t crc = CRC32_Compute(image, len);
        sCrc = crc;
        __asm__ __volatile__ ("" ::: "memory");   /* value before flag */
        sComputed = true;
    }
    return sCrc;
}

void SCPI_PrecomputeFirmwareImageCrc32(void)
{
    /* #1190 r3: the same fingerprint identifies the image a crash record was
     * written by, so a record that outlives a firmware update reads as
     * "previous". Published here, before the scheduler starts. */
    CrashRecord_SetImageId(SCPI_FirmwareImageCrc32());
}

static scpi_result_t SCPI_CapabilitiesJsonGet(scpi_t * context) {
    const tBoardConfig* cfg = BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    const tBoardRuntimeConfig* rt =
        (const tBoardRuntimeConfig*)BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_ALL_CONFIG);

    CapabilitiesAinSummary        ai;
    CapabilitiesAoutSummary       ao;
    CapabilitiesDioSummary        di;
    CapabilitiesStreamingSummary  st;
    CapabilitiesStorageSummary    stor;
    CapabilitiesPowerSummary      pw;
    CapabilitiesTransportsSummary tr;
    Capabilities_GetAinSummary(&ai);
    Capabilities_GetAoutSummary(&ao);
    Capabilities_GetDioSummary(&di);
    Capabilities_GetStreamingSummary(&st);
    /* current_max_rate_hz must reflect the cap for the interface the client will
     * actually stream on. When nobody has chosen an interface, START will
     * auto-detect this connection — so
     * advertise the cap for the DETECTED interface, computed WITHOUT mutating the
     * shared runtime config (#524 Qodo). Skip when there is no streaming
     * input (st.maxFreqHz == 0). */
    if (st.maxFreqHz > 0) {
        const StreamingRuntimeConfig* scq =
            BoardRunTimeConfig_Get(BOARDRUNTIME_STREAMING_CONFIGURATION);
        StreamingInterface effIf =
            SCPI_ResolveStartInterface(context, scq, NULL);     /* #1536 */
        /* #921: this recompute REPLACES the composite for effIf, so it must
         * replace the terms too -- otherwise the published terms would still
         * describe ActiveInterface while current_max_rate_hz describes effIf,
         * and min(terms) would not equal the composite whenever the two
         * interfaces have different transport (or SD-additive) coefficients. */
        StreamingCapTerms terms;
        memset(&terms, 0, sizeof(terms));
        uint32_t ifaceMaxHz = Streaming_ComputeMaxFreqTermsForConfigIface(effIf, &terms);
        /* Gate on the count THIS recompute used. st.maxFreqHz > 0 above came
         * from an earlier count inside Capabilities_GetStreamingSummary; the
         * other SCPI transport can disable the last channel in between, and the
         * zero-channel branch of the cap deliberately returns ISR_MAX rather
         * than 0. Without this check the blob would advertise a healthy rate,
         * and non-zero terms, for a device with no inputs. "Inputs" includes
         * DIO alone, which START accepts (#1202) -- the same predicate as
         * Capabilities_GetStreamingSummary, so the two gates cannot disagree. */
        if (Capabilities_HasStreamingInput(terms.totalChannels, terms.dioOn != 0u)) {
            st.maxFreqHz        = ifaceMaxHz;
            st.capAdcAdditiveHz = terms.adcAdditiveHz;
            st.capTransportHz   = terms.transportHz;
            st.capScanBoundHz   = terms.scanBoundHz;
            st.capSdAdditiveHz  = terms.sdAdditiveHz;
        } else {
            st.maxFreqHz        = 0;
            st.capAdcAdditiveHz = 0;
            st.capTransportHz   = 0;
            st.capScanBoundHz   = 0;
            st.capSdAdditiveHz  = 0;
        }
    }
    Capabilities_GetStorageSummary(&stor);
    Capabilities_GetPowerSummary(&pw);
    Capabilities_GetTransportsSummary(&tr);

    const char* variantName =
        (cfg->BoardVariant == 1) ? "NQ1" :
        (cfg->BoardVariant == 2) ? "NQ2" :
        (cfg->BoardVariant == 3) ? "NQ3" : "UNK";

    /* Each scpi_printf call is capped at 192 bytes by the helper's
     * internal buffer (see SCPIInterface.h). Chunks below are kept
     * well under that so there's headroom for longer firmware_rev
     * strings, larger variant codes, etc. */

    /* ---- Schema header + extensions escape hatch ----
     * "extensions":{} is a reserved object at every level clients
     * parse. Older clients MUST ignore unknown keys inside it; new
     * keys can be added without bumping schema_version. Breaking
     * changes (renames, removals, retypes) still require a
     * schema_version bump. */
    scpi_printf(context,
        "{\"schema_version\":%u,"
        "\"schema_uri\":\"https://daqifi.com/schemas/capability/v1\","
        "\"extensions\":{},",
        (unsigned)DAQIFI_CAPABILITIES_VERSION);

    /* ---- identity ----
     * Vendor/model/variant strings identify the product. USB VID/PID
     * live here (not transports) because they're device-identity
     * information the host uses for enumeration / driver matching,
     * not a configurable transport setting. */
    scpi_printf(context,
        "\"identity\":{\"vendor\":\"DAQiFi\",\"model\":\"Nyquist\","
        "\"variant\":\"%s\",",
        variantName);

    /* #1767: "build" is ONE literal so the image holds the contiguous text
     * "build":"release", which cut_release.sh's hex check looks for. */
    scpi_printf(context,
        "\"firmware_crc32\":\"%08lX\","
        "\"build\":\"" DAQIFI_BUILD_KIND_STR "\",",
        (unsigned long)SCPI_FirmwareImageCrc32());

    scpi_printf(context,
        "\"serial\":\"%llX\","
        "\"firmware_rev\":\"%s\",\"hardware_rev\":\"%s\",",
        (unsigned long long)cfg->boardSerialNumber,
        cfg->boardFirmwareRev,
        cfg->boardHardwareRev);

    scpi_printf(context,
        "\"usb\":{\"vid\":%u,\"pid\":%u,\"class\":\"CDC\"},",
        (unsigned)0x04D8,   /* Microchip VID (matches usb_device_init_data) */
        (unsigned)0xF794);  /* DAQiFi Nyquist PID */

    /* #908: factory-cal provenance. TWO KEYS ANSWERING TWO DIFFERENT
     * QUESTIONS -- they were both derived from one boolean, which is the
     * defect Qodo reported as item 3 ("failed saves report identity
     * defaults").
     *
     *   factory_present : is the factory NVM SLOT populated? True from boot's
     *                     factory-cal load, or as soon as a CONF:ADC:SAVEFcal
     *                     succeeds (CalSaveCommon clears the flag
     *                     immediately, so this need not wait for a reboot).
     *                     Unchanged -- the flag answers this correctly.
     *
     *   source          : which coefficients are IN EFFECT. The flag does not
     *                     answer this, and using it to do so reported NO
     *                     CALIBRATION after a FAILED SAVEFcal while the
     *                     unchanged non-identity coefficients were still
     *                     being applied to every reading.
     *
     * ⭐ source is now derived from the live runtime array plus the bank the
     * last successful load came from, and it has FOUR values. Two cannot
     * cover the reachable states -- enumerating {slot populated?, bank
     * selected, live coefficients identity?} gives 8 reachable combinations,
     * of which the old flag-only scheme misreported 5 and a two-valued
     * factory|none pair still misreported 2: with USECal 1 and real user
     * coefficients, "factory" is false and "none" is false, so a two-valued
     * key has no legal value for the state and must collapse it into a wrong
     * one. Verified on hardware rather than argued: with the factory bank at
     * CalM 1.25 and the user bank at 2.5, USECal 0 reports "factory" and
     * USECal 1 reports "user" -- the row a two-valued key cannot express.
     *
     * Operator ruling, 2026-10-25 (item 3), verbatim: "the three values are
     * fine, but perhaps identity should be \"none\" instead." Hence "none"
     * rather than "identity" on the wire. The internal helper keeps the name
     * daqifi_settings_CalIsIdentity: it describes the arithmetic, not the
     * reported value. The rename costs no compatibility -- origin/main emits
     * no source key at all, so this PR introduces it, and no client checkout
     * here reads it.
     *
     * Operator ruling, 2026-10-27: a FOURTH value, "unknown", for the
     * unstable-read path ONLY. The first three are all positive claims about
     * the coefficients; "unknown" is the absence of a claim, and mixing it in
     * with them is the one thing a reader of this list must not do.
     *
     *   "none"     : live CalM==1/CalB==0 on every channel, whatever the
     *                selection -- readings are unscaled. Note this is the
     *                honest answer for a factory bank that loaded fine and
     *                CONTAINS identity, which is the state of both bench
     *                boards on this station.
     *   "user"     : non-identity coefficients from the USER bank (USECal 1).
     *   "factory"  : non-identity coefficients from the FACTORY bank.
     *   "unknown"  : the seqlock reader could not obtain a coherent view in 3
     *                attempts, so NOTHING was established about the
     *                coefficients. ⛔ NOT a synonym for "none" and NOT an
     *                error: a client seeing it should re-query, never
     *                substitute a value. Reachable only while a bank load is
     *                in flight -- which is exactly when real coefficients are
     *                being installed, so reporting "none" here (what this did
     *                before r10) told a client the device was uncalibrated at
     *                the precise moment it was becoming calibrated.
     *
     * ⚠ chanCALM/chanCALB can still overlay individual channels after a load;
     * source then names the bank the overlay was applied on top of, which is
     * the closest true statement a single key can make about provenance.
     * The second closing brace closes identity{}. */
    /* #1185 r1: factory_present and factory_slot from ONE load, so the pair
     * is one the device actually had. */
    bool factoryCalMissing = false;
    const DaqifiFactorySlotState factorySlotState =
        daqifi_settings_GetFactoryCal(&factoryCalMissing);
    /* ONE coherent read, not two. Pairing CalIsIdentity() with
     * GetActiveCalBank() here let a higher-priority LOADcal/LOADFcal land
     * between them and produce a source the device never had -- codex-r6
     * findings 2+3. daqifi_settings_GetCalSource does both coherently. */
    /* ⚠ EVERY value spelled out, and `default` answers "unknown" -- NOT
     * "none". Both halves of that matter, and the previous form got both
     * wrong:
     *
     *   switch (...) { case FACTORY: ...; case USER: ...; default: "none"; }
     *
     * Adding DAQIFI_CAL_SOURCE_UNKNOWN to the enum would have been absorbed
     * SILENTLY by that `default` and reported as "none" -- the exact collapse
     * the new value exists to prevent -- and -Wswitch cannot warn, because a
     * `default` arm makes the switch exhaustive by definition. A reviewer
     * reading the enum would see four values and a switch that handles them
     * all.
     *
     * So: all four named, and the unreachable fallthrough reports "unknown"
     * because that is the fail-safe direction. An enum value this code has
     * never heard of is a thing we know nothing about, which is what "unknown"
     * says; "none" would assert the coefficients are identity on the strength
     * of a value we could not interpret. */
    const char * calSource;
    switch (daqifi_settings_GetCalSource(&rt->AInChannels)) {
        case DAQIFI_CAL_SOURCE_FACTORY: calSource = "factory"; break;
        case DAQIFI_CAL_SOURCE_USER:    calSource = "user";    break;
        case DAQIFI_CAL_SOURCE_NONE:    calSource = "none";    break;
        case DAQIFI_CAL_SOURCE_UNKNOWN: calSource = "unknown"; break;
        default:                        calSource = "unknown"; break;
    }
    /* #1185: factory_slot answers a THIRD question the two keys above
     * cannot -- WHY the slot is not populated: "blank" (erased, normal on a
     * new unit) vs "invalid" (holds data that failed validation, needs
     * attention). Every value spelled out; the fallthrough is "unknown",
     * never "blank", for the same reason as calSource above. Appended after
     * factory_present so existing parsers are unaffected. */
    const char * factorySlot;
    switch (factorySlotState) {
        case DAQIFI_FACTORY_SLOT_BLANK:   factorySlot = "blank";   break;
        case DAQIFI_FACTORY_SLOT_VALID:   factorySlot = "valid";   break;
        case DAQIFI_FACTORY_SLOT_INVALID: factorySlot = "invalid"; break;
        case DAQIFI_FACTORY_SLOT_UNKNOWN: factorySlot = "unknown"; break;
        default:                          factorySlot = "unknown"; break;
    }
    scpi_printf(context,
        "\"cal\":{\"factory_present\":%s,\"factory_slot\":\"%s\","
        "\"source\":\"%s\","
        "\"cal_channel_ids\":[",
        factoryCalMissing ? "false" : "true",
        factorySlot,
        calSource);

    /* #1272: every channel ID the calibration commands accept, store and
     * return -- the public inputs AND the monitoring channels 248..255 that
     * channels[] below deliberately omits (listing them there would advertise
     * them as inputs a client can use). A backup/restore client iterates
     * this list instead of hard-coding a per-variant ID table. The IDs are
     * the board config's DaqifiAdcChannelId: the same key
     * ADC_FindChannelIndex resolves for CONF:ADC:CHANCALM?, so the set is
     * exactly the IDs for which that query answers without error. Board
     * config is immutable, so no critical section is needed. */
    uint32_t calIdCount = (cfg->AInChannels.Size < MAX_AIN_CHANNEL)
        ? cfg->AInChannels.Size : MAX_AIN_CHANNEL;
    for (uint32_t i = 0; i < calIdCount; i++) {
        scpi_printf(context, "%s%u", (i == 0) ? "" : ",",
                    (unsigned)cfg->AInChannels.Data[i].DaqifiAdcChannelId);
    }
    scpi_printf(context, "]}},");

    /* ---- channels[] array (flat, kind-grouped) ----
     * Order: all analog-input first (sorted by DaqifiAdcChannelId
     * via board-config array order), then analog-output (by
     * DaqifiDacChannelId), then digital-io (by index). See
     * plan doc for the grouping contract. */
    scpi_printf(context, "\"channels\":[");
    bool firstEntry = true;

    /* AIn — public only. Bound the loop by the smaller of the
     * two arrays so a runtime-config shape mismatch can't walk
     * past the end of rt->AInChannels.Data[]. In practice both
     * arrays have MAX_AIN_CHANNEL (48) capacity and matching Size,
     * but defending the read is cheap. */
    uint32_t ainLoopCount = (cfg->AInChannels.Size < rt->AInChannels.Size)
        ? cfg->AInChannels.Size : rt->AInChannels.Size;

    /* #267: inputs for the per-channel scan_offset_ticks field. Read/computed
     * ONCE outside the loop — all session-wide, and taking them once keeps
     * EVERY channel's offset describing the SAME scan even if the other SCPI
     * transport changes the enabled-channel set or toggles OBDiag mid-
     * emission (Qodo /agentic_review, PR firmware#1112, "Channel timing can
     * describe wrong scan": MC12b_ChannelScanOffsetTicks used to rebuild the
     * scan mask itself, per channel, so two channels in one response could
     * disagree about which scan they were even part of).
     *
     * ainScanObDiag is exactly the includeMonitoring flag
     * Streaming_ComputeMaxFreqTermsForConfigIface passes when it builds the
     * session scan list for cap_terms.scan_bound_hz, so the offsets and that
     * bound describe one scan rather than two (a narrower residual window
     * against scan_bound_hz's OWN, separately-timed computation earlier in
     * this same query remains -- see MC12b_ChannelScanOffsetTicks' doc
     * comment for why closing it needs the streaming config-change claim,
     * which a read-only diagnostic query should not pay). TSTimerIndex is the
     * timestamp timer whose rate is published as timing.timestamp_hz below.
     * BoardRunTimeConfig_Get never returns NULL (documented, CLAUDE.md) --
     * no defensive check here, matching every other call site in this file
     * (e.g. streaming.c:752-758). */
    uint32_t ainScanTsHz =
        TimerApi_FrequencyGet(cfg->StreamingConfig.TSTimerIndex);
    StreamingRuntimeConfig* ainScanSdiag =
        BoardRunTimeConfig_Get(BOARDRUNTIME_STREAMING_CONFIGURATION);
    bool ainScanObDiag = (ainScanSdiag->OnboardDiagEnabled != 0);
    uint32_t ainScanCss1 = 0u, ainScanCss2 = 0u;
    (void)MC12b_ComputeScanList(true, ainScanObDiag,
                                &ainScanCss1, &ainScanCss2);
    /* #1112 round-1 fix: SAMC and the ADC clock dividers, snapshotted ONCE
     * alongside the css1/css2 scan list above (Qodo /agentic_review, PR
     * firmware#1112, round 1, "Snapshot SAMC before emitting channel
     * offsets" — MC12b_ChannelScanOffsetTicks used to reread ADCCON2.SAMC on
     * every call, and a CONF:ADC:SAMC:SHARed setter on the OTHER SCPI
     * transport is only rejected #116 MID-STREAM, so it is reachable between
     * two channels of this same idle-time query). */
    MC12b_ScanTimingSnapshot ainScanTiming = MC12b_CaptureScanTiming();

    for (uint32_t i = 0; i < ainLoopCount; i++) {
        const AInChannel* ch = &cfg->AInChannels.Data[i];
        bool isPublic =
            (ch->Type == AIn_MC12bADC && ch->Config.MC12b.IsPublic) ||
            (ch->Type == AIn_AD7609   && ch->Config.AD7609.IsPublic);
        if (!isPublic) continue;

        /* Module range feeds per-channel range emission. MC12b
         * channels belong to the single MC12b module (index 0 by
         * board-config convention); AD7609 is a separate module. */
        uint32_t modIdx = 0;
        for (uint32_t m = 0; m < cfg->AInModules.Size; m++) {
            if ((cfg->AInModules.Data[m].Type == ch->Type)) {
                modIdx = m;
                break;
            }
        }
        /* #1086 (the Range half of #904/#1054): Range is a 64-bit double
         * -- two 32-bit loads on PIC32MZ (CLAUDE.md atomicity rules) -- and
         * a CONF:ADC:RANGe setter on the OTHER SCPI transport can land
         * between them. That setter's store is atomic (#1086), which does
         * not stop a reader straddling a completed store, so copy it under a
         * minimal critical section and hand EmitAinChannelJson the local.
         *
         * Deliberately NOT folded into EmitAinChannelJson's CalM/CalB
         * section (#1054): that one lives in the callee, and a module's Range
         * and a channel's cal pair have independent writers, so nothing
         * needs them read at the same instant. This loop runs once per
         * public channel on a query path, not per sample. */
        double moduleRange = 0.0;
        if (modIdx < rt->AInModules.Size) {
            taskENTER_CRITICAL();
            moduleRange = rt->AInModules.Data[modIdx].Range;
            taskEXIT_CRITICAL();
        }

        if (!firstEntry) scpi_printf(context, ",");
        firstEntry = false;

        const AInRuntimeConfig* rc = &rt->AInChannels.Data[i];
        EmitAinChannelJson(context, ch, rc, moduleRange,
                           MC12b_ChannelScanOffsetTicks(ch, ainScanCss1,
                                                        ainScanCss2,
                                                        &ainScanTiming,
                                                        ainScanTsHz));
    }

    /* AOut — always emitted, just empty on boards without a DAC */
    for (uint32_t i = 0; i < cfg->AOutChannels.Size; i++) {
        if (!firstEntry) scpi_printf(context, ",");
        firstEntry = false;
        EmitAoutChannelJson(context, &cfg->AOutChannels.Data[i], &ao);
    }

    /* DIO — emitted in board-config array order, which equals
     * user-facing channel number by the DIOConfig invariant
     * documented in Capabilities.c. */
    for (uint32_t i = 0; i < cfg->DIOChannels.Size; i++) {
        if (!firstEntry) scpi_printf(context, ",");
        firstEntry = false;
        EmitDioChannelJson(context, &cfg->DIOChannels.Data[i], (uint8_t)i);
    }

    scpi_printf(context, "],");

    /* ---- streaming ----
     * Client-actionable facts: what encodings, which transports,
     * what sample rates, and — importantly — a predictive rate_model
     * so a client UI can preview "if the user enables this set of
     * channels, the max rate will be X Hz" without round-tripping
     * for every checkbox change. */
    scpi_printf(context,
        /* #619: csv_compact (SYST:STR:FORmat 3) is listed because this blob is
         * documented as the client's source of truth for what the device
         * supports. Adding an encoding the firmware accepts but never
         * advertises leaves every schema-following client unable to offer it.
         * Appended last so existing clients see their three unchanged. */
        "\"streaming\":{\"encodings\":[\"pb\",\"csv\",\"json\",\"csv_compact\"],"
        "\"transports\":[");
    {
        bool first = true;
        if (tr.usbSupported)  { scpi_printf(context, "\"usb\"");                     first = false; }
        if (tr.wifiSupported) { scpi_printf(context, first ? "\"wifi\"" : ",\"wifi\""); first = false; }
        if (stor.sdSupported) { scpi_printf(context, first ? "\"sd\""   : ",\"sd\"");                 }
    }

    /* Three rate tiers, each a different contract (see issue #344):
     *
     * - sample_rate_range_hz.max: the absolute ISR ceiling — hardware
     *   envelope, never achievable under real load.
     *
     * - conservative_envelope_hz: rate guaranteed zero-drop regardless
     *   of how the client configures channels / interface / encoder /
     *   DIO / OBDiag. Measured via the worst-case test in #344. A
     *   client that always picks this rate is never surprised.
     *
     * - current_max_rate_hz: device's authoritative cap for the
     *   channel set enabled right now. Reflects channel count/type
     *   AND the per-interface, per-format transport cap (#524), i.e.
     *   it now matches the rate StartStreamData actually applies.
     *   (DIO / OBDiag caps still not folded in — future work.)
     *
     * - rate_model: client-side formula for optimistic previews
     *   across hypothetical channel groupings. Channel-count only —
     *   real max for a committed configuration may be lower. Count
     *   channels[] entries with kind=="analog-input" and
     *   simultaneous==true to get simultaneous_count; count all
     *   enabled kind=="analog-input" to get total_count. DIO / AOut
     *   do not factor (DIO is amortized in per_tick_overhead; AOut
     *   is not streamed).
     *
     * rate_validation documents over-ask handling. As of #524: "error" —
     * StartStreamData REJECTS freq > current_max_rate_hz with SCPI error
     * -222 (+ LOG_E detail) and does NOT start; no silent rate change.
     * Clients MUST pre-validate against current_max_rate_hz, or handle the
     * error, before SYSTem:StartStreamData. (Benchmark mode bypasses.) */
    scpi_printf(context,
        "],\"sample_rate_range_hz\":{\"min\":1,\"max\":%u},"
        "\"conservative_envelope_hz\":%u,"
        "\"current_max_rate_hz\":%u,",
        (unsigned)st.isrMaxHz,
        (unsigned)cfg->CapabilitiesFlags.streamingConservativeEnvelopeHz,
        (unsigned)st.maxFreqHz);

    /* #921 cap_terms — the individual bounds current_max_rate_hz is the min()
     * of. Published because the composite alone cannot say WHICH term binds, so
     * a host escalating a rate (a cap re-fit campaign, say) had to re-derive the
     * terms by hand from streaming.h and guess how far it could safely go.
     * scan_bound_hz in particular is the FRM-documented scan-retrigger limit
     * (#539) — the one term that is a hardware safety bound rather than a
     * fitted throughput envelope — so a bench sweep can now cap itself at the
     * value the DEVICE reports instead of at the host's guess.
     *
     * The two guarantees a client may rely on — 0 means "not applicable" and
     * never a 0 Hz cap, and min(non-zero terms) == current_max_rate_hz — are
     * stated once, canonically, on StreamingCapTerms in streaming.h. Do not
     * restate them here; they are properties of how that struct is FILLED, not
     * of this emit, and a copy here would be the one to go stale.
     * test_921_cap_terms.py asserts both.
     *
     * Emitted as its own scpi_printf: the helper caps each call at 192 bytes
     * (SCPIInterface.h), and four %u of up to 10 digits plus 84 bytes of
     * literal would leave no headroom if appended to the chunk above.
     * These are ADDITIVE keys — older clients ignore unknown keys, so no
     * schema_version bump (see the escape-hatch note at the top of this blob). */
    scpi_printf(context,
        "\"cap_terms\":{\"adc_additive_hz\":%u,\"transport_hz\":%u,"
        "\"scan_bound_hz\":%u,\"sd_additive_hz\":%u},",
        (unsigned)st.capAdcAdditiveHz,
        (unsigned)st.capTransportHz,
        (unsigned)st.capScanBoundHz,
        (unsigned)st.capSdAdditiveHz);

    /* #730 timing block — the streaming timebase, so a client never has to
     * assume a clock or a prescale ratio, and can see the rate the hardware
     * ACTUALLY runs.
     *
     * Emitted here as well as in SYSTem:SYSInfoPB? (fields 70-72) because this
     * is the "render your UI from one query" surface; the PB route otherwise
     * forces a second round-trip just for timing. Same values, same helpers.
     *
     * - timestamp_hz / stream_timer_hz: divide them for the prescale ratio
     *   (4 today). Reported rather than derivable because the ratio is a
     *   PRESCALER ratio — clock-invariant across the 200/252 MHz configs —
     *   while the core-timer ratio would not be (see #731).
     * - timestamp_ticks_per_sample: exactly what the deferred task stamps with
     *   (#717 gStreamPeriodTicks), from the shared helper so it cannot drift.
     *   timestamp_hz is also the domain of each channel's scan_offset_ticks in
     *   channels[] above (#267) — every sample in a set carries ONE stamp, and
     *   that field is how far after it each input actually converted.
     * - actual_rate_millihz: the QUANTIZED rate. `Frequency` is what was asked
     *   for; the period register is an integer, so asking for 4500 Hz yields
     *   4498.714 Hz at 252 MHz (~286 ppm). Millihertz keeps it integral.
     * Both per-config values are 0 until a rate is configured.
     *
     * - pbclk_hz / pbclk_built_hz + clock_ok: #716. The PLL multiplier lives in
     *   a device Configuration Word, which our bootloader will not program (and
     *   which erratum 45 says cannot be self-programmed at all), so a device
     *   that took a firmware update keeps the PLL it was manufactured with
     *   while the application's PBxDIV write DOES apply. The two can therefore
     *   disagree, and the symptom is silent: every rate comes out scaled by
     *   pbclk_hz/pbclk_built_hz (0.794 for a 200 MHz unit running the 252 MHz
     *   image). Reported so a client or support engineer can SEE it instead of
     *   inferring it from a rate that looks 21% low. clock_ok=false means the
     *   unit needs a physical reprogram to reach its intended clock. */
    {
        StreamingRuntimeConfig* tcfg =
            BoardRunTimeConfig_Get(BOARDRUNTIME_STREAMING_CONFIGURATION);
        uint32_t tClockPeriod = (tcfg != NULL) ? tcfg->ClockPeriod : 0u;
        bool tConfigured = Streaming_IsRateConfigured();
        /* Split across two writes on purpose. scpi_printf has a 192-byte
         * buffer and truncates SILENTLY (SCPIInterface.h) — and truncation
         * here would drop the trailing comma before the next chunk, making
         * the whole capability response unparseable JSON rather than merely
         * short. As one call this expansion reaches 189 bytes on the shipped
         * 252 MHz build and 192 on the legacy 200 MHz build, i.e. from three
         * bytes of margin down to none (#740 audit). Two calls put both
         * halves under 110 bytes, so no plausible clock/rate combination can
         * reach the limit. */
        scpi_printf(context,
            "\"timing\":{\"timestamp_hz\":%u,\"stream_timer_hz\":%u,"
            "\"timestamp_ticks_per_sample\":%u,\"actual_rate_millihz\":%u,",
            (unsigned)TimerApi_FrequencyGet(cfg->StreamingConfig.TSTimerIndex),
            (unsigned)TimerApi_FrequencyGet(cfg->StreamingConfig.TimerIndex),
            (unsigned)(tConfigured
                ? Streaming_TimestampTicksPerSample(tClockPeriod) : 0u),
            (unsigned)(tConfigured
                ? Streaming_ActualRateMilliHz(tClockPeriod) : 0u));
        scpi_printf(context,
            "\"pbclk_hz\":%u,\"pbclk_built_hz\":%u,\"clock_ok\":%s},",
            (unsigned)TimerApi_PeripheralClockHz(),
            (unsigned)TIMER_CLOCK_FRQ_BUILT,
            TimerApi_ClockMatchesBuild() ? "true" : "false");
    }

    scpi_printf(context,
        "\"rate_model\":{\"formula\":"
        "\"min(absolute_max_hz,"
        " type1_aggregate_max_hz/simultaneous_count,"
        " per_tick_budget_hz/(per_tick_overhead+total_count))\",");

    scpi_printf(context,
        "\"absolute_max_hz\":%u,\"type1_aggregate_max_hz\":%u,"
        "\"per_tick_budget_hz\":%u,\"per_tick_overhead\":%u},",
        (unsigned)st.isrMaxHz,
        (unsigned)st.type1AggMaxHz,
        (unsigned)st.tickBudget,
        (unsigned)st.tickOverhead);

    scpi_printf(context, "\"rate_validation\":\"error\",");

    /* Numeric bounds are emitted from the same macros the setters validate
       against (USBCDC_WBUFFER_SIZE, ENCODER_BUFFER_MIN,
       MIN/MAX_AIN_SAMPLE_COUNT) so the advertised min/max can't drift from
       the enforced min/max. (The encoder + sample-pool setters additionally
       accept 0 as an auto sentinel — outside the emitted min/max by design,
       documented as a convention in the wiki schema + docs/MEMORY_ARCHITECTURE.md.) wifi/sd
       mins and the 65536 caps are literals in their setters too — keep them
       literal here to match. The SD cap is STREAMING_SD_CIRCULAR_MAX, the
       macro its setter validates against (#1631). */
    scpi_printf(context,
        "\"buffer_ranges_bytes\":{"
        "\"usb\":{\"min\":%u,\"max\":65536,\"default\":16384},"
        "\"wifi\":{\"min\":1400,\"max\":65536,\"default\":14000},",
        (unsigned)USBCDC_WBUFFER_SIZE);

    scpi_printf(context,
        "\"sd\":{\"min\":4096,\"max\":%u,\"default\":32768},"
        "\"encoder\":{\"min\":%u,\"max\":65536,\"default\":8192},"
        "\"sample_pool\":{\"min\":%u,\"max\":%u,\"default\":1100}},",
        (unsigned)STREAMING_SD_CIRCULAR_MAX,
        (unsigned)ENCODER_BUFFER_MIN, (unsigned)MIN_AIN_SAMPLE_COUNT,
        (unsigned)MAX_AIN_SAMPLE_COUNT);

    /* #1486: empty when the command that sets a pattern is not in the image. */
#if HOOK_TEST_PATTERN()
#define CAP_TEST_PATTERNS "0,1,2,3,4,5,6"
#else
#define CAP_TEST_PATTERNS ""
#endif
    scpi_printf(context,
        "\"test_patterns\":[" CAP_TEST_PATTERNS "],\"extensions\":{}},");

    /* ---- storage ----
     * Client cares about: can I write files, what filesystems do
     * you support, and what's the max file size I can expect
     * before the auto-split kicks in. */
    scpi_printf(context,
        "\"storage\":{\"sd_supported\":%s,"
        "\"filesystems\":[\"FAT32\"],"
        "\"max_file_size_bytes\":%llu,"
        "\"extensions\":{}},",
        stor.sdSupported ? "true" : "false",
        (unsigned long long)SD_CARD_MANAGER_FAT32_SAFE_MAX_FILE_SIZE);

    /* ---- power ----
     * Client cares about: where does this device take power from,
     * does it have a battery I should monitor, can it source 5V
     * (OTG) to peripherals. Charger IC, IIN-limit rungs, and
     * internal power-state enum values are firmware/datasheet
     * facts, not client-actionable — dropped. */
    scpi_printf(context, "\"power\":{\"sources\":[");
    {
        bool first = true;
        if (tr.usbSupported)           { scpi_printf(context, "\"usb\"");                               first = false; }
        if (pw.externalPowerSupported) { scpi_printf(context, first ? "\"external\"" : ",\"external\""); first = false; }
        if (pw.batteryPresent)         { scpi_printf(context, first ? "\"battery\""  : ",\"battery\"");                }
    }
    scpi_printf(context,
        "],\"battery_present\":%s,"
        "\"external_power_supported\":%s,"
        "\"otg_output_supported\":%s,"
        "\"extensions\":{}},",
        pw.batteryPresent ? "true" : "false",
        pw.externalPowerSupported ? "true" : "false",
        pw.otgSupported ? "true" : "false");

    /* ---- transports ----
     * Client-actionable facts per channel: what bands / security
     * modes am I restricted to, what port do I connect my command
     * stream on, what UDP port do I send discovery broadcasts to.
     * Internal chipset names and USB class (in identity.usb) are
     * not relevant here. */
    scpi_printf(context,
        "\"transports\":{"
        "\"usb\":{\"supported\":%s,\"extensions\":{}},",
        tr.usbSupported ? "true" : "false");

    scpi_printf(context,
        "\"wifi\":{\"supported\":%s,"
        "\"bands\":[\"2.4GHz\"],"
        "\"modes\":[\"sta\",\"ap\"],",
        tr.wifiSupported ? "true" : "false");

    scpi_printf(context,
        "\"security\":[\"open\",\"wpa\",\"wpa2\"],"
        "\"tcp_command_port\":%u,"
        "\"udp_announce_port\":%u,"
        "\"extensions\":{}},",
        (unsigned)DEFAULT_TCP_PORT,
        (unsigned)WIFI_MANAGER_UDP_LISTEN_PORT);

    scpi_printf(context,
        "\"ethernet\":{\"supported\":%s,\"extensions\":{}},"
        "\"serial_debug\":{\"supported\":%s,\"baud\":921600,"
        "\"extensions\":{}}},",
        tr.ethernetSupported ? "true" : "false",
        tr.serialDebugSupported ? "true" : "false");

    /* ---- triggers (stub for V1; no HW trigger feature yet) ----
     * When HW triggers ship, hardware_inputs[] fills with objects
     * describing each input (pin, supported edges, debounce). */
    scpi_printf(context,
        "\"triggers\":{\"hardware_inputs\":[],\"software\":true,"
        "\"extensions\":{}}}"
        "\r\n");

    return SCPI_RES_OK;
}

/**
 * #589 Tier-1 diagnostics: probe the shared SPI4 bus for an electrical jam
 * (sick SD card holding MISO with no chip select asserted).
 * Response: CLEAR | JAMMED | BUSY | INDETERMINATE, plus ",QUARANTINED"
 * and/or ",SUSPENDED".
 *
 * #589: SUSPENDED means app_SDCardTask is parked in APP_SD_STATE_SUSPENDED
 * because WiFi streaming (or a WiFi FW update, or the quarantine) owns SPI4 —
 * the SD stack is not being pumped, so every SD command is refused until the
 * owner releases the bus. Reported here rather than as a new command: this is
 * already the SPI-bus health query, and a client asking "why did my SD
 * command fail?" looks in exactly one place.
 */
// #285: human/machine name for each onboard diagnostic (monitoring) channel.
// The monitoring set is hardware-identical across NQ1/NQ2/NQ3 (defined once in
// CommonMonitoringChannels.h), so this map is variant-independent.
static const char* SCPI_DiagAdcChannelName(uint8_t channelId)
{
    switch (channelId) {
        case ADC_CHANNEL_3_3V:    return "3.3V";
        case ADC_CHANNEL_2_5VREF: return "2.5VREF";
        case ADC_CHANNEL_VBATT:   return "VBATT";
        case ADC_CHANNEL_5V:      return "5V";
        case ADC_CHANNEL_10V:     return "10V";
        case ADC_CHANNEL_TEMP:    return "TEMP";
        case ADC_CHANNEL_5VREF:   return "5VREF";
        case ADC_CHANNEL_VSYS:    return "VSYS";
        default:                  return NULL;
    }
}

// #285: SYSTem:DIAGnostic:ADC? — on-demand snapshot of the onboard diagnostic
// (MODULE7 monitoring) channels: rails/refs/battery. Grouped under the existing
// SYSTem:DIAGnostic:* namespace (alongside SPIBus health) per the lean-command
// rule. Returns the last-known BOARDDATA monitoring values (continuously
// refreshed by ADC_Tasks/MC12bADC_EosInterruptTask when idle) as
// comma-separated NAME=VOLTS pairs, terminated by AGE=<seconds since last diag
// scan> and STALE=<0|1>. Per the "inform on stale data" principle we never hide
// values — staleness is surfaced via AGE/STALE rather than an error. STALE=1
// when the values are not current (AdcDiag_IsStale, #1485): no scan since
// boot, an OBDiag=0 stream freezing the monitoring channels, or a last scan
// ADC_DIAG_STALE_AGE_SEC or more old -- as in standby, where no scan runs.
static scpi_result_t SCPI_DiagADCGet(scpi_t * context)
{
    AInArray* pAInConfig = BoardConfig_Get(BOARDCONFIG_AIN_CHANNELS, 0);
    AInRuntimeArray* pAInRuntime = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    StreamingRuntimeConfig* pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    size_t* pAInLatestSize = BoardData_Get(BOARDDATA_AIN_LATEST_SIZE, 0);
    size_t sampleCount = pAInLatestSize ? *pAInLatestSize : 0;
    const tPowerData *pPower = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    const bool standby = (pPower != NULL) && (pPower->powerState == STANDBY);

    /* #1485: in standby, take a fresh sample first. On success the snapshot
     * below is new, so AGE reads 0 and STALE 0; on failure it is the frozen
     * one, and AGE/STALE say so (#1493's rule) -- nothing is presented as
     * fresh that is not. */
    if (standby) {
        (void) Power_StandbyHealthSample();
    }

    char out[192];
    int len = 0;

    for (size_t i = 0; i < sampleCount && len < (int)sizeof(out); i++) {
        // Only enabled monitoring channels (ID >= ADC_CHANNEL_3_3V). TEMP is
        // runtime-disabled (PIC32MZ silicon errata) so it is skipped, giving a
        // deterministic set of rails across every variant.
        if (i >= pAInConfig->Size || i >= pAInRuntime->Size) break;
        uint8_t channelId = pAInConfig->Data[i].DaqifiAdcChannelId;
        if (channelId < ADC_CHANNEL_3_3V) continue;
        if (!pAInRuntime->Data[i].IsEnabled) continue;

        const char* name = SCPI_DiagAdcChannelName(channelId);
        if (name == NULL) continue;

        /* #1485: the 10V monitor does not follow its rail: with that rail
         * off in standby it read 10.69-11.22 V (one NQ1, 2026-12-14), above
         * its powered 8.9 V. A number there would be a silent wrong value. */
        if (standby && channelId == ADC_CHANNEL_10V) {
            len += snprintf(out + len, sizeof(out) - (size_t)len, "%s%s=NA",
                            (len > 0) ? "," : "", name);
            continue;
        }
        AInSample* sample = BoardData_Get(BOARDDATA_AIN_LATEST, i);
        double voltage = sample ? ADC_ConvertToVoltageByIndex(i, sample->Value)
                                : 0.0;
        len += snprintf(out + len, sizeof(out) - (size_t)len, "%s%s=%.4f",
                        (len > 0) ? "," : "", name, voltage);
    }

    // Age of the monitoring snapshot (seconds since the last completed diag
    // scan). -1 when no scan has run since boot.
    uint32_t lastDiagTick = ADC_GetLastDiagScanTick();
    long ageSec = -1;
    if (lastDiagTick > 0) {
        ageSec = (long)((xTaskGetTickCount() - lastDiagTick) / configTICK_RATE_HZ);
    }
    bool diagFrozen = (pStreamCfg != NULL) && pStreamCfg->Running &&
                      !pStreamCfg->OnboardDiagEnabled;
    bool stale = AdcDiag_IsStale(ageSec, diagFrozen);
    if (len < (int)sizeof(out)) {
        len += snprintf(out + len, sizeof(out) - (size_t)len,
                        "%sAGE=%ld,STALE=%d",
                        (len > 0) ? "," : "", ageSec, stale ? 1 : 0);
    }

    SCPI_ResultText(context, out);
    return SCPI_RES_OK;
}

#if HOOK_WINC_FAULT()
/* #1592: SYSTem:DIAGnostic:WINC:FAULT <kind>,<n> -- BENCH/TEST-ONLY fault
 * injection into the WINC's TX buffer handshake (m2m_hif.c hif_send()):
 *   1  the next n buffer requests (CTRL_2 writes) land, and their SPI response
 *      is then reported lost -- the bus fault that, resent, leaked a buffer
 *      per occurrence. A correct driver does not resend, and leaks nothing.
 *   2  the next n buffer requests are duplicated: the first grant is
 *      abandoned (leaked) and the buffer asked for again. ~50 leave the WINC
 *      with no TX buffers, which the zero-grant backstop must then reset.
 *   3  #1602: the next n WINC inits fail, the way a dead first SPI read
 *      fails them (nmdrv.c), which latches the WINC driver's error state.
 *      n is at most WINC_FAULT_INIT_MAX_N: each failure costs one reset
 *      and a backoff step (2 s doubling to 60 s).
 *   0  disarm all (n ignored but required).
 * Kinds 1 and 2 are ended by any WINC (re)initialisation; kind 3 is consumed
 * by them, one per init. Arming any kind disarms the others; a reboot ends
 * all of them.
 *
 * Its own command, not a value of SYST:STOR:SD:FAILNext: that one is SD's,
 * armed and consumed in the SD stack (drv_sdspi.c, sd_card_manager.c), and
 * every other SYSTem:DIAGnostic node is a read-only query. USB only, for the
 * reason FAILNext gives (SCPIStorageSD.c): it exists to break the device.
 * Both edges are logged, never deduplicated. Behind HOOK_WINC_FAULT(). */
#define WINC_FAULT_MAX_N 1000
/* kind 3: from a fresh episode, 2+4+8+16+32 s of backoff at most. A re-arm
 * inside an open episode continues its backoff, up to 60 s per failure. */
#define WINC_FAULT_INIT_MAX_N 5
static scpi_result_t SCPI_DiagWincFaultSet(scpi_t * context)
{
    int32_t kind, n;
    uint32_t unused, used, reinit;

    if (wifi_tcp_server_ContextIsTcp(context)) {
        LOG_E("SYST:DIAG:WINC:FAULT refused over TCP - USB only.");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    if (!SCPI_ParamInt32(context, &kind, TRUE) || !SCPI_ParamInt32(context, &n, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (kind < 0 || kind > 3 || n < 0 || n > WINC_FAULT_MAX_N
            || (kind == 3 && n > WINC_FAULT_INIT_MAX_N)) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    /* What the previous arm consumed (a count a WINC re-init does not clear),
     * how many driver re-inits happened since it, and what it left unused, so
     * a bench test measures its injections rather than infers them. A re-init
     * also clears the armed count, so "unused" alone cannot tell consumed
     * from cleared (#1592 r5). Read before the arm, which resets them. */
    hif_fault_report(&used, &reinit);
    unused = hif_fault_arm((uint8_t)kind, (uint32_t)n);
    if (kind == 0 || n == 0) {
        LOG_E("TEST HOOK SYST:DIAG:WINC:FAULT disarmed; %lu unused, %lu used, %lu reinit.",
              (unsigned long)unused, (unsigned long)used, (unsigned long)reinit);
    } else {
        LOG_E("TEST HOOK SYST:DIAG:WINC:FAULT %ld,%ld ARMED - WiFi faults injected. Bench use only.",
              (long)kind, (long)n);
    }
    return SCPI_RES_OK;
}
#endif

/* #1234: longest SYSTem:DIAGnostic:SPIBus:STATs? reply, every number at its
 * 10-digit maximum and both rings full, plus the NUL:
 *   the eleven #589/#925/#930/#1262 fields                         241
 *   ,WincAddExhTx= ,WincAddExhRx= (24 each)                         48
 *   ,WincAddExhLastMs=                                              28
 *   ,WincAddExhMs=  14 + 16 values + 15 ';'                        189
 *   ,WincAddRetryMax= 27  ,SdLongHolds= 23  ,SdLongHoldMaxMs= 27    77
 *   ,SdLongHoldsMs= 15 + 16 x "start/dur" (21) + 15 ';'            366
 *   ,SdLockHeldForMs= 27  ,NowMs= 17                                44
 *   #1337: ,SdAbortDrains= 25  ,SdAbortDrainTimeouts= 32
 *          ,SdAbortDequeued= 27  ,SdAbortRefused= 26
 *          ,SdAbortLateLandings= 31                                141
 *   NUL                                                              1
 * = 1135. Recompute this if a field is added;
 * tests/host/test_1337_spibus_stats_budget renders the worst case and requires
 * exactly this length. The reply is built below SPIBUS_STATS_SNAP_OFFSET and
 * the two snapshots above it (moved up from 1024 for #1337; ~230 B of
 * snapshots still end far below SCPI_RESPONSE_BUF_SIZE). */
#define SPIBUS_STATS_MAX_LEN      1135U
#define SPIBUS_STATS_SNAP_OFFSET  1136U
#define SPIBUS_STATS_EXH_SLOT     \
    ((sizeof(WDRV_WINC_SPI_EXHAUST_STATS) + 7U) & ~(size_t)7U)
_Static_assert(SPIBUS_STATS_MAX_LEN <= SPIBUS_STATS_SNAP_OFFSET,
               "SPIBus:STATs? reply overlaps its snapshots");
_Static_assert(SPIBUS_STATS_SNAP_OFFSET + SPIBUS_STATS_EXH_SLOT +
               sizeof(DRV_SPI_LOCK_TIMING) <= SCPI_RESPONSE_BUF_SIZE,
               "SPIBus:STATs? snapshots do not fit the shared buffer");
_Static_assert((SPIBUS_STATS_SNAP_OFFSET % 8U) == 0U,
               "SPIBus:STATs? snapshots must start 8-byte aligned (the buffer is)");

/* #1657: SYSTem:DIAGnostic:SPIBus:STATs? 1 -- the SD card-detect poll counters
 * alone. A damaged command on the shared bus turns the once-a-second CMD10
 * poll into a false "card removed"; these say whether that happens and what
 * the bus did just before (DRV_SDSPI_DETECT_STATS documents every field).
 * They are a view of their own, not appended to the default reply: appended
 * there they took its worst case to 1549 B, more than the smallest WiFi write
 * ring (STREAMING_WIFI_MIN, 1400 B) can ever hold, and each TCP write is all
 * or nothing. Longest reply, every number at its widest (10 digits):
 *   SdDetPolls= 21  ,SdDetFails= 22  ,SdDetFailR1= 23
 *   ,SdDetFailNoReply= 28  ,SdDetFailCmd= 24  ,SdDetFailCid= 24
 *   ,SdDetFailReleased= 29
 *   ,SdDetPollsAfterOther= 32  ,SdDetFailsAfterOther= 32
 *   ,SdDetPollsLastBit0= 30  ,SdDetFailsLastBit0= 30
 *   ,SdDetPollsUncaptured= 32  ,SdCsTrailTimeouts= 29              356
 *   ,SdDetLast= 11 + 8 x "K/HH" (4) + 7 ';'                         50
 *   ,SdWrAbortR1= 13 + 8 x "HH" (2) + 7 ';'                         36
 *   NUL                                                              1
 * = 443. Recompute this if a field is added;
 * tests/host/test_1337_spibus_stats_budget renders the worst case and requires
 * exactly this length. Built in the shared response buffer like the default
 * reply, with the snapshot at SPIBUS_STATS_SNAP_OFFSET. */
#define SPIBUS_SDDET_MAX_LEN      443U
_Static_assert(SPIBUS_SDDET_MAX_LEN <= SPIBUS_STATS_SNAP_OFFSET,
               "SPIBus:STATs? 1 reply overlaps its snapshot");
_Static_assert(SPIBUS_STATS_SNAP_OFFSET + sizeof(DRV_SDSPI_DETECT_STATS)
               <= SCPI_RESPONSE_BUF_SIZE,
               "SPIBus:STATs? 1 snapshot does not fit the shared buffer");

static scpi_result_t SpiBusSdDetectStatsGet(scpi_t * context)
{
    uint8_t* buf = SCPI_ResponseBuf_Take();
    if (buf == NULL) {
        return SCPI_RES_ERR;
    }
    char* out = (char*)buf;
    DRV_SDSPI_DETECT_STATS* ds =
            (DRV_SDSPI_DETECT_STATS*)(void*)(buf + SPIBUS_STATS_SNAP_OFFSET);
    DRV_SDSPI_GetDetectStats(DRV_SDSPI_INDEX_0, ds);

    /* Each append is bounded by the space left, and an over-length reply is an
     * error, never a cut-off one. */
    const size_t cap = SPIBUS_STATS_SNAP_OFFSET;
    size_t len;
    uint32_t i;
    int n = snprintf(out, cap,
                     "SdDetPolls=%lu,SdDetFails=%lu,SdDetFailR1=%lu,SdDetFailNoReply=%lu,"
                     "SdDetFailCmd=%lu,SdDetFailCid=%lu,SdDetFailReleased=%lu,"
                     "SdDetPollsAfterOther=%lu,"
                     "SdDetFailsAfterOther=%lu,SdDetPollsLastBit0=%lu,"
                     "SdDetFailsLastBit0=%lu,SdDetPollsUncaptured=%lu,"
                     "SdCsTrailTimeouts=%lu,SdDetLast=",
                     (unsigned long)ds->polls, (unsigned long)ds->fails,
                     (unsigned long)ds->failR1, (unsigned long)ds->failNoReply,
                     (unsigned long)ds->failCmd, (unsigned long)ds->failCid,
                     (unsigned long)ds->failReleased,
                     (unsigned long)ds->pollsAfterOther,
                     (unsigned long)ds->failsAfterOther,
                     (unsigned long)ds->pollsLastBit0,
                     (unsigned long)ds->failsLastBit0,
                     (unsigned long)ds->pollsUncaptured,
                     (unsigned long)ds->csTrailTimeouts);
    len = (n < 0) ? cap : (size_t)n;
    for (i = 0; (i < ds->ringCount) && (len < cap); i++) {
        n = snprintf(out + len, cap - len, (i == 0U) ? "%c/%02X" : ";%c/%02X",
                     (char)ds->ringKind[i], (unsigned)ds->ringR1[i]);
        len = (n < 0) ? cap : len + (size_t)n;
    }
    if (len < cap) {
        n = snprintf(out + len, cap - len, ",SdWrAbortR1=");
        len = (n < 0) ? cap : len + (size_t)n;
    }
    for (i = 0; (i < ds->wrR1Count) && (len < cap); i++) {
        n = snprintf(out + len, cap - len, (i == 0U) ? "%02X" : ";%02X",
                     (unsigned)ds->wrR1[i]);
        len = (n < 0) ? cap : len + (size_t)n;
    }
    if (len >= cap) {
        SCPI_ResponseBuf_Give();
        LOG_E("SPIBus:STATs? 1 reply over %u B; SPIBUS_SDDET_MAX_LEN is stale",
              (unsigned)cap);
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    /* A reply is several transport writes (the ',' delimiter, each quote, the
     * body; libscpi writes the line ending after this returns), and over TCP
     * each is all or nothing: behind a full ring one can be refused whole, so
     * the client may read "" or an unterminated value (#1689). A short write
     * is logged. It is not pushed as an SCPI error: over TCP an error is
     * echoed as a line of its own, which after a part-written reply would be
     * read as the reply to the next query. */
    const size_t want = strlen(out) + 2U + ((context->output_count > 0) ? 1U : 0U);
    const size_t got = SCPI_ResultText(context, out);
    SCPI_ResponseBuf_Give();
    if (ScpiBoundedWrite_IsShort(got, want)) {
        LOG_E("SPIBus:STATs? 1 reply cut short: %u of %u B written (#1689)",
              (unsigned)got, (unsigned)want);
    }
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_DiagSpiBusStatsGet(scpi_t * context)
{
    /* #1657: an optional view. Absent or 0 is the default reply below, as it
     * always was; 1 is the SD card-detect poll counters alone. The contract
     * for an optional integer is at SCPI_OptionalParamInt32 (SCPIInterface.h). */
    int32_t view = 0;
    if (SCPI_OptionalParamInt32(context, &view) == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (view == 1) {
        return SpiBusSdDetectStatsGet(context);
    }
    if (view != 0) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    extern void DRV_SPI_GetRejectCounters(uint32_t *stale, uint32_t *exclusive,
                                          uint32_t *lockFail, uint32_t *queueFull);
    extern uint32_t nm_spi_rsp_state_errors(void);   /* nmspi.h; #1262 */
    uint32_t st, ex, lk, qf;
    DRV_SPI_GetRejectCounters(&st, &ex, &lk, &qf);

    /* #925: the four Rej* counters above are a SHADOW of the bus state, not the
     * state. They move only when some other client attempts a transfer while
     * the lock is held, so they read exactly 0 for a lock that has been leaked
     * but not yet bumped into, and they climb during ordinary, correctly
     * released contention (the reject/retry dance test_589 documents). Neither
     * direction can be asserted on. The five fields below report the lock
     * itself, so a client can ask "is the shared bus stuck?" and get an answer
     * that does not depend on somebody else's traffic. */
    bool held = false, sdHolds = false;
    uint32_t holder = 0, depth = 0, recovered = 0, holdMaxMs = 0;
    SpiBusHealth_GetExclusive(&held, &holder, &depth);
    sdHolds = app_SDCard_HoldsSpiBus();
    recovered = app_SDCard_BusRecoveryCount();
    holdMaxMs = app_SDCard_BusHoldMaxMs();  // #930
    /* #1262: WiFi command-response state bytes that were not 0x00. The WINC
     * driver retries them silently; a nonzero count is the shared-bus
     * corruption #1262 traced to an SD card still driving MISO. */
    uint32_t rspErr = nm_spi_rsp_state_errors();

    /* #1234: WINC add-retry give-ups and shared-bus lock timing, so a WiFi
     * stall can be lined up against the SD hold behind it. All *Ms values are
     * milliseconds since boot from the 32-bit tick and wrap every ~49.7 days;
     * NowMs is sampled with them so a host can map them to its own clock. */
    WDRV_WINC_SPI_EXHAUST_STATS* exh;
    DRV_SPI_LOCK_TIMING* lt;

    /* The reply no longer fits a stack buffer (the WifiTask stack rule, #347),
     * so it is built in the shared response buffer. That buffer is guarded by
     * gScpiRespMutex (SCPI_ResponseBuf_Take/Give), so the USB and TCP SCPI
     * tasks cannot build into it at the same time; it is held across
     * SCPI_ResultText, which writes the text out before returning. The two
     * snapshots sit in the buffer's upper half, past the longest reply, to
     * keep ~230 B of structs off the same stack. */
    uint8_t* buf = SCPI_ResponseBuf_Take();
    if (buf == NULL) {
        return SCPI_RES_ERR;
    }
    char* out = (char*)buf;
    exh = (WDRV_WINC_SPI_EXHAUST_STATS*)(void*)(buf + SPIBUS_STATS_SNAP_OFFSET);
    lt = (DRV_SPI_LOCK_TIMING*)(void*)(buf + SPIBUS_STATS_SNAP_OFFSET +
                                       SPIBUS_STATS_EXH_SLOT);
    WDRV_WINC_SPI_GetExhaustStats(exh);
    DRV_SPI_GetLockTiming(lt);
    const uint32_t nowMs = (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS;

    /* Worst case: see SPIBUS_STATS_MAX_LEN. Each append is bounded by the
     * space left, and an over-length reply is an error, never a cut-off one. */
    size_t cap = SPIBUS_STATS_SNAP_OFFSET;
    int n = snprintf(out, cap,
             "RejStale=%lu,RejExclusive=%lu,RejLock=%lu,RejQueueFull=%lu,"
             "ExclusiveHeld=%u,ExclusiveDepth=%lu,ExclusiveHolder=%08lx,"
             "SdHoldsBus=%u,SdBusRecoveries=%lu,SdBusHoldMaxMs=%lu,"
             "WincRspErr=%lu,"
             "WincAddExhTx=%lu,WincAddExhRx=%lu,WincAddExhLastMs=%lu,"
             "WincAddExhMs=",
             (unsigned long)st, (unsigned long)ex, (unsigned long)lk,
             (unsigned long)qf,
             (unsigned)(held ? 1U : 0U), (unsigned long)depth,
             (unsigned long)holder,
             (unsigned)(sdHolds ? 1U : 0U), (unsigned long)recovered,
             (unsigned long)holdMaxMs, (unsigned long)rspErr,
             (unsigned long)exh->tx, (unsigned long)exh->rx,
             (unsigned long)exh->lastMs);
    size_t len = (n < 0) ? cap : (size_t)n;
    uint32_t i;
    for (i = 0; (i < exh->ringCount) && (len < cap); i++) {
        n = snprintf(out + len, cap - len, (i == 0U) ? "%lu" : ";%lu",
                     (unsigned long)exh->ringMs[i]);
        len = (n < 0) ? cap : len + (size_t)n;
    }
    if (len < cap) {
        n = snprintf(out + len, cap - len,
                     ",WincAddRetryMax=%lu,SdLongHolds=%lu,SdLongHoldMaxMs=%lu,"
                     "SdLongHoldsMs=",
                     (unsigned long)exh->retryMax, (unsigned long)lt->longHolds,
                     (unsigned long)lt->longHoldMaxMs);
        len = (n < 0) ? cap : len + (size_t)n;
    }
    for (i = 0; (i < lt->ringCount) && (len < cap); i++) {
        n = snprintf(out + len, cap - len, (i == 0U) ? "%lu/%lu" : ";%lu/%lu",
                     (unsigned long)lt->ring[i].startMs,
                     (unsigned long)lt->ring[i].durMs);
        len = (n < 0) ? cap : len + (size_t)n;
    }
    if (len < cap) {
        n = snprintf(out + len, cap - len, ",SdLockHeldForMs=%lu,NowMs=%lu",
                     (unsigned long)lt->heldForMs, (unsigned long)nowMs);
        len = (n < 0) ? cap : len + (size_t)n;
    }
    /* #1337: what the SD driver did about transfers its watchdog aborted, since
     * boot: held still for a running one (Drains), gave up waiting (Timeouts),
     * removed a queued one (Dequeued), failed a request at start (Refused), and
     * saw one finish after its abort (LateLandings). A healthy session moves
     * none of them. */
    if (len < cap) {
        DRV_SDSPI_ABORT_STATS ab;
        DRV_SDSPI_GetAbortStats(DRV_SDSPI_INDEX_0, &ab);
        n = snprintf(out + len, cap - len,
                     ",SdAbortDrains=%lu,SdAbortDrainTimeouts=%lu,SdAbortDequeued=%lu,"
                     "SdAbortRefused=%lu,SdAbortLateLandings=%lu",
                     (unsigned long)ab.drains, (unsigned long)ab.drainTimeouts,
                     (unsigned long)ab.dequeued, (unsigned long)ab.refused,
                     (unsigned long)ab.lateLandings);
        len = (n < 0) ? cap : len + (size_t)n;
    }
    if (len >= cap) {
        SCPI_ResponseBuf_Give();
        LOG_E("SPIBus:STATs? reply over %u B; SPIBUS_STATS_MAX_LEN is stale",
              (unsigned)cap);
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    SCPI_ResultText(context, out);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

// #658: CROSScs?/MISOFight? are *invasive* diagnostics — they manually assert
// WDRV_WINC_SS_PIN and clock bytes on the shared SPI4 bus. Their only prior
// guard was a sampled CS-high read, a TOCTOU: the WINC driver can begin a
// transfer between that check and the probe's manual CS-drive + clocking,
// corrupting a live WINC (or SD) transaction. Gate them behind "nothing else
// owns SPI4":
//   - WiFi in deep power-down (#637): the WINC is held in shutdown and cannot
//     start a transfer. The caller must let LAN:POWer 0 settle (its DEINIT
//     teardown is queued, not synchronous) before probing — the documented
//     diagnostic workflow. This is option 1 of #658; the DRV_SPI exclusive
//     lock (option 2) is the deferred belt-and-suspenders for the teardown
//     micro-window. The gate is a strict improvement over the prior no-gate.
//   - no active streaming on any interface (SD streaming rides the same SPI4);
//   - the SD manager idle — a non-streaming SD file op (write/delete/format/
//     list/read) also owns SPI4 (#658 review catch).
// Passive probes (STATs?, SPIBus? via ProbeJam/ProbeActive) stay ungated.
static bool DiagInvasiveSpiProbeAllowed(void)
{
    return wifi_manager_IsPoweredOff()
        && !Streaming_IsActiveOnWifiInterface()
        && !Streaming_IsActiveOnNonWifiInterface()
        && !sd_card_manager_IsBusy();
}

static scpi_result_t SCPI_DiagSpiBusMisoFightGet(scpi_t * context)
{
    if (!DiagInvasiveSpiProbeAllowed())
    {
        SCPI_ExecutionError(context,
            "DIAG:SPIBus:MISOFight: invasive probe requires WiFi powered down and streaming stopped");
        return SCPI_RES_ERR;
    }
    SCPI_ResultUInt32(context, SpiBusHealth_ProbeMisoFight());
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_DiagSpiBusCrossCsGet(scpi_t * context)
{
    if (!DiagInvasiveSpiProbeAllowed())
    {
        SCPI_ExecutionError(context,
            "DIAG:SPIBus:CROSScs: invasive probe requires WiFi powered down and streaming stopped");
        return SCPI_RES_ERR;
    }
    SpiBusHealthResult_t r = SpiBusHealth_ProbeCrossCs();
    SCPI_ResultText(context,
        (r == SPI_BUS_CLEAR) ? "CLEAR" :
        (r == SPI_BUS_JAMMED) ? "RESPONSE" :
        (r == SPI_BUS_BUSY) ? "BUSY" : "INDETERMINATE");
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_DiagSpiBusGet(scpi_t * context)
{
    SpiBusHealthResult_t r = SpiBusHealth_ProbeJam();
    if (r == SPI_BUS_CLEAR)
    {
        r = SpiBusHealth_ProbeActive();  // idle-clear != transfer-clear (#589 Tier 1b)
    }
    const char *txt = (r == SPI_BUS_CLEAR) ? "CLEAR" :
                      (r == SPI_BUS_JAMMED) ? "JAMMED" :
                      (r == SPI_BUS_BUSY) ? "BUSY" : "INDETERMINATE";
    char out[64];
    snprintf(out, sizeof(out), "%s%s%s", txt,
             SpiBusHealth_IsSdQuarantined() ? ",QUARANTINED" : "",
             SpiBusHealth_IsSdSuspended() ? ",SUSPENDED" : "");
    SCPI_ResultText(context, out);
    return SCPI_RES_OK;
}

static const scpi_command_t scpi_commands[] = {
    // Build into libscpi
    {.pattern = "*CLS", .callback = SCPI_CoreCls, .tag = SCPI_MAXP(0),},
    {.pattern = "*ESE", .callback = SCPI_CoreEse, .tag = SCPI_MAXP(1),},
    {.pattern = "*ESE?", .callback = SCPI_CoreEseQ, .tag = SCPI_MAXP(0),},
    {.pattern = "*ESR?", .callback = SCPI_CoreEsrQ, .tag = SCPI_MAXP(0),},
    {.pattern = "*IDN?", .callback = SCPI_CoreIdnQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "*OPC", .callback = SCPI_CoreOpc, .tag = SCPI_MAXP(0),},
    {.pattern = "*OPC?", .callback = SCPI_CoreOpcQ, .tag = SCPI_MAXP(0),},
    // *RST → SCPI_Reset directly. libscpi's SCPI_CoreRst dispatches to
    // interface->reset, which is NULL on both USB CDC and TCP server
    // scpi_interface_t structs — going through CoreRst would no-op.
    {.pattern = "*RST", .callback = SCPI_Reset, .tag = SCPI_MAXP(0),},
    {.pattern = "*SRE", .callback = SCPI_CoreSre, .tag = SCPI_MAXP(1),},
    {.pattern = "*SRE?", .callback = SCPI_CoreSreQ, .tag = SCPI_MAXP(0),},
    {.pattern = "*STB?", .callback = SCPI_CoreStbQ, .tag = SCPI_MAXP(0),},
    {.pattern = "*TST?", .callback = SCPI_CoreTstQ, .tag = SCPI_MAXP(0),},
    {.pattern = "*WAI", .callback = SCPI_CoreWai, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:ERRor?", .callback = SCPI_SystemErrorNextQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:ERRor:NEXT?", .callback = SCPI_SystemErrorNextQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:ERRor:COUNt?", .callback = SCPI_SystemErrorCountQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:VERSion?", .callback = SCPI_SystemVersionQ, .tag = SCPI_MAXP(0),},
    {.pattern = "STATus:QUEStionable?", .callback = SCPI_QuesEventQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "STATus:QUEStionable:EVENt?", .callback = SCPI_QuesEventQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "STATus:QUEStionable:ENABle", .callback = SCPI_StatusQuestionableEnable, .tag = SCPI_MAXP(1),},
    {.pattern = "STATus:QUEStionable:ENABle?", .callback = SCPI_StatusQuestionableEnableQ, .tag = SCPI_MAXP(0),},
    {.pattern = "STATus:PRESet", .callback = SCPI_StatusPreset, .tag = SCPI_MAXP(0),},

    //    // System
    {.pattern = "SYSTem:REboot", .callback = SCPI_Reset, .tag = SCPI_MAXP(0),},
    {.pattern = "HELP", .callback = SCPI_Help, .tag = SCPI_MAXP(0),},
    /* Allowed mid-session: a client discovering or connecting to a board that
     * is still recording sends ECHO -1 then SYSInfoPB? (desktop 3.3.0).
     * SYSInfoPB? reads RAM only (tools/lint/scpi_stream_gate.py walks it) and
     * refuses on the transport carrying the stream; SCPI_SetEcho gates every
     * value but -1 itself (fw#1635). */
    {.pattern = "SYSTem:SYSInfoPB?", .callback = SCPI_SysInfoGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "SYSTem:INFo?", .callback = SCPI_SysInfoTextGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:LOG?", .callback = SCPI_SysLogGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:LOG:TEST", .callback = SCPI_SysLogTest, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:LOG:CLEar", .callback = SCPI_SysLogClear, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:LOG:LEVel", .callback = SCPI_SysLogLevelSet, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:LOG:LEVel?", .callback = SCPI_SysLogLevelGet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:LOG:LEVel:ALL", .callback = SCPI_SysLogLevelAllSet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:LOG:CMDHistory?", .callback = SCPI_GetCommandHistory, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:ECHO", .callback = SCPI_SetEcho, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "SYSTem:ECHO?", .callback = SCPI_GetEcho, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:IDENtify", .callback = SCPI_SetIdentify, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:IDENtify?", .callback = SCPI_GetIdentify, .tag = SCPI_MAXP(0),},
    //    {.pattern = "SYSTem:NVMRead?", .callback = SCPI_NVMRead, },  
    //    {.pattern = "SYSTem:NVMWrite", .callback = SCPI_NVMWrite, }, 
    //    {.pattern = "SYSTem:NVMErasePage", .callback = SCPI_NVMErasePage, },
    {.pattern = "SYSTem:FORceBoot", .callback = SCPI_ForceBootloader, .tag = SCPI_MAXP(0),},
    // USB transparent mode — new namespace form is canonical; legacy alias kept for back-compat (#311 round 3).
    {.pattern = "SYSTem:USB:TRANSparent:MODE", .callback = SCPI_UsbSetTransparentMode, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:USB:SetTransparentMode", .callback = SCPI_UsbSetTransparentMode, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:SERialNUMber?", .callback = SCPI_GetSerialNumber, .tag = SCPI_MAXP(0),},

    // Operation status registers (library-provided, returns 0 until firmware sets condition bits)
    // Per SCPI standard, bare "STATus:OPERation?" defaults to the Event register (clears on read).
    // See libscpi test_parser.c: pattern "STATus:OPERation[:EVENt]?" -> SCPI_StatusOperationEventQ
    {.pattern = "STATus:OPERation?", .callback = SCPI_OperEventQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "STATus:OPERation:EVENt?", .callback = SCPI_OperEventQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "STATus:OPERation:CONDition?", .callback = SCPI_OperConditionQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "STATus:OPERation:ENABle", .callback = SCPI_StatusOperationEnable, .tag = SCPI_MAXP(1),},
    {.pattern = "STATus:OPERation:ENABle?", .callback = SCPI_StatusOperationEnableQ, .tag = SCPI_MAXP(0),},
    // Questionable status condition (completes the set already registered above)
    {.pattern = "STATus:QUEStionable:CONDition?", .callback = SCPI_QuesConditionQ, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    //    {.pattern = "SYSTem:COMMunication:TCPIP:CONTROL?", .callback = SCPI_NotImplemented, },

    // Power
    {.pattern = "SYSTem:POWer:SOURce?", .callback = SCPI_PowerSourceGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:BAT:LEVel?", .callback = SCPI_BatteryLevelGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:POWer:STATe?", .callback = SCPI_GetPowerState, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:POWer:STATe", .callback = SCPI_SetPowerState, .tag = SCPI_TAG_STANDBY | SCPI_MAXP(1),},
    {.pattern = "SYSTem:POWer:AUTO:EXTernal?", .callback = SCPI_GetAutoExtPower, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:POWer:AUTO:EXTernal", .callback = SCPI_SetAutoExtPower, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:POWer:AUTOOn", .callback = SCPI_SetAutoPowerOnUsb, .tag = SCPI_MAXP(1),},      // #454
    {.pattern = "SYSTem:POWer:AUTOOn?", .callback = SCPI_GetAutoPowerOnUsb, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:POWer:AUTOOn:SAVE", .callback = SCPI_SaveAutoPowerOnUsb, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:POWer:AUTOOn:LOAD", .callback = SCPI_LoadAutoPowerOnUsb, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:POWer:BQ:REGisters?", .callback = SCPI_GetBQRegisters, .tag = SCPI_MAXP(0),},
#if HOOK_BQ_ILIM()
    {.pattern = "SYSTem:POWer:BQ:ILIM", .callback = SCPI_SetBQILim, .tag = SCPI_MAXP(1),},
#endif
#if HOOK_BQ_DPDM()
    {.pattern = "SYSTem:POWer:BQ:DPDM", .callback = SCPI_ForceDPDM, .tag = SCPI_MAXP(0),},
#endif
    {.pattern = "SYSTem:POWer:BQ:DIAGnostics?", .callback = SCPI_GetBQDiagnostics, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:POWer:BQ:FAULT:CLEar", .callback = SCPI_ClearBQFaults, .tag = SCPI_MAXP(0),},
    // OTG commands disabled - OTG mode is managed automatically by the power system
    // When external power is present, OTG is always disabled for safety
    // When on battery power, OTG is controlled by the board configuration
    // Manual control could be enabled in future if needed for testing
    // {.pattern = "SYSTem:POWer:OTG?", .callback = SCPI_GetOTGMode,},
    // {.pattern = "SYSTem:POWer:OTG", .callback = SCPI_SetOTGMode,},
#if HOOK_FORCE_5V5()
    {.pattern = "SYSTem:FORce5V5POWer:STATe", .callback = SCPI_Force5v5PowerStateSet, .tag = SCPI_MAXP(1),},
#endif

    // DIO
    {.pattern = "DIO:PORt:DIRection", .callback = SCPI_GPIODirectionSet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),},
    {.pattern = "DIO:PORt:DIRection?", .callback = SCPI_GPIODirectionGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "DIO:PORt:STATe", .callback = SCPI_GPIOStateSet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),},
    {.pattern = "DIO:PORt:STATe?", .callback = SCPI_GPIOStateGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "DIO:PORt:ENAble", .callback = SCPI_GPIOEnableSet, .tag = SCPI_MAXP(1),},
    {.pattern = "DIO:PORt:ENAble?", .callback = SCPI_GPIOEnableGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "DIO:CLOCk:CONFig", .callback = SCPI_DioClockConfig, .tag = SCPI_MAXP(2),},
    {.pattern = "DIO:CLOCk:ENAble", .callback = SCPI_DioClockEnable, .tag = SCPI_MAXP(2),},
    {.pattern = "DIO:CLOCk?", .callback = SCPI_DioClockGet, .tag = SCPI_MAXP(1),},
    {.pattern = "DIO:EVENt:ENAble", .callback = SCPI_DioEventEnable, .tag = SCPI_MAXP(2),},
    {.pattern = "DIO:EVENt:ENAble?", .callback = SCPI_DioEventEnableGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "DIO:EVENt:COUNt?", .callback = SCPI_DioEventCount, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "DIO:EVENt:NEXT?", .callback = SCPI_DioEventNext, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "DIO:COUNter:ENAble", .callback = SCPI_DioCounterEnable, .tag = SCPI_MAXP(2),},
    {.pattern = "DIO:COUNter:ENAble?", .callback = SCPI_DioCounterEnableGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "DIO:COUNter?", .callback = SCPI_DioCounterGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "DIO:COUNter:CLEar", .callback = SCPI_DioCounterClear, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "DIO:MEASure:FREQuency?", .callback = SCPI_DioMeasFrequency, .tag = SCPI_MAXP(2),},
    {.pattern = "DIO:MEASure:PERiod?", .callback = SCPI_DioMeasPeriod, .tag = SCPI_MAXP(1),},
    {.pattern = "DIO:MEASure:PWIDth?", .callback = SCPI_DioMeasPulseWidth, .tag = SCPI_MAXP(2),},
    {.pattern = "DIO:MEASure:DUTY?", .callback = SCPI_DioMeasDuty, .tag = SCPI_MAXP(1),},
    {.pattern = "PWM:CHannel:ENable", .callback = SCPI_PWMChannelEnableSet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),},
    {.pattern = "PWM:CHannel:ENable?", .callback = SCPI_PWMChannelEnableGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "PWM:CHannel:FREQuency", .callback = SCPI_PWMChannelFrequencySet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),},
    {.pattern = "PWM:CHannel:FREQuency?", .callback = SCPI_PWMChannelFrequencyGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "PWM:CHannel:DUTY", .callback = SCPI_PWMChannelDUTYSet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),},
    {.pattern = "PWM:CHannel:DUTY?", .callback = SCPI_PWMChannelDUTYGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    //    // Wifi
    {.pattern = "SYSTem:COMMunicate:LAN:ENAbled?", .callback = SCPI_LANEnabledGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:ENAbled", .callback = SCPI_LANEnabledSet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:LAN:POWer?", .callback = SCPI_LANPowerGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},  // #334
    {.pattern = "SYSTem:COMMunicate:LAN:POWer", .callback = SCPI_LANPowerSet, .tag = SCPI_MAXP(1),},   // #334
    {.pattern = "SYSTem:COMMunicate:LAN:NETType?", .callback = SCPI_LANNetModeGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    //    {.pattern = "SYSTem:COMMunicate:LAN:AvNETType?", .callback = SCPI_LANAVNetTypeGet, },
    {.pattern = "SYSTem:COMMunicate:LAN:NETType", .callback = SCPI_LANNetModeSet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:LAN:HIDden?", .callback = SCPI_LANHiddenGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:HIDden", .callback = SCPI_LANHiddenSet, .tag = SCPI_MAXP(1),},
    //    {.pattern = "SYSTem:COMMunicate:LAN:IPV6?", .callback = SCPI_LANIpv6Get, },
    //    {.pattern = "SYSTem:COMMunicate:LAN:IPV6", .callback = SCPI_LANIpv6Set, },
    {.pattern = "SYSTem:COMMunicate:LAN:ADDRess?", .callback = SCPI_LANAddrGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:ADDRess", .callback = SCPI_LANAddrSet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:LAN:CONFigure:ADDRess?", .callback = SCPI_LANConfAddrGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:MASK?", .callback = SCPI_LANMaskGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:MASK", .callback = SCPI_LANMaskSet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:LAN:CONFigure:MASK?", .callback = SCPI_LANConfMaskGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:GATEway?", .callback = SCPI_LANGatewayGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:GATEway", .callback = SCPI_LANGatewaySet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:LAN:CONFigure:GATEway?", .callback = SCPI_LANConfGatewayGet, .tag = SCPI_MAXP(0),},
    //    {.pattern = "SYSTem:COMMunicate:LAN:DNS1?", .callback = SCPI_LANDns1Get, },
    {.pattern = "SYSTem:COMMunicate:LAN:DNS1", .callback = SCPI_NotImplemented,},
    {.pattern = "SYSTem:COMMunicate:LAN:DNS2?", .callback = SCPI_NotImplemented,},
    {.pattern = "SYSTem:COMMunicate:LAN:DNS2", .callback = SCPI_NotImplemented,},
    {.pattern = "SYSTem:COMMunicate:LAN:MAC?", .callback = SCPI_LANMacGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:MAC", .callback = SCPI_NotImplemented,},
    /* #951: implemented on the slot that was already registered (and already
     * documented) against SCPI_NotImplemented, so this costs no new command
     * table entry. Reply is a bare mnemonic -- match it WHOLE, not by prefix:
     *   INIT       WINC bring-up in progress; transient, poll again
     *   INITFAULT  WINC answers SPI but m2m_wifi_init_start never completed.
     *              #1602: the firmware now resets the WINC and retries with a
     *              backoff (2 s doubling to 60 s). It reads INITFAULT for the
     *              whole episode, backoff included, and INIT while a retry's
     *              init runs; it clears when an init succeeds.
     *              STATS? WincInitFaultResets counts the resets.
     *   NOLINK     radio up; STA not associated, or the soft-AP never started
     *   APIDLE     soft-AP up and BEACONING with nobody on it -- no station
     *              associated and no TCP client
     *   CONNECTED  a peer is attached: STA associated to an AP, or a station
     *              associated to our soft-AP (a TCP client also reaches this).
     *              NOT split on 'has a TCP client' -- see SCPILAN.c for why
     *              the state flags cannot support that split
     * WiFi disabled/deinitialised is refused with -200 by the shared LAN-getter
     * ready gate rather than reported, as with every other LAN getter. Full
     * contract: SCPI_LANConnectedGet in SCPILAN.c, and the wiki. */
    {.pattern = "SYSTem:COMMunicate:LAN:CONnected?", .callback = SCPI_LANConnectedGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:HOST?", .callback = SCPI_LANHostnameGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:HOST", .callback = SCPI_NotImplemented,},
    {.pattern = "SYSTem:COMMunicate:LAN:FWUpdate", .callback = SCPI_LANFwUpdate, .tag = SCPI_MAXP(0),},
    //    {.pattern = "SYSTem:COMMunicate:LAN:AvSSIDScan", .callback = SCPI_LANAVSsidScan, },
    //    {.pattern = "SYSTem:COMMunicate:LAN:AvSSID?", .callback = SCPI_LANAVSsidGet, },
    //    {.pattern = "SYSTem:COMMunicate:LAN:AvSSIDStr?", .callback = SCPI_LANAVSsidStrengthGet, },
    {.pattern = "SYSTem:COMMunicate:LAN:SSID?", .callback = SCPI_LANSsidGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:SSIDStr?", .callback = SCPI_LANSsidStrengthGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:SSID", .callback = SCPI_LANSsidSet, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:COMMunicate:LAN:SECurity?", .callback = SCPI_LANSecurityGet, .tag = SCPI_MAXP(0),},
    //    {.pattern = "SYSTem:COMMunicate:LAN:AvSECurity?", .callback = SCPI_LANAVSecurityGet, },
    {.pattern = "SYSTem:COMMunicate:LAN:SECurity", .callback = SCPI_LANSecuritySet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:LAN:PASs", .callback = SCPI_LANPasskeySet, .tag = SCPI_MAXP(2),}, // No get for security reasons use PASSCHECK instead
    {.pattern = "SYSTem:COMMunicate:LAN:PASSCHECK?", .callback = SCPI_LANPasskeyGet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:LAN:BSSID?", .callback = SCPI_LANBssidGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:DISPlay", .callback = SCPI_NotImplemented,},
    {.pattern = "SYSTem:COMMunicate:LAN:APPLY", .callback = SCPI_LANSettingsApply, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:LAN:HRESet", .callback = SCPI_LANHardReset, .tag = SCPI_MAXP(0),},   // hard reset WINC (#383 recovery)
    {.pattern = "SYSTem:COMMunicate:LAN:PSave", .callback = SCPI_LANPowerSaveSet, .tag = SCPI_MAXP(1),}, // #29 auto power-save enable
    {.pattern = "SYSTem:COMMunicate:LAN:PSave?", .callback = SCPI_LANPowerSaveGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:IDLEtimeout", .callback = SCPI_LANIdleTimeoutSet, .tag = SCPI_MAXP(1),}, // #663 TCP console idle timeout (s, 0=off)
    {.pattern = "SYSTem:COMMunicate:LAN:IDLEtimeout?", .callback = SCPI_LANIdleTimeoutGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:LOAD", .callback = SCPI_LANSettingsLoad, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:LAN:SAVE", .callback = SCPI_LANSettingsSave, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:FACRESET", .callback = SCPI_LANSettingsFactoryLoad, .tag = SCPI_MAXP(1),},
    //
    {.pattern = "SYSTem:COMMunicate:LAN:GETChipInfo?", .callback = SCPI_LANGetChipInfo, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:LAN:MDNS?", .callback = SCPI_LANMdnsDiagGet, .tag = SCPI_MAXP(0),},  // #58 mDNS diagnostics
    // User SPI1 master on the DIO terminal (#665, epic #664)
    {.pattern = "SYSTem:COMMunicate:SPI:CONFig", .callback = SCPI_SpiConfigSet, .tag = SCPI_MAXP(7),},
    {.pattern = "SYSTem:COMMunicate:SPI:CONFig?", .callback = SCPI_SpiConfigGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:SPI:ENAble", .callback = SCPI_SpiEnableSet, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:COMMunicate:SPI:ENAble?", .callback = SCPI_SpiEnableGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:SPI:TRANsfer?", .callback = SCPI_SpiTransfer, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:COMMunicate:UART:CONFig", .callback = SCPI_UartConfigSet, .tag = SCPI_MAXP(7),},
    {.pattern = "SYSTem:COMMunicate:UART:CONFig?", .callback = SCPI_UartConfigGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:UART:ENAble", .callback = SCPI_UartEnableSet, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:COMMunicate:UART:ENAble?", .callback = SCPI_UartEnableGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:UART:INVert", .callback = SCPI_UartInvertSet, .tag = SCPI_MAXP(3),},
    {.pattern = "SYSTem:COMMunicate:UART:INVert?", .callback = SCPI_UartInvertGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:UART:WRITe", .callback = SCPI_UartWrite, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:COMMunicate:UART:READ?", .callback = SCPI_UartRead, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:COMMunicate:UART:COUNt?", .callback = SCPI_UartCount, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:I2C:ENAble", .callback = SCPI_I2cEnableSet, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:COMMunicate:I2C:ENAble?", .callback = SCPI_I2cEnableGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:I2C:SEGment", .callback = SCPI_I2cSegmentSet, .tag = SCPI_MAXP(3),},
    {.pattern = "SYSTem:COMMunicate:I2C:SEGment?", .callback = SCPI_I2cSegmentGet, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:COMMunicate:I2C:FREQuency", .callback = SCPI_I2cFreqSet, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:COMMunicate:I2C:FREQuency?", .callback = SCPI_I2cFreqGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:COMMunicate:I2C:SCAN?", .callback = SCPI_I2cScan, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:COMMunicate:I2C:TRANsfer?", .callback = SCPI_I2cTransfer, .tag = SCPI_MAXP(4),},
    // ADC
    {.pattern = "MEASure:VOLTage:DC?", .callback = SCPI_ADCVoltageGet, .tag = SCPI_MAXP(1),},
    {.pattern = "ENAble:VOLTage:DC", .callback = SCPI_ADCChanEnableSet, .tag = SCPI_MAXP(2),},
    {.pattern = "ENAble:VOLTage:DC?", .callback = SCPI_ADCChanEnableGet, .tag = SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:SINGleend", .callback = SCPI_ADCChanSingleEndSet, .tag = SCPI_MAXP(2),},
    {.pattern = "CONFigure:ADC:SINGleend?", .callback = SCPI_ADCChanSingleEndGet, .tag = SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:RANGe", .callback = SCPI_ADCChanRangeSet, .tag = SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:RANGe?", .callback = SCPI_ADCChanRangeGet, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:ADC:CHANnel", .callback = SCPI_ADCChanEnableSet, .tag = SCPI_MAXP(2),},
    {.pattern = "CONFigure:ADC:CHANnel?", .callback = SCPI_ADCChanEnableGet, .tag = SCPI_MAXP(1),},
    /* Capability framework — JSON? is the canonical source of truth.
     * APIVersion? is a fast pre-parse compat probe. See
     * Capabilities.h for the schema and evolution rules. */
    {.pattern = "CONFigure:CAPabilities:APIVersion?", .callback = SCPI_CapabilitiesApiVersionGet, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:CAPabilities:JSON?", .callback = SCPI_CapabilitiesJsonGet, .tag = SCPI_MAXP(0),},
    // #907: respelled all-caps -- the node started lowercase, so it had an
    // EMPTY short form. An empty short form does NOT mean "only the full
    // spelling is ever legal": it means the node ALSO matches the EMPTY
    // string, because `compareStr` (utils.c:347) compares equal lengths and
    // 0 == 0. So before this respelling the DEGENERATE header `CONF:ADC:`
    // -- a trailing colon with nothing after it -- matched this node's
    // empty short arm and dispatched HERE, silently writing a channel's
    // calibration slope. All-caps honestly declares "exactly one legal
    // spelling" per the SCPI Abbreviation Rule. The old FULL spelling
    // `CONFigure:ADC:chanCALM` still works unchanged, same letters and
    // `compareStr` is case-insensitive; what stops working is that
    // degenerate empty-node header, which now answers -113. That is a
    // deliberate, wire-visible narrowing closing a latent hazard -- NOT the
    // "zero behaviour change" an earlier revision of this comment claimed,
    // and daqifi-python-test-suite's test_907 check J puts it on the wire.
    // See #907 for the proof that no letter-preserving respelling can give
    // this pair a distinct working short form (they differ only in their
    // last character, and a short form is always a prefix).
    {.pattern = "CONFigure:ADC:CHANCALM", .callback = SCPI_ADCChanCalmSet, .tag = SCPI_MAXP(2),},
    {.pattern = "CONFigure:ADC:CHANCALB", .callback = SCPI_ADCChanCalbSet, .tag = SCPI_MAXP(2),},
    {.pattern = "CONFigure:ADC:CHANCALM?", .callback = SCPI_ADCChanCalmGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:CHANCALB?", .callback = SCPI_ADCChanCalbGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:SAVEcal", .callback = SCPI_ADCCalSave, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:ADC:SAVEFcal", .callback = SCPI_ADCCalFSave, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:ADC:LOADcal", .callback = SCPI_ADCCalLoad, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:ADC:LOADFcal", .callback = SCPI_ADCCalFLoad, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:ADC:USECal", .callback = SCPI_ADCUseCalSet, .tag = SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:USECal?", .callback = SCPI_ADCUseCalGet, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:ADC:OBDiag", .callback = SCPI_ADCOnboardDiagSet, .tag = SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:OBDiag?", .callback = SCPI_ADCOnboardDiagGet, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:ADC:THREshold", .callback = SCPI_ADCThresholdSet, .tag = SCPI_MAXP(4),},
    {.pattern = "CONFigure:ADC:THREshold?", .callback = SCPI_ADCThresholdGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:THREshold:CLEar", .callback = SCPI_ADCThresholdClear, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:SAMC:DEDicated", .callback = SCPI_ADCSamcDedicatedSet, .tag = SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:SAMC:DEDicated?", .callback = SCPI_ADCSamcDedicatedGet, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:ADC:SAMC:SHARed", .callback = SCPI_ADCSamcSharedSet, .tag = SCPI_MAXP(1),},
    {.pattern = "CONFigure:ADC:SAMC:SHARed?", .callback = SCPI_ADCSamcSharedGet, .tag = SCPI_MAXP(0),},
    //
    // Voltage output precision
    {.pattern = "CONFigure:VOLTage:PRECision", .callback = SCPI_SetDataPrecision, .tag = SCPI_MAXP(1),},
    {.pattern = "CONFigure:VOLTage:PRECision?", .callback = SCPI_GetDataPrecision, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "CONFigure:VOLTage:SAVE", .callback = SCPI_SaveDataPrecision, .tag = SCPI_MAXP(0),},
    {.pattern = "CONFigure:VOLTage:LOAD", .callback = SCPI_LoadDataPrecision, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_SetDeviceName, .tag = SCPI_MAXP(1),},          // #14
    {.pattern = "SYSTem:DEVice:NAME?", .callback = SCPI_GetDeviceName, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:DEVice:NAME:SAVE", .callback = SCPI_SaveDeviceName, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:DEVice:NAME:LOAD", .callback = SCPI_LoadDeviceName, .tag = SCPI_MAXP(0),},
    //
    // DAC
    {.pattern = "SOURce:VOLTage:LEVel", .callback = SCPI_DACVoltageSet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),},
    {.pattern = "SOURce:VOLTage:LEVel?", .callback = SCPI_DACVoltageGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(1),},
    // #919: DAC calibration family was never implemented (getters fabricated
    // 1.0/0.0, setters/NVM ops silently no-opped). NOT IMPLEMENTED decision:
    // DAC7718 is NQ3-only hardware, not available to validate an implementation.
    // Patterns stay registered (SCPI_Help still lists them) but route to the
    // shared not-implemented stub instead of lying about success.
    // #907: respelled all-caps, same reason as the ADC pair above -- the
    // old FULL spelling `CONFigure:DAC:chanCALM` still resolves here (case-
    // insensitive match), so it still answers -200 (not implemented)
    // rather than regressing to -113 (undefined header). The degenerate
    // header `CONF:DAC:` is the half that DOES change: it used to reach
    // this stub through the empty short arm and answered -200; it now
    // answers -113. Same deliberate narrowing described above, and the
    // reason that description is written out there rather than here.
    {.pattern = "CONFigure:DAC:CHANCALM", .callback = SCPI_NotImplemented,},
    {.pattern = "CONFigure:DAC:CHANCALB", .callback = SCPI_NotImplemented,},
    {.pattern = "CONFigure:DAC:CHANCALM?", .callback = SCPI_NotImplemented,},
    {.pattern = "CONFigure:DAC:CHANCALB?", .callback = SCPI_NotImplemented,},
    {.pattern = "CONFigure:DAC:SAVEcal", .callback = SCPI_NotImplemented,},
    {.pattern = "CONFigure:DAC:SAVEFcal", .callback = SCPI_NotImplemented,},
    {.pattern = "CONFigure:DAC:LOADcal", .callback = SCPI_NotImplemented,},
    {.pattern = "CONFigure:DAC:LOADFcal", .callback = SCPI_NotImplemented,},
    // #1002: same defect, two sites #919 didn't name. USECal/USECal? parsed
    // and discarded their argument / fabricated a constant 0 rather than
    // reading or storing anything -- #919's own "Out of scope" section names
    // only the eight commands above, not these two. Same NOT IMPLEMENTED
    // disposition and the same reason: DAC7718 is NQ3-only hardware not
    // available on this bench to validate a real implementation.
    {.pattern = "CONFigure:DAC:USECal", .callback = SCPI_NotImplemented,},
    {.pattern = "CONFigure:DAC:USECal?", .callback = SCPI_NotImplemented,},
    {.pattern = "CONFigure:DAC:UPDATE", .callback = SCPI_DACUpdate, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    //
    //    // SPI
    //    {.pattern = "OUTPut:SPI:WRIte", .callback = SCPI_NotImplemented, },
    //    
    // Streaming control — new SYST:STR:* namespace forms are canonical; legacy
    // SYSTem:Start/Stop/StreamData aliases kept for back-compat with existing
    // client libraries and user scripts (#311 round 3).
    {.pattern = "SYSTem:STReam:START", .callback = SCPI_StartStreaming, .tag = SCPI_TAG_SESSION | SCPI_MAXP(1),},
    {.pattern = "SYSTem:STReam:START?", .callback = SCPI_GetStreamRate, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),}, // #1007: readback for the stored rate; STOP does not revert it (deliberately, see the callback)
    {.pattern = "SYSTem:STReam:STOP", .callback = SCPI_StopStreaming, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:STReam:DATA?", .callback = SCPI_IsStreaming, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:StartStreamData", .callback = SCPI_StartStreaming, .tag = SCPI_TAG_SESSION | SCPI_MAXP(1),},
    {.pattern = "SYSTem:StopStreamData", .callback = SCPI_StopStreaming, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:StreamData?", .callback = SCPI_IsStreaming, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:STReam:FORmat", .callback = SCPI_SetStreamFormat, .tag = SCPI_MAXP(1),}, // 0 = pb = default, 1 = text (json)
    {.pattern = "SYSTem:STReam:FORmat?", .callback = SCPI_GetStreamFormat, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:STReam:INTerface", .callback = SCPI_SetStreamInterface, .tag = SCPI_MAXP(1),}, // 0=USB, 1=WiFi, 2=SD, 3=USB+SD
    {.pattern = "SYSTem:STReam:INTerface?", .callback = SCPI_GetStreamInterface, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:STReam:STATS?", .callback = SCPI_GetStreamStats, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:STReam:STATS:CLEar", .callback = SCPI_ClearStreamStats, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:STReam:LOSS:THREshold", .callback = SCPI_SetLossThreshold, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:STReam:LOSS:THREshold?", .callback = SCPI_GetLossThreshold, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:STReam:LOSS:WINDow", .callback = SCPI_SetFlowWindow, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:STReam:LOSS:WINDow?", .callback = SCPI_GetFlowWindow, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:STReam:CONSumer:GRACe", .callback = SCPI_SetTransportGrace, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:STReam:CONSumer:GRACe?", .callback = SCPI_GetTransportGrace, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:STReam:LOSS:GRACe", .callback = SCPI_SetLossGrace, .tag = SCPI_MAXP(1),},  // #450
    {.pattern = "SYSTem:STReam:LOSS:GRACe?", .callback = SCPI_GetLossGrace, .tag = SCPI_MAXP(0),},
#if HOOK_TEST_PATTERN()
    {.pattern = "SYSTem:STReam:TEST:PATtern", .callback = SCPI_SetTestPattern, .tag = SCPI_MAXP(1),}, // 0=off, 1=counter, 2=midscale, 3=fullscale, 4=walking, 5=triangle, 6=sine
    {.pattern = "SYSTem:STReam:TEST:PATtern?", .callback = SCPI_GetTestPattern, .tag = SCPI_MAXP(0),},
#endif
#if HOOK_STREAM_BENCHMARK()
    {.pattern = "SYSTem:STReam:BENCHmark", .callback = SCPI_SetBenchmarkMode, .tag = SCPI_MAXP(1),}, // 0=normal, 1=nocap, 2=pipeline (skip ADC)
    {.pattern = "SYSTem:STReam:BENCHmark?", .callback = SCPI_GetBenchmarkMode, .tag = SCPI_MAXP(0),},
#endif
    {.pattern = "SYSTem:STReam:THRoughput", .callback = SCPI_RunThroughputBench, .tag = SCPI_TAG_SESSION | SCPI_MAXP(2),}, // <freq>,<duration_sec> — self-contained benchmark
    {.pattern = "SYSTem:STReam:WIFI:FINd?", .callback = SCPI_WifiFindRate, .tag = SCPI_TAG_SESSION | SCPI_MAXP(2),}, // #520 [startHz][,maxHz] -> recommendedHz,KBps,reason
    // #377 iperf2 wire-rate benchmarks (TCP + UDP).  Refuse if streaming.
    {.pattern = "SYSTem:WIFI:IPERF:TCPServer", .callback = SCPI_Iperf2_TcpServer, .tag = SCPI_MAXP(1),}, // [port=5001]
    {.pattern = "SYSTem:WIFI:IPERF:TXBLast", .callback = SCPI_Iperf2_TxBlast, .tag = SCPI_MAXP(2),}, // <port>,<duration_s>  #399 workaround
    {.pattern = "SYSTem:WIFI:IPERF:UDPServer", .callback = SCPI_Iperf2_UdpServer, .tag = SCPI_MAXP(1),}, // [port=5001]
    {.pattern = "SYSTem:WIFI:IPERF:TCPClient", .callback = SCPI_Iperf2_TcpClient, .tag = SCPI_MAXP(3),}, // <ip>,[port=5001],[dur_s=10]
    {.pattern = "SYSTem:WIFI:IPERF:UDPClient", .callback = SCPI_Iperf2_UdpClient, .tag = SCPI_MAXP(3),}, // <ip>,[port=5001],[dur_s=10]
    {.pattern = "SYSTem:WIFI:IPERF:STOP", .callback = SCPI_Iperf2_Stop, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:WIFI:IPERF:STATs?", .callback = SCPI_Iperf2_Stats, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:WIFI:IPERF:DIAGnostics?", .callback = SCPI_Iperf2_Diag, .tag = SCPI_MAXP(0),}, // #399
    {.pattern = "SYSTem:WIFI:IPERF:MAXPending", .callback = SCPI_Iperf2_SetMaxPending, .tag = SCPI_MAXP(1),}, // #399 throttle (0=default, 1-4)
    {.pattern = "SYSTem:WIFI:IPERF:MAXPending?", .callback = SCPI_Iperf2_GetMaxPending, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:WIFI:IPERF:AUTOReset", .callback = SCPI_Iperf2_SetAutoReset, .tag = SCPI_MAXP(1),}, // #399 auto-HRESet on stop
    {.pattern = "SYSTem:WIFI:IPERF:AUTOReset?", .callback = SCPI_Iperf2_GetAutoReset, .tag = SCPI_MAXP(0),},
    // Dynamic memory configuration
    {.pattern = "SYSTem:MEMory:SD:BUFfer", .callback = SCPI_SetMemSdBuf, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:MEMory:SD:BUFfer?", .callback = SCPI_GetMemSdBuf, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:MEMory:WIFI:BUFfer", .callback = SCPI_SetMemWifiBuf, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:MEMory:WIFI:BUFfer?", .callback = SCPI_GetMemWifiBuf, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:MEMory:USB:BUFfer", .callback = SCPI_SetMemUsbBuf, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:MEMory:USB:BUFfer?", .callback = SCPI_GetMemUsbBuf, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:MEMory:SAMPle:POOL", .callback = SCPI_SetMemSamplePool, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:MEMory:SAMPle:POOL?", .callback = SCPI_GetMemSamplePool, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:MEMory:ENCoder:BUFfer", .callback = SCPI_SetMemEncoderBuf, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:MEMory:ENCoder:BUFfer?", .callback = SCPI_GetMemEncoderBuf, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:MEMory:FREE?", .callback = SCPI_GetMemFree, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:MEMory:AUTO", .callback = SCPI_MemAutoBalance, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:MEMory:RESet", .callback = SCPI_MemReset, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:MEMory:STACk?", .callback = SCPI_GetStackStats, .tag = SCPI_MAXP(0),},
    //
    {.pattern = "SYSTem:STORage:SD:FILE", .callback = SCPI_StorageSDLoggingSet, .tag = SCPI_MAXP(3),},
    {.pattern = "SYSTem:STORage:SD:FILE?", .callback = SCPI_StorageSDLoggingGet, .tag = SCPI_MAXP(0),},   /* #1176 */
    {.pattern = "SYSTem:STORage:SD:GET", .callback = SCPI_StorageSDGetData, .tag = SCPI_MAXP(3),},
    {.pattern = "SYSTem:STORage:SD:CRC", .callback = SCPI_StorageSDCrcStart, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:STORage:SD:CRC?", .callback = SCPI_StorageSDCrcGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:STORage:SD:LISt?", .callback = SCPI_StorageSDListDir, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:DIAGnostic:SPIBus:STATs?", .callback = SCPI_DiagSpiBusStatsGet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:DIAGnostic:SPIBus:MISOFight?", .callback = SCPI_DiagSpiBusMisoFightGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:DIAGnostic:SPIBus:CROSScs?", .callback = SCPI_DiagSpiBusCrossCsGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:DIAGnostic:SPIBus?", .callback = SCPI_DiagSpiBusGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:DIAGnostic:ADC?", .callback = SCPI_DiagADCGet, .tag = SCPI_MAXP(0),},
#if HOOK_WINC_FAULT()
    {.pattern = "SYSTem:DIAGnostic:WINC:FAULT", .callback = SCPI_DiagWincFaultSet, .tag = SCPI_MAXP(2),},  // #1592
#endif
    {.pattern = "SYSTem:STORage:SD:ENAble", .callback = SCPI_StorageSDEnableSet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:STORage:SD:ENAble?", .callback = SCPI_StorageSDEnableGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    /* #981: BENCH/TEST-ONLY fault injection -- arms a one-shot that forces
     * ONE SD write, issued during the NEXT teardown drain, to fail (gated on
     * currentProcessState == UNMOUNT_DISK; an ordinary or rotation-drain
     * write can never take the arm), so the write-failure accounting paths
     * can be regression-tested without running the card out of space. Ships
     * in every build, same as SYST:STR:BENCHmark above; see SCPIStorageSD.c. */
    {.pattern = "SYSTem:STORage:SD:FAILNext", .callback = SCPI_StorageSDFailNextSet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:STORage:SD:FAILNext?", .callback = SCPI_StorageSDFailNextGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:STORage:SD:DELete", .callback = SCPI_StorageSDDelete, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:STORage:SD:FORmat", .callback = SCPI_StorageSDFormat, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:STORage:SD:FORmat?", .callback = SCPI_StorageSDFormatQuery, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:STORage:SD:BENCHmark", .callback = SCPI_StorageSDBenchmark, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:STORage:SD:BENCHmark?", .callback = SCPI_StorageSDBenchmarkQuery, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:STORage:SD:DIRectory", .callback = SCPI_StorageSDDirectorySet, .tag = SCPI_MAXP(1),},   /* #799 */
    {.pattern = "SYSTem:STORage:SD:DIRectory?", .callback = SCPI_StorageSDDirectoryGet, .tag = SCPI_MAXP(0),},  /* #799 */
    {.pattern = "SYSTem:STORage:SD:MAXSize", .callback = SCPI_StorageSDMaxSizeSet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:STORage:SD:MAXSize?", .callback = SCPI_StorageSDMaxSizeGet, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},
    {.pattern = "SYSTem:STORage:SD:MINFree", .callback = SCPI_StorageSDMinFreeSet, .tag = SCPI_MAXP(1),},   // #498
    {.pattern = "SYSTem:STORage:SD:MINFree?", .callback = SCPI_StorageSDMinFreeGet, .tag = SCPI_MAXP(0),},  // #498
    {.pattern = "SYSTem:STORage:SD:SPACe?", .callback = SCPI_StorageSDSpaceGet, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:STORage:SD:ABORt", .callback = SCPI_StorageSDAbort, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:STORage:SD:PROTect", .callback = SCPI_StorageSDProtectSet, .tag = SCPI_MAXP(1),},   /* #1217 */
    {.pattern = "SYSTem:STORage:SD:PROTect?", .callback = SCPI_StorageSDProtectGet, .tag = SCPI_MAXP(0),},  /* #1217 */
    {.pattern = "SYSTem:STORage:SD:INFO?", .callback = SCPI_StorageSDInfo, .tag = SCPI_MAXP(0),},
    // DIO debug probe framework
#if HOOK_DIO_PROBE()
    {.pattern = "SYSTem:DIOProbe:MODE", .callback = SCPI_DioProbeModeSet, .tag = SCPI_MAXP(2),},
    {.pattern = "SYSTem:DIOProbe:MODE?", .callback = SCPI_DioProbeModeGet, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:DIOProbe:ROUTe", .callback = SCPI_DioProbeMap, .tag = SCPI_MAXP(3),},
    {.pattern = "SYSTem:DIOProbe:CLEar", .callback = SCPI_DioProbeClear, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:DIOProbe:CLEar:ALL", .callback = SCPI_DioProbeClearAll, .tag = SCPI_MAXP(0),},
    {.pattern = "SYSTem:DIOProbe:PIPELine", .callback = SCPI_DioProbePipeline, .tag = SCPI_MAXP(1),},
    {.pattern = "SYSTem:DIOProbe:LIST?", .callback = SCPI_DioProbeList, .tag = SCPI_MAXP(0),},
#endif
    {.pattern = "SYSTem:WINC:GATE?", .callback = SCPI_WincGateQ, .tag = SCPI_MAXP(0),},
    // FreeRTOS
    //{.pattern = "SYSTem:OS:Stats?",           .callback = SCPI_GetFreeRtosStats,},
    // Testing
    {.pattern = "BENCHmark?", .callback = SCPI_NotImplemented,},
    {.pattern = NULL, .callback = SCPI_NotImplemented,},
};

/* #1004: total time SCPI_Help may spend writing while it holds the shared
 * SCPI response buffer (gScpiRespMutex, #347). Same budget and same
 * reasoning as SCPI_CMDHISTORY_WRITE_BUDGET_MS (#995, PR #1008 -- defined
 * a couple thousand lines above in this same file): generous against a
 * normally-reading host (HELP's whole reply is a few KB against a 16 KB
 * USB / 14 KB WiFi circular buffer), tight enough to bound a stalled one. */
#define SCPI_HELP_WRITE_BUDGET_MS  2000U

/* #1689: the largest single write SCPI_Help makes. Each transport's write is
 * all-or-nothing against its ring (WiFi: WriteBufferChecked refuses unless the
 * whole length fits), so a chunk larger than the ring can NEVER be accepted:
 * HELP used to flush whole 2048-byte response-buffer fills, which a WiFi ring
 * at its STREAMING_WIFI_MIN (1400) refused 200 times and then cut, every time.
 * 1024 fits the smallest ring of either transport with room for bytes already
 * queued; the retry covers a partly full ring, because the WINC driver task's
 * send-completion callback keeps draining it while this callback waits. The
 * asserts keep the cap and the ring floors from drifting past each other. */
#define SCPI_HELP_CHUNK_MAX  1024U
_Static_assert(SCPI_HELP_CHUNK_MAX <= STREAMING_WIFI_MIN,
               "a HELP chunk must fit the smallest WiFi ring (#1689)");
_Static_assert(SCPI_HELP_CHUNK_MAX <= STREAMING_USB_MIN,
               "a HELP chunk must fit the smallest USB ring (#1689)");
_Static_assert(SCPI_HELP_CHUNK_MAX <= SCPI_RESPONSE_BUF_SIZE,
               "a HELP chunk is formatted in the shared response buffer");

/* #1004: self-gating transport write for SCPI_Help.
 *
 * SCPI_Help emits its reply as one context->interface->write() call per
 * SCPI_HELP_CHUNK_MAX-byte chunk (#1689; whole 2048-byte buffer fills before
 * that), all while holding
 * gScpiRespMutex: it formats the command table into the shared response
 * buffer and cannot let go of the buffer between formatting a chunk and
 * writing it (a peer callback granted the mutex in that window would
 * snprintf over the bytes this function is about to hand to the transport).
 *
 * Both transports route write() through SCPI_WriteWithRetry, bounded per
 * call at SCPI_WRITE_MAX_RETRIES(200) x SCPI_WRITE_RETRY_DELAY_MS(5) ~ 1 s.
 * With every return value discarded (the pre-#1004 shape), a host that
 * stopped reading made EVERY one of those ~5-7 calls burn its own full ~1 s
 * budget -- ~5-7 s of held mutex, blocking every other SCPI callback on BOTH
 * transports for the same span. Two sibling callbacks carried the same
 * defect and now carry the same shape of fix, each its own small helper
 * rather than one shared generic one (why is #1004's to record):
 * SCPI_SysInfoTextGet's SysInfoText_Write (#947, PR #992, merged) and
 * SCPI_GetCommandHistory's CmdHistoryWrite (#995, PR #1008, a couple
 * thousand lines above in this same file).
 *
 * TWO guards, because neither alone bounds the hold (the same two-guard
 * algebra CmdHistoryWrite uses, #995/PR #1008, above in this file):
 *   (1) short write -> latch. SCPI_WriteWithRetry has no resend path, so a
 *       short write has already DROPPED those bytes; the reply is truncated
 *       at that chunk and the remaining budget buys nothing.
 *   (2) cumulative deadline. Guard (1) never fires for a transport draining
 *       at exactly the trickle rate that lets each write finish just inside
 *       its own ~1 s budget. Sampling one startTick and checking it before
 *       each write bounds the hold at BUDGET + one write budget (~3 s)
 *       regardless of drain pattern.
 *
 * Gating lives INSIDE the helper rather than at the call sites so the change
 * is a mechanical substitution: no early returns, no gotos, and no way to
 * skip the single SCPI_ResponseBuf_Give() on the way out.
 *
 * Deliberately does NOT push a SCPI error itself: SCPI_ErrorPush would add
 * another retry-bounded write to the very hold this exists to shrink. The
 * caller returns SCPI_RES_ERR
 * instead and libscpi's processCommand pushes SCPI_ERROR_EXECUTION_ERROR
 * after the callback -- and therefore after the Give.
 *
 * @param context   libscpi context (supplies the transport write fn)
 * @param ok        in/out latch; false on entry short-circuits the write,
 *                  and is cleared here on the first incomplete or
 *                  over-budget write
 * @param startTick tick sampled once by the caller right after the take
 * @param data      bytes to write
 * @param len       number of bytes
 */
static void ScpiHelpWrite(scpi_t * context, bool * ok, TickType_t startTick,
                          const char * data, size_t len) {
    /* #1134: the DECISION now lives in ScpiBoundedWrite.h, which is pure and
     * dependency-free, so tests/host compiles and calls THE REAL predicates
     * rather than a parallel copy of them. This is a behaviour-preserving
     * substitution -- the latch-then-deadline order, the `>=` boundary, the
     * unsigned tick subtraction and the `written != len` test are unchanged,
     * one for one -- but it is not cosmetic: written inline here, the deadline
     * check could be DELETED and the entire host suite still passed, because
     * SCPIInterface.c is not host-includable and test_1004 could only assert
     * against its own re-implementation (#1098's measurement, #1134's ticket).
     *
     * What stays here is what a host cannot run: the transport write, this
     * site's own LOG_E wording, and this site's own budget constant. Per #1004
     * each site keeps its own I/O-performing wrapper; only the arithmetic
     * underneath is shared. */
    switch (ScpiBoundedWrite_Decide(*ok, (uint32_t)xTaskGetTickCount(),
                                    (uint32_t)startTick,
                                    (uint32_t)pdMS_TO_TICKS(
                                            SCPI_HELP_WRITE_BUDGET_MS))) {
        case SCPI_BOUNDED_WRITE_SKIP:
            return;
        case SCPI_BOUNDED_WRITE_EXPIRED:
            *ok = false;
            LOG_E("HELP: transport write budget (%u ms) exhausted "
                  "(host not reading) - reply truncated",
                  (unsigned)SCPI_HELP_WRITE_BUDGET_MS);
            return;
        case SCPI_BOUNDED_WRITE_PROCEED:
        default:
            break;
    }
    size_t written = context->interface->write(context, data, len);
    if (ScpiBoundedWrite_IsShort(written, len)) {
        *ok = false;
        LOG_E("HELP: transport write dropped %u of %u bytes "
              "(host not reading) - reply truncated",
              (unsigned)(len - written), (unsigned)len);
    }
}

// Append formatted text to `buffer` at offset `count`, flushing via
// ScpiHelpWrite (bounded, self-gating) when the chunk would reach
// SCPI_HELP_CHUNK_MAX (#1689), so no single write exceeds it.
// Returns the updated count. snprintf negative returns (encoding errors) are
// treated as empty append — safer than storing -1 into size_t.
static size_t scpi_help_append(scpi_t* context, char* buffer, size_t count,
                               const char* pattern, bool* ok,
                               TickType_t startTick) {
    size_t cmdSize = strlen(pattern) + 5;  // "  " + pattern + "\r\n"
    if (count + cmdSize >= SCPI_HELP_CHUNK_MAX) {
        buffer[count] = '\0';
        ScpiHelpWrite(context, ok, startTick, buffer, count);
        count = 0;
    }
    int n = snprintf(buffer + count, SCPI_RESPONSE_BUF_SIZE - count,
                     "  %s\r\n", pattern);
    if (n > 0) {
        size_t added = (size_t)n < (SCPI_RESPONSE_BUF_SIZE - count)
                       ? (size_t)n
                       : (SCPI_RESPONSE_BUF_SIZE - count - 1);
        count += added;
    }
    return count;
}

scpi_result_t SCPI_Help(scpi_t* context) {
    // #347: shared SCPI response scratch buffer (was stack-local char[512]).
    char* buffer = (char*)SCPI_ResponseBuf_Take();
    if (buffer == NULL) {
        return SCPI_RES_ERR;
    }
    size_t numCommands = sizeof (scpi_commands) / sizeof (scpi_command_t);
    size_t i = 0;

    // #1004: every write below goes through ScpiHelpWrite, which latches
    // this false on the first incomplete or over-budget write and turns the
    // rest into no-ops. (#1689: through SCPI_TransportWrite a cut write is
    // reported there as -400 and returns its full length, so here only the
    // time budget trips.) startTick is sampled HERE, after the take, so the
    // budget covers only the writes -- time spent blocked on the mutex is
    // not this call's to spend.
    bool writeOk = true;
    TickType_t startTick = xTaskGetTickCount();

    int hdr = snprintf(buffer, SCPI_RESPONSE_BUF_SIZE,
                       "%s", "\r\nImplemented:\r\n");
    size_t count = (hdr > 0) ? (size_t)hdr : 0;
    for (i = 0; i < numCommands; ++i) {
        if (scpi_commands[i].callback != SCPI_NotImplemented &&
                scpi_commands[i].pattern != NULL) {
            count = scpi_help_append(context, buffer, count,
                                     scpi_commands[i].pattern,
                                     &writeOk, startTick);
        }
    }

    if (count > 0) {
        ScpiHelpWrite(context, &writeOk, startTick, buffer, count);
    }

    hdr = snprintf(buffer, SCPI_RESPONSE_BUF_SIZE,
                   "%s", "\r\nNot Implemented:\r\n");
    count = (hdr > 0) ? (size_t)hdr : 0;
    for (i = 0; i < numCommands; ++i) {
        if (scpi_commands[i].callback == SCPI_NotImplemented &&
                scpi_commands[i].pattern != NULL) {
            count = scpi_help_append(context, buffer, count,
                                     scpi_commands[i].pattern,
                                     &writeOk, startTick);
        }
    }

    if (count > 0) {
        ScpiHelpWrite(context, &writeOk, startTick, buffer, count);
    }

    SCPI_ResponseBuf_Give();
    return SCPI_ShortReplyResult(context, writeOk);
}

#define SCPI_WRITE_MAX_RETRIES      200
#define SCPI_WRITE_RETRY_DELAY_MS   5

size_t SCPI_WriteWithRetry(ScpiTransportWriteFn writeFn,
                           const char* data, size_t len) {
    size_t written = 0;
    int retries = SCPI_WRITE_MAX_RETRIES;
    while (written < len && retries > 0) {
        size_t n = writeFn(data + written, len - written);
        written += n;
        if (written >= len) break;
        vTaskDelay(pdMS_TO_TICKS(SCPI_WRITE_RETRY_DELAY_MS));
        retries--;
    }
    return written;
}

/* The separator SCPI_FlushPendingDelimiter() would write now, as a length:
 * 0 (none owed), 1 (";"), or SCPI_LINE_ENDING ";" (#1400, below). One
 * decision, read by both that function and SCPI_TransportWrite(), which
 * needs the length to tell a short separator write (#1689) from a full one. */
static size_t SCPI_PendingDelimiterLen(const scpi_t * context) {
    if (!context->pending_delimiter) {
        return 0u;
    }
    return (context->line_open && context->line_multiline)
            ? (sizeof(SCPI_LINE_ENDING ";") - 1u) : 1u;
}

size_t SCPI_FlushPendingDelimiter(scpi_t * context, ScpiTransportWriteFn writeFn,
                                   size_t nextWriteLen) {
    /* #1115: nextWriteLen is no longer gating this. The original guard
     * (nextWriteLen > 0) was meant to let a callback "probe" with a
     * zero-length write without losing the separator for its real write
     * that follows -- but parser.c's writeData() now makes exactly ONE such
     * zero-length call on purpose, specifically WHEN THERE IS NO real write
     * coming this unit (SCPI_ResultCharacters(ctx, data, 0), an empty-but-
     * successful query result), to give it the one chance every other unit
     * gets to flush and consume this flag. Dropping the guard costs nothing
     * for the case it was meant to protect: this function's own separator
     * write two lines down was ALREADY unconditional on nextWriteLen (only
     * ever gated on pending_delimiter), so a genuine zero-length probe
     * followed by a later real write in the same unit produces the exact
     * same final bytes on the wire either way -- the ';' just lands ahead
     * of the probe instead of ahead of the real write, with nothing else
     * written to the wire in between to tell the two apart. */
    const size_t sepLen = SCPI_PendingDelimiterLen(context);
    if (sepLen > 0u) {
        context->pending_delimiter = FALSE;
        /* #1400: after a multi-line reply whose last line is still open
         * (line_multiline, types.h), the separator starts a line of its own,
         * the shape every self-terminating multi-line writer already gives.
         * The caller's SCPI_TrackLineOpen() clears line_multiline after. */
        if (sepLen > 1u) {
            return SCPI_WriteWithRetry(writeFn, SCPI_LINE_ENDING ";", sepLen);
        }
        return SCPI_WriteWithRetry(writeFn, ";", 1);
    }
    return 0;
}

void SCPI_TrackLineOpen(scpi_t * context, const char * data, size_t len,
                         scpi_bool_t delimiterFlushed) {
    if (len == 0) {
        /* #1115 round 3 (finding 1/3, "A flushed empty-result separator is
         * not tracked as open output"): len == 0 no longer means "nothing
         * changed on the wire" -- SCPI_FlushPendingDelimiter(), called by
         * the caller just before this, may have just written a bare ';'
         * with no payload write of its own to follow it (a query result
         * that resolves to zero bytes, e.g. SYSTem:COMMunicate:UART:READ?
         * with a 0-byte count). That ';' is not a line terminator, so it
         * genuinely leaves the wire open; the OLD unconditional early
         * return here left line_open at its previous, now-stale value
         * instead, so a following error's SCPI_ErrorEmit() (error.c) read
         * line_open == FALSE and skipped its own leading CRLF, gluing the
         * error text directly onto the separator. When no delimiter was
         * flushed either, len == 0 really is a complete no-op and
         * line_open is correctly left untouched -- e.g. SCPIStorageSD.c's
         * SD:LISt? bypass entry-flush on a unit with no predecessor. */
        if (delimiterFlushed) {
            context->line_open = TRUE;
            context->line_multiline = FALSE;   /* #1400: the ';' is on a new line */
            context->line_end_crlf = FALSE;    /* #1452: the ';' ends the wire */
        }
        return;
    }
    /* #1400: after any write the open line, if there is one, is no longer
     * the last line of a multi-line reply left open by SD:LISt? (types.h). */
    context->line_multiline = FALSE;
    /* #1115 round 10: this unit has written payload (types.h, unit_output).
     * A flushed separator alone is not recorded above: it opens the line by
     * itself, which is all unit_output is used to decide. */
    context->unit_output = TRUE;
    /* #1115 round 9 (r3 item 6): a write ending in a bare LF closes the line
     * too. SCPI_SysLogClear() acknowledges with "Log cleared\n", and matching
     * only SCPI_LINE_ENDING (CRLF) took that as an OPEN line, so a following
     * error's SCPI_ErrorEmit() (error.c) prepended a spurious blank line. The
     * last byte decides: SCPI_LINE_ENDING itself ends in LF, and a write that
     * ends in a bare CR has not finished its line. */
    if (data[len - 1] == '\n') {
        context->line_open = FALSE;
    } else {
        context->line_open = TRUE;
    }
    /* #1452: and whether it closed it with SCPI_LINE_ENDING itself, which
     * decides whether the end-of-message terminator is still owed (types.h,
     * line_end_crlf; writeNewLine(), parser.c). */
    {
        const size_t endLen = sizeof(SCPI_LINE_ENDING) - 1u;
        context->line_end_crlf = (len >= endLen)
                && (memcmp(data + len - endLen, SCPI_LINE_ENDING, endLen) == 0);
    }
}

const char * SCPI_ErrorLineLead(const scpi_t * context) {
    return context->line_open ? SCPI_LINE_ENDING : "";
}

/* #1689: a reply write came back short. SCPI_WriteWithRetry() has no resend
 * path, so the bytes it could not place are already lost and the reply is
 * cut. Before this, the loss was silent for every caller that does not check
 * the count -- scpi_printf() and libscpi's own result writers discard it --
 * so a STR:STATS? could lose lines and still answer OK, and each later line
 * spent a fresh ~1 s retry budget on the same stalled transport (one STATS?
 * is 114 writes).
 *
 * -400 "Query error" is the generic code of SCPI-99's query-error class
 * (section 21.8.12, p. 21-26), whose definition covers the case where "Data
 * in the output queue has been lost." No narrower code fits: -410 is a
 * DAB/GET mid-response, -420 talking to an unfinished message, -430 a
 * deadlock with the input buffer full too. It is pushed ONCE per message;
 * the latch is set FIRST, so the
 * error callback's own echo of it (SCPI_USB_Error / SCPI_TCP_Error write
 * through this funnel) is dropped by the latch rather than spending another
 * budget on the stalled transport. The error stays on the queue for
 * SYSTem:ERRor?, and both callbacks also LOG_E it.
 *
 * Later SETTERS of the same message still run; later QUERIES are not run at
 * all (processCommand, parser.c), since their replies could not be delivered
 * and several consume what they report (PR #1715 audit r2). If the cut left
 * the wire line open, the message's own line end is sent once at its end
 * (SCPI_Parse, cut_eol). A write refused and then accepted on a retry is not
 * short, so a slow but draining link never trips this.
 *
 * Not for a TCP issuer that has LEFT: the TCP context and its error queue are
 * shared by every connection, so a -400 queued after the issuing client
 * disconnected -- or after another client took the slot -- would answer the
 * NEXT client's SYSTem:ERRor? for a command it never sent. So the push is
 * conditional on the issuing connection, by generation, still being the live
 * one (SCPI_ReplyIssuerLive). The reply is still cut (nothing more of it can
 * reach anyone), and the loss is logged instead. Checked here, after the
 * retry budget: the connection can change during any of its sleeps, the last
 * one included. Between this check and the push nothing blocks, and the
 * accept and close that change the generation run on the WINC task (priority
 * DRV_WIFI_WINC_RTOS_TASK_PRIORITY, 1), below the WifiTask that runs TCP
 * commands (2, app_freertos.c), so they cannot land in between. */
static bool SCPI_ReplyIssuerLive(const scpi_t * context) {
    return !wifi_tcp_server_ContextIsTcp(context)
           || wifi_tcp_server_ConnIsCurrent(wifi_tcp_server_GetIssuerGeneration());
}

/* `lineOpen`: the wire line is left open by the bytes that did go out (PR
 * #1715 audit r1, finding 1); SCPI_Parse then ends it at the message's end.
 * Recorded only for a live issuer: a line left by a client that has gone is
 * nobody's to close. Set after the push, so the -400's own error echo (which
 * the latch drops) cannot be mistaken for that line end. */
/* PR #1715 audit r4: the ONE place a cut's -400 is queued. Never for a TCP
 * issuer that has left, checked at the moment of the push: an owed -400 can
 * fall due after a retry budget's sleeps, during which the client may go. */
static void SCPI_ReplyCutPush(scpi_t * context) {
    if (!SCPI_ReplyIssuerLive(context)) {
        LOG_E("SCPI: reply cut after the TCP client left; no error queued");
        return;
    }
    context->cut_lost = TRUE;
    SCPI_ErrorPush(context, SCPI_ERROR_QUERY_ERROR);
}

/* Every byte of the write is a line end: the terminator, an error's lead, or
 * a writer's bare "\r\n". Losing only these loses no reply byte if the
 * message's own line end then gets through. */
static bool SCPI_IsLineEndOnly(const char * data, size_t len) {
    if (len == 0u) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        if ((data[i] != '\r') && (data[i] != '\n')) {
            return false;
        }
    }
    return true;
}

/* `lineOpen`: the wire line is left open by the bytes that did go out (PR
 * #1715 audit r1, finding 1); SCPI_Parse then ends it at the message's end.
 * Recorded only for a live issuer: a line left by a client that has gone is
 * nobody's to close.
 *
 * `lineEndOnly`: the refused write was made of line-end bytes only and no
 * separator was lost with it (PR #1715 audits r3/r4: the terminator, and an
 * error's mid-stream lead). On an open line its -400 is OWED, not queued:
 * SCPI_Parse() sends the message's line end, and if that gets through and
 * nothing else of the message is lost, the host has the whole reply. */
static void SCPI_ReplyCut(scpi_t * context, bool lineOpen, bool lineEndOnly) {
    context->reply_cut = TRUE;
    context->cut_line_open = FALSE;
    if (!SCPI_ReplyIssuerLive(context)) {
        LOG_E("SCPI: reply cut after the TCP client left; no error queued");
        return;
    }
    context->cut_line_open = lineOpen ? TRUE : FALSE;
    if (lineEndOnly && lineOpen) {
        context->cut_error_owed = TRUE;
        return;
    }
    SCPI_ReplyCutPush(context);
}

/* PR #1715 audit r4: more of a cut reply is lost -- a query processCommand
 * does not run, a write the latch drops that carried a reply byte or a
 * separator, an SD transfer not started, or the message's own line end
 * refused. An owed -400 falls due. The flag is cleared first, so the -400's
 * own error echo (dropped by the latch) cannot re-enter. A no-op otherwise. */
void SCPI_ReplyCutLoss(scpi_t * context) {
    if (!context->reply_cut || !context->cut_error_owed) {
        return;
    }
    context->cut_error_owed = FALSE;
    SCPI_ReplyCutPush(context);
}

size_t SCPI_TransportWrite(scpi_t * context, ScpiTransportWriteFn writeFn,
                           ScpiFramingGateFn mayFrame,
                           const char * data, size_t len) {
    /* #1689: the message's reply is already cut, so nothing more of it is
     * sent -- and the write says so, 0 bytes, so a caller that acts on a short
     * write keeps what it did not send (LogMessageDump leaves the record in
     * the ring) rather than being told it went (PR #1715 audit r1, finding 0).
     * Callers that turn a short write into an error skip it for a cut, which
     * has queued its own (SCPI_ShortReplyResult). */
    if (context->reply_cut) {
        /* PR #1715 audit r2 (option C): the one exception is the message's
         * own line end after a cut that left the line open (SCPI_Parse sets
         * cut_eol). It gets its own retry budget, and the checks any framing
         * write gets: not to a TCP issuer that has left, and not into a stream
         * armed on this transport unless this message put payload on the
         * wire -- the rule the message's terminator follows uncut, so it adds
         * a line end only where main would have one. Refused: given up,
         * nothing owed, no second error. At most two budgets per message. */
        if (!context->cut_eol) {
            /* PR #1715 audit r4: a dropped write that carried a reply byte
             * or a separator loses more of the message; line-end bytes alone
             * are what the message's own line end replaces. */
            const bool lost = (len > 0u)
                    ? !SCPI_IsLineEndOnly(data, len)
                    : (context->pending_delimiter
                       || (context->owed_delimiters > 0u));
            if (lost) {
                SCPI_ReplyCutLoss(context);
            }
            return 0u;
        }
        if (!SCPI_ReplyIssuerLive(context)) {
            return 0u;
        }
        bool eolCounted = false;
        size_t eolWritten = 0u;
        if (context->msg_payload || mayFrame(&eolCounted)) {
            eolWritten = SCPI_WriteWithRetry(writeFn, data, len);
            if (eolCounted) {
                Streaming_ExitGatedCommand();
            }
        }
        /* PR #1715 audits r3/r4: a cut on line-end bytes alone queued
         * nothing yet. Delivered: the reply is whole, no error. Not: the
         * -400 it owed, through the one decision (which rechecks the issuer
         * after this write's sleeps). cut_eol is cleared first, so the
         * transport's error echo meets a plain cut and writes nothing (no
         * third budget). */
        context->cut_eol = FALSE;
        if (eolWritten < len) {
            SCPI_ReplyCutLoss(context);
        }
        context->cut_error_owed = FALSE;
        return eolWritten;
    }
    const scpi_bool_t framing = context->framing_write || (len == 0u);
    bool counted = false;
    if (framing && !context->msg_payload && !mayFrame(&counted)) {
        /* A stream is armed on this transport and this message has written
         * no payload: drop the framing. A ';' it would have flushed still marks
         * an empty unit's response field, so it is OWED, not dropped: it is
         * written ahead of this message's next write that reaches the wire,
         * so "LOG?;:LOG?;*IDN?" still answers ";;<idn>" (PR #1416 audit r1).
         * If no write reaches the wire, it goes with the message.
         *
         * Only the BYTES are elided. The line state moves exactly as if they
         * had been written, because the parser reads it to decide the next
         * unit's response (PR #1416 audit r3): a dropped error lead left an
         * empty reply's line "open", processCommand() then set first_output
         * FALSE again after the error had reset it, and the next query got a
         * phantom ';' -- "LOG?;:<failing query>;:SYST:ERR:COUN?" answered
         * ";1" mid-stream where main answers "1". */
        const scpi_bool_t owedNow = context->pending_delimiter;
        if (owedNow) {
            context->pending_delimiter = FALSE;
            context->owed_delimiters++;
        }
        SCPI_TrackLineOpen(context, data, len, owedNow);
        return len;
    }
    /* #1689: stop at the first write that does not get through, so a stalled
     * link costs the cut ONE retry budget however many separators it owes
     * (PR #1715 audit r1, finding 2). A separator that did not get through
     * also cuts before the payload is offered. */
    bool stalled = false;
    char wireTail = '\0';           /* last separator byte that went out */
    size_t delimiterWritten = 0u;
    while (!stalled && (context->owed_delimiters > 0u)) {
        context->owed_delimiters--;
        const size_t n = SCPI_WriteWithRetry(writeFn, ";", 1);
        delimiterWritten += n;
        if (n > 0u) {
            wireTail = ';';
        } else {
            stalled = true;
        }
    }
    if (!stalled) {
        const size_t sepWanted = SCPI_PendingDelimiterLen(context);   /* before it clears */
        const size_t sepWritten = SCPI_FlushPendingDelimiter(context, writeFn, len);
        delimiterWritten += sepWritten;
        if (sepWritten > 0u) {
            /* SCPI_FlushPendingDelimiter writes ";" or SCPI_LINE_ENDING ";". */
            wireTail = (sepWanted > 1u)
                    ? (SCPI_LINE_ENDING ";")[sepWritten - 1u] : ';';
        }
        stalled = (sepWritten < sepWanted);
    }
    size_t written = stalled ? 0u : SCPI_WriteWithRetry(writeFn, data, len);
    if (counted) {
        Streaming_ExitGatedCommand();
    }
    if (stalled || (written < len)) {
        /* Is the wire line left open? By the last byte that went out: this
         * write's payload, else its last separator, else nothing of this
         * write went out and the line is as the message left it. */
        char lastOut = '\0';
        if (written > 0u) {
            lastOut = data[written - 1u];
        } else if (wireTail != '\0') {
            lastOut = wireTail;
        }
        const bool lineOpen = (lastOut != '\0') ? (lastOut != '\n')
                                                : (context->line_open != FALSE);
        /* Bytes of this message that reached the wire count as its payload,
         * as in the uncut path below: mid-stream, that is what lets its line
         * end through the framing gate, as main's terminator would be. */
        if ((!framing && (written > 0u)) || (delimiterWritten > 0u)) {
            context->msg_payload = TRUE;
        }
        SCPI_ReplyCut(context, lineOpen,
                      !stalled && SCPI_IsLineEndOnly(data, len));
        context->cut_after_cr = (context->cut_line_open && (lastOut == '\r'));
        return written;
    }
    /* A separator that reached the wire has started this message's line as
     * surely as payload has, so it too obliges the message to close it: in
     * "LOG?;:LOG?;:SYST:STR:START 1" the ';' goes out idle, and a stream that
     * START arms must not then take the terminator, leaving ';' unterminated
     * ahead of the samples (PR #1416 audit r4). */
    if ((!framing && (written > 0u)) || (delimiterWritten > 0u)) {
        context->msg_payload = TRUE;
    }
    SCPI_TrackLineOpen(context, data, written, delimiterWritten > 0u);
    return written;
}

size_t SCPI_WriteFraming(scpi_t * context, const char * data, size_t len) {
    context->framing_write = TRUE;
    size_t n = context->interface->write(context, data, len);
    context->framing_write = FALSE;
    return n;
}

size_t SCPI_WriteBinary(scpi_t * context, const void * data, size_t len) {
    size_t n = context->interface->write(context, (const char *) data, len);
    /* #1413: the transport tracked this write by its last byte, which in
     * binary is data, not a line ending. Nothing written leaves the state
     * as the tracker left it (#1403 T4). */
    if (n > 0u) {
        context->line_open = TRUE;
        context->line_end_crlf = FALSE;   /* #1452: binary ends no line */
    }
    return n;
}

/* --- #1353: the mid-stream command gate ------------------------------------
 *
 * libscpi's processCommand (parser.c, DAQiFi patch) calls SCPI_DispatchEnter
 * before every command callback, on both transports, and SCPI_DispatchExit
 * after it when Enter returned TRUE.
 *
 * A row tagged SCPI_TAG_STREAM_OK or SCPI_TAG_SESSION (SCPIGateValue.h) always
 * passes, and so does SYSTem:POWer:STATe (SCPI_TAG_STANDBY) when its value is
 * 0: standby ends the session, like a stop. Those pass uncounted. Any other
 * row -- POW:STAT 1 and 2 included -- passes only when no session is live, and
 * is then counted as in flight until Exit, so a START on the other transport
 * refuses BUSY instead of beginning a session around it
 * (Streaming_BeginSessionStart). The test-and-count is one critical section
 * (Streaming_TryEnterGatedCommand).
 *
 * A refused command gets -221 "Settings conflict" on its own transport's error
 * queue and does nothing else. The first refusal of a session is logged (one
 * session bit, so later refusals are counted in MidStreamRefusals, not logged),
 * and while that transport carries the stream the error is not echoed in-band
 * (SCPI_USB_Error / SCPI_TCP_Error). Pushing the error sets cmd_error, which is
 * what keeps processCommand's unread-parameter check from adding -108.
 *
 * This is a CHECK, not a substitute for the per-command claims behind it
 * (Streaming_BeginConfigChange and friends). Those are the atomic guarantee
 * against a session arming under a setter; this is the uniform front door. */
/* The one predicate both halves use, so Exit lowers the count exactly when
 * Enter raised it. The program data is read from the start of the buffer, not
 * from the read position, which the callback advances. */
static bool SCPI_DispatchUncounted(const scpi_t * context) {
    const lex_state_t * const lex = &context->param_list.lex_state;
    const size_t len = (lex->len > 0) ? (size_t)lex->len : 0u;

    return SCPI_GatePassesUncounted(context->param_list.cmd->tag,
                                    lex->buffer, len);
}

scpi_bool_t SCPI_DispatchEnter(scpi_t * context) {
    const scpi_command_t * const cmd = context->param_list.cmd;

    /* #1401: more parameters than the row's callback can read is refused here,
     * before the callback stages any of them, and before the gate below, so a
     * refusal is never counted in flight and owes no Exit. The count is
     * libscpi's own, made by its lexer for this unit (parser.c,
     * scpiParser_parseAllProgramData). Pushing the error sets cmd_error, so
     * processCommand does not add a second -108. */
    if (SCPI_ParamCountRefused(cmd->tag,
                               context->parser_state.numberOfParameters)) {
        SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);
        return FALSE;
    }
    if (SCPI_DispatchUncounted(context)) {
        return TRUE;
    }
    if (Streaming_TryEnterGatedCommand()) {
        return TRUE;
    }
    Streaming_NoteMidStreamRefusal();
    LOG_E_SESSION(LOG_SESSION_MIDSTREAM_REFUSED,
                  "%.40s refused: not allowed mid-stream (stop first)",
                  cmd->pattern);
    SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);
    return FALSE;
}

void SCPI_DispatchExit(const scpi_t * context) {
    /* Enter counted exactly the dispatches this predicate calls counted, and
     * Exit is called only when Enter returned TRUE -- so this lowers exactly
     * what Enter raised. */
    if (!SCPI_DispatchUncounted(context)) {
        Streaming_ExitGatedCommand();
    }
}

scpi_t CreateSCPIContext(scpi_interface_t* interface, void* user_context,
                         ScpiContextStorage* storage) {
    // Defense in depth: SCPI_ResponseBuf_Init() is supposed to have been
    // called during app boot before any transport creates its SCPI context.
    // Call it again here — it's idempotent — so the shared response-buffer
    // mutex is guaranteed to exist before any callback could dispatch.
    SCPI_ResponseBuf_Init();
    SCPI_StatusLock_Init();   /* #852 */

    // Create a context
    scpi_t daqifiScpiContext;
    // Init context.  gIdnModel and gIdnSerial are populated once pre-scheduler
    // by SCPI_InitIdentification() so concurrent CreateSCPIContext() calls
    // from USB and WiFi tasks just read the same finished strings.
    //
    // #999: the input buffer and error queue come from the CALLER's own
    // storage, not a file-scope global. They used to be two singleton
    // arrays (scpi_input_buffer[512], scpi_error_queue_data[17]) handed to
    // EVERY context, so USB and WiFi shared one parse buffer and one error
    // FIFO while each kept its own independent read/write cursor into that
    // shared memory -- a command being parsed on one transport could be
    // overwritten mid-dispatch by the other, and a pushed error could be
    // silently swapped for (or overwritten by) the other transport's error.
    // See ScpiContextStorage in SCPIInterface.h.
    SCPI_Init(&daqifiScpiContext,
            scpi_commands,
            interface,
            scpi_units_def,
            SCPI_IDN1, gIdnModel, gIdnSerial, SCPI_IDN4,
            storage->inputBuffer, SCPI_INPUT_BUFFER_LENGTH,
            storage->errorQueue, SCPI_ERROR_QUEUE_SIZE);

    // #598: SCPI_Init doesn't take user_context, and this function accepted
    // the parameter without ever storing it - both transports were passing
    // their context pointer into the void. Interface-origin detection
    // (wifi_tcp_server_ContextIsTcp) needs it actually set.
    daqifiScpiContext.user_context = user_context;

    // Return it to the app
    return daqifiScpiContext;
}

/* #914: the SD manager's deferred error codes are plain ints (sd_card_manager.h
 * has no SCPI dependency); pin each against the real libscpi value so the two
 * headers cannot drift apart silently. */
_Static_assert(SD_ASYNC_ERR_FILE_NOT_FOUND == SCPI_ERROR_FILE_NAME_NOT_FOUND,
               "#914: the SD manager's deferred code must match the libscpi one");
_Static_assert(SD_ASYNC_ERR_FILE_NAME_ERROR == SCPI_ERROR_FILE_NAME_ERROR,
               "#914: the SD manager's deferred code must match the libscpi one");
_Static_assert(SD_ASYNC_ERR_MASS_STORAGE == SCPI_ERROR_MASS_STORAGE_ERROR,
               "#914: the SD manager's deferred code must match the libscpi one");

/* #914: drain the SD task's deferred failure (see sd_card_manager_LatchAsyncError)
 * into THIS transport's own queue.
 *
 * Called at the command boundary, BEFORE SCPI_Input, and that placement is
 * load-bearing: processCommand() clears context->cmd_error on entry
 * (libscpi/src/parser.c), so a push made here cannot make the FOLLOWING
 * command's own SCPI_RES_OK read as a failure. Pushed from inside a callback
 * instead it would (a set cmd_error turns SCPI_Input's result FALSE even on
 * SCPI_RES_OK, and that FALSE is what gates USB's immediate-flush path) — so
 * this must run once per command, ahead of dispatch, never inside one. */
void SCPI_DrainDeferredSdError(scpi_t *context) {
    if (context == NULL) {
        return;
    }
    const bool isTcp = wifi_tcp_server_ContextIsTcp(context);
    const sd_card_manager_reply_target_t target =
            isTcp ? SD_CARD_REPLY_WIFI_TCP : SD_CARD_REPLY_USB;
    /* #599's connection generation, asked of the transport at DRAIN time --
     * the generation of the connection that issued the command about to run
     * (#1073), the same identity the GET captured. The
     * failure was latched against the connection that ARMED the GET; if that
     * client is gone and this context now serves its successor on the single
     * TCP slot, the two will not match and TakeAsyncError discards instead of
     * handing over someone else's error. USB has no such identity, so it
     * latches 0 and takes 0 and the comparison is a no-op there -- one code
     * path, no special case. Mirrors the check sd_card_manager_DataReadyCB
     * already makes on the streamed reply (app_freertos.c). */
    const uint32_t generation = isTcp ? wifi_tcp_server_GetIssuerGeneration() : 0u;
    const int32_t err = sd_card_manager_TakeAsyncError(target, generation);
    if (err != 0) {
        /* ⛔ QUEUE-ONLY. A bare SCPI_ErrorPush here CORRUPTED THE NEXT
         * SUCCESSFUL DOWNLOAD (codex audit on #1106, HIGH, both legs).
         *
         * SCPI_ErrorPush is not queue-only in this firmware: SCPI_ErrorPushEx
         * calls SCPI_ErrorEmit (error.c:193 -> :78-84), which synchronously
         * calls context->interface->error(context, err) whenever that callback
         * is non-NULL -- and BOTH transports register one (UsbCdc.c
         * .error = SCPI_USB_Error, wifi_tcp_server.c .error = SCPI_TCP_Error)
         * that formats "**ERROR: %d, \"%s\"\r\n" and writes it straight to the
         * wire. Because this runs at the command boundary, that write lands
         * immediately BEFORE the next command's response:
         *
         *   SYST:STOR:SD:GET "missing.bin"   -> __END_OF_FILE__   (error latched)
         *   SYST:STOR:SD:GET "good.bin"      -> **ERROR: -256, "File name not
         *                                       found"\r\nABC__END_OF_FILE__
         *
         * A marker-delimited binary receiver then stores the error line as the
         * leading bytes of good.bin, or rejects a valid download on a size/CRC
         * mismatch. No pipelining and no race required, and it falsified this
         * PR's own claim that deferring to a command boundary keeps errors out
         * of the data stream: it moved the corruption from THIS download to
         * the NEXT one.
         *
         * ⭐ The remedy is this file's own established pattern, not a new one:
         * #965 hit exactly this (SCPIInterface.c:3927 documents it, naming the
         * same two callbacks and the same format string) and fixed it by
         * swapping context->interface for a stack-local copy with .error
         * nulled. SCPI_ErrorPushEx still updates the error queue, the ESR bits
         * and cmd_error unconditionally (error.c:179-199) -- none of which
         * reads context->interface -- so SYSTem:ERR? still reports -256
         * exactly as before, with no transport write.
         *
         * .control is deliberately left pointing at the real callback, for the
         * reason #965 records: SCPI_ErrorEmit also sets STB_QMA, and
         * SCPI_RegSet's STB/SRE handling can reach interface->control(...)
         * (ieee488.c:170-186). Both registered .control callbacks are no-ops
         * in this firmware -- SCPI_TCP_Control and SCPI_USB_Control each
         * return SCPI_RES_OK with every write commented out, re-verified here
         * -- so nulling .error alone covers every transport-writing path we
         * actually have. ⚠ If either .control is ever made to write, this swap
         * must null it too, or move to a fully-NULL local interface.
         *
         * Bounded under one critical section: info is NULL, so
         * SCPI_ErrorAddInternal never calls SCPIDEFINE_strndup -- one fifo_add
         * plus a few register writes, no allocation.
         *
         * cmd_error needs no save/restore: processCommand() clears it on entry
         * (parser.c:137) and this runs BEFORE SCPI_Input, which is the same
         * placement argument the comment above already rests on. */
        scpi_interface_t * const realInterface = context->interface;
        scpi_interface_t queueOnlyInterface;
        taskENTER_CRITICAL();
        queueOnlyInterface = *realInterface;
        queueOnlyInterface.error = NULL;
        context->interface = &queueOnlyInterface;
        SCPI_ErrorPush(context, (int16_t)err);
        context->interface = realInterface;
        taskEXIT_CRITICAL();
    }
}
