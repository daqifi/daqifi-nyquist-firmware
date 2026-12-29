/* ==========================================================================
 * test_1265_sd_get_handler.scaffold.c -- host stand-ins and cases for the REAL
 * text of SCPI_StorageSDGetData (fw#1265).
 *
 * NOT compiled directly. `check_1265_sd_get_handler.py` fills the
 * `@@FUNCS@@` placeholder with the handler EXTRACTED VERBATIM from
 * SCPIStorageSD.c, compiles it against these stand-ins and runs it, then does
 * the same for each mutant of that text.
 *
 * WHAT THIS ESTABLISHES, by running the shipped handler:
 *   - tag parsing at the command boundary: tag 0 is a real tag, negative /
 *     malformed / out-of-range / non-numeric tags are refused with nothing
 *     claimed or armed, an absent tag is an untagged GET;
 *   - the tagged-GET refusal while a stream runs: -221, and NO SD activity (no
 *     claim, no arm, `mode` untouched);
 *   - an untagged GET during a stream is NOT refused (unchanged from main);
 *   - the tag and its validity flag are written on every armed GET, so a tagged
 *     GET cannot leak its tag into the next untagged one;
 *   - (round 4) a TAGGED GET arms as PENDING and is started only by
 *     SCPI_StorageSDGetLineEnd, the transport's end-of-line step: nothing is
 *     armed when the handler returns, and the release resolves on every path
 *     (starts; a stream began; the transport is gone; the arm refused), exactly
 *     once, and only for the transport that issued it. An untagged GET is armed
 *     at once and LineEnd is a no-op for it.
 *
 * WHAT IT DOES NOT ESTABLISH: libscpi's own lexing (the stand-in for
 * SCPI_Parameter replays what libscpi's source says it returns), the SD task,
 * and anything on the wire -- that is test_1265_sd_get_frame.c and hardware.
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
#define SCPI_ERROR_SETTINGS_CONFLICT (-221)
#define SCPI_ERROR_DATA_OUT_OF_RANGE (-222)
#define SCPI_ERROR_ILLEGAL_PARAMETER_VALUE (-224)
#define SCPI_ERROR_DATA_TYPE_ERROR (-104)
#define SCPI_TOKEN_UNKNOWN 0
#define SCPI_TOKEN_PROGRAM_MNEMONIC 1
#define SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA 2
#define SCPI_TOKEN_HEXNUM 3
#define SCPI_ERROR_PARAMETER_NOT_ALLOWED (-108)
#define SCPI_ERROR_INVALID_STRING_DATA (-151)
#define TRUE 1
#define FALSE 0
typedef struct scpi_t scpi_t;
struct scpi_interface_t {
    size_t (*write)(scpi_t *context, const char *data, size_t len);
};
struct scpi_t {
    struct scpi_interface_t *interface;
    /* fw#1265 r2: the preliminary parser's result the GET handler reads
     * (libscpi types.h scpi_parser_state_t). Zero = a well-formed line. */
    struct { struct { const char *ptr; } programData; int numberOfParameters; } parser_state;
    /* #1689 (PR #1715 audit r4): this line's reply was cut and its -400
     * queued (libscpi types.h); the line-end arm reads it. */
    bool cut_lost;
    /* PR #1715 audit r6: an earlier command in this message cut the reply
     * (types.h); the handler reads it before it claims. */
    bool reply_cut;
};
typedef struct { const char *ptr; int len; int type; } scpi_parameter_t;

#include "../../firmware/src/services/sd_card_services/sd_get_frame.h"

