/* ---- end of the real code ---- */

TEST(worst_case_reply_is_exactly_the_budget)
{
    scpi_t ctx;
    ASSERT_EQ(SCPI_DiagSpiBusStatsGet(&ctx), SCPI_RES_OK);
    ASSERT_EQ(gReplies, 1);
    ASSERT_EQ(gErrors, 0);
    ASSERT_EQ(gLogE, 0);
    ASSERT_EQ(gTaken, 0);
    ASSERT_EQ(strlen(gReply) + 1U, (size_t)SPIBUS_STATS_MAX_LEN);
    ASSERT_TRUE(SPIBUS_STATS_MAX_LEN <= SPIBUS_STATS_SNAP_OFFSET);
}

TEST(reply_carries_the_five_abort_counters_last_in_order)
{
    const char* want = ",SdAbortDrains=4294967295,SdAbortDrainTimeouts=4294967295,"
                       "SdAbortDequeued=4294967295,SdAbortRefused=4294967295,"
                       "SdAbortLateLandings=4294967295";
    const size_t n = strlen(gReply), w = strlen(want);
    ASSERT_TRUE(n > w);
    ASSERT_TRUE(strcmp(gReply + n - w, want) == 0);
}

int main(void)
{
    RUN(worst_case_reply_is_exactly_the_budget);
    RUN(reply_carries_the_five_abort_counters_last_in_order);
    return TEST_SUMMARY();
}
