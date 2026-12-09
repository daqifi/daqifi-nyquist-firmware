#!/usr/bin/env python3
"""fw#1073 (PR #1406): run the REAL text of the four guards against host
stand-ins, then each MUTANT of that text, and require the NAMED case to go red.

Extracts, verbatim and by balanced braces (`hash_function.extract`, the rule the
#1160/#1265 tests use), from wifi_tcp_server.c: ContextIsTcp, ConnIsCurrent, PublishAccepted,
GetIssuerGeneration, DrainPendingBufferReset, WriteBufferChecked, WriteBuffer,
WriteBufferFor, ExecWrite, SCPI_TCP_Write, microrl_echo and ProcessReceivedBuff;
from SCPIInterface.c: SCPI_IssuerGone and SCPI_DispatchEnter; from
app_freertos.c: the SD reply writers and sd_card_manager_DataReadyCB. They are
spliced into `test_1073_tcp_issuer.scaffold.c`.

Why on the host: on the device the guards mask each other (the dispatch
refusal stops a closed client's later commands, so neither the backlog drop nor
the write gate can be shown alone), and the refusal's own bench row loses most
of its sessions to an unrelated WINC effect. See the scaffold's header.

  python3 check_1073_tcp_issuer.py              # baseline + mutants
  python3 check_1073_tcp_issuer.py --out BIN    # also publish the binary

Exit 0 = baseline green and every mutant killed; 1 = red baseline or survivor;
2 = could not build or apply something (never a pass).
"""
import os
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
      "bool wifi_tcp_server_ProcessReceivedBuff(")),
    (os.path.join(FW, "SCPI", "SCPIInterface.c"),
     ("static bool SCPI_IssuerGone(",
      "scpi_bool_t SCPI_DispatchEnter(")),
    (os.path.join(SRC, "app_freertos.c"),
     ("static size_t sd_reply_write_usb(",
      "static size_t sd_reply_write_tcp(",
      "size_t sd_card_manager_DataReadyCB(")),
)
SCAFFOLD = os.path.join(HERE, "test_1073_tcp_issuer.scaffold.c")

# (name, old text, new text, case that must go red). Each `old` must occur
# exactly once in the extracted text.
MUTANTS = (
    ("a_backlog_fed_after_close",
     "        if (!wifi_tcp_server_ConnIsCurrent(generation)) {\n"
     "            break;\n"
     "        }\n",
     "",
     "the_rest_of_a_chunk_is_not_fed_once_its_client_is_closed"),
    ("a_recv_not_rearmed_before_the_chunk",
     "        int16_t rc = recv(",
     "        int16_t rc = SOCK_ERR_NO_ERROR; (void) recv; if (0) recv(",
     "a_whole_chunk_is_fed_while_its_client_stays"),
    ("b_exec_write_ungated",
     "    return wifi_tcp_server_WriteBufferFor(gExecGeneration, data, len);",
     "    return wifi_tcp_server_WriteBuffer(data, len);",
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
    ("c_full_reset_at_a_clean_boundary",
     "        if (partial) {",
     "        if (1) {",
     "a_clean_line_boundary_still_forgets_the_closed_clients_history"),
    ("refusal_removed",
     "    if (SCPI_IssuerGone(context)) {\n"
     "        context->cmd_error = TRUE;\n"
     "        return FALSE;\n"
     "    }\n",
     "    (void) SCPI_IssuerGone(context);\n",
     "a_tcp_command_whose_issuer_is_gone_is_refused_silently"),
    ("refusal_pushes_an_error",
     "        context->cmd_error = TRUE;\n        return FALSE;",
     "        context->cmd_error = TRUE;\n"
     "        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);\n"
     "        return FALSE;",
     "a_tcp_command_whose_issuer_is_gone_is_refused_silently"),
    ("refusal_without_cmd_error",
     "        context->cmd_error = TRUE;\n        return FALSE;",
     "        return FALSE;",
     "a_tcp_command_whose_issuer_is_gone_is_refused_silently"),
    ("refusal_applies_to_usb_too",
     "    return wifi_tcp_server_ContextIsTcp(context) &&\n"
     "           !wifi_tcp_server_ConnIsCurrent(",
     "    return (void) wifi_tcp_server_ContextIsTcp, !wifi_tcp_server_ConnIsCurrent(",
     "a_usb_command_is_never_refused_for_the_tcp_issuer"),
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
    ("sd_reply_unbound",
     "    return wifi_tcp_server_WriteBufferFor(generation, data, len);",
     "    return wifi_tcp_server_WriteBuffer(data, len);",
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
    ("refusal_ignores_the_issuer",
     "!wifi_tcp_server_ConnIsCurrent(wifi_tcp_server_GetIssuerGeneration());",
     "false;",
     "a_tcp_command_whose_issuer_is_gone_is_refused_silently"),
)


class Refused(Exception):
    pass


# Three of the extracted functions are callbacks, also named WITHOUT a call:
# ExecWrite is handed to SCPI_WriteWithRetry, SCPI_TCP_Write sits in the libscpi
# interface table, microrl_echo is registered by ConsoleInit. hash_function's
# #976 accounting refuses such an occurrence (it guards digests against a
# hidden second copy). Each is tolerated here only when it is the ONE
# unaccounted occurrence AND its exact text appears exactly once in the source;
# `one_definition` still refuses a second definition, and any other
# unaccounted occurrence still refuses.
KNOWN_REFERENCES = {
    "ExecWrite": "SCPI_WriteWithRetry(ExecWrite, data, len)",
    "SCPI_TCP_Write": ".write = SCPI_TCP_Write,",
    "microrl_echo": "microrl_init(&gpServerData->client.console, microrl_echo);",
}


def _extract(src, sig):
    name = hf.signature_name(sig)
    try:
        return hf.extract(src, sig)
    except hf.UnaccountedOccurrence as exc:
        ref = KNOWN_REFERENCES.get(name)
        if not ref or len(exc.problems) != 1 or src.count(ref) != 1:
            raise
    real = hf.require_accounted
    hf.require_accounted = lambda text, n: None
    try:
        return hf.extract(src, sig)
    finally:
        hf.require_accounted = real


def funcs_text():
    parts = []
    for path, sigs in SOURCES:
        with open(path, "r", encoding="utf-8", errors="strict") as fh:
            src = fh.read()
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


def main(argv):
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
