/* #1480: Util/LogChunk.h splits a refusal reason into LOG_E-sized pieces.
 *
 * Several sd_card_manager_WriteRefuseText() reasons run to ~200 bytes against
 * Logger's 125-byte ceiling, and the remedy is at the end, so one LOG_E line
 * would truncate exactly the useful part. The properties below are what
 * sd_card_manager_LogWriteRefusal() relies on: every piece fits, the loop
 * always advances, splits fall on spaces when there is one, and the pieces
 * re-joined with single spaces give back the text. */
#include <stdio.h>
#include <string.h>
#include "test_framework.h"
#include "LogChunk.h"

#define PIECE 84u

/* Split `text`, check every piece, and re-join with single spaces into `out`.
 * Returns the number of pieces. */
static unsigned split_join(const char* text, size_t max, char* out, size_t outLen,
                           int* badPiece) {
    unsigned n = 0u;
    size_t o = 0u;
    const char* s = LogChunk_Skip(text);
    *badPiece = 0;
    out[0] = '\0';
    while (*s != '\0') {
        size_t k = LogChunk_Next(s, max);
        if (k == 0u || k > max) { *badPiece = 1; break; }
        if (n > 0u && o + 1u < outLen) { out[o++] = ' '; }
        if (o + k < outLen) { memcpy(out + o, s, k); o += k; out[o] = '\0'; }
        n++;
        s = LogChunk_Skip(s + k);
        if (n > 1000u) { *badPiece = 1; break; }   /* no-progress guard */
    }
    return n;
}

TEST(short_text_is_one_piece) {
    char out[256]; int bad;
    unsigned n = split_join("the target file already exists", PIECE, out, sizeof out, &bad);
    ASSERT_FALSE(bad);
    ASSERT_EQ(n, 1u);
    ASSERT_TRUE(strcmp(out, "the target file already exists") == 0);
}

TEST(empty_and_all_spaces_give_no_pieces) {
    char out[16]; int bad;
    ASSERT_EQ(split_join("", PIECE, out, sizeof out, &bad), 0u);
    ASSERT_FALSE(bad);
    ASSERT_EQ(split_join("     ", PIECE, out, sizeof out, &bad), 0u);
    ASSERT_FALSE(bad);
}

/* The names-exhausted reason as it reads on main (148 bytes): the remedy is
 * the tail, which a single 125-byte line loses. */
static const char* const EXHAUSTED =
    "every default logging name (default.bin and its numbered successors) is "
    "taken - name the log with SYSTem:STORage:SD:FILE, or delete old default logs";

TEST(long_reason_splits_on_spaces_and_keeps_the_remedy) {
    char out[512]; int bad;
    unsigned n = split_join(EXHAUSTED, PIECE, out, sizeof out, &bad);
    ASSERT_FALSE(bad);
    ASSERT_EQ(n, 2u);
    ASSERT_TRUE(strcmp(out, EXHAUSTED) == 0);
    /* every split fell on a space: no piece ends mid-word */
    const char* s = EXHAUSTED;
    size_t k = LogChunk_Next(s, PIECE);
    ASSERT_TRUE(s[k] == ' ');
    ASSERT_TRUE(strstr(out, "delete old default logs") != NULL);
}

TEST(longest_reason_fits_in_three_pieces) {
    /* ~198 bytes, the size of the longest reason on main (NAME_NOT_ASCII) */
    const char* t =
        "the configured directory or logging name contains non-ASCII bytes - "
        "FatFs folds case by code page and can store a pure-ASCII 8.3 alias for "
        "such a name, which a later session may ask for by that name";
    char out[512]; int bad;
    unsigned n = split_join(t, PIECE, out, sizeof out, &bad);
    ASSERT_FALSE(bad);
    ASSERT_TRUE(n >= 3u && n <= 4u);
    ASSERT_TRUE(strcmp(out, t) == 0);
}

TEST(no_space_run_is_hard_cut_at_max) {
    char t[300];
    memset(t, 'x', 200); t[200] = '\0';
    ASSERT_EQ(LogChunk_Next(t, PIECE), PIECE);
    char out[512]; int bad;
    unsigned n = split_join(t, PIECE, out, sizeof out, &bad);
    ASSERT_FALSE(bad);
    ASSERT_EQ(n, 3u);                 /* 84 + 84 + 32 */
}

TEST(space_exactly_after_max_is_a_clean_split) {
    char t[200];
    memset(t, 'a', PIECE); t[PIECE] = ' '; strcpy(t + PIECE + 1, "tail");
    ASSERT_EQ(LogChunk_Next(t, PIECE), PIECE);
    char out[256]; int bad;
    ASSERT_EQ(split_join(t, PIECE, out, sizeof out, &bad), 2u);
    ASSERT_FALSE(bad);
    ASSERT_TRUE(strcmp(out, t) == 0);
}

TEST(space_at_max_beats_an_earlier_space) {
    /* a space inside AND one exactly at max: the piece is the full max, not
     * cut back to the inner space (which would waste a line). */
    char t[200];
    memset(t, 'c', PIECE); t[10] = ' '; t[PIECE] = ' '; strcpy(t + PIECE + 1, "end");
    ASSERT_EQ(LogChunk_Next(t, PIECE), PIECE);
}

TEST(text_of_exactly_max_is_one_piece) {
    char t[200];
    memset(t, 'b', PIECE); t[PIECE] = '\0';
    ASSERT_EQ(LogChunk_Next(t, PIECE), PIECE);
    char out[256]; int bad;
    ASSERT_EQ(split_join(t, PIECE, out, sizeof out, &bad), 1u);
}

TEST(every_max_from_1_always_advances_and_fits) {
    char out[1024]; int bad;
    for (size_t m = 1u; m <= 130u; ++m) {
        unsigned n = split_join(EXHAUSTED, m, out, sizeof out, &bad);
        ASSERT_FALSE(bad);
        ASSERT_TRUE(n >= 1u);
    }
}

int main(void) {
    RUN(short_text_is_one_piece);
    RUN(empty_and_all_spaces_give_no_pieces);
    RUN(long_reason_splits_on_spaces_and_keeps_the_remedy);
    RUN(longest_reason_fits_in_three_pieces);
    RUN(no_space_run_is_hard_cut_at_max);
    RUN(space_exactly_after_max_is_a_clean_split);
    RUN(space_at_max_beats_an_earlier_space);
    RUN(text_of_exactly_max_is_one_piece);
    RUN(every_max_from_1_always_advances_and_fits);
    return TEST_SUMMARY();
}
