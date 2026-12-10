/* ==========================================================================
 * test_1377_sd_header_digital_port.c -- issue #1377 (DIO half)
 *
 * WHAT IS UNDER TEST
 *
 * A protobuf SD log's header (sd_metadata) named the session's analog
 * channels (analog_in_port_enabled, #1377 part 1) but said nothing about the
 * digital port. digital_data appears on only some messages (one DIO sample per
 * batch, on the first analog message), so a reader cannot infer "this session
 * logs DIO" from the data either. The fix adds `optional bool
 * digital_port_logged = 77` to the header, set from the session's channel
 * mapping (frozen at stream start), and ENCODED EVEN WHEN FALSE: absent must
 * keep meaning "firmware older than #1377", not "no digital port".
 *
 * HOW IT IS TESTED
 *
 * The REAL encode_digital_port_logged() and the REAL NanopbSdSession typedef
 * are spliced verbatim out of NanoPB_Encoder.c / NanoPB_Encoder.h by the
 * Makefile (gen_1377_*.h) and linked against the REAL nanopb encoder/decoder
 * and the REAL generated DaqifiOutMessage.pb.c. The bytes are read back two
 * ways: a raw wire walk (no schema), which proves tag 77 is on the wire with
 * value 0 when false, and the generated decoder, which proves a schema-aware
 * reader sees has_ and the value.
 *
 * The Makefile also builds this file against a MUTATED splice (the value
 * forced to true) and requires that binary to FAIL, so the false case is
 * shown to be load-bearing on every run.
 *
 * WHAT THIS DOES NOT COVER: that the value comes from the FROZEN mapping and
 * not the live config, and that the SD header's field list carries tag 77.
 * Both are in streaming.c, which is not host-compilable; they are pinned by
 * check_1377_dio_wiring.py against the real source (with its own mutants).
 * The end-to-end check, a real SD log read back off the card, is the
 * test-suite's test_1377_sd_header_channel_mask.py, which needs the bench.
 * ========================================================================== */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "test_framework.h"

#include "libraries/nanopb/pb_encode.h"
#include "libraries/nanopb/pb_decode.h"
#include "DaqifiOutMessage.pb.h"

/* Spliced verbatim: the NanopbSdSession typedef, then the helper. */
#include "gen_1377_session.h"
#include "gen_1377_dio.h"

#define TAG_DIO 77u

/* Raw wire walk: is field `tag` present, and its varint value. Fails the
 * walk (returns false) on a malformed buffer. */
static bool wire_find(const uint8_t *p, size_t n, uint32_t tag,
                      bool *present, uint64_t *value)
{
    size_t pos = 0;
    *present = false;
    while (pos < n) {
        uint64_t key = 0, v = 0;
        unsigned shift = 0;
        for (;;) {
            if (pos >= n || shift > 63) return false;
            uint8_t b = p[pos++];
            key |= (uint64_t)(b & 0x7F) << shift;
            if (!(b & 0x80)) break;
            shift += 7;
        }
        uint32_t wt = (uint32_t)(key & 7u), t = (uint32_t)(key >> 3);
        if (wt == 0) {
            shift = 0;
            for (;;) {
                if (pos >= n || shift > 63) return false;
                uint8_t b = p[pos++];
                v |= (uint64_t)(b & 0x7F) << shift;
                if (!(b & 0x80)) break;
                shift += 7;
            }
        } else if (wt == 2) {
            uint64_t len = 0;
            shift = 0;
            for (;;) {
                if (pos >= n || shift > 63) return false;
                uint8_t b = p[pos++];
                len |= (uint64_t)(b & 0x7F) << shift;
                if (!(b & 0x80)) break;
                shift += 7;
            }
            if (len > n - pos) return false;
            pos += (size_t)len;
            v = len;
        } else if (wt == 5) {
            if (n - pos < 4) return false;
            pos += 4;
        } else if (wt == 1) {
            if (n - pos < 8) return false;
            pos += 8;
        } else {
            return false;
        }
        if (t == tag) {
            *present = true;
            *value = v;
        }
    }
    return true;
}

