#!/usr/bin/env bash
# #1337 / #1338 -- mutation harness for "an abort ends the aborted transfer's
# ownership of its buffer".
#
# Each gate the fix adds to the SD driver is removed or weakened in a COPY of
# the source (a scratch directory first on the include path; the worktree is
# never touched), and the NAMED test in test_1217_abandoned_write.c must fail.
# The unmutated build must pass every test, or the run is meaningless. The
# harness body is pin1235_mutate.sh's, without its static pin.
#
# Not here: DRV_SPI_TransferCancelQueued itself lives in vendored drv_spi.c,
# which the host model replaces; check_1337_cancel_queued.py pins its shape.
#
# Usage:  bash tests/host/pin1337_mutate.sh      (from anywhere)
set -u

refuse() {      # refuse <exit-code> <reason>
    echo "RESULT: 0 passed, 0 failed (REFUSED: $2)"
    exit "$1"
}

HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/../../firmware/src/config/default/driver/sdspi/src"
[ -f "$SRC/drv_sdspi.c" ] || refuse 2 "driver source missing"
T="$(mktemp -d)" || refuse 2 "mktemp failed"
trap 'rm -rf "$T"' EXIT

# build <label> <dir holding the (possibly mutated) sources>  ->  $T/<label>.out
build_and_run() {
    local label="$1" dir="$2"
    ( cd "$HERE" && cc -std=c11 -w -O0 -g -Istubs/sdspi_1217 -I../../firmware/src/config/default \
        -I"$dir" -I"$SRC" -c test_1217_driver_uut.c -o "$T/$label.uut.o" ) || return 2
    ( cd "$HERE" && cc -std=c11 -Wall -Wextra -O0 -g -Werror=unused-function -Istubs/sdspi_1217 \
        -I../../firmware/src/config/default -o "$T/$label.bin" test_1217_abandoned_write.c "$T/$label.uut.o" ) || return 2
    "$T/$label.bin" > "$T/$label.out" 2>&1
    return 0
}

# The file a mutant edits (drv_sdspi.c unless a mutant says otherwise).
MUTFILE=drv_sdspi.c

mutate() {      # mutate <old> <new> -> writes $T/mut/$MUTFILE
    python3 - "$SRC/$MUTFILE" "$T/mut/$MUTFILE" "$1" "$2" <<'PY'
import sys
src, dst, old, new = sys.argv[1:5]
s = open(src).read()
if s.count(old) != 1:
    sys.exit("mutant anchor matched %d times: %r" % (s.count(old), old[:70]))
open(dst, "w").write(s.replace(old, new))
PY
}

# mutate_also <old> <new>: a second edit to the mutant already in $T/mut.
mutate_also() {
    python3 - "$T/mut/$MUTFILE" "$1" "$2" <<'PY'
import sys
p, old, new = sys.argv[1:4]
s = open(p).read()
if s.count(old) != 1:
    sys.exit("mutant anchor matched %d times: %r" % (s.count(old), old[:70]))
open(p, "w").write(s.replace(old, new))
PY
}

failures=0
passed=0

# Baseline: the real driver passes.
mkdir -p "$T/base"
cp "$SRC/drv_sdspi.c" "$T/base/drv_sdspi.c"
build_and_run base "$T/base" || refuse 2 "baseline build failed"
if ! grep -q " 0 failed" "$T/base.out"; then
    cat "$T/base.out" | tail -20
    refuse 1 "the UNMUTATED driver fails its own tests"
fi
echo "baseline: $(tail -1 "$T/base.out")"

# run_mutant <name> <expected: failing test names and/or PIN> <old> <new>
run_mutant() {
    local name="$1" expect="$2" old="$3" new="$4"
    rm -rf "$T/mut"
    mkdir -p "$T/mut"
    if ! mutate "$old" "$new" || { [ -n "${ALSO_OLD:-}" ] && ! mutate_also "$ALSO_OLD" "$ALSO_NEW"; }; then
        echo "MUTANT $name: ANCHOR NOT FOUND -- the harness is stale"
        failures=$((failures + 1))
        return
    fi
    if ! build_and_run "m_$name" "$T/mut"; then
        echo "MUTANT $name: did not build"
        failures=$((failures + 1))
        return
    fi
    local missed="" t
    for t in $expect; do
        grep -q "^\[FAIL\] $t\$" "$T/m_$name.out" || missed="$missed $t"
    done
    if [ -z "$missed" ]; then
        echo "MUTANT $name: caught by $expect"
        passed=$((passed + 1))
    else
        echo "MUTANT $name: SURVIVED (did not fail:$missed)"
        grep -E "^\[FAIL\]|tests run" "$T/m_$name.out"
        failures=$((failures + 1))
    fi
}


