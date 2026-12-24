#!/usr/bin/env python3
"""LAN:ADDRess, LAN:MASK and LAN:GATEway must refuse text that is no address.

Runs the REAL setters and SCPI_SafeParamString (SCPILAN.c) with the REAL WINC
inet_addr() behind the REAL libscpi, on literal lines. Only the runtime WiFi
settings are modelled. Each mutant of the setter must turn the case it names red.

Exit 0 = every case passed and every mutant killed, 1 = a case failed or survived, 2 = could not build.
"""
import re
import sys
import tempfile

import check_1401_param_bound as pb
import hash_function as hf

LAN = pb.os.path.join(pb.FW, "services", "SCPI", "SCPILAN.c")
FMT_H = pb.os.path.join(pb.FW, "Util", "StringFormatters.h")
INET = pb.os.path.join(pb.FW, "config", "default", "driver", "winc", "drv",
                       "socket", "inet_addr.c")
STUB = pb.os.path.join(pb.HERE, "stubs", "scpi_dispatch_passthrough.c")


def read(path):
    with open(path, encoding="utf-8") as fh:
        return fh.read().replace("\r\n", "\n")


def one(text, sig):
    body = hf.extract(text, sig)
    if body is None:
        raise pb.Refused("no definition of %s" % sig)
    return body


REST = read(pb.SCAFFOLD).split("/* ---- the transport", 1)[1]
TRANSPORT = "/* ---- the transport" + REST.split("static void reset(void)")[0]

TEXT = r"""
#include "test_framework.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "scpi/scpi.h"
typedef uint32_t in_addr_t;
#define inet_addr winc_inet_addr      /* not the host C library's */
@@INET@@
typedef union { uint32_t Val; uint16_t w[2]; uint8_t v[4]; } wifi_manager_ipv4Addr_t;
typedef struct { wifi_manager_ipv4Addr_t ipAddr, ipMask, gateway; } wifi_manager_settings_t;
enum { BOARDRUNTIME_WIFI_SETTINGS = 1 };
static wifi_manager_settings_t gWifi;
static void *BoardRunTimeConfig_Get(int which) { (void) which; return &gWifi; }
#define MAX_TCPIPV4_STR_LEN @@MAXLEN@@
@@FUNCS@@
static const scpi_command_t gCmds[] = {
    {.pattern = "SYSTem:COMMunicate:LAN:ADDRess", .callback = SCPI_LANAddrSet},
    {.pattern = "SYSTem:COMMunicate:LAN:MASK", .callback = SCPI_LANMaskSet},
    {.pattern = "SYSTem:COMMunicate:LAN:GATEway", .callback = SCPI_LANGatewaySet},
    SCPI_CMD_LIST_END,
};
@@TRANSPORT@@
static const uint8_t OLD[4] = {192, 168, 5, 1};
static void feed(const char *node, const char *value, const wifi_manager_ipv4Addr_t *field) {
    char buf[200];
    memcpy(gWifi.ipAddr.v, OLD, 4);
    memcpy(gWifi.ipMask.v, OLD, 4);
    memcpy(gWifi.gateway.v, OLD, 4);
    gErrCount = 0;
    memset(gErrQ, 0, sizeof gErrQ);
    SCPI_Init(&gCtx, gCmds, &gIface, gUnits, "TEST", "1", "0", "0",
              gInBuf, sizeof gInBuf, gErrQ, 17);
    int n = snprintf(buf, sizeof buf, "SYST:COMM:LAN:%s \"%s\"\r\n", node, value);
    SCPI_Input(&gCtx, buf, n);
    while (SCPI_ErrorCount(&gCtx) > 0 && gErrCount < MAX_ERRS) {
        scpi_error_t e;
        SCPI_ErrorPop(&gCtx, &e);
        gErrCodes[gErrCount++] = e.error_code;
    }
    printf("  LAN:%-4s \"%s\": was 192.168.5.1, now %u.%u.%u.%u, errors %d (first %d)\n",
           node, value, field->v[0], field->v[1], field->v[2], field->v[3],
           gErrCount, gErrCount ? gErrCodes[0] : 0);
}
static void refused(const char *node, const char *value, const wifi_manager_ipv4Addr_t *field,
                    int code) {
    feed(node, value, field);
    ASSERT_EQ(gErrCount, 1);
    ASSERT_EQ(gErrCodes[0], code);
    ASSERT_BYTES(field->v, OLD, 4);
}
TEST(control_a_valid_address_is_stored) {
    static const uint8_t want[4] = {255, 255, 254, 0};
    feed("MASK", "255.255.254.0", &gWifi.ipMask);
    ASSERT_EQ(gErrCount, 0);
    ASSERT_BYTES(gWifi.ipMask.v, want, 4);
}
TEST(control_a_literal_zero_address_is_legal) {
    static const uint8_t want[4] = {0, 0, 0, 0};
    feed("GATE", "0.0.0.0", &gWifi.gateway);
    ASSERT_EQ(gErrCount, 0);
    ASSERT_BYTES(gWifi.gateway.v, want, 4);
}
TEST(control_an_empty_address_is_refused) { refused("MASK", "", &gWifi.ipMask, -200); }
TEST(a_mask_with_a_letter_is_refused_and_keeps_the_old_value) {
    refused("MASK", "255.255.255.O", &gWifi.ipMask, -224);
}
TEST(an_address_with_a_part_above_255_is_refused_and_keeps_the_old_value) {
    refused("ADDR", "1.2.3.256", &gWifi.ipAddr, -224);
}
TEST(a_gateway_with_three_parts_is_refused_and_keeps_the_old_value) {
    refused("GATE", "192.168.1", &gWifi.gateway, -224);
}
int main(void) {
    RUN(control_a_valid_address_is_stored);
    RUN(control_a_literal_zero_address_is_legal);
    RUN(control_an_empty_address_is_refused);
    RUN(a_mask_with_a_letter_is_refused_and_keeps_the_old_value);
    RUN(an_address_with_a_part_above_255_is_refused_and_keeps_the_old_value);
    RUN(a_gateway_with_three_parts_is_refused_and_keeps_the_old_value);
    return TEST_SUMMARY();
}
"""


