/*
 * #1367: the part-name scan and the ",1" foreign-part test.
 *
 * Compiles the REAL Util/SdPartScan.h (with the real SdManifest.h and
 * SdDefaultName.h it builds on) -- the header sd_card_manager.c's open path
 * calls. Only the filesystem is faked: a list of paths that exist, plus one
 * path whose stat faults.
 *
 * The SdPartGuard_Check cases are one per row of the cross-layout table in
 * docs/SD_SUBSYSTEM.md ("#1367 cross-layout table"). Each refusal term is
 * pinned on its own, so a mutant that drops one fails here and not merely
 * somewhere downstream.
 */
#include <stdio.h>
#include <string.h>
#include "test_framework.h"
#include "SdPartScan.h"

#define MAXCAND 64u    /* SD_CARD_MANAGER_DEFAULT_NAME_MAX on the device */
#define NAME_CAP 41u   /* SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1 */

/* ---- fake filesystem ---------------------------------------------------- */

#define MAXP 64

typedef struct {
    const char *exists[MAXP];
    unsigned n;
    const char *faultPath;     /* stat of this path faults (NULL = none) */
    const char *asked[MAXP];   /* every path stat was asked, in order */
    char askedBuf[MAXP][128];
    unsigned nAsked;
} Fs;

static bool eq_fold(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    return la == lb && SdPartScan_EqFold(a, b, la);
}

static SdDefName_Stat fs_stat(const char *path, void *ctx) {
    Fs *f = ctx;
    if (f->nAsked < MAXP) {
        snprintf(f->askedBuf[f->nAsked], sizeof f->askedBuf[0], "%s", path);
        f->asked[f->nAsked] = f->askedBuf[f->nAsked];
        f->nAsked++;
    }
    if (f->faultPath != NULL && eq_fold(f->faultPath, path)) {
        return SDDEFNAME_STAT_FAULT;
    }
    for (unsigned i = 0; i < f->n; i++) {
        if (eq_fold(f->exists[i], path)) { return SDDEFNAME_STAT_PRESENT; }
    }
    return SDDEFNAME_STAT_ABSENT;
}

static bool was_asked(const Fs *f, const char *path) {
    for (unsigned i = 0; i < f->nAsked; i++) {
        if (eq_fold(f->asked[i], path)) { return true; }
    }
    return false;
}

static SdPartGuard guard(Fs *f, const char *target) {
    char scratch[128];
    return SdPartGuard_Check(target, "DAQiFi", 6u, "exp.csv", fs_stat, f,
                             scratch, sizeof scratch);
}

/* ---- SdPartScan_Classify ------------------------------------------------- */

static SdPartScan_Kind cls(const char *entry, unsigned *cand, uint32_t *part) {
    return SdPartScan_Classify(entry, "exp", 3u, ".csv", MAXCAND, cand, part);
}

TEST(classify_part_names_of_the_base_and_its_successors) {
    unsigned c = 99; uint32_t p = 0;
    ASSERT_EQ(cls("exp-1.csv", &c, &p), SDPARTSCAN_PART_DATA);
    ASSERT_EQ(c, 0u); ASSERT_EQ(p, 1u);
    ASSERT_EQ(cls("exp-10063.csv", &c, &p), SDPARTSCAN_PART_DATA);
    ASSERT_EQ(p, 10063u);
    ASSERT_EQ(cls("exp-7.csv.mfst", &c, &p), SDPARTSCAN_PART_MANIFEST);
    ASSERT_EQ(c, 0u); ASSERT_EQ(p, 7u);
    ASSERT_EQ(cls("exp.csv.mfst", &c, &p), SDPARTSCAN_BASE_MANIFEST);
    ASSERT_EQ(c, 0u);
    ASSERT_EQ(cls("exp_001-2.csv", &c, &p), SDPARTSCAN_PART_DATA);
    ASSERT_EQ(c, 1u); ASSERT_EQ(p, 2u);
    ASSERT_EQ(cls("exp_063-1.csv.mfst", &c, &p), SDPARTSCAN_PART_MANIFEST);
    ASSERT_EQ(c, 63u);
    ASSERT_EQ(cls("exp_005.csv.mfst", &c, &p), SDPARTSCAN_BASE_MANIFEST);
    ASSERT_EQ(c, 5u);
    /* FAT folds case, so the scan must too */
    ASSERT_EQ(cls("EXP-3.CSV", &c, &p), SDPARTSCAN_PART_DATA);
    ASSERT_EQ(cls("Exp_002-4.Csv.MFST", &c, &p), SDPARTSCAN_PART_MANIFEST);
    ASSERT_EQ(c, 2u);
}

