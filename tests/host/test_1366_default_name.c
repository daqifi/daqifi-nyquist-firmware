/*
 * test_1366_default_name.c -- #1366: on the default name, a new session takes
 * the next free session name instead of being refused.
 *
 * Compiles the REAL firmware/src/Util/SdDefaultName.h, which the firmware's
 * open path calls (sd_card_manager.c: SdDefName_ShouldWalk, then
 * SdDefName_WalkSequence over SdDefName_CheckCandidate). Only the four
 * individual filesystem questions are firmware-side; here they answer from a
 * fake card, so every case below runs the same decision code the device runs.
 *
 * WHAT THIS CANNOT SEE: that sd_card_manager.c wires those four questions to
 * the right paths, commits the chosen name under the SD:FILE lock, or routes a
 * refusal into the gate. The bench companion test (daqifi-python-test-suite
 * test_924_sd_manifest.py) covers that end to end.
 */
#include <stdio.h>
#include <string.h>
#include "test_framework.h"
#include "SdDefaultName.h"
#include "SdPartScan.h"   /* #1367: SdName_ModeFor replaced SdDefName_ShouldWalk */

#define DEFAULT_BASE "default.bin"
#define WALK_MAX 64u   /* SD_CARD_MANAGER_DEFAULT_NAME_MAX on the device */
#define NAME_CAP 41u   /* SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1 */

/* ---- fake card ---------------------------------------------------------- */

#define MAXE 160

typedef struct {
    const char *manifests[MAXE];      /* session names that have a manifest */
    unsigned    nManifests;
    struct { unsigned bucket; const char *name; } data[MAXE];
    unsigned    nData;
    bool        bucketExists[8];      /* index 1..7; bucket 0 always exists */
    const char *rotationParts[MAXE];  /* names recorded as another session's part */
    unsigned    nRotation;
    /* fault injection: which question, and for which name (NULL = any) */
    enum { F_NONE, F_MANIFEST, F_BUCKETDIR, F_DATA, F_ROTATION } faultKind;
    const char *faultName;
    unsigned    faultBucket;
    unsigned    calls;                /* questions asked, for the early-exit cases */
} Card;

static bool in_list(const char *const *list, unsigned n, const char *name) {
    for (unsigned i = 0; i < n; i++) {
        if (strcmp(list[i], name) == 0) { return true; }
    }
    return false;
}

static bool fault_here(const Card *c, int kind, const char *name, unsigned bucket) {
    if ((int)c->faultKind != kind) { return false; }
    if (kind == F_BUCKETDIR || kind == F_DATA) {
        if (bucket != c->faultBucket) { return false; }
    }
    return (c->faultName == NULL) || (name != NULL && strcmp(c->faultName, name) == 0);
}

static SdDefName_Stat q_manifest(const char *cand, void *ctx) {
    Card *c = ctx; c->calls++;
    if (fault_here(c, F_MANIFEST, cand, 0)) { return SDDEFNAME_STAT_FAULT; }
    return in_list(c->manifests, c->nManifests, cand) ? SDDEFNAME_STAT_PRESENT
                                                      : SDDEFNAME_STAT_ABSENT;
}

static SdDefName_Stat q_bucketDir(unsigned b, void *ctx) {
    Card *c = ctx; c->calls++;
    if (fault_here(c, F_BUCKETDIR, NULL, b)) { return SDDEFNAME_STAT_FAULT; }
    return (b < 8u && c->bucketExists[b]) ? SDDEFNAME_STAT_PRESENT : SDDEFNAME_STAT_ABSENT;
}

static SdDefName_Stat q_data(unsigned b, const char *cand, void *ctx) {
    Card *c = ctx; c->calls++;
    if (fault_here(c, F_DATA, cand, b)) { return SDDEFNAME_STAT_FAULT; }
    for (unsigned i = 0; i < c->nData; i++) {
        if (c->data[i].bucket == b && strcmp(c->data[i].name, cand) == 0) {
            return SDDEFNAME_STAT_PRESENT;
        }
    }
    return SDDEFNAME_STAT_ABSENT;
}

