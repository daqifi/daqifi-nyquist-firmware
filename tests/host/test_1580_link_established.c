/*
 * #1580 r2: a link-loss episode opens only when an ESTABLISHED link is lost,
 * and closes only when a link is established again. Established means the STA
 * holds a DHCP lease (STA is DHCP-only).
 *
 * The audit (r1) found the counters keyed on the association callbacks. The
 * WINC can report CONNECTED during the 4-way handshake and then fail it, for
 * example with a wrong passphrase (#467). Each such retry then closed and
 * reopened an episode, counted a reconnect and logged a false "link restored",
 * so a credential failure read exactly like a flapping link.
 *
 * Driven through the REAL StaEventCallback and DhcpEventCallback and the REAL
 * episode block. This file reuses the #1583 test's stubs and splices by
 * including it whole, with its main() renamed and not run; the Makefile builds
 * that test first, which generates the spliced headers both use.
 */
#define main main_1583_unused
#include "test_1583_apply_connect_fail_retry.c"
#undef main

#define H 7u              /* the association handle the WINC hands back */
#define LEASE 0x0A00000Bu

/* No APPLY in flight: the window is clear and STA is started. */
static void quiet(void) {
    reset(true);
    gApplyInProgress = false;
    gApplyTeardownStartTick = 0;
    memset(&gStaLink, 0, sizeof(gStaLink));
    g_now = 50000;
}
static void connected(TickType_t at) {
    g_now = at;
    StaEventCallback(0, H, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
}
static void lease(TickType_t at) {
    g_now = at;
    DhcpEventCallback(0, LEASE);
}
static void lost(int code, TickType_t at) {
    g_now = at;
    StaEventCallback(0, H, WDRV_WINC_CONN_STATE_DISCONNECTED, (WDRV_WINC_CONN_ERROR)code);
}
/* One wrong-passphrase retry: CONNECTED during the handshake, then the
 * auth failure, with the handle the CONNECTED stored still valid. */
static void auth_fail_cycle(TickType_t at) {
    connected(at);
    ASSERT_EQ(gStateMachineContext.assocHandle, H);
    lost(T_M2M_ERR_AUTH_FAIL, at + 300);
}

/* The finding: a wrong passphrase from the start. Nothing was ever
 * established, so nothing is counted and nothing is "restored". */
TEST(auth_fail_cycles_with_no_link_count_nothing) {
    quiet();
    for (int i = 0; i < 8; i++) {
        auth_fail_cycle(50000 + 1000 * (TickType_t)i);
    }
    ASSERT_EQ(gStaLink.disconnects, 0);
    ASSERT_EQ(gStaLink.reconnects, 0);
    ASSERT_FALSE(gStaLink.episodeOpen);
    ASSERT_EQ(g_log_e, 8);        /* the 8 disconnect lines; no "link restored" */
    ASSERT_EQ(g_sent_disc, 8);    /* each is still retried */
}

/* A link that WAS up is lost, then 8 failed handshakes (say the AP's
 * passphrase changed): one episode, still open, no reconnect. */
TEST(auth_fail_cycles_after_a_loss_stay_one_open_episode) {
    quiet();
    connected(50000);
    lease(50100);
    lost(0, 60000);
    ASSERT_EQ(gStaLink.disconnects, 1);
    ASSERT_TRUE(gStaLink.episodeOpen);
    for (int i = 0; i < 8; i++) {
        auth_fail_cycle(61000 + 1000 * (TickType_t)i);
    }
    ASSERT_EQ(gStaLink.disconnects, 1);
    ASSERT_EQ(gStaLink.reconnects, 0);
    ASSERT_TRUE(gStaLink.episodeOpen);
    ASSERT_EQ(g_log_e, 9);        /* the loss and the 8 failures */
    /* and when the link really comes back, that one episode closes */
    connected(70000);
    lease(70200);
    ASSERT_EQ(gStaLink.disconnects, 1);
    ASSERT_EQ(gStaLink.reconnects, 1);
    ASSERT_EQ(gStaLink.lastReconnectMs, 10200);
    ASSERT_FALSE(gStaLink.episodeOpen);
    ASSERT_EQ(g_log_e, 10);       /* plus exactly one "link restored" */
}

/* An association that never got a lease, then lost: not a link. */
TEST(an_association_without_a_lease_opens_nothing) {
    quiet();
    connected(50000);
    lost(0, 52000);
    ASSERT_EQ(gStaLink.disconnects, 0);
    ASSERT_FALSE(gStaLink.episodeOpen);
}

/* The CONNECTED callback no longer closes anything: an episode stays open
 * until the lease, so a handshake failure in between keeps it open. */
TEST(connected_alone_does_not_close_an_episode) {
    quiet();
    connected(50000);
    lease(50100);
    lost(0, 60000);
    connected(61000);
    ASSERT_TRUE(gStaLink.episodeOpen);
    ASSERT_EQ(gStaLink.reconnects, 0);
    lease(61500);
    ASSERT_FALSE(gStaLink.episodeOpen);
    ASSERT_EQ(gStaLink.reconnects, 1);
    ASSERT_EQ(gStaLink.lastReconnectMs, 1500);
}

/* Control: a renewed lease on a link that never dropped counts nothing. */
TEST(a_renewed_lease_counts_nothing) {
    quiet();
    connected(50000);
    lease(50100);
    lease(90000);
    ASSERT_EQ(gStaLink.disconnects, 0);
    ASSERT_EQ(gStaLink.reconnects, 0);
    ASSERT_EQ(g_log_e, 0);
}

/* Control: two genuine losses of established links are two episodes. */
TEST(two_real_losses_are_two_episodes) {
    quiet();
    connected(50000); lease(50100);
    lost(0, 60000);
    connected(61000); lease(61100);
    lost(0, 70000);
    connected(72000); lease(72500);
    ASSERT_EQ(gStaLink.disconnects, 2);
    ASSERT_EQ(gStaLink.reconnects, 2);
    ASSERT_EQ(gStaLink.lastReconnectMs, 2500);
}

/* An APPLY's own teardown of an established link is not a loss: its arm
 * abandons, and its demoted disconnect opens nothing. */
TEST(an_apply_teardown_of_an_established_link_opens_nothing) {
    quiet();
    connected(50000); lease(50100);
    gApplyInProgress = true;
    g_now = 60000;
    ArmApplyTeardownDeadline();
    lost(0, 60300);
    ASSERT_EQ(g_log_i, 1);
    ASSERT_EQ(gStaLink.disconnects, 0);
    ASSERT_FALSE(gStaLink.episodeOpen);
}

/* A lease preempted across an abandon (a DEINIT or an APPLY) AFTER it read
 * the generation: the abandon wins, the old link is not marked established
 * and nothing closes. The hook is armed at the lease's first critical section
 * (the generation read) and fires at the next one, the close. */
static void abandon_now(void) { StaLinkEpisodeAbandon(); }
static void abandon_at_next_section(void) { g_preempt = abandon_now; }
TEST(a_lease_preempted_across_an_abandon_closes_nothing) {
    quiet();
    connected(50000); lease(50100);
    lost(0, 60000);
    ASSERT_TRUE(gStaLink.episodeOpen);
    connected(61000);
    g_preempt = abandon_at_next_section;
    lease(61200);
    ASSERT_EQ(g_preempt_fired, 2);  /* armed at the read, fired at the close */
    ASSERT_EQ(gStaLink.reconnects, 0);
    ASSERT_FALSE(gStaLink.episodeOpen);
    ASSERT_EQ(g_log_e, 1);          /* the loss only; no "link restored" */
    lost(0, 62000);                 /* so its loss is not an episode either */
    ASSERT_EQ(gStaLink.disconnects, 1);
}

int main(void) {
    printf("#1580 r2 an episode needs an established link (real StaEventCallback + DhcpEventCallback)\n");
    RUN(auth_fail_cycles_with_no_link_count_nothing);
    RUN(auth_fail_cycles_after_a_loss_stay_one_open_episode);
    RUN(an_association_without_a_lease_opens_nothing);
    RUN(connected_alone_does_not_close_an_episode);
    RUN(a_renewed_lease_counts_nothing);
    RUN(two_real_losses_are_two_episodes);
    RUN(an_apply_teardown_of_an_established_link_opens_nothing);
    RUN(a_lease_preempted_across_an_abandon_closes_nothing);
    return TEST_SUMMARY();
}
