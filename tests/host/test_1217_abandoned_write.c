/* #1217: an abandoned write must not let the card store bus traffic as a sector.
 *
 * This runs the REAL drv_sdspi.c and drv_sdspi_driver_interface.c, not a copy of
 * their logic, against:
 *
 *  - a model of DRV_SPI that keeps the three properties the bug and the fix turn
 *    on: a FIFO queue where a stuck head blocks everything behind it; per-transfer
 *    CS, asserted when the transfer starts; and CS deasserted at completion only
 *    if the client's CURRENT setup still names the pin.
 *  - a model of an SPI-mode SD card, written from the behaviour #1217's image of
 *    the damaged card shows: while waiting for a data token it takes the FIRST 0
 *    bit as the end of the token and captures from there, one bit at a time.
 *
 * Faults are injected at the SPI layer and the assertions look only at what the
 * card did, so this file also builds against the unfixed driver. It fails there,
 * which is how it was checked (see the #1217 PR).
 *
 * What this cannot show is that a real card behaves like the model. That is the
 * bench's job; #1217's success criteria keep the fault-injection and soak runs. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "configuration.h"
#include "driver/sdspi/drv_sdspi.h"
#include "test_framework.h"

/* ---- the card -------------------------------------------------------------- */

#define SECTORS            64U
#define BLOCK              512U
#define CAPTURE_BYTES      (BLOCK + 2U)
#define OUT_QUEUE          64U
#define EVENT_LOG          512U

enum {
    /* Below 64 is "the card parsed command N with a good CRC7". */
    EV_BAD_CRC7 = 100,
    EV_BLOCK_REJECTED,
    EV_BLOCK_PROGRAMMED,
    EV_STOP_TOKEN,
    EV_BLOCK_DROPPED,
};

typedef enum {
    CARD_READY,          /* parsing commands, bit by bit */
    CARD_WAIT_SINGLE,    /* CMD24 taken, waiting for a token */
    CARD_WAIT_MULTI,     /* CMD25 taken, waiting for a token */
    CARD_MULTI_TOKEN2,   /* saw the 0 of 0b1111110x, next bit says start or stop */
    CARD_CAPTURE,        /* taking a block */
    CARD_MULTI_ERROR,    /* a CMD25 block got a write error: only CMD12 ends it */
    CARD_DEAD,           /* drives nothing, parses nothing, until power-cycled */
} CardState;

static struct {
    CardState state;
    bool isMulti;
    bool multiRejected;     /* a rejected block: ignore further data until stop */

    uint8_t sector[SECTORS][BLOCK];
    uint32_t writeLba;

    uint64_t frame;
    unsigned frameBits;

    uint8_t capture[CAPTURE_BYTES];
    unsigned captureBits;

    uint8_t out[OUT_QUEUE];
    unsigned outHead, outCount;
    /* #1235 r3: a slow card -- the data-response token of a programmed block
     * is held back this many bytes (0xFF meanwhile), as a card that is slow to
     * answer holds it back, so the token reaches the resync AFTER its flush. */
    unsigned tokenDelay, silentBytes;
    unsigned busyLeft;
    bool stuckBusy;

    bool crcOn;
    bool idle;
    unsigned acmd41Tries;

    /* test knobs */
    bool ignoresCs;         /* #1217's second hypothesis: it clocks with CS high */
    /* #1235: a standard-capacity card: CCS clear in the OCR, a v1 CSD, and
     * CMD24/25 take a BYTE address. */
    bool standardCapacity;
    bool rejectCmd59;
    uint8_t rejectRegisterCmd; /* #1706: 9 or 10 answers R1 0x04 (illegal), no register */
    /* #1217, measured on the bench SanDisk SP32G: a CRC-rejected block inside
     * a CMD25 left the card answering nothing, CMD0 included, until its power
     * was cut, whatever ended the write (flush + stop token, stop token with
     * CS held, CMD12). Set by resetAll(): the model is that card. */
    bool diesOnMultiReject;
    /* #1235 r7: the card's CRC16 check passes whatever it computed: a card whose
     * filler happens to hash to the CRC it was sent (the collision the resync's
     * block is built to avoid). Lets a test reach an ACCEPTANCE on a path where
     * the real model has none (no payload byte captured). */
    bool forceCrcOk;
    int nextWriteR1;        /* >= 0: answer the next CMD24/25 with this, no data phase */
    unsigned nextWriteR1Times; /* how many CMD24/25s get it; 0 means 1 */
    unsigned programBusy;   /* busy bytes after a block is accepted */
    /* CMD25 programming faults, by 1-based block index within the next
     * CMD25s (0 = off). dropBlockAt: the block is accepted (0x05) and its busy
     * ends, but it is NOT programmed -- the card reports that only on a later
     * block's token (SD spec v6.00, 7.2.4). writeErrorAt: that block gets the
     * write error token 0x0D and is not programmed; the card then ignores
     * data and tokens, the stop token included, until CMD12 (7.3.3.1).
     * faultCmd25s: how many CMD25s get them (0 means 1). */
    unsigned dropBlockAt;
    unsigned writeErrorAt;
    unsigned faultCmd25s;
    bool writeErrorTokenLost; /* the write error token reads as 0xFF */
    /* CMD12 ending a CMD25 write error: extra 0xFF bytes before its R1 (NCR
     * may be up to eight, SD spec v6.00, 7.5.4) and its busy, in bytes. */
    unsigned cmd12Ncr;
    unsigned cmd12Busy;
    unsigned multiIndex;

    /* #1799: when set, CMD17/CMD18 stream the addressed sectors as a card
     * does: R1, readTokenAfter idle bytes, 0xFE, 512 data bytes, CRC16; for
     * CMD18 the next block one idle byte later, until CMD12.
     * Covers only reads inside the sector array, ended by their block or by CMD12 (no stuff byte or busy after it). */
    bool readModel;
    unsigned readTokenAfter;    /* idle bytes between R1 and the token */
    bool readActive;            /* a block is being sent */
    bool readMulti;             /* CMD18 */
    unsigned readGapBytes;      /* idle bytes still to go before the token */
    unsigned readPos;           /* 0 = the token, 1..512 data, 513..514 CRC */
    uint32_t readLba;
    unsigned readCmds;
    unsigned readStops;         /* CMD12s that ended a CMD18 (answered R1 0) */

    /* #1819 misframe model. missBits[c]: the card misses the first N clocks of
     * the transfer that carries command c's frame (missTimes[c] such frames;
     * 0 means 1), as the bench card missed the first clocks after CS fell. It
     * then bit-searches for the start bit, so a frame that lost its first bits
     * is read as ANOTHER command. replyFollowsFrame: a reply comes on the
     * parsed frame's own grid, so a frame that started k bits into a byte is
     * answered k bits late. eraseSeq: an erase sequence is open; the next
     * command outside it (not CMD13) answers with erase reset (0x02) and IS
     * executed. eraseStage: 1 after CMD32, 2 after CMD33. An erase command out
     * of that order (CMD32 twice, CMD33 or CMD38 too early) answers with erase
     * sequence error (0x10) and resets the whole sequence, and only CMD38 at
     * stage 2 erases (SD Physical Layer Simplified Specification v9.10,
     * 4.3.5). */
    uint8_t missBits[64];
    uint8_t missTimes[64];
    unsigned skipBits;
    bool missPastLead;
    bool replyFollowsFrame;
    unsigned curBit, frameStartBit, replyShift;
    uint8_t prevRaw;
    bool eraseSeq;
    uint8_t eraseStage;
    uint8_t r1Or;
    unsigned erases;

    int events[EVENT_LOG];
    unsigned eventCount;
} card;

static const uint8_t kCid[16] = { 3, 'S', 'D', 'T', 'E', 'S', 'T', 1, 2, 3, 4, 5, 6, 7, 8, 9 };

static void cardEvent(int ev)
{
    if (card.eventCount < EVENT_LOG)
    {
        card.events[card.eventCount] = ev;
    }
    card.eventCount++;
}

static void cardOut(uint8_t b)
{
    if (card.outCount < OUT_QUEUE)
    {
        card.out[(card.outHead + card.outCount) % OUT_QUEUE] = b;
        card.outCount++;
    }
}

/* R1 and data for the host to clock out. The leading 0xFF is NCR. */
static void cardR1(uint8_t r1)
{
    cardOut(0xFF);
    cardOut((uint8_t)(r1 | card.r1Or));
    card.r1Or = 0U;
}

/* Spec-shaped and independent of drv_sdspi_crc.h, so the card checks the driver
 * rather than agreeing with it. */
static uint8_t modelCrc7(const uint8_t* d, unsigned n)
{
    uint8_t crc = 0U;
    for (unsigned i = 0U; i < n; i++)
    {
        for (int b = 7; b >= 0; b--)
        {
            const uint8_t in = (uint8_t)((d[i] >> b) & 1U);
            const uint8_t top = (uint8_t)((crc >> 6) & 1U);
            crc = (uint8_t)((crc << 1) & 0x7FU);
            if ((in ^ top) != 0U)
            {
                crc ^= 0x09U;
            }
        }
    }
    return crc;
}

static uint16_t modelCrc16(const uint8_t* d, unsigned n)
{
    uint16_t crc = 0U;
    for (unsigned i = 0U; i < n; i++)
    {
        for (int b = 7; b >= 0; b--)
        {
            const uint16_t in = (uint16_t)((d[i] >> b) & 1U);
            const uint16_t top = (uint16_t)((crc >> 15) & 1U);
            crc = (uint16_t)(crc << 1);
            if ((in ^ top) != 0U)
            {
                crc ^= 0x1021U;
            }
        }
    }
    return crc;
}

static void cardRegister(const uint8_t* reg)
{
    uint8_t buf[16];
    memcpy(buf, reg, sizeof(buf));
    cardOut(0xFF);
    cardOut(0xFF);
    cardOut(0xFE);
    for (unsigned i = 0U; i < sizeof(buf); i++)
    {
        cardOut(buf[i]);
    }
    cardOut(0x00);
    cardOut(0x00);
}

static void cardCommand(uint8_t cmd, uint32_t arg, uint8_t crcField)
{
    const uint8_t head[5] = { (uint8_t)(0x40U | cmd), (uint8_t)(arg >> 24),
                              (uint8_t)(arg >> 16), (uint8_t)(arg >> 8), (uint8_t)arg };
    static bool nextIsApp = false;
    const bool crcChecked = card.crcOn || (cmd == 0U) || (cmd == 8U);
    const uint8_t idleBit = card.idle ? 1U : 0U;

    if (crcChecked && (modelCrc7(head, 5U) != crcField))
    {
        cardEvent(EV_BAD_CRC7);
        cardR1((uint8_t)(0x08U | idleBit));
        return;
    }

    cardEvent(cmd);

    if ((card.state == CARD_MULTI_ERROR) && (cmd != 12U))
    {
        return; /* only CMD12 is heard */
    }

    /* #1819: the erase sequence (v9.10, 4.3.5): CMD32, CMD33, CMD38 in that
     * order. One out of order sets ERASE_SEQ_ERROR and resets the sequence. */
    if ((cmd == 32U) || (cmd == 33U) || (cmd == 38U))
    {
        const uint8_t want = (cmd == 32U) ? 0U : ((cmd == 33U) ? 1U : 2U);
        const uint8_t have = card.eraseSeq ? card.eraseStage : 0U;

        if ((have != want) || ((cmd == 32U) && card.eraseSeq))
        {
            card.eraseSeq = false;
            card.eraseStage = 0U;
            cardR1(0x10U);
            return;
        }
        if (cmd == 38U)
        {
            card.erases++;   /* would erase: every test asserts it never does */
            card.eraseSeq = false;
            card.eraseStage = 0U;
        }
        else
        {
            card.eraseSeq = true;
            card.eraseStage = (uint8_t)(want + 1U);
        }
        cardR1(0x00U);
        return;
    }
    if (card.eraseSeq && (cmd != 13U) && !((cmd >= 36U) && (cmd <= 37U)) && (cmd != 63U) && (cmd != 4U))
    {
        /* An out-of-sequence command clears the sequence and is executed.
         * Illegal commands (CMD4 in SPI mode, CMD36/37, CMD63) change nothing. */
        card.eraseSeq = false;
        card.eraseStage = 0U;
        card.r1Or = 0x02U;
    }

    if (nextIsApp && (cmd == 41U))
    {
        nextIsApp = false;
        card.acmd41Tries++;
        if (card.acmd41Tries >= 2U)
        {
            card.idle = false;
        }
        cardR1(card.idle ? 0x01U : 0x00U);
        return;
    }
    nextIsApp = false;

    switch (cmd)
    {
        case 0U:
            card.crcOn = false;
            card.idle = true;
            card.acmd41Tries = 0U;
            cardR1(0x01U);
            break;
        case 8U:
            if (!card.idle)
            {
                cardR1(0x04U);   /* #1819: CMD8 after init (a misframed CMD18) */
                break;
            }
            cardR1(0x01U);
            cardOut(0x00U);
            cardOut(0x00U);
            cardOut(0x01U);
            cardOut((uint8_t)arg);
            break;
        case 58U:
            cardR1(idleBit);
            cardOut(card.standardCapacity ? 0x80U : 0xC0U); /* CCS */
            cardOut(0xFFU);
            cardOut(0x80U);
            cardOut(0x00U);
            break;
        case 55U:
            nextIsApp = true;
            cardR1(idleBit);
            break;
        case 9U:
        {
            uint8_t csd[16] = { 0x40U };
            if (card.rejectRegisterCmd == 9U)
            {
                cardR1(0x04U);
                break;
            }
            csd[8] = 0x10U; /* C_SIZE: comfortably more than SECTORS */
            if (card.standardCapacity)
            {
                csd[0] = 0x00U; /* CSD v1 */
                csd[5] = 0x09U; /* READ_BL_LEN 512 */
                csd[7] = 0xFFU; /* C_SIZE 1020: still more than SECTORS */
                csd[8] = 0x00U;
            }
            cardR1(0x00U);
            cardRegister(csd);
            break;
        }
        case 10U:
            if (card.rejectRegisterCmd == 10U)
            {
                cardR1(0x04U);
                break;
            }
            cardR1(0x00U);
            cardRegister(kCid);
            break;
        case 16U:
            cardR1(0x00U);
            break;
        case 59U:
            if (card.rejectCmd59)
            {
                cardR1(0x04U);
            }
            else
            {
                card.crcOn = (arg & 1U) != 0U;
                cardR1(0x00U);
            }
            break;
        case 18U:
        case 17U:
            if (card.readModel)
            {
                card.readCmds++;
                cardR1(0x00U);
                card.readActive = true;
                card.readMulti = (cmd == 18U);
                card.readGapBytes = card.readTokenAfter;
                card.readPos = 0U;
                card.readLba = card.standardCapacity ? (arg / BLOCK) : arg;
                break;
            }
            cardR1(0x00U);
            cardOut(0xFFU);
            cardOut(0xFFU);
            cardOut(0xFEU);
            /* A read's data is produced lazily by the out-queue's limit: reads
             * here are only used through the sector array. */
            for (unsigned i = 0U; (i < BLOCK) && (card.outCount < OUT_QUEUE); i++)
            {
                cardOut(0xAAU);
            }
            break;
        case 24U:
        case 25U:
            if (card.nextWriteR1 >= 0)
            {
                cardR1((uint8_t)card.nextWriteR1);
                if (card.nextWriteR1Times > 1U)
                {
                    card.nextWriteR1Times--;
                }
                else
                {
                    card.nextWriteR1 = -1;
                }
                break;
            }
            cardR1(0x00U);
            card.writeLba = card.standardCapacity ? (arg / BLOCK) : arg;
            card.multiIndex = 0U;
            card.isMulti = (cmd == 25U);
            card.multiRejected = false;
            card.state = card.isMulti ? CARD_WAIT_MULTI : CARD_WAIT_SINGLE;
            break;
        case 12U:
        {
            /* #1799: a CMD12 that ends a CMD18 is a legal stop, answered R1 0. */
            const bool endsRead = card.readActive && card.readMulti;
            card.readActive = false;
            if (card.state == CARD_MULTI_ERROR)
            {
                card.state = CARD_READY;
                for (unsigned i = 0U; i < card.cmd12Ncr; i++)
                {
                    cardOut(0xFFU);
                }
                cardR1(0x00U);
                card.busyLeft = (card.cmd12Busy > 0U) ? card.cmd12Busy : card.programBusy;
            }
            else if (endsRead)
            {
                card.readStops++;
                cardR1(0x00U);
            }
            else
            {
                cardR1((uint8_t)(0x04U | idleBit));
            }
            break;
        }
        default:
            cardR1((uint8_t)(0x04U | idleBit));
            break;
    }
}

static void cardBlockDone(void)
{
    const uint16_t got = (uint16_t)(((uint16_t)card.capture[BLOCK] << 8) | card.capture[BLOCK + 1U]);
    const bool crcBad = card.crcOn && !card.forceCrcOk && (modelCrc16(card.capture, BLOCK) != got);

    if (crcBad && card.isMulti && card.diesOnMultiReject)
    {
        cardEvent(EV_BLOCK_REJECTED);
        cardOut(0xEBU);
        card.state = CARD_DEAD;
        return;
    }
    const bool faulted = card.isMulti && ((card.dropBlockAt > 0U) || (card.writeErrorAt > 0U));
    if (card.isMulti)
    {
        card.multiIndex++;
    }
    if (faulted && (card.multiIndex == card.writeErrorAt))
    {
        cardEvent(EV_BLOCK_REJECTED);
        cardOut(card.writeErrorTokenLost ? 0xFFU : 0xEDU); /* xxx0_1101: write error */
        card.state = CARD_MULTI_ERROR;
        card.frameBits = 0U;
        card.frame = 0U;
        if (card.faultCmd25s > 1U)
        {
            card.faultCmd25s--;
        }
        else
        {
            card.dropBlockAt = 0U;
            card.writeErrorAt = 0U;
        }
        return;
    }
    if (faulted && (card.multiIndex == card.dropBlockAt))
    {
        cardEvent(EV_BLOCK_DROPPED);
        card.writeLba++;
        cardOut(0xE5U); /* accepted -- and silently not programmed */
        card.busyLeft = card.programBusy;
        card.state = CARD_WAIT_MULTI;
        return;
    }
    if (crcBad || card.multiRejected)
    {
        cardEvent(EV_BLOCK_REJECTED);
        cardOut(0xEBU); /* xxx0_1011: don't-care bits set, as real cards often do */
        card.multiRejected = card.isMulti;
    }
    else
    {
        cardEvent(EV_BLOCK_PROGRAMMED);
        if (card.writeLba < SECTORS)
        {
            memcpy(card.sector[card.writeLba], card.capture, BLOCK);
        }
        card.writeLba++;
        card.silentBytes = card.tokenDelay;
        card.tokenDelay = 0U; /* one block only: the re-send must answer promptly */
        cardOut(0xE5U); /* xxx0_0101 */
        card.busyLeft = card.programBusy;
    }
    card.state = card.isMulti ? CARD_WAIT_MULTI : CARD_READY;
}

static void cardBit(unsigned bit)
{
    switch (card.state)
    {
        case CARD_READY:
        case CARD_MULTI_ERROR:
            if ((card.busyLeft > 0U) || card.stuckBusy)
            {
                return; /* "all commands rejected" while programming */
            }
            if ((card.frameBits == 0U) && (bit != 0U))
            {
                return;
            }
            if (card.frameBits == 0U)
            {
                card.frameStartBit = card.curBit;
            }
            card.frame = (card.frame << 1) | bit;
            card.frameBits++;
            if ((card.frameBits == 2U) && (bit == 0U))
            {
                /* Not 0b01: this zero is the start bit, one bit later, so the
                 * reply grid moves with it (#1819). */
                card.frameBits = 1U;
                card.frame = 0U;
                card.frameStartBit = card.curBit;
                return;
            }
            if (card.frameBits == 48U)
            {
                const uint8_t cmd = (uint8_t)((card.frame >> 40) & 0x3FU);
                const uint32_t arg = (uint32_t)(card.frame >> 8);
                const uint8_t crc = (uint8_t)((card.frame >> 1) & 0x7FU);
                card.frameBits = 0U;
                card.frame = 0U;
                if (card.replyFollowsFrame)
                {
                    card.replyShift = card.frameStartBit;
                }
                cardCommand(cmd, arg, crc);
            }
            break;

        case CARD_DEAD:
            return;

        case CARD_WAIT_SINGLE:
            if (bit == 0U)
            {
                card.state = CARD_CAPTURE;
                card.captureBits = 0U;
                memset(card.capture, 0, sizeof(card.capture));
            }
            break;

        case CARD_WAIT_MULTI:
            if ((card.busyLeft > 0U) || card.stuckBusy)
            {
                return;
            }
            if (bit == 0U)
            {
                card.state = CARD_MULTI_TOKEN2;
            }
            break;

        case CARD_MULTI_TOKEN2:
            if (bit == 1U)
            {
                cardEvent(EV_STOP_TOKEN);
                card.state = CARD_READY;
                card.busyLeft = card.programBusy;
            }
            else
            {
                card.state = CARD_CAPTURE;
                card.captureBits = 0U;
                memset(card.capture, 0, sizeof(card.capture));
            }
            break;

        case CARD_CAPTURE:
            if (bit != 0U)
            {
                card.capture[card.captureBits / 8U] |= (uint8_t)(0x80U >> (card.captureBits % 8U));
            }
            card.captureBits++;
            if (card.captureBits == (CAPTURE_BYTES * 8U))
            {
                cardBlockDone();
            }
            break;
    }
}

/* #1799: the next byte of the block being read. */
static uint8_t cardReadByte(void)
{
    if (card.readGapBytes > 0U)
    {
        card.readGapBytes--;
        return 0xFFU;
    }
    const uint8_t* s = card.sector[card.readLba % SECTORS];
    const uint16_t crc = modelCrc16(s, BLOCK);
    const unsigned pos = card.readPos++;
    if (card.readPos > (BLOCK + 2U))
    {
        card.readActive = card.readMulti;   /* CMD18: the next block, one byte later */
        card.readPos = 0U;
        card.readLba++;
        card.readGapBytes = 1U;
    }
    return (pos == 0U) ? 0xFEU : (pos <= BLOCK) ? s[pos - 1U] :
           (pos == (BLOCK + 1U)) ? (uint8_t)(crc >> 8) : (uint8_t)crc;
}

static uint8_t cardClock(uint8_t mosi)
{
    uint8_t miso = 0xFFU;

    if (card.silentBytes > 0U)
    {
        card.silentBytes--;
    }
    else if (card.outCount > 0U)
    {
        miso = card.out[card.outHead];
        card.outHead = (card.outHead + 1U) % OUT_QUEUE;
        card.outCount--;
    }
    else if (card.stuckBusy)
    {
        miso = 0x00U;
    }
    else if (card.busyLeft > 0U)
    {
        miso = 0x00U;
        card.busyLeft--;
    }
    else if (card.readActive)
    {
        miso = cardReadByte();
    }
    else
    {
        /* idle */
    }

    /* #1819: a reply on a grid replyShift bits behind the host's. */
    const uint8_t raw = miso;
    if (card.replyShift != 0U)
    {
        miso = (uint8_t)((card.prevRaw << (8U - card.replyShift)) | (raw >> card.replyShift));
    }
    card.prevRaw = raw;

    for (int b = 7; b >= 0; b--)
    {
        if (card.skipBits > 0U)
        {
            card.skipBits--;   /* a clock the card missed */
            continue;
        }
        card.curBit = (unsigned)(7 - b);
        cardBit((mosi >> b) & 1U);
    }
    return miso;
}

/* ---- the pin, the clock and DRV_SPI ---------------------------------------- */

#define SD_CS 7

static bool gCsHigh = true;

/* #1255 instruments: CS rises inside one exclusive-lock session (the hold
 * allows exactly one, at release); no-CS transfers clocked, and any clocked
 * with the card selected. */
static unsigned gLockDepth;
static unsigned gCsRisesThisLock, gCsRisesMax;
static unsigned gNoCsClocked, gNoCsWhileSelected;
/* #1262: whether the card was selected for a transfer with no no-CS clock
 * since, i.e. it may still be driving DataOut (SanDisk SD Card Product Manual
 * v2.2, section 5.23.4); and how often the SD lock was dropped in that state
 * with nothing of the SD client's still queued. */
static bool gMisoDriven;
static unsigned gUnlockMisoDriven;
static unsigned gHoldWithPending;   /* holds taken with transfers still queued */
/* #1657: exclusive phases opened (SD lock taken at depth 0), and phases in
 * which the card was selected before a no-CS clock with CS high completed in
 * that phase. */
static bool gPhaseClocked;
static unsigned gPhasesOpened, gSelectedBeforePhaseClock;

void SYS_PORT_PinSet(SYS_PORT_PIN pin)
{
    if (pin == SD_CS)
    {
        if (!gCsHigh && (gLockDepth > 0U))
        {
            gCsRisesThisLock++;
        }
        gCsHigh = true;
    }
}

void SYS_PORT_PinClear(SYS_PORT_PIN pin)
{
    if (pin == SD_CS)
    {
        if ((gLockDepth > 0U) && !gPhaseClocked)
        {
            gSelectedBeforePhaseClock++;
            gPhaseClocked = true;   /* one count per phase */
        }
        gCsHigh = false;
    }
}

bool SYS_PORT_PinRead(SYS_PORT_PIN pin)
{
    (void) pin;
    return gCsHigh;
}

unsigned gTest1217LogE;

#define LOG_KEEP 16U
static char gLogLines[LOG_KEEP][160];

void test1217_LogE(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void) vsnprintf(gLogLines[gTest1217LogE % LOG_KEEP], sizeof(gLogLines[0]), fmt, ap);
    va_end(ap);
    gTest1217LogE++;
}

/* Whether one of the last LOG_KEEP LOG_E lines contains all of a and b. */
static unsigned loggedCount(const char* a)
{
    const unsigned n = (gTest1217LogE < LOG_KEEP) ? gTest1217LogE : LOG_KEEP;
    unsigned c = 0U;
    for (unsigned i = 0U; i < n; i++)
    {
        c += (strstr(gLogLines[(gTest1217LogE - 1U - i) % LOG_KEEP], a) != NULL) ? 1U : 0U;
    }
    return c;
}

static bool logged(const char* a, const char* b)
{
    const unsigned n = (gTest1217LogE < LOG_KEEP) ? gTest1217LogE : LOG_KEEP;
    for (unsigned i = 0U; i < n; i++)
    {
        const char* line = gLogLines[(gTest1217LogE - 1U - i) % LOG_KEEP];
        if ((strstr(line, a) != NULL) && ((b == NULL) || (strstr(line, b) != NULL)))
        {
            return true;
        }
    }
    return false;
}

#define TIMERS 8U
static uint32_t gNowMs;
static struct {
    bool live;
    uint32_t due;
    SYS_TIME_CALLBACK cb;
    uintptr_t ctx;
    uint32_t gen;
} gTimer[TIMERS];
static uint32_t gTimerGen;

static bool gTimerRefuse;   /* #1255: every registration fails while set */

SYS_TIME_HANDLE SYS_TIME_CallbackRegisterMS(SYS_TIME_CALLBACK cb, uintptr_t ctx, uint32_t ms, SYS_TIME_CALLBACK_TYPE type)
{
    (void) type;
    if (gTimerRefuse)
    {
        return SYS_TIME_HANDLE_INVALID;
    }
    for (uint32_t i = 0U; i < TIMERS; i++)
    {
        if (!gTimer[i].live)
        {
            gTimerGen++;
            gTimer[i].live = true;
            gTimer[i].due = gNowMs + ms;
            gTimer[i].cb = cb;
            gTimer[i].ctx = ctx;
            gTimer[i].gen = gTimerGen;
            return (SYS_TIME_HANDLE)((gTimerGen << 8) | i);
        }
    }
    return SYS_TIME_HANDLE_INVALID;
}

SYS_TIME_RESULT SYS_TIME_TimerDestroy(SYS_TIME_HANDLE h)
{
    const uint32_t i = (uint32_t)h & 0xFFU;
    if ((h != SYS_TIME_HANDLE_INVALID) && (i < TIMERS) && gTimer[i].live &&
            (gTimer[i].gen == ((uint32_t)h >> 8)))
    {
        gTimer[i].live = false;
        return SYS_TIME_SUCCESS;
    }
    return SYS_TIME_ERROR;
}

