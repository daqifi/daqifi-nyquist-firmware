/*
 * SdOperand.h -- #1386: the file operand SD:GET, SD:CRC and SD:DELete accept.
 *
 * The device writes names it would not take back. SD:FILE caps a logging name
 * at 40 characters (SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX), but a split part
 * adds "-<N>" before the leaf's extension (N up to
 * SD_CARD_MANAGER_MAX_SPLIT_FILES = 9999), and a full directory puts files in
 * a bucket "P###/" (SD_CARD_MANAGER_BUCKET_PREFIX + "%03u"). A listed row,
 * relative to the configured directory, can therefore be
 * "P004/<40-char name>-1.csv" -- 47 characters -- and all three commands
 * refused anything over 40. Such a file could only be removed by formatting
 * the card. SD:FILE also accepts a subfolder ("sub/<name>.csv"), whose parts
 * keep it ("sub/<name>-1.csv"), so the device's names are not single-segment.
 *
 * The fix is LENGTH ONLY. The operand limit rises to the longest path the
 * device writes, SD_OPERAND_MAX, and the path rules below are unchanged and
 * apply at every length. Containment comes from those rules, not from the
 * length: they already let any relative path of up to 40 characters,
 * subfolders included, reach these commands, and they refuse at ANY length
 * an absolute path, a '.' or '..' segment, a backslash, a ':' (drive prefix)
 * and control characters. Lengthening therefore adds no new place SD:DELete
 * can reach -- only longer names inside the same tree.
 *
 * Pure and header-only so tests/host compiles the code the device runs. The
 * constants below restate manager constants this header cannot include;
 * sd_card_manager.c _Static_asserts that they agree.
 */
#ifndef SD_OPERAND_H
#define SD_OPERAND_H

#include <stdbool.h>
#include <stddef.h>

/* == SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX: the pre-#1386 limit, and the
 * longest name SD:FILE accepts. */
#define SD_OPERAND_LEGACY_MAX        40u
/* "-9999": SD_CARD_MANAGER_MAX_SPLIT_FILES is 9999. */
#define SD_OPERAND_SPLIT_SUFFIX_MAX  5u
/* The bucket segment "P###/" is 5 characters today. Budgeted as 8, the same
 * budget #924's manifest line uses (sd_card_manager.c SD_MANIFEST_LINE_MAX),
 * so a bucket number past 999 -- which widens "%03u" -- still fits; the
 * manager asserts the bucket count stays within it. */
#define SD_OPERAND_BUCKET_SEG_MAX    8u

/* The longest operand: a bucketed split part of the longest SD:FILE name.
 * Sizes the settings' opFile. */
#define SD_OPERAND_MAX  (SD_OPERAND_BUCKET_SEG_MAX + SD_OPERAND_LEGACY_MAX \
                         + SD_OPERAND_SPLIT_SUFFIX_MAX)

/* == SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX: the longest SD:DIRectory. */
#define SD_OPERAND_DIR_MAX           40u

/* #1387: a ROOT-ANCHORED operand. A leading '/' means "from the card root",
 * so the operand names its own directory instead of being resolved against
 * the one configured when the command runs. Without it, a client that listed
 * "A/data.csv" and sent it back after another client changed SD:DIRectory to
 * B reached "B/A/data.csv" -- a DIFFERENT file, which SD:DELete then deleted
 * and reported as success. The rooted form is additive: a leading '/' was
 * refused as an absolute path before, so no client depends on it.
 *
 * After the '/', the longest such path is a full directory, its separator and
 * the longest relative operand. Sizes the settings' opFile. The path rules
 * are SdOperand_ValidatePath's, unchanged, applied to what follows the '/':
 * no '.' or '..' segment, no second leading '/', no backslash or ':'. So the
 * rooted form reaches any file on the card -- which SD:LISt? "<dir>" already
 * shows -- and still nothing outside it. */
#define SD_OPERAND_ROOTED_MAX  (SD_OPERAND_DIR_MAX + 1u + SD_OPERAND_MAX)

/* #1387: does the operand start at the card root? */
static inline bool SdOperand_IsRooted(const char *p, size_t len)
{
    return p != NULL && len > 0u && p[0] == '/';
}

/* #1387: the longest operand accepted AFTER the resolution step -- the
 * rooted form's '/' already removed, or the configured-directory strip
 * already applied. */
static inline size_t SdOperand_Limit(bool rooted)
{
    return rooted ? (size_t)SD_OPERAND_ROOTED_MAX : (size_t)SD_OPERAND_MAX;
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
 * configured-directory strip: a length of 1..SD_OPERAND_MAX, then the path
 * rules -- the two checks the three sites make, in their order. */
static inline bool SdOperand_Accept(const char *p, size_t len)
{
    return len > 0u && len <= SD_OPERAND_MAX
           && SdOperand_ValidatePath(p, len, true);
}

/* #1387: the same two checks for a rooted operand, given WITH its leading
 * '/': drop the '/', then a length of 1..SD_OPERAND_ROOTED_MAX, then the path
 * rules. A bare "/" (nothing after it) and "//x" (a second '/', which the
 * rules refuse as absolute) are both refused. */
static inline bool SdOperand_AcceptRooted(const char *p, size_t len)
{
    if (!SdOperand_IsRooted(p, len)) {
        return false;
    }
    p++;
    len--;
    return len > 0u && len <= SdOperand_Limit(true)
           && SdOperand_ValidatePath(p, len, true);
}

#endif /* SD_OPERAND_H */
