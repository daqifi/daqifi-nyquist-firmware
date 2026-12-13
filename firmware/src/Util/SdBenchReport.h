/*
 * SdBenchReport.h -- what SYSTem:STORage:SD:BENCHmark? reports about the file
 * a benchmark wrote (#1336).
 *
 * SD:BENCHmark writes a scratch file whose name the firmware chooses, and the
 * SD task may then move it into a P### bucket or rotate it into -<N> parts.
 * A client that wants to remove its own benchmark output has to be told where
 * it went. It asks with an optional argument:
 *
 *     SD:BENCHmark?     ->  <bytes>,<ms>,<bps>                    (unchanged)
 *     SD:BENCHmark? 1   ->  <bytes>,<ms>,<bps>,"<path>",<parts>
 *
 * The no-argument reply is byte-identical to the reply before #1336, because
 * released clients parse it as exactly three fields (python-core's
 * sd_benchmark() returns an error for anything else).
 *
 * <path> is spelled as SD:LISt? prints it, so a client can hand it straight
 * to SD:DELete. <parts> is how many files the reply vouches for. Today that
 * is always 1: a run that produced more than one file is reported as "" and
 * 0 (SdBenchReport_Parts says why). The field exists so a later firmware can
 * report several files without changing the reply's shape.
 *
 * NEVER A WRONG OR A TRUNCATED PATH. Whenever the firmware cannot vouch for
 * the path, the reply carries "" and 0 parts instead:
 *   - no benchmark has completed (the reply is 0,0,0,"",0 with the existing
 *     -200, exactly as the plain query answers 0,0,0);
 *   - the run failed or was refused before its file opened (the #958 name
 *     rule included) -- the previous result was cleared at the start, so this
 *     is the "no result" case above;
 *   - another write was armed between the run's own arm and the end of the
 *     session it reports (the session is not provably the run's own);
 *   - the opened file's name is not this run's own scratch name (the
 *     #728/#739 interleaving, in which a benchmark can write into another
 *     session's file -- reporting that path would invite a client to delete
 *     someone else's recording);
 *   - the run did not end in exactly the one file it opened first: it
 *     rotated, skipped a name, or its session cannot be tied to the run;
 *   - the path, quoted, does not fit the reply.
 *
 * Header-only and dependency-free, like SdDefaultName.h, so every rule here is
 * tested on a host (tests/host/test_1336_bench_report.c) against the code the
 * firmware runs.
 */
#ifndef UTIL_SD_BENCH_REPORT_H
#define UTIL_SD_BENCH_REPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* The reply buffer SCPI_StorageSDBenchmarkQuery has always used. */
#define SD_BENCH_REPLY_MAX 128U

/* The longest path kept for the report. Any longer could never fit the reply:
 * the smallest possible numeric prefix is "0,0,0" (5 bytes), then
 * ',' '"' path '"' ',' '1' '\r' '\n' NUL = 128 - 5 - 8 = 115 at the very most.
 * A path past this is reported as "" with 0 parts, never cut. */
#define SD_BENCH_PATH_MAX 115U

/* True iff the last element of `path` is this run's own scratch file:
 * exactly `leaf`, or "<stem>-<digits><ext>" where leaf = "<stem><ext>" and
 * <ext> is leaf's final ".xxx" (empty when leaf has no dot). Nothing else
 * counts -- in particular not another session's file in the same directory. */
static inline bool SdBenchReport_LeafIsOwn(const char *path, const char *leaf)
{
    if (path == NULL || leaf == NULL || leaf[0] == '\0') {
        return false;
    }
    const char *slash = strrchr(path, '/');
    const char *got = (slash != NULL) ? slash + 1 : path;
    if (strcmp(got, leaf) == 0) {
        return true;
    }
    const char *dot = strrchr(leaf, '.');
    size_t stemLen = (dot != NULL) ? (size_t)(dot - leaf) : strlen(leaf);
    const char *ext = (dot != NULL) ? dot : "";
    size_t extLen = strlen(ext);
    size_t gotLen = strlen(got);
    /* <stem> '-' <at least one digit> <ext> */
    if (gotLen < stemLen + 2U + extLen) {
        return false;
    }
    if (strncmp(got, leaf, stemLen) != 0 || got[stemLen] != '-') {
        return false;
    }
    if (strcmp(got + gotLen - extLen, ext) != 0) {
        return false;
    }
    for (size_t i = stemLen + 1U; i < gotLen - extLen; i++) {
        if (got[i] < '0' || got[i] > '9') {
            return false;
        }
    }
    return true;
}

