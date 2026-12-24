/* ---- end of the real code ---- */

static DRV_SDSPI_OBJ* fresh(void)
{
    memset(gDrvSDSPIObj, 0, sizeof gDrvSDSPIObj);
    gDrvSDSPIObj[0].spiDrvHandle = 0x1234U;
    gHoValid = false;
    gCritDepth = gCritEntries = 0;
    return &gDrvSDSPIObj[0];
}
static void ho(bool valid, bool other, uint8_t lastTx)
{
    gHoValid = valid; gHoOther = other; gHoLastTx = lastTx;
}
static DRV_SDSPI_DETECT_STATS st(void)
{
    DRV_SDSPI_DETECT_STATS s;
    memset(&s, 0xA5, sizeof s);
    DRV_SDSPI_GetDetectStats(DRV_SDSPI_INDEX_0, &s);
    return s;
}

TEST(a_matching_cid_is_one_poll_and_no_failure)
{
    DRV_SDSPI_OBJ* d = fresh();
    ho(true, true, 0x00U);
    lDRV_SDSPI_DetectPollDone(d, 0U);
    DRV_SDSPI_DETECT_STATS s = st();
    ASSERT_EQ(s.polls, 1U);
    ASSERT_EQ(s.fails, 0U);
    ASSERT_EQ(s.pollsAfterOther, 1U);
    ASSERT_EQ(s.pollsLastBit0, 1U);
    ASSERT_EQ(s.failsAfterOther, 0U);
    ASSERT_EQ(s.failsLastBit0, 0U);
    ASSERT_EQ(s.ringCount, 0U);
    ASSERT_EQ(gHoAskedFor, (DRV_HANDLE)0x1234U);   /* asks for its OWN client */
}

TEST(each_failure_counts_in_its_kind_and_fails_is_their_sum)
{
    DRV_SDSPI_OBJ* d = fresh();
    ho(true, false, 0xFFU);
    d->cmdResponse.response1.byte = 0x04U; lDRV_SDSPI_DetectPollDone(d, (uint8_t)'R');
    d->cmdResponse.response1.byte = 0xFFU; lDRV_SDSPI_DetectPollDone(d, (uint8_t)'F');
    d->cmdResponse.response1.byte = 0x00U; lDRV_SDSPI_DetectPollDone(d, (uint8_t)'X');
    d->cmdResponse.response1.byte = 0x00U; lDRV_SDSPI_DetectPollDone(d, (uint8_t)'C');
    DRV_SDSPI_DETECT_STATS s = st();
    ASSERT_EQ(s.polls, 4U);
    ASSERT_EQ(s.fails, 4U);
    ASSERT_EQ(s.failR1, 1U);
    ASSERT_EQ(s.failNoReply, 1U);
    ASSERT_EQ(s.failCmd, 1U);
    ASSERT_EQ(s.failCid, 1U);
    ASSERT_EQ(s.fails, s.failR1 + s.failNoReply + s.failCmd + s.failCid);
    /* the SD driver's own previous transfer, ending 0xFF: in neither split */
    ASSERT_EQ(s.pollsAfterOther, 0U);
    ASSERT_EQ(s.pollsLastBit0, 0U);
    ASSERT_EQ(s.ringCount, 4U);
    ASSERT_EQ(s.ringKind[0], (uint8_t)'R'); ASSERT_EQ(s.ringR1[0], 0x04U);
    ASSERT_EQ(s.ringKind[1], (uint8_t)'F'); ASSERT_EQ(s.ringR1[1], 0xFFU);
    ASSERT_EQ(s.ringKind[2], (uint8_t)'X');
    ASSERT_EQ(s.ringKind[3], (uint8_t)'C'); ASSERT_EQ(s.ringR1[3], 0x00U);
    ASSERT_EQ(gCritDepth, 0);
}

TEST(the_split_follows_the_previous_transfer_and_its_last_bit)
{
    DRV_SDSPI_OBJ* d = fresh();
    ho(true, true, 0x01U);  lDRV_SDSPI_DetectPollDone(d, (uint8_t)'R');  /* other, ends 1 */
    ho(true, false, 0xFEU); lDRV_SDSPI_DetectPollDone(d, (uint8_t)'R');  /* self, ends 0 */
    ho(true, true, 0x00U);  lDRV_SDSPI_DetectPollDone(d, 0U);            /* other, ends 0, ok */
    DRV_SDSPI_DETECT_STATS s = st();
    ASSERT_EQ(s.polls, 3U);
    ASSERT_EQ(s.pollsAfterOther, 2U);
    ASSERT_EQ(s.failsAfterOther, 1U);
    ASSERT_EQ(s.pollsLastBit0, 2U);
    ASSERT_EQ(s.failsLastBit0, 1U);
    ASSERT_EQ(s.pollsUncaptured, 0U);
}

