/* ==========================================================================
 * test_btl_reset_vector_last.c -- the bootloader programs the application's
 * reset quad-word LAST.
 *
 * WHAT IS UNDER TEST
 *
 * The bootloader decides whether there is an application from one word:
 * app.c enters the application unless *(uint32_t *)APP_RESET_ADDRESS reads
 * 0xFFFFFFFF. nvm.c used to program every record as it arrived, and in an
 * XC32 image the record covering APP_RESET_ADDRESS is the first data record,
 * so an update cut off after that record left a board that booted into a
 * mostly blank application.
 *
 * nvm.c now captures the quad-word at APP_RESET_ADDRESS (16 bytes) instead of
 * programming it, and programs it as ONE quad-word operation, read back, when
 * the END_OF_FILE record arrives, and at no other time: not on JMP_TO_APP,
 * which a host can send to a board whose previous load was cut off (the flush
 * is static in nvm.c, so datastream.c cannot call it), and not on READ_CRC,
 * which reads the captured bytes instead (APP_ReadFlashCrc).
 *
 * HOW
 *
 * The REAL nvm.c is compiled on the host (test_btl_rvl_nvm_uut.c) against
 * stub PLIB headers whose operations act on a fake flash array and are
 * logged. Records are fed to the real APP_ProgramHexRecord as the binary
 * records datastream.c hands it. The Makefile also builds mutants of
 * nvm.c (see btl_rvl_mutants.sh) and requires this test to FAIL against each.
 * ========================================================================== */
#include <stdio.h>
#include <string.h>

#include "test_framework.h"
#include "test_btl_rvl_uut.h"

/* ---- binary Intel-hex records, as datastream.c passes them ------------- */

static int put_record(uint8_t *out, uint8_t type, uint16_t addr,
                      const uint8_t *data, int n)
{
    uint8_t sum = 0;
    out[0] = (uint8_t)n;
    out[1] = (uint8_t)(addr >> 8);
    out[2] = (uint8_t)addr;
    out[3] = type;
    for (int i = 0; i < n; i++)
    {
        out[4 + i] = data[i];
    }
    for (int i = 0; i < 4 + n; i++)
    {
        sum = (uint8_t)(sum + out[i]);
    }
    out[4 + n] = (uint8_t)(0u - sum);
    return 5 + n;
}

/* Extended linear address record for the upper 16 bits of `pa`. */
static int put_ela(uint8_t *out, uint32_t pa)
{
    const uint8_t hi[2] = { (uint8_t)(pa >> 24), (uint8_t)(pa >> 16) };
    return put_record(out, 4, 0, hi, 2);
}

static int put_eof(uint8_t *out)
{
    return put_record(out, 1, 0, NULL, 0);
}

/* `n` bytes of a distinct pattern for the record at offset `off`. */
static void pattern(uint8_t *data, uint32_t off, int n)
{
    for (int i = 0; i < n; i++)
    {
        data[i] = (uint8_t)(0x30u + off + (uint32_t)i);
    }
}

static uint32_t le32(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

/* Erase, then send one ELA record and one data record of `n` bytes at
 * offset `off` from APP_RESET_ADDRESS, in one call. */
static int send_data(uint32_t off, int n, uint8_t *dataOut)
{
    uint8_t buf[128];
    uint8_t data[64];
    int len = put_ela(buf, rvl_RESET_PA);
    pattern(data, off, n);
    if (dataOut)
    {
        memcpy(dataOut, data, (size_t)n);
    }
    len += put_record(buf + len, 0, (uint16_t)((rvl_RESET_PA + off) & 0xFFFFu), data, n);
    return rvl_Program(buf, len);
}

static int send_eof(void)
{
    uint8_t buf[8];
    return rvl_Program(buf, put_eof(buf));
}

static void fresh_load(void)
{
    rvl_Reset();
    rvl_Erase();
}

/* Program operations that touched the reset quad-word, from log index `from`. */
static int reset_quad_ops(int from)
{
    int n = 0;
    for (int i = from; i < rvl_OpCount(); i++)
    {
        const int op = rvl_OpCode(i);
        if ((op == rvl_OP_WORD || op == rvl_OP_QUAD) &&
            rvl_OpPa(i) >= rvl_RESET_PA && rvl_OpPa(i) < rvl_RESET_PA + 16u)
        {
            n++;
        }
    }
    return n;
}

static bool reset_quad_blank(void)
{
    for (uint32_t i = 0; i < 4u; i++)
    {
        if (rvl_Word(rvl_RESET_PA + 4u * i) != 0xFFFFFFFFu)
        {
            return false;
        }
    }
    return true;
}

/* ---- tests -------------------------------------------------------------- */

TEST(erase_blanks_the_reset_word)
{
    fresh_load();
    ASSERT_TRUE(rvl_RESET_PA == rvl_FLASH_PA);
    ASSERT_EQ(rvl_OpCount(), 1);
    ASSERT_EQ(rvl_OpCode(0), rvl_OP_LOWER_ERASE);
    ASSERT_TRUE(reset_quad_blank());
}

TEST(reset_quad_is_programmed_only_at_eof)
{
    uint8_t first[16];
    uint8_t second[16];
    fresh_load();

    ASSERT_EQ(send_data(0x00, 16, first), rvl_HEX_NORMAL);
    ASSERT_EQ(send_data(0x10, 16, second), rvl_HEX_NORMAL);

    /* Truncated here: the board must still read as "no application". */
    ASSERT_TRUE(reset_quad_blank());
    ASSERT_EQ(reset_quad_ops(0), 0);
    /* The rest of the image is still programmed as it arrives. */
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x10u), le32(second));

    const int before = rvl_OpCount();
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_OpCount(), before + 1);
    ASSERT_EQ(rvl_OpCode(before), rvl_OP_QUAD);
    ASSERT_TRUE(rvl_OpPa(before) == rvl_RESET_PA);
    for (uint32_t i = 0; i < 4u; i++)
    {
        ASSERT_EQ(rvl_Word(rvl_RESET_PA + 4u * i), le32(first + 4u * i));
    }
}

