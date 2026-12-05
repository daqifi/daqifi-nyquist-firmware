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
    /* r21 item 3: another capture's manifest records this exact path. */
    REFUSE_FOREIGN_RECORD,
    /* r21 item 3, fail closed: a manifest could not be read or parsed. */
    REFUSE_MANIFEST_UNPARSABLE,
} Refusal;

/* r21 item 3: what the OTHER manifests in this directory look like.
 *
 * FOREIGN_PRESENT_ONLY is the control that stops "refuse whenever anyone else
 * logged here" from passing: sharing a directory is ordinary and must not
 * refuse. FOREIGN_UNPARSABLE is the third state -- a manifest that cannot be
 * read is NOT a manifest that records nothing, and reading it as the latter is
 * what turns this scan into a clean-bill generator. */
typedef enum {
    FOREIGN_NONE = 0,
    FOREIGN_PRESENT_ONLY,
    FOREIGN_RECORDS_TARGET,
    FOREIGN_UNPARSABLE
} ForeignKind;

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
    ForeignKind foreign;     /* r21 item 3 */
    /* r21 audit: how many foreign manifests sit in the directory, and whether
     * one of them is actually a DATA file that merely ends in .mfst. */
    unsigned foreignManifests;
    bool     mfstNameIsADataFile;
    bool     realManifestIsDamaged;
    /* r22 audit: a FOREIGN record whose part index is past this session's own
     * limit (exp-5000.csv), and the bucket-parent layout. */
    bool     foreignOverLimitRecord;
    bool     dirIsBucket;
    bool     parentRecordsTarget;
    /* r23 audit (:2980): a manifest INSIDE one of our bucket children, written
     * by a session configured at `D/P001`. The mirror of the parent case: we
     * are at the top of the bucket set and must look DOWN. */
    bool     bucketChildRecordsTarget;
    /* r23 audit (:424): a foreign record whose index OVERFLOWS the parse. */
    bool     foreignOverflowRecord;
    /* r25 audit (:2890): THIS session's own part counter is at or above the
     * bitset's range. Reachable because the existing-target REOPEN path
     * suppresses the bucket roll AND the count that feeds it, so the counter
     * is not bounded by bucket capacity. */
    bool     counterAboveLimit;
    /* r28 (:2728): the target's name carries a PADDED suffix (exp-01.csv),
     * which "%u" never emits, so it can never be one of our parts. */
    bool     targetHasPaddedSuffix;
    /* r30 (:3311): the configured filename carries a subdirectory, and a
     * FOREIGN manifest in `<dir>/sub` records this target. */
    bool     nameSubdirRecordsTarget;
    /* r30 (:3141): the configured filename's subdirectory is named like a
     * bucket (SD:FILE "P001/exp.csv"), so THIS SESSION'S OWN manifest sits in
     * a directory the scan reads as a bucket child. Opening it would hit
     * FF_FS_LOCK and FAULT. */
    bool     ownManifestInScannedChild;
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
    /* r21 item 3: refuse a target that another capture's manifest records. */
    bool refuseForeignRecord;
    /* r21 item 3: a manifest that cannot be parsed REFUSES. False models the
     * attractive wrong version -- skip the bad line and carry on -- which makes
     * a corrupt manifest read as recording nothing. */
    bool scanFaultRefuses;
    /* r21 audit HIGH (:2915): a COUNT of pre-existing manifests must never
     * refuse a session. False reproduces what the audit blocked -- a FAULT
     * past 16 manifests, which disarmed every capture after 17 short sessions
     * in one directory. */
    bool countNeverRefuses;
    /* r21 audit MEDIUM (:2909): a .mfst is identified by CONTENT, so a data
     * file wearing that name is skipped rather than parsed-and-FAULTed. */
    bool identifyByContent;
    /* r22 audit MEDIUM (:2871): an index past our part limit is SKIPPED. False
     * reproduces r21, which FAULTed -- and FAULT is a refusal, so one foreign
     * exp-5000.csv disarmed every capture in the directory. */
    bool overLimitIsSkipped;
    /* r22 audit MEDIUM (:2930): when the configured directory is itself a
     * bucket, the PARENT is scanned too -- for every session, not just an
     * opt-in, because creation alone invalidates a parent's record. */
    bool scansParentOfBucket;
    /* r23 audit HIGH (:2980): the immediate bucket CHILDREN are scanned too. */
    bool scansBucketChildren;
    /* r23 audit MEDIUM (:424): an overflowing index is SKIPPED. False
     * reproduces r22, which faulted -- so `exp-4294967296.csv` refused. */
    bool overflowIsSkipped;
    /* r25 audit HIGH (:2890): an index the bitset cannot represent routes to
     * the EXACT comparison. False reproduces r24, which SKIPPED it -- a FALSE
     * NEGATIVE in the core check, which is a silent miss rather than a loud
     * refusal and so strictly worse than the faults r22-r24 removed. */
    bool aboveLimitRoutesToExact;
    /* r28 audit MEDIUM (:2728): a PADDED suffix is not a recorded part of
     * ours, so it must not trip the recorded-part refusal. False reproduces
     * r27, which stripped "-01" and refused over an unrelated exp.csv.mfst. */
    bool paddedSuffixIsNotOurs;
    /* r28 audit HIGH (:3234): up and down are NOT exclusive -- a bucket-named
     * configured directory must scan BOTH its parent and its own children. */
    bool scansBothDirections;
    /* ⛔ r30 audit HIGH (:3311, reported THREE rounds running): the configured
     * FILENAME's own subdirectory chain is scanned too. SD:FILE "sub/exp.csv"
     * keeps this session's manifest in `<dir>/sub`, which none of the three
     * bucket-shaped locations covers. False reproduces r29, where such a
     * record was invisible and rotation recreated a recorded part. */
    bool scansNameSubdir;
    /* ⛔ r30 audit HIGH (:3141): our own manifest is excluded from the scan by
     * FULL PATH, not by leaf-and-only-in-the-own-directory. False reproduces
     * r29, where SD:FILE "P001/exp.csv" put our manifest in a scanned BUCKET
     * CHILD, the scan opened it, FF_FS_LOCK (10) returned FR_LOCKED, and the
     * scan FAULTED -- killing our own capture. A false refusal, not a bypass,
     * which is why it needs its own flag rather than riding on a scan flag. */
    bool excludesOwnManifestByFullPath;
    /* ⛔⛔ r40 finding 1 (audit r39 HIGH :4089/:5092): THIS SESSION'S manifest
     * is recognised by OWNERSHIP, not only by a live handle. #1031's error
     * recovery closes it and unmounts (invalidating the handle), then
     * continues the SAME session; through r39 the gate then read it as
     * somebody else's -- refused by default, DELETED with the grant. r40 keeps
     * `manifestOwnedBySession` and claims the file only when its size equals
     * the bytes this session wrote; anything else refuses, grant or not. */
    bool ownershipOutlivesHandle;
} Shape;

