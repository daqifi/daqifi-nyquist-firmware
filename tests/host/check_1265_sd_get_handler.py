#!/usr/bin/env python3
"""fw#1265: run the REAL SCPI_StorageSDGetData against host stand-ins.

Extracts the handler VERBATIM from SCPIStorageSD.c (with `hash_function.py`'s
extractor, the same definition rule the #1160 and #971 tests use), splices it
into `test_1265_sd_get_handler.scaffold.c`, compiles and RUNS it, then does the
same for each MUTANT of that text and requires the NAMED case to go red.

  python3 check_1265_sd_get_handler.py                  # baseline + mutants
  python3 check_1265_sd_get_handler.py --out BIN        # publish the binary
  python3 check_1265_sd_get_handler.py --sd-src PATH --baseline-only
        # run the same cases against another revision of the handler (for
        # example origin/main's, to watch them go red)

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

SD_SRC = os.path.join(HERE, "..", "..", "firmware", "src", "services", "SCPI",
                      "SCPIStorageSD.c")
SCAFFOLD = os.path.join(HERE, "test_1265_sd_get_handler.scaffold.c")
FUNC = "SCPI_StorageSDGetData"
FUNC_LINE_END = "SCPI_StorageSDGetLineEnd"
# For a revision with no end-of-line release (origin/main, or the round-3 head
# 19b8a965) the scaffold still has to compile, so the round-4 cases RUN and go red
# instead of dying at the compiler: a transport that has no release step does
# nothing at the end of a line.
LINE_END_FALLBACK = ("static void %s(scpi_t *context) { (void) context; }\n"
                     % FUNC_LINE_END)

# (name, old text, new text, case that must go red). Each `old` must occur
# exactly once in the handler.
MUTANTS = (
    ("stream_check_removed",
     "if (haveTag && SD_StreamingIsLive()) {",
     "if (0) {",
     "tagged_get_is_refused_while_streaming_with_no_sd_activity"),
    ("stream_check_also_refuses_untagged",
     "if (haveTag && SD_StreamingIsLive()) {",
     "if (SD_StreamingIsLive()) {",
     "untagged_get_during_a_stream_is_not_refused_unchanged_from_main"),
    ("stream_refusal_wrong_code",
     "(unsigned) tagValue);\n        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);",
     "(unsigned) tagValue);\n        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);",
     "tagged_get_is_refused_while_streaming_with_no_sd_activity"),
    ("tag_zero_read_as_absent",
     "pSDCardRuntimeConfig->opGetTagValid = haveTag;",
     "pSDCardRuntimeConfig->opGetTagValid = (tagValue != 0u);",
     "tag_zero_is_a_tag_not_an_absence"),
    ("validity_flag_not_written",
     "pSDCardRuntimeConfig->opGetTagValid = haveTag;",
     "(void) 0;",
     "a_tagged_get_does_not_leak_its_tag_into_the_next_untagged_get"),
    ("tag_not_stored",
     "pSDCardRuntimeConfig->opGetTag = haveTag ? tagValue : 0u;",
     "pSDCardRuntimeConfig->opGetTag = 0u;",
     "tagged_get_arms_with_the_tag"),
    ("unlexable_tag_downgraded_to_untagged",
     "} else if (tagTok.type == SCPI_TOKEN_UNKNOWN) {",
     "} else if (0) {",
     "an_unlexable_tag_is_refused_not_downgraded_to_untagged"),
    ("non_numeric_tag_not_refused",
     "if (tagTok.type != SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA) {",
     "if (0) {",
     "a_non_numeric_tag_is_a_type_error"),
    ("radix_tag_accepted",
     "if (tagTok.type != SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA) {",
     "if (!SCPI_ParamIsNumber(&tagTok, FALSE)) {",
     "a_radix_tag_is_refused_not_echoed_as_the_wrong_number"),
    ("third_parameter_not_checked",
     "if (SCPI_Parameter(context, &extraTok, FALSE)) {",
     "if (0) {",
     "a_third_parameter_is_refused_before_anything_is_armed"),
    ("range_reported_as_illegal_value",
     "SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);",
     "SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);",
     "out_of_range_tag_is_refused_not_saturated"),
    ("tag_status_ignored",
     "switch (sd_get_tag_parse(tagTok.ptr, (size_t) tagTok.len, &tagValue)) {",
     "switch (SD_GET_TAG_OK + 0 * (int) sd_get_tag_parse(tagTok.ptr, (size_t) tagTok.len, &tagValue)) {",
     "negative_tag_is_refused_at_the_command_boundary"),
    # ---- round 4: the pending release ---------------------------------------
    ("tagged_handler_arms_at_once",
     "    if (haveTag) {\n        /* fw#1265 round 4: DO NOT arm yet.",
     "    if (0) {\n        /* fw#1265 round 4: DO NOT arm yet.",
     "a_tagged_get_arms_nothing_until_its_command_line_has_ended"),
    ("pending_never_recorded",
     "sd_get_pending_set(&gSdGetPending, context, getOverTcp,",
     "(void) (getOverTcp); (void) (",
     "a_tagged_get_arms_nothing_until_its_command_line_has_ended"),
    ("line_end_never_arms",
     "if (!SD_ArmOrRefuse(context, \"GET\", pSDCardRuntimeConfig)) {\n        /* fw#1265 r4: refused",
     "if (0) {\n        /* fw#1265 r4: refused",
     "a_tagged_get_arms_nothing_until_its_command_line_has_ended"),
    ("line_end_does_not_write_mode",
     "pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_READ;  /* #829: LAST write */\n    if (!SD_ArmOrRefuse(context, \"GET\", pSDCardRuntimeConfig)) {\n        /* fw#1265 r4: refused",
     "if (!SD_ArmOrRefuse(context, \"GET\", pSDCardRuntimeConfig)) {\n        /* fw#1265 r4: refused",
     "a_tagged_get_arms_nothing_until_its_command_line_has_ended"),
    ("line_end_error_stops_the_transfer",
     "    if (!sd_get_pending_take(&gSdGetPending, context, &overTcp, &generation)) {\n        return;\n    }\n",
     "    if (!sd_get_pending_take(&gSdGetPending, context, &overTcp, &generation)) {\n        return;\n    }\n"
     "    if (SCPI_ErrorCount(context) > 0) {\n        return;\n    }\n",
     "a_later_command_that_errors_does_not_stop_the_transfer_starting"),
    ("line_end_stream_check_removed",
     "    if (SD_StreamingIsLive()) {\n        pSDCardRuntimeConfig->opGetTagValid = false;",
     "    if (0) {\n        pSDCardRuntimeConfig->opGetTagValid = false;",
     "a_stream_started_while_pending_resolves_with_the_221_refusal"),
    ("line_end_stream_refusal_wrong_code",
     "SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);\n        return;",
     "SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n        return;",
     "a_stream_started_while_pending_resolves_with_the_221_refusal"),
    ("line_end_stream_refusal_keeps_the_claim",
     "        sd_card_manager_ReleaseClaim();\n        LOG_E(\"[SD] tagged GET dropped at end of line: a stream started\");",
     "        LOG_E(\"[SD] tagged GET dropped at end of line: a stream started\");",
     "a_stream_started_while_pending_resolves_with_the_221_refusal"),
    ("line_end_transport_check_removed",
     "if (overTcp ? !wifi_tcp_server_ConnIsCurrent(generation) : !UsbCdc_IsConfigured()) {",
     "if (0) {",
     "usb_no_longer_configured_resolves_the_pending_get_with_an_error"),
    ("line_end_tcp_generation_ignored",
     "if (overTcp ? !wifi_tcp_server_ConnIsCurrent(generation) : !UsbCdc_IsConfigured()) {",
     "if (!UsbCdc_IsConfigured()) {",
     "a_tcp_connection_that_changed_resolves_the_pending_get_with_an_error"),
    ("line_end_checks_usb_for_tcp_too",
     "if (overTcp ? !wifi_tcp_server_ConnIsCurrent(generation) : !UsbCdc_IsConfigured()) {",
     "if (!wifi_tcp_server_ConnIsCurrent(generation) || !UsbCdc_IsConfigured()) {",
     "a_live_tcp_connection_starts_the_pending_get"),
    ("line_end_transport_refusal_keeps_the_claim",
     "        sd_card_manager_ReleaseClaim();\n        LOG_E(\"[SD] tagged GET dropped at end of line: its transport is gone\");",
     "        LOG_E(\"[SD] tagged GET dropped at end of line: its transport is gone\");",
     "usb_no_longer_configured_resolves_the_pending_get_with_an_error"),
    # #1073: the issuer binding is unreachable on the device (the dispatch
    # refusal masks it), so this host case is its kill.
    ("issuer_binding_follows_the_current_connection",
     "getOverTcp ? wifi_tcp_server_GetIssuerGeneration() : 0u;",
     "getOverTcp ? (wifi_tcp_server_ConnIsCurrent(wifi_tcp_server_GetIssuerGeneration()) ? "
     "wifi_tcp_server_GetIssuerGeneration() : wifi_tcp_server_GetIssuerGeneration() + 1u) : 0u;",
     "a_get_from_a_client_that_lost_the_slot_is_never_sent_to_its_successor"),
    # PR #1715 audit r4: a line whose reply was cut starts no transfer.
    ("line_end_cut_check_removed",
     "    if (context->cut_lost) {\n        pSDCardRuntimeConfig->opGetTagValid = false;",
     "    if (0) {\n        pSDCardRuntimeConfig->opGetTagValid = false;",
     "a_tagged_get_whose_reply_was_cut_starts_nothing_and_frees_the_claim"),
    ("line_end_cut_refusal_keeps_the_claim",
     "        sd_card_manager_ReleaseClaim();\n        LOG_E(\"[SD] tagged GET dropped at end of line: its reply was cut\");",
     "        LOG_E(\"[SD] tagged GET dropped at end of line: its reply was cut\");",
     "a_tagged_get_whose_reply_was_cut_starts_nothing_and_frees_the_claim"),
    # PR #1715 audit r6: a GET in a message whose reply an earlier command cut.
    ("get_cut_check_removed",
     "    if (context->reply_cut) {\n        LOG_E(\"[SD] GET not started: the reply was cut\");",
     "    if (0) {\n        LOG_E(\"[SD] GET not started: the reply was cut\");",
     "an_untagged_get_in_a_cut_message_starts_nothing"),
    ("get_cut_not_reported",
     "        LOG_E(\"[SD] GET not started: the reply was cut\");\n        SCPI_ReplyCutLoss(context);",
     "        LOG_E(\"[SD] GET not started: the reply was cut\");",
     "an_untagged_get_in_a_cut_message_starts_nothing"),
    ("get_cut_returns_an_error",
     "        SCPI_ReplyCutLoss(context);\n        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #829: claim before",
     "        SCPI_ReplyCutLoss(context);\n        result = SCPI_RES_ERR;\n        goto __exit_point;\n    }\n\n    /* #829: claim before",
     "an_untagged_get_in_a_cut_message_starts_nothing"),
    ("line_end_transport_refusal_silent",
     "SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n        return;",
     "return;",
     "usb_no_longer_configured_resolves_the_pending_get_with_an_error"),
)


class Refused(Exception):
    pass


def handler_text(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        src = fh.read()
    body = hf.extract(src, "x %s(" % FUNC)
    if body is None:
        raise Refused("no definition of %s in %s" % (FUNC, path))
    line_end = hf.extract(src, "x %s(" % FUNC_LINE_END)
    if line_end is None:
        print("note: %s has no %s; using the no-op stand-in" % (path, FUNC_LINE_END))
        line_end = LINE_END_FALLBACK
    return body + "\n\n" + line_end


def render(body):
    with open(SCAFFOLD, "r", encoding="utf-8") as fh:
        text = fh.read()
    ph = "/*@@FUNCS@@*/"
    if text.count(ph) != 1:
        raise Refused("scaffold placeholder not found exactly once")
    return text.replace(ph, body)


def compile_run(text, workdir, tag):
    src = os.path.join(workdir, "t1265h_%s.c" % tag)
    exe = os.path.join(workdir, "t1265h_%s" % tag)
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
    sd_src = SD_SRC
    if "--sd-src" in argv:
        sd_src = os.path.abspath(argv[argv.index("--sd-src") + 1])
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    body = handler_text(sd_src)
    with tempfile.TemporaryDirectory(prefix="t1265h_") as wd:
        rc, out, base_exe = compile_run(render(body), wd, "base")
        sys.stdout.write(out if rc != 0 else "")
        print("baseline: %s" % (out.strip().splitlines() or ["(no output)"])[-1])
        if rc != 0:
            print("BASELINE FAILED")
            return 1
        if "--baseline-only" in argv:
            return 0
        survived = []
        for name, old, new, case in MUTANTS:
            if body.count(old) != 1:
                raise Refused("mutant %s: text found %d times, need 1" %
                              (name, body.count(old)))
            mutated = body.replace(old, new)
            rc, out, _ = compile_run(render(mutated), wd, "m")
            red = ("[FAIL] %s" % case) in out
            killed = (rc != 0) and red
            print("  mutant %-36s -> %s%s" % (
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
