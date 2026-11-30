/* ==========================================================================
 * test_1265_sd_get_frame.c -- the tagged SD:GET wire format and transfer loop
 * (fw#1265), driven against the REAL sd_get_frame.h.
 *
 * The header is header-only and takes the SD card, the transport and the abort
 * flag through `sd_get_ops_t`, so this compiles the shipped code and drives it
 * with a scripted file and a scripted transport -- no model, no extraction.
 *
 * Every case ends by checking the STREAM the host would see, parsed the way a
 * host parses it: `#SDGET <tag>\r\n`, then `#<d><n>`, then exactly n bytes, then
 * the end line. "The block is exactly n bytes and the end line starts right
 * after it" is the property the whole feature exists for.
 *
 * check_1265_mutants.py recompiles this file against mutants of the header and
 * requires each to turn a case red; a case that cannot fail is not a case.
 * ========================================================================== */
#define _GNU_SOURCE   /* memmem */
#include "test_framework.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef SD_GET_FRAME_HDR
#define SD_GET_FRAME_HDR "../../firmware/src/services/sd_card_services/sd_get_frame.h"
#endif
#include SD_GET_FRAME_HDR

/* ---- scripted file + transport ------------------------------------------ */
#define OUT_MAX (1u << 21)

typedef struct {
    /* transport */
    uint8_t *out;
    size_t outLen;
    size_t emitCalls;
    size_t emitAccept;        /* total bytes the transport will take */
    /* file */
    uint8_t *file;
    int32_t fileLen;          /* bytes the file can serve */
    int32_t sizeNow;          /* what file_size() answers */
    int32_t eofAt;            /* serve EOF once this many bytes were read */
    int32_t errAt;            /* return -1 once this many bytes were read */
    int32_t served;
    size_t maxAsked;          /* largest `max` read() was ever given */
    size_t lastAsked;         /* the `max` of the most recent read() */
    size_t readCalls;
    /* abort */
    int abortAfterReads;      /* abort_requested true once this many reads ran */
    /* observation */
    int yields;
} mock_t;

static mock_t M;

static void mock_reset(int32_t fileLen) {
    free(M.out);
    free(M.file);
    memset(&M, 0, sizeof(M));
    M.out = (uint8_t *) malloc(OUT_MAX);
    M.emitAccept = OUT_MAX;
    M.fileLen = fileLen;
    M.sizeNow = fileLen;
    M.eofAt = -1;
    M.errAt = -1;
    M.abortAfterReads = -1;
    M.file = (uint8_t *) malloc((size_t) (fileLen > 0 ? fileLen : 1) + 4096u);
    for (int32_t i = 0; i < fileLen + 4096; i++) {
        /* never 0, so a zero in the block can only be padding */
        M.file[i] = (uint8_t) (1 + (i % 250));
    }
}

static size_t op_emit(void *ctx, const uint8_t *p, size_t n) {
    (void) ctx;
    M.emitCalls++;
    size_t take = n;
    if (take > M.emitAccept) {
        take = M.emitAccept;
    }
    memcpy(&M.out[M.outLen], p, take);
    M.outLen += take;
    M.emitAccept -= take;
    return take;
}
static int32_t op_size(void *ctx) { (void) ctx; return M.sizeNow; }
static int32_t op_read(void *ctx, uint8_t *buf, size_t max) {
    (void) ctx;
    M.readCalls++;
    M.lastAsked = max;
    if (max > M.maxAsked) {
        M.maxAsked = max;
    }
    if (M.errAt >= 0 && M.served >= M.errAt) {
        return -1;
    }
    int32_t limit = M.fileLen;
    if (M.eofAt >= 0 && M.eofAt < limit) {
        limit = M.eofAt;
    }
    /* a file that GREW serves past its size at open */
    if (M.sizeNow > M.fileLen) {
        limit = M.sizeNow;
    }
    if (M.errAt >= 0 && M.errAt < limit) {
        limit = M.errAt;
    }
    int32_t left = limit - M.served;
    if (left <= 0) {
        return 0;
    }
    int32_t n = (left < (int32_t) max) ? left : (int32_t) max;
    memcpy(buf, &M.file[M.served], (size_t) n);
    M.served += n;
    return n;
}
static bool op_abort(void *ctx) {
    (void) ctx;
    return M.abortAfterReads >= 0 && (int) M.readCalls >= M.abortAfterReads;
}
static void op_yield(void *ctx) { (void) ctx; M.yields++; }