TEST(eof_in_the_same_frame_as_data_flushes_after_the_data)
{
    uint8_t buf[160];
    uint8_t d0[16];
    uint8_t d1[16];
    fresh_load();
    pattern(d0, 0x00, 16);
    pattern(d1, 0x10, 16);
    int len = put_ela(buf, rvl_RESET_PA);
    len += put_record(buf + len, 0, (uint16_t)(rvl_RESET_PA & 0xFFFFu), d0, 16);
    len += put_record(buf + len, 0, (uint16_t)((rvl_RESET_PA + 0x10u) & 0xFFFFu), d1, 16);
    len += put_eof(buf + len);

    ASSERT_EQ(rvl_Program(buf, len), rvl_HEX_NORMAL);
    const int last = rvl_OpCount() - 1;
    ASSERT_EQ(rvl_OpCode(last), rvl_OP_QUAD);
    ASSERT_TRUE(rvl_OpPa(last) == rvl_RESET_PA);
    ASSERT_EQ(reset_quad_ops(0), 1);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA), le32(d0));
}

TEST(a_record_straddling_the_quad_is_split_at_its_boundary)
{
    uint8_t d[32];
    fresh_load();
    ASSERT_EQ(send_data(0x00, 32, d), rvl_HEX_NORMAL);
    /* First 16 bytes captured, second 16 programmed now. */
    ASSERT_TRUE(reset_quad_blank());
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x10u), le32(d + 16));
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x1Cu), le32(d + 28));
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(reset_quad_ops(0), 1);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x0Cu), le32(d + 12));
}

TEST(word_chunks_inside_the_quad_merge_into_one_operation)
{
    uint8_t a[8];
    uint8_t b[24];
    fresh_load();
    /* 8 bytes at +0 (word path: shorter than 16), then 24 bytes at +8: two
     * words captured at +8 and +C, then a quad-aligned 16 at +0x10. */
    ASSERT_EQ(send_data(0x00, 8, a), rvl_HEX_NORMAL);
    ASSERT_EQ(send_data(0x08, 24, b), rvl_HEX_NORMAL);
    ASSERT_TRUE(reset_quad_blank());
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x10u), le32(b + 8));
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(reset_quad_ops(0), 1);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x0u), le32(a));
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x4u), le32(a + 4));
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x8u), le32(b));
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0xCu), le32(b + 4));
}

TEST(the_capture_window_is_exactly_sixteen_bytes)
{
    uint8_t in[4];
    uint8_t out[4];
    fresh_load();
    ASSERT_EQ(send_data(0x0C, 4, in), rvl_HEX_NORMAL);     /* last word inside */
    ASSERT_EQ(send_data(0x10, 4, out), rvl_HEX_NORMAL);    /* first word outside */
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x0Cu), 0xFFFFFFFFu);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x10u), le32(out));
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x0Cu), le32(in));
    /* Words of the quad no record covered stay erased. */
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 0x00u), 0xFFFFFFFFu);
}

TEST(a_short_record_is_padded_as_the_word_path_pads_it)
{
    uint8_t d[2];
    fresh_load();
    ASSERT_EQ(send_data(0x00, 2, d), rvl_HEX_NORMAL);
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA), 0xFFFF0000u | (uint32_t)d[0] | ((uint32_t)d[1] << 8));
}