TEST(classify_refuses_names_no_session_of_this_family_writes) {
    unsigned c = 0; uint32_t p = 0;
    ASSERT_EQ(cls("exp.csv", &c, &p), SDPARTSCAN_NONE);        /* the base data itself */
    ASSERT_EQ(cls("exp-01.csv", &c, &p), SDPARTSCAN_NONE);     /* padded: "%u" never pads */
    ASSERT_EQ(cls("exp-0.csv", &c, &p), SDPARTSCAN_NONE);      /* counter 0 is unsuffixed */
    ASSERT_EQ(cls("exp-10064.csv", &c, &p), SDPARTSCAN_NONE);  /* past the index ceiling */
    ASSERT_EQ(cls("exp-1.txt", &c, &p), SDPARTSCAN_NONE);      /* another extension */
    ASSERT_EQ(cls("exp-1.mfst", &c, &p), SDPARTSCAN_NONE);     /* no data extension */
    ASSERT_EQ(cls("exp-1-2.csv", &c, &p), SDPARTSCAN_NONE);    /* part of "exp-1.csv" */
    ASSERT_EQ(cls("expo-1.csv", &c, &p), SDPARTSCAN_NONE);     /* another stem */
    ASSERT_EQ(cls("ex-1.csv", &c, &p), SDPARTSCAN_NONE);
    ASSERT_EQ(cls("exp_000-1.csv", &c, &p), SDPARTSCAN_NONE);  /* "_000" is never emitted */
    ASSERT_EQ(cls("exp_01-1.csv", &c, &p), SDPARTSCAN_NONE);   /* two digits */
    ASSERT_EQ(cls("exp_0001-1.csv", &c, &p), SDPARTSCAN_NONE); /* four digits */
    ASSERT_EQ(cls("exp_064-1.csv", &c, &p), SDPARTSCAN_NONE);  /* past maxCand */
    ASSERT_EQ(cls("exp_abc-1.csv", &c, &p), SDPARTSCAN_NONE);
    ASSERT_EQ(cls("exp.csv.bak", &c, &p), SDPARTSCAN_NONE);
    ASSERT_EQ(cls("", &c, &p), SDPARTSCAN_NONE);
}

TEST(classify_a_base_with_no_extension) {
    unsigned c = 0; uint32_t p = 0;
    ASSERT_EQ(SdPartScan_Classify("run-4", "run", 3u, "", MAXCAND, &c, &p),
              SDPARTSCAN_PART_DATA);
    ASSERT_EQ(p, 4u);
    ASSERT_EQ(SdPartScan_Classify("run-4.mfst", "run", 3u, "", MAXCAND, &c, &p),
              SDPARTSCAN_PART_MANIFEST);
    ASSERT_EQ(SdPartScan_Classify("run.mfst", "run", 3u, "", MAXCAND, &c, &p),
              SDPARTSCAN_BASE_MANIFEST);
    ASSERT_EQ(SdPartScan_Classify("run-4.csv", "run", 3u, "", MAXCAND, &c, &p),
              SDPARTSCAN_NONE);
}

