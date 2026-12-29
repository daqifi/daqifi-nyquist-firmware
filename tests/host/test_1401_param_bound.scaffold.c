/*
 * fw#1401: a program unit with more parameters than its row's SCPI_MAXP(n) is
 * refused BEFORE its callback runs, by the REAL SCPI_DispatchEnter, behind the
 * REAL libscpi parser.
 *
 * check_1401_param_bound.py splices SCPI_DispatchUncounted, SCPI_DispatchEnter
 * and SCPI_DispatchExit verbatim from SCPIInterface.c into the FUNCS
 * placeholder and the whole of SCPIGateValue.h into the GATEVALUE placeholder,
 * links the vendored libscpi sources (no dispatch pass-through: the real hooks
 * are the subject), and feeds LITERAL lines through SCPI_Input -> SCPI_Parse.
 * Each mutant of the spliced text must turn the case it names red.
 *
 * What is modelled, not run: the streaming session (Streaming_* count calls
 * and answer as the test sets) and the logger.
 */
#include "test_framework.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "scpi/scpi.h"

/* ======================= REAL HEADER, inlined verbatim ===================== */
/*@@GATEVALUE@@*/

/* ---- the firmware around the hooks, modelled ----------------------------- */
enum { LOG_SESSION_MIDSTREAM_REFUSED = 1 };
static int gLogs;
#define LOG_E_SESSION(id, ...) ((void)(id), gLogs++)

static bool gStreamLive;          /* a gated command is refused when true */
static int gTryEnters, gExits, gRefusalNotes;
bool Streaming_TryEnterGatedCommand(void) {
    gTryEnters++;
    return !gStreamLive;
}
void Streaming_ExitGatedCommand(void) { gExits++; }
void Streaming_NoteMidStreamRefusal(void) { gRefusalNotes++; }
/* #1689 (PR #1715): parser.c reports a cut reply's loss to SCPIInterface.c;
 * this harness has no transport write, so nothing sets reply_cut. */
void SCPI_ReplyCutLoss(scpi_t *context) { (void)context; }

/* ======================= REAL TEXT, extracted verbatim ===================== */
/*@@FUNCS@@*/

/* ---- the command table ---------------------------------------------------- */
static int gSetCalls, gQueryCalls, gOldCalls, gGatedCalls, gSokCalls, gTwoCalls;
static int32_t gLastSet;

/* reads at most one parameter: n = 1 */
static scpi_result_t CbSet(scpi_t *c) {
    int32_t v = -1;
    gSetCalls++;
    if (SCPI_ParamInt32(c, &v, FALSE)) {
        gLastSet = v;
    }
    return SCPI_RES_OK;
}
/* reads at most two: n = 2 */
static scpi_result_t CbTwo(scpi_t *c) {
    int32_t a, b;
    gTwoCalls++;
    (void) SCPI_ParamInt32(c, &a, TRUE);
    (void) SCPI_ParamInt32(c, &b, FALSE);
    return SCPI_RES_OK;
}
/* a query that reads nothing and replies: n = 0 */
static scpi_result_t CbQuery(scpi_t *c) {
    gQueryCalls++;
    SCPI_ResultCharacters(c, "REPLY", 5);
    return SCPI_RES_OK;
}
/* a row with NO maximum: the pre-#1401 behaviour, libscpi's own -108 after */
static scpi_result_t CbOld(scpi_t *c) {
    int32_t v;
    gOldCalls++;
    (void) SCPI_ParamInt32(c, &v, TRUE);
    return SCPI_RES_OK;
}
/* a gated setter (no gate tag): counted in flight while it runs */
static scpi_result_t CbGated(scpi_t *c) {
    int32_t v;
    gGatedCalls++;
    (void) SCPI_ParamInt32(c, &v, FALSE);
    return SCPI_RES_OK;
}
/* an uncounted row (STREAM_OK) */
static scpi_result_t CbSok(scpi_t *c) { (void) c; gSokCalls++; return SCPI_RES_OK; }

