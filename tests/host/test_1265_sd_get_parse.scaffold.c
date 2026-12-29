/* ==========================================================================
 * test_1265_sd_get_parse.scaffold.c -- the REAL SCPI_StorageSDGetData driven
 * through the REAL libscpi lexer and parser on a LITERAL input line (fw#1265
 * round 2).
 *
 * NOT compiled directly. `check_1265_sd_get_parse.py` fills the `@@FUNCS@@`
 * placeholder with the handler EXTRACTED VERBATIM from SCPIStorageSD.c, and
 * links it against the vendored libscpi sources (error.c fifo.c ieee488.c
 * minimal.c parser.c units.c utils.c lexer.c expression.c), exactly as the #999
 * host test does. The command line goes in through SCPI_Input -> SCPI_Parse, so
 * the preliminary parser (scpiParser_detectProgramMessageUnit), SCPI_Parameter,
 * SCPI_ParamCharacters, SCPI_ParamIsNumber and the error queue are production
 * code, not stand-ins.
 *
 * WHY THIS FILE EXISTS: test_1265_sd_get_handler.scaffold.c replaces
 * SCPI_Parameter with a stub that replays what libscpi's source says it
 * returns, so it can only confirm the handler against the shape its author
 * believed. The r1 audit showed that shape was wrong for `"f.csv",5,`: the
 * preliminary parser collapses the whole list, and a stub cannot show that.
 *
 * ROUND 4: the same real parser drives COMPOUND lines (`TEST:ECHO?;:...GET
 * "f.bin",7`, a later command that fails, a later command that starts a stream
 * or drops the transport) and the scaffold plays the transport's part: the
 * line's input, then the prompt microrl writes, then the end-of-line release
 * (SCPI_StorageSDGetLineEnd). It records the ORDER of what happened, so "the
 * header cannot precede the prompt" is observed, not argued.
 *
 * Only the firmware side is stubbed: the SD manager, the claim/arm functions,
 * the stream probe and the board config. WHAT IT DOES NOT ESTABLISH: the SD
 * task, USB/TCP framing, and what microrl hands libscpi on the device (the
 * scaffold feeds the line with the terminators named in each case).
 * ========================================================================== */
#include "test_framework.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "scpi/scpi.h"

#define STUB __attribute__((unused)) static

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
static bool gStreamLive;
static bool gUsbConfigured;   /* UsbCdc_IsConfigured                    */
static bool gClaimHeld;       /* the #829 claim flag                    */
static sd_card_manager_settings_t gCfg;
/* the real header's record; the real file declares it just above the handler */
static sd_get_pending_t gSdGetPending;

/* what happened, in order: the line's own commands, the prompt, the arm */
#define MAX_EVENTS 8
static const char *gEvents[MAX_EVENTS];
static int gEventCount;
static void event(const char *what) {
    if (gEventCount < MAX_EVENTS) {
        gEvents[gEventCount++] = what;
    }
}
static bool events_are(int n, const char *a, const char *b, const char *c) {
    const char *want[3] = { a, b, c };
    if (gEventCount != n) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (strcmp(gEvents[i], want[i]) != 0) {
            return false;
        }
    }
    return true;
}

#define MAX_ERRS 8
static int gErrCodes[MAX_ERRS];
static int gErrCount;     /* how many errors the real queue holds, drained */

static size_t TestWrite(scpi_t *c, const char *d, size_t l) { (void)c; (void)d; return l; }
static int TestError(scpi_t *c, int_fast16_t e) { (void)c; (void)e; return 0; }
static scpi_result_t TestControl(scpi_t *c, scpi_ctrl_name_t n, scpi_reg_val_t v) {
    (void)c; (void)n; (void)v;
    return SCPI_RES_OK;
}
static scpi_result_t TestFlush(scpi_t *c) { (void)c; return SCPI_RES_OK; }
static scpi_interface_t gIface = {
    .error = TestError, .write = TestWrite, .control = TestControl,
    .flush = TestFlush, .reset = NULL,
};

STUB void *BoardRunTimeConfig_Get(int which) { (void)which; return &gCfg; }
STUB void sd_card_manager_ReleaseClaim(void) { gReleases++; gClaimHeld = false; }
STUB bool sd_card_manager_IsBusy(void) { return false; }
STUB bool sd_card_manager_ReadBufferReady(void) { return true; }
STUB bool wifi_tcp_server_ContextIsTcp(scpi_t *c) { (void)c; return false; }
STUB uint32_t wifi_tcp_server_GetIssuerGeneration(void) { return 0u; }
STUB bool wifi_tcp_server_ConnIsCurrent(uint32_t g) { (void)g; return true; }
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
/* The real claim is exclusive: a second claim while one is held is refused with
 * -200 (SD_ClaimOrRefuse pushes it), which is what a second GET on the same
 * line meets while the first is pending. */
