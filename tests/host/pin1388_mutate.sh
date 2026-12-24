#!/bin/bash
# #1388: prove test_1388_send_path_quiet.c can fail. Builds deliberately broken
# copies of wifi_tcp_server.c in a temp dir, points the Makefile's
# WIFI_TCP_1388_SRC at each, and requires the test to go RED. Run from
# tests/host.
#
# m1 and m2 restore the two shapes main had before #1388; m3 removes the
# snapshot's deferred-reset drain.
set -u
W=../../firmware/src/services/wifi_services/wifi_tcp_server.c
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
python3 - "$W" "$T" <<'PYEOF'
import sys
w, t = sys.argv[1:3]
def sub(src, a, b):
    assert src.count(a) == 1, a
    return src.replace(a, b)
src = open(w, newline='').read().replace('\r\n', '\n')
def wr(n, x): open(t + "/" + n + ".c", "w").write(x)
# m1: the snapshot does not take wMutex (main's STATS? critical section alone)
wr("m1", sub(src, "    bool locked = (gpServerData->client.wMutex != NULL);\n",
                  "    bool locked = false;\n"))
# m2: the completion decrements tcpInFlight, re-arms, THEN updates Confirmed
#     in a second critical section (main's SOCKET_MSG_SEND order)
wr("m2", sub(src,
    "            (client->inflightTail + 1) % WIFI_TCP_MAX_IN_FLIGHT;\n    }\n    if (sentBytes > 0) {\n",
    "            (client->inflightTail + 1) % WIFI_TCP_MAX_IN_FLIGHT;\n    }\n"
    "    taskEXIT_CRITICAL();\n    wifi_tcp_server_TransmitBufferedData();\n    taskENTER_CRITICAL();\n"
    "    if (sentBytes > 0) {\n"))
# m3: the snapshot does not apply a deferred close's reset
wr("m3", sub(src,
    "        xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);\n        DrainPendingBufferReset();\n    }\n\n    // 64-bit",
    "        xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);\n    }\n\n    // 64-bit"))
# m4: a reply longer than the ring is offered whole, so it is never accepted
wr("m4", sub(src, "    if (len > gpServerData->client.wCirbuf.buf_size) {\n", "    if (0) {\n"))
# m5: every reply is cut to the room left, so one that fits the ring is split
wr("m5", sub(src, "    if (len > gpServerData->client.wCirbuf.buf_size) {\n", "    if (1) {\n"))
PYEOF
[ $? -eq 0 ] || { echo "could not build the mutants"; exit 1; }
bad=0
run() {
  rm -f run_1388_send_path_tests
  make run_1388_send_path_tests "WIFI_TCP_1388_SRC=$T/$1.c" >/dev/null 2>&1
  if [ ! -x run_1388_send_path_tests ]; then echo "$1: BUILD FAILED (not a valid mutant)"; bad=1; return; fi
  if ./run_1388_send_path_tests >"$T/$1.out" 2>&1; then
    echo "$1: GREEN -- the test did NOT catch this mutant"; bad=1
  else
    echo "$1: red as required -- $(grep '^\[FAIL\]' "$T/$1.out" | sed 's/^\[FAIL\] //' | tr '\n' ' ')"
  fi
}
run m1   # snapshot without wMutex: staged bytes read as drained mid-swap
run m2   # split completion: drained-looking reading with Sent > Confirmed
run m3   # no deferred-reset drain: a dead connection's bytes read as pending
run m4   # HELP over a 1400 B ring: nothing goes out
run m5   # a reply that fits is split when the ring is partly full
rm -f run_1388_send_path_tests gen_1388_defs.h gen_1388_types.h gen_1388_funcs.h gen_1388_retry.h CircularBuffer_1388_uut.c
exit $bad
