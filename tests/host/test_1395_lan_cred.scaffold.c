/* ==========================================================================
 * test_1395_lan_cred.scaffold.c -- the REAL LAN:SSID / LAN:PASs setters driven
 * through the REAL libscpi lexer and parser on LITERAL input lines (#1395).
 *
 * NOT compiled directly. `check_1395_lan_cred.py` fills the `@@FUNCS@@`
 * placeholder with the functions EXTRACTED VERBATIM from SCPILAN.c
 * (SCPI_SafeParamString, the setters, PASSCHECK?'s SCPI_LANPasskeyGet and
 * whatever helper the revision has), and links them against the vendored
 * libscpi sources, as the #999 and fw#1265 host tests do. A line goes in
 * through SCPI_Input -> SCPI_Parse, so the preliminary parser, SCPI_Parameter,
 * SCPI_ParamCharacters and the error queue are production code.
 *
 * WHY THROUGH THE PARSER: what a quote inside a value, or a second parameter,
 * does is decided by libscpi BEFORE and AFTER the callback (the preliminary
 * parser; processCommand's unread-parameter check). A stub of SCPI_Parameter
 * could only replay what its author believed.
 *
 * Only the firmware side is stubbed: the runtime WiFi settings and the WINC
 * constants, whose values are pinned below against the vendor headers by
 * check_1395_lan_cred.py. WHAT IT DOES NOT ESTABLISH: SAVE, APPLY, the WINC
 * join itself, and the USB/TCP framing.
 * ========================================================================== */
#include "test_framework.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "scpi/scpi.h"

/* Values read out of the vendor headers by check_1395_lan_cred.py and passed
 * with -D, so a changed header cannot leave this test on stale bounds. */
#ifndef WDRV_WINC_MAX_SSID_LEN
#error "WDRV_WINC_MAX_SSID_LEN must come from wdrv_winc_common.h"
#endif
#ifndef WDRV_WINC_PSK_LEN
#error "WDRV_WINC_PSK_LEN must come from wdrv_winc_common.h"
#endif
#ifndef M2M_MIN_PSK_LEN
#error "M2M_MIN_PSK_LEN must come from m2m_types.h"
#endif
#ifndef M2M_MAX_PSK_LEN
#error "M2M_MAX_PSK_LEN must come from m2m_types.h"
#endif

typedef enum {
    WIFI_MANAGER_SECURITY_MODE_OPEN,
    WIFI_MANAGER_SECURITY_MODE_WEP_40,
    WIFI_MANAGER_SECURITY_MODE_WEP_104,
    WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE,
    WIFI_MANAGER_SECURITY_MODE_WPA_DEPRECATED,
} wifi_manager_securityMode_t;

typedef struct {
    char ssid[WDRV_WINC_MAX_SSID_LEN + 1];
    wifi_manager_securityMode_t securityMode;
    uint8_t passKeyLength;
    char passKey[WDRV_WINC_PSK_LEN + 1];
} wifi_manager_settings_t;

enum { BOARDRUNTIME_WIFI_SETTINGS = 1 };
static wifi_manager_settings_t gWifi;
__attribute__((unused)) static void *BoardRunTimeConfig_Get(int which) {
    (void) which;
    return &gWifi;
}

/* ======================= REAL TEXT, extracted verbatim ===================== */
/*@@FUNCS@@*/