#define SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX 63
#define SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX 63
typedef enum {
    SD_CARD_MANAGER_MODE_NONE = 0,
    SD_CARD_MANAGER_MODE_READ,
} sd_card_manager_mode_t;
typedef enum { SD_CARD_REPLY_USB = 0, SD_CARD_REPLY_WIFI_TCP = 1 } sd_card_reply_t;
typedef struct {
    bool enable;
    sd_card_manager_mode_t mode;
    sd_card_reply_t replyTarget;
    uint32_t replyGeneration;
    char directory[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1];
    char file[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
    char opFile[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
    bool opRooted;           /* #1387 */
    uint32_t opGetTag;
    bool opGetTagValid;
} sd_card_manager_settings_t;

#define BOARDRUNTIME_SD_CARD_SETTINGS 1
#define SD_CARD_NOT_ENABLED_ERROR_MSG "\r\nError !! Please Enabled SD Card\r\n"
#define LOG_E(...) ((void)0)
#define LOG_D(...) ((void)0)
#define LOG_SD_BUSY(cmd) ((void)0)

/* ---- observation --------------------------------------------------------- */
static int gClaims;       /* SD_ClaimOrRefuse                       */
static int gArms;         /* SD_ArmOrRefuse                         */
static int gReleases;     /* sd_card_manager_ReleaseClaim           */
static int gErrorPushes;  /* SCPI_ErrorPush                         */
static int gLastError;
static bool gArmAccepts;
static bool gStreamLive;
static bool gUsbConfigured;   /* UsbCdc_IsConfigured                    */
static bool gTcpCurrent;      /* wifi_tcp_server_ConnIsCurrent          */
/* #1073: when >= 0, the generation that owns the TCP slot NOW, and
 * ConnIsCurrent(g) answers g == gSlotGen instead of gTcpCurrent. The issuer
 * is always generation 7 (GetIssuerGeneration below). */
static long gSlotGen;
static bool gOverTcp;         /* wifi_tcp_server_ContextIsTcp           */
/* the real header's record; the real file declares it just above the handler */
static sd_get_pending_t gSdGetPending;

/* the scripted parameter list */
typedef enum {
    TAG_ABSENT,        /* no 2nd parameter                           */
    TAG_TEXT,          /* a numeric token with gTagText              */
    TAG_NON_NUMERIC,   /* a token that is not a number (a mnemonic)  */
    TAG_UNLEXABLE,     /* the 2nd parameter would not lex            */
    TAG_RADIX          /* #H10: libscpi gives "10" with type HEXNUM   */
} tag_kind_t;
static tag_kind_t gTagKind;
static const char *gTagText;
static const char *gFileParam;
static int gParamCalls;   /* SCPI_Parameter calls this command           */
static bool gExtraParam;  /* a 3rd parameter is present                  */

static sd_card_manager_settings_t gCfg;
static size_t gWriteStub(scpi_t *c, const char *d, size_t l) { (void)c; (void)d; return l; }
static struct scpi_interface_t gIface = { gWriteStub };
static scpi_t gCtx = { &gIface };
static scpi_t gOtherCtx = { &gIface };   /* the OTHER transport's context */

STUB void *BoardRunTimeConfig_Get(int which) { (void)which; return &gCfg; }
STUB void SCPI_ErrorPush(scpi_t *c, int e) { (void)c; gErrorPushes++; gLastError = e; }
STUB int SCPI_ErrorCount(scpi_t *c) { (void)c; return gErrorPushes; }  /* a mutant's probe */
/* PR #1715 r4: an opt-in model of the claim's exclusivity, so a case can show
 * that a refused arm really released it: the next claim is accepted, not
 * refused as busy. Off by default; every older case is unchanged. */
static bool gClaimExclusive;
static bool gClaimHeld;
STUB void sd_card_manager_ReleaseClaim(void) { gReleases++; gClaimHeld = false; }
static int gCutLosses;       /* SCPI_ReplyCutLoss (PR #1715 r6) */
STUB void SCPI_ReplyCutLoss(scpi_t *c) { (void)c; gCutLosses++; }
STUB bool sd_card_manager_IsBusy(void) { return false; }
STUB bool sd_card_manager_ReadBufferReady(void) { return true; }
STUB bool wifi_tcp_server_ContextIsTcp(scpi_t *c) { (void)c; return gOverTcp; }
STUB uint32_t wifi_tcp_server_GetIssuerGeneration(void) { return 7u; }
STUB bool wifi_tcp_server_ConnIsCurrent(uint32_t g) {
    return gSlotGen >= 0 ? (long) g == gSlotGen : gTcpCurrent;
}
STUB bool UsbCdc_IsConfigured(void) { return gUsbConfigured; }
STUB bool SD_RefuseIfSuspended(scpi_t *c, const char *cmd) { (void)c; (void)cmd; return false; }
STUB bool SCPI_CheckSDCardPresent(scpi_t *c) { (void)c; return true; }
STUB bool SCPI_RestoreIdleSdBuffers(void) { return true; }
STUB bool SD_ValidatePathParam(const char *p, size_t n, bool isFileName) { (void)p; (void)n; (void)isFileName; return true; }
/* #1386: the operand sites compare against SD_OPERAND_MAX. The scaffold keeps
 * its own length limit; the real limit is test_1386_sd_operand.c's. */
#define SD_OPERAND_MAX SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX
STUB const char *SD_StripConfiguredDir(const char *p, size_t *n, const char *dir) {
    (void)n; (void)dir;
    return p;
}
/* #1387: the rooted-operand resolution. The scaffold keeps ONE limit for both
 * forms; the real rooted limit and rules are test_1386_sd_operand.c's. */
STUB bool SdOperand_IsRooted(const char *p, size_t n) { return p != NULL && n > 0u && p[0] == '/'; }
STUB size_t SdOperand_Limit(bool rooted) { (void)rooted; return SD_OPERAND_MAX; }
STUB const char *SD_ResolveOperand(const char *p, size_t *n, const char *dir, bool *rooted) {
    *rooted = false;
    return SD_StripConfiguredDir(p, n, dir);
}
STUB bool SD_StreamingIsLive(void) { return gStreamLive; }
STUB bool SD_ClaimOrRefuse(scpi_t *c, const char *cmd) {
    (void)c; (void)cmd;
    if (gClaimExclusive && gClaimHeld) {
        return false;
    }
    gClaimHeld = true;
    gClaims++;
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
STUB bool SD_ArmOrRefuse(scpi_t *c, const char *cmd, sd_card_manager_settings_t *cfg) {
    (void)c; (void)cmd;
    gArms++;
    if (!gArmAccepts) {
        cfg->mode = SD_CARD_MANAGER_MODE_NONE;
        return false;
    }
    return true;
}

STUB int SCPI_ParamCharacters(scpi_t *c, const char **buf, size_t *len, int mandatory) {
    (void)c; (void)mandatory;
    if (gFileParam == NULL) {
        return 0;
    }
    *buf = gFileParam;
    *len = strlen(gFileParam);
    return 1;
}

/* What libscpi's SCPI_Parameter(..., FALSE) returns, per its source
 * (libscpi/src/parser.c): no parameter left -> FALSE, nothing pushed, token
 * PROGRAM_MNEMONIC; a parameter that lexes -> TRUE; one that does not -> FALSE,
 * token UNKNOWN, and libscpi pushes its own error (which this stand-in does not
 * model: the case asserts the HANDLER pushes none of its own). */
STUB int SCPI_Parameter(scpi_t *c, scpi_parameter_t *p, int mandatory) {
    (void)c; (void)mandatory;
    p->ptr = NULL; p->len = 0; p->type = SCPI_TOKEN_UNKNOWN;
    if (gParamCalls++ >= 1) {          /* the probe for a 3rd parameter */
        if (gExtraParam) {
            p->ptr = "6"; p->len = 1; p->type = SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA;
            return 1;
        }
        p->type = SCPI_TOKEN_PROGRAM_MNEMONIC;
        return 0;
    }
    switch (gTagKind) {
    case TAG_ABSENT:
        p->type = SCPI_TOKEN_PROGRAM_MNEMONIC;
        return 0;
    case TAG_UNLEXABLE:
        return 0;
    case TAG_NON_NUMERIC:
        p->ptr = "abc"; p->len = 3; p->type = SCPI_TOKEN_PROGRAM_MNEMONIC;
        return 1;
    case TAG_TEXT:
    default:
        p->ptr = gTagText; p->len = (int) strlen(gTagText);
        p->type = SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA;
        return 1;
    case TAG_RADIX:
        p->ptr = "10"; p->len = 2; p->type = SCPI_TOKEN_HEXNUM;
        return 1;
    }
}
STUB int SCPI_ParamIsNumber(scpi_parameter_t *p, int suffix) {
    (void)suffix;
    return p->type == SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA || p->type == SCPI_TOKEN_HEXNUM;
}

/* ======================= REAL TEXT, extracted verbatim ===================== */
/*@@FUNCS@@*/

/* ============================== the cases ================================== */
static void reset(void) {
    gClaims = gArms = gReleases = gErrorPushes = gLastError = 0;
    gClaimExclusive = false;
    gClaimHeld = false;
    gCtx.cut_lost = false;
    gCtx.reply_cut = false;
    gCutLosses = 0;
    gArmAccepts = true;
    gStreamLive = false;
    gUsbConfigured = true;
    gTcpCurrent = true;
    gSlotGen = -1;
    gOverTcp = false;
    memset(&gSdGetPending, 0, sizeof gSdGetPending);
    gTagKind = TAG_ABSENT;
    gParamCalls = 0;
    gExtraParam = false;
    gTagText = "";
    gFileParam = "f.csv";
    memset(&gCfg, 0, sizeof gCfg);
    gCfg.enable = true;
}

static scpi_result_t get_with_tag(const char *tag) {
    gTagKind = TAG_TEXT;
    gTagText = tag;
    return SCPI_StorageSDGetData(&gCtx);
}

/* What UsbCdc.c / wifi_tcp_server.c microrl_lineDone call once the command line
 * is over and the prompt is written. */
static void line_ends(void) { SCPI_StorageSDGetLineEnd(&gCtx); }

/* a tagged GET as one whole command line: handler, then the end of the line */
static scpi_result_t get_tagged_line(const char *tag) {
    scpi_result_t r = get_with_tag(tag);
    line_ends();
    return r;
}

/* a refusal at the command boundary: error, and NOTHING claimed, armed or
 * released -- the transfer never started. */
static void expect_refused(scpi_result_t r, int code) {
    ASSERT_EQ(r, SCPI_RES_ERR);
    ASSERT_EQ(gLastError, code);
    ASSERT_EQ(gErrorPushes, 1);
    ASSERT_EQ(gClaims, 0);
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gReleases, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_TRUE(gSdGetPending.owner == NULL);   /* nothing left pending */
    line_ends();                                /* and the line's end is a no-op */
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gReleases, 0);
}

TEST(untagged_get_arms_an_untagged_read) {
    reset();
    gCfg.opGetTag = 99u;           /* stale values from an earlier GET */
    gCfg.opGetTagValid = true;
    ASSERT_EQ(SCPI_StorageSDGetData(&gCtx), SCPI_RES_OK);
    ASSERT_EQ(gErrorPushes, 0);
    ASSERT_EQ(gClaims, 1);
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
    ASSERT_FALSE(gCfg.opGetTagValid);   /* absent = untagged, not tag 0 */
    ASSERT_EQ(gCfg.opGetTag, 0);
    ASSERT_TRUE(strcmp(gCfg.opFile, "f.csv") == 0);
}

TEST(tagged_get_arms_with_the_tag) {
    reset();
    ASSERT_EQ(get_tagged_line("20451"), SCPI_RES_OK);
    ASSERT_EQ(gErrorPushes, 0);
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
    ASSERT_TRUE(gCfg.opGetTagValid);
    ASSERT_EQ(gCfg.opGetTag, 20451);
}

TEST(tag_zero_is_a_tag_not_an_absence) {
    reset();
    gCfg.opGetTag = 99u;
    ASSERT_EQ(get_tagged_line("0"), SCPI_RES_OK);
    ASSERT_TRUE(gCfg.opGetTagValid);
    ASSERT_EQ(gCfg.opGetTag, 0);
}

TEST(plus_sign_and_the_full_uint32_range_are_accepted) {
    reset();
    ASSERT_EQ(get_tagged_line("+5"), SCPI_RES_OK);
    ASSERT_EQ(gCfg.opGetTag, 5);
    reset();
    ASSERT_EQ(get_tagged_line("4294967295"), SCPI_RES_OK);
    ASSERT_EQ((long long) gCfg.opGetTag, 4294967295LL);
}

TEST(a_tagged_get_does_not_leak_its_tag_into_the_next_untagged_get) {
    reset();
    ASSERT_EQ(get_tagged_line("77"), SCPI_RES_OK);
    ASSERT_TRUE(gCfg.opGetTagValid);
    gCfg.mode = SD_CARD_MANAGER_MODE_NONE;       /* the SD task finished it */
    gTagKind = TAG_ABSENT;
    ASSERT_EQ(SCPI_StorageSDGetData(&gCtx), SCPI_RES_OK);
    ASSERT_FALSE(gCfg.opGetTagValid);
    ASSERT_EQ(gCfg.opGetTag, 0);
}

TEST(negative_tag_is_refused_at_the_command_boundary) {
    reset();
    expect_refused(get_with_tag("-1"), SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
}

TEST(malformed_tags_are_refused_at_the_command_boundary) {
    static const char *const bad[] = { "007", "1e9", "1.5", "+" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        reset();
        expect_refused(get_with_tag(bad[i]), SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
    }
}

TEST(out_of_range_tag_is_refused_not_saturated) {
    reset();
    expect_refused(get_with_tag("4294967296"), SCPI_ERROR_DATA_OUT_OF_RANGE);
    reset();
    expect_refused(get_with_tag("99999999999999999999"), SCPI_ERROR_DATA_OUT_OF_RANGE);
}

TEST(a_non_numeric_tag_is_a_type_error) {
    reset();
    gTagKind = TAG_NON_NUMERIC;
    expect_refused(SCPI_StorageSDGetData(&gCtx), SCPI_ERROR_DATA_TYPE_ERROR);
}

TEST(a_radix_tag_is_refused_not_echoed_as_the_wrong_number) {
    reset();
    gTagKind = TAG_RADIX;
    expect_refused(SCPI_StorageSDGetData(&gCtx), SCPI_ERROR_DATA_TYPE_ERROR);
}

TEST(a_third_parameter_is_refused_before_anything_is_armed) {
    reset();
    gExtraParam = true;
    expect_refused(get_with_tag("5"), SCPI_ERROR_PARAMETER_NOT_ALLOWED);
}

TEST(an_unlexable_tag_is_refused_not_downgraded_to_untagged) {
    reset();
    gTagKind = TAG_UNLEXABLE;
    scpi_result_t r = SCPI_StorageSDGetData(&gCtx);
    ASSERT_EQ(r, SCPI_RES_ERR);
    ASSERT_EQ(gClaims, 0);
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_EQ(gErrorPushes, 0);   /* libscpi already pushed the specific error */
}

TEST(tagged_get_is_refused_while_streaming_with_no_sd_activity) {
    reset();
    gStreamLive = true;
    gCfg.opGetTagValid = false;
    expect_refused(get_with_tag("5"), SCPI_ERROR_SETTINGS_CONFLICT);
    ASSERT_FALSE(gCfg.opGetTagValid);   /* nothing was stored either */
}

TEST(tagged_get_zero_is_refused_while_streaming_too) {
    reset();
    gStreamLive = true;
    expect_refused(get_with_tag("0"), SCPI_ERROR_SETTINGS_CONFLICT);
}

TEST(untagged_get_during_a_stream_is_not_refused_unchanged_from_main) {
    reset();
    gStreamLive = true;
    ASSERT_EQ(SCPI_StorageSDGetData(&gCtx), SCPI_RES_OK);
    ASSERT_EQ(gErrorPushes, 0);
    ASSERT_EQ(gClaims, 1);
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
}

TEST(tagged_get_is_admitted_when_no_stream_runs) {
    reset();
    gStreamLive = false;
    ASSERT_EQ(get_tagged_line("5"), SCPI_RES_OK);
    ASSERT_EQ(gClaims, 1);
    ASSERT_EQ(gArms, 1);
}

/* ===== round 4: the pending release ========================================
 * The repro of the r3 blind finding is `*IDN?;:SYST:STOR:SD:GET "f.bin",7`: the
 * handler runs in the MIDDLE of a line, and the SD task must not be able to start
 * before the line's end. Observable here as: nothing armed, `mode` untouched, the
 * claim held, until the transport's end-of-line step runs. */
TEST(a_tagged_get_arms_nothing_until_its_command_line_has_ended) {
    reset();
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    /* the handler has returned; the line (and its prompt) are not over */
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);    /* the SD task has nothing to start */
    ASSERT_EQ(gClaims, 1);
    ASSERT_EQ(gReleases, 0);                            /* claim still held */
    ASSERT_TRUE(gSdGetPending.owner == &gCtx);
    ASSERT_TRUE(gCfg.opGetTagValid);                    /* operands already filled */
    ASSERT_EQ(gCfg.opGetTag, 7);
    line_ends();
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
    ASSERT_EQ(gErrorPushes, 0);
    ASSERT_TRUE(gSdGetPending.owner == NULL);
}

TEST(an_untagged_get_is_armed_at_once_and_the_line_end_is_a_no_op) {
    reset();
    ASSERT_EQ(SCPI_StorageSDGetData(&gCtx), SCPI_RES_OK);
    ASSERT_EQ(gArms, 1);                                /* byte-identical to main */
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
    ASSERT_TRUE(gSdGetPending.owner == NULL);           /* no pending state */
    line_ends();
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gReleases, 0);
    ASSERT_EQ(gErrorPushes, 0);
}

/* (b) a later command on the same line that fails or errors changes nothing:
 * the transfer was requested and the line ending starts it. */
TEST(a_later_command_that_errors_does_not_stop_the_transfer_starting) {
    reset();
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    SCPI_ErrorPush(&gCtx, -113);               /* `;:NOSUCH:CMD` after the GET */
    int before = gErrorPushes;
    line_ends();
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
    ASSERT_EQ(gErrorPushes, before);           /* the release added no error */
}

/* (c) the requesting transport is gone by the end of the line */
TEST(usb_no_longer_configured_resolves_the_pending_get_with_an_error) {
    reset();
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    gUsbConfigured = false;
    line_ends();
    ASSERT_EQ(gArms, 0);                               /* no header can be sent */
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_EQ(gReleases, 1);                           /* never stuck armed */
    ASSERT_EQ(gErrorPushes, 1);
    ASSERT_EQ(gLastError, SCPI_ERROR_EXECUTION_ERROR);
    ASSERT_TRUE(gSdGetPending.owner == NULL);
    ASSERT_FALSE(gCfg.opGetTagValid);
}

TEST(a_tcp_connection_that_changed_resolves_the_pending_get_with_an_error) {
    reset();
    gOverTcp = true;
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    ASSERT_EQ(gCfg.replyGeneration, 7u);               /* the generation was captured */
    gTcpCurrent = false;
    line_ends();
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_EQ(gReleases, 1);
    ASSERT_EQ(gErrorPushes, 1);
    ASSERT_EQ(gLastError, SCPI_ERROR_EXECUTION_ERROR);
    ASSERT_TRUE(gSdGetPending.owner == NULL);
}

/* #1073: the reply is bound to the connection that ISSUED the GET, even when
 * another connection already owns the slot as the GET runs. On the device the
 * dispatch refusal (SCPI_DispatchEnter) stops this state from reaching the
 * handler, so this case is where the binding is tested on its own. */
TEST(a_get_from_a_client_that_lost_the_slot_is_never_sent_to_its_successor) {
    reset();
    gOverTcp = true;
    gSlotGen = 8;                                      /* B took the slot from 7 */
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    ASSERT_EQ(gCfg.replyGeneration, 7u);               /* bound to the issuer */
    line_ends();
    ASSERT_EQ(gArms, 0);                               /* nothing goes to B */
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_EQ(gReleases, 1);
    ASSERT_EQ(gErrorPushes, 1);
    ASSERT_TRUE(gSdGetPending.owner == NULL);
}

TEST(a_live_tcp_connection_starts_the_pending_get) {
    reset();
    gOverTcp = true;
    gUsbConfigured = false;     /* USB being unconfigured must not matter for TCP */
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    line_ends();
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.replyTarget, SD_CARD_REPLY_WIFI_TCP);
}

/* (d) a stream started while the GET was pending (on this line or the other
 * transport): the same -221 refusal as the handler's, no header, nothing armed */
TEST(a_stream_started_while_pending_resolves_with_the_221_refusal) {
    reset();
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    gStreamLive = true;                                /* `;:SYST:STR:START` */
    line_ends();
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_EQ(gReleases, 1);
    ASSERT_EQ(gErrorPushes, 1);
    ASSERT_EQ(gLastError, SCPI_ERROR_SETTINGS_CONFLICT);
    ASSERT_TRUE(gSdGetPending.owner == NULL);
    ASSERT_FALSE(gCfg.opGetTagValid);
}

/* (e) exactly once */
TEST(the_release_fires_exactly_once) {
    reset();
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    line_ends();
    line_ends();
    line_ends();
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gReleases, 0);
    /* and a refused resolution is once too */
    reset();
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    gStreamLive = true;
    line_ends();
    line_ends();
    ASSERT_EQ(gReleases, 1);
    ASSERT_EQ(gErrorPushes, 1);
}

