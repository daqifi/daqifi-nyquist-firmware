/*! @file sd_get_frame.h
 *  @brief fw#1265: the wire format and the transfer loop of a TAGGED
 *         SYSTem:STORage:SD:GET.
 *
 * Header-only and free of firmware dependencies (standard headers only), so
 * tests/host compiles THIS file, not a model of it. Everything that touches the
 * SD card, FreeRTOS or a transport is reached through `sd_get_ops_t`.
 *
 * ## Wire format
 *
 *     SYST:STOR:SD:GET "f.csv",<tag>
 *     #SDGET <tag>\r\n#<d><n><n bytes>__END_OF_FILE__ OK <n>\r\n
 *
 * - `<tag>` is chosen by the host, 0..4294967295; tag 0 is a real tag.
 * - `#<d><n>` is an IEEE 488.2 definite-length block: `<d>` is the number of
 *   digits of `<n>`, `<n>` is the file size measured at open. The host reads
 *   exactly `<n>` bytes without looking at them.
 * - The end line is written by the SD task right after the block, always from
 *   sd_get_finish(), on every exit path except one: when the transport stops
 *   accepting bytes there is nothing to write it into, and none is written:
 *       __END_OF_FILE__ OK <n>
 *       __END_OF_FILE__ FAILED read  <k>   short read or read error
 *       __END_OF_FILE__ FAILED size  <k>   the file's size changed (or cannot
 *                                          be framed, k = 0)
 *       __END_OF_FILE__ FAILED abort <k>   SYSTem:STORage:SD:ABORt
 *       __END_OF_FILE__ FAILED open        the file could not be opened
 *       __END_OF_FILE__ FAILED buffer      no usable read buffer
 *   `<k>` is the number of REAL file bytes that were sent.
 * - A failure before the header (open, buffer, unframeable size) is written as
 *   ONE message: `#SDGET <tag>\r\n#10` (an empty block) then the end line, so a
 *   host that skips everything up to its own `#SDGET <tag>` header reads a
 *   header, zero block bytes and a verdict, with no second parser.
 *
 * ## The rule this file exists to keep
 *
 * Padding keeps the FRAMING exact and the end line makes the padding
 * identifiable as NOT data. When fewer than `<n>` real bytes were sent, the
 * block is zero-padded up to `<n>` so the host's blind read of `<n>` bytes
 * still lands on the end line, and the end line says FAILED. Padded bytes never
 * yield OK: sd_get_finish() downgrades an OK that is not backed by exactly `<n>`
 * real bytes, whatever its caller asked for.
 *
 * There is no wall-clock budget on the padding. A budget cannot tell "the
 * reader stopped" from "the reader is slow", and those need opposite answers: a
 * slow but steady reader cut off mid-block would consume the end line as file
 * data. The only stop is the transport refusing bytes (ops->emit returns short),
 * which the transport shim already bounds (about 10 s without progress).
 *
 * ## What this does NOT do
 *
 * It holds nothing and queues no verdict. Nothing stops OTHER output (a reply to
 * a command the host sent meanwhile, a running stream) from landing inside the
 * block: the host must stay quiet from sending a tagged GET until it has read
 * the end line. See docs/SD_SUBSYSTEM.md.
 */
#ifndef SD_GET_FRAME_H
#define SD_GET_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The bare token every shipped host searches for stays the prefix of the end
 * line. */
#define SD_GET_EOF_TOKEN "__END_OF_FILE__"

/* The block's `<d>` is ONE digit, so `<n>` has 1..9 digits. A larger file cannot
 * be framed ("#10..." is not a conforming block) and is refused before any
 * header rather than mis-framed. */
#define SD_GET_MAX_BLOCK_BYTES 999999999u

/* ---- the tag ------------------------------------------------------------ */

typedef enum {
    SD_GET_TAG_OK = 0,
    SD_GET_TAG_NEGATIVE,    /* a leading '-' */
    SD_GET_TAG_MALFORMED,   /* empty, not plain decimal, leading zeros, radix */
    SD_GET_TAG_RANGE        /* more than 4294967295 */
} sd_get_tag_status_t;