static sd_get_ops_t ops(void) {
    sd_get_ops_t o;
    o.ctx = NULL;
    o.emit = op_emit;
    o.file_size = op_size;
    o.read = op_read;
    o.abort_requested = op_abort;
    o.yield = op_yield;
    return o;
}

/* ---- parse the stream as a host would ------------------------------------ */
typedef struct {
    bool headerOk;
    uint32_t tag;
    uint32_t n;
    const uint8_t *block;
    bool blockExact;        /* the end line starts exactly n bytes after it */
    char end[96];           /* the end line, without CRLF */
    bool endTerminated;
    size_t trailing;        /* bytes after the end line */
} parsed_t;

static parsed_t parse(void) {
    parsed_t r;
    memset(&r, 0, sizeof(r));
    const char *s = (const char *) M.out;
    size_t len = M.outLen;
    char *p;
    if (len < 8 || memcmp(s, "#SDGET ", 7) != 0) {
        return r;
    }
    r.tag = (uint32_t) strtoul(s + 7, &p, 10);
    if (p[0] != '\r' || p[1] != '\n' || p[2] != '#') {
        return r;
    }
    p += 3;
    int d = *p - '0';
    p++;
    if (d < 1 || d > 9) {
        return r;
    }
    r.n = 0;
    for (int i = 0; i < d; i++) {
        r.n = r.n * 10u + (uint32_t) (p[i] - '0');
    }
    p += d;
    r.headerOk = true;
    r.block = (const uint8_t *) p;
    size_t off = (size_t) (p - s);
    const char *marker = SD_GET_EOF_TOKEN " ";
    size_t ml = strlen(marker);
    /* what a host does: take n bytes blindly, then expect the end line */
    if (off + r.n <= len && memcmp(&s[off + r.n], marker, ml) == 0) {
        r.blockExact = true;
    }
    size_t e = off + r.n;
    if (e > len) {
        e = len;
    }
    size_t k = 0;
    while (e + k < len && s[e + k] != '\r' && k < sizeof(r.end) - 1) {
        r.end[k] = s[e + k];
        k++;
    }
    r.end[k] = '\0';
    r.endTerminated = (e + k + 1 < len) && s[e + k] == '\r' && s[e + k + 1] == '\n';
    r.trailing = len - (e + k + 2);
    return r;
}

static sd_get_ops_t o;
#define RUNOPS (o = ops())

/* ---- tag parsing ---------------------------------------------------------- */
static sd_get_tag_status_t tp(const char *s, uint32_t *out) {
    return sd_get_tag_parse(s, strlen(s), out);
}

TEST(tag_parse_accepts_plain_decimal_including_zero) {
    uint32_t v = 99;
    ASSERT_EQ(tp("0", &v), SD_GET_TAG_OK);
    ASSERT_EQ(v, 0);
    ASSERT_EQ(tp("20451", &v), SD_GET_TAG_OK);
    ASSERT_EQ(v, 20451);
    ASSERT_EQ(tp("+7", &v), SD_GET_TAG_OK);
    ASSERT_EQ(v, 7);
    ASSERT_EQ(tp("4294967295", &v), SD_GET_TAG_OK);
    ASSERT_EQ((long long) v, 4294967295LL);
    ASSERT_EQ(tp("2147483648", &v), SD_GET_TAG_OK);   /* libscpi would saturate */
    ASSERT_EQ((long long) v, 2147483648LL);
}

TEST(tag_parse_refuses_negative_malformed_and_out_of_range) {
    uint32_t v = 0;
    ASSERT_EQ(tp("-1", &v), SD_GET_TAG_NEGATIVE);
    ASSERT_EQ(tp("-0", &v), SD_GET_TAG_NEGATIVE);
    ASSERT_EQ(tp("", &v), SD_GET_TAG_MALFORMED);
    ASSERT_EQ(tp("+", &v), SD_GET_TAG_MALFORMED);
    ASSERT_EQ(tp("7abc", &v), SD_GET_TAG_MALFORMED);
    ASSERT_EQ(tp("1e9", &v), SD_GET_TAG_MALFORMED);
    ASSERT_EQ(tp("#H10", &v), SD_GET_TAG_MALFORMED);
    ASSERT_EQ(tp("0x10", &v), SD_GET_TAG_MALFORMED);
    ASSERT_EQ(tp("007", &v), SD_GET_TAG_MALFORMED);   /* would not echo as written */
    ASSERT_EQ(tp("00", &v), SD_GET_TAG_MALFORMED);
    ASSERT_EQ(tp("1.5", &v), SD_GET_TAG_MALFORMED);
    ASSERT_EQ(tp("4294967296", &v), SD_GET_TAG_RANGE);
    ASSERT_EQ(tp("99999999999999999999999", &v), SD_GET_TAG_RANGE);
    ASSERT_EQ(sd_get_tag_parse(NULL, 3, &v), SD_GET_TAG_MALFORMED);
}

