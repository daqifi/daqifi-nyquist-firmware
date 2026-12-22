/*
 * #1536: START's own interface choice must not outlive it as the user's.
 *
 * Compiles the REAL decisions (StreamIfaceChoice.h, included as-is) and drives
 * them through sequences of START, STOP and SYST:STR:INT, with the same writes
 * SCPIInterface.c makes. check_1536_stream_iface_wiring.py pins those writes.
 */
#include <stdio.h>
#include "test_framework.h"
#include "../../firmware/src/services/SCPI/StreamIfaceChoice.h"

#define USB  StreamingInterface_USB
#define WIFI StreamingInterface_WiFi
#define SD   StreamingInterface_SD
#define BOTH StreamingInterface_UsbAndSd

typedef struct { StreamingInterface stored; bool adopted; bool live; } Board;

static const Board BOOT = { USB, false, false };

/* An accepted START: where it streams, and what it leaves behind. */
static StreamingInterface start(Board *b, StreamingInterface caller)
{
    StreamingInterface to = StreamIface_ForStart(b->stored, b->adopted, b->live,
                                                 caller);
    b->adopted = StreamIface_AdoptedAfterStart(b->stored, b->adopted, to);
    b->stored = to;
    b->live = true;
    return to;
}

static void stop(Board *b) { b->live = false; }

static void user_sets(Board *b, StreamingInterface iface)
{
    b->stored = iface;
    b->adopted = false;
}

/* A START refused after it published: SCPI_UnpublishStartInterface. */
static void refused_start(Board *b, StreamingInterface caller)
{
    StreamingInterface before = b->stored;
    StreamingInterface to = start(b, caller);
    b->live = false;
    if (to != before) {
        b->stored = before;
        b->adopted = StreamIface_AdoptedAfterRestore(before);
    }
}

TEST(usb_start_after_wifi_start_streams_on_usb)
{
    Board b = BOOT;
    ASSERT_EQ(WIFI, start(&b, WIFI));
    stop(&b);
    ASSERT_EQ(WIFI, b.stored);          /* the query still reads 1 */
    ASSERT_EQ(USB, start(&b, USB));     /* #1536: was WIFI */
}

TEST(wifi_start_repeats_on_wifi_and_stays_adopted)
{
    Board b = BOOT;
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ(WIFI, start(&b, WIFI));
        stop(&b);
    }
    ASSERT_EQ(USB, start(&b, USB));
}

TEST(user_set_wifi_is_kept_for_a_usb_start)
{
    Board b = BOOT;
    user_sets(&b, WIFI);
    ASSERT_EQ(WIFI, start(&b, USB));
    stop(&b);
    ASSERT_EQ(WIFI, start(&b, WIFI));
    stop(&b);
    ASSERT_EQ(WIFI, start(&b, USB));
}

TEST(user_confirming_an_adopted_wifi_makes_it_theirs)
{
    Board b = BOOT;
    start(&b, WIFI);
    stop(&b);
    user_sets(&b, WIFI);                /* same value, now chosen */
    ASSERT_EQ(WIFI, start(&b, USB));
    stop(&b);
    ASSERT_EQ(WIFI, start(&b, USB));
}

TEST(sd_choices_are_kept_for_both_connections)
{
    const StreamingInterface choices[] = { SD, BOTH };
    for (int i = 0; i < 2; i++) {
        Board b = BOOT;
        start(&b, WIFI);
        stop(&b);
        user_sets(&b, choices[i]);
        ASSERT_EQ(choices[i], start(&b, WIFI));
        stop(&b);
        ASSERT_EQ(choices[i], start(&b, USB));
    }
}

TEST(usb_restart_of_a_live_wifi_stream_stays_on_wifi)
{
    Board b = BOOT;
    start(&b, WIFI);
    ASSERT_EQ(WIFI, start(&b, USB));    /* no stop in between */
    stop(&b);
    ASSERT_EQ(USB, start(&b, USB));     /* and it was not made the user's */
}

TEST(wifi_restart_of_a_live_usb_stream_moves_to_wifi_as_before)
{
    Board b = BOOT;
    ASSERT_EQ(USB, start(&b, USB));
    ASSERT_EQ(WIFI, start(&b, WIFI));
}

TEST(refused_start_leaves_the_memory_as_it_was)
{
    Board b = BOOT;                     /* never set */
    refused_start(&b, WIFI);
    ASSERT_EQ(USB, b.stored);
    ASSERT_FALSE(b.adopted);

    start(&b, WIFI);                    /* adopted WiFi */
    stop(&b);
    refused_start(&b, USB);
    ASSERT_EQ(WIFI, b.stored);
    ASSERT_TRUE(b.adopted);
    refused_start(&b, WIFI);
    ASSERT_TRUE(b.adopted);
    ASSERT_EQ(USB, start(&b, USB));
    stop(&b);

    user_sets(&b, WIFI);                /* the user's WiFi */
    refused_start(&b, USB);
    refused_start(&b, WIFI);
    ASSERT_FALSE(b.adopted);
    ASSERT_EQ(WIFI, start(&b, USB));
}

int main(void)
{
    RUN(usb_start_after_wifi_start_streams_on_usb);
    RUN(wifi_start_repeats_on_wifi_and_stays_adopted);
    RUN(user_set_wifi_is_kept_for_a_usb_start);
    RUN(user_confirming_an_adopted_wifi_makes_it_theirs);
    RUN(sd_choices_are_kept_for_both_connections);
    RUN(usb_restart_of_a_live_wifi_stream_stays_on_wifi);
    RUN(wifi_restart_of_a_live_usb_stream_moves_to_wifi_as_before);
    RUN(refused_start_leaves_the_memory_as_it_was);
    return test_summary();
}
