# Host unit tests (`tests/host/`)

PC-based (`gcc`) unit tests for self-contained firmware utility modules. No
hardware, no MPLAB X, no RTOS — compile and run in seconds. Issue #124.

## Run

```bash
cd tests/host
make run
```

`make run` builds and runs the suite; the process exit code is non-zero if any
test fails, so it drops straight into CI. `make clean` removes build artifacts.

**Wired into CI as of #946**: `.github/workflows/host-tests.yml` runs `make
run` in this directory on every PR/push touching `tests/host/**` or the
firmware sources these tests compile or grep (see that workflow's `paths:`
list). Before #946 this sentence described the exit-code *contract* only —
no workflow anywhere in the repo actually invoked `make run`, for any of the
three tests here, not just the one #946 added.

**A second gate on this Makefile, as of #1170's tooling PR**:
`.github/workflows/make-prereq.yml` runs `tools/lint/make_prereq_audit.py`,
which asks whether each guard rule's prerequisites actually *name* the source
it guards. A prerequisite list is expanded when make **reads** the rule, so a
variable defined later in this file is empty at that point and the dependency
silently disappears — the recipe still greps the right path, the guard is still
correct when it runs, and it simply stops running after an edit. ⛔ `make -np`'s
*variable dump* is not evidence either way: it is printed after the whole file
is parsed, so it shows a perfectly good path for a rule that has no such
dependency. Only the expanded **rule** line is evidence.

It does this by ASKING MAKE, not by reading the Makefile:
`make -n --warn-undefined-variables` warns at read time, with file:line, and
cannot be evaded by syntax because it *is* make. (The checker's first
implementation parsed the file and was defeated by continuation lines, `${VAR}`
references and tab-indented shell assignments — 220 recipe lines in this file
match `name=`, so shell temporaries registered as defined make variables. Its
docstring records all four.) It runs under `env -i`, because a variable present
in the **environment** is defined as far as make is concerned and would
suppress the warning for exactly this defect.

That gate runs its own `--self-test` first, as a separate step, because the
checker's original positive control (fw#904's real gap) has since been fixed —
so a zero from the audit is unfalsifiable unless the instrument has just been
shown to fire. The fixture carries the three evasions above and every arm
decides the exit code.

**Delegating to make removes the parser's blind spots and adds two of its own,
so the gate has three outcomes — clean, findings, and NO VERDICT:**

- **make stopping early.** A warning list only speaks for the whole file if
  make finished reading it. Measured on a fixture whose line 2 was a
  `missing separator`: make died there, never reached the genuinely undefined
  prerequisite on line 3, and the checker printed `warnings : 0 / (none)` and
  exited **0** — a clean bill on a file make could not read. Only one non-zero
  exit used to be handled (the one whose stderr happened to say *No rule to
  make target*), so every other way of failing read as cleanliness. Any
  non-zero exit is now a refusal; this Makefile exits 0 with no stderr, so
  nothing is carved out for it.
- **A `value` call.** `value` yields a variable's unexpanded text *without
  referencing it*, so `--warn-undefined-variables` says nothing whether or not
  it is defined yet. Measured: `ok: base.c $(value LATE)` warns **0** times
  where the same rule spelled `${LATE}` warns once — and the prerequisite list
  is just as empty. A file using it therefore gets no verdict. Both positions
  in which make can name a function count, because `$(call value,X)` *is* the
  builtin (measured: both spellings expand to the same text). This Makefile
  contains **0** of either.

⛔ **And then the refusals themselves grew a parser, which an audit took apart
three ways.** Having removed the Makefile parser for prerequisites, the first
version of these refusals used a text scan to decide *which files to read* and
*which spelling counts as `value`* — and each of these reproduced a clean
`warnings : 0 / (none)`, exit 0, on a Makefile whose guard rule had a silently
empty prerequisite list: a continued `include\` directive (matched per physical
line, so neither line matched), `$(eval include inc.mk)` (the line starts with
`$`, so an `^\s*include`-anchored regex never sees it), and
`$(call value,LATE)`.

So the include scan is gone. **The file list now comes from make's own
`MAKEFILE_LIST`**, read out of `make -pn`: whatever route make took to read a
file, the file is in that list because make put it there, and there is no
"unfollowable include" category left to get wrong. A file make could *not* read
makes make exit non-zero, which is already a refusal.

⚠ `make -np`'s *variable dump* is a clean-bill generator for the staleness
question and must never be used as evidence for it (see above) — but
`MAKEFILE_LIST` is a different kind of fact. "Which files did you read?" has no
timing component, so the post-parse answer is the complete one. Nothing else is
taken from that dump.

⛔ **And the `value` scan was then defeated by a split call, twice** —
`$(call \` + newline + ` value,LATE)`, where the joined form genuinely *is* the
builtin (measured: `joined=[x.c] direct=[x.c]`) while neither physical line
matches on its own; and then the same split inside a **`define` body**, where
the newline is not a continuation at all so joining continuations does not
reach it, yet make accepts the call regardless (measured: the rule expands with
the prerequisite **gone**, and moving the definition earlier brings it back).

That is **four** rounds of one mistake — r1's parser read only a rule's first
line, r3 missed `include\` + newline, r4 the split `call`, r5 the define body —
so the scan no longer looks at physical lines at all. Lines are normalised
**once**, up front, in two phases: backslash continuations joined, then
`define` bodies merged into a single scanning unit (reported at the `define`
line). Every scan runs over that.

Joined with a single **space**, which is what make does, and that is also the
safe direction: joining with nothing could glue two fragments into a keyword
make never saw. `$(va\` + newline + `lue LATE)` is the variable `va lue LATE`
to make — *not* a `value` call — and `--warn-undefined-variables` catches it as
an ordinary finding. The self-test pins that case at exit **1**, so a join that
glued the fragments would answer 2 and fail the arm.

### ⛔ So the gate now has a POLICY, and this Makefile must stay inside it

Five rounds (r1, r3, r4, r5, r6) found **one** defect wearing different
clothes: a hand-written Make lexer losing to Make's grammar. A continued rule,
a continued `include`, a split `$(call value`, a `define` body, then
`override define`, nested `define`s, backslash **parity** (`\\` at end of line
is a literal backslash, *not* a continuation), and recursive `$(MAKE)`. Fixing
forms one at a time is a bet that Make's syntax can be enumerated, and the
measured record on that bet is **0 for 5**.

So the burden is inverted. **The scanner is correct over a subset of Make, and
this Makefile must stay inside it** — anything outside is `exit 2`, NO VERDICT.

### ⛔⛔ `-n` does not mean nothing runs: this audit EXECUTES part of the Makefile

**Point `make_prereq_audit.py` only at a Makefile you would be willing to
build.** GNU make deliberately runs two kinds of recipe line even under `-n`:

- a line prefixed with **`+`**, which means "run this even with `-n`"; and
- a line invoking **`$(MAKE)`**, because make passes `-n` down and lets the
  sub-make really run.

So `rm -rf build; $(MAKE) …` or `+rm -f x` executes when the audit runs, and
`report()` invokes make at least twice per run (once in `gather_sources` for
`MAKEFILE_LIST`, once in `run_make` for the warnings), so such a line runs more
than once.

**This is unavoidable, not an ordering bug.** The policy's input *is* make's
own `MAKEFILE_LIST`, so the policy cannot be applied before make has run. The
comment on `report()` reading "the policy runs first" means the policy gates
the **verdict**, not **execution**.

Found in r14, raised HIGH by both audit legs. The defect was the **claim**:
`run_make`'s docstring said "`-n` so nothing is built", while a comment fifty
lines away in `gather_sources` recorded the measured opposite — the child's
database prints before the parent's precisely *because* the sub-make ran. The
file both knew and denied it.

Exposure today is nil and that is why this is documented rather than
re-engineered: `tests/host/Makefile` carries **0** `+` lines and **0**
`$(MAKE)` lines, and CI's `tests/host` job already builds and runs this
Makefile anyway.

⚠ **Not fixed by pre-scanning for `+`/`$(MAKE)` before invoking make.** A text
pre-scan is evadable by the very classes this PR accepts as residual —
`.RECIPEPREFIX` changes what counts as a recipe line, a BOM defeats an anchored
rule — so it would buy a safety *claim* rather than a safety *property*, which
is the exact defect being corrected. Stating the truth is worth more than a
guard that can be walked around.

⛔ **`REFUSED_EXAMPLES` is authoritative on what the code *does* refuse — it is
NOT a claim that nothing else *should* be refused.** It is exhaustive over the
tool's own rules (a self-test arm asserts every `POLICY` rule is exercised by
some row), which is a far weaker claim than being exhaustive over Make. Round
13 found **seven** constructs the predicates do not recognise and r14 found six
more, stated as **six** classes in the `RESIDUAL CLASSES` block in
`make_prereq_audit.py`: call-indirection to a refused builtin, BOM or
recipe-prefix lexing, shell-keyword or non-wrapper recursion, file/eval text
loading, definedness tests other than `origin`/`ifdef` (`$(flavor X)`), and
includes outside the workflow's path filter. Each is a false negative of a
check `main` does not have at all, so none is a regression — they carry
ACCEPTED-RESIDUAL
dispositions rather than fixes.

⛔ **The list of refused constructs lives in `REFUSED_EXAMPLES` in
`tools/lint/make_prereq_audit.py`, and the self-test asserts every row against
the rule that must refuse it. Do not restate that list here or in the module
docstring.** The docstring used to carry its own copy, and in r12 that copy was
found naming three constructs — `/usr/bin/make`, `command make`, and an
`$(origin …)` definedness test — that the code did **not** refuse. Prose beside
a predicate is a second copy of a claim, and a second copy drifts; this file
explains *why* each family is refused and leaves *what* is refused to the one
place a test can check.
The refusal names the construct and why. What that buys is the *direction of
failure*: a policy predicate that mis-fires refuses a legal Makefile, which is
loud and fixable, where a lexer that mis-parses passes an evasion silently —
the entire defect class above. Recognising a construct is also a far weaker
requirement than interpreting it.

Refused: a `define`/`endef` in **any** prefix form (`override`, `export`,
`private`, `unexport`), a line ending in two or more backslashes, and a
`value` reference anywhere inside an expansion.

The policy is scoped to **non-recipe, comment-stripped** lines, and that
scoping is load-bearing rather than tidy: unscoped it matched 2 real lines,
both harmless — a comment reading *"the return value is discarded"*, and a
recipe passing a C string literal containing the word "value". Recipes expand
after the parse and cannot empty a prerequisite list; `#` starts a comment even
inside what looks like a quoted string, because Make has no string quoting.

⚠ **The cost, stated up front:** this gate will refuse Makefiles that are
legal Make. Measured on this file (4102 lines, 1827 non-recipe), **every
predicate matches 0 lines**, so it costs nothing today. Whoever later needs one
of those constructs either extends the policy deliberately or loses this gate's
verdict — and the error message says which.

Each predicate is pinned with a **near-miss** control, because a detector that
fires on the right construct *and* on anything containing its letters proves
nothing: a variable named `defines` is not a `define`, `endefx` is not an
`endef`, one trailing backslash is still a continuation, and `value` in a
comment or a recipe is not a `value` call.

**Recursion is a different bug and got a real fix.** `MAKEFILE_LIST` was never
wrong — the wrong *one* was read. A recursive `$(MAKE)` runs even under `-n`,
so the child's database prints **first**, and taking the first list scanned only
the child while reporting clean on a parent it never read. The list is now bound
to the makefile actually invoked (its first entry), with two same-named
candidates refusing rather than guessing.

⚠ **Irreducible residue, stated rather than discovered later:** a function name
*assembled* at runtime (`V := val$(nothing)ue`, then `$(call $(V),LATE)`)
contains the word nowhere and no text scan can see it. That is accepted,
because this gate detects an *accidental* late-defined prerequisite and nobody
writes that by accident. It is not a defence against deliberately hiding a
stale dependency from the gate.

Both are the same shape as the parser's defeats: something that looks like a
measurement but is the absence of one. Every refusal arm in the self-test
exited **0** on the head it was written against, and two **control** arms hold
a clean Makefile and a clean *included* file at 0 — without those, a checker
that refused everything, or one that refused any file with an `include`, would
satisfy all of the refusal arms.

⚠ It does **not** check whether a rule declares `$(RECIPES)` (this Makefile
itself). That is the separate "is this guard ever *re-evaluated*?" question,
and `run_947_tests` is currently the only one of the `run_*` rules omitting it
— see issue #1170 item (a), a deliberate follow-up rather than part of that PR.

## What's covered

`test_circularbuffer.c` exercises `firmware/src/Util/CircularBuffer.c`:

- init / `AddBytes` / `NumBytesAvailable` / `NumBytesFree` accounting
- exact-full fill and all-or-nothing add rejection
- physical wrap-around (copy-mode stitches both chunks; callback-mode
  deliberately hands only the pre-wrap chunk — see the comment in
  `CircularBuf_ProcessBytes`)
- `ProcessBytes` callback semantics (#126): ring advances by the callback's
  returned count only, clamped to the bytes offered; a negative return
  consumes nothing and propagates the error
- `Reset`, `InitExternal` (borrowed buffer, not freed on deinit), `Resize`
  (grow owned, same-size no-op, zero rejected, external rejected)
- SPSC counter wraparound near `UINT32_MAX` — both the pure
  `produced - consumed` math and a round-trip through the real
  `AddBytes` / `ProcessBytes` API across the 2^32 boundary
- NULL-argument safety on every entry point

`test_943_bench_stall_bound.c` covers the per-chunk write loop inside
`SYST:STOR:SD:BENCHmark` (issue #943). Unlike the CircularBuffer /
FixedPointFmt / AD7609Scale / WaitLoop tests it does **not**
include any firmware source: `SCPIStorageSD.c` drags in libscpi, FreeRTOS and
the SD manager, so the test re-implements the pre-fix and post-fix loop
**shapes** against an injected mock clock and mock `WriteToBuffer`, then
compares their verdicts on identical inputs. What it proves is that the old
shape's exit condition counted *iterations* (invariant under preemption, so its
"10 s" bound really took 10 s × the preemption stretch) while the new one
counts *elapsed ticks* and holds to `[10 s, 10 s + one poll)` at every stretch.
Also covered: the happy path takes no sleep at all, progress resets the
deadline (so a slow-but-draining card is not killed), and the tick-counter
wrap.

Because the test re-implements rather than includes, the two firmware timeout
constants are a copy. The Makefile target greps them out of `SCPIStorageSD.c`
and **fails the build** if either drifts, so a stale copy cannot pass silently.

`test_971_sd_arm_refusal_order.c` covers the under-claim settle order of a
**refused** SD arm — `SD_ArmOrRefuseWithCleanup()` in the same
`SCPIStorageSD.c` (issue #971). Six SCPI commands arm through it; on refusal
it must put `mode` back to `MODE_NONE`, run the caller's retraction (FORmat's
only), and **then** release the claim, because the release is what lets the
competing SCPI transport in. Getting that order wrong is a bug lineage, not a
hypothetical: #955 (the clear ran past the release), #964 (the retraction
did), #942/#974 (the verdict was ignored).

Like `test_943` it does **not** include any firmware source — same file, same
reason — so it is a **model** of that ~8-line function, exercised through
stubbed primitives that record an event trace. Covered: the refusal trace is
exactly clear → retract → release; a snapshot taken *inside* the release stub
shows both cleanups already done at the instant ownership is handed over; the
five-caller shape (`onRefused == NULL`) still clears and releases and invokes
nothing; and the success path releases while touching neither `mode` nor the
retraction. It then runs a cooperative two-owner simulation that offers the
competing transport the CPU at every step boundary, and requires the
production order to survive all of them **and both historical defect orders
to fail at one** — a model no wrong ordering can fail would establish nothing.

Two limits are stated at length in the file's own header and are worth
repeating here. It does not reproduce concurrency: the interleavings are
hand-enumerated step boundaries in a single-threaded program, so it can show
an ordering is unsound but not that one is safe under FreeRTOS on PIC32MZ.
And its link to the firmware is a **content hash**, not a property check: the
Makefile hashes that function's code (whole-line comments stripped,
whitespace collapsed) and fails the build when it changes, with a separate
message for "the function is gone". That pin claims only "this text is
unchanged" — deliberately, because PR #976 catalogued fifteen ways an honest
refactor slips past a *textual* assertion about this exact function, and a
crude second copy of that assertion here would give false comfort. When it
fires, re-read the C against the model and update the hash.

Not covered, and explained in the file rather than faked: that each of the six
arm sites *ends* on refusal instead of falling through to its readiness poll.
Its callers are 60-150 line libscpi callbacks in the same non-host-includable
file, and re-implementing their shapes would assert only that the copies in
the test behave as written. The header names the smallest seam that would make
it testable.

`test_953_bench_suspend_diagnosis.c` covers the branch a little further down
the same function (issues #953 **and #988**): the one that has to say *why* the
benchmark's file never opened. Same technique as `test_943` and for the same
reason — the decision cascade is re-implemented against injected values rather
than included. Until #953 it had two arms, so a benchmark whose arm succeeded
and whose SD task was then suspended mid-wait (WiFi streaming taking SPI4, a
WiFi FW update, the #925 jam quarantine) hit the fallback and blamed the *card*
— "likely SPI-mode incompatible" — for a task that had simply stopped running.
#953 adds a third arm reporting `SD_SuspendReasonText()`.

The test asserts all four quadrants of (suspended × dir-full) against **both**
the pre-fix and post-fix shapes, and its headline property is that **exactly
one** quadrant moves. That is what pins the ordering decision: the recorded
`#689`/`#690` dir-full verdict is tested **before** the live suspend reason,
because it can only have been set by the SD task actually running and refusing
this request's open — so with both true the refusal is the real cause and the
suspend is incidental. Testing the suspend first (as #953's ticket proposed)
would have moved that quadrant too, silently narrowing #690.

**#988 adds a fourth arm** for the case #953 documented as still open: a
teardown of *this request's* `MODE_WRITE` arm with no cause left to name. The
poll loop latches any transition away from the mode the callback itself
published — a fact about this request, unlike the ambient suspend condition
three rounds of #953's PR tried and withdrew — and the cascade becomes dir-full
→ suspend → torn-down → card. The new arm sits **below** the suspend arm on
purpose: the WiFi/quarantine teardown clears `mode` on its way into
`APP_SD_STATE_SUSPENDED`, so the latch is always set in #953's own headline
case, and hoisting it would have reverted #953 while claiming to extend it.
What the new arm catches is what is left: the power-state teardown (which
publishes no suspension at all), an `SD:ENAble` from the other transport, a
mount/filesystem failure, and the transient case where the owner has already
gone again.

For #988 the test also models the **poll loop**, not just the cascade — it has
to, because the two scenarios #988's acceptance criteria name present the
cascade with identical inputs and differ only in *when* the suspend reason was
non-NULL. Its headline property is the same one, one dimension wider: over the
eight cells of (dir-full × suspended × torn-down), **exactly one** moves.

The latch has a **second writer**, and the model has a third piece because of
it. The poll loop samples `mode` at the top of its body and then yields 10 ms
before its `readyWait < 500` bound is re-tested, so its last observation and its
exit are different instants: a teardown landing in that final delay (or between
the `while` condition's `IsWriteReady()` and the `if`'s) is latched by nobody and
the cascade walks past the torn-down arm into the card advisory — the same
mis-diagnosis #988 exists to stop, at a timing boundary the in-loop latch alone
cannot reach. So the failure block opens with a **reconciliation read** that ORs
one final sample in, modelled here as its own step (`bench_reconcile`) rather
than folded into the loop, because its sample is strictly later than
`polls[last]`. The `||` is load-bearing: a plain assignment would erase the
loop's finding whenever a different caller had re-armed `WRITE` in the meantime.
`torn_down_after_the_last_poll_sample_is_still_a_teardown` and
`the_reconciliation_ors_it_does_not_overwrite_the_latch` are those two
properties, and the first also re-asserts that reconciling still loses to the
dir-full and suspend arms — the ordering is unchanged by it.

No constants are copied here, so this target has no equivalent of `test_943`'s
two greps. What it copies is the **order of the four arms** and the position of
the latch, so the Makefile guards those instead: it locates each marker in
`SCPIStorageSD.c` and **fails the build** unless the arms still appear as
dir-full → suspend → torn-down → card, the latch still sits inside the poll
loop between the `#690` early-exit and the arm that reads it, and the
reconciliation read still sits between that latch and that arm spelled as an
`||`. All three guards were proven to fire (a renamed arm, a reordered pair, a
deleted latch; a deleted, hoisted and assignment-rewritten reconciliation).

`test_1121_start_streaming_arm_cascade.c` covers the SIBLING of that cascade,
in the other file (issue #1121). `grep readyWait firmware/src` returns exactly
two functions — `SCPI_StorageSDBenchmark` above, and
`SCPI_StartStreamingClaimed` (`SCPIInterface.c`), which arms an SD write for a
streaming log and runs the textually identical poll. It was the one left
uncovered when #988 shipped: its post-loop cascade checked only
`StartupDirFull()` and `StartupDiskFull()` before falling through to a bare
`LOG_E("SD file not ready after %d ms")`, so a mid-wait teardown — a WiFi
FW-update, a bus-jam quarantine, or a power-state drop, none of which sets
either flag — burned the full 5 s and then told the operator only how long it
had waited. #1121 ports both arms across.

Same technique and same reason as `test_953`/`test_943`: `SCPIInterface.c` is
not includable on the host (established by `test_999`, which tried), so the
cascade, the poll loop and the reconciliation read are re-implemented against
injected values and the pre-/post-fix shapes compared on identical inputs.

**What is not a copy of the twin** is why this is its own file rather than
cases bolted onto `test_953`. This site has FIVE arms, because it also clears
and re-reads the #498/#851 disk-full flag, and both new arms go *below* it —
for the same reason they go below dir-full. `sd_card_manager.c`'s
`CHECK_DISK_FULL` free-space rejection (`:1860-1868`) raises `startupDiskFull`,
**then stores `MODE_NONE`**, then routes to `PROCESS_STATE_ERROR`, as one
refusal: structurally identical to the `#690` `OPEN_FILE` path. So
`diskFull && tornDown` is the *normal* shape of every real out-of-space
refusal, not a corner, and hoisting the latch above it would replace #851's
`%llu B free < %llu B floor` — the only message carrying the numbers — with
"retry", which will fail identically because the card is still full.
`disk_full_that_also_tore_the_arm_down_keeps_its_verdict` and
`recorded_disk_full_refusal_outranks_a_later_suspend` are the tests that fail
if anyone tries either reorder. The poll loop differs too: this site's
early-exit breaks on `StartupDirFull() || StartupDiskFull()` where the twin's
breaks on dir-full alone, and `the_loop_early_exits_on_either_recorded_flag`
pins that — asserting the *latch* rather than a verdict, because both flags are
sticky so a loop that ran on would still reach the same arm, and only the latch
shows the difference.

The headline property is the twin's, one dimension wider again: over the
sixteen cells of (dir-full × disk-full × suspended × torn-down), **exactly
three** move, and all three sit in the quadrant where nothing was recorded —
the only quadrant #1121 is allowed to touch. Every one of the other thirteen is
a verdict that some individually-plausible reorder would take out, and the file
header enumerates which reorder takes which.

No constants are copied here either, so like `test_953` this target has no
equivalent of `test_943`'s greps; what it copies is the ORDER, so the Makefile
guards that instead, in three parts mirroring the twin's three — the five arms
still in order in `SCPIInterface.c`, the latch still inside the poll loop
between the early-exit and the arm that reads it, and the reconciliation read
still between the two and still spelled as an `||`. All three were proven to
fire (seven mutations: a reworded arm, two reordered pairs, a deleted latch, an
early-exit with the disk-full term dropped, an assignment-rewritten
reconciliation, and a hoisted one), and each of the test's fifteen cases was
proven against a real mutation of the model (fourteen: both arms reverted
individually, all five hoists, a deleted and an assignment-rewritten
reconciliation, a latch that `break`s, a latch that fires unconditionally, both
one-sided early-exits, and a second `SD_SuspendReasonText()` sample).

Lengths are deliberately not measured here, matching `test_953`'s decision and
for the same reason (#1001 is the general mechanism; `test_1000` is the one
call site it exists for so far). The two messages #1121 adds were measured by
hand against Logger's effective 125-byte ceiling when the change was made — 118
bytes worst case for the reused `"Cannot start SD logging - SD suspended: %s"`
prefix, 116 for the new torn-down message — and those numbers are recorded at
the firmware site.

`test_1004_help_write_abort.c` covers `SCPI_Help`'s (the `HELP` command)
shared-response-buffer write-abort bound (issue #1004) — the third site of a
pattern whose other two fixes are #947/PR #992 for `SCPI_SysInfoTextGet`
(merged, `test_947_sysinfo_write_abort.c` above) and #995/PR #1008 for
`SCPI_GetCommandHistory` (`test_995_cmdhistory_write_abort.c`, this same
directory). Same technique as `test_943`/`test_953`: `SCPIInterface.c` is not includable on the host, so the test
re-implements the pre-fix and post-fix write **shapes** — the self-gating
`ScpiHelpWrite` helper's two guards (cumulative deadline, checked before each
transport call; short-write latch, checked after) — against an injected mock
clock and mock transport, then compares their verdicts. Unlike #995's test,
`SCPI_Help`'s write count is not pinned to a single firmware constant (it
depends on the registered command table's total text size), so the test uses
a representative write count from the issue's own measurement plus a sweep
over a range, rather than one pinned to a `#define`. The Makefile target
greps the three firmware constants (`SCPI_WRITE_MAX_RETRIES`,
`SCPI_WRITE_RETRY_DELAY_MS`, `SCPI_HELP_WRITE_BUDGET_MS`) plus the FreeRTOS
tick-rate/width assumption out of the real source and **fails the build** if
any has drifted.

`test_1000_sd_log_arm_budget.c` covers the LOG_E line emitted by
`SCPI_StartStreamingClaimed`'s `#942` refusal arm (issue #1000) — the one that
names *why* an SD-logging start could not arm the write. Its cause text is
`SD_SuspendReasonText()`'s return, or the call site's own fallback when that is
NULL, and Logger cuts the formatted line at `LOG_MESSAGE_SIZE - 3` = 125 bytes
and staples a CRLF onto the stump, so a cut message still looks well-formed.
The prefix used to be 88 characters, leaving 35 — less than the shortest of the
three reasons (46), so all three were cut and the 76-character quarantine
reason lost `SYST:STOR:SD:ENAble 1`, the command that clears a quarantine. The
fix shortens the prefix to 27.

Unlike `test_943` / `test_953` / `test_1004` this one models no *shape* — the
subject is a length — so instead of re-implementing a loop it reproduces
Logger's truncation for real (same `vsnprintf`, same bound, same clamp, same
CRLF fixup) and runs the actual strings through it, asserting the emitted bytes
equal the intended bytes. The headline is that the quarantine remedy survives
now and provably did not before.

Almost nothing here is a copy. The Makefile target **extracts**
`LOG_MESSAGE_SIZE` from `Logger.h`, *both* of `Logger.c`'s reservations (the
`vsnprintf` bound and the clamp — the arithmetic is split across the two
files), and the prefix plus the NULL fallback from `SCPIInterface.c`, into a
generated `gen_1000_log_budget.h`. So lowering the ceiling or growing the
prefix makes the test fail on the real values rather than ask to be updated.
Extraction has a failure mode a grep guard does not — finding *nothing*, which
would satisfy every length assertion while checking none — so each extraction
is checked non-empty and the prefix is round-tripped back into the source text
before the build proceeds.

The three `SD_SuspendReasonText()` strings are the one copy. They belong to
that function rather than to this call site, and #1001 is building the general
mechanism that measures them against every caller; until then the Makefile
greps each full `return` statement and fails the build on drift. The old
88-character prefix is kept in the test as a frozen historical control, so the
suite carries its own evidence that these assertions bite.

One thing this test pins that is easy to get wrong: the **NULL fallback fit**
under the old prefix (88 + 33 + 2 = 123). Only `SD_SuspendReasonText()`'s three
returns were cut. That matters because the NULL case is the one a casual bench
reproduction reaches first, so a complete-looking line there is not evidence
the bug was absent.
`test_985_suspend_reason_consistency.c` covers `SD_SuspendReasonText()` itself
(issue #985) — the function `test_953` only tests against NULL. Same
re-implementation technique as the two above, for the same reason. Until #985
it decided *whether* the SD stack was suspended from one pair of reads
(`app_SDCard_SpiOwnedByWifi()`, itself `wifiStream || fwUpdate || quarantined`,
then `SpiBusHealth_IsSdSuspended()`) and *which cause to name* from a second,
later pair — re-reading two of the composite's three terms, and returning the
third as an unconditional default. So a cause that ended between the two pairs
was reported as a different one: a WiFi firmware update that opened the gate
and finished before its own re-read produced "WiFi streaming owns SPI4 -
SYST:STR:STOP first", telling the operator to stop a stream that was not
running. That string reaches every #589 refusal (`SD:GET`, `SD:LISt?`,
`SD:CRC?`, `SD:DELete`, `SD:FORmat`, `SD:SPACe?`, `SD:BENCHmark`) via
`SYST:LOG?`. The fix takes one flat snapshot of all four flags — using the new
`app_SDCard_WifiStreamActive()` accessor so the composite is not called *and*
decomposed — and adds a fourth arm for the previously unnamed quadrant
(suspended, no owner in this snapshot).

The environment each shape runs against is a **timeline** per flag, not a bool:
a sequence of what successive reads observe. That is what lets a case say "the
FW update was over by the second read", which is the entire defect and which a
flat-bool fixture cannot express at all. Covered: both mislabels (a FW update
and a quarantine ending mid-call), the new fourth quadrant, the all-clear NULL,
the three inherited strings and their precedence pinned by identity/content/
length, and the headline — over all sixteen *stable* combinations exactly one
verdict moves, so the NULL boundary and the other fifteen messages are
unchanged. Staleness is explicitly **not** under test: the fixed function is
still a snapshot, and no critical section is added or asserted.

No constants are copied, but the *shape* is, so the Makefile guards it: the
target extracts the real function (comment lines stripped) and **fails the
build** unless it reads each of the four flags exactly once, calls
`app_SDCard_SpiOwnedByWifi()` zero times, and still tests the four arms in the
order quarantine → fwUpdate → wifiStream → suspended. Both halves were checked
by mutating the firmware and confirming the build stops.

`test_1056_wait_loop.c` covers `firmware/src/HAL/WaitLoop.h` (issue #1056) —
the single spin-then-`vTaskDelay(1)` wait loop that `spi_WaitStat`
(`UserSpi.c`), `uart_WaitSta` (`UserUart.c`) and `i2c_WaitMif` (`UserI2c.c`)
share. Like `AD7609Scale.h` it compiles the **real** header, with the three
things the drivers inject — the status read, the budget test, the yield —
supplied as mocks.

It replaces `test_913_spi_wait_stat.c`, which could only re-implement the loop
(none of the three drivers is includable on a host) and so proved the shape's
behaviour without proving the firmware still had that shape: deleting the
fresh status read at expiry, or moving the deadline test after the yield, left
it green. Splitting the loop into a header — #889's route, after a textual
shape checker failed through five generations — is what makes those mutations
turn this suite red. Seven are enumerated in the test's file header (the
seventh covering two spin-bound variants, one iteration shorter and halved,
for eight mutations in total), each verified to fail and then reverted.

Covered: the status is read (spin, then once more) before the budget is ever
consulted, and **again, freshly, at expiry** — so an operation that completed
while the task was preempted is a success however late it is observed, while
one still unmet at expiry is a genuine timeout; a wait entered with its budget
already spent does not sleep (`uart_WriteLocked` shares one budget across a
whole write, so this happens); exact read/yield counts at the spin bound and
one either side of it; the degenerate zero spin bound; and counter wrap. The
Makefile target carries **no grep guards** — with the loop shared there is no
copied constant left to pin, and each driver's own spin bound and budget are
ordinary tuning values this suite has no opinion about.

`test_json_string_escape.c` covers `firmware/src/services/JSON_StringEscape.h`
(issue #164) — the JSON string-escaping helper split out of `JSON_Encoder.c`
so it can be compiled and tested here with no board dependencies. Neither
field it protects (the WiFi SSID, and defensively the friendly device name)
is reachable via a real streaming session: `Json_Encode`'s one caller
(`streaming.c`) never includes `ssid_tag` or `friendly_device_name_tag` in
its field list, so there is no bench recipe that streams an SSID through the
encoder. This suite is the only place the escaping logic is exercised at
all. Covers: printable ASCII passthrough, the two JSON-structural characters
(`"` and `\`), the named single-character escapes (`\b\f\n\r\t`), `\u00XX`
escaping of every other non-printable byte (including 0x80-0xFF, since a raw
high byte would make the whole JSON stream invalid UTF-8), the `inLen` bound
(no over-read past a non-NUL-terminated source), buffer-too-small refusing
wholesale rather than truncating mid-escape, the exact worst-case sizing
`JSON_Encoder.c` allocates on its stack, and NULL/zero-size safety.

`test_995_cmdhistory_write_abort.c` covers `SCPI_GetCommandHistory`
(`SYSTem:LOG:CMDHistory?`, issue #995) — the second instance of the
`SCPI_SysInfoTextGet`/#947 shared-response-buffer write-abort defect class.
Like `test_943_bench_stall_bound.c` it does **not** include any firmware
source (`SCPIInterface.c` drags in libscpi, FreeRTOS and the whole
board/driver graph): the test re-implements the pre-fix and post-fix write
loop **shapes** against an injected mock clock and mock transport, and
compares their verdicts on identical inputs. Covers: a healthy host sees
byte-for-byte identical behavior; a fully-stalled host is bounded to one
retry budget instead of up to eleven (~1 s vs ~11 s); a transport that
drains at exactly the trickle rate needed to dodge the short-write guard on
every write (proving the cumulative deadline guard is load-bearing on its
own); the complementary mutation -- deadline guard present, short-write
guard removed -- against a fully-stalled host (proving the short-write
guard is *also* not redundant with the deadline guard, since the deadline
alone would let two full ~1 s writes through before refusing a third);
the tick-counter wrap in both guard paths; and the zero-history early
return spending no budget at all. Three firmware
constants are a copy here too, grepped out of `SCPIInterface.c` by the
Makefile target (plus the same `configTICK_RATE_HZ` /
`configTICK_TYPE_WIDTH_IN_BITS` assumption checked against
`FreeRTOSConfig.h`) so a stale copy cannot pass silently.
`test_947_sysinfo_write_abort.c` covers the shared-response-buffer hold inside
`SYSTem:INFo?` (`SCPI_SysInfoTextGet`, issue #947). Same situation as #943:
`SCPIInterface.c` is not includable on the host, so the test re-implements
`SCPI_WriteWithRetry`'s loop and the fix's two guards (short-write abort,
cumulative deadline) against a mock clock and mock transport, and compares
pre-#947 / post-#947 / a "guard 1 only" mutation on identical inputs. The
central claim it proves: the short-write check alone does **not** bound the
hold — a transport that always eventually accepts every write, but only after
consuming most of its own retry budget each time, never trips it, and reaches
the same ~90 s-class hazard the old code had. Only the cumulative deadline
(`SCPI_SYSINFO_WRITE_BUDGET_MS`) catches that shape. Also covered: a healthy
host sends every write with zero delay in both the old and new shapes (no
reply-content change), and the deadline's tick-counter-wrap safety.

Three firmware constants are a copy here (the two shared `SCPI_WriteWithRetry`
retry constants, plus the new per-callback budget). The Makefile target greps
all three out of `SCPIInterface.c` and **fails the build** if any drifts.

`test_958_sd_benchmark_filename_collision.c` covers the *filename* the same
command builds (issue #958) — third suite on `SCPIStorageSD.c` and, for the
same reason, the same technique: the name generation is re-implemented against
injected tick values rather than included. Until #958 the scratch name came
from a **16-bit** slice of the tick (`benchmark_%d.dat`, `tick & 0xFFFF`), so
it repeated every 65536 ticks — 65.5 s at the 1 kHz tick — and the open it is
armed against truncates, so two benchmarks that far apart destroyed the
earlier one's file with no error and no log line. The fix uses the tick whole and
pairs it with a per-boot sequence (`benchmark_%lu_%lu.dat`).

The **sequence** is what makes the name unique within a boot: `gBenchNameSeq`
is advanced once per named run and never reset while the board is up. The tick
alone cannot do it, and this suite's first revision said it could — `TickType_t`
is 32-bit here, so it wraps after 49.7 days of uptime and two runs exactly one
wrap apart would share a value. Qodo found that on the PR's first review. What
the original argument does establish, and it still holds, is the narrower claim
that *consecutive* runs cannot share a tick: the callback's last step is a
drain-and-close wait whose loop cannot exit without entering (the
`mode = MODE_NONE` + `UpdateSettings()` above it forces the manager to DEINIT,
and `IsIdle()` is IDLE-or-INIT only), so every run costs at least one
`vTaskDelay(10)` — and the `testInProgress` interlock stops the next run from
naming its file before this one returns. That says nothing about two runs a
wrap apart. The tick stays as the leading field because the companion test
reads it, and its advance is the arm that discriminates pre-#958 firmware.

Covered: the headline wrap collision (pre-fix names equal, post-fix distinct,
swept over several bases and several whole multiples of the wrap), injectivity
over a boundary-value tick table, the `benchmark_*.dat` prefix/suffix contract
the python suite's snapshot-and-diff depends on, and that the widened field
still fits `SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX` without truncation (a cut
name could collide again — the worst case is now 35 characters of 40). Then the
49.7-day wrap itself: same tick, different sequence, distinct names. That case
is the mirror of the headline one — there the sequence is held fixed so only
the tick can separate two names, here the tick is held fixed so only the
sequence can, and neither case can pass by measuring the wrong field. Last, the
ordering: a counter advanced *then* formatted, driven through a wrapper rather
than by injecting a sequence, because an injected value cannot be stale.

Not covered, deliberately: the reboot half of #958. A reboot restarts the
sequence at 1 and the tick at 0, so neither field distinguishes one boot from
another and a post-reboot run can land on a pre-reboot file's name. Being
precise, because an earlier revision of this paragraph was not: it is **not**
that every boot's first run shares one name. The tick is sampled at *naming*
time, not at boot, so two first-runs collide only when they arrive at the same
post-boot offset — `benchmark_5000_1.dat` and `benchmark_10000_1.dat` are
different names. A coincidence nothing prevents, which is all the defect needs.
No counter held in RAM can close it; only asking the card can.

It is **not** pinned as a test case. A review round added one that compared two
calls to the same pure helper with identical arguments and claimed it would
fail once the follow-up lands; the pre-merge audit threw it out, correctly. It
could not fail for any implementation, and the follow-up resolves the candidate
path inside the SD task without ever reaching that helper. A green case a
maintainer reads as "the boundary is still guarded" is worse than no case.
Closing that
needs the candidate stat-ed before it is armed, which cannot be done in
`SCPI_StorageSDBenchmark` — the FAT volume is mounted only inside an SD-task
session and unmounted at the end of one, so a stat from that callback fails
with an unmounted-volume error rather than "absent". See the file header for
the exact error/line citations; the follow-up on #958 tracks it.

Eight greps guard this target. Three are about the text being right: the
post-fix format expression must be present (matched with newlines squashed,
since it wraps across two lines), the field-length constant must still be 40,
and the masked pre-fix form must **not** be back (a suite whose premise is "the
mask is gone" has to fail if it returns). Five are about the sequence field,
which a format pin alone would only prove is *present*: the counter must be
advanced once per run, the advance must happen **before** the format, it must
never be assigned anywhere but its definition (a reset reopens the collision),
the local copy that carries the advanced value into the format call must
itself be assigned exactly once outside its own declaration (otherwise a
second write to that copy — after the advance, before the format — defeats
the order pin while leaving the two lines' positions it checks unchanged),
and the tick-only form must not return either.

The order pin exists because the pre-merge audit reproduced a swap of those two
steps passing every other guard and the whole host suite, while every name
carried the counter's initial value — the field present and doing nothing.
CASE 6 drives the same property through a wrapper that advances a counter and
then formats, so the requirement is expressed in the test as well as in a grep.

`test_999_scpi_context_storage_isolation.c` covers `CreateSCPIContext()`
(`firmware/src/services/SCPI/SCPIInterface.c`, issue #999): USB and TCP used
to be handed the SAME file-scope input-buffer and error-queue arrays, so
their independent parse/error-FIFO cursors clobbered each other's in-flight
commands and queued errors. `SCPIInterface.c` itself is not includable on the
host (same reason as `SCPIStorageSD.c` above, worse: 42 direct includes
spanning Harmony PLIB, the USB HS and WINC WiFi drivers, and FreeRTOS's
MIPS-specific port layer — confirmed by trying), but the vendored libscpi
sources that implement the actual clobber mechanism (`parser.c`/`fifo.c`/
`error.c` + their internal dependents) are portable C with zero FreeRTOS/
Harmony dependency, and this target links the REAL production libscpi
against a minimal harness. Part A reproduces the bug against real fifo/
error/parser code with storage deliberately shared the old way; Part B/D
prove the fix's shape (separate storage, no cross-talk) — but neither part
ever calls the real `CreateSCPIContext()`, since it isn't linked in. Part C's
Makefile guards therefore grep the real sources to pin that the fix's shape
(`ScpiContextStorage`, per-transport instances in `UsbCdc.c`/
`wifi_tcp_server.c`) still exists.

That gap — asserting shape via declarations while never executing
`CreateSCPIContext()`'s body — was exploited by round 2 of an adversarial
audit: reassigning the `storage` parameter to a function-local instance
inside the body reintroduces #999's exact bug without touching any
declaration, signature or caller, so it passed every original guard. A
round-2 fix added three inline Makefile greps against the body text (forbid
reassigning `storage`, forbid a local `ScpiContextStorage` instance, require
`storage->inputBuffer`/`storage->errorQueue` literally present) — but an
independent round-3 counter-audit defeated all three (an aliased pointer
with the real `storage->` text surviving only in a nearby comment; a
correct `SCPI_Init()` call followed by code that re-seats `buffer.data` and
calls `SCPI_ErrorInit()` again onto shared storage; splitting the
reassignment across two physical lines to dodge a single-line grep) and
found three false positives against legitimate code (a defensive NULL
check; a comment mentioning "ScpiContextStorage instance"; writing *through*
the pointer via `*storage = ...` rather than reassigning it).

`check_999_createscpicontext_wiring.sh` (round 3, current) replaces those
inline greps with a dedicated script: it bounds the extracted body to
`CreateSCPIContext()`'s own closing brace (not "signature to EOF"), strips
comments and flattens the body before any keyword search, scopes the wiring
check to the actual `SCPI_Init()` call's own argument text rather than
"anywhere in the body", and adds two checks forbidding the body from
touching `.buffer.data` / `error_queue` or calling `SCPI_ErrorInit()`
directly at all — closing the "correct call, then re-seat afterward" bypass
that the round-2 checks had no way to see. Mutation-proven against all of
the above (11 cases: the original reassignment, all three round-3 bypasses,
two more probes, and the three false-positive cases, all verified to fail
or pass as intended). See the Makefile's `SCPI999_BIN` comment and the
script's own header comment for the full account, including why linking
`SCPIInterface.c` itself was tried first and ruled out, and what a textual
guard still does not establish.

`test_1039_log_message_budget.c` covers four more `LOG_E` messages cut by the
same `Util/Logger.c` message frame `test_1000_sd_log_arm_budget.c` measures
#1000's site against (issue #1039): the `#716` clock-mismatch warning in
`app_freertos.c`, the `CONF:ADC:CHAN` not-addressable refusal in `SCPIADC.c`,
and the two `#589` SPI4/SD-card hints in `wifi_manager.c`. Same technique —
mirror `LogMessageFormatImpl` (real `vsnprintf`, same bound, same clamp, same
three-branch CRLF fixup) and run the real texts through it at their worst-case
substitution, asserting the emitted bytes equal the intended bytes. It is
independent of `test_1000`'s target: different sites, its own extraction, its
own mirror, so a mistake in one does not become the other's baseline.

None of these four formats ends in CRLF, which makes the boundary simpler than
#1000's: the fixup always appends a fresh CRLF, so there is no degenerate
window and the first byte past 125 is a byte of the message.

It also carries the four **pre-fix** texts as frozen literals (315, 181, 139
and 139 bytes at worst case) and asserts each was cut and lost its remedy —
without that half every assertion would pass just as happily on a tree where
#1039 was never fixed. Proven by reverting one real message in the tree: five
of the eight tests then fail, naming the site, its byte overage and the lost
remedy.

Like `test_1029`, it does not grep-and-copy its firmware constants.
`gen_1039_log_budget.py` **extracts** them at build time — `LOG_MESSAGE_SIZE`,
both of `Logger.c`'s reservations, and all four live format strings — anchoring
each site on the CODE that gates it rather than on its message text (a re-word
must re-*measure*, not fail the build), requiring that anchor to be unique,
refusing a literal run not followed by `,` or `)` (a fragment would understate
a message's length and pass everything), and pinning each site's conversion
signature so a changed substitution count re-derives the worst case instead of
being measured with stale arguments. It **fails the build** with a named
diagnostic on any of it. It shares exactly one thing with
`tools/lint/log_budget.py`, and the split is load-bearing in both directions
(the unqualified “shares nothing with the gate” claim this paragraph used to
make was refuted by the #1110 r4 audit, and the generator's own header records
what it cost):

* **The measurement is NOT shared, and must never be.** The gate *models*
  truncation — fixed bytes plus a conservative per-specifier width. This
  test's whole value is that it runs the real strings through the real
  `vsnprintf` and the real clamp instead. Two independent models of one thing
  is the point.
* **The ceiling IS shared, and must be.** `LOG_MESSAGE_SIZE - 2` and
  `min((LOG_MESSAGE_SIZE - 3), …)` are not a model of anything — they are two
  integers transcribed out of `Logger.c`, so two readers can only agree or be
  wrong. When the reader existed twice they disagreed by 10 bytes on
  `min((LOG_MESSAGE_SIZE - 3) - 10, size)` with nothing comparing them, so the
  independence bought divergence and no detection. `gen_1039_log_budget.py`
  now imports it, and there is one of it.

`test_1112_scan_list_snapshot_race.c` covers `MC12b_ComputeScanList()`
(`HAL/ADC/MC12bADC.c`) and the mask form of `ADCChanEnableSetClaimed()`
(`services/SCPI/SCPIADC.c`), issue #267 / PR firmware#1112 round 3. Neither
is host-includable (Harmony's `configuration.h`/`definitions.h`, FreeRTOS,
libscpi and the board graph), so this follows `test_985`/`test_953`/`test_943`:
both the READ shape and the WRITE shape are re-implemented against an
injected **writer-progress schedule** (how many of the writer's ascending
per-channel stores had landed at each reader read), and their resulting scan
masks compared. Until this fix, `MC12b_ComputeScanList` read each channel's
`IsEnabled` flag inline with no lock, while `ADCChanEnableSetClaimed`'s
bulk-mask form wrote up to 16 of those flags one store at a time — so
`CONF:CAP:JSON?` on one SCPI transport could report a scan list (and derived
per-channel `scan_offset_ticks`) describing a channel combination a
`CONF:ADC:CHANnel <mask>` command on the other transport never actually
commanded.

The fix is two matching critical sections — the reader snapshots every
`IsEnabled` under one `taskENTER_CRITICAL()`/`taskEXIT_CRITICAL()` before
building the mask, and the writer stages its per-channel targets, then
applies them all under one matching section — the same "neither half is
sufficient alone" pairing this codebase already uses for the MC12b
CalM/CalB pair (#1048/#1054) and the AD7609 Range (#1086). The suite proves
that pairing is necessary, not just sufficient: it sweeps all four
reader/writer combinations (inline read × torn write, snapshot read × torn
write, inline read × atomic write, snapshot read × atomic write) and shows a
non-commanded mask is reachable in the first three and structurally
impossible only in the fourth — so a reader-only or writer-only fix would
leave this suite red rather than quietly narrowing the window. Also covered:
both of the audit's concrete scenarios (`CONF:ADC:CHAN 1`→`2` and `CONF:ADC:CHAN
3`→`514`), a stable-configuration regression (both shapes must agree exactly
when nothing races), and that both shapes read each channel's flag exactly
once (unlike #985's per-flag timeline, no flag here is ever reread within one
call — what varies is only *when*, relative to the writer, each of several
different channels' single read lands).

No constants are copied, but the shape is, so the Makefile guards both
halves independently: it fails the build unless `MC12b_ComputeScanList`
touches `pRt->Data[]` exactly once (inside the section, feeding the local
snapshot) with the mask built from the snapshot afterward, and unless
`ADCChanEnableSetClaimed`'s mask form stages into `maskTargets[]`/
`maskValues[]` outside its section and applies them together inside it,
leaving the four single-channel stores (already atomic — one aligned `bool`
store on PIC32MZ) untouched and outside either section.

`test_924_sd_manifest.c` covers the per-session SD integrity manifest (#924):
one file per streaming session, one line per stream file,
`<name>,<bytes>,0x<CRC32>`, with the CRC accumulated over the WRITE path as
the bytes go out rather than recomputed afterwards.

Like `test_ad7609_scale.c` and `test_json_string_escape.c` — and unlike the
re-implementing `test_943` / `test_953` family — it compiles **real firmware
text**: `firmware/src/Util/SdManifest.h` directly (the two pure operations
were split out of `sd_card_manager.c` precisely so this was possible; that
file drags in Harmony, FreeRTOS, FatFs and the whole board graph) and
`firmware/src/Util/CRC32.c` linked in, which needs no stub because it
includes nothing but its own header.

Three claims:

- **The accumulation model is exact.** `CRC32_Init` + N×`CRC32_Update` +
  `CRC32_Finalize` over *any* chunking equals `CRC32_Compute` over the
  concatenation — checked at the real write sizes (1 sector, the extract
  sizes, the largest measured 444-byte #824 header, a mid-sector prime) and
  at every length 0..300, not sampled. This is what makes "the manifest's CRC
  == `zlib.crc32` of the downloaded file" true, which is #924's headline
  acceptance criterion.
- **It really is zlib's CRC-32**, pinned against *external* vectors
  (including the CRC catalogue's `"123456789"` → `0xCBF43926`). Both sides of
  the acceptance comparison are `CRC32.c`, so comparing it to itself would
  pass however wrong it is. Worth noting from the mutation run: making
  `CRC32_Update` restart from `CRC32_Init` each call leaves `zlib_vectors`
  **passing** — a vectors-only suite would have called that firmware correct.
- **The line and name rendering**, which is a wire contract with the
  companion bench test's parser, so it is pinned literally: exact format,
  zero-padded 8-digit hex, a 64-bit byte count (a `%u` there would wrap
  exactly the >4 GB file splitting exists for), all-or-nothing truncation,
  and that `"DAQiFi"` is not treated as a prefix of `"DAQiFi2"`.

What it cannot see is whether the firmware still *calls* any of it. The
Makefile target therefore grep-guards `sd_card_manager.c` and fails the
**build** if that file stops folding the running CRC in `SDCardWrite()` — its
single write funnel — or stops rendering lines through
`SdManifest_FormatLine` / `SdManifest_RelativeName`. The rest is the bench
test's job (`test_924_sd_manifest.py` in `daqifi-python-test-suite`).

`test_998_start_streaming_claimed_order.c` covers the claim/arm/refusal/poll
order of `SCPI_StartStreamingClaimed()`'s SD-logging arm in
`firmware/src/services/SCPI/SCPIInterface.c` (issue #998). Like `test_943`
and unlike the header-only suites it includes no firmware source --
`SCPIInterface.c` is 8,705 lines and pulls in FreeRTOS, Harmony PLIBs, the
WINC driver, nanopb and libscpi, so it is not host-includable -- and the
function itself is ~1250 lines with more than twenty return sites. What runs
is a MODEL of the ~30-line slice from `sd_card_manager_TryClaim()` to the head
of the readiness poll, exercising three orderings that were each a real bug:
a refused arm returns *before* the poll (#942/#974, or the poll burns its full
500 iterations blaming the media); the refusal branch clears `mode` *before*
releasing the claim (#955/#963, or the clear is an unowned write that lands on
whichever transport claimed in the gap); and the claim is taken exactly once,
*before* `mode = MODE_WRITE` and the arm (#836, or a concurrent `SD:GET`'s
`MODE_READ` is silently overwritten). Each is asserted against a recorded
event trace, and each has a committed WRONG-order variant that is *required*
to fail the corresponding assertion -- plus a cooperative two-owner race sweep
that offers a competing SCPI transport the CPU at every step boundary.

What it explicitly does **not** establish: it is not the real function, it is
not concurrency (no scheduler, no preemption -- a model of a race can show an
ordering is unsound, never that one is safe on PIC32MZ), and it does not
establish the census of arm sites. Because it models rather than includes, the
Makefile pins the real slice with a **sha256 of its raw bytes** between two
named anchor lines -- nothing stripped, nothing normalised, so a reworded
comment or a reindent fires it too -- and fails the
build with four distinct messages -- anchor missing/duplicated, anchors out of
order, `sha256sum` absent, or the code changed. The hash is a tripwire asking
for a review, not a verdict that the code is right; a textual check of the
ordering itself was deliberately *not* added:
`tools/lint/scpi_sd_arm_path.py` had exactly that for exactly this site, and
#976 removed it after three review rounds showed how an honest refactor
defeats it.

`test_1029_sd_card_manager_log_budget.c` covers three `sd_card_manager.c`
`LOG_E` messages whose tails — and so whose operator-facing remedies — were
being cut by `Util/Logger.c`'s 128-byte message frame (issue #1029, the twin of
#1000). `LogMessageFormatImpl` bounds `vsnprintf` at `LOG_MESSAGE_SIZE - 2` and
then clamps the reported length to `LOG_MESSAGE_SIZE - 3`, so anything longer
than 125 formatted bytes loses its END, silently. The test mirrors that function
— real `vsnprintf`, same bound, same clamp, same three-branch CRLF fixup — and
runs the real message texts through it at the worst-case substitution (the
longest `bucketPath` `sd_BuildBucketPath` can build from a maximum-length SD
directory), asserting the emitted bytes equal the intended bytes and that each
message's remedy survives.

It also carries the three **pre-fix** texts as frozen literals and asserts they
do NOT survive the same mirror — 149, 298 and 192 bytes against the 125-byte
ceiling. That half is what gives the test the ability to fail: without it every
assertion would pass just as happily on a tree where #1029 was never fixed. The
per-site detail matters and is asserted individually — only site 2 lost every
word of its remedy; site 1 kept the first of its two clauses and site 3 kept the
first of its two *causes*, emitting what reads like a complete, confident
diagnosis of the wrong problem.

Unlike `test_943`/`test_953`/`test_1004`, this one does not grep-and-copy its
firmware constants: a multi-line concatenated C string literal cannot be pinned
by a `grep -qE '#define ...'`, and a "does it still say X" grep on a *message*
would be the wrong guard anyway — rewording a message should re-measure it, not
fail the build. So `gen_1029_log_budget.py` **extracts** everything at build
time instead (`LOG_MESSAGE_SIZE`, both of `Logger.c`'s reservations, the SD
directory/bucket constants, `sd_BuildBucketPath`'s format string, and the three
live `LOG_E` format strings), anchoring each message on the statement that
FOLLOWS it and round-tripping every literal back into the source bytes. It
**fails the build**, with a named diagnostic, on anything it cannot find, finds
twice, or cannot reproduce byte-for-byte.

`test_1141_hex_record_upper_panel_error.c` is the first **bootloader**
coverage in this suite -- everything above tests `firmware/src`. It covers
`APP_ProgramHexRecord`'s per-chunk address bounds test in
`bootloader/.../framework/bootloader/src/nvm.c` (issue #909, PR #1141).
`#909` narrowed the bootloader's erase to the lower program-flash panel only
(so an in-app update stops destroying the NVM settings pages), but left
`APP_ProgramHexRecord`'s existing "make sure we are not writing boot area and
device configuration bits" bounds test as the only thing standing between a
record and an unerased write: a record whose address was in the *upper*
panel -- still application code space, just the half no longer erased -- took
the exact same silent-skip path as a genuine boot-area/config-word record,
and `PROGRAM_FLASH` still ACKed it, so an oversized or hand-built `.hex`
could silently corrupt the image while reporting a clean update. Confirmed
independently by two adversarial-audit hunters approaching from opposite
directions (a required constant reading blank, a required function reading
blank at boot).

The fix adds a third branch: an address still inside the application's 2 MB
program-flash span but above the erased window now fails the record
(`HEX_REC_PGM_ERROR`, so `PROGRAM_FLASH` sends no ACK) instead of being
silently dropped, while an address genuinely outside that span (boot flash /
config words) keeps the original skip-and-succeed path unchanged (issue
#764's contract, which this fix must not touch).

Like `test_998`, `nvm.c` is not host-includable -- it pulls in
`peripheral/nvm/plib_nvm.h`, `system/devcon/sys_devcon.h`,
`peripheral/int/plib_int.h` and `<sys/kmem.h>`, none of which exist outside
the MPLAB X / XC32 install -- so the address classification is modelled as a
pure function. Unlike `test_998`, the boundary *constants* are not copied:
`system_config.h` (same directory as `nvm.c`) has no hardware `#include`s at
all, so this test includes it -- and the hardware-free `nvm.h` -- directly
for the real `APP_FLASH_BASE_ADDRESS` / `APP_FLASH_END_ADDRESS` /
`APP_FLASH_PFM_END_ADDRESS` and the real `HEX_RECORD_STATUS` enum. The
Makefile guards pin that `nvm.c`'s real branch structure (the new `else if`
condition, its `return HEX_REC_PGM_ERROR`, and that the original
boot-area/config-word skip branch is still present exactly once) still
matches what the model assumes, and that `system_config.h` still defines
`APP_FLASH_PFM_END_ADDRESS` as `(APP_FLASH_END_ADDRESS +
APP_FLASH_UPPER_PANEL_SIZE)`.

`test_1198_bootloader_drop_rejected_frame.c` is the second bootloader test,
and unlike `test_1141` it compiles and **runs the real code**:
`Bootloader_ProcessBuffer` and `Bootloader_BufferEventHandler` from
`bootloader/.../framework/bootloader/src/datastream/datastream.c` (issue
#1198). Before #1198, a `PROGRAM_FLASH` frame whose `APP_ProgramHexRecord`
result was not `HEX_REC_NORMAL` (a bare `break`), and any unknown command
(`default:`), left `currentState` at `PROCESS_COMMAND`. `Bootloader_Tasks`'
`PROCESS_COMMAND` case is one call to `Bootloader_ProcessBuffer`, so the same
frame was dispatched on every pass: the frame's earlier records were
re-programmed each time with no erase, and the device never read the host's
retry, until a USB reset. The fix sets `BOOTLOADER_GET_COMMAND` in both arms,
so the frame is dropped with no ACK and the reader re-arms.

`datastream.c`'s vendored Harmony headers are host-compilable except two
(`<sys/kmem.h>` and `system/reset/sys_reset.h`), which `stubs/btl_1198/`
replaces. As with `test_1217`, the vendored code is its own translation unit
built with warnings off (`test_1198_datastream_uut.c`), which also holds the
stubs (`APP_ProgramHexRecord`'s result is injected) and mirrors of the
`Bootloader_Tasks` transitions around the dispatch, because `bootloader.c`
itself is not host-compilable. Covers: every non-`NORMAL` result and unknown
commands go to `GET_COMMAND` with no response queued and are dispatched once;
an accepted `PROGRAM_FLASH` still ACKs; the other commands keep their
transitions; no command byte (all 256, accepted and rejected) is dispatched
twice; and, end to end through the real framing parser, the host's retry after
a dropped frame is read cleanly and processed.

The Makefile adds two build-time guards. It pins that `bootloader.c`'s
`PROCESS_COMMAND` case is still the single call that sets no state of its own,
since the replay model depends on it. It also builds the same test against a
copy of `datastream.c` with #1198's two `GET_COMMAND` lines deleted, which is
exactly the pre-fix behaviour, and **requires that build to fail**. The copy
must differ by exactly those two lines, so a refactor that moves them breaks
the build loudly instead of quietly testing an unmutated copy.

`test_981_sd_failnext_hook.c` covers the one-shot arm/consume contract behind
`SYSTem:STORage:SD:FAILNext` (issue #981) — a bench/test-only hook that forces
ONE real SD write, issued during the next teardown drain, to fail once, so the
write-failure accounting paths fixed by #825/#838/#915/#979 can be
regression-tested without running the bench card out of space.
`sd_card_manager.c` is not includable on the host (FreeRTOS + Harmony's
`SYS_FS` + the whole SD state machine), so — same technique as
`test_943`/`test_953` — this re-implements just the flag/consume shape against
a mock and the Makefile greps the real source for four properties the model
depends on: the flag's declaration, the POSITION (not just presence) of the
critical-sectioned test-and-clear and its `currentProcessState ==
UNMOUNT_DISK` safety gate at the consume site, the `#409` reset-scrub landing
immediately before the `isInitDone` guard, and the setter being a plain store
with no critical section of its own (the atomicity argument the firmware PR's
design review settled). Any of the four moving fails the **build**, not just
the test. Covers: starts disarmed, arm-then-consume is one-shot,
disarm-without-consuming leaves the next write clean, re-arming after a
consume works again, and disarming an already-idle hook is a no-op.

The consume-site guard checks POSITION rather than four independent
presence-only greps because an adversarial audit on PR #1013 found the
presence-only version could not fail on two real mutations of the source:
moving `taskEXIT_CRITICAL()` to before the armed test (every token still
present, atomicity destroyed), and flipping the real
`injectWriteFailure = true;` to `= false;` (a token the old guard never even
looked for). `test_981_sd_failnext_real_consume.head.c` / `.tail.c` close the
remaining gap a textual check — however positional — cannot: the Makefile
splices **all of `SDCardWrite()`**, signature through closing brace, verbatim
out of the real source and into a tiny compiled-and-RUN harness (no-op
critical-section and `LOG_E` stand-ins, the five `gSDCardData` fields the
function touches, and a **mock `SYS_FS_FileWrite` that counts its calls** and
returns a byte count that is never `-1`). Nothing about the function is
hand-typed there.

It asserts the EFFECT, on two observables: **fired** → the function's real
`int` return is `-1` **and zero calls reached the filesystem**; **not fired**
→ the return is the mock's byte count **and exactly one call** did. Its first
case is a control that asserts the write *is* reachable, so the "zero writes"
assertions cannot pass vacuously. Covers: the `injectWriteFailure` mutation
above, the `UNMOUNT_DISK` gate itself (armed-but-elsewhere must not fire, and
the write must go through untouched), one-shot consumption, and an arm that
survives a refused attempt firing at its next opportunity.

That whole-function splice is round **three** of the same defect. Round two
extracted only as far as `taskEXIT_CRITICAL();` and let the tail close the
fragment with a hand-written `return injectWriteFailure;` — so the payload
(`if (injectWriteFailure) { LOG_E(…); writeLen = -1; goto __exit; }`, the real
write it must skip, and `__exit: return writeLen;`) was never compiled or run,
and the assertion was on a **local bool**: the same proxy-not-effect shape the
first two rounds were spent on. Deleting **only** the `goto __exit;` from the
real source left all eight binaries green while, on hardware, the hook cleared
its arm, logged "consumed", set `writeLen = -1`, then fell through into the
real write, which succeeded and overwrote it — fault injection entirely dead,
a "failed" write silently succeeding, nothing red anywhere. That mutation now
fails this binary with the return value and the write count in the message.
Its build-time sanity check on the extraction is deliberately a loose bound
(a plausible line count, last line `}`) rather than an exact one, because an
exact count would fail the *build* on the very mutations this binary exists to
catch by *running* the code — turning a precise behavioural verdict back into
a text-shape one.

It still does not attempt the ordering mutation — a single-threaded host run
cannot observe a concurrency property — which stays the positional grep's job.

None of this exercises the real device or hardware timing. Only two of
`SDCardWrite()`'s five call sites may consume a given arm in practice — the
two that run inside a teardown already in progress — by design (the other
three can trigger the pre-existing `ERROR → UNMOUNT_DISK → INIT →
OPEN_FILE(WRITE_PLUS)` remount, which truncates the log file; see
`gFailNextWrite`'s block comment in `sd_card_manager.c`). Real-hardware
validation of the SCPI-to-drain path is `test_981_sd_failnext_hook.py`
(daqifi-python-test-suite)'s job.
`test_970_encoder_consume_accounting.c` covers issue #970 (the caller-side
loss-accounting contract for `streaming.c`'s `encoded == 0` arm, and
`JSON_Encoder.c`'s DIO element commit loop). Neither `streaming.c` nor
`JSON_Encoder.c` is includable here (FreeRTOS/libscpi/the whole board
graph), so — like `test_943_bench_stall_bound.c` — this file re-implements
the relevant loop SHAPES (old vs new) against injected mocks and compares
their verdicts. The Makefile target greps both real sources for the three
guarantees the re-implementation depends on and fails the build if any has
drifted; see the Makefile comment above `$(BIN970)` for exactly what. Covers
two things: (1) the pre-fix booking arm fabricated an `EncoderDroppedSamples`
increment on every zero-byte return regardless of whether anything was
actually lost — a sustained buffer-full condition inflated it without bound
while the post-fix arm books only the event, and a real loss (the JSON
oversize-sample drop arm) is still counted, via the new
`Streaming_ReportEncoderSampleLoss()` entry point; (2) the pre-fix DIO loop
committed an element's bytes before checking whether the queue pop that was
supposed to remove it actually succeeded — under an (currently latent) "pop
failed but the element is still there" failure mode this let the loop
re-commit the same undying element every remaining iteration of a call,
bounded only by buffer space; the post-fix loop commits an element only
after its pop actually succeeds.

`test_1152_usecal_type_trust.c` covers `ADCUseCalSetClaimed()`
(`services/SCPI/SCPIADC.c`) -- the body of `CONF:ADC:USECal` -- and the
`DaqifiSettings` record it carries from `daqifi_settings_LoadFromNvm()` to
`daqifi_settings_SaveToNvm()` (PR #1152, the follow-up to #1148).

#1148 reordered that body to validate -> apply -> persist, so the calibration
coefficients are installed into the live runtime array before the selector is
written, and a reload that fails can no longer leave a stale selector
persisted. Its promise is that the save is then the only step left that can
fail, and only for a reason no caller argument can provoke -- a flash fault.
A blind-leg review found that was not true. `DaqifiSettings` is `{ checksum[16],
type, settings }` and **both** integrity checks cover the payload only
(`CRC32_Compute(&(...settings), dataSize)`, and the legacy MD5 fallback the
same way), while `LoadFromNvm` copies the **whole** stored record out once the
payload validates. So `type` is whatever bytes are physically at that flash
address, and `SaveToNvm` dispatches on it.

Two outcomes, and the second is worse. An **out-of-enum** type hits
`default: return false` before any flash I/O, so the command answers -200 --
but the install has already happened, and `USECal?` still reports the old
selector while acquisition converts against the new bank. An **in-enum but
wrong** type (1, 2 or 3) takes a *real* arm: it erases and rewrites a
*different* page -- the WiFi settings, or a calibration bank -- with the
TopLevelSettings image and a checksum computed over that bank's span, and
returns **OK**. Type 2 is the factory bank, so `USECal 0` can destroy the very
coefficients it was asked to select, silently. Neither needs faulty hardware
and both repeat on every call against that record. The fix is one line,
immediately after the load: `tmpTopLevelSettings.type =
DaqifiSettings_TopLevelSettings;` -- the pattern `SCPI_SaveAutoPowerOnUsb`,
`SCPI_SaveDataPrecision` and `SCPI_SaveDeviceName` (`SCPIInterface.c`) already
follow at the three other sites that reuse a loaded struct for a save.

Same technique as `test_1112` / `test_985` / `test_943` and for the same
reason -- neither `SCPIADC.c` nor `daqifi_settings.c` is host-includable -- so
the load/install/save shape is re-implemented against an in-memory NVM and the
pre-/post-fix shapes compared on identical fixtures, one binary carrying both.
The **checksum is not re-implemented**: `Util/CRC32.c` includes only its own
header, so this target links the real one, which is what makes "the record
validates and the type is still wrong" a demonstration rather than an
assumption.

Covered: the premise itself (moving `type` does not move the CRC, moving a
payload byte does); both defect shapes asserted as shapes, not as error
returns -- the out-of-enum one pinned to *zero* erases and *zero* writes, which
is what distinguishes it from #1148's accepted flash-fault residual; all 256
single-byte stored values plus three wide ones; and four regressions that must
**not** move -- a healthy record is byte-for-byte identical in both shapes,
#1148's own gate still refuses a bad bank before installing or persisting, the
flash-fault residual behaves identically before and after, and the raw-mode and
out-of-range returns still touch no NVM. The headline is `test_1112`'s: over
the full (stored type x value x bank validity x erase fault x write fault)
matrix the two shapes differ in **exactly** the cells where the stored type is
wrong and the run reached the save.

Rounds 2-10 moved this well past that original shape. The order as of round 10
is RAW-MODE-CLEAR (ruling 9=A: USECal 0/1 always leaves raw output mode,
unconditionally, before any step that can fail) -> load -> normalize ->
validate -> save -> install, and install is no longer unconditional on a
save failure: an earlier revision of this file said "load -> normalize ->
install -> save **in that order**", which was the round-1 shape and stopped
being true once the save was moved ahead of the install (round 2) to close
the #1148 follow-up this file is named for.

On a reported save failure, the function re-reads the committed record
*twice*, and round 10's fix is that **both** reads now classify by the same
selector field (`calVals`) that `daqifi_settings_TopLevelMatchesCommitted`
itself compares -- not just "is a record present". That gives three cases
rather than two:

  * a valid record naming the INTENDED selector -- the write LANDED and only
    the readback comparison (against the shared staging buffer) was
    corrupted by a concurrent writer; install, so live and stored agree;
  * a valid record naming a DIFFERENT selector -- some other write (or the
    surviving old one, on a write-protected page) is what is actually
    committed; do not install, the live coefficients already agree with it;
  * no valid record at all -- do not install; nothing survives to protect,
    and the next boot falls back to factory.

Round 9 got the shape right but the second read wrong: it classified only
by "is there a valid record", and asserted -- in a comment, unchecked -- that
a valid record reaching that point must be case two. It is not: round 9's
own first read (`TopLevelMatchesCommitted`) and the second, independent
re-read are two separate calls a few lines apart with no claim held across
the gap, so they are not guaranteed to agree.

Because it models rather than includes, the Makefile carries five guard
blocks: that the real `ADCUseCalSetClaimed()` still normalizes the type
exactly once and still runs RAW-MODE-CLEAR -> load -> normalize -> validate
-> save -> VERIFY-COMMITTED -> re-read-committed -> CONTINUING-fallthrough ->
install, in that order (positional, because e.g. a normalization that
drifted below the install would satisfy a bare grep while reopening the
window, and an install that drifted back inside the mismatch branch would
satisfy a bare presence check while reopening round 8's own regression);
that both of `daqifi_settings.c`'s validators still span `.settings`, that
`LoadFromNvm` still copies the whole record, and that `SaveToNvm` still
rejects an unknown type *before* the erase; that `eDaqifiSettingsType` is
still the same four implicitly-numbered enumerators the model maps onto
pages; that every `LOG_E` in the function still renders at or under the
125-byte usable payload with its widest substitution (round 9); and that
`daqifi_settings_TopLevelMatchesCommitted`'s own body still compares
`calVals` alone rather than the whole payload (round 10 -- added because the
model of that function, and the ordering guard above, both only pin its
CALL SITE by presence and position; neither exercises its own body, so a
widened or narrowed comparison there would have passed every test in this
file silently). The first three were mutation-proven to fire (twelve
mutations: a renamed function, a deleted, duplicated and relocated
normalization, each of the four `daqifi_settings.c` spans widened, a removed
dispatch, the rejection both `break`ing and moved below the erase, and a
renumbered and a reordered enumerator), and five mutations of the model
itself were proven to turn the suite red (the post-fix shape not normalizing
-- i.e. the firmware at this PR's base commit -- the pre-fix shape
normalizing too, normalizing to the wrong constant, #1148's order reverted,
and a rejection that erases first).

### SD abandoned-write protection (#1217)

| File | What it does |
|---|---|
| `test_1217_sd_crc.c` | `drv_sdspi_crc.h`'s CRC7 and CRC16 against published vectors, and the two CRC facts the resync depends on: its block's CRC16 is not `0xFFFF`, and a bit-level parser's ghost CMD63 fails its CRC7. |
| `test_1217_abandoned_write.c` + `test_1217_driver_uut.c` | The **real** `drv_sdspi.c` and `drv_sdspi_driver_interface.c` against a model of DRV_SPI and of an SPI-mode card, with faults injected at the SPI layer. It asserts only on what the card did, so it also builds against the unfixed driver, where most of its cases fail. It shows the driver does the right thing to a card that behaves like the model. Whether a real card does is the bench's question: #1217's success criteria keep the fault-injection and soak runs. |

The stubs are in `stubs/sdspi_1217/`, separate from `stubs/` because this test needs much more of Harmony's surface than the others.

### A packet no ring can hold (#1021)

| File | What it does |
|---|---|
| `test_1021_undeliverable_batch.c` | The **real** `Streaming_WriteWithRetry()`, `Streaming_RingCapacity()`, `Streaming_UsbMayWait()` and the part of `streaming_Task()` from the sizing of a batch to the end of its output writes, spliced out of `streaming.c`, against the **real** `CircularBuffer.c`. A packet one byte over a ring's total capacity is given up without waiting and counted once; one of exactly the capacity is written; one that fits later waits. With SD in the session (#1425) USB never waits, and a packet USB refuses is a USB drop only once SD has taken it or counted its loss; a STOP that lands first makes it abandoned, not a loss. The encoders, the clock and the transports are stand-ins. |

### Bounded NVM waits (#1206)

| File | What it does |
|---|---|
| `test_1206_nvm_bounded_waits.c` | The **real** `HAL/NVM/nvm.c` against stubs whose DMACON / NVM PLIB / CP0 accessors drive a simulated clock, plus a SIGALRM tick that delivers the completion callback the way the NVM interrupt does. Each of the nine waits is made to never complete, per entry point, and the call must return false within a bound, with DMA restored to the caller's state and the NVM mutex released; a refused or partial erase must return false; the slowest datasheet operations (and 5x that for an erase), a CP0 wrap and a long preemption must still succeed; a late completion interrupt from a timed-out operation must not end the next one's wait early. Each case runs in a forked child, so the pre-#1206 source's hangs show as failures: `make run_1206_tests NVM1206_SRC=<other nvm.c>` builds it against any revision. |

The stubs are in `stubs/nvm_1206/`.

## Framework

`test_framework.h` is a ~90-line header-only harness — `TEST()` to define a
case, `RUN()` to execute it, `ASSERT_TRUE` / `ASSERT_EQ` / `ASSERT_BYTES`, and
`TEST_SUMMARY()` for the exit code. No Unity / CMocka / network downloads (the
build station may be offline).

## Stubs & the build-time source copy

`CircularBuffer.c` has two firmware includes that don't exist on the host:

- `osal/osal.h` → `stubs/osal/osal.h` maps `OSAL_Malloc`/`OSAL_Free` onto libc
  `malloc`/`free`, so the allocator paths run for real.
- `Logger.h` → `stubs/Logger.h` makes `LOG_E` a no-op (the real header pulls in
  FreeRTOS + libscpi).

Both are **quoted** includes, which GCC resolves relative to the *source file's
own directory* first — so a stub on the include path can't shadow the real
`Logger.h` sitting next to `CircularBuffer.c`. The Makefile therefore copies the
source to `CircularBuffer_uut.c` in this directory before compiling; from here
the quoted includes fall through to `-Istubs` and `-I../../firmware/src/Util`
(the real `CircularBuffer.h`). The copy is regenerated on every build, so it
always tracks the real source — edit `CircularBuffer.c` and re-run `make run`.

## Adding another module

1. Drop `test_<module>.c` here with its own `main()` (or extend the Makefile to
   build multiple binaries).
2. Add thin stubs under `stubs/` for any firmware headers the module pulls in.
3. If the module uses quoted firmware includes, follow the build-time-copy
   pattern above so the stubs win.
