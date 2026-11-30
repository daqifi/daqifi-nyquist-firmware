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
 *   level/update, and their queries); and the live-measurement clears
 *   (STATS:CLEar, THREshold:CLEar, DIO:COUNter:CLEar).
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