STUB bool SD_ClaimOrRefuse(scpi_t *c, const char *cmd) {
    (void)cmd;
    if (gClaimHeld) {
        SCPI_ErrorPush(c, SCPI_ERROR_EXECUTION_ERROR);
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
/* the real one releases the claim on success too (the claim hands over to `mode`) */
STUB bool SD_ArmOrRefuse(scpi_t *c, const char *cmd, sd_card_manager_settings_t *cfg) {
    (void)c; (void)cmd; (void)cfg;
    gArms++;
    gClaimHeld = false;
    event("ARM");
    return true;
}

/* ======================= REAL TEXT, extracted verbatim ===================== */
/*@@FUNCS@@*/

/* ---- the real parser around it ------------------------------------------ */
/* commands a compound line can carry after (or before) the GET */
static scpi_result_t TestEcho(scpi_t *c) { (void)c; event("ECHO"); return SCPI_RES_OK; }
static scpi_result_t TestStreamStart(scpi_t *c) { (void)c; gStreamLive = true; return SCPI_RES_OK; }
static scpi_result_t TestDrop(scpi_t *c) { (void)c; gUsbConfigured = false; return SCPI_RES_OK; }
static const scpi_command_t gCmds[] = {
    {.pattern = "SYSTem:STORage:SD:GET", .callback = SCPI_StorageSDGetData},
    {.pattern = "TEST:ECHO", .callback = TestEcho},
    {.pattern = "TEST:STReam", .callback = TestStreamStart},
    {.pattern = "TEST:DROP", .callback = TestDrop},
    SCPI_CMD_LIST_END,
};
static const scpi_unit_def_t gUnits[] = { SCPI_UNITS_LIST_END, };
static scpi_t gCtx;
static char gInBuf[256];
static scpi_error_t gErrQ[17];

static void reset(void) {
    gClaims = gArms = gReleases = 0;
    gStreamLive = false;
    gUsbConfigured = true;
    gClaimHeld = false;
    memset(&gSdGetPending, 0, sizeof gSdGetPending);
    gEventCount = 0;
    gErrCount = 0;
    memset(&gCfg, 0, sizeof gCfg);
    gCfg.enable = true;
    snprintf(gCfg.file, sizeof gCfg.file, "%s", "default.bin");
    /* stale values from an earlier GET, which an armed GET must overwrite */
    gCfg.opGetTag = 99u;
    gCfg.opGetTagValid = true;
    snprintf(gCfg.opFile, sizeof gCfg.opFile, "%s", "stale");
    memset(gErrQ, 0, sizeof gErrQ);
    SCPI_Init(&gCtx, gCmds, &gIface, gUnits, "TEST", "1265", "0", "00-00",
              gInBuf, sizeof gInBuf, gErrQ, 17);
}

/* The input half of a transport's line: the literal line, with the terminator
 * the case names, through the real SCPI_Input -> SCPI_Parse. */
static void line_input(const char *line, const char *term) {
    char buf[200];
    size_t n = strlen(line), t = strlen(term);
    memcpy(buf, line, n);
    memcpy(buf + n, term, t);
    SCPI_Input(&gCtx, buf, (int)(n + t));
}

/* What microrl does after execute returns: print the prompt, then run the
 * line-done callback (microrl.c new_line_handler: execute, microrl_clear,
 * line_done), which UsbCdc.c / wifi_tcp_server.c point at the release. */
static void line_finish(void) {
    event("PROMPT");
    SCPI_StorageSDGetLineEnd(&gCtx);
}

/* Feed ONE whole literal line as a transport does -- input, prompt, end-of-line
 * release -- then drain the real error queue. */
static void feed(const char *line, const char *term) {
    line_input(line, term);
    line_finish();
    gErrCount = 0;
    while (SCPI_ErrorCount(&gCtx) > 0 && gErrCount < MAX_ERRS) {
        scpi_error_t e;
        SCPI_ErrorPop(&gCtx, &e);
        gErrCodes[gErrCount++] = e.error_code;
    }
}

#define GET "SYSTem:STORage:SD:GET "

/* nothing claimed, armed or released, exactly one error with this code */
static void expect_refused_with(int code) {
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], code);
    ASSERT_EQ(gClaims, 0);
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gReleases, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
}