/* Encode a header-shaped message through the real helper, then decode it.
 * `other` adds a neighbouring field so the walk is not over a lone field. */
static size_t encode(const NanopbSdSession *s, bool other, uint8_t *buf,
                     size_t cap)
{
    DaqifiOutMessage m = DaqifiOutMessage_init_default;
    if (other) {
        m.timestamp_freq = 80000000u;
        m.device_sn = 0x0123456789ABCDEFull;
    }
    encode_digital_port_logged(&m, s);
    pb_ostream_t os = pb_ostream_from_buffer(buf, cap);
    if (!pb_encode(&os, DaqifiOutMessage_fields, &m)) return 0;
    return os.bytes_written;
}

static bool decode(const uint8_t *buf, size_t n, DaqifiOutMessage *out)
{
    *out = (DaqifiOutMessage)DaqifiOutMessage_init_default;
    pb_istream_t is = pb_istream_from_buffer(buf, n);
    return pb_decode(&is, DaqifiOutMessage_fields, out);
}

/* Asserts the header carries tag 77 with `dio`, on the wire and decoded. */
static void check_logged(bool dio, bool other)
{
    uint8_t buf[256];
    NanopbSdSession s;
    memset(&s, 0, sizeof s);
    s.ainEnabledMask = 0x0021u;
    s.digitalPortLogged = dio;
    size_t n = encode(&s, other, buf, sizeof buf);
    ASSERT_TRUE(n > 0);

    bool present = false;
    uint64_t v = 99;
    ASSERT_TRUE(wire_find(buf, n, TAG_DIO, &present, &v));
    ASSERT_TRUE(present);                       /* false is encoded too */
    ASSERT_EQ(v, dio ? 1u : 0u);

    DaqifiOutMessage d;
    ASSERT_TRUE(decode(buf, n, &d));
    ASSERT_TRUE(d.has_digital_port_logged);
    ASSERT_EQ(d.digital_port_logged, dio);
    if (other) {
        ASSERT_EQ(d.timestamp_freq, 80000000u);
        ASSERT_TRUE(d.device_sn == 0x0123456789ABCDEFull);
    }
}

TEST(dio_on_is_encoded_true)            { check_logged(true, false); }
TEST(dio_off_is_encoded_false_not_absent) { check_logged(false, false); }
TEST(dio_on_beside_other_header_fields)  { check_logged(true, true); }
TEST(dio_off_beside_other_header_fields) { check_logged(false, true); }

/* No session (every encode but the SD header): the field stays absent. */
TEST(no_session_leaves_tag_77_absent)
{
    uint8_t buf[256];
    size_t n = encode(NULL, true, buf, sizeof buf);
    ASSERT_TRUE(n > 0);
    bool present = true;
    uint64_t v = 0;
    ASSERT_TRUE(wire_find(buf, n, TAG_DIO, &present, &v));
    ASSERT_FALSE(present);
    DaqifiOutMessage d;
    ASSERT_TRUE(decode(buf, n, &d));
    ASSERT_FALSE(d.has_digital_port_logged);
}

/* The generated schema really is proto3 `optional` (has_ + presence) at tag
 * 77: regenerated from a proto without `optional`, a false value would vanish
 * from the wire however the helper sets it. */
TEST(schema_is_optional_bool_at_77)
{
    ASSERT_EQ(DaqifiOutMessage_digital_port_logged_tag, TAG_DIO);
    DaqifiOutMessage m = DaqifiOutMessage_init_default;
    ASSERT_FALSE(m.has_digital_port_logged);
    ASSERT_FALSE(m.digital_port_logged);
}

int main(void)
{
    printf("#1377 SD header digital_port_logged (tag 77)\n");
    RUN(schema_is_optional_bool_at_77);
    RUN(dio_on_is_encoded_true);
    RUN(dio_off_is_encoded_false_not_absent);
    RUN(dio_on_beside_other_header_fields);
    RUN(dio_off_beside_other_header_fields);
    RUN(no_session_leaves_tag_77_absent);
    return TEST_SUMMARY();
}