uint64_t SYS_TIME_Counter64Get(void) { return (uint64_t)gNowMs * 1000U; }
uint32_t SYS_TIME_FrequencyGet(void) { return 1000000U; }
uint32_t SYS_TIME_MSToCount(uint32_t ms) { return ms * 1000U; }

void DRV_SDSPI_RegisterWithSysFs(const SYS_MODULE_INDEX drvIndex) { (void) drvIndex; }

typedef struct {
    bool isRead;
    uint8_t* buf;
    size_t n;
    DRV_SPI_TRANSFER_HANDLE h;
    bool corrupt;
    bool stuck;
    bool started;
    bool noCs;     /* #1255: DRV_SPI_WriteTransferAddNoCs */
    size_t deliver; /* #1235: bytes the card sees before CS rises; n = all */
    bool forceError; /* #1235 r3: all of it clocked, but the transfer reports ERROR */
    uint8_t* rx;   /* #1235 r4: a write-read's receive buffer (buf is its transmit one) */
    bool silent;   /* #1235 r5: delivered in full, then NO event: the completion is lost, DRV_SPI no longer holds it */
    bool foreign;  /* #1337: another client's transfer (the WINC); its event goes to that client, not the SD driver */
} Xfer;

/* FAULT_PARTIAL (#1235): the card sees only the first gFault.partial bytes.
 * CS then rises, the rest is clocked to nobody, and the transfer ends with
 * DRV_SPI_TRANSFER_EVENT_ERROR. That leaves the card where #1235 puts it -- a
 * block partly captured -- and the driver abandons the write as it does for
 * the #567 watchdog's mid-block abort (cause "xfer" rather than
 * "xfer-timeout", and no stuck transfer blocking the queue behind it). */
typedef enum { FAULT_NONE, FAULT_REJECT, FAULT_LOSE, FAULT_CORRUPT, FAULT_PARTIAL } FaultAction;

/* test_1217_driver_uut.c: whether the driver's command FSM is in its resync,
 * and how many CMD24 re-sends the current request has spent. */
extern bool test1217_InResync(void);
extern bool test1217_ResyncBeforeBlock(void); /* #1235 r4 */
extern bool test1217_ResyncAfterBlock(void); /* #1235 r3: in the resync, past its flush */
extern void test1217_PlantResponseByte(unsigned index, uint8_t value);
extern unsigned test1217_WriteRetries(void);
extern unsigned test1217_RetryLimit(void);
extern unsigned test1217_AbortedRingCount(void);
extern DRV_SPI_TRANSFER_HANDLE test1217_LastSubmitted(void);
extern bool test1217_AbortedRingAllPending(void);
extern bool test1337_HandleInAbortedRing(DRV_SPI_TRANSFER_HANDLE h);

/* The next transfer matching all of these takes the action. */
static struct {
    FaultAction action;
    int isRead;      /* 0/1, -1 = either */
    int len;         /* -1 = any */
    int firstByte;   /* -1 = any; writes only */
    int afterCmd;    /* -1 = any; else only once this command's frame has been sent */
    unsigned skip;   /* matches to let through first */
    unsigned times;  /* matches that take the action; 0 means 1 */
    bool exceptResync; /* never match a transfer the resync submits */
    bool exceptNoCs;   /* #1657: never match a no-CS clock (a phase's opening
                        * or closing byte), so "the next transfer" is the
                        * phase's own first transfer */
    bool onlyNoCs;     /* #1657: match only a no-CS clock */
    unsigned partial;  /* FAULT_PARTIAL: bytes delivered */
} gFault;

/* #1235 r2: refuse the Nth 10-byte read the resync submits (its flush reads,
 * counted from arming), independent of gFault so it composes with FAULT_PARTIAL:
 * the abandon and the later refusal are one scenario. 0 = not armed. */
static unsigned gRefuseResyncFlushAt;
static unsigned gResyncFlushReads;
/* #1235 r3: the Nth 10-byte flush read delivers only gPartialResyncFlushBytes
 * bytes and ends in ERROR (the same count as the refusal's). 0 = not armed. */
static unsigned gPartialResyncFlushAt;
static unsigned gPartialResyncFlushBytes;
/* #1235 r3: the Nth 1-byte read the resync submits after its flush is fully
 * clocked and then reports ERROR: the byte arrived, the transfer did not
 * complete. 0 = not armed. */
static unsigned gErrorAfterBlockReadAt;
static unsigned gAfterBlockReads;
/* Same, for the Nth 1-byte read the resync submits in ANY stage (counted from
 * arming). */
static unsigned gErrorResyncBusyReadAt;
static unsigned gResyncBusyReads;
/* #1235 r3: a read that fails part-way leaves the bytes it did not deliver as
 * they were (a failed DMA writes nothing there), instead of the 0xFF this model
 * fills in by default. */
static bool gKeepUndelivered;
static bool gErrorResyncDeliversNothing; /* with gErrorResyncBusyReadAt */
/* #1235 r4: the Nth write-read the resync submits for its 0xFE start token
 * (counted from arming) is clocked in full and then reports ERROR. */
static unsigned gErrorStartTokenWriteAt;
static unsigned gStartTokenWrites;
/* #1235 r4: what MISO carries during the 0xFE start token instead of what the
 * card sent; -1 = the card's own byte. */
static int gStrayStartTokenByte = -1;
static bool gErrorStartTokenDeliversNothing; /* with gErrorStartTokenWriteAt */
/* #1235 r4: what the resync's busy reads before its flush clock instead of the
 * card's byte; -1 = the card's own. */
static int gStrayBeforeBlockByte = -1;
static bool gStrayBeforeBlockOnce;
/* #1235 r5: the Nth 1-byte read the resync submits (counted from arming) is
 * clocked in full -- the byte lands in the buffer -- and then NO event is
 * delivered (a lost completion that is NOT a stuck DMA: DRV_SPI has finished
 * with it). 0 = not armed. */
static unsigned gSilentResyncBusyReadAt;
static unsigned gSilentResyncBusyReads;
/* #1235 r5: the Nth 10-byte flush read the resync submits (counted from
 * arming) is stuck, like FAULT_LOSE: the watchdog gives up on it and the DMA
 * finishes later (spiLateCompletion). Independent of gFault so it composes with
 * FAULT_PARTIAL. 0 = not armed. */
static unsigned gLoseResyncFlushAt;
static unsigned gLoseResyncFlushReads;

/* #1235 r6: the first 2-byte write the command FSM submits after CMD24 (the
 * block's CRC) is clocked in full -- the card gets it -- and then NO event is
 * delivered: the completion is lost. */
static bool gSilentCrcWrite;
/* #1235 r6: the first 512-byte write after CMD24 is clocked in full and then NO
 * event is delivered: the payload's completion is lost. */
static bool gSilentPayloadWrite;

#define SPI_QUEUE 16U
static Xfer gQueue[SPI_QUEUE];
static unsigned gQueueHead, gQueueCount;
static DRV_SPI_TRANSFER_HANDLE gNextHandle;
static DRV_SPI_TRANSFER_EVENT_HANDLER gHandler;
static uintptr_t gHandlerCtx;
static SYS_PORT_PIN gSetupCs;
static bool gHoldCs;   /* #1255: DRV_SPI_ChipSelectHold */
static int gLastFrameCmd;

/* #1217 (stale-ring fix): when set, a transfer submitted to an idle bus
 * completes INSIDE DRV_SPI_*TransferAdd, before it returns -- as a short DMA
 * transfer does on the target, whose completion interrupt preempts the
 * submitting task. Without it this model always completes after the submit
 * returns, which hid a defect that only exists in that window. */
static bool gCompleteInAdd;

static unsigned gLockDepth;
static uint32_t gLockSince;
static uint32_t gLockMaxHeld;

DRV_HANDLE DRV_SPI_Open(uint16_t index, DRV_IO_INTENT intent)
{
    (void) index;
    (void) intent;
    return (DRV_HANDLE)0x100U;
}

void DRV_SPI_TransferEventHandlerSet(DRV_HANDLE h, DRV_SPI_TRANSFER_EVENT_HANDLER cb, uintptr_t ctx)
{
    (void) h;
    gHandler = cb;
    gHandlerCtx = ctx;
}

bool DRV_SPI_TransferSetup(DRV_HANDLE h, DRV_SPI_TRANSFER_SETUP* setup)
{
    (void) h;
    gSetupCs = setup->chipSelect;
    return true;
}

bool DRV_SPI_Lock(DRV_HANDLE h, bool lock)
{
    (void) h;
    if (lock)
    {
        if (gLockDepth == 0U)
        {
            gLockSince = gNowMs;
            gCsRisesThisLock = 0U;
            gPhaseClocked = false;
            gPhasesOpened++;
        }
        gLockDepth++;
        return true;
    }
    if (gLockDepth == 0U)
    {
        return false;
    }
    gLockDepth--;
    if ((gLockDepth == 0U) && gMisoDriven && (gQueueCount == 0U))
    {
        gUnlockMisoDriven++;
    }
    if ((gLockDepth == 0U) && (gCsRisesThisLock > gCsRisesMax))
    {
        gCsRisesMax = gCsRisesThisLock;
    }
    if ((gLockDepth == 0U) && ((gNowMs - gLockSince) > gLockMaxHeld))
    {
        gLockMaxHeld = gNowMs - gLockSince;
    }
    return true;
}

/* drv_spi.c frees a transfer object BEFORE it calls the client's event
 * handler, so a transfer is pending from its submit until its completion
 * starts -- here, while it is in the queue. */
bool DRV_SPI_TransferIsPending(DRV_HANDLE h, DRV_SPI_TRANSFER_HANDLE xfer)
{
    (void) h;
    for (unsigned i = 0U; i < gQueueCount; i++)
    {
        if (gQueue[(gQueueHead + i) % SPI_QUEUE].h == xfer)
        {
            return true;
        }
    }
    return false;
}

bool DRV_SPI_IsExclusiveHolder(DRV_HANDLE h)
{
    (void) h;
    return gLockDepth > 0U;
}

static void spiRun(void);
static unsigned gUnsupervisedRuns; /* #1337: SD transfers clocked after their abort */

/* #1819: the command a write transfer frames, or -1: six bytes from the
 * command byte (7b0ac421), or one 0xFF and then those six (the fix). The model
 * recognises both, so one test file runs on either driver. */
static int frameCmdOf(bool isRead, const uint8_t* b, size_t n)
{
    if (isRead)
    {
        return -1;
    }
    if ((n == 6U) && ((b[0] & 0xC0U) == 0x40U))
    {
        return b[0] & 0x3F;
    }
    if ((n == 7U) && (b[0] == 0xFFU) && ((b[1] & 0xC0U) == 0x40U))
    {
        return b[1] & 0x3F;
    }
    return -1;
}

static unsigned gFramesSent, gFramesLed;   /* frames, and those with a leading 0xFF */

static void spiAdd(bool isRead, void* buf, size_t n, DRV_SPI_TRANSFER_HANDLE* out, bool noCs, uint8_t* rx)
{
    const int fcmd = frameCmdOf(isRead, (const uint8_t*)buf, n);
    bool corrupt = false;
    bool stuck = false;
    size_t deliver = n;

    bool forceError = false;
    bool silent = false;

    if (((gRefuseResyncFlushAt != 0U) || (gPartialResyncFlushAt != 0U)) && isRead && (n == 10U) &&
            test1217_InResync())
    {
        const unsigned reads = ++gResyncFlushReads;
        if (reads == gRefuseResyncFlushAt)
        {
            gRefuseResyncFlushAt = 0U;
            *out = DRV_SPI_TRANSFER_HANDLE_INVALID;
            return;
        }
        if (reads == gPartialResyncFlushAt)
        {
            gPartialResyncFlushAt = 0U;
            deliver = gPartialResyncFlushBytes;
        }
    }
    if ((gErrorAfterBlockReadAt != 0U) && isRead && (n == 1U) && test1217_ResyncAfterBlock() &&
            (++gAfterBlockReads == gErrorAfterBlockReadAt))
    {
        gErrorAfterBlockReadAt = 0U;
        forceError = true;
    }
    if ((gErrorStartTokenWriteAt != 0U) && (rx != NULL) && (n == 1U) && (((uint8_t*)buf)[0] == 0xFEU) &&
            test1217_InResync() && (++gStartTokenWrites == gErrorStartTokenWriteAt))
    {
        gErrorStartTokenWriteAt = 0U;
        gStrayBeforeBlockByte = -1; /* the stray byte was for the busy reads before THIS 0xFE */
        forceError = true;
        if (gErrorStartTokenDeliversNothing)
        {
            deliver = 0U; /* the card is not even clocked */
        }
    }
    if ((gSilentResyncBusyReadAt != 0U) && isRead && (n == 1U) && test1217_InResync() &&
            (++gSilentResyncBusyReads == gSilentResyncBusyReadAt))
    {
        gSilentResyncBusyReadAt = 0U;
        silent = true;
    }
    if (gSilentCrcWrite && !isRead && (rx == NULL) && (n == 2U) && !test1217_InResync() &&
            (gLastFrameCmd == 24))
    {
        gSilentCrcWrite = false;
        silent = true;
    }
    if (gSilentPayloadWrite && !isRead && (rx == NULL) && (n == 512U) && !test1217_InResync() &&
            (gLastFrameCmd == 24))
    {
        gSilentPayloadWrite = false;
        silent = true;
    }
    if ((gLoseResyncFlushAt != 0U) && isRead && (n == 10U) && test1217_InResync() &&
            (++gLoseResyncFlushReads == gLoseResyncFlushAt))
    {
        gLoseResyncFlushAt = 0U;
        stuck = true;
    }
    if ((gErrorResyncBusyReadAt != 0U) && isRead && (n == 1U) && test1217_InResync() &&
            (++gResyncBusyReads == gErrorResyncBusyReadAt))
    {
        gErrorResyncBusyReadAt = 0U;
        forceError = true;
        if (gErrorResyncDeliversNothing)
        {
            deliver = 0U; /* the card is not even clocked */
        }
    }

    if ((gFault.action != FAULT_NONE) &&
            ((gFault.isRead < 0) || (gFault.isRead == (isRead ? 1 : 0))) &&
            ((gFault.len < 0) || ((size_t)gFault.len == n) || ((fcmd >= 0) && (gFault.len == 6))) &&
            ((gFault.firstByte < 0) || (!isRead && ((((uint8_t*)buf)[0] == (uint8_t)gFault.firstByte) ||
                ((fcmd >= 0) && ((0x40 | fcmd) == gFault.firstByte))))) &&
            ((gFault.afterCmd < 0) || (gFault.afterCmd == gLastFrameCmd)) &&
            !(gFault.exceptResync && test1217_InResync()) &&
            !(gFault.exceptNoCs && noCs) &&
            !(gFault.onlyNoCs && !noCs))
    {
        if (gFault.skip > 0U)
        {
            gFault.skip--;
        }
        else
        {
            const FaultAction action = gFault.action;
            if (gFault.times > 1U)
            {
                gFault.times--;
            }
            else
            {
                gFault.action = FAULT_NONE;
            }
            if (action == FAULT_REJECT)
            {
                *out = DRV_SPI_TRANSFER_HANDLE_INVALID;
                return;
            }
            corrupt = (action == FAULT_CORRUPT);
            stuck = (action == FAULT_LOSE);
            if ((action == FAULT_PARTIAL) && (gFault.partial < n))
            {
                deliver = gFault.partial;
            }
        }
    }

    if (fcmd >= 0)
    {
        gLastFrameCmd = fcmd;
        gFramesSent++;
        if (n == 7U)
        {
            gFramesLed++;
        }
    }

    gNextHandle++;
    *out = gNextHandle;
    gQueue[(gQueueHead + gQueueCount) % SPI_QUEUE] = (Xfer){ isRead, (uint8_t*)buf, n, *out, corrupt, stuck, false, noCs, deliver, forceError, rx, silent, false };
    gQueueCount++;
    if (gCompleteInAdd && (gQueueCount == 1U))
    {
        spiRun();
    }
}

void DRV_SPI_WriteTransferAdd(DRV_HANDLE h, void* buf, size_t n, DRV_SPI_TRANSFER_HANDLE* out)
{
    (void) h;
    spiAdd(false, buf, n, out, false, NULL);
}

/* #1235 r4: full duplex. buf is transmitted, rx receives what the card clocks
 * back during the same bytes. */
void DRV_SPI_WriteReadTransferAdd(DRV_HANDLE h, void* tx, size_t ntx, void* rx, size_t nrx,
        DRV_SPI_TRANSFER_HANDLE* out)
{
    (void) h;
    if ((ntx != nrx) || (rx == NULL))
    {
        *out = DRV_SPI_TRANSFER_HANDLE_INVALID; /* not a shape this model clocks */
        return;
    }
    spiAdd(false, tx, ntx, out, false, (uint8_t*)rx);
}

void DRV_SPI_WriteTransferAddNoCs(DRV_HANDLE h, void* buf, size_t n, DRV_SPI_TRANSFER_HANDLE* out)
{
    (void) h;
    spiAdd(false, buf, n, out, true, NULL);
}

/* drv_spi.c: a held CS survives completions; releasing raises it now. */
/* The SD driver is the only client in this model. */
/* #1337: drv_spi.c removes only a transfer still IS_IN_QUEUE; one the DMA has
 * started (IS_PROCESSING, here the started head) stays, and no event is raised
 * for the removed one. */
bool DRV_SPI_TransferCancelQueued(DRV_HANDLE h, DRV_SPI_TRANSFER_HANDLE xfer)
{
    (void) h;
    for (unsigned k = 0U; k < gQueueCount; k++)
    {
        const unsigned at = (gQueueHead + k) % SPI_QUEUE;
        if (gQueue[at].h != xfer)
        {
            continue;
        }
        if ((k == 0U) && gQueue[at].started)
        {
            return false;
        }
        for (unsigned m = k; (m + 1U) < gQueueCount; m++)
        {
            gQueue[(gQueueHead + m) % SPI_QUEUE] = gQueue[(gQueueHead + m + 1U) % SPI_QUEUE];
        }
        gQueueCount--;
        return true;
    }
    return false;
}

/* Per client, as drv_spi.c's is (it scans the pool for this client's
 * handle): a WINC transfer in the queue is not the SD client's. #1657: before,
 * this counted every client's, so the model never sent the phase-opening
 * clock with a WINC transfer queued ahead of it. */
bool DRV_SPI_ClientHasPending(DRV_HANDLE h)
{
    (void) h;
    for (unsigned k = 0U; k < gQueueCount; k++)
    {
        if (!gQueue[(gQueueHead + k) % SPI_QUEUE].foreign)
        {
            return true;
        }
    }
    return false;
}

/* #1657: the detect-poll handover capture is diagnostics only; this model does
 * not drive it, so a poll reads as uncaptured. */
void DRV_SPI_HandoverArm(DRV_HANDLE h)
{
    (void) h;
}

bool DRV_SPI_HandoverGet(DRV_HANDLE h, bool* prevOther, uint8_t* prevLastTx)
{
    (void) h;
    (void) prevOther;
    (void) prevLastTx;
    return false;
}

void DRV_SPI_ChipSelectHold(DRV_HANDLE h, bool hold)
{
    (void) h;
    if (hold && (gQueueCount > 0U))
    {
        gHoldWithPending++;
    }
    gHoldCs = hold;
    if (!hold && (gSetupCs != SYS_PORT_PIN_NONE))
    {
        SYS_PORT_PinSet(gSetupCs);
    }
}

void DRV_SPI_ReadTransferAdd(DRV_HANDLE h, void* buf, size_t n, DRV_SPI_TRANSFER_HANDLE* out)
{
    (void) h;
    spiAdd(true, buf, n, out, false, NULL);
}

static void spiClock(Xfer* x)
{
    /* #1819: the card misses the first clocks of this frame's transfer. With
     * missPastLead the miss starts at the command byte itself, past any
     * leading 0xFF, to reach the erase-reset path on either driver. */
    const int fc = frameCmdOf(x->isRead, x->buf, x->n);
    if ((fc >= 0) && (card.missBits[fc] > 0U) && (!gCsHigh || card.ignoresCs))
    {
        card.skipBits = card.missBits[fc] + (card.missPastLead ? (8U * (unsigned)(x->n - 6U)) : 0U);
        if (card.missTimes[fc] > 1U)
        {
            card.missTimes[fc]--;
        }
        else
        {
            card.missBits[fc] = 0U;
        }
    }
    for (size_t i = 0U; i < x->n; i++)
    {
        const bool selected = !gCsHigh;
        if (selected || card.ignoresCs)
        {
            uint8_t mosi = x->isRead ? 0xFFU : x->buf[i];
            if (x->corrupt && (i == 100U))
            {
                mosi ^= 0x10U;
            }
            uint8_t miso = cardClock(mosi);
            if (x->isRead)
            {
                if ((gStrayBeforeBlockByte >= 0) && (x->n == 1U) && test1217_ResyncBeforeBlock())
                {
                    miso = (uint8_t)gStrayBeforeBlockByte;
                    if (gStrayBeforeBlockOnce)
                    {
                        gStrayBeforeBlockByte = -1;
                    }
                }
                x->buf[i] = selected ? miso : 0xFFU;
            }
            else if (x->rx != NULL)
            {
                if ((gStrayStartTokenByte >= 0) && (x->n == 1U) && (mosi == 0xFEU))
                {
                    miso = (uint8_t)gStrayStartTokenByte;
                }
                x->rx[i] = selected ? miso : 0xFFU;
            }
        }
        else if (x->isRead)
        {
            x->buf[i] = 0xFFU;
        }
        else if (x->rx != NULL)
        {
            x->rx[i] = 0xFFU;
        }
        else
        {
            /* nobody listening */
        }
    }
}

static void spiComplete(Xfer* x)
{
    if (!x->noCs && !gCsHigh)
    {
        gMisoDriven = true;
    }
    if (x->noCs)
    {
        if (gCsHigh && !x->foreign)
        {
            gPhaseClocked = true;
        }
        gMisoDriven = false;
        gNoCsClocked++;
        if (!gCsHigh)
        {
            gNoCsWhileSelected++;
        }
    }
    const bool partial = (x->deliver < x->n);
    if (partial)
    {
        /* #1235: the card sees the prefix; CS rises and the rest goes to
         * nobody (spiClock reads 0xFF for an unselected card). */
        const size_t full = x->n;
        x->n = x->deliver;
        spiClock(x);
        SYS_PORT_PinSet(SD_CS);
        if (x->isRead && !gKeepUndelivered)
        {
            memset(&x->buf[x->deliver], 0xFF, full - x->deliver);
        }
        else if ((x->rx != NULL) && !gKeepUndelivered)
        {
            memset(&x->rx[x->deliver], 0xFF, full - x->deliver);
        }
        x->n = full;
    }
    else
    {
        spiClock(x);
    }
    /* drv_spi.c's RX DMA handler: CS follows the client's setup as it is NOW,
     * unless the client holds it or the transfer is a no-CS one (#1255). */
    if ((gSetupCs != SYS_PORT_PIN_NONE) && !gHoldCs && !x->noCs)
    {
        SYS_PORT_PinSet(gSetupCs);
    }
    if (x->foreign)
    {
        return; /* #1337: the WINC driver's event, not the SD driver's */
    }
    gHandler((partial || x->forceError) ? DRV_SPI_TRANSFER_EVENT_ERROR : DRV_SPI_TRANSFER_EVENT_COMPLETE, x->h, gHandlerCtx);
}

/* One interrupt's worth of bus progress. A stuck head stays put, as a lost DMA
 * completion does: it blocks everything queued behind it. */
static void spiRun(void)
{
    if (gQueueCount == 0U)
    {
        return;
    }
    if (gQueue[gQueueHead].started)
    {
        return;
    }
    if ((gSetupCs != SYS_PORT_PIN_NONE) && !gQueue[gQueueHead].noCs)
    {
        SYS_PORT_PinClear(gSetupCs);
    }
    Xfer x = gQueue[gQueueHead];
    if (x.stuck)
    {
        gQueue[gQueueHead].started = true;
        return;
    }
    gQueueHead = (gQueueHead + 1U) % SPI_QUEUE;
    gQueueCount--;
    if (!x.foreign && test1337_HandleInAbortedRing(x.h))
    {
        gUnsupervisedRuns++; /* #1337: the driver gave up on it; it still reaches the bus */
    }
    if (x.silent)
    {
        /* The DMA ran and the card was clocked, so the bytes are in the buffer;
         * the completion never reaches the driver, and CS is not raised. */
        spiClock(&x);
        return;
    }
    spiComplete(&x);
}

/* #1255: see stubs/sdspi_1217/xc.h. Each read is 10 us of CP0 count at the
 * stub's 200 MHz, and one interrupt's worth of bus progress. */
uint32_t test1255_CpCount(void)
{
    static uint32_t count;
    spiRun();
    count += 1000U;
    return count;
}

/* The stuck head finally finishes, long after the watchdog gave up on it. */
static void spiLateCompletion(void)
{
    Xfer x = gQueue[gQueueHead];
    gQueueHead = (gQueueHead + 1U) % SPI_QUEUE;
    gQueueCount--;
    if (!x.noCs)
    {
        SYS_PORT_PinClear(SD_CS);
    }
    spiComplete(&x);
}

/* drv_spi.c's RX DMA handler, when the transfer's client handle no longer
 * matches an open client: it frees the object WITHOUT calling any event
 * handler. Everything queued goes that way here. */
static void spiDropAllWithoutEvents(void)
{
    gQueueHead = (gQueueHead + gQueueCount) % SPI_QUEUE;
    gQueueCount = 0U;
}

/* #1337: a WINC transfer already queued when the SD driver takes the bus, and
 * slow to finish: SD transfers queue behind it and have NOT started when the SD
 * watchdog aborts them. */
static uint8_t gForeignBuf[64];
static void foreignStuckHead(void)
{
    ASSERT_EQ(gQueueCount, 0);
    gNextHandle++;
    memset(gForeignBuf, 0xCA, sizeof(gForeignBuf));
    gQueue[gQueueHead] = (Xfer){ .isRead = false, .buf = gForeignBuf, .n = sizeof(gForeignBuf),
                                 .h = gNextHandle, .stuck = true, .noCs = true,
                                 .deliver = sizeof(gForeignBuf), .foreign = true };
    gQueueCount = 1U;
}

/* The WINC transfer at the head finally finishes; what queued behind it runs. */
static void foreignHeadCompletes(void)
{
    ASSERT_TRUE(gQueueCount > 0U);
    ASSERT_TRUE(gQueue[gQueueHead].foreign);
    gQueueHead = (gQueueHead + 1U) % SPI_QUEUE;
    gQueueCount--;
}

/* WINC traffic: the card sees it if it is selected or clocks regardless. */
static void wincTraffic(unsigned bytes)
{
    static const uint8_t pattern[8] = { 0xCA, 0x00, 0x10, 0x70, 0x58, 0x00, 0x00, 0x20 };
    for (unsigned i = 0U; i < bytes; i++)
    {
        if (!gCsHigh || card.ignoresCs)
        {
            (void) cardClock(pattern[i % sizeof(pattern)]);
        }
    }
}

/* ---- running the driver ---------------------------------------------------- */

extern void test1217_DriverReset(void);
extern void test1255_ForceAttached(void);
extern void DRV_SDSPI_ReleaseBus(SYS_MODULE_OBJ object);

static DRV_SDSPI_CLIENT_OBJ gClients[1];
static DRV_SDSPI_BUFFER_OBJ gBuffers[2];
static DRV_HANDLE gHandle;
static int gLastEvent;
static unsigned gEventsSeen;

static void onEvent(SYS_MEDIA_BLOCK_EVENT event, SYS_MEDIA_BLOCK_COMMAND_HANDLE h, uintptr_t ctx)
{
    (void) h;
    (void) ctx;
    gLastEvent = (int)event;
    gEventsSeen++;
}

/* One pass of the SD task's loop, about a millisecond apart. */
/* #1657: when nonzero, the WINC transfer at the head of the queue finishes
 * once the model clock reaches this time (ms). */
static uint32_t gForeignDoneAtMs;

static void pass(void)
{
    DRV_SDSPI_Tasks(0);
    spiRun();
    gNowMs++;
    if ((gForeignDoneAtMs != 0U) && ((int32_t)(gNowMs - gForeignDoneAtMs) >= 0))
    {
        gForeignDoneAtMs = 0U;
        foreignHeadCompletes();
    }
    for (uint32_t i = 0U; i < TIMERS; i++)
    {
        if (gTimer[i].live && ((int32_t)(gNowMs - gTimer[i].due) >= 0))
        {
            gTimer[i].live = false;
            gTimer[i].cb(gTimer[i].ctx);
        }
    }
    if ((card.busyLeft > 0U) && !card.stuckBusy)
    {
        card.busyLeft--;
    }
}

