/* ==========================================================================
 * test_1777_operand_dir_race.scaffold.c -- host stand-ins and cases for the
 * REAL SD:GET, SD:CRC and SD:DELete handlers against an SD:DIRectory that
 * moves between the operand's resolution and the claim (issue #1777).
 *
 * NOT compiled directly. `check_1777_operand_dir_race.py` fills the
 * `@@...@@` placeholders with text EXTRACTED VERBATIM from SCPIStorageSD.c
 * and sd_card_manager.c, compiles the result and runs it, then does the same
 * for each mutant and requires the named case to go red.
 *
 * THE RACE, made deterministic. Each handler strips "<dir>/" from the operand
 * against the LIVE directory (SD_ResolveOperand), then claims the SD manager
 * (sd_card_manager_TryClaim), and the SD task later joins the stripped name to
 * the directory it reads at OPEN_FILE (sd_OperandPath). On the device a USB
 * SD:DIRectory (priority 7) can preempt a TCP handler (priority 2) anywhere in
 * that gap. Here the TryClaim stand-in performs that directory write itself,
 * just before it grants the claim -- the latest point in the gap, and the one
 * a re-check placed BEFORE the claim cannot see.
 *
 * THE ORACLE is the path the SD task would open, computed by the REAL
 * sd_OperandPath from the settings at the moment of the arm. A handler that
 * arms after the directory moved opens "<new dir>/<name>": for DELete, a file
 * nobody named.
 *
 * WHAT IT DOES NOT ESTABLISH: anything upstream of the resolve (every
 * precondition passes), the SD manager's own behaviour, and that the setter is
 * refused while the claim is held (sd_card_manager_NameStageBusy) -- which is
 * what makes a re-check UNDER the claim sufficient. That is a property of the
 * setter and the manager, not of these handlers.
 * ========================================================================== */
#include "test_framework.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../firmware/src/Util/SdOperand.h"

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
typedef struct scpi_t scpi_t;
struct scpi_interface_t {
    size_t (*write)(scpi_t *context, const char *data, size_t len);
};
struct scpi_t {
    struct scpi_interface_t *interface;
    struct { struct { const char *ptr; } programData; int numberOfParameters; } parser_state;
    bool reply_cut;
};

/* Generous: the real opFile holds SD_OPERAND_ROOTED_MAX (#1387). */
#define SD_FIELD 128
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
typedef sd_card_reply_t sd_card_manager_reply_target_t;
typedef struct {
    uint32_t gen;
    sd_card_manager_reply_target_t waiter;
} sd_card_manager_op_ticket_t;
typedef struct {
    bool enable;
    sd_card_manager_mode_t mode;
    sd_card_reply_t replyTarget;
    uint32_t replyGeneration;
    char directory[SD_FIELD];
    char file[SD_FIELD];
    char opFile[SD_FIELD];
    bool opRooted;
    uint32_t opGetTag;
    bool opGetTagValid;
} sd_card_manager_settings_t;
typedef struct { const char *ptr; int len; int type; } scpi_parameter_t;
static sd_get_pending_t gSdGetPending;

#define BOARDRUNTIME_SD_CARD_SETTINGS 1
#define SCPI_SD_DELETE_TIMEOUT_MS 5000
#define SD_CARD_NOT_ENABLED_ERROR_MSG "\r\nError !! Please Enabled SD Card\r\n"
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define LOG_E(...) ((void)0)
#define LOG_D(...) ((void)0)
#define LOG_SD_BUSY(cmd) ((void)0)

/* The counter the real setter bumps with every directory write. */
static volatile uint32_t gSdDirGeneration;

/* ---- observation --------------------------------------------------------- */
static sd_card_manager_settings_t gCfg;
static int gArmCalls;
static int gReleaseCalls;
static int gErrorPushes;
static int gLastError;
static int gInvalidateCalls;     /* sd_card_manager_InvalidateCrcResult   */
static bool gInvalidatedHeld;    /* ... and the claim was still held then */
static bool gClaimHeld;
static bool gClaimBusy;          /* another holder: TryClaim refuses          */
static bool gRaceAtClaim;        /* the other transport's SD:DIRectory lands  */
static char gArmedPath[2 * SD_FIELD];
static sd_card_manager_mode_t gArmedMode;

