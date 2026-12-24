/* ---- end of the real code ---- */

/* The smallest WiFi write ring a configuration can produce: STREAMING_WIFI_MIN
 * in Util/StreamingBufferPool.h. A TCP write is all or nothing, so a reply
 * longer than this cannot be sent at all on such a ring (audit on #1687). */
#define SMALLEST_WIFI_RING 1400U

static void ask(SCPI_OptionalParam opt, int32_t value)
{
    gOpt = opt; gOptValue = value;
    gReplies = 0; gErrors = 0; gLogE = 0; gReply[0] = '\0'; gRefused = REFUSE_NONE;
}

TEST(default_reply_worst_case_is_exactly_its_budget)
{
    scpi_t ctx = { 0 };
    ask(SCPI_OPT_ABSENT, 0);
    ASSERT_EQ(SCPI_DiagSpiBusStatsGet(&ctx), SCPI_RES_OK);
    ASSERT_EQ(gReplies, 1);
    ASSERT_EQ(gErrors, 0);
    ASSERT_EQ(gLogE, 0);
    ASSERT_EQ(gTaken, 0);
    ASSERT_EQ(strlen(gReply) + 1U, (size_t)SPIBUS_STATS_MAX_LEN);
    ASSERT_TRUE(SPIBUS_STATS_MAX_LEN <= SPIBUS_STATS_SNAP_OFFSET);
}

TEST(default_reply_still_ends_with_the_five_abort_counters)
{
    /* #1657 added nothing to the default reply: it ends where it did. */
    const char* want = ",SdAbortDrains=4294967295,SdAbortDrainTimeouts=4294967295,"
                       "SdAbortDequeued=4294967295,SdAbortRefused=4294967295,"
                       "SdAbortLateLandings=4294967295";
    scpi_t ctx = { 0 };
    ask(SCPI_OPT_ABSENT, 0);
    ASSERT_EQ(SCPI_DiagSpiBusStatsGet(&ctx), SCPI_RES_OK);
    const size_t n = strlen(gReply), w = strlen(want);
    ASSERT_TRUE(n > w);
    ASSERT_TRUE(strcmp(gReply + n - w, want) == 0);
    ASSERT_TRUE(strstr(gReply, "SdDet") == NULL);
}

TEST(an_explicit_0_is_the_default_reply)
{
    scpi_t ctx = { 0 };
    ask(SCPI_OPT_PRESENT, 0);
    ASSERT_EQ(SCPI_DiagSpiBusStatsGet(&ctx), SCPI_RES_OK);
    ASSERT_EQ(gReplies, 1);
    ASSERT_EQ(strlen(gReply) + 1U, (size_t)SPIBUS_STATS_MAX_LEN);
}

TEST(view_1_is_the_1657_block_alone_at_exactly_its_budget)
{
    const char* want = "SdDetPolls=4294967295,SdDetFails=4294967295,"
                       "SdDetFailR1=4294967295,SdDetFailNoReply=4294967295,"
                       "SdDetFailCmd=4294967295,SdDetFailCid=4294967295,"
                       "SdDetFailReleased=4294967295,"
                       "SdDetPollsAfterOther=4294967295,SdDetFailsAfterOther=4294967295,"
                       "SdDetPollsLastBit0=4294967295,SdDetFailsLastBit0=4294967295,"
                       "SdDetPollsUncaptured=4294967295,SdCsTrailTimeouts=4294967295,"
                       "SdDetLast=R/FF;R/FF;R/FF;R/FF;R/FF;R/FF;R/FF;R/FF,"
                       "SdWrAbortR1=04;04;04;04;04;04;04;04";
    scpi_t ctx = { 0 };
    ask(SCPI_OPT_PRESENT, 1);
    ASSERT_EQ(SCPI_DiagSpiBusStatsGet(&ctx), SCPI_RES_OK);
    ASSERT_EQ(gReplies, 1);
    ASSERT_EQ(gErrors, 0);
    ASSERT_EQ(gLogE, 0);
    ASSERT_EQ(gTaken, 0);
    ASSERT_TRUE(strcmp(gReply, want) == 0);
    ASSERT_EQ(strlen(gReply) + 1U, (size_t)SPIBUS_SDDET_MAX_LEN);
}