static const Shape SHAPE_R18 = { true,  false, false, false, false, false,
                                 false, false, false, false, false,
                                 false, false, 
                                 false, false, false,
                                         false, false };
/* r19 as shipped: refuse-by-default and the disarm, but the gate still derived
 * the manifest name independently, honoured an opt-in on a recorded set's
 * part, let an inspector fault read as permissive, and never consumed. */
static const Shape SHAPE_R19 = { false, true,  false, false, false, false,
                                 false, false, false, false, false,
                                 false, false, 
                                 false, false, false,
                                         false, false };
/* r20 as shipped: everything r19 lacked, and none of r21's three. This is the
 * baseline every r21 test is differential against -- without it, "the fix
 * works" would be a claim about a shape nobody ever ran. */
static const Shape SHAPE_R20 = { false, true,  true,  true,  true,  true,
                                 false, false, false, false, false,
                                 false, false, 
                                 false, false, false,
                                         false, false };
/* What the r21 audit BLOCKED: every r21 property, and neither audit fix. This
 * is the baseline the two arms below are differential against. */
static const Shape SHAPE_R21_AUDITED = { false, true, true, true, true, true,
                                         true, true, true, false, false,
                                         false, false, 
                                         false, false, false,
                                         false, false };
/* What the r22 audit BLOCKED: every r21 fix plus both r21-audit fixes, and
 * neither r22-audit fix. The baseline the arms below are differential against. */
/* What the r23 BLIND leg found at: every fix through r22's audit, and neither
 * r23 fix. (r23's steered leg failed on capacity, so that round is INCOMPLETE
 * coverage -- this baseline is named for what it contains, not for a clean
 * round.) */
/* What r27's audit found at: every fix through r27, and none of r28's. */
static const Shape SHAPE_R27_AUDITED = { false, true, true, true, true, true,
                                         true, true, true, true, true,
                                         true, true, true, true, true,
                                         false, false };
/* What r25's blind leg found at: every fix through r24, and not r25's. */
static const Shape SHAPE_R24_AUDITED = { false, true, true, true, true, true,
                                         true, true, true, true, true,
                                         true, true, true, true, false,
                                         false, false };
static const Shape SHAPE_R23_AUDITED = { false, true, true, true, true, true,
                                         true, true, true, true, true,
                                         true, true, false, false, false,
                                         false, false };
static const Shape SHAPE_R22_AUDITED = { false, true, true, true, true, true,
                                         true, true, true, true, true,
                                         false, false, 
                                         false, false, false,
                                         false, false };
/* What the r30 audit BLOCKED: every fix through r29, and NEITHER r30 fix. The
 * two new flags default to false, which is the whole point of appending them
 * -- every historical shape keeps its meaning without being edited. */
static const Shape SHAPE_R30_AUDITED = { false, true,  true,  true,  true,  true,
                                 true,  true,  true,  true,  true,
                                 true,  true,
                                 true,  true, true,
                                         true,  true };
static const Shape SHAPE_C   = { false, true,  true,  true,  true,  true,
                                 true,  true,  true,  true,  true,
                                 true,  true,  
                                 true,  true, true,
                                         true,  true,
                                         /* r30: */ true, true,
                                         /* r40: */ true };
/* r21 with the scan's fail-closed arm removed: the one-line mistake that makes
 * an unparseable manifest read as empty. Everything else intact. */
