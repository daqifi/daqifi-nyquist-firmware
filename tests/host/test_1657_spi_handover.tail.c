/* ---- end of the real code ---- */

#define SD   0x101U
#define WINC 0x102U

static DRV_SPI_OBJ gObj;

static void reset(void)
{
    memset(&gObj, 0, sizeof gObj);
    memset(gClients, 0, sizeof gClients);
    gClients[0].clientHandle = SD;
    gClients[1].clientHandle = WINC;
    gObj.lastClientHandle = (DRV_HANDLE)-1;   /* DRV_HANDLE_INVALID */
    gObj.lastTxByte = 0xFFU;
}

/* One transfer starts: the note, then the driver's own bookkeeping. */
static void start_cs(DRV_HANDLE who, const uint8_t* tx, size_t ntx, size_t nrx,
                     bool noCs)
{
    DRV_SPI_TRANSFER_OBJ t = { who, (void*)tx, ntx, nrx, noCs };
    lDRV_SPI_HandoverNote(&gObj, lDRV_SPI_DriverHandleValidate(who), &t);
    gObj.lastClientHandle = who;
}

static void start(DRV_HANDLE who, const uint8_t* tx, size_t ntx, size_t nrx)
{
    start_cs(who, tx, ntx, nrx, false);
}

static bool get(bool* other, uint8_t* last)
{
    return DRV_SPI_HandoverGet(SD, other, last);
}

TEST(nothing_is_recorded_without_an_arm)
{
    static const uint8_t w[] = { 0x10, 0x20 };
    bool o = true; uint8_t l = 0x55U;
    reset();
    start(WINC, w, 2U, 0U);
    start(SD, w, 2U, 0U);
    ASSERT_FALSE(get(&o, &l));
    ASSERT_EQ(o, true);          /* untouched */
    ASSERT_EQ(l, 0x55U);
}

TEST(an_armed_poll_after_a_winc_write_ending_low)
{
    static const uint8_t w[] = { 0x7F, 0x02 };   /* ends in a 0 bit */
    static const uint8_t cmd[] = { 0x4A, 0, 0, 0, 0, 0x1B };
    bool o = false; uint8_t l = 0U;
    reset();
    start(SD, cmd, 6U, 0U);
    start(WINC, w, 2U, 0U);
    DRV_SPI_HandoverArm(SD);
    ASSERT_FALSE(get(&o, &l));   /* armed, nothing started yet */
    start(SD, cmd, 6U, 0U);
    ASSERT_TRUE(get(&o, &l));
    ASSERT_EQ(o, true);
    ASSERT_EQ(l, 0x02U);
}

TEST(a_read_leaves_the_dummy_byte)
{
    static const uint8_t cmd[] = { 0x4A, 0, 0, 0, 0, 0x1B };
    bool o = true; uint8_t l = 0U;
    reset();
    start(WINC, NULL, 0U, 4U);          /* receive only: 0xFF clocked out */
    DRV_SPI_HandoverArm(SD);
    start(SD, cmd, 6U, 0U);
    ASSERT_TRUE(get(&o, &l));
    ASSERT_EQ(l, 0xFFU);
}

TEST(a_short_transmit_buffer_ends_in_the_dummy_byte)
{
    static const uint8_t w[] = { 0x00 };
    static const uint8_t cmd[] = { 0x4A };
    bool o = true; uint8_t l = 0U;
    reset();
    start(WINC, w, 1U, 4U);             /* 1 byte out, then 3 dummy bytes */
    DRV_SPI_HandoverArm(SD);
    start(SD, cmd, 1U, 0U);
    ASSERT_TRUE(get(&o, &l));
    ASSERT_EQ(l, 0xFFU);
    reset();
    {
        static const uint8_t w4[] = { 0xFF, 0xFF, 0xFF, 0x00 };
        start(WINC, w4, 4U, 4U);        /* equal lengths: its own last byte */
    }
    DRV_SPI_HandoverArm(SD);
    start(SD, cmd, 1U, 0U);
    ASSERT_TRUE(get(&o, &l));
    ASSERT_EQ(l, 0x00U);
}