/* Behind a full TCP ring a piece of the reply is refused whole: the body
 * (the client reads "") or the closing quote. Either is logged, and neither
 * is pushed as an SCPI error, which over TCP would be a line of its own
 * after the part-written reply. */
TEST(a_refused_piece_of_view_1_is_logged_and_adds_no_error_line)
{
    static const int refused[] = { REFUSE_BODY, REFUSE_CLOSE };
    for (unsigned i = 0U; i < 2U; i++)
    {
        scpi_t ctx = { 0 };
        ask(SCPI_OPT_PRESENT, 1);
        gRefused = refused[i];
        ASSERT_EQ(SCPI_DiagSpiBusStatsGet(&ctx), SCPI_RES_OK);
        ASSERT_EQ(gReplies, 1);
        ASSERT_EQ(gErrors, 0);
        ASSERT_EQ(gLogE, 1);
        ASSERT_EQ(gTaken, 0);
    }
}

/* A ',' before the reply (an earlier result in the same message) is part of
 * what was written, not a sign of a short write. */
TEST(view_1_after_an_earlier_result_is_not_a_short_write)
{
    scpi_t ctx = { 1 };
    ask(SCPI_OPT_PRESENT, 1);
    ASSERT_EQ(SCPI_DiagSpiBusStatsGet(&ctx), SCPI_RES_OK);
    ASSERT_EQ(gErrors, 0);
    ASSERT_EQ(gLogE, 0);
    ASSERT_EQ(gTaken, 0);
}

TEST(both_replies_fit_the_smallest_wifi_ring)
{
    ASSERT_TRUE(SPIBUS_STATS_MAX_LEN <= SMALLEST_WIFI_RING);
    ASSERT_TRUE(SPIBUS_SDDET_MAX_LEN <= SMALLEST_WIFI_RING);
}

TEST(another_view_is_refused_with_no_reply)
{
    static const int32_t bad[] = { 2, -1, 99 };
    for (unsigned k = 0U; k < sizeof bad / sizeof bad[0]; k++)
    {
        scpi_t ctx = { 0 };
        ask(SCPI_OPT_PRESENT, bad[k]);
        ASSERT_EQ(SCPI_DiagSpiBusStatsGet(&ctx), SCPI_RES_ERR);
        ASSERT_EQ(gReplies, 0);
        ASSERT_EQ(gErrors, 1);
        ASSERT_EQ(gTaken, 0);
    }
}

TEST(an_unparseable_view_is_refused_with_no_reply)
{
    /* SCPI_OptionalParamInt32 queues the error itself on SCPI_OPT_BAD. */
    scpi_t ctx = { 0 };
    ask(SCPI_OPT_BAD, 0);
    ASSERT_EQ(SCPI_DiagSpiBusStatsGet(&ctx), SCPI_RES_ERR);
    ASSERT_EQ(gReplies, 0);
    ASSERT_EQ(gErrors, 0);
    ASSERT_EQ(gTaken, 0);
}

int main(void)
{
    RUN(default_reply_worst_case_is_exactly_its_budget);
    RUN(default_reply_still_ends_with_the_five_abort_counters);
    RUN(an_explicit_0_is_the_default_reply);
    RUN(view_1_is_the_1657_block_alone_at_exactly_its_budget);
    RUN(a_refused_piece_of_view_1_is_logged_and_adds_no_error_line);
    RUN(view_1_after_an_earlier_result_is_not_a_short_write);
    RUN(both_replies_fit_the_smallest_wifi_ring);
    RUN(another_view_is_refused_with_no_reply);
    RUN(an_unparseable_view_is_refused_with_no_reply);
    return TEST_SUMMARY();
}