TEST(an_uncaptured_poll_counts_in_neither_split)
{
    DRV_SDSPI_OBJ* d = fresh();
    ho(false, true, 0x00U);   /* stale values must not be used */
    lDRV_SDSPI_DetectPollDone(d, (uint8_t)'R');
    lDRV_SDSPI_DetectPollDone(d, 0U);
    DRV_SDSPI_DETECT_STATS s = st();
    ASSERT_EQ(s.polls, 2U);
    ASSERT_EQ(s.fails, 1U);
    ASSERT_EQ(s.pollsUncaptured, 2U);
    ASSERT_EQ(s.pollsAfterOther, 0U);
    ASSERT_EQ(s.failsAfterOther, 0U);
    ASSERT_EQ(s.pollsLastBit0, 0U);
    ASSERT_EQ(s.failsLastBit0, 0U);
}

TEST(a_failed_cmd10_is_F_only_when_it_ran_out_of_ncr_tries)
{
    DRV_SDSPI_OBJ* d = fresh();
    d->cmdNoReply = true;
    d->cmdResponse.response1.byte = 0xFFU;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'F');
    /* a transfer error after a command that ended floating: the R1 is stale */
    d->cmdNoReply = false;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'X');
    d->cmdResponse.response1.byte = 0x00U;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'X');
}

TEST(the_rings_keep_the_newest_entries_oldest_first)
{
    DRV_SDSPI_OBJ* d = fresh();
    uint32_t i;
    ho(true, true, 0x00U);
    for (i = 1U; i <= DRV_SDSPI_DETECT_RING_LEN + 3U; i++)
    {
        d->cmdResponse.response1.byte = (uint8_t)i;
        lDRV_SDSPI_DetectPollDone(d, (uint8_t)'R');
        d->wrR1Ring[d->wrR1Seq % DRV_SDSPI_DETECT_RING_LEN] = (uint8_t)(0x40U + i);
        d->wrR1Seq++;
    }
    d->csTrailTimeouts = 7U;
    DRV_SDSPI_DETECT_STATS s = st();
    ASSERT_EQ(s.ringCount, DRV_SDSPI_DETECT_RING_LEN);
    ASSERT_EQ(s.wrR1Count, DRV_SDSPI_DETECT_RING_LEN);
    for (i = 0U; i < DRV_SDSPI_DETECT_RING_LEN; i++)
    {
        ASSERT_EQ(s.ringR1[i], (uint8_t)(i + 4U));         /* entries 4..11 */
        ASSERT_EQ(s.wrR1[i], (uint8_t)(0x40U + i + 4U));
    }
    ASSERT_EQ(s.csTrailTimeouts, 7U);
    ASSERT_EQ(gCritDepth, 0);
}

TEST(a_partly_filled_ring_reports_only_what_it_holds)
{
    DRV_SDSPI_OBJ* d = fresh();
    ho(true, true, 0x00U);
    d->cmdResponse.response1.byte = 0x09U;
    lDRV_SDSPI_DetectPollDone(d, (uint8_t)'R');
    DRV_SDSPI_DETECT_STATS s = st();
    ASSERT_EQ(s.ringCount, 1U);
    ASSERT_EQ(s.ringR1[0], 0x09U);
    ASSERT_EQ(s.ringKind[1], 0U);    /* the getter zeroed the rest */
    ASSERT_EQ(s.wrR1Count, 0U);
}

TEST(an_out_of_range_instance_reads_all_zero)
{
    DRV_SDSPI_OBJ* d = fresh();
    DRV_SDSPI_DETECT_STATS s;
    lDRV_SDSPI_DetectPollDone(d, (uint8_t)'R');
    memset(&s, 0xA5, sizeof s);
    DRV_SDSPI_GetDetectStats(DRV_SDSPI_INSTANCES_NUMBER, &s);
    ASSERT_EQ(s.polls, 0U);
    ASSERT_EQ(s.ringCount, 0U);
    DRV_SDSPI_GetDetectStats(DRV_SDSPI_INDEX_0, NULL);   /* must not crash */
}

int main(void)
{
    RUN(a_matching_cid_is_one_poll_and_no_failure);
    RUN(each_failure_counts_in_its_kind_and_fails_is_their_sum);
    RUN(the_split_follows_the_previous_transfer_and_its_last_bit);
    RUN(an_uncaptured_poll_counts_in_neither_split);
    RUN(a_failed_cmd10_is_F_only_when_it_ran_out_of_ncr_tries);
    RUN(the_rings_keep_the_newest_entries_oldest_first);
    RUN(a_partly_filled_ring_reports_only_what_it_holds);
    RUN(an_out_of_range_instance_reads_all_zero);
    return TEST_SUMMARY();
}