static size_t gWriteStub(scpi_t *c, const char *d, size_t l) { (void)c; (void)d; return l; }
static struct scpi_interface_t gIface = { gWriteStub };
static scpi_t gCtx = { &gIface };

/* SdManifest_CanonicalDirLen: the directory without trailing '/'. */
STUB size_t SdManifest_CanonicalDirLen(const char *dir) {
    size_t n = strlen(dir);
    while (n > 0u && dir[n - 1u] == '/') {
        n--;
    }
    return n;
}

/* ======================= REAL TEXT: sd_card_manager.c ====================== */
/*@@OPERAND_PATH@@*/

STUB void *BoardRunTimeConfig_Get(int which) { (void)which; return &gCfg; }
STUB void SCPI_ErrorPush(scpi_t *c, int e) { (void)c; gErrorPushes++; gLastError = e; }
STUB void SCPI_ExecutionError(scpi_t *c, const char *m) { (void)c; (void)m; gErrorPushes++; }
STUB void SCPI_ReplyCutLoss(scpi_t *c) { (void)c; }
STUB void sd_card_manager_ReleaseClaim(void) { gReleaseCalls++; gClaimHeld = false; }
/* The claim. With gRaceAtClaim, the other transport's SD:DIRectory lands in
 * the last instant before the claim is granted -- the real setter writes the
 * directory and bumps the generation in one critical section, and is refused
 * once the claim is held, so this is the latest it can land. */
STUB bool sd_card_manager_TryClaim(void) {
    if (gClaimBusy || gClaimHeld) {
        return false;
    }
    if (gRaceAtClaim) {
        strcpy(gCfg.directory, "other");
        gSdDirGeneration++;
        gRaceAtClaim = false;
    }
    gClaimHeld = true;
    return true;
}
STUB const char *sd_card_manager_GetStateName(void) { return "IDLE"; }
STUB const char *sd_card_manager_GetModeName(void) { return "NONE"; }
STUB bool sd_card_manager_IsBusy(void) { return false; }
STUB void sd_card_manager_InvalidateCrcResult(void) {
    gInvalidateCalls++;
    gInvalidatedHeld = gClaimHeld;
}
STUB bool sd_card_manager_ReadBufferReady(void) { return true; }
STUB bool SCPI_RestoreIdleSdBuffers(void) { return true; }
STUB bool wifi_tcp_server_ContextIsTcp(scpi_t *c) { (void)c; return true; }
STUB uint32_t wifi_tcp_server_GetIssuerGeneration(void) { return 1u; }
STUB sd_card_manager_reply_target_t SD_WaiterOf(const scpi_t *c) { (void)c; return SD_CARD_REPLY_WIFI_TCP; }
STUB bool SD_RefuseIfSuspended(scpi_t *c, const char *cmd) { (void)c; (void)cmd; return false; }
STUB bool SCPI_CheckSDCardPresent(scpi_t *c) { (void)c; return true; }
STUB bool SD_ValidatePathParam(const char *p, size_t n, bool isFileName) {
    return SdOperand_ValidatePath(p, n, isFileName);
}
STUB bool SD_StreamingIsLive(void) { return false; }
/* The optional tag parameter is absent: an untagged GET. */
STUB int SCPI_Parameter(scpi_t *c, scpi_parameter_t *p, int mandatory) {
    (void)c; (void)mandatory;
    p->ptr = NULL; p->len = 0; p->type = SCPI_TOKEN_PROGRAM_MNEMONIC;
    return 0;
}

/* The arm: records the path the SD task would open, with the REAL join. */
STUB bool SD_ArmOrRefuse(scpi_t *c, const char *cmd, sd_card_manager_settings_t *cfg) {
    (void)c; (void)cmd;
    gArmCalls++;
    gArmedMode = cfg->mode;
    (void)sd_OperandPath(gArmedPath, sizeof(gArmedPath), cfg);
    sd_card_manager_ReleaseClaim();     /* the real arm hands the claim over */
    return true;
}

