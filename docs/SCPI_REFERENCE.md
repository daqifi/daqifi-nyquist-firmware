# SCPI reference details

> Split out of `CLAUDE.md` on 2026-09-10. That file is loaded into **every turn of
> every agent**, and at ~38k tokens it was ~13% of all token spend; this material is
> reference — needed when you work in this area, not on every task. **It is
> unchanged, not summarised.** Read it in full before changing anything it
> describes, and update it here rather than re-adding it to `CLAUDE.md`.

The config-change claim-path CI gate and the stream-control namespace migration. The command VERIFICATION PROTOCOL and the abbreviation rule stay in CLAUDE.md — they are needed on every task.

---

#### Stream-control namespace migration (round 3, see #311 / #324)

The streaming start/stop/query commands consolidated into the `SYST:STR:*` namespace, alongside the rest of the streaming family (`SYST:STR:FOR`, `SYST:STR:INT`, `SYST:STR:STATS?`, etc.). Legacy forms remain as aliases — both work:

| Canonical (preferred)     | Legacy alias (still works)   |
|---------------------------|------------------------------|
| `SYST:STR:START <freq>`   | `SYST:StartStreamData <freq>` |
| `SYST:STR:STOP`           | `SYST:StopStreamData`         |
| `SYST:STR:DATA?`          | `SYST:StreamData?`            |
| `SYST:USB:TRANSparent:MODE` | `SYST:USB:SetTransparentMode` |

New code, docs, and the wiki should use the canonical forms. Existing client libraries (`daqifi-python-core`, `daqifi-core` (.NET), `daqifi-java-api`, etc.) continue to work without changes; migrate them on their own schedule. The legacy aliases will not be removed without a separate, scheduled deprecation cycle (months out, with explicit comm to client maintainers).

#### Mid-stream command gate (#1353)

While a session is live (`IsEnabled`, `Running`, or START's own pre-arm
window), every command is refused with **`-221 Settings conflict`** unless its
table row is tagged:

