/* ==========================================================================
 * test_1124_overwrite_gate.c -- issue #924 / PR #1124, operator ruling L=C
 *
 * THE DECISION TABLE OF sd_TargetSafeToOpenForWrite(), run through the OLD
 * (r18) and NEW (C) shapes so every property is asserted as a PAIR. A test
 * that cannot fail on the old code is not a regression test.
 *
 * WHY A MODEL. sd_card_manager.c includes Harmony's SYS_FS, the SPI driver and
 * the board config, so it cannot be compiled on the host -- the same trade
 * #889 made for AD7609Scale.h and #1092 for PowerApi.c. What is modelled here
 * is the decision structure and nothing else, and each structural claim it
 * rests on is pinned against the real source in $(GATE1124_BIN)'s recipe. If a
 * pin fails, this model describes firmware that no longer exists.
 *
 * ---------------------------------------------------------------------------
 * WHAT r16-r18 ESTABLISHED, which is why the shape changed rather than the
 * naming rule. Three consecutive rounds each closed one case of "which
 * manifest describes the file I am about to destroy?" and each time the next
 * round found another:
 *
 *   r18 #1  a subdirectory target whose manifest name drops the directory,
 *           so invalidation deleted an UNTOUCHED capture's manifest;
 *   r18 #2  a split part belonging to a previous session's manifest;
 *   r18 #3  a stat fault read as an absence, so truncation proceeded;
 *   r18 #4  an 8.3 alias resolving to a different file.
 *
 * Those are one defect: THE CODE INFERS FILE IDENTITY FROM A NAME AND THE
 * FILESYSTEM DOES NOT. The map from data path to manifest name is not
 * injective -- `DAQiFi/exp.csv`, `DAQiFi/sub/exp.csv` and `DAQiFi/0/exp.csv`
 * all name `DAQiFi/exp.csv.mfst` -- so no naming rule can decide it. Note that
 * #1 and #4 are wrong-DELETION bugs: they destroy another capture's record
 * whether or not anything was truncated, so refusing to truncate alone would
 * not have closed them. What closes them is refusing to DELETE what cannot be
 * proved to be ours.
 * ========================================================================== */

#include "test_framework.h"
#include <stdbool.h>
#include <string.h>

/* ---- the modelled world -------------------------------------------------- */

/* What a stat of a path reports. UNREADABLE is the third state r18 finding 3
 * collapsed into ABSENT, and keeping it distinct here is the whole point: a
 * two-valued "does it exist?" cannot express it, and a predicate written
 * against a two-valued answer fails open. */
typedef enum { FS_ABSENT = 0, FS_FILE, FS_DIR, FS_UNREADABLE } FsState;

typedef enum {
    REFUSE_NONE = 0,
    REFUSE_TARGET_EXISTS,
    REFUSE_TARGET_UNREADABLE,
    REFUSE_MANIFEST_NOT_OURS,
    /* r21 item 1: the grant named a different resolved path than the one
     * about to be written. */
    REFUSE_AUTH_PATH_CHANGED,
} Refusal;

/* r20: whether the target's name is a rotation part of an EXISTING manifest's
 * base -- `exp-1.csv` while `exp.csv.mfst` exists. The opt-in cannot authorise
 * overwriting that, because the client named `exp-1.csv` and never named the
 * base whose record would be left claiming changed bytes. */
typedef enum { PART_NO = 0, PART_OF_RECORDED_SET } PartKind;

typedef struct {
    FsState dataFile;        /* the target the caller is about to open */
    FsState manifestAtName;  /* whatever sits at the target's manifest name */
    bool    manifestIsOurLiveOne;
    bool    overwriteAsked;  /* the SESSION's consumed authorisation */
    bool    stagedAuth;      /* the SD:FILE staged flag, pre-consume */
    PartKind part;           /* r20: is this target a recorded set's part? */
    bool    inspectorFaults; /* r20: the manifest inspector cannot tell */
    /* r21 item 1: does the path the grant was given FOR still resolve to the
     * path about to be written? False models an SD:DIR/SD:FILE having moved
     * the session's identity between the grant and this open. */
    bool    grantSubjectRecorded; /* the grant recorded a subject at all */
    bool    grantSubjectMatches;
    /* r28 (:2728): the target's name carries a PADDED suffix (exp-01.csv),
     * which "%u" never emits, so it can never be one of our parts. */
    bool     targetHasPaddedSuffix;
    /* r40 finding 1: the manifest at the target's manifest name is THIS
     * session's, closed by #1031's error recovery (handle invalid, session
     * continuing). `ownedManifestSizeMatches` is whether the file is still the
     * size this session wrote -- false models a card swapped during recovery
     * or a record a failed close left short. */
    bool     manifestOursClosedByRecovery;
    bool     ownedManifestSizeMatches;
    /* observations */
    bool    opened;          /* the WRITE_PLUS open happened (truncating) */
    bool    manifestRemoved; /* something was unlinked */
    Refusal refusal;
    bool    sessionArmed;    /* mode == WRITE: IsBusy() is true while it is */
} World;

typedef struct {
    /* true  = r18: delete whatever manifest the name maps to, then truncate.
     * false = C:  prove it is safe, or refuse. */
    bool deleteThenTruncate;
    /* C only: a refusal DISARMS the session (mode -> NONE). Without this a
     * refusal leaves mode == WRITE, and that is a wedge, not a tidiness
     * detail -- see the_refusal_must_not_wedge_the_card below. */
    bool refusalDisarmsSession;
    /* r20: one resolved path for the gate AND creation. false reproduces r18/
     * r19 finding 1, where the gate stripped a subdirectory and the creation
     * path did not. */
    bool oneResolvedPath;
    /* r20: refuse an opt-in whose target is a part of a recorded set. */
    bool refusePartOfRecordedSet;
    /* r20: an inspector that cannot tell must refuse, not be read as
     * "not a manifest" and therefore safe to proceed past. */
    bool inspectorFaultRefuses;
    /* r20 / ruling V=A: the authorisation is consumed when the session arms. */
    bool consumeAtArm;
    /* r21 item 1: the grant is bound to the resolved path it was granted for,
     * and the open refuses on any difference. False = r20, where the grant was
     * a bare yes about whatever the config said by the time it was consumed. */
    bool grantBoundToPath;
    /* r28 audit MEDIUM (:2728): a PADDED suffix is not a recorded part of
     * ours, so it must not trip the recorded-part refusal. False reproduces
     * r27, which stripped "-01" and refused over an unrelated exp.csv.mfst. */
    bool paddedSuffixIsNotOurs;
    /* ⛔⛔ r40 finding 1 (audit r39 HIGH :4089/:5092): THIS SESSION'S manifest
     * is recognised by OWNERSHIP, not only by a live handle. #1031's error
     * recovery closes it and unmounts (invalidating the handle), then
     * continues the SAME session; through r39 the gate then read it as
     * somebody else's -- refused by default, DELETED with the grant. r40 keeps
     * `manifestOwnedBySession` and claims the file only when its size equals
     * the bytes this session wrote; anything else refuses, grant or not. */
    bool ownershipOutlivesHandle;
} Shape;

