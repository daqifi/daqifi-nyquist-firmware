/* ---- end of the real code ---- */

static DRV_SDSPI_OBJ* fresh(void)
{
    memset(gDrvSDSPIObj, 0, sizeof gDrvSDSPIObj);
    gDrvSDSPIObj[0].spiDrvHandle = 0x1234U;
    gHoValid = false;
    gCritDepth = gCritEntries = 0;
    return &gDrvSDSPIObj[0];
}
/* A captured poll is one whose submit was accepted AND whose record DRV_SPI
 * holds; ho() sets both, as a real poll that started its transfer would. */
static void ho(bool valid, bool other, uint8_t lastTx)
{
    gHoValid = valid; gHoOther = other; gHoLastTx = lastTx;
    gDrvSDSPIObj[0].detXferAccepted = valid;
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

TEST(a_record_with_no_accepted_submit_is_not_the_polls)
{
    /* #1687 audit: a poll whose every submit was refused started no transfer;
     * the record DRV_SPI holds was taken by the CS-release clock, which is
     * submitted directly. It must count as uncaptured, in neither split. */
    DRV_SDSPI_OBJ* d = fresh();
    ho(true, true, 0x00U);
    d->detXferAccepted = false;
    lDRV_SDSPI_DetectPollDone(d, (uint8_t)'X');
    DRV_SDSPI_DETECT_STATS s = st();
    ASSERT_EQ(s.polls, 1U);
    ASSERT_EQ(s.failCmd, 1U);
    ASSERT_EQ(s.pollsUncaptured, 1U);
    ASSERT_EQ(s.pollsAfterOther, 0U);
    ASSERT_EQ(s.failsAfterOther, 0U);
    ASSERT_EQ(s.pollsLastBit0, 0U);
    ASSERT_EQ(s.failsLastBit0, 0U);
}

TEST(a_failed_cmd10s_kind_comes_from_the_flags_not_the_stale_r1)
{
    DRV_SDSPI_OBJ* d = fresh();
    d->cmdResponse.response1.byte = 0xFFU;      /* stale: must not matter */
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'X');
    d->cmdR1Read = true;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'T');
    d->cmdNoReply = true;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'F');
    d->cmdResyncFail = true;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'W');
    d->cmdNoReply = false; d->cmdR1Read = false;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'W');
}

/* DRV_SDSPI_ReleaseBus counts a poll it cuts short mid-resync: that resync
 * never reached lDRV_SDSPI_WriteResyncEnd, so no flag says so. */
TEST(a_resync_still_running_is_w_and_nothing_else_is)
{
    static const DRV_SDSPI_CMD_STATE_STUB resync[] = {
        DRV_SDSPI_CMD_RESYNC_START, DRV_SDSPI_CMD_RESYNC_FLUSH,
        DRV_SDSPI_CMD_RESYNC_BUSY_CHECK, DRV_SDSPI_CMD_RESYNC_STOP };
    DRV_SDSPI_OBJ* d = fresh();
    for (unsigned i = 0U; i < 4U; i++)
    {
        d->cmdState = resync[i];
        ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'W');
        d->cmdR1Read = true;                    /* still W: the resync is the cause */
        ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'W');
        d->cmdR1Read = false;
    }
    d->cmdState = DRV_SDSPI_CMD_FRAME_PACKET;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'X');
    d->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'X');
    d->cmdState = DRV_SDSPI_CMD_EXEC_ERROR;
    ASSERT_EQ(lDRV_SDSPI_DetectCmdErrorKind(d), (uint8_t)'X');
}

/* DRV_SDSPI_ReleaseBus with CMD10 as the poll's command: a CMD10 that
 * completed is what the detect path would have made of it, R for a nonzero
 * R1 and C (its CID read due) for 0x00, never T; one cut short keeps the
 * flag-based kind; and a completed state left by the LAST command (flags
 * cleared at arm, so no R1 read) is not this poll's completion. */
