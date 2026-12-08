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
    const char *dirs[MAXP];    /* these paths are DIRECTORIES */
    unsigned nd;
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
    for (unsigned i = 0; i < f->nd; i++) {    /* a directory occupies its path */
        if (eq_fold(f->dirs[i], path)) { return SDDEFNAME_STAT_PRESENT; }
    }
    return SDDEFNAME_STAT_ABSENT;
}

/* The guard's stat, as sd_PartGuardEntry answers it: the entry's TYPE. */
static SdPartGuard_Entry fs_entry(const char *path, void *ctx) {
    Fs *f = ctx;
    const SdDefName_Stat s = fs_stat(path, ctx);
    if (s == SDDEFNAME_STAT_FAULT) { return SDPARTGUARD_ENTRY_FAULT; }
    if (s == SDDEFNAME_STAT_ABSENT) { return SDPARTGUARD_ENTRY_ABSENT; }
    for (unsigned i = 0; i < f->nd; i++) {
        if (eq_fold(f->dirs[i], path)) { return SDPARTGUARD_ENTRY_DIR; }
    }
    return SDPARTGUARD_ENTRY_FILE;
}

static bool was_asked(const Fs *f, const char *path) {
    for (unsigned i = 0; i < f->nAsked; i++) {
        if (eq_fold(f->asked[i], path)) { return true; }
    }
    return false;
}

static SdPartGuard guard_named(Fs *f, const char *target, const char *file) {
    char scratch[128];
    return SdPartGuard_Check(target, "DAQiFi", 6u, file, fs_entry, f,
                             scratch, sizeof scratch);
}

static SdPartGuard guard(Fs *f, const char *target) {
    return guard_named(f, target, "exp.csv");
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
    ASSERT_EQ(cls("exp_000.csv", &c, &p), SDPARTSCAN_NONE);    /* "_000" is never a candidate */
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
    ASSERT_EQ(SdPartScan_Classify("run", "run", 3u, "", MAXCAND, &c, &p),
              SDPARTSCAN_BASE_DATA);
    ASSERT_EQ(SdPartScan_Classify("run_007", "run", 3u, "", MAXCAND, &c, &p),
              SDPARTSCAN_BASE_DATA);
    ASSERT_EQ(c, 7u);
}

TEST(classify_the_candidates_own_data_file) {
    unsigned c = 99; uint32_t p = 0;
    ASSERT_EQ(SdPartScan_Classify("exp.csv", "exp", 3u, ".csv", MAXCAND, &c, &p),
              SDPARTSCAN_BASE_DATA);
    ASSERT_EQ(c, 0u);
    ASSERT_EQ(SdPartScan_Classify("EXP_002.CSV", "exp", 3u, ".csv", MAXCAND, &c, &p),
              SDPARTSCAN_BASE_DATA);
    ASSERT_EQ(c, 2u);
    /* not the candidate: another extension, a longer stem, a padded index */
    ASSERT_EQ(SdPartScan_Classify("exp.bin", "exp", 3u, ".csv", MAXCAND, &c, &p),
              SDPARTSCAN_NONE);
    ASSERT_EQ(SdPartScan_Classify("expx.csv", "exp", 3u, ".csv", MAXCAND, &c, &p),
              SDPARTSCAN_NONE);
    ASSERT_EQ(SdPartScan_Classify("exp_0002.csv", "exp", 3u, ".csv", MAXCAND, &c, &p),
              SDPARTSCAN_NONE);
    ASSERT_EQ(SdPartScan_Classify("exp_064.csv", "exp", 3u, ".csv", MAXCAND, &c, &p),
              SDPARTSCAN_NONE);    /* past the walk's 64 candidates */
}

TEST(fold_splits_part_names_from_the_candidate_itself) {
    SdPartScan_Masks m = { 0u, 0u };
    SdPartScan_Fold(&m, SDPARTSCAN_PART_DATA, 0u, false);
    ASSERT_EQ(m.part, (uint64_t)1u);
    SdPartScan_Fold(&m, SDPARTSCAN_PART_MANIFEST, 3u, true);   /* any directory */
    ASSERT_EQ(m.part, (uint64_t)0x9u);
    ASSERT_EQ(m.base, (uint64_t)0u);
    SdPartScan_Fold(&m, SDPARTSCAN_BASE_DATA, 4u, true);       /* data: any bucket */
    SdPartScan_Fold(&m, SDPARTSCAN_BASE_MANIFEST, 5u, false);  /* configured dir */
    ASSERT_EQ(m.base, (uint64_t)0x30u);
    /* a manifest in a BUCKET is not the candidate's: manifests live at
     * "<configured dir>/<name>.mfst" */
    SdPartScan_Fold(&m, SDPARTSCAN_BASE_MANIFEST, 6u, true);
    SdPartScan_Fold(&m, SDPARTSCAN_NONE, 7u, false);
    ASSERT_EQ(m.base, (uint64_t)0x30u);
    ASSERT_EQ(m.part, (uint64_t)0x9u);
    SdPartScan_Fold(&m, SDPARTSCAN_PART_DATA, 63u, false);
    ASSERT_EQ(m.part, (uint64_t)0x8000000000000009ull);
    SdPartScan_Fold(&m, SDPARTSCAN_PART_DATA, 64u, false);     /* no bit: ignored */
    SdPartScan_Fold(&m, SDPARTSCAN_BASE_DATA, 64u, false);
    ASSERT_EQ(m.part, (uint64_t)0x8000000000000009ull);
    ASSERT_EQ(m.base, (uint64_t)0x30u);
}

