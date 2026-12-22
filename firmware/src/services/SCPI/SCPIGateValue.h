/*
 * #1353: the mid-stream command gate's table tags, and the one decision it
 * makes from a command's VALUE rather than its row.
 *
 * Kept free of libscpi and FreeRTOS types so tests/host can compile the real
 * decision (test_1353_standby_value.c) rather than a copy of it. Used by
 * SCPI_DispatchEnter / SCPI_DispatchExit in SCPIInterface.c.
 */
#ifndef SCPI_GATE_VALUE_H
#define SCPI_GATE_VALUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Command-table tags, set in each row's `.tag` field.
 *
 * A row with NO tag is refused with -221 "Settings conflict" while a session
 * is live in any phase (armed, running, starting, stopping), and has no
 * effect. That is the default on purpose: a command added to the table
 * without thinking about streaming is refused mid-stream, never silently
 * allowed.
 *
 * SCPI_TAG_STREAM_OK: allowed during a session. Reserved for queries whose
 *   callbacks touch no shared bus, heap or task walk; the stop commands; the
 *   output writes the operator allowed (DIO state/direction, PWM, DAC
 *   level/update, and their queries); the live-measurement clears
 *   (STATS:CLEar, THREshold:CLEar, DIO:COUNter:CLEar); and the client
 *   session setting SYSTem:ECHO, which a client sends on connect to a board
 *   that may still be recording. Only a plain -1 passes: SCPI_SetEcho gates
 *   every other program data itself (SCPI_GateProgramDataIsMinusOne below),
 *   as if the row were untagged. SYSTem:SYSInfoPB? is a STREAM_OK query that
 *   refuses itself on the transport carrying the stream (fw#1635).
 *   tools/lint/scpi_stream_gate.py pins which rows may carry it.
 * SCPI_TAG_SESSION: the commands that START a session (START and its alias,
 *   and the two benchmark launchers). They pass the gate because their own
 *   claims arbitrate them (Streaming_BeginSessionStart), and they are not
 *   counted as in flight, because the in-flight count exists to refuse them.
 * SCPI_TAG_STANDBY: SYSTem:POWer:STATe only. Passes mid-stream when its
 *   value is 0 (standby ends the session, like a stop); any other value is
 *   treated exactly as an untagged row. Value-checked, not the whole command.
 */
#define SCPI_TAG_STREAM_OK  0x1
#define SCPI_TAG_SESSION    0x2
#define SCPI_TAG_STANDBY    0x4

/*
 * #1401: the most parameters a row's callback can read, packed into the same
 * `.tag` above the gate bits as SCPI_MAXP(n) (stored as n + 1, so a row
 * without one, field 0, is unchecked). SCPI_DispatchEnter refuses a program
 * unit carrying more with -108 BEFORE the callback runs. Before this a setter
 * staged what it read, and libscpi raised -108 for the rest only afterwards
 * (parser.c, processCommand), so a refused command had already changed state.
 * tools/lint/scpi_param_bound.py pins every row's n to a static upper bound on
 * what its callback can read (one read call reads at most one parameter), so
 * a declared maximum never refuses a unit the callback could have accepted.
 * The gate reads only SCPI_GATE_TAG_BITS (SCPI_GatePassesUncounted below), so
 * a maximum can never be read as a gate tag; the assert keeps the two fields
 * apart.
 */
#define SCPI_GATE_TAG_BITS  (SCPI_TAG_STREAM_OK | SCPI_TAG_SESSION | SCPI_TAG_STANDBY)
#define SCPI_MAXP_SHIFT     8
#define SCPI_MAXP_FIELD     ((int32_t)0xF << SCPI_MAXP_SHIFT)
#define SCPI_MAXP_LIMIT     14
#define SCPI_MAXP(n)        ((int32_t)((n) + 1) << SCPI_MAXP_SHIFT)
_Static_assert((SCPI_GATE_TAG_BITS & SCPI_MAXP_FIELD) == 0,
               "the parameter maximum must not overlap a gate tag bit");
_Static_assert((SCPI_MAXP(SCPI_MAXP_LIMIT) & ~SCPI_MAXP_FIELD) == 0,
               "SCPI_MAXP_LIMIT must fit the maximum's field");

/*
 * True when a program unit must be refused for carrying more parameters than
 * its row declares. Queries and setters alike (operator ruling on #1401): an
 * over-long query is refused before it runs or replies, so it no longer gets
 * a reply ahead of its -108, and a query with a side effect (an I2C or SPI
 * transfer, an SD listing) no longer performs it. `count` is libscpi's own
 * count for the unit (parser_state.numberOfParameters): -1 when the data does
 * not lex, which is left to the callback exactly as before (libscpi then
 * hands it an empty list).
 */
static inline bool SCPI_ParamCountRefused(int32_t tag, int count) {
    const int32_t enc = (tag & SCPI_MAXP_FIELD) >> SCPI_MAXP_SHIFT;

    if ((enc == 0) || (count < 0)) {
        return false;
    }
    return count > (int)(enc - 1);
}

/*
 * True when a command's program data (the text after its header, as libscpi
 * hands it over: not NUL-terminated, `len` bytes) is exactly one decimal
 * zero: optional blanks, an optional '+', one or more '0', optional blanks.
 * Anything else is false, including "0.0", "-0", "#H0", "MIN", "0,1" and an
 * empty parameter -- the exemption is deliberately narrow, and a refused
 * spelling costs the client a -221, never a mid-stream power transition.
 */
static inline bool SCPI_GateProgramDataIsZero(const char *data, size_t len) {
    size_t i = 0u;
    bool digit = false;

    if (data == NULL) {
        return false;
    }
    while ((i < len) && ((data[i] == ' ') || (data[i] == '\t') ||
                         (data[i] == '\r') || (data[i] == '\n'))) {
        i++;
    }
    if ((i < len) && (data[i] == '+')) {
        i++;
    }
    while ((i < len) && (data[i] == '0')) {
        i++;
        digit = true;
    }
    while ((i < len) && ((data[i] == ' ') || (data[i] == '\t') ||
                         (data[i] == '\r') || (data[i] == '\n'))) {
        i++;
    }
    return digit && (i == len);
}

/*
 * fw#1635: true when the program data is exactly a decimal minus one --
 * optional blanks, '-', one or more '0' then a '1', or just '1', optional
 * blanks: "-1", " -1 ", "-01". Anything else is false, including "+-1",
 * "-1.0", "-1,0", "#H-1" and an empty parameter. SCPI_SetEcho lets only this
 * through mid-session ungated, the same narrow shape as
 * SCPI_GateProgramDataIsZero.
 */
static inline bool SCPI_GateProgramDataIsMinusOne(const char *data, size_t len) {
    size_t i = 0u;

    if (data == NULL) {
        return false;
    }
    while ((i < len) && ((data[i] == ' ') || (data[i] == '\t') ||
                         (data[i] == '\r') || (data[i] == '\n'))) {
        i++;
    }
    if ((i >= len) || (data[i] != '-')) {
        return false;
    }
    i++;
    while ((i < len) && (data[i] == '0')) {
        i++;
    }
    if ((i >= len) || (data[i] != '1')) {
        return false;
    }
    i++;
    while ((i < len) && ((data[i] == ' ') || (data[i] == '\t') ||
                         (data[i] == '\r') || (data[i] == '\n'))) {
        i++;
    }
    return i == len;
}

/*
 * True when the gate passes this dispatch WITHOUT counting it in flight:
 * a STREAM_OK or SESSION row, or a STANDBY row whose value is zero.
 * SCPI_DispatchEnter and SCPI_DispatchExit both call this with the same
 * arguments (the program data is unchanged by the callback: libscpi only
 * advances its read position), so Exit lowers the count exactly when Enter
 * raised it.
 */
static inline bool SCPI_GatePassesUncounted(int32_t tag, const char *data,
                                            size_t len) {
    if ((tag & (SCPI_TAG_STREAM_OK | SCPI_TAG_SESSION)) != 0) {
        return true;
    }
    return ((tag & SCPI_TAG_STANDBY) != 0) &&
           SCPI_GateProgramDataIsZero(data, len);
}

#endif /* SCPI_GATE_VALUE_H */