TEST(fold_marks_a_candidate_for_data_and_part_manifests_only) {
    uint64_t m = 0;
    m = SdPartScan_Fold(m, SDPARTSCAN_PART_DATA, 0u);
    ASSERT_EQ(m, (uint64_t)1u);
    m = SdPartScan_Fold(m, SDPARTSCAN_PART_MANIFEST, 3u);
    ASSERT_EQ(m, (uint64_t)0x9u);
    m = SdPartScan_Fold(m, SDPARTSCAN_BASE_MANIFEST, 5u);   /* the walk asks that */
    m = SdPartScan_Fold(m, SDPARTSCAN_NONE, 6u);
    ASSERT_EQ(m, (uint64_t)0x9u);
    m = SdPartScan_Fold(m, SDPARTSCAN_PART_DATA, 63u);
    ASSERT_EQ(m, (uint64_t)0x8000000000000009ull);
    m = SdPartScan_Fold(m, SDPARTSCAN_PART_DATA, 64u);      /* no bit: ignored */
    ASSERT_EQ(m, (uint64_t)0x8000000000000009ull);
}

/* ---- the walk with the mask folded in ------------------------------------ */

static SdDefName_Stat no_q_manifest(const char *c, void *x) { (void)c; (void)x; return SDDEFNAME_STAT_ABSENT; }
static SdDefName_Stat no_q_bucket(unsigned b, void *x) { (void)b; (void)x; return SDDEFNAME_STAT_ABSENT; }
static SdDefName_Stat no_q_rot(const char *c, void *x) { (void)c; (void)x; return SDDEFNAME_STAT_ABSENT; }
/* "exp_002.csv" exists as data in bucket 0; nothing else does */
static SdDefName_Stat q_data(unsigned b, const char *c, void *x) {
    (void)x;
    return (b == 0u && strcmp(c, "exp_002.csv") == 0) ? SDDEFNAME_STAT_PRESENT
                                                      : SDDEFNAME_STAT_ABSENT;
}
static const SdDefName_Checks kChecks = {
    no_q_manifest, no_q_bucket, q_data, no_q_rot, 0u, NULL
};

TEST(a_part_collision_advances_the_base_to_the_first_wholly_free_name) {
    char out[NAME_CAP];
    unsigned tried = 0;
    /* exp-1.csv exists (bit 0) and exp_001-1.csv exists (bit 1); exp_002.csv
     * exists as data: the first wholly free name is exp_003.csv. */
    SdPartScan_ProbeCtx pc = { &kChecks, 0x3u, 0u };
    ASSERT_EQ(SdDefName_WalkSequence("exp.csv", MAXCAND, SdPartScan_Probe, &pc,
                                     out, sizeof out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "exp_003.csv") == 0);
    ASSERT_EQ(tried, 4u);
    /* the counter IS the candidate index: one probe per candidate, in order */
    ASSERT_EQ(pc.next, tried);
}

TEST(no_part_collision_keeps_the_base) {
    char out[NAME_CAP];
    unsigned tried = 0;
    SdPartScan_ProbeCtx pc = { &kChecks, 0x2u, 0u };   /* only exp_001's parts */
    ASSERT_EQ(SdDefName_WalkSequence("exp.csv", MAXCAND, SdPartScan_Probe, &pc,
                                     out, sizeof out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "exp.csv") == 0);
    ASSERT_EQ(tried, 1u);
}

TEST(every_candidate_part_taken_is_exhausted_not_a_reuse) {
    char out[NAME_CAP];
    SdPartScan_ProbeCtx pc = { &kChecks, ~(uint64_t)0u, 0u };
    ASSERT_EQ(SdDefName_WalkSequence("exp.csv", MAXCAND, SdPartScan_Probe, &pc,
                                     out, sizeof out, NULL), SDDEFNAME_WALK_EXHAUSTED);
    ASSERT_EQ(SdPartScan_Probe("x", NULL), SDDEFNAME_CAND_FAULT);
}

/* ---- one directory of the scan ------------------------------------------- */

static const SdPartScan_Query kGrant = { "exp", 3u, ".csv", MAXCAND, true };
static const SdPartScan_Query kNoGrant = { "exp", 3u, ".csv", MAXCAND, false };

