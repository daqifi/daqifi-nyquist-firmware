#!/usr/bin/env python3
"""#1337: pin the vendored DRV_SPI_TransferCancelQueued patch against a revert,
and the premise that lets DRV_SDSPI_SubmitRefused check only "pending".

The host model (test_1217_abandoned_write.c) replaces DRV_SPI with a model, so
the real function in config/default/driver/spi/src/drv_spi.c is never run on a
host. An MCC regeneration or Harmony upgrade rewrites that file and drops it.
Dropping the definition fails the firmware link (drv_sdspi_driver_interface.c
calls it); what nothing else catches is a function that is still there but no
longer safe. This requires, in the real source:

  1. drv_spi.h declares it and drv_spi.c defines it, exactly once;
  2. the body takes lDRV_SPI_ResourceLock and releases it with
     lDRV_SPI_ResourceUnlock before its final return;
  3. the unlink condition requires DRV_SPI_TRANSFER_OBJ_IS_IN_QUEUE, the
     transfer handle AND the client handle, and the body never names
     DRV_SPI_TRANSFER_OBJ_IS_PROCESSING -- a running transfer must never be
     unlinked under its DMA;
  4. the unlinked entry is freed (IS_FREE, inUse false, next NULL);
  5. DRV_SDSPI_AbortedXferRecord in drv_sdspi_driver_interface.c calls it;
  6. (decision B) the one submit that runs while a transfer is pending, the
     MISO-release byte in lDRV_SDSPI_ReleaseHeldCs (sent, like the byte that
     opens a phase since #1657, by lDRV_SDSPI_ClockDeselected), sends pClkPulseData through
     DRV_SPI_WriteTransferAddNoCs (no chip select) after raising the SD CS, and
     pClkPulseData is never anything but SENT anywhere in the SD driver: every
     use is its initialisation or the buffer argument of a write. So a late
     transfer can never have written it. The host model pins the other half
     (no buffer submit is reached while a transfer is pending).
  7. (#1424 audit r2) PrepareStreamingBuffers in SCPIInterface.c rechecks
     sd_card_manager_AbortedXferPending() AFTER sd_card_manager_TryLockBuffer()
     and before StreamingBufferPool_Partition(), refusing with the lock given
     back; and sd_card_manager_BufferOpInFlight reports it through that helper.
     The entry check alone leaves a window in which an SD:GET read is
     abandoned and its lock released with the DMA still pending. Neither file
     is host-compilable, so this is pinned statically.
  8. (#1657) every byte sent from pClkPulseData is 0xFF by construction: the
     buffer is a coherent file-static array of 10 (CACHE_ALIGN = __COHERENT,
     so the CPU's fill is what the DMA reads), DRV_SDSPI_Initialize points
     pClkPulseData at it and fills all MEDIA_INIT_ARRAY_SIZE bytes with 0xFF,
     MEDIA_INIT_ARRAY_SIZE equals the array size, and that fill is the one
     write to it (item 6 makes every other use a sent buffer). The value is
     load-bearing: the same opening byte as 0x00 left the card undetected
     (111 of 111 reads failed with the radio off, bench 2026-12-30).

Usage: check_1337_cancel_queued.py [--spi-c F] [--spi-h F] [--iface F] [--sdspi F]
                                   [--scpi F] [--sdmgr F] [--local F]
       check_1337_cancel_queued.py --self-test
"""
import argparse
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hash_function  # noqa: E402  (shared, comment- and string-aware extractor)

CFG = os.path.join(HERE, os.pardir, os.pardir, "firmware", "src", "config", "default", "driver")
SPI_C = os.path.join(CFG, "spi", "src", "drv_spi.c")
SPI_H = os.path.join(CFG, "spi", "drv_spi.h")
IFACE = os.path.join(CFG, "sdspi", "src", "drv_sdspi_driver_interface.c")
SDSPI = os.path.join(CFG, "sdspi", "src", "drv_sdspi.c")
LOCAL = os.path.join(CFG, "sdspi", "src", "drv_sdspi_local.h")
SRC = os.path.join(HERE, os.pardir, os.pardir, "firmware", "src")
SCPI = os.path.join(SRC, "services", "SCPI", "SCPIInterface.c")
SDMGR = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.c")