/* ---- the walk with the mask folded in ------------------------------------ */

/* The probe must ask ONLY rotationPart: the other three are what the scan
 * replaced, and asking them is the ~0.93 s-per-candidate cost (#1367). */
static unsigned gAskedOther, gAskedRot;
static const char *gRotPresent, *gRotFault;
static SdDefName_Stat no_q_manifest(const char *c, void *x) { (void)c; (void)x; gAskedOther++; return SDDEFNAME_STAT_ABSENT; }
static SdDefName_Stat no_q_bucket(unsigned b, void *x) { (void)b; (void)x; gAskedOther++; return SDDEFNAME_STAT_ABSENT; }
static SdDefName_Stat no_q_data(unsigned b, const char *c, void *x) { (void)b; (void)c; (void)x; gAskedOther++; return SDDEFNAME_STAT_ABSENT; }
static SdDefName_Stat q_rot(const char *c, void *x) {
    (void)x;
    gAskedRot++;
    if (gRotFault != NULL && strcmp(c, gRotFault) == 0) { return SDDEFNAME_STAT_FAULT; }
    if (gRotPresent != NULL && strcmp(c, gRotPresent) == 0) { return SDDEFNAME_STAT_PRESENT; }
    return SDDEFNAME_STAT_ABSENT;
}
static const SdDefName_Checks kChecks = {
    no_q_manifest, no_q_bucket, no_q_data, q_rot, 0u, NULL
};
static void probe_reset(void) { gAskedOther = gAskedRot = 0u; gRotPresent = gRotFault = NULL; }

TEST(a_part_collision_advances_the_base_to_the_first_wholly_free_name) {
    char out[NAME_CAP];
    unsigned tried = 0;
    probe_reset();
    /* exp-1.csv exists (bit 0), exp_001-1.csv exists (bit 1), and exp_002.csv
     * exists as data (bit 2, from the base mask): the first wholly free name
     * is exp_003.csv. */
    SdPartScan_ProbeCtx pc = { &kChecks, 0x7u, 0u };
    ASSERT_EQ(SdDefName_WalkSequence("exp.csv", MAXCAND, SdPartScan_Probe, &pc,
                                     out, sizeof out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "exp_003.csv") == 0);
    ASSERT_EQ(tried, 4u);
    /* the counter IS the candidate index: one probe per candidate, in order */
    ASSERT_EQ(pc.next, tried);
    /* masked candidates ask nothing; the free one asks rotationPart only */
    ASSERT_EQ(gAskedRot, 1u);
    ASSERT_EQ(gAskedOther, 0u);
}

TEST(probe_rotation_part_answer_is_kept) {
    char out[NAME_CAP];
    probe_reset();
    gRotPresent = "exp_001.csv";        /* a recorded part of some session */
    SdPartScan_ProbeCtx pc = { &kChecks, 0x1u, 0u };
    ASSERT_EQ(SdDefName_WalkSequence("exp.csv", MAXCAND, SdPartScan_Probe, &pc,
                                     out, sizeof out, NULL), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "exp_002.csv") == 0);
    probe_reset();
    gRotFault = "exp_001.csv";          /* cannot answer: stop, never skip */
    SdPartScan_ProbeCtx pf = { &kChecks, 0x1u, 0u };
    ASSERT_EQ(SdDefName_WalkSequence("exp.csv", MAXCAND, SdPartScan_Probe, &pf,
                                     out, sizeof out, NULL), SDDEFNAME_WALK_FAULT);
    ASSERT_EQ(gAskedOther, 0u);
    const SdDefName_Checks noRot = { no_q_manifest, no_q_bucket, no_q_data, NULL, 0u, NULL };
    SdPartScan_ProbeCtx pn = { &noRot, 0u, 0u };
    ASSERT_EQ(SdPartScan_Probe("exp.csv", &pn), SDDEFNAME_CAND_FAULT);
}