static void passes(unsigned n)
{
    for (unsigned i = 0U; i < n; i++)
    {
        pass();
    }
}

/* Most tests exercise protected mode, which SD:PROTect 1 selects; the driver's
 * own default is fast mode. startDriver() opts in unless a test asks for the
 * default. Applied before the first media init, so no reinit happens. */
static bool gUseDriverDefault;

static void resetAll(void)
{
    memset(&card, 0, sizeof(card));
    card.prevRaw = 0xFFU;
    gFramesSent = gFramesLed = 0U;
    card.nextWriteR1 = -1;
    card.programBusy = 3U;
    card.diesOnMultiReject = true;
    for (unsigned s = 0U; s < SECTORS; s++)
    {
        memset(card.sector[s], (int)(0xA0U + s), BLOCK);
    }
    memset(gTimer, 0, sizeof(gTimer));
    memset(&gFault, 0, sizeof(gFault));
    gRefuseResyncFlushAt = 0U;
    gResyncFlushReads = 0U;
    gPartialResyncFlushAt = 0U;
    gPartialResyncFlushBytes = 0U;
    gErrorAfterBlockReadAt = 0U;
    gAfterBlockReads = 0U;
    gErrorResyncBusyReadAt = 0U;
    gResyncBusyReads = 0U;
    gKeepUndelivered = false;
    gErrorResyncDeliversNothing = false;
    gErrorStartTokenWriteAt = 0U;
    gStartTokenWrites = 0U;
    gStrayStartTokenByte = -1;
    gErrorStartTokenDeliversNothing = false;
    gStrayBeforeBlockByte = -1;
    gStrayBeforeBlockOnce = false;
    gSilentResyncBusyReadAt = 0U;
    gSilentResyncBusyReads = 0U;
    gLoseResyncFlushAt = 0U;
    gLoseResyncFlushReads = 0U;
    gFault.isRead = -1;
    gFault.len = -1;
    gFault.firstByte = -1;
    gFault.afterCmd = -1;
    gQueueHead = gQueueCount = 0U;
    gUnsupervisedRuns = 0U;
    gNowMs = 0U;
    gLastFrameCmd = -1;
    gLockDepth = 0U;
    gLockMaxHeld = 0U;
    gCompleteInAdd = false;
    gTimerRefuse = false;
    gCsHigh = true;
    gSetupCs = SYS_PORT_PIN_NONE;
    gHoldCs = false;
    gCsRisesThisLock = gCsRisesMax = 0U;
    gNoCsClocked = gNoCsWhileSelected = 0U;
    gMisoDriven = false;
    gUnlockMisoDriven = 0U;
    gHoldWithPending = 0U;
    gPhaseClocked = false;
    gPhasesOpened = gSelectedBeforePhaseClock = 0U;
    gForeignDoneAtMs = 0U;
    gLastEvent = -1;
    gEventsSeen = 0U;
    gTest1217LogE = 0U;
    /* LOG_E_ONCE counts without storing a line, so the ring would otherwise
     * keep a PREVIOUS test's text where this test's count says nothing was
     * written, and logged() would find it (#1235 r4). */
    memset(gLogLines, 0, sizeof(gLogLines));
    gUseDriverDefault = false;
    memset(gClients, 0, sizeof(gClients));
    memset(gBuffers, 0, sizeof(gBuffers));
    test1217_DriverReset();
}

static void startDriver(void)
{
    DRV_SDSPI_INIT init;
    memset(&init, 0, sizeof(init));
    init.numClients = 1U;
    init.clientObjPool = (uintptr_t)&gClients[0];
    init.bufferObjPool = (uintptr_t)&gBuffers[0];
    init.bufferObjPoolSize = 2U;
    init.chipSelectPin = SD_CS;
    init.writeProtectPin = SYS_PORT_PIN_NONE;
    init.sdcardSpeedHz = 20000000U;
    init.pollingIntervalMs = 1000U;
    init.isFsEnabled = false;
    (void) DRV_SDSPI_Initialize(0, (const SYS_MODULE_INIT*)&init);
    if (!gUseDriverDefault)
    {
        DRV_SDSPI_SetCrcMode(0, true);
    }
    gHandle = DRV_SDSPI_Open(0, DRV_IO_INTENT_READWRITE);
    DRV_SDSPI_EventHandlerSet(gHandle, (const void*)onEvent, 0U);
}

static bool runUntilAttached(unsigned maxPasses)
{
    for (unsigned i = 0U; i < maxPasses; i++)
    {
        if (DRV_SDSPI_IsAttached(gHandle))
        {
            return true;
        }
        pass();
    }
    return false;
}

static void bootCard(void)
{
    resetAll();
    startDriver();
    ASSERT_TRUE(runUntilAttached(20000U));
}

static int writeBlocks(uint32_t lba, const uint8_t* data, uint32_t n)
{
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    const unsigned seen = gEventsSeen;

    DRV_SDSPI_AsyncWrite(gHandle, &h, (void*)data, lba, n);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    for (unsigned i = 0U; (i < 20000U) && (gEventsSeen == seen); i++)
    {
        pass();
    }
    ASSERT_TRUE(gEventsSeen != seen);
    return gLastEvent;
}

static void fill(uint8_t* buf, size_t n, uint8_t seed)
{
    for (size_t i = 0U; i < n; i++)
    {
        /* i / BLOCK: every block differs, or a stale per-block CRC would pass. */
        buf[i] = (uint8_t)(seed + (i * 7U) + (i / BLOCK));
    }
}

static unsigned cmdCount(int cmd)
{
    unsigned c = 0U;
    for (unsigned i = 0U; (i < card.eventCount) && (i < EVENT_LOG); i++)
    {
        if (card.events[i] == cmd)
        {
            c++;
        }
    }
    return c;
}

/* First event at or after `from` that is any of the given ones. -1 if none. */
static int firstOf(unsigned from, int a, int b, int c)
{
    for (unsigned i = from; (i < card.eventCount) && (i < EVENT_LOG); i++)
    {
        const int e = card.events[i];
        if ((e == a) || (e == b) || (e == c))
        {
            return e;
        }
    }
    return -1;
}

static bool sectorIs(uint32_t lba, const uint8_t* expected)
{
    return memcmp(card.sector[lba], expected, BLOCK) == 0;
}

static bool sectorUntouched(uint32_t lba)
{
    for (unsigned i = 0U; i < BLOCK; i++)
    {
        if (card.sector[lba][i] != (uint8_t)(0xA0U + lba))
        {
            return false;
        }
    }
    return true;
}

/* The card is out of any write: the next write works and lands where it should. */
static void assertCardHealthy(uint32_t lba)
{
    uint8_t data[BLOCK];
    fill(data, sizeof(data), 0x3CU);
    ASSERT_EQ(writeBlocks(lba, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(lba, data));
    ASSERT_EQ(card.state, CARD_READY);
    ASSERT_EQ(gLockDepth, 0);
}

/* #1337: an aborted transfer that LANDS after its abort may have overwritten a
 * buffer the caller filled before the landing, so the first request after it
 * is refused at start (and every request queued at the landing): an SD error,
 * not data. This asserts exactly one such refusal. */
static void assertRefusedAfterLanding(uint32_t lba)
{
    uint8_t probe[BLOCK];
    DRV_SDSPI_ABORT_STATS before;
    DRV_SDSPI_ABORT_STATS after;

    DRV_SDSPI_GetAbortStats(0, &before);
    fill(probe, sizeof(probe), 0x7EU);
    ASSERT_EQ(writeBlocks(lba, probe, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    DRV_SDSPI_GetAbortStats(0, &after);
    ASSERT_EQ(after.refused - before.refused, 1);
    ASSERT_FALSE(sectorIs(lba, probe));
}

/* DRV_SDSPI_ABORT_DRAIN_MS (drv_sdspi_local.h, not visible here); the UUT
 * exports the real value and main() checks the two agree. */
#define DRV_SDSPI_ABORT_DRAIN_MS_FOR_TEST 100U
extern unsigned test1337_DrainMs(void);
extern bool test1337_FrameBuiltWhilePending(void);

/* #1337 (e): the five SPIBus:STATs? abort counters, read as the SCPI handler
 * reads them. */
static DRV_SDSPI_ABORT_STATS abortStats(void)
{
    DRV_SDSPI_ABORT_STATS s;
    DRV_SDSPI_GetAbortStats(0, &s);
    return s;
}

static void assertAbortStats(uint32_t drains, uint32_t timeouts, uint32_t dequeued,
                             uint32_t refused, uint32_t landings)
{
    const DRV_SDSPI_ABORT_STATS s = abortStats();
    if (getenv("DBG1337") != NULL)
    {
        printf("    abort stats: drains=%u timeouts=%u dequeued=%u refused=%u landings=%u\n",
               (unsigned)s.drains, (unsigned)s.drainTimeouts, (unsigned)s.dequeued,
               (unsigned)s.refused, (unsigned)s.lateLandings);
    }
    ASSERT_EQ(s.drains, drains);
    ASSERT_EQ(s.drainTimeouts, timeouts);
    ASSERT_EQ(s.dequeued, dequeued);
    ASSERT_EQ(s.refused, refused);
    ASSERT_EQ(s.lateLandings, landings);
}

/* #1337: the host build of DRV_SDSPI_TEST_HOOK_SEQ (test_1217_driver_uut.c).
 * Armed with a point, it lands the stuck transfer there, inside
 * DRV_SDSPI_SetupXfer: 0 = after the caller filled its buffer and before the
 * request is numbered, 1 = after it is numbered and before it is queued. */
static int gSeqHookAt = -1;

/* #1337: every submit the driver attempted while an aborted transfer was
 * pending, across the WHOLE run, by site (DRV_SDSPI_TEST_HOOK_REFUSED). Never
 * reset: the last test reads them. */
static unsigned gRefusedWhilePending[2];
void test1337_RefusedHook(int site)
{
    if ((site == 0) || (site == 1))
    {
        gRefusedWhilePending[site]++;
    }
}
void test1337_SeqHook(int point)
{
    if (point == gSeqHookAt)
    {
        gSeqHookAt = -1;
        spiLateCompletion();
    }
}

/* ---- normal operation ------------------------------------------------------ */

TEST(init_turns_crc_on_with_valid_frames)
{
    bootCard();
    ASSERT_TRUE(card.crcOn);
    ASSERT_EQ(cmdCount(EV_BAD_CRC7), 0);
    ASSERT_EQ(cmdCount(59), 1);
}

TEST(driver_default_is_fast_mode)
{
    uint8_t data[3U * BLOCK];

    resetAll();
    gUseDriverDefault = true;
    startDriver();
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_EQ(cmdCount(59), 0);
    ASSERT_TRUE(!card.crcOn);

    fill(data, sizeof(data), 0x5AU);
    ASSERT_EQ(writeBlocks(10U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(12U, &data[2U * BLOCK]));
    ASSERT_EQ(cmdCount(25), 1);
}

TEST(normal_single_and_multi_writes_are_accepted)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x11U);

    ASSERT_EQ(writeBlocks(5U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(5U, data));
    ASSERT_EQ(writeBlocks(10U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(10U, &data[0U]));
    ASSERT_TRUE(sectorIs(11U, &data[BLOCK]));
    ASSERT_TRUE(sectorIs(12U, &data[2U * BLOCK]));

    /* A write that finished cleanly leaves no doubt behind: no resync before the
     * next command, whose 0xFD would show up here as a bad-CRC ghost frame. */
    ASSERT_EQ(writeBlocks(6U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(writeBlocks(7U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);

    ASSERT_EQ(cmdCount(EV_BLOCK_REJECTED), 0);
    ASSERT_EQ(cmdCount(EV_BAD_CRC7), 0);
    ASSERT_EQ(card.state, CARD_READY);
    ASSERT_EQ(gLockDepth, 0);

    /* #1217: with CRC on, the 3-block request went out as three CMD24s. */
    ASSERT_EQ(cmdCount(25), 0);
    ASSERT_EQ(cmdCount(24), 6);
}

TEST(detect_polling_works_with_crc_on)
{
    bootCard();
    const unsigned before = cmdCount(10);
    passes(5000U);
    ASSERT_TRUE(cmdCount(10) > before);
    ASSERT_EQ(cmdCount(EV_BAD_CRC7), 0);
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
}

/* ---- a write abandoned before the data token ------------------------------- */

/* The issue's headline. The driver gives up after CMD24; the card waits.
 *
 * Every attempt is abandoned the same way, the first send and each re-send in
 * DRV_SDSPI_TASK_READ_WRITE_ABORT, so the request does fail and leaves the card
 * waiting. The resync's own 0xFE is exempt: it is not the write's token. A
 * single abandon is retried and lands, see abandoned_cmd24_is_retried_and_lands. */
static void abandonBeforeToken(uint32_t lba, const uint8_t* data)
{
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    gFault.times = 1U + test1217_RetryLimit();
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(lba, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE); /* every attempt was abandoned */
    ASSERT_EQ(test1217_WriteRetries(), test1217_RetryLimit());
    ASSERT_EQ(card.state, CARD_WAIT_SINGLE); /* the premise: it really is waiting */
}

/* The common case: one abandon, and the re-send in the same request lands. */
TEST(abandoned_cmd24_is_retried_and_lands)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x21U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    gFault.exceptResync = true;
    const unsigned mark = card.eventCount;
    ASSERT_EQ(writeBlocks(19U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);

    ASSERT_EQ(gFault.action, FAULT_NONE);
    /* CMD24, abandoned; the filler, rejected; CMD24 again, programmed. */
    ASSERT_EQ(firstOf(mark, EV_BLOCK_REJECTED, EV_BLOCK_PROGRAMMED, -1), EV_BLOCK_REJECTED);
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED), 1);
    ASSERT_TRUE(sectorIs(19U, data));
    ASSERT_EQ(test1217_WriteRetries(), 1U);
    ASSERT_EQ(card.state, CARD_READY);
    ASSERT_TRUE(gCsHigh);
    ASSERT_EQ(gLockDepth, 0);
}

TEST(abandoned_write_next_write_does_not_store_its_own_command)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x22U);
    abandonBeforeToken(20U, data);
    ASSERT_TRUE(gCsHigh);
    ASSERT_EQ(gLockDepth, 0);

    /* The retry: FatFs still holds the dirty sector. */
    const unsigned mark = card.eventCount;
    ASSERT_EQ(writeBlocks(20U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(firstOf(mark, EV_BLOCK_REJECTED, 24, -1), EV_BLOCK_REJECTED);
    ASSERT_TRUE(sectorIs(20U, data));
    ASSERT_EQ(card.state, CARD_READY);
}

TEST(abandoned_write_detect_poll_is_not_captured)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x23U);
    abandonBeforeToken(21U, data);

    /* No retry: the next thing on the bus is the once-a-second CMD10. */
    const unsigned mark = card.eventCount;
    passes(1500U);
    ASSERT_EQ(firstOf(mark, EV_BLOCK_REJECTED, 10, 0), EV_BLOCK_REJECTED);
    ASSERT_TRUE(sectorUntouched(21U));
    ASSERT_TRUE(cmdCount(10) > 0U);
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
    assertCardHealthy(22U);
}

/* The sequence in #1217's damaged sectors: WiFi traffic fills the rest of the
 * 512 bytes. Worst case: the card clocks in its data phase even with CS high. */
TEST(abandoned_write_winc_traffic_is_not_programmed)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x24U);
    card.ignoresCs = true;
    abandonBeforeToken(23U, data);
    wincTraffic(600U);
    card.ignoresCs = false;

    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED), 0);
    ASSERT_TRUE(sectorUntouched(23U));
    assertCardHealthy(24U);
}

/* A lost completion in the buffer path's own wait state: the token's write. */
TEST(buffer_abort_raises_chip_select)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x33U);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    ASSERT_EQ(writeBlocks(58U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_TRUE(gCsHigh);
    ASSERT_EQ(gLockDepth, 0);
    spiLateCompletion();
    assertRefusedAfterLanding(60U);
    assertCardHealthy(59U);
}

/* A lost completion in the command executor, on a path with no buffer abort
 * after it to cover for it: the detect poll. */
TEST(command_abort_raises_chip_select)
{
    bootCard();
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.afterCmd = 10;
    gLastFrameCmd = -1;
    for (unsigned i = 0U; (i < 5000U) && (gFault.action != FAULT_NONE); i++)
    {
        pass();
    }
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_FALSE(gCsHigh); /* the premise: the stuck read holds it low */
    passes(600U);          /* past the #567 watchdog */
    ASSERT_TRUE(gCsHigh);
    spiLateCompletion();
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_EQ(gLockDepth, 0);
}

TEST(abort_leaves_chip_select_high_for_winc_traffic)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x25U);

    /* The completion for the R1 read never arrives, so the driver aborts with
     * the transfer still holding CS low. */
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.afterCmd = 24;
    ASSERT_EQ(writeBlocks(25U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);

    ASSERT_TRUE(gCsHigh);
    wincTraffic(600U);
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED), 0);
    ASSERT_TRUE(sectorUntouched(25U));

    spiLateCompletion();
    ASSERT_TRUE(gCsHigh);
}

