/*******************************************************************************
  File Name:
    m2m_hif.c

  Summary:
    This module contains M2M host interface API implementations.

  Description:
    This module contains M2M host interface API implementations.
 *******************************************************************************/

//DOM-IGNORE-BEGIN
/*
Copyright (C) 2022, Microchip Technology Inc., and its subsidiaries. All rights reserved.

The software and documentation is provided by microchip and its contributors
"as is" and any express, implied or statutory warranties, including, but not
limited to, the implied warranties of merchantability, fitness for a particular
purpose and non-infringement of third party intellectual property rights are
disclaimed to the fullest extent permitted by law. In no event shall microchip
or its contributors be liable for any direct, indirect, incidental, special,
exemplary, or consequential damages (including, but not limited to, procurement
of substitute goods or services; loss of use, data, or profits; or business
interruption) however caused and on any theory of liability, whether in contract,
strict liability, or tort (including negligence or otherwise) arising in any way
out of the use of the software and documentation, even if advised of the
possibility of such damage.

Except as expressly permitted hereunder and subject to the applicable license terms
for any third-party software incorporated in the software and any applicable open
source software license terms, no license or other rights, whether express or
implied, are granted under any patent or other intellectual property rights of
Microchip or any third party.
*/

#include "nm_common.h"
#include "nmbus.h"
#include "nm_bsp.h"
#include "m2m_hif.h"
#include "m2m_types.h"
#include "nmasic.h"
#include "m2m_periph.h"
#include "osal/osal.h"
#define LOG_MODULE LOG_MODULE_WIFI
#include "Util/Logger.h"
#include "Util/TestHooks.h"   /* #1592: HOOK_WINC_FAULT() */
#if HOOK_WINC_FAULT()
#include "nmspi.h"            /* #1592: nm_spi_fault_lose_write_rsp() */
#endif

#define NMI_AHB_DATA_MEM_BASE  0x30000
#define NMI_AHB_SHARE_MEM_BASE 0xd0000

#define WIFI_HOST_RCV_CTRL_0    (0x1070)
#define WIFI_HOST_RCV_CTRL_1    (0x1084)
#define WIFI_HOST_RCV_CTRL_2    (0x1078)
#define WIFI_HOST_RCV_CTRL_3    (0x106c)
#define WIFI_HOST_RCV_CTRL_4    (0x150400)
#define WIFI_HOST_RCV_CTRL_5    (0x1088)

static OSAL_SEM_HANDLE_TYPE hifSemaphore;

typedef struct {
    uint8_t u8ChipMode;
    uint8_t u8ChipSleep;
    uint8_t u8HifRXDone;
    uint8_t u8Interrupt;
    uint32_t u32RxAddr;
    uint32_t u32RxSize;
    tpfHifCallBack pfWifiCb;
    tpfHifCallBack pfIpCb;
    tpfHifCallBack pfOtaCb;
    tpfHifCallBack pfSigmaCb;
    tpfHifCallBack pfHifCb;
    tpfHifCallBack pfCryptoCb;
    tpfHifCallBack pfSslCb;
}tstrHifContext;

volatile tstrHifContext gstrHifCxt;

/* #881: set when an RX done write returned an error. A failed write is
 * AMBIGUOUS: the SPI layer reports failure when only the response was lost,
 * so the write may have reached the WINC. Cleared when the doubt is resolved,
 * a new message is claimed, or the HIF layer is (de)initialised. */
static uint8_t s_u8RxDoneUnsure;
/* #881: count of WINC resets requested -- after a dropped message, or an RX
 * done that could not be confirmed -- read by wifi_manager, which performs the
 * reset; see hif_rx_reset_requests(). #1592: hif_send() also requests resets,
 * on whichever task sends, and hif_receive() runs outside hifSemaphore, so
 * every increment goes through hif_count_reset_request(). */
static volatile uint32_t s_u32RxResetRequests;

static void hif_count_reset_request(void)
{
    OSAL_CRITSECT_DATA_TYPE crit = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
    s_u32RxResetRequests++;
    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, crit);
}

uint32_t hif_rx_reset_requests(void)
{
    return s_u32RxResetRequests;
}

/* #1592: hif_send() asks the WINC for a TX buffer (CTRL_2), polls for the
 * grant and reads its address (CTRL_4), fills it, and hands it back (CTRL_3).
 * A buffer the WINC granted but never got back is lost to it until it is
 * reset; enough of them and every grant is address 0 (#1592). So where
 * hif_send() gives up on a request the WINC may still grant, or on a granted
 * buffer it could not hand back, it asks wifi_manager for a WINC reset, as
 * the RX side does (#881). Outside these, hif_send() never resends CTRL_2 or
 * CTRL_3 (nm_write_reg_no_resend()). Counters below are written only inside
 * hif_send(), which hifSemaphore serialises, and read by wifi_manager. */
#define HIF_GRANT_READ_TRIES  3U   /* failed CTRL_2/CTRL_4 reads per request */
static volatile uint32_t s_u32ZeroGrants;       /* grants of address 0 */
static volatile uint32_t s_u32RealGrants;       /* grants of a buffer */
static volatile uint32_t s_u32HifEpoch;         /* hif_init()s + hif_deinit()s;
                                                 * written there, not in hif_send() */
/* #1592: consecutive failed CTRL_0 reads in hif_isr() while a message is
 * held (RX done pending or unconfirmed). Written only by the WINC task. */
#define HIF_HELD_READ_TRIES   3U
static uint8_t s_u8HeldReadFails;

/* The reason is logged by wifi_manager when it serves the request: hif_send()
 * runs on whichever task sends, some with small stacks, so it formats nothing.
 * A reason overwritten before it is taken is lost from the log only. */
