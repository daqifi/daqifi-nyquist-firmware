/*
 * SdReplyFraming.h -- #1399: the line state of an SD:LISt? listing that went
 * out past the SCPI write funnel, so a timeout can frame its error correctly.
 *
 * A listing's bytes are written by sd_card_manager_DataReadyCB()
 * (app_freertos.c) straight into the USB/TCP ring, not through
 * context->interface->write(), so SCPI_TrackLineOpen() (SCPIInterface.c)
 * never sees them and context->line_open does not follow them. On success
 * SCPI_StorageSDListDir() reconciles by hand: every listing ends in an
 * SD_LIST_END_* marker with no line ending, so the line is open.
 *
 * The timeout branch could not do that, because it could not tell how much
 * of the listing reached the wire. Before this, it left line_open as the
 * previous unit left it (#1115 round 2). That was right when nothing had been
 * delivered, but wrong when the listing stalled mid-entry: the error text was
 * then glued onto the half-written line.
 *
 * The callback now records, per accepted write, a two-bit word: whether any
 * byte of this reply was accepted, and whether the last accepted byte left
 * the line open (was not LF). The rule is SCPI_TrackLineOpen()'s own, so the
 * timeout reconciles exactly as the funnel would have.
 *
 * Pure and header-only so tests/host compiles the code the device runs.
 */
#ifndef SD_REPLY_FRAMING_H
#define SD_REPLY_FRAMING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One word, so the SD task (the only writer) publishes it with a single
 * aligned 32-bit store, which is atomic on the PIC32MZ, and the SCPI task
 * reads it whole. 0 = nothing accepted since the last reset. */
#define SD_REPLY_FRAMING_DELIVERED  0x1u
#define SD_REPLY_FRAMING_LINE_OPEN  0x2u

/* The word after the transport accepted `accepted` bytes of `chunk`. The
 * caller passes only the accepted prefix: a short write's tail never reached
 * the wire, so its last byte is not the one that decides the line. */
static inline uint32_t SdReplyFraming_AfterAccept(const char *chunk,
                                                  size_t accepted) {
    if (chunk == NULL || accepted == 0u) {
        return 0u;
    }
    return SD_REPLY_FRAMING_DELIVERED
           | ((chunk[accepted - 1u] != '\n') ? SD_REPLY_FRAMING_LINE_OPEN : 0u);
}

/* Reconcile the SCPI line state after a listing timed out, given the word
 * recorded for it. Nothing delivered: leave all three as they are (the
 * previous unit's state is still the truth, #1115 round 2). Something
 * delivered: the same update SCPI_TransportWrite() makes for any write that
 * reaches the wire -- this unit wrote payload, the message has payload, and
 * the line is open unless the last accepted byte was LF. */
static inline void SdReplyFraming_ReconcileTimeout(uint32_t word,
                                                   bool *lineOpen,
                                                   bool *unitOutput,
                                                   bool *msgPayload) {
    if ((word & SD_REPLY_FRAMING_DELIVERED) == 0u) {
        return;
    }
    *lineOpen = ((word & SD_REPLY_FRAMING_LINE_OPEN) != 0u);
    *unitOutput = true;
    *msgPayload = true;
}

#endif /* SD_REPLY_FRAMING_H */