static const Shape SHAPE_R18 = {
    .deleteThenTruncate = true,
};
/* r19 as shipped: refuse-by-default and the disarm, but the gate still derived
 * the manifest name independently, honoured an opt-in on a recorded set's
 * part, let an inspector fault read as permissive, and never consumed. */
static const Shape SHAPE_R19 = {
    .refusalDisarmsSession = true,
};
/* r20 as shipped: everything r19 lacked, and none of r21's three. This is the
 * baseline every r21 test is differential against -- without it, "the fix
 * works" would be a claim about a shape nobody ever ran. */
static const Shape SHAPE_R20 = {
    .refusalDisarmsSession = true,
    .oneResolvedPath = true,
    .refusePartOfRecordedSet = true,
    .inspectorFaultRefuses = true,
    .consumeAtArm = true,
};
/* What r27's audit found at: every fix through r27, and none of r28's. (The
 * r21-r30 baselines that differed only in foreign-scan flags left with the
 * scan, #1367.) */
static const Shape SHAPE_R27_AUDITED = {
    .refusalDisarmsSession = true,
    .oneResolvedPath = true,
    .refusePartOfRecordedSet = true,
    .inspectorFaultRefuses = true,
    .consumeAtArm = true,
    .grantBoundToPath = true,
};
static const Shape SHAPE_C = {
    .refusalDisarmsSession = true,
    .oneResolvedPath = true,
    .refusePartOfRecordedSet = true,
    .inspectorFaultRefuses = true,
    .consumeAtArm = true,
    .grantBoundToPath = true,
    .paddedSuffixIsNotOurs = true,
    .ownershipOutlivesHandle = true,
};
/* C's gate without the disarm: what this PR shipped before conv-ts asked
 * whether a refused session leaves the card usable. */
static const Shape SHAPE_C_NO_DISARM = {
    .oneResolvedPath = true,
    .refusePartOfRecordedSet = true,
    .inspectorFaultRefuses = true,
    .consumeAtArm = true,
    .grantBoundToPath = true,
    .paddedSuffixIsNotOurs = true,
};

static World world(FsState data, FsState mfst, bool ours, bool asked) {
    World w;
    memset(&w, 0, sizeof(w));
    w.dataFile = data;
    w.manifestAtName = mfst;
    w.manifestIsOurLiveOne = ours;
    w.overwriteAsked = asked;
    w.stagedAuth = asked;
    w.sessionArmed = true;          /* mode == WRITE: the session is running */
    /* r21: the ordinary world is "the grant recorded its subject and the
     * config has not moved", so these default to the non-hazard value and each
     * test that cares sets it explicitly. They are WORLD facts (what happened
     * on the device), not revision dimensions -- the revision dimension is
     * whether the code CHECKS them, which lives in Shape. */
    w.grantSubjectRecorded = asked;
    w.grantSubjectMatches = true;
    return w;
}

/* sd_UpdateSettingsImpl's WRITE arm: ONE atomic transition that takes the
 * staged authorisation into the session and clears the staged copy. Ruling
 * V=A: one opt-in authorises one session, and SD:FILE? reports 0 after. */
static void model_arm_session(World *w, Shape s) {
    if (!s.consumeAtArm) {
        w->overwriteAsked = w->stagedAuth;   /* r19: re-read, never consumed */
        return;
    }
    w->overwriteAsked = w->stagedAuth;
    w->stagedAuth = false;
}

/* SD:DIR -- r19 finding 4: the authorisation is bound to the RESOLVED target,
 * so changing the directory withdraws it. */
static void model_set_directory(World *w) { w->stagedAuth = false; }

/* sd_card_manager_IsBusyLocked() tests `mode != MODE_NONE` FIRST, before any
 * state consideration, so an armed session means busy whatever the state
 * machine is doing. */
static bool model_is_busy(const World *w) { return w->sessionArmed; }

/* sd_RemoveStaleManifestAt(): refuses a non-manifest file, and since r18 a
 * DIRECTORY -- the predicate it shares with the create path answers "is this
 * mine to destroy?" and a directory stats with fsize == 0. */
static bool model_remove_manifest(World *w) {
    if (w->manifestAtName == FS_DIR) {
        return true;                 /* left alone, and that is not a failure */
    }
    if (w->manifestAtName == FS_UNREADABLE) {
        return false;
    }
    if (w->manifestAtName == FS_FILE) {
        w->manifestRemoved = true;
    }
    return true;
}

/* The one truncating open in the module. Both the session's first file and
 * every rotation part reach it, which is why a gate here covers rotation with
 * no extra code -- and why r17's "first open only" gate was a proxy for the
 * wrong thing. */
static void model_open_target(World *w, Shape s) {
    if (s.deleteThenTruncate) {
        /* r18: the manifest for this NAME is invalidated unless it is ours,
         * and then the file is truncated regardless of what was there. */
        if (!w->manifestIsOurLiveOne) {
            if (!model_remove_manifest(w)) {
                return;              /* refused: handle stays invalid */
            }
        }
        w->opened = true;
        return;
    }

    /* r21 item 1: the grant must be for THIS resolved path. Inside the
     * opt-in, because a session with no grant destroys nothing. */
    if (w->overwriteAsked && s.grantBoundToPath) {
        if (!w->grantSubjectRecorded || !w->grantSubjectMatches) {
            w->refusal = REFUSE_AUTH_PATH_CHANGED;
            return;
        }
    }
    /* #1367: no check against other captures' manifests -- the foreign scan
     * (#1124 r21 item 3) was removed, so a target another manifest records is
     * treated like any other target here. */
    /* r28 audit MEDIUM (:2728): a PADDED suffix (exp-01.csv) is a name "%u"
     * never emits, so it is not one of our parts and must not trip the
     * recorded-part refusal. r27 stripped it and refused over an unrelated
     * manifest. */
    if (s.refusePartOfRecordedSet && w->targetHasPaddedSuffix
            && !s.paddedSuffixIsNotOurs) {
        w->refusal = REFUSE_MANIFEST_NOT_OURS;
        return;
    }
    /* r20: a part of a recorded set -- checked even WITH the opt-in. */
    if (s.refusePartOfRecordedSet && (w->part == PART_OF_RECORDED_SET)) {
        w->refusal = REFUSE_MANIFEST_NOT_OURS;
        return;
    }
    /* C: the data file first. It is never truncated unless asked for. */
    if (w->dataFile == FS_UNREADABLE) {
        w->refusal = REFUSE_TARGET_UNREADABLE;   /* fail closed */
        return;
    }
    if (w->dataFile == FS_FILE || w->dataFile == FS_DIR) {
        if (!w->overwriteAsked) {
            w->refusal = REFUSE_TARGET_EXISTS;
            return;
        }
    }
    /* Then the manifest that this target's name maps to. */
    if (w->manifestIsOurLiveOne) {
        w->opened = true;            /* ours and open: untouched */
        return;
    }
    if (w->manifestAtName == FS_UNREADABLE) {
        w->refusal = REFUSE_TARGET_UNREADABLE;   /* fail closed */
        return;
    }
    /* r40 finding 1: ours, closed by recovery -- AFTER the stat, as in the
     * firmware, so an unreadable name still fails closed first. */
    if (s.ownershipOutlivesHandle && w->manifestOursClosedByRecovery
            && (w->manifestAtName == FS_FILE)) {
        if (w->ownedManifestSizeMatches) {
            w->opened = true;        /* ours: continue, untouched */
            return;
        }
        w->refusal = REFUSE_MANIFEST_NOT_OURS;   /* not provably ours */
        return;
    }
    if (w->manifestAtName == FS_FILE || w->manifestAtName == FS_DIR) {
        if (!w->overwriteAsked) {
            w->refusal = REFUSE_MANIFEST_NOT_OURS;
            return;
        }
        /* r20: the inspector cannot tell. r19 read that as "not a manifest"
         * and proceeded; it must refuse. */
        if (w->inspectorFaults) {
            if (s.inspectorFaultRefuses) {
                w->refusal = REFUSE_TARGET_UNREADABLE;
                return;
            }
            /* r19's behaviour: a refusal converted into permission. */
            w->opened = true;
            return;
        }
        if (!model_remove_manifest(w)) {
            w->refusal = REFUSE_TARGET_UNREADABLE;
            return;
        }
    }
    w->opened = true;
}