/* Handler ordering: DRV_SPI raises CS itself only if setup still names the pin. */
TEST(late_completion_of_an_aborted_transfer_raises_chip_select)
{
    uint8_t data[BLOCK];
    DRV_SPI_TRANSFER_SETUP noCs;

    bootCard();
    fill(data, sizeof(data), 0x26U);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.afterCmd = 24;
    ASSERT_EQ(writeBlocks(26U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);

    memset(&noCs, 0, sizeof(noCs));
    noCs.chipSelect = SYS_PORT_PIN_NONE;
    (void) DRV_SPI_TransferSetup(gHandle, &noCs);
    spiLateCompletion();
    ASSERT_TRUE(gCsHigh);

    gSetupCs = SD_CS;
    passes(10U);
    assertRefusedAfterLanding(28U);
    assertCardHealthy(27U);
}

/* #1217 field trigger. Every trip to STANDBY runs DRV_SDSPI_ReleaseBus, which
 * recorded the last transfer in the aborted-transfer ring although that
 * transfer had completed long before, so no late completion would ever clear
 * the entry. DRV_SPI hands out the same handle value again after one
 * token/index cycle (759.2 s on the bench), and the stale entry then swallowed
 * the new transfer's completion: the watchdog abandoned the write 500 ms later
 * as cause=xfer-timeout. Rewinding the handle counter is that reuse; completing
 * inside TransferAdd is the DMA interrupt beating the submit's return. */
TEST(release_bus_after_a_completed_transfer_does_not_swallow_a_reused_handle)
{
    uint8_t data[BLOCK];

    bootCard();
    gCompleteInAdd = true;
    fill(data, sizeof(data), 0x71U);
    ASSERT_EQ(writeBlocks(31U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);

    const DRV_SPI_TRANSFER_HANDLE last = test1217_LastSubmitted();
    ASSERT_TRUE(last != DRV_SPI_TRANSFER_HANDLE_INVALID);
    ASSERT_FALSE(DRV_SPI_TransferIsPending(gHandle, last)); /* the premise */
    DRV_SDSPI_ReleaseBus(0);
    ASSERT_EQ(test1217_AbortedRingCount(), 0);

    passes(1500U);
    ASSERT_TRUE(runUntilAttached(20000U));
    gNextHandle = last - 1U; /* the counter wraps: `last` is handed out again */
    fill(data, sizeof(data), 0x72U);
    ASSERT_EQ(writeBlocks(32U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(32U, data));
    ASSERT_FALSE(logged("cause=xfer-timeout", NULL));
    ASSERT_FALSE(logged("write in doubt", NULL));
}

/* The other half of the fix: the forget that cleared a reused handle ran AFTER
 * the submit, which a completion inside TransferAdd beats. A stale entry must
 * be gone before the submit, whatever planted it. */
TEST(stale_ring_entry_is_pruned_before_the_submit_that_reuses_its_handle)
{
    uint8_t data[BLOCK];

    bootCard();
    gCompleteInAdd = true;
    gFault.action = FAULT_LOSE; /* abort a write: its transfer is recorded */
    gFault.isRead = 1;
    gFault.afterCmd = 24;
    fill(data, sizeof(data), 0x73U);
    ASSERT_EQ(writeBlocks(33U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_TRUE(test1217_AbortedRingCount() > 0U);
    ASSERT_TRUE(test1217_AbortedRingAllPending());

    /* The recorded transfers leave DRV_SPI with no completion event at all,
     * so nothing will consume their entries: they are now stale. */
    const DRV_SPI_TRANSFER_HANDLE lost = gQueue[gQueueHead].h;
    spiDropAllWithoutEvents();
    ASSERT_FALSE(test1217_AbortedRingAllPending()); /* the premise */
    /* #1337: DRV_SPI let them go without an event, so they may have landed.
     * The prune at the start of the next pass finds that: a landing. */
    pass();
    ASSERT_TRUE(runUntilAttached(20000U));
    assertRefusedAfterLanding(34U);

    /* `lost` handed out again, its completion beating the submit's return:
     * the stale entry must be gone before that submit. */
    gNextHandle = lost - 1U;
    fill(data, sizeof(data), 0x74U);
    ASSERT_EQ(writeBlocks(35U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(35U, data));
    ASSERT_FALSE(logged("cause=xfer-timeout", NULL));
    ASSERT_TRUE(test1217_AbortedRingAllPending());
}

/* Recording is gated on the transfer still being pending, not removed: an
 * aborted transfer DRV_SPI still holds must stay in the ring until its late
 * completion arrives, or that completion would complete a later transfer.
 * #1337: the driver submits nothing more while it is pending (before, its later
 * submits queued behind the stuck head and were recorded too). */
TEST(aborted_transfer_still_pending_survives_the_prune_until_it_completes)
{
    uint8_t data[BLOCK];

    bootCard();
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.afterCmd = 24;
    fill(data, sizeof(data), 0x75U);
    ASSERT_EQ(writeBlocks(36U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    const DRV_SPI_TRANSFER_HANDLE lost = gQueue[gQueueHead].h;
    const DRV_SPI_TRANSFER_HANDLE submitted = gNextHandle;
    passes(2000U); /* pruning on every pass, submitting nothing */
    ASSERT_EQ(gNextHandle, submitted);
    ASSERT_TRUE(test1217_AbortedRingCount() > 0U);
    ASSERT_TRUE(test1217_AbortedRingAllPending());
    ASSERT_TRUE(DRV_SPI_TransferIsPending(gHandle, lost));
    spiLateCompletion();
    passes(50U);
    ASSERT_EQ(test1217_AbortedRingCount(), 0);
    ASSERT_TRUE(runUntilAttached(20000U));
    assertRefusedAfterLanding(38U);
    assertCardHealthy(37U);
}

/* #1255: SPI mode needs CS held from the command through the response and
 * data (SanDisk SD Card Product Manual v2.2, section 3.3), and the card frees
 * MISO only on a clock after CS rises (section 5.23.4). DRV_SPI raised CS after
 * every transfer, so it rose many times inside one request. Now it rises once,
 * at release, and one byte is then clocked with the card deselected. */
TEST(cs_is_held_for_a_whole_request_then_clocked_once_deselected)
{
    uint8_t data[BLOCK * 4U];

    bootCard();
    gCsRisesMax = gNoCsClocked = gNoCsWhileSelected = 0U;
    fill(data, sizeof(data), 0x5AU);
    ASSERT_EQ(writeBlocks(40U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(writeBlocks(41U, data, 4U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gCsRisesMax, 1);
    ASSERT_TRUE(gNoCsClocked >= 2U);
    ASSERT_EQ(gNoCsWhileSelected, 0);
    ASSERT_TRUE(gCsHigh);
    assertCardHealthy(45U);
}

/* #1262: the card keeps driving DataOut after CS rises until one more clock,
 * and the next transfer on the bus is usually the WINC's, whose first byte
 * then reads with bit 7 set. #1255 clocked that byte only after a request
 * that held CS; card init, the write resync and every phase without a hold
 * dropped the lock with the card still driving. Every unlock must now come
 * after a no-CS clock, except while an abandoned transfer is still queued
 * (then the byte would only queue behind it; see
 * DRV_SDSPI_SPIExclusiveAccess). Fails on the #1255-only trigger. */
TEST(every_sd_unlock_follows_a_miso_release_clock)
{
    uint8_t data[BLOCK * 4U];

    resetAll();
    startDriver();
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_EQ(gUnlockMisoDriven, 0);         /* card init */
    fill(data, sizeof(data), 0x62U);
    ASSERT_EQ(writeBlocks(50U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(writeBlocks(51U, data, 4U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    passes(200U);
    ASSERT_EQ(gUnlockMisoDriven, 0);
    ASSERT_EQ(gNoCsWhileSelected, 0);
    assertCardHealthy(56U);
}

/* #1262 audit: INIT_INCR_CLK_SPD now takes the bus before its dummy read.
 * If that read fails, init goes to INIT_ERROR and the attach FSM leaves for
 * the polling timer at once, so INIT_ERROR's own release waits for the next
 * init attempt; with the card gone there may be none, and WiFi stays locked
 * out. The lock must be back at depth 0 as soon as init has failed. */
TEST(failed_init_dummy_read_gives_the_bus_back)
{
    resetAll();
    gFault.action = FAULT_REJECT;   /* the 10-byte dummy read is init's only one */
    gFault.isRead = 1;
    gFault.len = 10;
    startDriver();
    unsigned i;
    for (i = 0U; (i < 20000U) && (gFault.action != FAULT_NONE); i++)
    {
        pass();
    }
    ASSERT_TRUE(gFault.action == FAULT_NONE);   /* the premise: it was rejected */
    passes(3U);
    ASSERT_FALSE(DRV_SDSPI_IsAttached(gHandle));
    ASSERT_EQ(gLockDepth, 0);
    ASSERT_TRUE(runUntilAttached(20000U));       /* and the retry still attaches */
    assertCardHealthy(60U);
}

/* #1255 audit: after a watchdog abandon the MISO-release byte queues behind
 * the stuck transfer and starts only after the SD lock is gone, when a WINC
 * transfer can be on the bus. Sent by switching the client setup, it would
 * start under whatever setup was current by then and select the card; as a
 * no-CS transfer it runs deselected however late it starts. (The SD read the
 * driver had already queued behind the stuck one also starts unlocked and
 * selects the card; that predates #1255 and is not this test's subject.) */
TEST(miso_release_byte_behind_an_abandoned_transfer_never_selects_the_card)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x5BU);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.afterCmd = 24;
    ASSERT_EQ(writeBlocks(46U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    gNoCsClocked = gNoCsWhileSelected = 0U;
    spiLateCompletion();
    while ((gQueueCount > 0U) && (gLockDepth == 0U))
    {
        spiRun();
    }
    /* #1337: nothing is queued behind an aborted transfer any more, so no
     * release byte ran at all; the property holds trivially. */
    ASSERT_EQ(gNoCsClocked, 0);
    ASSERT_EQ(gNoCsWhileSelected, 0);
    ASSERT_TRUE(gCsHigh);
    ASSERT_TRUE(runUntilAttached(20000U));
    assertRefusedAfterLanding(48U);
    assertCardHealthy(47U);
}

/* #1255 audit r2: the hold is client-wide, so a request that took it while an
 * abandoned request's transfers were still queued would hold CS low through
 * them, and through any WINC transfer queued between them. Such a request runs
 * without the hold. */
TEST(no_hold_while_an_abandoned_requests_transfers_are_queued)
{
    uint8_t data[BLOCK];
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;

    bootCard();
    fill(data, sizeof(data), 0x5CU);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.afterCmd = 24;
    ASSERT_EQ(writeBlocks(48U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    gTimerRefuse = true;   /* the resync gives up at once, transfers still queued */
    passes(40U);
    gTimerRefuse = false;
    ASSERT_TRUE(gQueueCount > 0U);   /* the premise */
    test1255_ForceAttached();
    DRV_SDSPI_AsyncWrite(gHandle, &h, data, 49U, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    passes(20U);
    ASSERT_EQ(gHoldWithPending, 0);
    ASSERT_FALSE(gHoldCs);
}

/* The first R1 is what the abort lost, so the flag cannot wait for it. */
TEST(write_in_doubt_is_recorded_before_the_r1_is_read)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x27U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 1;
    gFault.afterCmd = 24;
    gFault.times = 1U + test1217_RetryLimit(); /* every attempt */
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(28U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(card.state, CARD_WAIT_SINGLE);

    const unsigned mark = card.eventCount;
    ASSERT_EQ(writeBlocks(28U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(firstOf(mark, EV_BLOCK_REJECTED, 24, -1), EV_BLOCK_REJECTED);
    ASSERT_TRUE(sectorIs(28U, data));
}

TEST(write_in_doubt_survives_release_bus)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x28U);
    abandonBeforeToken(29U, data);

    const unsigned mark = card.eventCount;
    DRV_SDSPI_ReleaseBus(0);
    ASSERT_TRUE(gCsHigh);
    passes(1500U);
    ASSERT_TRUE(runUntilAttached(20000U));

    /* ReleaseBus restarts detection, so the next command is CMD0. */
    ASSERT_EQ(firstOf(mark, EV_BLOCK_REJECTED, 0, 10), EV_BLOCK_REJECTED);
    ASSERT_TRUE(sectorUntouched(29U));
    ASSERT_EQ(cmdCount(EV_BAD_CRC7), 0);
    ASSERT_TRUE(card.crcOn); /* CMD0 turned it off; re-init turned it back on */
    assertCardHealthy(30U);
}

/* ---- a write abandoned mid-block ------------------------------------------- */

TEST(single_block_abandoned_after_data_is_flushed_and_not_programmed)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x29U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 2;
    gFault.afterCmd = 24;
    gFault.times = 1U + test1217_RetryLimit(); /* every attempt */
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(31U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(card.state, CARD_CAPTURE);

    const unsigned mark = card.eventCount;
    uint8_t other[BLOCK];
    fill(other, sizeof(other), 0x77U);
    ASSERT_EQ(writeBlocks(32U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(firstOf(mark, EV_BLOCK_REJECTED, 24, -1), EV_BLOCK_REJECTED);
    ASSERT_TRUE(sectorUntouched(31U));
    ASSERT_TRUE(sectorIs(32U, other));
}

/* Just after the token, so the card is at the start of the capture: the whole
 * 514-byte flush is what ends it. Stop-token-only would be swallowed as data. */
TEST(single_block_abandoned_at_start_of_data_is_flushed)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x35U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 512;
    gFault.afterCmd = 24;
    gFault.times = 1U + test1217_RetryLimit(); /* every attempt */
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(63U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(card.state, CARD_CAPTURE);

    const unsigned mark = card.eventCount;
    assertCardHealthy(38U);
    ASSERT_EQ(firstOf(mark, EV_BLOCK_REJECTED, 24, -1), EV_BLOCK_REJECTED);
    ASSERT_TRUE(sectorUntouched(63U));
}

/* ---- the card rejects a block ---------------------------------------------- */

/* A bit flipped on the wire is what a re-send fixes: the data is still in the
 * request. Before this was retried, the reject went to FatFs as a failed
 * write of a sector it still held dirty. */
TEST(crc_reject_is_retried_and_lands)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x2CU);
    gFault.action = FAULT_CORRUPT; /* a bit flips on the wire, not in the buffer */
    gFault.isRead = 0;
    gFault.len = 512;
    const unsigned before = cmdCount(24);
    ASSERT_EQ(writeBlocks(44U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);

    ASSERT_EQ(cmdCount(24) - before, 2);
    ASSERT_EQ(cmdCount(EV_BLOCK_REJECTED), 1);
    ASSERT_TRUE(sectorIs(44U, data));
    ASSERT_EQ(test1217_WriteRetries(), 1U);
    assertCardHealthy(45U);
}

/* Bounded: a block the card rejects every time is reported, not looped on. */
TEST(crc_reject_on_every_try_is_reported_after_the_retries)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x2BU);
    gFault.action = FAULT_CORRUPT;
    gFault.isRead = 0;
    gFault.len = 512;
    gFault.times = 1U + test1217_RetryLimit();
    const unsigned before = cmdCount(24);
    ASSERT_EQ(writeBlocks(44U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);

    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(cmdCount(24) - before, 1U + test1217_RetryLimit());
    ASSERT_EQ(cmdCount(EV_BLOCK_REJECTED), 1U + test1217_RetryLimit());
    ASSERT_TRUE(sectorUntouched(44U));
    ASSERT_EQ(gLockDepth, 0);
    assertCardHealthy(45U);
}

/* ---- resync on a card that was not waiting ---------------------------------- */

TEST(resync_is_harmless_when_cmd24_was_refused)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x2EU);
    card.nextWriteR1 = 0x40; /* parameter error: the card stays ready */
    card.nextWriteR1Times = 1U + test1217_RetryLimit(); /* every attempt */
    ASSERT_EQ(writeBlocks(49U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(card.nextWriteR1, -1);
    ASSERT_EQ(card.state, CARD_READY);

    assertCardHealthy(50U);
    ASSERT_TRUE(sectorUntouched(49U));
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED), 1); /* only the healthy-check's */
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
}

TEST(resync_is_harmless_when_a_two_block_write_is_refused)
{
    uint8_t data[2U * BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x2FU);
    card.nextWriteR1 = 0x40;
    card.nextWriteR1Times = 1U + test1217_RetryLimit(); /* every attempt */
    ASSERT_EQ(writeBlocks(51U, data, 2U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(card.nextWriteR1, -1);
    ASSERT_EQ(card.state, CARD_READY);

    assertCardHealthy(53U);
    ASSERT_TRUE(sectorUntouched(51U));
    ASSERT_TRUE(sectorUntouched(52U));
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED), 1);
    ASSERT_EQ(cmdCount(EV_STOP_TOKEN), 0);
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
}

/* ---- a multi-block request with CRC on (SD:PROTect 1) ----------------------- */

/* The bench card dies on a CRC reject inside a CMD25 (diesOnMultiReject). With
 * every block a CMD24, the reject costs that block's re-send and nothing else,
 * and the re-send is of the block that was rejected, not of the first. */
TEST(multi_block_crc_reject_leaves_the_card_working)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x2DU);
    gFault.action = FAULT_CORRUPT;
    gFault.isRead = 0;
    gFault.len = 512;
    gFault.skip = 1U; /* the first block goes through, the second is corrupted */
    ASSERT_EQ(writeBlocks(46U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);

    ASSERT_TRUE(card.state != CARD_DEAD);
    ASSERT_EQ(cmdCount(25), 0);
    ASSERT_EQ(cmdCount(EV_BLOCK_REJECTED), 1);
    ASSERT_TRUE(sectorIs(46U, &data[0U]));
    ASSERT_TRUE(sectorIs(47U, &data[BLOCK]));
    ASSERT_TRUE(sectorIs(48U, &data[2U * BLOCK]));
    assertCardHealthy(49U);
}

/* Every try of the second block rejected: the first block stays written, the
 * rest are never sent, and the request fails. */
TEST(multi_block_crc_reject_on_every_try_stops_the_request)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x2DU);
    gFault.action = FAULT_CORRUPT;
    gFault.isRead = 0;
    gFault.len = 512;
    gFault.skip = 1U;
    gFault.times = 1U + test1217_RetryLimit();
    ASSERT_EQ(writeBlocks(46U, data, 3U), DRV_SDSPI_EVENT_COMMAND_ERROR);

    ASSERT_TRUE(card.state != CARD_DEAD);
    ASSERT_EQ(cmdCount(EV_BLOCK_REJECTED), 1U + test1217_RetryLimit());
    ASSERT_TRUE(sectorIs(46U, &data[0U]));
    ASSERT_TRUE(sectorUntouched(47U));
    ASSERT_TRUE(sectorUntouched(48U));
    assertCardHealthy(49U);
}

/* A request abandoned between blocks leaves one CMD24 in doubt, and the
 * single-block resync ends it. */
TEST(multi_block_request_abandoned_between_blocks_is_resynced)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x2AU);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    gFault.skip = 1U; /* the first block's token goes through */
    gFault.times = 1U + test1217_RetryLimit(); /* then every try of the second */
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(33U, data, 3U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(card.state, CARD_WAIT_SINGLE);
    ASSERT_TRUE(sectorIs(33U, &data[0U]));

    const unsigned mark = card.eventCount;
    assertCardHealthy(40U);
    ASSERT_EQ(firstOf(mark, EV_BLOCK_REJECTED, 24, -1), EV_BLOCK_REJECTED);
    ASSERT_TRUE(sectorUntouched(34U));
    ASSERT_TRUE(sectorUntouched(35U));
    ASSERT_EQ(cmdCount(25), 0);
}

/* ---- SD:PROTect 0 ------------------------------------------------------------ */

/* DRV_SDSPI_SetCrcMode re-runs media init on an attached card, as a
 * reinsertion would. Returns once the card is attached again. */
static void switchCrcMode(bool protect)
{
    const unsigned cmd0Before = cmdCount(0);
    DRV_SDSPI_SetCrcMode(0, protect);
    for (unsigned i = 0U; i < 40000U; i++)
    {
        pass();
        if ((cmdCount(0) > cmd0Before) && DRV_SDSPI_IsAttached(gHandle) &&
                (cmdCount(16) > 0U) && (card.state == CARD_READY) &&
                (card.events[(card.eventCount - 1U) % EVENT_LOG] == 16))
        {
            break;
        }
    }
    ASSERT_TRUE(cmdCount(0) > cmd0Before);
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
}

TEST(fast_mode_reinits_without_crc_and_writes_with_cmd25)
{
    uint8_t data[3U * BLOCK];
    bool crcOn = true;
    uint32_t resyncs = 99U;

    bootCard();
    ASSERT_EQ(cmdCount(59), 1);
    switchCrcMode(false);
    ASSERT_FALSE(card.crcOn);
    ASSERT_EQ(cmdCount(59), 1); /* not sent again */
    DRV_SDSPI_GetCrcStats(0, &crcOn, &resyncs);
    ASSERT_FALSE(crcOn);

    fill(data, sizeof(data), 0x41U);
    ASSERT_EQ(writeBlocks(20U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(cmdCount(25), 1);
    ASSERT_TRUE(sectorIs(20U, &data[0U]));
    ASSERT_TRUE(sectorIs(22U, &data[2U * BLOCK]));

    switchCrcMode(true);
    ASSERT_TRUE(card.crcOn);
    ASSERT_EQ(cmdCount(59), 2);
    assertCardHealthy(25U);
}

/* SD:PROTect 0, the default, and the configuration #1217 was reported on and
 * reproduced on the bench SanDisk card (2026-11-09): one CMD24 abandoned after
 * its R1. Before this fix fast mode had no resync, and the waiting card stored
 * the mount's CMD17s, the CMD10 poll and CMD0 as the sector. Now the resync's
 * 0xFF block is programmed and the same CMD24 goes out again with its data. */
TEST(fast_mode_abandoned_cmd24_is_retried_and_lands)
{
    uint8_t data[BLOCK];
    bool crcOn = true;
    uint32_t resyncs = 99U;

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x42U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    gFault.exceptResync = true;
    const unsigned programmed = cmdCount(EV_BLOCK_PROGRAMMED);
    ASSERT_EQ(writeBlocks(30U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);

    ASSERT_EQ(gFault.action, FAULT_NONE); /* the abandon did happen */
    ASSERT_TRUE(sectorIs(30U, data));
    /* the 0xFF filler, then the real block */
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED) - programmed, 2);
    DRV_SDSPI_GetCrcStats(0, &crcOn, &resyncs);
    ASSERT_FALSE(crcOn);
    ASSERT_EQ(resyncs, 1U);
    ASSERT_EQ(test1217_WriteRetries(), 1U);
    ASSERT_EQ(card.state, CARD_READY);
    assertCardHealthy(31U);
}

/* The same with the card clocking while deselected and WINC traffic after the
 * request: the retry ran under the request's own lock, so there is nothing for
 * the traffic to land in. */
TEST(fast_mode_abandon_with_winc_traffic_stores_the_data)
{
    uint8_t data[BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x43U);
    card.ignoresCs = true;
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(20U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    wincTraffic(600U);
    card.ignoresCs = false;

    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_TRUE(sectorIs(20U, data));
    ASSERT_EQ(card.state, CARD_READY);
    assertCardHealthy(21U);
}

/* Every try abandoned: the request fails, and what the sector ends up holding
 * is the resync's 0xFF block, not the detect poll that follows. The failure
 * #1217 reported was traffic stored over the FAT; 0xFF is still a lost write,
 * but FatFs was told it failed, and nothing else on the bus is written. */
TEST(fast_mode_abandon_on_every_try_leaves_0xff_not_bus_traffic)
{
    uint8_t data[BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x44U);
    abandonBeforeToken(30U, data);

    const unsigned mark = card.eventCount;
    passes(1500U);
    ASSERT_EQ(firstOf(mark, EV_BLOCK_PROGRAMMED, 10, 0), EV_BLOCK_PROGRAMMED);
    for (unsigned i = 0U; i < BLOCK; i++)
    {
        ASSERT_EQ(card.sector[30U][i], 0xFFU);
    }
    ASSERT_TRUE(cmdCount(10) > 0U);
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
    assertCardHealthy(31U);
}

/* A fresh request gets a fresh retry budget. */
TEST(retry_budget_is_per_request)
{
    uint8_t data[BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x45U);
    abandonBeforeToken(32U, data);
    ASSERT_EQ(test1217_WriteRetries(), test1217_RetryLimit());

    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    gFault.times = 0U;
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(32U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(test1217_WriteRetries(), 1U);
    ASSERT_TRUE(sectorIs(32U, data));
}

/* ---- fast mode: an abandoned CMD25 ----------------------------------------
 *
 * With CRC off a multi-block request is one CMD25, and #1237 did not cover it:
 * an abandoned CMD25 left the card waiting for its next block token, and the
 * next command, the detect poll or WINC traffic was then stored as the next
 * sector of the write. A CMD25 in doubt is ended with 514 x 0xFF (to finish a
 * block the card may be part-way through) and the stop-tran token, and the
 * whole request is re-sent as a fresh CMD25. */

static void abandonMultiToken(unsigned skip, unsigned times)
{
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFC;
    gFault.afterCmd = 25;
    gFault.skip = skip;
    gFault.times = times;
    gFault.exceptResync = true;
}

/* A healthy CMD25 ends its write in doubt when its stop token's busy ends, so
 * the next command goes out without a resync (which would cost a filler block
 * of bus time on every multi-block write). */
TEST(fast_mode_healthy_cmd25_leaves_nothing_in_doubt)
{
    uint8_t data[3U * BLOCK];
    bool crcOn = true;
    uint32_t resyncs = 99U;

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x60U);
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(writeBlocks(43U, data, 2U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    assertCardHealthy(45U);
    DRV_SDSPI_GetCrcStats(0, &crcOn, &resyncs);
    ASSERT_EQ(resyncs, 0U);
}

/* ---- what abandoned the write is in the log --------------------------------
 *
 * The field trigger of #1217 is still unknown, and a field log is the evidence
 * a customer can send. Every re-send and every failed write names the cause of
 * the last abandoned attempt. */

TEST(abort_cause_is_named_in_the_resend_log)
{
    uint8_t data[BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x66U);
    gFault.action = FAULT_REJECT; /* DRV_SPI refuses to queue the token */
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(30U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(logged("re-sending blk=30", "cause=spi-add"));
    ASSERT_TRUE(logged("re-sending blk=30", "R1=0x00)"));   /* #1657: not an R1 cause */
    ASSERT_FALSE(logged("write failed", NULL));
}

TEST(abort_cause_is_named_in_the_failure_log)
{
    uint8_t data[BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x67U);
    card.nextWriteR1 = 0x20;  /* address error, every try */
    card.nextWriteR1Times = 1U + test1217_RetryLimit();
    ASSERT_EQ(writeBlocks(30U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_TRUE(logged("re-sending blk=30", "cause=r1"));
    ASSERT_TRUE(logged("write failed blk=30", "tries=3 cause=r1"));
    /* #1657: the refused write's R1 reaches the re-send line and the ring. */
    ASSERT_TRUE(logged("re-sending blk=30", "R1=0x20)"));
    {
        DRV_SDSPI_DETECT_STATS ds;
        DRV_SDSPI_GetDetectStats(0, &ds);
        ASSERT_EQ(ds.wrR1Count, 3U);
        ASSERT_EQ(ds.wrR1[0], 0x20U);
        ASSERT_EQ(ds.wrR1[2], 0x20U);
    }
    assertCardHealthy(31U);
}

/* Abandoned before the first block: the re-send writes all three. */
TEST(fast_mode_cmd25_abandoned_before_the_first_block_is_retried_and_lands)
{
    uint8_t data[3U * BLOCK];
    bool crcOn = true;
    uint32_t resyncs = 99U;

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x61U);
    abandonMultiToken(0U, 1U);
    const unsigned cmd25 = cmdCount(25);
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);

    ASSERT_EQ(gFault.action, FAULT_NONE); /* the abandon did happen */
    ASSERT_EQ(cmdCount(25) - cmd25, 2);   /* the first try and the re-send */
    ASSERT_TRUE(sectorIs(40U, &data[0U]));
    ASSERT_TRUE(sectorIs(41U, &data[BLOCK]));
    ASSERT_TRUE(sectorIs(42U, &data[2U * BLOCK]));
    ASSERT_TRUE(sectorUntouched(43U));
    DRV_SDSPI_GetCrcStats(0, &crcOn, &resyncs);
    ASSERT_EQ(resyncs, 1U);
    ASSERT_EQ(card.state, CARD_READY);
    assertCardHealthy(44U);
}

/* Abandoned after the first block's busy ended: the re-send is the whole
 * request again, from the first block's address. A block's busy ending inside
 * a CMD25 does not prove it was programmed (SD spec v6.00, 7.2.4: a failure is
 * reported on a later block's token, and only ACMD22 counts what landed), so
 * the first block is rewritten with the same data. */
TEST(fast_mode_cmd25_abandoned_between_blocks_resends_the_whole_request)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x62U);
    abandonMultiToken(1U, 1U);
    const unsigned programmed = cmdCount(EV_BLOCK_PROGRAMMED);
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);

    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_TRUE(sectorIs(40U, &data[0U]));
    ASSERT_TRUE(sectorIs(41U, &data[BLOCK]));
    ASSERT_TRUE(sectorIs(42U, &data[2U * BLOCK]));
    ASSERT_TRUE(sectorUntouched(43U));
    /* block 0, then all three again; the resync programmed nothing (the card
     * was waiting for a token). */
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED) - programmed, 4);
    ASSERT_TRUE(logged("re-sending blk=40 n=3", "cause=spi-add"));
    ASSERT_EQ(card.state, CARD_READY);
    assertCardHealthy(44U);
}

/* Every block's busy ended and only the stop token was lost. The request is
 * re-sent whole (see above: those busies prove nothing) and completes. Bench,
 * 2026-11-10: reporting this as an error made the #1031 path split the
 * benchmark file, and when it landed in the unmount flush the file lost its
 * last 64 KB although every block was on the card. Nothing may be programmed
 * past the request either (a 0xFE filler there would be a sector nobody asked
 * for). */
TEST(fast_mode_cmd25_abandoned_at_the_stop_token_completes_and_writes_nothing_past_it)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x63U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFD;
    gFault.afterCmd = 25;
    gFault.exceptResync = true;
    const unsigned stops = cmdCount(EV_STOP_TOKEN);
    const unsigned cmd25 = cmdCount(25);
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    /* the resync's stop token, then the re-sent request's */
    ASSERT_EQ(cmdCount(EV_STOP_TOKEN) - stops, 2);
    ASSERT_EQ(cmdCount(25) - cmd25, 2);
    ASSERT_TRUE(logged("re-sending blk=40 n=3", NULL));
    ASSERT_EQ(test1217_WriteRetries(), 1U);
    ASSERT_EQ(card.state, CARD_READY);
    ASSERT_TRUE(sectorIs(40U, &data[0U]));
    ASSERT_TRUE(sectorIs(42U, &data[2U * BLOCK]));
    ASSERT_TRUE(sectorUntouched(43U));
    ASSERT_TRUE(sectorUntouched(44U));
    assertCardHealthy(45U);
}

/* Every stop token lost: the request fails, and the next command's resync ends
 * the write. Still nothing past the request. */
TEST(fast_mode_cmd25_stop_token_lost_every_try_is_ended_by_the_resync)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x68U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFD;
    gFault.afterCmd = 25;
    gFault.times = 1U + test1217_RetryLimit();
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(card.state, CARD_WAIT_MULTI); /* the premise */

    const unsigned stops = cmdCount(EV_STOP_TOKEN);
    passes(1500U); /* the detect poll's command resyncs first */
    ASSERT_EQ(cmdCount(EV_STOP_TOKEN) - stops, 1);
    ASSERT_TRUE(sectorIs(40U, &data[0U]));
    ASSERT_TRUE(sectorIs(42U, &data[2U * BLOCK]));
    ASSERT_TRUE(sectorUntouched(43U));
    ASSERT_TRUE(sectorUntouched(44U));
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
    assertCardHealthy(45U);
}

/* The codex audit's case: block 1 is accepted and its busy ends but it is not
 * programmed, and the card reports that as a write error on block 2. Resuming
 * at block 2 would complete the request with sector 40 never written. The
 * re-send writes all three again. The card hears only CMD12 after a write
 * error (SD spec v6.00, 7.3.3.1), so the request lands only if the driver
 * ends the write with CMD12. */
TEST(fast_mode_cmd25_write_error_rewrites_a_block_the_card_dropped)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x69U);
    card.dropBlockAt = 1U;
    card.writeErrorAt = 2U;
    const unsigned cmd12 = cmdCount(12);
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);

    ASSERT_EQ(cmdCount(EV_BLOCK_DROPPED), 1U); /* the premise */
    ASSERT_EQ(cmdCount(12) - cmd12, 1);
    ASSERT_TRUE(sectorIs(40U, &data[0U]));
    ASSERT_TRUE(sectorIs(41U, &data[BLOCK]));
    ASSERT_TRUE(sectorIs(42U, &data[2U * BLOCK]));
    ASSERT_TRUE(sectorUntouched(43U));
    ASSERT_TRUE(logged("re-sending blk=40 n=3", "cause=reject"));
    ASSERT_EQ(card.state, CARD_READY);
    assertCardHealthy(44U);
}

/* A write error on every try: the request is reported failed, naming the
 * reject, and each try's CMD12 leaves the card answering commands. */
TEST(fast_mode_cmd25_write_error_every_try_fails_and_leaves_the_card_working)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x6AU);
    card.writeErrorAt = 2U;
    card.faultCmd25s = 1U + test1217_RetryLimit();
    const unsigned cmd12 = cmdCount(12);
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_ERROR);

    ASSERT_EQ(card.writeErrorAt, 0U); /* every try met it */
    /* one resync before each re-send; the last write error is ended by the
     * next command's resync */
    ASSERT_EQ(cmdCount(12) - cmd12, (int)test1217_RetryLimit());
    ASSERT_TRUE(logged("write failed blk=", "cause=reject"));
    ASSERT_EQ(card.state, CARD_MULTI_ERROR);
    passes(1500U);
    ASSERT_EQ(cmdCount(12) - cmd12, (int)(1U + test1217_RetryLimit()));
    ASSERT_EQ(card.state, CARD_READY);
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
    assertCardHealthy(45U);
}

/* The write error token itself is lost (it reads as 0xFF): the driver cannot
 * know the card rejected the block, so the resync of every CMD25 ends with the
 * CMD12 that a rejected one needs (audit round 2). */
TEST(fast_mode_cmd25_lost_write_error_token_still_gets_cmd12)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x6CU);
    card.writeErrorAt = 2U;
    card.writeErrorTokenLost = true;
    const unsigned cmd12 = cmdCount(12);
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(cmdCount(EV_BLOCK_REJECTED), 1U); /* the premise */
    ASSERT_EQ(cmdCount(12) - cmd12, 1);
    ASSERT_TRUE(logged("re-sending blk=40 n=3", "cause=token"));
    ASSERT_TRUE(sectorIs(40U, &data[0U]));
    ASSERT_TRUE(sectorIs(41U, &data[BLOCK]));
    ASSERT_TRUE(sectorIs(42U, &data[2U * BLOCK]));
    ASSERT_EQ(card.state, CARD_READY);
    assertCardHealthy(44U);
}

/* The resync's CMD12 is refused by DRV_SPI: that resync fails, spending the
 * request's budget, but the write stays in doubt, so the next command's resync
 * sends CMD12 again and the card is back (audit round 2). */
TEST(fast_mode_cmd25_resync_cmd12_lost_is_sent_by_the_next_resync)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x6DU);
    card.writeErrorAt = 2U;
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 6;
    gFault.firstByte = 0x4C; /* CMD12 */
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE); /* the premise */
    ASSERT_EQ(card.state, CARD_MULTI_ERROR);
    const unsigned cmd12 = cmdCount(12);
    passes(1500U);
    ASSERT_EQ(cmdCount(12) - cmd12, 1);
    ASSERT_EQ(card.state, CARD_READY);
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
    assertCardHealthy(45U);
}

/* CMD12's R1 comes after seven extra 0xFF bytes (eight in all, the most NCR
 * allows) and its busy is long. The resync must wait for the R1 and then out
 * the busy, or the re-sent CMD25 goes to a busy card that ignores it (audit
 * round 3). */
TEST(fast_mode_cmd25_resync_waits_for_cmd12_r1_and_busy)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x6EU);
    card.writeErrorAt = 2U;
    card.cmd12Ncr = 7U;
    card.cmd12Busy = 200U;
    const unsigned cmd25 = cmdCount(25);
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(cmdCount(12), 1U);
    ASSERT_EQ(cmdCount(25) - cmd25, 2); /* first try, one re-send */
    ASSERT_EQ(test1217_WriteRetries(), 1U);
    ASSERT_TRUE(sectorIs(40U, &data[0U]));
    ASSERT_TRUE(sectorIs(41U, &data[BLOCK]));
    ASSERT_TRUE(sectorIs(42U, &data[2U * BLOCK]));
    ASSERT_TRUE(sectorUntouched(43U));
    assertCardHealthy(44U);
}

/* The CMD25 was refused (an error R1, no data phase), so the card is not in a
 * write when the resync's stop token goes out. To a card that frames commands
 * bit by bit, 0xFD followed by 0xFF bytes starts a CMD63 frame, and a command
 * sent before that frame's 48 bits are in is swallowed by it. The re-send must
 * still go out whole and land. */
TEST(fast_mode_refused_cmd25_resync_does_not_swallow_the_re_send)
{
    uint8_t data[3U * BLOCK];
    bool crcOn = true;
    uint32_t resyncs = 99U;

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x6BU);
    card.nextWriteR1 = 0x20; /* address error, once */
    const unsigned cmd25 = cmdCount(25);
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(cmdCount(25) - cmd25, 2);
    ASSERT_EQ(test1217_WriteRetries(), 1U);
    ASSERT_TRUE(sectorIs(40U, &data[0U]));
    ASSERT_TRUE(sectorIs(42U, &data[2U * BLOCK]));
    ASSERT_TRUE(sectorUntouched(43U));
    DRV_SDSPI_GetCrcStats(0, &crcOn, &resyncs);
    ASSERT_EQ(resyncs, 1U);
    assertCardHealthy(44U);
}

/* Every try abandoned: the request fails, and the card is stopped rather than
 * left waiting, so the detect poll that follows is not stored anywhere. */
TEST(fast_mode_cmd25_abandon_on_every_try_stores_no_bus_traffic)
{
    uint8_t data[3U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x64U);
    abandonMultiToken(0U, 1U + test1217_RetryLimit());
    ASSERT_EQ(writeBlocks(40U, data, 3U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(test1217_WriteRetries(), test1217_RetryLimit());

    const unsigned programmed = cmdCount(EV_BLOCK_PROGRAMMED);
    passes(1500U);
    ASSERT_TRUE(cmdCount(10) > 0U); /* the poll ran */
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED), programmed);
    for (uint32_t s = 40U; s <= 43U; s++)
    {
        ASSERT_TRUE(sectorUntouched(s));
    }
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
    assertCardHealthy(45U);
}

