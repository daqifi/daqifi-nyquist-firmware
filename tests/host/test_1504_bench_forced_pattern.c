/* ==========================================================================
 * #1504 -- BENCHmark 2's forced test pattern must not outlive pipeline mode.
 *
 * THIS COMPILES THE REAL CODE, NOT A MODEL. The Makefile recipe splices the
 * test-mode block of streaming.c (everything between its "#1504 TEST-MODE
 * BLOCK BEGIN" and "END" markers) into gen_1504_test_mode.h, and this file
 * includes it. streaming.c is not host-includable as a whole, but that block
 * is self-contained by design: three globals, the BENCHMARK_* levels, the
 * StreamingTestMode struct and the critical-section macros.
 *
 * THE DEFECT. Before #1504, SYST:STR:BENCH 2 set the pattern to midscale when
 * none was set, and SYST:STR:BENCH 0 wrote only the mode. So every later
 * session recorded synthetic midscale data instead of the ADC readings, with
 * nothing marking it, until a reboot or an explicit TEST:PATtern 0.
 *
 * WHAT IS PINNED HERE: the rule (a forced pattern is cleared when the mode
 * leaves pipeline, an explicit one never is) and the save/restore round trip
 * the throughput benchmark and the WiFi finder depend on. What this cannot
 * see -- that every such path USES the save/restore pair, and that boot
 * clears the flag -- is pinned by check_1504_test_mode_wiring.py, and the
 * device behaviour by the companion test in daqifi-python-test-suite.
 * ========================================================================== */
#include <stdbool.h>
#include <stdint.h>
#include "test_framework.h"

/* The levels, as streaming.h defines them. */
#define BENCHMARK_OFF      0
#define BENCHMARK_NOCAP    1
#define BENCHMARK_PIPELINE 2

/* streaming.h's struct, copied: the header pulls in the board graph. A
 * layout drift is caught by the wiring check, which compares the two. */
typedef struct {
    uint32_t benchmarkMode;
    uint32_t testPattern;
    bool     patternForced;
} StreamingTestMode;

/* The critical-section macros count, so a test can see that every writer
 * takes one and leaves it balanced. */
static int gCritDepth = 0;
static int gCritEntries = 0;
#define taskENTER_CRITICAL() do { gCritDepth++; gCritEntries++; } while (0)
#define taskEXIT_CRITICAL()  do { gCritDepth--; } while (0)

/* The three globals the block reads and writes, as streaming.c declares them. */
static volatile uint32_t gTestPattern = 0;
static volatile uint32_t gTestPatternForced = 0;
static volatile uint32_t gBenchmarkMode = BENCHMARK_OFF;

/* Prototypes so -Wmissing-prototypes is satisfied for the spliced text. */
void Streaming_SetTestPattern(uint32_t pattern);
uint32_t Streaming_GetTestPattern(void);
void Streaming_SetBenchmarkMode(uint32_t mode);
uint32_t Streaming_GetBenchmarkMode(void);
void Streaming_TestModeSave(StreamingTestMode* out);
void Streaming_TestModeRestore(const StreamingTestMode* in);

#include "gen_1504_test_mode.h"

/* Boot state, as Streaming_Init leaves it. */
static void boot(void)
{
    gTestPattern = 0u;
    gTestPatternForced = 0u;
    gBenchmarkMode = BENCHMARK_OFF;
    gCritDepth = 0;
    gCritEntries = 0;
}

/* ------------------------------------------------------------------ tests */

TEST(bench2_then_bench0_clears_the_forced_pattern)
{
    /* THE DEFECT. Fails on main: the pattern stays 2. */
    boot();
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    ASSERT_EQ(Streaming_GetTestPattern(), 2u);       /* pipeline still forces midscale */
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 0u);
    ASSERT_EQ(Streaming_GetBenchmarkMode(), (uint32_t)BENCHMARK_OFF);
}

TEST(bench2_then_bench1_clears_it_too)
{
    /* Any level other than pipeline leaves pipeline. */
    boot();
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    Streaming_SetBenchmarkMode(BENCHMARK_NOCAP);
    ASSERT_EQ(Streaming_GetTestPattern(), 0u);
}

TEST(an_explicit_pattern_set_before_bench2_survives_bench0)
{
    boot();
    Streaming_SetTestPattern(3u);
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    ASSERT_EQ(Streaming_GetTestPattern(), 3u);       /* not overwritten */
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 3u);
}

TEST(an_explicit_midscale_is_not_mistaken_for_a_forced_one)
{
    /* The flag, not the value, says who set it: an explicit 2 looks exactly
     * like a forced 2. A value-keyed rule would clear the user's pattern. */
    boot();
    Streaming_SetTestPattern(2u);
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 2u);
}