/* Every refusal arm above routes through here in the firmware: the gate
 * returns false and the caller decides what that means for the session. */
static void model_finish_refusal(World *w, Shape s) {
    if (w->refusal != REFUSE_NONE && s.refusalDisarmsSession) {
        w->sessionArmed = false;
    }
}

/* ---- the headline property: an existing target is not destroyed ---------- */

TEST(r18_truncates_an_existing_target_without_being_asked) {
    World w = world(FS_FILE, FS_ABSENT, false, false);
    model_open_target(&w, SHAPE_R18);
    ASSERT_TRUE(w.opened);                  /* FA_CREATE_ALWAYS: bytes gone */
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

TEST(c_refuses_an_existing_target) {
    World w = world(FS_FILE, FS_ABSENT, false, false);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_TARGET_EXISTS);
}

TEST(c_overwrites_an_existing_target_when_asked) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    model_open_target(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);                  /* the opt-in is the ONLY way in */
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

/* The ordinary case must still work, or the fix is a denial of service: a
 * fresh name on a default-configured board opens with no opt-in at all. */
TEST(c_opens_a_fresh_target_with_no_opt_in) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    model_open_target(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

/* ---- r18 findings 1 and 4: the WRONG DELETION -------------------------- */
/*
 * These are the cases that refusing-to-truncate would NOT have closed, and the
 * reason the fix had to be "refuse to delete" and not merely "refuse to
 * overwrite". The data file is ABSENT -- so nothing is being overwritten and
 * no amount of overwrite policy is engaged -- yet r18 still unlinks the
 * manifest that the name maps to, which may describe a completely different
 * capture (a subdirectory target, or an 8.3 alias).
 */
TEST(r18_deletes_another_captures_manifest_with_nothing_overwritten) {
    World w = world(FS_ABSENT, FS_FILE, false, false);
    model_open_target(&w, SHAPE_R18);
    ASSERT_TRUE(w.manifestRemoved);         /* someone else's record, gone */
    ASSERT_TRUE(w.opened);
}

TEST(c_refuses_rather_than_deleting_a_manifest_it_cannot_claim) {
    World w = world(FS_ABSENT, FS_FILE, false, false);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.manifestRemoved);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_NOT_OURS);
}

TEST(c_removes_a_prior_manifest_only_when_authorised) {
    World w = world(FS_ABSENT, FS_FILE, false, true);
    model_open_target(&w, SHAPE_C);
    ASSERT_TRUE(w.manifestRemoved);
    ASSERT_TRUE(w.opened);
}

/* Our own live manifest is not a collision and must never be touched --
 * removing it mid-session destroys the records of every file already logged,
 * which is the opposite of the protection this function provides. */
TEST(our_own_live_manifest_is_never_removed_in_either_shape) {
    World a = world(FS_ABSENT, FS_FILE, true, false);
    model_open_target(&a, SHAPE_R18);
    ASSERT_FALSE(a.manifestRemoved);
    ASSERT_TRUE(a.opened);

    World b = world(FS_ABSENT, FS_FILE, true, false);
    model_open_target(&b, SHAPE_C);
    ASSERT_FALSE(b.manifestRemoved);
    ASSERT_TRUE(b.opened);
}

/* ---- r18 finding 3: a stat fault is not an absence ---------------------- */
/*
 * ⛔ THE THIRD STATE. r18's inspection treated any stat failure as "nothing
 * there", so a transient fault let the truncation proceed beside a manifest
 * that still described the old bytes. A two-valued "does it exist?" cannot
 * represent UNREADABLE, and collapsing it lands on the PERMISSIVE value --
 * which is the general shape, not a detail of this function.
 */
TEST(r18_proceeds_when_the_target_cannot_be_inspected) {
    World w = world(FS_UNREADABLE, FS_ABSENT, false, false);
    model_open_target(&w, SHAPE_R18);
    ASSERT_TRUE(w.opened);                  /* truncated a file it never read */
}

TEST(c_fails_closed_when_the_target_cannot_be_inspected) {
    World w = world(FS_UNREADABLE, FS_ABSENT, false, false);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_TARGET_UNREADABLE);
}

/* ...and the opt-in does NOT buy past a fault. The user authorised overwriting
 * a FILE, not proceeding blind on a failing card. */
TEST(the_opt_in_does_not_override_a_fail_closed_inspection) {
    World w = world(FS_UNREADABLE, FS_ABSENT, false, true);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_TARGET_UNREADABLE);
}

TEST(c_fails_closed_when_the_manifest_cannot_be_inspected) {
    World w = world(FS_ABSENT, FS_UNREADABLE, false, false);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_TARGET_UNREADABLE);
}

/* ---- a DIRECTORY at either name ---------------------------------------- */
/*
 * A directory stats with fsize == 0, which the create path's predicate read as
 * "nothing there to lose" -- harmless for an open-for-write, destructive once
 * the same predicate guarded an unlink. Under C the directory never reaches
 * that question without an opt-in, and the predicate's own refusal remains.
 */
TEST(a_directory_at_the_target_name_is_refused_not_opened) {
    World w = world(FS_DIR, FS_ABSENT, false, false);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_TARGET_EXISTS);
}

TEST(a_directory_at_the_manifest_name_is_left_alone) {
    World w = world(FS_ABSENT, FS_DIR, false, true);  /* even when authorised */
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.manifestRemoved);
}

/* ---- the whole table, as one sweep ------------------------------------- */
/*
 * ⭐ THE PROPERTY THAT MATTERS ACROSS EVERY CASE, rather than case by case:
 * under C nothing is destroyed without the opt-in. Enumerating the table is
 * what makes that a claim about the FUNCTION instead of about the nine
 * fixtures above -- and it is cheap, so there is no reason to assert less.
 */