| tag | rows | behaviour |
|---|---|---|
| `SCPI_TAG_STREAM_OK` | queries that touch no bus, heap or SD path (the #670 threshold, DIO counter/event, `PRECision?`, status-event and SD/echo/cal state reads among them); the two stop spellings; the output writes (DIO `DIRection`/`STATe`, PWM, `SOURce:VOLTage:LEVel`, `CONFigure:DAC:UPDATE`); the live-measurement clears (`STATS:CLEar`, `CONFigure:ADC:THREshold:CLEar`, `DIO:COUNter:CLEar`); the client-session setting `SYSTem:ECHO -1` (with `SYSTem:SYSInfoPB?`, what a client sends to discover or connect to a board that is still recording; `SCPI_SetEcho` refuses any other value with `-221` mid-session itself, because echo and the prompt would be written into the stream; `SYSInfoPB?` refuses itself on the transport carrying the stream, where its CRLF would follow a binary frame) | always runs |
| `SCPI_TAG_SESSION` | `SYSTem:STReam:START`, `SYSTem:StartStreamData`, `SYSTem:STReam:THRoughput`, `SYSTem:STReam:WIFI:FINd?` | runs; `Streaming_BeginSessionStart` decides. A START while streaming is allowed only as a restart |
| `SCPI_TAG_STANDBY` | `SYSTem:POWer:STATe` | value `0` (standby) runs mid-stream, uncounted, like a stop; `1` and `2` behave as untagged. Value-checked by `SCPI_GatePassesUncounted` (`SCPIGateValue.h`) |
| (none) | everything else: `SYSTem:REboot`, the rename/save setters, every SD command but `ENAble?`/`MAXSize?`, and the `CONFigure:VOLTage:PRECision` setter (stop first; the #832 config claim already refused it mid-stream with `-200`, and the gate now refuses it first with `-221`) | refused mid-stream; when idle, runs and is counted in flight |

- **Where:** `SCPI_DispatchEnter` / `SCPI_DispatchExit` (`SCPIInterface.c`),
  called from libscpi's `processCommand` (a vendored patch, see
  `BUILD_AND_TOOLCHAIN.md`). The tag is read from `context->param_list.cmd`,
  so the table is the only list.
- **Atomicity:** the test (no session live) and the in-flight increment are one
  critical section (`Streaming_TryEnterGatedCommand`). `Streaming_BeginSessionStart`
  refuses `BUSY` while the in-flight count is non-zero, so a START on the other
  transport cannot arm a session around a running setter. The per-command
  claims (`Streaming_BeginConfigChange` and friends) stay; the gate is the
  uniform front door, not a substitute for them.
- **Visibility:** the refusal goes on the issuing transport's error queue
  (`SYSTem:ERRor?`), the first one per session is logged
  (`SYSTem:LOG?`), and all are counted in `SYST:STR:STATS?`'s
  `MidStreamRefusals`. `SCPI_RejectCfgClaim` answers `-221` too (it was
  `-200`).
- **Quiet in-band errors:** while a transport carries the stream (USB for
  `USB`/`UsbAndSd`, TCP for `WiFi`), its `.error` callback does not write the
  `**ERROR` line into the data stream; the queue, ESR and `SYSTem:ERRor?` are
  unchanged, and idle behaviour is unchanged. The decision and the write are
  serialized against a START arming (`Streaming_BeginErrorEcho`): a line that
  is written is counted in flight, so a START on the other transport answers
  `BUSY` until it is out. While the OTHER transport holds the session-start
  claim, no line is written on either transport, because the interface that
  session will use is not settled until it arms. A START's own errors are
  still written on its own transport, before it arms.
- **Pinned by** `tools/lint/scpi_stream_gate.py` (CI: `scpi-stream-gate.yml`):
  the tag sets in both directions (and that only `POW:STAT` carries
  `STANDBY`, value-checked, with Enter and Exit sharing one predicate), that
  no non-stop `STREAM_OK` callback
  reaches `pvPortMalloc`, `uxTaskGetSystemState`, `WDRV_*`, `m2m_*`,
  `BQ24297_*` or `sd_card_manager_*` (a few struct-read accessors exempt and
  re-verified each run), the hook's placement in `processCommand`, and that
  each error callback asks `Streaming_Begin*ErrorEcho` before writing and
  releases a counted echo after. `tools/lint/scpi_wiki_sync.py` compares the wiki's
  "Allowed while streaming" table with the tags.

#### Parameter maximum (`SCPI_MAXP`, #1401)

Every table row's `.tag` carries `SCPI_MAXP(n)`, the most parameters its
callback can read. `SCPI_DispatchEnter` refuses a program unit carrying more,
with **`-108`**, **before** the callback runs and before the mid-stream gate,
so nothing is staged, a query sends no reply, and the refusal is never counted
in flight. libscpi's own `-108` came only after the callback, by which time a
setter had staged its first value. The count is libscpi's
(`parser_state.numberOfParameters`, per unit); `-1` (a list that does not lex,
such as one ending in a comma) is left to the callback as before. A row with no
`SCPI_MAXP` is unchecked. **`SCPI_NotImplemented` placeholder rows carry none,
by rule**: they read and change nothing, so they keep their documented `-200`
"registered but not implemented" answer and `SYSTem:LOG?` line (#806) whatever
parameters are sent.

- **`n` is computed, never written by hand.** After adding a command, or
  changing what a callback reads, run
  `python3 tools/lint/scpi_param_bound.py --write`; CI
  (`scpi-param-bound.yml`) fails when a row's `n` differs from the bound.
  The bound is the number of `SCPI_Parameter` calls the callback can reach
  (every `SCPI_Param*` reader calls it once), so it is never below what the
  callback can read: a valid command is never refused, at worst a branchy
  callback is lenient on one branch. A probe for one extra parameter
  (`spi_RejectTrailingParam`, `SCPI_LANNoFurtherParameter`, SD:GET's) counts
  as a read, so exactly one extra parameter still reaches it.
- **The checker is fail-closed.** It models a small part of C exactly and
  refuses to guess at the rest. A *reader* is a function whose body, macros
  expanded, names `SCPI_Parameter`, raw program data or another reader; every
  other function reads nothing. A macro is expanded where it names a reader,
  or holds a loop or `goto` that can repeat the code after it (a `for` left
  open, as in `#define REPEAT(n) for (...)`), so a hidden loop is still a
  loop. Readers are followed through direct calls,
  and through a runner (`SCPI_MemRunClaimed(context, Body, ...)`) once per
  time the runner calls its function pointer. A reader's `scpi_t*` parameter
  must be given a **bare** context name. What the context is stored in,
  compared with or cast to elsewhere does not matter, because a read through
  any copy must hand that copy to a reader, and that hand-off is refused.
- **Unanalysable callbacks** need a person, and must be listed with a reason in
  `tools/lint/scpi_param_bound-unchecked.txt`. The entry is either `PATTERN`
  (no `SCPI_MAXP`, so the row is unchecked as before #1401) or `PATTERN = n`
  (a reviewed maximum the row must declare, at most `SCPI_MAXP_LIMIT`). A
  callback is unanalysable when
  its call graph holds:
  - a read in a loop (braced or not, `do` -- its `while` condition included
    -- or a backward `goto`);
  - recursion through a reader;
  - a reader's `scpi_t*` parameter given an alias, a cast, a stored copy, a
    member, a global or a conditional instead of a bare context name;
  - a reader's address taken other than as a countable runner argument;
  - a call through a command's `callback` (a re-entrant dispatch);
  - a macro that cannot be expanded exactly (several definitions, `#`/`##`
    near a reader name, varargs).
  None are unanalysable today. A callback that reads libscpi's raw program
  data must be reviewed and listed in `tools/lint/scpi_param_bound-raw.txt`
  (SD:GET is).
- **A lexical census runs first** and fails closed. It reads the SCPI
  translation units (files defining a reader or naming `scpi_t`) and the
  headers they include, and refuses:
  - a `#define` that renames a statement keyword (`#define WHILE while`),
    names the parameter API outside libscpi, or aliases a reader
    (`#define READ_INT SCPI_ParamInt32`);
  - any `##` with an identifier operand in a macro SCPI code invokes,
    directly or through other macros (GNU `, ##__VA_ARGS__` is not a paste);
  - a `scpi_command_t` table other than `scpi_commands[]`;
  - a context handed to anything but a function the bound can follow. The
    reviewed exceptions are libscpi's transport interface
    (`context->interface->write/flush/error/control/reset`),
    `memset`/`memcpy`/`memmove`, and the dispatcher's `callback` call.
  Type and storage aliases (`portCHAR char`) are allowed: they cannot repeat
  or hide code. On the tree it reads 18 translation units and 257 files and
  finds nothing; the checker prints that coverage on every run.
- **What the whole table must hold.** The model rests on facts the checker
  also enforces:
  - `SCPI_Parameter` is only ever called with a context, and its address is
    never taken;
  - a command's `callback` is only compared, and no `callback` member is
    called with a context, except in libscpi's dispatcher;
  - `.callback = X` names a reader only inside the command table itself;
  - no file the checker cannot read as C names a reader or `scpi_t`;
  - no reader's address is taken outside the command table and countable
    runner arguments, except the reviewed entries in
    `tools/lint/scpi_param_bound-addr.txt`. Those are the two console line
    handlers: each dispatches a new input line, never the parameters of a
    command already running.
- **Encoding:** bits 8-11 of `.tag` hold `n + 1` (0 = no maximum);
  `SCPI_GatePassesUncounted` reads only bits 0-2, and `_Static_assert`s in
  `SCPIGateValue.h` keep the fields apart (`SCPI_MAXP_LIMIT` 14).
  `tests/host/check_1401_param_bound.py` runs the real hooks behind the real
  libscpi and checks that no maximum changes a gate decision.

#### Config-change claim-path gate

`tools/lint/scpi_claim_path.py` (CI: `.github/workflows/scpi-claim-path.yml`)
asserts **six** things, each of which the others pass without (#863, #864,
#977, #896). Rows 1–3 are about the `SYSTem:MEMory:*` family. Row 6 widens the same guarantee to every config-change claim in every SCPI source. Queries (trailing `?`) are exempt — they read and cannot corrupt a
partition.

| # | asserted | what passes it if the others are the only checks |
|---|---|---|
| 1 | every registered `SYSTem:MEMory:*` **setter** reaches the claim through the shared `SCPI_MemRunClaimed` helper | a command routed off the helper — nothing else looks at where a setter goes |
| 2 | the helper **calls** `Streaming_BeginConfigChange` / `EndConfigChange`, and **looks at Begin's verdict** — neither discarding it nor storing it unread | a gutted helper — all seven still "go through the claim path", none claims anything; `(void)Begin();`, which refuses nothing; or `claim = Begin();` with the rejection arm deleted, which dispatches after a BUSY verdict |
| 3 | the helper **holds** the claim across its dispatch — the call through its function-pointer parameter falls inside the single Begin…End pair | a helper reordered to Begin → End → body: both calls present, nothing held |
| 4 | in `streaming.c`, `Begin` **sets** the claim flag inside a single critical section that also **reads** it (a test-and-set, not a plain set) and `End` **clears** it | a `Begin` that returns `STREAM_CFG_CLAIM_OK` having set nothing — 1–3 all read `SCPIInterface.c` only |
| 6 | **every** function in `firmware/src/services/SCPI/` that takes the config-change claim has **one recognised shape**, or is on a reviewed list with a reason (#896). Around that: nothing outside `services/SCPI` takes the claim, what a wrapper dispatches is reachable **only** through it, and the commands that hold the claim equal `tools/lint/scpi_claim_path-claimed.txt` in **both** directions | a claim wrapper removed from any of the 19 non-`MEMory` claim-holding commands (`CONF:ADC:*`, `CONF:VOLT:PRECision`/`LOAD`, `SYST:STR:FORmat`, `DIO:PORt:ENAble`, …). Rows 1–5 read none of them, and #896 recorded that deleting `SCPI_SetDataPrecision`'s whole wrapper left them green |
| 5 | the two claims **interlock** (#977): `Streaming_BeginConfigChange` reads the *session-start* flag inside its critical section, `Streaming_BeginSessionStart` reads the *config-change* flag inside its own, and the session-start claim is itself a test-and-set with a release | the whole **pre-#977 tree** — every one of rows 1–4 passes on it. The two claims each guarded their own flag only, while both families reach `PrepareStreamingBuffers`, which re-carves the one streaming pool |

4 is why the CI trigger includes `firmware/src/services/streaming.*`. That
trigger landed in #863 and, until #864, fired on a file the checker asserted
nothing about — the gate ran and established nothing, which is the same defect
one level up. The flag name is **discovered** from `Streaming_ConfigChangeInProgress`
rather than hard-coded, so a rename is followed instead of silently disarming it.
The critical section is load-bearing because granting the claim is a
read-modify-write (test the flag, then set it), which is not atomic on PIC32MZ.

3 and 4 are positional, and position only means anything against **one opener
and one closer**: "between the first opener and the last closer" is not "inside
a region", because the gap *between two* regions satisfies it. So anything other
than exactly one `Begin`+one `End`, or exactly one `taskENTER_CRITICAL`+one
`taskEXIT_CRITICAL`, is **refused** rather than passed on a looser bound — and
that includes an *unbalanced* count (one opener, a second closer on an early
return), which is correct C refused only because deciding it needs control flow.
Of these *count* refusals, one with at least one opener **and** at least one
closer prints the counts, so the message says which case you have. A *missing*
opener or closer is refused by a different arm that names no counts, and here
the two pairs differ: the critical-section arm emits the same string whichever
side is absent, so it does not distinguish them, while the `Begin`/`End` arm
names the absent call and its verb, so it does. (Refusals for other reasons
carry their own messages and are not part of this: a set placed *outside* a
single, correctly paired section is refused without any count printed.)
Property
4's read requirement establishes that the flag is read in the same section that
sets it — **not** that the read gates the grant, which regex cannot show.

**Row 6, the shape.** It is checked on C tokens, with comments, literals and layout removed:
- a plain declaration, or a call to one of the runtime-config getters;
- `StreamingCfgClaim v = Streaming_BeginConfigChange(); if (v != STREAM_CFG_CLAIM_OK) { return …; }`, or the inline `if (Streaming_BeginConfigChange() != STREAM_CFG_CLAIM_OK) { return …; }`;
- a body containing no `return`, `goto`, `longjmp` or second `Begin`/`End`;
- `Streaming_EndConfigChange(); return <var>;`.

The body cannot leave, so every path reaches the one release, and nothing runs after it but the return. That makes the order hold by construction, with no control flow needed. When the body is a single dispatch (`r = X(…);`), and for every function passed to `SCPI_MemRunClaimed`, `X` may be named only by its definition, its prototypes and that one call. A table row pointing at `X` directly is therefore red.

Row 6 **fails closed**: correct but unusual C reds until it is listed in `tools/lint/scpi_claim_path-reviewed.txt` with a reason. That includes assignment-in-condition, a conditional inside the body, a second definition (an `#if` twin), a dispatch through `(*p)(…)`, a macro alias of anything the claim pins (a taker, the helper, or a body that runs under it), and any row of the command table not written with `.pattern =` (it is counted unreadable). `streaming.c` only *defines* the primitives; a call anywhere else in it is refused like any caller outside `services/SCPI`. Also refused:
- a macro used in a claim-taker whose expansion can `return`/`goto`/`longjmp` or take or release the claim. Every `#define` under `firmware/src`, vendored code included, is read, transitively.
- a claim-taker naming `Begin` or `End` more than once anywhere, including inside the rejection arm's expression.
- a table row ahead of a claim holder that accepts any spelling of its pattern. libscpi dispatches the first match, so the holder would never run.

Everything that runs WITHOUT the claim is held to plain arguments:
- the declarations ahead of the take (one declarator each, a getter's arguments plain);
- the refusal arm, which is `return SCPI_RejectCfgClaim(...)` or a plain value;
- a thin caller's arguments;
- the final `return NAME;`, which runs after the release.

A name used there is followed through every macro it expands to, at any depth, and refused if any expansion calls (`f(x)`, `(f)(x)`, `(*fp)(x)`, `t[i](x)`), assigns or increments. The table must hold only brace rows, with one `.pattern` and one `.callback` (a bare name) each, and every element designated (a positional element after `.pattern` would overwrite `.callback`). A NULL-pattern row must be the last row: libscpi stops at the first one. `.pattern` must be literal(s) or NULL and nothing else. There is exactly one command table; a second table, or a command row outside it, is unreadable.

Any function named `*Claimed` that does not itself take a claim must be used exactly once, from a claim-taker (config-change, or the session-start claim of #977) or from a one-call wrapper around one. That holds whatever shape the caller has, so a table row naming it is refused. Every `*Claimed` name is also covered by the macro-alias refusal. A mention counts as a declaration only at file scope (or inside `extern "C" { }`); inside a function it is always a call. No C keyword can stand as a declaration's type, so `goto L;` ahead of the take is refused. Command rows with no recognised `scpi_command_t NAME[] = { }` table are unreadable.

**This is a grammar, not a C parser.** Anything outside it fails closed, and the lint claims nothing about constructs it rejects. A deliberate multi-edit evasion, written to look like the grammar, is out of scope; see the PR #1450 residuals. A macro entry is unreadable, except `SCPI_CMD_LIST_END` as the last one.

A thin caller is exactly one call whose arguments are plain names, literals or numbers. A comma expression, a call as an argument, or a macro argument that expands to a call does not count. `--scpi` and `--streaming` replace their tree copies in this sweep too. The list holds one entry today, `SCPI_RestoreIdleSdBuffers`, SD:BENCHmark's idle restore.

Row 6 closes, for every claim-taker including the helper, three of the textual limits listed below:
- a verdict read but not branched on;
- a release only on the success path;
- discards through `case`/un-braced control statements.

It does not reach the primitive side (rows 4–5), and it says nothing about the session-start or SD-manager claims, or about which commands *should* hold the claim. Row 6 pins the set that *does*, so changing it is a reviewed edit.

**What it does NOT establish — read this before trusting a green gate.** The
checker is textual: it has no control flow and no reachability, and that limits
**every** property, not just #864(3)'s dead-call case.

- Row 2 shows the verdict is **read**, not **branched on**. Passing it to
  another function counts, so a `LOG_I(..., Begin())` above an unconditional
  dispatch passes **row 2**. Row 6's shape refuses it (#896).
- Row 4 does **not** assert what the grant is *conditioned on*. Deleting
  `Begin`'s `if (pStreamCfg->IsEnabled || pStreamCfg->Running)` arm leaves a
  `Begin` that hands the claim out mid-session and still passes — the flag is
  set, in the section, and read. Row 4 separates a test-and-set from a plain
  set; it does not verify the test.
- Row 3 does not see branches. A helper releasing the claim only on the body's
  success path passes **row 3**, and leaks `gCfgChangeBusy` — which then refuses every
  later `SYST:STR:START`. Row 6 refuses it, for every claim-taker: a body that can leave is not the shape (#896).
- A dead branch satisfies rows 3 and 4 as readily as row 1: an `End` whose only
  clear sits in `if (0)`, or a `Begin` that sets then immediately clears, both
  pass.
- Row 5 inherits row 4's limit exactly: it shows each `Begin` **mentions** the
  other claim's flag inside its critical section, not that the mention refuses
  anything — `(void)gSessionStartBusy;` there satisfies it. It also says nothing
  about there being only two claims: a *third* path to
  `PrepareStreamingBuffers` taking neither is invisible, because the checker
  reads the primitives, not the callers. What it does catch is the honest
  regression — the cross-test deleted, or hoisted above `taskENTER_CRITICAL`
  (which is the TOCTOU the interlock exists to close).

The rows 4–5 items above remain open, because closing them means real reachability analysis, which is a different tool. #896 moved the issue's full list of recorded limits, with each one's status, into the checker's module docstring. Recorded here so a green gate
is read for what it is — a guard against honest regression, not against a
determined or half-finished refactor.

**Why a source lint and not a bench test.** `test_857`'s race arm is the only
arm that separates a real claim from a plain stream-state guard, and it can only
hammer `SYST:MEM:AUTO` — the one setter that holds the claim across work
(`PrepareStreamingBuffers`, ~1 s quiesce). The other six are a parse, a range
check and one scalar store, so there is no window to race; hammering them would
miss it every time and report a false negative. That is why test-suite #246's
proposal to rotate the hammered command was **not** adopted — see the ticket.

Run locally: `python3 tools/lint/scpi_claim_path.py`. It reads `SCPIInterface.c` and `streaming.c`, which `--scpi` / `--streaming` override. For row 6 it reads every source under `firmware/src` outside `third_party/` and `libraries/`, relative to `--root`. Add
`--self-test` for the device-free checks — it prints its own count, which is
why one is not repeated here — including the vacuity cases: an unreadable
command table, and a claim flag that cannot be identified, must each **fail**
rather than quietly examine nothing.
