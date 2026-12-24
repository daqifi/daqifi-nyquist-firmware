/* #1657: DRV_SPI's handover capture, run for real.
 *
 * The Makefile splices the REAL lDRV_SPI_HandoverNote(), DRV_SPI_HandoverArm()
 * and DRV_SPI_HandoverGet() from drv_spi.c between this head and
 * test_1657_spi_handover.tail.c. drv_spi.c does not build on a host; these
 * read only the fields stood in for here and lDRV_SPI_DriverHandleValidate.
 *
 * What it pins: an armed client's next transfer records whether the previous
 * transfer was another client's and that transfer's last MOSI byte (its last
 * transmit byte when the transmit buffer is at least as long as the receive
 * length, else the 0xFF dummy); the record is taken once per arm, from the
 * transfer that starts, and never paired with an older arm; and every
 * transfer, armed or not, becomes the one the next transfer follows. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "test_framework.h"

typedef uintptr_t DRV_HANDLE;

typedef struct
{
    DRV_HANDLE lastClientHandle;
    volatile uint8_t lastTxByte;
} DRV_SPI_OBJ;

typedef struct
{
    DRV_HANDLE clientHandle;
    volatile bool handoverArm;
    volatile bool handoverValid;
    volatile bool handoverPrevOther;
    volatile uint8_t handoverPrevLastTx;
} DRV_SPI_CLIENT_OBJ;

typedef struct
{
    DRV_HANDLE clientHandle;
    void* pTransmitData;
    size_t txSize;
    size_t rxSize;
    bool noCs;
} DRV_SPI_TRANSFER_OBJ;

static DRV_SPI_CLIENT_OBJ gClients[2];
static DRV_SPI_CLIENT_OBJ* lDRV_SPI_DriverHandleValidate(DRV_HANDLE h)
{
    for (unsigned i = 0U; i < 2U; i++)
    {
        if (gClients[i].clientHandle == h) { return &gClients[i]; }
    }
    return NULL;
}

/* ---- the real functions follow (spliced by the Makefile) ---- */