static void expect_armed_untagged(const char *file) {
    ASSERT_EQ(gErrCount, 0);
    ASSERT_EQ(gClaims, 1);
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
    ASSERT_FALSE(gCfg.opGetTagValid);
    ASSERT_EQ(gCfg.opGetTag, 0);
    ASSERT_TRUE(strcmp(gCfg.opFile, file) == 0);
}

static void expect_armed_tagged(const char *file, uint32_t tag) {
    ASSERT_EQ(gErrCount, 0);
    ASSERT_EQ(gClaims, 1);
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
    ASSERT_TRUE(gCfg.opGetTagValid);
    ASSERT_EQ((long long) gCfg.opGetTag, (long long) tag);
    ASSERT_TRUE(strcmp(gCfg.opFile, file) == 0);
}

/* ============================== the cases ================================== */

/* the r1 audit's input: a trailing comma collapses the whole list */
TEST(trailing_comma_after_the_tag_is_refused_not_downgraded_to_the_default_file) {
    reset();
    feed(GET "\"f.csv\",5,", "\r\n");
    expect_refused_with(SCPI_ERROR_INVALID_STRING_DATA);
}

TEST(trailing_comma_after_the_filename_is_refused) {
    reset();
    feed(GET "\"f.csv\",", "\r\n");
    expect_refused_with(SCPI_ERROR_INVALID_STRING_DATA);
}

/* `,5`: the real lexer rejects this one BEFORE the handler runs (-101 invalid
 * character, from the program header), so it is refused on every revision;
 * the row pins that it stays refused and never arms. */
TEST(leading_comma_with_a_tag_never_reaches_an_arm) {
    reset();
    feed(GET ",5", "\r\n");
    ASSERT_TRUE(gErrCount >= 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_INVALID_CHARACTER);
    ASSERT_EQ(gClaims, 0);
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
}

TEST(a_malformed_line_is_refused_with_a_bare_newline_too) {
    reset();
    feed(GET "\"f.csv\",5,", "\n");
    expect_refused_with(SCPI_ERROR_INVALID_STRING_DATA);
}

TEST(a_well_formed_tagged_line_stays_tagged) {
    reset();
    feed(GET "\"f.csv\",5", "\r\n");
    expect_armed_tagged("f.csv", 5u);
}

TEST(a_well_formed_tag_zero_line_stays_tagged) {
    reset();
    feed(GET "\"f.csv\",0", "\r\n");
    expect_armed_tagged("f.csv", 0u);
}

TEST(a_well_formed_untagged_line_stays_untagged) {
    reset();
    feed(GET "\"f.csv\"", "\r\n");
    expect_armed_untagged("f.csv");
}

TEST(a_bare_get_still_reads_the_configured_default_file) {
    reset();
    feed("SYSTem:STORage:SD:GET", "\r\n");
    expect_armed_untagged("default.bin");
}

/* whitespace around a well-formed list must not trip the guard */
TEST(trailing_whitespace_after_a_well_formed_list_is_not_a_malformed_line) {
    reset();
    feed(GET "\"f.csv\",5 ", "\r\n");
    expect_armed_tagged("f.csv", 5u);
    reset();
    feed(GET "\"f.csv\" ", "\r\n");
    expect_armed_untagged("f.csv");
}

TEST(a_header_followed_by_only_whitespace_still_reads_the_default_file) {
    reset();
    feed("SYSTem:STORage:SD:GET ", "\r\n");
    expect_armed_untagged("default.bin");
}

