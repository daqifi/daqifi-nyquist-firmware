/* #910: a board with no valid saved settings starts at its own declared
 * voltage precision, stores that value, and keeps a stored 0.
 *
 * The functions under test are the firmware's own, copied from the source at
 * build time (gen_910_funcs.h), and the boot steps run in the order
 * app_SystemInit has them (gen_910_boot_steps.h). Only the flash page, the
 * runtime config and the types they touch are modelled here. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "test_framework.h"
#include "gen_910_boot_steps.h"

/* ---- the types and constants the copied functions use ---- */
#define NVM_FLASH_ROWSIZE 2048u
#define NVM_FLASH_PAGESIZE 16384u
#define TOP_LEVEL_SETTINGS_ADDR 0u
#define WIFI_SETTINGS_ADDR 16384u
#define FAINCAL_SETTINGS_ADDR 32768u
#define UAINCAL_SETTINGS_ADDR 49152u
#define DAQIFI_SETTINGS_CHECKSUM_SIZE 16
#define FRIENDLY_DEVICE_NAME_SIZE 32
#define HARDWARE_REVISION "hw"
#define FIRMWARE_REVISION "fw"
#define CRYPT_MD5_DIGEST_SIZE 16
#define WDRV_WINC_MAX_SSID_LEN 32
#define WDRV_WINC_PSK_LEN 64
#define DEFAULT_WIFI_AP_SSID "ap"
#define DEFAULT_WIFI_AP_SECURITY_MODE WIFI_MANAGER_SECURITY_MODE_OPEN
#define DEFAULT_NETWORK_HOST_NAME "host"
#define DEFAULT_WIFI_WPA_PSK_PASSKEY "key"
#define DEFAULT_WIFI_NETWORK_MODE 4
#define DEFAULT_NETWORK_IP_ADDRESS "0"
#define DEFAULT_NETWORK_IP_MASK "0"
#define DEFAULT_NETWORK_GATEWAY_IP_ADDRESS "0"
#define DEFAULT_TCP_PORT 9760

enum { WIFI_MANAGER_SECURITY_MODE_OPEN, WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE };
typedef struct { uint8_t b[6]; } WDRV_WINC_MAC_ADDR;
typedef struct { uint32_t Val; } ip_t;
typedef struct {
    bool isEnabled, powerSaveDisabled, ssidHidden;
    char ssid[WDRV_WINC_MAX_SSID_LEN + 1], hostName[33];
    int securityMode, networkMode;
    uint8_t passKey[WDRV_WINC_PSK_LEN + 1];
    WDRV_WINC_MAC_ADDR macAddr;
    ip_t ipAddr, ipMask, gateway;
    uint16_t tcpPort;
} wifi_manager_settings_t;
typedef struct { double m[16], b[16]; } AInCalArray;
typedef struct {
    uint8_t boardVariant;
    char boardHardwareRev[16], boardFirmwareRev[16];
    bool calVals;
    uint8_t voltagePrecision;
    bool autoPowerOnUsb;
    char friendlyDeviceName[FRIENDLY_DEVICE_NAME_SIZE];
} TopLevelSettings;
typedef enum {
    DaqifiSettings_TopLevelSettings, DaqifiSettings_FactAInCalParams,
    DaqifiSettings_UserAInCalParams, DaqifiSettings_Wifi
} DaqifiSettingsType;
typedef struct {
    uint8_t checksum[DAQIFI_SETTINGS_CHECKSUM_SIZE];
    DaqifiSettingsType type;
    union {
        TopLevelSettings topLevelSettings;
        wifi_manager_settings_t wifi;
        AInCalArray factAInCalParams, userAInCalParams;
    } settings;
} DaqifiSettings;
typedef enum {
    DAQIFI_SETTINGS_UPDATE_SAVE, DAQIFI_SETTINGS_UPDATE_OK_NO_SAVE,
    DAQIFI_SETTINGS_UPDATE_FAIL
} DaqifiSettingsUpdateDecision;
typedef DaqifiSettingsUpdateDecision (*DaqifiSettingsUpdateFn)(
        DaqifiSettings*, bool, void*);
typedef struct { uint8_t BoardVariant, DefaultVoltagePrecision; } tBoardConfig;
typedef struct { uint8_t VoltagePrecision; } StreamingRuntimeConfig;
enum { BOARDRUNTIME_STREAMING_CONFIGURATION };

/* ---- the modelled device ---- */
static tBoardConfig gBoard;
static StreamingRuntimeConfig gRuntime;
static _Alignas(8) uint8_t gFlash[4 * NVM_FLASH_PAGESIZE];
static uint8_t gTempFflashBuffer[NVM_FLASH_ROWSIZE];
static int gWrites, gLockDepth;