# The only forms pClkPulseData may take (on masked code, whitespace collapsed):
# its two initialisations, and the buffer argument of a write.
CLK_ALLOWED = (
    r"dObj->pClkPulseData = &gDrvSDSPIClkPulseData\[drvIndex\]\[0\];",
    r"dObj->pClkPulseData\[i\] = 0xFF;",
    r"DRV_SDSPI_SPIWrite\(dObj, dObj->pClkPulseData,",
    r"DRV_SDSPI_SPIWriteWithChipSelectDisabled\(dObj, dObj->pClkPulseData,",
    r"DRV_SPI_WriteTransferAddNoCs\(dObj->spiDrvHandle, dObj->pClkPulseData,",
)


def clk_uses(text):
    """Each statement-ish context of pClkPulseData, whitespace collapsed."""
    m = re.sub(r"\s+", " ", code(text))
    out = []
    for hit in re.finditer(r"pClkPulseData", m):
        lo = max(m.rfind(";", 0, hit.start()), m.rfind("{", 0, hit.start()), m.rfind("}", 0, hit.start())) + 1
        hi = m.find(";", hit.end())
        out.append(m[lo:hi + 1].strip())
    return out


def check_release_byte(sdspi, iface):
    errs = []
    for label, text in (("drv_sdspi.c", sdspi), ("drv_sdspi_driver_interface.c", iface)):
        for use in clk_uses(text):
            if not any(re.search(a, use) for a in CLK_ALLOWED):
                errs.append("%s: pClkPulseData used other than as a sent buffer: %s" % (label, use[:120]))
    if re.search(r"\bgDrvSDSPIClkPulseData\b", re.sub(r"dObj->pClkPulseData\s*=\s*&gDrvSDSPIClkPulseData", "",
                                                     code(sdspi)).split("static CACHE_ALIGN uint8_t gDrvSDSPIClkPulseData", 1)[-1]):
        errs.append("drv_sdspi.c: gDrvSDSPIClkPulseData is used directly, not only through pClkPulseData")
    # #1657: the byte itself is sent by lDRV_SDSPI_ClockDeselected, which the
    # release (end of a phase) and DRV_SDSPI_SPIExclusiveAccess (start of a
    # phase) both call; each caller checks DRV_SDSPI_SubmitRefused first.
    hlp, why = body_of(iface, "static void lDRV_SDSPI_ClockDeselected(")
    if hlp is None:
        errs.append("no single lDRV_SDSPI_ClockDeselected (%s)" % why)
        return errs
    hb = re.sub(r"\s+", " ", code(hlp))
    add = hb.find("DRV_SPI_WriteTransferAddNoCs(dObj->spiDrvHandle, dObj->pClkPulseData, 1U, &h)")
    hpin = hb.find("SYS_PORT_PinSet(dObj->chipSelectPin)")
    if add < 0:
        errs.append("lDRV_SDSPI_ClockDeselected no longer sends one pClkPulseData byte with no chip select")
    if hpin < 0 or (add >= 0 and hpin > add):
        errs.append("lDRV_SDSPI_ClockDeselected does not raise the SD chip select before the byte")
    if len(re.findall(r"TransferAdd\w*\(", hb)) != 1:
        errs.append("lDRV_SDSPI_ClockDeselected submits something besides the byte")
    calls = re.findall(r"\blDRV_SDSPI_ClockDeselected\s*\(", code(iface))
    if len(calls) != 3:   # the definition and its two callers
        errs.append("lDRV_SDSPI_ClockDeselected: expected 2 callers, found %d" % (len(calls) - 1))
    rel, why = body_of(iface, "static void lDRV_SDSPI_ReleaseHeldCs(")
    if rel is None:
        errs.append("no single lDRV_SDSPI_ReleaseHeldCs (%s)" % why)
        return errs
    r = re.sub(r"\s+", " ", code(rel))
    pin = r.find("SYS_PORT_PinSet(dObj->chipSelectPin)")
    refused = r.find("DRV_SDSPI_SubmitRefused(dObj)")
    call = r.find("lDRV_SDSPI_ClockDeselected(dObj,")
    if call < 0:
        errs.append("lDRV_SDSPI_ReleaseHeldCs no longer sends the release byte")
    if pin < 0 or (refused >= 0 and pin > refused):
        errs.append("lDRV_SDSPI_ReleaseHeldCs does not raise the SD chip select before its skips")
    if refused < 0 or (call >= 0 and refused > call):
        errs.append("lDRV_SDSPI_ReleaseHeldCs does not check DRV_SDSPI_SubmitRefused before the release byte")
    if re.findall(r"TransferAdd\w*\(", r):
        errs.append("lDRV_SDSPI_ReleaseHeldCs submits something besides the release byte")
    ex, why = body_of(iface, "bool DRV_SDSPI_SPIExclusiveAccess(")
    if ex is None:
        errs.append("no single DRV_SDSPI_SPIExclusiveAccess (%s)" % why)
        return errs
    e = re.sub(r"\s+", " ", code(ex))
    ecall = e.find("lDRV_SDSPI_ClockDeselected(dObj,")
    if ecall < 0:
        errs.append("DRV_SDSPI_SPIExclusiveAccess no longer opens a phase with the deselected byte")
    else:
        cond = e[e.rfind("if (", 0, ecall):ecall]
        for need in ("dObj->csLockDepth == 0U",
                     "dObj->spiTransferStatus != DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS",
                     "!DRV_SPI_ClientHasPending(dObj->spiDrvHandle)",
                     "!DRV_SDSPI_SubmitRefused(dObj)"):
            if need not in cond:
                errs.append("DRV_SDSPI_SPIExclusiveAccess: the phase-opening byte is not guarded by %s" % need)
    return errs
    r = re.sub(r"\s+", " ", code(rel))
    pin = r.find("SYS_PORT_PinSet(dObj->chipSelectPin)")
    refused = r.find("DRV_SDSPI_SubmitRefused(dObj)")
    add = r.find("DRV_SPI_WriteTransferAddNoCs(dObj->spiDrvHandle, dObj->pClkPulseData, 1U, &h)")
    if add < 0:
        errs.append("lDRV_SDSPI_ReleaseHeldCs no longer sends one pClkPulseData byte with no chip select")
    if pin < 0 or (add >= 0 and pin > add):
        errs.append("lDRV_SDSPI_ReleaseHeldCs does not raise the SD chip select before the release byte")
    if refused < 0 or (add >= 0 and refused > add):
        errs.append("lDRV_SDSPI_ReleaseHeldCs does not check DRV_SDSPI_SubmitRefused before the release byte")
    if len(re.findall(r"TransferAdd\w*\(", r)) != 1:
        errs.append("lDRV_SDSPI_ReleaseHeldCs submits something besides the release byte")
    return errs