TEST(no_part_collision_keeps_the_base) {
    char out[NAME_CAP];
    unsigned tried = 0;
    probe_reset();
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
                                      unsigned n, Fs *f, SdPartScan_Masks *maskOut) {
    SdPartScan_Dir d;
    const SdPartScan_Masks none = { 0u, 0u };
    SdPartScan_DirBegin(&d, none, inBucket);
    for (unsigned i = 0; i < n; i++) {
        SdPartScan_DirFeed(&d, q, names[i], strcmp(names[i], "P001") == 0);
    }
    if (maskOut != NULL) { *maskOut = d.masks; }
    char scratch[128];
    return SdPartScan_DirFinish(&d, q, dirPath, fs_stat, f, scratch, sizeof scratch);
}

TEST(scan_dir_grant_i_part_manifest_with_its_data_is_foreign) {
    const char *names[] = { "exp.csv", "exp.csv.mfst", "exp-1.csv", "exp-2.csv",
                            "exp-2.csv.mfst", "P001" };
    Fs f = { .exists = { "DAQiFi/exp-2.csv" }, .n = 1 };
    SdPartScan_Masks m = { 0u, 0u };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", names, 6, &f, &m), SDPARTSCAN_DIR_FOREIGN);
    ASSERT_EQ(m.part, (uint64_t)1u);
    ASSERT_EQ(m.base, (uint64_t)1u);      /* exp.csv and exp.csv.mfst */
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

TEST(scan_dir_grant_stat_fault_is_a_fault) {
    const char *names[] = { "exp-2.csv.mfst" };
    Fs f = { .n = 0, .faultPath = "DAQiFi/exp-2.csv" };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", names, 1, &f, NULL), SDPARTSCAN_DIR_FAULT);
}

TEST(scan_dir_grant_past_capacity_leaves_the_rest_to_the_open_time_check) {
    /* audit r4: nine orphan part manifests, no data files, refused START as
     * unreadable. Past SDPARTSCAN_PENDING_MAX the START pass no longer checks
     * early; the guard at the truncating open still does. */
    const char *many[] = { "exp-1.csv.mfst", "exp-2.csv.mfst", "exp-3.csv.mfst",
                           "exp-4.csv.mfst", "exp-5.csv.mfst", "exp-6.csv.mfst",
                           "exp-7.csv.mfst", "exp-8.csv.mfst", "exp-9.csv.mfst" };
    Fs g = { .n = 0 };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", many, 9, &g, NULL), SDPARTSCAN_DIR_CLEAR);
    ASSERT_EQ(g.nAsked, 8u);              /* the first eight are still checked */
    /* a foreign one among the first eight still answers FOREIGN */
    Fs h = { .exists = { "DAQiFi/exp-3.csv" }, .n = 1 };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", many, 9, &h, NULL), SDPARTSCAN_DIR_FOREIGN);
    Fs l = { .exists = { "DAQiFi/exp-8.csv" }, .n = 1 };   /* the last one held */
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", many, 9, &l, NULL), SDPARTSCAN_DIR_FOREIGN);
    /* the ninth is not checked at START... */
    Fs k = { .exists = { "DAQiFi/exp-9.csv" }, .n = 1 };
    ASSERT_EQ(scan_dir(&kGrant, false, "DAQiFi", many, 9, &k, NULL), SDPARTSCAN_DIR_CLEAR);
    /* ...and is refused when this session's rotation would truncate it */
    Fs o = { .exists = { "DAQiFi/exp-9.csv", "DAQiFi/exp-9.csv.mfst" }, .n = 2 };
    ASSERT_EQ(guard(&o, "DAQiFi/exp-9.csv"), SDPARTGUARD_FOREIGN);
}

TEST(scan_dir_without_grant_only_builds_the_mask) {
    const char *names[] = { "exp-2.csv.mfst", "exp.csv.mfst", "exp_001-1.csv" };
    Fs f = { .exists = { "DAQiFi/exp-2.csv" }, .n = 1 };
    SdPartScan_Masks m = { 0u, 0u };
    ASSERT_EQ(scan_dir(&kNoGrant, true, "DAQiFi/P001", names, 3, &f, &m),
              SDPARTSCAN_DIR_CLEAR);
    ASSERT_EQ(m.part, (uint64_t)0x3u);
    ASSERT_EQ(m.base, (uint64_t)0u);      /* exp.csv.mfst in a BUCKET */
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
    ASSERT_EQ(SdPartGuard_Check("DAQiFi/exp-3.csv", "DAQiFi", 6u, "exp.csv", fs_entry,
                                &f, tiny, sizeof tiny), SDPARTGUARD_FAULT);
    char scratch[128];
    ASSERT_EQ(SdPartGuard_Check("exp-3.csv", "DAQiFi", 6u, "exp.csv", fs_entry, &f,
                                scratch, sizeof scratch), SDPARTGUARD_FAULT);
    ASSERT_EQ(SdPartGuard_Check(NULL, "DAQiFi", 6u, "exp.csv", fs_entry, &f,
                                scratch, sizeof scratch), SDPARTGUARD_FAULT);
    ASSERT_EQ(SdPartGuard_Check("DAQiFi/exp-3.csv", "DAQiFi", 6u, "exp.csv", NULL,
                                &f, scratch, sizeof scratch), SDPARTGUARD_FAULT);
}

TEST(a_directory_takes_a_candidate_or_a_part_data_path_but_is_never_a_capture) {
    SdPartScan_Dir d;
    const SdPartScan_Masks none = { 0u, 0u };
    SdPartScan_DirBegin(&d, none, false);
    SdPartScan_DirFeed(&d, &kGrant, "exp_002.csv", true);
    SdPartScan_DirFeed(&d, &kGrant, "exp_003.csv.mfst", true);
    SdPartScan_DirFeed(&d, &kGrant, "exp-1.csv", true);          /* part DATA path */
    SdPartScan_DirFeed(&d, &kGrant, "exp_004-2.csv.mfst", true); /* blocks nothing */
    SdPartScan_DirFeed(&d, &kGrant, ".", true);
    ASSERT_EQ(d.masks.base, (uint64_t)0xCu);
    ASSERT_EQ(d.masks.part, (uint64_t)0x1u);
    ASSERT_EQ(d.nPending, 0u);
    ASSERT_TRUE(!d.sawBasePart);       /* never a capture: no ",1" bookkeeping */
}

TEST(a_directory_at_a_rotation_path_advances_the_base_past_it) {
    /* audit r5: file exp-1.csv and DIRECTORY exp_001-1.csv. exp_001.csv's
     * first rotation would find its path occupied and stop, so the walk must
     * pass it and take exp_002.csv. */
    SdPartScan_Dir d;
    const SdPartScan_Masks none = { 0u, 0u };
    SdPartScan_DirBegin(&d, none, false);
    SdPartScan_DirFeed(&d, &kNoGrant, "exp-1.csv", false);
    SdPartScan_DirFeed(&d, &kNoGrant, "exp_001-1.csv", true);
    ASSERT_EQ(d.masks.part, (uint64_t)0x3u);
    char out[NAME_CAP];
    probe_reset();
    SdPartScan_ProbeCtx pc = { &kChecks, d.masks.part | d.masks.base, 0u };
    ASSERT_EQ(SdDefName_WalkSequence("exp.csv", MAXCAND, SdPartScan_Probe, &pc,
                                     out, sizeof out, NULL), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "exp_002.csv") == 0);
}