TEST(without_the_opt_in_c_destroys_nothing_anywhere_in_the_table) {
    const FsState states[] = { FS_ABSENT, FS_FILE, FS_DIR, FS_UNREADABLE };
    unsigned checked = 0;
    for (unsigned d = 0; d < 4; d++) {
        for (unsigned m = 0; m < 4; m++) {
            for (unsigned ours = 0; ours < 2; ours++) {
                World w = world(states[d], states[m], ours != 0, false);
                model_open_target(&w, SHAPE_C);
                /* never an unlink */
                ASSERT_FALSE(w.manifestRemoved);
                /* and never a truncating open over existing bytes */
                if (states[d] == FS_FILE || states[d] == FS_DIR) {
                    ASSERT_FALSE(w.opened);
                }
                if (states[d] == FS_UNREADABLE) {
                    ASSERT_FALSE(w.opened);
                }
                checked++;
            }
        }
    }
    /* ⭐ NON-VACUITY: a loop that ran zero times asserts nothing, and a
     * mis-sized bound is invisible in a passing run. */
    ASSERT_EQ(checked, 32u);
}

/* The converse sweep, so the one above is not satisfied by a gate that simply
 * refuses everything: with the opt-in, every INSPECTABLE case proceeds. */
TEST(with_the_opt_in_every_inspectable_case_proceeds) {
    const FsState states[] = { FS_ABSENT, FS_FILE, FS_DIR };
    unsigned opened = 0;
    for (unsigned d = 0; d < 3; d++) {
        for (unsigned m = 0; m < 3; m++) {
            World w = world(states[d], states[m], false, true);
            model_open_target(&w, SHAPE_C);
            ASSERT_TRUE(w.opened);
            ASSERT_EQ(w.refusal, REFUSE_NONE);
            opened++;
        }
    }
    ASSERT_EQ(opened, 9u);
}

/* ---- the refusal must not wedge the card ------------------------------- */
/*
 * ⛔ FOUND BY A REVIEW QUESTION, NOT BY THIS SUITE: "when a session is refused
 * at the open, is the card left usable for the next command?"
 *
 * It was not. Leaving the handle INVALID routes a refusal into the generic
 * failed-open arm, which is built for a TRANSIENT I/O error: it unmounts and
 * re-INITs with mode still WRITE, so the session re-arms and re-enters
 * OPEN_FILE. For an I/O glitch that retry is correct. For "the file exists and
 * you did not ask to overwrite it" it can never succeed -- and because
 * IsBusyLocked() tests mode BEFORE any state, IsBusy() stays true for ever and
 * every SD command is refused, INCLUDING the SD:DELete that would remove the
 * file and the SD:FILE that would grant the opt-in.
 *
 * ⭐ The refusal would have wedged the card against its own remedy. The
 * property is therefore not "the refusal is reported" but "the refusal ENDS
 * the session", and the two look identical from any test that only checks the
 * open did not happen -- which is every other arm in this file.
 */
TEST(a_refusal_without_the_disarm_wedges_the_card) {
    World w = world(FS_FILE, FS_ABSENT, false, false);
    model_open_target(&w, SHAPE_C_NO_DISARM);
    model_finish_refusal(&w, SHAPE_C_NO_DISARM);
    ASSERT_FALSE(w.opened);                  /* correctly refused... */
    ASSERT_EQ(w.refusal, REFUSE_TARGET_EXISTS);
    ASSERT_TRUE(model_is_busy(&w));          /* ...and wedged: busy for ever */
}

TEST(a_refusal_disarms_the_session_so_the_card_stays_usable) {
    World w = world(FS_FILE, FS_ABSENT, false, false);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_TARGET_EXISTS);
    ASSERT_FALSE(model_is_busy(&w));         /* the remedy is reachable */
}

/* EVERY refusal reason must disarm, not just the headline one -- a fail-closed
 * inspection fault is just as terminal, and the manifest refusal is reached by
 * a different branch. An arm that only covered TARGET_EXISTS would leave two
 * wedges behind. */
TEST(every_refusal_reason_disarms_the_session) {
    const FsState states[] = { FS_ABSENT, FS_FILE, FS_DIR, FS_UNREADABLE };
    unsigned refusals = 0;
    for (unsigned d = 0; d < 4; d++) {
        for (unsigned m = 0; m < 4; m++) {
            World w = world(states[d], states[m], false, false);
            model_open_target(&w, SHAPE_C);
            model_finish_refusal(&w, SHAPE_C);
            if (w.refusal != REFUSE_NONE) {
                ASSERT_FALSE(model_is_busy(&w));
                refusals++;
            } else {
                ASSERT_TRUE(w.opened);
            }
        }
    }
    /* ⭐ NON-VACUITY: if the table stopped producing refusals this arm would
     * pass having asserted nothing about a refusal at all. */
    ASSERT_TRUE(refusals >= 8u);
}

/* ...and a SUCCESSFUL open must NOT disarm: the session has to stay armed or
 * nothing writes. The control that stops "disarm everything" passing. */
TEST(a_successful_open_leaves_the_session_armed) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_TRUE(model_is_busy(&w));
}

/* ---- r19's six findings, as pairs -------------------------------------- */

/* (1) A subdirectory target. r19's gate stripped "sub/" and asked about a
 * DIFFERENT capture's sidecar; one shared derivation makes them agree. Modelled
 * as the shape flag, because the divergence is structural, not per-fixture. */
TEST(r19_gate_and_creation_disagreed_on_a_subdirectory_target) {
    ASSERT_FALSE(SHAPE_R19.oneResolvedPath);
    ASSERT_TRUE(SHAPE_C.oneResolvedPath);
}

/* (2) A part of a recorded set, WITH the opt-in. */
TEST(r19_honoured_an_opt_in_on_a_recorded_sets_part) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    w.part = PART_OF_RECORDED_SET;
    model_open_target(&w, SHAPE_R19);
    ASSERT_TRUE(w.opened);               /* truncated a recorded part */
}

TEST(c_refuses_an_opt_in_on_a_recorded_sets_part) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    w.part = PART_OF_RECORDED_SET;
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_NOT_OURS);
}

/* (3) An inspector that cannot tell. */
TEST(r19_read_an_inspector_fault_as_permission) {
    World w = world(FS_ABSENT, FS_FILE, false, true);
    w.inspectorFaults = true;
    model_open_target(&w, SHAPE_R19);
    ASSERT_TRUE(w.opened);               /* proceeded past "could not tell" */
}

TEST(c_refuses_when_the_inspector_cannot_tell) {
    World w = world(FS_ABSENT, FS_FILE, false, true);
    w.inspectorFaults = true;
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_TARGET_UNREADABLE);
}

/* (4) A directory change must withdraw the authorisation. */
TEST(a_directory_change_withdraws_the_authorisation) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    ASSERT_TRUE(w.stagedAuth);
    model_set_directory(&w);             /* SD:DIR "archive" */
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);              /* the new target is NOT overwritable */
    ASSERT_EQ(w.refusal, REFUSE_TARGET_EXISTS);
}

/* (5) Ruling V=A: one opt-in authorises ONE session. */
TEST(the_authorisation_is_consumed_so_a_second_session_is_refused) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    model_arm_session(&w, SHAPE_C);
    ASSERT_FALSE(w.stagedAuth);          /* SD:FILE? reports 0 now */
    model_open_target(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);               /* session 1 was authorised */

    /* session 2, no fresh ",1" */
    World n = world(FS_FILE, FS_ABSENT, false, false);
    n.stagedAuth = w.stagedAuth;         /* i.e. false */
    model_arm_session(&n, SHAPE_C);
    model_open_target(&n, SHAPE_C);
    ASSERT_FALSE(n.opened);
    ASSERT_EQ(n.refusal, REFUSE_TARGET_EXISTS);
}