/* ---- the real parser around it ------------------------------------------ */
static char gOut[256];
static size_t gOutLen;
static size_t TestWrite(scpi_t *c, const char *d, size_t l) {
    (void) c;
    if (gOutLen + l < sizeof gOut) {
        memcpy(gOut + gOutLen, d, l);
        gOutLen += l;
        gOut[gOutLen] = '\0';
    }
    return l;
}
static int TestError(scpi_t *c, int_fast16_t e) { (void) c; (void) e; return 0; }
static scpi_result_t TestControl(scpi_t *c, scpi_ctrl_name_t n, scpi_reg_val_t v) {
    (void) c; (void) n; (void) v;
    return SCPI_RES_OK;
}
static scpi_result_t TestFlush(scpi_t *c) { (void) c; return SCPI_RES_OK; }
static scpi_interface_t gIface = {
    .error = TestError, .write = TestWrite, .control = TestControl,
    .flush = TestFlush, .reset = NULL,
};
static const scpi_command_t gCmds[] = {
    {.pattern = "SYSTem:COMMunicate:LAN:SSID", .callback = SCPI_LANSsidSet},
    {.pattern = "SYSTem:COMMunicate:LAN:PASs", .callback = SCPI_LANPasskeySet},
    {.pattern = "SYSTem:COMMunicate:LAN:PASSCHECK?", .callback = SCPI_LANPasskeyGet},
    SCPI_CMD_LIST_END,
};
static const scpi_unit_def_t gUnits[] = { SCPI_UNITS_LIST_END, };
static scpi_t gCtx;
static char gInBuf[512];
static scpi_error_t gErrQ[17];

#define MAX_ERRS 8
static int gErrCodes[MAX_ERRS];
static int gErrCount;

#define OLD_SSID "OldNet"
#define OLD_PASS "old-pass-1234"

static void reset(void) {
    memset(&gWifi, 0, sizeof gWifi);
    snprintf(gWifi.ssid, sizeof gWifi.ssid, "%s", OLD_SSID);
    gWifi.securityMode = WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE;
    snprintf(gWifi.passKey, sizeof gWifi.passKey, "%s", OLD_PASS);
    gWifi.passKeyLength = (uint8_t) strlen(OLD_PASS);
    memset(gErrQ, 0, sizeof gErrQ);
    gOutLen = 0;
    gOut[0] = '\0';
    SCPI_Init(&gCtx, gCmds, &gIface, gUnits, "TEST", "1395", "0", "00-00",
              gInBuf, sizeof gInBuf, gErrQ, 17);
}

/* One literal line, CRLF-terminated as the transports pass it, then drain the
 * real error queue. */
static void feed(const char *line) {
    char buf[300];
    size_t n = strlen(line);
    memcpy(buf, line, n);
    memcpy(buf + n, "\r\n", 2);
    SCPI_Input(&gCtx, buf, (int) (n + 2));
    gErrCount = 0;
    while (SCPI_ErrorCount(&gCtx) > 0 && gErrCount < MAX_ERRS) {
        scpi_error_t e;
        SCPI_ErrorPop(&gCtx, &e);
        gErrCodes[gErrCount++] = e.error_code;
    }
}

static bool has_err(int code) {
    for (int i = 0; i < gErrCount; i++) {
        if (gErrCodes[i] == code) {
            return true;
        }
    }
    return false;
}

static void expect_pass_unchanged(void) {
    ASSERT_EQ((int) gWifi.passKeyLength, (int) strlen(OLD_PASS));
    ASSERT_TRUE(strcmp(gWifi.passKey, OLD_PASS) == 0);
}
static void expect_ssid_unchanged(void) {
    ASSERT_TRUE(strcmp(gWifi.ssid, OLD_SSID) == 0);
}
static void expect_pass_staged(const char *v) {
    ASSERT_EQ(gErrCount, 0);
    ASSERT_EQ((int) gWifi.passKeyLength, (int) strlen(v));
    ASSERT_TRUE(strcmp(gWifi.passKey, v) == 0);
}

#define PAS  "SYSTem:COMMunicate:LAN:PASs "
#define SSID "SYSTem:COMMunicate:LAN:SSID "

static const char HEX64[] =
    "0123456789abcdefABCDEF0123456789abcdef0123456789ABCDEF0123456789";
static const char NOTHEX64[] =
    "0123456789abcdefABCDEF0123456789abcdef0123456789ABCDEF012345678g";