/*! Parse a tag token. Pure decimal only: an optional leading '+', then digits,
 *  no leading zeros except the single digit "0".
 *
 *  Why it is parsed here and not with SCPI_ParamToInt32: libscpi's strtol-based
 *  conversion SATURATES and reports success, so `2147483648` would be echoed as
 *  `2147483647`. A tag exists so a reply carrying it cannot be mistaken for
 *  another request's; a tag that does not echo as written defeats that. Leading
 *  zeros and the #H/#B radix forms are refused for the same reason: none of
 *  them can be echoed back as written. */
static inline sd_get_tag_status_t sd_get_tag_parse(const char *p, size_t len,
                                                   uint32_t *out) {
    uint64_t v = 0u;
    size_t i = 0u;
    if ((p == NULL) || (len == 0u)) {
        return SD_GET_TAG_MALFORMED;
    }
    if (p[0] == '-') {
        return SD_GET_TAG_NEGATIVE;
    }
    if (p[0] == '+') {
        i = 1u;
    }
    if (i >= len) {
        return SD_GET_TAG_MALFORMED;
    }
    if ((p[i] == '0') && ((len - i) > 1u)) {
        return SD_GET_TAG_MALFORMED;
    }
    for (; i < len; i++) {
        if ((p[i] < '0') || (p[i] > '9')) {
            return SD_GET_TAG_MALFORMED;
        }
        v = (v * 10u) + (uint64_t) (p[i] - '0');
        if (v > 4294967295u) {
            return SD_GET_TAG_RANGE;
        }
    }
    if (out != NULL) {
        *out = (uint32_t) v;
    }
    return SD_GET_TAG_OK;
}

/* ---- the lines ---------------------------------------------------------- */

typedef enum {
    SD_GET_END_OK = 0,
    SD_GET_END_OPEN,
    SD_GET_END_BUFFER,
    SD_GET_END_SIZE,
    SD_GET_END_READ,
    SD_GET_END_ABORT
} sd_get_end_t;

/*! `#SDGET <tag>\r\n#<d><n>`. @return its length, or 0 if it does not fit. */
static inline size_t sd_get_format_header(char *out, size_t cap, uint32_t tag,
                                          uint32_t n) {
    char digits[12];
    const int dl = snprintf(digits, sizeof(digits), "%u", (unsigned) n);
    if ((dl <= 0) || ((size_t) dl >= sizeof(digits))) {
        return 0u;
    }
    const int w = snprintf(out, cap, "#SDGET %u\r\n#%d%s", (unsigned) tag, dl,
                           digits);
    if ((w <= 0) || ((size_t) w >= cap)) {
        return 0u;
    }
    return (size_t) w;
}

/*! The end line for `end`. `k` is printed for size, read and abort only.
 *  @return its length, or 0 if it does not fit. */
static inline size_t sd_get_format_end(char *out, size_t cap, sd_get_end_t end,
                                       uint32_t k) {
    int w;
    switch (end) {
    case SD_GET_END_OK:
        w = snprintf(out, cap, SD_GET_EOF_TOKEN " OK %u\r\n", (unsigned) k);
        break;
    case SD_GET_END_OPEN:
        w = snprintf(out, cap, SD_GET_EOF_TOKEN " FAILED open\r\n");
        break;
    case SD_GET_END_BUFFER:
        w = snprintf(out, cap, SD_GET_EOF_TOKEN " FAILED buffer\r\n");
        break;
    case SD_GET_END_SIZE:
        w = snprintf(out, cap, SD_GET_EOF_TOKEN " FAILED size %u\r\n",
                     (unsigned) k);
        break;
    case SD_GET_END_ABORT:
        w = snprintf(out, cap, SD_GET_EOF_TOKEN " FAILED abort %u\r\n",
                     (unsigned) k);
        break;
    case SD_GET_END_READ:
    default:
        w = snprintf(out, cap, SD_GET_EOF_TOKEN " FAILED read %u\r\n",
                     (unsigned) k);
        break;
    }
    if ((w <= 0) || ((size_t) w >= cap)) {
        return 0u;
    }
    return (size_t) w;
}