TEST(r19_never_consumed_so_a_second_session_silently_overwrote) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    model_arm_session(&w, SHAPE_R19);
    ASSERT_TRUE(w.stagedAuth);           /* still armed -- the contradiction */
    World n = world(FS_FILE, FS_ABSENT, false, false);
    n.stagedAuth = w.stagedAuth;         /* true, carried over */
    model_arm_session(&n, SHAPE_R19);
    model_open_target(&n, SHAPE_R19);
    ASSERT_TRUE(n.opened);               /* a second session, no new opt-in */
}

/* A refused session still clears the flag -- the ruling's accepted trade. */
TEST(a_refused_session_still_consumes_the_authorisation) {
    World w = world(FS_UNREADABLE, FS_ABSENT, false, true);
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);              /* refused, unrelated reason */
    ASSERT_EQ(w.refusal, REFUSE_TARGET_UNREADABLE);
    ASSERT_FALSE(w.stagedAuth);          /* and the flag is gone anyway */
}

/* ---- r21 item 1: a grant is FOR a path -------------------------------- */

/* ⛔ What r20 shipped. The grant was a bare yes, so it applied to whatever the
 * configuration said by the time the SD task consumed it. */
TEST(r20_honoured_a_grant_after_the_resolved_path_moved) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    w.grantSubjectMatches = false;          /* SD:DIR/SD:FILE moved it */
    model_arm_session(&w, SHAPE_R20);
    model_open_target(&w, SHAPE_R20);
    ASSERT_TRUE(w.opened);                  /* truncated a file nobody named */
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

TEST(r21_refuses_a_grant_whose_resolved_path_moved) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    w.grantSubjectMatches = false;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_AUTH_PATH_CHANGED);
    ASSERT_FALSE(model_is_busy(&w));        /* and the card stays usable */
}

/* A grant that never recorded a subject is not permission either -- the
 * fail-closed half of the same check. */
TEST(r21_refuses_a_grant_that_recorded_no_subject) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    w.grantSubjectRecorded = false;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_AUTH_PATH_CHANGED);
}

/* ⭐ THE CONTROL. Without this, "refuse every grant" passes both arms above
 * and the opt-in silently stops working at all. */
TEST(r21_honours_a_grant_for_the_path_it_was_given_for) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

/* The sweep from the disarm test, re-run across the r21 worlds: the grant's
 * path binding must also end the operation, not merely report it. */
TEST(every_r21_refusal_reason_also_disarms_the_session) {
    unsigned seenAuth = 0;
    for (unsigned asked = 0; asked < 2; asked++) {
        for (unsigned moved = 0; moved < 2; moved++) {
            World w = world(FS_ABSENT, FS_ABSENT, false, asked != 0);
            w.grantSubjectMatches = (moved == 0);
            model_arm_session(&w, SHAPE_C);
            model_open_target(&w, SHAPE_C);
            model_finish_refusal(&w, SHAPE_C);
            if (w.refusal == REFUSE_NONE) {
                ASSERT_TRUE(w.opened);
                ASSERT_TRUE(model_is_busy(&w));
                continue;
            }
            ASSERT_FALSE(w.opened);
            ASSERT_FALSE(model_is_busy(&w));
            if (w.refusal == REFUSE_AUTH_PATH_CHANGED) { seenAuth++; }
        }
    }
    /* ⭐ NON-VACUITY: without this the sweep passes if the table stopped
     * producing the refusal at all. */
    ASSERT_TRUE(seenAuth > 0u);
}

/* ---- r28 audit MEDIUM (:2728): a padded suffix is not our part --------- */

TEST(the_audited_r27_refused_a_fresh_file_with_a_padded_suffix) {
    World w = world(FS_ABSENT, FS_ABSENT, false, true);
    w.targetHasPaddedSuffix = true;
    model_arm_session(&w, SHAPE_R27_AUDITED);
    model_open_target(&w, SHAPE_R27_AUDITED);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_NOT_OURS);
}

TEST(a_padded_suffix_does_not_trip_the_recorded_part_refusal) {
    World w = world(FS_ABSENT, FS_ABSENT, false, true);
    w.targetHasPaddedSuffix = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
    ASSERT_TRUE(model_is_busy(&w));
}

/* ⭐ CONTROL: an UNPADDED part of a recorded set must STILL be refused. That
 * is r19 finding 2, and the padded-suffix fix must not weaken it. */
TEST(an_unpadded_part_of_a_recorded_set_is_still_refused) {
    World w = world(FS_ABSENT, FS_ABSENT, false, true);
    w.part = PART_OF_RECORDED_SET;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_NOT_OURS);
}

/* ==== r40 finding 1: the manifest after #1031's error recovery ============ */

/* The world: the session wrote, an error recovery closed its manifest and
 * unmounted, and it now opens the NEXT part (absent) -- the manifest at the
 * session's manifest name is its own, but no handle is live. */
static World recovery_world(bool asked, bool sizeMatches) {
    World w = world(FS_ABSENT, FS_FILE, false, asked);
    w.manifestOursClosedByRecovery = true;
    w.ownedManifestSizeMatches = sizeMatches;
    return w;
}
static Shape shape_r39(void) {
    Shape s = SHAPE_C;
    s.ownershipOutlivesHandle = false;   /* the audited head, a15f8e45 */
    return s;
}

TEST(r39_refused_its_own_manifest_after_error_recovery) {
    World w = recovery_world(false, true);
    model_open_target(&w, shape_r39());
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_NOT_OURS);
}

TEST(r39_deleted_its_own_manifest_after_recovery_with_the_grant) {
    World w = recovery_world(true, true);
    model_open_target(&w, shape_r39());
    ASSERT_TRUE(w.manifestRemoved);
}

TEST(r40_continues_after_recovery_and_leaves_its_manifest_alone) {
    unsigned asked;
    for (asked = 0u; asked < 2u; asked++) {
        World w = recovery_world(asked != 0u, true);
        model_open_target(&w, SHAPE_C);
        ASSERT_TRUE(w.opened);
        ASSERT_EQ(w.refusal, REFUSE_NONE);
        ASSERT_FALSE(w.manifestRemoved);
    }
}

TEST(r40_a_resized_owned_manifest_is_refused_and_never_removed) {
    unsigned asked;
    for (asked = 0u; asked < 2u; asked++) {
        World w = recovery_world(asked != 0u, false);
        model_open_target(&w, SHAPE_C);
        ASSERT_FALSE(w.opened);
        ASSERT_EQ(w.refusal, REFUSE_MANIFEST_NOT_OURS);
        ASSERT_FALSE(w.manifestRemoved);
    }
}

/* Control: ownership is not a wildcard. A manifest at the name that this
 * session did NOT create is still refused by default and still removable only
 * with the grant, exactly as before r40. */