static SdPartScan_DirVerdict scan_dir(const SdPartScan_Query *q, bool inBucket,
                                      const char *dirPath, const char *const *names,
                                      unsigned n, Fs *f, uint64_t *maskOut) {
    SdPartScan_Dir d;
    SdPartScan_DirBegin(&d, 0u, inBucket);
    for (unsigned i = 0; i < n; i++) {
        SdPartScan_DirFeed(&d, q, names[i], strcmp(names[i], "P001") == 0);
    }
    if (maskOut != NULL) { *maskOut = d.mask; }
    char scratch[128];
    return SdPartScan_DirFinish(&d, q, dirPath, fs_stat, f, scratch, sizeof scratch);
}

TEST(scan_dir_grant_i_part_manifest_with_its_data_is_foreign) {
    const char *names[] = { "exp.csv", "exp.csv.mfst", "exp-1.csv", "exp-2.csv",
                            "exp-2.csv.mfst", "P001" };
    Fs f = { .exists = { "DAQiFi/exp-2.csv" }, .n = 1 };
    uint64_t m = 0;
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", names, 6, &f, &m), SDPARTSCAN_DIR_FOREIGN);
    ASSERT_EQ(m, (uint64_t)1u);
    ASSERT_TRUE(was_asked(&f, "DAQiFi/exp-2.csv"));
}

TEST(scan_dir_grant_i_part_manifest_without_its_data_is_clear) {
    /* the data was deleted and its manifest kept: creating it later destroys
     * nothing (case 1), so the grant check does not refuse. */
    const char *names[] = { "exp-2.csv.mfst" };
    Fs f = { .n = 0 };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", names, 1, &f, NULL), SDPARTSCAN_DIR_CLEAR);
}

TEST(scan_dir_grant_ii_same_name_session_in_a_bucket_is_foreign) {
    const char *names[] = { "exp.csv.mfst", "exp-1.csv" };
    Fs f = { .n = 0 };
    ASSERT_EQ(scan_dir(&kGrant, true, "DAQiFi/P001", names, 2, &f, NULL),
              SDPARTSCAN_DIR_FOREIGN);
    /* in the configured directory the same pair is our own session */
    Fs g = { .n = 0 };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", names, 2, &g, NULL), SDPARTSCAN_DIR_CLEAR);
    /* a same-name manifest in a bucket with no part beside it is clear */
    const char *lone[] = { "exp.csv.mfst" };
    ASSERT_EQ(scan_dir(&kGrant, true, "DAQiFi/P001", lone, 1, &g, NULL), SDPARTSCAN_DIR_CLEAR);
}

TEST(scan_dir_grant_stat_fault_and_overflow_are_faults) {
    const char *names[] = { "exp-2.csv.mfst" };
    Fs f = { .n = 0, .faultPath = "DAQiFi/exp-2.csv" };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", names, 1, &f, NULL), SDPARTSCAN_DIR_FAULT);
    const char *many[] = { "exp-1.csv.mfst", "exp-2.csv.mfst", "exp-3.csv.mfst",
                           "exp-4.csv.mfst", "exp-5.csv.mfst", "exp-6.csv.mfst",
                           "exp-7.csv.mfst", "exp-8.csv.mfst", "exp-9.csv.mfst" };
    Fs g = { .n = 0 };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", many, 9, &g, NULL), SDPARTSCAN_DIR_FAULT);
    /* ...but a foreign one among the first eight still answers FOREIGN */
    Fs h = { .exists = { "DAQiFi/exp-3.csv" }, .n = 1 };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", many, 9, &h, NULL), SDPARTSCAN_DIR_FOREIGN);
}

TEST(scan_dir_without_grant_only_builds_the_mask) {
    const char *names[] = { "exp-2.csv.mfst", "exp.csv.mfst", "exp_001-1.csv" };
    Fs f = { .exists = { "DAQiFi/exp-2.csv" }, .n = 1 };
    uint64_t m = 0;
    ASSERT_EQ(scan_dir(&kNoGrant, true, "DAQiFi/P001", names, 3, &f, &m),
              SDPARTSCAN_DIR_CLEAR);
    ASSERT_EQ(m, (uint64_t)0x3u);
    ASSERT_EQ(f.nAsked, 0u);   /* name-only: no stat at all without a grant */
}

/* ---- SdPartGuard_Check: one case per cross-layout table row --------------- */