TEST(a_resent_reset_record_is_idempotent)
{
    uint8_t d[16];
    fresh_load();
    ASSERT_EQ(send_data(0x00, 16, d), rvl_HEX_NORMAL);
    ASSERT_EQ(send_data(0x00, 16, d), rvl_HEX_NORMAL);     /* host retry */
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(reset_quad_ops(0), 1);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 4u), le32(d + 4));
}

TEST(erase_forgets_a_capture_from_an_abandoned_load)
{
    fresh_load();
    ASSERT_EQ(send_data(0x00, 16, NULL), rvl_HEX_NORMAL);
    /* The load is abandoned; the next one starts with ERASE_FLASH and this
     * time sends no record at the reset address before its EOF. */
    rvl_Erase();
    const int from = rvl_OpCount();
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(reset_quad_ops(from), 0);
    ASSERT_TRUE(reset_quad_blank());
}

TEST(eof_with_nothing_captured_programs_nothing)
{
    fresh_load();
    const int from = rvl_OpCount();
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_OpCount(), from);
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_OpCount(), from);
}

/* A load cut off before EOF -- a host that crashed, with the board still
 * powered -- leaves the reset quad-word erased however much of the image
 * arrived, and READ_CRC does not change that. Only EOF programs it, once. */
TEST(a_load_without_eof_leaves_the_reset_word_erased)
{
    uint8_t d[32];
    fresh_load();
    ASSERT_EQ(send_data(0x00, 32, d), rvl_HEX_NORMAL);
    ASSERT_EQ(send_data(0x20, 32, NULL), rvl_HEX_NORMAL);
    (void)rvl_ReadCrc(rvl_RESET_PA | 0x80000000u, 64u);
    ASSERT_EQ(reset_quad_ops(0), 0);
    ASSERT_TRUE(reset_quad_blank());
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA), le32(d));
    ASSERT_EQ(reset_quad_ops(0), 1);
}

TEST(a_failed_flush_is_reported_and_clears_the_controller)
{
    fresh_load();
    ASSERT_EQ(send_data(0x00, 16, NULL), rvl_HEX_NORMAL);
    rvl_FailNextProgramAt(rvl_RESET_PA);
    const int from = rvl_OpCount();
    ASSERT_EQ(send_eof(), rvl_HEX_PGM_ERROR);
    ASSERT_EQ(rvl_OpCount(), from + 2);
    ASSERT_EQ(rvl_OpCode(from), rvl_OP_QUAD);
    ASSERT_EQ(rvl_OpCode(from + 1), rvl_OP_NONE);
    ASSERT_TRUE(reset_quad_blank());
}

/* The host re-sends a frame it got no ACK for. After a failed flush that must
 * NOT turn into an ACK: the reset quad-word never landed, and a host that does
 * not verify would report a finished update for a board that stays in the
 * bootloader. The failure stands until ERASE_FLASH starts a new load. */
TEST(a_failed_flush_stays_failed_until_erase)
{
    uint8_t d[16];
    fresh_load();
    ASSERT_EQ(send_data(0x00, 16, d), rvl_HEX_NORMAL);
    rvl_FailNextProgramAt(rvl_RESET_PA);
    ASSERT_EQ(send_eof(), rvl_HEX_PGM_ERROR);
    const int from = rvl_OpCount();
    ASSERT_EQ(send_eof(), rvl_HEX_PGM_ERROR);              /* re-sent EOF */
    ASSERT_EQ(send_data(0x00, 16, NULL), rvl_HEX_NORMAL);   /* re-sent record */
    ASSERT_EQ(send_eof(), rvl_HEX_PGM_ERROR);
    ASSERT_EQ(rvl_OpCount(), from);                         /* flash untouched */

    /* A new load recovers. */
    rvl_Erase();
    ASSERT_EQ(send_data(0x00, 16, d), rvl_HEX_NORMAL);
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA), le32(d));
}

/* One PROGRAM_FLASH frame: ELA, `n` bytes at offset `off`, then EOF. */
static int send_data_and_eof(uint32_t off, int n, uint8_t *dataOut)
{
    uint8_t buf[128];
    uint8_t data[64];
    int len = put_ela(buf, rvl_RESET_PA);
    pattern(data, off, n);
    if (dataOut)
    {
        memcpy(dataOut, data, (size_t)n);
    }
    len += put_record(buf + len, 0, (uint16_t)((rvl_RESET_PA + off) & 0xFFFFu), data, n);
    len += put_eof(buf + len);
    return rvl_Program(buf, len);
}