/* How many files a run produced that the firmware can vouch for: 1, or 0.
 * `firstCounter` is the manager's part counter when the run's first file was
 * open; `lastCounter` is the counter its write session ended with, valid only
 * if exactly ONE write session ended between the two samples of the close
 * generation (closeGenAfter == closeGenBefore + 1). Any other count of closes
 * means the ended session may not be this run's.
 *
 * Only a run whose counter never moved is vouched for. A moved counter is not
 * a count of this run's files: the collision walk skips names that already
 * exist (another capture's `-1`), a rotation can move into the next P###
 * bucket, and a rotation scheduled at the end of the run advances the counter
 * for a file that never opens (#1451 audit r1). A first path and a count
 * cannot describe any of those, so such a run reports "" and 0: the reply
 * withholds the file rather than name one the run did not write. The reply
 * keeps the field so a later firmware can vouch for several files without
 * changing its shape.
 *
 * And the session must be the run's own (#1451 audit r2): `armSeq` is the
 * number of the benchmark's own write arm, `endArmSeq` the write-arm count
 * when the session ended. Unequal means another write was armed in between --
 * e.g. the benchmark's arm was cancelled before its file opened and a
 * STR:START opened a recording under the still-staged scratch name, which the
 * name check alone cannot tell from the benchmark's own file.
 *
 * And nothing else wrote into it (#1451 audit r4): `acceptedBytes` is how many
 * bytes the SD write path accepted, from any caller, between just before the
 * run's arm and the session end; `ownBytes` is how many the run wrote. More
 * accepted than written means another producer's data is in the file -- a
 * STR:START that armed BEFORE the benchmark and adopted its file without a
 * new arm, which the arm number cannot see. */
static inline uint32_t SdBenchReport_Parts(uint32_t firstCounter,
                                           uint32_t lastCounter,
                                           uint32_t closeGenBefore,
                                           uint32_t closeGenAfter,
                                           uint32_t armSeq,
                                           uint32_t endArmSeq,
                                           uint32_t acceptedBytes,
                                           uint32_t ownBytes)
{
    if ((uint32_t)(closeGenAfter - closeGenBefore) != 1U) {
        return 0U;
    }
    if (endArmSeq != armSeq) {
        return 0U;
    }
    if (acceptedBytes != ownBytes) {
        return 0U;
    }
    return (lastCounter == firstCounter) ? 1U : 0U;
}

/* Length `s` takes as an IEEE 488.2 string program data element: the content
 * with every '"' doubled, plus the two delimiting quotes. */
static inline size_t SdBenchReport_QuotedLen(const char *s)
{
    size_t n = 2U;
    for (; *s != '\0'; s++) {
        n += (*s == '"') ? 2U : 1U;
    }
    return n;
}

/* Formats the BENCHmark? reply into out[outLen] and returns its length, or 0
 * if even the numeric prefix does not fit (which no outLen >= 64 allows).
 *
 * detail == false: "<bytes>,<ms>,<bps>\r\n", byte for byte the pre-#1336
 * reply. path and parts are not read.
 *
 * detail == true: "<bytes>,<ms>,<bps>,"<path>",<parts>\r\n". The path is
 * reported only together with a non-zero part count and only if the whole
 * reply fits; otherwise the reply carries "" and 0. A path is never cut. */
static inline size_t SdBenchReport_Format(char *out, size_t outLen,
                                          uint32_t bytes, uint32_t ms,
                                          uint32_t bps, bool detail,
                                          const char *path, uint32_t parts)
{
    if (out == NULL || outLen == 0U) {
        return 0U;
    }
    if (!detail) {
        int n = snprintf(out, outLen, "%u,%u,%u\r\n", (unsigned int)bytes,
                         (unsigned int)ms, (unsigned int)bps);
        if (n < 0 || (size_t)n >= outLen) {
            out[0] = '\0';
            return 0U;
        }
        return (size_t)n;
    }

    int n = snprintf(out, outLen, "%u,%u,%u,", (unsigned int)bytes,
                     (unsigned int)ms, (unsigned int)bps);
    if (n < 0 || (size_t)n >= outLen) {
        out[0] = '\0';
        return 0U;
    }
    size_t pos = (size_t)n;

    char partsText[11];
    bool report = (path != NULL && path[0] != '\0' && parts != 0U);
    if (report) {
        int pn = snprintf(partsText, sizeof(partsText), "%u", (unsigned int)parts);
        /* the quoted path, ',', the count, "\r\n" and the NUL must all fit */
        report = pn > 0 &&
                 pos + SdBenchReport_QuotedLen(path) + 1U + (size_t)pn + 2U + 1U
                     <= outLen;
    }
    if (!report) {
        /* ""  ,0  \r\n  NUL: 7 bytes. */
        if (pos + 7U > outLen) {
            out[0] = '\0';
            return 0U;
        }
        memcpy(out + pos, "\"\",0\r\n", 7U);   /* copies the NUL too */
        return pos + 6U;
    }

    out[pos++] = '"';
    for (const char *s = path; *s != '\0'; s++) {
        if (*s == '"') {
            out[pos++] = '"';
        }
        out[pos++] = *s;
    }
    out[pos++] = '"';
    out[pos++] = ',';
    size_t pl = strlen(partsText);
    memcpy(out + pos, partsText, pl);
    pos += pl;
    out[pos++] = '\r';
    out[pos++] = '\n';
    out[pos] = '\0';
    return pos;
}

#endif /* UTIL_SD_BENCH_REPORT_H */