TEST(row_L1_part_in_configured_dir_with_its_own_manifest_is_foreign) {
    Fs f = { .exists = { "DAQiFi/exp-3.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&f, "DAQiFi/exp-3.csv"), SDPARTGUARD_FOREIGN);
}

TEST(row_L1_own_part_in_configured_dir_is_allowed_and_ii_is_not_asked) {
    /* our own manifest DAQiFi/exp.csv.mfst exists, as it always does: in the
     * configured directory (ii) must not be asked, or every rotation of a
     * ",1" session would refuse on its own manifest. */
    Fs f = { .exists = { "DAQiFi/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&f, "DAQiFi/exp-3.csv"), SDPARTGUARD_ALLOW);
    ASSERT_FALSE(was_asked(&f, "DAQiFi/exp.csv.mfst"));
    /* the configured-dir comparison folds case, as FAT does */
    Fs g = { .exists = { "DAQiFi/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&g, "daqifi/exp-3.csv"), SDPARTGUARD_ALLOW);
    ASSERT_FALSE(was_asked(&g, "daqifi/exp.csv.mfst"));
}

TEST(row_L3_i_part_in_a_bucket_with_its_own_manifest_is_foreign) {
    Fs f = { .exists = { "DAQiFi/P003/exp-70.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&f, "DAQiFi/P003/exp-70.csv"), SDPARTGUARD_FOREIGN);
}

TEST(row_L3_i_first_file_placed_in_a_bucket_with_a_foreign_manifest) {
    /* #689 put the session's FIRST file in P003; a session configured at
     * DAQiFi/P003 named exp.csv owns DAQiFi/P003/exp.csv.mfst. */
    Fs f = { .exists = { "DAQiFi/P003/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&f, "DAQiFi/P003/exp.csv"), SDPARTGUARD_FOREIGN);
}

TEST(row_L3_ii_part_of_a_same_named_session_in_the_bucket_is_foreign) {
    Fs f = { .exists = { "DAQiFi/P002/exp.csv.mfst", "DAQiFi/exp.csv.mfst" }, .n = 2 };
    ASSERT_EQ(guard(&f, "DAQiFi/P002/exp-5.csv"), SDPARTGUARD_FOREIGN);
    ASSERT_TRUE(was_asked(&f, "DAQiFi/P002/exp-5.csv.mfst"));   /* (i) first */
    ASSERT_TRUE(was_asked(&f, "DAQiFi/P002/exp.csv.mfst"));     /* then (ii) */
}

TEST(row_L3_ii_over_refusal_of_our_own_old_part_is_pinned) {
    /* our own old part 70 sits in P002 beside a foreign same-named session:
     * an existence test cannot tell them apart, so it refuses. Loud and safe;
     * pinned so a change to it is a decision, not a drift. */
    Fs f = { .exists = { "DAQiFi/P002/exp.csv.mfst", "DAQiFi/exp.csv.mfst" }, .n = 2 };
    ASSERT_EQ(guard(&f, "DAQiFi/P002/exp-70.csv"), SDPARTGUARD_FOREIGN);
}

TEST(row_own_part_in_a_bucket_with_no_foreign_manifest_is_allowed) {
    Fs f = { .exists = { "DAQiFi/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&f, "DAQiFi/P001/exp-65.csv"), SDPARTGUARD_ALLOW);
}

TEST(row_manifest_less_foreign_file_is_truncated_as_on_main) {
    /* PRE-EXISTING, pinned as current behaviour: a foreign file with no
     * manifest anywhere is indistinguishable from an own part. main's scan
     * did not catch it either (no manifest records it). */
    Fs f = { .exists = { "DAQiFi/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&f, "DAQiFi/exp-9.csv"), SDPARTGUARD_ALLOW);
    Fs g = { .n = 0 };
    ASSERT_EQ(guard(&g, "DAQiFi/P004/exp-200.csv"), SDPARTGUARD_ALLOW);
}

TEST(row_stat_fault_is_unreadable_never_allow) {
    Fs f = { .n = 0, .faultPath = "DAQiFi/exp-3.csv.mfst" };
    ASSERT_EQ(guard(&f, "DAQiFi/exp-3.csv"), SDPARTGUARD_FAULT);
    Fs g = { .n = 0, .faultPath = "DAQiFi/P002/exp.csv.mfst" };
    ASSERT_EQ(guard(&g, "DAQiFi/P002/exp-5.csv"), SDPARTGUARD_FAULT);
}

TEST(guard_refuses_what_it_cannot_form) {
    char tiny[8];
    Fs f = { .n = 0 };
    ASSERT_EQ(SdPartGuard_Check("DAQiFi/exp-3.csv", "DAQiFi", 6u, "exp.csv", fs_stat,
                                &f, tiny, sizeof tiny), SDPARTGUARD_FAULT);
    char scratch[128];
    ASSERT_EQ(SdPartGuard_Check("exp-3.csv", "DAQiFi", 6u, "exp.csv", fs_stat, &f,
                                scratch, sizeof scratch), SDPARTGUARD_FAULT);
    ASSERT_EQ(SdPartGuard_Check(NULL, "DAQiFi", 6u, "exp.csv", fs_stat, &f,
                                scratch, sizeof scratch), SDPARTGUARD_FAULT);
    ASSERT_EQ(SdPartGuard_Check("DAQiFi/exp-3.csv", "DAQiFi", 6u, "exp.csv", NULL,
                                &f, scratch, sizeof scratch), SDPARTGUARD_FAULT);
}

TEST(mode_a_grant_never_walks_and_a_user_name_may_advance) {
    /* onDefault, firstOpen, granted, bench, resuming, rotating */
    ASSERT_EQ(SdName_ModeFor(false, true, true, false, false, false), SDNAME_MODE_GRANT_CHECK);
    ASSERT_EQ(SdName_ModeFor(false, true, false, false, false, false), SDNAME_MODE_USER_ADVANCE);
    ASSERT_EQ(SdName_ModeFor(true, true, false, false, false, false), SDNAME_MODE_DEFAULT_WALK);
    ASSERT_EQ(SdName_ModeFor(false, false, true, false, false, false), SDNAME_MODE_NONE);
}

int main(void) {
    printf("=== #1367 part-name scan and ',1' foreign-part test ===\n");
    RUN(classify_part_names_of_the_base_and_its_successors);
    RUN(classify_refuses_names_no_session_of_this_family_writes);
    RUN(classify_a_base_with_no_extension);
    RUN(fold_marks_a_candidate_for_data_and_part_manifests_only);
    RUN(a_part_collision_advances_the_base_to_the_first_wholly_free_name);
    RUN(no_part_collision_keeps_the_base);
    RUN(every_candidate_part_taken_is_exhausted_not_a_reuse);
    RUN(scan_dir_grant_i_part_manifest_with_its_data_is_foreign);
    RUN(scan_dir_grant_i_part_manifest_without_its_data_is_clear);
    RUN(scan_dir_grant_ii_same_name_session_in_a_bucket_is_foreign);
    RUN(scan_dir_grant_stat_fault_and_overflow_are_faults);
    RUN(scan_dir_without_grant_only_builds_the_mask);
    RUN(row_L1_part_in_configured_dir_with_its_own_manifest_is_foreign);
    RUN(row_L1_own_part_in_configured_dir_is_allowed_and_ii_is_not_asked);
    RUN(row_L3_i_part_in_a_bucket_with_its_own_manifest_is_foreign);
    RUN(row_L3_i_first_file_placed_in_a_bucket_with_a_foreign_manifest);
    RUN(row_L3_ii_part_of_a_same_named_session_in_the_bucket_is_foreign);
    RUN(row_L3_ii_over_refusal_of_our_own_old_part_is_pinned);
    RUN(row_own_part_in_a_bucket_with_no_foreign_manifest_is_allowed);
    RUN(row_manifest_less_foreign_file_is_truncated_as_on_main);
    RUN(row_stat_fault_is_unreadable_never_allow);
    RUN(guard_refuses_what_it_cannot_form);
    RUN(mode_a_grant_never_walks_and_a_user_name_may_advance);
    return TEST_SUMMARY();
}
