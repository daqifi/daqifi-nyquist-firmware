/* ==========================================================================
 * test_1403_framing_gate.c -- issue #1403, PR #1416 audit r2
 *
 * WHAT IS UNDER TEST
 *
 * firmware/src/services/streaming.c's Streaming_BeginTransportWrite() and the
 * four wrappers that choose its mode -- THE REAL ONES, extracted verbatim by
 * the Makefile into gen_1403_framing_gate.h (streaming.c itself is not
 * host-buildable). It decides whether a SCPI transport may write in-band
 * output now:
 *
 *   - Streaming_Begin{Usb,Wifi}ErrorEcho (#1353): the "**ERROR" line. QUIET
 *     while a session is armed on this transport, or while ANOTHER task holds
 *     the session-start claim (its interface is not settled). The error stays
 *     queued, so quiet loses nothing.
 *   - Streaming_Begin{Usb,Wifi}Framing (#1403): an empty reply's line end, an
 *     unechoed error's lead, an owed ';'. QUIET only while a session is armed
 *     on this transport. A foreign claim does NOT silence it: a dropped line
 *     end is a successful reply LOST, and audit r2 found two ways to hold that
 *     claim with nothing armed on this transport -- a START on the other
 *     transport that is then rejected, and a SYSTem:STReam:THRoughput dwell
 *     streaming over the other transport, which holds it for its whole
 *     duration.
 *
 * Each row sets the stream config, the claim and its owner, then asserts the
 * decision, whether the write is counted in flight, and that the critical
 * section was entered and left exactly once.
 * ========================================================================== */

#include "test_framework.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* ---- the types and globals the extracted body names --------------------- */
typedef enum {
    StreamingInterface_USB = 0,
    StreamingInterface_WiFi = 1,
    StreamingInterface_SD = 2,
    StreamingInterface_UsbAndSd = 3,
} StreamingInterface;

typedef struct {
    bool IsEnabled;
    uint32_t Running;
    StreamingInterface ActiveInterface;
} StreamingRuntimeConfig;

#define BOARDRUNTIME_STREAMING_CONFIGURATION 7
static StreamingRuntimeConfig gCfg;
static int gCfgAsked = -1;
static const void * BoardRunTimeConfig_Get(int which) {
    gCfgAsked = which;
    return &gCfg;
}

typedef void * TaskHandle_t;
static int gUsbTask, gWifiTask;
static TaskHandle_t gSelf;
static TaskHandle_t xTaskGetCurrentTaskHandle(void) { return gSelf; }

static int gEnter, gExit;
#define taskENTER_CRITICAL() (gEnter++)
#define taskEXIT_CRITICAL() (gExit++)

static volatile uint32_t gSessionStartBusy;
static TaskHandle_t volatile gSessionStartOwner;
static volatile uint32_t gGatedCommandsInFlight;

/* THE REAL FUNCTIONS. */
#include "gen_1403_framing_gate.h"

/* ---- helpers ------------------------------------------------------------- */
enum { IDLE, ARMED };
enum { NO_CLAIM, OWN_CLAIM, FOREIGN_CLAIM };

static void setup(int armed, StreamingInterface iface, int claim) {
    memset(&gCfg, 0, sizeof(gCfg));
    gCfg.IsEnabled = (armed == ARMED);
    gCfg.ActiveInterface = iface;
    gSelf = &gUsbTask;
    gSessionStartBusy = (claim != NO_CLAIM) ? 1u : 0u;
    gSessionStartOwner = (claim == OWN_CLAIM) ? (TaskHandle_t) &gUsbTask
                                              : (TaskHandle_t) &gWifiTask;
    gGatedCommandsInFlight = 0u;
    gEnter = gExit = 0;
    gCfgAsked = -1;
}

#define EXPECT(call, want_write, want_counted) do {                         \
        bool counted = !(want_counted);                                     \
        bool got = call(&counted);                                          \
        ASSERT_EQ(got, (want_write));                                       \
        ASSERT_EQ(counted, (want_counted));                                 \
        ASSERT_EQ(gGatedCommandsInFlight, (uint32_t) ((want_counted) ? 1 : 0)); \
        ASSERT_EQ(gEnter, 1);                                               \
        ASSERT_EQ(gExit, 1);                                                \
        ASSERT_EQ(gCfgAsked, BOARDRUNTIME_STREAMING_CONFIGURATION);         \
    } while (0)

/* ---- rows ---------------------------------------------------------------- */

TEST(idle_both_gates_write_counted) {
    setup(IDLE, StreamingInterface_USB, NO_CLAIM);
    EXPECT(Streaming_BeginUsbFraming, true, true);
    setup(IDLE, StreamingInterface_USB, NO_CLAIM);
    EXPECT(Streaming_BeginUsbErrorEcho, true, true);
}

