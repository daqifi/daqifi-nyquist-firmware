/*
 * #1386: the file operand SD:GET, SD:CRC and SD:DELete accept.
 *
 * Compiles the REAL Util/SdOperand.h -- SdOperand_ShapeOk, the path rules
 * (SdOperand_ValidatePath, moved there from SCPIStorageSD.c) and
 * SdOperand_Accept, the two in the order the three sites run them. The wiring
 * into those sites and into the manager is pinned by
 * check_1386_operand_wiring.py, which runs in this binary's recipe.
 *
 * Two properties are pinned:
 *   1. Every name the device itself writes is accepted: a split part of the
 *      longest SD:FILE name, in the configured directory and in every bucket.
 *   2. Past the old 40-character limit NOTHING ELSE is: the widening reaches
 *      exactly "<leaf>" and "P###/<leaf>" (bucket 1..64), so SD:DELete cannot
 *      name anything new -- no "..", no leading '/', no second level, no
 *      backslash, no empty leaf, no bucket the device never makes.
 */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include "test_framework.h"
#include "SdOperand.h"

static bool acc(const char *s) { return SdOperand_Accept(s, strlen(s)); }
static bool shape(const char *s) { return SdOperand_ShapeOk(s, strlen(s)); }

/* A 40-char SD:FILE name, as in the #1386 report. */
#define NAME40 "c1361pad_20261206_001201_xxxxxxxxxxx.csv"
#define BASE36 "c1361pad_20261206_001201_xxxxxxxxxxx"

/* fill `out` with `n` copies of 'a' after `prefix`, then `suffix` */
static const char *mk(char *out, const char *prefix, size_t n, const char *suffix)
{
    size_t p = strlen(prefix);
    memcpy(out, prefix, p);
    memset(out + p, 'a', n);
    strcpy(out + p + n, suffix);
    return out;
}

TEST(constants_are_the_derivation)
{
    ASSERT_EQ(strlen(NAME40), 40U);
    ASSERT_EQ(SD_OPERAND_LEGACY_MAX, 40U);
    ASSERT_EQ(SD_OPERAND_LEAF_MAX, 40U + strlen("-9999"));
    ASSERT_EQ(SD_OPERAND_BUCKET_SEG_LEN, strlen("P064/"));
    ASSERT_EQ(SD_OPERAND_MAX, 50U);
}

/* ---- 1. every name the device writes is accepted ------------------------- */

TEST(device_written_names_are_accepted)
{
    char b[96];
    ASSERT_TRUE(acc(NAME40));                                   /* the file itself */
    ASSERT_TRUE(acc(BASE36 "-1.csv"));                          /* 42, unbucketed part */
    ASSERT_TRUE(acc(BASE36 "-9999.csv"));                       /* 45, the last part */
    ASSERT_TRUE(acc("P004/" BASE36 "-1.csv"));                  /* the report's row, 47 */
    ASSERT_TRUE(acc("P064/" BASE36 "-9999.csv"));               /* 50, the worst case */
    ASSERT_TRUE(acc("P001/" NAME40));                           /* part 0 in a bucket */
    /* every bucket, every part-number width, for the longest name */
    for (unsigned bk = 1U; bk <= 64U; bk++) {
        static const char *const parts[] = { "", "-1", "-99", "-999", "-9999" };
        for (size_t i = 0; i < 5; i++) {
            snprintf(b, sizeof b, "P%03u/%s%s.csv", bk, BASE36, parts[i]);
            ASSERT_TRUE(acc(b));
            snprintf(b, sizeof b, "%s%s.csv", BASE36, parts[i]);
            ASSERT_TRUE(acc(b));
        }
    }
}

TEST(up_to_40_the_rules_are_unchanged)
{
    char b[96];
    /* anything the old code accepted at <= 40 still passes the shape test */
    ASSERT_TRUE(acc("x.csv"));
    ASSERT_TRUE(acc("sub/x.csv"));                 /* a subdirectory, as before */
    ASSERT_TRUE(acc("a/b/c/d.csv"));               /* deeper, as before */
    ASSERT_TRUE(acc("P999/x.csv"));                /* not a bucket shape: <=40 is legacy */
    ASSERT_TRUE(acc(mk(b, "", 40U, "")));
    /* and what it refused it still refuses (the path rules) */
    ASSERT_FALSE(acc("../x.csv"));
    ASSERT_FALSE(acc("/x.csv"));
    ASSERT_FALSE(acc("a\\b.csv"));
    ASSERT_FALSE(acc("P004/"));                    /* empty leaf: a trailing '/' */
    ASSERT_FALSE(acc(""));
    ASSERT_FALSE(acc("x.csv."));
}

/* ---- 2. past 40, nothing but the device's shapes ---------------------------
 * Each refused row is longer than 40, so it exercises the WIDENED band -- a
 * row under 40 would be refused by the old rule and prove nothing new. */

TEST(widened_band_refuses_traversal)
{
    char b[96];
    ASSERT_FALSE(shape(mk(b, "../", 38U, "")));               /* 41 */
    ASSERT_FALSE(acc(b));
    ASSERT_FALSE(shape(mk(b, "P004/../", 36U, "")));          /* .. after a bucket */
    ASSERT_FALSE(acc(b));
}