/* ---- the scan + probe answer what SdDefName_CheckCandidate answers --------
 *
 * The mask-complete walk replaced CheckCandidate's per-candidate stats with
 * one directory scan. On a fake card of random names (files AND directories,
 * in the configured directory and in contiguous buckets), for EVERY candidate:
 * the probe over the BASE mask alone must give exactly CheckCandidate's
 * answer. (The PART mask is what #1367 adds on top: names CheckCandidate never
 * asked about.) The card's buckets are contiguous, as #689 creates them; with
 * a gap the START pass reads past it (SdPartScan_ReadPastAbsent) and
 * CheckCandidate stops, so the pass can only be stricter there, never laxer. */
#define EQ_DIRS 4u
#define EQ_MAX 24u
typedef struct {
    unsigned nDirs;                      /* 1 = configured dir only */
    const char *name[EQ_DIRS][EQ_MAX];
    bool isDir[EQ_DIRS][EQ_MAX];
    unsigned n[EQ_DIRS];
} EqCard;

static SdDefName_Stat eq_in(const EqCard *c, unsigned b, const char *name) {
    if (b >= c->nDirs) { return SDDEFNAME_STAT_ABSENT; }
    for (unsigned i = 0; i < c->n[b]; i++) {
        if (eq_fold(c->name[b][i], name)) { return SDDEFNAME_STAT_PRESENT; }
    }
    return SDDEFNAME_STAT_ABSENT;
}
static SdDefName_Stat eq_manifest(const char *cand, void *x) {
    char m[64];
    snprintf(m, sizeof m, "%s.mfst", cand);
    return eq_in(x, 0u, m);
}
static SdDefName_Stat eq_bucket(unsigned b, void *x) {
    return b < ((const EqCard *)x)->nDirs ? SDDEFNAME_STAT_PRESENT : SDDEFNAME_STAT_ABSENT;
}
static SdDefName_Stat eq_data(unsigned b, const char *cand, void *x) { return eq_in(x, b, cand); }
static SdDefName_Stat eq_rot(const char *cand, void *x) { (void)cand; (void)x; return SDDEFNAME_STAT_ABSENT; }

