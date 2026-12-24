/* ==========================================================================
 * test_microrl_long_line.c -- a command line of any length is answered.
 *
 * microrl kept 511 typed characters but had no room to append the line
 * terminator to them. libscpi stored the unterminated line, reported nothing,
 * and refused the NEXT command as an input buffer overrun (-363).
 *
 * The REAL microrl.c feeds the REAL libscpi, joined as the two transports'
 * microrl_commandComplete joins them, with the input buffer size they use. For
 * each line length around the limit: the line runs, or it is refused with -363
 * at once, and the command after it runs either way.
 * ========================================================================== */
#include "test_framework.h"

#include <string.h>

#include "scpi/scpi.h"
#include "microrl.h"

static scpi_t gScpi;
static char gInput[SCPI_INPUT_BUFFER_LENGTH];
static scpi_error_t gErrors[17];
static microrl_t gRl;
static int gTextRuns;
static size_t gTextLen;
static int gNextRuns;

static scpi_result_t cmd_text(scpi_t *c) {
    const char *p = NULL;
    if (!SCPI_ParamCharacters(c, &p, &gTextLen, TRUE)) return SCPI_RES_ERR;
    gTextRuns++;
    return SCPI_RES_OK;
}
static scpi_result_t cmd_next(scpi_t *c) { (void)c; gNextRuns++; return SCPI_RES_OK; }

static const scpi_command_t gCommands[] = {
    {.pattern = "TEST:TEXT", .callback = cmd_text},
    {.pattern = "TEST:NEXT", .callback = cmd_next},
    SCPI_CMD_LIST_END,
};
static const scpi_unit_def_t gUnits[] = { SCPI_UNITS_LIST_END };

static size_t scpi_write(scpi_t *c, const char *d, size_t n) { (void)c; (void)d; return n; }
static int scpi_error(scpi_t *c, int_fast16_t e) { (void)c; (void)e; return 0; }
static scpi_interface_t gInterface = { .error = scpi_error, .write = scpi_write };

static void echo_cb(microrl_t *c, size_t n, const char *d) { (void)c; (void)n; (void)d; }
static int exec_cb(microrl_t *c, size_t n, const char *line) {
    (void)c;
    return SCPI_Input(&gScpi, line, (int)n);
}

static void start(void) {
    memset(&gScpi, 0, sizeof gScpi);
    SCPI_Init(&gScpi, gCommands, &gInterface, gUnits, "T", "T", "0", "0",
              gInput, sizeof gInput, gErrors, 17);
    memset(&gRl, 0, sizeof gRl);
    microrl_init(&gRl, echo_cb);
    microrl_set_execute_callback(&gRl, exec_cb);
    gTextRuns = gNextRuns = 0;
    gTextLen = 0;
}

static void type(const char *s) {
    while (*s) microrl_insert_char(&gRl, (unsigned char)*s++);
}

static int pop_error(void) {
    scpi_error_t e;
    SCPI_ErrorPop(&gScpi, &e);
    return e.error_code;
}

/* TEST:TEXT "xxx...": n characters in all, then Enter. */
static void type_line_of(size_t n) {
    type("TEST:TEXT \"");
    for (size_t i = 0; i < n - 12u; i++) type("x");
    type("\"\r");
}

TEST(a_line_near_the_limit_runs_or_is_refused_and_the_next_one_runs) {
    for (size_t n = 480; n <= 540; n++) {
        start();
        type_line_of(n);
        const int fits = (n + 2u < SCPI_INPUT_BUFFER_LENGTH);  /* line + CRLF */
        const int ran = gTextRuns, err = pop_error();
        type("TEST:NEXT\r");
        const int nextErr = pop_error();
        if (ran != fits || err != (fits ? 0 : SCPI_ERROR_INPUT_BUFFER_OVERRUN)
                || gNextRuns != 1 || nextErr != 0) {
            printf("    %u characters: ran %d, error %d; the next command: ran %d, error %d\n",
                   (unsigned)n, ran, err, gNextRuns, nextErr);
        }
        ASSERT_EQ(ran, fits);
        ASSERT_EQ(err, fits ? 0 : SCPI_ERROR_INPUT_BUFFER_OVERRUN);
        ASSERT_EQ(gNextRuns, 1);
        ASSERT_EQ(nextErr, 0);
        if (fits) ASSERT_EQ(gTextLen, n - 12u);
    }
}

int main(void) {
    RUN(a_line_near_the_limit_runs_or_is_refused_and_the_next_one_runs);
    return TEST_SUMMARY();
}