static const char * volatile s_pSendResetWhy;

static void hif_request_reset(const char *why)
{
    s_pSendResetWhy = why;
    hif_count_reset_request();
}

const char *hif_take_send_reset_reason(void)
{
    const char *why = s_pSendResetWhy;
    s_pSendResetWhy = NULL;
    return why;
}

/* #1592: zero this layer's #1592 state at boot. .bss is not zeroed on every
 * reset (#409), and retained counts must not reach wifi_manager's backstop
 * (it only differences them, but a stale value is still noise). Pre-scheduler only:
 * wifi_manager_BootInit(). */
#if HOOK_WINC_FAULT()
static uint8_t s_u8FaultArmed;   /* r5: the hook armed since boot */
/* #1602: SYSTem:DIAGnostic:WINC:FAULT 3 -- the next n WINC inits fail the way
 * a dead first SPI read fails them (nm_drv_init_hold(), see
 * hif_fault_take_init_fail()). Unlike kinds 1 and 2 it is NOT cleared by
 * hif_init()/hif_deinit() or nm_spi_init(): a re-init is what it fails, so
 * each one consumes one. Only an arm, a disarm, or this scrub resets it --
 * and since nothing else does, this scrub is what keeps a stale .bss count
 * (#409) from failing a real boot's init. Set by the SCPI task, consumed by
 * the WINC driver task: under a critical section, like s_u32FaultDupReq. */
static volatile uint32_t s_u32FaultInitFail;
static volatile uint32_t s_u32FaultInitFailUsed;
#endif
void hif_boot_scrub(void)
{
#if HOOK_WINC_FAULT()
    s_u8FaultArmed = 0;
    s_u32FaultInitFail = 0;
    s_u32FaultInitFailUsed = 0;
#endif
    s_u32ZeroGrants = 0;
    s_u32RealGrants = 0;
    s_u32HifEpoch = 0;
    s_pSendResetWhy = NULL;
    s_u8HeldReadFails = 0;
}

void hif_grant_counts(uint32_t *pu32Zero, uint32_t *pu32Real, uint32_t *pu32Epoch)
{
    *pu32Zero = s_u32ZeroGrants;
    *pu32Real = s_u32RealGrants;
    *pu32Epoch = s_u32HifEpoch;
}

#if HOOK_WINC_FAULT()
/* #1592: SYSTem:DIAGnostic:WINC:FAULT 2 -- the next n buffer requests are
 * duplicated: the first grant is abandoned and the buffer asked for again,
 * which is what a resent CTRL_2 write used to do. Set by the SCPI task and
 * decremented by hif_send() on the sending task, so the check and the
 * decrement are one critical section (round 6): a disarm landing between
 * them used to wrap the count to 0xFFFFFFFF, duplicating every request
 * until the backstop reset the WINC. Cleared by hif_init()/hif_deinit(). */
static volatile uint32_t s_u32FaultDupReq;
/* #1592 r5: what the hook consumed since its last arm, which only an arm
 * resets (a WINC re-init clears the armed count, never this), and how many
 * driver (re)initialisations happened since that arm -- so a bench test
 * measures consumption instead of inferring it from what was left unused.
 * Reported only once armed since boot (s_u8FaultArmed, scrubbed at boot). */
static volatile uint32_t s_u32FaultDupUsed;
static uint32_t s_u32FaultArmEpoch, s_u32FaultArmSpiInits;

uint32_t hif_fault_arm(uint8_t u8Kind, uint32_t n)
{
    uint32_t used, spiInits;
    OSAL_CRITSECT_DATA_TYPE crit;
    /* the nm_spi_* calls take s_spiLock, a mutex: never inside the section */
    uint32_t unused = nm_spi_fault_lose_write_rsp(WIFI_HOST_RCV_CTRL_2, (u8Kind == 1U) ? n : 0U);

    nm_spi_fault_counts(&used, &spiInits);
    crit = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
    unused += s_u32FaultDupReq + s_u32FaultInitFail;
    s_u32FaultDupReq = (u8Kind == 2U) ? n : 0U;
    s_u32FaultDupUsed = 0;
    s_u32FaultInitFail = (u8Kind == 3U) ? n : 0U;   /* #1602 */
    s_u32FaultInitFailUsed = 0;
    s_u32FaultArmEpoch = s_u32HifEpoch;
    s_u32FaultArmSpiInits = spiInits;
    s_u8FaultArmed = 1;
    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, crit);
    return unused;
}

void hif_fault_report(uint32_t *pu32Used, uint32_t *pu32Reinit)
{
    uint32_t rspUsed, spiInits;

    *pu32Used = 0U;
    *pu32Reinit = 0U;
    if (!s_u8FaultArmed)
        return;
    OSAL_CRITSECT_DATA_TYPE crit;

    nm_spi_fault_counts(&rspUsed, &spiInits);
    crit = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
    *pu32Used = rspUsed + s_u32FaultDupUsed + s_u32FaultInitFailUsed;
    *pu32Reinit = (s_u32HifEpoch - s_u32FaultArmEpoch) + (spiInits - s_u32FaultArmSpiInits);
    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, crit);
}

/* #1602: consume one WINC:FAULT 3 injection, if one is armed. 1 = fail this
 * init (the caller, nm_drv_init_hold(), takes its nm_spi_init() failure
 * path). Gated on s_u8FaultArmed as well as the count: the count is scrubbed
 * at boot, but an init must never fail on a hook nobody armed. */