static const scpi_command_t gCmds[] = {
    {.pattern = "TEST:SET", .callback = CbSet, .tag = SCPI_MAXP(1)},
    {.pattern = "TEST:TWO", .callback = CbTwo, .tag = SCPI_MAXP(2)},
    {.pattern = "TEST:QUERy?", .callback = CbQuery, .tag = SCPI_MAXP(0)},
    {.pattern = "TEST:OLD", .callback = CbOld, .tag = 0},
    {.pattern = "TEST:GATed", .callback = CbGated, .tag = SCPI_MAXP(1)},
    {.pattern = "TEST:SOK", .callback = CbSok,
     .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0)},
    SCPI_CMD_LIST_END,
};

/* ---- the transport ---------------------------------------------------------- */
static char gOut[512];
static size_t gOutLen;
static size_t TestWrite(scpi_t *c, const char *d, size_t l) {
    (void) c;
    if (gOutLen + l < sizeof gOut) {
        memcpy(gOut + gOutLen, d, l);
        gOutLen += l;
        gOut[gOutLen] = '\0';
    }
    return l;
}
static int TestError(scpi_t *c, int_fast16_t e) { (void) c; (void) e; return 0; }
static scpi_result_t TestControl(scpi_t *c, scpi_ctrl_name_t n, scpi_reg_val_t v) {
    (void) c; (void) n; (void) v;
    return SCPI_RES_OK;
}
static scpi_result_t TestFlush(scpi_t *c) { (void) c; return SCPI_RES_OK; }
static scpi_interface_t gIface = {
    .error = TestError, .write = TestWrite, .control = TestControl,
    .flush = TestFlush, .reset = NULL,
};
static const scpi_unit_def_t gUnits[] = { SCPI_UNITS_LIST_END, };
static scpi_t gCtx;
static char gInBuf[256];
static scpi_error_t gErrQ[17];

#define MAX_ERRS 8
static int gErrCodes[MAX_ERRS];
static int gErrCount;

static void reset(void) {
    gSetCalls = gQueryCalls = gOldCalls = gGatedCalls = gSokCalls = gTwoCalls = 0;
    gLastSet = -1;
    gTryEnters = gExits = gRefusalNotes = gLogs = 0;
    gStreamLive = false;
    gOutLen = 0;
    gOut[0] = '\0';
    gErrCount = 0;
    memset(gErrQ, 0, sizeof gErrQ);
    SCPI_Init(&gCtx, gCmds, &gIface, gUnits, "TEST", "1401", "0", "00-00",
              gInBuf, sizeof gInBuf, gErrQ, 17);
}

/* one whole literal line, then drain the real error queue */
static void feed(const char *line) {
    char buf[200];
    size_t n = strlen(line);
    memcpy(buf, line, n);
    memcpy(buf + n, "\r\n", 2);
    SCPI_Input(&gCtx, buf, (int)(n + 2));
    gErrCount = 0;
    while (SCPI_ErrorCount(&gCtx) > 0 && gErrCount < MAX_ERRS) {
        scpi_error_t e;
        SCPI_ErrorPop(&gCtx, &e);
        gErrCodes[gErrCount++] = e.error_code;
    }
}

static void expect_only_error(int code) {
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], code);
}

/* ============================== the cases ================================== */

TEST(an_over_long_setter_is_refused_before_its_callback_with_one_minus_108) {
    reset();
    feed("TEST:SET 5,6");
    ASSERT_EQ(gSetCalls, 0);              /* nothing staged */
    ASSERT_EQ(gLastSet, -1);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
}

TEST(a_setter_at_its_maximum_runs) {
    reset();
    feed("TEST:SET 5");
    ASSERT_EQ(gSetCalls, 1);
    ASSERT_EQ(gLastSet, 5);
    ASSERT_EQ(gErrCount, 0);
    feed("TEST:TWO 1,2");
    ASSERT_EQ(gTwoCalls, 1);
    ASSERT_EQ(gErrCount, 0);
}

TEST(a_setter_below_its_maximum_runs) {
    reset();
    feed("TEST:SET");
    ASSERT_EQ(gSetCalls, 1);
    ASSERT_EQ(gErrCount, 0);
}

TEST(a_maximum_of_two_refuses_three) {
    reset();
    feed("TEST:TWO 1,2,3");
    ASSERT_EQ(gTwoCalls, 0);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
}