/* ---- the lines ------------------------------------------------------------ */
TEST(header_framing_is_exact) {
    char b[64];
    size_t n = sd_get_format_header(b, sizeof(b), 20451u, 177582u);
    ASSERT_EQ(n, strlen("#SDGET 20451\r\n#6177582"));
    ASSERT_TRUE(memcmp(b, "#SDGET 20451\r\n#6177582", n) == 0);
    n = sd_get_format_header(b, sizeof(b), 0u, 0u);
    ASSERT_TRUE(n == strlen("#SDGET 0\r\n#10") && memcmp(b, "#SDGET 0\r\n#10", n) == 0);
    n = sd_get_format_header(b, sizeof(b), 4294967295u, 9u);
    ASSERT_TRUE(n == strlen("#SDGET 4294967295\r\n#19") &&
                memcmp(b, "#SDGET 4294967295\r\n#19", n) == 0);
    n = sd_get_format_header(b, sizeof(b), 1u, 999999999u);
    ASSERT_TRUE(n == strlen("#SDGET 1\r\n#9999999999") &&
                memcmp(b, "#SDGET 1\r\n#9999999999", n) == 0);
    ASSERT_EQ(sd_get_format_header(b, 5, 1u, 1u), 0);  /* does not fit */
}

/* ---- the transfer --------------------------------------------------------- */
TEST(ok_path_block_is_exact_and_end_line_is_ok) {
    mock_reset(3000);
    RUNOPS;
    uint8_t buf[1024];
    ASSERT_TRUE(sd_get_run(&o, 20451u, 3000, buf, sizeof(buf)));
    parsed_t r = parse();
    ASSERT_TRUE(r.headerOk);
    ASSERT_EQ(r.tag, 20451);
    ASSERT_EQ(r.n, 3000);
    ASSERT_TRUE(r.blockExact);
    ASSERT_TRUE(memcmp(r.block, M.file, 3000) == 0);   /* the file, unpadded */
    ASSERT_TRUE(strcmp(r.end, "__END_OF_FILE__ OK 3000") == 0);
    ASSERT_TRUE(r.endTerminated);
    ASSERT_EQ(r.trailing, 0);
    ASSERT_TRUE(M.yields > 0);
}

TEST(tag_zero_is_a_real_tag_on_the_wire) {
    mock_reset(10);
    RUNOPS;
    uint8_t buf[64];
    ASSERT_TRUE(sd_get_run(&o, 0u, 10, buf, sizeof(buf)));
    parsed_t r = parse();
    ASSERT_TRUE(r.headerOk);
    ASSERT_EQ(r.tag, 0);
    ASSERT_TRUE(strcmp(r.end, "__END_OF_FILE__ OK 10") == 0);
}

TEST(empty_file_is_an_empty_block_and_ok_zero) {
    mock_reset(0);
    RUNOPS;
    uint8_t buf[64];
    ASSERT_TRUE(sd_get_run(&o, 5u, 0, buf, sizeof(buf)));
    ASSERT_EQ(M.outLen, strlen("#SDGET 5\r\n#10__END_OF_FILE__ OK 0\r\n"));
    ASSERT_TRUE(memcmp(M.out, "#SDGET 5\r\n#10__END_OF_FILE__ OK 0\r\n", M.outLen) == 0);
    ASSERT_EQ(M.readCalls, 0);   /* nothing to read */
}

TEST(file_containing_the_end_token_is_still_framed_by_length) {
    /* the block holds a bare marker and a complete fake frame; the host reads n
     * bytes blindly, so none of it can end the transfer early */
    static const char evil[] = "__END_OF_FILE__\r\n#SDGET 7\r\n#10__END_OF_FILE__ OK 0\r\n";
    mock_reset((int32_t) sizeof(evil) - 1);
    memcpy(M.file, evil, sizeof(evil) - 1);
    RUNOPS;
    uint8_t buf[16];
    ASSERT_TRUE(sd_get_run(&o, 9u, (int32_t) sizeof(evil) - 1, buf, sizeof(buf)));
    parsed_t r = parse();
    ASSERT_TRUE(r.headerOk && r.blockExact);
    ASSERT_EQ(r.n, sizeof(evil) - 1);
    ASSERT_TRUE(memcmp(r.block, evil, sizeof(evil) - 1) == 0);
    char want[64];
    snprintf(want, sizeof(want), "__END_OF_FILE__ OK %u", (unsigned) (sizeof(evil) - 1));
    ASSERT_TRUE(strcmp(r.end, want) == 0);
}