NAME = "DRV_SPI_TransferCancelQueued"


def code(text):
    """Comments and string contents blanked, so a mention in a comment counts for nothing."""
    return hash_function.cdef.mask(text)


def body_of(text, sig):
    try:
        b = hash_function.extract(text, sig)
    except Exception as e:  # ambiguous or unaccounted definition
        return None, str(e)
    return b, None


def unlink_condition(b):
    """The condition of the `if` whose block starts `delTransferObj =`: the
    last `if (` before that assignment, to its balancing `)`."""
    at = b.find("delTransferObj =")
    if at < 0:
        return None
    start = b.rfind("if", 0, at)
    open_ = b.find("(", start)
    if start < 0 or open_ < 0 or open_ > at:
        return None
    depth = 0
    for k in range(open_, at):
        depth += (b[k] == "(") - (b[k] == ")")
        if depth == 0:
            if not re.match(r"\s*\{\s*$", b[k + 1:at]):
                return None
            return re.sub(r"\s+", " ", b[open_ + 1:k])
    return None


def check(spi_c, spi_h, iface, sdspi=None):
    errs = []
    if sdspi is not None:
        errs += check_release_byte(sdspi, iface)
    if not re.search(r"\bbool\s+" + NAME + r"\s*\([^;{]*\)\s*;", code(spi_h)):
        errs.append("drv_spi.h does not declare %s" % NAME)
    body, why = body_of(spi_c, "bool " + NAME + "(")
    if body is None:
        errs.append("drv_spi.c: no single definition of %s (%s)" % (NAME, why))
        return errs
    b = code(body)
    lock = b.find("lDRV_SPI_ResourceLock(")
    unlock = b.rfind("lDRV_SPI_ResourceUnlock(")
    last_ret = b.rfind("return")
    if lock < 0:
        errs.append("%s does not take lDRV_SPI_ResourceLock" % NAME)
    if unlock < 0 or unlock < lock or unlock > last_ret:
        errs.append("%s does not release the resource lock before its final return" % NAME)
    if "DRV_SPI_TRANSFER_OBJ_IS_PROCESSING" in b:
        errs.append("%s names DRV_SPI_TRANSFER_OBJ_IS_PROCESSING: a running transfer must never be unlinked" % NAME)
    cond = unlink_condition(b)
    if cond is None:
        errs.append("%s: cannot find the unlink condition (`if (...) { delTransferObj = ...`)" % NAME)
    else:
        for need, what in ((r"==\s*DRV_SPI_TRANSFER_OBJ_IS_IN_QUEUE\b", "currentState == IS_IN_QUEUE"),
                           (r"transferHandle\s*==\s*xfer\b", "transferHandle == xfer"),
                           (r"clientHandle\s*==\s*handle\b", "clientHandle == handle")):
            if not re.search(need, cond):
                errs.append("%s: the unlink condition does not require %s" % (NAME, what))
        if "||" in cond:
            errs.append("%s: the unlink condition has an `||`, so one of its terms is not required" % NAME)
    for need, what in ((r"currentState\s*=\s*DRV_SPI_TRANSFER_OBJ_IS_FREE", "currentState = IS_FREE"),
                       (r"inUse\s*=\s*false", "inUse = false"),
                       (r"->next\s*=\s*NULL", "next = NULL")):
        if not re.search(need, b):
            errs.append("%s does not free the unlinked entry (%s)" % (NAME, what))
    rec, why = body_of(iface, "void DRV_SDSPI_AbortedXferRecord(")
    if rec is None:
        errs.append("drv_sdspi_driver_interface.c: no single DRV_SDSPI_AbortedXferRecord (%s)" % why)
    elif not re.search(r"\b" + NAME + r"\s*\(", code(rec)):
        errs.append("DRV_SDSPI_AbortedXferRecord no longer calls %s" % NAME)
    return errs