static SdDefName_Stat q_rotation(const char *cand, void *ctx) {
    Card *c = ctx; c->calls++;
    if (fault_here(c, F_ROTATION, cand, 0)) { return SDDEFNAME_STAT_FAULT; }
    return in_list(c->rotationParts, c->nRotation, cand) ? SDDEFNAME_STAT_PRESENT
                                                         : SDDEFNAME_STAT_ABSENT;
}

static SdDefName_Checks checks_for(Card *c) {
    SdDefName_Checks k = { q_manifest, q_bucketDir, q_data, q_rotation, 7u, c };
    return k;
}

static void add_data(Card *c, unsigned bucket, const char *name) {
    c->data[c->nData].bucket = bucket;
    c->data[c->nData].name = name;
    c->nData++;
}

/* One session's worth of files, as the device leaves them: data + manifest. */
static void add_session(Card *c, const char *name) {
    add_data(c, 0u, name);
    c->manifests[c->nManifests++] = name;
}

static SdDefName_Walk walk(Card *c, char *out, unsigned *tried) {
    SdDefName_Checks k = checks_for(c);
    return SdDefName_WalkSequence(DEFAULT_BASE, WALK_MAX, SdDefName_ProbeWithChecks,
                                  &k, out, NAME_CAP, tried);
}

/* ---- candidate names ---------------------------------------------------- */

TEST(candidate_sequence_spells_session_names) {
    char out[NAME_CAP];
    ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, DEFAULT_BASE, 0));
    ASSERT_TRUE(strcmp(out, "default.bin") == 0);
    ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, DEFAULT_BASE, 1));
    ASSERT_TRUE(strcmp(out, "default_001.bin") == 0);
    ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, DEFAULT_BASE, 63));
    ASSERT_TRUE(strcmp(out, "default_063.bin") == 0);
    ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, DEFAULT_BASE, 999));
    ASSERT_TRUE(strcmp(out, "default_999.bin") == 0);
    ASSERT_FALSE(SdDefName_Candidate(out, sizeof out, DEFAULT_BASE, 1000));
    ASSERT_TRUE(out[0] == '\0');
}

/* The design rule from the issue: "<stem>-<N><ext>" is part N of a "<stem><ext>"
 * session, so a generated SESSION name must never end in "-<digits>". */
TEST(no_candidate_ends_in_dash_digits_or_is_a_manifest_name) {
    char out[NAME_CAP];
    for (unsigned k = 0; k <= SDDEFNAME_INDEX_MAX; k++) {
        ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, DEFAULT_BASE, k));
        const char *dot = strrchr(out, '.');
        ASSERT_TRUE(dot != NULL && strcmp(dot, ".bin") == 0);
        ASSERT_TRUE(strchr(out, '-') == NULL);
        ASSERT_TRUE(strstr(out, ".mfst") == NULL);
    }
}

TEST(candidate_edge_bases) {
    char out[NAME_CAP];
    ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, "log", 2));
    ASSERT_TRUE(strcmp(out, "log_002") == 0);
    ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, ".hidden", 2));
    ASSERT_TRUE(strcmp(out, ".hidden_002") == 0);
    ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, "a.b.csv", 3));
    ASSERT_TRUE(strcmp(out, "a.b_003.csv") == 0);
    ASSERT_FALSE(SdDefName_Candidate(out, sizeof out, "dir/x.bin", 1));
    ASSERT_FALSE(SdDefName_Candidate(out, sizeof out, "", 0));
    ASSERT_FALSE(SdDefName_Candidate(out, sizeof out, NULL, 0));
    /* exactly fits / one short */
    char small[16];
    ASSERT_TRUE(SdDefName_Candidate(small, sizeof small, DEFAULT_BASE, 1));   /* 15 + NUL */
    ASSERT_FALSE(SdDefName_Candidate(small, 15u, DEFAULT_BASE, 1));
    ASSERT_TRUE(small[0] == '\0');
}