/* ---- the pending release (fw#1265 round 4) ------------------------------ */

/* A TAGGED GET arms as PENDING and is started by the issuing transport once
 * that transport has FINISHED the command line (see SCPI_StorageSDGetLineEnd).
 * Until then the SD task has nothing to do, so the `#SDGET` header cannot
 * reach the write ring before the line's own replies and prompt.
 *
 * `owner` is the issuing transport's SCPI context; NULL means nothing is
 * pending. The record is written under the #829 claim, by the claim owner's
 * task, and taken by that same task at the end of its line, so the two never
 * race; another transport's end-of-line sees a different owner and leaves it
 * alone. TAKE clears it, so the release fires exactly once. */
typedef struct {
    const void *volatile owner;
    volatile bool overTcp;
    volatile uint32_t generation;
} sd_get_pending_t;

static inline void sd_get_pending_set(sd_get_pending_t *p, const void *owner,
                                      bool overTcp, uint32_t generation)
{
    p->overTcp = overTcp;
    p->generation = generation;
    p->owner = owner;
}

/* @return true exactly once per set(), and only for the owner that set it. */
static inline bool sd_get_pending_take(sd_get_pending_t *p, const void *owner,
                                       bool *overTcp, uint32_t *generation)
{
    if ((owner == NULL) || (p->owner != owner)) {
        return false;
    }
    *overTcp = p->overTcp;
    *generation = p->generation;
    p->owner = NULL;
    return true;
}

/* ---- the transfer ------------------------------------------------------- */

typedef struct {
    void *ctx;
    /* Hand bytes to the requesting transport. @return how many it ACCEPTED,
     * which may be fewer than n (0 = it gave up). */
    size_t (*emit)(void *ctx, const uint8_t *p, size_t n);
    /* The file's size now, or < 0 on error. */
    int32_t (*file_size)(void *ctx);
    /* Read at most `max` bytes: > 0 bytes read, 0 end of file, < 0 error or
     * invalid handle. */
    int32_t (*read)(void *ctx, uint8_t *buf, size_t max);
    /* True once, when a SYSTem:STORage:SD:ABORt was requested (the op consumes
     * the request). */
    bool (*abort_requested)(void *ctx);
    /* Called after each chunk; may be NULL. */
    void (*yield)(void *ctx);
} sd_get_ops_t;

/* A zero block the padding is sent from. 1024 bytes because that is what the
 * transport reply shims clamp one write to, so it is the largest chunk that
 * costs one write. */
static const uint8_t sd_get_pad_block[1024] = { 0 };

/*! THE end-line function. Every exit of a tagged GET goes through here.
 *
 *  @param headerOut  whether the `#SDGET` header and block prefix went out.
 *  @param declared   `<n>` as sent in the header (ignored when !headerOut).
 *  @param real       real file bytes sent so far (never more than `declared`).
 *  @param end        what the caller found.
 *  @return true when the end line was taken in full by the transport. False
 *          means the block could not be completed or the line was not taken:
 *          no end line is written into a block known to be short, because the
 *          host is still inside its blind read of `<n>` and would consume it
 *          as file data. */