uint8_t hif_fault_take_init_fail(void)
{
    uint8_t take = 0;
    OSAL_CRITSECT_DATA_TYPE crit;

    if (!s_u8FaultArmed)
        return 0;
    crit = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
    if (s_u32FaultInitFail != 0U)
    {
        s_u32FaultInitFail--;
        s_u32FaultInitFailUsed++;
        take = 1;
    }
    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, crit);
    return take;
}

static void hif_fault_dup_request(void)
{
    uint32_t reg = 0, addr = 0;
    uint16_t cnt;
    uint8_t take = 0;
    OSAL_CRITSECT_DATA_TYPE crit;

    crit = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);   /* see s_u32FaultDupReq */
    if (s_u32FaultDupReq != 0U)
    {
        s_u32FaultDupReq--;
        s_u32FaultDupUsed++;
        take = 1;
    }
    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, crit);
    if (!take)
        return;
    for (cnt = 0; cnt < 1000U; cnt++)
    {
        if (nm_read_reg_with_ret(WIFI_HOST_RCV_CTRL_2, &reg) != M2M_SUCCESS)
            return;
        if (!(reg & NBIT1))
        {
            if (nm_read_reg_with_ret(WIFI_HOST_RCV_CTRL_4, &addr) != M2M_SUCCESS)
                return;
            /* abandon the grant at addr, and ask again */
            (void)nm_write_reg(WIFI_HOST_RCV_CTRL_2, NBIT1);
            return;
        }
    }
}
#endif

/* #881: acknowledge the message the host holds by setting RX done
 * (CTRL_0 bit 1), with a read-modify-write of a register the WINC also writes.
 *
 * That is safe ONLY while the WINC certainly still holds this message: it
 * posts nothing new until it consumes RX done, so CTRL_0 cannot change under
 * the read-modify-write. After a failed write that is no longer certain -- the
 * write may have landed, been consumed, and the WINC may post its next message
 * at any moment. A second write would then race that post: if the WINC posts
 * between our read and our write, the write overwrites the new message's
 * CTRL_0 and acknowledges it unread. No ordering of host reads closes that,
 * and the WINC1500 has no set-only form of RX done (the driver's only access
 * is this read-modify-write; WINC3400 drivers use a separate register).
 *
 * So after a failed write this NEVER writes again. It reads CTRL_0 only:
 *  - bit 0 set: the WINC has posted a new message, which it does only after
 *    consuming our RX done -- ours landed. The next hif_isr() pass takes it.
 *  - bit 1 set: our RX done is there, not yet consumed -- it landed.
 *  - neither: it did not land, or it landed and was consumed with nothing new
 *    posted yet. That cannot be told apart without writing, so request a WINC
 *    reset (wifi_manager performs it): an outage of seconds, logged, instead
 *    of either a WINC waiting forever or a message silently acknowledged
 *    unread. */
static int8_t hif_set_rx_done(void)
{
    uint32_t reg;
    int8_t ret = M2M_SUCCESS;

    gstrHifCxt.u8HifRXDone = 0;
    ret = nm_read_reg_with_ret(WIFI_HOST_RCV_CTRL_0,&reg);
    if(ret != M2M_SUCCESS)goto ERR1;
    if(s_u8RxDoneUnsure)
    {
        s_u8RxDoneUnsure = 0;
        if(!(reg & (NBIT0 | NBIT1)))
        {
            hif_count_reset_request();
            LOG_E("WiFi: WINC RX done unconfirmed after a bus error; resetting the WINC");
        }
        return M2M_SUCCESS;
    }
    /* Set RX Done, in ONE SPI attempt: nm_write_reg() would resend a write
     * whose response was lost, and a resend is exactly the second write this
     * function must never make. Any failure must reach the code below. */
    reg |= NBIT1;
    ret = nm_write_reg_once(WIFI_HOST_RCV_CTRL_0,reg);
    if(ret != M2M_SUCCESS)
    {
        s_u8RxDoneUnsure = 1;
        goto ERR1;
    }
    return ret;
ERR1:
    /* #881: keep the message marked pending, so the next pass resolves it
     * (above). Upstream cleared the flag even when the write failed, so an RX
     * done that never reached the WINC left it waiting forever. */
    gstrHifCxt.u8HifRXDone = 1;
    return ret;
}

/* #881: drop a received message the host could not read or parse: give its
 * buffer back to the WINC, then request a WINC reset. Upstream's error exits in
 * hif_isr() returned with RX done unwritten: the WINC then raised no further
 * interrupt and granted no buffer, so WiFi stayed dead until the WINC was
 * reset. A single corrupted header read on the shared SPI bus was enough.
 * RX done alone revives the WINC but not what sits above it: the lost message
 * cannot be identified (its header is what failed), and the layers above may
 * be waiting for exactly it. Measured on hardware: dropping one socket
 * receive event left the TCP server's only client slot without a recv() for
 * the 300 s console idle timeout. The reset resynchronises every layer. */
static int8_t hif_drop_rx(const char *why)
{
    int8_t ret;

    if(!gstrHifCxt.u8HifRXDone)
        return M2M_SUCCESS;
    ret = hif_set_rx_done();
    hif_count_reset_request();
    /* log_budget: max=11 */
    LOG_E("WiFi: dropped unreadable WINC message (%s), RX done rc=%d; resetting the WINC", why, (int)ret);
    return ret;
}

/* #881: resolve an RX done whose write failed (hif_set_rx_done() reads, and
 * never writes again). Runs on the WINC task's retry pass; returns an error
 * only while CTRL_0 cannot even be read, so the task keeps re-running it. */
