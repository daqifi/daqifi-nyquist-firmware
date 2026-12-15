/*
 * #1367 (operator direction, 2026-12-05): "always add a _2 if we ever come
 * across a duplicate name, like Windows does" -- the subset that is safe while
 * no shipped client reads SYSTem:STORage:SD:FILE?.
 *
 * Two pure pieces, header-only so tests/host drives them against a fake card:
 *
 *  1. SdPartScan_Classify: what one directory entry is, relative to a session
 *     base "<stem><ext>" and its _NNN successors (Util/SdDefaultName.h):
 *        <stem>[_NNN]-<N><ext>         a rotation-part data file
 *        <stem>[_NNN]-<N><ext>.mfst    a rotation-part NAME that is itself a
 *                                      session's manifest (a separate capture)
 *        <stem>[_NNN]<ext>.mfst        a manifest with the candidate's own name
 *        <stem>[_NNN]<ext>             the candidate's own data file
 *     The START-time scan folds these into two 64-bit masks (one bit per
 *     candidate) in ONE name-only pass: no manifest body is read, and the walk
 *     then asks no per-candidate stats. Measured on a card filled to the
 *     #689 ceiling (65 directories, ~4,150 names): the pass costs ~0.61 s,
 *     while #1366's per-candidate check cost ~0.93 s EACH (about 66 stats).
 *
 *  2. SdPartGuard_Check: the ",1" foreign-part test at the truncating open.
 *     Every session writes exactly one manifest, at "<its configured dir>/
 *     <its name>.mfst"; its data lands in that directory or one of its #689
 *     buckets; and rotation parts never get a manifest of their own. So a
 *     manifest that records an existing target T = "<X>/<leaf>" is at
 *     "<Q>/<F>.mfst", where Q is T's directory X or the directory X is a
 *     bucket of, and F is the leaf itself (T is that session's first file) or
 *     OWNER(leaf) -- "<stem><ext>" when the leaf parses as "<stem>-<N><ext>"
 *     (T is that session's part N). The ",1" narrowings (no '/' in the name,
 *     no bucket component in the configured directory -- SCPIStorageSD.c) put
 *     X at the configured directory C or a bucket C/Pk, which leaves four
 *     paths. For T in a bucket:
 *       (i)   "<C/Pk>/<leaf>.mfst"          -> T is the first file of a
 *                                              session configured in Pk;
 *       (iii) "<C>/<leaf>.mfst"             -> T is the first file of a
 *                                              session configured in C that
 *                                              #689 placed in Pk (skipped
 *                                              when leaf is OUR name: that is
 *                                              our own manifest);
 *       (ii)  "<C/Pk>/<OWNER(leaf)>.mfst"   -> T is part N of a session
 *                                              configured in Pk. For our own
 *                                              part that is "<configured
 *                                              name>.mfst" in Pk; for our own
 *                                              first file whose name parses as
 *                                              a part, its owner's (audit r3);
 *       "<C>/<OWNER(leaf)>.mfst"            -> for our parts, our OWN
 *                                              manifest, so never asked here;
 *                                              for our first file, the open
 *                                              gate's rotation-part check
 *                                              (sd_NameIsRotationPartOf-
 *                                              ExistingManifest) asks it.
 *     For T in C only (i) applies, and it is skipped for "<C>/<name>", whose
 *     "<T>.mfst" is our own manifest. The derivation is in
 *     docs/SD_SUBSYSTEM.md, "#1367 cross-layout table". All are existence
 *     tests, so (ii) can over-refuse our own old part that shares a bucket
 *     with such a session: loud and safe.
 *
 * Matching follows the writers it must agree with: the extension is the last
 * '.' of the leaf (sd_leafExtension, which generateFilename uses), case is
 * folded (FAT), and a part index is whatever SdManifest_ParsePartIndexDigits
 * accepts -- the same parser the open gate's rotation-part check uses.
 */
#ifndef UTIL_SD_PART_SCAN_H
#define UTIL_SD_PART_SCAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "SdManifest.h"
#include "SdDefaultName.h"

#define SDPARTSCAN_MFST_EXT ".mfst"

/* The mask has one bit per candidate, so the candidate bound must fit it. */
#define SDPARTSCAN_MASK_BITS 64u

