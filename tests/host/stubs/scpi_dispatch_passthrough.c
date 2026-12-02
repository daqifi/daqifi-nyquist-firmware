/*
 * Host stand-in for the DAQiFi #1353 dispatch hooks that the vendored
 * libscpi parser.c calls around every command callback (processCommand).
 * On the device they are defined in SCPIInterface.c and gate commands
 * while a stream is live; host harnesses that link the real parser.c
 * without SCPIInterface.c get this pass-through, so their behaviour is
 * exactly the pre-#1353 dispatch. It is NOT a test of the gate.
 */
#include "scpi/types.h"

scpi_bool_t SCPI_DispatchEnter(scpi_t *context)
{
    (void)context;
    return TRUE;
}

void SCPI_DispatchExit(const scpi_t *context)
{
    (void)context;
}