static const Shape SHAPE_C_SCAN_SKIPS = { false, true, true, true, true, true,
                                          true, true, false, true, true,
                                          true, true, 
                                          true, true, true,
                                         true, true };
/* C's gate without the disarm: what this PR shipped before conv-ts asked
 * whether a refused session leaves the card usable. */
static const Shape SHAPE_C_NO_DISARM = { false, false, true, true, true, true,
                                         true, true, true, true, true,
                                         true, true, 
                                         true, true, true,
                                         true, true };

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
    w.foreign = FOREIGN_NONE;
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
    /* r21 item 3: no foreign manifest may RECORD this target. OUTSIDE the
     * opt-in: a granted session can TRUNCATE a recorded file, but ANY session
     * can CREATE one at a recorded-but-deleted name, and both leave that
     * manifest describing bytes it never recorded. */
    /* r21 audit HIGH (:2915): the manifest COUNT. A cap here is a refusal, and
     * a refusal driven by how much the user has already logged is a brick. */
    if (s.refuseForeignRecord && !s.countNeverRefuses
            && (w->foreignManifests > 16u)) {
        w->refusal = REFUSE_MANIFEST_UNPARSABLE;
        return;
    }
    /* r21 audit MEDIUM (:2909): a DATA file that merely ends in .mfst. Parsed
     * as a manifest it fails and FAULTs, blocking every later capture; the fix
     * identifies by content and skips it. A genuinely DAMAGED manifest still
     * faults -- that distinction is the whole point. */
    if (s.refuseForeignRecord && w->mfstNameIsADataFile && !s.identifyByContent) {
        w->refusal = REFUSE_MANIFEST_UNPARSABLE;
        return;
    }
    if (s.refuseForeignRecord && w->realManifestIsDamaged && s.scanFaultRefuses) {
        w->refusal = REFUSE_MANIFEST_UNPARSABLE;
        return;
    }
    /* r22 audit MEDIUM (:2871): a foreign record whose index is past our own
     * part limit. It cannot be one of our names, so there is nothing to check
     * -- skip it. r21 FAULTed, i.e. refused. */
    if (s.refuseForeignRecord && w->foreignOverLimitRecord
            && !s.overLimitIsSkipped) {
        w->refusal = REFUSE_MANIFEST_UNPARSABLE;
        return;
    }
    /* r28 audit MEDIUM (:2728): a PADDED suffix (exp-01.csv) is a name "%u"
     * never emits, so it is not one of our parts and must not trip the
     * recorded-part refusal. r27 stripped it and refused over an unrelated
     * manifest -- a FOREIGN name tripping a refusal, the 4th of that class. */
    if (s.refusePartOfRecordedSet && w->targetHasPaddedSuffix
            && !s.paddedSuffixIsNotOurs) {
        w->refusal = REFUSE_MANIFEST_NOT_OURS;
        return;
    }
    /* r23 audit MEDIUM (:424): a foreign record whose index overflows the
     * parse. Same answer as an over-limit one -- it cannot be a name we open,
     * so skip it. r22 faulted, i.e. refused. */
    if (s.refuseForeignRecord && w->foreignOverflowRecord
            && !s.overflowIsSkipped) {
        w->refusal = REFUSE_MANIFEST_UNPARSABLE;
        return;
    }
    /* ⛔⛔ r25 audit HIGH (:2890): a foreign record ABOVE the bitset's range,
     * and OUR counter is up there too. The bitset cannot represent it, so
     * SKIPPING it is a false negative -- it must route to the exact check. */
    if (s.refuseForeignRecord && w->foreignOverLimitRecord
            && w->counterAboveLimit) {
        if (s.aboveLimitRoutesToExact) {
            w->refusal = REFUSE_FOREIGN_RECORD;
            return;
        }
        /* r24's behaviour: skipped, so the collision went unseen. */
    }
    /* r23 audit HIGH (:2980): the record lives in a manifest INSIDE one of our
     * bucket children, written by a session configured there. The mirror of
     * the parent case, and it needs no opt-in for the same reason. */
    /* ⛔ r28 audit HIGH (:3234): the DOWNWARD scan is gated on more than
     * scansBucketChildren. Through r27 the two directions were treated as
     * EXCLUSIVE -- a bucket-named configured directory looked UP and returned
     * -- so its own bucket CHILD went unread. The model has to carry that
     * gating or the r27 baseline cannot reproduce the defect. */
    /* ⛔⛔ r30 audit HIGH (:3141): OUR OWN WRITE-OPEN MANIFEST, IN A SCANNED
     * CHILD. Checked FIRST because it is the scan DYING, not a verdict it
     * reaches: with SD:FILE "P001/exp.csv" our manifest sits in `D/P001`, the
     * scan reads that as a bucket child, opens the manifest, and FatFs refuses
     * the duplicate open with FR_LOCKED (FF_FS_LOCK is 10). sd_ScanOneDirectory
     * turns a failed open into FAULT, which the caller reports as the
     * unparsable-manifest refusal -- so the modelled refusal is the same one a
     * genuinely corrupt manifest produces, which is itself worth knowing: the
     * operator could not tell the two apart. */
    if (s.refuseForeignRecord && w->ownManifestInScannedChild
            && s.scansBucketChildren && !s.excludesOwnManifestByFullPath) {
        w->refusal = REFUSE_MANIFEST_UNPARSABLE;
        return;
    }
    /* ⛔⛔ r30 audit HIGH (:3311): a FOREIGN manifest in the configured
     * FILENAME's own subdirectory. Reported three rounds running while it sat
     * in the PR as a documented residual. */
    if (s.refuseForeignRecord && w->nameSubdirRecordsTarget) {
        if (s.scansNameSubdir) {
            w->refusal = REFUSE_FOREIGN_RECORD;
            return;
        }
        /* r29's behaviour: `<dir>/sub` was never read, so the collision was
         * missed SILENTLY -- no refusal, and rotation recreates the recorded
         * part under the old manifest's size and CRC. */
    }
    if (s.refuseForeignRecord && w->bucketChildRecordsTarget
            && (!w->dirIsBucket || s.scansBothDirections)) {
        if (s.scansBucketChildren) {
            w->refusal = REFUSE_FOREIGN_RECORD;
            return;
        }
        /* r23's behaviour: the bucket children were never read. */
    }
    /* r22 audit MEDIUM (:2930): the configured directory IS a bucket and the
     * record lives in the parent's manifest. Needs no opt-in: the part was
     * deleted, so creating it refuses nothing and the parent's record starts
     * describing our bytes. */
    if (s.refuseForeignRecord && w->dirIsBucket && w->parentRecordsTarget) {
        if (s.scansParentOfBucket) {
            w->refusal = REFUSE_FOREIGN_RECORD;
            return;
        }
        /* r22's behaviour: the parent was never read. */
    }
    if (s.refuseForeignRecord) {
        if (w->foreign == FOREIGN_RECORDS_TARGET) {
            w->refusal = REFUSE_FOREIGN_RECORD;
            return;
        }
        if (w->foreign == FOREIGN_UNPARSABLE) {
            if (s.scanFaultRefuses) {
                w->refusal = REFUSE_MANIFEST_UNPARSABLE;
                return;
            }
            /* The attractive wrong version: the bad line is skipped, so the
             * manifest reads as recording nothing and the write proceeds. */
        }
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

/* ---- r21 item 3: a foreign manifest's records are off limits ----------- */

TEST(r20_truncated_a_file_another_manifest_records) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    w.foreign = FOREIGN_RECORDS_TARGET;
    model_arm_session(&w, SHAPE_R20);
    model_open_target(&w, SHAPE_R20);
    ASSERT_TRUE(w.opened);  /* that manifest now describes bytes it never saw */
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

TEST(r21_refuses_a_target_another_manifest_records) {
    World w = world(FS_FILE, FS_ABSENT, false, true);
    w.foreign = FOREIGN_RECORDS_TARGET;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_FOREIGN_RECORD);
    ASSERT_FALSE(model_is_busy(&w));
}