# (name, old text, new text, case that must go red)
MUTANTS = (
    ("no_check", "if (addr == 0 && strcmp(buffer, \"0.0.0.0\") != 0) {", "if (0) {",
     "a_mask_with_a_letter_is_refused_and_keeps_the_old_value"),
    ("zero_address_refused", "if (addr == 0 && strcmp(buffer, \"0.0.0.0\") != 0) {",
     "if (addr == 0) {", "control_a_literal_zero_address_is_legal"),
    ("no_error_code", "SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);", "",
     "an_address_with_a_part_above_255_is_refused_and_keeps_the_old_value"),
    ("stored_before_the_check", "const uint32_t addr = inet_addr(buffer);",
     "const uint32_t addr = pIpAddress->Val = inet_addr(buffer);",
     "a_gateway_with_three_parts_is_refused_and_keeps_the_old_value"),
)


def main():
    lan = read(LAN)
    maxlen = re.findall(r"^#define MAX_TCPIPV4_STR_LEN\s+(\d+)", read(FMT_H), re.M)
    if len(maxlen) != 1:
        raise pb.Refused("MAX_TCPIPV4_STR_LEN: %r" % maxlen)
    funcs = "\n\n".join(one(lan, "x %s(" % n) for n in (
        "SCPI_SafeParamString", "SCPI_LANAddrSetImpl", "SCPI_LANAddrSet",
        "SCPI_LANMaskSet", "SCPI_LANGatewaySet"))
    text = (TEXT.replace("@@INET@@", one(read(INET), "in_addr_t inet_addr("))
            .replace("@@MAXLEN@@", maxlen[0]).replace("@@FUNCS@@", funcs)
            .replace("@@TRANSPORT@@", TRANSPORT))
    pb.LIBSCPI_SRCS.append(STUB)
    with tempfile.TemporaryDirectory() as wd:
        rc, out, _ = pb.compile_run(text, wd, "run")
        sys.stdout.write(out)
        if rc:
            return 1
        for name, old, new, case in MUTANTS:
            if text.count(old) != 1:
                raise pb.Refused("mutant %s: text found %d times" % (name, text.count(old)))
            rc, out, _ = pb.compile_run(text.replace(old, new), wd, "m")
            if not rc or "[FAIL] %s" % case not in out:
                print("SURVIVING MUTANT: %s" % name)
                return 1
    print("OK: %d mutants, all killed" % len(MUTANTS))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except pb.Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
