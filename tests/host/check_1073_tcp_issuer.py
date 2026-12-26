#!/usr/bin/env python3
"""fw#1073 (PR #1406): run the REAL text of the #1073 changes against host
stand-ins, then each MUTANT of that text, and require the NAMED case to go red.

Extracts, verbatim and by balanced braces (`hash_function.extract`, the rule the
#1160/#1265 tests use), from wifi_tcp_server.c: ContextIsTcp, ConnIsCurrent, PublishAccepted,
GetIssuerGeneration, DrainPendingBufferReset, WriteBufferChecked, WriteBuffer,
WriteBufferFor, ExecWrite, SCPI_TCP_Write, microrl_echo and ProcessReceivedBuff;
from SCPIInterface.c: SCPI_DispatchEnter and SCPI_TransportWrite; from
app_freertos.c: the SD reply writers and sd_card_manager_DataReadyCB. They are
spliced into `test_1073_tcp_issuer.scaffold.c`.

Why on the host: a close can be injected at an exact point (between two
loads, inside a write, during a retry wait), which the device cannot do on
demand, and the bench rows lose sessions to an unrelated WINC effect. A closed
client's later commands RUN, as on main; output safety rests on the write
binding alone, and each writer has its own unbind mutant. See the scaffold.

  python3 check_1073_tcp_issuer.py              # baseline + mutants
  python3 check_1073_tcp_issuer.py --out BIN    # also publish the binary

Exit 0 = baseline green and every mutant killed; 1 = red baseline or survivor;
2 = could not build or apply something (never a pass).
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hash_function as hf          # noqa: E402

SRC = os.path.join(HERE, "..", "..", "firmware", "src")
FW = os.path.join(SRC, "services")
SOURCES = (
    (os.path.join(FW, "wifi_services", "wifi_tcp_server.c"),
     ("bool wifi_tcp_server_ContextIsTcp(",
      "bool wifi_tcp_server_ConnIsCurrent(",
      "void wifi_tcp_server_PublishAccepted(",
      "uint32_t wifi_tcp_server_GetIssuerGeneration(",
      "static inline void DrainPendingBufferReset(",
      "static size_t WriteBufferChecked(",
      "size_t wifi_tcp_server_WriteBuffer(",
      "size_t wifi_tcp_server_WriteBufferFor(",
      "static size_t ExecWrite(",
      "static size_t SCPI_TCP_Write(",
      "static void microrl_echo(",
      # #1428 r4: the re-arm mailbox, before its caller.
      "void wifi_tcp_server_RequestRearm(",
      "bool wifi_tcp_server_RearmPending(",
      "void wifi_tcp_server_ServiceRearm(",
      "bool wifi_tcp_server_ProcessReceivedBuff(")),
    (os.path.join(FW, "SCPI", "SCPIInterface.c"),
     ("scpi_bool_t SCPI_DispatchEnter(",
      # #1073 x #1403 merge: the REAL transport funnel, so every write it
      # makes -- owed ';', flushed delimiter, payload -- runs through the
      # writer SCPI_TCP_Write hands it, as on the device.
      "size_t SCPI_TransportWrite(")),
    (os.path.join(SRC, "app_freertos.c"),
     ("static size_t sd_reply_write_usb(",
      "static size_t sd_reply_write_tcp(",
      "size_t sd_card_manager_DataReadyCB(")),
)
SCAFFOLD = os.path.join(HERE, "test_1073_tcp_issuer.scaffold.c")

# (name, old text, new text, case that must go red). Each `old` must occur
# exactly once in the extracted text.
MUTANTS = (
    ("a_backlog_dropped_after_close",
     "    for (size_t j = 0; j < len; ++j) {\n",
     "    for (size_t j = 0; j < len; ++j) {\n"
     "        if (!wifi_tcp_server_ConnIsCurrent(generation)) {\n"
     "            break;\n"
     "        }\n",
     "the_rest_of_a_closed_clients_chunk_runs_and_reaches_nobody"),
    ("refusal_reinstated",
     "    if (SCPI_DispatchUncounted(context)) {\n",
     "    if (wifi_tcp_server_ContextIsTcp(context) &&\n"
     "        !wifi_tcp_server_ConnIsCurrent(wifi_tcp_server_GetIssuerGeneration())) {\n"
     "        context->cmd_error = TRUE;\n        return FALSE;\n    }\n"
     "    if (SCPI_DispatchUncounted(context)) {\n",
     "a_tcp_command_whose_issuer_is_gone_runs_as_on_main"),
    ("echo_unbound",
     "    ExecWrite(text, textLen);",
     "    wifi_tcp_server_WriteBuffer(text, textLen);",
     "the_rest_of_a_closed_clients_chunk_runs_and_reaches_nobody"),
    # #1073 x #1403 merge: SCPI_TCP_Write hands ONE writer to the funnel, so
    # unbinding it unbinds the payload, the flushed ';' and an owed ';' alike;
    # each of the three cases below goes red on its own.
    ("tcp_write_unbound",
     "SCPI_TransportWrite(context, ExecWrite,",
     "SCPI_TransportWrite(context, wifi_tcp_server_WriteBuffer,",
     "a_reply_whose_issuer_closes_inside_the_write_reaches_nobody"),
    ("tcp_delimiter_flush_unbound",
     "SCPI_TransportWrite(context, ExecWrite,",
     "SCPI_TransportWrite(context, wifi_tcp_server_WriteBuffer,",
     "a_pending_delimiter_whose_issuer_closes_inside_the_flush_reaches_nobody"),
    ("tcp_owed_delimiter_unbound",
     "SCPI_TransportWrite(context, ExecWrite,",
     "SCPI_TransportWrite(context, wifi_tcp_server_WriteBuffer,",
     "an_owed_delimiter_whose_issuer_closes_inside_its_write_reaches_nobody"),
    ("a_recv_not_rearmed_before_the_chunk",
     "    wifi_tcp_server_RequestRearm(generation);\n",
     "",
     "a_whole_chunk_is_fed_while_its_client_stays"),
    # #1428 r4: the mailbox. Each goes red on its own case.
    ("rearm_service_never_arms",
     "    int16_t rc = recv(",
     "    int16_t rc = SOCK_ERR_NO_ERROR; (void) recv; if (0) recv(",
     "a_whole_chunk_is_fed_while_its_client_stays"),
    ("rearm_first_request_wins",
     "    gRearmGeneration = generation;\n",
     "    if (!gRearmPending) gRearmGeneration = generation;\n",
     "two_requests_across_a_reconnect_arm_once_on_the_current_generation"),
    ("rearm_slot_not_emptied",
     "    gRearmPending = false;\n",
     "",
     "two_requests_across_a_reconnect_arm_once_on_the_current_generation"),
    ("rearm_generation_unchecked",
     "    if (!wifi_tcp_server_ConnIsCurrent(generation)) {\n"
     "        gRearmFailures = 0U;\n"
     "        return;\n"
     "    }\n"
     "    if (gpServerData->client.readBufferLength != 0U) {\n",
     "    if (gpServerData->client.readBufferLength != 0U) {\n",
     "a_request_for_a_replaced_connection_arms_nothing"),
    ("rearm_without_a_request",
     "    } else {\n"
     "        return;\n"
     "    }\n"
     "    if (!wifi_tcp_server_ConnIsCurrent(generation)) {\n",
     "    } else {\n"
     "        generation = gServer.client.connGeneration;\n"
     "    }\n"
     "    if (!wifi_tcp_server_ConnIsCurrent(generation)) {\n",
     "no_request_no_arm"),
    # #1428 r5: the service arms over a delivery WifiTask has not consumed.
    ("rearm_over_an_unconsumed_delivery",
     "    if (gpServerData->client.readBufferLength != 0U) {\n",
     "    if (0) {\n",
     "a_delivery_waiting_at_service_time_is_not_armed_over"),
    # #1733: a refused re-arm is retried, spaced, bounded, reset by a success,
    # and the client closed at the bound -- only while it is still current.
    ("rearm_never_retried",
     "    if (++gRearmFailures < REARM_MAX_TRIES) {",
     "    if (++gRearmFailures < 1U) {",
     "a_refused_rearm_is_retried_and_its_client_kept"),
    ("rearm_retry_unspaced",
     "pdMS_TO_TICKS(REARM_RETRY_MS)",
     "pdMS_TO_TICKS(0U)",
     "a_retry_waits_its_spacing"),
    ("rearm_spacing_too_short_for_the_backstop",
     "#define REARM_RETRY_MS  100U",
     "#define REARM_RETRY_MS   60U",
     "the_retries_alone_never_reach_the_zero_grant_backstop"),
    ("rearm_non_refusal_retried_like_a_refusal",
     "    if (rc != SOCK_ERR_BUFFER_FULL) {\n        // #1733: not a refusal.",
     "    if (0) {\n        // #1733: not a refusal.",
     "a_rearm_failure_that_is_not_a_refusal_closes_the_client_at_once"),
    ("rearm_bound_never_closes",
     "    wifi_tcp_server_CloseClientSocket();\n}\n",
     "}\n",
     "refusals_up_to_the_bound_close_the_client"),
    ("rearm_success_keeps_the_count",
     "        gRearmFailures = 0U;    // separate brief refusals never add up\n",
     "",
     "a_success_resets_the_refusal_count"),
    ("rearm_close_unchecked",
     "        return;\n"
     "    }\n"
     "    if (!wifi_tcp_server_ConnIsCurrent(generation)) {\n"
     "        gRearmFailures = 0U;\n"
     "        return;\n"
     "    }\n"
     "    if (rc != SOCK_ERR_BUFFER_FULL) {",
     "        return;\n"
     "    }\n"
     "    if (rc != SOCK_ERR_BUFFER_FULL) {",
     "a_rearm_refused_after_its_client_closed_closes_nothing_more"),
    ("rearm_retry_outlives_a_gone_connection",
     "    if (!wifi_tcp_server_ConnIsCurrent(generation)) {\n"
     "        gRearmFailures = 0U;\n"
     "        return;\n"
     "    }\n"
     "    if (gpServerData->client.readBufferLength != 0U) {\n",
     "    if (!wifi_tcp_server_ConnIsCurrent(generation)) {\n"
     "        return;\n"
     "    }\n"
     "    if (gpServerData->client.readBufferLength != 0U) {\n",
     "a_retry_for_a_gone_connection_arms_and_closes_nothing"),
    ("b_exec_write_ungated",
     "    size_t n = wifi_tcp_server_WriteBufferFor(gExecGeneration, data, len);",
     "    size_t n = wifi_tcp_server_WriteBuffer(data, len);",
     "no_reply_or_echo_reaches_the_successor_of_a_closed_issuer"),
    ("b_write_enters_retry_for_a_gone_issuer",
     "    // Skip the retry loop when the executing client is gone — no progress possible\n"
     "    if (!wifi_tcp_server_ConnIsCurrent(gExecGeneration)) {\n"
     "        return 0;\n"
     "    }\n",
     "",
     "a_closed_issuer_does_not_enter_the_write_retry_loop"),
    ("b_issuer_not_recorded",
     "    gExecGeneration = generation;\n",
     "",
     "a_live_issuer_gets_its_reply"),
    ("c_partial_line_kept",
     "            ConsoleInit();\n",
     "",
     "a_partial_line_from_a_closed_client_is_discarded_for_the_next"),
    ("c_echo_setting_lost",
     "            microrl_set_echo(&gpServerData->client.console, echoOn);\n",
     "",
     "a_partial_line_from_a_closed_client_is_discarded_for_the_next"),
    ("c_reset_on_every_chunk",
     "    if (generation != gConsoleGeneration) {",
     "    if (1) {",
     "a_live_client_keeps_its_own_history"),
    ("c_history_kept_at_a_clean_boundary",
     "        microrl_clear_history(&gpServerData->client.console);\n",
     "",
     "a_clean_line_boundary_still_forgets_the_closed_clients_history"),
    ("e_queue_not_cleared",
     "        SCPI_ErrorClear(&gpServerData->client.scpiContext);\n",
     "",
     "a_new_connection_starts_with_an_empty_error_queue"),
    ("e_queue_cleared_after_the_chunk",
     "        microrl_insert_char(&gpServerData->client.console, gRxProcessBuffer[j]);\n    }\n",
     "        microrl_insert_char(&gpServerData->client.console, gRxProcessBuffer[j]);\n    }\n"
     "    SCPI_ErrorClear(&gpServerData->client.scpiContext);\n",
     "the_clear_runs_before_the_new_clients_first_command"),
    ("e_queue_cleared_on_every_chunk",
     "        SCPI_ErrorClear(&gpServerData->client.scpiContext);\n"
     "        gConsoleGeneration = generation;\n    }\n",
     "        gConsoleGeneration = generation;\n    }\n"
     "    SCPI_ErrorClear(&gpServerData->client.scpiContext);\n",
     "a_live_client_keeps_its_error_queue"),
    ("c_full_reset_at_a_clean_boundary",
     "        if (partial) {",
     "        if (1) {",
     "a_clean_line_boundary_still_forgets_the_closed_clients_history"),
    ("w_under_lock_check_removed",
     "    if (pGeneration != NULL) {\n"
     "        if (!wifi_tcp_server_ConnIsCurrent(*pGeneration)) {\n"
     "            xSemaphoreGive(gpServerData->client.wMutex);\n"
     "            return 0;\n"
     "        }\n"
     "    }\n",
     "",
     "a_write_for_a_connection_closed_before_the_lock_queues_nothing"),
    ("w_check_before_the_lock",
     "    xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);\n"
     "    DrainPendingBufferReset();\n"
     "    if (pGeneration != NULL) {\n"
     "        if (!wifi_tcp_server_ConnIsCurrent(*pGeneration)) {\n"
     "            xSemaphoreGive(gpServerData->client.wMutex);\n"
     "            return 0;\n"
     "        }\n"
     "    }\n",
     "    if (pGeneration != NULL) {\n"
     "        if (!wifi_tcp_server_ConnIsCurrent(*pGeneration)) {\n"
     "            return 0;\n"
     "        }\n"
     "    }\n"
     "    xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);\n"
     "    DrainPendingBufferReset();\n",
     "a_write_for_a_connection_closed_before_the_lock_queues_nothing"),
    ("w_for_ignores_its_generation",
     "    return WriteBufferChecked(&generation, data, len);",
     "    return WriteBufferChecked(NULL, data, len);",
     "a_write_for_a_connection_closed_before_the_lock_queues_nothing"),
    ("w_stream_bound_to_a_connection",
     "    return WriteBufferChecked(NULL, data, len);",
     "    return WriteBufferChecked(&gExecGeneration, data, len);",
     "the_device_wide_stream_writes_to_whoever_holds_the_slot"),
    ("w_refuses_the_live_connection",
     "        if (!wifi_tcp_server_ConnIsCurrent(*pGeneration)) {",
     "        if (wifi_tcp_server_ConnIsCurrent(*pGeneration)) {",
     "a_write_for_the_live_connection_is_queued"),
    ("sd_checked_only_on_entry",
     "        if (toTcp && !wifi_tcp_server_ConnIsCurrent(replyGeneration)) {\n"
     "            sd_card_manager_AbortTransfer();\n",
     "        if (0) {\n"
     "            sd_card_manager_AbortTransfer();\n",
     "an_sd_reply_ends_at_once_when_its_connection_closes_during_a_retry"),
    # #1718: drain-on-refusal in the SD reply writer.
    ("sd_no_drain_on_refusal",
     "     * attempt that flushes. */\n"
     "    if ((n == 0u) && (len > 0u)) {\n"
     "        (void) wifi_tcp_server_TransmitBufferedData();\n"
     "    }\n",
     "     * attempt that flushes. */\n",
     "an_sd_listing_behind_an_unsent_residue_drains_the_ring_and_is_sent_whole"),
    ("sd_drain_on_every_write",
     "     * attempt that flushes. */\n"
     "    if ((n == 0u) && (len > 0u)) {\n"
     "        (void) wifi_tcp_server_TransmitBufferedData();\n",
     "     * attempt that flushes. */\n"
     "    if (len > 0u) {\n"
     "        (void) wifi_tcp_server_TransmitBufferedData();\n",
     "an_sd_chunk_that_fits_starts_no_extra_send"),
    ("sd_reply_unbound",
     "    const size_t n = wifi_tcp_server_WriteBufferFor(generation, data, len);",
     "    const size_t n = wifi_tcp_server_WriteBuffer(data, len);",
     "an_sd_chunk_written_as_its_connection_closes_is_not_queued_for_the_successor"),
    ("pub_socket_before_generation",
     "    gpServerData->client.connGeneration++;\n"
     "    gpServerData->client.clientSocket = sock;\n",
     "    gpServerData->client.clientSocket = sock;\n"
     "    gpServerData->client.connGeneration++;\n",
     "a_reader_between_accepts_two_stores_never_sees_the_old_connection_current"),
    ("reader_generation_first",
     "    if (gpServerData->client.clientSocket < 0) {\n"
     "        return false;\n"
     "    }\n"
     "    return gpServerData->client.connGeneration == generation;\n",
     "    if (gpServerData->client.connGeneration != generation) {\n"
     "        return false;\n"
     "    }\n"
     "    return gpServerData->client.clientSocket >= 0;\n",
     "a_reader_preempted_between_its_two_loads_never_sees_the_old_connection_current"),
    ("c_escape_state_kept",
     "            gpServerData->client.console.escape = 0;\n"
     "            gpServerData->client.console.escape_seq = 0;\n",
     "",
     "an_unfinished_escape_from_a_closed_client_does_not_eat_the_next_clients_input"),
    ("c_escape_not_partial_input",
     "        if (gpServerData->client.console.escape != 0) {\n"
     "            partial = true;\n"
     "        }\n",
     "",
     "an_escape_alone_from_a_closed_client_is_cleared_too"),
)


class Refused(Exception):
    pass


# Three of the extracted functions are callbacks, also named WITHOUT a call:
# ExecWrite is handed to SCPI_TransportWrite (#1403's funnel, since main
# 724174a0 merged in; it was SCPI_WriteWithRetry and SCPI_FlushPendingDelimiter
# before), SCPI_TCP_Write sits in the libscpi interface
# table, microrl_echo is registered by ConsoleInit. hash_function's #976
# accounting refuses such an occurrence (it guards digests against a hidden
# second copy). They are tolerated here only when the unaccounted occurrences
# are EXACTLY the listed references -- as many of them as there are entries,
# each entry's exact text appearing exactly once in the source;
# `one_definition` still refuses a second definition, and any other
# unaccounted occurrence still refuses.
KNOWN_REFERENCES = {
    "ExecWrite": ("SCPI_TransportWrite(context, ExecWrite,",),
    "SCPI_TCP_Write": (".write = SCPI_TCP_Write,",),
    "microrl_echo": ("microrl_init(&gpServerData->client.console, microrl_echo);",),
    # #1428 r4: the #55 debug accessor stores the gate's value through a
    # pointer, a shape the call contract does not recognise.
    "WincIdleGate_ComputeDelay": (
        "if (out_delay_ms != NULL) *out_delay_ms = WincIdleGate_ComputeDelay(s);",),
}


def _extract(src, sig):
    name = hf.signature_name(sig)
    try:
        return hf.extract(src, sig)
    except hf.UnaccountedOccurrence as exc:
        refs = KNOWN_REFERENCES.get(name)
        if (not refs or len(exc.problems) != len(refs)
                or any(src.count(r) != 1 for r in refs)):
            raise
    real = hf.require_accounted
    hf.require_accounted = lambda text, n: None
    try:
        return hf.extract(src, sig)
    finally:
        hf.require_accounted = real


# #1733: the re-arm retry's constants and state, taken verbatim from
# wifi_tcp_server.c so the cases run the spacing and the bound the firmware
# has, not a copy. Each pattern must match exactly one line.
DECLS = (
    r"#define REARM_RETRY_MS\s+\S+",
    r"#define REARM_MAX_TRIES\s+\S+",
    r"static volatile uint32_t gRearmFailures = 0;",
    r"static uint32_t gRearmRetryGeneration = 0;",
    r"static TickType_t gRearmFailedAt = 0;",
)


# #1733: the zero-grant backstop's constants, taken verbatim from
# wifi_manager.c so the backstop pin measures against the window and the
# threshold the firmware has, not a copy.
WM_DECLS = (
    r"#define WINC_ZERO_GRANT_WINDOW_MS\s+\S+",
    r"#define WINC_ZERO_GRANT_SLOT_MS\s+\S+",
    r"#define WINC_ZERO_GRANT_MIN\s+\S+",
)
WIFI_MANAGER = os.path.join(FW, "wifi_services", "wifi_manager.c")


def wm_decls_text():
    with open(WIFI_MANAGER, "r", encoding="utf-8", errors="strict") as fh:
        src = fh.read()
    out = []
    for pat in WM_DECLS:
        hits = re.findall(r"(?m)^" + pat, src)
        if len(hits) != 1:
            raise Refused("%d lines match %r in wifi_manager.c" % (len(hits), pat))
        out.append(hits[0])
    return "\n".join(out)


def decls_text(src):
    out = []
    for pat in DECLS:
        hits = re.findall(r"(?m)^" + pat, src)
        if len(hits) != 1:
            raise Refused("%d lines match %r in wifi_tcp_server.c" % (len(hits), pat))
        out.append(hits[0])
    return "\n".join(out)


def funcs_text():
    parts = []
    for path, sigs in SOURCES:
        with open(path, "r", encoding="utf-8", errors="strict") as fh:
            src = fh.read()
        if path.endswith("wifi_tcp_server.c"):
            parts.append(decls_text(src))
            parts.append(wm_decls_text())
        for sig in sigs:
            body = _extract(src, sig)
            if body is None:
                raise Refused("no definition of %s in %s" % (sig, path))
            parts.append(body)
    return "\n\n".join(parts)


def render(body):
    with open(SCAFFOLD, "r", encoding="utf-8") as fh:
        text = fh.read()
    ph = "/*@@FUNCS@@*/"
    if text.count(ph) != 1:
        raise Refused("scaffold placeholder not found exactly once")
    return text.replace(ph, body)


def compile_run(text, workdir, tag):
    src = os.path.join(workdir, "t1073i_%s.c" % tag)
    exe = os.path.join(workdir, "t1073i_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cc = os.environ.get("CC", "gcc")
    cmd = [cc, "-std=c11", "-O0", "-g", "-Werror=unused-function",
           "-I", HERE, "-o", exe, src]
    if tag != "base":
        cmd.insert(1, "-w")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=30)
    return rp.returncode, rp.stdout, exe


# ---- #1428 r4 structural pin (coordinator note 5) --------------------------
# recv() on the SCPI TCP client socket must run ONLY on the WINC task: in the
# accept handler (SocketEventCallback) and in wifi_tcp_server_ServiceRearm,
# which only the WINC task loop calls. A recv() reintroduced anywhere else --
# ProcessReceivedBuff on WifiTask, the #1428 r1 race -- is a THIRD caller and
# fails here. The pin locates each call's enclosing FUNCTION BODY in
# comment- and string-stripped source, so a comment or a string cannot
# satisfy or break it, and it compares the exact multiset, so a removed
# caller fails too. iperf2's two calls are on iperf's own data socket.
# #1418: SocketEventCallback has TWO -- the accept-path arm and the RECV
# handler's one re-arm after an adopted client's skipped first CONN_ABORTED.
# Both are in the WINC-task callback, so the invariant is unchanged.
WINC_DRIVER = os.path.join("config", "default", "driver", "winc")
EXCLUDED_DIRS = (WINC_DRIVER, "third_party", "libraries")
EXPECTED_CALLERS = {
    "recv": {
        ("wifi_manager.c", "SocketEventCallback"): 2,
        ("wifi_tcp_server.c", "wifi_tcp_server_ServiceRearm"): 1,
        ("iperf2.c", "HandleTcpRecv"): 1,
        ("iperf2.c", "Iperf2_HandleSocketEvent"): 1,
    },
    "wifi_tcp_server_ServiceRearm": {
        ("tasks.c", "lWDRV_WINC_Tasks"): 1,
    },
    "wifi_tcp_server_RearmPending": {
        ("tasks.c", "WincIdleGate_ComputeDelay"): 1,
    },
}
_KEYWORDS = {"if", "for", "while", "switch", "return", "sizeof", "do"}


def strip_c(text):
    """`text` with comments, string and char literals and preprocessor lines
    blanked (newlines kept), so only code remains."""
    out, i, n = [], 0, len(text)
    at_line_start = True
    while i < n:
        c = text[i]
        if at_line_start and c == "#":
            while i < n:                      # the directive, with continuations
                if text[i] == "\\" and i + 1 < n and text[i + 1] == "\n":
                    out.append("\n"); i += 2; continue
                if text[i] == "\n":
                    break
                i += 1
            continue
        if text.startswith("//", i):
            while i < n and text[i] != "\n":
                i += 1
            continue
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * text.count("\n", i, j))
            i = j
            continue
        if c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(" ")
            i = j + 1
            continue
        out.append(c)
        if c == "\n":
            at_line_start = True
        elif not c.isspace():
            at_line_start = False
        i += 1
    return "".join(out)


def call_sites(code, name):
    """[(enclosing function, offset)] for every `name(` inside a function
    body of stripped `code`. An occurrence at file scope is a definition or a
    prototype, not a call, and is not reported."""
    import re
    sites, depth, fn, header_start = [], 0, None, 0
    call = re.compile(r"\b%s\s*\(" % re.escape(name))
    calls = {m.start() for m in call.finditer(code)}
    for i, c in enumerate(code):
        if i in calls and depth > 0:
            sites.append((fn, i))
        if c == "{":
            if depth == 0:
                fn = None
                for m in re.finditer(r"\b([A-Za-z_]\w*)\s*\(", code[header_start:i]):
                    if m.group(1) not in _KEYWORDS:
                        fn = m.group(1)
                        break
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                header_start = i + 1
        elif c == ";" and depth == 0:
            header_start = i + 1
    return sites


def pin_callers(root=SRC, expected=EXPECTED_CALLERS):
    """Problems (empty = pinned) for every name in `expected`."""
    found = {name: {} for name in expected}
    for dirpath, dirs, files in os.walk(root):
        rel = os.path.relpath(dirpath, root)
        if any(rel == d or rel.startswith(d + os.sep) for d in EXCLUDED_DIRS):
            dirs[:] = []
            continue
        for f in files:
            if not f.endswith(".c"):
                continue
            with open(os.path.join(dirpath, f), encoding="utf-8",
                      errors="replace") as fh:
                code = strip_c(fh.read())
            for name in expected:
                for fn, _ in call_sites(code, name):
                    key = (f, fn)
                    found[name][key] = found[name].get(key, 0) + 1
    problems = []
    for name, want in expected.items():
        if found[name] != want:
            problems.append("%s() callers: got %s, want %s" % (
                name, sorted(found[name].items(), key=str),
                sorted(want.items(), key=str)))
    return problems


def pin_self_test():
    """The pin is proved on synthetic trees before it is trusted: it must
    pass the expected shape and fail each wrong one."""
    good = ("void SocketEventCallback(int s) { if (s) { recv(s, 0, 0, 0); } }\n"
            "/* recv( in a comment */ static const char *k = \"recv(\";\n"
            "void wifi_tcp_server_ServiceRearm(void) {\n  int16_t rc = recv(1,\n 0, 0, 0);\n}\n"
            "bool wifi_tcp_server_ProcessReceivedBuff() { wifi_tcp_server_RequestRearm(1); }\n")
    want = {"recv": {("a.c", "SocketEventCallback"): 1,
                     ("a.c", "wifi_tcp_server_ServiceRearm"): 1}}
    cases = (
        ("expected shape", good, True),
        ("a third caller", good + "void Other(void) { recv(1, 0, 0, 0); }\n", False),
        ("recv back in ProcessReceivedBuff",
         good.replace("wifi_tcp_server_RequestRearm(1);", "recv(1, 0, 0, 0);"), False),
        ("the service's call removed",
         good.replace("int16_t rc = recv(1,\n 0, 0, 0);", "int16_t rc = 0;"), False),
    )
    bad = []
    with tempfile.TemporaryDirectory(prefix="pin1428_") as d:
        for label, text, ok in cases:
            with open(os.path.join(d, "a.c"), "w", encoding="utf-8") as fh:
                fh.write(text)
            if (not pin_callers(d, want)) != ok:
                bad.append(label)
    return bad


# ---- #1428 r5: the READY state's pend is finite ---------------------------
# A request posts nothing to the driver, so the WINC task must return from
# WDRV_WINC_Tasks on its own (r4 audit: it blocked forever). Pinned in the
# vendored driver, comment-stripped: the READY case pends on the named
# constant inside its OSAL_RESULT_TRUE branch, never OSAL_WAIT_FOREVER, and
# the constant is a real bound.
WDRV_WINC_C = os.path.join(SRC, "config", "default", "driver", "winc",
                           "wdrv_winc.c")
READY_PEND_MAX_MS = 20


def pin_ready_pend(text):
    """Problems with the READY-state pend in `text` (wdrv_winc.c)."""
    code = strip_c(text)
    # The file has more than one READY case (WDRV_WINC_Status too); the one
    # pinned is the one that pends on the driver's event semaphore.
    spans = [m.group(1) for m in re.finditer(
        r"case\s+SYS_STATUS_READY\s*:(.*?)case\s+SYS_STATUS_ERROR\s*:", code, re.S)
        if "drvEventSemaphore" in m.group(1)]
    if len(spans) != 1:
        return ["expected one SYS_STATUS_READY case that pends on "
                "drvEventSemaphore, found %d" % len(spans)]
    ready, problems = spans[0], []
    if "OSAL_WAIT_FOREVER" in ready:
        problems.append("the READY case still pends OSAL_WAIT_FOREVER")
    pend = re.search(r"if\s*\(\s*OSAL_RESULT_TRUE\s*==\s*OSAL_SEM_Pend\s*\("
                     r"\s*&pDcpt->pCtrl->drvEventSemaphore\s*,\s*"
                     r"DAQIFI_WINC_READY_PEND_MS\s*\)\s*\)\s*\{", ready)
    if not pend:
        problems.append("the READY case does not branch on a pend of "
                        "DAQIFI_WINC_READY_PEND_MS")
    else:
        # A timeout now happens every DAQIFI_WINC_READY_PEND_MS, so nothing
        # may run on it: after the branch's body only `break;` may follow
        # (no else, no log, no counter).
        depth, i = 1, pend.end()
        while depth and i < len(ready):
            depth += {"{": 1, "}": -1}.get(ready[i], 0)
            i += 1
        if not re.fullmatch(r"\s*break\s*;\s*\}?\s*", ready[i:]):
            problems.append("code runs on a timed-out READY pend: %r"
                            % ready[i:].strip()[:60])
    # strip_c drops preprocessor lines; read the define with comments removed.
    nocom = re.sub(r"/\*.*?\*/|//[^\n]*", " ", text, flags=re.S)
    d = re.findall(r"^\s*#define\s+DAQIFI_WINC_READY_PEND_MS\s+(\d+)U?\b",
                   nocom, re.M)
    if len(d) != 1 or not 1 <= int(d[0]) <= READY_PEND_MAX_MS:
        problems.append("DAQIFI_WINC_READY_PEND_MS is not defined once, "
                        "within 1..%d ms: %r" % (READY_PEND_MAX_MS, d))
    return problems


def ready_pend_self_test():
    good = ("#define DAQIFI_WINC_READY_PEND_MS   10U\n"
            "switch (s) { case SYS_STATUS_READY: {\n"
            "/* OSAL_WAIT_FOREVER only in a comment */\n"
            "if (OSAL_RESULT_TRUE == OSAL_SEM_Pend(&pDcpt->pCtrl->drvEventSemaphore,"
            " DAQIFI_WINC_READY_PEND_MS)) { h(); } break; }\n"
            "case SYS_STATUS_ERROR: { break; } }\n")
    cases = (
        ("expected shape", good, True),
        ("back to WAIT_FOREVER",
         good.replace(" DAQIFI_WINC_READY_PEND_MS))", " OSAL_WAIT_FOREVER))"), False),
        ("timeout too long", good.replace("10U", "500U"), False),
        ("an else that runs on every timeout",
         good.replace("{ h(); } break;", "{ h(); } else { log(); } break;"), False),
        ("result not branched on",
         good.replace("if (OSAL_RESULT_TRUE == OSAL_SEM_Pend",
                      "(void)OSAL_SEM_Pend").replace(")) { h(); }", "); h();"), False),
    )
    return [label for label, text, ok in cases if (not pin_ready_pend(text)) != ok]


# ---- #1428 r4: the idle gate must not pace a pending re-arm -----------------
# The REAL WincIdleGate_ComputeDelay from tasks.c, against stubs: READY,
# streaming on USB, no client -- the one state the gate paces at 50 ms --
# must return 0 while a re-arm request waits.
TASKS_C = os.path.join(SRC, "config", "default", "tasks.c")
GATE_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef enum { SYS_STATUS_ERROR = -1, SYS_STATUS_UNINITIALIZED = 0,
               SYS_STATUS_BUSY = 1, SYS_STATUS_READY = 2 } SYS_STATUS;
static bool gStreamNonWifi, gClient, gPending;
static bool Streaming_IsActiveOnNonWifiInterface(void) { return gStreamNonWifi; }
static bool wifi_tcp_server_HasActiveClient(void) { return gClient; }
static bool wifi_tcp_server_RearmPending(void) { return gPending; }
@@GATE@@
int main(void) {
    int bad = 0;
    gStreamNonWifi = true; gClient = false; gPending = false;
    if (WincIdleGate_ComputeDelay(SYS_STATUS_READY) != 50U) { puts("paced state not 50"); bad = 1; }
    gPending = true;
    if (WincIdleGate_ComputeDelay(SYS_STATUS_READY) != 0U) { puts("pending re-arm paced"); bad = 1; }
    gPending = false; gClient = true;
    if (WincIdleGate_ComputeDelay(SYS_STATUS_READY) != 0U) { puts("client paced"); bad = 1; }
    return bad;
}
"""
GATE_MUTANT = ("    if (wifi_tcp_server_RearmPending()) {\n"
               "        return 0U;\n"
               "    }\n", "")