typedef enum {
    SDPARTSCAN_NONE = 0,         /* not a name this session family can collide with */
    SDPARTSCAN_PART_DATA,        /* <stem>[_NNN]-<N><ext> */
    SDPARTSCAN_PART_MANIFEST,    /* <stem>[_NNN]-<N><ext>.mfst */
    SDPARTSCAN_BASE_MANIFEST,    /* <stem>[_NNN]<ext>.mfst */
    SDPARTSCAN_BASE_DATA         /* <stem>[_NNN]<ext> */
} SdPartScan_Kind;

/* What a session's open does about its name (sd_ChooseSessionName):
 *   NONE         not the session's first open (a rotation part or an error
 *                recovery keeps the session's name), or SD:BENCHmark's scratch
 *                name, which has its own walk (#958);
 *   GRANT_CHECK  a ",1" grant: the name never moves (overwrite means
 *                overwrite), but a foreign part name refuses START;
 *   DEFAULT_WALK on the boot default name: #1366's walk, part names included;
 *   USER_ADVANCE a chosen name: advance only past a part-name collision. */
typedef enum {
    SDNAME_MODE_NONE = 0,
    SDNAME_MODE_GRANT_CHECK,
    SDNAME_MODE_DEFAULT_WALK,
    SDNAME_MODE_USER_ADVANCE
} SdName_Mode;

static inline SdName_Mode SdName_ModeFor(bool onDefaultName, bool sessionFirstOpen,
                                         bool overwriteGranted, bool benchScratch,
                                         bool resumingAfterError, bool rotating) {
    if (!sessionFirstOpen || benchScratch || resumingAfterError || rotating) {
        return SDNAME_MODE_NONE;
    }
    if (overwriteGranted) {
        return SDNAME_MODE_GRANT_CHECK;
    }
    return onDefaultName ? SDNAME_MODE_DEFAULT_WALK : SDNAME_MODE_USER_ADVANCE;
}

/* Case-folded "does s[0..n) equal t[0..n)". */
static inline bool SdPartScan_EqFold(const char *s, const char *t, size_t n) {
    for (size_t i = 0u; i < n; i++) {
        if (SdManifest_FoldChar(s[i]) != SdManifest_FoldChar(t[i])) {
            return false;
        }
    }
    return true;
}

/* Does [p, end) end with the folded suffix `suf`? On true, *cut is where the
 * suffix starts. */
static inline bool SdPartScan_EndsWithFold(const char *p, const char *end,
                                           const char *suf, const char **cut) {
    const size_t n = strlen(suf);
    if ((size_t)(end - p) < n) {
        return false;
    }
    if (!SdPartScan_EqFold(end - n, suf, n)) {
        return false;
    }
    *cut = end - n;
    return true;
}

/* Classify one directory entry `entry` (a leaf name, no '/') against the base
 * whose stem is stem[0..stemLen) and whose extension is `ext` ("" when the
 * base has none). `maxCand` bounds the candidate index, as the walk does.
 * *candOut receives the candidate index (0 = the base itself) on any kind but
 * NONE; *partOut (optional) the part index N for the two PART kinds. An
 * index past maxCand, or a "_NNN" the candidate builder would not emit, is
 * NONE: no candidate the walk tries can collide with it. */