def definition_body(text, name):
    """The one definition's body, by balanced braces on masked text.

    hash_function.extract also requires every CALL of the function to have a
    recognised shape (require_accounted). That guards pins on call sites; this
    pin reads only what the definition contains, and PrepareStreamingBuffers
    has a caller (`ok = ok & PrepareStreamingBuffers(...)`) that extract
    refuses, so the definition is located with cdef directly."""
    match = hash_function.cdef.one_definition(text, name)
    if match is None:
        return None
    masked = code(text)
    depth = 0
    for i in range(match.end() - 1, len(text)):
        if masked[i] == "{":
            depth += 1
        elif masked[i] == "}":
            depth -= 1
            if depth == 0:
                return text[match.end() - 1:i + 1]
    return None


RECHECK = re.compile(r"if \(sd_card_manager_AbortedXferPending\(\)\) \{([^{}]*)\}")


def check_repartition_recheck(scpi, sdmgr):
    """Item 7: the pending-abort recheck under the buffer lock."""
    errs = []
    try:
        body = definition_body(scpi, "PrepareStreamingBuffers")
    except Exception as e:  # cdef: two definitions
        body = None
        print("check_1337_cancel_queued: %s" % e)
    if body is None:
        return ["SCPIInterface.c: no single PrepareStreamingBuffers definition"]
    b = re.sub(r"\s+", " ", code(body))
    lock = b.find("sd_card_manager_TryLockBuffer(")
    part = b.find("StreamingBufferPool_Partition(")
    if lock < 0 or part < 0 or part < lock or b.count("sd_card_manager_TryLockBuffer(") != 1:
        return ["PrepareStreamingBuffers: cannot find one TryLockBuffer() before the Partition() call"]
    m = RECHECK.search(b, lock, part)
    if m is None:
        errs.append("PrepareStreamingBuffers does not recheck sd_card_manager_AbortedXferPending() "
                    "between TryLockBuffer() and Partition()")
    elif "sd_card_manager_UnlockBuffer(" not in m.group(1) or "return false" not in m.group(1):
        errs.append("PrepareStreamingBuffers: the pending-abort refusal does not give the lock back "
                    "and return false")
    flight, why = body_of(sdmgr, "bool sd_card_manager_BufferOpInFlight(")
    helper, why2 = body_of(sdmgr, "bool sd_card_manager_AbortedXferPending(")
    if flight is None or not re.search(r"\bsd_card_manager_AbortedXferPending\s*\(\s*\)", code(flight)):
        errs.append("sd_card_manager_BufferOpInFlight does not call sd_card_manager_AbortedXferPending()")
    if helper is None or not re.search(r"\breturn DRV_SDSPI_AbortedXferIsPending\s*\(", code(helper)):
        errs.append("sd_card_manager_AbortedXferPending does not return DRV_SDSPI_AbortedXferIsPending()")
    return errs