/* A card that clocks while deselected, and WINC traffic after the request. */
TEST(fast_mode_cmd25_abandon_with_winc_traffic_stores_the_data)
{
    uint8_t data[2U * BLOCK];

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x65U);
    card.ignoresCs = true;
    abandonMultiToken(1U, 1U);
    ASSERT_EQ(writeBlocks(40U, data, 2U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    wincTraffic(1200U);
    card.ignoresCs = false;

    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_TRUE(sectorIs(40U, &data[0U]));
    ASSERT_TRUE(sectorIs(41U, &data[BLOCK]));
    ASSERT_TRUE(sectorUntouched(42U));
    ASSERT_EQ(card.state, CARD_READY);
    assertCardHealthy(43U);
}

/* Audit finding on PR #1237 (codex, 2026-11-10): DRV_SDSPI_ReleaseBus (graceful
 * shutdown timeout, #925 leak unwind) resets sdState to IDLE and restarts
 * detection while a write is in doubt. A re-send then ran without owning the
 * card; the next detect poll freed the request and PROCESS_WRITE dereferenced
 * NULL. The auditor's sequence: detect poll about to expire, one write whose
 * first token is rejected, ReleaseBus, resume. The write must end with an
 * event, and the driver must keep working.
 *
 * Two independent guards each prevent the crash, so disabling either alone
 * leaves this green (measured): the ownership check in READ_WRITE_ABORT and
 * the NULL-request reset at the top of lDRV_SDSPI_BufferIOTasks. Disabling
 * both crashes it (SIGSEGV at the audited head 22c5f42d). */
TEST(release_bus_during_a_write_in_doubt_does_not_retry_without_the_request)
{
    uint8_t data[BLOCK];
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;

    bootCard();
    switchCrcMode(false);
    passes(940U);
    fill(data, sizeof(data), 0x46U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    const unsigned seen = gEventsSeen;
    DRV_SDSPI_AsyncWrite(gHandle, &h, (void*)data, 33U, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    for (unsigned i = 0U; (i < 20000U) && (gFault.action != FAULT_NONE); i++)
    {
        pass();
    }
    ASSERT_EQ(gFault.action, FAULT_NONE); /* the token was rejected */
    DRV_SDSPI_ReleaseBus(0);
    /* Unreachable in the shipped firmware (see DRV_SDSPI_ReleaseBus), so it
     * must say so if it happens. */
    ASSERT_TRUE(logged("bus released with a request in flight", NULL));
    for (unsigned i = 0U; (i < 20000U) && (gEventsSeen == seen); i++)
    {
        pass();
    }
    ASSERT_TRUE(gEventsSeen != seen);
    passes(3000U);
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_EQ(gLockDepth, 0);
    /* What the sector holds is not asserted: with the request gone there is
     * nothing to re-send, and a waiting card programs the resync's 0xFF block.
     * That it is not bus traffic is fast_mode_abandon_on_every_try_..._traffic. */
    assertCardHealthy(34U);
}

/* The SD task suspended: time passes and timers fire, but the driver does not
 * run (app_SDCard_GracefulShutdown's view of the world). */
static void suspendMs(unsigned ms)
{
    for (unsigned t = 0U; t < ms; t++)
    {
        gNowMs++;
        for (uint32_t i = 0U; i < TIMERS; i++)
        {
            if (gTimer[i].live && ((int32_t)(gNowMs - gTimer[i].due) >= 0))
            {
                gTimer[i].live = false;
                gTimer[i].cb(gTimer[i].ctx);
            }
        }
    }
}

/* Audit finding on PR #1237, round 3 (codex, 2026-11-10): ReleaseBus landing
 * just after a retry's resync, then a long suspend. The resumed PROCESS_WRITE
 * framed the CMD24 without owning the card, the detect poll then freed the
 * request, and the frame left in pCmdResp went out later under the detect
 * FSM's CMD0 call, with no write-in-doubt recorded. No command of a request may
 * reach the card after ReleaseBus: the request is ended with an error, and the
 * card is left to the resync.
 *
 * Two independent guards each prevent it, so disabling either alone leaves
 * this green (measured): ReleaseBus ending the request (READ_WRITE_ABORT), and
 * the NULL-request reset putting cmdState back to FRAME_PACKET. With both
 * disabled the card is left in CAPTURE and the next write fails. */
TEST(release_bus_after_a_retry_resync_sends_no_stale_cmd24)
{
    uint8_t data[BLOCK];
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    bool sawResync = false;

    bootCard();
    switchCrcMode(false);
    fill(data, sizeof(data), 0x47U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.firstByte = 0xFE;
    gFault.afterCmd = 24;
    gFault.exceptResync = true;
    const unsigned seen = gEventsSeen;
    DRV_SDSPI_AsyncWrite(gHandle, &h, (void*)data, 33U, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    for (unsigned i = 0U; i < 20000U; i++)
    {
        pass();
        sawResync = sawResync || test1217_InResync();
        if (sawResync && !test1217_InResync())
        {
            break;
        }
    }
    ASSERT_TRUE(sawResync);
    ASSERT_EQ(gEventsSeen, seen); /* still in the request: the re-send is next */

    const unsigned cmd24 = cmdCount(24);
    DRV_SDSPI_ReleaseBus(0);
    suspendMs(3000U);
    for (unsigned i = 0U; (i < 20000U) && (gEventsSeen == seen); i++)
    {
        pass();
    }
    ASSERT_EQ(gLastEvent, DRV_SDSPI_EVENT_COMMAND_ERROR);
    passes(3000U);
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_EQ(cmdCount(24), cmd24); /* nothing of the request went out */
    /* The resync programmed its 0xFF block before ReleaseBus; nothing since. */
    for (unsigned i = 0U; i < BLOCK; i++)
    {
        ASSERT_EQ(card.sector[33U][i], 0xFFU);
    }
    ASSERT_EQ(gLockDepth, 0);
    assertCardHealthy(34U);
}

/* The read twin: a read in flight when the bus is released ends with an error
 * on resume, and the driver re-attaches without holding the lock. That is all
 * this pins. It is NOT a regression test for the change: the round-2 head
 * (da7178c6) ends this read with an error too, through the transfer status
 * ReleaseBus forces to ERROR. What it guards is that the abort added to
 * ReleaseBus does not turn a read into a hang or a false success.
 *
 * Observed and NOT fixed here: in this card model, a read issued right after
 * this one returns wrong data, at the round-2 head and here alike. The model's
 * card is left part-way through sending the abandoned block. Whether a real
 * card behaves that way after the re-init's CMD0 is not established. */
TEST(release_bus_during_a_read_ends_it_with_an_error)
{
    static uint8_t buf[BLOCK];
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;

    bootCard();
    const unsigned seen = gEventsSeen;
    const unsigned cmd17 = cmdCount(17);
    DRV_SDSPI_AsyncRead(gHandle, &h, buf, 40U, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    for (unsigned i = 0U; (i < 20000U) && (cmdCount(17) == cmd17); i++)
    {
        pass();
    }
    ASSERT_EQ(gEventsSeen, seen); /* CMD17 out, data not yet in */
    DRV_SDSPI_ReleaseBus(0);
    for (unsigned i = 0U; (i < 20000U) && (gEventsSeen == seen); i++)
    {
        pass();
    }
    ASSERT_EQ(gLastEvent, DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_EQ(gLockDepth, 0);
}

/* ---- bounded ---------------------------------------------------------------- */

/* Audit finding (codex, 2026-11-09): a mode change pending when I/O starts
 * must not tear the card down under that I/O. The forced detach frees every
 * buffer object, and BufferIOTasks would then run on a freed request (NULL
 * dereference in the harness). The request has to wait for a quiet poll, and
 * CrcModePending must say so until then. */
TEST(mode_change_pending_during_io_waits_for_a_quiet_poll)
{
    static uint8_t data[8U * BLOCK];
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    const unsigned cmd0Before = (bootCard(), cmdCount(0));
    const unsigned seen = gEventsSeen;

    fill(data, sizeof(data), 0x6EU);
    DRV_SDSPI_SetCrcMode(0, false);
    ASSERT_TRUE(DRV_SDSPI_CrcModePending(0));
    DRV_SDSPI_AsyncWrite(gHandle, &h, data, 30U, 8U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    /* Lands the detect poll inside the write, not after it. */
    DRV_SDSPI_DetectPollExpireNow(0);

    for (unsigned i = 0U; (i < 20000U) && (gEventsSeen == seen); i++)
    {
        pass();
        if (gEventsSeen == seen)
        {
            /* Still writing: the old mode, and still pending. */
            ASSERT_EQ(cmdCount(0), cmd0Before);
            ASSERT_TRUE(DRV_SDSPI_CrcModePending(0));
        }
    }
    ASSERT_EQ(gLastEvent, DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(30U, &data[0U]));
    ASSERT_TRUE(sectorIs(37U, &data[7U * BLOCK]));
    ASSERT_EQ(cmdCount(25), 0); /* written as CMD24s: CRC was still on */

    /* Quiet now: the next poll drops the card and re-inits it in fast mode. */
    DRV_SDSPI_DetectPollExpireNow(0);
    for (unsigned i = 0U; (i < 40000U) && DRV_SDSPI_CrcModePending(0); i++)
    {
        pass();
    }
    ASSERT_FALSE(DRV_SDSPI_CrcModePending(0));
    ASSERT_TRUE(runUntilAttached(40000U));
    ASSERT_TRUE(cmdCount(0) > cmd0Before);
    ASSERT_FALSE(card.crcOn);
}

/* No card attached yet (startDriver calls SetCrcMode before the first pass):
 * nothing to wait for, and the first init applies the mode. */
TEST(mode_change_is_not_pending_without_a_card)
{
    resetAll();
    startDriver();
    ASSERT_FALSE(DRV_SDSPI_CrcModePending(0));
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_FALSE(DRV_SDSPI_CrcModePending(0));
    ASSERT_TRUE(card.crcOn);
    ASSERT_EQ(cmdCount(59), 1); /* one protected init, no extra re-init */
}

TEST(stuck_busy_card_gets_no_commands_and_never_pins_the_bus)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x30U);

    /* Busy for good, holding MISO low: the write fails and stays in doubt. */
    card.stuckBusy = true;
    ASSERT_EQ(writeBlocks(54U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);

    const unsigned cmd0 = cmdCount(0);
    const unsigned cmd10 = cmdCount(10);
    const unsigned logs = gTest1217LogE;
    gLockMaxHeld = 0U;
    passes(10000U);

    ASSERT_EQ(cmdCount(0), cmd0);
    ASSERT_EQ(cmdCount(10), cmd10);
    ASSERT_TRUE(gTest1217LogE > logs);
    /* One attempt's budget (500 ms) plus one transfer's watchdog (500 ms). */
    ASSERT_TRUE(gLockMaxHeld <= 1100U);

    /* It recovers by itself once the card lets go. */
    card.stuckBusy = false;
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_TRUE(card.crcOn);
    assertCardHealthy(55U);
}

/* The watchdog (#567) is what bounds a resync transfer whose completion is lost. */
TEST(resync_with_a_lost_completion_fails_and_retries)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x31U);
    abandonBeforeToken(56U, data);

    gFault.action = FAULT_LOSE;
    gFault.isRead = -1;
    gFault.len = -1;
    gFault.firstByte = -1;
    gFault.afterCmd = -1;
    gFault.exceptResync = false; /* abandonBeforeToken set it: this test loses a RESYNC transfer */
    gFault.exceptNoCs = true;    /* the resync's own transfer, not its phase's opening clock */
    gLockMaxHeld = 0U;
    ASSERT_EQ(writeBlocks(56U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_TRUE(gCsHigh);
    ASSERT_EQ(gLockDepth, 0);
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED), 0);
    /* One resync attempt, not one per re-send: a failed resync spends the
     * request's retry budget (lDRV_SDSPI_WriteResyncEnd). */
    ASSERT_EQ(test1217_WriteRetries(), test1217_RetryLimit());
    ASSERT_TRUE(gLockMaxHeld <= 1100U);

    /* The stuck transfer drains and the bus works again; the flag is still set
     * (#1337: once one request has been refused for the landing). */
    spiLateCompletion();
    assertRefusedAfterLanding(57U);
    const unsigned mark = card.eventCount;
    ASSERT_EQ(writeBlocks(56U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(firstOf(mark, EV_BLOCK_REJECTED, 24, -1), EV_BLOCK_REJECTED);
    ASSERT_TRUE(sectorIs(56U, data));
}

/* ---- a card that refuses CRC ------------------------------------------------ */

TEST(card_that_rejects_cmd59_is_not_mounted_and_says_so)
{
    uint8_t data[BLOCK];
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;

    resetAll();
    startDriver();
    card.rejectCmd59 = true;
    fill(data, sizeof(data), 0x32U);

    passes(5000U);

    ASSERT_TRUE(cmdCount(59) >= 1U);
    ASSERT_FALSE(DRV_SDSPI_IsAttached(gHandle));
    ASSERT_TRUE(gTest1217LogE > 0U);
    DRV_SDSPI_AsyncWrite(gHandle, &h, data, 57U, 1U);
    ASSERT_EQ(h, DRV_SDSPI_COMMAND_HANDLE_INVALID);
    ASSERT_EQ(cmdCount(24), 0);
}

/* ---- #1235: the resync's block, when the card had captured part of one ------ */

/* A CMD24 cut off part-way through its data (#1235: the #567 watchdog raises CS
 * mid-block and the rest drains to nobody). The resync's bytes then finish
 * that block: two busy reads (0xFF), its 0xFE, and 0xFF to the end, with
 * 0xFF 0xFF as the CRC. Checking CRC, the card rejects it -- unless it hashes
 * to 0xFFFF, when the card PROGRAMS it. */
#define PREFIX_1235 256U

/* The block the card assembles from a k-byte prefix and the resync. */
static void fillerBlock(uint8_t* out, const uint8_t* prefix, unsigned k)
{
    memset(out, 0xFF, BLOCK);
    memcpy(out, prefix, k);
    out[k + 2U] = 0xFEU;
}

/* #1235's example: FE E2 + 254 x 00, then FF FF FE + 253 x FF: CRC16 0xFFFF. */
static void collisionData(uint8_t* data)
{
    fill(data, BLOCK, 0x61U);
    memset(data, 0, PREFIX_1235);
    data[0] = 0xFEU;
    data[1] = 0xE2U;
}

static void abandonPartway(unsigned attempts)
{
    gFault.action = FAULT_PARTIAL;
    gFault.isRead = 0;
    gFault.len = 512;
    gFault.afterCmd = 24;
    gFault.partial = PREFIX_1235;
    gFault.times = attempts;
    gFault.exceptResync = true;
}

/* Every attempt is cut off, so the request fails and the made-up block is what
 * the sector keeps; the last resync runs for the NEXT request, whose address
 * is not the one in doubt. The report must name the sector the card programmed. */
TEST(resync_block_accepted_after_a_partial_capture_names_the_sector)
{
    uint8_t data[BLOCK];
    uint8_t filler[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData(data);
    fillerBlock(filler, data, PREFIX_1235);
    ASSERT_EQ(modelCrc16(filler, BLOCK), 0xFFFFU); /* the premise */

    abandonPartway(1U + test1217_RetryLimit());
    const unsigned programmed = cmdCount(EV_BLOCK_PROGRAMMED);
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE); /* every attempt was cut off */
    ASSERT_EQ(card.state, CARD_CAPTURE);

    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(9U, other));

    /* One programmed filler per resync, then the other request's block. */
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED) - programmed, 1U + test1217_RetryLimit() + 1U);
    ASSERT_TRUE(sectorIs(41U, filler));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U + test1217_RetryLimit());
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_FALSE(logged("ACCEPTED", "blk=9 ("));
    assertCardHealthy(42U);
}

/* One cut-off attempt: the re-send rewrites the sector, and the filler that
 * was programmed in between is still reported. */
TEST(resync_block_accepted_then_rewritten_is_still_reported)
{
    uint8_t data[BLOCK];

    bootCard();
    collisionData(data);
    abandonPartway(1U);
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_TRUE(sectorIs(41U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    assertCardHealthy(42U);
}

/* #1235 r2 (audit HIGH): the card programs the filler when it ANSWERS 0xE5, in
 * the flush's 26th read; a later flush read refused ends the resync as failed.
 * The evidence must not depend on the resync finishing. Every exit of the
 * resync is a call of lDRV_SDSPI_WriteResyncEnd(false) except the resolved
 * one; the report is made where the token is captured, so none can skip it. */
TEST(resync_block_accepted_then_a_later_flush_read_refused_is_still_reported)
{
    uint8_t data[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData(data);
    abandonPartway(1U);
    gRefuseResyncFlushAt = 27U;
    gResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gRefuseResyncFlushAt, 0U); /* the refusal did happen */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));

    /* A later request resets resyncToken: the evidence is already kept, and an
     * accepted block is counted once. */
    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(9U, other));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_FALSE(logged("ACCEPTED", "blk=9 ("));
}

/* ---- #1235 r3: the INVARIANT -- every byte the driver RECEIVES from the card
 * while a filler-acceptance outcome is unresolved is scanned for the token
 * before any error or exit branch can discard it, in EVERY phase. Enumerated
 * receive sites of the resync, and the test of each:
 *
 *   site                                 ok path                  error path
 *   -----------------------------------  -----------------------  ----------------------
 *   BEFORE_BLOCK busy reads (1 byte),    ..._read_in_the_next_    (a pending token is
 *     with an acceptance pending           requests_resync          read at the next resync)
 *   RESYNC_FLUSH 10-byte reads           ..._names_the_sector     ..._flush_read_that_
 *                                          (r1/r2 tests)            then_fails
 *   AFTER_BLOCK busy reads (1 byte)      ..._after_the_flush_     ..._after_block_read_
 *                                          is_reported              that_then_fails
 *   AFTER_STOP / CMD12_R1 busy reads     not scanned: a card out of the write answers
 *                                        CMD12 with an R1 that can read 0x05, which is
 *                                        NOT an acceptance
 *   RESYNC_START                         submits nothing
 *   RESYNC_STOP (0xFD, CMD12)            write-only, CMD25 resyncs only: an acceptance is
 *                                        counted only while writeInDoubt is SINGLE
 *   0xFE start token                     r4: full duplex, see below
 * ------------------------------------------------------------------------- */

#define PREFIX_1235_B 261U
#define TOKEN_DELAY_AFTER_FLUSH_1235 259U /* the token lands in AFTER_BLOCK's first read */

/* The audit's second example: 3C 8A + 259 x 00, then FF FF FE + 248 x FF. */
static void collisionData261(uint8_t* data)
{
    fill(data, BLOCK, 0x61U);
    memset(data, 0, PREFIX_1235_B);
    data[0] = 0x3CU;
    data[1] = 0x8AU;
}

static void abandonPartwayBytes(unsigned attempts, unsigned bytes)
{
    abandonPartway(attempts);
    gFault.partial = bytes;
}

/* r3 finding 1 (BEFORE_BLOCK): the flush's 26th read is refused, so the card
 * has PROGRAMMED the filler and its 0xE5 is still on the wire. The next
 * request's resync reads it in BEFORE_BLOCK. */
TEST(resync_block_accepted_token_read_in_the_next_requests_resync)
{
    uint8_t data[BLOCK];
    uint8_t filler[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData261(data);
    fillerBlock(filler, data, PREFIX_1235_B);
    ASSERT_EQ(modelCrc16(filler, BLOCK), 0xFFFFU); /* the premise */

    abandonPartwayBytes(1U, PREFIX_1235_B);
    gRefuseResyncFlushAt = 26U;
    gResyncFlushReads = 0U;
    const unsigned programmed = cmdCount(EV_BLOCK_PROGRAMMED);
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gRefuseResyncFlushAt, 0U);
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED) - programmed, 1U); /* the card did program it */
    ASSERT_TRUE(sectorIs(41U, filler));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U); /* the token is not read yet */

    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(9U, other));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_FALSE(logged("ACCEPTED", "blk=9 ("));

    /* Once: a third request must not count it again. */
    ASSERT_EQ(writeBlocks(10U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    assertCardHealthy(42U);
}

/* r3 finding 2 (flush, error path): the 26th flush read delivers six bytes,
 * 0xE5 the last of them, and then reports ERROR. The error branch ends the
 * resync; the token it consumed must already be recorded. */
TEST(resync_block_accepted_token_in_a_flush_read_that_then_fails)
{
    uint8_t data[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData(data);
    abandonPartway(1U);
    gPartialResyncFlushAt = 26U;
    gPartialResyncFlushBytes = 6U;
    gResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gPartialResyncFlushAt, 0U); /* the failed read did happen */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));

    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_FALSE(logged("ACCEPTED", "blk=9 ("));
    assertCardHealthy(42U);
}

/* AFTER_BLOCK, ok path: a card slow to answer gives the token after the whole
 * flush; it is in the first busy read after it. */
TEST(resync_block_accepted_token_after_the_flush_is_reported)
{
    uint8_t data[BLOCK];

    bootCard();
    collisionData(data);
    card.tokenDelay = TOKEN_DELAY_AFTER_FLUSH_1235;
    abandonPartway(1U);
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    assertCardHealthy(42U);
}

/* AFTER_BLOCK, error path: the byte is clocked and then the transfer reports
 * ERROR. */
TEST(resync_block_accepted_token_in_an_after_block_read_that_then_fails)
{
    uint8_t data[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData(data);
    card.tokenDelay = TOKEN_DELAY_AFTER_FLUSH_1235;
    abandonPartway(1U);
    gErrorAfterBlockReadAt = 1U;
    gAfterBlockReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gErrorAfterBlockReadAt, 0U);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));

    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    assertCardHealthy(42U);
}

/* BEFORE_BLOCK, error path: the next request's first resync read delivers the
 * pending 0xE5 and then reports ERROR. */
TEST(resync_block_accepted_token_in_a_before_block_read_that_then_fails)
{
    uint8_t data[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData261(data);
    abandonPartwayBytes(1U, PREFIX_1235_B);
    gRefuseResyncFlushAt = 26U;
    gResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);

    fill(other, sizeof(other), 0x62U);
    gErrorResyncBusyReadAt = 1U;
    gResyncBusyReads = 0U;
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gErrorResyncBusyReadAt, 0U);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));

    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    assertCardHealthy(42U);
}

/* ---- #1235 r4: the invariant is every byte CLOCKED, not every byte READ. SPI is
 * full duplex, so the resync's write-only 0xFE transfer clocks MISO too, and
 * the driver discarded it. After a previous resync left 512 payload bytes in
 * the card, the next resync's BEFORE_BLOCK reads supply the CRC (FF FF), the
 * card programs the filler, and its 0xE5 is what the 0xFE transfer clocks. */

/* The audit's first interleaving, verbatim: collisionData261(), the CMD24 cut
 * off after 261 bytes, the 25th flush read delivering 8 of its 10 bytes and
 * then ERROR, and then a write to another block. */
TEST(resync_block_accepted_token_clocked_by_the_next_resyncs_0xfe_write_261)
{
    uint8_t data[BLOCK];
    uint8_t filler[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData261(data);
    fillerBlock(filler, data, PREFIX_1235_B);
    ASSERT_EQ(modelCrc16(filler, BLOCK), 0xFFFFU); /* the premise */

    abandonPartwayBytes(1U, PREFIX_1235_B);
    gPartialResyncFlushAt = 25U;
    gPartialResyncFlushBytes = 8U;
    gResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gPartialResyncFlushAt, 0U); /* the failed read did happen */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U); /* the CRC is still outstanding */

    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(9U, other));
    ASSERT_TRUE(sectorIs(41U, filler)); /* the card did program it */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_FALSE(logged("ACCEPTED", "blk=9 ("));

    ASSERT_EQ(writeBlocks(10U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U); /* once */
    assertCardHealthy(42U);
}

/* The audit's second interleaving, verbatim: collisionData(), the CMD24 cut off
 * after 256 bytes, the 26th flush read delivering 3 of its 10 bytes and then
 * ERROR, and then a write to another block. */
TEST(resync_block_accepted_token_clocked_by_the_next_resyncs_0xfe_write_256)
{
    uint8_t data[BLOCK];
    uint8_t filler[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData(data);
    fillerBlock(filler, data, PREFIX_1235);
    ASSERT_EQ(modelCrc16(filler, BLOCK), 0xFFFFU); /* the premise */

    abandonPartway(1U);
    gPartialResyncFlushAt = 26U;
    gPartialResyncFlushBytes = 3U;
    gResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gPartialResyncFlushAt, 0U);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);

    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(9U, other));
    ASSERT_TRUE(sectorIs(41U, filler));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_FALSE(logged("ACCEPTED", "blk=9 ("));

    ASSERT_EQ(writeBlocks(10U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    assertCardHealthy(42U);
}

/* The 0xFE transfer's error path: the byte is clocked and then the transfer
 * reports ERROR. The resync ends; the token it consumed is already recorded. */
TEST(resync_block_accepted_token_in_a_0xfe_write_that_then_fails)
{
    uint8_t data[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData261(data);
    abandonPartwayBytes(1U, PREFIX_1235_B);
    gPartialResyncFlushAt = 25U;
    gPartialResyncFlushBytes = 8U;
    gResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);

    fill(other, sizeof(other), 0x62U);
    gErrorStartTokenWriteAt = 1U;
    gStartTokenWrites = 0U;
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gErrorStartTokenWriteAt, 0U); /* the failed write did happen */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));

    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    assertCardHealthy(42U);
}

/* What the 0xFE transfer clocks is not always a token: a card that is idle
 * answers 0xFF, and one that is still busy 0x00. Neither is an acceptance, and
 * the healthy resyncs of the rest of this file (nothing counted) cover the
 * first; this covers a stray byte of the wrong shape arriving there. */
TEST(resync_0xfe_write_clocking_a_byte_that_is_not_a_token_reports_nothing)
{
    uint8_t data[BLOCK];

    bootCard();
    collisionData(data);
    abandonPartway(1U);
    gStrayStartTokenByte = 0x00U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    gStrayStartTokenByte = -1;
    /* The ordinary acceptance (in the flush) is still counted exactly once. */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    assertCardHealthy(42U);
}

/* r4 (review): the FIRST resync's busy reads before the flush are data bytes
 * to a card one byte short of a block (they send 0xFF), so its token can arrive
 * in them with no earlier resync having left anything pending. Here the byte on
 * the wire is a token on the first resync's busy read, once. */
TEST(resync_block_accepted_token_in_the_first_resyncs_busy_read_is_reported)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, BLOCK, 0x61U);
    abandonPartway(1U);
    gStrayBeforeBlockByte = 0xE5;
    gStrayBeforeBlockOnce = true;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gStrayBeforeBlockByte, -1); /* it was used */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    assertCardHealthy(42U);
}

/* BEFORE_BLOCK, error path, nothing delivered: the pending acceptance is not
 * reported from a byte the buffer held before the read (here a 0xE5, which is
 * token-shaped), and is still reported when its real token is read. */
TEST(resync_before_block_read_failing_with_nothing_delivered_reports_no_stale_byte)
{
    uint8_t data[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData261(data);
    abandonPartwayBytes(1U, PREFIX_1235_B);
    gRefuseResyncFlushAt = 26U;
    gResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);

    fill(other, sizeof(other), 0x62U);
    test1217_PlantResponseByte(0U, 0xE5U);
    gKeepUndelivered = true;
    gErrorResyncDeliversNothing = true;
    gErrorResyncBusyReadAt = 1U;
    gResyncBusyReads = 0U;
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gErrorResyncBusyReadAt, 0U);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U); /* nothing was read */

    gKeepUndelivered = false;
    gErrorResyncDeliversNothing = false;
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U); /* the real token */
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    assertCardHealthy(42U);
}

/* A flush read that fails after delivering only part of its bytes must not report whatever the
 * response buffer held before it: byte 9 holds 0xE5, which is an acceptance if
 * read as one. */
TEST(resync_flush_read_failing_part_way_reports_no_stale_byte)
{
    uint8_t data[BLOCK];

    bootCard();
    collisionData(data);
    abandonPartway(1U);
    gPartialResyncFlushAt = 1U;
    gPartialResyncFlushBytes = 6U;
    gResyncFlushReads = 0U;
    for (unsigned i = 6U; i < 9U; i++) { test1217_PlantResponseByte(i, 0xFFU); }
    test1217_PlantResponseByte(9U, 0xE5U);
    gKeepUndelivered = true;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gPartialResyncFlushAt, 0U);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
}

/* DRV_SDSPI_ReleaseBus (the WiFi task parking the SD bus) is an exit of the
 * resync like any other. Stop the resync after its Nth flush read has been
 * clocked, release the bus, and let a later request through: the token must be
 * counted once, whether it was in the chunk already completed (N = 26) or still
 * to come (N = 25). */
