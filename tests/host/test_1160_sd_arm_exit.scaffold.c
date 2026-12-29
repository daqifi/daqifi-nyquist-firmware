/* ==========================================================================
 * test_1160_sd_arm_exit.scaffold.c -- host stand-ins and cases for the REAL
 * text of every SD arm site (issue #1160).
 *
 * NOT compiled directly. `check_1160_arm_exit.py` fills the three
 * `@@...@@` placeholders below with text EXTRACTED VERBATIM from
 * SCPIStorageSD.c / SCPIInterface.c, compiles the result and runs it, then
 * does the same for every mutant of every site (see that file's docstring for
 * the contract and for why the extraction lives there).
 *
 * WHAT THIS ESTABLISHES, per arm site: with the arm driven to REFUSE, the
 * handler returns its error result and does not reach the code that follows
 * the arm. The control case (arm accepted) proves that "the code that follows"
 * is reachable at all, so the refusal case cannot pass vacuously.
 *
 * WHAT IT DOES NOT ESTABLISH: everything upstream of the arm (the stand-ins
 * below accept every precondition), the SD manager's own behaviour, and any
 * concurrency property -- that is test_971's territory and hardware's.
 *
 * "WHAT FOLLOWS THE ARM" is observed through counters AS WELL AS the return
 * value: the refusal handlers initialise `result` to SCPI_RES_ERR, so a
 * fall-through that ends in an error for an unrelated reason would still read
 * as a correct refusal by return code alone.
 * ========================================================================== */
#include "test_framework.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define STUB __attribute__((unused)) static

/* ---- libscpi / firmware types, minimal ---------------------------------- */
typedef enum { SCPI_RES_OK = 1, SCPI_RES_ERR = -1 } scpi_result_t;
#define SCPI_ERROR_EXECUTION_ERROR (-200)
#define SCPI_ERROR_ILLEGAL_PARAMETER_VALUE (-224)
#define SCPI_ERROR_DATA_TYPE_ERROR (-104)
#define SCPI_ERROR_DATA_OUT_OF_RANGE (-222)
#define SCPI_ERROR_SETTINGS_CONFLICT (-221)
#define SCPI_TOKEN_UNKNOWN 0
#define SCPI_TOKEN_PROGRAM_MNEMONIC 1
#define SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA 2
#define SCPI_ERROR_PARAMETER_NOT_ALLOWED (-108)
#define SCPI_ERROR_INVALID_STRING_DATA (-151)
#define TRUE 1
#define FALSE 0
#include "../../firmware/src/services/sd_card_services/sd_get_frame.h"
#include "../../firmware/src/Util/SdReplyFraming.h"   /* #1399: ListDir's timeout reconcile */
typedef struct scpi_t scpi_t;
struct scpi_interface_t {
    size_t (*write)(scpi_t *context, const char *data, size_t len);
};
struct scpi_t {
    struct scpi_interface_t *interface;
    /* fw#1265 r2: the preliminary parser's result the GET handler reads
     * (libscpi types.h scpi_parser_state_t). Zero = a well-formed line. */
    struct { struct { const char *ptr; } programData; int numberOfParameters; } parser_state;
    /* fw#1115: SCPI_StorageSDListDir hand-reconciles libscpi types.h's
     * scpi_t.line_open after its bypass write (the SD task's listing goes
     * to the wire outside interface->write()). */
    bool line_open;   /* bool, as libscpi's scpi_bool_t (types.h) */
    /* #1403: the same reconcile also records the listing as this unit's
     * payload (types.h unit_output, msg_payload). */
    bool unit_output;
    bool msg_payload;
    /* #1400: and marks the open line as the listing's last line (types.h
     * line_multiline). */
    bool line_multiline;
    /* #1689 (PR #1715 audit r4): the message's reply is cut (types.h);
     * LISt? reads it after its entry flush. */
    bool reply_cut;
};