/* ⛔⛔ THE SCOPE CASE, and the one my first design would have missed.
 *
 * No opt-in, and the target does NOT exist -- so nothing is truncated and the
 * existence check never fires. The file was DELETED while its manifest was
 * kept, so creating it fresh makes that manifest assert a size and a CRC32
 * over our bytes. The harm needs no truncation, which is why this check cannot
 * live inside the opt-in. */
TEST(r21_refuses_a_recorded_name_even_with_no_opt_in) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreign = FOREIGN_RECORDS_TARGET;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_FOREIGN_RECORD);
}

/* The same world under r20: created, and the foreign record silently became a
 * lie. This is the pair that makes the test above evidence. */
TEST(r20_created_a_recorded_name_and_invalidated_the_record) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreign = FOREIGN_RECORDS_TARGET;
    model_arm_session(&w, SHAPE_R20);
    model_open_target(&w, SHAPE_R20);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

/* ⭐ THE OVER-REFUSAL CONTROL. Sharing a directory with another capture is
 * ordinary. If this fails, the guard has become "refuse whenever anyone else
 * logged here", which would break the common two-captures-one-directory case
 * and would still satisfy every refusal arm above. */
TEST(a_foreign_manifest_recording_nothing_of_ours_does_not_refuse) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreign = FOREIGN_PRESENT_ONLY;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

/* ---- r21 item 3, constraint (b): the parser never trusts the file ------- */

TEST(r21_refuses_when_a_manifest_cannot_be_parsed) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreign = FOREIGN_UNPARSABLE;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_UNPARSABLE);
    ASSERT_FALSE(model_is_busy(&w));
}

/* ⛔ The attractive wrong version, run so the arm above is not a claim about
 * code nobody wrote: skip the unparseable line and carry on. The manifest then
 * reads as recording NOTHING, which is the permissive answer over exactly the
 * input that should refuse. */
TEST(skipping_an_unparseable_line_would_have_let_it_through) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreign = FOREIGN_UNPARSABLE;
    model_arm_session(&w, SHAPE_C_SCAN_SKIPS);
    model_open_target(&w, SHAPE_C_SCAN_SKIPS);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

/* The sweep from the disarm test, re-run across the r21 worlds: every one of
 * the three new reasons must also end the operation, not merely report it.
 * A per-reason arm covering only the headline case is how the two fail-closed
 * wedges survived r19. */