TEST(read_error_pads_the_block_and_ends_failed_read_k) {
    mock_reset(5000);
    M.errAt = 2048;   /* two full 1024 reads, then the card errors */
    RUNOPS;
    uint8_t buf[1024];
    ASSERT_TRUE(sd_get_run(&o, 31u, 5000, buf, sizeof(buf)));
    parsed_t r = parse();
    ASSERT_TRUE(r.headerOk && r.blockExact);
    ASSERT_EQ(r.n, 5000);
    ASSERT_TRUE(memcmp(r.block, M.file, 2048) == 0);        /* the real bytes */
    for (size_t i = 2048; i < 5000; i++) {                   /* then padding */
        if (r.block[i] != 0) { ASSERT_TRUE(r.block[i] == 0); break; }
    }
    ASSERT_TRUE(strcmp(r.end, "__END_OF_FILE__ FAILED read 2048") == 0);
}

TEST(eof_before_n_with_unchanged_size_is_a_short_read) {
    mock_reset(5000);
    M.eofAt = 3000;   /* the file says 5000 but ends at 3000 */
    RUNOPS;
    uint8_t buf[1024];
    ASSERT_TRUE(sd_get_run(&o, 32u, 5000, buf, sizeof(buf)));
    parsed_t r = parse();
    ASSERT_TRUE(r.headerOk && r.blockExact);
    ASSERT_TRUE(strcmp(r.end, "__END_OF_FILE__ FAILED read 3000") == 0);
}

TEST(file_shrunk_is_failed_size_k_and_the_block_is_still_n) {
    mock_reset(5000);
    M.eofAt = 4000;
    M.sizeNow = 4000;   /* size at the end differs from the header's 5000 */
    RUNOPS;
    uint8_t buf[1024];
    ASSERT_TRUE(sd_get_run(&o, 33u, 5000, buf, sizeof(buf)));
    parsed_t r = parse();
    ASSERT_TRUE(r.headerOk && r.blockExact);
    ASSERT_EQ(r.n, 5000);
    ASSERT_TRUE(strcmp(r.end, "__END_OF_FILE__ FAILED size 4000") == 0);
}

TEST(file_grown_never_overruns_the_block_and_is_failed_size) {
    mock_reset(5000);
    M.sizeNow = 6000;   /* grew after open: header said 5000 */
    RUNOPS;
    uint8_t buf[1024];
    ASSERT_TRUE(sd_get_run(&o, 34u, 5000, buf, sizeof(buf)));
    parsed_t r = parse();
    ASSERT_TRUE(r.headerOk && r.blockExact);
    ASSERT_EQ(r.n, 5000);
    ASSERT_TRUE(memcmp(r.block, M.file, 5000) == 0);
    ASSERT_TRUE(strcmp(r.end, "__END_OF_FILE__ FAILED size 5000") == 0);
    ASSERT_TRUE(M.maxAsked <= 1024);
}

TEST(a_read_is_never_asked_for_more_than_is_owed) {
    mock_reset(1500);
    RUNOPS;
    uint8_t buf[1024];
    ASSERT_TRUE(sd_get_run(&o, 35u, 1500, buf, sizeof(buf)));
    ASSERT_TRUE(M.maxAsked <= 1024);
    /* second read is asked for 476, not 1024 */
    mock_reset(1500);
    M.sizeNow = 99999;   /* a file with more behind it */
    RUNOPS;
    ASSERT_TRUE(sd_get_run(&o, 35u, 1500, buf, sizeof(buf)));
    parsed_t r = parse();
    ASSERT_EQ(r.n, 1500);
    ASSERT_TRUE(r.blockExact);
    ASSERT_EQ(M.served, 1500);
    ASSERT_EQ(M.lastAsked, 476);   /* 1500 - 1024, not another 1024 */
}

TEST(abort_pads_and_ends_failed_abort_k) {
    mock_reset(5000);
    M.abortAfterReads = 2;
    RUNOPS;
    uint8_t buf[1024];
    ASSERT_TRUE(sd_get_run(&o, 36u, 5000, buf, sizeof(buf)));
    parsed_t r = parse();
    ASSERT_TRUE(r.headerOk && r.blockExact);
    ASSERT_TRUE(strcmp(r.end, "__END_OF_FILE__ FAILED abort 2048") == 0);
}