/* ---- the fold ----------------------------------------------------------- */

TEST(fold_present_is_conclusive_and_fault_is_never_free) {
    ASSERT_EQ(SdDefName_Fold(SDDEFNAME_CAND_FREE, SDDEFNAME_STAT_ABSENT), SDDEFNAME_CAND_FREE);
    ASSERT_EQ(SdDefName_Fold(SDDEFNAME_CAND_FREE, SDDEFNAME_STAT_PRESENT), SDDEFNAME_CAND_TAKEN);
    ASSERT_EQ(SdDefName_Fold(SDDEFNAME_CAND_FREE, SDDEFNAME_STAT_FAULT), SDDEFNAME_CAND_FAULT);
    ASSERT_EQ(SdDefName_Fold(SDDEFNAME_CAND_FAULT, SDDEFNAME_STAT_ABSENT), SDDEFNAME_CAND_FAULT);
    ASSERT_EQ(SdDefName_Fold(SDDEFNAME_CAND_FAULT, SDDEFNAME_STAT_PRESENT), SDDEFNAME_CAND_TAKEN);
    ASSERT_EQ(SdDefName_Fold(SDDEFNAME_CAND_TAKEN, SDDEFNAME_STAT_FAULT), SDDEFNAME_CAND_TAKEN);
    ASSERT_EQ(SdDefName_Fold(SDDEFNAME_CAND_TAKEN, SDDEFNAME_STAT_ABSENT), SDDEFNAME_CAND_TAKEN);
}

/* ---- the walk (the issue's host-test list) ------------------------------- */

TEST(empty_card_first_candidate_is_free) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried = 99;
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default.bin") == 0);
    ASSERT_EQ(tried, 1u);
}

TEST(second_session_takes_next_name_third_the_one_after) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    add_session(&c, "default.bin");
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default_001.bin") == 0);
    ASSERT_EQ(tried, 2u);
    add_session(&c, "default_001.bin");
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default_002.bin") == 0);
    ASSERT_EQ(tried, 3u);
}

/* A gap is reused: deleting an old default session frees its name. */
TEST(deleted_session_name_is_reused_lowest_first) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    add_session(&c, "default.bin");
    add_session(&c, "default_002.bin");
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default_001.bin") == 0);
}

TEST(manifest_alone_takes_a_name) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    c.manifests[c.nManifests++] = "default.bin";       /* data file deleted, manifest left */
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default_001.bin") == 0);
}

TEST(data_file_alone_takes_a_name) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    add_data(&c, 0u, "default.bin");                    /* pre-#924 session, no manifest */
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default_001.bin") == 0);
}

TEST(data_in_an_existing_bucket_takes_a_name) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    c.bucketExists[1] = true; c.bucketExists[2] = true;
    add_data(&c, 2u, "default.bin");
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default_001.bin") == 0);
}

/* Same boundary as the open path's #689 pre-walk: buckets are scanned up to
 * the first missing bucket directory, no further. */
TEST(bucket_scan_stops_at_first_missing_bucket) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    c.bucketExists[2] = true;                           /* P001 missing, P002 present */
    add_data(&c, 2u, "default.bin");
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default.bin") == 0);
}

TEST(recorded_rotation_part_takes_a_name) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    c.rotationParts[c.nRotation++] = "default.bin";
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default_001.bin") == 0);
}

TEST(all_candidates_taken_is_exhausted) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    static char names[WALK_MAX][NAME_CAP];
    for (unsigned k = 0; k < WALK_MAX; k++) {
        ASSERT_TRUE(SdDefName_Candidate(names[k], NAME_CAP, DEFAULT_BASE, k));
        add_session(&c, names[k]);
    }
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_EXHAUSTED);
    ASSERT_EQ(tried, WALK_MAX);
    ASSERT_TRUE(strcmp(out, "default_063.bin") == 0);  /* last probed, for the log */
}