static inline SdPartScan_Kind SdPartScan_Classify(const char *entry,
                                                  const char *stem, size_t stemLen,
                                                  const char *ext, unsigned maxCand,
                                                  unsigned *candOut,
                                                  uint32_t *partOut) {
    if (entry == NULL || stem == NULL || ext == NULL || candOut == NULL) {
        return SDPARTSCAN_NONE;
    }
    const size_t len = strlen(entry);
    if (len < stemLen || !SdPartScan_EqFold(entry, stem, stemLen)) {
        return SDPARTSCAN_NONE;
    }
    const char *p = entry + stemLen;
    const char *end = entry + len;
    unsigned cand = 0u;
    /* "_NNN": exactly the three digits SdDefName_Candidate's "%03u" emits for
     * an index in 1..999, never 000. */
    if (p < end && *p == '_') {
        if ((end - p) < 4 || p[1] < '0' || p[1] > '9' || p[2] < '0' || p[2] > '9'
                || p[3] < '0' || p[3] > '9') {
            return SDPARTSCAN_NONE;
        }
        cand = (unsigned)((p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0'));
        if (cand == 0u) {
            return SDPARTSCAN_NONE;
        }
        p += 4;
    }
    if (cand >= maxCand) {
        return SDPARTSCAN_NONE;
    }
    const char *cut = NULL;
    const bool isMfst = SdPartScan_EndsWithFold(p, end, SDPARTSCAN_MFST_EXT, &cut);
    const char *body = isMfst ? cut : end;     /* the name without ".mfst" */
    SdPartScan_Kind kind = SDPARTSCAN_NONE;
    if (p < body && *p == '-') {
        /* "-<N><ext>": the digits run up to where the extension starts. */
        const char *extAt = NULL;
        if (!SdPartScan_EndsWithFold(p + 1, body, ext, &extAt)) {
            return SDPARTSCAN_NONE;
        }
        const uint32_t part = SdManifest_ParsePartIndexDigits(p + 1, extAt);
        if (part == SDMANIFEST_PART_NONE) {
            return SDPARTSCAN_NONE;
        }
        if (partOut != NULL) {
            *partOut = part;
        }
        kind = isMfst ? SDPARTSCAN_PART_MANIFEST : SDPARTSCAN_PART_DATA;
    } else if ((size_t)(body - p) == strlen(ext)
               && SdPartScan_EqFold(p, ext, (size_t)(body - p))) {
        kind = isMfst ? SDPARTSCAN_BASE_MANIFEST : SDPARTSCAN_BASE_DATA;
    }
    if (kind != SDPARTSCAN_NONE) {
        *candOut = cand;
    }
    return kind;
}

/* The scan's answer, one bit per candidate:
 *   part  a rotation-part name of the candidate exists -- data, or a manifest
 *         at that name -- in any directory read;
 *   base  the candidate itself is taken, exactly as SdDefName_CheckCandidate's
 *         stats would say: its data file in the configured directory or any
 *         bucket (dataInBucket), or its manifest in the CONFIGURED directory
 *         (manifest -- a manifest lives at "<configured dir>/<name>.mfst", so
 *         one in a bucket is not this candidate's and is not folded).
 * The two are kept apart because a chosen name advances only on a PART
 * collision; its base being taken is the gate's TARGET_EXISTS, as before. */
typedef struct {
    uint64_t part;
    uint64_t base;
} SdPartScan_Masks;

static inline void SdPartScan_Fold(SdPartScan_Masks *m, SdPartScan_Kind kind,
                                   unsigned cand, bool inBucket) {
    if (cand >= SDPARTSCAN_MASK_BITS) {
        return;
    }
    const uint64_t bit = ((uint64_t)1u << cand);
    if (kind == SDPARTSCAN_PART_DATA || kind == SDPARTSCAN_PART_MANIFEST) {
        m->part |= bit;
    } else if (kind == SDPARTSCAN_BASE_DATA
               || (kind == SDPARTSCAN_BASE_MANIFEST && !inBucket)) {
        m->base |= bit;
    }
}

/* ---- one directory of the START-time scan --------------------------------
 *
 * The firmware reads a directory's entries and feeds each one here; nothing
 * in this block touches the filesystem except through `stat` in
 * SdPartScan_DirFinish, which runs after the directory is closed. */

/* ",1": part-name manifests of the base in one directory, whose data file is
 * checked after the directory is closed. This START-time check is the EARLY
 * form of the refusal; SdPartGuard_Check at every truncating open is the one
 * that holds (it asks each existing target's four owner paths). So past this
 * many separate captures named "<stem>-<N><ext>" in one directory, the rest
 * are left to that open-time check rather than refusing START (audit r4: nine
 * orphan manifests, no foreign data, refused START as unreadable). */
#define SDPARTSCAN_PENDING_MAX 8u

typedef struct {
    const char *stem;
    size_t stemLen;
    const char *ext;          /* "" when the base has no extension */
    unsigned maxCand;
    bool granted;             /* ",1": look for foreign parts too */
} SdPartScan_Query;

/* (i) across directories: the part indices N whose "<stem>-<N><ext>.mfst"
 * is in the CONFIGURED directory. A session's manifest always lives there
 * ("<configured dir>/<file>.mfst"), but #689 can place its FIRST file in a
 * bucket when the configured directory is full -- so a session named after
 * part N may have its data file "<stem>-<N><ext>" in any bucket. The
 * configured directory is scanned first; its pending list is carried into
 * every bucket, and a part data file there with a carried N is foreign. */
typedef struct {
    uint32_t idx[SDPARTSCAN_PENDING_MAX];
    unsigned n;
} SdPartScan_Home;

typedef struct {
    SdPartScan_Masks masks;   /* carried across directories */
    bool inBucket;            /* this directory is not the configured one */
    uint32_t pending[SDPARTSCAN_PENDING_MAX];
    unsigned nPending;
    bool sawBaseManifest;     /* (ii): "<stem><ext>.mfst" here, in a bucket */
    bool sawBasePart;         /* (ii): a "<stem>-<N><ext>" here */
    const SdPartScan_Home *home;  /* (i) carried from the configured dir */
    bool homeHit;             /* (i): a carried part's data file is here */
    bool nameHere;            /* #1532: any entry here names this family */
} SdPartScan_Dir;

static inline void SdPartScan_DirBegin(SdPartScan_Dir *d, SdPartScan_Masks masks,
                                       bool inBucket) {
    memset(d, 0, sizeof(*d));
    d->masks = masks;
    d->inBucket = inBucket;
}

/* After the configured directory's read: what (i) carries into the buckets.
 * Only the indices it recorded; any past SDPARTSCAN_PENDING_MAX are left to
 * the open-time check (iii). */
static inline void SdPartScan_HomeFrom(SdPartScan_Home *h, const SdPartScan_Dir *d) {
    memset(h, 0, sizeof(*h));
    for (unsigned i = 0u; i < d->nPending && i < SDPARTSCAN_PENDING_MAX; i++) {
        h->idx[h->n++] = d->pending[i];
    }
}

/* Before a BUCKET's read (after SdPartScan_DirBegin). */
static inline void SdPartScan_DirSetHome(SdPartScan_Dir *d, const SdPartScan_Home *h) {
    d->home = h;
}

static inline void SdPartScan_DirFeed(SdPartScan_Dir *d, const SdPartScan_Query *q,
                                      const char *entry, bool isDirectory) {
    unsigned cand = 0u;
    uint32_t part = 0u;
    const SdPartScan_Kind kind = SdPartScan_Classify(entry, q->stem, q->stemLen,
                                                     q->ext, q->maxCand, &cand,
                                                     &part);
    /* #1532: every kind, every candidate, files and directories alike. The
     * rotation search asks about ONE of these names; counting them all can
     * only list a folder too many, never one too few. */
    if (kind != SDPARTSCAN_NONE) {
        d->nameHere = true;
    }
    if (isDirectory) {
        /* Buckets, ".", "..": a DIRECTORY named like the candidate still
         * takes it -- the stats this scan replaces match directories too.
         * A directory at a rotation-part DATA path takes that part too: the
         * session's rotation would find the path occupied and stop, which is
         * exactly what renaming exists to avoid (audit r5). It is never a
         * capture, so it feeds none of the ",1" bookkeeping below; and a
         * directory named like a part MANIFEST blocks nothing this session
         * writes, so it is not folded. */
        if (kind == SDPARTSCAN_BASE_DATA || kind == SDPARTSCAN_BASE_MANIFEST
                || kind == SDPARTSCAN_PART_DATA) {
            SdPartScan_Fold(&d->masks, kind, cand, d->inBucket);
        }
        return;
    }
    SdPartScan_Fold(&d->masks, kind, cand, d->inBucket);
    /* The ",1" bookkeeping below is recorded whether or not a grant is held:
     * SdPartScan_DirFinish is the one place that decides, and it ignores all
     * of it without a grant. (A second grant test here was an equivalent
     * mutant -- removing it changed nothing -- so it is not kept.) */
    if (cand != 0u) {
        return;
    }
    if (kind == SDPARTSCAN_PART_MANIFEST) {
        if (d->nPending < SDPARTSCAN_PENDING_MAX) {
            d->pending[d->nPending++] = part;
        }
    } else if (kind == SDPARTSCAN_BASE_MANIFEST && d->inBucket) {
        d->sawBaseManifest = true;
    } else if (kind == SDPARTSCAN_PART_DATA) {
        d->sawBasePart = true;
        /* home is set only on buckets (SdPartScan_DirSetHome); an inBucket
         * test here was an equivalent mutant, so it is not kept. */
        if (d->home != NULL) {
            for (unsigned i = 0u; i < d->home->n; i++) {
                if (d->home->idx[i] == part) {
                    d->homeHit = true;
                }
            }
        }
    }
}

typedef SdDefName_Stat (*SdPartScan_StatFn)(const char *path, void *ctx);

/* After the directory is read to the end: under ",1", is a part name of the
 * base here another capture's file? FOREIGN, CLEAR, or FAULT (a stat could not
 * answer, or a path did not fit).
 *   (ii) "<stem><ext>.mfst" in a BUCKET is a session configured there with our
 *        name, and its parts sit beside it;
 *   (i)  "<stem>-<N><ext>.mfst" is a session named after part N, foreign when
 *        its data file is beside it -- or, for a manifest in the configured
 *        directory, in any bucket (SdPartScan_Home: #689 may have placed
 *        that session's first file there). That can also refuse this
 *        session's own old part N in a bucket when the other session's data
 *        file is gone: loud, and nothing is lost. */
typedef enum {
    SDPARTSCAN_DIR_CLEAR = 0,
    SDPARTSCAN_DIR_FOREIGN,
    SDPARTSCAN_DIR_FAULT
} SdPartScan_DirVerdict;

static inline SdPartScan_DirVerdict SdPartScan_DirFinish(const SdPartScan_Dir *d,
                                                         const SdPartScan_Query *q,
                                                         const char *dirPath,
                                                         SdPartScan_StatFn stat,
                                                         void *ctx, char *scratch,
                                                         size_t scratchLen) {
    if (!q->granted) {
        return SDPARTSCAN_DIR_CLEAR;
    }
    if (d->sawBaseManifest && d->sawBasePart) {
        return SDPARTSCAN_DIR_FOREIGN;
    }
    if (d->homeHit) {
        return SDPARTSCAN_DIR_FOREIGN;
    }
    if (stat == NULL || scratch == NULL || scratchLen == 0u) {
        return (d->nPending == 0u) ? SDPARTSCAN_DIR_CLEAR : SDPARTSCAN_DIR_FAULT;
    }
    for (unsigned i = 0u; i < d->nPending; i++) {
        const int w = snprintf(scratch, scratchLen, "%s/%.*s-%u%s", dirPath,
                               (int)q->stemLen, q->stem, (unsigned)d->pending[i],
                               q->ext);
        if (w < 0 || (size_t)w >= scratchLen) {
            return SDPARTSCAN_DIR_FAULT;
        }
        const SdDefName_Stat s = stat(scratch, ctx);
        if (s == SDDEFNAME_STAT_PRESENT) {
            return SDPARTSCAN_DIR_FOREIGN;
        }
        if (s != SDDEFNAME_STAT_ABSENT) {
            return SDPARTSCAN_DIR_FAULT;
        }
    }
    return SDPARTSCAN_DIR_CLEAR;
}

/* The walk's probe with the scan folded in: candidate k is TAKEN when bit k
 * of `taken` (the two masks OR'd) is set. Otherwise the only question left of
 * SdDefName_CheckCandidate's is `rotationPart` -- "is this name a recorded
 * part of an existing session?", which the name-only scan cannot answer. It
 * parses the name first and stats only when it ends in "-<digits><ext>", so
 * for a "_NNN" candidate it asks nothing. The manifest and data-in-bucket
 * stats are not asked: the scan read every directory they would, and a scan
 * that could not is a FAULT before the walk runs.
 * SdDefName_WalkSequence probes candidates 0, 1, 2 ... in order, exactly once
 * each, so `next` IS the candidate index -- tests/host pins that the walk and
 * this counter agree. */
typedef struct {
    const SdDefName_Checks *checks;
    uint64_t taken;
    unsigned next;
} SdPartScan_ProbeCtx;

static inline SdDefName_Cand SdPartScan_Probe(const char *candidate, void *ctx) {
    SdPartScan_ProbeCtx *c = (SdPartScan_ProbeCtx *)ctx;
    if (c == NULL) {
        return SDDEFNAME_CAND_FAULT;
    }
    const unsigned k = c->next++;
    if (k < SDPARTSCAN_MASK_BITS && ((c->taken >> k) & 1u) != 0u) {
        return SDDEFNAME_CAND_TAKEN;
    }
    if (c->checks == NULL || c->checks->rotationPart == NULL) {
        return SDDEFNAME_CAND_FAULT;
    }
    return SdDefName_Fold(SDDEFNAME_CAND_FREE,
                          c->checks->rotationPart(candidate, c->checks->ctx));
}

/* The START pass's rule for a directory that is not there. The configured
 * directory (bucket 0) absent means no bucket can exist under it: stop. An
 * absent BUCKET is a gap -- one deleted on a PC -- and the pass reads on,
 * because this session filling the gap makes the buckets past it reachable
 * by the open-time existing-target search (#1367 audit r6). */
static inline bool SdPartScan_ReadPastAbsent(unsigned bucket) {
    return bucket != 0u;
}

/* ---- #1532: which folders can hold this session's names ------------------
 *
 * At every file change the open step looks for the next part name in each
 * existing #689 folder. A missing name costs a read of the whole folder, and
 * FAT keeps the entries of deleted files, so with about 20 emptied folders
 * that search took longer than the SD buffer lasts and data was lost. The
 * START scan has already read every name, so it records the folders that hold
 * any name of this family, and a file change visits only those.
 *
 * The search also ends at the first folder that does not exist, so the scan
 * records the missing ones too. A folder past the current one that was missing
 * at START is missing still: during a session only sd_EnterBucket creates
 * folders, one after the other, and the current folder moves with it. Without
 * this the shortcut would step over a gap (folders deleted on a PC) into a
 * folder the full search never reaches.
 *
 * It is a shortcut and nothing else: whenever it is not certain, Ask answers
 * SEARCH and the full search runs as before. It belongs to one session
 * (the manager clears it at every first open and every unmount) and to one
 * directory and name, which are compared at each use. */
#define SDNAMEFOLDERS_TEXT 41u    /* a configured name or directory + NUL */
#define SDNAMEFOLDERS_MAX  64u    /* one bit per folder P001..P064 */

/* One scan's answer. Bit (n - 1) is folder n. */
typedef struct {
    uint64_t named;                   /* holds a name of the family */
    uint64_t missing;                 /* does not exist */
} SdFolderBits;

typedef enum {
    SDFOLDER_SEARCH = 0,              /* look for the name in it */
    SDFOLDER_SKIP,                    /* it exists and cannot hold the name */
    SDFOLDER_END                      /* it does not exist: the search is over */
} SdFolderAsk;

typedef struct {
    SdFolderBits bits;
    bool valid;
    char dir[SDNAMEFOLDERS_TEXT];
    char name[SDNAMEFOLDERS_TEXT];
} SdNameFolders;

static inline void SdNameFolders_Clear(SdNameFolders *l) {
    memset(l, 0, sizeof(*l));
}

/* Folder 0 is the configured directory. It is never listed: the search starts
 * at the current folder, which is always visited. */
static inline void SdNameFolders_Note(uint64_t *bits, unsigned folder) {
    if (folder != 0u && folder <= SDNAMEFOLDERS_MAX) {
        *bits |= ((uint64_t)1u << (folder - 1u));
    }
}

/* Is this a name for which the scan's comparison and the card's own lookup
 * agree? Not when it holds '/', a byte outside printable ASCII (FatFs folds
 * those by code page, the scan does not) or '~' (it can be another file's 8.3
 * name), nor when it ends in a space or a dot (FatFs drops them, ff.c
 * create_name, so the name on the card is a different one). */
static inline bool SdNameFolders_NameIsPlain(const char *name) {
    if (name == NULL || name[0] == '\0' || strchr(name, '/') != NULL
            || SdManifest_PathHasNonAscii(name) || SdManifest_PathHasAliasRisk(name)) {
        return false;
    }
    const char last = name[strlen(name) - 1u];
    return last != ' ' && last != '.';
}

/* Only after a scan that read every existing folder to its end. */
static inline void SdNameFolders_Set(SdNameFolders *l, const char *dir,
                                     const char *name, const SdFolderBits *bits) {
    SdNameFolders_Clear(l);
    if (dir == NULL || !SdNameFolders_NameIsPlain(name)
            || strlen(dir) >= SDNAMEFOLDERS_TEXT || strlen(name) >= SDNAMEFOLDERS_TEXT) {
        return;
    }
    memcpy(l->dir, dir, strlen(dir) + 1u);
    memcpy(l->name, name, strlen(name) + 1u);
    l->bits = *bits;
    l->valid = true;
}

/* What does the search do with `folder`? Anything but SEARCH only when the
 * list is this session's, for this directory and name, and this is a file
 * change (`part` != 0). `folder` is never below `current`. */
static inline SdFolderAsk SdNameFolders_Ask(const SdNameFolders *l, const char *dir,
                                            const char *name, uint32_t part,
                                            unsigned current, unsigned folder) {
    if (!l->valid || part == 0u || folder == current
            || folder == 0u || folder > SDNAMEFOLDERS_MAX
            || dir == NULL || name == NULL
            || strcmp(dir, l->dir) != 0 || strcmp(name, l->name) != 0) {
        return SDFOLDER_SEARCH;
    }
    if (((l->bits.missing >> (folder - 1u)) & 1u) != 0u) {
        return SDFOLDER_END;
    }
    return ((l->bits.named >> (folder - 1u)) & 1u) != 0u ? SDFOLDER_SEARCH
                                                         : SDFOLDER_SKIP;
}

/* ---- the ",1" foreign-part test at the truncating open ------------------ */

typedef enum {
    SDPARTGUARD_ALLOW = 0,   /* neither test found a manifest owning the target */
    SDPARTGUARD_FOREIGN,     /* the target is another session's file: refuse */
    SDPARTGUARD_FAULT        /* a test could not answer: refuse as unreadable */
} SdPartGuard;

/* What is at a manifest path. The guard needs the entry's TYPE, not only
 * whether something is there: a directory wearing a manifest's name records
 * nothing, and the START pass already ignores one (SdPartScan_DirFeed). A
 * stat that answered "present" for it refused a ",1" re-run at its first
 * rotation (#1367 audit r6). */
typedef enum {
    SDPARTGUARD_ENTRY_ABSENT = 0,  /* nothing there */
    SDPARTGUARD_ENTRY_FILE,        /* a regular file: a manifest */
    SDPARTGUARD_ENTRY_DIR,         /* a directory: not a manifest */
    SDPARTGUARD_ENTRY_FAULT        /* the stat could not answer */
} SdPartGuard_Entry;

typedef SdPartGuard_Entry (*SdPartGuard_StatFn)(const char *path, void *ctx);

/* Ask one manifest path. Only a FILE is a manifest. ALLOW means "keep
 * asking"; a fault is never an absence. Every path the guard asks goes
 * through here, so the three cannot disagree about a directory. */
static inline SdPartGuard SdPartGuard_Ask(const char *path, SdPartGuard_StatFn stat,
                                          void *ctx) {
    switch (stat(path, ctx)) {
        case SDPARTGUARD_ENTRY_FILE:
            return SDPARTGUARD_FOREIGN;
        case SDPARTGUARD_ENTRY_ABSENT:
        case SDPARTGUARD_ENTRY_DIR:
            return SDPARTGUARD_ALLOW;
        case SDPARTGUARD_ENTRY_FAULT:
        default:
            return SDPARTGUARD_FAULT;
    }
}

/* Is the existing target `target` ("<dir>/<leaf>", as generateFilename builds
 * it) safe to truncate under a ",1" grant? Asked for every existing target
 * except "<configured dir>/<configured name>", whose "<T>.mfst" is the
 * session's own manifest: rotation parts, and a first file #689 placed in a
 * bucket. `configuredDir` is the canonical configured
 * directory (dirLen bytes, no trailing '/'), `file` the configured name.
 * `scratch` holds one path; a path that does not fit is a FAULT, never an
 * absence. */
static inline SdPartGuard SdPartGuard_Check(const char *target,
                                            const char *configuredDir, size_t dirLen,
                                            const char *file,
                                            SdPartGuard_StatFn stat, void *ctx,
                                            char *scratch, size_t scratchLen) {
    if (target == NULL || configuredDir == NULL || file == NULL || stat == NULL
            || scratch == NULL || scratchLen == 0u) {
        return SDPARTGUARD_FAULT;
    }
    /* (i) "<T>.mfst": T is the first file of a session named after it. */
    int w = snprintf(scratch, scratchLen, "%s" SDPARTSCAN_MFST_EXT, target);
    if (w < 0 || (size_t)w >= scratchLen) {
        return SDPARTGUARD_FAULT;
    }
    SdPartGuard g = SdPartGuard_Ask(scratch, stat, ctx);         /* (i) */
    if (g != SDPARTGUARD_ALLOW) {
        return g;
    }
    /* (ii) only outside the configured directory: there, "<dir>/<file>.mfst"
     * is OUR OWN manifest. */
    const char *slash = strrchr(target, '/');
    if (slash == NULL) {
        return SDPARTGUARD_FAULT;      /* generateFilename always joins a dir */
    }
    const size_t tDirLen = (size_t)(slash - target);
    if (tDirLen == dirLen && SdPartScan_EqFold(target, configuredDir, dirLen)) {
        return SDPARTGUARD_ALLOW;
    }
    /* (iii) also only outside the configured directory: a session named after
     * the target's LEAF keeps its manifest in the configured directory even
     * when #689 placed its first file in this bucket -- manifests always live
     * at "<configured dir>/<file>.mfst". Inside the configured directory this
     * is the same path as (i). Skipped when the leaf IS the configured name:
     * that is this session's own first file placed in a bucket, and
     * "<configured dir>/<file>.mfst" is this session's own manifest. */
    const char *leaf = slash + 1;
    const size_t leafLen = strlen(leaf);
    if (!(leafLen == strlen(file) && SdPartScan_EqFold(leaf, file, leafLen))) {
        w = snprintf(scratch, scratchLen, "%.*s/%s" SDPARTSCAN_MFST_EXT,
                     (int)dirLen, configuredDir, leaf);
        if (w < 0 || (size_t)w >= scratchLen) {
            return SDPARTGUARD_FAULT;
        }
        g = SdPartGuard_Ask(scratch, stat, ctx);                 /* (iii) */
        if (g != SDPARTGUARD_ALLOW) {
            return g;
        }
    }
    /* (ii) a session configured in THIS bucket whose part N the target is:
     * its manifest is "<bucket>/<OWNER(leaf)>.mfst". The leaf is split the way
     * generateFilename built it -- the extension is the leaf's last '.', the
     * index follows the leaf's last '-' before it, and the index is whatever
     * SdManifest_ParsePartIndexDigits accepts (the open gate's rotation-part
     * check parses with the same rule). For our own part the owner is our
     * configured name. A leaf that is not a part name is our own first file,
     * and "<bucket>/<leaf>.mfst" was (i). */
    const char *extAt = strrchr(leaf, '.');
    const char *stemEnd = (extAt != NULL) ? extAt : (leaf + leafLen);
    const char *dash = NULL;
    for (const char *q = leaf; q < stemEnd; q++) {
        if (*q == '-') {
            dash = q;
        }
    }
    if (dash == NULL || (dash + 1) >= stemEnd
            || SdManifest_ParsePartIndexDigits(dash + 1, stemEnd) == SDMANIFEST_PART_NONE) {
        return SDPARTGUARD_ALLOW;
    }
    w = snprintf(scratch, scratchLen, "%.*s/%.*s%s" SDPARTSCAN_MFST_EXT,
                 (int)tDirLen, target, (int)(dash - leaf), leaf,
                 (extAt != NULL) ? extAt : "");
    if (w < 0 || (size_t)w >= scratchLen) {
        return SDPARTGUARD_FAULT;
    }
    return SdPartGuard_Ask(scratch, stat, ctx);                  /* (ii) */
}

#endif /* UTIL_SD_PART_SCAN_H */
