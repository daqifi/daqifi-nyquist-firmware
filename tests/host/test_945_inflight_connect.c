/*
 * #945 r1: an ENAbled 0 + APPLY must also stop a STA whose connect is still
 * in flight, and the disconnect a disable causes must not read as a link loss.
 *
 * [3] The disable's BSSDisconnect cannot cancel a connect in flight: the WINC
 * driver returns REQUEST_ERROR without sending anything while isConnected is
 * false (wdrv_winc_sta.c, WDRV_WINC_BSSDisconnect), and m2m_wifi.h documents
 * a disconnect outside the connected state as having no effect. The chip then
 * associates AFTER the disable, and its CONNECTED arrives with STA_STARTED
 * clear. StaEventCallback used to drop it silently, leaving the radio
 * associated while ENAbled? read 0. It now disconnects that association when
 * WiFi is disabled, inside the teardown window.
 *
 * [0] The stop runs WITHOUT the APPLY gate, and the gated
 * ArmApplyTeardownDeadline arms nothing then. ArmTeardownWindow is the
 * ungated arm; the disable branch's use of it is pinned by
 * check_945_disable_guard.py (the REINIT handler is not host-compilable).
 *
 * Driven through the REAL StaEventCallback, ArmTeardownWindow and
 * ArmApplyTeardownDeadline, by including the #1583 test whole (its stubs and
 * splices), with its main() renamed and not run.
 */
#define main main_1583_unused
#include "test_1583_apply_connect_fail_retry.c"
#undef main

#define H 7u

/* No APPLY in flight and no window: the state a stop leaves. */
static void stopped(bool enabled) {
    reset(false);                       /* STA_STARTED clear: the stop cleared it */
    gApplyInProgress = false;
    gApplyTeardownStartTick = 0;
    g_settings.isEnabled = enabled;
    g_now = 50000;
}
static void connected(TickType_t at) {
    g_now = at;
    StaEventCallback(0, H, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
}

/* [3] the defect: the in-flight connect completes after the disable. */
TEST(an_association_completed_after_disable_is_disconnected) {
    stopped(false);
    connected(50010);
    ASSERT_EQ(g_bss_disc_calls, 1);
    ASSERT_TRUE(g_bss_disc_window_armed);  /* armed BEFORE the request */
    ASSERT_EQ(g_sent_conn, 0);             /* never taken as a link */
    ASSERT_EQ(g_log_i, 1);
    ASSERT_EQ(g_log_e, 0);
}

/* ...and the disconnect it causes is the teardown's, not a link loss. */
TEST(the_disconnect_it_causes_is_demoted_and_not_retried) {
    stopped(false);
    connected(50010);
    disconnect(0, 50010 + 300);
    ASSERT_EQ(g_sent_teardown, 1);
    ASSERT_EQ(g_sent_disc, 0);
    ASSERT_EQ(g_log_e, 0);
    ASSERT_FALSE(error_is_retried());
}

/* A refused request logs nothing claiming it was dropped. */
TEST(a_refused_disconnect_logs_no_drop) {
    stopped(false);
    g_bss_disc_ret = WDRV_WINC_STATUS_NOT_OPEN;
    connected(50010);
    ASSERT_EQ(g_bss_disc_calls, 1);
    ASSERT_EQ(g_log_i, 0);
    ASSERT_EQ(g_sent_conn, 0);
}

/* Control: enabled with STA_STARTED clear is a mode switch or reconfigure,
 * which issues its own disconnect or connect. Unchanged: ignored. */
TEST(control_an_enabled_mode_switch_still_just_ignores_it) {
    stopped(true);
    connected(50010);
    ASSERT_EQ(g_bss_disc_calls, 0);
    ASSERT_EQ(gApplyTeardownStartTick, 0);
    ASSERT_EQ(g_sent_conn, 0);
    ASSERT_EQ(g_log_i, 0);
}

/* Control: a normal STA connect is untouched. */
TEST(control_a_started_sta_connects_normally) {
    stopped(true);
    gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_STA_STARTED;
    connected(50010);
    ASSERT_EQ(g_bss_disc_calls, 0);
    ASSERT_EQ(g_sent_conn, 1);
}

/* Control: no settings yet (before the first Init) touches nothing. */
TEST(control_no_settings_touches_nothing) {
    stopped(false);
    gStateMachineContext.pWifiSettings = NULL;
    connected(50010);
    ASSERT_EQ(g_bss_disc_calls, 0);
    ASSERT_EQ(gApplyTeardownStartTick, 0);
}

/* [0] the ungated arm opens the window with no APPLY in flight, so the
 * stop's own code-0 disconnect is demoted... */
TEST(the_ungated_arm_demotes_a_stops_disconnect_without_the_gate) {
    stopped(false);
    gStateMachineContext.eventFlags.value = 0;
    ArmTeardownWindow();
    ASSERT_TRUE(gApplyTeardownStartTick != 0);
    disconnect(0, 50000 + 500);
    ASSERT_EQ(g_sent_teardown, 1);
    ASSERT_EQ(g_log_e, 0);
    ASSERT_FALSE(error_is_retried());
}

/* ...which the gated arm does not: the disable branch must use the ungated
 * one (pinned by check_945_disable_guard.py). */
TEST(the_gated_arm_arms_nothing_without_the_gate) {
    stopped(false);
    ArmApplyTeardownDeadline();
    ASSERT_EQ(gApplyTeardownStartTick, 0);
    disconnect(0, 50000 + 500);
    ASSERT_EQ(g_sent_disc, 1);
    ASSERT_EQ(g_log_e, 1);
    ASSERT_TRUE(error_is_retried());
}

/* An ENAbled 1 + APPLY inside the stop's window: its new connect failing
 * with a nonzero code still ends the window and is retried (#1583). */
TEST(a_reenable_whose_connect_fails_inside_the_window_is_retried) {
    stopped(false);
    ArmTeardownWindow();
    g_settings.isEnabled = true;
    gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_STA_STARTED;
    disconnect(T_M2M_ERR_AUTH_FAIL, 50000 + 900);
    ASSERT_EQ(g_sent_disc, 1);
    ASSERT_TRUE(error_is_retried());
}

int main(void) {
    printf("#945 r1 in-flight connect stop and ungated teardown window (real StaEventCallback)\n");
    RUN(an_association_completed_after_disable_is_disconnected);
    RUN(the_disconnect_it_causes_is_demoted_and_not_retried);
    RUN(a_refused_disconnect_logs_no_drop);
    RUN(control_an_enabled_mode_switch_still_just_ignores_it);
    RUN(control_a_started_sta_connects_normally);
    RUN(control_no_settings_touches_nothing);
    RUN(the_ungated_arm_demotes_a_stops_disconnect_without_the_gate);
    RUN(the_gated_arm_arms_nothing_without_the_gate);
    RUN(a_reenable_whose_connect_fails_inside_the_window_is_retried);
    return TEST_SUMMARY();
}
