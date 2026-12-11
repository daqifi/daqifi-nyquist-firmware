/*
 * SdOperand.h -- #1386: the file operand SD:GET, SD:CRC and SD:DELete accept.
 *
 * The device writes names it would not take back. SD:FILE caps a logging name
 * at 40 characters (SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX), but a split part
 * adds "-<N>" (N up to SD_CARD_MANAGER_MAX_SPLIT_FILES = 9999), and a full
 * directory puts files in a bucket "P###/" (SD_CARD_MANAGER_BUCKET_PREFIX,
 * buckets 1..SD_CARD_MANAGER_MAX_BUCKET). So a listed row, relative to the
 * configured directory, can be "P004/<40-char name>-1.csv" -- 47 characters --
 * and all three commands refused it at 40. Such a file could only be removed by
 * formatting the card.
 *
 * The limit rises to the longest path the device itself writes, and NO
 * further in reach: up to 40 characters the rules are exactly what they were
 * (any validated relative path); past 40, only the two shapes the device
 * produces are accepted --
 *
 *   <leaf>        a split part in the configured directory, up to 45 chars
 *   P###/<leaf>   a part in bucket 1..SD_CARD_MANAGER_MAX_BUCKET, the bucket
 *                 written exactly as the device writes it ("P" + three digits)
 *
 * where <leaf> holds no '/' and no backslash. SD:DELete is destructive, so widening
 * the length must not widen what it can name: no "..", no second directory
 * level, no other folder, past the old limit.
 *
 * Pure and header-only so tests/host compiles the code the device runs. The
 * three numbers below restate manager constants this header cannot include;
 * SCPIStorageSD.c and sd_card_manager.c each _Static_assert that they agree.
 */
#ifndef SD_OPERAND_H
#define SD_OPERAND_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* == SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX: the pre-#1386 limit, and the
 * longest name SD:FILE accepts. */
#define SD_OPERAND_LEGACY_MAX        40u
/* "-9999": SD_CARD_MANAGER_MAX_SPLIT_FILES is 9999. */
#define SD_OPERAND_SPLIT_SUFFIX_MAX  5u
/* == SD_CARD_MANAGER_MAX_BUCKET. Buckets are numbered from 1; bucket 0 is the
 * configured directory itself and has no "P###/" segment. */
#define SD_OPERAND_BUCKET_MAX        64u
/* "P###/": the prefix, three digits ("%03u"), the separator. */
#define SD_OPERAND_BUCKET_SEG_LEN    5u

/* A split part's leaf: the longest SD:FILE name plus its split suffix. */
#define SD_OPERAND_LEAF_MAX   (SD_OPERAND_LEGACY_MAX + SD_OPERAND_SPLIT_SUFFIX_MAX)
/* The longest operand: a bucketed split part. Sizes the settings' opFile. */
#define SD_OPERAND_MAX        (SD_OPERAND_BUCKET_SEG_LEN + SD_OPERAND_LEAF_MAX)

/*
 * Is `p[0..len)` a length and shape SD:GET / SD:CRC / SD:DELete may take?
 * Character and segment rules ("..", control characters, a trailing '.') are
 * SdOperand_ValidatePath's, which every site runs as well; SdOperand_Accept()
 * is the two together, in the order the sites run them.
 */
static inline bool SdOperand_ShapeOk(const char *p, size_t len)
{
    size_t i;
    unsigned bucket;

    if (p == NULL || len == 0u || len > SD_OPERAND_MAX) {
        return false;
    }
    if (len <= SD_OPERAND_LEGACY_MAX) {
        return true;                /* unchanged from before #1386 */
    }
    /* Past the old limit: only what the device writes. */
    for (i = 0u; i < len; i++) {
        if (p[i] == '\\') {
            return false;
        }
    }
    if (memchr(p, '/', len) == NULL) {
        return len <= SD_OPERAND_LEAF_MAX;          /* <leaf> */
    }
    /* P###/<leaf> */
    if (p[0] != 'P' || p[4] != '/') {
        return false;
    }
    bucket = 0u;
    for (i = 1u; i <= 3u; i++) {
        if (p[i] < '0' || p[i] > '9') {
            return false;
        }
        bucket = (bucket * 10u) + (unsigned)(p[i] - '0');
    }
    if (bucket == 0u || bucket > SD_OPERAND_BUCKET_MAX) {
        return false;
    }
    /* The leaf: non-empty (guaranteed by len > 40, stated anyway) and a single
     * segment. Its length is at most SD_OPERAND_MAX - 5 = SD_OPERAND_LEAF_MAX. */
    if (len <= SD_OPERAND_BUCKET_SEG_LEN
        || memchr(p + SD_OPERAND_BUCKET_SEG_LEN, '/',
                  len - SD_OPERAND_BUCKET_SEG_LEN) != NULL) {
        return false;
    }
    return true;
}