/* The host lost the ACK of the image's final frame and re-sends it. The
 * frame holds only PART of the reset quad-word; the rest came earlier. The
 * re-send must be ACKed and program nothing. */
TEST(a_retried_final_frame_after_success_is_acked)
{
    const int splits[][2] = { { 8, 8 }, { 12, 4 } };
    for (unsigned c = 0; c < sizeof(splits) / sizeof(splits[0]); c++)
    {
        uint8_t head[16];
        uint8_t tail[16];
        fresh_load();
        ASSERT_EQ(send_data(0x00, splits[c][0], head), rvl_HEX_NORMAL);
        ASSERT_EQ(send_data_and_eof((uint32_t)splits[c][0], splits[c][1], tail), rvl_HEX_NORMAL);
        const int from = rvl_OpCount();
        ASSERT_EQ(send_data_and_eof((uint32_t)splits[c][0], splits[c][1], NULL), rvl_HEX_NORMAL);
        ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
        ASSERT_EQ(rvl_OpCount(), from);
        ASSERT_EQ(rvl_Word(rvl_RESET_PA), le32(head));
        ASSERT_EQ(rvl_Word(rvl_RESET_PA + 12u), le32(tail + splits[c][1] - 4));
    }
}

/* After a successful flush, a record that would CHANGE the reset quad-word
 * cannot be programmed without an erase: the next EOF fails, not ACKs. */
TEST(a_conflicting_record_after_success_fails_the_next_eof)
{
    uint8_t other[16];
    fresh_load();
    ASSERT_EQ(send_data(0x00, 16, NULL), rvl_HEX_NORMAL);
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    const int from = rvl_OpCount();
    uint8_t buf[64];
    memset(other, 0x00, sizeof(other));
    int len = put_ela(buf, rvl_RESET_PA);
    len += put_record(buf + len, 0, (uint16_t)(rvl_RESET_PA & 0xFFFFu), other, 16);
    ASSERT_EQ(rvl_Program(buf, len), rvl_HEX_NORMAL);
    ASSERT_EQ(send_eof(), rvl_HEX_PGM_ERROR);
    ASSERT_EQ(rvl_OpCount(), from);                             /* nothing programmed */
    ASSERT_EQ(send_eof(), rvl_HEX_PGM_ERROR);                   /* and it stays failed */
}

TEST(a_flush_that_does_not_read_back_is_reported)
{
    fresh_load();
    ASSERT_EQ(send_data(0x00, 16, NULL), rvl_HEX_NORMAL);
    rvl_DropNextProgramAt(rvl_RESET_PA);
    ASSERT_EQ(send_eof(), rvl_HEX_PGM_ERROR);
    ASSERT_TRUE(reset_quad_blank());
    ASSERT_EQ(send_eof(), rvl_HEX_PGM_ERROR);              /* sticky here too */
}

/* ---- READ_CRC (APP_ReadFlashCrc) ----------------------------------------- */

#define RESET_KVA0 (rvl_RESET_PA | 0x80000000u)     /* as hosts send it */

/* `n` bytes of fake flash from physical address `pa`, as READ_CRC reads them. */
static void flash_bytes(uint32_t pa, uint8_t *out, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
    {
        const uint32_t w = rvl_Word((pa + i) & ~3u);
        out[i] = (uint8_t)(w >> (8u * ((pa + i) & 3u)));
    }
}

/* Before EOF, READ_CRC reads the captured bytes in place of the unprogrammed
 * quad-word, and programs nothing. (Audit round 4: a host verifying before EOF
 * read erased flash.) */
TEST(a_read_crc_during_a_load_covers_the_captured_quad_and_programs_nothing)
{
    uint8_t d[16];
    fresh_load();
    ASSERT_EQ(send_data(0x00, 16, d), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_ReadCrc(RESET_KVA0, 16), rvl_Crc(d, 16));
    ASSERT_EQ(rvl_ReadCrc(RESET_KVA0 | 0x20000000u, 16), rvl_Crc(d, 16));   /* KSEG1 */
    ASSERT_EQ(reset_quad_ops(0), 0);
    ASSERT_TRUE(reset_quad_blank());
    /* EOF still programs it, once. */
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    ASSERT_EQ(reset_quad_ops(0), 1);
    ASSERT_EQ(rvl_ReadCrc(RESET_KVA0, 16), rvl_Crc(d, 16));
}

/* Audit round 5: verifying the first half of the quad-word before the second
 * half has arrived must not seal it. The second half still lands at EOF. */