TEST(widened_band_refuses_a_leading_slash)
{
    char b[96];
    ASSERT_FALSE(shape(mk(b, "/", 41U, "")));
    ASSERT_FALSE(shape(mk(b, "/P004/", 40U, "")));
    ASSERT_FALSE(acc(b));
}

TEST(widened_band_refuses_a_second_slash)
{
    char b[96];
    ASSERT_FALSE(shape(mk(b, "P004/sub/", 36U, "")));         /* 45 */
    ASSERT_FALSE(shape(mk(b, "P004/", 36U, "/")));            /* trailing second */
    ASSERT_FALSE(shape(mk(b, "sub/", 40U, "")));              /* not a bucket */
    ASSERT_FALSE(shape(mk(b, "DAQiFi/", 36U, "")));           /* another folder */
    ASSERT_FALSE(acc(b));
}

TEST(widened_band_refuses_a_backslash)
{
    char b[96];
    ASSERT_FALSE(shape(mk(b, "a\\", 40U, "")));               /* in a plain leaf */
    ASSERT_FALSE(shape(mk(b, "P004\\", 40U, "")));            /* as the separator */
    ASSERT_FALSE(shape(mk(b, "P004/a\\", 38U, "")));          /* in a bucketed leaf */
    ASSERT_FALSE(acc(b));
}

TEST(empty_leaf_is_refused)
{
    /* Past 40 a bucketed leaf is at least 36 chars, so an empty one can only
     * be short -- the path rules refuse it (above). ShapeOk refuses it at any
     * length it can be handed, too. */
    ASSERT_FALSE(SdOperand_ShapeOk("P004/", 5U) && SdOperand_ValidatePath("P004/", 5U, true));
    ASSERT_FALSE(SdOperand_ShapeOk("x", 0U));
    ASSERT_FALSE(SdOperand_ShapeOk(NULL, 3U));
}

TEST(widened_band_refuses_a_bucket_out_of_range)
{
    char b[96];
    ASSERT_FALSE(shape(mk(b, "P000/", 40U, "")));
    ASSERT_FALSE(shape(mk(b, "P065/", 40U, "")));
    ASSERT_FALSE(shape(mk(b, "P999/", 40U, "")));
    ASSERT_FALSE(shape(mk(b, "p004/", 40U, "")));             /* not the device's case */
    ASSERT_FALSE(shape(mk(b, "PA04/", 40U, "")));
    ASSERT_FALSE(shape(mk(b, "P 04/", 40U, "")));
    ASSERT_FALSE(shape(mk(b, "Q004/", 40U, "")));
    ASSERT_FALSE(shape(mk(b, "P04/", 40U, "")));              /* two digits */
    ASSERT_FALSE(shape(mk(b, "P0004/", 39U, "")));            /* four digits */
    /* exhaustively: the bucket form at a widened length is accepted iff 1..64 */
    for (unsigned bk = 0U; bk <= 999U; bk++) {
        snprintf(b, sizeof b, "P%03u/%s", bk, NAME40);
        ASSERT_EQ(shape(b), (bk >= 1U && bk <= 64U));
    }
}

TEST(lengths_past_the_worst_case_are_refused)
{
    char b[96];
    ASSERT_TRUE(shape(mk(b, "P064/", 45U, "")));              /* 50 */
    ASSERT_FALSE(shape(mk(b, "P064/", 46U, "")));             /* 51 */
    ASSERT_FALSE(shape(mk(b, "P064/", 49U, "")));             /* 54 */
    ASSERT_TRUE(shape(mk(b, "", 45U, "")));                   /* a plain leaf, 45 */
    ASSERT_FALSE(shape(mk(b, "", 46U, "")));                  /* 46 */
    ASSERT_FALSE(shape(mk(b, "", 54U, "")));                  /* 54 */
    /* every length: past 50 nothing, whatever the shape */
    for (size_t n = 51U; n < 90U; n++) {
        ASSERT_FALSE(shape(mk(b, "", n, "")));
        ASSERT_FALSE(shape(mk(b, "P004/", n - 5U, "")));
    }
}

TEST(widened_band_keeps_the_path_rules)
{
    char b[96];
    /* shape-legal but path-illegal: Accept must still refuse */
    ASSERT_TRUE(shape(mk(b, "", 41U, ".")));
    ASSERT_FALSE(acc(b));                                      /* trailing '.' */
    ASSERT_TRUE(shape(mk(b, "a\x01", 40U, "")));
    ASSERT_FALSE(acc(b));                                      /* control char */
    ASSERT_TRUE(shape(mk(b, "a:", 40U, "")));
    ASSERT_FALSE(acc(b));                                      /* drive prefix */
}

int main(void)
{
    RUN(constants_are_the_derivation);
    RUN(device_written_names_are_accepted);
    RUN(up_to_40_the_rules_are_unchanged);
    RUN(widened_band_refuses_traversal);
    RUN(widened_band_refuses_a_leading_slash);
    RUN(widened_band_refuses_a_second_slash);
    RUN(widened_band_refuses_a_backslash);
    RUN(empty_leaf_is_refused);
    RUN(widened_band_refuses_a_bucket_out_of_range);
    RUN(lengths_past_the_worst_case_are_refused);
    RUN(widened_band_keeps_the_path_rules);
    return TEST_SUMMARY();
}
