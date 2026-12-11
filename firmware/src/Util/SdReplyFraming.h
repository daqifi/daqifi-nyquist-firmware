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
 * reads it whole. 0 = nothing accepted since the last reset.
 *
 * BUSY (#1399 audit r1): an atomic store does not make "the transport accepted
 * the bytes" and "the word says so" one step. The SD task (priority 5) can be
 * preempted between the two by the USB task (priority 7), whose timeout would
 * then read the word from BEFORE the bytes it just queued -- e.g. a closed
 * line, with "\r\n__END_OF_LIST__ OK" already in the ring, so the error is
 * glued onto the marker. So the writer sets BUSY before each write call and
 * clears it in the same store that publishes the result, and the reader waits
 * until BUSY is clear.
 *
 * GENERATION (#1399 audit r2): while the reader sleeps out BUSY, the SD task
 * can finish this listing and a second listing (from the other transport) can
 * arm and reset the word before the reader wakes. So the upper bits carry the
 * listing's generation, the reset keeps the word it replaces, and the reader
 * picks whichever of the two carries its own generation.
 *
 * CLOSED (#1399 audit r3): a timeout does not cancel the listing, and a
 * snapshot is only final if nothing of the listing follows it -- a byte queued
 * between the snapshot and the error would be framed against a stale state.
 * So the timeout first CLOSES its generation (a separate word, set only by the
 * reader and cleared by the next reset), and the writer checks it after setting BUSY, before each write:
 *   writer: BUSY on -> closed? (stop) : write -> publish, BUSY off
 *   reader: close -> wait while BUSY -> snapshot
 * Single core: if the writer's check ran before the close, its BUSY was
 * already on and the reader waits for that attempt's publish; if after, the
 * writer stops. Either way no byte of the listing follows the snapshot.
 *
 * UNSETTLED (#1399 audit r4): the wait is bounded, and a TCP attempt can sleep
 * inside the WINC driver past it. Then the attempt's outcome is unknown, and
 * the reader answers "delivered, line open": the error starts on its own line
 * whatever the attempt accepted, at worst after one blank line. Never the last
 * published flags, which may say "closed" while the attempt leaves an entry
 * half-written. */
#define SD_REPLY_FRAMING_DELIVERED  0x1u
#define SD_REPLY_FRAMING_LINE_OPEN  0x2u
#define SD_REPLY_FRAMING_BUSY       0x4u
#define SD_REPLY_FRAMING_FLAGS      0xFFu
#define SD_REPLY_FRAMING_GEN_SHIFT  8u

static inline uint32_t SdReplyFraming_Gen(uint32_t word) {
    return word >> SD_REPLY_FRAMING_GEN_SHIFT;
}

/* The closed-word value for generation `gen`. Bit 0 marks it valid, so the
 * zero-initialised word closes nothing. */
static inline uint32_t SdReplyFraming_ClosedWord(uint32_t gen) {
    return (gen << SD_REPLY_FRAMING_GEN_SHIFT) | 1u;
}

/* True if the listing the current word belongs to has been closed. */
static inline bool SdReplyFraming_IsClosed(uint32_t closed, uint32_t cur) {
    return closed == SdReplyFraming_ClosedWord(SdReplyFraming_Gen(cur));
}

/* The generation the next listing gets, given the current word. It wraps: a
 * generation has to differ from the previous two, and the reset clears the
 * closed word so a close cannot survive a full wrap (#1399 audit r5). */
static inline uint32_t SdReplyFraming_NextGen(uint32_t word) {
    return (SdReplyFraming_Gen(word) + 1u)
           & (0xFFFFFFFFu >> SD_REPLY_FRAMING_GEN_SHIFT);
}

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

/* The word to publish after one write attempt, given the word before it
 * (BUSY set) and how many bytes the transport accepted. Accepted bytes decide
 * the line state; a refused attempt leaves the previous state. BUSY is clear
 * either way: this is the store that ends the attempt. */
static inline uint32_t SdReplyFraming_AfterAttempt(uint32_t before,
                                                   const char *chunk,
                                                   size_t accepted) {
    if (accepted == 0u) {
        return before & ~SD_REPLY_FRAMING_BUSY;
    }
    return (before & ~SD_REPLY_FRAMING_FLAGS)
           | SdReplyFraming_AfterAccept(chunk, accepted);
}

/* The reader's choice, given the current word and the one the last reset
 * replaced (read in that order: the reset stores `prev` before `cur`).
 * Returns false while this listing's own word has an attempt in flight.
 * Otherwise sets *flags from whichever word carries `gen`, or to 0 if neither
 * does (two newer listings since: nothing is known, so frame as if nothing
 * was delivered, the pre-#1399 behaviour). */
static inline bool SdReplyFraming_Settled(uint32_t cur, uint32_t prev,
                                          uint32_t gen, uint32_t *flags) {
    if (SdReplyFraming_Gen(cur) == gen) {
        if ((cur & SD_REPLY_FRAMING_BUSY) != 0u) {
            return false;
        }
        *flags = cur & SD_REPLY_FRAMING_FLAGS;
        return true;
    }
    *flags = (SdReplyFraming_Gen(prev) == gen)
             ? (prev & SD_REPLY_FRAMING_FLAGS & ~SD_REPLY_FRAMING_BUSY)
             : 0u;
    return true;
}

/* The reader's answer once its wait is over: the settled flags if there are
 * any, else (this listing's attempt still in flight) "delivered, open". */
static inline uint32_t SdReplyFraming_Unsettled(uint32_t cur, uint32_t prev,
                                                uint32_t gen) {
    uint32_t flags = 0u;
    if (SdReplyFraming_Settled(cur, prev, gen, &flags)) {
        return flags;
    }
    return SD_REPLY_FRAMING_DELIVERED | SD_REPLY_FRAMING_LINE_OPEN;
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