TEST(every_r21_refusal_reason_also_disarms_the_session) {
    const ForeignKind kinds[] = { FOREIGN_NONE, FOREIGN_PRESENT_ONLY,
                                  FOREIGN_RECORDS_TARGET, FOREIGN_UNPARSABLE };
    unsigned seenAuth = 0, seenForeign = 0, seenUnparsable = 0;
    for (unsigned k = 0; k < 4; k++) {
        for (unsigned asked = 0; asked < 2; asked++) {
            for (unsigned moved = 0; moved < 2; moved++) {
                World w = world(FS_ABSENT, FS_ABSENT, false, asked != 0);
                w.foreign = kinds[k];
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
                if (w.refusal == REFUSE_AUTH_PATH_CHANGED)   { seenAuth++; }
                if (w.refusal == REFUSE_FOREIGN_RECORD)      { seenForeign++; }
                if (w.refusal == REFUSE_MANIFEST_UNPARSABLE) { seenUnparsable++; }
            }
        }
    }
    /* ⭐ NON-VACUITY, per reason. Without these three the sweep passes if the
     * table stopped producing that refusal at all -- which is the failure mode
     * a sweep is most prone to, because it still looks busy. */
    ASSERT_TRUE(seenAuth > 0u);
    ASSERT_TRUE(seenForeign > 0u);
    ASSERT_TRUE(seenUnparsable > 0u);
}

/* ---- r21 audit HIGH (:2915): a count must never refuse ------------------ */

/* ⛔ What the audit blocked. Seventeen short sessions in one directory -- 34
 * files, well under MAX_DIR_FILES -- and every later capture is disarmed, with
 * or without the opt-in. The guard meant to protect ordinary logging broke it. */
TEST(the_audited_r21_refused_a_session_after_seventeen_short_sessions) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreignManifests = 17u;
    model_arm_session(&w, SHAPE_R21_AUDITED);
    model_open_target(&w, SHAPE_R21_AUDITED);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_UNPARSABLE);
}

/* ⭐ The fix, and the arm the audit asked for by name: 63 manifests in the
 * directory and a fresh session still arms. The number is deliberately just
 * under MAX_DIR_FILES, because that -- not a cap of our own -- is what bounds
 * how many manifests a conforming directory can hold. */
TEST(a_manifest_count_never_refuses_a_session) {
    unsigned n;
    for (n = 0u; n <= 63u; n++) {
        World w = world(FS_ABSENT, FS_ABSENT, false, false);
        w.foreignManifests = n;
        model_arm_session(&w, SHAPE_C);
        model_open_target(&w, SHAPE_C);
        model_finish_refusal(&w, SHAPE_C);
        ASSERT_TRUE(w.opened);
        ASSERT_EQ(w.refusal, REFUSE_NONE);
        ASSERT_TRUE(model_is_busy(&w));      /* still armed, still logging */
    }
}

/* ---- r21 audit MEDIUM (:2909): .mfst is not proof of being a manifest --- */

TEST(the_audited_r21_faulted_on_a_data_file_named_mfst) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.mfstNameIsADataFile = true;
    model_arm_session(&w, SHAPE_R21_AUDITED);
    model_open_target(&w, SHAPE_R21_AUDITED);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_UNPARSABLE);
}

TEST(a_non_manifest_file_named_mfst_is_skipped_not_faulted) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.mfstNameIsADataFile = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

/* ⭐ THE CONTROL that stops the fix becoming "skip everything that does not
 * parse". A file that IS a manifest and is DAMAGED is a damaged record, not an
 * unrelated file, and must still refuse. Without this arm, identifying by
 * content could degrade into ignoring every manifest it found hard to read --
 * which is the clean-bill generator the whole fail-closed design exists to
 * avoid. */
TEST(a_damaged_real_manifest_still_refuses) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.realManifestIsDamaged = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_UNPARSABLE);
    ASSERT_FALSE(model_is_busy(&w));
}

/* ---- r22 audit MEDIUM (:2871): a big foreign index is not a fault ------- */

TEST(the_audited_r22_faulted_on_a_foreign_record_with_a_large_index) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreignOverLimitRecord = true;
    model_arm_session(&w, SHAPE_R22_AUDITED);
    model_open_target(&w, SHAPE_R22_AUDITED);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_UNPARSABLE);
}

/* ⭐ The arm the audit asked for by name: an exp-5000.csv record in the
 * directory, and a fresh exp.csv session still ARMS. */
TEST(a_foreign_record_with_an_index_past_our_limit_still_arms) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreignOverLimitRecord = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
    ASSERT_TRUE(model_is_busy(&w));
}

/* ---- r22 audit MEDIUM (:2930): the parent of a bucket directory --------- */

/* ⛔ The default path, with NO opt-in. r21 narrowed the opt-in away from this
 * layout, which closed truncation and left creation open. */
TEST(the_audited_r22_recreated_a_part_recorded_by_the_parents_manifest) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.dirIsBucket = true;
    w.parentRecordsTarget = true;
    model_arm_session(&w, SHAPE_R22_AUDITED);
    model_open_target(&w, SHAPE_R22_AUDITED);
    ASSERT_TRUE(w.opened);            /* the parent was never read */
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