TEST(following_itself_is_not_another_client)
{
    static const uint8_t a[] = { 0x01 };
    static const uint8_t c[] = { 0x4A };
    bool o = true; uint8_t l = 0U;
    reset();
    start(WINC, a, 1U, 0U);
    start(SD, a, 1U, 0U);
    DRV_SPI_HandoverArm(SD);
    start(SD, c, 1U, 0U);
    ASSERT_TRUE(get(&o, &l));
    ASSERT_EQ(o, false);
    ASSERT_EQ(l, 0x01U);
}

TEST(the_record_is_taken_once_and_a_new_arm_drops_it)
{
    static const uint8_t lo[] = { 0x00 };
    static const uint8_t hi[] = { 0xFF };
    bool o = false; uint8_t l = 0U;
    reset();
    start(WINC, lo, 1U, 0U);
    DRV_SPI_HandoverArm(SD);
    start(SD, hi, 1U, 0U);
    start(WINC, hi, 1U, 0U);
    start(SD, hi, 1U, 0U);              /* not armed any more: no re-record */
    ASSERT_TRUE(get(&o, &l));
    ASSERT_EQ(o, true);
    ASSERT_EQ(l, 0x00U);
    DRV_SPI_HandoverArm(SD);            /* the old record is gone at once */
    ASSERT_FALSE(get(&o, &l));
    start(SD, lo, 1U, 0U);
    ASSERT_TRUE(get(&o, &l));
    ASSERT_EQ(o, false);
    ASSERT_EQ(l, 0xFFU);
}

TEST(the_first_transfer_ever_follows_an_unknown_other_client)
{
    static const uint8_t c[] = { 0x4A };
    bool o = false; uint8_t l = 0U;
    reset();
    DRV_SPI_HandoverArm(SD);
    start(SD, c, 1U, 0U);
    ASSERT_TRUE(get(&o, &l));
    ASSERT_EQ(o, true);
    ASSERT_EQ(l, 0xFFU);
}

TEST(bad_handles_and_null_outputs_are_refused)
{
    bool o; uint8_t l;
    reset();
    DRV_SPI_HandoverArm((DRV_HANDLE)0x999U);   /* must not crash */
    ASSERT_FALSE(DRV_SPI_HandoverGet((DRV_HANDLE)0x999U, &o, &l));
    DRV_SPI_HandoverArm(SD);
    {
        static const uint8_t c[] = { 0x4A };
        start(SD, c, 1U, 0U);
    }
    ASSERT_FALSE(DRV_SPI_HandoverGet(SD, NULL, &l));
    ASSERT_FALSE(DRV_SPI_HandoverGet(SD, &o, NULL));
    ASSERT_TRUE(DRV_SPI_HandoverGet(SD, &o, &l));
}

/* The CS-release clock (queued without chip select) is not the armed command:
 * it leaves the capture for the command, and still sets what that follows. */
TEST(a_transfer_without_chip_select_does_not_take_the_capture)
{
    static const uint8_t ones[] = { 0xFF, 0xFF };
    static const uint8_t lo[] = { 0x00 };
    static const uint8_t cmd[] = { 0x4A };
    bool o = true; uint8_t l = 0U;
    reset();
    start(WINC, lo, 1U, 0U);
    DRV_SPI_HandoverArm(SD);
    start_cs(SD, ones, 2U, 0U, true);   /* the release clock: no capture */
    ASSERT_FALSE(get(&o, &l));
    start(SD, cmd, 1U, 0U);             /* the command takes it */
    ASSERT_TRUE(get(&o, &l));
    ASSERT_EQ(o, false);                /* it follows the clock, the SD's own */
    ASSERT_EQ(l, 0xFFU);
}

int main(void)
{
    RUN(nothing_is_recorded_without_an_arm);
    RUN(an_armed_poll_after_a_winc_write_ending_low);
    RUN(a_read_leaves_the_dummy_byte);
    RUN(a_short_transmit_buffer_ends_in_the_dummy_byte);
    RUN(following_itself_is_not_another_client);
    RUN(the_record_is_taken_once_and_a_new_arm_drops_it);
    RUN(the_first_transfer_ever_follows_an_unknown_other_client);
    RUN(bad_handles_and_null_outputs_are_refused);
    RUN(a_transfer_without_chip_select_does_not_take_the_capture);
    return TEST_SUMMARY();
}
