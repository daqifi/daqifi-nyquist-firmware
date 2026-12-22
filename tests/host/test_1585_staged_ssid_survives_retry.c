/* ==========================================================================
 * test_1585_staged_ssid_survives_retry.c -- issue #1585
 *
 * WHAT WAS WRONG
 *
 * ApplyDefaultSuffixAndDeviceName() runs on every WiFi INIT and REINIT, and a
 * failed connect's retry is a REINIT. It copied the live ssid and hostName into
 * the runtime config unconditionally. The runtime config is the STAGING copy:
 * LAN:SSID writes it, and APPLY and SAVE read it. So while the board retried a
 * wrong SSID, each retry put that SSID back over a correction the user had
 * staged but not yet applied, and the next APPLY re-applied the wrong one.
 * There was no error, and SSID? read the old value.
 *
 * WHAT THIS RUNS
 *
 * The REAL ApplyDefaultSuffixAndDeviceName, spliced verbatim out of
 * wifi_manager.c by the Makefile, against stubs for the settings structs, the
 * runtime-config getter, the critical section and the WINC device-name call.
 * The properties:
 *
 *   - a value the user has staged survives a retry (ssid and hostName);
 *   - the bare default "DAQiFi" is still suffixed, in the live AND the staged
 *     copy (the #209 behaviour the sync exists for);
 *   - a field is synced only when it was suffixed just now and the staged
 *     value is still the bare default; each field is decided on its own;
 *   - the staged copy is written only inside a critical section.
 *
 * ON UNMODIFIED origin/main the staged value is overwritten by the live one,
 * so the survival cases fail.
 * ========================================================================== */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"

/* ---- real sizes (wdrv_winc_common.h, socket.h, m2m_types.h) ---- */
#define WDRV_WINC_MAX_SSID_LEN 32U
#define WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN 64
#define M2M_DEVICE_NAME_MAX 48

typedef struct { uint8_t addr[6]; } WDRV_WINC_MAC_ADDR;
typedef struct {
    char ssid[WDRV_WINC_MAX_SSID_LEN + 1];
    char hostName[WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN + 1];
    WDRV_WINC_MAC_ADDR macAddr;
} wifi_manager_settings_t;

typedef int DRV_HANDLE;
#define DRV_HANDLE_INVALID (-1)
typedef struct {
    wifi_manager_settings_t *pWifiSettings;
    DRV_HANDLE wdrvHandle;
} stateMachineInst_t;

typedef enum { WDRV_WINC_STATUS_OK = 0 } WDRV_WINC_STATUS;
static char g_devname[M2M_DEVICE_NAME_MAX];
static WDRV_WINC_STATUS WDRV_WINC_InfoDeviceNameSet(DRV_HANDLE h, const char *n) {
    (void)h; strncpy(g_devname, n, sizeof(g_devname) - 1); return WDRV_WINC_STATUS_OK;
}
#define LOG_E(...) ((void)0)

/* ---- the staging copy, and a critical section that records writes ---- */
enum { BOARDRUNTIME_WIFI_SETTINGS = 7 };
/* g_snap is the staged copy as last seen with no section held.  A change
 * found at a section's entry, or after the call returns, was made outside
 * any section. */
static wifi_manager_settings_t g_live, g_staged, g_snap;
static int g_depth, g_unguarded_write, g_sections;
static void *BoardRunTimeConfig_Get(int which) {
    return (which == BOARDRUNTIME_WIFI_SETTINGS) ? &g_staged : NULL;
}
static void cs_enter(void) {
    if (g_depth == 0 && memcmp(&g_snap, &g_staged, sizeof(g_snap)) != 0) g_unguarded_write++;
    g_depth++; g_sections++;
}
static void cs_exit(void) {
    g_depth--;
    if (g_depth == 0) g_snap = g_staged;
}
#define taskENTER_CRITICAL() cs_enter()
#define taskEXIT_CRITICAL()  cs_exit()

static char gDefaultNameSuffix[6];
static volatile bool gDefaultNameSuffixKnown = false;

#include "gen_1585_fn.h"

/* ---- helpers ---- */
static stateMachineInst_t g_inst;
static void setup(const char *liveSsid, const char *liveHost,
                  const char *stagedSsid, const char *stagedHost) {
    memset(&g_live, 0, sizeof(g_live));
    memset(&g_staged, 0, sizeof(g_staged));
    strcpy(g_live.ssid, liveSsid);     strcpy(g_live.hostName, liveHost);
    strcpy(g_staged.ssid, stagedSsid); strcpy(g_staged.hostName, stagedHost);
    const uint8_t mac[6] = { 0x00, 0x11, 0x22, 0x33, 0xA1, 0xB2 };
    memcpy(g_live.macAddr.addr, mac, 6);
    g_inst.pWifiSettings = &g_live;
    g_inst.wdrvHandle = 3;
    g_depth = 0; g_unguarded_write = 0; g_sections = 0;
    gDefaultNameSuffixKnown = false;
    memset(g_devname, 0, sizeof(g_devname));
}
/* A retry: the function as INIT and REINIT call it. */
static void retry(void) {
    g_snap = g_staged;
    ApplyDefaultSuffixAndDeviceName(&g_inst);
    if (memcmp(&g_snap, &g_staged, sizeof(g_snap)) != 0) g_unguarded_write++;
}