TEST(a_third_parameter_is_still_refused_with_minus_108) {
    reset();
    feed(GET "\"f.csv\",5,6", "\r\n");
    expect_refused_with(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
}

TEST(a_refused_malformed_line_does_not_disturb_the_next_well_formed_one) {
    reset();
    feed(GET "\"f.csv\",5,", "\r\n");
    expect_refused_with(SCPI_ERROR_INVALID_STRING_DATA);
    feed(GET "\"g.csv\",7", "\r\n");
    expect_armed_tagged("g.csv", 7u);
}

/* The handler ignores SCPI_ParamCharacters' return value for the FILENAME read.
 * After the round-2 guard its only FALSE exit left is "no parameter at all"
 * (parser.c SCPI_Parameter, `pos >= buffer + len`, mandatory FALSE), which is
 * the default-file case on purpose. Its other FALSE exit, a token that does not
 * lex (parser.c:744-747), cannot be reached once the guard has passed, because
 * the preliminary parser lexes the first parameter with the very same
 * scpiParser_parseProgramData. This row DRIVES that claim instead of arguing it:
 * for every line below that carries parameter text, the real parser must never
 * leave the handler armed on the CONFIGURED DEFAULT file (the filename read as
 * absent). The only line that may do so is one with no parameter text at all. */
typedef struct { const char *line; const char *term; } sweep_t;
static const sweep_t kSweep[] = {
    { GET "\"f.csv",            "\r\n" },  /* unterminated double quote  */
    { GET "'f.csv",             "\r\n" },  /* unterminated single quote  */
    { GET "\"f.csv\"5",         "\r\n" },  /* junk glued to the string   */
    { GET "\"f.csv\" 5",        "\r\n" },  /* missing separator          */
    { GET "\"f.csv\",\"",       "\r\n" },
    { GET "\"f.csv\",,5",       "\r\n" },
    { GET "\"f.csv\",5,,",      "\r\n" },
    { GET "\"f.csv\",5 5",      "\r\n" },
    { GET "\"f.csv\",#",        "\r\n" },
    { GET ",",                  "\r\n" },
    { GET ",,",                 "\r\n" },
    { GET "\"f.csv\"\x01",      "\r\n" },  /* control byte               */
    { GET "(@1)",               "\r\n" },  /* an expression              */
    { GET "#H10",               "\r\n" },  /* a hex number, not a name   */
    { GET "5",                  "\r\n" },  /* a number, not a name       */
    { GET "f.csv",              "\r\n" },  /* a bare mnemonic            */
};

TEST(no_malformed_line_is_read_as_absent_and_armed_on_the_default_file) {
    for (size_t i = 0; i < sizeof kSweep / sizeof kSweep[0]; i++) {
        reset();
        feed(kSweep[i].line, kSweep[i].term);
        /* armed on the default file means the filename read as absent */
        bool armed_on_default = gArms > 0 && strcmp(gCfg.opFile, "default.bin") == 0;
        if (armed_on_default) {
            printf("  sweep row %zu armed on the default file: [%s]\n", i, kSweep[i].line);
        }
        ASSERT_FALSE(armed_on_default);
    }
}

/* ===== round 4: compound lines, through the real parser ===================== */

static void drain_errors(void) {
    gErrCount = 0;
    while (SCPI_ErrorCount(&gCtx) > 0 && gErrCount < MAX_ERRS) {
        scpi_error_t e;
        SCPI_ErrorPop(&gCtx, &e);
        gErrCodes[gErrCount++] = e.error_code;
    }
}

/* THE r3 BLIND-LEG REPRO: `*IDN?;:SYST:STOR:SD:GET "f.bin",7`. The GET is the
 * SECOND command of the line; the line's own reply and the prompt must come
 * first, the SD transfer after. Order observed: ECHO (the first command),
 * [handler returned: nothing armed], PROMPT, ARM. */
TEST(a_tagged_get_in_the_middle_of_a_line_starts_only_after_the_prompt) {
    reset();
    line_input("TEST:ECHO;:" GET "\"f.bin\",7", "\r\n");
    /* the real parser has run the whole line; the handler armed nothing */
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_TRUE(events_are(1, "ECHO", NULL, NULL));
    line_finish();
    drain_errors();
    ASSERT_EQ(gErrCount, 0);
    ASSERT_TRUE(events_are(3, "ECHO", "PROMPT", "ARM"));   /* header after prompt */
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
    ASSERT_TRUE(gCfg.opGetTagValid);
    ASSERT_EQ((long long) gCfg.opGetTag, 7LL);
}

/* ...and an UNTAGGED GET is exactly what main does: armed inside the line,
 * before the prompt, with nothing left for the end of the line to do. */
TEST(an_untagged_get_in_a_compound_line_is_armed_inside_the_line_as_on_main) {
    reset();
    line_input("TEST:ECHO;:" GET "\"f.bin\"", "\r\n");
    ASSERT_EQ(gArms, 1);
    ASSERT_TRUE(events_are(2, "ECHO", "ARM", NULL));
    line_finish();
    ASSERT_TRUE(events_are(3, "ECHO", "ARM", "PROMPT"));
    ASSERT_EQ(gArms, 1);
    ASSERT_FALSE(gCfg.opGetTagValid);
}

/* (b) a LATER command on the same line fails: the real parser answers -113 for
 * it, and the transfer still starts at the end of the line */
TEST(a_later_command_that_fails_does_not_stop_the_tagged_get) {
    reset();
    feed(GET "\"f.bin\",7;:NO:SUCH:CMD", "\r\n");
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_UNDEFINED_HEADER);
    ASSERT_EQ(gArms, 1);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_READ);
    ASSERT_TRUE(events_are(2, "PROMPT", "ARM", NULL));
}

