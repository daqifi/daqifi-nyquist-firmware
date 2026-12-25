/*
 * DAQiFi #1353: pass-through definitions of the dispatch hooks that the
 * patched parser.c calls around every command callback (processCommand).
 * On the device they live in services/SCPI/SCPIInterface.c and gate commands
 * while a stream is live; this library's own test binaries link this file
 * instead, so they see exactly the pre-#1353 dispatch. It is NOT a test of
 * the gate. Deliberately not a weak default inside parser.c: a firmware link
 * that lost the real definitions must fail, never pass every command.
 */
#include "scpi/types.h"

scpi_bool_t SCPI_DispatchEnter(scpi_t * context);
void SCPI_DispatchExit(const scpi_t * context);

scpi_bool_t SCPI_DispatchEnter(scpi_t * context) {
    (void) context;
    return TRUE;
}

void SCPI_DispatchExit(const scpi_t * context) {
    (void) context;
}

/* DAQiFi #1689: parser.c reports a cut reply's loss here. Only the
 * firmware's transport write sets reply_cut, so these tests never reach it. */
void SCPI_ReplyCutLoss(scpi_t * context);

void SCPI_ReplyCutLoss(scpi_t * context) {
    (void) context;
}