# run_equivalent_mutant <name> <old> <new>: a mutant PROVED behaviourally
# equivalent (see its comment). It must still build and pass every test; it is
# reported separately and never counted as caught.
equivalent=0
run_equivalent_mutant() {
    local name="$1" old="$2" new="$3"
    rm -rf "$T/mut"
    mkdir -p "$T/mut"
    if ! mutate "$old" "$new"; then
        echo "MUTANT $name: ANCHOR NOT FOUND -- the harness is stale"
        failures=$((failures + 1))
        return
    fi
    if ! build_and_run "m_$name" "$T/mut"; then
        echo "MUTANT $name: did not build"
        failures=$((failures + 1))
        return
    fi
    if grep -q " 0 failed" "$T/m_$name.out"; then
        echo "MUTANT $name: EQUIVALENT (all tests still pass, as argued)"
        equivalent=$((equivalent + 1))
    else
        echo "MUTANT $name: expected EQUIVALENT but a test failed (the argument is wrong):"
        grep -E "^\[FAIL\]" "$T/m_$name.out"
        failures=$((failures + 1))
    fi
}

# ---- the landing rule ----

# M1: the rule this replaced: refuse the first request that STARTS after a
# landing, whatever it is. (f) has two requests queued at the landing; the
# refusal goes to the first and the second programs the overwritten source.
run_mutant one_more_by_start requests_queued_at_the_landing_are_all_refused_whatever_their_order \
"    if ((int32_t)(bufObj->seq - through) <= 0)
    {
        return true;
    }" \
"    (void) through;
    dObj->refuseArmed = false;
    return true;"

# M2: no request after the landing is refused at start.
run_mutant landing_refuses_nothing "requests_queued_at_the_landing_are_all_refused_whatever_their_order landing_after_the_request_is_numbered_and_before_it_is_queued_refuses_it" \
"    if ((int32_t)(bufObj->seq - through) <= 0)
    {
        return true;
    }" \
"    (void) through;"

# M3: a request that is still pending is not refused at start.
run_mutant pending_request_not_refused_at_start requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting \
"    if (DRV_SDSPI_AbortedXferPending(dObj))
    {
        return true;
    }
    critState" \
"    critState"

# M4: the request-start refusal is skipped altogether.
run_mutant start_refusal_skipped "requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting requests_queued_at_the_landing_are_all_refused_whatever_their_order" \
"            if (lDRV_SDSPI_RequestRefused(dObj, currentBufObj))" \
"            if (false)"

# ---- the drain ----

# M5: no hold: the aborting request reports while its transfer is still running.
run_mutant drain_hold_dropped aborted_transfer_landing_inside_the_drain_window_lets_the_write_retry_and_land \
"            if (dObj->abortDraining && DRV_SDSPI_AbortedXferPending(dObj))" \
"            if (false && dObj->abortDraining && DRV_SDSPI_AbortedXferPending(dObj))"

# M6: the drain never times out: a transfer that never lands holds the request forever.
run_mutant drain_never_times_out requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting \
"    if (dObj->abortDraining &&
            ((SYS_TIME_Counter64Get() - dObj->abortDrainStart) >=" \
"    if (false && dObj->abortDraining &&
            ((SYS_TIME_Counter64Get() - dObj->abortDrainStart) >="

# M7: the drain timeout is not counted.
run_mutant drain_timeout_not_counted "late_read_into_the_response_buffer_never_corrupts_a_frame requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting" \
"        dObj->abortDrainTimeouts++;" \
"        ;"

# M8: the timeout is not logged.
run_mutant drain_timeout_not_logged requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting \
"            LOG_E(\"SD: aborted transfer still running after %u ms; failing SD requests until it ends (#1337)\"," \
"            (void)(\"SD: aborted transfer still running after %u ms; failing SD requests until it ends (#1337)\","

# M-once_per_boot: the suspect latch is never re-armed when nothing is pending
# any more, so only the boot's first episode logs (and later episodes never even
# start a drain). SYSTem:LOG? is the user's error channel: each episode must log.
run_mutant once_per_boot each_suspect_episode_in_one_boot_logs_once \
"        dObj->abortSuspect = false;" \
"        /* abortSuspect stays latched */"

# ---- what is gated while a transfer is pending ----

# M9: the detect poll runs while a transfer is pending. Its first steps are
# buffer submits, so the run-wide detector (decision B's pin) fires too.
run_mutant poll_gate_dropped "requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting no_buffer_submit_is_reached_while_an_aborted_transfer_is_pending" \
"            if (DRV_SDSPI_AbortedXferPending(dObj))
            {
                break;
            }
" \
""

# M10: the write-in-doubt retry starts while a transfer is pending.
run_mutant retry_gate_dropped write_whose_r1_read_outlives_the_drain_is_not_retried_and_no_frame_is_overwritten \
"                    (dObj->writeInDoubtRetries < DRV_SDSPI_WRITE_IN_DOUBT_RETRIES) &&
                    !DRV_SDSPI_AbortedXferPending(dObj))   /* #1337: every submit would be refused */" \
"                    (dObj->writeInDoubtRetries < DRV_SDSPI_WRITE_IN_DOUBT_RETRIES))"

# M11: a command frame is built while a transfer is pending. A PAIR mutant: the
# only path that reaches FRAME_PACKET while a transfer is pending is the retry
# (every other is gated before it: request start, the drain hold, the detect
# poll), so the frame gate alone is masked by the retry gate and survives --
# measured. It is the catch-all for any path added later; removed together with
# the retry gate, the overwritten frame reaches the card.
ALSO_OLD="                    (dObj->writeInDoubtRetries < DRV_SDSPI_WRITE_IN_DOUBT_RETRIES) &&
                    !DRV_SDSPI_AbortedXferPending(dObj))   /* #1337: every submit would be refused */"