TEST(r40_a_manifest_this_session_did_not_create_is_treated_as_before) {
    World a = world(FS_ABSENT, FS_FILE, false, false);
    World b = world(FS_ABSENT, FS_FILE, false, true);
    model_open_target(&a, SHAPE_C);
    model_open_target(&b, SHAPE_C);
    ASSERT_EQ(a.refusal, REFUSE_MANIFEST_NOT_OURS);
    ASSERT_TRUE(b.opened);
    ASSERT_TRUE(b.manifestRemoved);
}
/* ------------------------------------------------------------------------
 * #1124 r42 (r41 audit HIGH, blind leg): #1031's error recovery over an
 * EMPTY part.
 *
 * The recovery's unmount used to advance the part counter only when the part
 * held bytes, and otherwise reopen the SAME name. Since this PR's gate that
 * reopen meets the session's own empty file as an existing target, so a first
 * write that fails before any byte lands (with nothing for the drain to write)
 * was refused and the capture ENDED. r42 advances once past an empty part that
 * a session start or rotation opened, and keeps the old rule for an empty part
 * a recovery opened, so a card failing every write cannot run the counter up.
 *
 * The sequence model drives the SAME gate model as every test above
 * (model_open_target, SHAPE_C) for each open, so the refusal is the gate's,
 * not a stand-in.
 * ------------------------------------------------------------------------ */
/* ADV_1365 is r42's advance plus #1365's ceiling stop (see seq_fail). */
typedef enum { ADV_BYTES_ONLY, ADV_R42, ADV_1365 } AdvanceRule;
enum { SEQ_MAX_PARTS = 16, SEQ_MAX_RECORDS = 32 };
/* SD_CARD_MANAGER_MAX_SPLIT_FILES. check_1365_recovery_ceiling.py fails the
 * build if the firmware's value and this one differ. */
#define MODEL_MAX_SPLIT_FILES 9999u
typedef struct {
    AdvanceRule rule;
    unsigned base;                    /* part index of exists[0] */
    unsigned counter;                 /* gSDCardData.fileCounter */
    unsigned maxOpened;               /* highest part index ever opened */
    bool     outOfModel;              /* counter left exists[]'s window */
    unsigned bytes;                   /* currentFileBytes */
    bool     openedByRecovery;        /* partOpenedByRecovery */
    bool     exists[SEQ_MAX_PARTS];   /* part files on the card */
    unsigned records[SEQ_MAX_RECORDS];/* manifest records, by part index */
    unsigned nRecords;
    bool     ended;                   /* the session stopped */
    Refusal  refusal;                 /* the gate's reason, if it refused */
    bool     ceilingStop;             /* ended at the part ceiling */
} Seq;

static void seq_open(Seq *q, bool byRecovery) {
    World w = byRecovery ? recovery_world(false, true)
                         : world(FS_ABSENT, FS_ABSENT, false, false);
    unsigned slot = q->counter - q->base;
    if (slot >= SEQ_MAX_PARTS) {
        q->outOfModel = true;
        q->ended = true;
        return;
    }
    w.dataFile = q->exists[slot] ? FS_FILE : FS_ABSENT;
    model_open_target(&w, SHAPE_C);
    if (!w.opened) {
        q->ended = true;
        q->refusal = w.refusal;
        return;
    }
    q->exists[slot] = true;
    if (q->counter > q->maxOpened) {
        q->maxOpened = q->counter;
    }
    q->bytes = 0u;
    q->openedByRecovery = byRecovery;   /* = resumedAfterError at OPEN_FILE */
}
/* A session observed from part `first` on; parts before it are not tracked. */
static void seq_start_at(Seq *q, AdvanceRule rule, unsigned first) {
    memset(q, 0, sizeof(*q));
    q->rule = rule;
    q->base = first;
    q->counter = first;
    seq_open(q, false);
}
static void seq_start(Seq *q, AdvanceRule rule) {
    seq_start_at(q, rule, 0u);
}
static void seq_record(Seq *q) {
    if (q->nRecords < SEQ_MAX_RECORDS) {
        q->records[q->nRecords++] = q->counter;
    }
}
static void seq_write(Seq *q, unsigned n) {
    if (!q->ended) {
        q->bytes += n;
    }
}
/* A forced write failure: the unmount drains `drained` buffered bytes into the
 * current part, records it (even at 0 B), then continueSession decides the
 * counter and OPEN_FILE reopens as a recovery. */
static void seq_fail(Seq *q, unsigned drained) {
    if (q->ended) {
        return;
    }
    q->bytes += drained;
    seq_record(q);
    /* #1365: at or past the ceiling the session ends instead of continuing,
     * whatever r42's advance would decide. */
    if ((q->rule == ADV_1365) && (q->counter >= MODEL_MAX_SPLIT_FILES)) {
        q->ended = true;
        q->ceilingStop = true;
        return;
    }
    if ((q->bytes > 0u)
            || ((q->rule != ADV_BYTES_ONLY) && !q->openedByRecovery)) {
        q->counter++;
    }
    seq_open(q, true);
}
/* WRITE_TO_FILE's willRotate: a next part only while counter < the ceiling;
 * at it, the part is closed (and recorded at unmount) and the session stops.
 * Every rule shares this -- it is the firmware's rotation, unchanged. */
static void seq_rotate(Seq *q) {
    if (q->ended) {
        return;
    }
    seq_record(q);
    if (q->counter >= MODEL_MAX_SPLIT_FILES) {
        q->ended = true;
        q->ceilingStop = true;
        return;
    }
    q->counter++;
    seq_open(q, false);
}
static void seq_stop(Seq *q) {
    if (!q->ended) {
        seq_record(q);
    }
}
static bool seq_records_a_name_twice(const Seq *q) {
    unsigned i, j;
    for (i = 0u; i < q->nRecords; i++) {
        for (j = i + 1u; j < q->nRecords; j++) {
            if (q->records[i] == q->records[j]) {
                return true;
            }
        }
    }
    return false;
}

TEST(r41_refused_its_own_empty_part_after_a_failed_first_write) {
    Seq q;
    seq_start(&q, ADV_BYTES_ONLY);
    seq_fail(&q, 0u);
    ASSERT_TRUE(q.ended);
    ASSERT_EQ(q.refusal, REFUSE_TARGET_EXISTS);
    ASSERT_EQ(q.counter, 0u);
}

TEST(r42_continues_in_part_1_after_a_failed_first_write) {
    Seq q;
    seq_start(&q, ADV_R42);
    seq_fail(&q, 0u);
    ASSERT_FALSE(q.ended);
    ASSERT_EQ(q.counter, 1u);
    seq_write(&q, 100u);
    seq_stop(&q);
    ASSERT_FALSE(q.ended);
    ASSERT_EQ(q.nRecords, 2u);
    ASSERT_EQ(q.records[0], 0u);   /* the empty part 0, recorded at 0 B */
    ASSERT_EQ(q.records[1], 1u);
}

TEST(r42_advances_past_an_empty_part_a_rotation_opened) {
    Seq q;
    seq_start(&q, ADV_R42);
    seq_write(&q, 10u);
    seq_rotate(&q);
    seq_fail(&q, 0u);
    ASSERT_FALSE(q.ended);
    ASSERT_EQ(q.counter, 2u);
}

