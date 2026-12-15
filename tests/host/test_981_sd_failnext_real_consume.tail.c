/* ---- END verbatim extraction ---- */

/* One call to the real SDCardWrite(), reporting BOTH observables: what it
 * returned, and how many calls actually reached the mock SYS_FS_FileWrite().
 * Every case below checks both, because either one alone is a proxy -- see
 * the head file's "WHAT IS ASSERTED" paragraph for why the round-2 revision,
 * which checked neither, could not fail on a real regression. */
static int RunWrite(unsigned *writesOut) {
    unsigned before = gMockFsWriteCalls;
    int ret = SDCardWrite();
    *writesOut = gMockFsWriteCalls - before;
    return ret;
}

int main(void) {
    unsigned writes;
    int ret;

    /* Preconditions shared by every case. The valid fileHandle is
     * load-bearing: SDCardWrite()'s first statement returns -1 with zero
     * writes when the handle is SYS_FS_HANDLE_INVALID -- the SAME signature
     * the hook produces. Keeping the handle valid throughout is what makes
     * "-1, zero writes" attributable to the hook and nothing else. */
    gSDCardData.fileHandle = (SYS_FS_HANDLE)1;
    gSDCardData.writeBuffer = gMockWriteBuffer;
    gSDCardData.sdCardWriteBufferOffset = 0u;
    gSDCardData.writeBufferLength = 64u;

    /* CASE 0 -- CONTROL. Unarmed, ordinary WRITE_TO_FILE: the real write must
     * be REACHED and its byte count returned. This case exists so the
     * "zero writes" assertions in the firing cases cannot pass vacuously: if
     * the mock were unreachable for any reason (the extraction lost the write
     * call, the harness mis-set a precondition), every firing case would
     * still "pass" and this one would fail instead. */
    gFailNextWrite = false;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE;
    ret = RunWrite(&writes);
    if (ret != (int)MOCK_FS_WRITE_RETURN || writes != 1u) {
        fprintf(stderr,
            "FAIL (control): an ordinary unarmed write did not reach the real "
            "SYS_FS_FileWrite() and return its byte count (ret=%d expected=%d, "
            "writes=%u expected=1). Every 'the hook skipped the write' "
            "assertion below is vacuous until this passes -- fix this first; "
            "it is a harness/extraction fault, not a hook fault.\n",
            ret, (int)MOCK_FS_WRITE_RETURN, writes);
        return 1;
    }
    /* #1445: and it reported those bytes, once. The mock claims more bytes
     * than it was offered; the real code folds only what was offered. */
    if (gMockNoteCalls != 1u || gMockNoteBytes != 64u) {
        fprintf(stderr,
            "FAIL: a write that landed reported %u byte(s) in %u call(s) to "
            "sd_NoteStreamWrite(), expected 64 in 1 -- a close that loses "
            "them would not count them (#1445).\n",
            (unsigned)gMockNoteBytes, gMockNoteCalls);
        return 17;
    }

    /* CASE 1 -- armed AND in UNMOUNT_DISK, the only state the real gate
     * admits. The hook must inject the failure AND skip the write entirely.
     *
     * `writes == 0` is the assertion this whole revision exists for. A
     * skeptic deleted ONLY the `goto __exit;` from the real payload block:
     * the hook still cleared the arm, still logged "consumed", still set
     * writeLen = -1 -- and then fell through into the real write, which
     * succeeded and overwrote writeLen with a byte count. The injected fault
     * was dead on hardware while the host suite stayed green, because the
     * previous revision extracted none of this and asserted on a local bool.
     * Now that mutation lands here: the return is the mock's byte count and
     * the counter moved. */
    gFailNextWrite = true;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK;
    ret = RunWrite(&writes);
    if (ret != -1) {
        fprintf(stderr,
            "FAIL: an armed write in UNMOUNT_DISK returned %d, not the -1 the "
            "hook is supposed to inject (%u call(s) reached the real "
            "SYS_FS_FileWrite()). %s Either way SYST:STOR:SD:FAILNext is a "
            "no-op on hardware: the arm is consumed and the write succeeds "
            "anyway.\n",
            ret, writes,
            writes != 0u
                ? "The write was REACHED and its return is what you are "
                  "seeing. Two mutations produce exactly this and the host "
                  "cannot tell them apart from outside: the payload block was "
                  "never entered (`injectWriteFailure = true;` flipped to "
                  "`= false;` -- the arm is burned, no failure injected), or "
                  "it was entered and control fell out of it instead of "
                  "leaving (its `goto __exit;` is gone). Check both."
                : "The write was NOT reached, so the payload block did run "
                  "and leave -- but it no longer hands back -1; check the "
                  "`writeLen = -1;` inside it.");
        return 2;
    }
    if (writes != 0u) {
        fprintf(stderr,
            "FAIL: an armed write in UNMOUNT_DISK returned -1 but still "
            "reached the real SYS_FS_FileWrite() %u time(s). The hook must "
            "skip the write, not perform it and relabel the result -- bytes "
            "the test believes were abandoned were actually committed to the "
            "card, so the #825/#838/#915/#979 accounting the hook exists to "
            "exercise is being tested against a write that did happen. Check "
            "that the payload block still ends in `goto __exit;`.\n",
            writes);
        return 3;
    }
    if (gMockNoteCalls != 1u) {
        fprintf(stderr,
            "FAIL: a failed write was reported to sd_NoteStreamWrite() -- its "
            "bytes are already counted by the drain, so a lost file would "
            "count them twice (#1445).\n");
        return 18;
    }
    if (gFailNextWrite) {
        fprintf(stderr,
            "FAIL: gFailNextWrite is still armed after a consume in "
            "UNMOUNT_DISK -- the one-shot is broken, so a device could be "
            "left failing every future qualifying SD write instead of "
            "exactly one.\n");
        return 4;
    }

    /* CASE 2 -- one-shot. A second call immediately after, still in
     * UNMOUNT_DISK, must NOT fire: the write runs normally. */
    ret = RunWrite(&writes);
    if (ret != (int)MOCK_FS_WRITE_RETURN || writes != 1u) {
        fprintf(stderr,
            "FAIL: a second write in UNMOUNT_DISK right after a consume was "
            "injected again (ret=%d expected=%d, writes=%u expected=1) -- the "
            "arm is not one-shot.\n",
            ret, (int)MOCK_FS_WRITE_RETURN, writes);
        return 5;
    }

    /* CASE 3 -- never armed, still in UNMOUNT_DISK: must not fire. Also
     * covers "armed, then explicitly disarmed before any qualifying write". */
    gFailNextWrite = false;
    ret = RunWrite(&writes);
    if (ret != (int)MOCK_FS_WRITE_RETURN || writes != 1u) {
        fprintf(stderr,
            "FAIL: an unarmed write in UNMOUNT_DISK was injected anyway "
            "(ret=%d expected=%d, writes=%u expected=1) -- every teardown-"
            "drain write would fail, not just an explicitly armed one.\n",
            ret, (int)MOCK_FS_WRITE_RETURN, writes);
        return 6;
    }

    /* CASE 4 -- THE GATE ITSELF: armed, but the manager is NOT tearing down.
     * WRITE_TO_FILE stands in for "any non-UNMOUNT_DISK state" (the real
     * condition is an equality test against exactly one enumerator, so any
     * other value exercises the same branch). This must NOT fire -- the write
     * must go through untouched -- or the hook could truncate the operator's
     * log via the pre-existing ERROR -> UNMOUNT_DISK -> INIT ->
     * OPEN_FILE(WRITE_PLUS) remount, the HIGH-severity finding this gate
     * exists to close. And the arm must SURVIVE: an arm that misses its only
     * safe window is retried, never silently burned. */
    gFailNextWrite = true;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE;
    ret = RunWrite(&writes);
    if (ret != (int)MOCK_FS_WRITE_RETURN || writes != 1u) {
        fprintf(stderr,
            "FAIL: an armed write OUTSIDE UNMOUNT_DISK was injected "
            "(ret=%d expected=%d, writes=%u expected=1) -- the "
            "session-integrity gate is gone or was weakened. This is the "
            "condition that can truncate the operator's log file; see the "
            "block comment at the consume site in sd_card_manager.c.\n",
            ret, (int)MOCK_FS_WRITE_RETURN, writes);
        return 7;
    }
    if (!gFailNextWrite) {
        fprintf(stderr,
            "FAIL: an arm not taken by the gate was consumed (cleared) "
            "anyway -- an arm that misses its only safe window must survive "
            "to be retried, not silently vanish.\n");
        return 8;
    }

    /* CASE 5 -- the arm from the previous (correctly refused) attempt is
     * still live: reaching UNMOUNT_DISK now must consume it, with the same
     * full effect as CASE 1, proving the arm survived the refusal rather than
     * being lost. */
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK;
    ret = RunWrite(&writes);
    if (ret != -1 || writes != 0u) {
        fprintf(stderr,
            "FAIL: an arm that survived a refused (non-UNMOUNT_DISK) attempt "
            "did not inject at its next UNMOUNT_DISK opportunity (ret=%d "
            "expected=-1, writes=%u expected=0) -- the arm was lost, or it "
            "fired without skipping the write.\n",
            ret, writes);
        return 9;
    }

    /* CASE 6 -- THE HANDLE CHECK MUST PRECEDE THE CONSUME. sd_card_manager.c
     * states this invariant at the consume site ("Placed AFTER the handle
     * check on purpose ... consuming the arm there would burn it on a write
     * that never was"), and until now nothing tested it: every case above
     * keeps fileHandle valid by design, which is what makes "-1, zero writes"
     * attributable to the hook -- and is also exactly why those cases cannot
     * reach this one.
     *
     * THE RETURN VALUE CANNOT DISCRIMINATE HERE. An invalid-handle early-out
     * and a fired hook both return -1 with zero filesystem writes, so an
     * assertion on (ret, writes) alone passes either way. The only observable
     * that separates them is WHETHER THE ARM SURVIVED. If the consume block
     * were moved above the handle check, a write that never happened would
     * burn the arm and this is the assertion that would catch it. */
    gFailNextWrite = true;
    gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK;
    ret = RunWrite(&writes);
    if (ret != -1 || writes != 0u) {
        fprintf(stderr,
            "FAIL (harness): an invalid-handle call did not take the early "
            "return (ret=%d expected=-1, writes=%u expected=0). CASE 6's real "
            "assertion below is vacuous until this holds.\n",
            ret, writes);
        return 10;
    }
    if (!gFailNextWrite) {
        fprintf(stderr,
            "FAIL: the arm was CONSUMED by a call with no open file -- the "
            "one-shot test-and-clear now runs BEFORE the "
            "SYS_FS_HANDLE_INVALID early return. The injected failure is then "
            "spent on a write that never reached the filesystem, and a test "
            "arming while the log is between files gets no injected failure "
            "at all. Both calls return -1 with zero writes, so nothing else "
            "in this suite can see the difference. Restore the ordering at "
            "the consume site in sd_card_manager.c.\n");
        return 11;
    }

    /* CASE 7 -- and the arm that correctly survived CASE 6 must still fire.
     * Same shape as CASE 5: proves CASE 6 preserved a USABLE arm rather than
     * leaving some half-state that no longer injects. */
    gSDCardData.fileHandle = (SYS_FS_HANDLE)1;
    ret = RunWrite(&writes);
    if (ret != -1 || writes != 0u) {
        fprintf(stderr,
            "FAIL: an arm that survived an invalid-handle call did not inject "
            "once a valid handle was restored (ret=%d expected=-1, writes=%u "
            "expected=0) -- the arm survived as a flag but not as a working "
            "arm.\n",
            ret, writes);
        return 12;
    }

    /* #1031 CASES 8-11 -- FAILNext 2, the live-session one-shot. Its gate is
     * the mirror image of gFailNextWrite's: WRITE_TO_FILE only. */

    /* CASE 8 -- armed in WRITE_TO_FILE: inject -1, skip the write, clear. */
    gFailNextWrite = false;
    gFailNextSessionWrite = true;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE;
    ret = RunWrite(&writes);
    if (ret != -1 || writes != 0u || gFailNextSessionWrite) {
        fprintf(stderr,
            "FAIL: FAILNext 2 armed in WRITE_TO_FILE did not inject exactly "
            "one skipped write (ret=%d expected=-1, writes=%u expected=0, "
            "still armed=%d expected=0).\n",
            ret, writes, (int)gFailNextSessionWrite);
        return 13;
    }

    /* CASE 9 -- armed, but in UNMOUNT_DISK: must not fire, must survive. A
     * session arm taken by a teardown drain would test the wrong path. */
    gFailNextSessionWrite = true;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK;
    ret = RunWrite(&writes);
    if (ret != (int)MOCK_FS_WRITE_RETURN || writes != 1u || !gFailNextSessionWrite) {
        fprintf(stderr,
            "FAIL: FAILNext 2 fired or was burned in UNMOUNT_DISK (ret=%d "
            "expected=%d, writes=%u expected=1, still armed=%d expected=1).\n",
            ret, (int)MOCK_FS_WRITE_RETURN, writes, (int)gFailNextSessionWrite);
        return 14;
    }

    /* CASE 10 -- that surviving arm fires at the next live-session write. */
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE;
    ret = RunWrite(&writes);
    if (ret != -1 || writes != 0u || gFailNextSessionWrite) {
        fprintf(stderr,
            "FAIL: a FAILNext 2 arm that survived UNMOUNT_DISK did not fire at "
            "the next WRITE_TO_FILE write (ret=%d, writes=%u, armed=%d).\n",
            ret, writes, (int)gFailNextSessionWrite);
        return 15;
    }

    /* CASE 11 -- the two arms are independent: with both set in UNMOUNT_DISK
     * only the teardown arm is taken, and the session arm is left intact. */
    gFailNextWrite = true;
    gFailNextSessionWrite = true;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK;
    ret = RunWrite(&writes);
    if (ret != -1 || writes != 0u || gFailNextWrite || !gFailNextSessionWrite) {
        fprintf(stderr,
            "FAIL: with both arms set in UNMOUNT_DISK, expected the teardown "
            "arm consumed and the session arm kept (ret=%d, writes=%u, "
            "teardown armed=%d expected=0, session armed=%d expected=1).\n",
            ret, writes, (int)gFailNextWrite, (int)gFailNextSessionWrite);
        return 16;
    }
    gFailNextSessionWrite = false;

    printf("PASS: the REAL (not modeled) SDCardWrite() -- whole function, "
           "spliced verbatim -- injects -1 with ZERO filesystem writes when "
           "armed in UNMOUNT_DISK, performs the write and returns its byte "
           "count in every other case, is one-shot, survives a refused "
           "attempt to fire at its next opportunity, and does NOT burn the "
           "arm on a call with no open file. #1031: FAILNext 2 fires only "
           "in WRITE_TO_FILE, survives UNMOUNT_DISK, and is independent of "
           "the teardown arm.\n");
    return 0;
}