/* the other transport finishing ITS line must not start (or resolve) this one's */
TEST(another_transports_line_end_leaves_the_pending_get_alone) {
    reset();
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    SCPI_StorageSDGetLineEnd(&gOtherCtx);
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gReleases, 0);
    ASSERT_TRUE(gSdGetPending.owner == &gCtx);
    line_ends();
    ASSERT_EQ(gArms, 1);
}

/* the arm itself can be refused at the line end (SD task suspended): the real
 * SD_ArmOrRefuse clears `mode` and releases the claim, and nothing stays pending */
/* PR #1715 audit r4: the line's reply was cut and its -400 queued. The
 * transfer is part of that reply: nothing starts, no further error, and the
 * claim is really released -- the next line's GET is accepted, not refused
 * as busy. */
TEST(a_tagged_get_whose_reply_was_cut_starts_nothing_and_frees_the_claim) {
    reset();
    gClaimExclusive = true;
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    gCtx.cut_lost = true;
    line_ends();
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_EQ(gReleases, 1);
    ASSERT_EQ(gErrorPushes, 0);                 /* the cut queued the -400 */
    ASSERT_TRUE(!gCfg.opGetTagValid);
    ASSERT_TRUE(gSdGetPending.owner == NULL);
    gCtx.cut_lost = false;                      /* the next message */
    ASSERT_EQ(get_tagged_line("8"), SCPI_RES_OK);
    ASSERT_EQ(gClaims, 2);
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
}