TEST(open_failure_is_header_empty_block_and_failed_open_in_one_write) {
    mock_reset(0);
    RUNOPS;
    ASSERT_TRUE(sd_get_finish(&o, 77u, false, 0u, 0u, SD_GET_END_OPEN));
    ASSERT_EQ(M.emitCalls, 1);   /* one message: a single parser reads it */
    const char want[] = "#SDGET 77\r\n#10__END_OF_FILE__ FAILED open\r\n";
    ASSERT_EQ(M.outLen, sizeof(want) - 1);
    ASSERT_TRUE(memcmp(M.out, want, sizeof(want) - 1) == 0);
    parsed_t r = parse();
    ASSERT_TRUE(r.headerOk && r.blockExact);
    ASSERT_EQ(r.n, 0);
}

TEST(buffer_failure_reads_nothing_and_ends_failed_buffer) {
    mock_reset(1000);
    RUNOPS;
    uint8_t buf[16];
    ASSERT_TRUE(sd_get_run(&o, 78u, 1000, buf, 0));
    ASSERT_EQ(M.readCalls, 0);
    const char want[] = "#SDGET 78\r\n#10__END_OF_FILE__ FAILED buffer\r\n";
    ASSERT_EQ(M.outLen, sizeof(want) - 1);
    ASSERT_TRUE(memcmp(M.out, want, sizeof(want) - 1) == 0);
}

TEST(unframeable_size_fails_before_any_data) {
    uint8_t buf[16];
    mock_reset(10);
    RUNOPS;
    ASSERT_TRUE(sd_get_run(&o, 79u, -1, buf, sizeof(buf)));
    ASSERT_EQ(M.outLen, strlen("#SDGET 79\r\n#10__END_OF_FILE__ FAILED size 0\r\n"));
    ASSERT_TRUE(memcmp(M.out, "#SDGET 79\r\n#10__END_OF_FILE__ FAILED size 0\r\n",
                       M.outLen) == 0);
    ASSERT_EQ(M.readCalls, 0);
    mock_reset(10);
    RUNOPS;
    ASSERT_TRUE(sd_get_run(&o, 79u, 1000000000, buf, sizeof(buf)));
    ASSERT_EQ(M.outLen, strlen("#SDGET 79\r\n#10__END_OF_FILE__ FAILED size 0\r\n"));
    ASSERT_TRUE(memcmp(M.out, "#SDGET 79\r\n#10__END_OF_FILE__ FAILED size 0\r\n",
                       M.outLen) == 0);
    ASSERT_EQ(M.readCalls, 0);
}

TEST(padded_bytes_never_yield_ok) {
    /* the one function enforces it, whatever its caller asked for */
    mock_reset(0);
    RUNOPS;
    ASSERT_TRUE(sd_get_finish(&o, 1u, true, 100u, 50u, SD_GET_END_OK));
    /* 50 bytes of padding (finish writes no header), then the verdict */
    for (size_t i = 0; i < 50; i++) {
        if (M.out[i] != 0) { ASSERT_TRUE(M.out[i] == 0); break; }
    }
    const char *tail = (const char *) &M.out[50];
    ASSERT_TRUE(strncmp(tail, "__END_OF_FILE__ FAILED read 50\r\n", 32) == 0);
    ASSERT_EQ(M.outLen, 50 + 32);
    /* and OK is kept when exactly n real bytes were sent */
    mock_reset(0);
    RUNOPS;
    ASSERT_TRUE(sd_get_finish(&o, 1u, true, 100u, 100u, SD_GET_END_OK));
    ASSERT_EQ(M.outLen, 24);
    ASSERT_TRUE(strncmp((const char *) M.out, "__END_OF_FILE__ OK 100\r\n", 24) == 0);
    /* an OK with no header out is not an OK either */
    mock_reset(0);
    RUNOPS;
    ASSERT_TRUE(sd_get_finish(&o, 1u, false, 0u, 0u, SD_GET_END_OK));
    ASSERT_TRUE(strstr((const char *) M.out, "FAILED read 0") != NULL);
}

