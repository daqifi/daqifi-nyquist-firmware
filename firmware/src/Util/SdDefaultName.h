/*
 * SdDefaultName.h -- choosing a free session name while logging under the
 * default name (#1366).
 *
 * Since #1124 a session refuses to truncate an existing file unless the client
 * grants it (SYSTem:STORage:SD:FILE "<name>",1). That is right for a name the
 * user chose. For the DEFAULT name it meant every session after the first was
 * refused. So while the session is on the default name, START walks a fixed
 * sequence of SESSION names and takes the first one that is free:
 *
 *     default.bin, default_001.bin, default_002.bin, ...
 *
 * WHY THE BASE NAME AND NOT THE PART INDEX. "<stem>-<N><ext>" is already the
 * name of part N of a "<stem><ext>" session (sd_card_manager.c's
 * generateFilename), and the manifest path is derived from the configured
 * name. Advancing the part index would collide with a previous session's
 * rotation parts and reuse its manifest. So a generated name is a new SESSION
 * name: its manifest and its rotation parts follow it. It never ends in
 * "-<digits>" -- the separator is '_' for exactly that reason.
 *
 * THREE OUTCOMES, copied from #958's candidate walk: a free candidate; the
 * sequence exhausted, which refuses with a named reason; and a check that
 * could not answer, which REFUSES rather than reading as free.
 *
 * Header-only and dependency-free, like SdManifest.h, so the walk and the
 * per-candidate rule are tested on a host (tests/host/test_1366_default_name.c)
 * against the same code the firmware runs. Only the individual filesystem
 * questions live in sd_card_manager.c (the sd_DefName* callbacks); which
 * questions are asked, in what order, and what their answers add up to are
 * all here.
 */
#ifndef UTIL_SD_DEFAULT_NAME_H
#define UTIL_SD_DEFAULT_NAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* Highest index the 3-digit suffix can spell. A caller's own bound may be
 * lower; SdDefName_Candidate refuses anything above this one. */
#define SDDEFNAME_INDEX_MAX 999u

/* What one filesystem check said about one path. */
typedef enum {
    SDDEFNAME_STAT_ABSENT = 0,   /* definitely not there */
    SDDEFNAME_STAT_PRESENT,      /* definitely there */
    SDDEFNAME_STAT_FAULT         /* the check could not answer */
} SdDefName_Stat;

/* What all of a candidate's checks say together. */
typedef enum {
    SDDEFNAME_CAND_FREE = 0,     /* every check answered absent */
    SDDEFNAME_CAND_TAKEN,        /* at least one check answered present */
    SDDEFNAME_CAND_FAULT         /* nothing present, but a check could not answer */
} SdDefName_Cand;

/* What the walk decided. */
typedef enum {
    SDDEFNAME_WALK_FREE = 0,     /* `out` holds the chosen name */
    SDDEFNAME_WALK_EXHAUSTED,    /* every candidate up to the bound is taken */
    SDDEFNAME_WALK_FAULT         /* a candidate could not be checked: refuse */
} SdDefName_Walk;

/* Whether, and how, a session's first open chooses its name lives in
 * SdName_ModeFor (Util/SdPartScan.h, #1367), which generalised this walk from
 * the default name to every name. */

/* Fold one check into a candidate's running verdict.
 *
 * PRESENT is conclusive: the candidate is taken whatever any other check says,
 * so it wins over FAULT and the walk may move on. FAULT only decides the
 * verdict when nothing proved the name taken -- then the name might be free or
 * might not, and "might not" must not be read as free. */
static inline SdDefName_Cand SdDefName_Fold(SdDefName_Cand acc, SdDefName_Stat s) {
    if (acc == SDDEFNAME_CAND_TAKEN || s == SDDEFNAME_STAT_PRESENT) {
        return SDDEFNAME_CAND_TAKEN;
    }
    if (acc == SDDEFNAME_CAND_FAULT || s == SDDEFNAME_STAT_FAULT) {
        return SDDEFNAME_CAND_FAULT;
    }
    return SDDEFNAME_CAND_FREE;
}

/* Candidate `index` of the sequence for `base`:
 *   index 0  -> base itself                       ("default.bin")
 *   index k  -> "<stem>_<k as 3 digits><ext>"     ("default_001.bin")
 * where <ext> is everything from the last '.' that is not the first character
 * (a leading-dot name has no extension). Returns false, with out[0] = '\0'
 * when there is room for it, if the name does not fit in `outLen` (including
 * its NUL) or index is above SDDEFNAME_INDEX_MAX. A base containing '/' is
 * refused: a session name is a leaf. */