TEST(scan_masks_and_probe_agree_with_the_full_check_on_every_candidate) {
    static const char *const pool[] = {
        "exp.csv", "exp.csv.mfst", "EXP.CSV", "exp_001.csv", "exp_001.csv.mfst",
        "exp_002.csv", "EXP_003.CSV", "exp_003.csv.mfst", "exp_063.csv",
        "exp_064.csv", "exp_000.csv", "exp_0002.csv", "exp_004.bin",
        "exp_005.csv.mfst", "expx.csv", "exp-1.csv", "exp-2.csv.mfst",
        "exp_001-1.csv", "exp_007-3.csv.mfst", "other.csv", "exp", "exp_009",
        "exp.csv.mfst.mfst", "P001",
    };
    const unsigned npool = (unsigned)(sizeof pool / sizeof pool[0]);
    uint32_t seed = 0x1367u;
    unsigned compared = 0, taken = 0, free_ = 0;
    for (unsigned trial = 0; trial < 3000u; trial++) {
        EqCard card;
        memset(&card, 0, sizeof card);
        seed = seed * 1103515245u + 12345u;
        card.nDirs = 1u + (seed >> 16) % EQ_DIRS;
        for (unsigned b = 0; b < card.nDirs; b++) {
            seed = seed * 1103515245u + 12345u;
            const unsigned want = (seed >> 16) % 8u;
            for (unsigned i = 0; i < want && card.n[b] < EQ_MAX; i++) {
                seed = seed * 1103515245u + 12345u;
                card.name[b][card.n[b]] = pool[(seed >> 16) % npool];
                card.isDir[b][card.n[b]] = ((seed >> 8) % 5u) == 0u;
                card.n[b]++;
            }
        }
        SdPartScan_Masks m = { 0u, 0u };
        for (unsigned b = 0; b < card.nDirs; b++) {
            SdPartScan_Dir d;
            SdPartScan_DirBegin(&d, m, b != 0u);
            for (unsigned i = 0; i < card.n[b]; i++) {
                SdPartScan_DirFeed(&d, &kGrant, card.name[b][i], card.isDir[b][i]);
            }
            m = d.masks;
        }
        const SdDefName_Checks full = { eq_manifest, eq_bucket, eq_data, eq_rot,
                                        EQ_DIRS - 1u, &card };
        for (unsigned k = 0; k < MAXCAND; k++) {
            char cand[NAME_CAP];
            ASSERT_TRUE(SdDefName_Candidate(cand, sizeof cand, "exp.csv", k));
            SdPartScan_ProbeCtx pc = { &full, m.base, k };
            const SdDefName_Cand got = SdPartScan_Probe(cand, &pc);
            const SdDefName_Cand want = SdDefName_CheckCandidate(cand, &full);
            if (got != want) {
                printf("    trial %u candidate %s: scan %d, full check %d\n",
                       trial, cand, (int)got, (int)want);
            }
            ASSERT_EQ(got, want);
            compared++;
            if (want == SDDEFNAME_CAND_TAKEN) { taken++; } else { free_++; }
        }
    }
    /* the comparison is not vacuous: both answers occur, many times */
    ASSERT_TRUE(compared == 3000u * MAXCAND);
    ASSERT_TRUE(taken > 1000u);
    ASSERT_TRUE(free_ > 1000u);
}

/* ---- (i) across directories: a session named after part N whose FIRST file
 * #689 placed in a bucket (audit r2, blind leg). Its manifest is
 * "<configured dir>/exp-N.csv.mfst"; its data file is in the bucket. ------- */

static SdPartScan_DirVerdict scan_card(const SdPartScan_Query *q,
                                       const char *const *home, unsigned nHome,
                                       const char *const *bucket, unsigned nBucket,
                                       bool carry, Fs *f) {
    char scratch[128];
    const SdPartScan_Masks none = { 0u, 0u };
    SdPartScan_Dir d0;
    SdPartScan_DirBegin(&d0, none, false);
    for (unsigned i = 0; i < nHome; i++) { SdPartScan_DirFeed(&d0, q, home[i], false); }
    const SdPartScan_DirVerdict v0 = SdPartScan_DirFinish(&d0, q, "DAQiFi", fs_stat, f,
                                                          scratch, sizeof scratch);
    if (v0 != SDPARTSCAN_DIR_CLEAR) { return v0; }
    SdPartScan_Home h;
    SdPartScan_HomeFrom(&h, &d0);
    SdPartScan_Dir d1;
    SdPartScan_DirBegin(&d1, d0.masks, true);
    if (carry) { SdPartScan_DirSetHome(&d1, &h); }
    for (unsigned i = 0; i < nBucket; i++) { SdPartScan_DirFeed(&d1, q, bucket[i], false); }
    return SdPartScan_DirFinish(&d1, q, "DAQiFi/P001", fs_stat, f, scratch, sizeof scratch);
}