#define PA_TO_KVA1(addr) (gFlash + (addr))
static const void* NqBoardConfig_Get(void) { return &gBoard; }
static void* BoardRunTimeConfig_Get(int which) { (void)which; return &gRuntime; }
static const char* daqifi_settings_GetFriendlyName(void) { return ""; }
static uint32_t inet_addr(const char* s) { return (uint32_t)atoi(s); }
static void nvm_Lock(void) { gLockDepth++; }
static void nvm_Unlock(void) { gLockDepth--; }
static bool nvm_ErasePage(uint32_t a) {
    memset(gFlash + a, 0xFF, NVM_FLASH_PAGESIZE);
    return true;
}
static bool nvm_WriteRowtoAddr(uint32_t a, const uint8_t* row) {
    gWrites++;
    memcpy(gFlash + a, row, NVM_FLASH_ROWSIZE);
    return true;
}
static uint32_t CRC32_Compute(const void* p, uint32_t n) {
    const uint8_t* b = p;
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *b++;
        for (int i = 0; i < 8; i++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}
/* No page in this test carries a legacy MD5 record: the digest never matches. */
typedef int CRYPT_MD5_CTX;
static void CRYPT_MD5_Initialize(CRYPT_MD5_CTX* c) { *c = 0; }
static void CRYPT_MD5_DataAdd(CRYPT_MD5_CTX* c, const uint8_t* d, uint32_t n) { (void)c; (void)d; (void)n; }
static void CRYPT_MD5_Finalize(CRYPT_MD5_CTX* c, uint8_t* h) { (void)c; memset(h, 0xA5, 16); }

/* The runtime defaults hold 4 on every board (checked by the Makefile). */
static void InitBoardRuntimeConfig(int variant) { (void)variant; gRuntime.VoltagePrecision = 4; }

static bool daqifi_settings_ClearNvm(DaqifiSettingsType type);
#include "gen_910_funcs.h"

/* ---- the scenarios ---- */
static const uint8_t kDefaults[] = {
    NQ1_DEFAULT_PRECISION, NQ2_DEFAULT_PRECISION, NQ3_DEFAULT_PRECISION };
#define BOARDS ((int)(sizeof kDefaults))

static void boot(uint8_t ramBefore) {
    DaqifiSettings tmpTopLevelSettings;
    memset(&tmpTopLevelSettings, 0, sizeof tmpTopLevelSettings);
    gRuntime.VoltagePrecision = ramBefore;   /* not initialised at this point */
    gWrites = 0;
    BOOT_STEPS();
    ASSERT_EQ(gLockDepth, 0);
}

static void board(int i) {
    gBoard.BoardVariant = (uint8_t)(i + 1);
    gBoard.DefaultVoltagePrecision = kDefaults[i];
    memset(gFlash, 0xFF, sizeof gFlash);
}

static int stored(void) {
    DaqifiSettings s;
    return daqifi_settings_LoadFromNvm(DaqifiSettings_TopLevelSettings, &s)
            ? s.settings.topLevelSettings.voltagePrecision : -1;
}

/* An ordinary save of the live precision, as CONFigure:VOLTage:SAVE does. */
static void saveLive(uint8_t prec) {
    DaqifiSettings s;
    memset(&s, 0, sizeof s);
    s.type = DaqifiSettings_TopLevelSettings;
    gRuntime.VoltagePrecision = prec;
    ASSERT_TRUE(daqifi_settings_SaveToNvm(&s));
    ASSERT_EQ(stored(), prec);
}

static void expectDefaultThenStable(int i) {
    ASSERT_EQ(gRuntime.VoltagePrecision, kDefaults[i]);
    ASSERT_EQ(stored(), kDefaults[i]);
    ASSERT_EQ(gWrites, 1);                  /* no second write on this path */
    boot(0);                                /* the next boot loads it back */
    ASSERT_EQ(gRuntime.VoltagePrecision, kDefaults[i]);
    ASSERT_EQ(gWrites, 0);
}

/* What the uninitialised RAM holds must not matter: 0 on a cold start, an
 * older session's value or garbage after a reset that keeps RAM. */
static const uint8_t kRam[] = { 0, 1, 4, 10, 11, 0xFF };

TEST(blank_page_gives_the_board_default) {
    for (int i = 0; i < BOARDS; i++)
        for (unsigned r = 0; r < sizeof kRam; r++) {
            board(i); boot(kRam[r]); expectDefaultThenStable(i);
        }
}

TEST(damaged_page_gives_the_board_default) {
    for (int i = 0; i < BOARDS; i++) {
        board(i); saveLive(0);
        gFlash[offsetof(DaqifiSettings, settings)] ^= 0x01;   /* checksum fails */
        ASSERT_EQ(stored(), -1);
        boot(0); expectDefaultThenStable(i);
    }
}

TEST(every_stored_value_is_kept_zero_included) {
    for (int i = 0; i < BOARDS; i++)
        for (uint8_t p = 0; p <= 10; p++) {
            board(i); saveLive(p); boot(0xFF);
            ASSERT_EQ(gRuntime.VoltagePrecision, p);
            ASSERT_EQ(stored(), p);
            ASSERT_EQ(gWrites, 0);
        }
}

TEST(stored_value_above_10_gives_the_default_in_memory_only) {
    for (int i = 0; i < BOARDS; i++) {
        board(i); saveLive(11); boot(0);
        ASSERT_EQ(gRuntime.VoltagePrecision, kDefaults[i]);
        ASSERT_EQ(stored(), 11);
        ASSERT_EQ(gWrites, 0);
    }
}

TEST(the_boards_declare_what_the_docs_say) {
    ASSERT_EQ(NQ1_DEFAULT_PRECISION, 4);
    ASSERT_EQ(NQ2_DEFAULT_PRECISION, 7);
    ASSERT_EQ(NQ3_DEFAULT_PRECISION, 6);
}

int main(void) {
    RUN(blank_page_gives_the_board_default);
    RUN(damaged_page_gives_the_board_default);
    RUN(every_stored_value_is_kept_zero_included);
    RUN(stored_value_above_10_gives_the_default_in_memory_only);
    RUN(the_boards_declare_what_the_docs_say);
    return TEST_SUMMARY();
}