/* ---- cases ---- */
TEST(a_staged_ssid_survives_a_retry) {
    setup("wrong-ssid", "host-a", "fixed-ssid", "host-a");
    retry();
    ASSERT_TRUE(strcmp(g_staged.ssid, "fixed-ssid") == 0);
    ASSERT_TRUE(strcmp(g_live.ssid, "wrong-ssid") == 0);   /* live untouched */
}

TEST(a_staged_hostname_survives_a_retry) {
    setup("lab", "old-host", "lab", "new-host");
    retry();
    ASSERT_TRUE(strcmp(g_staged.hostName, "new-host") == 0);
}

TEST(a_staged_ssid_survives_repeated_retries) {
    setup("wrong-ssid", "h", "fixed-ssid", "h");
    for (int k = 0; k < 5; k++) retry();
    ASSERT_TRUE(strcmp(g_staged.ssid, "fixed-ssid") == 0);
}

TEST(the_bare_default_is_suffixed_in_both_copies) {
    setup("DAQiFi", "DAQiFi", "DAQiFi", "DAQiFi");
    retry();
    ASSERT_TRUE(strcmp(g_live.ssid, "DAQiFi-A1B2") == 0);
    ASSERT_TRUE(strcmp(g_live.hostName, "DAQiFi-A1B2") == 0);
    ASSERT_TRUE(strcmp(g_staged.ssid, "DAQiFi-A1B2") == 0);
    ASSERT_TRUE(strcmp(g_staged.hostName, "DAQiFi-A1B2") == 0);
    ASSERT_TRUE(gDefaultNameSuffixKnown);
    ASSERT_TRUE(strcmp(g_devname, "DAQiFi-A1B2") == 0);
}

TEST(a_value_staged_over_the_default_survives_the_suffixing) {
    /* The default was applied; the user has since staged their own SSID. */
    setup("DAQiFi", "DAQiFi", "my-lab", "DAQiFi");
    retry();
    ASSERT_TRUE(strcmp(g_live.ssid, "DAQiFi-A1B2") == 0);
    ASSERT_TRUE(strcmp(g_staged.ssid, "my-lab") == 0);
    ASSERT_TRUE(strcmp(g_staged.hostName, "DAQiFi-A1B2") == 0);  /* decided on its own */
}

TEST(the_bare_default_staged_while_live_is_suffixed_is_left_alone) {
    /* Live is already suffixed (no append now); the user staged bare "DAQiFi". */
    setup("DAQiFi-A1B2", "DAQiFi-A1B2", "DAQiFi", "DAQiFi");
    retry();
    ASSERT_TRUE(strcmp(g_staged.ssid, "DAQiFi") == 0);
    ASSERT_TRUE(strcmp(g_staged.hostName, "DAQiFi") == 0);
}

/* hostName is decided on its own: suffixed now, but the user staged a name. */
TEST(a_hostname_staged_over_the_default_survives_the_suffixing) {
    setup("lab", "DAQiFi", "lab", "my-host");
    retry();
    ASSERT_TRUE(strcmp(g_live.hostName, "DAQiFi-A1B2") == 0);
    ASSERT_TRUE(strcmp(g_staged.hostName, "my-host") == 0);
}

/* Only the hostName is suffixed now: it is synced, the SSID is not touched. */
TEST(only_the_hostname_suffixed_syncs_only_the_hostname) {
    setup("lab", "DAQiFi", "lab", "DAQiFi");
    retry();
    ASSERT_TRUE(strcmp(g_staged.hostName, "DAQiFi-A1B2") == 0);
    ASSERT_TRUE(strcmp(g_staged.ssid, "lab") == 0);
}

/* Only the SSID is suffixed now; a bare-default staged hostName whose live
 * value was suffixed earlier is left alone. */
TEST(only_the_ssid_suffixed_leaves_a_staged_bare_hostname_alone) {
    setup("DAQiFi", "DAQiFi-A1B2", "DAQiFi", "DAQiFi");
    retry();
    ASSERT_TRUE(strcmp(g_staged.ssid, "DAQiFi-A1B2") == 0);
    ASSERT_TRUE(strcmp(g_staged.hostName, "DAQiFi") == 0);
}

TEST(the_staged_copy_changes_only_inside_a_critical_section) {
    setup("DAQiFi", "DAQiFi", "DAQiFi", "DAQiFi");
    wifi_manager_settings_t before = g_staged;
    retry();
    ASSERT_TRUE(memcmp(&before, &g_staged, sizeof(before)) != 0);   /* it did write */
    ASSERT_TRUE(g_sections > 0);
    ASSERT_EQ(g_unguarded_write, 0);
    ASSERT_EQ(g_depth, 0);
}

int main(void) {
    RUN(a_staged_ssid_survives_a_retry);
    RUN(a_staged_hostname_survives_a_retry);
    RUN(a_staged_ssid_survives_repeated_retries);
    RUN(the_bare_default_is_suffixed_in_both_copies);
    RUN(a_value_staged_over_the_default_survives_the_suffixing);
    RUN(the_bare_default_staged_while_live_is_suffixed_is_left_alone);
    RUN(a_hostname_staged_over_the_default_survives_the_suffixing);
    RUN(only_the_hostname_suffixed_syncs_only_the_hostname);
    RUN(only_the_ssid_suffixed_leaves_a_staged_bare_hostname_alone);
    RUN(the_staged_copy_changes_only_inside_a_critical_section);
    return TEST_SUMMARY();
}