TEST(manifest_stat_fault_refuses_and_names_the_candidate) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    c.faultKind = F_MANIFEST; c.faultName = "default.bin";
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FAULT);
    ASSERT_TRUE(strcmp(out, "default.bin") == 0);
    ASSERT_EQ(tried, 1u);
}

/* A fault on a LATER candidate, after earlier ones were taken, still refuses:
 * the walk never skips a name it could not check. */
TEST(fault_on_later_candidate_refuses_not_skips) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    add_session(&c, "default.bin");
    c.faultKind = F_DATA; c.faultName = "default_001.bin"; c.faultBucket = 0u;
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FAULT);
    ASSERT_TRUE(strcmp(out, "default_001.bin") == 0);
    ASSERT_EQ(tried, 2u);
}

TEST(bucket_dir_fault_refuses) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    c.faultKind = F_BUCKETDIR; c.faultBucket = 1u;
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FAULT);
}

TEST(rotation_check_fault_refuses) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    c.faultKind = F_ROTATION; c.faultName = NULL;
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FAULT);
}

/* A fault that is outweighed by a conclusive PRESENT does not refuse: the
 * candidate is taken whatever the faulting check would have said. */
TEST(fault_outweighed_by_present_advances) {
    Card c = {0}; char out[NAME_CAP]; unsigned tried;
    c.faultKind = F_MANIFEST; c.faultName = "default.bin";
    add_data(&c, 0u, "default.bin");
    ASSERT_EQ(walk(&c, out, &tried), SDDEFNAME_WALK_FREE);
    ASSERT_TRUE(strcmp(out, "default_001.bin") == 0);
}

/* The first PRESENT ends the candidate's check: no further questions. */
TEST(present_manifest_ends_the_check_early) {
    Card c = {0};
    c.manifests[c.nManifests++] = "default.bin";
    SdDefName_Checks k = checks_for(&c);
    ASSERT_EQ(SdDefName_CheckCandidate("default.bin", &k), SDDEFNAME_CAND_TAKEN);
    ASSERT_EQ(c.calls, 1u);
}

TEST(missing_question_is_a_fault_not_free) {
    Card c = {0};
    SdDefName_Checks k = checks_for(&c);
    k.rotationPart = NULL;
    ASSERT_EQ(SdDefName_CheckCandidate("default.bin", &k), SDDEFNAME_CAND_FAULT);
    ASSERT_EQ(SdDefName_CheckCandidate("default.bin", NULL), SDDEFNAME_CAND_FAULT);
    char out[NAME_CAP];
    ASSERT_EQ(SdDefName_WalkSequence(DEFAULT_BASE, WALK_MAX, NULL, NULL, out, sizeof out, NULL),
              SDDEFNAME_WALK_FAULT);
}

/* ---- when the walk runs at all ------------------------------------------ */

