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

TEST(reply_carries_the_five_abort_counters_in_order)
{
    /* #1657 appended its block after these, so they are no longer last. */
    const char* want = ",SdAbortDrains=4294967295,SdAbortDrainTimeouts=4294967295,"
                       "SdAbortDequeued=4294967295,SdAbortRefused=4294967295,"
                       "SdAbortLateLandings=4294967295,SdDetPolls=";
    ASSERT_TRUE(strstr(gReply, want) != NULL);
}

TEST(reply_ends_with_the_1657_detect_block_in_order)
{
    const char* want = ",SdDetPolls=4294967295,SdDetFails=4294967295,"
                       "SdDetFailR1=4294967295,SdDetFailNoReply=4294967295,"
                       "SdDetFailCmd=4294967295,SdDetFailCid=4294967295,"
                       "SdDetPollsAfterOther=4294967295,SdDetFailsAfterOther=4294967295,"
                       "SdDetPollsLastBit0=4294967295,SdDetFailsLastBit0=4294967295,"
                       "SdDetPollsUncaptured=4294967295,SdCsTrailTimeouts=4294967295,"
                       "SdDetLast=R/FF;R/FF;R/FF;R/FF;R/FF;R/FF;R/FF;R/FF,"
                       "SdWrAbortR1=04;04;04;04;04;04;04;04";
    const size_t n = strlen(gReply), w = strlen(want);
    ASSERT_TRUE(n > w);
    ASSERT_TRUE(strcmp(gReply + n - w, want) == 0);
}

int main(void)
{
    RUN(worst_case_reply_is_exactly_the_budget);
    RUN(reply_carries_the_five_abort_counters_in_order);
    RUN(reply_ends_with_the_1657_detect_block_in_order);
    return TEST_SUMMARY();
}