TEST(a_read_crc_of_part_of_the_quad_does_not_seal_the_rest)
{
    uint8_t lo[8], hi[8], all[16];
    fresh_load();
    ASSERT_EQ(send_data(0x00, 8, lo), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_ReadCrc(RESET_KVA0, 8), rvl_Crc(lo, 8));
    ASSERT_EQ(send_data(0x08, 8, hi), rvl_HEX_NORMAL);
    ASSERT_EQ(rvl_ReadCrc(RESET_KVA0 + 8u, 8), rvl_Crc(hi, 8));
    ASSERT_EQ(send_eof(), rvl_HEX_NORMAL);
    memcpy(all, lo, 8);
    memcpy(all + 8, hi, 8);
    ASSERT_EQ(rvl_Word(rvl_RESET_PA), le32(all));
    ASSERT_EQ(rvl_Word(rvl_RESET_PA + 12u), le32(all + 12));
    ASSERT_EQ(reset_quad_ops(0), 1);
}

/* A range that starts inside the quad-word, ends inside it, or runs past it
 * takes exactly the captured bytes it covers and flash for the rest. */
TEST(a_read_crc_splices_exactly_the_covered_captured_bytes)
{
    uint8_t d[32], img[48];
    fresh_load();
    ASSERT_EQ(send_data(0x00, 32, d), rvl_HEX_NORMAL);  /* 16 captured, 16 programmed */
    ASSERT_TRUE(reset_quad_blank());
    flash_bytes(rvl_RESET_PA, img, sizeof(img));
    memcpy(img, d, 16);                                 /* the image as it will be */
    const struct { uint32_t off; uint32_t len; } cases[] = {
        { 0, 48 }, { 0, 16 }, { 0, 1 }, { 4, 8 }, { 4, 20 }, { 15, 1 }, { 15, 2 },
        { 16, 4 }, { 17, 31 }, { 3, 0 },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        ASSERT_EQ(rvl_ReadCrc(RESET_KVA0 + cases[i].off, cases[i].len),
                  rvl_Crc(img + cases[i].off, cases[i].len));
    }
    ASSERT_EQ(reset_quad_ops(0), 0);
}

/* Once the quad-word is programmed or has failed, READ_CRC reads flash as it
 * is: a failed program reaches the host as a CRC mismatch. */
TEST(a_read_crc_after_the_flush_reads_flash_as_it_is)
{
    uint8_t d[16], blank[16];
    memset(blank, 0xFF, sizeof(blank));

    fresh_load();                                       /* nothing captured */
    ASSERT_EQ(rvl_ReadCrc(RESET_KVA0, 16), rvl_Crc(blank, 16));

    fresh_load();
    ASSERT_EQ(send_data(0x00, 16, d), rvl_HEX_NORMAL);
    rvl_FailNextProgramAt(rvl_RESET_PA);
    ASSERT_EQ(send_eof(), rvl_HEX_PGM_ERROR);
    ASSERT_EQ(rvl_ReadCrc(RESET_KVA0, 16), rvl_Crc(blank, 16));
    ASSERT_TRUE(rvl_ReadCrc(RESET_KVA0, 16) != rvl_Crc(d, 16));
}

int main(void)
{
    printf("bootloader: the application reset quad-word is programmed last\n");
    RUN(erase_blanks_the_reset_word);
    RUN(reset_quad_is_programmed_only_at_eof);
    RUN(eof_in_the_same_frame_as_data_flushes_after_the_data);
    RUN(a_record_straddling_the_quad_is_split_at_its_boundary);
    RUN(word_chunks_inside_the_quad_merge_into_one_operation);
    RUN(the_capture_window_is_exactly_sixteen_bytes);
    RUN(a_short_record_is_padded_as_the_word_path_pads_it);
    RUN(a_resent_reset_record_is_idempotent);
    RUN(erase_forgets_a_capture_from_an_abandoned_load);
    RUN(eof_with_nothing_captured_programs_nothing);
    RUN(a_load_without_eof_leaves_the_reset_word_erased);
    RUN(a_failed_flush_is_reported_and_clears_the_controller);
    RUN(a_failed_flush_stays_failed_until_erase);
    RUN(a_retried_final_frame_after_success_is_acked);
    RUN(a_conflicting_record_after_success_fails_the_next_eof);
    RUN(a_flush_that_does_not_read_back_is_reported);
    RUN(a_read_crc_during_a_load_covers_the_captured_quad_and_programs_nothing);
    RUN(a_read_crc_of_part_of_the_quad_does_not_seal_the_rest);
    RUN(a_read_crc_splices_exactly_the_covered_captured_bytes);
    RUN(a_read_crc_after_the_flush_reads_flash_as_it_is);
    return test_summary();
}
