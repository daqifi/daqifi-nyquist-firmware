/**
 * @file LogChunk.h
 * @brief Split a long diagnostic text into LOG_E-sized pieces at word
 *        boundaries (#1480).
 *
 * Logger truncates a formatted message at 125 bytes with no error and no
 * marker (Util/Logger.c), and a remedy is written last, so a single LOG_E of a
 * long text loses exactly the part that tells the user what to do. Several
 * sd_card_manager_WriteRefuseText() reasons are 140-200 bytes on their own.
 *
 * Pure, header-only, no RTOS dependency: compiled by tests/host directly.
 *
 * Usage:
 *     s = LogChunk_Skip(text);
 *     while (*s) { size_t k = LogChunk_Next(s, MAX); emit(s, k); s = LogChunk_Skip(s + k); }
 */
#ifndef LOG_CHUNK_H
#define LOG_CHUNK_H

#include <stddef.h>

/** Skip the spaces a split leaves at the start of the next piece. */
static inline const char* LogChunk_Skip(const char* s) {
    while (*s == ' ') {
        s++;
    }
    return s;
}

/**
 * Length of the next piece of `s`, at most `max` bytes (`max` >= 1).
 *
 * - the rest of `s` when it fits;
 * - otherwise up to (not including) the last space inside the first `max`
 *   bytes, or exactly `max` when the byte after them is a space;
 * - a hard cut at `max` when the first `max` bytes hold no space.
 *
 * Never returns 0 for a non-empty `s` that does not start with a space (call
 * LogChunk_Skip first), so a caller's loop always advances.
 */
static inline size_t LogChunk_Next(const char* s, size_t max) {
    size_t n = 0u;
    size_t lastSpace = 0u;
    while ((n < max) && (s[n] != '\0')) {
        if (s[n] == ' ') {
            lastSpace = n;
        }
        n++;
    }
    if ((s[n] == '\0') || (s[n] == ' ')) {
        return n;
    }
    return (lastSpace != 0u) ? lastSpace : max;
}

#endif /* LOG_CHUNK_H */
