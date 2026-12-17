/* #1547: after PWM:CHannel:ENable <n>,0 an output pin is driven at once, at
 * the level the firmware stored (0), and an input pin floats.
 *
 * Runs the real SCPI_PWMSingleStateSet (SCPIDIO.c) and the real
 * DIO_PWMWriteStateSingle / DIO_WriteStateSingle (HAL/DIO.c), cut out of their
 * files into gen_1547_pwm_off.h, against a model of one DIO terminal: the data
 * pin's latch and direction, the external buffer's enable line, and whether the
 * output compare unit is mapped onto the pin. The terminal is
 *   - the PWM while the compare unit is mapped,
 *   - else the latch, while the buffer is on and the data pin is an output,
 *   - else floating.
 * DIO:PORt:STATe? reads the data pin: the latch while it is an output. The
 * register writes themselves are NOT covered; they need a board. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define PINS 16
typedef int GPIO_PORT;
typedef enum { SCPI_RES_OK = 1, SCPI_RES_ERR = -1 } scpi_result_t;
#define BOARDRUNTIMECONFIG_DIO_CHANNELS 0

typedef struct {
    GPIO_PORT DataChannel; uint8_t DataBitPos;
    GPIO_PORT EnableChannel; uint8_t EnableBitPos; bool EnableInverted;
    bool IsPwmCapable; uint16_t PwmRemapPin; uint8_t PwmOcmpId;
} DIOConfig;
typedef struct { struct { DIOConfig Data[PINS]; size_t Size; } DIOChannels; } tBoardConfig;
typedef struct { bool IsInput; bool Value; bool IsPwmActive; } DIORuntimeConfig;
typedef struct { DIORuntimeConfig Data[PINS]; size_t Size; } DIORuntimeArray;
typedef struct { DIORuntimeArray DIOChannels; } tBoardRuntimeConfig;

static tBoardConfig board;
static tBoardRuntimeConfig runtime;
static tBoardConfig *gpBoardConfig = &board;
static tBoardRuntimeConfig *gpRuntimeBoardConfig = &runtime;
static int critical;
#define taskENTER_CRITICAL() (critical++)
#define taskEXIT_CRITICAL()  (critical--)

/* --- the hardware: ports 0 (data) and 1 (enable), one bit per pin -------- */
static bool lat[2][PINS], tris[2][PINS], mapped[PINS];
static int termAtUnmap = -3;         /* the terminal when the unit let go */
static int terminal(int p);
static bool blocked;

static void WriteGpioPin(GPIO_PORT port, uint32_t bit, uint32_t value) {
    lat[port][bit] = value != 0;
}
static void SetGpioDir(GPIO_PORT port, uint32_t bit, bool isInput) {
    tris[port][bit] = isInput;
}
static int pinOf(uint16_t remap) { return (int)remap; }
static void OcmpApi_Enable(uint8_t id, uint16_t remap) { (void)id; mapped[pinOf(remap)] = true; }
static void OcmpApi_Disable(uint8_t id, uint16_t remap) {
    (void)id;
    mapped[pinOf(remap)] = false;
    termAtUnmap = terminal(pinOf(remap));
}
static bool DIO_ChannelBlocked(uint8_t ch) { (void)ch; return blocked; }
static void *BoardRunTimeConfig_Get(int which) { (void)which; return &runtime.DIOChannels; }

#include "gen_1547_pwm_off.h"

/* --- the terminal -------------------------------------------------------- */
enum { FLOATING = -1, PWM = 2 };
static bool bufferOn(int p) {
    const DIOConfig *c = &board.DIOChannels.Data[p];
    return lat[1][c->EnableBitPos] != c->EnableInverted;
}
static int terminal(int p) {
    if (mapped[p]) return PWM;
    if (bufferOn(p) && !tris[0][p]) return lat[0][p];
    return FLOATING;
}
static int stateQuery(int p) { return tris[0][p] ? FLOATING : lat[0][p]; }

static int fails, checks;
static void check(bool ok, const char *what) {
    checks++;
    if (!ok) { fails++; printf("  FAIL %s\n", what); }
}

/* A pin set up the way DIO:PORt:DIRection / STATe leave it. */
static void setUp(int p, bool isInput, bool level, bool inverted) {
    DIOConfig *c = &board.DIOChannels.Data[p];
    *c = (DIOConfig){ 0, (uint8_t)p, 1, (uint8_t)p, inverted, true, (uint16_t)p, 1 };
    runtime.DIOChannels.Data[p] = (DIORuntimeConfig){ isInput, level, false };
    blocked = false;
    termAtUnmap = -3;
    mapped[p] = false;
    (void)DIO_WriteStateSingle((uint8_t)p);
}