static void releaseBusDuringFlushThenWrite(unsigned stopAfterReads)
{
    uint8_t data[BLOCK];
    uint8_t other[BLOCK];
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;

    bootCard();
    collisionData261(data);
    abandonPartwayBytes(1U, PREFIX_1235_B);
    gRefuseResyncFlushAt = 100000U; /* never refuses; counts the flush reads */
    gResyncFlushReads = 0U;
    const unsigned seen = gEventsSeen;
    DRV_SDSPI_AsyncWrite(gHandle, &h, (void*)data, 41U, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    for (unsigned i = 0U; (i < 20000U) && (gResyncFlushReads < stopAfterReads); i++)
    {
        pass();
    }
    ASSERT_EQ(gResyncFlushReads, stopAfterReads);
    ASSERT_TRUE(test1217_InResync());
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
    DRV_SDSPI_ReleaseBus(0);
    gRefuseResyncFlushAt = 0U;
    suspendMs(3000U);
    for (unsigned i = 0U; (i < 20000U) && (gEventsSeen == seen); i++)
    {
        pass();
    }
    ASSERT_TRUE(runUntilAttached(20000U));
    passes(3000U);
    ASSERT_TRUE(runUntilAttached(20000U));

    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_EQ(writeBlocks(10U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
}

TEST(resync_token_still_to_come_when_the_bus_is_released_is_reported)
{
    releaseBusDuringFlushThenWrite(25U);
}

TEST(resync_token_in_a_completed_chunk_when_the_bus_is_released_is_reported)
{
    releaseBusDuringFlushThenWrite(26U);
}

/* ---- #1235 r5: the BUFFER-REUSE invariant. While an acceptance outcome is
 * unresolved, no resync RX buffer may be cleared or overwritten by a new
 * transfer before what the previous one left in it was scanned, including bytes
 * an ABORTED or LATE transfer delivered. ---------------------------------- */

/* r4 HIGH 1, verbatim: the write to block 41 is cut off after 261 bytes and the
 * 26th flush read is refused, so the card has programmed the filler and its
 * 0xE5 is still on the wire. Card polling starts another resync; its first busy
 * read DELIVERS that 0xE5 and then its completion is lost. The SD task is
 * suspended (DRV_SDSPI_ReleaseBus) before the watchdog fires, so the transfer is
 * still IN_PROGRESS, though its byte has landed. On resume the next resync's
 * first read used to clear that byte unread. */
TEST(resync_token_delivered_by_a_read_whose_completion_is_lost_then_the_bus_is_released_is_reported)
{
    uint8_t data[BLOCK];
    uint8_t filler[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData261(data);
    fillerBlock(filler, data, PREFIX_1235_B);
    abandonPartwayBytes(1U, PREFIX_1235_B);
    gRefuseResyncFlushAt = 26U;
    gResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gRefuseResyncFlushAt, 0U);
    ASSERT_TRUE(sectorIs(41U, filler));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U); /* the token is not read yet */

    gSilentResyncBusyReadAt = 1U;
    gSilentResyncBusyReads = 0U;
    for (unsigned i = 0U; (i < 20000U) && (gSilentResyncBusyReadAt != 0U); i++)
    {
        pass();
    }
    ASSERT_EQ(gSilentResyncBusyReadAt, 0U); /* the premise: a poll's resync read was lost */
    ASSERT_TRUE(test1217_InResync());
    DRV_SDSPI_ReleaseBus(0);
    suspendMs(3000U);
    ASSERT_TRUE(runUntilAttached(20000U));
    passes(3000U);
    ASSERT_TRUE(runUntilAttached(20000U));

    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(9U, other));
    ASSERT_TRUE(sectorIs(41U, filler)); /* the filler is still there */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_EQ(writeBlocks(10U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U); /* once */
}

/* r4 HIGH 2 (blind), verbatim: the write is cut off after 261 bytes, the first
 * 25 flush reads complete the filler and the CRC, and the 26th is stuck. The
 * watchdog scans its still-empty buffer and ends the resync. The DMA then
 * finishes (spiLateCompletion): the card answers 0xE5 into the buffer and the
 * driver ignores the aborted transfer's callback. The next request's resync
 * overwrote that byte without a look. */
TEST(resync_token_delivered_by_a_late_dma_after_the_watchdog_is_reported)
{
    uint8_t data[BLOCK];
    uint8_t filler[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData261(data);
    fillerBlock(filler, data, PREFIX_1235_B);
    abandonPartwayBytes(1U, PREFIX_1235_B);
    gLoseResyncFlushAt = 26U;
    gLoseResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gLoseResyncFlushAt, 0U);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U); /* nothing delivered yet */

    spiLateCompletion(); /* the DMA finishes; its callback is ignored */
    ASSERT_TRUE(sectorIs(41U, filler));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
    assertRefusedAfterLanding(12U); /* #1337; it starts no resync */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);

    fill(other, sizeof(other), 0x62U);
    ASSERT_EQ(writeBlocks(9U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(9U, other));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_FALSE(logged("ACCEPTED", "blk=9 ("));
    ASSERT_EQ(writeBlocks(10U, other, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U); /* once */
}

/* ---- #1235 r5: ATTRIBUTION. A token counts as a FILLER's only if the resync
 * began a filler block, i.e. the original write had NOT clocked its whole block
 * to the card. ----------------------------------------------------------- */

/* r4 MED, verbatim: all 512 payload bytes and both CRC bytes reach the card, and
 * the submission of the one-byte data-response read is refused. The card
 * programs the ORIGINAL block; the retry's first resync read receives that
 * write's own 0xE5. Nothing here is filler: the counter stays 0, no ACCEPTED
 * line, and the re-send rewrites the same bytes. */
TEST(original_writes_own_response_token_is_not_reported_as_filler)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x61U);
    gFault.action = FAULT_REJECT;
    gFault.isRead = 1;
    gFault.len = 1;
    gFault.afterCmd = 24;
    gFault.skip = 3U;
    gFault.exceptResync = true;
    const unsigned programmed = cmdCount(EV_BLOCK_PROGRAMMED);
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE); /* the premise: the response read was refused */
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED) - programmed, 2U); /* the original and the re-send */
    ASSERT_TRUE(sectorIs(41U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
    ASSERT_FALSE(logged("ACCEPTED", NULL));
    ASSERT_FALSE(logged("ambiguous origin", NULL)); /* the CRC was confirmed: nothing is in doubt */
    assertCardHealthy(42U);
}

/* ---- #1235 r6: ORIGIN AMBIGUOUS. All 512 payload bytes were clocked but the
 * CRC was not confirmed: whether the token is a filler's or the original
 * write's cannot be told, so it is neither counted nor called filler, and ONE
 * line says so. ----------------------------------------------------------- */

/* r5 MED repro 1, verbatim: 510 zero bytes then 84 CF (CRC16 0xFFFF), the whole
 * payload completes, and the submission of the two-byte CRC write is refused.
 * The retry's BEFORE_BLOCK reads supply FF FF as the CRC, so the card programs
 * exactly the intended payload and answers 0xE5 to the 0xFE transfer. */
TEST(original_payload_with_a_0xffff_crc_and_a_refused_crc_write_is_not_filler)
{
    uint8_t data[BLOCK];

    bootCard();
    memset(data, 0, sizeof(data));
    data[510] = 0x84U;
    data[511] = 0xCFU;
    ASSERT_EQ(modelCrc16(data, BLOCK), 0xFFFFU); /* the premise */
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 2;
    gFault.afterCmd = 24;
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE); /* the premise: the CRC write was refused */
    ASSERT_TRUE(sectorIs(41U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
    ASSERT_FALSE(logged("filler programmed", NULL));
    ASSERT_FALSE(logged("ACCEPTED", NULL));
    ASSERT_TRUE(logged("ambiguous origin", "blk=41 ("));
    assertCardHealthy(42U);
}

/* r5 MED repro 2, verbatim: the payload and both CRC bytes reach the card and
 * the CRC transfer's completion is lost. The card programmed the original data;
 * the retry's resync reads its 0xE5. */
TEST(original_payload_with_a_lost_crc_completion_is_not_filler)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x61U);
    gSilentCrcWrite = true;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_FALSE(gSilentCrcWrite); /* the premise: the CRC write was lost */
    ASSERT_TRUE(sectorIs(41U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
    ASSERT_FALSE(logged("filler programmed", NULL));
    ASSERT_FALSE(logged("ACCEPTED", NULL));
    ASSERT_TRUE(logged("ambiguous origin", "blk=41 ("));
    assertCardHealthy(42U);
}

/* ---- #1235 r7: payload completion UNOBSERVED. The CRC16 of the payload in hand
 * decides: 0xFFFF means the resync's FF FF can have stood in for the CRC. ---- */

/* The r6 disclosed edge, now ASSERTED: the payload's own completion is lost with
 * all 512 bytes delivered and the payload's CRC16 is 0xFFFF. The card programs
 * exactly the intended payload; its acceptance is ORIGIN AMBIGUOUS. */
TEST(edge_lost_payload_completion_with_a_0xffff_crc_is_recorded)
{
    uint8_t data[BLOCK];

    bootCard();
    memset(data, 0, sizeof(data));
    data[510] = 0x84U;
    data[511] = 0xCFU;
    ASSERT_EQ(modelCrc16(data, BLOCK), 0xFFFFU); /* the premise */
    gSilentPayloadWrite = true;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_FALSE(gSilentPayloadWrite); /* the premise: the payload's completion was lost */
    ASSERT_TRUE(sectorIs(41U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
    ASSERT_FALSE(logged("filler programmed", NULL));
    ASSERT_FALSE(logged("ACCEPTED", NULL));
    ASSERT_TRUE(logged("ambiguous origin", "blk=41 ("));
    assertCardHealthy(42U);
}

/* Misattribution TRIED (r7): the payload's completion is lost with all 512 bytes
 * delivered, and the CRC16 is an ordinary one. The resync's FF FF is NOT that
 * CRC, so the card rejects the block: there is no acceptance to classify, and
 * nothing is counted or logged as filler or ambiguous. */
TEST(lost_payload_completion_with_an_ordinary_crc_yields_no_acceptance)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x61U);
    ASSERT_TRUE(modelCrc16(data, BLOCK) != 0xFFFFU); /* the premise */
    gSilentPayloadWrite = true;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_FALSE(gSilentPayloadWrite); /* the premise: the payload's completion was lost */
    ASSERT_TRUE(sectorIs(41U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
    ASSERT_FALSE(logged("filler programmed", NULL));
    ASSERT_FALSE(logged("ambiguous origin", NULL));
    assertCardHealthy(42U);
}

/* A block whose CRC16 is 0xFFFF, written first and completed normally, so that
 * the driver's writeBlockCrc16 is 0xFFFF when the next write starts. */
static void writeAnFfffCrcBlock(uint32_t lba)
{
    uint8_t ffff[BLOCK];

    memset(ffff, 0, sizeof(ffff));
    ffff[510] = 0x84U;
    ffff[511] = 0xCFU;
    ASSERT_EQ(modelCrc16(ffff, BLOCK), 0xFFFFU);
    ASSERT_EQ(writeBlocks(lba, ffff, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
}

/* Leak test, payload REFUSED: the previous block's CRC16 was 0xFFFF; the next
 * write's payload submission is refused, so the driver never computes a CRC16
 * for it. The card (forced collision) accepts the resync's all-filler block.
 * That is a genuine filler, payload unobserved and nothing in hand with CRC16
 * 0xFFFF: counted, not ambiguous. A stale 0xFFFF would turn it ambiguous. */
TEST(a_refused_payload_does_not_inherit_the_previous_blocks_0xffff_crc)
{
    uint8_t data[BLOCK];

    bootCard();
    writeAnFfffCrcBlock(40U);
    fill(data, sizeof(data), 0x61U);
    card.forceCrcOk = true;
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 512;
    gFault.afterCmd = 24;
    gFault.exceptResync = true;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE); /* the premise: the payload submission was refused */
    ASSERT_TRUE(sectorIs(41U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_FALSE(logged("ambiguous origin", NULL));
}

/* Leak test for the ADMISSION clear: the failure comes BEFORE the payload step
 * is reached (the 0xFE start token's write is refused), so only the clear at
 * CMD24 admission can have removed the previous block's 0xFFFF. */
TEST(a_write_that_fails_before_its_payload_does_not_inherit_the_previous_0xffff_crc)
{
    uint8_t data[BLOCK];

    bootCard();
    writeAnFfffCrcBlock(40U);
    fill(data, sizeof(data), 0x61U);
    card.forceCrcOk = true;
    gFault.action = FAULT_REJECT;
    gFault.isRead = 0;
    gFault.len = 1;
    gFault.afterCmd = 24;
    gFault.exceptResync = true;
    gFault.exceptNoCs = true;   /* the start token, not a phase's opening clock */
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE); /* the premise: the start token's write was refused */
    ASSERT_TRUE(sectorIs(41U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_FALSE(logged("ambiguous origin", NULL));
}

/* A standard-capacity card takes a byte address; the report gives the block. */
TEST(resync_block_accepted_on_a_byte_addressed_card_names_the_block)
{
    uint8_t data[BLOCK];

    resetAll();
    card.standardCapacity = true;
    startDriver();
    ASSERT_TRUE(runUntilAttached(20000U));

    collisionData(data);
    abandonPartway(1U);
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_TRUE(sectorIs(41U, data)); /* the model really is byte-addressed */
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    assertCardHealthy(42U);
}

/* The usual outcome: the block fails its CRC, nothing is programmed, nothing
 * is reported -- and the reject token was read, so this is not a vacuous pass. */
TEST(resync_block_rejected_after_a_partial_capture_is_not_reported)
{
    uint8_t data[BLOCK];
    uint8_t filler[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x63U);
    fillerBlock(filler, data, PREFIX_1235);
    ASSERT_TRUE(modelCrc16(filler, BLOCK) != 0xFFFFU); /* the premise */

    abandonPartway(1U);
    const unsigned rejected = cmdCount(EV_BLOCK_REJECTED);
    const unsigned programmed = cmdCount(EV_BLOCK_PROGRAMMED);
    ASSERT_EQ(writeBlocks(43U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(cmdCount(EV_BLOCK_REJECTED) - rejected, 1);
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED) - programmed, 1); /* the re-send only */
    ASSERT_TRUE(sectorIs(43U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
    ASSERT_FALSE(logged("ACCEPTED", NULL));
    ASSERT_TRUE(logged("resynced", "token=0xEB"));
    assertCardHealthy(44U);
}

/* SD:PROTect 0: the card checks nothing, so it programs the resync's block
 * whatever it holds. That is the design (the re-send restores the sector) and
 * is not reported. The 0xE5 in the resync log shows the token was seen. */
TEST(fast_mode_resync_block_programmed_after_a_partial_capture_is_not_reported)
{
    uint8_t data[BLOCK];

    bootCard();
    switchCrcMode(false);
    collisionData(data);
    abandonPartway(1U);
    const unsigned programmed = cmdCount(EV_BLOCK_PROGRAMMED);
    ASSERT_EQ(writeBlocks(44U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(cmdCount(EV_BLOCK_PROGRAMMED) - programmed, 2); /* filler, re-send */
    ASSERT_TRUE(sectorIs(44U, data));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);
    ASSERT_FALSE(logged("ACCEPTED", NULL));
    ASSERT_TRUE(logged("resynced", "token=0xE5"));
    assertCardHealthy(45U);
}

/* ---- #1337 / #1338: an abort must end the aborted transfer's ownership of its
 * buffer. The #567 watchdog gives up on a transfer and moves on, but DRV_SPI
 * still holds it: a transfer not yet started still goes out when the transfers
 * ahead of it finish, and a started one still delivers into its receive buffer
 * whenever its DMA completes. Each test here is red on main 724174a0. ------- */

/* The SD driver's own commands (drv_sdspi_local.h, CMD_VALUE_*). A command
 * outside this set reached the card only as a frame the driver never built. */
static bool driverBuildsCmd(int cmd)
{
    static const int kCmds[] = { 0, 1, 8, 9, 10, 12, 13, 16, 17, 18, 23, 24, 25, 32, 33, 38, 41, 55, 58, 59 };
    for (unsigned i = 0U; i < (sizeof(kCmds) / sizeof(kCmds[0])); i++)
    {
        if (kCmds[i] == cmd)
        {
            return true;
        }
    }
    return false;
}

static int readOne1337(uint32_t lba, uint8_t* buf)
{
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    const unsigned seen = gEventsSeen;

    DRV_SDSPI_AsyncRead(gHandle, &h, buf, lba, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    for (unsigned i = 0U; (i < 20000U) && (gEventsSeen == seen); i++)
    {
        pass();
    }
    ASSERT_TRUE(gEventsSeen != seen);
    return gLastEvent;
}

/* Pump until `n` more request events have arrived. */
static void untilEvents(unsigned seen, unsigned n)
{
    for (unsigned i = 0U; (i < 20000U) && (gEventsSeen < (seen + n)); i++)
    {
        pass();
    }
    ASSERT_TRUE(gEventsSeen >= (seen + n));
}

/* The next write that completes, within `tries` requests; its event count. */
static unsigned writeUntilComplete(uint32_t lba, const uint8_t* data, unsigned tries)
{
    for (unsigned t = 1U; t <= tries; t++)
    {
        if (writeBlocks(lba, data, 1U) == DRV_SDSPI_EVENT_COMMAND_COMPLETE)
        {
            return t;
        }
    }
    return 0U;
}

/* A CMD17's R1 read (into pCmdResp) is stuck: its DMA has started and not
 * completed. The next request builds its CMD24 frame in that same buffer, and
 * on main the frame queues behind the stuck read. */
static void stuckReadThenQueuedWrite(uint8_t* rd, const uint8_t* data, uint32_t lba)
{
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = 1;
    gFault.afterCmd = 17;
    ASSERT_EQ(readOne1337(40U, rd), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE); /* the premise: the R1 read is the stuck one */
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    DRV_SDSPI_AsyncWrite(gHandle, &h, (void*)data, lba, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    passes(5U);
}

/* (a1) Protected mode. On main the stuck read lands its R1 byte in byte 0 of
 * the queued CMD24 frame; the card sees a frame that fails its CRC7. */
TEST(late_read_into_the_response_buffer_never_corrupts_a_frame)
{
    uint8_t rd[BLOCK];
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x5AU);
    stuckReadThenQueuedWrite(rd, data, 41U);
    const unsigned mark = card.eventCount;
    const unsigned badBefore = cmdCount(EV_BAD_CRC7);
    spiLateCompletion();
    passes(3000U);
    ASSERT_TRUE(card.eventCount >= mark);
    ASSERT_EQ(cmdCount(EV_BAD_CRC7) - badBefore, 0);
    /* The card still holds the CMD17's data block nobody clocked out, so the
     * next poll detaches it and it is mounted again. */
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_TRUE(writeUntilComplete(41U, data, 3U) != 0U);
    ASSERT_TRUE(sectorIs(41U, data));
    ASSERT_EQ(cmdCount(EV_BAD_CRC7) - badBefore, 0);
    assertCardHealthy(42U);
    assertAbortStats(1U, 1U, 0U, 2U, 1U);
}

/* (a2) Fast mode, the driver's default: nothing checks a frame's CRC7, so on
 * main the card EXECUTES the overwritten frame -- measured: CMD19 and CMD63,
 * neither of which this driver ever sends. */
TEST(fast_mode_late_read_into_the_response_buffer_executes_no_foreign_command)
{
    uint8_t rd[BLOCK];
    uint8_t data[BLOCK];

    resetAll();
    gUseDriverDefault = true;
    startDriver();
    ASSERT_TRUE(runUntilAttached(20000U));
    fill(data, sizeof(data), 0x5BU);
    stuckReadThenQueuedWrite(rd, data, 43U);
    const unsigned mark = card.eventCount;
    spiLateCompletion();
    passes(3000U);
    ASSERT_TRUE(runUntilAttached(20000U)); /* see the protected-mode twin */
    ASSERT_TRUE(writeUntilComplete(43U, data, 3U) != 0U);
    ASSERT_TRUE(sectorIs(43U, data));
    for (unsigned i = mark; (i < card.eventCount) && (i < EVENT_LOG); i++)
    {
        const int e = card.events[i];
        ASSERT_TRUE((e >= EV_BAD_CRC7) || driverBuildsCmd(e));
    }
    assertCardHealthy(44U);
    assertAbortStats(1U, 1U, 0U, 2U, 1U);
}

/* (b) Not started at the abort: an SD request queues behind a slow WINC
 * transfer and the watchdog gives up on it. On main every abandoned SD transfer
 * stays queued and is clocked to the card, unsupervised, once the WINC transfer
 * finishes. Fixed: an aborted transfer still IN QUEUE is removed. */
TEST(transfer_aborted_while_queued_behind_another_client_is_never_clocked)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x5CU);
    foreignStuckHead();
    ASSERT_EQ(writeBlocks(45U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    passes(2000U); /* the driver keeps trying behind the stuck WINC transfer */
    const unsigned cmd24 = cmdCount(24);
    foreignHeadCompletes();
    passes(3000U);
    ASSERT_EQ(gUnsupervisedRuns, 0);
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_TRUE(cmdCount(24) >= cmd24);
    ASSERT_TRUE(writeUntilComplete(45U, data, 3U) != 0U);
    ASSERT_TRUE(sectorIs(45U, data));
    assertCardHealthy(46U);
    /* Every try of the failed write (3 here: the request and its two retries)
     * was aborted while still queued, and each was removed, never drained.
     * So was every no-CS clock queued behind the stuck WINC transfer (#1262's
     * closing byte and #1657's opening byte): 5 more. They count because the
     * model's DRV_SPI_ClientHasPending is per client, as drv_spi.c's is. */
    assertAbortStats(0U, 0U, 8U, 0U, 0U);
}

/* (c) Started at the abort and slow to land (a dead or delayed DMA). On main
 * the driver goes straight on submitting behind it. Fixed: while it is pending,
 * a request reaches a terminal status AT ONCE without a single SPI submission
 * (so diskio's spin in disk_checkCommandStatus exits), detect polling submits
 * nothing, and once it lands the first request is refused too, then the next
 * one works. */
TEST(requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting)
{
    uint8_t rd[BLOCK];
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x5DU);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = 1;
    gFault.afterCmd = 17;
    ASSERT_EQ(readOne1337(40U, rd), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);

    const DRV_SPI_TRANSFER_HANDLE submitted = gNextHandle;
    for (unsigned r = 0U; r < 3U; r++)
    {
        DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
        const unsigned seen = gEventsSeen;
        DRV_SDSPI_AsyncWrite(gHandle, &h, data, 47U, 1U);
        ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
        passes(3U);
        ASSERT_EQ(gEventsSeen, seen + 1U);           /* terminal at once */
        ASSERT_EQ(gLastEvent, DRV_SDSPI_EVENT_COMMAND_ERROR);
    }
    passes(3000U);                                    /* detect polling included */
    ASSERT_EQ(gNextHandle, submitted);                /* nothing reached DRV_SPI */
    ASSERT_EQ(loggedCount("aborted transfer still running"), 1U); /* once per episode */

    spiLateCompletion();
    ASSERT_EQ(writeBlocks(47U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR); /* filled before? refused */
    ASSERT_TRUE(sectorUntouched(47U));
    /* The CMD17's data block was never clocked out: the next poll detaches the
     * card and it is mounted again. */
    passes(3000U);
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_EQ(writeBlocks(47U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(47U, data));
    assertCardHealthy(48U);
    assertAbortStats(1U, 1U, 0U, 4U, 1U);
}

/* #1424 audit r2: the completion interrupt arriving between the slot's
 * validity check and the critical section in DRV_SDSPI_AbortedXferPending. The
 * handler records the landing and frees the slot; read outside the critical
 * section, the task then asked DRV_SPI about the now-invalid handle, heard "not
 * pending" and counted the same landing a second time. */
static int gCritFireLanding;
void sdspi1217_CritEnterHook(void)
{
    if (gCritFireLanding != 0)
    {
        gCritFireLanding = 0;
        spiLateCompletion();
    }
}
bool test1424_AbortedXferPending(void);

TEST(landing_just_before_the_pending_check_enters_its_critical_section_counts_once)
{
    uint8_t rd[BLOCK];

    bootCard();
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = 1;
    gFault.afterCmd = 17;
    ASSERT_EQ(readOne1337(43U, rd), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_TRUE(DRV_SDSPI_AbortedXferIsPending(0));
    const uint32_t before = abortStats().lateLandings;
    gCritFireLanding = 1;
    ASSERT_FALSE(test1424_AbortedXferPending());
    ASSERT_EQ(gCritFireLanding, 0);                  /* the window was hit */
    ASSERT_EQ(abortStats().lateLandings, before + 1U);
    ASSERT_FALSE(test1424_AbortedXferPending());
    ASSERT_EQ(abortStats().lateLandings, before + 1U);
}

/* #1424 audit r1: a FORCED detect poll (DRV_SDSPI_DetectPollExpireNow, which
 * SD:SPACe? and a negative presence check send) arriving while an aborted
 * transfer is pending. The wait state used to destroy the cadence timer and
 * acknowledge the request, and only then refuse to poll; a forced request never
 * sets cardPollingTimerExpired, so once the transfer landed nothing was left to
 * poll and detection stopped for good. Neither may be consumed while the gate
 * holds: the poll must run once the transfer lands. */
TEST(forced_poll_while_an_aborted_transfer_is_pending_runs_after_it_lands)
{
    uint8_t rd[BLOCK];
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x5EU);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = 1;
    gFault.afterCmd = 17;
    ASSERT_EQ(readOne1337(41U, rd), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    passes(5U);
    DRV_SDSPI_DetectPollExpireNow(0);       /* forced, while pending */
    passes(6000U);                          /* longer than any cadence */
    const unsigned polls = cmdCount(10) + cmdCount(0);
    spiLateCompletion();
    passes(12000U);
    ASSERT_TRUE(cmdCount(10) + cmdCount(0) > polls);  /* detection resumed */
    ASSERT_TRUE(runUntilAttached(20000U));
    /* Decision A: the first request after the landing is refused, as in
     * requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting. */
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_TRUE(sectorUntouched(41U));
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(41U, data));
    assertCardHealthy(42U);
}

/* (c2) Two suspect episodes in one boot. The LOG_E is the user's error channel
 * (SYSTem:LOG?), so each episode must log, not just the first: the latch is
 * re-armed when nothing is pending any more (lDRV_SDSPI_AbortPassBegin). */
static void suspectEpisode(uint32_t lba, const uint8_t* data)
{
    uint8_t rd[BLOCK];

    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = 1;
    gFault.afterCmd = 17;
    ASSERT_EQ(readOne1337(lba, rd), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);
    passes(3000U);
    spiLateCompletion();
    ASSERT_EQ(writeBlocks(lba, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR); /* refused: filled before? */
    passes(3000U);
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_EQ(writeBlocks(lba, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(lba, data));
}

TEST(each_suspect_episode_in_one_boot_logs_once)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x6EU);
    suspectEpisode(52U, data);
    ASSERT_EQ(loggedCount("aborted transfer still running"), 1U);
    suspectEpisode(53U, data);
    ASSERT_EQ(loggedCount("aborted transfer still running"), 2U); /* not once per boot */
    assertCardHealthy(54U);
    assertAbortStats(2U, 2U, 0U, 2U, 2U);
}

/* (d) #1338's acceptance case. The 26th flush read of a resync is stuck; the
 * watchdog ends that resync, and the NEXT request's resync scans the still
 * empty buffer and submits its first read into it, behind the stuck one. Then
 * the stuck read lands the filler's 0xE5 -- after the scan -- and the queued
 * read overwrites it unscanned. The filler the card programmed is never
 * reported (#1335 round 5). Fixed: the next request cannot reach the bus while
 * the stuck read is pending, so the next resync scans what it delivered. */
TEST(filler_token_delivered_after_the_next_resyncs_scan_is_reported)
{
    uint8_t data[BLOCK];
    uint8_t filler[BLOCK];
    uint8_t other[BLOCK];

    bootCard();
    collisionData261(data);
    fillerBlock(filler, data, PREFIX_1235_B);
    abandonPartwayBytes(1U, PREFIX_1235_B);
    gLoseResyncFlushAt = 26U;
    gLoseResyncFlushReads = 0U;
    ASSERT_EQ(writeBlocks(41U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gLoseResyncFlushAt, 0U);
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 0U);

    fill(other, sizeof(other), 0x62U);
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    const unsigned seen = gEventsSeen;
    DRV_SDSPI_AsyncWrite(gHandle, &h, other, 9U, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    passes(5U); /* main: the next resync has scanned and queued its first read */
    spiLateCompletion(); /* the filler's 0xE5 lands, after that scan */
    untilEvents(seen, 1U);
    ASSERT_TRUE(sectorIs(41U, filler));
    ASSERT_TRUE(writeUntilComplete(9U, other, 3U) != 0U);
    ASSERT_TRUE(sectorIs(9U, other));
    ASSERT_EQ(DRV_SDSPI_GetResyncFillerCount(0), 1U);
    ASSERT_TRUE(logged("ACCEPTED", "blk=41 ("));
    ASSERT_FALSE(logged("ACCEPTED", "blk=9 ("));
}

/* (f) Two requests queued when the stuck transfer lands: a read (the media
 * manager's first-sector read, submitted on its own pass) and a diskio write
 * whose source -- the aborted read's own target, diskio's alignedBuffer -- was
 * filled BEFORE the landing. The landing overwrites that source. Neither may
 * reach the card. A rule of "refuse one more request STARTED after the
 * landing" spends its refusal on the read and lets the write program the
 * aborted read's bytes; the rule must be "refuse every request SUBMITTED up to
 * the landing, plus the next". */
TEST(requests_queued_at_the_landing_are_all_refused_whatever_their_order)
{
    static uint8_t aligned[BLOCK]; /* diskio's alignedBuffer */
    uint8_t mmBuf[BLOCK];
    uint8_t payload[BLOCK];

    bootCard();
    fill(payload, sizeof(payload), 0x5EU);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = (int)BLOCK; /* the data phase of a block read into `aligned` */
    ASSERT_EQ(readOne1337(40U, aligned), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);

    /* No pass between the two submissions: both are queued at the landing. */
    DRV_SDSPI_COMMAND_HANDLE hm = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    DRV_SDSPI_COMMAND_HANDLE hw = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    const unsigned seen = gEventsSeen;
    DRV_SDSPI_AsyncRead(gHandle, &hm, mmBuf, 0U, 1U);
    memcpy(aligned, payload, BLOCK);                 /* diskio's fill */
    DRV_SDSPI_AsyncWrite(gHandle, &hw, aligned, 49U, 1U);
    ASSERT_TRUE(hm != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    ASSERT_TRUE(hw != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    spiLateCompletion();                             /* lands sector 40's bytes in `aligned` */
    ASSERT_TRUE(memcmp(aligned, payload, BLOCK) != 0); /* the premise: the source was overwritten */
    untilEvents(seen, 2U);
    passes(100U);
    ASSERT_TRUE(sectorUntouched(49U));               /* the overwritten source never programmed */

    memcpy(aligned, payload, BLOCK);                 /* diskio refills, after the landing */
    ASSERT_TRUE(writeUntilComplete(49U, aligned, 3U) != 0U);
    ASSERT_TRUE(sectorIs(49U, payload));
    assertCardHealthy(50U);
}

/* Ordering: a landing INSIDE DRV_SDSPI_SetupXfer, at each side of the line that
 * numbers the request. The caller (diskio) filled `aligned` before calling, and
 * the landing overwrites it; the request must be refused either way. A landing
 * before the numbering is why lDRV_SDSPI_AbortLanded refuses through
 * submitSeq + 1 rather than submitSeq. */
static void landingInsideSetupXfer(int point, uint32_t lba)
{
    static uint8_t aligned[BLOCK];
    uint8_t payload[BLOCK];

    bootCard();
    fill(payload, sizeof(payload), (uint8_t)(0x60U + (unsigned)point));
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = (int)BLOCK;
    ASSERT_EQ(readOne1337(40U, aligned), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);

    memcpy(aligned, payload, BLOCK);                  /* diskio's fill */
    gSeqHookAt = point;
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    const unsigned seen = gEventsSeen;
    DRV_SDSPI_AsyncWrite(gHandle, &h, aligned, lba, 1U);
    ASSERT_EQ(gSeqHookAt, -1);                        /* the premise: it landed in there */
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    ASSERT_TRUE(memcmp(aligned, payload, BLOCK) != 0);
    untilEvents(seen, 1U);
    ASSERT_EQ(gLastEvent, DRV_SDSPI_EVENT_COMMAND_ERROR);
    passes(100U);
    ASSERT_TRUE(sectorUntouched(lba));

    ASSERT_TRUE(runUntilAttached(20000U));
    memcpy(aligned, payload, BLOCK);                  /* diskio refills, after the landing */
    ASSERT_TRUE(writeUntilComplete(lba, aligned, 3U) != 0U);
    ASSERT_TRUE(sectorIs(lba, payload));
    assertCardHealthy(lba + 1U);
}

TEST(landing_after_the_fill_and_before_the_request_is_numbered_refuses_it)
{
    landingInsideSetupXfer(0, 51U);
}

TEST(landing_after_the_request_is_numbered_and_before_it_is_queued_refuses_it)
{
    landingInsideSetupXfer(1, 53U);
}

/* A running transfer aborted by the watchdog that lands INSIDE the drain window:
 * the aborting request holds until it lands, and then -- nothing pending -- its
 * write-in-doubt retry runs and the write completes. Without the hold the
 * request reports at once, its retry is refused while the transfer is pending,
 * and the write fails. */
TEST(aborted_transfer_landing_inside_the_drain_window_lets_the_write_retry_and_land)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x64U);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 0;
    gFault.len = (int)BLOCK;     /* the CMD24 payload */
    gFault.afterCmd = 24;
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    const unsigned seen = gEventsSeen;
    DRV_SDSPI_AsyncWrite(gHandle, &h, data, 55U, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    for (unsigned i = 0U; (i < 20000U) && (abortStats().drains == 0U); i++)
    {
        pass();
    }
    ASSERT_EQ(gFault.action, FAULT_NONE);
    ASSERT_EQ(abortStats().drains, 1U);              /* the premise: it was running */
    passes(DRV_SDSPI_ABORT_DRAIN_MS_FOR_TEST / 2U);
    ASSERT_EQ(gEventsSeen, seen);                    /* held, not reported */
    spiLateCompletion();
    untilEvents(seen, 1U);
    ASSERT_EQ(gLastEvent, DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(55U, data));
    /* The cost of the +1 in lDRV_SDSPI_AbortLanded: it cannot tell this landing
     * (the caller was blocked on the request) from one between a fill and its
     * numbering, so the next request is refused here too. */
    assertRefusedAfterLanding(57U);
    assertCardHealthy(56U);
    ASSERT_EQ(loggedCount("aborted transfer still running"), 0U);
    assertAbortStats(1U, 0U, 0U, 1U, 1U);
}

/* A write in doubt whose CMD24 R1 read -- into pCmdResp, the buffer every
 * command frame is built in -- is still running when the drain times out. The
 * write must fail without a retry: a retry's resync would build its frames in
 * pCmdResp while the read can still land there. The test lands the read at the
 * worst moment it can find: the first pass that has a frame built and not yet
 * sent while the read is pending (none, with the fix), else once the write has
 * failed. The retry gate and the frame gate each prevent this alone; with both
 * removed the card receives the frame with the R1 byte over its first byte. */
TEST(write_whose_r1_read_outlives_the_drain_is_not_retried_and_no_frame_is_overwritten)
{
    uint8_t data[BLOCK];

    bootCard();
    fill(data, sizeof(data), 0x66U);
    const unsigned badBefore = cmdCount(EV_BAD_CRC7);
    const unsigned mark = card.eventCount;
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = 1;              /* the CMD24's R1 */
    gFault.afterCmd = 24;
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    const unsigned seen = gEventsSeen;
    DRV_SDSPI_AsyncWrite(gHandle, &h, data, 58U, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    bool landed = false;
    for (unsigned i = 0U; (i < 20000U) && !landed && (gEventsSeen == seen); i++)
    {
        pass();
        if ((gFault.action == FAULT_NONE) && test1337_FrameBuiltWhilePending())
        {
            spiLateCompletion();
            landed = true;
        }
    }
    untilEvents(seen, 1U);
    ASSERT_EQ(gLastEvent, DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(test1217_WriteRetries(), 0U);
    ASSERT_FALSE(landed);                           /* no frame was built while it was pending */
    if (!landed)
    {
        spiLateCompletion();
    }
    passes(3000U);
    ASSERT_EQ(cmdCount(EV_BAD_CRC7) - badBefore, 0);
    for (unsigned i = mark; (i < card.eventCount) && (i < EVENT_LOG); i++)
    {
        const int e = card.events[i];
        ASSERT_TRUE((e >= EV_BAD_CRC7) || driverBuildsCmd(e));
    }
    ASSERT_TRUE(sectorUntouched(58U));
    ASSERT_TRUE(runUntilAttached(20000U));
    ASSERT_TRUE(writeUntilComplete(58U, data, 3U) != 0U);
    ASSERT_TRUE(sectorIs(58U, data));
    assertCardHealthy(59U);
    ASSERT_EQ(abortStats().drainTimeouts, 1U);
}

/* (e) A healthy session -- mount (its sector reads), single- and multi-block
 * writes, detect polling, in both modes -- moves none of the five counters.
 * No data reads of its own: the card model produces a read's data lazily and
 * is only meant to be read through its sector array (see its CMD17). */
TEST(healthy_session_moves_no_abort_counter)
{
    uint8_t data[BLOCK];
    uint8_t two[2U * BLOCK];

    for (unsigned mode = 0U; mode < 2U; mode++)
    {
        if (mode == 0U)
        {
            bootCard();
        }
        else
        {
            resetAll();
            gUseDriverDefault = true;
            startDriver();
            ASSERT_TRUE(runUntilAttached(20000U));
        }
        for (uint32_t lba = 54U; lba < 62U; lba++)
        {
            fill(data, sizeof(data), (uint8_t)lba);
            ASSERT_EQ(writeBlocks(lba, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
            ASSERT_TRUE(sectorIs(lba, data));
            passes(500U);
        }
        fill(two, sizeof(two), 0x3CU);
        ASSERT_EQ(writeBlocks(62U, two, 2U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
        ASSERT_TRUE(sectorIs(62U, two) && sectorIs(63U, two + BLOCK)); /* SECTORS = 64 */
        passes(3000U);
        assertAbortStats(0U, 0U, 0U, 0U, 0U);
    }
}

/* #1337 decision B, pinned. DRV_SDSPI_SubmitRefused checks only "is an aborted
 * transfer pending". That is enough because no path that fills a buffer and
 * submits it is reached while one is pending: each is behind a gate that found
 * nothing pending. A landing between such a fill and its submit would need the
 * submit to be reached while pending. So, across every test above: the
 * buffer-submit wrappers were never reached while a transfer was pending, and
 * the MISO-release byte was (so the detector is live). A path added later that
 * submits while pending fails here. RUN LAST. */
TEST(no_buffer_submit_is_reached_while_an_aborted_transfer_is_pending)
{
    printf("    refused while pending: buffer submits %u, MISO-release bytes %u\n",
           gRefusedWhilePending[0], gRefusedWhilePending[1]);
    ASSERT_EQ(gRefusedWhilePending[0], 0U);
    ASSERT_TRUE(gRefusedWhilePending[1] > 0U);
}

/* #1706: a lost completion in a data wait outside the command executor ends
 * at the #567 watchdog (500 ms; one pass is 1 ms) through that state's own
 * error path. Before, these waits had no timer, and the driver stopped for
 * good. Each case checks the wait is still running just before the watchdog
 * period ends and has ended just after it. */
static void loseUntilTaken(void)
{
    for (unsigned i = 0U; (i < 20000U) && (gFault.action != FAULT_NONE); i++)
    {
        pass();
    }
    ASSERT_EQ(gFault.action, FAULT_NONE);
}

/* The once-per-second detect poll, with a request queued behind it. */
TEST(lost_detect_cid_read_times_out_and_fails_the_queued_request)
{
    uint8_t data[BLOCK];
    DRV_SDSPI_DETECT_STATS before;
    DRV_SDSPI_DETECT_STATS after;
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    unsigned seen;

    bootCard();
    fill(data, sizeof(data), 0x41U);
    DRV_SDSPI_GetDetectStats(0, &before);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = 20;          /* the CID data read, not CMD10's R1 */
    gFault.afterCmd = 10;
    gLastFrameCmd = -1;
    loseUntilTaken();
    ASSERT_FALSE(gCsHigh);    /* the premise: the poll is stuck holding the bus */
    ASSERT_TRUE(gLockDepth > 0U);
    seen = gEventsSeen;
    DRV_SDSPI_AsyncWrite(gHandle, &h, (void*)data, 61U, 1U);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    passes(450U);
    ASSERT_EQ(gEventsSeen, seen);
    ASSERT_FALSE(gCsHigh);
    ASSERT_FALSE(logged("bus-completion timeout", NULL));
    passes(100U);
    ASSERT_TRUE(logged("bus-completion timeout", "detect CID read"));
    ASSERT_TRUE(gCsHigh);
    ASSERT_EQ(gLockDepth, 0U);
    /* Counted as the failed CID read it is (#1657's kind 'C'). */
    DRV_SDSPI_GetDetectStats(0, &after);
    ASSERT_EQ(after.failCid, before.failCid + 1U);
    /* The queued request fails instead of waiting forever. */
    for (unsigned i = 0U; (i < 3000U) && (gEventsSeen == seen); i++)
    {
        pass();
    }
    ASSERT_TRUE(gEventsSeen != seen);
    ASSERT_EQ(gLastEvent, DRV_SDSPI_EVENT_COMMAND_ERROR);
    spiLateCompletion();
    ASSERT_TRUE(runUntilAttached(20000U));
    assertRefusedAfterLanding(13U);   /* #1337: the first request after a landing */
    assertCardHealthy(14U);
}

/* A completion that is only slow is taken normally, and the timer it armed is
 * stopped at once rather than left to expire into a later wait. */
extern bool test1706_XferTimerArmed(void);

TEST(slow_detect_cid_read_inside_the_watchdog_period_is_taken_and_disarmed)
{
    DRV_SDSPI_DETECT_STATS before;
    DRV_SDSPI_DETECT_STATS after;

    bootCard();
    DRV_SDSPI_GetDetectStats(0, &before);
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = 20;
    gFault.afterCmd = 10;
    gLastFrameCmd = -1;
    loseUntilTaken();
    passes(200U);
    ASSERT_TRUE(test1706_XferTimerArmed());  /* the premise: this wait is timed */
    spiLateCompletion();                      /* lands at 200 ms: slow, not lost */
    passes(5U);
    ASSERT_FALSE(test1706_XferTimerArmed());
    ASSERT_TRUE(gCsHigh);
    ASSERT_EQ(gLockDepth, 0U);
    DRV_SDSPI_GetDetectStats(0, &after);
    ASSERT_EQ(after.polls, before.polls + 1U);
    ASSERT_EQ(after.fails, before.fails);
    passes(3000U);                            /* three more polls */
    ASSERT_FALSE(logged("bus-completion timeout", NULL));
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
    DRV_SDSPI_GetDetectStats(0, &after);
    ASSERT_EQ(after.fails, before.fails);
    assertCardHealthy(17U);
}

/* Media init: lose the completion of the given transfer, then expect the
 * timeout, CS high, the bus free, and a clean attach once it lands. */
static void initWaitLost(int isRead, int len, int afterCmd, unsigned skip, const char* where, bool holdsBus)
{
    resetAll();
    startDriver();
    gFault.action = FAULT_LOSE;
    gFault.isRead = isRead;
    gFault.len = len;
    gFault.afterCmd = afterCmd;
    gFault.skip = skip;
    loseUntilTaken();
    ASSERT_FALSE(DRV_SDSPI_IsAttached(gHandle));
    if (holdsBus)
    {
        ASSERT_TRUE(gLockDepth > 0U);
    }
    passes(450U);
    ASSERT_FALSE(logged("bus-completion timeout", NULL));
    passes(100U);
    ASSERT_TRUE(logged("bus-completion timeout", where));
    ASSERT_TRUE(gCsHigh);
    ASSERT_EQ(gLockDepth, 0U);
    spiLateCompletion();
    ASSERT_TRUE(runUntilAttached(20000U));
    assertRefusedAfterLanding(15U);   /* #1337: the first request after a landing */
    assertCardHealthy(16U);
}

TEST(lost_init_ramp_write_times_out)
{
    /* skip 1: the detect poll's own clock ramp, which has its timer, comes first. */
    initWaitLost(0, 10, -1, 1U, "init ramp", false);
}

TEST(lost_init_speed_change_read_times_out)
{
    initWaitLost(1, 10, 58, 0U, "init speed", true);
}

TEST(lost_init_csd_read_times_out_and_frees_the_bus)
{
    initWaitLost(1, 20, 9, 0U, "init CSD read", true);
}

TEST(lost_init_cid_read_times_out_and_frees_the_bus)
{
    initWaitLost(1, 20, 10, 0U, "init CID read", true);
}

/* #1706 round 1: every media-init failure after DRV_SDSPI_INIT_INCR_CLK_SPD
 * took the bus lock gives it back, not only the data waits'. Before, a failed
 * CMD9/CMD10 or a refused register read held it until the next init attempt,
 * which a pending aborted transfer or a missing card can postpone for good,
 * and every WiFi transfer is refused meanwhile. */
static void initCommandReplyLost(int afterCmd)
{
    resetAll();
    startDriver();
    gFault.action = FAULT_LOSE;
    gFault.isRead = 1;
    gFault.len = 1;            /* the command's R1 read */
    gFault.afterCmd = afterCmd;
    loseUntilTaken();
    ASSERT_TRUE(gLockDepth > 0U);
    passes(550U);              /* the command watchdog, and the error exit */
    ASSERT_EQ(gLockDepth, 0U);
    ASSERT_FALSE(DRV_SDSPI_IsAttached(gHandle));
    spiLateCompletion();
    ASSERT_TRUE(runUntilAttached(20000U));
    assertRefusedAfterLanding(18U);
    assertCardHealthy(19U);
}

TEST(lost_init_csd_command_reply_frees_the_bus)
{
    initCommandReplyLost(9);
}

TEST(lost_init_cid_command_reply_frees_the_bus)
{
    initCommandReplyLost(10);
}

/* Passes, of n, that end with the bus lock held. */
static unsigned heldPasses(unsigned n)
{
    unsigned held = 0U;
    for (unsigned i = 0U; i < n; i++)
    {
        pass();
        if (gLockDepth > 0U)
        {
            held++;
        }
    }
    return held;
}

/* A card that fails every attempt at the same exit holds the bus only while
 * each attempt runs. Before the fix it held it about 90% of the time; a
 * healthy boot holds it about 1.5% (both measured on this model). */
#define INIT_FAIL_HELD_MAX 1000U   /* of 5000 passes */

TEST(init_register_command_rejected_every_attempt_does_not_hold_the_bus)
{
    for (uint8_t cmd = 9U; cmd <= 10U; cmd++)
    {
        resetAll();
        card.rejectRegisterCmd = cmd;
        startDriver();
        ASSERT_TRUE(heldPasses(5000U) < INIT_FAIL_HELD_MAX);
        ASSERT_FALSE(DRV_SDSPI_IsAttached(gHandle));
        card.rejectRegisterCmd = 0U;
        ASSERT_TRUE(runUntilAttached(20000U));
        assertCardHealthy(20U);
    }
}

TEST(init_register_read_refused_every_attempt_does_not_hold_the_bus)
{
    for (int cmd = 9; cmd <= 10; cmd++)
    {
        resetAll();
        startDriver();
        gFault.action = FAULT_REJECT;
        gFault.isRead = 1;
        gFault.len = 20;        /* the CSD or CID data read */
        gFault.afterCmd = cmd;
        gFault.times = 100000U;
        ASSERT_TRUE(heldPasses(5000U) < INIT_FAIL_HELD_MAX);
        ASSERT_FALSE(DRV_SDSPI_IsAttached(gHandle));
        gFault.action = FAULT_NONE;
        ASSERT_TRUE(runUntilAttached(20000U));
        assertCardHealthy(21U);
    }
}

/* ---- #1799: the start token may come straight after R1 --------------------
 *
 * The command FSM clocks one byte after R1 and used to drop it. A card that
 * sends its 0xFE right there lost the token; the token wait then took the first
 * 0xFE inside the data (or CRC) for it and returned a shifted block as good, or
 * timed out. card.readModel streams a real block; readTokenAfter sets how many
 * bytes after R1 the token comes. */
void test1217_PlantResponseByte(unsigned index, uint8_t value);

static void bootTok(void)
{
    bootCard();
    card.readModel = true;
    card.readCmds = 0U;
}

/* A sector whose data holds a 0xFE early, as directory and FAT sectors do. */
static void tokSector(uint32_t lba)
{
    for (unsigned i = 0U; i < BLOCK; i++)
    {
        card.sector[lba][i] = (uint8_t)(0x30U + (i % 64U));
    }
    card.sector[lba][0] = 0x2EU;     /* a "." directory entry */
    card.sector[lba][11] = 0xFEU;
}

static int readN(uint32_t lba, uint8_t* buf, uint32_t n)
{
    DRV_SDSPI_COMMAND_HANDLE h = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    const unsigned seen = gEventsSeen;
    DRV_SDSPI_AsyncRead(gHandle, &h, buf, lba, n);
    ASSERT_TRUE(h != DRV_SDSPI_COMMAND_HANDLE_INVALID);
    for (unsigned i = 0U; (i < 20000U) && (gEventsSeen == seen); i++)
    {
        pass();
    }
    ASSERT_TRUE(gEventsSeen != seen);
    return gLastEvent;
}

/* #1657: every exclusive phase opens with one 0xFF clocked while the card is
 * deselected, before the card is selected in that phase: card init, writes
 * (single and multi-block), a read, and detect polls, with WiFi traffic on the
 * shared clock in between. The skips (an SD transfer still queued or an
 * aborted one pending) are not reached here. Fails on 8a962c7e, where only the
 * end of a phase is clocked. */
TEST(every_sd_phase_opens_with_a_deselected_clock)
{
    uint8_t data[BLOCK * 4U];
    uint8_t back[BLOCK];

    resetAll();
    startDriver();
    ASSERT_TRUE(runUntilAttached(20000U));
    const unsigned initPhases = gPhasesOpened;
    fill(data, sizeof(data), 0x57U);
    ASSERT_EQ(writeBlocks(30U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    wincTraffic(37U);
    ASSERT_EQ(writeBlocks(31U, data, 4U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    wincTraffic(5U);
    card.readModel = true;
    card.readTokenAfter = 0U;
    ASSERT_EQ(readN(30U, back, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_BYTES(back, card.sector[30], BLOCK);
    card.readModel = false;
    const unsigned beforePolls = gPhasesOpened;
    passes(3000U);
    printf("    phases: init %u, requests %u, polls %u; selected before the opening clock: %u\n",
           initPhases, beforePolls - initPhases, gPhasesOpened - beforePolls,
           gSelectedBeforePhaseClock);
    ASSERT_TRUE(initPhases > 0U);
    ASSERT_TRUE(beforePolls - initPhases >= 3U);
    ASSERT_TRUE(gPhasesOpened > beforePolls);    /* the polls ran too */
    ASSERT_EQ(gSelectedBeforePhaseClock, 0);
    ASSERT_EQ(gNoCsWhileSelected, 0);
    assertCardHealthy(36U);
}

/* #1657: the phase-opening clock's completion is lost (a DMA completion that
 * never arrives). The wait gives up after its limit, the handle goes to the
 * abort ring and SdCsTrailTimeouts counts it; the request in that phase is
 * refused rather than run behind a transfer that may still land, the card is
 * left deselected and the lock free, and once the lost transfer lands the bus
 * works again. Armed with nothing open, so the first no-CS clock is an opening
 * one. */
TEST(lost_phase_opening_clock_is_bounded_counted_and_recovered)
{
    uint8_t data[BLOCK];
    DRV_SDSPI_DETECT_STATS before;
    DRV_SDSPI_DETECT_STATS after;

    bootCard();
    passes(5U);
    ASSERT_EQ(gQueueCount, 0);
    ASSERT_EQ(gLockDepth, 0);
    DRV_SDSPI_GetDetectStats(0, &before);
    fill(data, sizeof(data), 0x16U);
    gFault.action = FAULT_LOSE;
    gFault.isRead = -1;
    gFault.len = 1;
    gFault.firstByte = -1;
    gFault.afterCmd = -1;
    gFault.onlyNoCs = true;
    gLockMaxHeld = 0U;
    ASSERT_EQ(writeBlocks(20U, data, 1U), DRV_SDSPI_EVENT_COMMAND_ERROR);
    ASSERT_EQ(gFault.action, FAULT_NONE);   /* the premise: an opening clock was lost */
    DRV_SDSPI_GetDetectStats(0, &after);
    ASSERT_EQ(after.csTrailTimeouts - before.csTrailTimeouts, 1);
    ASSERT_TRUE(logged("deselected clock timed out", NULL));
    ASSERT_FALSE(sectorIs(20U, data));
    ASSERT_TRUE(gCsHigh);
    ASSERT_EQ(gLockDepth, 0);
    ASSERT_TRUE(gLockMaxHeld <= 1100U);
    spiLateCompletion();
    passes(200U);
    assertRefusedAfterLanding(21U);
    ASSERT_EQ(writeBlocks(20U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(20U, data));
    assertCardHealthy(22U);
}

/* #1657: a WINC transfer already in flight when the SD driver takes the bus
 * outlasts the opening clock's 5 ms limit and then finishes. The opening clock
 * was still QUEUED behind it, so the abort takes it out of the queue
 * (DRV_SDSPI_AbortedXferRecord, #1337): nothing is left pending, nothing is
 * refused, and the request goes ahead behind the WINC transfer exactly as
 * without the clock. Counted once in SdCsTrailTimeouts. */
TEST(opening_clock_late_behind_a_slow_winc_transfer_lets_the_request_proceed)
{
    uint8_t data[BLOCK];
    DRV_SDSPI_DETECT_STATS before;
    DRV_SDSPI_DETECT_STATS after;

    bootCard();
    passes(5U);
    ASSERT_EQ(gQueueCount, 0);
    const DRV_SDSPI_ABORT_STATS a0 = abortStats();
    DRV_SDSPI_GetDetectStats(0, &before);
    fill(data, sizeof(data), 0x8BU);
    foreignStuckHead();
    gForeignDoneAtMs = gNowMs + 3U;   /* after the opening clock gave up */
    ASSERT_EQ(writeBlocks(24U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(sectorIs(24U, data));
    ASSERT_EQ(gForeignDoneAtMs, 0);   /* the premise: the WINC transfer finished */
    DRV_SDSPI_GetDetectStats(0, &after);
    const DRV_SDSPI_ABORT_STATS a1 = abortStats();
    printf("    trail timeouts +%u, dequeued +%u, refused +%u, drains +%u\n",
           (unsigned)(after.csTrailTimeouts - before.csTrailTimeouts),
           (unsigned)(a1.dequeued - a0.dequeued), (unsigned)(a1.refused - a0.refused),
           (unsigned)(a1.drains - a0.drains));
    ASSERT_EQ(after.csTrailTimeouts - before.csTrailTimeouts, 1);
    ASSERT_EQ(a1.dequeued - a0.dequeued, 1);
    ASSERT_EQ(a1.refused - a0.refused, 0);
    ASSERT_EQ(a1.drains - a0.drains, 0);
    ASSERT_TRUE(gCsHigh);
    ASSERT_EQ(gLockDepth, 0);
    assertCardHealthy(25U);
}

static void tokenAt(int distance)
{
    static uint8_t buf[BLOCK];
    bootTok();
    tokSector(20U);
    memset(buf, 0x55, sizeof(buf));
    card.readTokenAfter = (unsigned)distance;
    ASSERT_EQ(readN(20U, buf, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_BYTES(buf, card.sector[20], BLOCK);
    ASSERT_EQ(card.readCmds, 1U);
}

/* Distance 0 is the case the old code got wrong: there it returns the data
 * from byte 12 on (after the 0xFE at byte 11) plus CRC and idle bytes, and
 * reports COMPLETE. That is the silent shift. */
TEST(read_token_straight_after_r1_returns_the_right_block)
{
    tokenAt(0);
}

TEST(read_token_one_byte_after_r1_returns_the_right_block)
{
    tokenAt(1);
}

TEST(read_token_two_bytes_after_r1_returns_the_right_block)
{
    tokenAt(2);
}

/* The byte after R1 is read fresh for every command: a 0xFE left in the
 * response buffer by anything earlier is overwritten before it is looked at,
 * so it cannot pass for this read's token. */
TEST(read_stale_start_token_in_the_response_buffer_is_not_taken)
{
    static uint8_t buf[BLOCK];
    bootTok();
    tokSector(21U);
    card.readTokenAfter = 2U;
    for (unsigned i = 0U; i < 16U; i++)
    {
        test1217_PlantResponseByte(i, 0xFEU);
    }
    ASSERT_EQ(readN(21U, buf, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_BYTES(buf, card.sector[21], BLOCK);
}

/* CMD18: the first block's token straight after R1; the second block follows
 * one byte after the first one's CRC. */
TEST(multi_block_read_token_straight_after_r1_returns_the_right_blocks)
{
    static uint8_t buf[2U * BLOCK];
    bootTok();
    tokSector(22U);
    tokSector(23U);
    card.sector[23][0] = 0x44U;   /* 'D' */
    card.readTokenAfter = 0U;
    ASSERT_EQ(readN(22U, buf, 2U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_BYTES(buf, card.sector[22], BLOCK);
    ASSERT_BYTES(buf + BLOCK, card.sector[23], BLOCK);
    ASSERT_EQ(cmdCount(18), 1U);
    ASSERT_EQ(cmdCount(12), 1U);
    ASSERT_EQ(card.readStops, 1U);   /* the stop ended the read, not rejected */
}

/* A standard-capacity card takes a byte address; the model reads the block. */
TEST(read_on_a_byte_addressed_card_returns_the_addressed_blocks)
{
    static uint8_t buf[2U * BLOCK];
    resetAll();
    card.standardCapacity = true;
    startDriver();
    ASSERT_TRUE(runUntilAttached(20000U));
    card.readModel = true;
    tokSector(20U);
    tokSector(21U);
    card.sector[21][0] = 0x44U;   /* 'D' */
    card.readTokenAfter = 0U;
    ASSERT_EQ(readN(20U, buf, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_BYTES(buf, card.sector[20], BLOCK);
    ASSERT_EQ(readN(20U, buf, 2U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_BYTES(buf, card.sector[20], BLOCK);
    ASSERT_BYTES(buf + BLOCK, card.sector[21], BLOCK);
}

/* ---- #1819: misframed commands (a card that misses the first clocks) ------ */

/* Every command frame is one transfer that starts with 0xFF: with the card
 * missing nothing, init, writes, a read and detect polls all work, and no frame
 * goes out without its leading byte. Fails on 7b0ac421 (6-byte frames). */
TEST(every_frame_has_a_leading_ff_and_a_card_that_misses_nothing_works)
{
    uint8_t data[3U * BLOCK];
    uint8_t back[BLOCK];

    bootTok();
    fill(data, sizeof(data), 0x61U);
    ASSERT_EQ(writeBlocks(20U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(writeBlocks(21U, data, 3U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(readN(21U, back, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_BYTES(back, &data[0], BLOCK);
    card.readModel = false;
    passes(3000U);   /* detect polls */
    printf("    frames %u, with a leading 0xFF %u\n", gFramesSent, gFramesLed);
    ASSERT_TRUE(gFramesSent > 10U);
    ASSERT_EQ(gFramesLed, gFramesSent);
    ASSERT_EQ(cmdCount(EV_BAD_CRC7), 0);
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
}

static void misframeBoot(bool fast)
{
    bootCard();
    if (fast)
    {
        switchCrcMode(false);
    }
    card.replyFollowsFrame = true;
}

/* Nothing the bench saw as a misframe reaches the card: no CMD32 / CMD36 /
 * CMD4 / CMD8 parsed from our frames, no erase, and the data lands once. */
static void assertNoMisframe(unsigned c8Before)
{
    ASSERT_EQ(cmdCount(32), 0);
    ASSERT_EQ(cmdCount(36), 0);
    ASSERT_EQ(cmdCount(4), 0);
    ASSERT_EQ(cmdCount(8), (int)c8Before);
    ASSERT_EQ(cmdCount(38), 0);
    ASSERT_EQ(card.erases, 0U);
}

static void missOnWrite(unsigned bits, unsigned cmd, uint32_t n)
{
    uint8_t data[3U * BLOCK];

    misframeBoot(true);
    const unsigned c8 = (unsigned)cmdCount(8);
    const unsigned c = (unsigned)cmdCount((int)cmd);
    const unsigned prog = (unsigned)cmdCount(EV_BLOCK_PROGRAMMED);
    fill(data, sizeof(data), (uint8_t)(0x70U + bits + cmd));
    card.missBits[cmd] = (uint8_t)bits;
    ASSERT_EQ(writeBlocks(40U, data, n), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(card.missBits[cmd], 0U);   /* the premise: the miss was applied */
    assertNoMisframe(c8);
    ASSERT_EQ((unsigned)cmdCount((int)cmd) - c, 1U);  /* no re-send */
    ASSERT_EQ((unsigned)cmdCount(EV_BLOCK_PROGRAMMED) - prog, n);
    for (uint32_t i = 0U; i < n; i++)
    {
        ASSERT_TRUE(sectorIs(40U + i, &data[i * BLOCK]));
    }
    ASSERT_FALSE(logged("re-sending", NULL));
}

TEST(cmd24_missing_one_clock_is_not_misframed) { missOnWrite(1U, 24U, 1U); }
TEST(cmd24_missing_two_clocks_is_not_misframed) { missOnWrite(2U, 24U, 1U); }
TEST(cmd25_missing_one_clock_is_not_misframed) { missOnWrite(1U, 25U, 3U); }
TEST(cmd25_missing_two_clocks_is_not_misframed) { missOnWrite(2U, 25U, 3U); }

static void missOnRead(unsigned bits, unsigned cmd, unsigned missCmd)
{
    uint8_t back[3U * BLOCK];
    const uint32_t n = (cmd == 18U) ? 3U : 1U;

    misframeBoot(false);
    card.readModel = true;
    card.readCmds = 0U;
    for (uint32_t i = 0U; i < n; i++)
    {
        tokSector(22U + i);
        card.sector[22U + i][5] = (uint8_t)i;
    }
    const unsigned c8 = (unsigned)cmdCount(8);
    card.missBits[missCmd] = (uint8_t)bits;
    ASSERT_EQ(readN(22U, back, n), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(card.missBits[missCmd], 0U);   /* the premise */
    assertNoMisframe(c8);
    ASSERT_EQ(card.readCmds, 1U);
    for (uint32_t i = 0U; i < n; i++)
    {
        ASSERT_BYTES(&back[i * BLOCK], card.sector[22U + i], BLOCK);
    }
    if (cmd == 18U)
    {
        ASSERT_EQ(card.readStops, 1U);
    }
}

TEST(cmd17_missing_one_clock_is_not_misframed) { missOnRead(1U, 17U, 17U); }
TEST(cmd17_missing_two_clocks_is_not_misframed) { missOnRead(2U, 17U, 17U); }
TEST(cmd18_missing_one_clock_is_not_misframed) { missOnRead(1U, 18U, 18U); }
TEST(cmd18_missing_two_clocks_is_not_misframed) { missOnRead(2U, 18U, 18U); }
/* CMD12 here ends a CMD18 inside one request, with chip select held, so it
 * has no chip-select fall before it and the mechanism above cannot reach it on
 * the bench. These two model a missed clock at the start of the frame for any
 * other reason; the leading byte covers that too. The protection is for COMMAND
 * frames only: an R1 or data read in a phase without a held chip select starts
 * with its own fall, which the leading byte does not cover. */
TEST(cmd12_missing_one_clock_is_not_misframed) { missOnRead(1U, 18U, 12U); }
TEST(cmd12_missing_two_clocks_is_not_misframed) { missOnRead(2U, 18U, 12U); }

/* The model itself: when the card's start-bit search restarts on a second zero
 * (0x4C after two missed clocks reads 0, 0, ...), the reply grid follows the
 * start bit it kept, not the one it dropped. Two missed clocks of 4C 00 00 00
 * 00 61 FF put the start bit at bit 3, so the parsed CMD32 replies 3 bits late. */
TEST(model_reply_grid_follows_a_restarted_start_bit)
{
    static const uint8_t frame[] = { 0x4CU, 0x00U, 0x00U, 0x00U, 0x00U, 0x61U, 0xFFU };

    misframeBoot(true);
    const int c32 = cmdCount(32);
    card.skipBits = 2U;
    for (unsigned i = 0U; i < sizeof(frame); i++)
    {
        (void) cardClock(frame[i]);
    }
    ASSERT_EQ(cmdCount(32) - c32, 1);   /* the premise: parsed as CMD32 */
    ASSERT_EQ(card.replyShift, 3U);
}

/* The model's R1 to one command sent straight to it (CRC off, so no CRC7). */
static uint8_t modelR1(uint8_t cmd, uint32_t arg)
{
    card.outHead = 0U;
    card.outCount = 0U;
    cardCommand(cmd, arg, 0U);
    ASSERT_TRUE(card.outCount >= 1U);
    return card.out[(card.outHead + card.outCount - 1U) % OUT_QUEUE];
}

/* v9.10, 4.3.5: an erase command out of order sets ERASE_SEQ_ERROR (0x10) and
 * resets the whole sequence, so a second CMD32 leaves nothing open and the next
 * command has no erase reset, and CMD38 erases only after CMD32 then CMD33. */
TEST(model_erase_commands_out_of_order_are_a_sequence_error)
{
    bootCard();
    switchCrcMode(false);

    ASSERT_EQ(modelR1(32U, 10U), 0x00U);
    ASSERT_EQ(modelR1(38U, 0U), 0x10U);        /* CMD33 missing */
    ASSERT_FALSE(card.eraseSeq);
    ASSERT_EQ(card.erases, 0U);

    ASSERT_EQ(modelR1(32U, 10U), 0x00U);
    ASSERT_EQ(modelR1(32U, 10U), 0x10U);       /* CMD32 twice */
    ASSERT_FALSE(card.eraseSeq);
    ASSERT_EQ(card.r1Or, 0U);                  /* no erase reset pending */

    ASSERT_EQ(modelR1(33U, 11U), 0x10U);       /* CMD33 first */
    ASSERT_FALSE(card.eraseSeq);

    ASSERT_EQ(modelR1(32U, 10U), 0x00U);
    ASSERT_EQ(modelR1(33U, 11U), 0x00U);
    ASSERT_EQ(modelR1(38U, 0U), 0x00U);        /* in order: the one real erase */
    ASSERT_EQ(card.erases, 1U);
    ASSERT_FALSE(card.eraseSeq);
}

/* The field sequence, with the miss reaching the command byte whatever leads
 * it: CMD24 is read as CMD32 (R1 0xC0, two bits late), the driver resyncs
 * (its filler is read as CMD63, illegal), and the re-sent CMD24 answers 0x02,
 * erase reset: the card EXECUTED it and waits for data. Taken as accepted the
 * write lands with that re-send, nothing else is programmed and nothing is
 * erased. 7b0ac421 calls 0x02 refused: resync 2's filler block is programmed
 * into the sector of a card that was waiting, and the request needs another
 * re-send or fails, as on the bench. */
TEST(resend_answered_erase_reset_is_executed_not_refused)
{
    uint8_t data[BLOCK];

    misframeBoot(true);
    const unsigned c24 = (unsigned)cmdCount(24);
    const unsigned prog = (unsigned)cmdCount(EV_BLOCK_PROGRAMMED);
    fill(data, sizeof(data), 0x7AU);
    card.missPastLead = true;
    card.missBits[24] = 2U;
    ASSERT_EQ(writeBlocks(44U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(cmdCount(32), 1);              /* the premise: the misframe happened */
    ASSERT_TRUE(logged("R1=0xC0", NULL));    /* ... and read as the bench read it */
    ASSERT_EQ((unsigned)cmdCount(24) - c24, 1U);  /* the one re-send, executed */
    ASSERT_TRUE(logged("CMD24 R1=0x02", NULL));
    ASSERT_EQ((unsigned)cmdCount(EV_BLOCK_PROGRAMMED) - prog, 1U);
    ASSERT_TRUE(sectorIs(44U, data));
    ASSERT_EQ(card.erases, 0U);
    ASSERT_FALSE(card.eraseSeq);
    assertCardHealthy(45U);
}

/* The same miss on two sends in a row: the second CMD32 is out of the erase
 * order, so the card answers ERASE_SEQUENCE_ERROR and resets the sequence
 * (v9.10, 4.3.5). The next clean send then gets a plain 0x00, no erase reset,
 * and the write still lands once with nothing erased. */
TEST(two_misframes_in_a_row_still_land_the_write_once)
{
    uint8_t data[BLOCK];

    misframeBoot(true);
    const unsigned prog = (unsigned)cmdCount(EV_BLOCK_PROGRAMMED);
    fill(data, sizeof(data), 0x7EU);
    card.missPastLead = true;
    card.missBits[24] = 2U;
    card.missTimes[24] = 2U;
    ASSERT_EQ(writeBlocks(44U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_EQ(cmdCount(32), 2);              /* the premise: both sends misframed */
    ASSERT_EQ((unsigned)cmdCount(EV_BLOCK_PROGRAMMED) - prog, 1U);
    ASSERT_TRUE(sectorIs(44U, data));
    ASSERT_EQ(cmdCount(38), 0);
    ASSERT_EQ(card.erases, 0U);
    ASSERT_FALSE(card.eraseSeq);
    assertCardHealthy(45U);
}

/* Erase reset alone means executed for a write (CRC on and off), a read and the
 * detect poll's CMD10. Fails on 7b0ac421, which refuses it. */

/* The erase-reset line is capped at eight per boot, with a running count. */
TEST(erase_reset_log_is_capped_per_boot)
{
    uint8_t data[BLOCK];

    misframeBoot(true);
    fill(data, sizeof(data), 0x7DU);
    for (unsigned i = 0U; i < 10U; i++)
    {
        card.eraseSeq = true;
        ASSERT_EQ(writeBlocks(48U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    }
    ASSERT_TRUE(logged("R1=0x02 (erase reset): executed (#8)", NULL));
    ASSERT_FALSE(logged("(#9)", NULL));
    ASSERT_TRUE(sectorIs(48U, data));
}
static void eraseResetWrite(bool fast)
{
    uint8_t data[BLOCK];

    misframeBoot(fast);
    const unsigned c24 = (unsigned)cmdCount(24);
    const unsigned prog = (unsigned)cmdCount(EV_BLOCK_PROGRAMMED);
    fill(data, sizeof(data), 0x7BU);
    card.eraseSeq = true;
    ASSERT_EQ(writeBlocks(46U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_FALSE(card.eraseSeq);
    ASSERT_EQ((unsigned)cmdCount(24) - c24, 1U);
    ASSERT_EQ((unsigned)cmdCount(EV_BLOCK_PROGRAMMED) - prog, 1U);
    ASSERT_TRUE(sectorIs(46U, data));
    ASSERT_FALSE(logged("re-sending", NULL));
}

TEST(write_answered_erase_reset_is_executed_crc_on) { eraseResetWrite(false); }
TEST(write_answered_erase_reset_is_executed_crc_off) { eraseResetWrite(true); }

TEST(read_answered_erase_reset_returns_the_block)
{
    uint8_t back[BLOCK];

    misframeBoot(false);
    card.readModel = true;
    card.readCmds = 0U;
    tokSector(23U);
    card.eraseSeq = true;
    ASSERT_EQ(readN(23U, back, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_FALSE(card.eraseSeq);
    ASSERT_EQ(card.readCmds, 1U);
    ASSERT_BYTES(back, card.sector[23], BLOCK);
}

TEST(detect_poll_answered_erase_reset_is_not_a_failure)
{
    DRV_SDSPI_DETECT_STATS before;
    DRV_SDSPI_DETECT_STATS after;

    misframeBoot(false);
    DRV_SDSPI_GetDetectStats(0, &before);
    card.eraseSeq = true;
    for (unsigned i = 0U; (i < 3000U) && card.eraseSeq; i++)
    {
        pass();
    }
    ASSERT_FALSE(card.eraseSeq);             /* the premise: a poll's CMD10 took it */
    passes(50U);
    DRV_SDSPI_GetDetectStats(0, &after);
    ASSERT_EQ(after.fails, before.fails);
    ASSERT_TRUE(DRV_SDSPI_IsAttached(gHandle));
}

/* Any other bit with erase reset is still a refusal: 0x06 (illegal + erase
 * reset) is refused and re-sent, as before. */
TEST(erase_reset_with_another_error_bit_is_still_refused)
{
    uint8_t data[BLOCK];

    misframeBoot(true);
    fill(data, sizeof(data), 0x7CU);
    card.nextWriteR1 = 0x06;
    ASSERT_EQ(writeBlocks(47U, data, 1U), DRV_SDSPI_EVENT_COMMAND_COMPLETE);
    ASSERT_TRUE(logged("re-sending", "R1=0x06"));
    ASSERT_TRUE(sectorIs(47U, data));
}

int main(void)
{
    if (test1337_DrainMs() != DRV_SDSPI_ABORT_DRAIN_MS_FOR_TEST)
    {
        printf("DRV_SDSPI_ABORT_DRAIN_MS is %u; update DRV_SDSPI_ABORT_DRAIN_MS_FOR_TEST\n",
               test1337_DrainMs());
        return 1;
    }
    RUN(init_turns_crc_on_with_valid_frames);
    RUN(driver_default_is_fast_mode);
    RUN(normal_single_and_multi_writes_are_accepted);
    RUN(detect_polling_works_with_crc_on);
    RUN(abandoned_cmd24_is_retried_and_lands);
    RUN(abandoned_write_next_write_does_not_store_its_own_command);
    RUN(abandoned_write_detect_poll_is_not_captured);
    RUN(abandoned_write_winc_traffic_is_not_programmed);
    RUN(buffer_abort_raises_chip_select);
    RUN(command_abort_raises_chip_select);
    RUN(abort_leaves_chip_select_high_for_winc_traffic);
    RUN(late_completion_of_an_aborted_transfer_raises_chip_select);
    RUN(write_in_doubt_is_recorded_before_the_r1_is_read);
    RUN(write_in_doubt_survives_release_bus);
    RUN(single_block_abandoned_after_data_is_flushed_and_not_programmed);
    RUN(single_block_abandoned_at_start_of_data_is_flushed);
    RUN(crc_reject_is_retried_and_lands);
    RUN(crc_reject_on_every_try_is_reported_after_the_retries);
    RUN(resync_is_harmless_when_cmd24_was_refused);
    RUN(resync_is_harmless_when_a_two_block_write_is_refused);
    RUN(multi_block_crc_reject_leaves_the_card_working);
    RUN(multi_block_crc_reject_on_every_try_stops_the_request);
    RUN(multi_block_request_abandoned_between_blocks_is_resynced);
    RUN(fast_mode_reinits_without_crc_and_writes_with_cmd25);
    RUN(fast_mode_abandoned_cmd24_is_retried_and_lands);
    RUN(fast_mode_abandon_with_winc_traffic_stores_the_data);
    RUN(fast_mode_abandon_on_every_try_leaves_0xff_not_bus_traffic);
    RUN(retry_budget_is_per_request);
    RUN(release_bus_during_a_write_in_doubt_does_not_retry_without_the_request);
    RUN(release_bus_after_a_retry_resync_sends_no_stale_cmd24);
    RUN(release_bus_during_a_read_ends_it_with_an_error);
    RUN(mode_change_pending_during_io_waits_for_a_quiet_poll);
    RUN(mode_change_is_not_pending_without_a_card);
    RUN(stuck_busy_card_gets_no_commands_and_never_pins_the_bus);
    RUN(resync_with_a_lost_completion_fails_and_retries);
    RUN(card_that_rejects_cmd59_is_not_mounted_and_says_so);
    RUN(fast_mode_healthy_cmd25_leaves_nothing_in_doubt);
    RUN(abort_cause_is_named_in_the_resend_log);
    RUN(abort_cause_is_named_in_the_failure_log);
    RUN(fast_mode_cmd25_abandoned_before_the_first_block_is_retried_and_lands);
    RUN(fast_mode_cmd25_abandoned_between_blocks_resends_the_whole_request);
    RUN(fast_mode_cmd25_abandoned_at_the_stop_token_completes_and_writes_nothing_past_it);
    RUN(fast_mode_cmd25_stop_token_lost_every_try_is_ended_by_the_resync);
    RUN(fast_mode_cmd25_write_error_rewrites_a_block_the_card_dropped);
    RUN(fast_mode_cmd25_write_error_every_try_fails_and_leaves_the_card_working);
    RUN(fast_mode_cmd25_lost_write_error_token_still_gets_cmd12);
    RUN(fast_mode_cmd25_resync_cmd12_lost_is_sent_by_the_next_resync);
    RUN(fast_mode_cmd25_resync_waits_for_cmd12_r1_and_busy);
    RUN(fast_mode_refused_cmd25_resync_does_not_swallow_the_re_send);
    RUN(fast_mode_cmd25_abandon_on_every_try_stores_no_bus_traffic);
    RUN(fast_mode_cmd25_abandon_with_winc_traffic_stores_the_data);
    RUN(release_bus_after_a_completed_transfer_does_not_swallow_a_reused_handle);
    RUN(stale_ring_entry_is_pruned_before_the_submit_that_reuses_its_handle);
    RUN(aborted_transfer_still_pending_survives_the_prune_until_it_completes);
    RUN(cs_is_held_for_a_whole_request_then_clocked_once_deselected);
    RUN(every_sd_unlock_follows_a_miso_release_clock);
    RUN(failed_init_dummy_read_gives_the_bus_back);
    RUN(miso_release_byte_behind_an_abandoned_transfer_never_selects_the_card);
    RUN(no_hold_while_an_abandoned_requests_transfers_are_queued);
    RUN(resync_block_accepted_after_a_partial_capture_names_the_sector);
    RUN(resync_block_accepted_then_rewritten_is_still_reported);
    RUN(resync_block_accepted_then_a_later_flush_read_refused_is_still_reported);
    RUN(resync_block_accepted_token_read_in_the_next_requests_resync);
    RUN(resync_block_accepted_token_in_a_flush_read_that_then_fails);
    RUN(resync_block_accepted_token_after_the_flush_is_reported);
    RUN(resync_block_accepted_token_in_an_after_block_read_that_then_fails);
    RUN(resync_block_accepted_token_in_a_before_block_read_that_then_fails);
    RUN(resync_block_accepted_token_clocked_by_the_next_resyncs_0xfe_write_261);
    RUN(resync_block_accepted_token_clocked_by_the_next_resyncs_0xfe_write_256);
    RUN(resync_block_accepted_token_in_a_0xfe_write_that_then_fails);
    RUN(resync_0xfe_write_clocking_a_byte_that_is_not_a_token_reports_nothing);
    RUN(resync_block_accepted_token_in_the_first_resyncs_busy_read_is_reported);
    RUN(resync_token_still_to_come_when_the_bus_is_released_is_reported);
    RUN(resync_token_in_a_completed_chunk_when_the_bus_is_released_is_reported);
    RUN(resync_token_delivered_by_a_read_whose_completion_is_lost_then_the_bus_is_released_is_reported);
    RUN(resync_token_delivered_by_a_late_dma_after_the_watchdog_is_reported);
    RUN(original_writes_own_response_token_is_not_reported_as_filler);
    RUN(original_payload_with_a_0xffff_crc_and_a_refused_crc_write_is_not_filler);
    RUN(original_payload_with_a_lost_crc_completion_is_not_filler);
    RUN(edge_lost_payload_completion_with_a_0xffff_crc_is_recorded);
    RUN(lost_payload_completion_with_an_ordinary_crc_yields_no_acceptance);
    RUN(a_refused_payload_does_not_inherit_the_previous_blocks_0xffff_crc);
    RUN(a_write_that_fails_before_its_payload_does_not_inherit_the_previous_0xffff_crc);
    RUN(resync_before_block_read_failing_with_nothing_delivered_reports_no_stale_byte);
    RUN(resync_flush_read_failing_part_way_reports_no_stale_byte);
    RUN(resync_block_accepted_on_a_byte_addressed_card_names_the_block);
    RUN(resync_block_rejected_after_a_partial_capture_is_not_reported);
    RUN(fast_mode_resync_block_programmed_after_a_partial_capture_is_not_reported);
    RUN(late_read_into_the_response_buffer_never_corrupts_a_frame);
    RUN(fast_mode_late_read_into_the_response_buffer_executes_no_foreign_command);
    RUN(transfer_aborted_while_queued_behind_another_client_is_never_clocked);
    RUN(requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting);
    RUN(forced_poll_while_an_aborted_transfer_is_pending_runs_after_it_lands);
    RUN(landing_just_before_the_pending_check_enters_its_critical_section_counts_once);
    RUN(each_suspect_episode_in_one_boot_logs_once);
    RUN(filler_token_delivered_after_the_next_resyncs_scan_is_reported);
    RUN(requests_queued_at_the_landing_are_all_refused_whatever_their_order);
    RUN(landing_after_the_fill_and_before_the_request_is_numbered_refuses_it);
    RUN(landing_after_the_request_is_numbered_and_before_it_is_queued_refuses_it);
    RUN(aborted_transfer_landing_inside_the_drain_window_lets_the_write_retry_and_land);
    RUN(write_whose_r1_read_outlives_the_drain_is_not_retried_and_no_frame_is_overwritten);
    RUN(healthy_session_moves_no_abort_counter);
    RUN(lost_detect_cid_read_times_out_and_fails_the_queued_request);
    RUN(slow_detect_cid_read_inside_the_watchdog_period_is_taken_and_disarmed);
    RUN(lost_init_ramp_write_times_out);
    RUN(lost_init_speed_change_read_times_out);
    RUN(lost_init_csd_read_times_out_and_frees_the_bus);
    RUN(lost_init_cid_read_times_out_and_frees_the_bus);
    RUN(lost_init_csd_command_reply_frees_the_bus);
    RUN(lost_init_cid_command_reply_frees_the_bus);
    RUN(init_register_command_rejected_every_attempt_does_not_hold_the_bus);
    RUN(init_register_read_refused_every_attempt_does_not_hold_the_bus);
    RUN(read_token_straight_after_r1_returns_the_right_block);
    RUN(read_token_one_byte_after_r1_returns_the_right_block);
    RUN(read_token_two_bytes_after_r1_returns_the_right_block);
    RUN(read_stale_start_token_in_the_response_buffer_is_not_taken);
    RUN(multi_block_read_token_straight_after_r1_returns_the_right_blocks);
    RUN(read_on_a_byte_addressed_card_returns_the_addressed_blocks);
    RUN(every_sd_phase_opens_with_a_deselected_clock);
    RUN(lost_phase_opening_clock_is_bounded_counted_and_recovered);
    RUN(opening_clock_late_behind_a_slow_winc_transfer_lets_the_request_proceed);
    RUN(every_frame_has_a_leading_ff_and_a_card_that_misses_nothing_works);
    RUN(cmd24_missing_one_clock_is_not_misframed);
    RUN(cmd24_missing_two_clocks_is_not_misframed);
    RUN(cmd25_missing_one_clock_is_not_misframed);
    RUN(cmd25_missing_two_clocks_is_not_misframed);
    RUN(cmd17_missing_one_clock_is_not_misframed);
    RUN(cmd17_missing_two_clocks_is_not_misframed);
    RUN(cmd18_missing_one_clock_is_not_misframed);
    RUN(cmd18_missing_two_clocks_is_not_misframed);
    RUN(cmd12_missing_one_clock_is_not_misframed);
    RUN(cmd12_missing_two_clocks_is_not_misframed);
    RUN(model_reply_grid_follows_a_restarted_start_bit);
    RUN(model_erase_commands_out_of_order_are_a_sequence_error);
    RUN(two_misframes_in_a_row_still_land_the_write_once);
    RUN(resend_answered_erase_reset_is_executed_not_refused);
    RUN(write_answered_erase_reset_is_executed_crc_on);
    RUN(write_answered_erase_reset_is_executed_crc_off);
    RUN(read_answered_erase_reset_returns_the_block);
    RUN(detect_poll_answered_erase_reset_is_not_a_failure);
    RUN(erase_reset_with_another_error_bit_is_still_refused);
    RUN(erase_reset_log_is_capped_per_boot);
    RUN(no_buffer_submit_is_reached_while_an_aborted_transfer_is_pending); /* last */
    return TEST_SUMMARY();
}