PULSE_DECL = "static CACHE_ALIGN uint8_t gDrvSDSPIClkPulseData [DRV_SDSPI_INSTANCES_NUMBER][10];"
PULSE_PTR = "dObj->pClkPulseData = &gDrvSDSPIClkPulseData[drvIndex][0];"
PULSE_FILL = "for (i = 0; i < MEDIA_INIT_ARRAY_SIZE; i++) { dObj->pClkPulseData[i] = 0xFF; }"


def check_pulse_value(sdspi, local):
    """Item 8: the bytes sent from pClkPulseData are 0xFF, set once at init."""
    errs = []
    m = re.sub(r"\s+", " ", code(sdspi))
    if m.count(PULSE_DECL) != 1 or len(re.findall(r"\bgDrvSDSPIClkPulseData\s*\[", m)) != 2:
        errs.append("drv_sdspi.c: gDrvSDSPIClkPulseData is not one coherent (CACHE_ALIGN) uint8_t [..][10] array")
    init = m.find("SYS_MODULE_OBJ DRV_SDSPI_Initialize (")
    ptr, fill = m.find(PULSE_PTR), m.find(PULSE_FILL)
    if init < 0 or ptr < init or fill < ptr or m.count(PULSE_PTR) != 1 or m.count(PULSE_FILL) != 1:
        errs.append("drv_sdspi.c: DRV_SDSPI_Initialize no longer points pClkPulseData at the array and then "
                    "fills all MEDIA_INIT_ARRAY_SIZE bytes with 0xFF")
    writes = re.findall(r"pClkPulseData\s*\[[^]]*\]\s*=(?!=)", m)
    if len(writes) != 1:
        errs.append("drv_sdspi.c: pClkPulseData is written %d times; the 0xFF fill must be the only write" % len(writes))
    n = re.search(r"^\s*#define\s+MEDIA_INIT_ARRAY_SIZE\s+\(\s*(\d+)U?\s*\)", local, re.M)
    if not n or int(n.group(1)) != 10:
        errs.append("drv_sdspi_local.h: MEDIA_INIT_ARRAY_SIZE is not 10, the size of gDrvSDSPIClkPulseData")
    return errs


def read(p):
    with open(p, encoding="utf-8", errors="replace", newline="") as f:
        return f.read().replace("\r\n", "\n")