TEST(a_pattern_set_while_forced_takes_ownership)
{
    /* Under BENCH 2 the user picks a pattern: it is theirs from then on. */
    boot();
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    Streaming_SetTestPattern(5u);
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 5u);

    /* Even an explicit 2 -- the same value pipeline forced. */
    boot();
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    Streaming_SetTestPattern(2u);
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 2u);

    /* And an explicit 0 under pipeline keeps its documented meaning (values
     * of 0), and stays 0 afterwards. */
    boot();
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    Streaming_SetTestPattern(0u);
    ASSERT_EQ(Streaming_GetTestPattern(), 0u);
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 0u);
}

TEST(bench2_twice_keeps_the_flag)
{
    /* A repeated BENCH 2 sees a pattern already set; it must not lose track
     * of the fact that it set it. */
    boot();
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 0u);
}

TEST(bench0_with_nothing_forced_changes_nothing)
{
    boot();
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 0u);
    Streaming_SetTestPattern(4u);
    Streaming_SetBenchmarkMode(BENCHMARK_NOCAP);
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 4u);
}

TEST(a_save_restore_cycle_keeps_a_forced_pattern_forced)
{
    /* The throughput benchmark and the WiFi finder, from BENCH 2: they set
     * NOCAP and their own pattern, then restore. Restoring through the two
     * setters would turn the forced midscale into an explicit one, and the
     * next BENCH 0 would leave it on -- the defect, by another road. */
    boot();
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    StreamingTestMode saved;
    Streaming_TestModeSave(&saved);
    Streaming_SetBenchmarkMode(BENCHMARK_NOCAP);     /* what the sweep does */
    Streaming_SetTestPattern(3u);
    Streaming_TestModeRestore(&saved);
    ASSERT_EQ(Streaming_GetBenchmarkMode(), (uint32_t)BENCHMARK_PIPELINE);
    ASSERT_EQ(Streaming_GetTestPattern(), 2u);
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 0u);
}

TEST(a_save_restore_cycle_keeps_an_explicit_pattern_explicit)
{
    boot();
    Streaming_SetTestPattern(2u);
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    StreamingTestMode saved;
    Streaming_TestModeSave(&saved);
    Streaming_SetBenchmarkMode(BENCHMARK_NOCAP);
    Streaming_SetTestPattern(3u);
    Streaming_TestModeRestore(&saved);
    Streaming_SetBenchmarkMode(BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 2u);
}

TEST(a_save_restore_cycle_from_normal_mode_puts_back_normal_mode)
{
    boot();
    StreamingTestMode saved;
    Streaming_TestModeSave(&saved);
    Streaming_SetBenchmarkMode(BENCHMARK_NOCAP);
    Streaming_SetTestPattern(2u);
    Streaming_TestModeRestore(&saved);
    ASSERT_EQ(Streaming_GetBenchmarkMode(), (uint32_t)BENCHMARK_OFF);
    ASSERT_EQ(Streaming_GetTestPattern(), 0u);
    ASSERT_EQ(gTestPatternForced, 0u);
}

TEST(every_writer_takes_a_balanced_critical_section)
{
    /* The pattern and its flag change together; a reader in between would see
     * a pattern with the wrong owner. */
    boot();
    StreamingTestMode s;
    Streaming_SetTestPattern(1u);
    ASSERT_EQ(gCritEntries, 1);
    Streaming_SetBenchmarkMode(BENCHMARK_PIPELINE);
    ASSERT_EQ(gCritEntries, 2);
    Streaming_TestModeSave(&s);
    ASSERT_EQ(gCritEntries, 3);
    Streaming_TestModeRestore(&s);
    ASSERT_EQ(gCritEntries, 4);
    ASSERT_EQ(gCritDepth, 0);
}

int main(void)
{
    printf("#1504 -- BENCH 2's forced pattern, the REAL test-mode block spliced verbatim\n");
    printf("---------------------------------------------\n");
    RUN(bench2_then_bench0_clears_the_forced_pattern);
    RUN(bench2_then_bench1_clears_it_too);
    RUN(an_explicit_pattern_set_before_bench2_survives_bench0);
    RUN(an_explicit_midscale_is_not_mistaken_for_a_forced_one);
    RUN(a_pattern_set_while_forced_takes_ownership);
    RUN(bench2_twice_keeps_the_flag);
    RUN(bench0_with_nothing_forced_changes_nothing);
    RUN(a_save_restore_cycle_keeps_a_forced_pattern_forced);
    RUN(a_save_restore_cycle_keeps_an_explicit_pattern_explicit);
    RUN(a_save_restore_cycle_from_normal_mode_puts_back_normal_mode);
    RUN(every_writer_takes_a_balanced_critical_section);
    return TEST_SUMMARY();
}
