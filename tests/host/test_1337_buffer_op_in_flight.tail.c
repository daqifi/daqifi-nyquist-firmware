/* ---- end of the real function ---- */

/* The modes #703 already blocks, and the ones it deliberately lets through. */
static bool modeBlocks(SD_CARD_MANAGER_MODE m)
{
    return (m == SD_CARD_MANAGER_MODE_READ) || (m == SD_CARD_MANAGER_MODE_COMPUTE_CRC) ||
           (m == SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
}

/* Control: nothing pending, so #703's answers are unchanged, mode by mode. */
TEST(no_aborted_transfer_leaves_the_703_answers_unchanged)
{
    gAbortPending = false;
    gpSDCardSettings = &gSettings;
    for (int m = 0; m < (int)SD_CARD_MANAGER_MODE_COUNT_; m++)
    {
        gSettings.mode = (SD_CARD_MANAGER_MODE)m;
        ASSERT_EQ(sd_card_manager_BufferOpInFlight(), modeBlocks((SD_CARD_MANAGER_MODE)m));
    }
    gpSDCardSettings = NULL;
    ASSERT_FALSE(sd_card_manager_BufferOpInFlight());
}

/* Pending: refused in every mode, including WRITE (logging, the partition's own
 * consumer) and NONE, and before the SD manager is even set up. */
TEST(aborted_transfer_pending_refuses_a_repartition_in_every_mode)
{
    gAbortPending = true;
    gpSDCardSettings = &gSettings;
    for (int m = 0; m < (int)SD_CARD_MANAGER_MODE_COUNT_; m++)
    {
        gSettings.mode = (SD_CARD_MANAGER_MODE)m;
        ASSERT_TRUE(sd_card_manager_BufferOpInFlight());
    }
    gpSDCardSettings = NULL;
    ASSERT_TRUE(sd_card_manager_BufferOpInFlight());
    ASSERT_EQ(gQueriedObject, (SYS_MODULE_OBJ)DRV_SDSPI_INDEX_0);
}

/* Never lands: every call answers at once (one query, no wait) and keeps
 * refusing; the moment it lands the next call lets the re-partition through. */
TEST(aborted_transfer_that_never_lands_refuses_every_time_without_waiting)
{
    gpSDCardSettings = &gSettings;
    gSettings.mode = SD_CARD_MANAGER_MODE_WRITE;
    gAbortPending = true;
    for (unsigned i = 0U; i < 1000U; i++)
    {
        const unsigned before = gPendingQueries;
        ASSERT_TRUE(sd_card_manager_BufferOpInFlight());
        ASSERT_EQ(gPendingQueries - before, 1);
    }
    gAbortPending = false;
    ASSERT_FALSE(sd_card_manager_BufferOpInFlight());
}

int main(void)
{
    RUN(no_aborted_transfer_leaves_the_703_answers_unchanged);
    RUN(aborted_transfer_pending_refuses_a_repartition_in_every_mode);
    RUN(aborted_transfer_that_never_lands_refuses_every_time_without_waiting);
    return TEST_SUMMARY();
}