def self_test():
    c, h, i, d = read(SPI_C), read(SPI_H), read(IFACE), read(SDSPI)
    if check(c, h, i, d):
        print("SELF-TEST: the real sources already fail; fix them first")
        return 1
    mutants = [
        ("declaration dropped", c, re.sub(r"bool\s+" + NAME + r"\s*\([^;{]*\)\s*;", "", h, count=1), i),
        ("definition dropped", c.replace("bool " + NAME + "(", "bool DRV_SPI_X_Gone("), h, i),
        ("in-queue test dropped", c.replace(
            "&&\n                ((*pTransferObjList)->currentState == DRV_SPI_TRANSFER_OBJ_IS_IN_QUEUE))", ")"), h, i),
        ("processing also unlinked", c.replace(
            "((*pTransferObjList)->currentState == DRV_SPI_TRANSFER_OBJ_IS_IN_QUEUE))",
            "(((*pTransferObjList)->currentState == DRV_SPI_TRANSFER_OBJ_IS_IN_QUEUE) || "
            "((*pTransferObjList)->currentState == DRV_SPI_TRANSFER_OBJ_IS_PROCESSING)))"), h, i),
        ("client test dropped", c.replace(
            "((*pTransferObjList)->clientHandle == handle) &&\n", ""), h, i),
        ("lock dropped", c.replace(
            "    if (lDRV_SPI_ResourceLock(dObj) == false)\n    {\n        return false;\n    }\n    pTransferObjList",
            "    pTransferObjList"), h, i),
        ("unlock dropped", c.replace(
            "    lDRV_SPI_ResourceUnlock(dObj);\n    return removed;", "    return removed;"), h, i),
        ("entry left in use", c.replace("            delTransferObj->inUse = false;\n", ""), h, i),
        ("caller dropped", c, h, re.sub(r"\b" + NAME + r"\s*\(dObj->spiDrvHandle, dObj->expectedXferHandle\)",
                                         "false", i)),
        ("only mentioned in a comment", c, h, re.sub(r"if \(" + NAME + r"\(dObj->spiDrvHandle, dObj->expectedXferHandle\)\)",
                                                      "if (false /* " + NAME + "(x) */)", i)),
    ]
    mutants = [(l, mc, mh, mi, d) for (l, mc, mh, mi) in mutants]
    rel_add = "DRV_SPI_WriteTransferAddNoCs(dObj->spiDrvHandle, dObj->pClkPulseData, 1U, &h);"
    mutants += [
        ("release byte drives a chip select", c, h,
         i.replace(rel_add, "DRV_SPI_WriteTransferAdd(dObj->spiDrvHandle, dObj->pClkPulseData, 1U, &h);"), d),
        ("release byte before the SD CS rises", c, h, i.replace(
            "    SYS_PORT_PinSet(dObj->chipSelectPin);\n    if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS)",
            "    if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS)"), d),
        ("release byte not refused while pending", c, h, i.replace(
            "    if (DRV_SDSPI_SubmitRefused(dObj))   /* #1337 */\n    {\n        DRV_SDSPI_TEST_HOOK_REFUSED(1);\n        return;\n    }\n", ""), d),
        ("phase byte not refused while pending", c, h, i.replace(
            " &&\n                !DRV_SDSPI_SubmitRefused(dObj))", ")"), d),
        ("phase byte with an SD transfer queued", c, h, i.replace(
            "                !DRV_SPI_ClientHasPending(dObj->spiDrvHandle) &&\n", ""), d),
        ("phase byte at every nesting depth", c, h, i.replace(
            "if (ok && (dObj->csLockDepth == 0U) &&", "if (ok &&"), d),
        ("phase byte dropped", c, h, i.replace(
            "            lDRV_SDSPI_ClockDeselected(dObj, (SYS_TIME_CPU_CLOCK_FREQUENCY / 2U) / 200U);   /* 5 ms */\n", ""), d),
        ("helper byte before the CS rises", c, h, i.replace(
            "    SYS_PORT_PinSet(dObj->chipSelectPin);\n    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS;\n    DRV_SPI_WriteTransferAddNoCs",
            "    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS;\n    DRV_SPI_WriteTransferAddNoCs"), d),
        ("pClkPulseData received into", c, h, i, d.replace(
            "if (DRV_SDSPI_SPIWrite(dObj, dObj->pClkPulseData, DRV_SDSPI_SEND_8_CLOCKS) == false)",
            "if (DRV_SDSPI_SPIRead(dObj, dObj->pClkPulseData, DRV_SDSPI_SEND_8_CLOCKS) == false)", 1)),
        ("clock buffer used directly", c, h, i, d.replace(
            "if (DRV_SDSPI_SPIWrite(dObj, dObj->pClkPulseData, DRV_SDSPI_SEND_8_CLOCKS) == false)",
            "if (DRV_SDSPI_SPIRead(dObj, &gDrvSDSPIClkPulseData[0][0], DRV_SDSPI_SEND_8_CLOCKS) == false)", 1)),
    ]
    bad = 0
    for label, mc, mh, mi, md in mutants:
        if (mc, mh, mi, md) == (c, h, i, d):
            print("SELF-TEST: mutant '%s' did not apply (anchor stale)" % label)
            bad += 1
        elif not check(mc, mh, mi, md):
            print("SELF-TEST: mutant '%s' PASSED the check" % label)
            bad += 1
    sc, sm = read(SCPI), read(SDMGR)
    if check_repartition_recheck(sc, sm):
        print("SELF-TEST: the real SCPI/SD manager sources already fail; fix them first")
        return 1
    block = ("    if (sd_card_manager_AbortedXferPending()) {\n"
             "        LOG_E(\"PrepareStreamingBuffers: refused - aborted SD transfer still pending (#1337)\");\n"
             "        sd_card_manager_UnlockBuffer();\n"
             "        return false;\n"
             "    }\n")
    lock = "    if (!sd_card_manager_TryLockBuffer()) {"
    rmutants = [
        ("recheck dropped", sc.replace(block, ""), sm),
        ("recheck neutered", sc.replace(block, block.replace("if (sd_card_manager_AbortedXferPending())",
                                                             "if (false)")), sm),
        ("recheck negated", sc.replace(block, block.replace("if (sd_card_manager_AbortedXferPending())",
                                                            "if (!sd_card_manager_AbortedXferPending())")), sm),
        ("refusal keeps the lock", sc.replace(block, block.replace("        sd_card_manager_UnlockBuffer();\n", "")), sm),
        ("recheck before the lock", sc.replace(block, "").replace(lock, block + lock), sm),
        ("recheck only in a comment", sc.replace(block, "    /* " + block.replace("/*", "").replace("*/", "")
                                                  + " */\n"), sm),
        ("BufferOpInFlight skips the helper", sc, sm.replace(
            "    if (sd_card_manager_AbortedXferPending()) {\n        return true;", "    if (false) {\n        return true;")),
        ("helper answers false", sc, sm.replace(
            "    return DRV_SDSPI_AbortedXferIsPending(DRV_SDSPI_INDEX_0);", "    return false;")),
    ]
    for label, msc, msm in rmutants:
        if (msc, msm) == (sc, sm):
            print("SELF-TEST: mutant '%s' did not apply (anchor stale)" % label)
            bad += 1
        elif not check_repartition_recheck(msc, msm):
            print("SELF-TEST: mutant '%s' PASSED the check" % label)
            bad += 1
    lo = read(LOCAL)
    if check_pulse_value(d, lo):
        print("SELF-TEST: the real SD driver sources already fail item 8; fix them first")
        return 1
    loop = "for (i = 0; i < MEDIA_INIT_ARRAY_SIZE; i++)"
    pmutants = [
        ("opening byte is 0x00 (#1657 bench arm D2z)",
         d.replace("dObj->pClkPulseData[i] = 0xFF;", "dObj->pClkPulseData[i] = 0x00;"), lo),
        ("opening byte is 0xFE", d.replace("dObj->pClkPulseData[i] = 0xFF;", "dObj->pClkPulseData[i] = 0xFE;"), lo),
        ("fill skips byte 0, the one the phase byte sends",
         d.replace(loop, "for (i = 1; i < MEDIA_INIT_ARRAY_SIZE; i++)"), lo),
        ("fill covers only byte 0, the 80 start clocks send zeros",
         d.replace(loop, "for (i = 0; i < 1U; i++)"), lo),
        ("buffer not coherent (the DMA could read stale cache)",
         d.replace("static CACHE_ALIGN uint8_t gDrvSDSPIClkPulseData", "static uint8_t gDrvSDSPIClkPulseData"), lo),
        ("fill only in a comment", d.replace(loop, "/* " + loop + " */ if (false)"), lo),
        ("a second write after the fill", d.replace(
            "dObj->pClkPulseData[i] = 0xFF;\n    }\n", "dObj->pClkPulseData[i] = 0xFF;\n    }\n    dObj->pClkPulseData[0] = 0U;\n", 1), lo),
        ("fill length larger than the array", d, lo.replace(
            "#define MEDIA_INIT_ARRAY_SIZE                           (10U)",
            "#define MEDIA_INIT_ARRAY_SIZE                           (12U)")),
    ]
    for label, md, mlo in pmutants:
        if (md, mlo) == (d, lo):
            print("SELF-TEST: mutant '%s' did not apply (anchor stale)" % label)
            bad += 1
        elif not check_pulse_value(md, mlo):
            print("SELF-TEST: mutant '%s' PASSED the check" % label)
            bad += 1
    n = len(mutants) + len(rmutants) + len(pmutants)
    print("self-test: %d mutants, %d not caught" % (n, bad))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--spi-c", default=SPI_C)
    ap.add_argument("--spi-h", default=SPI_H)
    ap.add_argument("--iface", default=IFACE)
    ap.add_argument("--sdspi", default=SDSPI)
    ap.add_argument("--scpi", default=SCPI)
    ap.add_argument("--sdmgr", default=SDMGR)
    ap.add_argument("--local", default=LOCAL)
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    errs = check(read(a.spi_c), read(a.spi_h), read(a.iface), read(a.sdspi))
    errs += check_repartition_recheck(read(a.scpi), read(a.sdmgr))
    errs += check_pulse_value(read(a.sdspi), read(a.local))
    for e in errs:
        print("check_1337_cancel_queued: " + e)
    if not errs:
        print("check_1337_cancel_queued: OK")
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main())