TEST(a_released_cmd10_is_classified_as_the_detect_path_would)
{
    static const DRV_SDSPI_CMD_STATE_STUB done[] = {
        DRV_SDSPI_CMD_CONFIRM_COMPLETE, DRV_SDSPI_CMD_EXEC_IS_COMPLETE };
    DRV_SDSPI_OBJ* d = fresh();
    for (unsigned i = 0U; i < 2U; i++)
    {
        d->cmdState = done[i];
        d->cmdR1Read = true;
        d->cmdResponse.response1.byte = 0x04U;
        ASSERT_EQ(lDRV_SDSPI_ReleasedCmdKind(d), (uint8_t)'R');
        d->cmdResponse.response1.byte = 0x00U;
        ASSERT_EQ(lDRV_SDSPI_ReleasedCmdKind(d), (uint8_t)'C');
        d->cmdR1Read = false;                   /* the last command's state */
        d->cmdResponse.response1.byte = 0x04U;  /* and its stale R1 */
        ASSERT_EQ(lDRV_SDSPI_ReleasedCmdKind(d), (uint8_t)'X');
    }
    d->cmdState = DRV_SDSPI_CMD_FRAME_PACKET;   /* R1 in, trailing clocks cut */
    d->cmdR1Read = true;
    ASSERT_EQ(lDRV_SDSPI_ReleasedCmdKind(d), (uint8_t)'T');
    d->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
    d->cmdR1Read = false; d->cmdNoReply = true;
    ASSERT_EQ(lDRV_SDSPI_ReleasedCmdKind(d), (uint8_t)'F');
    d->cmdNoReply = false;
    d->cmdState = DRV_SDSPI_CMD_RESYNC_BUSY_CHECK;
    ASSERT_EQ(lDRV_SDSPI_ReleasedCmdKind(d), (uint8_t)'W');
}

TEST(t_x_and_w_count_as_command_failures_and_x_w_keep_no_r1)
{
    DRV_SDSPI_OBJ* d = fresh();
    ho(true, false, 0xFFU);
    d->cmdResponse.response1.byte = 0x00U; lDRV_SDSPI_DetectPollDone(d, (uint8_t)'T');
    d->cmdResponse.response1.byte = 0xFFU; lDRV_SDSPI_DetectPollDone(d, (uint8_t)'X');
    d->cmdResponse.response1.byte = 0xFFU; lDRV_SDSPI_DetectPollDone(d, (uint8_t)'W');
    DRV_SDSPI_DETECT_STATS s = st();
    ASSERT_EQ(s.fails, 3U);
    ASSERT_EQ(s.failCmd, 3U);
    ASSERT_EQ(s.failR1 + s.failNoReply + s.failCid, 0U);
    ASSERT_EQ(s.ringKind[0], (uint8_t)'T'); ASSERT_EQ(s.ringR1[0], 0x00U);
    ASSERT_EQ(s.ringKind[1], (uint8_t)'X'); ASSERT_EQ(s.ringR1[1], 0x00U);   /* not the stale FF */
    ASSERT_EQ(s.ringKind[2], (uint8_t)'W'); ASSERT_EQ(s.ringR1[2], 0x00U);
}

TEST(a_poll_is_counted_inside_one_critical_section)
{
    DRV_SDSPI_OBJ* d = fresh();
    ho(true, true, 0x00U);
    lDRV_SDSPI_DetectPollDone(d, 0U);
    ASSERT_EQ(gCritEntries, 1);
    gCritEntries = 0;
    lDRV_SDSPI_DetectPollDone(d, (uint8_t)'R');
    ASSERT_EQ(gCritEntries, 1);
    ASSERT_EQ(gCritDepth, 0);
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
    RUN(a_record_with_no_accepted_submit_is_not_the_polls);
    RUN(a_failed_cmd10s_kind_comes_from_the_flags_not_the_stale_r1);
    RUN(a_resync_still_running_is_w_and_nothing_else_is);
    RUN(a_released_cmd10_is_classified_as_the_detect_path_would);
    RUN(t_x_and_w_count_as_command_failures_and_x_w_keep_no_r1);
    RUN(a_poll_is_counted_inside_one_critical_section);
    RUN(the_rings_keep_the_newest_entries_oldest_first);
    RUN(a_partly_filled_ring_reports_only_what_it_holds);
    RUN(an_out_of_range_instance_reads_all_zero);
    return TEST_SUMMARY();
}