TEST(an_over_long_query_is_refused_and_does_not_reply) {
    reset();
    feed("TEST:QUERy? 1");
    ASSERT_EQ(gQueryCalls, 0);
    ASSERT_TRUE(strstr(gOut, "REPLY") == NULL);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
    reset();
    feed("TEST:QUERy?");                  /* control: the query itself works */
    ASSERT_EQ(gQueryCalls, 1);
    ASSERT_TRUE(strstr(gOut, "REPLY") != NULL);
    ASSERT_EQ(gErrCount, 0);
}

/* A refused query inside a compound line: the units around it still run, and
 * a refused query that ENDS the line leaves the line's terminator in place.
 * (This harness does not link SCPIInterface.c's delimiter funnel, so no ';'
 * is written between replies -- a line with no refusal shows the same.) */
TEST(a_refused_query_in_a_compound_line_keeps_its_neighbours_and_terminator) {
    reset();
    feed("TEST:QUERy?;:TEST:QUERy? 1;:TEST:QUERy?");
    ASSERT_EQ(gQueryCalls, 2);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
    reset();
    feed("TEST:QUERy?;:TEST:QUERy? 1");
    ASSERT_EQ(gQueryCalls, 1);
    ASSERT_TRUE(strcmp(gOut, "REPLY\r\n") == 0);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
}

TEST(a_row_without_a_maximum_keeps_the_old_behaviour) {
    reset();
    feed("TEST:OLD 1,2,3");
    ASSERT_EQ(gOldCalls, 1);              /* ran, as before #1401 */
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);   /* libscpi's, after */
}

/* numberOfParameters is -1 for a list that ends in a comma: left to the
 * callback exactly as before #1401, even when it is longer than the maximum.
 * (",5", "5,," and ",,,," never reach dispatch at all: libscpi refuses them
 * with -101 first, on a row with no maximum too.) */
TEST(an_unlexable_list_still_reaches_the_callback) {
    reset();
    feed("TEST:SET 5,");
    ASSERT_EQ(gSetCalls, 1);
    reset();
    feed("TEST:SET 1,2,");
    ASSERT_EQ(gSetCalls, 1);
    reset();
    feed("TEST:OLD 5,");                  /* the same on a row with no maximum */
    ASSERT_EQ(gOldCalls, 1);
}

TEST(a_header_followed_by_only_whitespace_reaches_the_callback) {
    reset();
    feed("TEST:SET   ");
    ASSERT_EQ(gSetCalls, 1);
    ASSERT_EQ(gErrCount, 0);
}

TEST(each_unit_of_a_compound_line_is_judged_on_its_own_count) {
    reset();
    feed("TEST:SET 1,2;:TEST:SET 3");
    ASSERT_EQ(gSetCalls, 1);
    ASSERT_EQ(gLastSet, 3);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
    reset();
    feed("TEST:SET 3;:TEST:SET 1,2");
    ASSERT_EQ(gSetCalls, 1);
    ASSERT_EQ(gLastSet, 3);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
}

/* the refusal comes before the mid-stream gate: it is not counted in flight,
 * owes no Exit, and a refused over-long unit mid-stream is -108, not -221 */
TEST(the_refusal_precedes_the_gate_and_is_never_counted) {
    reset();
    feed("TEST:GATed 1,2");
    ASSERT_EQ(gGatedCalls, 0);
    ASSERT_EQ(gTryEnters, 0);
    ASSERT_EQ(gExits, 0);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
    reset();
    gStreamLive = true;
    feed("TEST:GATed 1,2");
    ASSERT_EQ(gTryEnters, 0);
    ASSERT_EQ(gRefusalNotes, 0);
    ASSERT_EQ(gLogs, 0);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
    reset();
    feed("TEST:SOK 1");                   /* an uncounted row, over-long */
    ASSERT_EQ(gSokCalls, 0);
    ASSERT_EQ(gExits, 0);
    expect_only_error(SCPI_ERROR_PARAMETER_NOT_ALLOWED);
}

TEST(a_unit_that_passes_is_still_gated_and_balanced) {
    reset();
    feed("TEST:GATed 1");
    ASSERT_EQ(gGatedCalls, 1);
    ASSERT_EQ(gTryEnters, 1);
    ASSERT_EQ(gExits, 1);
    ASSERT_EQ(gErrCount, 0);
    reset();
    gStreamLive = true;
    feed("TEST:GATed 1");
    ASSERT_EQ(gGatedCalls, 0);
    expect_only_error(SCPI_ERROR_SETTINGS_CONFLICT);
    reset();
    gStreamLive = true;
    feed("TEST:SOK");
    ASSERT_EQ(gSokCalls, 1);
    ASSERT_EQ(gTryEnters, 0);
    ASSERT_EQ(gExits, 0);
}

