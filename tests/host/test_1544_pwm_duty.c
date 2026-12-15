/* #1544: the pin does what PWM:CHannel:DUTY? and FREQuency? say.
 *
 * Runs the real DIO_PWMDutyCycleSet / DIO_PWMFrequencySet (HAL/DIO.c) and the
 * real SCPI callbacks above them (SCPIDIO.c), cut out of their files into
 * gen_1544_pwm.h, against a model of TMR3 and the output compare units: the
 * boundary rules of FRM DS61111E section 16.3.3.3. The register writes
 * themselves and OcmpApi_Enable's first period are NOT covered here; those need
 * a board. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "HAL/DioPwmMath.h"

#define PINS 16
#define MAX_DIO_CHANNEL PINS

/* --- what the cut-out code needs -------------------------------------- */
typedef struct { bool IsPwmCapable; uint8_t PwmOcmpId; } DIOConfig;
typedef struct { struct { DIOConfig Data[PINS]; size_t Size; } DIOChannels; } tBoardConfig;
typedef struct { uint32_t PwmFrequency; uint16_t PwmDutyCycle; } DIORuntimeConfig;
typedef struct { DIORuntimeConfig Data[PINS]; size_t Size; } DIORuntimeArray;
typedef struct { DIORuntimeArray DIOChannels; } tBoardRuntimeConfig;
typedef enum { SCPI_RES_OK = 1, SCPI_RES_ERR = -1 } scpi_result_t;
typedef struct { const uint32_t *args; int left; int error; } scpi_t;
#define TRUE 1
#define FALSE 0
#define SCPI_ERROR_DATA_OUT_OF_RANGE (-222)
#define BOARDRUNTIMECONFIG_DIO_CHANNELS 0

static tBoardConfig board;
static tBoardRuntimeConfig runtime;
static const tBoardConfig *gpBoardConfig = &board;
static tBoardRuntimeConfig *gpRuntimeBoardConfig = &runtime;
static char logged[200];
static int critical;
#define LOG_E(...) snprintf(logged, sizeof logged, __VA_ARGS__)
#define taskENTER_CRITICAL() (critical++)
#define taskEXIT_CRITICAL()  (critical--)

/* --- the hardware ------------------------------------------------------ */
static uint32_t clockHz, pr3, prescaler, writes;
static uint32_t ocrs[256];
static bool running;
static const uint16_t tckps[8] = {1, 2, 4, 8, 16, 32, 64, 256};

static uint32_t TimerApi_PeripheralClockHz(void) { return clockHz; }
static uint32_t TimerApi_PeriodGet(uint8_t t) { (void)t; return pr3; }
static void TimerApi_PeriodSet(uint8_t t, uint32_t v) { (void)t; pr3 = (uint16_t)v; writes++; }
static void TimerApi_PreScalerSet(uint8_t t, int i) { (void)t; prescaler = tckps[i]; writes++; }
static void TimerApi_Stop(uint8_t t) { (void)t; running = false; writes++; }
static void TimerApi_Start(uint8_t t) { (void)t; running = true; writes++; }
static void OcmpApi_CompareValueSet(int id, uint16_t v) { ocrs[id] = v; writes++; }

static bool SCPI_ParamUInt32(scpi_t *c, uint32_t *v, int mandatory) {
    (void)mandatory;
    if (c->left-- <= 0) return false;
    *v = *c->args++;
    return true;
}
static void SCPI_ErrorPush(scpi_t *c, int code) { c->error = code; }
static bool SCPI_DioChannelBlocked(scpi_t *c, int ch, const char *op) {
    (void)c; (void)ch; (void)op; return false;
}
static void *BoardRunTimeConfig_Get(int what) { (void)what; return &runtime.DIOChannels; }

#include "gen_1544_pwm.h"

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { \
    if (failures++ < 20) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)

static const uint8_t pwmPins[6] = {0, 3, 4, 5, 6, 7};

static void boot(uint32_t hz) {
    memset(&board, 0, sizeof board);
    memset(&runtime, 0, sizeof runtime);
    memset(ocrs, 0, sizeof ocrs);
    board.DIOChannels.Size = runtime.DIOChannels.Size = PINS;
    for (int i = 0; i < PINS; i++) board.DIOChannels.Data[i].PwmOcmpId = 0xFF;
    for (int i = 0; i < 6; i++)
        board.DIOChannels.Data[pwmPins[i]] = (DIOConfig){true, (uint8_t)(10 + i)};
    clockHz = hz; pr3 = 116; prescaler = 256; running = false; writes = 0; logged[0] = 0;
}

/* High ticks per period on a pin, from the registers (16.3.3.3). */
static uint32_t highTicks(int pin) {
    uint32_t cmp = ocrs[board.DIOChannels.Data[pin].PwmOcmpId], period = pr3 + 1;
    return cmp > pr3 ? period : cmp;
}

static int scpi(scpi_result_t (*fn)(scpi_t *), uint32_t a, uint32_t b) {
    uint32_t args[2] = {a, b};
    scpi_t c = {args, 2, 0};
    logged[0] = 0;
    scpi_result_t r = fn(&c);
    CHECK(critical == 0, "left in a critical section");
    if (r == SCPI_RES_OK) { CHECK(c.error == 0, "OK with an error queued"); return 0; }
    return c.error ? c.error : -200;        /* the parser's own */
}
#define DUTY(pin, d) scpi(SCPI_PWMChannelDUTYSet, pin, d)
#define FREQ(pin, f) scpi(SCPI_PWMChannelFrequencySet, pin, f)