static inline bool SdDefName_Candidate(char *out, size_t outLen,
                                       const char *base, unsigned index) {
    if (out == NULL || outLen == 0u) {
        return false;
    }
    out[0] = '\0';
    if (base == NULL || base[0] == '\0' || strchr(base, '/') != NULL
            || index > SDDEFNAME_INDEX_MAX) {
        return false;
    }
    const size_t baseLen = strlen(base);
    int w;
    if (index == 0u) {
        w = snprintf(out, outLen, "%s", base);
    } else {
        const char *dot = strrchr(base, '.');
        if (dot == base) {
            dot = NULL;
        }
        const size_t stemLen = (dot != NULL) ? (size_t)(dot - base) : baseLen;
        w = snprintf(out, outLen, "%.*s_%03u%s", (int)stemLen, base, index,
                     (dot != NULL) ? dot : "");
    }
    if (w < 0 || (size_t)w >= outLen) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* The filesystem questions behind "is this candidate free for a whole
 * session", supplied by the caller (sd_card_manager.c on the device, a fake
 * card in the host test). Every function returns ABSENT, PRESENT or FAULT. */
typedef struct {
    /* Is there a manifest for this session name (<dir>/<candidate>.mfst)? */
    SdDefName_Stat (*manifest)(const char *candidate, void *ctx);
    /* Does rotation bucket `bucket` (1..maxBucket) exist as a directory? */
    SdDefName_Stat (*bucketDir)(unsigned bucket, void *ctx);
    /* Is there anything called `candidate` in bucket `bucket` (0 = the
     * configured directory itself)? */
    SdDefName_Stat (*dataInBucket)(unsigned bucket, const char *candidate, void *ctx);
    /* Is `candidate` a recorded rotation part of another session? */
    SdDefName_Stat (*rotationPart)(const char *candidate, void *ctx);
    unsigned maxBucket;
    void *ctx;
} SdDefName_Checks;

/* Is `candidate` free for a whole session? In this order:
 *   1. no manifest for it -- otherwise the session's own manifest would be
 *      another session's record;
 *   2. nothing by that name in bucket 0 or in any existing bucket, scanned
 *      from 1 up to the first bucket directory that does not exist (the same
 *      walk the open path's #689 pre-walk does);
 *   3. not a recorded rotation part of another session.
 * The first PRESENT answer ends the check as TAKEN. A FAULT does not end it:
 * a later check may still prove the name taken, which is conclusive. A fault
 * in whether a bucket exists does end the bucket scan, because the scan cannot
 * know where the buckets stop. */
static inline SdDefName_Cand SdDefName_CheckCandidate(const char *candidate,
                                                      const SdDefName_Checks *c) {
    if (c == NULL || c->manifest == NULL || c->bucketDir == NULL
            || c->dataInBucket == NULL || c->rotationPart == NULL) {
        return SDDEFNAME_CAND_FAULT;
    }
    SdDefName_Cand acc = SdDefName_Fold(SDDEFNAME_CAND_FREE,
                                        c->manifest(candidate, c->ctx));
    if (acc == SDDEFNAME_CAND_TAKEN) {
        return acc;
    }
    for (unsigned b = 0u; b <= c->maxBucket; b++) {
        if (b != 0u) {
            const SdDefName_Stat dirStat = c->bucketDir(b, c->ctx);
            if (dirStat == SDDEFNAME_STAT_FAULT) {
                acc = SdDefName_Fold(acc, SDDEFNAME_STAT_FAULT);
                break;
            }
            if (dirStat == SDDEFNAME_STAT_ABSENT) {
                break;
            }
        }
        acc = SdDefName_Fold(acc, c->dataInBucket(b, candidate, c->ctx));
        if (acc == SDDEFNAME_CAND_TAKEN) {
            return acc;
        }
    }
    return SdDefName_Fold(acc, c->rotationPart(candidate, c->ctx));
}

/* The question the walk asks about one candidate. */
typedef SdDefName_Cand (*SdDefName_ProbeFn)(const char *candidate, void *ctx);

/* A ProbeFn that answers with SdDefName_CheckCandidate; `ctx` is a
 * `const SdDefName_Checks *`. */
static inline SdDefName_Cand SdDefName_ProbeWithChecks(const char *candidate,
                                                       void *ctx) {
    return SdDefName_CheckCandidate(candidate, (const SdDefName_Checks *)ctx);
}

/* Walk candidates 0 .. maxCandidates-1 and stop at the first one `probe`
 * calls FREE (copied to `out`), or the first FAULT (refuse: a name that could
 * not be checked is neither taken nor free, and skipping past it would let
 * the walk pick a later name while an earlier one might still be free -- or
 * might be a fault worth reporting). `*tried` (optional) receives the number
 * of candidates probed.
 *
 * `out` afterwards: on FREE the chosen name; on FAULT the candidate that could
 * not be checked; on EXHAUSTED the last candidate probed, or "" if none could
 * be formed. Only FREE's name may be used as a session name -- the other two
 * are for the log line.
 *
 * A candidate that cannot be formed (too long for
 * `outLen`, or past SDDEFNAME_INDEX_MAX) ends the walk as EXHAUSTED: no later
 * candidate is shorter. */