static int8_t hif_retry_rx_done(void)
{
    if(!gstrHifCxt.u8HifRXDone)
        return M2M_SUCCESS;
    return hif_set_rx_done();
}
/**
*   @fn         static void m2m_hif_cb(uint8_t u8OpCode, uint16_t u16DataSize, uint32_t u32Addr)
*   @brief      WiFi call back function
*   @param [in] u8OpCode
*                   HIF Opcode type.
*   @param [in] u16DataSize
*                   HIF data length.
*   @param [in] u32Addr
*                   HIF address.
*   @author
*   @date
*   @version    1.0
*/
static void m2m_hif_cb(uint8_t u8OpCode, uint16_t u16DataSize, uint32_t u32Addr)
{
}
/**
*   @fn     int8_t hif_chip_wake(void);
*   @brief  To Wakeup the chip.
*   @return     The function shall return ZERO for successful operation and a negative value otherwise.
*/

int8_t hif_chip_wake(void)
{
    int8_t ret = M2M_SUCCESS;
    if(gstrHifCxt.u8HifRXDone)
    {
        /*chip already wake for the rx not done no need to send wake request*/
        return ret;
    }
    if(gstrHifCxt.u8ChipSleep == 0)
    {
        if(gstrHifCxt.u8ChipMode != M2M_NO_PS)
        {
            ret = chip_wake();
            if(ret != M2M_SUCCESS)goto ERR1;
        }
        else
        {
        }
    }
    gstrHifCxt.u8ChipSleep++;
ERR1:
    return ret;
}
/*!
@fn \
    void hif_set_sleep_mode(uint8_t u8Pstype);

@brief
    Set the sleep mode of the HIF layer.

@param [in] u8Pstype
                Sleep mode.

@return
    The function SHALL return 0 for success and a negative value otherwise.
*/

void hif_set_sleep_mode(uint8_t u8Pstype)
{
    gstrHifCxt.u8ChipMode = u8Pstype;
}
/*!
@fn \
    uint8_t hif_get_sleep_mode(void);

@brief
    Get the sleep mode of the HIF layer.

@return
    The function SHALL return the sleep mode of the HIF layer.
*/

uint8_t hif_get_sleep_mode(void)
{
    return gstrHifCxt.u8ChipMode;
}

/**
*   @fn     int8_t hif_chip_sleep_sc(void);
*   @brief  To clear the chip sleep but keep the chip sleep
*    @return        The function shall return ZERO for successful operation and a negative value otherwise.
*/

int8_t hif_chip_sleep_sc(void)
{
    if(gstrHifCxt.u8ChipSleep >= 1)
    {
        gstrHifCxt.u8ChipSleep--;
    }
    return M2M_SUCCESS;
}
/**
*   @fn     int8_t hif_chip_sleep(void);
*   @brief  To make the chip sleep.
*    @return        The function shall return ZERO for successful operation and a negative value otherwise.
*/

int8_t hif_chip_sleep(void)
{
    int8_t ret = M2M_SUCCESS;

    if(gstrHifCxt.u8ChipSleep >= 1)
    {
        gstrHifCxt.u8ChipSleep--;
    }

    if(gstrHifCxt.u8ChipSleep == 0)
    {
        if(gstrHifCxt.u8ChipMode != M2M_NO_PS)
        {
            ret = chip_sleep();
            if(ret != M2M_SUCCESS)goto ERR1;
        }
        else
        {
        }
    }
ERR1:
    return ret;
}
/**
*   @fn     int8_t hif_init(void * arg);
*   @brief  To initialize HIF layer.
*   @param [in] arg
*               Pointer to the arguments.
*   @return     The function shall return ZERO for successful operation and a negative value otherwise.
*/

int8_t hif_init(void * arg)
{
    memset((uint8_t*)&gstrHifCxt,0,sizeof(tstrHifContext));
    s_u8RxDoneUnsure = 0;   /* #881: no message is held after (de)init */
    s_u8HeldReadFails = 0;
    s_u32HifEpoch++;            /* #1592: a reset WINC has its buffers back */
    s_pSendResetWhy = NULL;     /* #1592: no request survives a (de)init */
#if HOOK_WINC_FAULT()
    s_u32FaultDupReq = 0;
#endif

    if (OSAL_RESULT_TRUE != OSAL_SEM_Create(&hifSemaphore, OSAL_SEM_TYPE_BINARY, 1, 1))
        return M2M_ERR_INIT;

    hif_register_cb(M2M_REQ_GROUP_HIF,m2m_hif_cb);
    return M2M_SUCCESS;
}
/**
*   @fn     int8_t hif_deinit(void * arg);
*   @brief  To De-initialize HIF layer.
*   @param [in] arg
*               Pointer to the arguments.
*   @return     The function shall return ZERO for successful operation and a negative value otherwise.
*/
int8_t hif_deinit(void * arg)
{
    int8_t ret = M2M_SUCCESS;
    ret = hif_chip_wake();
    /* Release the HIF semaphore that hif_init() creates. Without this, every
     * WINC deinit+reinit cycle (SYST:COMM:LAN:POWer toggle -> wifi_manager
     * Deinit+Init) orphaned the ~88-byte OSAL binary semaphore created at
     * hif_init():224, leaking the heap ~88 B per cycle -> FreeRTOS heap
     * exhaustion -> vApplicationMallocFailedHook wedge after ~87 cycles. The
     * WINC driver was written init-once-at-boot; #334's repeated power cycling
     * exposed the leak. Matches the create/delete balance every other WINC
     * driver file already keeps (e.g. wdrv_winc.c).
     *
     * Guard the delete: hifSemaphore is NULL at boot, and OSAL_SEM_Delete NULLs
     * the handle after deleting, so a NULL handle means "never created / already
     * freed". Deleting NULL would call vSemaphoreDelete(NULL) (UB). This makes
     * deinit safe when reached after a failed/partial hif_init (which returns
     * M2M_ERR_INIT before creating the semaphore) or via an unconditional
     * reinit/double-deinit driver path (e.g. m2m_wifi_reinit_hold). */
    if (hifSemaphore != NULL) {
        OSAL_SEM_Delete(&hifSemaphore);
    }
    memset((uint8_t*)&gstrHifCxt,0,sizeof(tstrHifContext));
    s_u8RxDoneUnsure = 0;   /* #881: no message is held after (de)init */
    s_u8HeldReadFails = 0;
    s_u32HifEpoch++;
    s_pSendResetWhy = NULL;
#if HOOK_WINC_FAULT()
    s_u32FaultDupReq = 0;
#endif
    return ret;
}
/**
*   @fn     int8_t hif_send(uint8_t u8Gid,uint8_t u8Opcode,uint8_t *pu8CtrlBuf,uint16_t u16CtrlBufSize,
                       uint8_t *pu8DataBuf,uint16_t u16DataSize, uint16_t u16DataOffset)
*   @brief  Send packet using host interface.

*   @param [in] u8Gid
*               Group ID.
*   @param [in] u8Opcode
*               Operation ID.
*   @param [in] pu8CtrlBuf
*               Pointer to the Control buffer.
*   @param [in] u16CtrlBufSize
                Control buffer size.
*   @param [in] u16DataOffset
                Packet Data offset.
*   @param [in] pu8DataBuf
*               Packet buffer Allocated by the caller.
*   @param [in] u16DataSize
                Packet buffer size (including the HIF header).
*    @return        The function shall return ZERO for successful operation and a negative value otherwise.
*/