/* both ends of the 802.11i passphrase charset (32 ' ' and 126 '~') */
static const char C63[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ01234567 ~!";
static const char C65[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!@#";

static void feed_pas(const char *value) {
    char line[200];
    snprintf(line, sizeof line, PAS "\"%s\"", value);
    feed(line);
}

/* ============================== the cases ================================== */

/* the issue's input: WPA cannot join with fewer than 8 characters */
TEST(a_7_character_passphrase_is_refused_with_224_and_stages_nothing) {
    reset();
    feed_pas("short77");
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
    expect_pass_unchanged();
}

TEST(a_1_character_passphrase_is_refused_with_224) {
    reset();
    feed_pas("x");
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
    expect_pass_unchanged();
}

TEST(an_8_character_passphrase_is_staged) {
    reset();
    feed_pas("eight888");
    expect_pass_staged("eight888");
}

TEST(a_63_character_passphrase_is_staged) {
    reset();
    ASSERT_EQ((int) strlen(C63), 63);
    feed_pas(C63);
    expect_pass_staged(C63);
}

/* exactly 64 is a raw PSK: the driver hands it to the WINC as hex */
TEST(a_64_hex_digit_raw_psk_is_staged) {
    reset();
    ASSERT_EQ((int) strlen(HEX64), 64);
    feed_pas(HEX64);
    expect_pass_staged(HEX64);
}

TEST(a_64_character_key_that_is_not_hex_is_refused_with_224) {
    reset();
    ASSERT_EQ((int) strlen(NOTHEX64), 64);
    feed_pas(NOTHEX64);
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
    expect_pass_unchanged();
}

/* longer than the buffer: refused before any length rule, as on main */
TEST(a_65_character_value_stages_nothing) {
    reset();
    ASSERT_EQ((int) strlen(C65), 65);
    feed_pas(C65);
    ASSERT_TRUE(gErrCount >= 1);
    expect_pass_unchanged();
}

/* a valid-length first parameter, so only the sole-parameter rule can catch it */
TEST(a_second_parameter_to_pas_is_refused_with_108_and_stages_nothing) {
    reset();
    feed(PAS "\"pa55word99\",\"x\"");
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_PARAMETER_NOT_ALLOWED);
    expect_pass_unchanged();
}

TEST(a_second_parameter_to_ssid_is_refused_with_108_and_stages_nothing) {
    reset();
    feed(SSID "\"lab\",\"x\"");
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], SCPI_ERROR_PARAMETER_NOT_ALLOWED);
    expect_ssid_unchanged();
}

/* the issue's quote inputs: the value is cut at the quote, then the rest does
 * not lex as a parameter list */
TEST(a_quote_inside_the_passphrase_stages_nothing) {
    reset();
    feed(PAS "\"pa\"ss;word\"");
    ASSERT_TRUE(gErrCount >= 1);
    expect_pass_unchanged();
}

TEST(a_quote_inside_the_ssid_stages_nothing) {
    reset();
    feed(SSID "\"Lab \"B\" 2.4\"");
    ASSERT_TRUE(gErrCount >= 1);
    expect_ssid_unchanged();
}

/* `"pa";...` is two well-formed commands to libscpi, so the first one is held
 * to the length rule like any other passphrase */
TEST(a_value_ended_by_a_quote_then_a_semicolon_is_held_to_the_length_rule) {
    reset();
    feed(PAS "\"pa\";word\"");
    ASSERT_TRUE(has_err(SCPI_ERROR_ILLEGAL_PARAMETER_VALUE));
    expect_pass_unchanged();
}

TEST(a_trailing_comma_stages_nothing) {
    reset();
    feed(PAS "\"pa55word99\",");
    ASSERT_TRUE(gErrCount >= 1);
    expect_pass_unchanged();
    reset();
    feed(SSID "\"lab\",");
    ASSERT_TRUE(gErrCount >= 1);
    expect_ssid_unchanged();
}

TEST(a_well_formed_ssid_is_staged) {
    reset();
    feed(SSID "\"Lab B 2.4\"");
    ASSERT_EQ(gErrCount, 0);
    ASSERT_TRUE(strcmp(gWifi.ssid, "Lab B 2.4") == 0);
}