TEST(scan_grant_i_first_file_of_a_part_named_session_in_a_bucket_is_foreign) {
    const char *home[] = { "exp-2.csv.mfst", "other.csv" };
    const char *bucket[] = { "exp-2.csv" };
    Fs f = { .n = 0 };   /* DAQiFi/exp-2.csv is absent: the data is in P001 */
    ASSERT_EQ(scan_card(&kGrant, home, 2, bucket, 1, true, &f), SDPARTSCAN_DIR_FOREIGN);
    ASSERT_TRUE(was_asked(&f, "DAQiFi/exp-2.csv"));   /* same-dir (i) still asked */
}

TEST(scan_grant_i_carry_matches_only_the_carried_part_and_only_under_a_grant) {
    const char *home[] = { "exp-2.csv.mfst" };
    const char *other[] = { "exp-3.csv", "exp_001-2.csv", "exp-2.bin" };
    Fs f = { .n = 0 };
    ASSERT_EQ(scan_card(&kGrant, home, 1, other, 3, true, &f), SDPARTSCAN_DIR_CLEAR);
    const char *bucket[] = { "EXP-2.CSV" };            /* FAT folds case */
    Fs g = { .n = 0 };
    ASSERT_EQ(scan_card(&kGrant, home, 1, bucket, 1, true, &g), SDPARTSCAN_DIR_FOREIGN);
    Fs h = { .n = 0 };
    ASSERT_EQ(scan_card(&kNoGrant, home, 1, bucket, 1, true, &h), SDPARTSCAN_DIR_CLEAR);
    /* the carry is what finds it: without it the bucket alone is clear */
    Fs k = { .n = 0 };
    ASSERT_EQ(scan_card(&kGrant, home, 1, bucket, 1, false, &k), SDPARTSCAN_DIR_CLEAR);
}

TEST(scan_home_carries_the_configured_dirs_part_manifests_only) {
    SdPartScan_Dir d;
    const SdPartScan_Masks none = { 0u, 0u };
    SdPartScan_DirBegin(&d, none, false);
    SdPartScan_DirFeed(&d, &kGrant, "exp-4.csv.mfst", false);
    SdPartScan_DirFeed(&d, &kGrant, "exp-9.csv.mfst", false);
    SdPartScan_DirFeed(&d, &kGrant, "exp_002-5.csv.mfst", false);   /* a successor's */
    SdPartScan_Home h;
    SdPartScan_HomeFrom(&h, &d);
    ASSERT_EQ(h.n, 2u);
    ASSERT_EQ(h.idx[0], 4u);
    ASSERT_EQ(h.idx[1], 9u);
}

