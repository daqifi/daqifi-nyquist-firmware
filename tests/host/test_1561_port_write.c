/* #1561: GPIO_PortWrite() must not write back pins outside its mask.
 *
 * UUT_1561 is the real function, cut out of plib_gpio.c by
 * check_1561_port_write.py, which also runs this test against mutants of it.
 * The port registers are plain memory here, so a whole-register write to LATx
 * shows up as a changed LATx word. On the board that write is what undoes a
 * change another task made to a different pin. */
#include <stdint.h>
#include "test_framework.h"

typedef uint32_t GPIO_PORT;
#define PORTS 10u                       /* A..H, J, K */
#define STRIDE 0x40u                    /* words from one port to the next */
static volatile uint32_t regs[PORTS * STRIDE];
#define LATA    regs[0x0C]              /* word offsets as on the device */
#define LATACLR regs[0x0D]
#define LATASET regs[0x0E]
#define LATAINV regs[0x0F]

#include UUT_1561

#define BEFORE 0xA5C3u

/* One call on one port: LATx itself stays untouched, the SET/CLR/INV stores
 * give the right level on the masked pins and move no other pin, and no other
 * register of any port is written. */
static void check_one(GPIO_PORT port, uint32_t mask, uint32_t value)
{
    for (uint32_t i = 0; i < PORTS * STRIDE; i++) {
        regs[i] = 0;
    }
    volatile uint32_t *lat = &regs[port * STRIDE + 0x0C];
    *lat = BEFORE;
    GPIO_PortWrite(port, mask, value);
    ASSERT_EQ(*lat, BEFORE);
    uint32_t clr = lat[1], set = lat[2], inv = lat[3];
    ASSERT_EQ((set | clr | inv) & ~mask, 0);
    ASSERT_EQ(((BEFORE | set) & ~clr) ^ inv, (BEFORE & ~mask) | (value & mask));
    for (uint32_t i = 0; i < PORTS * STRIDE; i++) {
        if (i < port * STRIDE + 0x0C || i > port * STRIDE + 0x0F) {
            ASSERT_EQ(regs[i], 0);
        }
    }
}

TEST(single_pin_every_port)
{
    for (GPIO_PORT port = 0; port < PORTS; port++) {
        for (uint32_t pin = 0; pin < 16; pin++) {
            check_one(port, 1u << pin, 1u << pin);
            check_one(port, 1u << pin, 0);
        }
    }
}

TEST(several_pins_and_stray_value_bits)
{
    check_one(2, 0x00F0u, 0x0050u);
    check_one(2, 0x00F0u, 0xFFFFu);     /* value bits outside the mask */
    check_one(2, 0x0000u, 0xFFFFu);
    check_one(8, 0xFFFFu, 0x1234u);
}

int main(void)
{
    RUN(single_pin_every_port);
    RUN(several_pins_and_stray_value_bits);
    return TEST_SUMMARY();
}