def gate_run(workdir, mutate):
    with open(TASKS_C, encoding="utf-8") as fh:
        body = _extract(fh.read(), "uint32_t WincIdleGate_ComputeDelay(")
    if body is None or body.count(GATE_MUTANT[0]) != 1:
        raise Refused("WincIdleGate_ComputeDelay: definition or the re-arm "
                      "branch not found exactly once")
    if mutate:
        body = body.replace(*GATE_MUTANT)
    src = os.path.join(workdir, "gate%d.c" % mutate)
    exe = os.path.join(workdir, "gate%d" % mutate)
    with open(src, "w", encoding="utf-8") as fh:
        fh.write(GATE_HARNESS.replace("@@GATE@@", body))
    cp = subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", "-w", "-o",
                         exe, src], capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("gate harness compile failed:\n%s" % cp.stderr[-2000:])
    return subprocess.run([exe], capture_output=True, text=True,
                          timeout=10).returncode


def main(argv):
    with tempfile.TemporaryDirectory(prefix="gate1428_") as wd:
        if gate_run(wd, False) != 0:
            print("IDLE GATE FAILED: a pending re-arm is paced, or the gate's "
                  "other tiers changed")
            return 1
        if gate_run(wd, True) == 0:
            print("IDLE GATE mutant (re-arm branch removed) SURVIVED")
            return 1
    print("idle gate: a pending re-arm is never paced (mutant killed)")
    bad = pin_self_test()
    if bad:
        raise Refused("recv() caller pin failed its own self-test: %s" % bad)
    problems = pin_callers()
    if problems:
        print("PIN FAILED (#1428 r4: recv() on the client socket runs only "
              "on the WINC task):")
        for p in problems:
            print("  " + p)
        return 1
    print("pin: recv()/ServiceRearm callers as expected (self-test 4/4)")
    bad = ready_pend_self_test()
    if bad:
        raise Refused("READY-pend pin failed its own self-test: %s" % bad)
    with open(WDRV_WINC_C, encoding="utf-8", errors="replace") as fh:
        problems = pin_ready_pend(fh.read())
    if problems:
        print("PIN FAILED (#1428 r5: the WINC task returns to service a "
              "re-arm):")
        for p in problems:
            print("  " + p)
        return 1
    print("pin: the READY pend is finite, nothing runs on its timeout (self-test 5/5)")
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    body = funcs_text()
    with tempfile.TemporaryDirectory(prefix="t1073i_") as wd:
        rc, out, base_exe = compile_run(render(body), wd, "base")
        sys.stdout.write(out if rc != 0 else "")
        print("baseline: %s" % (out.strip().splitlines() or ["(no output)"])[-1])
        if rc != 0:
            print("BASELINE FAILED")
            return 1
        survived = []
        for name, old, new, case in MUTANTS:
            if body.count(old) != 1:
                raise Refused("mutant %s: text found %d times, need 1" %
                              (name, body.count(old)))
            rc, out, _ = compile_run(render(body.replace(old, new)), wd, "m")
            killed = rc != 0 and ("[FAIL] %s" % case) in out
            print("  mutant %-40s -> %s%s" % (
                name, "killed" if killed else "SURVIVED",
                " (%s)" % case if killed else ""))
            if not killed:
                survived.append(name)
        if survived:
            print("SURVIVING MUTANTS: %s" % survived)
            return 1
        if out_exe:
            stage = out_exe + ".tmp%d" % os.getpid()
            try:
                shutil.copyfile(base_exe, stage)
                shutil.copymode(base_exe, stage)
                os.replace(stage, out_exe)
            finally:
                if os.path.lexists(stage):
                    os.remove(stage)
    print("OK: %d mutants, all killed" % len(MUTANTS))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