/* What follows DELete's arm: completes with success. */
STUB sd_card_manager_op_ticket_t sd_card_manager_OpTicketOpen(
        sd_card_manager_reply_target_t w, sd_card_manager_mode_t m) {
    (void)m;
    sd_card_manager_op_ticket_t t = { 1u, w };
    return t;
}
STUB void sd_card_manager_OpTicketAbandon(sd_card_manager_op_ticket_t t) { (void)t; }
STUB void sd_card_manager_OpTicketCancel(sd_card_manager_op_ticket_t t, sd_card_manager_settings_t *c) { (void)t; (void)c; }
static bool wait_stub(bool *ok) { if (ok != NULL) { *ok = true; } return true; }
STUB bool sd_card_manager_WaitForCompletion(sd_card_manager_op_ticket_t t, uint32_t ms, bool *ok) { (void)t; (void)ms; return wait_stub(ok); }
STUB bool sd_card_manager_WaitForCompletionPumped(sd_card_manager_op_ticket_t t, uint32_t ms, bool *ok) { (void)t; (void)ms; return wait_stub(ok); }

static const char *gParam = "DAQiFi/x.csv";
STUB int SCPI_ParamCharacters(scpi_t *c, const char **buf, size_t *len, int mandatory) {
    (void)c; (void)mandatory;
    *buf = gParam;
    *len = strlen(gParam);
    return 1;
}

/* ======================= REAL TEXT: SCPIStorageSD.c ======================== */
/*@@FUNCS@@*/

/* ---- cases ----------------------------------------------------------------- */
typedef scpi_result_t (*handler_t)(scpi_t *);
typedef struct {
    const char *name;
    handler_t fn;
    sd_card_manager_mode_t mode;
} site_t;
static const site_t SITES[] = {
    { "CRC",    SCPI_StorageSDCrcStart, SD_CARD_MANAGER_MODE_COMPUTE_CRC },
    { "GET",    SCPI_StorageSDGetData,  SD_CARD_MANAGER_MODE_READ },
    { "DELete", SCPI_StorageSDDelete,   SD_CARD_MANAGER_MODE_DELETE_FILE },
};

static void reset(const char *operand, bool race) {
    memset(&gCfg, 0, sizeof(gCfg));
    gCfg.enable = true;
    strcpy(gCfg.directory, "DAQiFi");
    strcpy(gCfg.file, "log.csv");
    gSdDirGeneration = 7u;
    gArmCalls = gReleaseCalls = gErrorPushes = 0;
    gLastError = 0;
    gInvalidateCalls = 0;
    gInvalidatedHeld = false;
    gClaimHeld = false;
    gClaimBusy = false;
    gRaceAtClaim = race;
    gArmedPath[0] = '\0';
    gArmedMode = SD_CARD_MANAGER_MODE_NONE;
    gParam = operand;
}

/* Control: no race. The "<dir>/" form is stripped and re-joined to the same
 * directory, so the op acts on exactly the file named. Proves the arm and its
 * path oracle are reachable, so the race case cannot pass vacuously. */
static void control(const site_t *s) {
    reset("DAQiFi/x.csv", false);
    scpi_result_t r = s->fn(&gCtx);
    ASSERT_EQ(r, SCPI_RES_OK);
    ASSERT_EQ(gArmCalls, 1);
    ASSERT_EQ(gArmedMode, s->mode);
    ASSERT_TRUE(strcmp(gArmedPath, "DAQiFi/x.csv") == 0);
    ASSERT_FALSE(gClaimHeld);
}

/* A refused CRC request drops the cached result, while the claim is still held
 * (so it cannot erase a result armed by another transport after the release).
 * A refused GET or DELete must leave a good cached CRC alone. */
static void crc_invalidation(const site_t *s) {
    if (s->mode == SD_CARD_MANAGER_MODE_COMPUTE_CRC) {
        ASSERT_EQ(gInvalidateCalls, 1);
        ASSERT_TRUE(gInvalidatedHeld);
    } else {
        ASSERT_EQ(gInvalidateCalls, 0);
    }
}

/* THE MUST-FAIL. The directory moves to "other" just before the claim. The
 * handler must refuse with -200 and release its claim, arming nothing. On the
 * code before #1777 it arms, and the SD task opens "other/x.csv". */