TEST(armed_on_this_transport_both_gates_quiet) {
    setup(ARMED, StreamingInterface_USB, NO_CLAIM);
    EXPECT(Streaming_BeginUsbFraming, false, false);
    setup(ARMED, StreamingInterface_USB, NO_CLAIM);
    EXPECT(Streaming_BeginUsbErrorEcho, false, false);
    setup(ARMED, StreamingInterface_WiFi, NO_CLAIM);
    EXPECT(Streaming_BeginWifiFraming, false, false);
    setup(ARMED, StreamingInterface_WiFi, NO_CLAIM);
    EXPECT(Streaming_BeginWifiErrorEcho, false, false);
}

/* The WiFi wrappers keep their modes too: a foreign claim with the USB
 * stream armed silences only the WiFi error line. */
TEST(wifi_wrappers_keep_their_modes_under_a_foreign_claim) {
    setup(ARMED, StreamingInterface_USB, FOREIGN_CLAIM);
    EXPECT(Streaming_BeginWifiFraming, true, false);
    setup(ARMED, StreamingInterface_USB, FOREIGN_CLAIM);
    EXPECT(Streaming_BeginWifiErrorEcho, false, false);
}

TEST(usb_and_sd_counts_as_usb) {
    setup(ARMED, StreamingInterface_UsbAndSd, NO_CLAIM);
    EXPECT(Streaming_BeginUsbFraming, false, false);
    setup(ARMED, StreamingInterface_UsbAndSd, NO_CLAIM);
    EXPECT(Streaming_BeginWifiFraming, true, true);
}

TEST(running_without_is_enabled_counts_as_armed) {
    setup(IDLE, StreamingInterface_USB, NO_CLAIM);
    gCfg.Running = 1u;
    EXPECT(Streaming_BeginUsbFraming, false, false);
}

TEST(armed_on_the_other_transport_both_gates_write) {
    setup(ARMED, StreamingInterface_WiFi, NO_CLAIM);
    EXPECT(Streaming_BeginUsbFraming, true, true);
    setup(ARMED, StreamingInterface_WiFi, NO_CLAIM);
    EXPECT(Streaming_BeginUsbErrorEcho, true, true);
}

/* Audit r2, informed: a START on the other transport holds the claim before
 * it validates; it may then refuse and arm nothing. */
TEST(foreign_claim_nothing_armed_framing_writes_error_stays_quiet) {
    setup(IDLE, StreamingInterface_USB, FOREIGN_CLAIM);
    EXPECT(Streaming_BeginUsbFraming, true, false);
    setup(IDLE, StreamingInterface_USB, FOREIGN_CLAIM);
    EXPECT(Streaming_BeginUsbErrorEcho, false, false);
}

/* Audit r2, blind: a THRoughput dwell streaming over WiFi holds the claim for
 * its whole duration while USB carries nothing. */
TEST(foreign_claim_armed_elsewhere_framing_writes_error_stays_quiet) {
    setup(ARMED, StreamingInterface_WiFi, FOREIGN_CLAIM);
    EXPECT(Streaming_BeginUsbFraming, true, false);
    setup(ARMED, StreamingInterface_WiFi, FOREIGN_CLAIM);
    EXPECT(Streaming_BeginUsbErrorEcho, false, false);
}

TEST(foreign_claim_armed_on_this_transport_both_gates_quiet) {
    setup(ARMED, StreamingInterface_USB, FOREIGN_CLAIM);
    EXPECT(Streaming_BeginUsbFraming, false, false);
    setup(ARMED, StreamingInterface_USB, FOREIGN_CLAIM);
    EXPECT(Streaming_BeginUsbErrorEcho, false, false);
}

TEST(own_claim_both_gates_write_uncounted) {
    setup(IDLE, StreamingInterface_USB, OWN_CLAIM);
    EXPECT(Streaming_BeginUsbFraming, true, false);
    setup(IDLE, StreamingInterface_USB, OWN_CLAIM);
    EXPECT(Streaming_BeginUsbErrorEcho, true, false);
}

int main(void) {
    RUN(idle_both_gates_write_counted);
    RUN(armed_on_this_transport_both_gates_quiet);
    RUN(usb_and_sd_counts_as_usb);
    RUN(running_without_is_enabled_counts_as_armed);
    RUN(armed_on_the_other_transport_both_gates_write);
    RUN(foreign_claim_nothing_armed_framing_writes_error_stays_quiet);
    RUN(foreign_claim_armed_elsewhere_framing_writes_error_stays_quiet);
    RUN(foreign_claim_armed_on_this_transport_both_gates_quiet);
    RUN(own_claim_both_gates_write_uncounted);
    RUN(wifi_wrappers_keep_their_modes_under_a_foreign_claim);
    return TEST_SUMMARY();
}