/* shorter than the old one: the new value's NUL must land too */
TEST(a_shorter_ssid_replaces_a_longer_one_whole) {
    reset();
    feed(SSID "\"Ab\"");
    ASSERT_EQ(gErrCount, 0);
    ASSERT_TRUE(strcmp(gWifi.ssid, "Ab") == 0);
}

TEST(a_32_character_ssid_is_staged_and_33_stages_nothing) {
    reset();
    feed(SSID "\"abcdefghijklmnopqrstuvwxyz012345\"");
    ASSERT_EQ(gErrCount, 0);
    ASSERT_TRUE(strcmp(gWifi.ssid, "abcdefghijklmnopqrstuvwxyz012345") == 0);
    reset();
    feed(SSID "\"abcdefghijklmnopqrstuvwxyz0123456\"");
    ASSERT_TRUE(gErrCount >= 1);
    expect_ssid_unchanged();
}

/* empty values: refused before the length rule, as on main */
TEST(an_empty_passphrase_stages_nothing) {
    reset();
    feed_pas("");
    ASSERT_TRUE(gErrCount >= 1);
    expect_pass_unchanged();
}

TEST(an_empty_passphrase_on_an_open_network_stages_nothing) {
    reset();
    gWifi.securityMode = WIFI_MANAGER_SECURITY_MODE_OPEN;
    feed_pas("");
    ASSERT_TRUE(gErrCount >= 1);
    expect_pass_unchanged();
}

TEST(an_empty_ssid_stages_nothing) {
    reset();
    feed(SSID "\"\"");
    ASSERT_TRUE(gErrCount >= 1);
    expect_ssid_unchanged();
}

/* the pre-existing gate is unchanged: no passphrase on an open network */
TEST(a_passphrase_on_an_open_network_is_still_refused) {
    reset();
    gWifi.securityMode = WIFI_MANAGER_SECURITY_MODE_OPEN;
    feed_pas("pa55word99");
    ASSERT_EQ(gErrCount, 1);
    expect_pass_unchanged();
}

/* PASSCHECK? -- the only way a client can read the staged key -- agrees */
TEST(passcheck_reports_the_old_key_after_a_refusal) {
    reset();
    feed_pas("short77");
    gOutLen = 0;
    gOut[0] = '\0';
    feed("SYSTem:COMMunicate:LAN:PASSCHECK? \"" OLD_PASS "\"");
    ASSERT_EQ(gErrCount, 0);
    ASSERT_TRUE(strncmp(gOut, "1", 1) == 0);
}

int main(void) {
    RUN(a_7_character_passphrase_is_refused_with_224_and_stages_nothing);
    RUN(a_1_character_passphrase_is_refused_with_224);
    RUN(an_8_character_passphrase_is_staged);
    RUN(a_63_character_passphrase_is_staged);
    RUN(a_64_hex_digit_raw_psk_is_staged);
    RUN(a_64_character_key_that_is_not_hex_is_refused_with_224);
    RUN(a_65_character_value_stages_nothing);
    RUN(a_second_parameter_to_pas_is_refused_with_108_and_stages_nothing);
    RUN(a_second_parameter_to_ssid_is_refused_with_108_and_stages_nothing);
    RUN(a_quote_inside_the_passphrase_stages_nothing);
    RUN(a_quote_inside_the_ssid_stages_nothing);
    RUN(a_value_ended_by_a_quote_then_a_semicolon_is_held_to_the_length_rule);
    RUN(a_trailing_comma_stages_nothing);
    RUN(a_well_formed_ssid_is_staged);
    RUN(a_shorter_ssid_replaces_a_longer_one_whole);
    RUN(a_32_character_ssid_is_staged_and_33_stages_nothing);
    RUN(an_empty_passphrase_stages_nothing);
    RUN(an_empty_passphrase_on_an_open_network_stages_nothing);
    RUN(an_empty_ssid_stages_nothing);
    RUN(a_passphrase_on_an_open_network_is_still_refused);
    RUN(passcheck_reports_the_old_key_after_a_refusal);
    return TEST_SUMMARY();
}
