/*
 * test_1386_sd_operand.c -- #1386: the file operand SD:GET, SD:CRC and
 * SD:DELete accept.
 *
 * Compiles the REAL Util/SdOperand.h against the REAL naming code: the
 * Makefile splices sd_leafExtension, extractBaseFilename, sd_BuildBucketPath
 * and generateFilename, and the #defines that bound them, out of
 * sd_card_manager.c / sd_card_manager.h into gen_1386_names.h. Nothing here
 * restates how the device names a file, so a change to that rule is tested
 * as soon as it is made.
 *
 * What it checks:
 *   1. every name the device can write -- every SD:FILE name the setter
 *      accepts (up to 40, subfolders included), in every bucket, at every
 *      split-counter width -- is an operand the three commands accept;
 *   2. the path rules that keep the operand inside the configured directory
 *      hold at every length, and in particular at 41..53, the band #1386
 *      opened;
 *   3. the length limit itself: 53 is accepted, 54 and beyond are refused.
 *
 * #1387 adds the ROOT-ANCHORED operand, "/<path from the card root>":
 *   4. every name the device can write, under every directory shape up to
 *      the 40-character SD:DIRectory limit, is accepted in rooted form;
 *   5. the path rules hold after the '/' at every length, a bare "/" and a
 *      second leading '/' are refused, and the limit is exactly
 *      SD_OPERAND_ROOTED_MAX after the '/';
 *   6. a relative operand is never taken as rooted.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"

#define LOG_E(...) ((void)0)
#include "gen_1386_defs.h"    /* the manager's own limits and bucket prefix */
#include "SdManifest.h"
#include "SdOperand.h"
static struct {   /* sd_card_manager.c's gSDCardData.baseFilename, same size */
    char baseFilename[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
} gSDCardData;
#include "gen_1386_names.h"   /* the manager's naming functions */

#define PATH_MAX_1386 512u    /* SD_CARD_MANAGER_FILE_PATH_LEN_MAX + 1 */

static bool accept(const char *s) { return SdOperand_Accept(s, strlen(s)); }

/* An SD:FILE name the setter takes: SCPI_StorageSDLoggingSet validates with
 * SD_ValidatePathParam(isFileName=true) -- now SdOperand_ValidatePath -- and
 * the manager's logging limit, SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX. */
static bool setter_accepts(const char *name)
{
    size_t n = strlen(name);
    return n > 0u && n <= SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX
           && SdOperand_ValidatePath(name, n, true);
}

/* The operand a client sends for the file the device writes for `name` in
 * `bucket` at split `counter`: the device's own path, less the configured
 * directory -- the "<dir>/" SD_StripConfiguredDir removes. Returns false if
 * the device would not write the file at all (generateFilename emptied it). */
static bool device_operand(const char *dir, const char *name, uint32_t bucket,
                           uint32_t counter, char *op, size_t opLen)
{
    char bucketPath[PATH_MAX_1386];
    char path[PATH_MAX_1386];
    if (!sd_BuildBucketPath(bucketPath, sizeof bucketPath, dir, bucket)) {
        return false;
    }
    extractBaseFilename(name);
    generateFilename(path, sizeof path, counter, bucketPath,
                     gSDCardData.baseFilename, name);
    if (path[0] == '\0') {
        return false;
    }
    size_t dirLen = SdManifest_CanonicalDirLen(dir);
    ASSERT_TRUE(strncmp(path, dir, dirLen) == 0 && path[dirLen] == '/');
    size_t n = strlen(path + dirLen + 1u);
    ASSERT_TRUE(n < opLen);
    memcpy(op, path + dirLen + 1u, n + 1u);
    return true;
}

/* Names of exactly `len` characters in several shapes: plain, with an
 * extension, in a subfolder, dotted folders, several levels, multi-dot
 * leaves, leading-dot leaves, a folder that looks like a bucket, and digits
 * that look like a split suffix. Writes up to `max` names into `out`. */
#define SHAPES 12
static void make_name(int shape, size_t len, char *out)
{
    static const char *const head[SHAPES] = {
        "", "", "sub/", "d.x/", "a/b/c/", "", "", "sub/", "P004/", "", "a.b/", "x/"
    };
    static const char *const tail[SHAPES] = {
        "", ".csv", ".csv", "", ".bin", ".b.csv", "-12.csv", ".csv", ".csv",
        ".csvdata", "", "-9999.csv"
    };
    size_t h = strlen(head[shape]), t = strlen(tail[shape]);
    out[0] = '\0';
    if (h + t > len) {
        return;
    }
    size_t mid = len - h - t;
    memcpy(out, head[shape], h);
    memset(out + h, shape == 7 ? '.' : 'n', mid);   /* 7: ".csv" leaf of dots */
    if (shape == 7 && mid > 0u) {
        out[h] = 'n';                               /* ...but not "." / ".." */
    }
    memcpy(out + h + mid, tail[shape], t + 1u);
}

TEST(constants_are_the_manager_s) {
    ASSERT_EQ(SD_OPERAND_LEGACY_MAX, (unsigned)SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX);
    char buf[32];
    snprintf(buf, sizeof buf, "-%u", (unsigned)SD_CARD_MANAGER_MAX_SPLIT_FILES);
    ASSERT_TRUE(strlen(buf) <= SD_OPERAND_SPLIT_SUFFIX_MAX);
    snprintf(buf, sizeof buf, SD_CARD_MANAGER_BUCKET_PREFIX "%03u/",
             (unsigned)SD_CARD_MANAGER_MAX_BUCKET);
    ASSERT_TRUE(strlen(buf) <= SD_OPERAND_BUCKET_SEG_MAX);
    ASSERT_EQ(SD_OPERAND_MAX, 53U);
    ASSERT_EQ(SD_OPERAND_MAX, SD_OPERAND_BUCKET_SEG_MAX + SD_OPERAND_LEGACY_MAX
                              + SD_OPERAND_SPLIT_SUFFIX_MAX);
}

/* Property 1: every file the device can write is reachable. */
static unsigned property_names(const char *dir)
{
    static const uint32_t counters[] = { 0u, 1u, 9u, 10u, 99u, 100u, 999u,
                                         1000u, SD_CARD_MANAGER_MAX_SPLIT_FILES };
    char name[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
    char op[PATH_MAX_1386];
    unsigned checked = 0u;
    for (size_t len = 1u; len <= SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX; len++) {
        for (int shape = 0; shape < SHAPES; shape++) {
            make_name(shape, len, name);
            if (name[0] == '\0' || !setter_accepts(name)) {
                continue;
            }
            for (uint32_t b = 0u; b <= SD_CARD_MANAGER_MAX_BUCKET; b++) {
                for (size_t c = 0u; c < sizeof counters / sizeof counters[0]; c++) {
                    if (!device_operand(dir, name, b, counters[c], op, sizeof op)) {
                        continue;
                    }
                    if (!accept(op)) {
                        printf("    refused a device-written name: '%s' (%u chars)\n",
                               op, (unsigned)strlen(op));
                    }
                    ASSERT_TRUE(accept(op));
                    checked++;
                }
            }
        }
    }
    return checked;
}

TEST(every_device_written_name_is_accepted) {
    unsigned n = property_names("DAQiFi");
    n += property_names("DAQiFi/");        /* a trailing '/' is canonicalised */
    n += property_names("logs/run");
    /* 3 dirs x 65 buckets x 9 counters x (most of 40 x 12 names): the sweep
     * must have run, not filtered itself to nothing. */
    ASSERT_TRUE(n > 3u * 65u * 9u * 300u);
}

TEST(worst_case_names_are_accepted) {
    char op[PATH_MAX_1386];
    char name[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
    make_name(2, SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX, name);   /* sub/<..>.csv */
    ASSERT_TRUE(setter_accepts(name));
    ASSERT_TRUE(device_operand("DAQiFi", name, SD_CARD_MANAGER_MAX_BUCKET,
                               SD_CARD_MANAGER_MAX_SPLIT_FILES, op, sizeof op));
    ASSERT_EQ(strlen(op), 5U + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 5U); /* 50 */
    ASSERT_TRUE(strncmp(op, "P064/sub/", 9) == 0);
    ASSERT_TRUE(accept(op));
}

/* A containment violation of exactly `len` characters, padded with 'a'. */
#define VIOLATIONS 16
static bool make_violation(int kind, size_t len, char *out)
{
    static const char *const head[VIOLATIONS] = {
        "../", "a/../", "", "/", "\\", "a\\", "0:", "a:", "a\001", "a\177",
        "./", "a/./", "P004/../", "", "", "a\"",
    };
    static const char *const tail[VIOLATIONS] = {
        "", "", "/..", "", "", "", "", "", "", "", "", "", "", "/", ".", "",
    };
    size_t h = strlen(head[kind]), t = strlen(tail[kind]);
    if (h + t > len) {
        return false;
    }
    memcpy(out, head[kind], h);
    memset(out + h, 'a', len - h - t);
    memcpy(out + len - t, tail[kind], t);
    out[len] = '\0';
    return true;
}

/* Property 2: the path rules hold at every length -- the validator itself,
 * with no length limit in front of it, refuses every violation up to 300. */
TEST(path_rules_hold_at_every_length) {
    char s[301];
    unsigned rows = 0u;
    for (int k = 0; k < VIOLATIONS; k++) {
        for (size_t len = 1u; len <= 300u; len++) {
            if (!make_violation(k, len, s)) {
                continue;
            }
            ASSERT_FALSE(SdOperand_ValidatePath(s, len, true));
            rows++;
        }
    }
    ASSERT_TRUE(rows > VIOLATIONS * 290u);
}

/* The must-fail rows in the band #1386 opened: every violation at 41..53 is
 * refused by what the three commands run. */
TEST(widened_band_must_fail_rows) {
    char s[64];
    for (int k = 0; k < VIOLATIONS; k++) {
        for (size_t len = SD_OPERAND_LEGACY_MAX + 1u; len <= SD_OPERAND_MAX; len++) {
            ASSERT_TRUE(make_violation(k, len, s));
            ASSERT_FALSE(SdOperand_Accept(s, len));
        }
    }
}

/* Property 3: the limit. */
TEST(length_limit) {
    char s[128];
    memset(s, 'a', sizeof s);
    for (size_t len = 1u; len <= SD_OPERAND_MAX; len++) {
        ASSERT_TRUE(SdOperand_Accept(s, len));
    }
    for (size_t len = SD_OPERAND_MAX + 1u; len < sizeof s; len++) {
        ASSERT_FALSE(SdOperand_Accept(s, len));
    }
    ASSERT_FALSE(SdOperand_Accept(s, 0u));
    /* A well-formed bucketed part one character past the limit: the path
     * rules pass it, so the refusal is the length alone. */
    memcpy(s, "P064/sub/", 9);
    memcpy(s + 54 - 9, "-9999.csv", 9);
    ASSERT_TRUE(SdOperand_ValidatePath(s, 54u, true));
    ASSERT_FALSE(SdOperand_Accept(s, 54u));
    memcpy(s + 53 - 9, "-9999.csv", 9);                 /* the same at 53 */
    ASSERT_TRUE(SdOperand_Accept(s, 53u));
}

/* Within 40 nothing changed: the old rule was length 1..40 + the path rules. */
TEST(legacy_band_unchanged) {
    char s[SD_OPERAND_LEGACY_MAX + 1];
    for (int k = 0; k < VIOLATIONS; k++) {
        for (size_t len = 1u; len <= SD_OPERAND_LEGACY_MAX; len++) {
            if (make_violation(k, len, s)) {
                ASSERT_FALSE(SdOperand_Accept(s, len));
            }
        }
    }
    ASSERT_TRUE(accept("x/y/z.csv"));
    ASSERT_TRUE(accept("data..csv"));
}

/* ---- #1387: the root-anchored operand ---- */

static bool accept_rooted(const char *s) { return SdOperand_AcceptRooted(s, strlen(s)); }

TEST(rooted_constants) {
    ASSERT_EQ(SD_OPERAND_DIR_MAX, (unsigned)SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX);
    ASSERT_EQ(SD_OPERAND_ROOTED_MAX, SD_OPERAND_DIR_MAX + 1u + SD_OPERAND_MAX);
    ASSERT_EQ(SD_OPERAND_ROOTED_MAX, 94U);
    ASSERT_EQ(SdOperand_Limit(false), (size_t)SD_OPERAND_MAX);
    ASSERT_EQ(SdOperand_Limit(true), (size_t)SD_OPERAND_ROOTED_MAX);
}

/* Property 4: the rooted form of every device-written file -- "/" + the
 * canonical directory + "/" + the relative operand -- is accepted. */
static unsigned property_rooted(const char *dir)
{
    static const uint32_t counters[] = { 0u, 9u, 10u, 999u, 1000u,
                                         SD_CARD_MANAGER_MAX_SPLIT_FILES };
    char name[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
    char op[PATH_MAX_1386];
    char rooted[PATH_MAX_1386];
    const size_t dirLen = SdManifest_CanonicalDirLen(dir);
    unsigned checked = 0u;
    for (size_t len = 1u; len <= SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX; len++) {
        for (int shape = 0; shape < SHAPES; shape++) {
            make_name(shape, len, name);
            if (name[0] == '\0' || !setter_accepts(name)) {
                continue;
            }
            for (uint32_t b = 0u; b <= SD_CARD_MANAGER_MAX_BUCKET; b += 16u) {
                for (size_t c = 0u; c < sizeof counters / sizeof counters[0]; c++) {
                    if (!device_operand(dir, name, b, counters[c], op, sizeof op)) {
                        continue;
                    }
                    int n = snprintf(rooted, sizeof rooted, "/%.*s/%s",
                                     (int)dirLen, dir, op);
                    ASSERT_TRUE(n > 0 && (size_t)n < sizeof rooted);
                    if (!accept_rooted(rooted)) {
                        printf("    refused a rooted device-written name: '%s' (%d chars)\n",
                               rooted, n);
                    }
                    ASSERT_TRUE(accept_rooted(rooted));
                    checked++;
                }
            }
        }
    }
    return checked;
}

TEST(every_device_written_name_is_accepted_rooted) {
    char longDir[SD_OPERAND_DIR_MAX + 1];
    memset(longDir, 'd', SD_OPERAND_DIR_MAX);
    longDir[SD_OPERAND_DIR_MAX] = '\0';
    longDir[10] = '/';                         /* a nested directory, full length */
    unsigned n = property_rooted("DAQiFi");
    n += property_rooted("DAQiFi/");           /* trailing '/' canonicalised */
    n += property_rooted("logs/run");
    n += property_rooted(longDir);
    ASSERT_TRUE(n > 4u * 5u * 6u * 300u);
}

/* Property 5: the rules after the '/', and the limit. */
TEST(rooted_rules_and_limit) {
    char s[SD_OPERAND_ROOTED_MAX + 64];
    unsigned rows = 0u;
    s[0] = '/';
    /* every violation, at every length up to past the limit, after the '/' */
    for (int k = 0; k < VIOLATIONS; k++) {
        for (size_t len = 1u; len <= SD_OPERAND_ROOTED_MAX + 8u; len++) {
            if (!make_violation(k, len, s + 1)) {
                continue;
            }
            ASSERT_FALSE(SdOperand_AcceptRooted(s, len + 1u));
            rows++;
        }
    }
    ASSERT_TRUE(rows > VIOLATIONS * 90u);
    ASSERT_FALSE(accept_rooted("/"));
    ASSERT_FALSE(accept_rooted("//x.csv"));
    ASSERT_FALSE(accept_rooted("/../x.csv"));
    ASSERT_FALSE(accept_rooted("/DAQiFi/../x.csv"));
    ASSERT_FALSE(accept_rooted("/DAQiFi/"));    /* names no file */
    ASSERT_TRUE(accept_rooted("/x.csv"));       /* a file at the card root */
    ASSERT_TRUE(accept_rooted("/DAQiFi/P004/log-12.csv"));
    memset(s + 1, 'a', sizeof s - 1u);
    for (size_t len = 1u; len <= SD_OPERAND_ROOTED_MAX; len++) {
        ASSERT_TRUE(SdOperand_AcceptRooted(s, len + 1u));
    }
    ASSERT_FALSE(SdOperand_AcceptRooted(s, SD_OPERAND_ROOTED_MAX + 2u));
    /* The relative limit is unchanged by the rooted one. */
    ASSERT_FALSE(SdOperand_Accept(s + 1, SD_OPERAND_MAX + 1u));
}

/* Property 6: only a leading '/' is rooted. */
TEST(relative_is_never_rooted) {
    ASSERT_FALSE(SdOperand_IsRooted(NULL, 0u));
    ASSERT_FALSE(SdOperand_IsRooted("/x", 0u));   /* length, not the text */
    ASSERT_FALSE(SdOperand_IsRooted("x/y", 3u));
    ASSERT_FALSE(SdOperand_IsRooted("DAQiFi/x.csv", 12u));
    ASSERT_TRUE(SdOperand_IsRooted("/x", 2u));
    ASSERT_FALSE(accept_rooted("DAQiFi/x.csv"));
    ASSERT_FALSE(SdOperand_Accept("/x.csv", 6u)); /* unchanged: still absolute */
}

int main(void) {
    RUN(constants_are_the_manager_s);
    RUN(every_device_written_name_is_accepted);
    RUN(worst_case_names_are_accepted);
    RUN(path_rules_hold_at_every_length);
    RUN(widened_band_must_fail_rows);
    RUN(length_limit);
    RUN(legacy_band_unchanged);
    RUN(rooted_constants);
    RUN(every_device_written_name_is_accepted_rooted);
    RUN(rooted_rules_and_limit);
    RUN(relative_is_never_rooted);
    return TEST_SUMMARY();
}
