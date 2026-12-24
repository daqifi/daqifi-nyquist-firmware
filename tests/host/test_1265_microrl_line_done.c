/* ==========================================================================
 * test_1265_microrl_line_done.c -- the REAL microrl.c, driven with literal
 * command lines (fw#1265 round 4).
 *
 * The tagged SD:GET header must not reach the write ring before the prompt
 * microrl writes after a line's execute callback returns (the r3 audit's blind
 * finding: the prompt landed INSIDE the declared block). The fix starts the
 * transfer from a `line_done` callback that microrl runs at the very end of
 * new_line_handler. Everything that fix rests on about microrl is pinned HERE,
 * on the unmodified library source:
 *
 *   - the order is execute, then the prompt, then line_done;
 *   - that holds for the USB console (echo on) and for the TCP console
 *     (echoOn 0, which is still `> -1`, so it prints the prompt too);
 *   - line_done runs once per line, whatever the line did and however it ended
 *     (CRLF, LF, empty line);
 *   - nothing is printed after line_done.
 *
 * Also here, on the same harness: Backspace in the middle of a line removes
 * one character and keeps the rest.
 *
 * `check_1265_microrl.py` compiles this against microrl.c and then against each
 * MUTANT of it and requires the named case to go red.
 * ========================================================================== */
#include "test_framework.h"

#include <stdio.h>
#include <string.h>

#include "microrl.h"

static char gLog[4096];
static int gDone;          /* line_done calls this scenario                 */
static int gExecs;
static int gPromptBeforeDone;   /* was the prompt already printed at line_done */
static int gPrintedAfterDone;   /* bytes printed after line_done               */
static int gSawDone;
static char gLastExec[64];      /* the line the last execute ran (fw#1411) */

static const char *prompt_after_exec(void);

static void log_add(const char *s) {
    size_t n = strlen(gLog);
    snprintf(gLog + n, sizeof gLog - n, "%s", s);
}

static void print_cb(microrl_t *c, size_t len, const char *data) {
    (void) c;
    char buf[256];
    size_t n = len < sizeof buf - 1 ? len : sizeof buf - 1;
    memcpy(buf, data, n);
    buf[n] = '\0';
    if (gSawDone) {
        gPrintedAfterDone++;
    }
    log_add(buf);
}

static int exec_cb(microrl_t *c, size_t len, const char *data) {
    (void) c;
    size_t n = len < sizeof gLastExec - 1 ? len : sizeof gLastExec - 1;
    memcpy(gLastExec, data, n);
    gLastExec[n] = '\0';
    gLastExec[strcspn(gLastExec, "\r\n")] = '\0';   /* microrl appends ENDL */
    gExecs++;
    log_add("<EXEC>");
    return 1;
}

static void done_cb(microrl_t *c) {
    (void) c;
    gDone++;
    gSawDone = 1;
    gPromptBeforeDone = prompt_after_exec() != NULL;
    log_add("<DONE>");
}

static microrl_t gRl;

static void start(int echoOn, int withDone) {
    memset(gLog, 0, sizeof gLog);
    gDone = gExecs = gPromptBeforeDone = gPrintedAfterDone = gSawDone = 0;
    gLastExec[0] = '\0';
    memset(&gRl, 0, sizeof gRl);
    /* a stale callback in a reused struct: microrl_init must clear it */
    gRl.line_done = (MicrorlLineDoneFxn) done_cb;
    microrl_init(&gRl, print_cb);
    microrl_set_echo(&gRl, echoOn);
    microrl_set_execute_callback(&gRl, exec_cb);
    if (withDone) {
        microrl_set_line_done_callback(&gRl, done_cb);
    }
}

static void feed(const char *s) {
    while (*s) {
        microrl_insert_char(&gRl, (unsigned char) *s++);
    }
}

static const char *at(const char *needle) { return strstr(gLog, needle); }

/* The prompt microrl prints is also re-drawn with every typed character (the
 * echo), so "a prompt appears somewhere before <EXEC>" proves nothing. The
 * one that matters is the one printed by microrl_clear AFTER execute returned. */
static const char *prompt_after_exec(void) {
    const char *e = at("<EXEC>");
    return e == NULL ? NULL : strstr(e, "DAQIFI> ");
}

/* execute, THEN the prompt, THEN line_done -- the order the fix needs */
static void expect_exec_prompt_done_in_order(void) {
    const char *e = at("<EXEC>");
    const char *p = prompt_after_exec();
    const char *d = at("<DONE>");
    ASSERT_TRUE(e != NULL);
    ASSERT_TRUE(p != NULL);     /* a prompt printed after execute returned */
    ASSERT_TRUE(d != NULL);
    ASSERT_TRUE(e < p);
    ASSERT_TRUE(p < d);         /* ...and line_done after it */
    ASSERT_EQ(gPromptBeforeDone, 1);
    ASSERT_EQ(gPrintedAfterDone, 0);    /* the callback is the LAST thing a line does */
}

TEST(line_done_runs_after_execute_and_after_the_prompt_usb_console) {
    start(1 /* echo on, as UsbCdc.c sets */, 1);
    feed("*IDN?\r\n");
    ASSERT_EQ(gExecs, 1);
    ASSERT_EQ(gDone, 1);
    expect_exec_prompt_done_in_order();
}

/* wifi_tcp_server.c sets echoOn 0 ("0 = echo ON, only -1 disables"), and the
 * prompt gate is `echoOn > -1`: the TCP console prints the prompt as well, so
 * its release point is the same one. */