TEST(r42_advances_when_bytes_landed_as_before) {
    unsigned rule;
    for (rule = 0u; rule < 3u; rule++) {
        Seq a, b;
        seq_start(&a, (AdvanceRule)rule);
        seq_write(&a, 5u);
        seq_fail(&a, 0u);
        ASSERT_FALSE(a.ended);
        ASSERT_EQ(a.counter, 1u);
        seq_start(&b, (AdvanceRule)rule);      /* the r40 HW shape: the */
        seq_fail(&b, 518u);                    /* drain lands the bytes */
        ASSERT_FALSE(b.ended);
        ASSERT_EQ(b.counter, 1u);
    }
}

/* The bound the old byte test existed for: an empty part a RECOVERY opened is
 * not advanced past, so a card failing every write stops at part 1 instead of
 * minting a new empty file per failure. */
TEST(r42_does_not_advance_past_an_empty_part_a_recovery_opened) {
    Seq q;
    unsigned i;
    seq_start(&q, ADV_R42);
    for (i = 0u; i < 10u; i++) {
        seq_fail(&q, 0u);
    }
    ASSERT_TRUE(q.ended);
    ASSERT_EQ(q.refusal, REFUSE_TARGET_EXISTS);
    ASSERT_EQ(q.counter, 1u);
    ASSERT_FALSE(seq_records_a_name_twice(&q));
}

TEST(r42_a_recovery_opened_part_that_received_data_advances) {
    Seq q;
    seq_start(&q, ADV_R42);
    seq_fail(&q, 0u);
    seq_write(&q, 7u);
    seq_fail(&q, 0u);
    ASSERT_FALSE(q.ended);
    ASSERT_EQ(q.counter, 2u);
    seq_fail(&q, 0u);              /* empty AND recovery-opened: bounded */
    ASSERT_TRUE(q.ended);
    ASSERT_EQ(q.counter, 2u);
}

/* Exhaustive over every 4-step sequence of {write, fail, fail-with-drain,
 * rotate}, modelled WITHOUT a ",1" grant (asked=false; with one, the same-name
 * reopen is authorized and re-records that name -- #1124 r43, documented in
 * sd_card_manager.c): under r42 no name is ever recorded twice, and a session ends ONLY
 * when a failure finds nothing landed since the previous failure (the part it
 * would close was opened by that recovery and is empty; a drain lands in the
 * part BEFORE the reopen, so it does not count). Under the old rule some
 * sequence without that shape ends -- so the table discriminates. */
TEST(r42_never_records_a_name_twice_and_ends_only_on_back_to_back_empties) {
    unsigned code, oldEndedWithoutBackToBack = 0u;
    for (code = 0u; code < 256u; code++) {
        unsigned rule;
        for (rule = 0u; rule < 3u; rule++) {
            Seq q;
            unsigned step, c = code;
            bool backToBack = false, lastWasFail = false;
            seq_start(&q, (AdvanceRule)rule);
            for (step = 0u; step < 4u; step++, c >>= 2) {
                switch (c & 3u) {
                case 0u: seq_write(&q, 3u); lastWasFail = false; break;
                case 1u:
                    if (lastWasFail) {
                        backToBack = true;
                    }
                    seq_fail(&q, 0u);
                    lastWasFail = true;
                    break;
                case 2u: seq_fail(&q, 4u); lastWasFail = true; break;
                default: seq_rotate(&q); lastWasFail = false; break;
                }
            }
            seq_stop(&q);
            if (rule != ADV_BYTES_ONLY) {
                ASSERT_FALSE(seq_records_a_name_twice(&q));
                ASSERT_EQ(q.ended, backToBack);
                ASSERT_TRUE(q.counter < SEQ_MAX_PARTS);
            } else if (q.ended && !backToBack) {
                oldEndedWithoutBackToBack++;
            }
        }
    }
    ASSERT_TRUE(oldEndedWithoutBackToBack > 0u);
}


/* ------------------------------------------------------------------------
 * #1365: #1031's recovery honours the rotation ceiling.
 *
 * Rotation opens a next part only while fileCounter < MAX_SPLIT_FILES, so its
 * last part is MAX_SPLIT_FILES (9999). Recovery advanced with no bound, past
 * the highest index a session is meant to write (#1124 Residual 9, then also
 * outside the foreign-record check that #1367 later removed). ADV_R42 is the
 * firmware before #1365; ADV_1365 is after.
 * The sessions below are observed from part MAX-1 on (seq_start_at); the
 * parts before it are not tracked, which none of these assertions need.
 * ------------------------------------------------------------------------ */
TEST(r42_recovery_ran_past_the_rotation_ceiling) {
    Seq q;
    seq_start_at(&q, ADV_R42, MODEL_MAX_SPLIT_FILES - 1u);
    seq_write(&q, 9u);
    seq_fail(&q, 0u);
    seq_write(&q, 9u);
    seq_fail(&q, 0u);
    ASSERT_FALSE(q.ended);
    ASSERT_EQ(q.counter, MODEL_MAX_SPLIT_FILES + 1u);
    ASSERT_TRUE(q.maxOpened > MODEL_MAX_SPLIT_FILES);
}

TEST(r1365_a_failure_in_the_last_part_ends_the_session) {
    Seq q;
    seq_start_at(&q, ADV_1365, MODEL_MAX_SPLIT_FILES - 1u);
    seq_write(&q, 9u);
    seq_fail(&q, 0u);
    /* Part 9999 is one rotation can open too, so recovery may continue in it. */
    ASSERT_FALSE(q.ended);
    ASSERT_EQ(q.counter, MODEL_MAX_SPLIT_FILES);
    seq_write(&q, 9u);
    seq_fail(&q, 0u);
    ASSERT_TRUE(q.ended);
    ASSERT_TRUE(q.ceilingStop);
    ASSERT_EQ(q.refusal, REFUSE_NONE);   /* the ceiling, not the gate */
    ASSERT_EQ(q.counter, MODEL_MAX_SPLIT_FILES);
    ASSERT_EQ(q.maxOpened, MODEL_MAX_SPLIT_FILES);
    ASSERT_EQ(q.nRecords, 2u);
    ASSERT_EQ(q.records[0], MODEL_MAX_SPLIT_FILES - 1u);
    ASSERT_EQ(q.records[1], MODEL_MAX_SPLIT_FILES);
    ASSERT_FALSE(seq_records_a_name_twice(&q));
}

/* r42 advances past an empty part a ROTATION opened. At the ceiling that
 * advance would be the step past it, so it is the case the cap must catch
 * even though nothing landed in the part. */
TEST(r1365_an_empty_last_part_a_rotation_opened_is_not_advanced_past) {
    Seq old, q;
    seq_start_at(&old, ADV_R42, MODEL_MAX_SPLIT_FILES - 1u);
    seq_write(&old, 9u);
    seq_rotate(&old);
    seq_fail(&old, 0u);
    ASSERT_EQ(old.counter, MODEL_MAX_SPLIT_FILES + 1u);
    seq_start_at(&q, ADV_1365, MODEL_MAX_SPLIT_FILES - 1u);
    seq_write(&q, 9u);
    seq_rotate(&q);
    ASSERT_EQ(q.counter, MODEL_MAX_SPLIT_FILES);
    seq_fail(&q, 0u);
    ASSERT_TRUE(q.ended);
    ASSERT_TRUE(q.ceilingStop);
    ASSERT_EQ(q.maxOpened, MODEL_MAX_SPLIT_FILES);
}