/* PR #1715 audit r6: an earlier command in the message cut the reply. The
 * file is part of that reply, so an untagged GET starts nothing: no claim
 * taken (so none to release), no operands, the loss reported, no second
 * error -- and the next message's GET is claimed and armed. */
TEST(an_untagged_get_in_a_cut_message_starts_nothing) {
    reset();
    gClaimExclusive = true;
    gCtx.reply_cut = true;
    ASSERT_EQ(SCPI_StorageSDGetData(&gCtx), SCPI_RES_OK);
    ASSERT_EQ(gClaims, 0);
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_EQ(gCutLosses, 1);
    ASSERT_EQ(gErrorPushes, 0);
    gCtx.reply_cut = false;                     /* the next message */
    ASSERT_EQ(SCPI_StorageSDGetData(&gCtx), SCPI_RES_OK);
    ASSERT_EQ(gClaims, 1);
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
}

/* ... and a tagged GET takes the same early exit: nothing pending, so its
 * line end starts nothing; the next line's tagged GET arms as normal. */
TEST(a_tagged_get_in_a_cut_message_leaves_nothing_pending) {
    reset();
    gClaimExclusive = true;
    gCtx.reply_cut = true;
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    ASSERT_EQ(gClaims, 0);
    ASSERT_TRUE(gSdGetPending.owner == NULL);
    ASSERT_TRUE(!gCfg.opGetTagValid);
    line_ends();
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gReleases, 0);
    ASSERT_EQ(gCutLosses, 1);
    ASSERT_EQ(gErrorPushes, 0);
    gCtx.reply_cut = false;                     /* the next message */
    gParamCalls = 0;                            /* a new command */
    ASSERT_EQ(get_with_tag("8"), SCPI_RES_OK);
    ASSERT_EQ(gClaims, 1);
    ASSERT_TRUE(gSdGetPending.owner == &gCtx);
    ASSERT_EQ(gCfg.opGetTag, 8);
    line_ends();
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
}