ALSO_NEW="                    (dObj->writeInDoubtRetries < DRV_SDSPI_WRITE_IN_DOUBT_RETRIES))"
run_mutant frame_and_retry_gates_dropped "write_whose_r1_read_outlives_the_drain_is_not_retried_and_no_frame_is_overwritten no_buffer_submit_is_reached_while_an_aborted_transfer_is_pending" \
"            if (DRV_SDSPI_AbortedXferPending(dObj))
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;" \
"            if (false)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;"
unset ALSO_OLD ALSO_NEW

# ---- drv_sdspi_driver_interface.c ----
MUTFILE=drv_sdspi_driver_interface.c

# M12: +0: a landing between the caller's fill and the request's numbering
# leaves that request unrefused.
run_mutant plus_zero landing_after_the_fill_and_before_the_request_is_numbered_refuses_it \
"    dObj->refuseThroughSeq = dObj->submitSeq + 1U;" \
"    dObj->refuseThroughSeq = dObj->submitSeq;"

# M13: a transfer aborted while still queued is not removed.
run_mutant cancel_dropped transfer_aborted_while_queued_behind_another_client_is_never_clocked \
"    if (DRV_SPI_TransferCancelQueued(dObj->spiDrvHandle, dObj->expectedXferHandle))" \
"    if (false)"

# M14: the swallowed late completion is not recorded as a landing.
run_mutant isr_landing_not_recorded requests_queued_at_the_landing_are_all_refused_whatever_their_order \
"            lDRV_SDSPI_AbortLanded(dObj);   /* #1337: before the slot is freed */" \
"            ;"

# M15: a submit is not refused while a transfer is pending. The submit that
# reaches it is the MISO-release byte (measured: the only one across the suite).
run_mutant submit_pending_refusal_dropped "late_read_into_the_response_buffer_never_corrupts_a_frame fast_mode_late_read_into_the_response_buffer_executes_no_foreign_command requests_while_an_aborted_transfer_is_pending_fail_at_once_without_submitting" \
"    return DRV_SDSPI_AbortedXferPending(dObj);
}" \
"    (void) dObj;
    return false;
}"

MUTFILE=drv_sdspi.c
# M17 (#1424 audit r1): the detect gate back where it was -- AFTER the wait
# state has destroyed the cadence timer and acked the forced request. A forced
# poll during a pending transfer is then consumed, and detection never resumes.
ALSO_OLD="            if (forced || (dObj->cardPollingTimerExpired == true))
            {"
ALSO_NEW="            if ((forced || (dObj->cardPollingTimerExpired == true)) &&
                    !DRV_SDSPI_AbortedXferPending(dObj))
            {"
run_mutant detect_gate_after_consuming_the_force forced_poll_while_an_aborted_transfer_is_pending_runs_after_it_lands \
"            if (DRV_SDSPI_AbortedXferPending(dObj))
            {
                break;
            }
" \
""
unset ALSO_OLD ALSO_NEW

# M18 (#1424 audit r2): the slot read back OUTSIDE the critical section. A
# completion between that read and the entry frees the slot, and the freed
# handle is then counted as a second landing.
MUTFILE=drv_sdspi_driver_interface.c
ALSO_OLD="        critState = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
        if (dObj->abortedXferHandles[slot] == DRV_SPI_TRANSFER_HANDLE_INVALID)
        {
            /* empty, or freed by a landing the handler already counted */
        }
        else if"
ALSO_NEW="        if (dObj->abortedXferHandles[slot] == DRV_SPI_TRANSFER_HANDLE_INVALID)
        {
            continue;
        }
        critState = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
        if"
run_mutant slot_read_outside_the_critical_section landing_just_before_the_pending_check_enters_its_critical_section_counts_once \
"bool DRV_SDSPI_AbortedXferPending(DRV_SDSPI_OBJ* const dObj)" \
"bool DRV_SDSPI_AbortedXferPending(DRV_SDSPI_OBJ* const dObj)"
unset ALSO_OLD ALSO_NEW
MUTFILE=drv_sdspi.c

echo "RESULT: $passed passed, $failures failed ($equivalent proved equivalent)"
[ "$failures" -eq 0 ]