/* The pin has the stored duty, to within half a tick, and 0 and 100 exactly. */
static void pinMatches(int pin) {
    uint32_t d = runtime.DIOChannels.Data[pin].PwmDutyCycle, n = pr3 + 1, h = highTicks(pin);
    uint32_t off = h * 100 > n * d ? h * 100 - n * d : n * d - h * 100;
    CHECK(off <= 50, "DIO%d: duty %u, %u of %u ticks high", pin, d, h, n);
    CHECK((h == 0) == (d == 0) && (h == n) == (d == 100),
          "DIO%d: duty %u, %u of %u ticks high", pin, d, h, n);
}

int main(void) {
    static const uint32_t clocks[] = {84000000, 100000000, 8000000};

    /* The ticket: 50 %, then 0 %. */
    boot(84000000);
    CHECK(FREQ(0, 1000) == 0 && DUTY(0, 50) == 0, "plain setup refused");
    pinMatches(0);
    CHECK(DUTY(0, 0) == 0, "duty 0 refused");
    CHECK(highTicks(0) == 0, "duty 0 still sends %u ticks", highTicks(0));
    CHECK(DUTY(0, 100) == 0 && highTicks(0) == pr3 + 1, "100 %% is not always high");
    /* A new frequency with a stored 0: the old compare must not survive. */
    CHECK(DUTY(0, 50) == 0 && DUTY(0, 0) == 0 && FREQ(0, 2000) == 0, "refused");
    pinMatches(0);

    /* Duty before any frequency: stored, then programmed by the frequency. */
    boot(84000000);
    CHECK(DUTY(3, 30) == 0 && writes == 0, "a duty without a frequency");
    CHECK(FREQ(0, 500) == 0, "refused");
    for (int i = 0; i < 6; i++) pinMatches(pwmPins[i]);

    /* Every duty at many frequencies, in both orders: right or refused. */
    for (unsigned k = 0; k < sizeof clocks / sizeof *clocks; k++) {
        for (uint32_t hz = 1; hz <= clocks[k]; hz += 1 + hz / 7) {
            for (uint32_t d = 0; d <= 100; d++) {
                boot(clocks[k]);
                int f = FREQ(0, hz);
                if (f != 0) {
                    CHECK(writes == 0 && runtime.DIOChannels.Data[0].PwmFrequency == 0,
                          "%u Hz refused, but something changed", hz);
                    CHECK(hz < DIO_PwmMinFrequencyHz() || hz > clocks[k] / 2,
                          "%u Hz at %u refused", hz, clocks[k]);
                    break;
                }
                CHECK(hz <= clocks[k] / 2, "%u Hz is under two ticks, accepted", hz);
                uint32_t n = pr3 + 1, real = clocks[k] / prescaler / n;
                CHECK(running && real >= hz && (uint64_t)clocks[k] / prescaler < (uint64_t)hz * (n + 1),
                      "%u Hz gives %u", hz, real);
                uint32_t before = writes;
                int e = DUTY(0, d);
                if (e == 0) {
                    CHECK(runtime.DIOChannels.Data[0].PwmDutyCycle == d, "not stored");
                } else {
                    CHECK(e == -222 && strstr(logged, "too fine"), "error %d, log '%s'", e, logged);
                    CHECK(writes == before && runtime.DIOChannels.Data[0].PwmDutyCycle == 0,
                          "refused, but something changed");
                    CHECK(n < 100 && d > 0 && d < 100, "%u %% of %u ticks refused", d, n);
                    /* The other order: the frequency is refused, and says why. */
                    boot(clocks[k]);
                    CHECK(FREQ(0, 1000) == 0 && DUTY(0, d) == 0, "setup refused");
                    uint32_t oldPr = pr3;
                    before = writes;
                    CHECK(FREQ(3, hz) == -222 && strstr(logged, "duty set on DIO 0"),
                          "log '%s'", logged);
                    CHECK(writes == before && pr3 == oldPr &&
                          runtime.DIOChannels.Data[0].PwmFrequency == 1000 &&
                          runtime.DIOChannels.Data[3].PwmFrequency == 1000,
                          "refused, but something changed");
                }
                pinMatches(0);
            }
        }
    }

    /* Refusals name themselves and change nothing. */
    boot(84000000);
    CHECK(FREQ(0, 1000) == 0 && DUTY(0, 40) == 0, "setup refused");
    uint32_t before = writes;
    CHECK(DUTY(1, 50) == -200 && strstr(logged, "DIO 1 has no PWM"), "log '%s'", logged);
    CHECK(runtime.DIOChannels.Data[1].PwmDutyCycle == 0, "stored on a pin without PWM");
    CHECK(DUTY(0, 101) < 0 && DUTY(16, 5) < 0 && FREQ(16, 1000) < 0 && FREQ(0, 0) < 0,
          "out of range accepted");
    CHECK(FREQ(0, DIO_PwmMinFrequencyHz() - 1) == -222, "below the floor accepted");
    /* The HAL refuses it on its own too, not only behind the SCPI check. */
    uint8_t ch = 0;
    CHECK(DIO_PWMFrequencySet(DIO_PwmMinFrequencyHz() - 1, &ch) == DIO_PWM_FREQUENCY_RANGE,
          "the HAL accepts a period over 16 bits");
    CHECK(writes == before && runtime.DIOChannels.Data[0].PwmDutyCycle == 40, "changed");
    CHECK(FREQ(15, 1000) == 0, "any channel may name the shared frequency");
    CHECK(FREQ(0, DIO_PwmMinFrequencyHz()) == 0, "the floor itself refused");
    pinMatches(0);

    printf("#1544 PWM duty: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