TEST(walk_runs_only_on_default_first_open_without_grant) {
    /* #1367 generalised SdDefName_ShouldWalk into SdName_ModeFor; the #1366
     * cases keep their meaning: only DEFAULT_WALK walks the default name.
     * onDefault, firstOpen, granted, bench, resuming, rotating */
    ASSERT_EQ(SdName_ModeFor(true, true, false, false, false, false), SDNAME_MODE_DEFAULT_WALK);
    /* explicit SD:FILE (even "default.bin") clears onDefault: not the default walk */
    ASSERT_EQ(SdName_ModeFor(false, true, false, false, false, false), SDNAME_MODE_USER_ADVANCE);
    /* ",1" grant: overwrite, never advance */
    ASSERT_EQ(SdName_ModeFor(true, true, true, false, false, false), SDNAME_MODE_GRANT_CHECK);
    ASSERT_EQ(SdName_ModeFor(false, true, true, false, false, false), SDNAME_MODE_GRANT_CHECK);
    /* SD:BENCHmark scratch name has its own walk */
    ASSERT_EQ(SdName_ModeFor(true, true, false, true, false, false), SDNAME_MODE_NONE);
    ASSERT_EQ(SdName_ModeFor(false, true, true, true, false, false), SDNAME_MODE_NONE);
    /* rotation part and error recovery keep the session's name */
    ASSERT_EQ(SdName_ModeFor(true, false, false, false, false, false), SDNAME_MODE_NONE);
    ASSERT_EQ(SdName_ModeFor(false, true, true, false, true, false), SDNAME_MODE_NONE);
    ASSERT_EQ(SdName_ModeFor(false, true, true, false, false, true), SDNAME_MODE_NONE);
}

/* ---- #1426: which names SD:FILE may put back on the default mode -------- */

static bool seq(const char *name, unsigned max) {
    return SdDefName_IsSequenceName(name, strlen(name), DEFAULT_BASE, max);
}

TEST(sequence_name_accepts_exactly_what_the_walk_spells) {
    /* Every name the walk can commit is accepted, by the walk's own spelling,
     * and the first one past the bound is not. */
    char out[NAME_CAP];
    for (unsigned k = 0u; k < WALK_MAX; k++) {
        ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, DEFAULT_BASE, k));
        ASSERT_TRUE(seq(out, WALK_MAX));
    }
    ASSERT_TRUE(SdDefName_Candidate(out, sizeof out, DEFAULT_BASE, WALK_MAX));
    ASSERT_FALSE(seq(out, WALK_MAX));
    ASSERT_FALSE(seq("default.bin", 0u));      /* no candidates at all */
}

TEST(sequence_name_refuses_near_misses) {
    ASSERT_FALSE(seq("default_000.bin", WALK_MAX));   /* index 0 is the base */
    ASSERT_FALSE(seq("default_1.bin", WALK_MAX));
    ASSERT_FALSE(seq("default_0001.bin", WALK_MAX));
    ASSERT_FALSE(seq("default_00a.bin", WALK_MAX));
    ASSERT_FALSE(seq("default-001.bin", WALK_MAX));   /* a rotation part's form */
    ASSERT_FALSE(seq("default_001.csv", WALK_MAX));
    ASSERT_FALSE(seq("Default.bin", WALK_MAX));       /* exact: the reply is verbatim */
    ASSERT_FALSE(seq("DEFAULT_001.BIN", WALK_MAX));
    ASSERT_FALSE(seq("default.bin ", WALK_MAX));
    ASSERT_FALSE(seq("sub/default.bin", WALK_MAX));
    ASSERT_FALSE(seq("foo.bin", WALK_MAX));
    ASSERT_FALSE(seq("default", WALK_MAX));
    ASSERT_FALSE(SdDefName_IsSequenceName("default.bin", 0u, DEFAULT_BASE, WALK_MAX));
    ASSERT_FALSE(SdDefName_IsSequenceName(NULL, 11u, DEFAULT_BASE, WALK_MAX));
    ASSERT_FALSE(SdDefName_IsSequenceName("default.bin", 11u, NULL, WALK_MAX));
    /* longer than any SD:FILE name: refused, never read past the buffer */
    const char longname[] = "default_001.bin_and_then_a_great_deal_more_text_x";
    ASSERT_FALSE(SdDefName_IsSequenceName(longname, sizeof longname - 1u,
                                          DEFAULT_BASE, WALK_MAX));
}