TEST(transport_that_stops_during_data_gets_no_end_line) {
    mock_reset(5000);
    M.emitAccept = 60;   /* header, then the first chunk is refused */
    RUNOPS;
    uint8_t buf[1024];
    ASSERT_TRUE(!sd_get_run(&o, 40u, 5000, buf, sizeof(buf)));
    ASSERT_TRUE(memmem(M.out, M.outLen, SD_GET_EOF_TOKEN, 15) == NULL);
}

TEST(transport_that_stops_during_padding_gets_no_end_line) {
    mock_reset(5000);
    M.errAt = 1024;
    /* header + 1024 real + 100 of padding, then the transport stops */
    M.emitAccept = strlen("#SDGET 41\r\n#45000") + 1024 + 100;
    RUNOPS;
    uint8_t buf[1024];
    ASSERT_TRUE(!sd_get_run(&o, 41u, 5000, buf, sizeof(buf)));
    ASSERT_TRUE(memmem(M.out, M.outLen, SD_GET_EOF_TOKEN, 15) == NULL);
}

TEST(end_line_the_transport_did_not_take_is_not_reported_as_written) {
    mock_reset(100);
    const size_t head = strlen("#SDGET 42\r\n#3100");
    M.emitAccept = head + 100 + 5;   /* five bytes of the end line, then refusal */
    RUNOPS;
    uint8_t buf[128];
    ASSERT_TRUE(!sd_get_run(&o, 42u, 100, buf, sizeof(buf)));
}

/* ---- round 4: the pending record behind the end-of-line release --------- */
TEST(a_pending_release_is_taken_exactly_once_and_only_by_its_owner) {
    sd_get_pending_t p;
    int mine = 0, other = 0;
    bool tcp = false;
    uint32_t gen = 0u;
    memset(&p, 0, sizeof p);
    /* nothing pending: no owner can take anything, NULL included */
    ASSERT_TRUE(!sd_get_pending_take(&p, &mine, &tcp, &gen));
    ASSERT_TRUE(!sd_get_pending_take(&p, NULL, &tcp, &gen));
    sd_get_pending_set(&p, &mine, true, 7u);
    /* another transport's end of line does not take it, nor disturb it */
    ASSERT_TRUE(!sd_get_pending_take(&p, &other, &tcp, &gen));
    ASSERT_TRUE(!sd_get_pending_take(&p, NULL, &tcp, &gen));
    ASSERT_TRUE(p.owner == &mine);
    /* the owner takes it, with what was recorded... */
    ASSERT_TRUE(sd_get_pending_take(&p, &mine, &tcp, &gen));
    ASSERT_TRUE(tcp);
    ASSERT_EQ(gen, 7u);
    /* ...and only once: the release fires exactly once */
    ASSERT_TRUE(!sd_get_pending_take(&p, &mine, &tcp, &gen));
    ASSERT_TRUE(p.owner == NULL);
    /* it can be set again afterwards (the next GET) */
    sd_get_pending_set(&p, &other, false, 0u);
    ASSERT_TRUE(sd_get_pending_take(&p, &other, &tcp, &gen));
    ASSERT_TRUE(!tcp);
}

int main(void) {
    RUN(a_pending_release_is_taken_exactly_once_and_only_by_its_owner);
    RUN(tag_parse_accepts_plain_decimal_including_zero);
    RUN(tag_parse_refuses_negative_malformed_and_out_of_range);
    RUN(header_framing_is_exact);
    RUN(ok_path_block_is_exact_and_end_line_is_ok);
    RUN(tag_zero_is_a_real_tag_on_the_wire);
    RUN(empty_file_is_an_empty_block_and_ok_zero);
    RUN(file_containing_the_end_token_is_still_framed_by_length);
    RUN(read_error_pads_the_block_and_ends_failed_read_k);
    RUN(eof_before_n_with_unchanged_size_is_a_short_read);
    RUN(file_shrunk_is_failed_size_k_and_the_block_is_still_n);
    RUN(file_grown_never_overruns_the_block_and_is_failed_size);
    RUN(a_read_is_never_asked_for_more_than_is_owed);
    RUN(abort_pads_and_ends_failed_abort_k);
    RUN(open_failure_is_header_empty_block_and_failed_open_in_one_write);
    RUN(buffer_failure_reads_nothing_and_ends_failed_buffer);
    RUN(unframeable_size_fails_before_any_data);
    RUN(padded_bytes_never_yield_ok);
    RUN(transport_that_stops_during_data_gets_no_end_line);
    RUN(transport_that_stops_during_padding_gets_no_end_line);
    RUN(end_line_the_transport_did_not_take_is_not_reported_as_written);
    return TEST_SUMMARY();
}