TEST(a_bucket_directory_scans_its_parent_even_without_the_opt_in) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.dirIsBucket = true;
    w.parentRecordsTarget = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_FOREIGN_RECORD);
    ASSERT_FALSE(model_is_busy(&w));
}

/* ⭐ THE CONTROL: an ordinary directory must not pay for this, and a bucket
 * directory whose parent records nothing of ours must still log. Without these
 * the two arms above are satisfied by "refuse whenever the directory looks
 * like a bucket", which would break ordinary logging into a bucket. */
TEST(a_bucket_directory_whose_parent_records_nothing_still_logs) {
    World a = world(FS_ABSENT, FS_ABSENT, false, false);
    a.dirIsBucket = true;             /* parentRecordsTarget stays false */
    model_arm_session(&a, SHAPE_C);
    model_open_target(&a, SHAPE_C);
    ASSERT_TRUE(a.opened);
    ASSERT_EQ(a.refusal, REFUSE_NONE);

    World b = world(FS_ABSENT, FS_ABSENT, false, false);
    b.parentRecordsTarget = true;     /* but the directory is NOT a bucket, so
                                       * there is no parent to consult */
    model_arm_session(&b, SHAPE_C);
    model_open_target(&b, SHAPE_C);
    ASSERT_TRUE(b.opened);
    ASSERT_EQ(b.refusal, REFUSE_NONE);
}

/* ---- r23 audit MEDIUM (:424): an overflowing index skips ---------------- */

TEST(the_audited_r23_faulted_on_a_foreign_record_whose_index_overflows) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreignOverflowRecord = true;
    model_arm_session(&w, SHAPE_R23_AUDITED);
    model_open_target(&w, SHAPE_R23_AUDITED);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_UNPARSABLE);
}

TEST(a_foreign_record_whose_index_overflows_still_arms) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreignOverflowRecord = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
    ASSERT_TRUE(model_is_busy(&w));
}

/* ---- r23 audit HIGH (:2980): bucket children, the mirror of the parent --- */

TEST(the_audited_r23_missed_a_manifest_inside_a_bucket_child) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.bucketChildRecordsTarget = true;
    model_arm_session(&w, SHAPE_R23_AUDITED);
    model_open_target(&w, SHAPE_R23_AUDITED);
    ASSERT_TRUE(w.opened);            /* the children were never read */
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

TEST(a_manifest_inside_a_bucket_child_is_found_without_the_opt_in) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.bucketChildRecordsTarget = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_FOREIGN_RECORD);
    ASSERT_FALSE(model_is_busy(&w));
}

/* ---- r30 audit HIGH (:3141): our own manifest must not fault the scan ---- */

/* ⛔⛔ THE FALSE REFUSAL, and it is our OWN session we were refusing.
 * SD:FILE "P001/exp.csv" is legal, and it puts this session's manifest in
 * `D/P001` -- which the scan reads as a rotation bucket. The old exclusion was
 * keyed on (leaf, isOwnDir) and the bucket pass sets isOwnDir false, so the
 * scan opened our own write-open manifest. FF_FS_LOCK is 10, so FatFs returns
 * FR_LOCKED, the scan FAULTS, and the capture dies.
 *
 * ⭐ NOTE WHAT THE OPERATOR SAW: the same refusal a genuinely corrupt manifest
 * produces. A false refusal wearing a true refusal's name is worse than a bare
 * failure, because the obvious next step -- go and inspect the "corrupt"
 * manifest -- leads away from the cause. */
TEST(the_audited_r29_faulted_on_our_own_manifest_in_a_scanned_bucket) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.ownManifestInScannedChild = true;
    model_arm_session(&w, SHAPE_R30_AUDITED);
    model_open_target(&w, SHAPE_R30_AUDITED);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_MANIFEST_UNPARSABLE);
}

TEST(our_own_manifest_in_a_scanned_bucket_no_longer_faults_the_scan) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.ownManifestInScannedChild = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
    ASSERT_TRUE(model_is_busy(&w));
}

/* ⭐⭐ THE CONTROL THE FIX ACTUALLY NEEDS, and the one a careless version would
 * fail: excluding our own manifest must NOT stop the bucket scan reading a
 * GENUINELY foreign manifest in the same directory. The cheap wrong fix --
 * skip the bucket pass when the name has a subdirectory, or exclude by leaf
 * everywhere -- passes the two tests above and silently disables the scan.
 * Asserted in the SAME shape, so "it no longer faults" cannot be bought by
 * scanning nothing. */
TEST(excluding_our_own_manifest_does_not_stop_the_bucket_scan) {
    World own = world(FS_ABSENT, FS_ABSENT, false, false);
    own.ownManifestInScannedChild = true;
    model_arm_session(&own, SHAPE_C);
    model_open_target(&own, SHAPE_C);
    ASSERT_EQ(own.refusal, REFUSE_NONE);          /* ours: skipped */

    World foreign = world(FS_ABSENT, FS_ABSENT, false, false);
    foreign.bucketChildRecordsTarget = true;
    model_arm_session(&foreign, SHAPE_C);
    model_open_target(&foreign, SHAPE_C);
    ASSERT_EQ(foreign.refusal, REFUSE_FOREIGN_RECORD);  /* theirs: still read */

    /* and both at once: our own manifest present AND a foreign record in the
     * same bucket -- the foreign one must still decide the outcome. */
    World both = world(FS_ABSENT, FS_ABSENT, false, false);
    both.ownManifestInScannedChild = true;
    both.bucketChildRecordsTarget = true;
    model_arm_session(&both, SHAPE_C);
    model_open_target(&both, SHAPE_C);
    ASSERT_FALSE(both.opened);
    ASSERT_EQ(both.refusal, REFUSE_FOREIGN_RECORD);
}