int8_t hif_send(uint8_t u8Gid,uint8_t u8Opcode,uint8_t *pu8CtrlBuf,uint16_t u16CtrlBufSize,
               uint8_t *pu8DataBuf,uint16_t u16DataSize, uint16_t u16DataOffset)
{
    int8_t     ret = M2M_ERR_SEND;
    tstrHifHdr strHif;
    uint8_t    u8Wr = 0;          /* #1592: NM_SPI_WR_* of a failed write */
    uint8_t    u8ReadFails = 0;   /* #1592 */
    uint8_t    u8Granted = 0;     /* #1592 */

    /* #684: bail if the HIF semaphore was deleted by hif_deinit() (WINC powered
     * off). OSAL_SEM_Pend returns FAIL on a NULL handle, so the wait loop below
     * would busy-spin forever instead of blocking — return an error instead of
     * hanging when a send races with / follows deinit. */
    if (hifSemaphore == NULL) {
        return M2M_ERR_SEND;
    }
    while (OSAL_RESULT_FALSE == OSAL_SEM_Pend(&hifSemaphore, OSAL_WAIT_FOREVER))
    {
    }

    strHif.u8Opcode     = u8Opcode&(~NBIT7);
    strHif.u8Gid        = u8Gid;
    strHif.u16Length    = M2M_HIF_HDR_OFFSET;
    if(pu8DataBuf != NULL)
    {
        strHif.u16Length += u16DataOffset + u16DataSize;
    }
    else
    {
        strHif.u16Length += u16CtrlBufSize;
    }
    if (strHif.u16Length <= M2M_HIF_MAX_PACKET_SIZE)
    {
    ret = hif_chip_wake();
        if(ret == M2M_SUCCESS)
        {
            volatile uint32_t reg, dma_addr = 0;
            volatile uint16_t cnt = 0;

            reg = 0UL;
            reg |= (uint32_t)u8Gid;
            reg |= ((uint32_t)u8Opcode<<8);
            reg |= ((uint32_t)strHif.u16Length<<16);
            ret = nm_write_reg(NMI_STATE_REG,reg);
            if(M2M_SUCCESS != ret) goto ERR1;

            reg = 0UL;
            reg |= NBIT1;
            /* #1592: ask for the buffer ONCE. A request that landed is answered
             * by the poll below, response or not; resending it made the WINC
             * grant twice and lose the first buffer. One the WINC refused, or
             * that never left the host, asked for nothing. One whose fate is
             * unknown cannot be polled -- if it never ran, the poll would see
             * no request pending and take CTRL_4's stale address -- nor resent,
             * so the WINC is reset. */
            ret = nm_write_reg_no_resend(WIFI_HOST_RCV_CTRL_2, reg, &u8Wr);
            if(M2M_SUCCESS != ret)
            {
                if(u8Wr == NM_SPI_WR_UNKNOWN) hif_request_reset("request unconfirmed");
                if(u8Wr != NM_SPI_WR_LANDED) goto ERR1;
            }
#if HOOK_WINC_FAULT()
            hif_fault_dup_request();
#endif

            dma_addr = 0;

            for(cnt = 0; cnt < 1000; cnt ++)
            {
                ret = nm_read_reg_with_ret(WIFI_HOST_RCV_CTRL_2,(uint32_t *)&reg);
                /* #1592: the request is outstanding whatever this read did,
                 * so keep polling; a grant nobody reads is a lost buffer. */
                if(ret != M2M_SUCCESS)
                {
                    if(++u8ReadFails < HIF_GRANT_READ_TRIES) continue;
                    break;
                }
                /*
                 * If it takes too long to get a response, the slow down to
                 * avoid back-to-back register read operations.
                 */
                if(cnt >= 500) {
                    if(cnt < 501) {
                        M2M_INFO("Slowing down...\r\n");
                    }
                    nm_sleep(1);
                }
                if (!(reg & NBIT1))
                {
                    /* #1592: the grant is made; its address is read until it
                     * is known (a read changes nothing), within the budget. */
                    do {
                        ret = nm_read_reg_with_ret(WIFI_HOST_RCV_CTRL_4,(uint32_t *)&dma_addr);
                    } while((ret != M2M_SUCCESS) && (++u8ReadFails < HIF_GRANT_READ_TRIES));
                    if(ret != M2M_SUCCESS) {
                        /*in case of read error clear the DMA address and return error*/
                        dma_addr = 0;
                        hif_request_reset("grant unreadable");
                        goto ERR1;
                    }
                    u8Granted = 1;
                    /*in case of success break */
                    break;
                }
            }

            if (dma_addr != 0)
            {
                s_u32RealGrants++;          /* #1592 */
                volatile uint32_t u32CurrAddr;
                u32CurrAddr = dma_addr;
                strHif.u16Length=NM_BSP_B_L_16(strHif.u16Length);
                ret = nm_write_block(u32CurrAddr, (uint8_t*)&strHif, M2M_HIF_HDR_OFFSET);
                if(M2M_SUCCESS != ret) goto ERR_GRANTED;
                u32CurrAddr += M2M_HIF_HDR_OFFSET;
                if(pu8CtrlBuf != NULL)
                {
                    ret = nm_write_block(u32CurrAddr, pu8CtrlBuf, u16CtrlBufSize);
                    if(M2M_SUCCESS != ret) goto ERR_GRANTED;
                    u32CurrAddr += u16CtrlBufSize;
                }
                if(pu8DataBuf != NULL)
                {
                    u32CurrAddr += (u16DataOffset - u16CtrlBufSize);
                    ret = nm_write_block(u32CurrAddr, pu8DataBuf, u16DataSize);
                    if(M2M_SUCCESS != ret) goto ERR_GRANTED;
                    u32CurrAddr += u16DataSize;
                }

                reg = dma_addr << 2;
                reg |= NBIT1;
                /* #1592: hand the buffer back ONCE, for the same reason as
                 * CTRL_2. One that landed is the WINC's message, so this send
                 * succeeded. One refused or never sent leaves the buffer
                 * granted and unreturned; one whose fate is unknown may have
                 * done either. Both reset the WINC, and neither is reported
                 * as sent: the caller would count bytes the WINC may never
                 * send, and wait for a send callback that may never come. */
                ret = nm_write_reg_no_resend(WIFI_HOST_RCV_CTRL_3, reg, &u8Wr);
                if(M2M_SUCCESS != ret)
                {
                    if(u8Wr != NM_SPI_WR_LANDED) goto ERR_GRANTED;
                    ret = M2M_SUCCESS;
                }
            }
            else
            {
                /* #1592: NBIT1 cleared with address 0 is the WINC saying it
                 * has no buffer. No grant seen at all means the request is
                 * still outstanding, and a later grant would be lost. */
                if(u8Granted)
                {
                    s_u32ZeroGrants++;
                }
                else
                {
                    hif_request_reset((u8ReadFails != 0U) ? "poll unreadable" : "poll timeout");
                }
                ret = hif_chip_sleep();
                M2M_DBG("Failed to alloc rx size %d\r\n", ret);
                ret = M2M_ERR_MEM_ALLOC;
                goto ERR2;
            }

        }
        else
        {
            M2M_ERR("(HIF)Failed to wakeup the chip\r\n");
            goto ERR2;
        }
    }
    else
    {
        M2M_ERR("HIF message length (%d) exceeds max length (%d)\r\n",strHif.u16Length, M2M_HIF_MAX_PACKET_SIZE);
        ret = M2M_ERR_SEND;
        goto ERR2;
    }
    /*actual sleep ret = M2M_SUCCESS*/
    ret = hif_chip_sleep();
    OSAL_SEM_Post(&hifSemaphore);
    return ret;
ERR_GRANTED:
    /* #1592: a granted buffer that cannot be handed back -- or whose hand-back
     * is unconfirmed -- is lost to the WINC. */
    hif_request_reset("buffer not returned");
ERR1:
    /*reset the count but no actual sleep as it already bus error*/
    hif_chip_sleep_sc();
ERR2:
    OSAL_SEM_Post(&hifSemaphore);
    /*logical error*/
    return ret;
}
/**
*   @fn     hif_isr
*   @brief  Host interface interrupt service routine
*   @author M. Abdelmawla
*   @date   15 July 2012
*   @return 1 in case of interrupt received else 0 will be returned
*   @version    1.0
*/
static int8_t hif_isr(void)
{
    int8_t ret = M2M_SUCCESS;
    uint32_t reg;
    tstrHifHdr strHif;

    /* #684: bail if the HIF semaphore was deleted by hif_deinit() (WINC powered
     * off). OSAL_SEM_Pend returns FAIL on a NULL handle, so the wait loop below
     * would busy-spin forever instead of blocking — hang the WINC receive path.
     * Return an error if this handler runs after / racing with deinit. */
    if (hifSemaphore == NULL) {
        return M2M_ERR_BUS_FAIL;
    }
    while (OSAL_RESULT_FALSE == OSAL_SEM_Pend(&hifSemaphore, OSAL_WAIT_FOREVER))
    {
    }

    ret = nm_read_reg_with_ret(WIFI_HOST_RCV_CTRL_0, &reg);
    if(M2M_SUCCESS == ret)
    {
        s_u8HeldReadFails = 0;   /* #1592 */
        if(reg & 0x1)   /* New interrupt has been received */
        {
            uint16_t size;

            /*Clearing RX interrupt*/
            reg &= ~NBIT0;
            ret = nm_write_reg(WIFI_HOST_RCV_CTRL_0,reg);
            if(ret != M2M_SUCCESS)goto ERR1;
            gstrHifCxt.u8HifRXDone = 1;
            /* #881: a new message means the WINC consumed any earlier RX done. */
            s_u8RxDoneUnsure = 0;
            size = (uint16_t)((reg >> 2) & 0xfff);
            if (size > 0) {
                uint32_t address = 0;
                /**
                start bus transfer
                **/
                ret = nm_read_reg_with_ret(WIFI_HOST_RCV_CTRL_1, &address);
                if(M2M_SUCCESS != ret)
                {
                    M2M_ERR("(hif) WIFI_HOST_RCV_CTRL_1 bus fail\r\n");
                    hif_drop_rx("ctrl1 read");
                    goto ERR1;
                }
                gstrHifCxt.u32RxAddr = address;
                gstrHifCxt.u32RxSize = size;
                ret = nm_read_block(address, (uint8_t*)&strHif, sizeof(tstrHifHdr));
                strHif.u16Length = NM_BSP_B_L_16(strHif.u16Length);
                if(M2M_SUCCESS != ret)
                {
                    M2M_ERR("(hif) address bus fail\r\n");
                    hif_drop_rx("header read");
                    goto ERR1;
                }
                if(strHif.u16Length != size)
                {
                    if((size - strHif.u16Length) > 4)
                    {
                        M2M_ERR("(hif) Corrupted packet Size = %u <L = %u, G = %u, OP = %02X>\r\n",
                            size, strHif.u16Length, strHif.u8Gid, strHif.u8Opcode);
                        ret = M2M_ERR_BUS_FAIL;
                        hif_drop_rx("size");
                        goto ERR1;
                    }
                }

                OSAL_SEM_Post(&hifSemaphore);

                if(M2M_REQ_GROUP_WIFI == strHif.u8Gid)
                {
                    if(gstrHifCxt.pfWifiCb)
                        gstrHifCxt.pfWifiCb(strHif.u8Opcode,strHif.u16Length - M2M_HIF_HDR_OFFSET, address + M2M_HIF_HDR_OFFSET);
                    else
                        M2M_ERR("WIFI callback is not registered\r\n");
                }
                else if(M2M_REQ_GROUP_IP == strHif.u8Gid)
                {
                    if(gstrHifCxt.pfIpCb)
                        gstrHifCxt.pfIpCb(strHif.u8Opcode,strHif.u16Length - M2M_HIF_HDR_OFFSET, address + M2M_HIF_HDR_OFFSET);
                    else
                        M2M_ERR("Socket callback is not registered\r\n");
                }
                else if(M2M_REQ_GROUP_OTA == strHif.u8Gid)
                {
                    if(gstrHifCxt.pfOtaCb)
                        gstrHifCxt.pfOtaCb(strHif.u8Opcode,strHif.u16Length - M2M_HIF_HDR_OFFSET, address + M2M_HIF_HDR_OFFSET);
                    else
                        M2M_ERR("Ota callback is not registered\r\n");
                }
                else if(M2M_REQ_GROUP_CRYPTO == strHif.u8Gid)
                {
                    if(gstrHifCxt.pfCryptoCb)
                        gstrHifCxt.pfCryptoCb(strHif.u8Opcode,strHif.u16Length - M2M_HIF_HDR_OFFSET, address + M2M_HIF_HDR_OFFSET);
                    else
                        M2M_ERR("Crypto callback is not registered\r\n");
                }
                else if(M2M_REQ_GROUP_SIGMA == strHif.u8Gid)
                {
                    if(gstrHifCxt.pfSigmaCb)
                        gstrHifCxt.pfSigmaCb(strHif.u8Opcode,strHif.u16Length - M2M_HIF_HDR_OFFSET, address + M2M_HIF_HDR_OFFSET);
                    else
                        M2M_ERR("Sigma callback is not registered\r\n");
                }
                else if(M2M_REQ_GROUP_SSL == strHif.u8Gid)
                {
                    if(gstrHifCxt.pfSslCb)
                        gstrHifCxt.pfSslCb(strHif.u8Opcode,strHif.u16Length - M2M_HIF_HDR_OFFSET, address + M2M_HIF_HDR_OFFSET);
                    else
                        M2M_ERR("SSL callback is not registered\r\n");
                }
                else
                {
                    M2M_ERR("(hif) invalid group ID\r\n");
                    hif_drop_rx("group");
                    return M2M_ERR_BUS_FAIL;
                }
                if(gstrHifCxt.u8HifRXDone)
                {
                    M2M_ERR("(hif) host app didn't set RX Done <%u><%X>\r\n", strHif.u8Gid, strHif.u8Opcode);
                    ret = hif_set_rx_done();
                    if(ret != M2M_SUCCESS)
                        return ret;
                }

                return M2M_SUCCESS;
            }
            else
            {
                M2M_ERR("(hif) Wrong size\r\n");
                ret = M2M_ERR_RCV;
                hif_drop_rx("zero size");
                goto ERR1;
            }
        }
        else
        {
            M2M_ERR("(hif) False interrupt %lx\r\n",reg);
            /* #881: a message is still pending only if an RX done write
             * failed. The WINC task re-runs this handler after any error
             * (wdrv_winc.c re-posts drvEventSemaphore), so resolve it here.
             * A failure to resolve is returned as an error, or the task
             * stops re-running the handler with the message still pending. */
            ret = hif_retry_rx_done();
            goto ERR1;
        }
    }
    else
    {
        M2M_ERR("(hif) Failed to read interrupt reg\r\n");
        /* #1592: while a message is held, its RX done can be neither written
         * nor confirmed without this read. Give up after a few passes and
         * reset the WINC, rather than retry for as long as the bus fails. */
        if(gstrHifCxt.u8HifRXDone && (++s_u8HeldReadFails >= HIF_HELD_READ_TRIES))
        {
            s_u8HeldReadFails = 0;
            s_u8RxDoneUnsure = 0;
            gstrHifCxt.u8HifRXDone = 0;
            hif_request_reset("RX done unresolved");
        }
        goto ERR1;
    }

ERR1:
    OSAL_SEM_Post(&hifSemaphore);
    return ret;
}