static void race_prefixed(const site_t *s) {
    reset("DAQiFi/x.csv", true);
    scpi_result_t r = s->fn(&gCtx);
    if (gArmCalls != 0) {
        printf("    %s armed on \"%s\" (the operand named DAQiFi/x.csv)\n",
               s->name, gArmedPath);
    }
    ASSERT_EQ(gArmCalls, 0);
    ASSERT_EQ(r, SCPI_RES_ERR);
    ASSERT_EQ(gLastError, SCPI_ERROR_EXECUTION_ERROR);
    ASSERT_EQ(gReleaseCalls, 1);
    ASSERT_FALSE(gClaimHeld);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    crc_invalidation(s);
}

/* A rooted operand never reads the directory, so a move does not affect it:
 * it is still served, on the path it named. */
static void race_rooted(const site_t *s) {
    reset("/DAQiFi/x.csv", true);
    scpi_result_t r = s->fn(&gCtx);
    ASSERT_EQ(r, SCPI_RES_OK);
    ASSERT_EQ(gArmCalls, 1);
    ASSERT_TRUE(strcmp(gArmedPath, "DAQiFi/x.csv") == 0);
    ASSERT_FALSE(gClaimHeld);
}

/* A bare name is resolved against the directory too, so a move refuses it as
 * well: the client cannot know which directory it would have meant. */
static void race_bare(const site_t *s) {
    reset("x.csv", true);
    scpi_result_t r = s->fn(&gCtx);
    ASSERT_EQ(gArmCalls, 0);
    ASSERT_EQ(r, SCPI_RES_ERR);
    ASSERT_EQ(gLastError, SCPI_ERROR_EXECUTION_ERROR);
    ASSERT_FALSE(gClaimHeld);
    crc_invalidation(s);
}

/* SD:GET with NO operand reads the logging file in the directory configured
 * when the SD task opens it, so a directory move does not refuse it: it is
 * served, on the moved directory's logging file. (GET "<dir>/<name>" under the
 * same move is still refused: GET_race_prefixed.) */
TEST(GET_no_operand_race) {
    reset("", true);
    scpi_result_t r = SCPI_StorageSDGetData(&gCtx);
    ASSERT_EQ(r, SCPI_RES_OK);
    ASSERT_EQ(gArmCalls, 1);
    ASSERT_EQ(gErrorPushes, 0);
    ASSERT_FALSE(gClaimHeld);
    ASSERT_TRUE(strcmp(gArmedPath, "other/log.csv") == 0);
    ASSERT_EQ(gInvalidateCalls, 0);
}

/* A busy refusal must not release a claim this handler never took. */
static void busy_releases_nothing(const site_t *s) {
    reset("DAQiFi/x.csv", false);
    gClaimBusy = true;
    scpi_result_t r = s->fn(&gCtx);
    ASSERT_EQ(r, SCPI_RES_ERR);
    ASSERT_EQ(gArmCalls, 0);
    ASSERT_EQ(gReleaseCalls, 0);
    ASSERT_EQ(gLastError, SCPI_ERROR_EXECUTION_ERROR);
}

#define SITE_TESTS(ix, tag)                                          \
    TEST(tag##_control) { control(&SITES[ix]); }                     \
    TEST(tag##_race_prefixed) { race_prefixed(&SITES[ix]); }         \
    TEST(tag##_race_rooted) { race_rooted(&SITES[ix]); }             \
    TEST(tag##_race_bare) { race_bare(&SITES[ix]); }                 \
    TEST(tag##_busy_releases_nothing) { busy_releases_nothing(&SITES[ix]); }
SITE_TESTS(0, CRC)
SITE_TESTS(1, GET)
SITE_TESTS(2, DEL)

int main(void) {
    RUN(CRC_control); RUN(CRC_race_prefixed); RUN(CRC_race_rooted);
    RUN(CRC_race_bare); RUN(CRC_busy_releases_nothing);
    RUN(GET_control); RUN(GET_race_prefixed); RUN(GET_race_rooted);
    RUN(GET_race_bare); RUN(GET_busy_releases_nothing);
    RUN(GET_no_operand_race);
    RUN(DEL_control); RUN(DEL_race_prefixed); RUN(DEL_race_rooted);
    RUN(DEL_race_bare); RUN(DEL_busy_releases_nothing);
    return TEST_SUMMARY();
}