TEST(an_arm_refused_at_the_line_end_leaves_nothing_pending) {
    reset();
    ASSERT_EQ(get_with_tag("7"), SCPI_RES_OK);
    gArmAccepts = false;
    line_ends();
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_TRUE(gSdGetPending.owner == NULL);
    line_ends();
    ASSERT_EQ(gArms, 1);
}

int main(void) {
    RUN(untagged_get_arms_an_untagged_read);
    RUN(tagged_get_arms_with_the_tag);
    RUN(tag_zero_is_a_tag_not_an_absence);
    RUN(plus_sign_and_the_full_uint32_range_are_accepted);
    RUN(a_tagged_get_does_not_leak_its_tag_into_the_next_untagged_get);
    RUN(negative_tag_is_refused_at_the_command_boundary);
    RUN(malformed_tags_are_refused_at_the_command_boundary);
    RUN(out_of_range_tag_is_refused_not_saturated);
    RUN(a_non_numeric_tag_is_a_type_error);
    RUN(a_radix_tag_is_refused_not_echoed_as_the_wrong_number);
    RUN(a_third_parameter_is_refused_before_anything_is_armed);
    RUN(an_unlexable_tag_is_refused_not_downgraded_to_untagged);
    RUN(tagged_get_is_refused_while_streaming_with_no_sd_activity);
    RUN(tagged_get_zero_is_refused_while_streaming_too);
    RUN(untagged_get_during_a_stream_is_not_refused_unchanged_from_main);
    RUN(tagged_get_is_admitted_when_no_stream_runs);
    RUN(a_tagged_get_arms_nothing_until_its_command_line_has_ended);
    RUN(an_untagged_get_is_armed_at_once_and_the_line_end_is_a_no_op);
    RUN(a_later_command_that_errors_does_not_stop_the_transfer_starting);
    RUN(a_tagged_get_whose_reply_was_cut_starts_nothing_and_frees_the_claim);
    RUN(an_untagged_get_in_a_cut_message_starts_nothing);
    RUN(a_tagged_get_in_a_cut_message_leaves_nothing_pending);
    RUN(usb_no_longer_configured_resolves_the_pending_get_with_an_error);
    RUN(a_tcp_connection_that_changed_resolves_the_pending_get_with_an_error);
    RUN(a_get_from_a_client_that_lost_the_slot_is_never_sent_to_its_successor);
    RUN(a_live_tcp_connection_starts_the_pending_get);
    RUN(a_stream_started_while_pending_resolves_with_the_221_refusal);
    RUN(the_release_fires_exactly_once);
    RUN(another_transports_line_end_leaves_the_pending_get_alone);
    RUN(an_arm_refused_at_the_line_end_leaves_nothing_pending);
    return TEST_SUMMARY();
}