/**
*   @fn     hif_handle_isr(void)
*   @brief  Handle interrupt received from NMC1500 firmware.
*   @return     The function SHALL return 0 for success and a negative value otherwise.
*/

int8_t hif_handle_isr(void)
{
    int8_t ret = M2M_SUCCESS;

    ret = hif_isr();
    if (M2M_SUCCESS != ret)
    {
        M2M_ERR("(hif) Fail to handle interrupt %d try again..\r\n",ret);
    }

    return ret;
}
/*
*   @fn     hif_receive
*   @brief  Host interface interrupt service routine
*   @param [in] u32Addr
*               Receive start address
*   @param [out]    pu8Buf
*               Pointer to receive buffer. Allocated by the caller
*   @param [in] u16Sz
*               Receive buffer size
*   @param [in] isDone
*               If you don't need any more packets send True otherwise send false
*   @return     The function shall return ZERO for successful operation and a negative value otherwise.
*/
int8_t hif_receive(uint32_t u32Addr, uint8_t *pu8Buf, uint16_t u16Sz, uint8_t isDone)
{
    int8_t ret = M2M_SUCCESS;
    if((u32Addr == 0)||(pu8Buf == NULL) || (u16Sz == 0))
    {
        if(isDone)
        {
            /* set RX done. #881: as below, a failure stays pending for
             * hif_isr()'s post-callback pass and is not the caller's. */
            (void)hif_set_rx_done();
            ret = M2M_SUCCESS;
        }
        else
        {
            ret = M2M_ERR_FAIL;
            M2M_ERR(" hif_receive: Invalid argument\r\n");
        }
        goto ERR1;
    }

    if(u16Sz > gstrHifCxt.u32RxSize)
    {
        ret = M2M_ERR_FAIL;
        M2M_ERR("APP Requested Size is larger than the received buffer size <%u><%lu>\r\n", u16Sz, gstrHifCxt.u32RxSize);
        goto ERR1;
    }
    if((u32Addr < gstrHifCxt.u32RxAddr)||((u32Addr + u16Sz)>(gstrHifCxt.u32RxAddr + gstrHifCxt.u32RxSize)))
    {
        ret = M2M_ERR_FAIL;
        M2M_ERR("APP Requested Address beyond the received buffer address and length\r\n");
        goto ERR1;
    }

    /* Receive the payload */
    ret = nm_read_block(u32Addr, pu8Buf, u16Sz);
    if(ret != M2M_SUCCESS)goto ERR1;

    /* check if this is the last packet */
    if((((gstrHifCxt.u32RxAddr + gstrHifCxt.u32RxSize) - (u32Addr + u16Sz)) <= 0) || isDone)
    {
        /* set RX done. #881: its failure is NOT this call's failure. The
         * payload is already read and intact, and callers deliver it only on
         * success (Socket_ReadSocketData() drops the app callback otherwise,
         * so a TCP client was never re-armed with recv() and stalled until the
         * console idle timeout). The RX done itself stays pending and is
         * resolved by hif_isr()'s post-callback pass: confirmed, or a WINC
         * reset. Whether the WINC is reset is decided there, from CTRL_0,
         * and is independent of this: on hardware a landed RX done is
         * usually consumed before that read and so ALSO ends in a reset
         * (#881, bench 2026-11-13, n=1). What delivering buys is the payload,
         * which a reset alone would lose. */
        (void)hif_set_rx_done();
        ret = M2M_SUCCESS;
    }

ERR1:
    return ret;
}