static inline SdDefName_Walk SdDefName_WalkSequence(const char *base,
                                                    unsigned maxCandidates,
                                                    SdDefName_ProbeFn probe,
                                                    void *ctx,
                                                    char *out, size_t outLen,
                                                    unsigned *tried) {
    unsigned n = 0u;
    SdDefName_Walk result = SDDEFNAME_WALK_EXHAUSTED;
    if (out != NULL && outLen > 0u) {
        out[0] = '\0';
    }
    if (probe == NULL) {
        result = SDDEFNAME_WALK_FAULT;
    } else {
        for (unsigned k = 0u; k < maxCandidates; k++) {
            if (!SdDefName_Candidate(out, outLen, base, k)) {
                break;
            }
            n++;
            const SdDefName_Cand c = probe(out, ctx);
            if (c == SDDEFNAME_CAND_FREE) {
                result = SDDEFNAME_WALK_FREE;
                break;
            }
            if (c != SDDEFNAME_CAND_TAKEN) {
                result = SDDEFNAME_WALK_FAULT;
                break;
            }
        }
    }
    if (tried != NULL) {
        *tried = n;
    }
    return result;
}

/* #1426: room for one candidate when matching a name against the sequence.
 * SD:FILE names are at most 40 bytes (SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX);
 * a longer name is never a sequence name, so it is refused, not truncated. */
#define SDDEFNAME_MATCH_BUF 48u

/* #1426: is name[0..len) one of the first `maxCandidates` names of `base`'s
 * sequence -- a name the default-name walk can have committed? `name` need not
 * be NUL-terminated (it is SCPI_ParamCharacters' operand).
 *
 * The comparison is exact. SD:FILE? reports the committed name verbatim, so a
 * client sending the reply back always matches, and nothing looser is needed
 * to restore it.
 *
 * It does not parse its way to a verdict: the digits only say WHICH candidate
 * to build, and the answer is a byte compare against SdDefName_Candidate's own
 * spelling, so the matcher cannot drift from the walk. That compare is also
 * what refuses "_000" (candidate 0 is the base, a different length) and any
 * name longer than the buffer (no candidate is that long). */
static inline bool SdDefName_IsSequenceName(const char *name, size_t len,
                                            const char *base,
                                            unsigned maxCandidates) {
    char cand[SDDEFNAME_MATCH_BUF];
    if (name == NULL || len == 0u || maxCandidates == 0u
            || !SdDefName_Candidate(cand, sizeof(cand), base, 0u)) {
        return false;
    }
    if (strlen(cand) == len && memcmp(cand, name, len) == 0) {
        return true;                                    /* index 0: the base */
    }
    /* Index k >= 1 is "<stem>_DDD<ext>": the same length for every k, with
     * the digits right after the stem and its '_'. */
    if (!SdDefName_Candidate(cand, sizeof(cand), base, 1u) || strlen(cand) != len) {
        return false;
    }
    const char *dot = strrchr(base, '.');
    const size_t stemLen = (dot != NULL && dot != base) ? (size_t)(dot - base)
                                                         : strlen(base);
    unsigned k = 0u;
    for (size_t i = stemLen + 1u; i < stemLen + 4u; i++) {
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
        k = k * 10u + (unsigned)(name[i] - '0');
    }
    if (k >= maxCandidates
            || !SdDefName_Candidate(cand, sizeof(cand), base, k)) {
        return false;
    }
    return memcmp(cand, name, len) == 0;
}

/* #1426: may SD:FILE "<name>",<overwrite>,1 put the session back on the
 * default name? Only when the name is one the walk can have committed.
 * Anything else would let a client mark an arbitrary chosen name "default",
 * and the next START would then walk past a file the client named on purpose.
 * The overwrite field does not enter into it: a default-name session CAN carry
 * a grant (SD:FILE "",1 sets one and keeps the mode, and SdName_ModeFor lets
 * it override the walk for that one session), so "default.bin",1,1 is a reply
 * the device gives and must take back. A grant adds nothing here either --
 * SD:FILE "<name>",1 already grants overwriting that name.
 * `name` is the name AFTER the setter's configured-directory strip. */
static inline bool SdFile_DefaultRestorable(const char *name, size_t len,
                                            const char *base,
                                            unsigned maxCandidates) {
    return SdDefName_IsSequenceName(name, len, base, maxCandidates);
}

#endif /* UTIL_SD_DEFAULT_NAME_H */