/* #612: shared validation for SCPI-provided SD file/directory names.
 * The FS root is the card itself, so exposure is bounded, but '..' can
 * escape the configured directory (GET/DELete/CRC) and stray separators
 * or control characters produce undefined FatFS behavior. Interior '/'
 * stays legal (subdirectory paths like "DAQiFi/sub/file.csv"). */
/*
 * @param isFileName  true when `p` must name a FILE, false when it names a
 *                    DIRECTORY. The two differ in exactly one way and it is
 *                    not optional -- see the trailing-separator test below.
 */
static inline bool SdOperand_ValidatePath(const char *p, size_t len,
                                          bool isFileName)
{
    if (len == 0u) {
        return false;
    }
    if (p[0] == '/' || p[0] == '\\') {
        return false;               /* absolute paths */
    }
    /* ⛔ #1124 r9: A TRAILING SEPARATOR IS LEGAL ON A DIRECTORY AND ILLEGAL ON
     * A FILE NAME, so this cannot be a property of "a path param" -- it is a
     * property of which HALF of a join the value is going to be.
     *
     *   SD:DIR  "DAQiFi/"   accepted; a redundant spelling of the same
     *                       directory, stripped at use by
     *                       SdManifest_CanonicalDirLen().
     *   SD:FILE "log.csv/"  REFUSED; "log.csv/" does not name a file, and
     *                       stripping would invent a name nobody asked for.
     *
     * Before this was parameterised, adding the test here unconditionally
     * would have rejected SD:DIR "DAQiFi/" and regressed the behaviour #1124
     * had just established. The flag exists so that a NEW call site has to
     * state which half it is validating instead of inheriting whichever
     * answer happened to be hard-coded.
     *
     * ⚠ This is the SETTER-side half only. It is not sufficient on its own:
     * an NVM restore populates the settings struct directly and never reaches
     * this function, which is the route-around that sank the setter-only
     * option for the directory. The refusal is therefore ALSO applied at use,
     * in sd_card_manager.c, via SdManifest_NameIsUsable(). */
    if (isFileName && p[len - 1u] == '/') {
        return false;
    }
    /* Reject '.' and '..' only as whole path SEGMENTS (between '/'), not as
     * substrings - Qodo #615: the old substring check false-rejected
     * legitimate names like "data..csv". */
    size_t segStart = 0;
    for (size_t i = 0; i <= len; i++) {
        unsigned char c = (i < len) ? (unsigned char)p[i] : (unsigned char)'/';
        if (i < len && (c < 0x20u || c == 0x7Fu || c == '\\' || c == ':'
                        || c == '"')) {
            /* control chars, backslash, drive prefix, double quote.
             * #1175: '"' can never round-trip over SCPI. The getters answer
             * through SCPI_ResultText, which doubles an embedded quote
             * (MY"DATA -> "MY""DATA"), but the setters read their argument
             * with SCPI_ParamCharacters, which strips only the outer
             * delimiters and does NOT collapse "" -- so writing back exactly
             * what the getter returned stored MY""DATA. FAT forbids '"' in
             * file and directory names (long names included), so no real
             * entry can carry one and refusing it loses nothing. */
            return false;
        }
        if (c == '/') {
            size_t segLen = i - segStart;
            if (segLen == 1u && p[segStart] == '.') {
                return false;       /* "." segment */
            }
            if (segLen == 2u && p[segStart] == '.' && p[segStart + 1u] == '.') {
                return false;       /* ".." traversal segment */
            }
            /* ⛔ #1124 r18 finding 3: REJECT A SEGMENT THAT FatFs WOULD NORMALISE.
             * FatFs strips a trailing '.' or ' ' from each path component, so
             * "exp.csv." names the SAME FILE as "exp.csv" -- it is opened and
             * TRUNCATED as exp.csv, while every name this firmware derives from the
             * configured string keeps the dot. The manifest then goes to
             * "exp.csv..mfst" and exp.csv's real manifest is neither invalidated nor
             * written: a truncated data file beside a stale record, reachable from a
             * configured name alone with no race.
             *
             * Refused at the SETTER, which is the narrowest place that closes it: one
             * check instead of teaching every derived name about normalisation. The
             * check sits inside the SEGMENT loop and the loop synthesises a virtual
             * '/' at i == len, so this covers the final component AND every interior
             * one -- a directory "d./" has the same hazard for the dir half.
             *
             * A name ending in '.' or ' ' has no legitimate use here and the remedy is
             * to drop the character, so refusing costs nothing a caller wants. */
            if (segLen > 0u && (p[i - 1u] == '.' || p[i - 1u] == ' ')) {
                return false;       /* FatFs would normalise this away */
            }
            segStart = i + 1u;
        }
    }
    return true;
}

/* What SD:GET, SD:CRC and SD:DELete accept as a file operand, after the
 * configured-directory strip: the shape, then the path rules. */
static inline bool SdOperand_Accept(const char *p, size_t len)
{
    return SdOperand_ShapeOk(p, len) && SdOperand_ValidatePath(p, len, true);
}

#endif /* SD_OPERAND_H */