TEST(line_done_runs_after_execute_and_after_the_prompt_tcp_console) {
    start(0 /* as wifi_tcp_server.c sets */, 1);
    feed("*IDN?\n");
    ASSERT_EQ(gExecs, 1);
    ASSERT_EQ(gDone, 1);
    expect_exec_prompt_done_in_order();
}

TEST(a_compound_line_is_one_execute_one_prompt_one_line_done) {
    start(1, 1);
    feed("*IDN?;:SYST:STOR:SD:GET \"f.bin\",7\r\n");
    ASSERT_EQ(gExecs, 1);               /* libscpi splits the line, not microrl */
    ASSERT_EQ(gDone, 1);
    expect_exec_prompt_done_in_order();
}

TEST(line_done_runs_exactly_once_per_line) {
    start(1, 1);
    feed("A\r\n");
    feed("B\n");
    ASSERT_EQ(gExecs, 2);
    ASSERT_EQ(gDone, 2);
}

TEST(no_line_done_before_the_line_is_complete) {
    start(1, 1);
    feed("*IDN?");                      /* typed, not entered */
    ASSERT_EQ(gDone, 0);
    ASSERT_EQ(gExecs, 0);
}

TEST(line_done_still_runs_when_echo_is_off_and_the_prompt_is_not_printed) {
    start(-1, 1);
    feed("*IDN?\r\n");
    ASSERT_EQ(gExecs, 1);
    ASSERT_EQ(gDone, 1);
    ASSERT_TRUE(at("DAQIFI> ") == NULL);    /* echoOn -1 is the documented off switch */
}

TEST(a_console_with_no_line_done_callback_behaves_as_before) {
    start(1, 0);
    feed("*IDN?\r\n");
    ASSERT_EQ(gExecs, 1);
    ASSERT_EQ(gDone, 0);
    ASSERT_TRUE(at("DAQIFI> ") != NULL);
}

/* fw#1411: microrl_clear_history forgets the history, and only the history.
 * The control first: without a clear, up-arrow + CR re-runs the last line
 * (so the clear case below is not vacuous). */
TEST(up_arrow_recalls_the_previous_line) {
    start(0, 0);
    feed("*IDN?\r");
    feed("\x1b[A\r");
    ASSERT_EQ(gExecs, 2);
    ASSERT_TRUE(strcmp(gLastExec, "*IDN?") == 0);
}

TEST(a_cleared_history_recalls_nothing) {
    start(0, 0);
    feed("*IDN?\r");
    microrl_clear_history(&gRl);
    feed("\x1b[A\r");
    ASSERT_EQ(gExecs, 2);                    /* microrl executes every line */
    ASSERT_TRUE(strcmp(gLastExec, "") == 0); /* ...and this one is empty */
}

/* the terminal is left where it was: after a clear, the next typed character
 * echoes exactly as it would have without one (no prompt reprint) */
TEST(clearing_the_history_leaves_the_echo_byte_identical) {
    char without[256], with[256];
    start(0, 0);
    feed("*IDN?\r");
    memset(gLog, 0, sizeof gLog);
    feed("*E");
    snprintf(without, sizeof without, "%s", gLog);
    start(0, 0);
    feed("*IDN?\r");
    microrl_clear_history(&gRl);
    memset(gLog, 0, sizeof gLog);
    feed("*E");
    snprintf(with, sizeof with, "%s", gLog);
    ASSERT_TRUE(strcmp(with, without) == 0);
    ASSERT_TRUE(strcmp(with, "*E") == 0);
}

/* Backspace removes the character before the cursor, wherever the cursor is;
 * what stands after it moves up by one. */
static void expect_line(const char *keys, const char *line) {
    start(1, 0);
    feed(keys);
    feed("\r");
    if (strcmp(gLastExec, line) != 0) {
        printf("    executed \"%s\", expected \"%s\"\n", gLastExec, line);
    }
    ASSERT_TRUE(strcmp(gLastExec, line) == 0);
}
#define LEFT "\x1b[D"
TEST(backspace_in_the_middle_of_a_line_keeps_the_rest) {
    expect_line("abcdef" LEFT LEFT LEFT "\b", "abdef");
    expect_line("abcdef" LEFT LEFT LEFT "\x7f" "\x7f", "adef");
    expect_line("abcdef" LEFT LEFT LEFT LEFT LEFT "\b", "bcdef");
    expect_line("SYST:STR:STARTT 1000" LEFT LEFT LEFT LEFT LEFT "\b", "SYST:STR:START 1000");
    expect_line("abXdef" LEFT LEFT LEFT "\b" "c", "abcdef");
}
TEST(backspace_at_the_ends_of_a_line) {
    expect_line("abc\b", "ab");
    expect_line("abc" LEFT "\b", "ac");
    expect_line("abc" LEFT LEFT LEFT "\b", "abc");
}

int main(void) {
    RUN(line_done_runs_after_execute_and_after_the_prompt_usb_console);
    RUN(line_done_runs_after_execute_and_after_the_prompt_tcp_console);
    RUN(a_compound_line_is_one_execute_one_prompt_one_line_done);
    RUN(line_done_runs_exactly_once_per_line);
    RUN(no_line_done_before_the_line_is_complete);
    RUN(line_done_still_runs_when_echo_is_off_and_the_prompt_is_not_printed);
    RUN(a_console_with_no_line_done_callback_behaves_as_before);
    RUN(up_arrow_recalls_the_previous_line);
    RUN(a_cleared_history_recalls_nothing);
    RUN(clearing_the_history_leaves_the_echo_byte_identical);
    RUN(backspace_in_the_middle_of_a_line_keeps_the_rest);
    RUN(backspace_at_the_ends_of_a_line);
    return TEST_SUMMARY();
}
