#!/usr/bin/env python3
"""fw#1410: run the REAL text of the accept admission decision against host
stand-ins, then each MUTANT of that text, and require the NAMED case to go red.

Extracts, verbatim and by balanced braces (`hash_function.extract`), from
wifi_tcp_server.c: wifi_tcp_server_PublishAccepted, wifi_tcp_server_CloseClientSocket
and wifi_tcp_server_AdmitAccepted, and splices them into
`test_1410_same_number_accept.scaffold.c`. It also pins, by text, that the
SOCKET_MSG_ACCEPT handler in wifi_manager.c routes every accept through
AdmitAccepted and keeps no refusal of its own. #1790: an adoption with a
receive pending at the accept is closed there, and an adopted client whose
first reply is data while the #1418 skip is armed is closed with that data
dropped (wifi_tcp_server_TakeAdoptedLeftoverData; the receive handler's call
order is pinned by text).

The driver half of the fix (socket.c clears bIsRecvPending on accept) is
driven through the real socket.c by test_1410_accept_recv_pending.c.

  python3 check_1410_same_number_accept.py              # baseline + mutants
  python3 check_1410_same_number_accept.py --out BIN    # also publish the binary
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

SRC = os.path.join(HERE, "..", "..", "firmware", "src", "services", "wifi_services")
SERVER = os.path.join(SRC, "wifi_tcp_server.c")
MANAGER = os.path.join(SRC, "wifi_manager.c")
SIGS = ("void wifi_tcp_server_PublishAccepted(",
        "void wifi_tcp_server_CloseClientSocket(",
        "bool wifi_tcp_server_AdmitAccepted(",
        "bool wifi_tcp_server_TakeAdoptedLatchedAbort(",   # #1418
        "void wifi_tcp_server_NoteRecvData(",              # #1418
        "bool wifi_tcp_server_TakeAdoptedLeftoverData(",   # #1790
        "void wifi_tcp_server_ClientGone(")                # #1407
SCAFFOLD = os.path.join(HERE, "test_1410_same_number_accept.scaffold.c")

# The SOCKET_MSG_ACCEPT case of wifi_manager.c's socket callback, run for real
# (accept_case in the scaffold), and its mutants: a receive arm that fails
# must close the client, and one that succeeds must not.
ACCEPT_LABEL = "        case SOCKET_MSG_ACCEPT:\n"
ACCEPT_CHECK = ("                if (recv(gStateMachineContext.pTcpServerContext->client.clientSocket, "
                "gStateMachineContext.pTcpServerContext->client.readBuffer, WIFI_RBUFFER_SIZE, 0) "
                "!= SOCK_ERR_NO_ERROR) {\n")
ACCEPT_MUTANTS = (
    ("accept_arm_unchecked",
     ACCEPT_CHECK,
     "                recv(gStateMachineContext.pTcpServerContext->client.clientSocket, "
     "gStateMachineContext.pTcpServerContext->client.readBuffer, WIFI_RBUFFER_SIZE, 0);\n"
     "                if (0) {\n",
     "an_accept_whose_receive_arm_fails_closes_the_client"),
    ("accept_arm_closes_on_success",
     ACCEPT_CHECK,
     ACCEPT_CHECK.replace("!= SOCK_ERR_NO_ERROR", "== SOCK_ERR_NO_ERROR"),
     "an_accept_whose_receive_arm_succeeds_keeps_the_client"),
)

DECIDE = "    adopt = (held >= 0 && held == sock);\n"
# #1428 (a): the adoption takes and zeroes the received-byte count inside the
# same section; TAKE is those two lines, kept as one constant so the SECTION
# text and the mutants below cannot drift apart.
TAKE = ("        discarded = gpServerData->client.readBufferLength;\n"
        "        gpServerData->client.readBufferLength = 0;\n")
SECTION_END = ("    }\n"
               "    taskEXIT_CRITICAL();\n")
# #1428 r9 audit: the adoption is counted inside the same section, so a
# STATS:CLEar on the higher-priority SCPI task cannot be undone by it.
COUNT = "        gpServerData->acceptAdopted++;\n"
# #1790 (ii): inside the same section, a receive pending at the accept marks
# the adoption for a close and counts it.
PENDING_DECIDE = "        closeAdopted = (socketDaqifiRecvPendingAtAccept(sock) != 0U);\n"
PENDING_COUNT = ("        if (closeAdopted) {\n"
                 "            gpServerData->clientForceClosed++;   // STATS:CLEar zeroes it from SCPI\n"
                 "        }\n")
PENDING_NOTE = (
    "        // #1790: a receive was outstanding at the module for the old\n"
    "        // connection. The module answers it with an old event that the driver\n"
    "        // drops on the session check, and the host cannot tell which event it\n"
    "        // was. If it was not the old end, that end arrives later, unskipped,\n"
    "        // and every later client is one connection behind (E: RC2, a pending\n"
    "        // reply of the old client's data, then -12). Close the new connection\n"
    "        // at the accept; the client reconnects onto an empty slot.\n")
PENDING = PENDING_NOTE + PENDING_DECIDE + PENDING_COUNT
SECTION = TAKE + COUNT + PENDING + SECTION_END
# #1790 (ii): the close at the accept.
PENDING_CLOSE = ("            gLatchedAbortExpected = false;\n"
                 "            int8_t rc = shutdown(sock);\n"
                 "            if (rc != SOCK_ERR_NO_ERROR) {\n")
PENDING_RETURN = ("                      (int) sock, (int) rc);\n"
                  "            }\n"
                  "            return false;\n")
# #1790 (i): TakeAdoptedLeftoverData.
LEFT_TAKE = "    take = gLatchedAbortExpected && (sock == gpServerData->client.clientSocket);\n"
LEFT_DISARM = "    gLatchedAbortExpected = false;\n    if (take) {\n        gpServerData->clientForceClosed++;"
LEFT_COUNT = ("    if (take) {\n"
              "        gpServerData->clientForceClosed++;   // STATS:CLEar zeroes it from SCPI\n"
              "    }\n"
              "    taskEXIT_CRITICAL();\n")
LEFT_CLOSE = "        wifi_tcp_server_CloseClientSocket();\n    }\n    return take;\n"
# Anchors shared with the #1790 (ii) close, made unique by their indentation.
REFUSE_CLOSE = ("        gpServerData->acceptRefused++;  // #560 Opt 0: climbing = PATH-2 zombie churn\n"
                "        int8_t rc = shutdown(sock);")
REFUSE_RETURN = "                  (int) sock, (int) rc);\n        }\n        return false;"
RESET = ("              (int) sock, (unsigned) discarded);\n"
         "        wifi_tcp_server_CloseClientSocket();\n")
# #1734: a close whose request fails is reported, and the slot still freed.
CLOSE_RC = ("        const int8_t rc = shutdown(sock);\n"
            "        gpServerData->client.clientSocket = -1;\n")
MUTANTS = (
    ("close_failure_unreported",
     CLOSE_RC + "        if (rc != SOCK_ERR_NO_ERROR) {\n",
     CLOSE_RC + "        if (0) {\n",
     "an_accept_whose_arm_and_close_both_fail_reports_it_and_frees_the_slot"),
    ("close_failure_keeps_the_slot",
     CLOSE_RC,
     "        const int8_t rc = shutdown(sock);\n"
     "        if (rc == SOCK_ERR_NO_ERROR) gpServerData->client.clientSocket = -1;\n",
     "an_accept_whose_arm_and_close_both_fail_reports_it_and_frees_the_slot"),
    ("same_number_refused_as_before",
     DECIDE, "    adopt = 0;\n",
     "a_same_number_accept_adopts_the_new_connection_without_shutdown"),
    ("adopt_shuts_down_the_reused_number",
     "        gpServerData->client.clientSocket = -1;\n" + TAKE, TAKE,
     "a_same_number_accept_adopts_the_new_connection_without_shutdown"),
    ("adopt_keeps_the_old_buffers",
     RESET, "              (int) sock, (unsigned) discarded);\n",
     "a_same_number_accept_resets_the_old_clients_buffers"),
    ("adopt_counted_as_a_refusal",
     RESET, RESET + "        gpServerData->acceptRefused++;\n",
     "a_same_number_accept_adopts_the_new_connection_without_shutdown"),
    ("adopt_skips_the_publish",
     "    wifi_tcp_server_PublishAccepted(sock);\n    return true;",
     "    gpServerData->client.clientSocket = sock;\n    return true;",
     "a_same_number_accept_adopts_the_new_connection_without_shutdown"),
    ("refusal_shuts_down_the_held_client",
     REFUSE_CLOSE,
     REFUSE_CLOSE.replace("shutdown(sock)", "shutdown(held)"),
     "a_different_number_accept_is_refused_as_before"),
    # #1428: WifiAcceptAdopted counts adoptions, and only adoptions.
    ("adopt_not_counted",
     COUNT,
     "",
     "a_same_number_accept_adopts_the_new_connection_without_shutdown"),
    ("refusal_counted_as_adoption",
     "        gpServerData->acceptRefused++;",
     "        gpServerData->acceptRefused++; gpServerData->acceptAdopted++;",
     "a_different_number_accept_is_refused_as_before"),
    ("empty_slot_counted_as_adoption",
     "    wifi_tcp_server_PublishAccepted(sock);\n    return true;",
     "    gpServerData->acceptAdopted += (held < 0);\n"
     "    wifi_tcp_server_PublishAccepted(sock);\n    return true;",
     "an_accept_into_an_empty_slot_is_published"),
    ("refusal_not_counted",
     "        gpServerData->acceptRefused++;",
     "",
     "a_different_number_accept_is_refused_as_before"),
    ("refusal_reports_admitted",
     REFUSE_RETURN,
     REFUSE_RETURN.replace("return false;", "return true;"),
     "a_different_number_accept_is_refused_as_before"),
    ("different_number_adopted_too",
     DECIDE, "    adopt = (held >= 0);\n",
     "a_different_number_accept_is_refused_as_before"),
    ("empty_slot_refused",
     "    } else if (held >= 0) {",
     "    } else if (1) {",
     "an_accept_into_an_empty_slot_is_published"),
    # #1428 r2 audit: the read, the decision and the clear are one critical
    # section, so the idle watchdog cannot close the reused number between
    # them and leave the adoption to republish it.
    ("no_critical_section",
     "    taskENTER_CRITICAL();\n    held = gpServerData",
     "    held = gpServerData",
     "a_watchdog_close_after_the_read_never_leaves_a_dead_number_published"),
    ("clear_outside_the_section",
     "        gpServerData->client.clientSocket = -1;\n" + SECTION,
     TAKE + COUNT + PENDING + SECTION_END +
     "    if (adopt) {\n"
     "        gpServerData->client.clientSocket = -1;\n"
     "    }\n",
     "a_watchdog_close_after_the_read_never_leaves_a_dead_number_published"),
    # #1428 (a): the adopt LOG_I reports exactly the received bytes the
    # adoption discarded -- never ones WifiTask's drain consumed as well.
    ("discard_count_not_logged",
     "(int) sock, (unsigned) discarded);",
     "(int) sock, (unsigned) 0);",
     "an_adoption_logs_how_many_received_bytes_it_discarded"),
    ("discard_count_taken_after_the_section",
     SECTION,
     COUNT + PENDING + SECTION_END + "    discarded = gpServerData->client.readBufferLength;\n",
     "a_drain_preempting_the_adoption_never_counts_a_byte_twice"),
    ("discard_count_not_zeroed_in_the_section",
     SECTION,
     "        discarded = gpServerData->client.readBufferLength;\n" + COUNT + PENDING + SECTION_END,
     "a_drain_preempting_the_adoption_never_counts_a_byte_twice"),
    ("adoption_counted_outside_the_section",
     SECTION,
     TAKE + PENDING + SECTION_END + "    if (adopt) gpServerData->acceptAdopted++;\n",
     "an_adoption_is_counted_inside_the_critical_section"),
    # #1418: the latched-abort skip's arming and its one chance.
    ("skip_armed_on_a_fresh_accept_too",
     "    gLatchedAbortExpected = adopt && (socketDaqifiRecvPendingAtAccept(sock) == 0U);",
     "    gLatchedAbortExpected = (socketDaqifiRecvPendingAtAccept(sock) == 0U);",
     "an_accept_into_an_empty_slot_inherits_nothing"),
    # #1790 (ii): an adoption with a receive pending at the accept is closed
    # there, counted, and never published.
    ("pending_adoption_kept",
     PENDING_DECIDE, "        closeAdopted = false;\n",
     "an_adoption_with_a_receive_pending_is_closed_at_the_accept"),
    ("pending_adoption_closed_on_no_pending_too",
     PENDING_DECIDE, PENDING_DECIDE.replace("!= 0U", "!= 2U"),
     "an_adoption_with_no_receive_pending_is_kept"),
    ("pending_close_publishes_the_number",
     PENDING_RETURN, PENDING_RETURN.replace("            return false;\n", ""),
     "an_adoption_with_a_receive_pending_is_closed_at_the_accept"),
    ("pending_close_not_shut_down",
     PENDING_CLOSE, PENDING_CLOSE.replace("shutdown(sock)", "SOCK_ERR_NO_ERROR"),
     "an_adoption_with_a_receive_pending_is_closed_at_the_accept"),
    ("pending_close_failure_unreported",
     PENDING_CLOSE, PENDING_CLOSE.replace("if (rc != SOCK_ERR_NO_ERROR) {", "if (0) {"),
     "a_pending_adoption_whose_close_fails_reports_it"),
    ("pending_close_not_counted",
     PENDING_COUNT, "",
     "an_adoption_with_a_receive_pending_is_closed_at_the_accept"),
    ("pending_close_counted_outside_the_section",
     PENDING + SECTION_END,
     PENDING_DECIDE + SECTION_END +
     "    if (closeAdopted) {\n        gpServerData->clientForceClosed++;\n    }\n",
     "a_close_at_the_accept_is_counted_inside_the_critical_section"),
    # #1790 (i): data first while the #1418 skip is armed is the old client's.
    ("leftover_never_taken",
     LEFT_TAKE, "    take = false;\n",
     "data_first_on_an_armed_adoption_is_dropped_and_the_client_closed"),
    ("leftover_taken_for_any_socket",
     LEFT_TAKE, LEFT_TAKE.replace("(sock == gpServerData->client.clientSocket)", "(sock >= 0)"),
     "leftover_data_is_only_taken_for_the_held_number"),
    ("leftover_check_keeps_the_chance",
     LEFT_DISARM, LEFT_DISARM.replace("    gLatchedAbortExpected = false;\n", "", 1),
     "the_leftover_check_uses_the_one_chance"),
    ("leftover_not_counted",
     LEFT_COUNT, "    taskEXIT_CRITICAL();\n",
     "data_first_on_an_armed_adoption_is_dropped_and_the_client_closed"),
    ("leftover_counted_outside_the_section",
     LEFT_COUNT, "    taskEXIT_CRITICAL();\n    if (take) {\n        gpServerData->clientForceClosed++;\n    }\n",
     "a_leftover_close_is_counted_inside_the_critical_section"),
    ("leftover_not_closed",
     LEFT_CLOSE, "    }\n    return take;\n",
     "data_first_on_an_armed_adoption_is_dropped_and_the_client_closed"),
    ("skip_any_error_status",
     "(status == SOCK_ERR_CONN_ABORTED) &&",
     "(status <= 0) &&",
     "only_conn_aborted_is_skipped_and_any_other_reply_disarms"),
    ("skip_not_disarmed_after_a_chance",
     "    gLatchedAbortExpected = false;   // one chance only, taken or not\n",
     "    if (take) gLatchedAbortExpected = false;\n",
     "only_conn_aborted_is_skipped_and_any_other_reply_disarms"),
    ("skip_for_any_socket",
     "           (sock == gpServerData->client.clientSocket);",
     "           (sock >= 0);",
     "the_skip_is_only_for_the_held_number"),
    ("data_does_not_disarm",
     "    gLatchedAbortExpected = false;   // aligned store: atomic",
     "    (void) 0;",
     "data_first_disarms_the_skip"),
    ("skip_counted_outside_the_section",
     "    if (take) {\n        gpServerData->adoptLatchedAbortSkips++;   // STATS:CLEar zeroes it from SCPI\n    }\n    taskEXIT_CRITICAL();\n",
     "    taskEXIT_CRITICAL();\n    if (take) {\n        gpServerData->adoptLatchedAbortSkips++;\n    }\n",
     "the_skip_is_counted_inside_the_critical_section"),
    # #1407: a client the module reported as ended gets no close.
    ("gone_client_closed_as_before",
     "        gpServerData->client.clientSocket = -1;\n    }\n    taskEXIT_CRITICAL();\n    if (held) {",
     "    }\n    taskEXIT_CRITICAL();\n    if (held) {",
     "a_client_the_module_reported_gone_frees_the_slot_with_no_close"),
    ("gone_client_driver_entry_kept",
     "        socketDaqifiForget(sock);\n", "",
     "a_client_the_module_reported_gone_frees_the_slot_with_no_close"),
    ("gone_client_keeps_its_buffers",
     "    // Resets the buffers; sends a close only if another number is held.\n"
     "    wifi_tcp_server_CloseClientSocket();\n", "",
     "a_client_the_module_reported_gone_frees_the_slot_with_no_close"),
    ("gone_report_for_any_number",
     "    held = (sock >= 0) && (gpServerData->client.clientSocket == sock);",
     "    held = (gpServerData->client.clientSocket >= 0);",
     "a_report_for_another_number_still_closes_the_held_client"),
    ("gone_report_matches_an_empty_slot",
     "    held = (sock >= 0) && (", "    held = (",
     "a_gone_report_with_no_client_held_does_nothing_to_the_module"),
    ("gone_slot_taken_outside_a_section",
     "    taskENTER_CRITICAL();\n    held = (sock", "    held = (sock",
     "a_watchdog_preempting_the_release_never_sends_the_close"),
)

# The accept handler must route every accept through AdmitAccepted and keep no
# refusal of its own (a leftover shutdown of the accepted socket there would
# kill the connection AdmitAccepted just adopted).
MANAGER_REQUIRED = (
    "if (!wifi_tcp_server_AdmitAccepted(pAcceptMessage->sock)) {",
)
MANAGER_FORBIDDEN = (
    "shutdown(pAcceptMessage->sock)",
    "wifi_tcp_server_PublishAccepted(",
    "acceptRefused++",
    "acceptAdopted++",   # #1428: AdmitAccepted is its single writer
)


class Refused(Exception):
    pass


def read(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        return fh.read().replace("\r\n", "\n")


def funcs_text():
    src = read(SERVER)
    parts = []
    for sig in SIGS:
        body = hf.extract(src, sig)
        if body is None:
            raise Refused("no definition of %s in %s" % (sig, SERVER))
        parts.append(body)
    return "\n\n".join(parts)


def stale_rx_clear_problems(src):
    """#1428 r7: after a successful AdmitAccepted, the accept case clears the
    previous connection's RECV notification BEFORE it arms the new client's
    recv(). Read with comments removed, so a commented-out clear fails."""
    code = re.sub(r"/\*.*?\*/|//[^\n]*", " ", src, flags=re.S)
    admit = code.find(MANAGER_REQUIRED[0])
    if admit < 0:
        return ["wifi_manager.c: the AdmitAccepted check is missing"]
    clear = code.find("gTcpRxPending = false;", admit)
    arm = code.find("recv(", admit)
    if clear < 0 or arm < 0 or not clear < arm:
        return ["wifi_manager.c: the accept case must clear gTcpRxPending "
                "after a successful AdmitAccepted and before its recv() "
                "(#1428 r7)"]
    return []


def gone_problems(src):
    """#1407: the receive handler sends SOCK_ERR_CONN_ABORTED, and only that, to
    ClientGone; a status of 0 still closes."""
    code = re.sub(r"/\*.*?\*/|//[^\n]*", " ", src, flags=re.S)
    want = (r"if \(pRecvMessage->s16BufferSize == SOCK_ERR_CONN_ABORTED\) \{\s*"
            r"wifi_tcp_server_ClientGone\(socket\);\s*\} else \{\s*"
            r"wifi_tcp_server_CloseClientSocket\(\);\s*\}")
    if len(re.findall(want, code)) != 1 or code.count("ClientGone(") != 1:
        return ["wifi_manager.c: the receive handler must send a status of "
                "SOCK_ERR_CONN_ABORTED, and nothing else, to "
                "wifi_tcp_server_ClientGone (#1407)"]
    return []


# #1790 (i): in the receive handler, the leftover check is the FIRST test of
# a data reply, and its branch is empty: taken data is never processed.
LEFTOVER_RE = (r"case SOCKET_MSG_RECV:\s*\{\s*tstrSocketRecvMsg \*pRecvMessage = "
               r"\(tstrSocketRecvMsg\*\) pMessage;\s*"
               r"if \(\(NULL != pRecvMessage\) && \(pRecvMessage->s16BufferSize > 0\) &&\s*"
               r"wifi_tcp_server_TakeAdoptedLeftoverData\(socket\)\) \{\s*\} "
               r"else if \(\(NULL != pRecvMessage\) && \(pRecvMessage->s16BufferSize > 0\)\) \{")


def leftover_problems(src):
    code = re.sub(r"/\*.*?\*/|//[^\n]*", " ", src, flags=re.S)
    if (len(re.findall(LEFTOVER_RE, code)) != 1
            or code.count("TakeAdoptedLeftoverData(") != 1):
        return ["wifi_manager.c: a data reply must first go to "
                "wifi_tcp_server_TakeAdoptedLeftoverData, whose branch drops "
                "it unprocessed (#1790)"]
    return []


def leftover_self_test():
    good = ("        case SOCKET_MSG_RECV:\n        {\n"
            "            tstrSocketRecvMsg *pRecvMessage = (tstrSocketRecvMsg*) pMessage;\n\n"
            "            if ((NULL != pRecvMessage) && (pRecvMessage->s16BufferSize > 0) &&\n"
            "                wifi_tcp_server_TakeAdoptedLeftoverData(socket)) {\n"
            "                // why\n"
            "            } else if ((NULL != pRecvMessage) && (pRecvMessage->s16BufferSize > 0)) {\n"
            "                gTcpRxPending = true;\n")
    cases = (("expected shape", good, True),
             ("check removed",
              good.replace(" &&\n                wifi_tcp_server_TakeAdoptedLeftoverData(socket)", ""), False),
             ("taken data processed",
              good.replace("                // why\n", "                gTcpRxPending = true;\n"), False),
             ("check after the data branch",
              good.replace("wifi_tcp_server_TakeAdoptedLeftoverData(socket)", "0")
              + "wifi_tcp_server_TakeAdoptedLeftoverData(socket);\n", False),
             ("only in a comment",
              good.replace("wifi_tcp_server_TakeAdoptedLeftoverData(socket)",
                           "/* wifi_tcp_server_TakeAdoptedLeftoverData(socket) */ 1"), False))
    return [label for label, text, ok in cases if (not leftover_problems(text)) != ok]


def gone_self_test():
    good = ("if (pRecvMessage->s16BufferSize == SOCK_ERR_CONN_ABORTED) {\n"
            "    wifi_tcp_server_ClientGone(socket);   // why\n} else {\n"
            "    wifi_tcp_server_CloseClientSocket();\n}\n")
    cases = (("expected shape", good, True),
             ("closed as before", good.replace("ClientGone(socket)", "CloseClientSocket()"), False),
             ("status 0 too", good.replace("== SOCK_ERR_CONN_ABORTED", "<= 0"), False),
             ("only in a comment", "/* " + good.replace("// why", "") + " */", False),
             ("another caller", good + "wifi_tcp_server_ClientGone(s);\n", False))
    return [label for label, text, ok in cases if (not gone_problems(text)) != ok]


def stale_rx_self_test():
    good = ("if (!wifi_tcp_server_AdmitAccepted(pAcceptMessage->sock)) {\n"
            "    break;\n}\n// gTcpRxPending = false; (comment)\n"
            "gTcpRxPending = false;\nrecv(sock, buf, n, 0);\n")
    cases = (("expected shape", good, True),
             ("clear removed", good.replace("\ngTcpRxPending = false;", ""), False),
             ("clear after the recv",
              good.replace("gTcpRxPending = false;\nrecv(sock, buf, n, 0);",
                           "recv(sock, buf, n, 0);\ngTcpRxPending = false;"), False),
             ("clear only in a comment",
              good.replace("\ngTcpRxPending = false;\nrecv", "\nrecv"), False))
    return [label for label, text, ok in cases
            if (not stale_rx_clear_problems(text)) != ok]


def check_manager():
    src = read(MANAGER)
    problems = []
    bad = stale_rx_self_test()
    if bad:
        raise Refused("stale-RX pin failed its own self-test: %s" % bad)
    problems += stale_rx_clear_problems(src)
    bad = gone_self_test()
    if bad:
        raise Refused("#1407 pin failed its own self-test: %s" % bad)
    problems += gone_problems(src)
    bad = leftover_self_test()
    if bad:
        raise Refused("#1790 pin failed its own self-test: %s" % bad)
    problems += leftover_problems(src)
    for text in MANAGER_REQUIRED:
        if src.count(text) != 1:
            problems.append("wifi_manager.c: %r found %d times, need 1"
                            % (text, src.count(text)))
    for text in MANAGER_FORBIDDEN:
        if text in src:
            problems.append("wifi_manager.c: %r must not appear (the decision "
                            "lives in wifi_tcp_server_AdmitAccepted)" % text)
    return problems


ADMIT_SIG = "bool wifi_tcp_server_AdmitAccepted("


def instrument(body):
    """Insert `PREEMPT();` after every statement of AdmitAccepted that follows
    its FIRST read of the slot (`client.clientSocket`): the points where the
    higher-priority WifiTask -- and so the idle watchdog -- can run (#1428 r2
    audit). The scaffold's PREEMPT does nothing inside a critical section.
    Points BEFORE that read are the pre-existing twin (a watchdog before the
    accept is handled), pinned by its own case, not by this one."""
    i = body.find(ADMIT_SIG)
    if i < 0:
        raise Refused("AdmitAccepted not found for instrumentation")
    head, fn = body[:i], body[i:]
    out, seen_read, points = [], False, 0
    for line in fn.split("\n"):
        out.append(line)
        if not seen_read:
            seen_read = "client.clientSocket" in line
            if not seen_read:
                continue
        t = line.rstrip()
        if t.endswith(";") or (t.endswith("{") and not t.startswith(ADMIT_SIG)):
            out.append("PREEMPT();")
            points += 1
    if points < 3:
        raise Refused("instrumentation placed only %d preemption point(s)" % points)
    return head + "\n".join(out)


def accept_case_text():
    """The SOCKET_MSG_ACCEPT case block, verbatim: from its label through the
    brace that closes its `{`, matched on comment- and string-masked text so a
    brace in either cannot end it early."""
    src = read(MANAGER)
    if src.count(ACCEPT_LABEL) != 1:
        raise Refused("wifi_manager.c: %r found %d times, need 1"
                      % (ACCEPT_LABEL.strip(), src.count(ACCEPT_LABEL)))
    start = src.index(ACCEPT_LABEL)
    masked = hf.mask(src)
    open_at = masked.index("{", start + len(ACCEPT_LABEL))
    if masked[start + len(ACCEPT_LABEL):open_at].strip():
        raise Refused("wifi_manager.c: the accept case no longer opens with a block")
    depth = 0
    for i in range(open_at, len(masked)):
        if masked[i] == "{":
            depth += 1
        elif masked[i] == "}":
            depth -= 1
            if depth == 0:
                return src[start:i + 1] + "\n"
    raise Refused("wifi_manager.c: the accept case's block never closes")


def render(body, accept):
    body = instrument(body)
    text = read(SCAFFOLD)
    for ph, part in (("/*@@FUNCS@@*/", body), ("/*@@ACCEPT@@*/", accept)):
        if text.count(ph) != 1:
            raise Refused("scaffold placeholder %s not found exactly once" % ph)
        text = text.replace(ph, part)
    return text


def compile_run(text, workdir, tag):
    src = os.path.join(workdir, "t1410_%s.c" % tag)
    exe = os.path.join(workdir, "t1410_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cc = os.environ.get("CC", "gcc")
    cmd = [cc, "-std=c11", "-O0", "-g", "-Wall", "-Wextra",
           "-Werror=unused-function", "-I", HERE, "-o", exe, src]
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
    problems = check_manager()
    for p in problems:
        print("PIN FAILED: %s" % p)
    body = funcs_text()
    accept = accept_case_text()
    with tempfile.TemporaryDirectory(prefix="t1410_") as wd:
        rc, out, base_exe = compile_run(render(body, accept), wd, "base")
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
            rc, out, _ = compile_run(render(body.replace(old, new), accept), wd, "m")
            killed = rc != 0 and ("[FAIL] %s" % case) in out
            print("  mutant %-40s -> %s%s" % (
                name, "killed" if killed else "SURVIVED",
                " (%s)" % case if killed else ""))
            if not killed:
                survived.append(name)
        for name, old, new, case in ACCEPT_MUTANTS:
            if accept.count(old) != 1:
                raise Refused("mutant %s: text found %d times, need 1" %
                              (name, accept.count(old)))
            rc, out, _ = compile_run(render(body, accept.replace(old, new)), wd, "m")
            killed = rc != 0 and ("[FAIL] %s" % case) in out
            print("  mutant %-40s -> %s%s" % (
                name, "killed" if killed else "SURVIVED",
                " (%s)" % case if killed else ""))
            if not killed:
                survived.append(name)
        if survived:
            print("SURVIVING MUTANTS: %s" % survived)
            return 1
        if problems:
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
    print("OK: %d mutants, all killed; accept-handler pins hold"
          % (len(MUTANTS) + len(ACCEPT_MUTANTS)))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except (Refused, hf.UnaccountedOccurrence) as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