/**
*   @fn     hif_register_cb
*   @brief  To set Callback function for every component
*   @param [in] u8Grp
*               Group to which the Callback function should be set.
*   @param [in] fn
*               function to be set
*   @return     The function shall return ZERO for successful operation and a negative value otherwise.
*/

int8_t hif_register_cb(uint8_t u8Grp,tpfHifCallBack fn)
{
    int8_t ret = M2M_SUCCESS;
    switch(u8Grp)
    {
        case M2M_REQ_GROUP_IP:
            gstrHifCxt.pfIpCb = fn;
            break;
        case M2M_REQ_GROUP_WIFI:
            gstrHifCxt.pfWifiCb = fn;
            break;
        case M2M_REQ_GROUP_OTA:
            gstrHifCxt.pfOtaCb = fn;
            break;
        case M2M_REQ_GROUP_HIF:
            gstrHifCxt.pfHifCb = fn;
            break;
        case M2M_REQ_GROUP_CRYPTO:
            gstrHifCxt.pfCryptoCb = fn;
            break;
        case M2M_REQ_GROUP_SIGMA:
            gstrHifCxt.pfSigmaCb = fn;
            break;
        case M2M_REQ_GROUP_SSL:
            gstrHifCxt.pfSslCb = fn;
            break;
        default:
            M2M_ERR("GRp ? %d\r\n", u8Grp);
            ret = M2M_ERR_FAIL;
            break;
    }
    return ret;
}

//DOM-IGNORE-END