TEST(row_L3_iii_first_file_of_a_part_named_session_in_a_bucket_is_foreign) {
    /* a session named exp-1.csv in DAQiFi: manifest DAQiFi/exp-1.csv.mfst,
     * first file placed in P001. Our ",1" rotation reaches DAQiFi/P001/exp-1.csv. */
    Fs f = { .exists = { "DAQiFi/exp-1.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&f, "DAQiFi/P001/exp-1.csv"), SDPARTGUARD_FOREIGN);
    ASSERT_TRUE(was_asked(&f, "DAQiFi/P001/exp-1.csv.mfst"));   /* (i) first */
    ASSERT_TRUE(was_asked(&f, "DAQiFi/exp-1.csv.mfst"));        /* then (iii) */
    Fs g = { .exists = { "daqifi/EXP-1.CSV.MFST" }, .n = 1 };   /* FAT folds case */
    ASSERT_EQ(guard(&g, "DAQiFi/P001/exp-1.csv"), SDPARTGUARD_FOREIGN);
    Fs k = { .faultPath = "DAQiFi/exp-1.csv.mfst" };
    ASSERT_EQ(guard(&k, "DAQiFi/P001/exp-1.csv"), SDPARTGUARD_FAULT);
}

TEST(row_L3_iii_own_first_file_in_a_bucket_is_not_its_own_foreign) {
    /* our ",1" re-run: our first file was placed in P001 and our manifest is
     * DAQiFi/exp.csv.mfst -- (iii) must not read our own manifest as foreign */
    Fs f = { .exists = { "DAQiFi/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&f, "DAQiFi/P001/exp.csv"), SDPARTGUARD_ALLOW);
    ASSERT_TRUE(!was_asked(&f, "DAQiFi/exp.csv.mfst"));        /* own manifest never read */
    ASSERT_EQ(f.nAsked, 1u);          /* (i) only: "exp" is not a part name, so no (ii) */
    Fs g = { .exists = { "DAQiFi/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&g, "DAQiFi/P001/EXP.CSV"), SDPARTGUARD_ALLOW);
}

TEST(row_L1_iii_is_not_asked_in_the_configured_dir) {
    Fs f = { .n = 0 };
    ASSERT_EQ(guard(&f, "DAQiFi/exp-3.csv"), SDPARTGUARD_ALLOW);
    ASSERT_EQ(f.nAsked, 1u);                  /* (i) only: (iii) would repeat it */
}

TEST(row_L3_ii_first_file_that_is_a_part_of_a_session_configured_in_its_bucket) {
    /* audit r3: a session configured at DAQiFi/P001 named exp.csv rotated once,
     * leaving DAQiFi/P001/exp-1.csv recorded in DAQiFi/P001/exp.csv.mfst. Our
     * ",1" session named exp-1.csv has its first file placed in P001: (i) and
     * (iii) both miss, and the owner of the leaf is exp.csv. */
    Fs f = { .exists = { "DAQiFi/P001/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard_named(&f, "DAQiFi/P001/exp-1.csv", "exp-1.csv"), SDPARTGUARD_FOREIGN);
    ASSERT_TRUE(was_asked(&f, "DAQiFi/P001/exp.csv.mfst"));
    Fs g = { .exists = { "daqifi/p001/EXP.CSV.MFST" }, .n = 1 };   /* FAT folds case */
    ASSERT_EQ(guard_named(&g, "DAQiFi/P001/exp-1.csv", "exp-1.csv"), SDPARTGUARD_FOREIGN);
    Fs k = { .faultPath = "DAQiFi/P001/exp.csv.mfst" };
    ASSERT_EQ(guard_named(&k, "DAQiFi/P001/exp-1.csv", "exp-1.csv"), SDPARTGUARD_FAULT);
    Fs n = { .exists = { "DAQiFi/P001/exp.mfst" }, .n = 1 };       /* no extension */
    ASSERT_EQ(guard_named(&n, "DAQiFi/P001/exp-1", "exp-1"), SDPARTGUARD_FOREIGN);
    Fs d = { .exists = { "DAQiFi/P001/a.b.csv.mfst" }, .n = 1 };   /* dot in the stem */
    ASSERT_EQ(guard_named(&d, "DAQiFi/P001/a.b-2.csv", "a.b-2.csv"), SDPARTGUARD_FOREIGN);
    Fs m = { .exists = { "DAQiFi/P001/exp.c-v.mfst" }, .n = 1 };   /* '-' in the extension */
    ASSERT_EQ(guard_named(&m, "DAQiFi/P001/exp-3.c-v", "exp-3.c-v"), SDPARTGUARD_FOREIGN);
}

TEST(row_L3_ii_splits_the_leaf_at_its_last_dash_and_only_on_an_emitted_index) {
    /* our own part 2 of exp-1.csv: its owner is exp-1.csv, never exp.csv */
    Fs f = { .exists = { "DAQiFi/P001/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard_named(&f, "DAQiFi/P001/exp-1-2.csv", "exp-1.csv"), SDPARTGUARD_ALLOW);
    ASSERT_TRUE(was_asked(&f, "DAQiFi/P001/exp-1.csv.mfst"));
    ASSERT_FALSE(was_asked(&f, "DAQiFi/P001/exp.csv.mfst"));
    /* no session emits a padded, zero, or empty index, so these leaves have no
     * owner and only (i) is asked */
    const char *notParts[] = { "exp-01.csv", "exp-0.csv", "exp-.csv", "exp-1x.csv" };
    for (unsigned i = 0; i < sizeof notParts / sizeof notParts[0]; i++) {
        char t[64];
        snprintf(t, sizeof t, "DAQiFi/P001/%s", notParts[i]);
        Fs g = { .exists = { "DAQiFi/P001/exp.csv.mfst" }, .n = 1 };
        ASSERT_EQ(guard_named(&g, t, notParts[i]), SDPARTGUARD_ALLOW);
        ASSERT_EQ(g.nAsked, 1u);
    }
}

TEST(mode_a_grant_never_walks_and_a_user_name_may_advance) {
    /* onDefault, firstOpen, granted, bench, resuming, rotating */
    ASSERT_EQ(SdName_ModeFor(false, true, true, false, false, false), SDNAME_MODE_GRANT_CHECK);
    ASSERT_EQ(SdName_ModeFor(false, true, false, false, false, false), SDNAME_MODE_USER_ADVANCE);
    ASSERT_EQ(SdName_ModeFor(true, true, false, false, false, false), SDNAME_MODE_DEFAULT_WALK);
    ASSERT_EQ(SdName_ModeFor(false, false, true, false, false, false), SDNAME_MODE_NONE);
}

TEST(a_directory_at_a_manifest_path_is_not_a_manifest) {
    /* audit r6: an empty DIRECTORY named exp-1.csv.mfst beside a ",1"
     * re-run's own part 1. The START pass ignores it (SdPartScan_DirFeed),
     * so the guard must too, or the re-run is refused at its first rotation. */
    Fs f = { .dirs = { "DAQiFi/exp-1.csv.mfst" }, .nd = 1 };
    ASSERT_EQ(guard(&f, "DAQiFi/exp-1.csv"), SDPARTGUARD_ALLOW);
    ASSERT_TRUE(was_asked(&f, "DAQiFi/exp-1.csv.mfst"));
    /* a bucket target: (i), (iii) and (ii) each meet a directory */
    Fs b = { .dirs = { "DAQiFi/P001/exp-1.csv.mfst", "DAQiFi/exp-1.csv.mfst",
                       "DAQiFi/P001/exp.csv.mfst" }, .nd = 3 };
    ASSERT_EQ(guard(&b, "DAQiFi/P001/exp-1.csv"), SDPARTGUARD_ALLOW);
    ASSERT_EQ(b.nAsked, 3u);
    /* the same three paths as FILES are each a manifest */
    Fs c1 = { .exists = { "DAQiFi/P001/exp-1.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&c1, "DAQiFi/P001/exp-1.csv"), SDPARTGUARD_FOREIGN);
    Fs c2 = { .exists = { "DAQiFi/exp-1.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&c2, "DAQiFi/P001/exp-1.csv"), SDPARTGUARD_FOREIGN);
    Fs c3 = { .exists = { "DAQiFi/P001/exp.csv.mfst" }, .n = 1 };
    ASSERT_EQ(guard(&c3, "DAQiFi/P001/exp-1.csv"), SDPARTGUARD_FOREIGN);
    /* and a fault at any of them is still a fault */
    Fs k = { .faultPath = "DAQiFi/exp-1.csv.mfst" };
    ASSERT_EQ(guard(&k, "DAQiFi/P001/exp-1.csv"), SDPARTGUARD_FAULT);
}

TEST(the_start_pass_reads_past_a_bucket_gap_but_not_past_a_missing_configured_dir) {
    /* audit r6: stopping at a deleted P001 missed exp_001-2.csv in P002 and
     * chose exp_001.csv, whose second rotation was then refused. */
    ASSERT_FALSE(SdPartScan_ReadPastAbsent(0u));
    for (unsigned b = 1u; b <= 64u; b++) {
        ASSERT_TRUE(SdPartScan_ReadPastAbsent(b));
    }
}

int main(void) {
    printf("=== #1367 part-name scan and ',1' foreign-part test ===\n");
    RUN(classify_part_names_of_the_base_and_its_successors);
    RUN(classify_refuses_names_no_session_of_this_family_writes);
    RUN(classify_a_base_with_no_extension);
    RUN(classify_the_candidates_own_data_file);
    RUN(fold_splits_part_names_from_the_candidate_itself);
    RUN(a_directory_takes_a_candidate_or_a_part_data_path_but_is_never_a_capture);
    RUN(a_directory_at_a_rotation_path_advances_the_base_past_it);
    RUN(a_directory_at_a_manifest_path_is_not_a_manifest);
    RUN(the_start_pass_reads_past_a_bucket_gap_but_not_past_a_missing_configured_dir);
    RUN(probe_rotation_part_answer_is_kept);
    RUN(scan_masks_and_probe_agree_with_the_full_check_on_every_candidate);
    RUN(a_part_collision_advances_the_base_to_the_first_wholly_free_name);
    RUN(no_part_collision_keeps_the_base);
    RUN(every_candidate_part_taken_is_exhausted_not_a_reuse);
    RUN(scan_dir_grant_i_part_manifest_with_its_data_is_foreign);
    RUN(scan_dir_grant_i_part_manifest_without_its_data_is_clear);
    RUN(scan_dir_grant_ii_same_name_session_in_a_bucket_is_foreign);
    RUN(scan_dir_grant_stat_fault_is_a_fault);
    RUN(scan_dir_grant_past_capacity_leaves_the_rest_to_the_open_time_check);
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
    RUN(scan_grant_i_first_file_of_a_part_named_session_in_a_bucket_is_foreign);
    RUN(scan_grant_i_carry_matches_only_the_carried_part_and_only_under_a_grant);
    RUN(scan_home_carries_the_configured_dirs_part_manifests_only);
    RUN(row_L3_iii_first_file_of_a_part_named_session_in_a_bucket_is_foreign);
    RUN(row_L3_iii_own_first_file_in_a_bucket_is_not_its_own_foreign);
    RUN(row_L1_iii_is_not_asked_in_the_configured_dir);
    RUN(row_L3_ii_first_file_that_is_a_part_of_a_session_configured_in_its_bucket);
    RUN(row_L3_ii_splits_the_leaf_at_its_last_dash_and_only_on_an_emitted_index);
    RUN(mode_a_grant_never_walks_and_a_user_name_may_advance);
    return TEST_SUMMARY();
}