/* ---- r30 audit HIGH (:3311): the configured name's subdirectory ---------- */

/* ⛔ REPORTED THREE ROUNDS RUNNING (r28 :3113, r29 and r30 :3311, both legs
 * each time) while it sat in the PR as documented Residual 2. These two arms
 * are why it is now closed: the gap was a silent MISS, which is the failure
 * direction this whole row exists to prevent. */
TEST(the_audited_r29_missed_a_manifest_in_the_names_subdirectory) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.nameSubdirRecordsTarget = true;
    model_arm_session(&w, SHAPE_R30_AUDITED);
    model_open_target(&w, SHAPE_R30_AUDITED);
    ASSERT_TRUE(w.opened);            /* `<dir>/sub` was never read */
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

TEST(a_manifest_in_the_names_subdirectory_is_found_without_the_opt_in) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.nameSubdirRecordsTarget = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_FOREIGN_RECORD);
    ASSERT_FALSE(model_is_busy(&w));
}

/* ⭐ BOTH DIRECTIONS, AND THEY ARE EXCLUSIVE. A session inside a bucket looks
 * UP; one at the top of a bucket set looks DOWN. The pair matters because an
 * implementation doing only one passes half the arms above, and because doing
 * both unconditionally would double the scan for every session. The control is
 * the ordinary directory, which must pay for neither. */
TEST(the_scan_looks_up_from_a_bucket_and_down_from_its_parent) {
    World up = world(FS_ABSENT, FS_ABSENT, false, false);
    up.dirIsBucket = true;
    up.parentRecordsTarget = true;
    model_open_target(&up, SHAPE_C);
    ASSERT_EQ(up.refusal, REFUSE_FOREIGN_RECORD);

    World down = world(FS_ABSENT, FS_ABSENT, false, false);
    down.bucketChildRecordsTarget = true;
    model_open_target(&down, SHAPE_C);
    ASSERT_EQ(down.refusal, REFUSE_FOREIGN_RECORD);

    World plain = world(FS_ABSENT, FS_ABSENT, false, false);
    model_open_target(&plain, SHAPE_C);
    ASSERT_TRUE(plain.opened);
    ASSERT_EQ(plain.refusal, REFUSE_NONE);
}

/* ---- r25 audit HIGH (:2890): a skip that was a FALSE NEGATIVE ----------- */

/* ⛔⛔ THE DIRECTION MATTERS. r22-r24 removed six fail-CLOSED branches, where a
 * foreign name refused a session loudly. This is the opposite and is worse: the
 * collision is missed SILENTLY. Fixing a habit six times is what made me apply
 * it once where its premise did not hold -- fileCounter is NOT bounded by
 * bucket capacity, because the existing-target reopen path suppresses both the
 * bucket roll and the count that drives it. */
TEST(the_audited_r24_missed_a_collision_above_the_bitset_range) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreignOverLimitRecord = true;
    w.counterAboveLimit = true;
    model_arm_session(&w, SHAPE_R24_AUDITED);
    model_open_target(&w, SHAPE_R24_AUDITED);
    ASSERT_TRUE(w.opened);            /* skipped -- the collision went unseen */
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

TEST(an_index_above_the_bitset_range_routes_to_the_exact_check) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreignOverLimitRecord = true;
    w.counterAboveLimit = true;
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_FALSE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_FOREIGN_RECORD);
    ASSERT_FALSE(model_is_busy(&w));
}

/* ⭐ THE CONTROL, and it is the whole reason this is not just "always do the
 * exact check". An over-limit foreign record while OUR counter is in range
 * cannot collide -- different indices -- so it must still ARM, with no scan.
 * Without this row the fix above is satisfied by refusing every session that
 * shares a directory with a long-named foreign record. */
TEST(an_over_limit_record_still_arms_when_our_counter_is_in_range) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.foreignOverLimitRecord = true;   /* counterAboveLimit stays false */
    model_arm_session(&w, SHAPE_C);
    model_open_target(&w, SHAPE_C);
    model_finish_refusal(&w, SHAPE_C);
    ASSERT_TRUE(w.opened);
    ASSERT_EQ(w.refusal, REFUSE_NONE);
    ASSERT_TRUE(model_is_busy(&w));

    /* and the converse: our counter out of range with no such foreign record */
    World b = world(FS_ABSENT, FS_ABSENT, false, false);
    b.counterAboveLimit = true;
    model_open_target(&b, SHAPE_C);
    ASSERT_TRUE(b.opened);
    ASSERT_EQ(b.refusal, REFUSE_NONE);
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

/* ---- r28 audit HIGH (:3234): up and down are not exclusive ------------- */