static void outputCase(bool level, bool inverted) {
    char what[160];
    const int p = 5;
    setUp(p, false, level, inverted);
    check(terminal(p) == level, "set-up: the output drives its level");
    check(SCPI_PWMSingleStateSet(p, true) == SCPI_RES_OK, "PWM on is accepted");
    check(terminal(p) == PWM, "PWM on: the terminal shows the PWM");
    check(SCPI_PWMSingleStateSet(p, false) == SCPI_RES_OK, "PWM off is accepted");
    snprintf(what, sizeof what, "output at %d before (enable %s): after PWM off the "
             "terminal is driven low, not floating (got %d)", level,
             inverted ? "inverted" : "plain", terminal(p));
    check(terminal(p) == 0, what);
    snprintf(what, sizeof what, "output at %d before: DIO:PORt:STATe? reads 0 (got %d)",
             level, stateQuery(p));
    check(stateQuery(p) == 0, what);
    check(runtime.DIOChannels.Data[p].Value == 0 &&
          !runtime.DIOChannels.Data[p].IsPwmActive, "the stored level is 0, PWM off");
    snprintf(what, sizeof what, "output at %d before: the terminal was driven low the "
             "moment the compare unit let go (got %d)", level, termAtUnmap);
    check(termAtUnmap == 0, what);
    check(critical == 0, "the critical section is balanced");
}

static void inputCase(bool inverted) {
    const int p = 7;
    setUp(p, true, false, inverted);
    check(SCPI_PWMSingleStateSet(p, true) == SCPI_RES_OK, "input: PWM on is accepted");
    check(SCPI_PWMSingleStateSet(p, false) == SCPI_RES_OK, "input: PWM off is accepted");
    check(terminal(p) == FLOATING, "input: after PWM off the terminal floats");
    check(termAtUnmap == FLOATING, "input: the terminal floated the moment the unit let go");
    check(tris[0][p], "input: the data pin stays an input");
    check(!bufferOn(p), "input: the buffer is off");
}

/* DIO:PORt:DIRection n,0 while the PWM runs: the firmware stores the input but
 * DIO_WriteStateSingle skips a PWM pin, so the pin is still a hardware output
 * with its buffer on when the PWM goes off. It must not be driven then. */
static void madeInputDuringPwm(bool level, bool inverted) {
    char what[160];
    const int p = 4;
    setUp(p, false, level, inverted);
    check(SCPI_PWMSingleStateSet(p, true) == SCPI_RES_OK, "made input: PWM on");
    runtime.DIOChannels.Data[p].IsInput = true;
    (void)DIO_WriteStateSingle((uint8_t)p);     /* what DIRection does now */
    check(!tris[0][p] && bufferOn(p), "made input: still a hardware output while the PWM runs");
    check(SCPI_PWMSingleStateSet(p, false) == SCPI_RES_OK, "made input: PWM off");
    snprintf(what, sizeof what, "made input at %d (enable %s): the terminal floated the "
             "moment the compare unit let go, no pulse (got %d)", level,
             inverted ? "inverted" : "plain", termAtUnmap);
    check(termAtUnmap == FLOATING, what);
    check(terminal(p) == FLOATING && tris[0][p] && !bufferOn(p),
          "made input: afterwards an input with its buffer off");
}

static void blockedCase(void) {
    const int p = 5;
    setUp(p, false, true, false);
    check(SCPI_PWMSingleStateSet(p, true) == SCPI_RES_OK, "blocked: PWM on");
    blocked = true;
    termAtUnmap = -3;
    check(SCPI_PWMSingleStateSet(p, false) == SCPI_RES_ERR, "blocked: PWM off is refused");
    check(mapped[p] && termAtUnmap == -3, "blocked: the PWM keeps running, nothing written");
    check(runtime.DIOChannels.Data[p].IsPwmActive && runtime.DIOChannels.Data[p].Value,
          "blocked: the stored fields are rolled back");
    check(critical == 0, "blocked: the critical section is balanced");
}

int main(void) {
    board.DIOChannels.Size = runtime.DIOChannels.Size = PINS;
    outputCase(true, false);
    outputCase(false, false);
    outputCase(true, true);
    outputCase(false, true);
    inputCase(false);
    inputCase(true);
    madeInputDuringPwm(true, false);
    madeInputDuringPwm(false, false);
    madeInputDuringPwm(true, true);
    madeInputDuringPwm(false, true);
    blockedCase();
    printf("test_1547_pwm_off: %d of %d checks pass\n", checks - fails, checks);
    return fails ? 1 : 0;
}
