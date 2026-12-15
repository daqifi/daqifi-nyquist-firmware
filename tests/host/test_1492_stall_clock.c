/* ==========================================================================
 * #1492 -- the FINd? stall clock: when does a TCP-issued sweep decide that its
 * link has stopped delivering?
 *
 * Compiles the REAL clock, spliced verbatim from SCPIInterface.c between its
 * BEGIN/END markers (see the Makefile recipe, which fails if it cannot).
 * The wiring -- who feeds the clock and what a trip does -- is pinned by
 * check_1492_find_issuer_binding.py; it is not visible from here.
 *
 * Each row polls every 100 ms, as the sweep's wait loop does.
 * ========================================================================== */
#include <stdbool.h>
#include <stdint.h>
#include "test_framework.h"
#include "gen_1492_stall_clock.h"

#define LIMIT 10000u
#define POLL  100u

typedef struct {
    FindStallClock c;
    uint32_t now, handed, confirmed, inFlight;
} Sim;

static Sim start(uint32_t now, uint32_t handed, uint32_t confirmed,
                 uint32_t inFlight) {
    Sim s = { .now = now, .handed = handed, .confirmed = confirmed,
              .inFlight = inFlight };
    FindStallClockInit(&s.c, handed, confirmed);
    return s;
}
static bool poll(Sim* s) {
    s->now += POLL;
    return FindStallClockUpdate(&s->c, s->now, s->handed, s->confirmed,
                                s->inFlight, LIMIT);
}
/* Poll for `ms`; true if any poll tripped. */
static bool idle(Sim* s, uint32_t ms) {
    for (uint32_t t = 0; t < ms; t += POLL) {
        if (poll(s)) return true;
    }
    return false;
}

TEST(a_healthy_link_never_trips)
{
    Sim s = start(0u, 0u, 0u, 0u);
    for (int i = 0; i < 1200; i++) {          /* 120 s, always 2 in flight */
        s.handed += 5u; s.confirmed += 5u; s.inFlight = 2u;
        ASSERT_FALSE(poll(&s));
    }
}

TEST(a_slow_healthy_sweep_below_the_flush_threshold_never_trips)
{
    /* One send every 25 s, confirmed before the next poll: bytes sit in our
     * ring between sends, and none of that time may count. */
    Sim s = start(0u, 7u, 7u, 0u);
    for (int i = 0; i < 5; i++) {
        ASSERT_FALSE(idle(&s, 25000u));
        s.handed++; s.confirmed++;
        ASSERT_FALSE(poll(&s));
    }
}

TEST(a_slow_sweep_whose_send_is_seen_in_flight_never_trips)
{
    /* As above, but a poll catches the send before its confirmation. */
    Sim s = start(0u, 0u, 0u, 0u);
    for (int i = 0; i < 5; i++) {
        s.handed++; s.inFlight = 1u;
        ASSERT_FALSE(poll(&s));
        s.confirmed++; s.inFlight = 0u;
        ASSERT_FALSE(idle(&s, 25000u));
    }
}

TEST(nothing_sent_at_all_never_trips)
{
    Sim s = start(0u, 0u, 0u, 0u);            /* a dry sweep, #1339 */
    ASSERT_FALSE(idle(&s, 300000u));
}

TEST(a_departed_client_whose_sends_fail_trips_at_the_limit)
{
    /* FIN/RST: sends keep being accepted and keep failing; in flight is often
     * 0 when polled, so the hand-off count has to carry the clock. */
    Sim s = start(0u, 0u, 0u, 0u);
    s.handed = 10u; s.confirmed = 10u;
    ASSERT_FALSE(poll(&s));
    s.handed += 30u;
    ASSERT_FALSE(poll(&s));                   /* clock starts here */
    uint32_t t0 = s.now;
    bool hit = false;
    while (!hit && s.now < t0 + 60000u) { s.handed += 30u; hit = poll(&s); }
    ASSERT_TRUE(hit);
    ASSERT_EQ(s.now - t0, LIMIT);
}

TEST(a_client_that_stops_reading_trips_at_the_limit)
{
    /* STALL: four sends stay in flight, nothing more is handed over. */
    Sim s = start(0u, 0u, 0u, 0u);
    s.handed = 40u; s.confirmed = 36u; s.inFlight = 4u;
    ASSERT_FALSE(poll(&s));
    uint32_t t0 = s.now;
    bool hit = false;
    while (!hit && s.now < t0 + 60000u) hit = poll(&s);
    ASSERT_TRUE(hit);
    ASSERT_EQ(s.now - t0, LIMIT);
}

TEST(a_client_already_stalled_when_the_sweep_starts_trips)
{
    Sim s = start(0u, 40u, 36u, 4u);          /* nothing changes after start */
    ASSERT_TRUE(idle(&s, LIMIT + 2u * POLL));
}

TEST(one_confirmation_restarts_the_clock)
{
    Sim s = start(0u, 4u, 0u, 4u);
    ASSERT_FALSE(idle(&s, LIMIT - POLL));
    s.confirmed++; s.inFlight = 3u;           /* just in time */
    ASSERT_FALSE(idle(&s, LIMIT - POLL));
    ASSERT_TRUE(idle(&s, 3u * POLL));         /* then nothing more */
}

TEST(a_trip_is_latched)
{
    Sim s = start(0u, 4u, 0u, 4u);
    ASSERT_TRUE(idle(&s, LIMIT + 2u * POLL));
    s.confirmed += 4u; s.inFlight = 0u;
    ASSERT_TRUE(poll(&s));
    ASSERT_TRUE(s.c.tripped);
}

TEST(the_tick_and_the_counters_may_wrap)
{
    Sim s = start(0xFFFFF000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u);
    s.handed++; s.confirmed++;                /* both wrap to 0 */
    ASSERT_FALSE(poll(&s));
    ASSERT_FALSE(idle(&s, 20000u));           /* the tick wraps while idle */
    s = start(0xFFFFF000u, 0xFFFFFFFFu, 5u, 0u);
    s.handed++;                               /* wraps, unconfirmed */
    ASSERT_FALSE(idle(&s, LIMIT));
    ASSERT_TRUE(idle(&s, 2u * POLL));         /* across the tick wrap */
}

int main(void)
{
    printf("#1492 -- the FINd? stall clock, spliced verbatim\n");
    printf("---------------------------------------------\n");
    RUN(a_healthy_link_never_trips);
    RUN(a_slow_healthy_sweep_below_the_flush_threshold_never_trips);
    RUN(a_slow_sweep_whose_send_is_seen_in_flight_never_trips);
    RUN(nothing_sent_at_all_never_trips);
    RUN(a_departed_client_whose_sends_fail_trips_at_the_limit);
    RUN(a_client_that_stops_reading_trips_at_the_limit);
    RUN(a_client_already_stalled_when_the_sweep_starts_trips);
    RUN(one_confirmation_restarts_the_clock);
    RUN(a_trip_is_latched);
    RUN(the_tick_and_the_counters_may_wrap);
    return TEST_SUMMARY();
}