TEST(r1365_recovery_and_rotation_stop_at_the_same_part) {
    Seq rot, rec;
    seq_start_at(&rot, ADV_1365, MODEL_MAX_SPLIT_FILES - 1u);
    seq_write(&rot, 9u);
    seq_rotate(&rot);
    seq_write(&rot, 9u);
    seq_rotate(&rot);
    seq_start_at(&rec, ADV_1365, MODEL_MAX_SPLIT_FILES - 1u);
    seq_write(&rec, 9u);
    seq_fail(&rec, 0u);
    seq_write(&rec, 9u);
    seq_fail(&rec, 0u);
    ASSERT_TRUE(rot.ended && rot.ceilingStop);
    ASSERT_TRUE(rec.ended && rec.ceilingStop);
    ASSERT_EQ(rot.maxOpened, MODEL_MAX_SPLIT_FILES);
    ASSERT_EQ(rec.maxOpened, rot.maxOpened);
}

/* Exhaustive over every 5-step sequence of {write, fail, fail-with-drain,
 * rotate}, from each of the last four parts below the ceiling and from the
 * ceiling itself: under ADV_1365 no part past MAX_SPLIT_FILES is ever opened
 * and no name is recorded twice (no ",1" grant, as in the r42 table). Under
 * ADV_R42 some sequence opens one, so the table discriminates. */
TEST(r1365_no_sequence_opens_a_part_past_the_ceiling) {
    unsigned first, code, oldOpenedPastCeiling = 0u;
    for (first = MODEL_MAX_SPLIT_FILES - 4u;
         first <= MODEL_MAX_SPLIT_FILES; first++) {
        for (code = 0u; code < 1024u; code++) {
            unsigned rule;
            for (rule = ADV_R42; rule <= ADV_1365; rule++) {
                Seq q;
                unsigned step, c = code;
                seq_start_at(&q, (AdvanceRule)rule, first);
                for (step = 0u; step < 5u; step++, c >>= 2) {
                    switch (c & 3u) {
                    case 0u: seq_write(&q, 3u); break;
                    case 1u: seq_fail(&q, 0u); break;
                    case 2u: seq_fail(&q, 4u); break;
                    default: seq_rotate(&q); break;
                    }
                }
                seq_stop(&q);
                ASSERT_FALSE(q.outOfModel);
                if (rule == ADV_1365) {
                    ASSERT_TRUE(q.maxOpened <= MODEL_MAX_SPLIT_FILES);
                    ASSERT_TRUE(q.counter <= MODEL_MAX_SPLIT_FILES);
                    ASSERT_FALSE(seq_records_a_name_twice(&q));
                } else if (q.maxOpened > MODEL_MAX_SPLIT_FILES) {
                    oldOpenedPastCeiling++;
                }
            }
        }
    }
    ASSERT_TRUE(oldOpenedPastCeiling > 0u);
}


int main(void) {
    RUN(r18_truncates_an_existing_target_without_being_asked);
    RUN(c_refuses_an_existing_target);
    RUN(c_overwrites_an_existing_target_when_asked);
    RUN(c_opens_a_fresh_target_with_no_opt_in);
    RUN(r18_deletes_another_captures_manifest_with_nothing_overwritten);
    RUN(c_refuses_rather_than_deleting_a_manifest_it_cannot_claim);
    RUN(c_removes_a_prior_manifest_only_when_authorised);
    RUN(our_own_live_manifest_is_never_removed_in_either_shape);
    RUN(r18_proceeds_when_the_target_cannot_be_inspected);
    RUN(c_fails_closed_when_the_target_cannot_be_inspected);
    RUN(the_opt_in_does_not_override_a_fail_closed_inspection);
    RUN(c_fails_closed_when_the_manifest_cannot_be_inspected);
    RUN(a_directory_at_the_target_name_is_refused_not_opened);
    RUN(a_directory_at_the_manifest_name_is_left_alone);
    RUN(without_the_opt_in_c_destroys_nothing_anywhere_in_the_table);
    RUN(with_the_opt_in_every_inspectable_case_proceeds);
    RUN(a_refusal_without_the_disarm_wedges_the_card);
    RUN(a_refusal_disarms_the_session_so_the_card_stays_usable);
    RUN(every_refusal_reason_disarms_the_session);
    RUN(a_successful_open_leaves_the_session_armed);
    RUN(r19_gate_and_creation_disagreed_on_a_subdirectory_target);
    RUN(r19_honoured_an_opt_in_on_a_recorded_sets_part);
    RUN(c_refuses_an_opt_in_on_a_recorded_sets_part);
    RUN(r19_read_an_inspector_fault_as_permission);
    RUN(c_refuses_when_the_inspector_cannot_tell);
    RUN(a_directory_change_withdraws_the_authorisation);
    RUN(the_authorisation_is_consumed_so_a_second_session_is_refused);
    RUN(r19_never_consumed_so_a_second_session_silently_overwrote);
    RUN(a_refused_session_still_consumes_the_authorisation);
    RUN(r20_honoured_a_grant_after_the_resolved_path_moved);
    RUN(r21_refuses_a_grant_whose_resolved_path_moved);
    RUN(r21_refuses_a_grant_that_recorded_no_subject);
    RUN(r21_honours_a_grant_for_the_path_it_was_given_for);
    RUN(every_r21_refusal_reason_also_disarms_the_session);
    RUN(the_audited_r27_refused_a_fresh_file_with_a_padded_suffix);
    RUN(a_padded_suffix_does_not_trip_the_recorded_part_refusal);
    RUN(an_unpadded_part_of_a_recorded_set_is_still_refused);
    RUN(r39_refused_its_own_manifest_after_error_recovery);
    RUN(r39_deleted_its_own_manifest_after_recovery_with_the_grant);
    RUN(r40_continues_after_recovery_and_leaves_its_manifest_alone);
    RUN(r40_a_resized_owned_manifest_is_refused_and_never_removed);
    RUN(r40_a_manifest_this_session_did_not_create_is_treated_as_before);
    RUN(r41_refused_its_own_empty_part_after_a_failed_first_write);
    RUN(r42_continues_in_part_1_after_a_failed_first_write);
    RUN(r42_advances_past_an_empty_part_a_rotation_opened);
    RUN(r42_advances_when_bytes_landed_as_before);
    RUN(r42_does_not_advance_past_an_empty_part_a_recovery_opened);
    RUN(r42_a_recovery_opened_part_that_received_data_advances);
    RUN(r42_never_records_a_name_twice_and_ends_only_on_back_to_back_empties);
    RUN(r42_recovery_ran_past_the_rotation_ceiling);
    RUN(r1365_a_failure_in_the_last_part_ends_the_session);
    RUN(r1365_an_empty_last_part_a_rotation_opened_is_not_advanced_past);
    RUN(r1365_recovery_and_rotation_stop_at_the_same_part);
    RUN(r1365_no_sequence_opens_a_part_past_the_ceiling);
    return TEST_SUMMARY();
}