TEST(the_audited_r27_skipped_its_own_bucket_child_when_configured_in_a_bucket) {
    World w = world(FS_ABSENT, FS_ABSENT, false, false);
    w.dirIsBucket = true;                 /* SD:DIR "D/P001" */
    w.bucketChildRecordsTarget = true;    /* a record in D/P001/P001 */
    model_arm_session(&w, SHAPE_R27_AUDITED);
    model_open_target(&w, SHAPE_R27_AUDITED);
    ASSERT_TRUE(w.opened);                /* returned after the parent */
    ASSERT_EQ(w.refusal, REFUSE_NONE);
}

TEST(a_bucket_named_directory_scans_both_its_parent_and_its_children) {
    /* DOWN, from inside a bucket -- the case r27 missed */
    World down = world(FS_ABSENT, FS_ABSENT, false, false);
    down.dirIsBucket = true;
    down.bucketChildRecordsTarget = true;
    model_arm_session(&down, SHAPE_C);
    model_open_target(&down, SHAPE_C);
    model_finish_refusal(&down, SHAPE_C);
    ASSERT_FALSE(down.opened);
    ASSERT_EQ(down.refusal, REFUSE_FOREIGN_RECORD);
    ASSERT_FALSE(model_is_busy(&down));

    /* UP, from inside a bucket -- still works */
    World up = world(FS_ABSENT, FS_ABSENT, false, false);
    up.dirIsBucket = true;
    up.parentRecordsTarget = true;
    model_open_target(&up, SHAPE_C);
    ASSERT_EQ(up.refusal, REFUSE_FOREIGN_RECORD);

    /* ⭐ and an ordinary directory with neither still logs */
    World plain = world(FS_ABSENT, FS_ABSENT, false, false);
    plain.dirIsBucket = true;             /* bucket-named, nothing recorded */
    model_open_target(&plain, SHAPE_C);
    ASSERT_TRUE(plain.opened);
    ASSERT_EQ(plain.refusal, REFUSE_NONE);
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
 * last part is MAX_SPLIT_FILES (9999). Recovery advanced with no bound, and
 * past 10063 the foreign-record check no longer covers the part it opens
 * (#1124 Residual 9). ADV_R42 is the firmware before #1365; ADV_1365 is after.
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
    RUN(r20_truncated_a_file_another_manifest_records);
    RUN(r21_refuses_a_target_another_manifest_records);
    RUN(r21_refuses_a_recorded_name_even_with_no_opt_in);
    RUN(r20_created_a_recorded_name_and_invalidated_the_record);
    RUN(a_foreign_manifest_recording_nothing_of_ours_does_not_refuse);
    RUN(r21_refuses_when_a_manifest_cannot_be_parsed);
    RUN(skipping_an_unparseable_line_would_have_let_it_through);
    RUN(every_r21_refusal_reason_also_disarms_the_session);
    RUN(the_audited_r21_refused_a_session_after_seventeen_short_sessions);
    RUN(a_manifest_count_never_refuses_a_session);
    RUN(the_audited_r21_faulted_on_a_data_file_named_mfst);
    RUN(a_non_manifest_file_named_mfst_is_skipped_not_faulted);
    RUN(a_damaged_real_manifest_still_refuses);
    RUN(the_audited_r22_faulted_on_a_foreign_record_with_a_large_index);
    RUN(a_foreign_record_with_an_index_past_our_limit_still_arms);
    RUN(the_audited_r22_recreated_a_part_recorded_by_the_parents_manifest);
    RUN(a_bucket_directory_scans_its_parent_even_without_the_opt_in);
    RUN(a_bucket_directory_whose_parent_records_nothing_still_logs);
    RUN(the_audited_r23_faulted_on_a_foreign_record_whose_index_overflows);
    RUN(a_foreign_record_whose_index_overflows_still_arms);
    RUN(the_audited_r23_missed_a_manifest_inside_a_bucket_child);
    RUN(a_manifest_inside_a_bucket_child_is_found_without_the_opt_in);
    RUN(the_audited_r29_faulted_on_our_own_manifest_in_a_scanned_bucket);
    RUN(our_own_manifest_in_a_scanned_bucket_no_longer_faults_the_scan);
    RUN(excluding_our_own_manifest_does_not_stop_the_bucket_scan);
    RUN(the_audited_r29_missed_a_manifest_in_the_names_subdirectory);
    RUN(a_manifest_in_the_names_subdirectory_is_found_without_the_opt_in);
    RUN(the_scan_looks_up_from_a_bucket_and_down_from_its_parent);
    RUN(the_audited_r27_refused_a_fresh_file_with_a_padded_suffix);
    RUN(a_padded_suffix_does_not_trip_the_recorded_part_refusal);
    RUN(an_unpadded_part_of_a_recorded_set_is_still_refused);
    RUN(the_audited_r27_skipped_its_own_bucket_child_when_configured_in_a_bucket);
    RUN(a_bucket_named_directory_scans_both_its_parent_and_its_children);
    RUN(the_audited_r24_missed_a_collision_above_the_bitset_range);
    RUN(an_index_above_the_bitset_range_routes_to_the_exact_check);
    RUN(an_over_limit_record_still_arms_when_our_counter_is_in_range);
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