#define SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX 63
#define SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX 63
typedef enum {
    SD_CARD_MANAGER_MODE_NONE = 0,
    SD_CARD_MANAGER_MODE_READ,
    SD_CARD_MANAGER_MODE_WRITE,
    SD_CARD_MANAGER_MODE_LIST_DIRECTORY,
    SD_CARD_MANAGER_MODE_DELETE_FILE,
    SD_CARD_MANAGER_MODE_FORMAT,
    SD_CARD_MANAGER_MODE_GET_SPACE,
    SD_CARD_MANAGER_MODE_COMPUTE_CRC,
} sd_card_manager_mode_t;
typedef enum { SD_CARD_REPLY_USB = 0, SD_CARD_REPLY_WIFI_TCP = 1 } sd_card_reply_t;
typedef sd_card_reply_t sd_card_manager_reply_target_t;   /* #1479: SD_WaiterOf */
/* #1479: the ticket LIST / DELete / SPACe open before writing `mode`. */
typedef struct {
    uint32_t gen;
    sd_card_manager_reply_target_t waiter;
} sd_card_manager_op_ticket_t;
typedef struct {
    bool enable;
    sd_card_manager_mode_t mode;
    sd_card_reply_t replyTarget;
    uint32_t replyGeneration;
    char directory[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1];
    char opDirectory[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1];
    char file[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
    char opFile[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
    bool opRooted;           /* #1387 */
    uint32_t opGetTag;       /* fw#1265 */
    bool opGetTagValid;      /* fw#1265 */
    uint64_t minFreeBytes;
} sd_card_manager_settings_t;
typedef struct { const char *ptr; int len; int type; } scpi_parameter_t;
/* fw#1265 r4: the tagged-GET pending record the handler text references (the real
 * file declares it above the handler); an untagged GET never touches it. */
static sd_get_pending_t gSdGetPending;

#define BOARDRUNTIME_SD_CARD_SETTINGS 1
#define SCPI_SD_LIST_TIMEOUT_MS 10000
#define SCPI_SD_DELETE_TIMEOUT_MS 5000
#define SCPI_SD_SPACE_TIMEOUT_MS 10000
#define SD_CARD_NOT_ENABLED_ERROR_MSG "\r\nError !! Please Enabled SD Card\r\n"
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define LOG_E(...) ((void)0)
#define LOG_D(...) ((void)0)
#define LOG_SD_BUSY(cmd) ((void)0)

/* ---- observation counters ------------------------------------------------ */
static int gArmCalls;        /* every arm entry, any of the three real names  */
static int gReleaseCalls;    /* sd_card_manager_ReleaseClaim                  */
static int gErrorPushes;     /* SCPI_ErrorPush                                */
static int gWaitCalls;       /* WaitForCompletion[Pumped] -- what follows LIST/DEL/SPACe */
static int gResultCalls;     /* a wait's result / GetSpaceInfo / ResultUInt64 */
static int gTicketsOpen;     /* #1479: opened minus (abandoned + waited out)  */
static int gFellThrough;     /* the slices' marker for "execution continued"  */
static int gClearFormat;     /* onRefused callback                            */
static bool gArmAccepts;

static sd_card_manager_settings_t gCfg;
/* PR #1715 r4: a write that cuts, as SCPI_TransportWrite does when a retry
 * budget runs out; and an opt-in model of the claim's exclusivity, so a case
 * can show a refused arm really released it. Both off by default. */
static bool gWriteCuts;
static int gCutLosses;       /* SCPI_ReplyCutLoss                             */
static bool gClaimExclusive;
static bool gClaimHeld;
static size_t gWriteStub(scpi_t *c, const char *d, size_t l) {
    (void)d;
    if (gWriteCuts) {
        c->reply_cut = true;
        return 0;
    }
    return l;
}
static struct scpi_interface_t gIface = { gWriteStub };
static scpi_t gCtx = { &gIface };

STUB void *BoardRunTimeConfig_Get(int which) { (void)which; return &gCfg; }
STUB void SCPI_ErrorPush(scpi_t *c, int e) { (void)c; (void)e; gErrorPushes++; }
STUB void SCPI_ExecutionError(scpi_t *c, const char *m) { (void)c; (void)m; gErrorPushes++; }
STUB void sd_card_manager_ReleaseClaim(void) { gReleaseCalls++; gClaimHeld = false; }
STUB void SCPI_ReplyCutLoss(scpi_t *c) { (void)c; gCutLosses++; }
STUB bool sd_card_manager_TryClaim(void) { return true; }
STUB bool sd_card_manager_IsBusy(void) { return false; }
STUB void sd_card_manager_InvalidateCrcResult(void) {}
STUB void sd_card_manager_SetFormatPending(void) {}
STUB void sd_card_manager_ClearFormatStatus(void) { gClearFormat++; }
STUB bool sd_card_manager_ReadBufferReady(void) { return true; }
STUB bool wifi_tcp_server_ContextIsTcp(scpi_t *c) { (void)c; return false; }
STUB uint32_t wifi_tcp_server_GetIssuerGeneration(void) { return 0u; }
STUB bool DRV_SDSPI_CrcModePending(int i) { (void)i; return false; }
STUB const char *SD_SuspendReasonText(void) { return "stand-in reason"; }

/* The arm. Like the real refusal (sd_card_manager.c's #589 branch) it clears
 * `mode` itself and returns false; the three real entry names share it. */
static bool arm(sd_card_manager_settings_t *cfg) {
    gArmCalls++;
    if (!gArmAccepts) {
        cfg->mode = SD_CARD_MANAGER_MODE_NONE;
        return false;
    }
    return true;
}
STUB bool sd_card_manager_UpdateSettings(sd_card_manager_settings_t *c) { return arm(c); }
STUB bool sd_card_manager_UpdateSettingsForPlainWrite(sd_card_manager_settings_t *c) { return arm(c); }
STUB bool sd_card_manager_UpdateSettingsForStreamingLog(sd_card_manager_settings_t *c) { return arm(c); }

/* What FOLLOWS the arm in LIST / DELete / SPACe. Everything reports success,
 * so a handler that falls through after a refusal returns OK (a wrong answer)
 * AND moves the counters; the counters are the finer oracle, and are what keeps
 * this honest if a later edit makes a fall-through end in an error anyway. */
/* #1479: a wait ends its ticket (the real one collects or abandons it), and a
 * result delivered through `opSucceeded` counts as reading a result. */
STUB sd_card_manager_op_ticket_t sd_card_manager_OpTicketOpen(
        sd_card_manager_reply_target_t w, sd_card_manager_mode_t m) {
    (void)m; gTicketsOpen++;
    sd_card_manager_op_ticket_t t = { 1u, w };
    return t;
}
STUB void sd_card_manager_OpTicketAbandon(sd_card_manager_op_ticket_t t) { (void)t; gTicketsOpen--; }
/* fw#1501 r2: only after a timed-out wait, and wait_stub always completes, so
 * never reached here; the wait already counted its ticket as ended. */
STUB void sd_card_manager_OpTicketCancel(sd_card_manager_op_ticket_t t, sd_card_manager_settings_t *c) { (void)t; (void)c; }
static bool wait_stub(bool *ok) {
    gWaitCalls++; gTicketsOpen--;
    if (ok != NULL) { *ok = true; gResultCalls++; }
    return true;
}
STUB bool sd_card_manager_WaitForCompletion(sd_card_manager_op_ticket_t t, uint32_t ms, bool *ok) { (void)t; (void)ms; return wait_stub(ok); }
STUB bool sd_card_manager_WaitForCompletionPumped(sd_card_manager_op_ticket_t t, uint32_t ms, bool *ok) { (void)t; (void)ms; return wait_stub(ok); }
/* #1385: ListDir re-checks the USB reopen latch after the wait; never set here. */
STUB bool UsbCdc_ReopenAbandonInCommand(void) { return false; }
/* #1399: ListDir clears and reads the listing's framing word (app_freertos.c). */
STUB uint32_t sd_reply_FramingReset(void) { return 1u; }
STUB uint32_t sd_reply_FramingClose(uint32_t gen) { (void)gen; return 0u; }
STUB bool sd_card_manager_GetSpaceInfo(uint64_t *f, uint64_t *t) { gResultCalls++; *f = 0; *t = 0; return true; }
STUB bool sd_card_manager_OpTicketSpace(sd_card_manager_op_ticket_t k, uint64_t *f, uint64_t *t) { (void)k; gResultCalls++; *f = 0; *t = 0; return true; }
STUB void SCPI_ResultUInt64(scpi_t *c, uint64_t v) { (void)c; (void)v; gResultCalls++; }

/* Upstream of the arm: every precondition passes. */
static const char *gParam = "a.csv";
STUB int SCPI_ParamCharacters(scpi_t *c, const char **buf, size_t *len, int mandatory) {
    (void)c; (void)mandatory;
    *buf = gParam;
    *len = strlen(gParam);
    return 1;
}
/* fw#1265: the optional 2nd parameter (the tag) is ABSENT here -- an untagged GET,
 * which is what this file's refusal cases are about. libscpi's absent answer is
 * FALSE with the token left PROGRAM_MNEMONIC and nothing pushed; the tagged
 * paths are test_1265's. */
STUB int SCPI_Parameter(scpi_t *c, scpi_parameter_t *p, int mandatory) {
    (void)c; (void)mandatory;
    p->ptr = NULL; p->len = 0; p->type = SCPI_TOKEN_PROGRAM_MNEMONIC;
    return 0;
}
STUB int SCPI_ParamIsNumber(scpi_parameter_t *p, int suffix) { (void)p; (void)suffix; return 1; }
STUB bool SD_StreamingIsLive(void) { return false; }
STUB bool SD_ClaimOrRefuse(scpi_t *c, const char *cmd) {
    (void)c; (void)cmd;
    if (gClaimExclusive && gClaimHeld) {
        return false;
    }
    gClaimHeld = true;
    return true;
}
/* fw#1777: the handlers snapshot gSdDirGeneration before resolving the operand
 * and call SD_RefuseIfDirMoved right after the claim. Nothing in this file
 * moves the directory, so it never refuses here;
 * check_1777_operand_dir_race.py runs the REAL helper. */
__attribute__((unused)) static volatile uint32_t gSdDirGeneration;
STUB bool SD_RefuseIfDirMoved(scpi_t *c, const char *cmd, uint32_t gen, bool rooted,
                              bool invalidateCrc) {
    (void)c; (void)cmd; (void)gen; (void)rooted; (void)invalidateCrc;
    return false;
}
STUB sd_card_manager_reply_target_t SD_WaiterOf(const scpi_t *c) { (void)c; return SD_CARD_REPLY_USB; }   /* #1479 */
STUB bool SD_RefuseIfSuspended(scpi_t *c, const char *cmd) { (void)c; (void)cmd; return false; }
STUB bool SCPI_CheckSDCardPresent(scpi_t *c) { (void)c; return true; }
STUB bool SD_ValidatePathParam(const char *p, size_t n, bool isFileName) { (void)p; (void)n; (void)isFileName; return true; }
/* #1386: the operand sites compare against SD_OPERAND_MAX. The scaffold keeps
 * its own length limit; the real limit is test_1386_sd_operand.c's. */
#define SD_OPERAND_MAX SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX
STUB const char *SD_StripConfiguredDir(const char *p, size_t *n, const char *dir) {
    (void)n; (void)dir;
    return p;
}
/* #1387: the rooted-operand resolution. The scaffold keeps ONE limit for both
 * forms (its opFile is the 40-character one); the real rooted limit and rules
 * are test_1386_sd_operand.c's. */
STUB bool SdOperand_IsRooted(const char *p, size_t n) { return p != NULL && n > 0u && p[0] == '/'; }
STUB size_t SdOperand_Limit(bool rooted) { (void)rooted; return SD_OPERAND_MAX; }
STUB const char *SD_ResolveOperand(const char *p, size_t *n, const char *dir, bool *rooted) {
    (void)n; (void)dir;
    *rooted = false;
    return p;
}

/* Streaming-site stand-ins. */
STUB void SCPI_ClearStreamingOperBits(void *s) { (void)s; }
STUB void SCPI_UnpublishStartInterface(void *s, int a, int b, int c, int d) {
    (void)s; (void)a; (void)b; (void)c; (void)d;
}
STUB scpi_result_t SCPI_StartFailedAfterStop(void) { return SCPI_RES_ERR; }
/* #1279: SD:BENCH and SD:GET restore the idle SD buffers before arming. */
STUB bool SCPI_RestoreIdleSdBuffers(void) { return true; }

/* ======================= REAL TEXT, extracted verbatim ===================== */
/*@@FUNCS@@*/

/* The two captured-form sites cannot be compiled as whole functions (the
 * streaming handler is ~1250 lines of FreeRTOS/WiFi/nanopb), so each is a
 * SLICE of the real function: from the captured arm to the success-path
 * release that follows the refusal block. The wrapper declares the locals the
 * slice reads and plants `gFellThrough++` where the real function continues. */
STUB scpi_result_t bench_arm_slice(scpi_t *context) {
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t *pSDCardRuntimeConfig = &gCfg;
    /*@@SLICE_BENCH@@*/
    gFellThrough++;
    result = SCPI_RES_OK;
__exit_point:
    return result;
}

STUB scpi_result_t stream_arm_slice(scpi_t *context) {
    sd_card_manager_settings_t *pSDCardSettings = &gCfg;
    void *pRunTimeStreamConfig = NULL;
    int ifaceForStart = 0, ifaceAtDetect = 0, ifaceGenPinned = 0, ifaceSetsPinned = 0;
    /*@@SLICE_STREAM@@*/
    gFellThrough++;
    return SCPI_RES_OK;
}

/* ============================== the cases ================================== */
typedef scpi_result_t (*site_fn)(scpi_t *);
typedef struct {
    const char *name;
    site_fn fn;
    int waitsOnSuccess;   /* gWaitCalls expected when the arm is accepted */
    bool slice;           /* uses gFellThrough rather than a return value  */
} site_t;

static const site_t SITES[] = {
    { "CrcStart", SCPI_StorageSDCrcStart,  0, false },
    { "GetData",  SCPI_StorageSDGetData,   0, false },
    { "ListDir",  SCPI_StorageSDListDir,   1, false },
    { "Delete",   SCPI_StorageSDDelete,    1, false },
    { "Format",   SCPI_StorageSDFormat,    0, false },
    { "SpaceGet", SCPI_StorageSDSpaceGet,  1, false },
    { "Benchmark", bench_arm_slice,        0, true },
    { "Streaming", stream_arm_slice,       0, true },
};

static void reset(bool accepts) {
    gArmCalls = gReleaseCalls = gErrorPushes = gWaitCalls = gResultCalls = 0;
    gTicketsOpen = 0;
    gFellThrough = gClearFormat = 0;
    gArmAccepts = accepts;
    gWriteCuts = false;
    gCutLosses = 0;
    gClaimExclusive = false;
    gClaimHeld = false;
    gCtx.reply_cut = false;
    memset(&gCfg, 0, sizeof gCfg);
    gCfg.enable = true;
}

/* CONTROL: the arm accepts, and the code after it IS reached. Without this a
 * refusal case asserting "nothing after the arm ran" could pass because the
 * counters are never incremented by anything. */
static void control(const site_t *s) {
    reset(true);
    scpi_result_t r = s->fn(&gCtx);
    printf("  control %s\n", s->name);
    ASSERT_EQ(gArmCalls, 1);
    ASSERT_EQ(gErrorPushes, 0);
    ASSERT_EQ(gReleaseCalls, 1);
    if (s->slice) {
        ASSERT_EQ(gFellThrough, 1);
    } else {
        ASSERT_EQ(gWaitCalls, s->waitsOnSuccess);
    }
    ASSERT_EQ(gTicketsOpen, 0);   /* #1479: every ticket ended */
    ASSERT_EQ(r, SCPI_RES_OK);
}

/* REFUSAL: arm refused -> error result, nothing after the arm ran, exactly one
 * error pushed (the helper's), exactly one release (the helper's). A mutant
 * that falls through shows up in at least one of these for EVERY site. */
static void refusal(const site_t *s) {
    reset(false);
    scpi_result_t r = s->fn(&gCtx);
    printf("  refusal %s\n", s->name);
    ASSERT_EQ(r, SCPI_RES_ERR);
    ASSERT_EQ(gArmCalls, 1);
    ASSERT_EQ(gErrorPushes, 1);
    ASSERT_EQ(gReleaseCalls, 1);
    ASSERT_EQ(gWaitCalls, 0);
    ASSERT_EQ(gResultCalls, 0);
    ASSERT_EQ(gFellThrough, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_EQ(gTicketsOpen, 0);   /* #1479: a refused arm gives its ticket back */
}

/* One TEST per site, named for the site, so a mutant's failure is attributable:
 * the driver requires the NAMED site to be the one that went red. */
#define SITE_TESTS(ix, tag)                                  \
    TEST(tag##_control) { control(&SITES[ix]); }             \
    TEST(tag##_refusal_exits) { refusal(&SITES[ix]); }
SITE_TESTS(0, CrcStart)
SITE_TESTS(1, GetData)
SITE_TESTS(2, ListDir)
SITE_TESTS(3, Delete)
SITE_TESTS(4, Format)
SITE_TESTS(5, SpaceGet)
SITE_TESTS(6, Benchmark)
SITE_TESTS(7, Streaming)

/* FORmat's refusal also retracts what it published (#964); cheap to assert and
 * it proves the callback form of the arm is the one being driven. */
TEST(Format_refusal_retracts_via_the_callback) {
    reset(false);
    (void)SCPI_StorageSDFormat(&gCtx);
    ASSERT_EQ(gClearFormat, 1);
}

/* PR #1715 audit r4 (finding 2): LISt?'s entry flush cuts the reply. The
 * listing bypasses the cut latch, so nothing is armed: no ticket, no wait,
 * no `mode`. The claim is really released (the next listing is accepted,
 * not refused as busy), the lost listing is reported as a cut loss, and no
 * second error is pushed. */
TEST(ListDir_cut_at_its_entry_flush_arms_nothing_and_frees_the_claim) {
    reset(true);
    gClaimExclusive = true;
    gWriteCuts = true;
    scpi_result_t r = SCPI_StorageSDListDir(&gCtx);
    ASSERT_EQ(r, SCPI_RES_OK);
    ASSERT_EQ(gArmCalls, 0);
    ASSERT_EQ(gWaitCalls, 0);
    ASSERT_EQ(gTicketsOpen, 0);
    ASSERT_EQ(gReleaseCalls, 1);
    ASSERT_EQ(gErrorPushes, 0);
    ASSERT_EQ(gCutLosses, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    gWriteCuts = false;                 /* the next message */
    gCtx.reply_cut = false;
    r = SCPI_StorageSDListDir(&gCtx);
    ASSERT_EQ(r, SCPI_RES_OK);
    ASSERT_EQ(gArmCalls, 1);
}

int main(void) {
    RUN(CrcStart_control);   RUN(CrcStart_refusal_exits);
    RUN(GetData_control);    RUN(GetData_refusal_exits);
    RUN(ListDir_control);    RUN(ListDir_refusal_exits);
    RUN(Delete_control);     RUN(Delete_refusal_exits);
    RUN(Format_control);     RUN(Format_refusal_exits);
    RUN(SpaceGet_control);   RUN(SpaceGet_refusal_exits);
    RUN(Benchmark_control);  RUN(Benchmark_refusal_exits);
    RUN(Streaming_control);  RUN(Streaming_refusal_exits);
    RUN(Format_refusal_retracts_via_the_callback);
    RUN(ListDir_cut_at_its_entry_flush_arms_nothing_and_frees_the_claim);
    return TEST_SUMMARY();
}