static inline bool sd_get_finish(const sd_get_ops_t *o, uint32_t tag,
                                 bool headerOut, uint32_t declared,
                                 uint32_t real, sd_get_end_t end) {
    char line[96];
    size_t off = 0u;

    /* Padded bytes NEVER yield OK: OK is only true when a header went out and
     * exactly `declared` real bytes were sent. Enforced here, in the one
     * function, so no caller can get it wrong. */
    if ((end == SD_GET_END_OK) && ((!headerOut) || (real != declared))) {
        end = SD_GET_END_READ;
    }

    if (headerOut) {
        /* Deliver the balance of the block so the host's read of `declared`
         * bytes lands on the end line. */
        uint32_t sent = real;
        while (sent < declared) {
            const uint32_t owed = declared - sent;
            const size_t chunk = (owed < sizeof(sd_get_pad_block))
                                     ? (size_t) owed : sizeof(sd_get_pad_block);
            const size_t took = o->emit(o->ctx, sd_get_pad_block, chunk);
            sent += (uint32_t) ((took < chunk) ? took : chunk);
            if (took < chunk) {
                return false;
            }
            if (o->yield != NULL) {
                o->yield(o->ctx);
            }
        }
    } else {
        off = sd_get_format_header(line, sizeof(line), tag, 0u);
        if (off == 0u) {
            return false;
        }
    }

    const size_t m = sd_get_format_end(&line[off], sizeof(line) - off, end,
                                       real);
    if (m == 0u) {
        return false;
    }
    const size_t n = off + m;
    return o->emit(o->ctx, (const uint8_t *) line, n) == n;
}

/*! Run a tagged GET from an open file to its end line.
 *
 *  @param declared  the file size measured at open (< 0 = could not be read).
 *  @param buf,bufMax the read buffer; at most bufMax bytes are read at a time.
 *  @return true when the end line was written (OK or FAILED). */
static inline bool sd_get_run(const sd_get_ops_t *o, uint32_t tag,
                              int32_t declared, uint8_t *buf, size_t bufMax) {
    uint32_t real = 0u;
    sd_get_end_t end = SD_GET_END_OK;
    bool done = false;

    if (bufMax == 0u) {
        return sd_get_finish(o, tag, false, 0u, 0u, SD_GET_END_BUFFER);
    }
    if ((declared < 0) || ((uint32_t) declared > SD_GET_MAX_BLOCK_BYTES)) {
        return sd_get_finish(o, tag, false, 0u, 0u, SD_GET_END_SIZE);
    }
    const uint32_t n = (uint32_t) declared;

    {
        char hdr[48];
        const size_t hl = sd_get_format_header(hdr, sizeof(hdr), tag, n);
        if ((hl == 0u) ||
            (o->emit(o->ctx, (const uint8_t *) hdr, hl) != hl)) {
            /* The transport would not take the header: nothing can follow. */
            return false;
        }
    }

    while (!done && (real < n)) {
        if (o->abort_requested(o->ctx)) {
            end = SD_GET_END_ABORT;
            done = true;
        } else {
            const uint32_t owed = n - real;
            const size_t want = (owed < bufMax) ? (size_t) owed : bufMax;
            const int32_t r = o->read(o->ctx, buf, want);
            if (r < 0) {
                end = SD_GET_END_READ;
                done = true;
            } else if (r == 0) {
                /* End of file before `n` bytes. A different size now means the
                 * file changed; the same size means the read came up short. */
                end = (o->file_size(o->ctx) != declared) ? SD_GET_END_SIZE
                                                         : SD_GET_END_READ;
                done = true;
            } else {
                const size_t took = o->emit(o->ctx, buf, (size_t) r);
                real += (uint32_t) ((took < (size_t) r) ? took : (size_t) r);
                if (took < (size_t) r) {
                    /* The transport stopped accepting: the block cannot be
                     * completed and no end line can be delivered. */
                    return false;
                }
                if (o->yield != NULL) {
                    o->yield(o->ctx);
                }
            }
        }
    }

    if (!done) {
        /* Exactly `n` real bytes went out. OK only if the file is still that
         * size: a file that grew or shrank is not the file the header named. */
        end = (o->file_size(o->ctx) == declared) ? SD_GET_END_OK
                                                 : SD_GET_END_SIZE;
    }
    return sd_get_finish(o, tag, true, n, real, end);
}

#ifdef __cplusplus
}
#endif

#endif /* SD_GET_FRAME_H */