/* ...a SECOND GET on the line meets the held claim and is refused, as any SD
 * command is while one is armed; the first still starts */
TEST(a_second_get_on_the_same_line_is_refused_busy_and_the_first_still_starts) {
    reset();
    feed(GET "\"f.bin\",7;:" GET "\"g.bin\",8", "\r\n");
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_EXECUTION_ERROR);
    ASSERT_EQ(gArms, 1);
    ASSERT_TRUE(strcmp(gCfg.opFile, "f.bin") == 0);
    ASSERT_EQ((long long) gCfg.opGetTag, 7LL);
}

/* (c) the transport is lost by a later command on the line */
TEST(a_transport_lost_later_on_the_line_resolves_the_tagged_get_with_an_error) {
    reset();
    feed(GET "\"f.bin\",7;:TEST:DROP", "\r\n");
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_EXECUTION_ERROR);
    ASSERT_EQ(gArms, 0);                          /* nothing could be sent */
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_FALSE(gClaimHeld);                     /* never stuck armed */
    ASSERT_TRUE(gSdGetPending.owner == NULL);
}

/* (d) a stream is started by a later command on the line */
TEST(a_stream_started_later_on_the_line_resolves_the_tagged_get_with_221) {
    reset();
    feed(GET "\"f.bin\",7;:TEST:STR", "\r\n");
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_SETTINGS_CONFLICT);
    ASSERT_EQ(gArms, 0);
    ASSERT_EQ(gCfg.mode, SD_CARD_MANAGER_MODE_NONE);
    ASSERT_FALSE(gClaimHeld);
    ASSERT_TRUE(gSdGetPending.owner == NULL);
}

/* (e) a line that ends twice (or the next line's end) starts nothing twice */
TEST(the_release_fires_exactly_once_across_lines) {
    reset();
    feed(GET "\"f.bin\",7", "\r\n");
    ASSERT_EQ(gArms, 1);
    feed("TEST:ECHO", "\r\n");
    feed("TEST:ECHO", "\r\n");
    ASSERT_EQ(gArms, 1);
}

int main(void) {
    RUN(a_tagged_get_in_the_middle_of_a_line_starts_only_after_the_prompt);
    RUN(an_untagged_get_in_a_compound_line_is_armed_inside_the_line_as_on_main);
    RUN(a_later_command_that_fails_does_not_stop_the_tagged_get);
    RUN(a_second_get_on_the_same_line_is_refused_busy_and_the_first_still_starts);
    RUN(a_transport_lost_later_on_the_line_resolves_the_tagged_get_with_an_error);
    RUN(a_stream_started_later_on_the_line_resolves_the_tagged_get_with_221);
    RUN(the_release_fires_exactly_once_across_lines);
    RUN(no_malformed_line_is_read_as_absent_and_armed_on_the_default_file);
    RUN(trailing_comma_after_the_tag_is_refused_not_downgraded_to_the_default_file);
    RUN(trailing_comma_after_the_filename_is_refused);
    RUN(leading_comma_with_a_tag_never_reaches_an_arm);
    RUN(a_malformed_line_is_refused_with_a_bare_newline_too);
    RUN(a_well_formed_tagged_line_stays_tagged);
    RUN(a_well_formed_tag_zero_line_stays_tagged);
    RUN(a_well_formed_untagged_line_stays_untagged);
    RUN(a_bare_get_still_reads_the_configured_default_file);
    RUN(trailing_whitespace_after_a_well_formed_list_is_not_a_malformed_line);
    RUN(a_header_followed_by_only_whitespace_still_reads_the_default_file);
    RUN(a_third_parameter_is_still_refused_with_minus_108);
    RUN(a_refused_malformed_line_does_not_disturb_the_next_well_formed_one);
    return TEST_SUMMARY();
}