/* The packed .tag: a maximum never changes a gate decision. Every gate-tag
 * subset, every maximum 0..LIMIT and none, against data samples that include
 * the STANDBY value check's edges. */
TEST(a_maximum_in_the_tag_changes_no_gate_decision) {
    static const int32_t gates[] = {
        0, SCPI_TAG_STREAM_OK, SCPI_TAG_SESSION, SCPI_TAG_STANDBY,
        SCPI_TAG_STREAM_OK | SCPI_TAG_SESSION,
        SCPI_TAG_STREAM_OK | SCPI_TAG_STANDBY,
        SCPI_TAG_SESSION | SCPI_TAG_STANDBY,
        SCPI_TAG_STREAM_OK | SCPI_TAG_SESSION | SCPI_TAG_STANDBY,
    };
    static const char *const data[] = { "", "0", "1", "00", "0,1", "01", "2", " 0" };
    int checked = 0, differing = 0;
    for (size_t g = 0; g < sizeof gates / sizeof gates[0]; g++) {
        for (size_t d = 0; d < sizeof data / sizeof data[0]; d++) {
            const bool want = SCPI_GatePassesUncounted(gates[g], data[d],
                                                       strlen(data[d]));
            for (int n = 0; n <= SCPI_MAXP_LIMIT; n++) {
                checked++;
                if (SCPI_GatePassesUncounted(gates[g] | SCPI_MAXP(n), data[d],
                                             strlen(data[d])) != want) {
                    differing++;
                }
            }
        }
    }
    ASSERT_EQ(checked, 8 * 8 * (SCPI_MAXP_LIMIT + 1));
    ASSERT_EQ(differing, 0);
    /* and a STREAM_OK/SESSION/STANDBY-free tag carrying a maximum stays
     * gated, i.e. the gate does not read "tag != 0" */
    ASSERT_FALSE(SCPI_GatePassesUncounted(SCPI_MAXP(3), "", 0));
}

TEST(the_maximum_decodes_as_written_and_gate_bits_do_not_disturb_it) {
    int wrong = 0;
    for (int n = 0; n <= SCPI_MAXP_LIMIT; n++) {
        for (int g = 0; g < 8; g++) {
            for (int count = -1; count <= SCPI_MAXP_LIMIT + 2; count++) {
                const bool want = (count >= 0) && (count > n);
                if (SCPI_ParamCountRefused(SCPI_MAXP(n) | g, count) != want) {
                    wrong++;
                }
            }
        }
    }
    ASSERT_EQ(wrong, 0);
    for (int count = -1; count < 20; count++) {
        ASSERT_FALSE(SCPI_ParamCountRefused(0, count));          /* no maximum */
        ASSERT_FALSE(SCPI_ParamCountRefused(SCPI_TAG_STANDBY, count));
    }
}

int main(void) {
    RUN(an_over_long_setter_is_refused_before_its_callback_with_one_minus_108);
    RUN(a_setter_at_its_maximum_runs);
    RUN(a_setter_below_its_maximum_runs);
    RUN(a_maximum_of_two_refuses_three);
    RUN(an_over_long_query_is_refused_and_does_not_reply);
    RUN(a_refused_query_in_a_compound_line_keeps_its_neighbours_and_terminator);
    RUN(a_row_without_a_maximum_keeps_the_old_behaviour);
    RUN(an_unlexable_list_still_reaches_the_callback);
    RUN(a_header_followed_by_only_whitespace_reaches_the_callback);
    RUN(each_unit_of_a_compound_line_is_judged_on_its_own_count);
    RUN(the_refusal_precedes_the_gate_and_is_never_counted);
    RUN(a_unit_that_passes_is_still_gated_and_balanced);
    RUN(a_maximum_in_the_tag_changes_no_gate_decision);
    RUN(the_maximum_decodes_as_written_and_gate_bits_do_not_disturb_it);
    return TEST_SUMMARY();
}