TEST(sequence_name_uses_the_length_not_a_terminator) {
    /* The setter's operand points into the command buffer with no NUL. */
    const char buf[] = "default_001.bin\",0,1";
    ASSERT_TRUE(SdDefName_IsSequenceName(buf, 15u, DEFAULT_BASE, WALK_MAX));
    ASSERT_FALSE(SdDefName_IsSequenceName(buf, 12u, DEFAULT_BASE, WALK_MAX));   /* "default_001." */
    ASSERT_FALSE(SdDefName_IsSequenceName(buf, 16u, DEFAULT_BASE, WALK_MAX));   /* takes the quote */
    const char base_then[] = "default.bin\",0,1";
    ASSERT_TRUE(SdDefName_IsSequenceName(base_then, 11u, DEFAULT_BASE, WALK_MAX));
    ASSERT_FALSE(SdDefName_IsSequenceName(base_then, 12u, DEFAULT_BASE, WALK_MAX));
}

TEST(sequence_name_for_a_base_without_extension) {
    ASSERT_TRUE(SdDefName_IsSequenceName("log", 3u, "log", 10u));
    ASSERT_TRUE(SdDefName_IsSequenceName("log_009", 7u, "log", 10u));
    ASSERT_FALSE(SdDefName_IsSequenceName("log_010", 7u, "log", 10u));
    ASSERT_TRUE(SdDefName_IsSequenceName(".bin_002", 8u, ".bin", 10u));
}

TEST(default_restorable_needs_no_grant_and_a_sequence_name) {
    ASSERT_TRUE(SdFile_DefaultRestorable("default.bin", 11u, 0, DEFAULT_BASE, WALK_MAX));
    ASSERT_TRUE(SdFile_DefaultRestorable("default_001.bin", 15u, 0, DEFAULT_BASE, WALK_MAX));
    /* a default-mode device never reports a grant */
    ASSERT_FALSE(SdFile_DefaultRestorable("default.bin", 11u, 1, DEFAULT_BASE, WALK_MAX));
    ASSERT_FALSE(SdFile_DefaultRestorable("default.bin", 11u, 2, DEFAULT_BASE, WALK_MAX));
    /* a chosen name may not be marked default */
    ASSERT_FALSE(SdFile_DefaultRestorable("foo.bin", 7u, 0, DEFAULT_BASE, WALK_MAX));
    ASSERT_FALSE(SdFile_DefaultRestorable("", 0u, 0, DEFAULT_BASE, WALK_MAX));
}

int main(void) {
    printf("=== #1366 default session name walk ===\n");
    RUN(candidate_sequence_spells_session_names);
    RUN(no_candidate_ends_in_dash_digits_or_is_a_manifest_name);
    RUN(candidate_edge_bases);
    RUN(fold_present_is_conclusive_and_fault_is_never_free);
    RUN(empty_card_first_candidate_is_free);
    RUN(second_session_takes_next_name_third_the_one_after);
    RUN(deleted_session_name_is_reused_lowest_first);
    RUN(manifest_alone_takes_a_name);
    RUN(data_file_alone_takes_a_name);
    RUN(data_in_an_existing_bucket_takes_a_name);
    RUN(bucket_scan_stops_at_first_missing_bucket);
    RUN(recorded_rotation_part_takes_a_name);
    RUN(all_candidates_taken_is_exhausted);
    RUN(manifest_stat_fault_refuses_and_names_the_candidate);
    RUN(fault_on_later_candidate_refuses_not_skips);
    RUN(bucket_dir_fault_refuses);
    RUN(rotation_check_fault_refuses);
    RUN(fault_outweighed_by_present_advances);
    RUN(present_manifest_ends_the_check_early);
    RUN(missing_question_is_a_fault_not_free);
    RUN(walk_runs_only_on_default_first_open_without_grant);
    RUN(sequence_name_accepts_exactly_what_the_walk_spells);
    RUN(sequence_name_refuses_near_misses);
    RUN(sequence_name_uses_the_length_not_a_terminator);
    RUN(sequence_name_for_a_base_without_extension);
    RUN(default_restorable_needs_no_grant_and_a_sequence_name);
    return TEST_SUMMARY();
}
