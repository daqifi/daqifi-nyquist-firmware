# Host unit tests for firmware/src/Util/CircularBuffer.c (issue #124)
#
# Plain gcc, no external deps. `make run` builds and runs the suite; a
# non-zero exit (any failing test) fails the build.
#
# CircularBuffer.c uses quoted includes ("Logger.h", "osal/osal.h") that GCC
# resolves relative to the *source file's own directory* first. To let our
# stubs win, we compile a build-time copy of the source placed in this
# directory (CircularBuffer_uut.c) — its quoted includes then fall through to
# -Istubs (Logger + osal stubs) and -I$(FW_UTIL) (the real CircularBuffer.h).
# The copy is regenerated on every build, so it always tracks the real source.

CC       ?= gcc
CFLAGS   ?= -std=c11 -Wall -Wextra -O0 -g

# ⛔ AN UNREGISTERED TEST IS AN UNUSED STATIC FUNCTION, so make it a BUILD
# ERROR (#1233 r1). TEST(name) expands to `static void name(void)`, so a TEST
# that main() never RUNs is exactly what -Wunused-function reports -- and a
# defined-but-never-run test is not a test: #1018's property test was added
# without its RUN line and the suite stayed green at 8 tests, its assertions
# AND its negative control never executing while the run reported "0 failed".
# An audit found that, not the suite.
#
# Measured before enabling: a full clean build of this directory emits ZERO
# unused-function warnings today, so this promotes nothing that currently
# exists. `+=` rather than editing the line above, so the flag survives a
# CFLAGS override from the environment -- the guard should not be the thing a
# caller can switch off by accident.
CFLAGS += -Werror=unused-function
FW_UTIL  := ../../firmware/src/Util

# #1375: Util/DoubleFmt.h takes its digits from the vendored Ryu printer, built
# by the one wrapper unit Util/DoubleFmtRyu.c exactly as the firmware builds it.
# Every binary that reaches daqifi_double_to_str -- libscpi's utils.c
# (SCPI_ResultDouble) or SCPIInterface.c (CapJsonDouble) -- must link that
# unit, and its `#include "ryu/d2s.c"` needs Ryu's root on the include path.
# Global and `+=` for the same reason as the flag above.
RYU_DIR := ../../firmware/src/third_party/ryu
CFLAGS += -I$(RYU_DIR)
DOUBLEFMT_RYU_C := $(FW_UTIL)/DoubleFmtRyu.c
DOUBLEFMT_RYU_DEPS := $(DOUBLEFMT_RYU_C) $(wildcard $(RYU_DIR)/ryu/*.h) $(RYU_DIR)/ryu/d2s.c

# #1055 (operator ruling 5->A): the session-end loss summary was ONE 212-byte
# LOG_E against Logger's 125-byte content ceiling, and Logger truncates the
# TAIL -- so the breakdown AND the "(all post-grace)" qualifier were what an
# operator lost. Split into three lines; this target measures all three.
SUMBUDGET_BIN  := run_1055_tests
SCPISD_START_SRC := ../../firmware/src/services/SCPI/SCPIInterface.c
STREAMING_SRC  := ../../firmware/src/services/streaming.c
LOGGER_HDR     := ../../firmware/src/Util/Logger.h
APP_FREERTOS_SRC := ../../firmware/src/app_freertos.c
# Read out of the real Logger.h, never hand-copied: this whole test is an
# assertion about a budget, and a budget checked against a stale capacity
# checks nothing. Empty is fatal in the recipe.
LOG_MSG_SIZE   := $(shell sed -n 's/^[[:space:]]*#define[[:space:]]\{1,\}LOG_MESSAGE_SIZE[[:space:]]\{1,\}\([0-9]\{1,\}\).*/\1/p' ../../firmware/src/Util/Logger.h | head -1)
FW_ADC   := ../../firmware/src/HAL/ADC
FW_SVC   := ../../firmware/src/services
INCLUDES := -Istubs -I$(FW_UTIL)

# PR firmware#1153: NVM1153_BIN must be assigned here, ahead of the `run:`
# target below -- a target's PREREQUISITE list is expanded immediately when
# make reads that line (unlike a recipe body, which expands lazily at
# execution time), so a `:=` assignment appearing textually AFTER `run:`
# would still be empty at the point `run:`'s prerequisite list is parsed,
# silently dropping this binary from the dependency graph (the recipe line
# `./$(NVM1153_BIN)` would still expand correctly by then, giving a
# confusing "No such file or directory" instead of a build). Every other
# _BIN variable in this file (SEQ908_BIN, USECALTYPE_BIN, SUMBUDGET_BIN, ...)
# follows the same rule -- assigned near the top, built wherever.
NVM_SRC     := ../../firmware/src/HAL/NVM/nvm.c
NVM1153_BIN := run_1153_tests
# #1206: the REAL nvm.c compiled against stubs/nvm_1206. `?=` so a review can
# point it at another revision of the file (e.g. origin/main's, to watch the
# test go red) without editing this Makefile.
NVM1206_BIN := run_1206_tests
NVM1206_SRC ?= $(NVM_SRC)

BIN := run_tests
UUT := CircularBuffer_uut.c

# #250: FixedPointFmt.h is header-only and dependency-free, so it needs no UUT
# copy and no stubs -- the test includes the real header directly. -lm is for
# round/fabs/isfinite/signbit.
FMT_BIN := run_fmt_tests

# #889: AD7609Scale.h is header-only and dependency-free for exactly the same
# reason -- the pure code->volts arithmetic was split out of AD7609.h, which
# is unusable on a host (it pulls in Harmony's configuration.h/definitions.h
# via state/board/AInConfig.h). So: no UUT copy, no stubs, and NOT $(INCLUDES)
# -- this test needs no stub on the include path at all, which is the property
# that makes it worth having. test_framework.h resolves relative to the test
# source's own directory. No -lm: the header calls no math functions.
AD7609_BIN := run_ad7609_tests

# #943: SD:BENCHmark's per-chunk stall bound. Like FMT_BIN this needs no UUT
# copy and no stubs -- but for a different reason. FixedPointFmt.h is a real
# firmware header included directly; SCPIStorageSD.c is NOT includable on the
# host (libscpi + FreeRTOS + the whole SD manager), so the test re-implements
# the two loop shapes against a mock clock and compares their verdicts.
#
# That makes the two timeout constants a COPY, which can drift. The recipe
# therefore greps them out of the real source first and refuses to build if
# either has changed, so a stale copy can't pass silently. The greps also fail
# (loudly, same message) if the loop is moved to another file -- which likewise
# invalidates the test's premise and should be looked at rather than skipped.
BENCH_BIN := run_943_tests
SD_BENCH_SRC := ../../firmware/src/services/SCPI/SCPIStorageSD.c

# #971: the under-claim settle order of a REFUSED SD arm. Same file, same
# reason as #943 -- SCPIStorageSD.c is not host-includable -- so this is also
# a model rather than the real code, and it also needs a way to fail loudly
# when what it models moves underneath it.
#
# The guard here is a CONTENT HASH of the modelled function, not a grep for
# the property. That is deliberate. PR #976 spent three review rounds finding
# fifteen ways an honest refactor slips past a textual assertion about this
# exact function, and `tools/lint/scpi_sd_arm_path.py` is being narrowed for
# over-claiming on the strength of it; a second, cruder copy of that
# assertion here would give false comfort. A hash claims only "this text is
# unchanged", which is all a build recipe can honestly know, and no refactor
# can slip past it. When it fires, re-read ~8 lines of C against the model in
# test_971_sd_arm_refusal_order.c and update the hash -- it is a tripwire
# asking for a review, not a verdict on whether the code is right.
#
# Hashed: the function from its `static bool <name>(` line to its closing
# brace, with comments removed BY TOKEN and whitespace collapsed. So rewording
# a comment does not fire, and any change to the code does.
#
# BY TOKEN, not by line shape, and that distinction is the whole point (#976
# pre-merge audit). The first version deleted any line STARTING with `/*`, `*`
# or `//`. `*(&cfg->mode) = SD_CARD_MANAGER_MODE_NONE;` is an ordinary C
# pointer-deref assignment that starts with `*`, so it was silently deleted
# before hashing -- adding one left the pin byte-identical. Measured, not
# argued: a probe function containing that line hashed the same with and
# without it. A guard whose whole claim is "any edit to this code forces a
# review" must not have a spelling of edit that it cannot see.
#
# The strip is regex-based and NOT string-aware, so the recipe refuses outright
# if the function ever contains a string literal rather than hashing text it
# might have mangled. It contains none today (pure control flow).
ARM_BIN := run_971_tests
FORCEGATE_BIN := run_756_tests
SDSPI_DRV_SRC := ../../firmware/src/config/default/driver/sdspi/src/drv_sdspi.c

# #1672: Util/MD5.c, which the settings load path uses to read pre-#306
# records now that wolfSSL is out of the build. Standalone, no stubs.
MD5_1672_BIN := run_1672_md5_tests

# #1217: an abandoned CMD24/CMD25 left the card storing bus traffic over FAT
# sectors. Two binaries:
#  - SDCRC_BIN: the CRCs against published vectors. drv_sdspi_crc.h is
#    header-only and Harmony-free, like FixedPointFmt.h, so no stubs.
#  - SDWRITE_BIN: the REAL driver sources, not a re-implementation, against a
#    model of DRV_SPI and of an SPI-mode card, with faults injected at the SPI
#    layer. Unlike $(FORCEGATE_BIN) this needs no shape pins, because it runs the
#    code itself. stubs/sdspi_1217/ goes first on the include path, then the
#    driver's own headers. The driver TU is built with warnings off and on its
#    own: it is vendored code on a platform it was not written for.
SDCRC_BIN := run_1217_crc_tests
SDWRITE_BIN := run_1217_abandoned_write_tests
SDWRITE_UUT_OBJ := run_1217_driver_uut.o
SDSPI_SRC_DIR := ../../firmware/src/config/default/driver/sdspi/src
SDSPI_CRC_HDR := ../../firmware/src/config/default/driver/sdspi/src/drv_sdspi_crc.h
SDSPI_IFACE_SRC := ../../firmware/src/config/default/driver/sdspi/src/drv_sdspi_driver_interface.c
SDSPI_LOCAL_HDR := ../../firmware/src/config/default/driver/sdspi/src/drv_sdspi_local.h
SDSPI_PUBLIC_HDR := ../../firmware/src/config/default/driver/sdspi/drv_sdspi.h
SDWRITE_INCLUDES := -Istubs/sdspi_1217 -I../../firmware/src/config/default
SDWRITE_STUBS := $(wildcard stubs/sdspi_1217/*.h stubs/sdspi_1217/*/*.h stubs/sdspi_1217/*/*/*.h)
SD_ARM_HELPER := SD_ArmOrRefuseWithCleanup
SD_ARM_HELPER_SHA := 48fc182fdf552b9a5cb860d7dc16821212874f734d9504d68fd110c75c97ee9f

# #953: SD:BENCHmark's "file never opened" diagnosis. Same file as BENCH_BIN
# and, for the same reason, the same technique -- no UUT copy, no stubs, the
# decision cascade re-implemented against injected values.
#
# It copies no CONSTANTS, so it needs no equivalent of the two greps above.
# What it copies is the ORDER of the three arms, which is the entire substance
# of #953: recorded dir-full verdict, then live suspend reason, then the card
# diagnosis. So the guard checks THAT -- the three arms' markers must still
# appear in that order in the real source. It fails (loudly) if they are
# reordered, reworded or moved, each of which invalidates the test's premise
# and should be looked at rather than skipped.
SUSPEND_BIN := run_953_tests

# #981: SYSTem:STORage:SD:FAILNext's one-shot arm/consume contract.
# `sd_card_manager.c` is not includable on the host (FreeRTOS + Harmony's
# SYS_FS + the whole SD state machine), so this re-implements only the
# one-shot flag/consume shape against a mock, same technique as BENCH_BIN and
# SUSPEND_BIN above. Four properties of the real source make the model valid;
# the guard greps for all four and refuses to build if any has moved:
#   1. the flag `gFailNextWrite` still exists;
#   2. its consume site is, IN THIS ORDER, taskENTER_CRITICAL() ->
#      `if (gFailNextWrite && ...UNMOUNT_DISK) { gFailNextWrite = false;
#      injectWriteFailure = true; }` -> taskEXIT_CRITICAL() -- a positional
#      check (line numbers within the bounded block), not four independent
#      "is this token present anywhere" checks. An adversarial audit on PR
#      #1013 found that the four-independent-greps version could not fail on
#      two real mutations: moving taskEXIT_CRITICAL() before the armed test
#      (every token still present, atomicity destroyed), and flipping the
#      real `injectWriteFailure = true;` to `= false;` (the old guard never
#      even looked for that token);
#   3. `sd_card_manager_Init()` still scrubs it to false (the #409 rail: a
#      reset must always clear an outstanding arm);
#   4. `sd_card_manager_SetFailNextWrite()`'s body is still a PLAIN store
#      with no critical section of its own (the atomicity argument for #981:
#      a store that reads nothing first is not an RMW).
#
# That fixes the STRUCTURAL/textual side, but a textual check -- however
# positional -- is still a PROXY: it proves the shape of the source, not that
# running it does the right thing. $(FAILNEXT_REAL_BIN) below is the other
# half: it compiles and RUNS the whole real SDCardWrite(), verbatim (no
# hand-typed model), and asserts on its actual return value and on whether
# the filesystem write was reached -- which is what catches the
# `injectWriteFailure = true/false` mutation, and the deletion of the payload
# block's `goto __exit;`, BEHAVIOURALLY rather than by noticing a token went
# missing.
FAILNEXT_BIN := run_981_tests
ARMREFUSE_BIN := run_936_tests
SD_MANAGER_SRC := ../../firmware/src/services/sd_card_services/sd_card_manager.c
# #1124: the canonical-join ledger's expected counts, as ONE definition each.
#
# ⛔ r21: THESE EXIST BECAUSE THE CHECK AND ITS DIAGNOSTIC HAD ALREADY
# DRIFTED. r20 moved the counts 9 -> 8 in the `test` expression and left the
# echo saying "expected 9". The pin then failed while printing three lines that
# all agreed with their stated expectations -- so the one artifact whose job is
# to explain the failure actively pointed away from it, and cost a round-trip to
# re-derive. A hand-copied expectation in a message is a second source of truth;
# there is now one, substituted into both.
# ⛔⛔ #1124 r26: THE [SD1124] TOKEN PARTITION, as three DISJOINT classes.
#
# conv-ts asked for a pin that the classes are disjoint and that every site's
# token falls in exactly one, so a client can decide what a line MEANS from the
# token alone rather than from a snapshot of the source.
#
# ⚠ TWO CORRECTIONS to the partition as it was reported to me, both verified by
# enumerating the preprocessed sources rather than trusting the summary:
#   - `scope` was MISSING from it, and it is 7 of the 25 sites -- the grant-scope
#     refusals added across r22-r25 (separator, tilde, bucket dir,
#     non-canonical dir, non-ASCII, empty operand). A partition that omits a
#     class is not a partition.
#   - `note` was grouped with the FAULTS. It is neither: it means THIS LINE IS
#     NOT A REFUSAL, and a client treating it as a fault reports a failure where
#     none happened -- the fail-open-in-the-other-direction that made `note`
#     necessary in the first place.
#
# Hence three classes:
#   NOT-A-REFUSAL  informational; no refusal occurred
#   FAULT          we could not DETERMINE the answer, so we refused
#   POLICY         we determined the answer, and it is a refusal
SD1124_TOK_NOTE   := note
SD1124_TOK_FAULT  := unparsable unreadable
SD1124_TOK_POLICY := alias authpath exists mfstname nonascii notafile notours ourpart scope

# ⛔ 9 -> 10 at #1124 r30 (RESIDUAL 2 CLOSED, audit HIGH :3311 x3 rounds):
# sd_ScanBaseAndNameSubdir builds `<base>/<the configured name's subdirectory
# chain>` so the foreign scan reads the directory a filename-with-separators
# actually places manifests in. CLASSIFICATION: canonicalisation-DEPENDENT and
# already correct -- it takes SdManifest_CanonicalDirLen(base) and formats
# "%.*s/%.*s", so it is the ordinary canonical-join class and moves BOTH
# counters, which is what this ledger expects of a well-formed new site.
# 10 -> 8 at #1367: the foreign scan's two joins left with it
# (sd_ScanOneDirectory's manifest path and r30's sd_ScanBaseAndNameSubdir).
# 8 -> 7 at #1387: the READ/CRC and the DELETE operand joins, two copies of the
# same "%.*s/%s" over `directory` and `opFile`, became ONE, sd_OperandPath(),
# which also builds the root-anchored form. Both counters move together (-1
# join, -1 accessor call -- see SD1124_ACC): a merge of two canonical sites, not
# a site leaving the accessor.
SD1124_CANON := 7
# ⛔⛔ r22: THE TWO COUNTERS NOW LEGITIMATELY DIVERGE, and that needs saying
# out loud because this ledger's whole premise was that they move TOGETHER --
# "a new site moving only ONE of them is the defect this pin exists to catch".
#
# r22's audit fix (:2930) scans the PARENT when the configured directory is
# itself a rotation bucket, and to find the parent sd_ScanForeignManifests
# needs the directory's CANONICAL LENGTH for arithmetic -- it walks back to the
# last separator -- and then formats nothing. So it is the first site to use
# the accessor WITHOUT a join: accessor +1, joins +0.
#
# The invariant is unharmed, because the invariant was never "the counts are
# equal". It is "every JOIN goes through the accessor", and 9 joins with 10
# accessor calls still satisfies it; the extra call is a consumer of the
# canonical length, not a producer of a path. Equality was a useful proxy while
# every caller was a join, and this is where the proxy stops holding. If a
# future edit makes joins EXCEED the accessor count, that is still the defect.
# 10 -> 11 at r30, the accessor call in that same join -- see SD1124_CANON.
# 11 -> 12 at r40 (finding 2): sd_NextTargetDirLessOneBucket takes the
# configured directory's canonical length to locate its OWN bucket component
# ("<dir>/" is dirLen + 1 bytes) and formats nothing from it -- the r22 class,
# accessor +1, joins +0. Its paths come from sd_BuildBucketPath, which is
# already one of the counted canonical joins.
# 12 -> 8 at #1367: the scan's four accessor calls left with it -- its two
# joins (see SD1124_CANON) and its two join-free length uses (r22's parent
# walk in sd_ScanForeignManifests, r40's sd_NextTargetDirLessOneBucket). Joins
# and accessor calls are equal again.
# 8 -> 9 later in #1367: the ",1" foreign-part test at the truncating open
# (sd_TargetSafeToOpenForWrite) passes the configured directory's canonical
# length to SdPartGuard_Check, which only COMPARES it with the target's
# directory and formats nothing from it -- the r22 class, accessor +1, joins
# +0. The named-target path beside it is built by generateFilename, already
# one of the counted canonical joins.
# 9 -> 8 at #1387: the two operand joins became one sd_OperandPath() -- the
# same merge as SD1124_CANON's 8 -> 7, accessor -1 with join -1.
SD1124_ACC   := 8

# #981 (post-audit): compiles and RUNS the ENTIRE real SDCardWrite() --
# signature through closing brace, extracted verbatim from $(SD_MANAGER_SRC)
# at build time, never hand-typed -- against host stand-ins in
# test_981_sd_failnext_real_consume.head.c (no-op critical-section macros and
# LOG_E, `gFailNextWrite`, the five `gSDCardData` fields the function touches,
# and a MOCK SYS_FS_FileWrite that counts its calls and returns a byte count
# that is never -1). This is a BEHAVIOURAL check, not a textual one:
# $(FAILNEXT_BIN) above proves the source has the right SHAPE, this proves
# that shape, when actually executed, produces the right EFFECT.
#
# It extracts the whole function because extracting less did not work. The
# first revision of this target stopped the extraction at
# `taskEXIT_CRITICAL();` and let the tail file close the spliced fragment with
# a hand-written `return injectWriteFailure;` -- so the payload
# (`if (injectWriteFailure) { LOG_E(...); writeLen = -1; goto __exit; }`, the
# real SYS_FS_FileWrite() it must skip, and the `__exit: return writeLen;`)
# was never compiled or run, and the assertion was on a LOCAL BOOL. Deleting
# ONLY the `goto __exit;` from the real source left all eight binaries green
# while, on hardware, the hook consumed the arm, logged, set writeLen = -1 and
# then fell through into the real write, which succeeded and overwrote it --
# fault injection dead, nothing red. Nothing short of compiling the function's
# actual return path can see that, so now nothing short of it is compiled.
#
# The two observables the tail asserts are the function's real int return and
# the mock's call counter: fired => -1 with ZERO filesystem writes; not fired
# => the mock's byte count with exactly one. Its first case is a CONTROL that
# asserts the write IS reachable, so "zero writes" cannot pass vacuously.
#
# The stand-ins no longer need per-symbol grep guards the way the old bounded
# snippet did: with the whole function spliced in, any symbol it gains that is
# not stubbed is a compile error in the generated file. See the head file for
# the stubs' fidelity notes (one is load-bearing: the mock must never return
# -1), and for why the ORDERING mutation is deliberately NOT this file's job
# (a single-threaded host run cannot observe a concurrency property; that
# stays $(FAILNEXT_BIN)'s).
FAILNEXT_REAL_BIN := run_981_real_consume
# #1337 (g): the REAL sd_card_manager_BufferOpInFlight(), spliced verbatim
# between test_1337_buffer_op_in_flight.{head,tail}.c (same technique as
# $(FAILNEXT_REAL_BIN)). It must refuse a streaming-pool re-partition, in every
# SD mode, while an aborted SD transfer is still pending in the SPI driver.
BOIF1337_BIN := run_1337_buffer_op_in_flight
# #1337: renders the REAL SPIBus:STATs? handler's worst-case reply (every
# number at 10 digits, both rings full) and requires it to be exactly
# SPIBUS_STATS_MAX_LEN - 1 characters, so the budget cannot go stale.
SPIBUS1337_BIN := run_1337_spibus_stats_budget
# #1657: the SD card-detect poll counters (real functions spliced from drv_sdspi.c)
DETECT1657_BIN := run_1657_detect_stats
# #1657: DRV_SPI's handover capture (real functions spliced from drv_spi.c)
HANDOVER1657_BIN := run_1657_spi_handover
SCPI_IFACE_SRC := ../../firmware/src/services/SCPI/SCPIInterface.c
# #985: SD_SuspendReasonText() itself -- the function the cascade above calls.
# Third target on SCPIStorageSD.c and, for the same reason as the two above,
# the same technique: no UUT copy, no stubs, both decision SHAPES (pre-fix and
# post-fix) re-implemented against an injected environment and compared.
#
# It copies no constants either, but it does copy the SHAPE, and here the
# shape IS the whole fix: the four flags read ONCE each, ahead of every
# branch, with no call to the composed gate app_SDCard_SpiOwnedByWifi()
# (calling that AND separately re-reading its parts is the #985 defect). A
# drift back to two samples would leave this test passing green against a
# model the firmware no longer has -- which is exactly the failure a guard is
# for. So the guard reads the real function and requires exactly one call to
# each of the four flag accessors, zero to the composite, and the four arms
# still in the precedence order the test asserts.
#
# Comment lines are stripped before counting, because the function's own
# comments name both the accessors and the composite on purpose. A comment
# restyled so its lines do not begin with `*` or `/` therefore fails this
# guard -- loudly, which is the right outcome for a guard whose job is to
# notice edits to this function.
SUSPENDREASON_BIN := run_985_tests

# #1121: SYST:STR:START's SD write-arm ready-wait diagnosis -- the SIBLING of
# SUSPEND_BIN's cascade, in the other file. `grep readyWait firmware/src`
# returns exactly two functions: SCPI_StorageSDBenchmark (SCPIStorageSD.c,
# fixed by #953/#988) and SCPI_StartStreamingClaimed (SCPIInterface.c), which
# was left uncovered. #1121 ports both arms onto it.
#
# Same technique and same reason as SUSPEND_BIN -- SCPIInterface.c is not
# includable on the host (established by SCPI999_BIN, which tried: 42 direct
# includes spanning Harmony PLIB, the USB HS and WINC drivers and FreeRTOS's
# MIPS port layer) -- so the cascade, the poll loop and the reconciliation read
# are re-implemented against injected values and the pre-/post-fix shapes
# compared.
#
# It copies no CONSTANTS, so it needs no equivalent of BENCH_BIN's greps. What
# it copies is the ORDER of the FIVE arms, which is the substance: this site
# has a #498/#851 disk-full arm the SD:BENCHmark twin does not, and both new
# arms go BELOW it for the same reason they go below dir-full -- the
# CHECK_DISK_FULL rejection (sd_card_manager.c:1860-1868) raises the flag AND
# clears `mode`, so `diskFull && tornDown` is the NORMAL shape of that path,
# exactly as `dirFull && tornDown` is of the #690 one. So the guards check
# THAT, in three parts mirroring SUSPEND_BIN's three.
STARTARM_BIN := run_1121_tests

# #1098: the shared-SCPI-response-buffer Take/Give pairing of the four reply
# callbacks that used to format into a stack-local array --
# SCPI_SysLogLevelSet / SysLogLevelGet / SysLogLevelAllSet (SCPIInterface.c)
# and SCPI_StorageSDInfo (SCPIStorageSD.c).
#
# Same technique and same reason as SYSINFO_BIN and STARTARM_BIN: neither file
# is includable on the host (SCPI999_BIN established that for SCPIInterface.c,
# BENCH_BIN for SCPIStorageSD.c), so the control-flow shape of each callback is
# re-implemented against a mock Take/Give/write and the pre-/post-fix shapes
# compared.
#
# It copies ONE constant, SCPI_RESPONSE_BUF_SIZE, pinned by guard 1 below. It
# deliberately does NOT copy LOG_MODULE_COUNT -- every loop assertion is swept
# over counts 0..12 instead, so adding a log module cannot stale this file and
# no grep guard is needed for it.
REPLYBUF_BIN := run_1098_tests

# #164: JSON_StringEscape.h is header-only and dependency-free for the same
# reason AD7609Scale.h is -- the pure byte-escaping logic was split out of
# JSON_Encoder.c, which is unusable on a host (it pulls in
# state/board/BoardConfig.h -> Harmony's configuration.h/definitions.h and the
# whole board/driver graph). No UUT copy, no stubs, and NOT $(INCLUDES).
JSONESC_BIN := run_json_escape_tests

# #1481: SYST:POW:STAT 1 during a pending power-down. PowerSetGate.h has no
# Harmony includes, so the REAL decision is compiled here and compared against
# the old early return row by row; check-1481-power-set-wiring pins that
# SCPI_SetPowerState (not host-buildable) acts on each outcome.
POWERSET1481_BIN := run_1481_power_set_gate
POWERSET1481_HDR := ../../firmware/src/HAL/Power/PowerSetGate.h \
                    ../../firmware/src/HAL/Power/PowerStates.h

# #1480: Util/LogChunk.h, the word-split that sd_card_manager_LogWriteRefusal()
# uses to log a refusal reason longer than Logger's 125-byte ceiling. Pure
# header, compiled directly; no UUT copy, no stubs.
LOGCHUNK1480_BIN := run_1480_log_chunk_tests
# #910: a blank settings page gives the board's own voltage precision
BOOTPREC910_BIN := run_910_boot_precision_tests

# #947: SCPI_SysInfoTextGet's shared-response-buffer write-abort bound. Same
# situation as #943 -- SCPIInterface.c is NOT includable on the host (libscpi
# + FreeRTOS + the whole board/driver graph), so the test re-implements
# SCPI_WriteWithRetry's loop and SysInfoText_Write's two guards against a mock
# clock and mock transport, and compares pre-#947/guard-1-only/post-#947
# verdicts.
#
# That makes three firmware constants a COPY (the two SCPI_WriteWithRetry
# retry constants, shared with every other SCPI write, plus the new
# SCPI_SYSINFO_WRITE_BUDGET_MS this issue adds), PLUS the same 1000 Hz /
# 32-bit-TickType_t assumption #943 already makes (this test's MS_TO_TICKS is
# the identity only because of that). The recipe greps all of them out of the
# real source first and refuses to build if any has changed -- including the
# two FreeRTOS tick-config values, which #943 documented as an assumption but
# never pinned (found by Qodo /agentic_review on this PR: a change to either
# would silently invalidate this test's, and #943's, millisecond arithmetic
# without the build failing). Deliberately grepped here rather than adding a
# 4th grep to $(BENCH_BIN) -- this is the newer, still-open PR; #943 is
# shipped and untouched by this change.
SYSINFO_BIN := run_947_tests
SCPI_INTERFACE_SRC := ../../firmware/src/services/SCPI/SCPIInterface.c
FREERTOS_CONFIG_SRC := ../../firmware/src/config/default/FreeRTOSConfig.h

# #999: CreateSCPIContext() used to hand both the USB and TCP SCPI transport
# the SAME file-scope input-buffer and error-queue arrays. SCPIInterface.c
# itself is NOT includable on the host (same reason as SCPIStorageSD.c
# above), but the vendored libscpi sources that implement the actual
# clobber mechanism (parser.c/fifo.c/error.c + their internal dependents)
# are plain portable C with zero FreeRTOS/Harmony dependency and build
# standalone -- confirmed by libscpi's OWN Makefile, which lists exactly
# these 9 files as its whole static-library SRCS. This target links the
# real production libscpi against a minimal harness mirroring
# CreateSCPIContext's own SCPI_Init() call.
#
# USE_DEVICE_DEPENDENT_ERROR_INFORMATION is forced to 0 to match the
# firmware target (bare-metal SYSTEM_TYPE) rather than the host's
# auto-detected SYSTEM_FULL_BLOWN, which would otherwise change
# sizeof(scpi_error_t) and pull in a malloc/free path the firmware never
# takes.
#
# The test's Part B/D assume CreateSCPIContext's fixed shape (a
# ScpiContextStorage struct, one instance per transport) without being able
# to include the real declaration -- so the grep guards below pin that the
# real sources still have that shape, the same technique BENCH_BIN and
# SUSPEND_BIN use for their own non-includable UUTs. A guard failure means
# the fix's shape moved and this test's premise needs re-checking, not that
# the guard should be relaxed.
#
# An adversarial audit of an earlier version of this target (round 2) proved
# those declaration-only guards insufficient: CreateSCPIContext()'s BODY is
# never actually compiled or linked here (the harness reimplements its SHAPE
# with file-local statics, it never calls the real function), and the
# original guards only grepped for declarations and signatures -- so a
# mutation inside CreateSCPIContext()'s body ("static ScpiContextStorage
# shared; storage = &shared;", reintroducing #999's own aliasing bug)
# changed no declaration, no signature and no caller, and passed every guard
# and the whole suite.
#
# Round 3 (this state) replaced that body-text guard after an INDEPENDENT
# adversarial counter-audit defeated round 2's own three line-based greps
# three separate ways (an aliased pointer whose literal `storage->` text
# survived only in a nearby comment; re-seating `.buffer.data` and calling
# `SCPI_ErrorInit()` a second time AFTER an otherwise-correct SCPI_Init()
# call; splitting the reassignment across two physical lines to dodge a
# single-line regex) and found three false positives against legitimate
# code (a defensive NULL check; a prose comment naming
# "ScpiContextStorage instance"; writing THROUGH the pointer via `*storage =
# ...` rather than reassigning it). See
# check_999_createscpicontext_wiring.sh's own header comment for the full
# account of each and how this version closes them: the function body is
# now bounded to its own closing brace (not "signature to EOF"), comments
# are stripped and the body flattened before any keyword search, the
# wiring check is scoped to the SCPI_Init() call's own argument text rather
# than "anywhere in the body", and two new checks forbid the body from
# touching `.buffer.data` / `error_queue` / calling `SCPI_ErrorInit()`
# directly at all (#999's fix relies solely on SCPI_Init() to own that
# wiring). Mutation-proven (2026-09-11) against all of the above plus two
# more probes (a zero-whitespace reassignment, a direct `error_queue` poke)
# -- 11 cases total, each verified to fail or pass as intended; see the PR
# description for the full matrix. What this script does NOT establish is
# stated in its own header (a `union`- or pointer-arithmetic-based aliasing
# scheme is out of scope for a textual guard) -- read that before trusting
# a green run more than it proves.
#
# Actually linking SCPIInterface.c itself (the real fix) was tried first and
# rejected as impractical, not skipped by default: it has 42 direct
# #includes spanning Harmony PLIB (peripheral/gpio, the USB HS driver, the
# WINC WiFi driver), FreeRTOS (whose portmacro.h is PIC32MZ/MIPS assembly,
# not host-portable), nanopb-generated protobuf headers, and most of
# firmware/src/{HAL,state,services} -- confirmed empirically: a bare `gcc -c`
# of the file fails immediately on a missing FreeRTOS.h, and FreeRTOS.h's own
# portable/MPLAB/PIC32MZ/portmacro.h is not something a host stub can
# meaningfully fake. Stubbing that whole graph would be a second HAL, not a
# test. The textual guard is the documented second-best (per the #1016
# review brief) until a seam makes a real link tractable -- this repo has
# done exactly that seam twice before for a similarly non-includable UUT
# (AD7609Scale.h split out of AD7609.h for #889, JSON_StringEscape.h split
# out of JSON_Encoder.c for #164), which is the natural next step if this
# textual approach needs replacing rather than patching again.
SCPI999_BIN := run_999_tests
LIBSCPI_DIR := ../../firmware/src/libraries/scpi/libscpi
LIBSCPI_SRCS := $(addprefix $(LIBSCPI_DIR)/src/, \
	error.c fifo.c ieee488.c minimal.c parser.c units.c utils.c lexer.c expression.c)
# utils.c renders doubles through Util/DoubleFmt.h, which needs Ryu (#1375).
LIBSCPI_SRCS += $(DOUBLEFMT_RYU_C)
# Wildcarded, not enumerated: the sources above #include both the public
# headers under inc/scpi and the private ones beside them in src, and a
# header-only edit to either set must invalidate this binary for `make`'s
# incremental build to be trustworthy (Qodo /agentic_review, citing #983's
# same-shaped gap). A wildcard means a header ADDED to either directory is
# automatically a prerequisite too, with no separate list to keep in sync.
LIBSCPI_HDRS := $(wildcard $(LIBSCPI_DIR)/inc/scpi/*.h) $(wildcard $(LIBSCPI_DIR)/src/*.h)
SCPI_INTERFACE_H := ../../firmware/src/services/SCPI/SCPIInterface.h
SCPI_INTERFACE_C := ../../firmware/src/services/SCPI/SCPIInterface.c
USBCDC_SRC := ../../firmware/src/services/UsbCdc/UsbCdc.c
WIFI_MGR_SRC := ../../firmware/src/services/wifi_services/wifi_manager.c
APSTA1060_BIN := run_1060_tests
WIFI_TCP_SRC := ../../firmware/src/services/wifi_services/wifi_tcp_server.c
# #1056 (was #913): the spin-then-vTaskDelay(1) wait loop UserSpi.c,
# UserUart.c and UserI2c.c all use. It now exists ONCE, in
# firmware/src/HAL/WaitLoop.h, and this test compiles that header directly --
# same category as AD7609_BIN and JSONESC_BIN, not the re-implementing kind.
# So: no UUT copy, no stubs, no grep guards, and NOT $(INCLUDES) -- just
# -I$(FW_HAL) for the real header. There is no copy left to pin.
#
# It replaces run_913_tests / test_913_spi_wait_stat.c, which could only
# re-implement spi_WaitStat's loop line-for-line (none of the three drivers is
# includable on a host: FreeRTOS, Harmony's definitions.h/configuration.h, the
# DIO ownership registry) and pinned a handful of per-file constants with the
# five greps this target used to carry. See the block above $(WAITLOOP_BIN)'s
# rule for what that could and could not establish, and why #1056 ended it.
WAITLOOP_BIN := run_1056_tests
FW_HAL := ../../firmware/src/HAL
WAITLOOP_H := $(FW_HAL)/WaitLoop.h
USER_SPI_SRC := ../../firmware/src/HAL/UserSpi/UserSpi.c
USER_UART_SRC := ../../firmware/src/HAL/UserUart/UserUart.c
USER_I2C_SRC := ../../firmware/src/HAL/UserI2c/UserI2c.c

# #1004: SCPI_Help's shared-buffer write-abort bound. Same shape as
# SUSPEND_BIN's sibling SD_BENCH_SRC-style guard and #995's own host test --
# SCPIInterface.c is not includable on the host (libscpi + FreeRTOS + the
# whole board/driver graph), so this re-implements the pre-fix and post-fix
# write shapes against a mock clock and compares their verdicts. The three
# firmware constants it depends on are a COPY; the recipe greps them (plus
# the tick-rate/width assumption, same as #943/#995's grep) and refuses to
# build on drift.
HELP_BIN := run_1004_tests
SCPI_IFACE_SRC := ../../firmware/src/services/SCPI/SCPIInterface.c
FW_RTOS_CFG := ../../firmware/src/config/default/FreeRTOSConfig.h

# #958: SD:BENCHmark's scratch FILENAME. Third target on the same
# non-host-compilable file as BENCH_BIN and SUSPEND_BIN, same technique for the
# same reason: the name generation is re-implemented against injected tick
# values rather than included.
#
# It copies BOTH a format string and a length constant, and it also depends on
# two DEFECTS being absent, so the recipe carries eight guards. Three are about
# the text being right: the post-fix format expression must be present (checked
# with newlines squashed, because it wraps), the field length must still be 40,
# and the masked 16-bit form -- the original #958 defect -- must NOT be back.
#
# The other three are about the SEQUENCE field, added after Qodo found that the
# whole 32-bit tick still repeats after 49.7 days of uptime. A format pin alone
# would prove the field is in the name and nothing more, so the recipe also
# requires that the counter is ADVANCED once per run, that the advance happens
# BEFORE the format (the pre-merge audit reproduced a swap of those two steps
# passing every other guard and the whole host suite, while every name carried
# the counter's initial value), that the LOCAL copy is assigned exactly once
# outside its declaration (position alone is not enough -- a second
# assignment after the advance restores the initial value with the order pin
# still satisfied, which the pre-merge audit reproduced), that the global is
# NEVER assigned anywhere but its definition (a reset reopens the collision),
# and that the tick-only form has not come back. Each fails loudly and names
# what to re-read.
NAME_BIN := run_958_tests
SD_MGR_HDR := ../../firmware/src/services/sd_card_services/sd_card_manager.h

# #1000: the #942 SD-log-arm refusal's LOG_E line, measured against the ceiling
# Logger actually cuts at. Same host-testability constraint as HELP_BIN above
# -- SCPIInterface.c is not includable here -- but the subject is a LENGTH, not
# a control-flow shape, so there is nothing to re-implement. The test
# reproduces Logger's truncation for real and runs the actual strings through
# it.
#
# That only means anything if the strings and the ceiling are the REAL ones, so
# this recipe EXTRACTS them into $(GEN_1000) rather than letting the test carry
# copies: LOG_MESSAGE_SIZE from Logger.h, BOTH of Logger.c's reservations (the
# vsnprintf bound and the clamp -- the arithmetic is split across the two
# files, which is why both are prerequisites), and the LOG_E prefix plus the
# call site's NULL fallback from SCPIInterface.c. A firmware change to any of
# them re-derives the budget and fails if a line no longer fits, rather than
# asking to be updated.
#
# Extraction has a failure mode a grep guard does not: finding NOTHING. An
# empty prefix satisfies every budget assertion in the test while establishing
# nothing at all -- the vacuous pass. So each extraction is checked non-empty
# here, and the prefix is then ROUND-TRIPPED: reassembled into the full LOG_E
# call text and required to appear verbatim in the source, which a silently
# truncated extraction cannot satisfy. The build fails, by name, on any of it.
#
# The three SD_SuspendReasonText() strings are the one thing NOT extracted.
# They belong to that function rather than to this call site, and #1001 is
# building the mechanism that measures them against all of their callers; until
# then they are copied into the test and each full return statement is grepped
# here -- the whole statement including its closing quote and semicolon, not
# the reason's own words, which is how the guard tried in #983 was defeated (it
# matched the longer string it was meant to replace). A drifted copy fails the
# build instead of quietly measuring a string the firmware no longer emits.
SDLOG_BIN := run_1000_tests
GEN_1000  := gen_1000_log_budget.h
FW_LOG_H  := $(FW_UTIL)/Logger.h
FW_LOG_C  := $(FW_UTIL)/Logger.c

# #1029: the three sd_card_manager.c LOG_E messages whose tails -- and so
# whose operator-facing remedies -- were cut by the SAME Util/Logger.c 128-byte
# message frame #1000 (above) measures against. Same "not includable on the
# host" situation (sd_card_manager.c pulls in Harmony's file system, FreeRTOS
# and the board graph; Logger.c pulls in FreeRTOS), so this test also mirrors
# LogMessageFormatImpl and measures the REAL message texts through it --
# independently of $(SDLOG_BIN)/$(GEN_1000) above, which is #1000's own site.
# Named SDLOG1029_BIN/SDLOG1029_GEN (not SDLOG_BIN/SDLOG_GEN) specifically to
# avoid colliding with #1000's identically-shaped names when both PRs'
# Makefile hunks landed in the same window (#1025 merged first).
#
# Everything it measures -- LOG_MESSAGE_SIZE, both of Logger.c's reservations,
# the SD directory/bucket constants, sd_BuildBucketPath's format string and the
# three live LOG_E format strings -- is EXTRACTED at build time by
# gen_1029_log_budget.py rather than grepped-and-then-hand-copied. The greps
# above pin a value the test duplicates; a concatenated multi-line C string
# literal cannot be pinned that way (and a "does it still say X" grep on a
# message is the wrong guard anyway -- rewording a message must re-measure it,
# not fail the build). So the generator IS the guard: it anchors each LOG_E on
# the statement that follows it, requires that anchor exactly once, decodes the
# literal group, and round-trips it back into the source bytes -- exiting
# non-zero with a named diagnostic on anything it cannot find, finds twice, or
# cannot reproduce. Nothing is hand-copied except the three PRE-FIX message
# texts, which are frozen in the test (the fix deleted them from the source, so
# they cannot be extracted) and exist to prove the test can fail.
SDLOG1029_BIN := run_1029_tests
SDLOG1029_GEN := gen_1029_log_budget.h

SD_MGR_SRC    := ../../firmware/src/services/sd_card_services/sd_card_manager.c
SD_MGR_HDR    := ../../firmware/src/services/sd_card_services/sd_card_manager.h
PYTHON        ?= python3
# #1039: four more LOG_E messages cut by the SAME Util/Logger.c message frame
# $(SDLOG_BIN) above measures #1000's site against -- in app_freertos.c,
# SCPIADC.c and wifi_manager.c. Same host-testability situation (none of those
# three is includable here, and neither is Logger.c, which pulls in FreeRTOS),
# so this test also mirrors LogMessageFormatImpl and runs the REAL texts
# through it. Independent of $(SDLOG_BIN)/$(GEN_1000): different sites,
# separate extraction, its own mirror -- a mistake in one does not become the
# other's baseline.
#
# The extraction is a Python generator rather than the sed/grep pipeline
# $(SDLOG_BIN) uses, because three of these four format strings are
# concatenated across physical lines and a shell one-liner cannot reassemble
# one without risking a FRAGMENT -- and a fragment understates a message's
# length, which passes every assertion in the test while checking nothing.
# gen_1039_log_budget.py anchors each site on the CODE that gates it (never on
# the message text: a re-word must re-MEASURE, not fail the build), requires
# the anchor to be unique, refuses a literal run that is not followed by ','
# or ')', and pins each site's conversion signature so a changed substitution
# count re-derives the worst case instead of being measured with stale
# arguments. It exits non-zero with a named diagnostic on any of that.
#
# WHAT IT SHARES WITH tools/lint/log_budget.py, AND WHAT IT MUST NOT.
#
# ⛔ An earlier revision of this comment said it "deliberately does NOT reuse
# tools/lint/log_budget.py's parser". That stopped being true, on purpose, and
# the comment outlived the decision -- so read the split precisely:
#
#   * the MEASUREMENT is not shared, and must never be. That tool is the
#     static gate, and it MODELS truncation; this test's value is running the
#     real strings through real vsnprintf. The model must not sit on both
#     sides of the check.
#   * the CEILING READER is shared, and must be. `LOG_MESSAGE_SIZE - 2` and
#     the min() clamp are two integers transcribed out of Logger.c, with one
#     right answer, so two readers can only agree or be wrong -- and they
#     silently disagreed twice (codex audit on #1110 r4 and r5).
#
# $(LOG_BUDGET_GATE) is therefore a REAL BUILD INPUT of $(LOG1039_GEN), not a
# neighbouring tool. It is listed as a prerequisite below and in
# host-tests.yml's path filters; `gen_1039_log_budget.py --self-test` asserts
# both of those registrations still exist, so the edge cannot be dropped
# silently the way it was when the seam was first added (r5 finding 4).
LOG1039_BIN := run_1039_tests
LOG1039_GEN := gen_1039_log_budget.h
FW_APP_SRC  := ../../firmware/src/app_freertos.c
FW_ADC_SCPI := ../../firmware/src/services/SCPI/SCPIADC.c
FW_WIFI_SRC := ../../firmware/src/services/wifi_services/wifi_manager.c
# Imported by gen_1039_log_budget.py at run time (see _gate()). Same shape as
# $(CDEF) below: a tools/lint module a host-test target genuinely reads.
LOG_BUDGET_GATE := ../../tools/lint/log_budget.py
PYTHON      ?= python3

# #1039 (PR #1116, split from the parked #1110): the four LOG_E messages
# #1039 shortened, measured against the SAME ceiling $(SDLOG_BIN) measures --
# Logger's real truncation, not an arithmetic estimate of it. Deliberately
# independent of PR #1110's parked tests/host/gen_1039_log_budget.py /
# tools/lint/log_budget.py (13 confirmed defects across two audit rounds per
# PR #1116's own description, while the four message edits themselves drew
# zero findings in either round -- which is why #1116 exists as the
# split-out PR). So unlike $(SDLOG_BIN) above, this target extracts NOTHING
# at build time and generates no header: it hardcodes copies of the four
# shipped format strings (and, as a frozen historical control proving the
# harness has teeth, the four pre-#1039 originals) and reproduces
# LogMessageFormatImpl's truncation against them directly -- the same
# technique $(SDLOG_BIN) uses for its own strings, just without the
# extraction step, which is proportionate to a 62-line message change.
#
# What COULD silently drift is therefore the four hardcoded copies, not a
# generated ceiling -- so the recipe greps each shipped format string's
# literal source lines back out of the three files #1039 touched and fails
# the build if any no longer matches exactly, the same technique
# $(SDLOG_BIN)'s own REASON_* guard above uses for SD_SuspendReasonText()'s
# three return strings. The three Logger.h/.c ceiling lines get the same
# plain grep treatment (restated here rather than shared with $(SDLOG_BIN)'s
# sed extraction, since nothing downstream needs the numbers as a generated
# header).
LOGCEIL_BIN  := run_1039_log_ceiling_tests
LOGCEIL_SRC1 := ../../firmware/src/app_freertos.c
LOGCEIL_SRC2 := ../../firmware/src/services/SCPI/SCPIADC.c
LOGCEIL_SRC3 := ../../firmware/src/services/wifi_services/wifi_manager.c

# Every binary depends on this file as well as on its sources. 19 of the
# targets below carry GUARDS in their recipes -- greps that fail the build when
# the firmware text they model has moved -- and a guard that is only re-run when
# a source changes is not re-run when the GUARD itself changes. CI is unaffected
# either way (Actions checks out clean, so `make run` always builds from
# nothing); this is for the local incremental build, where the binary outliving
# an edited recipe is exactly how a guard goes quiet. Qodo, PR #983.
#
# The count moves every time a guarded suite is added and it has been wrong
# more than once -- it read "Two" while four targets were guarded, then
# "Four" on one branch and "Two" on another, which is how this merge found
# it. Guarded now: BENCH_BIN, SUSPEND_BIN, HELP_BIN, NAME_BIN, SDLOG_BIN.
# Naming them rather than only counting them makes the next drift visible
# instead of arithmetic.
RECIPES := Makefile

# #924: the per-session SD integrity manifest. Same category as AD7609_BIN and
# JSONESC_BIN -- the pure text operations were split into
# firmware/src/Util/SdManifest.h so this test compiles the REAL header rather
# than a copy of its shape (sd_card_manager.c is not includable on a host:
# Harmony, FreeRTOS, FatFs and the whole board graph). CRC32.c is LINKED IN
# for the same reason it needs no stub -- it includes nothing but its own
# header -- so the accumulation claims are made against the real implementation
# too, not a reference one.
#
# It DOES carry grep guards, and they pin something the two targets above have
# no equivalent of. The suite proves the two pieces are correct; it cannot see
# whether sd_card_manager.c still USES them. Two things would silently void the
# whole feature while leaving every assertion here green:
#   - the running CRC stops being folded in SDCardWrite(), the single funnel
#     every stream-file byte passes through, so the recorded CRC covers only
#     part of the file;
#   - lines stop being rendered through SdManifest_FormatLine, so the format
#     this suite pins is no longer the format written to the card.
# Both are exactly the "test passes against a model the firmware no longer
# has" failure the guards elsewhere in this file exist for, so they fail the
# BUILD rather than being left to the bench.
MANIFEST_BIN := run_924_tests
GATE1124_BIN := run_1124_tests
# #1124 r40 finding 3: the REAL rotation-suffix parse, spliced verbatim out of
# $(SD_MANAGER_SRC) by splice_c_funcs.py and run against a host filesystem
# stand-in -- behaviour, not a model and not a text pin. See
# test_1124_r40_real_scan.c. (Finding 2's scan-directory functions left with
# the foreign-manifest scan, #1367.)
REALSCAN1124_BIN := run_1124_r40_real_scan
REALSCAN1124_GEN := gen_1124_r40_splice.h
REALSCAN1124_FUNCS := sd_leafExtension sd_NameIsRotationPartOfExistingManifest
# #1368: the stale-manifest inspector, run for real (see test_1368_inspector_real.c).
INSP1368_GEN := gen_1368_inspector_splice.h
INSP1368_BIN := run_1368_inspector_real
# #1124 r11 finding 4: the bucket-name prefix the test's guard must match, read
# out of the REAL sd_card_manager.h at parse time. A hand-copied constant that
# drifts keeps PASSING while checking nothing -- and this guard's correctness is
# exactly "the prefix checked here is the prefix buckets are named with". Empty
# is fatal in the recipe below, never a default.
SD_BUCKET_PREFIX := $(shell sed -n 's/^[[:space:]]*#define[[:space:]]\{1,\}SD_CARD_MANAGER_BUCKET_PREFIX[[:space:]]\{1,\}\("[^"]*"\).*/\1/p' ../../firmware/src/services/sd_card_services/sd_card_manager.h | head -1)
SD_MANAGER_SRC := ../../firmware/src/services/sd_card_services/sd_card_manager.c
# =====================================================================
# ⛔ PLACED AFTER `RECIPES := Makefile` ON PURPOSE, and the first version of
# this block was not. make expands a prerequisite list when it READS the
# rule, so with the rule above that assignment `$(RECIPES)` expanded to
# NOTHING: the guard silently stopped re-running when its own recipe changed.
# Caught by tools/lint/make_prereq_audit.py in CI, not by anything local --
# the rule looked correct and the suite passed.
# =====================================================================
# #1366: the default-name walk. Compiles the REAL Util/SdDefaultName.h, the
# header sd_card_manager.c's open path calls; only the four filesystem
# questions are faked. Header-only, so no generated extract.
# #1426: the same binary tests SdFile_DefaultRestorable, which SD:FILE asks
# before restoring the default-name mode. check_1426_sdfile_default_wiring.py
# runs in this recipe and pins that the setter asks it (post-strip name, the
# walk's own base and bound) before committing anything, refuses a malformed
# flag instead of reading it as omitted,
# commits the flag with the name, and that SD:FILE? reports it.
DEFNAME1366_BIN := run_1366_tests

$(DEFNAME1366_BIN): test_1366_default_name.c test_framework.h $(FW_UTIL)/SdDefaultName.h $(FW_UTIL)/SdPartScan.h $(FW_UTIL)/SdManifest.h check_1426_sdfile_default_wiring.py $(SD_BENCH_SRC) $(SD_MANAGER_SRC) $(RECIPES)
	@python3 check_1426_sdfile_default_wiring.py --self-test >/dev/null \
	  || { python3 check_1426_sdfile_default_wiring.py --self-test; exit 1; }
	@python3 check_1426_sdfile_default_wiring.py >/dev/null \
	  || { python3 check_1426_sdfile_default_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(DEFNAME1366_BIN) test_1366_default_name.c

# #1336: SD:BENCHmark? 1 reports the file the benchmark wrote. Compiles the
# REAL Util/SdBenchReport.h (reply formatter, own-file test, part count).
# check_1336_bench_wiring.py runs in the recipe and pins that the query reads
# its argument and writes only the formatter's reply, that the benchmark takes
# its first-file snapshot after the readiness wait and keeps it only for its
# own scratch name, and that the manager latches each session end.
BENCHREP1336_BIN := run_1336_tests

$(BENCHREP1336_BIN): test_1336_bench_report.c test_framework.h $(FW_UTIL)/SdBenchReport.h check_1336_bench_wiring.py $(SD_BENCH_SRC) $(SD_MANAGER_SRC) $(RECIPES)
	@python3 check_1336_bench_wiring.py --self-test >/dev/null \
	  || { python3 check_1336_bench_wiring.py --self-test; exit 1; }
	@python3 check_1336_bench_wiring.py >/dev/null \
	  || { python3 check_1336_bench_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(BENCHREP1336_BIN) test_1336_bench_report.c

# #1386: the file operand SD:GET, SD:CRC and SD:DELete accept. Compiles the
# REAL Util/SdOperand.h against the REAL naming code: sd_leafExtension,
# extractBaseFilename, sd_BuildBucketPath and generateFilename are spliced out
# of sd_card_manager.c, and the limits they are driven to (name length, split
# cap, bucket count, bucket prefix) out of the manager's own #defines. Each
# function and each #define must be found exactly once, so a rename or a second
# copy fails the build instead of testing a stale rule. The test then checks
# that every name the device can write is accepted.
# check_1386_operand_wiring.py runs in the recipe and pins that the three sites
# compare against SdOperand_Limit(rooted) after the operand resolution and before
# the path rules and the opFile copy, that GET's refusal pushes -224, that opFile
# and the manager's INIT check use the rooted-aware limit, and the constant
# asserts. #1387 extends both: the test checks the root-anchored "/<path>" form,
# and the pin checks how opRooted is written and used (its R rows).
OPERAND1386_BIN := run_1386_tests
OPERAND1386_GEN := gen_1386_names.h
OPERAND1386_DGEN := gen_1386_defs.h
OPERAND1386_HDR := ../../firmware/src/services/sd_card_services/sd_card_manager.h
OPERAND1386_FNS := 'static const char* sd_leafExtension(const char* path) {' \
                   'static void extractBaseFilename(const char* filename) {' \
                   'static bool sd_BuildBucketPath(char* out, size_t outLen, const char* dir,' \
                   'static void generateFilename(char* outPath, size_t maxLen, uint32_t counter,'
OPERAND1386_DEFS := '$(SD_MGR_SRC):SD_CARD_MANAGER_MAX_SPLIT_FILES' \
                    '$(SD_MGR_SRC):SD_CARD_MANAGER_MAX_DIR_FILES' \
                    '$(SD_MGR_SRC):SD_CARD_MANAGER_MAX_BUCKET' \
                    '$(OPERAND1386_HDR):SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX' \
                    '$(OPERAND1386_HDR):SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX' \
                    '$(OPERAND1386_HDR):SD_CARD_MANAGER_BUCKET_PREFIX'

$(OPERAND1386_BIN): test_1386_sd_operand.c test_framework.h $(FW_UTIL)/SdOperand.h $(FW_UTIL)/SdManifest.h check_1386_operand_wiring.py ../../firmware/src/services/SCPI/SCPIStorageSD.c $(SD_MGR_SRC) $(OPERAND1386_HDR) $(RECIPES)
	@python3 check_1386_operand_wiring.py --self-test >/dev/null \
	  || { python3 check_1386_operand_wiring.py --self-test; exit 1; }
	@python3 check_1386_operand_wiring.py >/dev/null \
	  || { python3 check_1386_operand_wiring.py; exit 1; }
	@: > $(OPERAND1386_GEN); : > $(OPERAND1386_DGEN); \
	 for d in $(OPERAND1386_DEFS); do \
	   src=$${d%%:*}; name=$${d#*:}; \
	   n=`tr -d '\r' < $$src | grep -cE "^#define $$name[[:space:]]"`; \
	   test "$$n" = 1 || { echo "ERROR: '#define $$name' found $$n time(s) in $$src"; : > $(OPERAND1386_DGEN); exit 1; }; \
	   tr -d '\r' < $$src | grep -E "^#define $$name[[:space:]]" >> $(OPERAND1386_DGEN); \
	 done; \
	 for f in $(OPERAND1386_FNS); do \
	   n=`tr -d '\r' < $(SD_MGR_SRC) | grep -cxF "$$f"`; \
	   test "$$n" = 1 || { echo "ERROR: '$$f' found $$n time(s) in $(SD_MGR_SRC)"; : > $(OPERAND1386_GEN); exit 1; }; \
	   body=`tr -d '\r' < $(SD_MGR_SRC) | awk -v f="$$f" '$$0 == f { p = 1 } p { print } p && /^}/ { p = 0 }'`; \
	   last=`printf '%s\n' "$$body" | tail -1 | tr -d '[:space:]'`; \
	   test "$$last" = "}" || { echo "ERROR: '$$f' did not end in '}'"; : > $(OPERAND1386_GEN); exit 1; }; \
	   printf '%s\n' "$$body" >> $(OPERAND1386_GEN); \
	 done
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(OPERAND1386_BIN) test_1386_sd_operand.c

# #1427: the ENAble:VOLTage:DC <mask> range. Compiles the REAL
# Util/AdcEnableMask.h. check_1427_mask_width_wiring.py runs in the recipe and
# pins that SCPIADC.c's query and setter take their width from the one helper
# and that the setter checks before it stages anything; its --self-test proves
# the pin fires on seven mutants.
# #1422: a remount after a failed write waits for the card (sd_RemountStep).
# check_1422_remount_step.py compiles the REAL sd_RemountStep against the REAL
# sd_card_manager_mode_t and SYS_FS_ERROR enums, runs 540 cases from an oracle
# that reads its bounds from the source, kills 7 behaviour mutants, and pins
# the MOUNT_DISK wiring (W1-W5). It writes a runner that replays its verdict.
REMOUNT1422_BIN := run_1422_tests

$(REMOUNT1422_BIN): check_1422_remount_step.py check_1427_mask_width_wiring.py $(SD_MANAGER_SRC) ../../firmware/src/services/sd_card_services/sd_card_manager.h ../../firmware/src/config/default/system/fs/sys_fs.h $(SDSPI_DRV_SRC) $(SD_BENCH_SRC) ../../firmware/src/config/default/configuration.h
	python3 check_1422_remount_step.py --out $(REMOUNT1422_BIN)

# #1422: after a card drop the session manifest resumes and the lost records
# are written again (operator ruling 2026-12-11). check_1422_manifest_rewrite.py
# compiles the REAL append/write/hold/sync/close/resume functions against a
# fake card whose writes land only on a sync, runs 17 drop scenarios asserting
# the bytes on the card, kills 24 behaviour mutants, and pins W1-W4.
MANIFEST1422_BIN := run_1422_manifest_tests

$(MANIFEST1422_BIN): check_1422_manifest_rewrite.py check_1422_remount_step.py check_1427_mask_width_wiring.py $(SD_MANAGER_SRC)
	python3 check_1422_manifest_rewrite.py --out $(MANIFEST1422_BIN)

# #1445: the bytes a closed stream file never got onto the card are counted.
# check_1445_unsynced_tail.py compiles the REAL sd_NoteStreamWrite ..
# sd_BookUnsyncedTail against a fake file layer that models f_sync, states the
# bytes on the card and the bytes booked for each case, kills its behaviour
# and wiring mutants, and pins W1-W6.
TAIL1445_BIN := run_1445_tests

$(TAIL1445_BIN): check_1445_unsynced_tail.py check_1422_manifest_rewrite.py check_1422_remount_step.py check_1427_mask_width_wiring.py $(SD_MANAGER_SRC)
	python3 check_1445_unsynced_tail.py --out $(TAIL1445_BIN)

MASK1427_BIN := run_1427_tests

$(MASK1427_BIN): test_1427_adc_mask_range.c test_framework.h $(FW_UTIL)/AdcEnableMask.h check_1427_mask_width_wiring.py $(FW_ADC_SCPI) $(RECIPES)
	@python3 check_1427_mask_width_wiring.py --self-test >/dev/null \
	  || { python3 check_1427_mask_width_wiring.py --self-test; exit 1; }
	@python3 check_1427_mask_width_wiring.py >/dev/null \
	  || { python3 check_1427_mask_width_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(MASK1427_BIN) test_1427_adc_mask_range.c

# #1443: idle ADC conversions are re-armed once the last one completed, so
# idle MEAS:VOLT:DC? and the SYST:INFo? rails stay live (before #1443 a module
# went BUSY after its one idle conversion per power-up and never came back).
# Compiles the REAL Util/AdcIdleRearm.h; its CONTROL row runs main's rule and
# must see exactly one trigger, and its session model has a CONTROL row per
# hazard (START leak, STOP retrigger, split admission). The wiring check runs
# in the recipe and pins the atomic admission in ADC_Tasks, the START/STOP
# drain placement in streaming.c and the single-writer completion sequences;
# its --self-test proves the pin fires on twenty mutants.
FW_HAL_ADC := ../../firmware/src/HAL/ADC.c
FW_1443_SRCS := $(FW_HAL_ADC) ../../firmware/src/services/streaming.c ../../firmware/src/HAL/ADC/MC12bADC.c ../../firmware/src/HAL/ADC/AD7609.c
IDLE1443_BIN := run_1443_tests

$(IDLE1443_BIN): test_1443_adc_idle_rearm.c test_framework.h $(FW_UTIL)/AdcIdleRearm.h check_1443_idle_rearm_wiring.py check_1427_mask_width_wiring.py $(FW_1443_SRCS) $(RECIPES)
	@python3 check_1443_idle_rearm_wiring.py --self-test >/dev/null \
	  || { python3 check_1443_idle_rearm_wiring.py --self-test; exit 1; }
	@python3 check_1443_idle_rearm_wiring.py >/dev/null \
	  || { python3 check_1443_idle_rearm_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(IDLE1443_BIN) test_1443_adc_idle_rearm.c

# #1443(b): MEAS:VOLT:DC? reports an enabled, never-converted slot as the
# SCPI not-a-number value. Compiles the REAL Util/MeasSlot.h.
# check_1443b_meas_slot_wiring.py runs in the recipe and pins that the
# "converted" flag is set only by BoardData_Set(AIN_LATEST), inside its
# critical section in both the ISR and task branch, cleared only at init, and
# that both MEAS forms decide through it; its --self-test kills 12 mutants.
MEAS1443B_BIN := run_1443b_tests

$(MEAS1443B_BIN): test_1443b_meas_slot.c test_framework.h $(FW_UTIL)/MeasSlot.h check_1443b_meas_slot_wiring.py check_1427_mask_width_wiring.py ../../firmware/src/state/data/BoardData.c $(FW_ADC_SCPI) $(RECIPES)
	@python3 check_1443b_meas_slot_wiring.py --self-test >/dev/null \
	  || { python3 check_1443b_meas_slot_wiring.py --self-test; exit 1; }
	@python3 check_1443b_meas_slot_wiring.py >/dev/null \
	  || { python3 check_1443b_meas_slot_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(MEAS1443B_BIN) test_1443b_meas_slot.c

# #1485: SYSTem:DIAGnostic:ADC?'s STALE field and SYSTem:INFo?'s stale line
# decide through the REAL Util/AdcDiagStale.h (age >= 2 s, no scan since boot,
# or an OBDiag=0 stream). Its CONTROL row runs main's DIAG:ADC? rule and must
# miss every standby age. check_1485_diag_stale_wiring.py runs in the recipe
# and pins that both commands ask the helper and keep no private threshold;
# its --self-test kills its mutants against an unmutated CONTROL.
STALE1485_BIN := run_1485_tests

$(STALE1485_BIN): test_1485_diag_stale.c test_framework.h $(FW_UTIL)/AdcDiagStale.h check_1485_diag_stale_wiring.py check_1427_mask_width_wiring.py $(SCPI_IFACE_SRC) $(RECIPES)
	@python3 check_1485_diag_stale_wiring.py --self-test >/dev/null \
	  || { python3 check_1485_diag_stale_wiring.py --self-test; exit 1; }
	@python3 check_1485_diag_stale_wiring.py >/dev/null \
	  || { python3 check_1485_diag_stale_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(STALE1485_BIN) test_1485_diag_stale.c

# #1434: CONFigure:ADC:SINGleend <mask> refuses a bit its query cannot report.
# check_1434_singleend_mask.py extracts the REAL AdcSingleEndReportableMask from
# SCPIADC.c, compiles it against the REAL Util/AdcEnableMask.h, runs the cases
# and kills its mutants, and pins (W1-W5) that the getter and setter share that
# one set and that the setter refuses before any write.
SINGLE1434_BIN := run_1434_tests

$(SINGLE1434_BIN): check_1434_singleend_mask.py check_1427_mask_width_wiring.py hash_function.py ../../tools/lint/cdef.py $(FW_UTIL)/AdcEnableMask.h $(FW_ADC_SCPI) $(RECIPES)
	python3 check_1434_singleend_mask.py --out $(SINGLE1434_BIN)

# #1362: a mode-NONE sd_UpdateSettingsImpl() call while the manager is idle and
# the device is unpowered must not force DEINIT (the SD task, parked in
# WAIT_POWER_UP, never steps it, and DEINIT reads as busy until power-up).
# check_1362_standby_deinit.py compiles the REAL sd_ArmNeedsDeinit and
# app_SDCard_PowerAllowsSd against the REAL enums, kills 6 behaviour mutants,
# and pins the call site and the SD task's use of the predicate (W1-W4).
STANDBY1362_BIN := run_1362_tests

$(STANDBY1362_BIN): check_1362_standby_deinit.py check_1427_mask_width_wiring.py hash_function.py ../../tools/lint/cdef.py $(SD_MANAGER_SRC) $(FW_SVC)/sd_card_services/sd_card_manager.h $(APP_FREERTOS_SRC) ../../firmware/src/app_freertos.h $(FW_HAL)/Power/PowerStates.h $(RECIPES)
	python3 check_1362_standby_deinit.py --out $(STANDBY1362_BIN)

# #1439: an SD operation must not be ARMED while the device is not powered
# (the SD task never runs it; a waiting command sits out its timeout, and the
# stored DEINIT reads as busy until power-up). check_1439_standby_arm.py pins
# the arm-time gate and the SCPI entry refusal on app_SDCard_PowerAllowsSd()
# (whose behaviour check_1362 already tests) and a census of every arming entry
# point (W1-W3), each against a wiring mutant.
STANDBY1439_BIN := run_1439_tests

$(STANDBY1439_BIN): check_1439_standby_arm.py check_1362_standby_deinit.py check_1427_mask_width_wiring.py hash_function.py ../../tools/lint/cdef.py $(SD_MANAGER_SRC) $(SD_BENCH_SRC) $(RECIPES)
	python3 check_1439_standby_arm.py --out $(STANDBY1439_BIN)

# #1167: SYST:STR:STATS?'s SdFreeBytes/SdFreeAgeMs. Two REAL extracts, compiled
# against the REAL FATFS struct from ff.h: FATFS_getfree_cached() out of the
# vendored sys_fs_fat_interface.c (the DAQiFi patch) and the publisher, reset
# and getter out of sd_card_manager.c. NO SCAN is a LINK property: the test
# defines no f_getfree/get_fat/SYS_FS_DriveSectorGet, so an extract that calls
# one does not link. Each extract is checked non-empty AND to end at a closing
# brace, so a moved anchor fails here by name instead of compiling nothing.
# The WRITE_TO_FILE refresh is inline in the state machine, so it is pinned by
# text: exactly one sd_FreePublishCached() and no call that can scan.
SDFREE1167_BIN := run_1167_tests
SDFREE1167_GEN := gen_1167_accessor.h gen_1167_publish.h
SDFREE1167_FATIF := ../../firmware/src/config/default/system/fs/src/sys_fs_fat_interface.c
SDFREE1167_FFDIR := ../../firmware/src/config/default/system/fs/fat_fs/file_system
SDFREE1167_SDM := ../../firmware/src/services/sd_card_services/sd_card_manager.c
$(SDFREE1167_BIN): test_1167_sd_free.c test_framework.h stubs/sdfree_1167/device.h \
                   $(SDFREE1167_FATIF) $(SDFREE1167_SDM) $(SDFREE1167_FFDIR)/ff.h $(SDFREE1167_FFDIR)/ffconf.h $(RECIPES)
	@tr -d '\r' < $(SDFREE1167_FATIF) \
	  | awk '/^bool FATFS_getfree_cached \(/{f=1} f{print} f&&/^\}/{exit}' > gen_1167_accessor.h
	@tr -d '\r' < $(SDFREE1167_SDM) \
	  | awk '/^\/\* #1167: the card.s free space, for SYST:STR:STATS/{f=1} \
	         f{print} f&&/^void sd_card_manager_GetSessionFree\(/{g=1} g&&/^\}/{exit}' > gen_1167_publish.h
	@for g in $(SDFREE1167_GEN); do \
	   test -s $$g && tail -1 $$g | grep -qx '}' \
	    || { echo "ERROR: #1167 extract $$g is empty or does not end at a"; \
	         echo "       closing brace -- an anchor in the source moved."; \
	         exit 1; }; \
	 done
	@grep -c 'sd_FreePublishCached\|sd_card_manager_ResetSessionFree\|sd_card_manager_GetSessionFree' gen_1167_publish.h \
	  | grep -qx '[3-9]' \
	  || { echo "ERROR: gen_1167_publish.h lacks the #1167 publisher/reset/getter."; exit 1; }
	@tr -d '\r' < $(SDFREE1167_SDM) \
	  | awk '/case SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE:/{f=1} \
	         /case SD_CARD_MANAGER_PROCESS_STATE_READ_FROM_FILE:/{exit} f{print}' > .sd1167_wtf.$$$$; \
	 pub=`grep -c 'sd_FreePublishCached();' .sd1167_wtf.$$$$`; \
	 scan=`grep -cE 'SYS_FS_DriveSectorGet|f_getfree|FATFS_getclusters|FATFS_getfree[^_]' .sd1167_wtf.$$$$`; \
	 rm -f .sd1167_wtf.$$$$; \
	 test "$$pub" -eq 1 && test "$$scan" -eq 0 \
	  || { echo "ERROR: the WRITE_TO_FILE state in $(SDFREE1167_SDM) must refresh"; \
	       echo "       the #1167 reading through sd_FreePublishCached() exactly once"; \
	       echo "       and call nothing that can scan the FAT."; \
	       echo "         sd_FreePublishCached() calls: $$pub (expected 1)"; \
	       echo "         scanning calls:              $$scan (expected 0)"; \
	       exit 1; }
	$(CC) $(CFLAGS) -Istubs/sdfree_1167 -I$(SDFREE1167_FFDIR) -I. -o $(SDFREE1167_BIN) test_1167_sd_free.c

# #1367: the part-name scan and the ",1" foreign-part test. Compiles the REAL
# Util/SdPartScan.h; only the filesystem is faked. One case per row of the
# cross-layout table in docs/SD_SUBSYSTEM.md. Header-only, so no extract.
PARTSCAN1367_BIN := run_1367_tests

$(PARTSCAN1367_BIN): test_1367_part_scan.c test_framework.h $(FW_UTIL)/SdPartScan.h $(FW_UTIL)/SdDefaultName.h $(FW_UTIL)/SdManifest.h $(RECIPES)
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(PARTSCAN1367_BIN) test_1367_part_scan.c

# #1532: the folders a file change must search. The judge is the REAL card
# driver (ff.c) on a RAM disk: every name it finds must be in a listed folder.
# check_1532_wiring.py pins what that test cannot see, the state machine around
# the list. ff.c is vendored and compiled without our warning flags.
FOLDERS1532_BIN := run_1532_tests
FOLDERS1532_FAT := ../../firmware/src/config/default/system/fs/fat_fs
FOLDERS1532_SDM := ../../firmware/src/services/sd_card_services/sd_card_manager.c
FOLDERS1532_INC := -Istubs/ff_1532 -I$(FOLDERS1532_FAT)/file_system -I$(FOLDERS1532_FAT)/hardware_access -I$(FW_UTIL) -I.

$(FOLDERS1532_BIN): test_1532_name_folders.c check_1532_wiring.py test_framework.h stubs/ff_1532/device.h \
                    $(FW_UTIL)/SdPartScan.h $(FW_UTIL)/SdDefaultName.h $(FW_UTIL)/SdManifest.h $(FOLDERS1532_SDM) \
                    $(FOLDERS1532_FAT)/file_system/ff.c $(FOLDERS1532_FAT)/file_system/ffunicode.c \
                    $(FOLDERS1532_FAT)/file_system/ff.h $(FOLDERS1532_FAT)/file_system/ffconf.h \
                    $(FOLDERS1532_FAT)/hardware_access/diskio.h $(RECIPES)
	python3 check_1532_wiring.py $(FOLDERS1532_SDM) test_1532_name_folders.c
	$(CC) -std=gnu11 -O1 -w $(FOLDERS1532_INC) -o $(FOLDERS1532_BIN) test_1532_name_folders.c \
	      $(FOLDERS1532_FAT)/file_system/ff.c $(FOLDERS1532_FAT)/file_system/ffunicode.c

# #1797: the file-system check after a mount must not scan the FAT. The judge
# is the REAL FatFs (ff.c) on a RAM disk that counts sector reads, mounted by
# the REAL FATFS_mount(); FATFS_mount/FATFS_getfree/FATFS_fs_type come out of
# the vendored sys_fs_fat_interface.c and sd_MountedFsIsFat() out of
# sd_card_manager.c, each checked non-empty and ending at a closing brace. The
# MOUNT_DISK state is pinned by text: it calls sd_MountedFsIsFat() once and
# nothing that can scan. ff.c is vendored and compiled without our warnings.
MOUNT1797_BIN := run_1797_tests
MOUNT1797_GEN := gen_1797_fatif.h gen_1797_check.h
MOUNT1797_FAT := ../../firmware/src/config/default/system/fs/fat_fs
MOUNT1797_FATIF := ../../firmware/src/config/default/system/fs/src/sys_fs_fat_interface.c
MOUNT1797_SDM := ../../firmware/src/services/sd_card_services/sd_card_manager.c
$(MOUNT1797_BIN): test_1797_mount_type.c test_framework.h stubs/ff_1532/device.h \
                  $(MOUNT1797_FATIF) $(MOUNT1797_SDM) \
                  $(MOUNT1797_FAT)/file_system/ff.c $(MOUNT1797_FAT)/file_system/ffunicode.c \
                  $(MOUNT1797_FAT)/file_system/ff.h $(MOUNT1797_FAT)/file_system/ffconf.h \
                  $(MOUNT1797_FAT)/hardware_access/diskio.h $(RECIPES)
	@tr -d '\r' < $(MOUNT1797_FATIF) \
	  | awk '/^int FATFS_mount \( uint8_t vol \)/{f=1} /^int FATFS_getfree \(/{f=1} /^uint8_t FATFS_fs_type \(/{f=1} \
	         f{print} f&&/^\}/{f=0}' > gen_1797_fatif.h
	@tr -d '\r' < $(MOUNT1797_SDM) \
	  | awk '/^extern uint8_t FATFS_fs_type\(uint8_t vol\);/{f=1} f{print} f&&/^\}/{exit}' > gen_1797_check.h
	@for g in $(MOUNT1797_GEN); do \
	   test -s $$g && tail -1 $$g | grep -qx '}' \
	    || { echo "ERROR: #1797 extract $$g is empty or does not end at a"; \
	         echo "       closing brace -- an anchor in the source moved."; \
	         exit 1; }; \
	 done
	@test `grep -cE '^(int FATFS_mount|int FATFS_getfree|uint8_t FATFS_fs_type) \(' gen_1797_fatif.h` -eq 3 \
	  || { echo "ERROR: gen_1797_fatif.h lacks FATFS_mount/FATFS_getfree/FATFS_fs_type."; exit 1; }
	@tr -d '\r' < $(MOUNT1797_SDM) \
	  | awk '/case SD_CARD_MANAGER_PROCESS_STATE_MOUNT_DISK:/{f=1} \
	         /case SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK:/{exit} f{print}' > .sd1797_mount.$$$$; \
	 chk=`grep -c 'sd_MountedFsIsFat(&fsType)' .sd1797_mount.$$$$`; \
	 scan=`grep -cE 'SYS_FS_DriveSectorGet|f_getfree|FATFS_getclusters|FATFS_getfree' .sd1797_mount.$$$$`; \
	 logt=`grep -c '(int)fsType);' .sd1797_mount.$$$$`; \
	 rm -f .sd1797_mount.$$$$; \
	 test "$$chk" -eq 1 && test "$$scan" -eq 0 && test "$$logt" -eq 1 \
	  || { echo "ERROR: the MOUNT_DISK state in $(MOUNT1797_SDM) must check the"; \
	       echo "       file system through sd_MountedFsIsFat(&fsType) exactly once,"; \
	       echo "       log that type, and call nothing that can scan the FAT."; \
	       echo "         sd_MountedFsIsFat calls: $$chk (expected 1)"; \
	       echo "         scanning calls:          $$scan (expected 0)"; \
	       echo "         logged fsType:           $$logt (expected 1)"; \
	       exit 1; }
	$(CC) -std=gnu11 -O1 -w -Istubs/ff_1532 -I$(MOUNT1797_FAT)/file_system -I$(MOUNT1797_FAT)/hardware_access -I. \
	      -o $(MOUNT1797_BIN) test_1797_mount_type.c \
	      $(MOUNT1797_FAT)/file_system/ff.c $(MOUNT1797_FAT)/file_system/ffunicode.c

# #1801: SPACe? writes its scan's free count back (f_syncvol, a patch to the
# vendored ff.c). The judge is the REAL ff.c on a RAM disk, as for #1532;
# check_1801_wiring.py pins the GET_SPACE state around the call.
SPACE1801_BIN := run_1801_tests

$(SPACE1801_BIN): test_1801_space_writeback.c check_1801_wiring.py test_framework.h stubs/ff_1532/device.h $(FOLDERS1532_SDM) \
                  $(FOLDERS1532_FAT)/file_system/ff.c $(FOLDERS1532_FAT)/file_system/ffunicode.c \
                  $(FOLDERS1532_FAT)/file_system/ff.h $(FOLDERS1532_FAT)/file_system/ffconf.h \
                  $(FOLDERS1532_FAT)/hardware_access/diskio.h $(RECIPES)
	python3 check_1801_wiring.py $(FOLDERS1532_SDM)
	$(CC) -std=gnu11 -O1 -w $(FOLDERS1532_INC) -o $(SPACE1801_BIN) test_1801_space_writeback.c \
	      $(FOLDERS1532_FAT)/file_system/ff.c $(FOLDERS1532_FAT)/file_system/ffunicode.c

# #1390 r7 (PR #1414 audit r6): no reader can reach a freed AIn queue.
#
# Publish, Detach, Size and IsEmpty are spliced verbatim out of AInSample.c.
# Two pins, comment-stripped via the compiler:
#   1. nothing outside Publish/Detach writes analogInputsQueue or queueSize
#      (declarations excepted), so the pair is always published together;
#   2. AInSampleList_InitializeExternal's replace path (#1727: static) is
#      AInSampleList_Detach() -> vQueueDelete -> xQueueCreateStatic -> AInSampleList_Publish,
#      the order writer_replace() in the test runs.
SWAP1390_BIN := run_1390_queue_swap_tests
SWAP1390_GEN := gen_1390_queue_swap.h
SWAP1390_SRC := ../../firmware/src/state/data/AInSample.c

$(SWAP1390_BIN): test_1390_queue_swap.c test_framework.h $(SWAP1390_SRC) $(RECIPES)
	@rm -f $(SWAP1390_GEN)
	@for f in '^static void AInSampleList_Publish(' '^static QueueHandle_t AInSampleList_Detach(' \
	          '^size_t AInSampleList_Size()' '^bool AInSampleList_IsEmpty()'; do \
	   n=`grep -c "$$f" $(SWAP1390_SRC)`; \
	   test "$$n" = 1 || { echo "ERROR: #1390 r7 -- expected one '$$f' in $(SWAP1390_SRC), got $$n."; \
	                       rm -f $(SWAP1390_GEN); exit 1; }; \
	   sed -n "/$$f/,/^}/p" $(SWAP1390_SRC) | tr -d '\r' >> $(SWAP1390_GEN); \
	 done
	@fns=`grep -c '^}' $(SWAP1390_GEN)`; test "$$fns" = 4 \
	  || { echo "ERROR: #1390 r7 -- spliced $$fns function(s), want 4."; rm -f $(SWAP1390_GEN); exit 1; }
	@src=`$(CC) -fpreprocessed -E $(SWAP1390_SRC) 2>/dev/null | tr -d '\r' \
	   | sed '/^static void AInSampleList_Publish(/,/^}/d; /^static QueueHandle_t AInSampleList_Detach(/,/^}/d' \
	   | grep -v '^static '`; \
	 w=`echo "$$src" | grep -cE '(analogInputsQueue|queueSize) *=[^=]'`; \
	 test "$$w" = 0 \
	  || { echo "FAIL: #1390 r7 -- $$w write(s) to analogInputsQueue/queueSize outside"; \
	       echo "      AInSampleList_Publish/AInSampleList_Detach:"; \
	       echo "$$src" | grep -nE '(analogInputsQueue|queueSize) *=[^=]'; \
	       rm -f $(SWAP1390_GEN); exit 1; }
	@body=`$(CC) -fpreprocessed -E $(SWAP1390_SRC) 2>/dev/null | tr -d '\r' \
	   | sed -n '/^void AInSampleList_InitializeExternal(/,/^}/p' | tr '\n' ' ' | tr -s '[:space:]' ' '`; \
	 echo "$$body" | grep -qE 'QueueHandle_t *old *= *AInSampleList_Detach *\( *\) *; *if *\( *old *!= *NULL *\) *\{ *vQueueDelete *\( *old *\) *; *\} *QueueHandle_t *q *= *xQueueCreateStatic *\([^;]*\) *; *configASSERT *\( *q *!= *NULL *\) *; *AInSampleList_Publish *\( *q *, *\( *uint32_t *\) *maxSize *\) *;' \
	  || { echo "FAIL: #1390 r7 -- AInSampleList_InitializeExternal's replace path is no longer"; \
	       echo "      old = AInSampleList_Detach(); if (old) vQueueDelete(old);"; \
	       echo "      q = xQueueCreateStatic(..); configASSERT(q != NULL); AInSampleList_Publish(q, maxSize);"; \
	       rm -f $(SWAP1390_GEN); exit 1; }
	$(CC) $(CFLAGS) -o $(SWAP1390_BIN) test_1390_queue_swap.c

# #1727: the sample queue's storage is carved in the streaming pool.
# Compiles the REAL StreamingBufferPool.c (its Logger.h and AInSample.h
# includes stripped, exactly two lines), the REAL queue item type,
# AInSampleList_SlotBytes and slot-count limits from AInSample.h, and the
# REAL index conversions from AInSample.c; then re-partitions several times
# and checks every region is inside the pool and disjoint from the others.
STATICQ1727_BIN := run_1727_static_queue_tests
STATICQ1727_POOL := ../../firmware/src/Util/StreamingBufferPool.c
STATICQ1727_AINH := ../../firmware/src/state/data/AInSample.h
STATICQ1727_AINC := ../../firmware/src/state/data/AInSample.c
STATICQ1727_SCPI := ../../firmware/src/services/SCPI/SCPIInterface.c

$(STATICQ1727_BIN): test_1727_static_sample_queue.c test_framework.h \
                    $(STATICQ1727_POOL) $(FW_UTIL)/StreamingBufferPool.h \
                    $(STATICQ1727_AINH) $(STATICQ1727_AINC) $(STATICQ1727_SCPI) $(RECIPES)
	@tr -d '\r' < $(STATICQ1727_POOL) \
	   | grep -vE '^#include "(Logger\.h|state/data/AInSample\.h)"' > gen_1727_pool.c
	@n=`tr -d '\r' < $(STATICQ1727_POOL) | grep -cE '^#include "(Logger\.h|state/data/AInSample\.h)"'`; \
	 test "$$n" = 2 || { echo "ERROR: #1727 -- expected to strip 2 includes from $(STATICQ1727_POOL), got $$n."; \
	                    rm -f gen_1727_pool.c; exit 1; }
	@{ tr -d '\r' < $(STATICQ1727_AINH) | grep -E '^[[:space:]]*typedef uint16_t AInSampleQueueItem_t;'; \
	   tr -d '\r' < $(STATICQ1727_AINH) | sed -n '/static inline size_t AInSampleList_SlotBytes(/,/^[[:space:]]*}/p'; \
	   tr -d '\r' < $(STATICQ1727_AINH) | grep -E '^#define (DEFAULT|MIN|MAX)_AIN_SAMPLE_COUNT[[:space:]]'; } > gen_1727_slot.h
	@n=`grep -cE 'AInSampleQueueItem_t;|AInSampleList_SlotBytes\(|_AIN_SAMPLE_COUNT' gen_1727_slot.h`; \
	 test "$$n" = 5 || { echo "ERROR: #1727 -- spliced $$n of 5 pieces from $(STATICQ1727_AINH)."; \
	                    rm -f gen_1727_slot.h; exit 1; }
	@{ tr -d '\r' < $(STATICQ1727_AINC) | sed -n '/^static bool AInSampleList_SlotToIndex(/,/^}/p'; \
	   tr -d '\r' < $(STATICQ1727_AINC) | sed -n '/^static AInPublicSampleList_t\* AInSampleList_IndexToSlot(/,/^}/p'; } > gen_1727_idx.h
	@n=`grep -c '^}' gen_1727_idx.h`; \
	 test "$$n" = 2 || { echo "ERROR: #1727 -- spliced $$n of 2 index conversions from $(STATICQ1727_AINC)."; \
	                    rm -f gen_1727_idx.h; exit 1; }
	@# fw#1741 r1: the link-measurement queue-depth cap and the layout enum it
	@# reads, spliced from SCPIInterface.c.
	@{ echo 'typedef enum {'; \
	   tr -d '\r' < $(STATICQ1727_SCPI) | sed -n '/^[[:space:]]*PREP_LAYOUT_STREAM = 0,/,/^} PrepLayout;/p'; \
	   tr -d '\r' < $(STATICQ1727_SCPI) | sed -n '/^static uint32_t PrepMeasurePoolCount(/,/^}/p'; } > gen_1727_measure.h
	@n=`grep -cE '^} PrepLayout;|^}$$' gen_1727_measure.h`; \
	 test "$$n" = 2 || { echo "ERROR: #1727 -- spliced $$n of 2 pieces (PrepLayout, PrepMeasurePoolCount) from $(STATICQ1727_SCPI)."; \
	                    rm -f gen_1727_measure.h; exit 1; }
	$(CC) $(CFLAGS) -I../../firmware/src/Util -o $(STATICQ1727_BIN) test_1727_static_sample_queue.c

# #1353: SYSTem:POWer:STATe passes the mid-stream gate only with the value 0.
# Compiles the REAL decision (SCPIGateValue.h, included as-is) and drives it
# with 0, 1, 2 and the spellings that must not slip through.
STANDBY1353_BIN := run_1353_standby_tests
STANDBY1353_HDR := ../../firmware/src/services/SCPI/SCPIGateValue.h

$(STANDBY1353_BIN): test_1353_standby_value.c test_framework.h \
                    $(STANDBY1353_HDR) $(RECIPES)
	$(CC) $(CFLAGS) -o $(STANDBY1353_BIN) test_1353_standby_value.c

# #1536: the interface a START picked by itself is not the user's INTerface 1.
# Compiles the REAL decisions (StreamIfaceChoice.h, included as-is). The check
# pins that SCPIInterface.c uses them, and START's #1529 refusal of WiFi while
# SD is enabled. Two empty Harmony headers stand in for the ones
# StreamingRuntimeConfig.h includes.
IFACE1536_BIN := run_1536_iface_tests
IFACE1536_HDR := ../../firmware/src/services/SCPI/StreamIfaceChoice.h

$(IFACE1536_BIN): test_1536_stream_iface_choice.c test_framework.h \
                  $(IFACE1536_HDR) $(wildcard stubs/iface_1536/*.h) \
                  ../../firmware/src/state/runtime/StreamingRuntimeConfig.h \
                  $(RECIPES)
	$(CC) $(CFLAGS) -Istubs/iface_1536 -I../../firmware/src \
	      -o $(IFACE1536_BIN) test_1536_stream_iface_choice.c

.PHONY: check-1536-stream-iface-wiring
check-1536-stream-iface-wiring: check_1536_stream_iface_wiring.py \
                                ../../firmware/src/services/SCPI/SCPIInterface.c \
                                $(RECIPES)
	@python3 check_1536_stream_iface_wiring.py --self-test >/dev/null \
	  || { python3 check_1536_stream_iface_wiring.py --self-test; exit 1; }
	@python3 check_1536_stream_iface_wiring.py

# #1279: SD operations restore the idle SD buffers a non-SD stream shrank.
#
# The REAL sizing (Streaming_ComputeAutoBuffers, streaming.c) and the REAL
# predicate (SdIdleRestoreDue, SCPIInterface.c) are spliced verbatim and run
# together, so the test asserts the predicate fires on exactly the partitions
# the sizing leaves behind -- after a WiFi or USB-only stream, not after an SD
# one. The real #defines they use come out of headers that are not
# host-includable (sd_card_manager.h, UsbCdc.h, streaming.h).
#
# The call sites -- SD:BENCHmark and SD:GET asking before they arm, BENCHmark
# refusing on failure, the helper's claim/re-ask/re-partition/release order --
# are not host-compilable, so check_1279_sd_idle_restore.py pins them against
# the real source, function-scoped, after its own --self-test shows each pin
# can fail. On a tree without the fix the splice below finds no
# SdIdleRestoreDue and fails the build, and the call-site check fails too.
SDIDLE1279_BIN := run_1279_tests
SDIDLE1279_AUTOBUF := gen_1279_autobuf.h
SDIDLE1279_DUE := gen_1279_due.h
SDIDLE1279_DEFS := gen_1279_defs.h
SDIDLE1279_SD_HDR := ../../firmware/src/services/sd_card_services/sd_card_manager.h
SDIDLE1279_USB_HDR := ../../firmware/src/services/UsbCdc/UsbCdc.h
SDIDLE1279_STREAM_HDR := ../../firmware/src/services/streaming.h
# #1631: the remainder-ring sizing (SD-only, USB+SD #1641 (i), WiFi-only
# #1714) is spliced too, with the two real constants it is checked against
# (the pool size and the boot sample-queue depth).
SDIDLE1279_RING := gen_1631_ring.h
SDIDLE1279_POOL_SRC := $(FW_UTIL)/StreamingBufferPool.c
SDIDLE1279_AIN_HDR := ../../firmware/src/state/data/AInSample.h

$(SDIDLE1279_BIN): test_1279_sd_idle_buffer_restore.c test_framework.h \
                   check_1279_sd_idle_restore.py $(STREAMING_SRC) \
                   $(SCPISD_START_SRC) $(SD_BENCH_SRC) $(SDIDLE1279_SD_HDR) \
                   $(SDIDLE1279_USB_HDR) $(SDIDLE1279_STREAM_HDR) \
                   $(FW_UTIL)/StreamingBufferPool.h $(FW_UTIL)/CoherentPool.h \
                   $(SDIDLE1279_POOL_SRC) $(SDIDLE1279_AIN_HDR) $(RECIPES)
	@# #1727: 300, not 200 -- Streaming_ComputeAutoBuffers is 214 lines with the coherent WiFi ring.
	@splice() { \
	   sed -n "/^$$2(/,/^}/p" "$$1" | tr -d '\r' > "$$3"; \
	   lines=`wc -l < "$$3" | tr -d ' '`; \
	   last=`tail -1 "$$3" | tr -d '[:space:]'`; \
	   test "$$lines" -ge 4 && test "$$lines" -le 300 && test "$$last" = "}" \
	   || { echo "ERROR: #1279 -- could not splice '$$2' out of $$1:"; \
	        echo "       got $$lines line(s) ending in '$$last'. 0 lines means it"; \
	        echo "       is absent or its signature left column 0 -- on a tree"; \
	        echo "       without the #1279 fix SdIdleRestoreDue does not exist."; \
	        rm -f "$$3"; return 1; }; \
	 }; \
	 splice $(STREAMING_SRC) "uint32_t Streaming_RemainderRingSize" $(SDIDLE1279_RING) || exit 1; \
	 splice $(STREAMING_SRC) "void Streaming_ComputeAutoBuffers" $(SDIDLE1279_AUTOBUF) || exit 1; \
	 splice $(SCPISD_START_SRC) "static bool SdIdleRestoreDue" $(SDIDLE1279_DUE) || exit 1
	@{ grep -hE '^#define (SD_CARD_MANAGER_CONF_WBUFFER_SIZE|SD_CARD_MANAGER_MIN_WBUFFER_SIZE|SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE)[[:space:]]' $(SDIDLE1279_SD_HDR); \
	   grep -hE '^#define USBCDC_DMA_WBUFFER_MIN[[:space:]]' $(SDIDLE1279_USB_HDR); \
	   grep -hE '^#define (WIFI_DMA_MIN|WIFI_DMA_COHERENT_RING)[[:space:]]' $(SDIDLE1279_STREAM_HDR); \
	   grep -hE '^#define STATIC_POOL_SIZE[[:space:]]' $(SDIDLE1279_POOL_SRC); \
	   grep -hE '^#define DEFAULT_AIN_SAMPLE_COUNT[[:space:]]' $(SDIDLE1279_AIN_HDR); } \
	   | tr -d '\r' | sed 's://.*$$::' > $(SDIDLE1279_DEFS)
	@# #1727: the slot cost the layout code charges, spliced from AInSample.h.
	@{ tr -d '\r' < $(SDIDLE1279_AIN_HDR) | grep -E '^[[:space:]]*typedef uint16_t AInSampleQueueItem_t;'; \
	   tr -d '\r' < $(SDIDLE1279_AIN_HDR) | sed -n '/static inline size_t AInSampleList_SlotBytes(/,/^[[:space:]]*}/p'; } > gen_1279_slot.h
	@n=`grep -cE 'AInSampleQueueItem_t;|AInSampleList_SlotBytes\(' gen_1279_slot.h`; \
	 test "$$n" = 2 || { echo "ERROR: #1727 -- spliced $$n of 2 pieces into gen_1279_slot.h."; \
	                    rm -f gen_1279_slot.h; exit 1; }
	@n=`grep -c '^#define' $(SDIDLE1279_DEFS)`; \
	 if [ "$$n" -ne 8 ]; then \
	   echo "ERROR: #1279 -- expected 8 #defines in $(SDIDLE1279_DEFS), got $$n."; \
	   rm -f $(SDIDLE1279_DEFS); exit 1; \
	 fi
	@python3 check_1279_sd_idle_restore.py --self-test >/dev/null \
	  || { python3 check_1279_sd_idle_restore.py --self-test; exit 1; }
	@python3 check_1279_sd_idle_restore.py >/dev/null \
	  || { python3 check_1279_sd_idle_restore.py; exit 1; }
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_1279_sd_idle_buffer_restore.c

# #1621: the SD ring's high-water and longest-drain-wait metrics.
#
# sd_NoteRingLevel and sd_NoteRingDrained are spliced VERBATIM out of
# sd_card_manager.c and run against a fake tick and a fake ring level, with
# the real SD_SECTOR_SIZE_BYTES. On a tree without the metrics the splice
# finds neither function and the build fails. check_1621_ring_wiring.py pins
# their CALL SITES (every drain, reset and swap of the ring, both producer
# notes inside wMutex, the START and STATS:CLEar resets), which running the
# helpers cannot see.
RINGMET1621_BIN := run_1621_ring_metrics_tests
RINGMET1621_NOTE := gen_1621_note.h
RINGMET1621_DEFS := gen_1621_defs.h
RINGMET1621_SRC := ../../firmware/src/services/sd_card_services/sd_card_manager.c
RINGMET1621_SCPI := ../../firmware/src/services/SCPI/SCPIInterface.c
# Every file check_1621_ring_wiring.py reads (fw#1643 r3): both rules that run
# it depend on all of them, so an edit to any re-runs the check on an
# incremental make, not only on a clean one.
RINGMET1621_CHECKED := $(RINGMET1621_SRC) $(RINGMET1621_SCPI) \
                       ../../firmware/src/services/UsbCdc/UsbCdc.c \
                       ../../firmware/src/services/streaming.c \
                       ../../firmware/src/services/SCPI/SCPIStorageSD.c

$(RINGMET1621_BIN): test_1621_ring_metrics.c test_framework.h $(RINGMET1621_SRC) \
                    check_1621_ring_wiring.py $(RINGMET1621_CHECKED) $(RECIPES)
	@python3 check_1621_ring_wiring.py --self-test >/dev/null \
	  || { python3 check_1621_ring_wiring.py --self-test; exit 1; }
	@python3 check_1621_ring_wiring.py >/dev/null \
	  || { python3 check_1621_ring_wiring.py; exit 1; }
	@rm -f $(RINGMET1621_NOTE); \
	 grep -E '^static (volatile uint32_t gSdRingEpoch|TickType_t gSdRingResetTick|uint32_t gSdRingSeenEpoch|volatile bool gSdRingPaused) ' \
	   $(RINGMET1621_SRC) | tr -d '\r' > $(RINGMET1621_NOTE); \
	 n=`wc -l < $(RINGMET1621_NOTE) | tr -d ' '`; \
	 if [ "$$n" -ne 4 ]; then \
	   echo "ERROR: #1621 -- expected the 4 reset-epoch and pause variables at column 0, got $$n."; \
	   rm -f $(RINGMET1621_NOTE); exit 1; \
	 fi; \
	 for fn in "static uint32_t sd_RingSyncEpoch" "static void sd_NoteRingLevel" "static void sd_NoteRingDrained"; do \
	   n=`grep -c "^$$fn(" $(RINGMET1621_SRC)`; \
	   if [ "$$n" -ne 2 ]; then \
	     echo "ERROR: #1621 -- '$$fn' must appear twice at column 0 in"; \
	     echo "       $(RINGMET1621_SRC) (its declaration and its definition), got $$n."; \
	     rm -f $(RINGMET1621_NOTE); exit 1; \
	   fi; \
	   sed -n "/^$$fn(.*{\r*$$/,/^}/p" $(RINGMET1621_SRC) | tr -d '\r' > $(RINGMET1621_NOTE).tmp; \
	   lines=`wc -l < $(RINGMET1621_NOTE).tmp | tr -d ' '`; \
	   last=`tail -1 $(RINGMET1621_NOTE).tmp | tr -d '[:space:]'`; \
	   if [ "$$lines" -lt 4 ] || [ "$$lines" -gt 60 ] || [ "$$last" != "}" ]; then \
	     echo "ERROR: #1621 -- could not splice '$$fn': $$lines line(s) ending in '$$last'."; \
	     rm -f $(RINGMET1621_NOTE) $(RINGMET1621_NOTE).tmp; exit 1; \
	   fi; \
	   cat $(RINGMET1621_NOTE).tmp >> $(RINGMET1621_NOTE); \
	 done; rm -f $(RINGMET1621_NOTE).tmp; \
	 for fn in "void sd_card_manager_ResetRingMetrics" "void sd_card_manager_PauseRingMetrics"; do \
	   n=`grep -c "^$$fn(" $(RINGMET1621_SRC)`; \
	   if [ "$$n" -ne 1 ]; then \
	     echo "ERROR: #1621 -- '$$fn' must appear once at column 0 in $(RINGMET1621_SRC), got $$n."; \
	     rm -f $(RINGMET1621_NOTE); exit 1; \
	   fi; \
	   sed -n "/^$$fn(.*{\r*$$/,/^}/p" $(RINGMET1621_SRC) | tr -d '\r' > $(RINGMET1621_NOTE).tmp; \
	   lines=`wc -l < $(RINGMET1621_NOTE).tmp | tr -d ' '`; \
	   if [ "$$lines" -lt 4 ] || [ "$$lines" -gt 30 ]; then \
	     echo "ERROR: #1621 -- could not splice '$$fn': $$lines line(s)."; \
	     rm -f $(RINGMET1621_NOTE) $(RINGMET1621_NOTE).tmp; exit 1; \
	   fi; \
	   cat $(RINGMET1621_NOTE).tmp >> $(RINGMET1621_NOTE); \
	 done; rm -f $(RINGMET1621_NOTE).tmp
	@grep -hE '^#define SD_SECTOR_SIZE_BYTES[[:space:]]' $(RINGMET1621_SRC) \
	   | tr -d '\r' | sed 's://.*$$::' > $(RINGMET1621_DEFS); \
	 n=`grep -c '^#define' $(RINGMET1621_DEFS)`; \
	 if [ "$$n" -ne 1 ]; then \
	   echo "ERROR: #1621 -- expected 1 SD_SECTOR_SIZE_BYTES, got $$n."; \
	   rm -f $(RINGMET1621_DEFS); exit 1; \
	 fi
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_1621_ring_metrics.c

# #1641 (in #1643): the USB write ring's low-water mark (UsbRingMinFreeBytes).
#
# The sentinel and epoch variables, UsbCdc_NoteRingFree, UsbCdc_GetRingMinFreeBytes,
# UsbCdc_ResetRingMetrics, the producers (UsbCdc_AddToRing and its three entry
# points) and the ring swap UsbCdc_SetWriteBuffer are spliced VERBATIM out of
# UsbCdc.c and run against a stub ring and stub locks (fw#1643 r2: only the
# stream is measured, and a swap leaves a finished session's mark alone). check_1621_ring_wiring.py pins their call sites (both producers,
# inside wMutex; the START and STATS:CLEar resets; the reply line last).
USBLOW1641_BIN := run_1641_usb_ring_lowwater_tests
USBLOW1641_GEN := gen_1641_usb_ring.h
USBLOW1641_SRC := ../../firmware/src/services/UsbCdc/UsbCdc.c

$(USBLOW1641_BIN): test_1641_usb_ring_lowwater.c test_framework.h $(USBLOW1641_SRC) \
                   check_1621_ring_wiring.py $(RINGMET1621_CHECKED) $(RECIPES)
	@python3 check_1621_ring_wiring.py >/dev/null \
	  || { python3 check_1621_ring_wiring.py; exit 1; }
	@rm -f $(USBLOW1641_GEN); \
	 grep -E '^static (uint32_t gUsbRingMinFree = UINT32_MAX|volatile uint32_t gUsbRingEpoch = 0u);' \
	   $(USBLOW1641_SRC) | tr -d '\r' > $(USBLOW1641_GEN); \
	 n=`wc -l < $(USBLOW1641_GEN) | tr -d ' '`; \
	 if [ "$$n" -ne 2 ]; then \
	   echo "ERROR: #1641 -- expected gUsbRingMinFree and gUsbRingEpoch at column 0, got $$n line(s)."; \
	   rm -f $(USBLOW1641_GEN); exit 1; \
	 fi; \
	 for fn in "static void UsbCdc_NoteRingFree" "int32_t UsbCdc_GetRingMinFreeBytes" "void UsbCdc_ResetRingMetrics" \
	           "static size_t UsbCdc_AddToRing" "size_t UsbCdc_WriteToBuffer" "size_t UsbCdc_WriteStreamToBuffer" \
	           "size_t UsbCdc_WriteToBufferUnless" "void UsbCdc_SetWriteBuffer"; do \
	   n=`grep -c "^$$fn(" $(USBLOW1641_SRC)`; \
	   if [ "$$n" -ne 1 ]; then \
	     echo "ERROR: #1641 -- '$$fn' must appear once at column 0 in"; \
	     echo "       $(USBLOW1641_SRC) (its definition), got $$n."; \
	     rm -f $(USBLOW1641_GEN); exit 1; \
	   fi; \
	   sed -n "/^$$fn(.*{\r*$$/,/^}/p" $(USBLOW1641_SRC) | tr -d '\r' > $(USBLOW1641_GEN).tmp; \
	   lines=`wc -l < $(USBLOW1641_GEN).tmp | tr -d ' '`; \
	   last=`tail -1 $(USBLOW1641_GEN).tmp | tr -d '[:space:]'`; \
	   if [ "$$lines" -lt 3 ] || [ "$$lines" -gt 70 ] || [ "$$last" != "}" ]; then \
	     echo "ERROR: #1641 -- could not splice '$$fn': $$lines line(s) ending in '$$last'."; \
	     rm -f $(USBLOW1641_GEN) $(USBLOW1641_GEN).tmp; exit 1; \
	   fi; \
	   cat $(USBLOW1641_GEN).tmp >> $(USBLOW1641_GEN); \
	 done; rm -f $(USBLOW1641_GEN).tmp
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_1641_usb_ring_lowwater.c

# #1279 (audit finding 1): the idle restore must not discard queued output.
#
# The re-partition resets the USB and TCP output rings, and an SD command's
# restore runs while an earlier reply of the same message (libscpi flushes only
# at message end) or the command's own echo can still be queued. The REAL
# SCPI_RestoreIdleSdBuffers and SdIdleRestoreDue are spliced verbatim and run
# against a model of the two rings in which the re-partition loses whatever is
# still queued. Unlike run_1279_tests this splice also succeeds on a tree
# without the fix (both functions exist there), so the failure on such a tree
# is behavioural: the loss assertions fire. The refusal inside
# PrepareStreamingBuffers is pinned by check_1279_sd_idle_restore.py, which
# run_1279_tests runs.
OUT1279_BIN := run_1279_output_tests
OUT1279_GATE_SRC := ../../firmware/src/services/SCPI/SCPICmdGate.c
OUT1279_DUE := gen_1279_out_due.h
OUT1279_RESTORE := gen_1279_out_restore.h
OUT1279_DEFS := gen_1279_out_defs.h

$(OUT1279_BIN): test_1279_restore_keeps_queued_output.c test_framework.h \
                $(OUT1279_GATE_SRC) ../../firmware/src/services/SCPI/SCPICmdGate.h \
                $(SCPISD_START_SRC) $(SDIDLE1279_SD_HDR)
	@splice() { \
	   sed -n "/^$$2(/,/^}/p" "$$1" | tr -d '\r' > "$$3"; \
	   lines=`wc -l < "$$3" | tr -d ' '`; \
	   last=`tail -1 "$$3" | tr -d '[:space:]'`; \
	   test "$$lines" -ge 4 && test "$$lines" -le 200 && test "$$last" = "}" \
	   || { echo "ERROR: #1279 -- could not splice '$$2' out of $$1:"; \
	        echo "       got $$lines line(s) ending in '$$last'."; \
	        rm -f "$$3"; return 1; }; \
	 }; \
	 splice $(SCPISD_START_SRC) "static bool SdIdleRestoreDue" $(OUT1279_DUE) || exit 1; \
	 splice $(SCPISD_START_SRC) "bool SCPI_RestoreIdleSdBuffers" $(OUT1279_RESTORE) || exit 1
	@grep -hE '^#define (SD_CARD_MANAGER_CONF_WBUFFER_SIZE|SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE)[[:space:]]' $(SDIDLE1279_SD_HDR) \
	   | tr -d '\r' | sed 's://.*$$::' > $(OUT1279_DEFS)
	@n=`grep -c '^#define' $(OUT1279_DEFS)`; \
	 if [ "$$n" -ne 2 ]; then \
	   echo "ERROR: #1279 -- expected 2 #defines in $(OUT1279_DEFS), got $$n."; \
	   rm -f $(OUT1279_DEFS); exit 1; \
	 fi
	$(CC) $(CFLAGS) -Istubs/cmdgate_1279 -I$(FW_SVC)/SCPI -o $@ test_1279_restore_keeps_queued_output.c $(OUT1279_GATE_SRC)

# #1279 (codex r3): the coherent-pool reset/alloc and the WINC staging-buffer
# swap are ONE step with the scheduler suspended, and the WINC driver says
# whether it is mid-transfer. The REAL wdrv_winc_spi.c and CoherentPool.c are
# compiled in, and the REAL SCPI_SwapCoherentDmaBuffers is spliced verbatim, so
# on a tree without the fix the splice finds no function and the build fails.
# WINC_SPI_SRC / WINC_SWAP_SRC are overridable so a mutation can point the test
# at a deliberately broken copy (see the PR body for the mutants run).
WINCSWAP1279_BIN := run_1279_winc_swap_tests
WINCSWAP1279_GEN := gen_1279_swap.h
WINC_SPI_SRC ?= ../../firmware/src/config/default/driver/winc/dev/spi/wdrv_winc_spi.c
WINC_SWAP_SRC ?= ../../firmware/src/services/SCPI/SCPIInterface.c
USB_SWAP_SRC ?= ../../firmware/src/services/UsbCdc/UsbCdc.c
SD_SWAP_SRC ?= ../../firmware/src/services/sd_card_services/sd_card_manager.c
$(WINCSWAP1279_BIN): test_1279_winc_swap.c test_framework.h $(WINC_SPI_SRC) $(WINC_SWAP_SRC) $(USB_SWAP_SRC) $(SD_SWAP_SRC) \
                     $(FW_UTIL)/CoherentPool.c $(FW_UTIL)/CoherentPool.h \
                     stubs/wincspi_1279/osal/osal.h stubs/wincspi_1279/driver/spi/drv_spi.h \
                     stubs/wincspi_1279/Util/Logger.h stubs/wincspi_1279/wdrv_winc_common.h
	@spl() { sed -n "/^$$1(/,/^}/p" $$2 | tr -d '\r'; }; \
	 { spl "bool UsbCdc_DmaSwapAcquire" $(USB_SWAP_SRC); spl "void UsbCdc_DmaSwapCommitAndRelease" $(USB_SWAP_SRC); \
	   spl "void UsbCdc_DmaSwapRelease" $(USB_SWAP_SRC); } > gen_1279_usb.h; \
	 { spl "bool sd_card_manager_DmaSwapAcquire" $(SD_SWAP_SRC); spl "void sd_card_manager_DmaSwapCommitAndRelease" $(SD_SWAP_SRC); \
	   spl "void sd_card_manager_DmaSwapRelease" $(SD_SWAP_SRC); } > gen_1279_sd.h; \
	 test "`grep -c '^}' gen_1279_usb.h`" = 3 && test "`grep -c '^}' gen_1279_sd.h`" = 3 \
	 || { echo "ERROR: #1279 r4 -- could not splice the USB/SD DmaSwap functions (need 3 each)"; \
	      rm -f gen_1279_usb.h gen_1279_sd.h; exit 1; }
	@sed -n "/^static bool SCPI_SwapCoherentDmaBuffers(/,/^}/p" $(WINC_SWAP_SRC) | tr -d '\r' > $(WINCSWAP1279_GEN); \
	 lines=`wc -l < $(WINCSWAP1279_GEN) | tr -d ' '`; \
	 last=`tail -1 $(WINCSWAP1279_GEN) | tr -d '[:space:]'`; \
	 test "$$lines" -ge 4 && test "$$lines" -le 200 && test "$$last" = "}" \
	 || { echo "ERROR: #1279 -- could not splice SCPI_SwapCoherentDmaBuffers out of $(WINC_SWAP_SRC):"; \
	      echo "       got $$lines line(s) ending in '$$last'. On a tree without the"; \
	      echo "       #1279 r3 fix the function does not exist."; \
	      rm -f $(WINCSWAP1279_GEN); exit 1; }
	$(CC) $(CFLAGS) -Wno-attributes -Wno-unused-function -I. -Istubs/wincspi_1279 -I$(FW_UTIL) \
	    -I../../firmware/src/config/default/driver/winc/include/dev \
	    -DWINC_SPI_SRC='"$(WINC_SPI_SRC)"' -o $@ test_1279_winc_swap.c $(FW_UTIL)/CoherentPool.c

# #1388: the WiFi send path's "drained" reading. The REAL send-path functions of
# wifi_tcp_server.c and the REAL client/server/stats structs of
# wifi_tcp_server.h, spliced verbatim, with the REAL CircularBuffer.c, against
# fakes of FreeRTOS and the WINC. An observer runs the REAL
# wifi_tcp_server_GetStats at every preemption point. See
# test_1388_send_path_quiet.c. The sizes come from the real headers, each found
# exactly once or the build stops. WIFI_TCP_1388_SRC is overridable so
# pin1388_mutate.sh can point it at a broken copy.
SENDPATH1388_BIN := run_1388_send_path_tests
WIFI_TCP_1388_SRC ?= $(WIFI_TCP_SRC)
WIFI_TCP_1388_H := ../../firmware/src/services/wifi_services/wifi_tcp_server.h
WINC_SOCKET_H := ../../firmware/src/config/default/driver/winc/include/drv/socket/socket.h
SENDPATH1388_FUNCS := ResetInflightRing DrainPendingBufferReset TcpServerFlush \
  CircularBufferToTcpWrite TxSwap_Stage TxSwap_Install wifi_tcp_server_CloseClientSocket \
  wifi_tcp_server_ConnIsCurrent WriteBufferChecked \
  wifi_tcp_server_WriteBuffer wifi_tcp_server_TransmitBufferedData \
  wifi_tcp_server_SendCompleted wifi_tcp_server_GetStats \
  wifi_tcp_server_BeginWriteBufferSwap wifi_tcp_server_SetWriteBuffer \
  wifi_tcp_server_WriteBufferSize
$(SENDPATH1388_BIN): test_1388_send_path_quiet.c test_framework.h splice_c_funcs.py \
                     $(WIFI_TCP_1388_SRC) $(WIFI_TCP_1388_H) $(WINC_SOCKET_H) \
                     $(FW_UTIL)/CircularBuffer.c $(FW_UTIL)/CircularBuffer.h \
                     stubs/Logger.h stubs/osal/osal.h $(RECIPES)
	@for d in SOCKET_BUFFER_MAX_LENGTH:$(WINC_SOCKET_H) WIFI_RBUFFER_SIZE:$(WIFI_TCP_1388_H) \
	          WIFI_WBUFFER_SIZE:$(WIFI_TCP_1388_H) WIFI_TCP_MAX_IN_FLIGHT:$(WIFI_TCP_1388_H); do \
	   n=$${d%%:*}; f=$${d#*:}; \
	   test "`tr -d '\r' < $$f | grep -c "^#define $$n "`" = 1 \
	     || { echo "ERROR: #1388: $$n is not defined exactly once in $$f" >&2; exit 1; }; \
	   tr -d '\r' < $$f | grep "^#define $$n "; \
	 done > gen_1388_defs.h
	python3 splice_c_funcs.py $(WIFI_TCP_1388_H) gen_1388_types.h \
	  typedef:wifi_tcp_server_clientContext_t typedef:wifi_tcp_server_context_t \
	  typedef:wifi_tcp_server_stats_t
	python3 splice_c_funcs.py $(WIFI_TCP_1388_SRC) gen_1388_funcs.h $(SENDPATH1388_FUNCS)
	cp $(FW_UTIL)/CircularBuffer.c CircularBuffer_1388_uut.c
	$(CC) $(CFLAGS) -Wno-sign-compare $(INCLUDES) -o $@ test_1388_send_path_quiet.c CircularBuffer_1388_uut.c

# #970: encoder consume-accounting. Like BENCH_BIN, streaming.c and
# JSON_Encoder.c are not host-test candidates (FreeRTOS/libscpi/the whole
# board graph), so this test re-implements the two relevant loop SHAPES
# (streaming.c's `encoded == 0` booking arm, and JSON_Encoder.c's DIO
# element commit loop) against injected mocks. The greps below pin the
# three guarantees that re-implementation depends on, and fail the build
# (not just the test) if any has drifted:
#   1. streaming.c's arm no longer increments encoderDroppedSamples --
#      that increment was the #970 defect (a zero-byte return does not
#      imply exactly one lost sample for every encoder). If this grep
#      fails, the arm has regressed back to the pre-fix shape.
#   2. streaming.h declares Streaming_ReportEncoderSampleLoss -- the entry
#      point an encoder uses to book a loss IT knows about, instead of the
#      caller guessing.
#   3. JSON_Encoder.c's DIO loop pops before committing (the exact guard
#      text), i.e. the twin of the #164 ADC-loop fix this PR gives the DIO
#      loop.
#   4. JSON_Encoder.c and NanoPB_Encoder.c actually CALL that entry point.
#      Pins 1-3 establish that the caller stopped guessing and that the
#      entry point EXISTS -- none of them establishes that any producer
#      reaches it. Deleting the production call would leave every host
#      assertion and all of pins 1-3 green while real destroyed samples
#      stopped being counted, so the test's whole subject would be
#      unguarded. Pin the CALL, per-file, for both encoders that book.
#      The pin asks the COMPILER to strip comments (`$(CC) -fpreprocessed
#      -dD -E`, which removes them without resolving any include) and then
#      flattens newlines before matching, so it owns neither a comment
#      heuristic nor a line-shape heuristic. That is deliberate: the two
#      hand-rolled versions before it were both defeated, and by opposite
#      failures.
#        v1, a plain symbol grep, was a PROXY -- the symbol also appears
#        twice in JSON_Encoder.c's own prose, so deleting the real call and
#        leaving the comments kept the guard GREEN.
#        v2 matched a call statement through its `);` and dropped lines
#        whose prefix looked like a comment. That was wrong in BOTH
#        directions: a legitimate call reformatted across two lines RED a
#        correct tree, and a call inside a STARLESS block comment still
#        passed -- the per-line prefix test cannot see comment state.
#      A third regex would have been the third patch to one mechanism, so
#      the mechanism was replaced instead. `cc` already has an exact
#      comment parser; the pin uses it rather than approximating one.
#      It counts call sites per file rather than testing existence:
#      NanoPB_Encoder.c has TWO paths that destroy a sample, and an
#      existence check stayed green when either one was deleted because the
#      other still matched. Mutation-proven in six directions -- see the
#      table in the commit.
BIN970 := run_970_tests
STREAMING_SRC := ../../firmware/src/services/streaming.c
STREAMING_HDR := ../../firmware/src/services/streaming.h
JSON_ENC_SRC  := ../../firmware/src/services/JSON_Encoder.c
NANOPB_ENC_SRC := ../../firmware/src/services/DaqifiPB/NanoPB_Encoder.c
CSV_ENC_SRC   := ../../firmware/src/services/csv_encoder.c
# #980: DAC7718 error-path honesty (lock ownership in DAC7718_ReadWriteReg,
# init-failure propagation + slot retention in DAC_EnsureHardwareInitialized).
# Like BENCH_BIN, neither DAC7718.c (Harmony GPIO/SPI/coretimer + FreeRTOS
# semaphores) nor SCPIDAC.c (+ libscpi + BoardData/BoardConfig) is includable
# on the host, so the test re-implements both control-flow SHAPES against
# mocks. The grep guards pin the two shape-defining identifiers and the
# one-slot allocator constant the mock's fidelity claim depends on; a rename,
# removal, or a MAX_DAC7718_CONFIG bump above 1 invalidates the test's premise
# and must fail loudly rather than silently pass a stale copy.
#
# Part D (added post-merge, PR #990's own pre-merge adversarial audit, BLOCK
# verdict): SCPI_DACVoltageGet's dacWriterPossible gate, fixing the confirmed
# regression where the getter's new command-serialization lock was taken
# UNCONDITIONALLY even though the mutex it locks is created only under
# BoardVariant == 3 -- failing every SOUR:VOLT:LEV? with "DAC command busy"
# on NQ1/NQ2 (every board on this bench) where the pre-PR getter always
# succeeded. Two more grep guards below pin the predicate and the
# lockHeld-threaded Unlock call.
#
# Part E (#1030): SCPI_DACVoltageGet must release gDacCommandMutex BEFORE
# calling SCPI_ResultVoltage, not across it -- the transport write's own
# retry budget (up to ~1s per value against a stalled reader) must not
# extend how long the whole-command lock is held. Three more grep guards
# below pin the local-copy array and the line-number ordering of the
# Unlock call against both transport-write call sites.
DAC980_BIN := run_980_tests
DAC7718_SRC := ../../firmware/src/HAL/DAC7718/DAC7718.c
SCPIDAC_SRC := ../../firmware/src/services/SCPI/SCPIDAC.c
AOUTSAMPLE_SRC := ../../firmware/src/state/data/AOutSample.h

# #1034: DAC_EnsureHardwareInitialized's reinit path never reconciled
# BOARDDATA_AOUT_LATEST, so SOUR:VOLT:LEV? kept confidently reporting a
# pre-power-loss voltage after a power cycle reset every physical output.
DACREINIT_BIN := run_1034_tests

# #1154: CONFigure:ADC:chanCALM / chanCALB accepted ANY double for the
# calibration coefficient, including one that overflows to +-inf, and stored
# it with no SCPI error (`CONF:ADC:chanCALB 0,1e400` -> `chanCALB? 0` reads
# `inf`, SYST:ERR? reads clean -- measured on an NQ1, serial
# 7E2837886201026A). See test_1154_adc_cal_coefficient_finite.c's header for
# the fix's scope (setter-only; the magnitude/range question and #908's boot
# re-stamping path are deliberately NOT this guard's job).
CALFINITE_BIN := run_1154_tests

# #1199: Util/SampleEmit.h is header-only and dependency-free, so like FMT_BIN
# and AD7609_BIN it needs no UUT copy and no stubs -- and NOT $(INCLUDES),
# because nothing but the header's own directory is needed on the include path.
# test_framework.h resolves relative to the test source. -lm for isfinite.
#
# Complements $(CALFINITE_BIN) rather than overlapping it: #1154 guards the
# SETTER (refuse a non-finite coefficient on the way IN), #1199 guards the
# EMITTERS (never print or int-cast a non-finite value on the way OUT). A
# FINITE coefficient can still produce a non-finite reading -- CalM = 1e307
# overflows the NQ1 conversion to inf -- so the setter guard cannot subsume
# this one.
EMIT1199_BIN := run_1199_tests

# #1748: services/StreamingPrecisionCap.h (scale the byte-bound cap terms for
# the voltage precision) is header-only, so no stubs and NOT $(INCLUDES). The
# wiring check runs inside the recipe: the arithmetic being right and the cap
# function USING it on the transport term are two halves of one claim.
PREC1748_BIN := run_1748_tests

# #1347: Util/WifiSettingsStage.h (the LAN:LOAD 1 / FACRESET 1 runtime-staging
# rule) is header-only; the test supplies a stand-in wifi_manager_settings_t,
# so no stubs and NOT $(INCLUDES). The wiring check runs INSIDE the recipe, as
# for $(EMIT1199_BIN): the rule being right and the handlers USING it are two
# halves of one claim.
STAGE1347_BIN := run_1347_tests

# #996: the eviction DECISION, modelled, with the real source pinned inside
# the recipe below. Separate from check-1200-parity, which pins the BOOKING
# for the same eviction and passes unchanged if the decision is weakened.
EVICT996_BIN := run_996_tests

# #1156: Util/DoubleFmt.h is header-only and dependency-free for the same
# reason as FMT_BIN and EMIT1199_BIN -- no UUT copy, no stubs, and NOT
# $(INCLUDES). -lm for nextafter/fabs in the test vectors.
#
# This is the READ side of the calibration interface whose WRITE side
# $(CALFINITE_BIN) guards (#1154) and whose stream output $(EMIT1199_BIN)
# guards (#1199). Three defects on the same two commands, each needing its
# own test: a setter that refuses a non-finite coefficient says nothing about
# whether the getter can read a finite one back exactly.
SCPI_CONFIG_H := ../../firmware/src/libraries/scpi/libscpi/inc/scpi/config.h
FMT1156_BIN := run_1156_tests

# #1375: the device's `%g` wrote wrong digits for most values needing 16-17
# digits, so DoubleFmt.h now gets them from Ryu. The binary pins literal edge
# cases; check_1375_vs_python.py, run INSIDE the recipe, drives its --stdin
# mode with ~1.6 million seeded values against Python's correctly rounded
# formatting (about 10 s). Built and run in one recipe so the scale half
# cannot be skipped while the literal half passes.
DIGITS1375_BIN := run_1375_tests

# #1364: the same header can be fed MANGLED conversions. This toolchain's
# "%.17g" wrote 0.09 as "0.09/99999999999999", and the round-trip check above
# accepted it because strtod stops at the '/'. The host libc's %g is correct,
# so this binary defines DAQIFI_DOUBLE_FMT_SNPRINTF to a fake that writes what
# the device wrote. check_1364_capjson_wiring.py runs in the recipe and pins
# CONF:CAP:JSON?'s CapJsonDouble to the formatter.
SCPI_IFACE_C := ../../firmware/src/services/SCPI/SCPIInterface.c
TEXT1364_BIN := run_1364_tests

# #1100: DAC_EnsureHardwareInitialized()'s caller-level power check missed the
# 5/10V rail's own commanded enable (PowerWriteVars.EN_5_10V_Val) -- the same
# blind spot #1099 closed one call site over, at the HAL level in
# DAC7718_ReadWriteReg(). A separate binary/target from $(DAC980_BIN) rather
# than a new Part in that file, deliberately: $(DAC980_BIN)'s own source file
# is held by PR #1099's in-flight EN_5_10V_Val work (a new Part there, plus
# RegMockEnv additions near the top), so editing the same lines from a second
# PR would race it. This target only reads $(SCPIDAC_SRC) (grep guards) and
# never touches test_980_dac7718_error_paths.c.
SCPIDAC_RAILGATE_BIN := run_1100_tests

# #1057 (#913's twin) folded dac7718_WaitStat's SPI2 busy-spins onto the same
# bounded-spin-then-vTaskDelay(1) shape #913 gave UserSpi.c's spi_XferByte;
# #1108 then finished what #1056 started and moved dac7718_WaitStat itself
# onto the shared firmware/src/HAL/WaitLoop.h that $(WAITLOOP_BIN) compiles
# for real -- the same move #1056 made for spi_WaitStat/uart_WaitSta/
# i2c_WaitMif. There is no fourth grep-guarded copy left: DAC7718_SRC is now a
# prerequisite of $(WAITLOOP_BIN) below (see the comment on that target), the
# same way USER_SPI_SRC/USER_UART_SRC/USER_I2C_SRC already were. This
# target -- run_1057_tests and the DAC1057_BIN it built -- and
# test_1057_dac7718_wait_stat.c, which re-implemented the loop shape against a
# mock rather than compiling the real one, retired with it.

# PR firmware#1112 round 3 (issue #267): the scan-list enable-flag race.
# MC12b_ComputeScanList() used to read pRt->Data[i].IsEnabled inline, one entry
# at a time, holding nothing, while ADCChanEnableSetClaimed()'s mask form wrote
# up to 16 of those flags one store at a time -- so CONF:CAP:JSON? could report
# a scan list, and per-channel scan_offset_ticks derived from it, for a channel
# combination that was never commanded.
#
# Neither source is host-compilable (MC12bADC.c pulls in Harmony's
# configuration.h/definitions.h and FreeRTOS; SCPIADC.c adds libscpi and the
# whole board graph), so test_1112_scan_list_snapshot_race.c does what #943,
# #953 and #985 do for their own non-includable UUTs: it models the two READ
# shapes and the two WRITE shapes against an injected writer-progress schedule
# and compares their masks.
#
# It copies no constants. What it copies is the SHAPE, and here the shape IS
# the whole fix, on both sides:
#
#   READER -- every IsEnabled read happens inside ONE taskENTER_CRITICAL() /
#   taskEXIT_CRITICAL() pair, and the mask is then built from the resulting
#   local snapshot. The decisive check is that pRt->Data[...] is touched
#   EXACTLY ONCE in the whole function: one live read left behind in the
#   mask-building loop is the defect back, and the modelled test -- which
#   asserts the snapshot shape -- would stay green through it.
#
#   WRITER -- the board-variant switch STAGES into maskTargets[]/maskValues[]
#   outside the section (four staging sites across the three arms: NQ1, NQ3,
#   and the NQ2/legacy default, whose MC12b-public and non-MC12b paths are
#   separate) and one section applies them together. A store written straight
#   through
#   `channelRuntimeConfig->IsEnabled = value;` is the torn writer back, and the
#   test's SNAPSHOT x TORN row proves the reader's section alone does not cover
#   for it.
#
# Also pinned: the FOUR single-channel stores stay OUTSIDE the section. Their
# being unprotected is a claim this fix makes -- one aligned bool store is
# already atomic on PIC32MZ -- not an oversight, so moving them means the claim
# was re-thought and this test's premise needs re-checking.
#
# Comment lines are stripped before counting, because both functions' own
# comments name these identifiers on purpose. A comment restyled so its lines
# do not begin with `*` or `/` therefore fails this guard -- loudly, which is
# the right outcome for a guard whose job is to notice edits to these two
# functions. CRs are stripped too: every firmware source in this repo is CRLF,
# and this Makefile is not.
SCAN1112_BIN := run_1112_tests
MC12BADC_SRC := $(FW_ADC)/MC12bADC.c
SCPIADC_SRC  := ../../firmware/src/services/SCPI/SCPIADC.c

# #998: the claim/arm/refusal/poll order of SCPI_StartStreamingClaimed()'s
# SD-logging arm. Same wall as #943 and #971, one file over -- SCPIInterface.c
# is 8,705 lines and pulls in FreeRTOS, Harmony PLIBs, the WINC driver, nanopb
# and libscpi, so it is not host-includable and this is a MODEL rather than the
# real code. It therefore needs the same way to fail loudly when what it models
# moves underneath it.
#
# The guard is a CONTENT HASH, for the reason #971's is: PR #976 removed a
# branch-gated positional check of this exact shape, for this exact site, after
# three review rounds catalogued how an honest refactor defeats reasoning about
# which BRANCH a write sits in with regexes. #998 exists because that removal
# left the site with no coverage; re-adding that check is explicitly out of its
# scope. A hash claims only "this text is unchanged", which is all a build
# recipe can honestly know.
#
# WHAT THIS PIN DOES NOT COVER, stated because an earlier revision of this line
# claimed "no refactor slips past it" and that is false. This is a pin on the
# CONTENT OF AN INTERIOR SLICE. It is not a pin on the behaviour of the
# function. The sed range begins AT the BEGIN anchor line, so anything inserted
# ABOVE that line is outside the hash while still changing what the slice does.
# Demonstrated: inserting
#
#     pSDCardSettings->mode = SD_CARD_MANAGER_MODE_WRITE;
#
# immediately above the anchor publishes the operand before TryClaim, so the
# claim is refused, START returns an error, and because the refusal branch does
# not restore `mode` the manager reads busy until reboot -- the exact
# publish-then-check shape property C exists to pin. Both anchors stay unique
# and ordered, the selected bytes are unchanged, and the gate stays green.
#
# That gap is INTRINSIC to pinning an interior region, not an anchor-placement
# bug: every slice has a boundary, and code above any boundary you choose can
# change what follows it. Moving the anchor moves the gap. Hashing the whole
# ~1250-line function would close it and is rejected for the reason in the next
# paragraph -- it would fire on nearly every unrelated edit, and a tripwire
# people learn to ignore protects nothing.
#
# So read a green pin as "the slice's bytes are unchanged", which is what it
# checks, and never as "the ordering this models is still correct", which it
# cannot check. The model in test_998_start_streaming_claimed_order.c is what
# describes the ordering; the pin only tells you when to go and re-read it.
#
# WHAT IS HASHED, and why it is a SLICE and not a function. Unlike #971's
# ~8-line helper, SCPI_StartStreamingClaimed() is ~1250 lines with more than
# twenty return sites, so the whole body is impractical to pin: nearly every
# unrelated edit to START would fire it and the tripwire would be trained away.
# Pinned instead is the region between the two anchors below -- the TryClaim,
# the `mode = MODE_WRITE` publish, the arm, the refusal branch's clear+release,
# the success release, and the head of the readiness poll. That is exactly the
# text the three modelled orderings live in, and nothing else.
#
# THE HASH COVERS THE SLICE'S RAW BYTES. Nothing is stripped, nothing is
# normalised. Any byte that changes between the anchors changes the hash --
# including a reworded comment and including reindentation.
#
# That is the fourth rule this pin has had, and the previous three all failed
# the same way: each tried to make some class of "harmless" edit not fire, and
# each turned out to erase a harmful edit too.
#
#   1. line-anchored comment strip  -- erased a leading-dereference statement,
#                                      and the code half of /* note */ stmt();
#   2. awk comment-state machine    -- erased a statement spliced into a //
#                                      comment by a backslash-newline, and one
#                                      hidden by comment markers inside string
#                                      literals
#   3. whitespace-run collapse      -- erased whitespace edits INSIDE string
#                                      literals, which change what the firmware
#                                      logs: padding a message past Logger's
#                                      128-byte line truncates away its reason
#
# Rules 1 and 2 were about comments and rule 3 was not, which is the point --
# the defect was never "our comment parser is wrong", it was "we are deciding
# which edits do not matter, and we keep being wrong about that". A tripwire
# does not get to make that judgement. So it no longer makes any.
#
# COST, and it is real: reindenting the slice fires, and rewording a comment in
# it fires. 90 of the slice's 120 lines are comment, so this will fire on edits
# that turn out to be harmless. Each such fire costs one re-read and a
# re-derived SHA. The alternative, three times running, was a silent pass over
# an edit that mattered. Re-derive with:
#
#   sed -n '/^[[:space:]]*<BEGIN anchor>/,/^[[:space:]]*<END anchor>/p' \
#       firmware/src/services/SCPI/SCPIInterface.c | sha256sum
#
# The END anchor carries the poll's `readyWait < 500` bound, which the model
# copies as MODEL_POLL_MAX. A change to that number fails the anchor check by
# name rather than merely shifting the hash, which is the more useful message.
START_BIN := run_998_tests
START_CLAIMED_SRC := ../../firmware/src/services/SCPI/SCPIInterface.c
START_CLAIMED_BEGIN := if (!sd_card_manager_TryClaim()) {
START_CLAIMED_END := while (!sd_card_manager_IsWriteReady() && readyWait < 500) {
# ⛔ MERGE (#1055 x main): RECOMPUTED FROM THE MERGED SLICE, and the answer
# is THIS BRANCH'S value -- which I did not assume, and first guessed wrong.
# MEASURED, with main's own recipe, on the merged working tree:
#
#   CRLF slice (what CI hashes)  6450eeb12fbf76b3ec202676df7dafc25c9bac768cdcb0f5446632a0854f7d0f
#   LF   slice (same bytes)      3867c7f228c29b849c068b98f85f62b70afa23929876367bda32e2b7615626f8
#
# main's pin 404e01fd... is STALE for the merge, not wrong for main: main
# changed this pin and the comment below it, but nothing INSIDE the slice,
# while this branch turned two `return SCPI_RES_ERR;` into
# `return SCPI_StartFailedAfterStop();` so every post-stop exit emits the
# owed session summary. The merged slice is therefore this branch's content,
# and its hash is this branch's hash. I had written 'it matches NEITHER side'
# here before computing it; that was a guess, and recomputing is what caught
# it. Never carry either side's pin through a merge on the strength of which
# side looks newer -- re-derive, because the pin describes CONTENT.
#
# The extraction was checked for well-formedness before the hash was believed:
# exactly ONE occurrence of each anchor, opening at :5968 below... above the
# closing at :6087, 120 lines of slice. An anchor that had moved or vanished
# would make the sed range run to EOF and report a misleading 'the code
# changed' -- the hash would be real and meaningless.
#
# AND THE THREE MODELLED ORDERINGS WERE RE-VERIFIED ON THE MERGED SOURCE,
# because both sides' notes stated them at line numbers the merge invalidated
# (ours said 5909/5969/5972/5973/6028, main's 5823/5935/5836/5880; the merged
# file has the slice at 5968-6087). Measured here:
#   - exactly ONE code-level sd_card_manager_TryClaim(), at :5968. A raw grep
#     reports TWO; the second is prose at :5633 inside a block comment, and
#     the comment-stripped count is the authoritative one. The Makefile's own
#     anchor-count check pins this separately and passed.
#   - ClearStartupDirFull @:5988 precedes ReleaseClaim @:6032.
#   - the claim @:5968 precedes the poll head @:6087.
# Line numbers are recorded as OF THIS MERGE and will drift again; the
# properties are what matter, and each is re-derivable with the greps above.
# ⚠ THIS VALUE IS THE **CRLF** SLICE, AND THAT IS NOT INCIDENTAL -- DO NOT
# "CORRECT" IT TO THE LF ONE. I did exactly that in this branch and broke CI;
# this comment is here so the next reader does not repeat it.
#
# .gitattributes marks this path `text eol=crlf`, so a compliant checkout --
# including CI's -- writes CRLF, and the recipe below hashes the WORKING TREE.
# Measured, both representations of the same commit:
#
#   CRLF working tree  404e01fdd3b7...  <- this pin, and what CI computes
#   LF   (same bytes)  80d9cebbee1b...
#
# ⛔ THE TRAP: `git ls-files --eol` reports `i/lf w/lf attr/text eol=crlf` in
# some worktrees here -- the attribute says crlf and the file on disk is LF
# anyway. In such a tree the guard fails locally while CI passes, and every
# obvious instinct then makes it worse:
#
#   - Hashing the committed blob (`git show <rev>:<path>`) CANNOT reproduce
#     this pin at ANY revision, because git stores the blob LF-normalised. So
#     a history sweep over blobs returns "the pin never matched once", which is
#     consistent, confident, and measuring the wrong artifact. That is the
#     error I made, and it reads as proof precisely because it is uniform.
#   - Stripping CR before hashing is the same mistake spelled differently.
#   - A local `make run` proves nothing in either direction: green means the
#     tree's endings happen to match the pin's origin, red means they do not.
#
# To re-derive this pin, reproduce CI's representation explicitly rather than
# trusting the checkout:
#
#   git show HEAD:firmware/src/services/SCPI/SCPIInterface.c | sed 's/$/\r/' \
#     | sed -n '/^[[:space:]]*<BEGIN anchor>/,/^[[:space:]]*<END anchor>/p' \
#     | sha256sum
#
# ⚠ The sibling pin SD_ARM_HELPER_SHA is NOT exposed to this, because it goes
# through hash_function.py instead of `sed | sha256sum`. That asymmetry is the
# real defect here: a line-ending-sensitive guard in a repo that rewrites line
# endings on checkout. Routing this pin through the same helper would remove
# the hazard rather than document it, and is the right follow-up -- deliberately
# NOT done inside a merge-refresh commit.
#
# Independently of the hash, the model's three properties do still hold in the
# slice (SCPIInterface.c:5816-5935): refusal at 5823 before the poll at 5935,
# ClearStartupDirFull at 5836 before ReleaseClaim at 5880, and exactly one
# TryClaim in the file, which the anchor-count check above pins separately.
#
# Re-pinned for #1480 by the recipe above (which reproduces the old value
# 6450eeb1... from origin/main, checked before re-pinning). The slice's one
# change is sd_card_manager_ClearWriteRefuseReason() beside the two existing
# pre-clears, before the MODE_WRITE publish and so before ReleaseClaim; the
# three properties are untouched.
#
# Re-pinned for #1480 audit r1: the slice's one change is the declaration of
# `armRefused` (with its comment) just above the poll. It is set inside the
# poll and only gates the post-poll SCPI_ReleaseSdLoggingArm -- the unowned
# store fact 2 of the model describes -- off after a recorded refusal, where
# the manager has already ended the session. The three properties hold.
# Computed by the recipe above (CRLF), which reproduces main's 6450eeb1...;
# an earlier value on this branch (107d2122...) was the LF hash of an LF
# working tree -- the trap described above -- and is wrong for CI.
START_CLAIMED_SHA := 55b3e07ff3252e47ffbcffa8af2070721e7fd671f0d2ace2d63e215dd45d00c7

$(APSTA1060_BIN): test_1060_apsta_disconnect_retry.c test_framework.h \
                  $(WIFI_MGR_SRC) $(RECIPES)
	@# ⛔ #1060 PIN 1 -- the AP->STA disconnect is RE-ATTEMPTED, and bounded.
	@# The r1 audit's scenario is a transport failure that then RECOVERS, so a
	@# single logged attempt loses the one call that would have cleared the
	@# driver's isConnected -- after which ERROR -> REINIT takes the fresh-init
	@# arm, never clears it, and DHCP is refused for ever.
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null`; \
	 printf '%s' "$$pp" \
	   | grep -q 'while (attempt < WIFI_MANAGER_APSTA_SETTLE_SLICES)' \
	  || { echo "ERROR: the AP->STA branch no longer re-attempts a failed"; \
	       echo "       BSSDisconnect (#1060 r2). One logged attempt loses the"; \
	       echo "       only call that clears the driver's isConnected, and the"; \
	       echo "       fresh-init arm of ERROR -> REINIT does not clear it, so"; \
	       echo "       every later IPUseDHCPSet is refused -- permanently,"; \
	       echo "       after the transport has recovered."; exit 1; }
	@# ⛔ PIN 2 -- THE SETTLE TIME IS PRESERVED, as a PRODUCT. The claim that the
	@# retry "costs no wall clock" rests entirely on the attempts being spread
	@# across the 500 ms this branch already spent letting the AP stop. Computed
	@# from the source's own two constants, so raising either without lowering
	@# the other fails the build instead of quietly lengthening every AP->STA
	@# switch -- or, worse, shortening the settle the "Let AP fully stop"
	@# comment depends on.
	@sl=`sed -n 's/^#define WIFI_MANAGER_APSTA_SETTLE_SLICES *\([0-9]*\)u.*/\1/p' $(WIFI_MGR_SRC) | head -1`; \
	 ms=`sed -n 's/^#define WIFI_MANAGER_APSTA_SETTLE_SLICE_MS *\([0-9]*\)u.*/\1/p' $(WIFI_MGR_SRC) | head -1`; \
	 test -n "$$sl" && test -n "$$ms" \
	  || { echo "ERROR: could not read the #1060 settle constants from"; \
	       echo "       $(WIFI_MGR_SRC) -- an empty value would make the"; \
	       echo "       product below 0 and this pin vacuous."; exit 1; }; \
	 test $$(( sl * ms )) -eq 500 \
	  || { echo "ERROR: the AP->STA settle is now $$sl x $$ms = $$(( sl * ms )) ms,"; \
	       echo "       not 500 (#1060 r2). The retry is spread ACROSS that"; \
	       echo "       wait, so the two constants are one decision: changing"; \
	       echo "       either alone either lengthens every AP->STA switch or"; \
	       echo "       shortens the settle that 'Let AP fully stop' needs."; \
	       exit 1; }
	@# ⛔ PIN 3 -- REQUEST_ERROR still counts as DONE, not as a failure. It is
	@# the harmless "isConnected was already false" answer and is the COMMON
	@# case on an ordinary AP->STA switch; treating it as a failure would retry
	@# five times on every single switch and log an error each time.
	@$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null \
	   | grep -q 'WDRV_WINC_STATUS_REQUEST_ERROR == discStatus' \
	  || { echo "ERROR: the #1060 retry no longer treats REQUEST_ERROR as done."; \
	       echo "       That is the harmless already-disconnected answer and the"; \
	       echo "       common case, so the loop would retry on every AP->STA"; \
	       echo "       switch and report a failure that did not happen."; exit 1; }
	@# ⛔⛔⛔ PIN 4 (r8) -- EVERY DETECTED BSSDisconnect FAILURE RECORDS THE
	@# TEARDOWN. NO SITE IS LOG-ONLY.
	@#
	@# ⚠ THIS PIN HAS REVERSED ITS PURPOSE, AND THAT IS THE HISTORY WORTH
	@# KEEPING. It began as a STOP-WORK pin: "the three older log-only sites are
	@# UNTOUCHED", guarding the operator's ruling A (fix the introduced instance,
	@# ticket the wider class) against a well-meant "while I'm here". r7 narrowed
	@# it to two. r8 deletes the category.
	@#
	@# What changed is the CLASSIFICATION, not the ruling. I had called those
	@# sites pre-existing because their log-only handling is older than this PR
	@# -- true of the CODE, and the wrong test. r7's audit showed the right one:
	@# on origin/main a failed disconnect at those sites was recovered by the
	@# queued STA_CONNECTED re-setting the flag, and THIS PR's stale-event drop
	@# removes that route. main recovers; r7 did not. So the regression is
	@# INTRODUCED at all four sites even though three of the lines are old.
	@# ⭐ Introduced-vs-pre-existing is keyed on whether THIS CHANGE MADE THE
	@# OUTCOME WORSE, not on the age of the lines. Line ancestry is not defect
	@# ancestry.
	@#
	@# So the pin now REQUIRES work rather than forbidding it, and it is keyed
	@# per site on that site's own LOG_E text -- a file-wide count cannot say
	@# WHICH site has an arm, which is the by-name blindness this file has paid
	@# for three times now.
	@#
	@# Measured: `disable` and `STA->AP` have 0 arms at 4f876ae9f and 1 here;
	@# `STA reconfigure` has 1 at both, so it is this pin's own control.
	@n=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null \
	     | grep -c 'BSS disconnect failed on '`; \
	 test "$$n" -eq 3 \
	  || { echo "ERROR: $$n BSSDisconnect failure-log site(s), expected 3"; \
	       echo "       (disable, STA->AP, STA reconfigure). A NEW one has to"; \
	       echo "       be added to the list below with its own arm, or it is a"; \
	       echo "       failure path that records nothing (#1060 r8)."; exit 1; }
	@for tag in 'disable' 'STA->AP' 'STA reconfigure'; do \
	   set -- `$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null \
	     | awk -v tag="$$tag" '{ buf[NR]=$$0 } \
	            index($$0, "BSS disconnect failed on " tag) { found=1; \
	              for (k=NR-14; k<NR; k++) \
	                if (buf[k] ~ /WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING/ \
	                    && buf[k-1] ~ /SetEventFlag/) armed++ } \
	            END { printf "%d %d", found+0, armed+0 }'`; \
	   test "$$1" -eq 1 \
	    || { echo "ERROR: no BSSDisconnect failure log found for the '$$tag'"; \
	         echo "       site (#1060 r8). This pin keys on that text; if the"; \
	         echo "       message was reworded, update the list."; exit 1; }; \
	   test "$$2" -eq 1 \
	    || { echo "ERROR: the '$$tag' BSSDisconnect failure has $$2"; \
	         echo "       TEARDOWN_PENDING set-arm(s), expected exactly 1"; \
	         echo "       (#1060 r8). Without one, a bus fault there leaves the"; \
	         echo "       chip associated with isConnected stuck true, every"; \
	         echo "       later IPUseDHCPSet refused, and APPLY unable to"; \
	         echo "       recover -- because this PR's stale-event drop removed"; \
	         echo "       the queued STA_CONNECTED that used to retry it by"; \
	         echo "       accident. Mirror the arm the other sites use."; \
	         exit 1; }; \
	 done
	@# ⛔ PIN 5 -- the exhausted-retry log names the TICKET. When the retry does
	@# not save it the operator is in the pre-existing class, and the one thing
	@# that makes that diagnosable from SYSTem:LOG? is the reference.
	@#
	@# ⚠ KEYED ON A FRAGMENT THAT LIVES ON ONE SOURCE LINE. The message is built
	@# from adjacent string literals across three lines, and
	@# `cc -fpreprocessed -E` strips COMMENTS while PRESERVING THE GEOMETRY --
	@# it does not join literals or collapse lines. Matching the whole sentence
	@# therefore failed on correct code (measured: this pin fired on the very
	@# commit that added the message). Flattening would not fix it either: the
	@# concatenation boundary leaves `a " "reinit` in the text, not `a reinit`.
	@#
	@# ⚠ IT BIT TWICE. Shortening the message for the ceiling moved the split,
	@# and the three-word fragment this pin used straddled it. So the fragment
	@# is now the SHORTEST thing that is still unique -- the ticket reference
	@# itself, which no reflow can split because it is one token.
	@$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null \
	   | grep -q 'isConnected (#1060)' \
	  || { echo "ERROR: the #1060 exhausted-retry message no longer names the"; \
	       echo "       ticket. A bare 'disconnect failed' leaves the operator"; \
	       echo "       with a board that refuses DHCP and no way to connect"; \
	       echo "       that symptom to the known class."; exit 1; }
	@# ⛔ PIN 6 -- r3: AN OUTSTANDING TEARDOWN IS RE-ATTEMPTED ON EVERY REINIT.
	@# This is the UNBOUNDED retry the stale STA_CONNECTED used to supply by
	@# accident. r2 bounded it to the settle window, and the r2 audit was right
	@# that bounding an unbounded retry still turns a transient fault into a
	@# permanent one -- just later. Without this block the exhaustion case is a
	@# regression, not the pre-existing class.
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING)) { const WDRV_WINC_STATUS retryStatus = WDRV_WINC_BSSDisconnect("*) ;; \
	   *) echo "ERROR: no REINIT-side re-attempt of an outstanding teardown"; \
	      echo "       (#1060 r3). The bounded retry in the AP->STA branch is"; \
	      echo "       NOT sufficient on its own: before this PR the stale"; \
	      echo "       STA_CONNECTED made every ERROR -> REINIT retry the"; \
	      echo "       disconnect indefinitely, so any transient fault healed."; \
	      echo "       With only a bounded retry, a fault that outlasts the"; \
	      echo "       500 ms window is PERMANENT -- a regression this PR would"; \
	      echo "       be introducing, not inheriting."; exit 1;; \
	 esac
	@# ⛔ PIN 7 -- the teardown flag is SET somewhere and CLEARED somewhere.
	@# Set-only would retry for ever after one failure; clear-only would never
	@# retry at all. Both directions, because one of them passing says nothing
	@# about the other.
	@#
	@# ⚠ THIS IS A PRESENCE CHECK AND IT IS NOT POSITIONAL -- measured by its own
	@# mutant. There are now FIVE set sites (one per BSSDisconnect site, plus
	@# the ENTRY restore), so deleting any subset leaves this pin satisfied;
	@# what catches that is PIN 10's exactly-ten COUNT and PIN 4's per-site
	@# check. The pins are complementary and none is sufficient: this one says
	@# "both directions exist", PIN 4 says "each site has its arm", PIN 10 says
	@# "and all ten writes are still there, each under a lock".
	@#
	@# ⛔ r8: PIN 4 now SHADOWS this pin's SET half -- remove every setter and
	@# PIN 4 fires first. This pin is NOT redundant, because its CLEAR half is
	@# unique: nothing else in this file asserts that anything ever clears the
	@# marker, and a set-only implementation would re-issue a disconnect on
	@# every REINIT for the rest of the session. That clear half has no mutant
	@# of its own, which is a stated hole in pin1060_mutate.sh rather than a
	@# fixed one.
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING)"*) ;; \
	   *) echo "ERROR: nothing SETS the #1060 teardown-pending flag, so the"; \
	      echo "       REINIT re-attempt can never run."; exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING)"*) ;; \
	   *) echo "ERROR: nothing CLEARS the #1060 teardown-pending flag, so once"; \
	      echo "       set it would re-issue a disconnect on every REINIT for"; \
	      echo "       the rest of the session."; exit 1;; \
	 esac
	@# ⛔ PIN 8 -- ⭐ EXACTLY ONE WRITER OF STA_CONNECTED, and a COUNT rather
	@# than an absence, which is the whole lesson of this pin.
	@#
	@# The property is "the AP->STA branch must not re-set STA_CONNECTED":
	@# doing so would restore the lost unbounded retry -- that is exactly why it
	@# is tempting -- and would reinstate the wrong link-state report this PR
	@# exists to fix, one flag answering two questions. r3 uses a dedicated flag.
	@#
	@# ⚠ MY FIRST VERSION FORBADE THE WRITE FILE-WIDE AND FIRED IMMEDIATELY, on
	@# the LEGITIMATE writer: the association-event handler in MainState sets
	@# STA_CONNECTED when a real connection (or an AP client) arrives, and must.
	@# That is "presence without position" from the other side -- a negative pin
	@# whose scope is wrong fails on correct code. A count fixes it without a
	@# brittle range extraction: ONE writer is the association handler, a SECOND
	@# is someone re-setting the flag to buy back the retry.
	@#
	@# It also cannot go vacuous, which a bare absence check can: a count of 0
	@# fails just as loudly as a count of 2, so a broken pattern or a moved file
	@# reports instead of passing.
	@n=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' ' \
	     | grep -o 'SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED)' \
	     | wc -l`; \
	 test "$$n" -eq 1 \
	  || { echo "ERROR: $$n writer(s) of STA_CONNECTED, expected exactly 1"; \
	       echo "       (#1060 r3). ONE is the association-event handler in"; \
	       echo "       MainState, which is correct and required."; \
	       echo "       A SECOND is almost certainly the AP->STA branch"; \
	       echo "       re-setting the flag to recover the unbounded disconnect"; \
	       echo "       retry -- which also reinstates the stale link-state"; \
	       echo "       report this PR removes. Use"; \
	       echo "       WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING, which answers"; \
	       echo "       only \"is a teardown outstanding?\"."; \
	       echo "       ZERO means the pattern or the path is broken, not that"; \
	       echo "       the code is clean."; exit 1; }
	@# ⛔ PIN 9 -- r4: THE TEARDOWN MARKER SURVIVES MainState ENTRY.
	@# ENTRY clears the whole flag word on the fresh-init fall-through, so
	@# without an explicit preserve the marker dies there -- and that falsifies
	@# r3's central claim that the disconnect is re-attempted on every REINIT
	@# pass. It is re-attempted ONCE, then the marker is erased.
	@# #1182: the reset is ONE atomic keep-mask step (ResetEventFlagsExcept),
	@# and the marker must be in that mask. The behaviour of the helper is
	@# driven by test_1182_event_flag_atomic; this pin only says the ENTRY call
	@# names the marker (and the firmware-update request) in its mask.
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"ResetEventFlagsExcept(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED | WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);"*) ;; \
	   *) echo "ERROR: MainState ENTRY does not preserve the #1060 teardown"; \
	      echo "       marker across its flag reset (r4, #1182). A reset that"; \
	      echo "       does not keep TEARDOWN_PENDING in its mask"; \
	      echo "       erases the whole flag word, so a FAILED REINIT-side"; \
	      echo "       retry -- which falls through to fresh-init and re-enters"; \
	      echo "       MainState -- loses the marker and the disconnect is"; \
	      echo "       never retried again. The flag records a fact about the"; \
	      echo "       CHIP and may be cleared ONLY by a disconnect that"; \
	      echo "       reached it."; exit 1;; \
	 esac
	@# ⛔ PIN 10 -- ⭐ EVERY write of the marker is inside a CRITICAL SECTION,
	@# counted and positional, per PIN 8's lesson.
	@#
	@# Since #1182 each Set/ResetEventFlag is atomic on its own, so these
	@# caller-side sections are no longer what protects the flag word. What this
	@# pin still checks is the shape the code has: every write of the marker is
	@# bracketed by a critical section, and there are exactly this many of them,
	@# so a marker write that is added unbracketed, or removed, is noticed.
	@#
	@# ⛔ NOT A DEPTH COUNTER. A depth counter is the wrong MODEL of this file:
	@# critical sections here have MULTIPLE EXIT PATHS (an early return inside
	@# the section needs its own taskEXIT_CRITICAL), so ENTER and EXIT are
	@# deliberately unbalanced -- measured 27 ENTER against 31 EXIT. A counter
	@# therefore goes negative near the top of the file and reads every later
	@# write as unprotected. My first version did exactly that and reported all
	@# four sites unprotected, including ones I had just wrapped; a direct read
	@# of the four sites disproved it.
	@#
	@# The sound test is the NEAREST PRECEDING MARKER: a write is inside a
	@# section iff the last ENTER/EXIT seen before it was an ENTER. That is
	@# correct under multiple exits and needs no balance assumption.
	@#
	@# The COUNT is asserted too, so a write that moves out of the scanned
	@# region -- or a pattern that stops matching -- fails instead of passing
	@# quietly.
	@$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null \
	  | awk '/taskENTER_CRITICAL/{last="in"} \
	         /taskEXIT_CRITICAL/{last="out"} \
	         /WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING\)?;?$$/ { \
	             if (prev ~ /(Set|Reset)EventFlag\(/) { n++; if (last != "in") bad++ } } \
	         {prev=$$0} \
	         END{printf "%d %d\n", n+0, bad+0}' > /tmp/.p1060cs.$$$$; \
	 read n bad < /tmp/.p1060cs.$$$$; rm -f /tmp/.p1060cs.$$$$; \
	 test "$$n" -eq 9 \
	  || { echo "ERROR: found $$n write(s) of the #1060 teardown marker,"; \
	       echo "       expected 9: a set+clear PAIR at each of the four"; \
	       echo "       BSSDisconnect sites (AP->STA, STA-reconfigure, disable,"; \
	       echo "       STA->AP), plus the clear in the REINIT retry (the ENTRY"; \
	       echo "       restore became a keep-mask in #1182). A different count"; \
	       echo "       means this pin is no"; \
	       echo "       longer looking at the writes it was written for --"; \
	       echo "       which is a failure, not a pass."; \
	       echo "       (4 before r7, 6 after it, 10 after r8. Each step added"; \
	       echo "       a pair because the audit showed this PR had removed that"; \
	       echo "       site's accidental recovery route. This pin caught every"; \
	       echo "       addition, which is exactly its job.)"; \
	       exit 1; }; \
	 test "$$bad" -eq 0 \
	  || { echo "ERROR: $$bad write(s) of the #1060 teardown marker are OUTSIDE"; \
	       echo "       a critical section. Each Set/ResetEventFlag is atomic on"; \
	       echo "       its own since #1182, but the marker writes here are"; \
	       echo "       expected to stay bracketed as #1060 r4 left them."; exit 1; }
	@# ⛔⛔⛔ #1186 r6 PIN -- THE ACTIVE MODE IS DERIVED LIVE. NO CACHED STATE.
	@#
	@# This replaces five rounds of pins (r2-r5) that each guarded one way a
	@# cached "teardown pending" latch could desynchronise: a bring-up erasing
	@# a newer teardown (r3), a failed SendEvent leaving it stuck (r4), the
	@# full-queue fallback discarding an already-queued DEINIT (r5a), and a
	@# teardown already DEQUEUED and running not being IN the queue (r5b).
	@#
	@# ⭐ r5b is why those pins are gone rather than extended: the fact being
	@# cached was never a property of the queue, so no queue-keyed pin could
	@# have covered it. Each round's pin was sound for its own instance and
	@# blind to the next. The property worth pinning is that there is NOTHING
	@# TO DESYNCHRONISE -- so these arms assert the ABSENCE of cached mode
	@# state and the PRESENCE of both live sources.
	@#
	@# Arm 1 is the load-bearing one: a reintroduced cache under ANY name
	@# would have to be read by the accessor, and arms 2+3 pin what the
	@# accessor reads instead.
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null`; \
	 printf '%s\n' "$$pp" | grep -qE 'gWincDeinitQueued|wifi_QueueDeinit' \
	  && { echo "ERROR: #1186 r6 PIN 1: the deinit latch is back in CODE."; \
	       echo "       Five audit rounds found five ways for it to fall out"; \
	       echo "       of step with the radio, the last of them unfixable by"; \
	       echo "       queue-tracking (a dequeued, running teardown is not IN"; \
	       echo "       the queue). The active mode must be derived live from"; \
	       echo "       the power state and WDRV_WINC_OperatingModeGet, with no"; \
	       echo "       cached mode state at all. Do not reintroduce one."; \
	       exit 1; } || true; \
	 blk=`printf '%s\n' "$$pp" | awk '/wifi_manager_networkMode_t wifi_manager_GetActiveNetworkMode\(void\)/,/^\}/'`; \
	 nb=`printf '%s\n' "$$blk" | grep -c .`; \
	 if [ "$$nb" -lt 8 ]; then \
	   echo "ERROR: #1186 r6 PIN: could not slice GetActiveNetworkMode's body"; \
	   echo "       ($$nb lines) -- the pin cannot evaluate its invariant,"; \
	   echo "       which is a FAILURE, not a pass. Was it renamed?"; \
	   exit 1; \
	 fi; \
	 printf '%s\n' "$$blk" | grep -q 'WDRV_WINC_OperatingModeGet' \
	  || { echo "ERROR: #1186 r6 PIN 2: the accessor no longer asks the VENDOR"; \
	       echo "       driver for the operating mode. isAP is written only by"; \
	       echo "       the driver (APStart/APStop/its descriptor reset) and"; \
	       echo "       never by us, which is exactly why it cannot drift."; \
	       echo "       Deriving from our own flags again reopens the class."; \
	       exit 1; }; \
	 printf '%s\n' "$$blk" | grep -q 'BOARDDATA_POWER_DATA' \
	  || { echo "ERROR: #1186 r6 PIN 3: the accessor no longer consults the"; \
	       echo "       BOARD POWER STATE. That check is what closes the"; \
	       echo "       long-press standby window: the rail can be cut while a"; \
	       echo "       queued teardown is never processed, so the driver's own"; \
	       echo "       view stays stale and reports a mode with the module"; \
	       echo "       unpowered. The vendor API alone does NOT cover it."; \
	       exit 1; }; \
	 printf '%s\n' "$$blk" | grep -q 'WIFI_MANAGER_STATE_FLAG_AP_STARTED' \
	  && { echo "ERROR: #1186 r6 PIN 4: the accessor reads AP_STARTED again."; \
	       echo "       The AP axis must come from the VENDOR driver, which"; \
	       echo "       writes isAP at the real APStart/APStop and cannot be"; \
	       echo "       desynchronised by us. AP_STARTED is event-latched and"; \
	       echo "       outlives the radio -- it is the original r1 defect, and"; \
	       echo "       five rounds were spent compensating for it."; \
	       exit 1; } || true; \
	 printf '%s\n' "$$blk" | grep -q 'WIFI_MANAGER_STATE_FLAG_STA_STARTED' \
	  || { echo "ERROR: #1186 r7 PIN 5: the STA answer is no longer"; \
	       echo "       corroborated by STA_STARTED."; \
	       echo "       ⛔ OperatingModeGet returns STA whenever isAP is FALSE"; \
	       echo "       -- it is the vendor's DEFAULT, not a signal -- so an"; \
	       echo "       open driver with nothing running reads STA. Two steady"; \
	       echo "       states do exactly that (r6 audit): REINIT's !isEnabled"; \
	       echo "       branch APStops and clears the flags but KEEPS the"; \
	       echo "       handle, and a rejected AP key leaves a valid handle"; \
	       echo "       with isAP false through repeated AP attempts."; \
	       echo "       Returning the vendor's STA unconditioned reports a"; \
	       echo "       live STA with WiFi stopped. Under-report instead."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(APSTA1060_BIN) test_1060_apsta_disconnect_retry.c

# #1585: ApplyDefaultSuffixAndDeviceName is spliced VERBATIM out of
# wifi_manager.c and run against stub settings structs and a critical-section
# recorder. It runs on every WiFi INIT/REINIT (a connect retry is a REINIT), and
# on a tree without the fix it copies the live SSID over a staged one, so the
# survival cases fail there.
SUFFIX1585_BIN := run_1585_staged_ssid_tests
SUFFIX1585_FN := gen_1585_fn.h
$(SUFFIX1585_BIN): test_1585_staged_ssid_survives_retry.c test_framework.h $(WIFI_MGR_SRC) $(RECIPES)
	@sed -n "/^static void ApplyDefaultSuffixAndDeviceName(.*{ *\r*$$/,/^}/p" $(WIFI_MGR_SRC) | tr -d '\r' > $(SUFFIX1585_FN); \
	 test "`grep -c '^}' $(SUFFIX1585_FN)`" = 1 \
	 || { echo "ERROR: #1585 -- could not splice ApplyDefaultSuffixAndDeviceName out of $(WIFI_MGR_SRC)"; \
	      rm -f $(SUFFIX1585_FN); exit 1; }
	@# Pin: the sync must still be called on every INIT and every REINIT --
	@# the retry path is the one #1585 is about.  If a call site moves, this
	@# test no longer models where the function runs; re-check the property.
	@test "`grep -c '^ *ApplyDefaultSuffixAndDeviceName(pInstance);' $(WIFI_MGR_SRC)`" = 2 \
	 || { echo "ERROR: #1585 -- expected exactly 2 call sites (INIT and REINIT) of"; \
	      echo "       ApplyDefaultSuffixAndDeviceName in $(WIFI_MGR_SRC)."; exit 1; }
	$(CC) $(CFLAGS) -o $@ test_1585_staged_ssid_survives_retry.c

# #1182: SetEventFlag / ResetEventFlag / ResetEventFlagsExcept are spliced
# VERBATIM out of wifi_manager.c and run against a recording critical-section
# stub. ResetEventFlagsExcept does not exist on a tree without the fix, so the
# splice count fails the build there. The `{ *\r*$$` anchor skips the forward
# declarations (which end in `;`).
EVTFLAG1182_BIN := run_1182_event_flag_tests
EVTFLAG1182_HELPERS := gen_1182_helpers.h
EVTFLAG1182_FLAGS := gen_1182_flags.h
$(EVTFLAG1182_BIN): test_1182_event_flag_atomic.c test_framework.h $(WIFI_MGR_SRC) $(RECIPES)
	@for fn in SetEventFlag ResetEventFlag ResetEventFlagsExcept; do \
	   sed -n "/^static .* $$fn(.*{ *\r*$$/,/^}/p" $(WIFI_MGR_SRC) | tr -d '\r' > $(EVTFLAG1182_HELPERS).$$fn; \
	   test "`grep -c '^}' $(EVTFLAG1182_HELPERS).$$fn`" = 1 \
	   || { echo "ERROR: #1182 -- could not splice $$fn out of $(WIFI_MGR_SRC)"; \
	        echo "       (expected exactly one definition; absent on a tree without the fix)."; \
	        rm -f $(EVTFLAG1182_HELPERS).*; exit 1; }; \
	 done; \
	 cat $(EVTFLAG1182_HELPERS).SetEventFlag $(EVTFLAG1182_HELPERS).ResetEventFlag \
	     $(EVTFLAG1182_HELPERS).ResetEventFlagsExcept > $(EVTFLAG1182_HELPERS); \
	 rm -f $(EVTFLAG1182_HELPERS).SetEventFlag $(EVTFLAG1182_HELPERS).ResetEventFlag \
	       $(EVTFLAG1182_HELPERS).ResetEventFlagsExcept
	@sed -n '/enum app_eventFlag {/,/} wifi_manager_stateFlag_t;/p' $(WIFI_MGR_SRC) \
	   | tr -d '\r' | sed '$$d' > $(EVTFLAG1182_FLAGS); \
	 test "`grep -c 'WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING' $(EVTFLAG1182_FLAGS)`" -ge 1 \
	 || { echo "ERROR: #1182 -- could not splice the flag enum out of $(WIFI_MGR_SRC)"; exit 1; }
	$(CC) $(CFLAGS) -o $@ test_1182_event_flag_atomic.c

# #1583: a STA connect that FAILS inside the APPLY teardown window must still
# be retried. StaEventCallback, ArmApplyTeardownDeadline,
# IsWithinApplyTeardownWindow and GetEventFlagStatus are spliced VERBATIM
# out of wifi_manager.c. The ERROR handler retries only when
# IsWithinApplyTeardownWindow() is false -- the pin below holds that branch
# -- so the test asks the callback the deciding question: is the window
# still open after it ran? The WINC error codes and the 1 kHz tick the test
# assumes are pinned against their headers.
APPLY1583_BIN := run_1583_apply_connect_fail_tests
APPLY1583_FNS := gen_1583_fns.h
APPLY1583_FLAGS := gen_1583_flags.h
APPLY1583_WIN := gen_1583_window_ms.h
APPLY1583_M2M := ../../firmware/src/config/default/driver/winc/include/drv/driver/m2m_types.h
APPLY1583_WDRV := ../../firmware/src/config/default/driver/winc/include/wdrv_winc_common.h
APPLY1583_RTOS := ../../firmware/src/config/default/FreeRTOSConfig.h
MDNS_SRC_1583 := ../../firmware/src/services/wifi_services/mdns_responder.c
$(APPLY1583_BIN): test_1583_apply_connect_fail_retry.c test_framework.h $(WIFI_MGR_SRC) \
                  $(APPLY1583_M2M) $(APPLY1583_WDRV) $(APPLY1583_RTOS) $(MDNS_SRC_1583) $(RECIPES)
	@tr -d '\r' < $(APPLY1583_M2M) | tr -s ' \t' ' ' | grep -qF 'M2M_ERR_SCAN_FAIL = ((uint8_t)1),' \
	  && tr -d '\r' < $(APPLY1583_M2M) | sed -n '/M2M_ERR_SCAN_FAIL = /,/M2M_ERR_CONN_INPROGRESS/p' \
	     | grep -oE 'M2M_ERR_[A-Z_]+' | tr '\n' ' ' \
	     | grep -qx 'M2M_ERR_SCAN_FAIL M2M_ERR_JOIN_FAIL M2M_ERR_AUTH_FAIL M2M_ERR_ASSOC_FAIL M2M_ERR_CONN_INPROGRESS ' \
	  && grep -q 'WDRV_WINC_CONN_ERROR_SCAN .*= M2M_ERR_SCAN_FAIL' $(APPLY1583_WDRV) \
	  && grep -q 'WDRV_WINC_CONN_ERROR_INPROGRESS .*= M2M_ERR_CONN_INPROGRESS' $(APPLY1583_WDRV) \
	  && grep -qE '#define configTICK_RATE_HZ +\( \( TickType_t \) 1000 \)' $(APPLY1583_RTOS) \
	  || { echo "ERROR: #1583 -- the WINC connect error codes (m2m_types.h /"; \
	       echo "       wdrv_winc_common.h) or the 1 kHz tick changed. The test models"; \
	       echo "       them; re-derive it first."; exit 1; }
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 printf '%s' "$$pp" | grep -qF 'case WIFI_MANAGER_EVENT_ERROR: case WIFI_MANAGER_EVENT_LINK_ERROR: { static bool errorLogged = false;' \
	 && printf '%s' "$$pp" | grep -qF 'if (IsApplyTeardownCascadeError(event)) { LOG_I("WiFi event ERROR during APPLY teardown\r\n"); returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED; break; }' \
	 || { echo "ERROR: #1583 -- the ERROR handler no longer handles ERROR and LINK_ERROR"; \
	      echo "       together, or no longer decides its retry by"; \
	      echo "       IsApplyTeardownCascadeError(event) alone. This test models that"; \
	      echo "       decision as 'retried iff that helper is false'. Re-derive it."; exit 1; }
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null`; \
	 sk=`printf '%s\n' "$$pp" | awk 'index($$0, "static void SocketEventCallback(SOCKET socket,") == 1 { p = 1 } p { print } p && /^}/ { p = 0 }'`; \
	 all=`printf '%s' "$$pp" | grep -o 'SendEvent(WIFI_MANAGER_EVENT_LINK_ERROR)' | wc -l`; \
	 sock=`printf '%s' "$$sk" | grep -o 'SendEvent(WIFI_MANAGER_EVENT_LINK_ERROR)' | wc -l`; \
	 test "$$all" = 4 && test "$$sock" = 3 \
	 || { echo "ERROR: #1583 r2 -- LINK_ERROR, the only ERROR the APPLY teardown window"; \
	      echo "       may drop, is sent from $$all place(s), $$sock in SocketEventCallback."; \
	      echo "       Expected exactly 4: the 3 socket-event failures and the ERROR a"; \
	      echo "       non-teardown disconnect queues. A synchronous failure (INIT, a"; \
	      echo "       restart path) must send a plain ERROR, which is never dropped."; exit 1; }
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 printf '%s' "$$pp" | grep -qF 'InvalidateStaLinkStateForDisconnect(event); CloseUdpSocket(&pInstance->udpServerSocket);' \
	 && printf '%s' "$$pp" | grep -qF 'case WIFI_MANAGER_EVENT_STA_DISCONNECTED: case WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED: returnStatus' \
	 && printf '%s' "$$pp" | grep -qF 'if (WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED == event) { break; } SendEvent(WIFI_MANAGER_EVENT_LINK_ERROR); break;' \
	 || { echo "ERROR: #1583 -- the STA_DISCONNECTED handler no longer queues its ERROR"; \
	      echo "       for STA_DISCONNECTED only. This test models a teardown-classified"; \
	      echo "       disconnect as queuing NO ERROR. Re-derive it."; exit 1; }
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 mp=`$(CC) -fpreprocessed -E $(MDNS_SRC_1583) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 printf '%s' "$$pp" | grep -qF 'mid.ipAddr = pInstance->pWifiSettings->ipAddr.Val;' \
	 && printf '%s' "$$mp" | grep -qF 'if (gMdns.id.ipAddr == 0u) { return false; }' \
	 && printf '%s' "$$mp" | grep -qF 'void mdns_responder_UpdateIp(uint32_t ipAddrNetworkOrder) { gMdns.id.ipAddr = ipAddrNetworkOrder; }' \
	 || { echo "ERROR: #1583 -- mDNS no longer starts from the settings address, stays"; \
	      echo "       silent while it is 0, and takes the lease from DhcpEventCallback."; \
	      echo "       The test models those three. Re-derive it."; exit 1; }
	@sed -n '/enum app_eventFlag {/,/} wifi_manager_stateFlag_t;/p' $(WIFI_MGR_SRC) \
	   | tr -d '\r' | sed '$$d' > $(APPLY1583_FLAGS); \
	 test "`grep -c 'WIFI_MANAGER_STATE_FLAG_STA_STARTED' $(APPLY1583_FLAGS)`" -ge 1 \
	 || { echo "ERROR: #1583 -- could not splice the flag enum out of $(WIFI_MGR_SRC)"; exit 1; }
	@tr -d '\r' < $(WIFI_MGR_SRC) | grep -E '^#define WIFI_APPLY_TEARDOWN_WINDOW_MS [0-9]+u' > $(APPLY1583_WIN); \
	 test "`wc -l < $(APPLY1583_WIN)`" = 1 \
	 || { echo "ERROR: #1583 -- could not find WIFI_APPLY_TEARDOWN_WINDOW_MS"; exit 1; }
	@printf '#ifndef portTICK_PERIOD_MS\n#define portTICK_PERIOD_MS 1u /* the 1 kHz tick, pinned above */\n#endif\n' > $(APPLY1583_FNS); \
	 tr -d '\r' < $(WIFI_MGR_SRC) \
	   | awk 'prev == "typedef struct {" && $$0 == "    uint32_t disconnects;" { p = 1; n++; print prev } \
	          p && index($$0, "static void StaLinkNoteAttempt(void) {") == 1 { skip = 1 } \
	          p && !skip { print } \
	          p && skip && /^}/ { skip = 0 } \
	          p && done_close && /^}/ { p = 0 } \
	          p && index($$0, "static bool StaLinkEpisodeClose(") == 1 { done_close = 1 } \
	          { prev = $$0 } END { if (n != 1) exit 3 }' >> $(APPLY1583_FNS) \
	   && grep -q 'static bool StaLinkEpisodeClose(' $(APPLY1583_FNS) \
	   && grep -q 'static void StaLinkEpisodeAbandon(void) {' $(APPLY1583_FNS) \
	   && [ "`tail -1 $(APPLY1583_FNS)`" = "}" ] \
	   || { echo "ERROR: #1580 -- could not splice the STA link-episode block out of $(WIFI_MGR_SRC)"; exit 1; }; \
	 for f in 'static uint8_t __attribute__((unused)) GetEventFlagStatus(wifi_manager_stateFlag_t eventFlagState, uint16_t flag) {' \
	          'static inline void ArmApplyTeardownDeadline(void) {' \
	          'static inline bool IsWithinApplyTeardownWindow(void) {' \
	          'static void EndApplyTeardownWindowIfUnchanged(TickType_t seen) {' \
	          'static bool IsApplyTeardownCascadeError(uint16_t event) {' \
	          'static void InvalidateStaLinkState(void) {' \
	          'static void InvalidateStaLinkStateForDisconnect(uint16_t event) {' \
	          'static void StaEventCallback(DRV_HANDLE handle,' \
	          'static void DhcpEventCallback(DRV_HANDLE handle, uint32_t ipAddress) {'; do \
	   tr -d '\r' < $(WIFI_MGR_SRC) \
	     | awk -v f="$$f" 'index($$0, f) == 1 { n++; p = 1 } p { print } p && /^}/ { p = 0 } END { if (n != 1) exit 3 }' \
	     > $(APPLY1583_FNS).part \
	   && last=`tail -1 $(APPLY1583_FNS).part` && [ "$$last" = "}" ] \
	   || { echo "ERROR: #1583 -- could not splice exactly one '$$f' out of $(WIFI_MGR_SRC)."; \
	        rm -f $(APPLY1583_FNS) $(APPLY1583_FNS).part; exit 1; }; \
	   cat $(APPLY1583_FNS).part >> $(APPLY1583_FNS); \
	 done; rm -f $(APPLY1583_FNS).part
	$(CC) $(CFLAGS) -I. -o $@ test_1583_apply_connect_fail_retry.c

# #1580 (option B): STATS:CLEar during an OPEN STA link-loss episode re-counts
# it (Disconnects=1, its attempts so far, start tick kept), so Reconnects never
# exceeds Disconnects. sta_link_state_t through StaLinkEpisodeClose, and the
# two public stats functions, are spliced VERBATIM out of wifi_manager.c; the
# public stats struct out of wifi_manager.h.
CLEAR1580_BIN := run_1580_clear_mid_episode_tests
CLEAR1580_FNS := gen_1580_fns.h
WIFI_MGR_HDR_1580 := ../../firmware/src/services/wifi_services/wifi_manager.h
$(CLEAR1580_BIN): test_1580_clear_mid_episode.c test_framework.h $(WIFI_MGR_SRC) $(WIFI_MGR_HDR_1580) $(RECIPES)
	@printf '#ifndef portTICK_PERIOD_MS\n#define portTICK_PERIOD_MS 1u\n#endif\n' > $(CLEAR1580_FNS); \
	 tr -d '\r' < $(WIFI_MGR_HDR_1580) \
	   | awk '$$0 == "    typedef struct {" { buf = $$0; next } \
	          buf != "" && index($$0, "        uint32_t disconnects;") == 1 { p = 1; n++; print buf } \
	          { buf = "" } \
	          p { print } p && index($$0, "} wifi_manager_sta_link_stats_t;") > 0 { p = 0 } \
	          END { if (n != 1) exit 3 }' >> $(CLEAR1580_FNS) \
	   && grep -q '} wifi_manager_sta_link_stats_t;' $(CLEAR1580_FNS) \
	   || { echo "ERROR: #1580 -- could not splice wifi_manager_sta_link_stats_t out of $(WIFI_MGR_HDR_1580)"; \
	        rm -f $(CLEAR1580_FNS); exit 1; }; \
	 tr -d '\r' < $(WIFI_MGR_SRC) \
	   | awk 'prev == "typedef struct {" && $$0 == "    uint32_t disconnects;" { p = 1; n++; print prev } \
	          p { print } \
	          p && done_close && /^}/ { p = 0 } \
	          p && index($$0, "static bool StaLinkEpisodeClose(") == 1 { done_close = 1 } \
	          { prev = $$0 } END { if (n != 1) exit 3 }' >> $(CLEAR1580_FNS) \
	   && grep -q 'static void StaLinkNoteAttempt(void) {' $(CLEAR1580_FNS) \
	   && [ "`tail -1 $(CLEAR1580_FNS)`" = "}" ] \
	   || { echo "ERROR: #1580 -- could not splice the STA link-episode block out of $(WIFI_MGR_SRC)"; \
	        rm -f $(CLEAR1580_FNS); exit 1; }; \
	 for f in 'void wifi_manager_GetStaLinkStats(wifi_manager_sta_link_stats_t *out) {' \
	          'void wifi_manager_ClearStaLinkStats(void) {'; do \
	   tr -d '\r' < $(WIFI_MGR_SRC) \
	     | awk -v f="$$f" 'index($$0, f) == 1 { n++; p = 1 } p { print } p && /^}/ { p = 0 } END { if (n != 1) exit 3 }' \
	     > $(CLEAR1580_FNS).part \
	   && [ "`tail -1 $(CLEAR1580_FNS).part`" = "}" ] \
	   || { echo "ERROR: #1580 -- could not splice exactly one '$$f' out of $(WIFI_MGR_SRC)."; \
	        rm -f $(CLEAR1580_FNS) $(CLEAR1580_FNS).part; exit 1; }; \
	   cat $(CLEAR1580_FNS).part >> $(CLEAR1580_FNS); \
	 done; rm -f $(CLEAR1580_FNS).part
	$(CC) $(CFLAGS) -I. -o $@ test_1580_clear_mid_episode.c

# #1580 r2: an episode opens only when an ESTABLISHED link (one holding a DHCP
# lease) is lost, and closes at the next lease; a handshake the WINC reports
# CONNECTED for and then fails (#467) counts nothing. Driven through the real
# StaEventCallback and DhcpEventCallback: the test includes the #1583 test
# (its stubs, and the headers its rule splices out of wifi_manager.c, which
# carry both callbacks and the episode block), so it is built after it.
LINK1580_BIN := run_1580_link_established_tests
$(LINK1580_BIN): test_1580_link_established.c test_1583_apply_connect_fail_retry.c test_framework.h $(APPLY1583_BIN)
	$(CC) $(CFLAGS) -I. -o $@ test_1580_link_established.c

# #1580 r2: a settings update whose REINIT enqueue fails returns false with no
# state changed, so it must not abandon the open link-loss episode. The real
# wifi_manager_UpdateNetworkSettings is spliced verbatim; the episode block
# comes from the #1580 clear rule's header, so that rule runs first.
UPDATE1580_BIN := run_1580_update_rollback_tests
UPDATE1580_FN := gen_1580_update.h
$(UPDATE1580_BIN): test_1580_update_rollback.c test_framework.h $(WIFI_MGR_SRC) $(CLEAR1580_BIN)
	@tr -d '\r' < $(WIFI_MGR_SRC) \
	   | awk 'index($$0, "bool wifi_manager_UpdateNetworkSettings(wifi_manager_settings_t * pSettings) {") == 1 { n++; p = 1 } p { print } p && /^}/ { p = 0 } END { if (n != 1) exit 3 }' \
	   > $(UPDATE1580_FN) \
	   && grep -q 'StaLinkEpisodeAbandon();' $(UPDATE1580_FN) \
	   && [ "`tail -1 $(UPDATE1580_FN)`" = "}" ] \
	   || { echo "ERROR: #1580 -- could not splice wifi_manager_UpdateNetworkSettings (with its abandon) out of $(WIFI_MGR_SRC)"; \
	        rm -f $(UPDATE1580_FN); exit 1; }
	$(CC) $(CFLAGS) -I. -o $@ test_1580_update_rollback.c

# #945: a powered ENAbled 0 + APPLY of a radio whose applied copy was enabled
# takes the deinit path (wifi_manager_Deinit: one DEINIT, gate released,
# rolled back on enqueue failure), and the first power-up adopts the whole
# runtime WiFi copy (MAC kept), as the warm standby->powered re-init does
# (#1764, StandbyReinitAdoptAndRequest, spliced with StandbyReinitRequestLocked). The real wifi_manager_UpdateNetworkSettings,
# wifi_manager_Deinit (with DeinitCommit) and ColdInitAdoptRuntimeSettings are spliced verbatim;
# the episode block comes from the #1580 clear rule's header, so that rule
# runs first. Each must be found exactly once and end in '}'. The order cases
# MODEL the WifiTask; the pins below hold each rule the model uses.
DISABLE945_BIN := run_945_disable_apply_tests
DISABLE945_UPD := gen_945_update.h
DISABLE945_COLD := gen_945_cold.h
$(DISABLE945_BIN): test_945_disable_apply.c test_framework.h $(WIFI_MGR_SRC) $(CLEAR1580_BIN)
	@tr -d '\r' < $(WIFI_MGR_SRC) \
	   | awk 'index($$0, "bool wifi_manager_UpdateNetworkSettings(wifi_manager_settings_t * pSettings) {") == 1 { n++; p = 1 } p { print } p && /^}/ { p = 0 } END { if (n != 1) exit 3 }' \
	   > $(DISABLE945_UPD) \
	   && grep -q 'bool willStop = ' $(DISABLE945_UPD) \
	   && tr -d '\r' < $(WIFI_MGR_SRC) \
	   | awk 'index($$0, "static void DisableBssDisconnect(stateMachineInst_t * const pInstance) {") == 1 || index($$0, "static void DeinitCommit(void) {") == 1 || index($$0, "bool wifi_manager_Deinit() {") == 1 { n++; p = 1 } p { print } p && /^}/ { p = 0 } END { if (n != 3) exit 3 }' \
	   > $(DISABLE945_UPD).deinit \
	   && [ "`tail -1 $(DISABLE945_UPD).deinit`" = "}" ] \
	   && cat $(DISABLE945_UPD).deinit > $(DISABLE945_UPD).tmp && cat $(DISABLE945_UPD) >> $(DISABLE945_UPD).tmp \
	   && mv $(DISABLE945_UPD).tmp $(DISABLE945_UPD) && rm -f $(DISABLE945_UPD).deinit \
	   && [ "`tail -1 $(DISABLE945_UPD)`" = "}" ] \
	   || { echo "ERROR: #945 -- could not splice wifi_manager_Deinit and wifi_manager_UpdateNetworkSettings"; \
	        echo "       (with willStop) out of $(WIFI_MGR_SRC)"; \
	        rm -f $(DISABLE945_UPD) $(DISABLE945_UPD).deinit $(DISABLE945_UPD).tmp; exit 1; }
	@pp=`$(CC) -fpreprocessed -E $(WIFI_MGR_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 printf '%s' "$$pp" | grep -qF 'case WIFI_MANAGER_EVENT_EXIT: xQueueReset(gEventQH);' \
	 && printf '%s' "$$pp" | grep -qF 'if (ret == WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_TRAN) { gStateMachineContext.active(&gStateMachineContext, WIFI_MANAGER_EVENT_EXIT); if (gStateMachineContext.nextState != NULL) { gStateMachineContext.active = gStateMachineContext.nextState; gStateMachineContext.active(&gStateMachineContext, WIFI_MANAGER_EVENT_ENTRY);' \
	 && printf '%s' "$$pp" | grep -qF 'else if (pInstance->pWifiSettings->isEnabled) { SendEvent(WIFI_MANAGER_EVENT_INIT); }' \
	 && printf '%s' "$$pp" | grep -qF 'returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_TRAN; pInstance->nextState = MainState; mdns_responder_Stop();' \
	 && printf '%s' "$$pp" | grep -qF 'sysObj.drvWifiWinc = SYS_MODULE_OBJ_INVALID; returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_TRAN; pInstance->nextState = MainState; } break;' \
	 && printf '%s' "$$pp" | grep -qF 'if (!pInstance->pWifiSettings->isEnabled) { LOG_I("WiFi: disabled during its init - radio not started"); break; }' \
	 && printf '%s' "$$pp" | grep -qF 'if (event == WIFI_MANAGER_EVENT_DEINIT || event == WIFI_MANAGER_EVENT_INIT || event == WIFI_MANAGER_EVENT_REINIT) { LOG_E("WiFi SendEvent: queue full, draining for lifecycle event=%u", (unsigned)event); wifi_manager_event_t drop; while (xQueueReceive(gEventQH, &drop, 0) == pdPASS) { } if (xQueueSend(gEventQH, &event, 0) == pdPASS) { return true; } }' \
	 && test "`printf '%s' "$$pp" | grep -oF 'gApplyInProgress = false;' | wc -l`" = 9 \
	 && test "`tr -d '\r' < $(WIFI_MGR_SRC) | awk '/case WIFI_MANAGER_EVENT_REINIT:/ { r = 1 } r && $$0 == "            if (!pInstance->pWifiSettings->isEnabled) {" { p = 1; r = 0 } p { print } p && $$0 == "            }" { exit }' | grep -c 'gApplyInProgress'`" = 0 \
	 && test "`tr -d '\r' < $(WIFI_MGR_SRC) | awk '/case WIFI_MANAGER_EVENT_REINIT:/ { r = 1 } r && $$0 == "            if (!pInstance->pWifiSettings->isEnabled) {" { p = 1; r = 0 } p { print } p && $$0 == "            }" { exit }' | grep -c 'DisableBssDisconnect(pInstance);'`" = 1 \
	 || { echo "ERROR: #945 -- a MainState rule the order model uses changed: EXIT resets the"; \
	      echo "       queue; a transition runs EXIT then ENTRY; ENTRY queues INIT iff isEnabled;"; \
	      echo "       DEINIT and the REINIT fresh-init fallback transition to MainState; INIT"; \
	      echo "       starts nothing when disabled; REINIT's !isEnabled branch leaves the gate"; \
	      echo "       and calls DisableBssDisconnect(pInstance) once; a full queue drops its"; \
	      echo "       stale events to force a lifecycle event in (g_queue_stalled);"; \
	      echo "       "= false" appears 9 times (8 releases). Re-derive run_queue() first."; exit 1; }
	@tr -d '\r' < $(WIFI_MGR_SRC) \
	   | awk 'index($$0, "static void ColdInitAdoptRuntimeSettings(wifi_manager_settings_t *pLive) {") == 1 || index($$0, "static bool StandbyReinitAdoptAndRequest(void) {") == 1 || index($$0, "static bool StandbyReinitRequestLocked(bool userEnabled) {") == 1 { n++; p = 1 } p { print } p && /^}/ { p = 0 } END { if (n != 3) exit 3 }' \
	   > $(DISABLE945_COLD) \
	   && [ "`tail -1 $(DISABLE945_COLD)`" = "}" ] \
	   || { echo "ERROR: #945 -- could not splice ColdInitAdoptRuntimeSettings, StandbyReinitAdoptAndRequest"; \
	        echo "       and StandbyReinitRequestLocked (once each) out of $(WIFI_MGR_SRC)"; \
	        rm -f $(DISABLE945_COLD); exit 1; }
	@n=`tr -d '\r' < $(WIFI_MGR_SRC) | grep -c '^    ColdInitAdoptRuntimeSettings(pSettings);$$'`; \
	 w=`tr -d '\r' < $(WIFI_MGR_SRC) | grep -c '^        if (StandbyReinitAdoptAndRequest()) {$$'`; \
	 test "$$n" = 1 -a "$$w" = 1 || { echo "ERROR: #945 -- wifi_manager_Init must call ColdInitAdoptRuntimeSettings(pSettings) (cold)"; \
	   echo "       and StandbyReinitAdoptAndRequest() (#1764, warm) exactly once each (found $$n, $$w)"; \
	   rm -f $(DISABLE945_UPD) $(DISABLE945_COLD); exit 1; }
	$(CC) $(CFLAGS) -I. -o $@ test_945_disable_apply.c


$(BIN): test_circularbuffer.c test_framework.h stubs/Logger.h stubs/osal/osal.h $(FW_UTIL)/CircularBuffer.c $(FW_UTIL)/CircularBuffer.h $(RECIPES)
	cp $(FW_UTIL)/CircularBuffer.c $(UUT)
	$(CC) $(CFLAGS) $(INCLUDES) -o $(BIN) test_circularbuffer.c $(UUT)

$(FMT_BIN): test_fixedpointfmt.c $(FW_UTIL)/FixedPointFmt.h $(RECIPES)
	$(CC) $(CFLAGS) $(INCLUDES) -o $(FMT_BIN) test_fixedpointfmt.c -lm

$(AD7609_BIN): test_ad7609_scale.c test_framework.h $(FW_ADC)/AD7609Scale.h $(RECIPES)
	$(CC) $(CFLAGS) -I$(FW_ADC) -o $(AD7609_BIN) test_ad7609_scale.c

$(PREC1748_BIN): test_1748_precision_cap.c test_framework.h $(FW_SVC)/StreamingPrecisionCap.h check_1748_precision_cap_wiring.py $(STREAMING_SRC) $(RECIPES)
	@python3 check_1748_precision_cap_wiring.py >/dev/null \
	  || { python3 check_1748_precision_cap_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_SVC) -o $(PREC1748_BIN) test_1748_precision_cap.c

$(EMIT1199_BIN): test_1199_sample_emit.c test_framework.h $(FW_UTIL)/SampleEmit.h check_1199_emitter_wiring.py $(JSON_ENC_SRC) $(CSV_ENC_SRC) $(RECIPES)
	@python3 check_1199_emitter_wiring.py >/dev/null \
	  || { python3 check_1199_emitter_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(EMIT1199_BIN) test_1199_sample_emit.c -lm

# The wiring check runs INSIDE this recipe, not as a sibling target: the
# formatter being correct and the formatter being REACHED are two halves of
# one claim, and a sibling target can be skipped on its own. See #1199.
$(STAGE1347_BIN): test_1347_wifi_settings_stage.c test_framework.h $(FW_UTIL)/WifiSettingsStage.h check_1347_stage_wiring.py ../../firmware/src/services/SCPI/SCPILAN.c $(RECIPES)
	@python3 check_1347_stage_wiring.py >/dev/null \
	  || { python3 check_1347_stage_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(STAGE1347_BIN) test_1347_wifi_settings_stage.c

$(FMT1156_BIN): test_1156_double_fmt.c test_framework.h $(FW_UTIL)/DoubleFmt.h $(DOUBLEFMT_RYU_DEPS) check_1156_doublefmt_wiring.py $(SCPI_CONFIG_H) $(RECIPES)
	@python3 check_1156_doublefmt_wiring.py >/dev/null \
	  || { python3 check_1156_doublefmt_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(FMT1156_BIN) test_1156_double_fmt.c $(DOUBLEFMT_RYU_C) -lm

$(DIGITS1375_BIN): test_1375_double_digits.c test_framework.h $(FW_UTIL)/DoubleFmt.h $(DOUBLEFMT_RYU_DEPS) check_1375_vs_python.py $(RECIPES)
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(DIGITS1375_BIN).tmp test_1375_double_digits.c $(DOUBLEFMT_RYU_C) -lm
	python3 check_1375_vs_python.py ./$(DIGITS1375_BIN).tmp
	mv $(DIGITS1375_BIN).tmp $(DIGITS1375_BIN)

$(TEXT1364_BIN): test_1364_double_text.c test_framework.h $(FW_UTIL)/DoubleFmt.h $(DOUBLEFMT_RYU_DEPS) check_1364_capjson_wiring.py $(SCPI_IFACE_C) $(RECIPES)
	@python3 check_1364_capjson_wiring.py >/dev/null \
	  || { python3 check_1364_capjson_wiring.py; exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(TEXT1364_BIN) test_1364_double_text.c $(DOUBLEFMT_RYU_C) -lm

$(EVICT996_BIN): test_996_csv_eviction_permanence.c test_framework.h \
                 check_996_eviction_permanence.py $(CSV_ENC_SRC) $(RECIPES)
	@# The pin runs INSIDE this recipe, not as a sibling target: the model
	@# being right and the model MATCHING THE SOURCE are two halves of one
	@# claim, and a sibling target can be skipped on its own. Same shape as
	@# $(EMIT1199_BIN) and $(FMT1156_BIN).
	@python3 check_996_eviction_permanence.py >/dev/null \
	  || { python3 check_996_eviction_permanence.py; exit 1; }
	$(CC) $(CFLAGS) -o $(EVICT996_BIN) test_996_csv_eviction_permanence.c

$(POWERSET1481_BIN): test_1481_power_set_gate.c test_framework.h \
                     $(POWERSET1481_HDR) $(RECIPES)
	$(CC) $(CFLAGS) -I../../firmware/src -o $(POWERSET1481_BIN) test_1481_power_set_gate.c

# #1492: when a TCP-issued FINd? sweep decides its link has stopped delivering.
# Compiles the REAL stall clock, spliced from SCPIInterface.c between its
# BEGIN/END markers. The wiring around it is check-1492-find-issuer-binding.
STALL1492_BIN := run_1492_tests
STALL1492_GEN := gen_1492_stall_clock.h
STALL1492_SRC := ../../firmware/src/services/SCPI/SCPIInterface.c

$(STALL1492_BIN): test_1492_stall_clock.c test_framework.h $(STALL1492_SRC) $(RECIPES)
	@sed -n '/^\/\* BEGIN #1492 stall clock/,/^\/\* END #1492 stall clock \*\//p' \
	     $(STALL1492_SRC) | tr -d '\r' > $(STALL1492_GEN)
	@lines=`wc -l < $(STALL1492_GEN) | tr -d ' '`; \
	 test "$$lines" -ge 20 && test "$$lines" -le 200 \
	   && grep -q 'FindStallClockUpdate(' $(STALL1492_GEN) \
	   && tail -1 $(STALL1492_GEN) | grep -q 'END #1492 stall clock' \
	  || { echo "ERROR: could not splice the #1492 stall clock out of"; \
	       echo "       $(STALL1492_SRC): got $$lines line(s). A marker was"; \
	       echo "       reworded or left column 0."; \
	       rm -f $(STALL1492_GEN); exit 1; }
	$(CC) $(CFLAGS) -o $(STALL1492_BIN) test_1492_stall_clock.c

# #1021: a packet larger than a ring's total capacity is given up at once and
# counted; one that fits later waits. The REAL helpers, and the REAL part of
# streaming_Task() from the sizing of a batch to the end of its output writes,
# against the REAL CircularBuffer.c. UNDELIV1021_SRC is overridable for mutants.
UNDELIV1021_BIN := run_1021_tests
UNDELIV1021_GEN := gen_1021_defs.h gen_1021_funcs.h gen_1021_batch.h CircularBuffer_1021_uut.c
UNDELIV1021_SRC ?= $(STREAMING_SRC)
UNDELIV1021_CFG := ../../firmware/src/state/runtime/StreamingRuntimeConfig.h
$(UNDELIV1021_BIN): test_1021_undeliverable_batch.c test_framework.h splice_c_funcs.py \
                    $(UNDELIV1021_SRC) $(UNDELIV1021_CFG) \
                    $(FW_UTIL)/CircularBuffer.c $(FW_UTIL)/CircularBuffer.h \
                    stubs/Logger.h stubs/osal/osal.h $(RECIPES)
	@for n in STREAM_WRITE_TIMEOUT_MS STREAM_WRITE_RETURN_TIMEOUT STREAM_WRITE_RETURN_STOPPED \
	          STREAMING_BATCH_MAX STREAMING_BATCH_MIN_ROOM PKT_FATE_NONE PKT_FATE_WRITTEN \
	          PKT_FATE_DROPPED QUES_BIT_USB_OVERFLOW QUES_BIT_WIFI_OVERFLOW \
	          QUES_BIT_SD_OVERFLOW QUES_BIT_ENCODER_FAIL; do \
	   test "`tr -d '\r' < $(UNDELIV1021_SRC) | grep -c "^#define $$n "`" = 1 \
	     || { echo "ERROR: #1021: $$n is not defined exactly once in $(UNDELIV1021_SRC)" >&2; exit 1; }; \
	   tr -d '\r' < $(UNDELIV1021_SRC) | grep "^#define $$n "; \
	 done > gen_1021_defs.h
	@grep -q '^typedef size_t (\*StreamWriteFn)(const char\* buf, size_t len);' $(UNDELIV1021_SRC) \
	  && tr -d '\r' < $(UNDELIV1021_SRC) | grep '^typedef size_t (\*StreamWriteFn)' >> gen_1021_defs.h \
	  && tr -d '\r' < $(UNDELIV1021_CFG) | sed -n '/typedef enum eStreamingInterface/,/} StreamingInterface;/p' \
	       >> gen_1021_defs.h \
	  && grep -q '} StreamingInterface;' gen_1021_defs.h \
	  || { echo "ERROR: #1021: StreamWriteFn or StreamingInterface not found" >&2; \
	       rm -f gen_1021_defs.h; exit 1; }
	$(PYTHON) splice_c_funcs.py $(UNDELIV1021_SRC) gen_1021_funcs.h \
	  Streaming_RingCapacity Streaming_WriteWithRetry Streaming_UsbMayWait
	@# From the sizing of the batch up to the label after its last write. Both
	@# ends must be there exactly once, and the write sites in between.
	@tr -d '\r' < $(UNDELIV1021_SRC) \
	  | sed -n '/^        size_t batchXportFree = bufferSize;$$/,/^iter_done:$$/p' > gen_1021_batch.h
	@test "`grep -c 'size_t batchXportFree = bufferSize;' gen_1021_batch.h`" = 1 \
	   && test "`grep -c '^iter_done:$$' gen_1021_batch.h`" = 1 \
	   && test "`tail -1 gen_1021_batch.h`" = 'iter_done:' \
	   && test "`grep -c '= Streaming_WriteWithRetry($$' gen_1021_batch.h`" = 3 \
	  || { echo "ERROR: #1021: could not splice the batch and its writes out of" >&2; \
	       echo "       $(UNDELIV1021_SRC). A test of nothing must not pass." >&2; \
	       rm -f gen_1021_batch.h; exit 1; }
	@sed -i '$$d' gen_1021_batch.h
	cp $(FW_UTIL)/CircularBuffer.c CircularBuffer_1021_uut.c
	$(CC) $(CFLAGS) -Wno-sign-compare $(INCLUDES) -o $@ test_1021_undeliverable_batch.c CircularBuffer_1021_uut.c

# #1492 r3: a client replaced mid-flush. The REAL flush, ring, close and publish
# functions, with the accept injected at every ordered triple of the subject's
# accesses to the server context. WIFI_TCP_1492_SRC is overridable for mutants.
SESSION1492_BIN := run_1492_session_tests
SESSION1492_GEN := gen_1492_defs.h gen_1492_types.h gen_1492_funcs.h CircularBuffer_1492_uut.c
WIFI_TCP_1492_SRC ?= $(WIFI_TCP_SRC)
$(SESSION1492_BIN): test_1492_session_send.c test_framework.h splice_c_funcs.py \
                    $(WIFI_TCP_1492_SRC) $(WIFI_TCP_1388_H) $(WINC_SOCKET_H) \
                    $(FW_UTIL)/CircularBuffer.c $(FW_UTIL)/CircularBuffer.h \
                    stubs/Logger.h stubs/osal/osal.h $(RECIPES)
	@for d in SOCKET_BUFFER_MAX_LENGTH:$(WINC_SOCKET_H) WIFI_RBUFFER_SIZE:$(WIFI_TCP_1388_H) \
	          WIFI_WBUFFER_SIZE:$(WIFI_TCP_1388_H) WIFI_TCP_MAX_IN_FLIGHT:$(WIFI_TCP_1388_H); do \
	   n=$${d%%:*}; f=$${d#*:}; \
	   test "`tr -d '\r' < $$f | grep -c "^#define $$n "`" = 1 \
	     || { echo "ERROR: #1492: $$n is not defined exactly once in $$f" >&2; exit 1; }; \
	   tr -d '\r' < $$f | grep "^#define $$n "; \
	 done > gen_1492_defs.h
	python3 splice_c_funcs.py $(WIFI_TCP_1388_H) gen_1492_types.h \
	  typedef:wifi_tcp_server_clientContext_t typedef:wifi_tcp_server_context_t
	python3 splice_c_funcs.py $(WIFI_TCP_1492_SRC) gen_1492_funcs.h \
	  ResetInflightRing DrainPendingBufferReset TcpServerFlush CircularBufferToTcpWrite \
	  wifi_tcp_server_CloseClientSocket wifi_tcp_server_PublishAccepted \
	  wifi_tcp_server_ConnIsCurrent WriteBufferChecked wifi_tcp_server_WriteBufferFor \
	  wifi_tcp_server_TransmitBufferedData
	cp $(FW_UTIL)/CircularBuffer.c CircularBuffer_1492_uut.c
	$(CC) $(CFLAGS) -Wno-sign-compare $(INCLUDES) -o $@ test_1492_session_send.c CircularBuffer_1492_uut.c

# #1425: USB never holds up a session that also records to SD, a packet is booked
# once, and a pulled cable does not end such a session. Each check compiles its
# code out of streaming.c and runs every output / SD state.
.PHONY: check-1425-usb-sd
check-1425-usb-sd: check_1425_usb_never_blocks_sd.py check_1425_unplug_keeps_sd.py \
                   ../../firmware/src/services/streaming.c $(RECIPES)
	@python3 check_1425_usb_never_blocks_sd.py --self-test ../../firmware/src/services/streaming.c >/dev/null \
	  || { python3 check_1425_usb_never_blocks_sd.py --self-test ../../firmware/src/services/streaming.c; exit 1; }
	@python3 check_1425_usb_never_blocks_sd.py ../../firmware/src/services/streaming.c
	@python3 check_1425_unplug_keeps_sd.py --self-test ../../firmware/src/services/streaming.c >/dev/null \
	  || { python3 check_1425_unplug_keeps_sd.py --self-test ../../firmware/src/services/streaming.c; exit 1; }
	@python3 check_1425_unplug_keeps_sd.py ../../firmware/src/services/streaming.c

# #1648: a STATS:CLEar between the two reads of a transport's down-since
# tracker made it read as dead (elapsed measured from 0) and auto-stopped the
# session; the tracker is now read once.
.PHONY: check-1648-grace-single-read
check-1648-grace-single-read: check_1648_grace_single_read.py check_1425_usb_never_blocks_sd.py \
                              ../../firmware/src/services/streaming.c $(RECIPES)
	@python3 check_1648_grace_single_read.py --self-test ../../firmware/src/services/streaming.c >/dev/null \
	  || { python3 check_1648_grace_single_read.py --self-test ../../firmware/src/services/streaming.c; exit 1; }
	@python3 check_1648_grace_single_read.py ../../firmware/src/services/streaming.c

# #1723: UsbCdc_Wrapper_Write copied up to the whole staging buffer (~121 KB
# in a USB-only auto layout) inside taskENTER_CRITICAL, ~22 ns/B masked; it now
# runs after the critical section, under wMutex only.
.PHONY: check-1723-usb-copy-unmasked
check-1723-usb-copy-unmasked: check_1723_usb_copy_unmasked.py check_1425_usb_never_blocks_sd.py \
                              ../../firmware/src/services/UsbCdc/UsbCdc.c $(RECIPES)
	@python3 check_1723_usb_copy_unmasked.py --self-test ../../firmware/src/services/UsbCdc/UsbCdc.c >/dev/null \
	  || { python3 check_1723_usb_copy_unmasked.py --self-test ../../firmware/src/services/UsbCdc/UsbCdc.c; exit 1; }
	@python3 check_1723_usb_copy_unmasked.py ../../firmware/src/services/UsbCdc/UsbCdc.c

# #1723: a period match that lands on the still-pending timer flag gets no
# ISR -- a sample never taken, every later stamp one period early. The timer
# ISR counts it (TimerTicksLost): TMR6 minus the streaming timer's count is
# the newest match, rounded against the last one accounted for.
.PHONY: check-1723-timer-ticks-lost
check-1723-timer-ticks-lost: check_1723_timer_ticks_lost.py check_1425_usb_never_blocks_sd.py \
                             ../../firmware/src/services/streaming.c \
                             ../../firmware/src/services/SCPI/SCPIInterface.c \
                             ../../firmware/src/HAL/TimerApi/TimerApi.c $(RECIPES)
	@python3 check_1723_timer_ticks_lost.py --self-test ../../firmware/src/services/streaming.c >/dev/null \
	  || { python3 check_1723_timer_ticks_lost.py --self-test ../../firmware/src/services/streaming.c; exit 1; }
	@python3 check_1723_timer_ticks_lost.py ../../firmware/src/services/streaming.c

# #1726: the ISR places each loss (dispatch after the gap, ticks lost) in a
# ring before it notifies the task; the task adds it to the stamp offset at
# that dispatch, so the gap shows and every later stamp stays on schedule.
.PHONY: check-1726-stamps-after-lost-tick
check-1726-stamps-after-lost-tick: check_1726_stamps_after_lost_tick.py check_1425_usb_never_blocks_sd.py \
                                   ../../firmware/src/services/streaming.c $(RECIPES)
	@python3 check_1726_stamps_after_lost_tick.py --self-test ../../firmware/src/services/streaming.c >/dev/null \
	  || { python3 check_1726_stamps_after_lost_tick.py --self-test ../../firmware/src/services/streaming.c; exit 1; }
	@python3 check_1726_stamps_after_lost_tick.py ../../firmware/src/services/streaming.c

# #1656: a listen socket opened at tick 0 stored anchor 1, one tick ahead of
# now, so WifiListenUptimeSec read in that tick wrapped to ~4.29e6 s; the APPLY
# teardown window had the same anchor and disarmed itself. Both anchors are now
# the tick before, (TickType_t)-1.
.PHONY: check-1656-listen-uptime-sentinel
check-1656-listen-uptime-sentinel: check_1656_listen_uptime_sentinel.py check_1425_usb_never_blocks_sd.py \
                                   ../../firmware/src/services/wifi_services/wifi_manager.c $(RECIPES)
	@python3 check_1656_listen_uptime_sentinel.py --self-test ../../firmware/src/services/wifi_services/wifi_manager.c >/dev/null \
	  || { python3 check_1656_listen_uptime_sentinel.py --self-test ../../firmware/src/services/wifi_services/wifi_manager.c; exit 1; }
	@python3 check_1656_listen_uptime_sentinel.py ../../firmware/src/services/wifi_services/wifi_manager.c

# #1651: a pool-exhausted tick used to `continue` past the trigger block, so
# no software-triggered module converted during a stall and the first sample
# after it was the pre-stall reading under a fresh stamp; it now goes through
# pool_done like every other path.
.PHONY: check-1651-dropped-tick-triggers
check-1651-dropped-tick-triggers: check_1651_dropped_tick_triggers.py check_1651_stall_replay.py \
                                  check_1425_usb_never_blocks_sd.py \
                                  ../../firmware/src/services/streaming.c $(RECIPES)
	@python3 check_1651_dropped_tick_triggers.py --self-test ../../firmware/src/services/streaming.c >/dev/null \
	  || { python3 check_1651_dropped_tick_triggers.py --self-test ../../firmware/src/services/streaming.c; exit 1; }
	@python3 check_1651_dropped_tick_triggers.py ../../firmware/src/services/streaming.c
	@python3 check_1651_stall_replay.py --self-test ../../firmware/src/services/streaming.c >/dev/null \
	  || { python3 check_1651_stall_replay.py --self-test ../../firmware/src/services/streaming.c; exit 1; }
	@python3 check_1651_stall_replay.py ../../firmware/src/services/streaming.c

# #1629: SD:FILE straight after SD:ENAble 1 was refused (-200) because the
# enable passes the SD manager through DEINIT/UNMOUNT, which IsBusy() counts as
# busy, and the recording went to the name staged before. SD:FILE now gates on
# sd_card_manager_NameStageBusy(), which accepts that settle while no mode is
# set and no session file is open.
.PHONY: check-1629-sd-file-settling
check-1629-sd-file-settling: check_1629_sd_file_settling.py check_1362_standby_deinit.py \
                             check_1427_mask_width_wiring.py hash_function.py ../../tools/lint/cdef.py \
                             $(SD_MANAGER_SRC) $(FW_SVC)/sd_card_services/sd_card_manager.h \
                             $(FW_SVC)/SCPI/SCPIStorageSD.c $(RECIPES)
	@python3 check_1629_sd_file_settling.py --self-test >/dev/null \
	  || { python3 check_1629_sd_file_settling.py --self-test; exit 1; }
	@python3 check_1629_sd_file_settling.py

# #1650: the #397 transport auto-stop ended the stream but left the SD
# recording open; it now requests the same claim-checked teardown as STOP,
# through the one shared function in the SD manager.
S1650 = ../../firmware/src/services
.PHONY: check-1650-autostop-sd-teardown
check-1650-autostop-sd-teardown: check_1650_autostop_sd_teardown.py check_1425_usb_never_blocks_sd.py \
                                 $(S1650)/streaming.c $(S1650)/SCPI/SCPIInterface.c \
                                 $(S1650)/sd_card_services/sd_card_manager.c $(RECIPES)
	@python3 check_1650_autostop_sd_teardown.py --self-test $(S1650) >/dev/null \
	  || { python3 check_1650_autostop_sd_teardown.py --self-test $(S1650); exit 1; }
	@python3 check_1650_autostop_sd_teardown.py $(S1650)

# #1492: a FINd? sweep issued over TCP stays its issuer's -- the stream is
# bound to the issuer's connection, the sweep ends once it leaves or its link
# stops confirming, and no
# error is queued for the next client. Reads the real source.
.PHONY: check-1492-find-issuer-binding
check-1492-find-issuer-binding: check_1492_find_issuer_binding.py \
                                ../../firmware/src/services/SCPI/SCPIInterface.c \
                                ../../firmware/src/services/wifi_services/wifi_tcp_server.c \
                                ../../firmware/src/services/wifi_services/wifi_manager.c $(RECIPES)
	@python3 check_1492_find_issuer_binding.py --self-test >/dev/null \
	  || { python3 check_1492_find_issuer_binding.py --self-test; exit 1; }
	@python3 check_1492_find_issuer_binding.py
# #1494: nothing calls BoardData_Set(BOARDDATA_POWER_DATA, ...): every caller
# copied the stored power struct onto itself, which a preempting power-task
# write can lose. Scans firmware/src, comments stripped.
.PHONY: check-1494-no-power-self-copy
check-1494-no-power-self-copy: check_1494_no_power_self_copy.py $(RECIPES)
	@python3 check_1494_no_power_self_copy.py --self-test >/dev/null \
	  || { python3 check_1494_no_power_self_copy.py --self-test; exit 1; }
	@python3 check_1494_no_power_self_copy.py

# #1767: version.h maps DAQIFI_BUILD_KIND -- absent -> "development" (every build
# but cut_release.sh's), 1 -> "release", anything else must not compile.
BUILDKIND1767_SRC = printf '\#include "version.h"\n\#include <stdio.h>\nint main(void){puts(DAQIFI_BUILD_KIND_STR);return 0;}\n'
# Under DIR, only DIR/version.h may name the macro. A whole-word match, so any
# spelling of a #define (or an #undef, or a use) elsewhere is refused, not only
# the spellings a pattern thought of; DAQIFI_BUILD_KIND_STR is another word.
# fixture_1767_shadow/ holds one that the old #define pattern missed.
BUILDKIND1767_ONLY_VERSION_H = test "$$(grep -rlw --include='*.[ch]' DAQIFI_BUILD_KIND $(1))" = "$(1)/version.h"
.PHONY: check-1767-build-kind
check-1767-build-kind: ../../firmware/src/version.h $(RECIPES)
	@$(BUILDKIND1767_SRC) | $(CC) -x c - -I../../firmware/src -o run_1767_build_kind && test "$$(./run_1767_build_kind)" = development
	@$(BUILDKIND1767_SRC) | $(CC) -x c - -I../../firmware/src -DDAQIFI_BUILD_KIND=1 -o run_1767_build_kind && test "$$(./run_1767_build_kind)" = release
	@! $(BUILDKIND1767_SRC) | $(CC) -x c - -I../../firmware/src -DDAQIFI_BUILD_KIND=2 -o run_1767_build_kind 2>/dev/null
	@! $(BUILDKIND1767_SRC) | $(CC) -x c - -I../../firmware/src -DDAQIFI_BUILD_KIND=0 -o run_1767_build_kind 2>/dev/null
	@! $(BUILDKIND1767_SRC) | $(CC) -x c - -I../../firmware/src -DDAQIFI_BUILD_KIND= -o run_1767_build_kind 2>/dev/null
	@$(call BUILDKIND1767_ONLY_VERSION_H,../../firmware/src)
	@test -f fixture_1767_shadow/version.h && test -f fixture_1767_shadow/x/shadow.h
	@! $(call BUILDKIND1767_ONLY_VERSION_H,fixture_1767_shadow)
	@grep -qF '"\"build\":\"" DAQIFI_BUILD_KIND_STR' ../../firmware/src/services/SCPI/SCPIInterface.c
	@! grep -qE 'build\\":\\"(release|development)' ../../firmware/src/services/SCPI/SCPIInterface.c
	@echo "check-1767-build-kind: absent -> development, 1 -> release, 0/2/empty -> refused; only version.h names it; emitter wired: OK"

# #1485: the standby health read -- reference on from the power task only,
# a 20 ms settle, one SHARED scan, reference off; user results not stored in
# standby; BAT:LEVel?/DIAG:ADC?/MEAS/SYST:INFo? answer fresh or refuse.
.PHONY: check-1485-standby-health
check-1485-standby-health: check_1485_standby_health_wiring.py \
                           ../../firmware/src/HAL/ADC.c \
                           ../../firmware/src/HAL/Power/PowerApi.c \
                           ../../firmware/src/services/SCPI/SCPIInterface.c \
                           ../../firmware/src/services/SCPI/SCPIADC.c $(RECIPES)
	@python3 check_1485_standby_health_wiring.py --self-test >/dev/null \
	  || { python3 check_1485_standby_health_wiring.py --self-test; exit 1; }
	@python3 check_1485_standby_health_wiring.py

# #1556: a low battery ends a recording with its file closed, also when OBDiag 0
# keeps an old battery percentage. Runs PowerApi.c's two state handlers.
.PHONY: check-1556-low-battery
check-1556-low-battery: check_1556_low_battery_closes_sd.py ../../firmware/src/HAL/Power/PowerApi.c $(RECIPES)
	@python3 check_1556_low_battery_closes_sd.py --self-test ../../firmware/src/HAL/Power/PowerApi.c >/dev/null \
	  || { python3 check_1556_low_battery_closes_sd.py --self-test ../../firmware/src/HAL/Power/PowerApi.c; exit 1; }
	@python3 check_1556_low_battery_closes_sd.py ../../firmware/src/HAL/Power/PowerApi.c

# After SYST:POW:STAT 0, a power-up takes the MCU's hold on the 3.3 V supply
# again. Runs PowerApi.c's Power_Write(), Power_Up() and Power_Down().
.PHONY: check-power-hold-retaken
check-power-hold-retaken: check_power_hold_retaken.py ../../firmware/src/HAL/Power/PowerApi.c $(RECIPES)
	@python3 check_power_hold_retaken.py --self-test ../../firmware/src/HAL/Power/PowerApi.c >/dev/null \
	  || { python3 check_power_hold_retaken.py --self-test ../../firmware/src/HAL/Power/PowerApi.c; exit 1; }
	@python3 check_power_hold_retaken.py ../../firmware/src/HAL/Power/PowerApi.c

.PHONY: check-1657-detect-wiring
# #1657: every attached-card detect poll path counts its outcome, and DRV_SPI
# records the handover before its bookkeeping moves on. The counting itself is
# driven for real by $(DETECT1657_BIN).
check-1657-detect-wiring: check_1657_detect_wiring.py $(SDSPI_DRV_SRC) \
                          ../../firmware/src/config/default/driver/sdspi/src/drv_sdspi_driver_interface.c \
                          ../../firmware/src/config/default/driver/spi/src/drv_spi.c
	@python3 check_1657_detect_wiring.py --self-test >/dev/null \
	  || { python3 check_1657_detect_wiring.py --self-test; exit 1; }
	@python3 check_1657_detect_wiring.py

.PHONY: check-1602-init-fault-wiring
# #1602: MainState's INIT case calls the failed-init escalation before it
# re-queues INIT, a successful init and wifi_manager_Deinit end the episode,
# and STATS?/STATS:CLEar carry WincInitFaultResets; CONnected? answers INITFAULT
# for the whole episode; the WINC:FAULT kind-3 injection sits where a real
# init fails. The escalation itself is driven for real by $(WIFI881_BIN), the
# APPLY cancel by $(UPDATE1580_BIN), kind 3's state by $(HIF1592_BIN).
check-1602-init-fault-wiring: check_1602_init_fault_wiring.py \
                              $(WIFI_MGR_SRC) ../../firmware/src/services/SCPI/SCPIInterface.c \
                              ../../firmware/src/services/SCPI/SCPILAN.c \
                              ../../firmware/src/config/default/driver/winc/drv/driver/nmdrv.c
	@python3 check_1602_init_fault_wiring.py --self-test >/dev/null \
	  || { python3 check_1602_init_fault_wiring.py --self-test; exit 1; }
	@python3 check_1602_init_fault_wiring.py

.PHONY: check-1481-power-set-wiring
check-1481-power-set-wiring: check_1481_power_set_wiring.py \
                             ../../firmware/src/services/SCPI/SCPIInterface.c \
                             $(POWERSET1481_HDR) $(RECIPES)
	@python3 check_1481_power_set_wiring.py --self-test >/dev/null \
	  || { python3 check_1481_power_set_wiring.py --self-test; exit 1; }
	@python3 check_1481_power_set_wiring.py

$(JSONESC_BIN): test_json_string_escape.c test_framework.h $(FW_SVC)/JSON_StringEscape.h $(RECIPES)
	$(CC) $(CFLAGS) -I$(FW_SVC) -o $(JSONESC_BIN) test_json_string_escape.c

$(LOGCHUNK1480_BIN): test_1480_log_chunk.c test_framework.h $(FW_UTIL)/LogChunk.h $(RECIPES)
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(LOGCHUNK1480_BIN) test_1480_log_chunk.c

# #910: the real settings functions and the real boot callback, run in the
# order app_SystemInit has them, against a modelled flash page. The grep pins
# the one value the model states itself: the runtime default is 4 everywhere.
BOOT910_APP      := ../../firmware/src/app_freertos.c
BOOT910_SETTINGS := ../../firmware/src/services/daqifi_settings.c
BOOT910_BOARDS   := ../../firmware/src/state/board
BOOT910_RUNTIME  := ../../firmware/src/state/runtime/CommonRuntimeDefaults.h
$(BOOTPREC910_BIN): test_910_boot_precision.c test_framework.h splice_c_funcs.py \
                    gen_910_boot_steps.py $(BOOT910_APP) $(BOOT910_SETTINGS) \
                    $(BOOT910_RUNTIME) $(wildcard $(BOOT910_BOARDS)/NQ?BoardConfig.c) $(RECIPES)
	@grep -q '^ *\.VoltagePrecision = 4,' $(BOOT910_RUNTIME) \
	  || { echo "ERROR: the runtime default precision is no longer 4; update"; \
	       echo "       InitBoardRuntimeConfig in test_910_boot_precision.c"; exit 1; }
	python3 gen_910_boot_steps.py $(BOOT910_APP) $(BOOT910_BOARDS) gen_910_boot_steps.h
	python3 splice_c_funcs.py $(BOOT910_SETTINGS) gen_910_settings.h \
	  daqifi_settings_LoadFromNvm daqifi_settings_LoadFactoryDeafult \
	  daqifi_settings_SaveToNvm daqifi_settings_Update daqifi_settings_ClearNvm
	python3 splice_c_funcs.py $(BOOT910_APP) gen_910_app.h \
	  ApplySavedVoltagePrecision BootLoadOrFactoryDefaultFn
	cat gen_910_settings.h gen_910_app.h | sed 's/^bool daqifi_settings_/static &/' > gen_910_funcs.h
	$(CC) $(CFLAGS) -o $@ test_910_boot_precision.c

$(GATE1124_BIN): test_1124_overwrite_gate.c test_framework.h \
                 $(SD_MANAGER_SRC) $(SD_MGR_HDR) $(SD_BENCH_SRC) $(RECIPES)
	@# ⭐⭐⭐ READ THIS BEFORE EDITING ANY #1124 PIN: KEY A PIN ON THE QUESTION A
	@# SITE ASKS, NOT ON THE SYMBOL IT CALLS.
	@#
	@# Earned across r28-r30, where a pin on this row fired on its OWN PR's
	@# correct fix three times. Each time the pin was RIGHT to fire and the
	@# instinct to restore the text it wanted was backwards:
	@#
	@#   r29  PIN 23d pinned `memchr(pBuff, '~', fileLen)` INSIDE the opt-in
	@#        block. The fix made that refusal unconditional, so the pin broke
	@#        -- while still reporting the defect as protected.
	@#   r29  PIN 37 pinned the part-suffix rule's TEXT. The rule turned out to
	@#        be wrong in BOTH of its copies, so the pin had been holding two
	@#        copies in agreement about a defect.
	@#   r30  PIN 23d pinned the setter's predicate by NAME. Splitting one
	@#        predicate into two (because two consumers needed opposite answers
	@#        for one input) renamed it, and the pin broke again.
	@#
	@# A symbol-keyed pin asserts "the code still says what it said", which is
	@# satisfied by a defect and broken by a correct refactor -- exactly the
	@# wrong way round. Prefer, in this order:
	@#   1. a VALUE a host test can assert (best: it survives every rename);
	@#   2. a STRUCTURAL property -- position relative to a block, one arm per
	@#      line, a count PER CONSUMER rather than a total;
	@#   3. the exact text, and only when neither of the above can express it.
	@#
	@# ⚠ THIS IS A PREFERENCE, NOT AN ABSOLUTE, and overstating it would be its
	@# own defect. Some properties have no handle but the symbol -- "this file
	@# calls SdManifest_NameIsUsable exactly once, at the OPEN_FILE guard"
	@# (ARM 1 below) is a text pin because the invariant IS about which function
	@# is called where, and there is nothing truer to key on. The test is
	@# whether a CORRECT change could break the pin: if yes, find a different
	@# key; if the only way to break it is to reintroduce the defect, text is
	@# fine.
	@#
	@# ⛔ And when a pin does fire on your fix, say so in the commit and record
	@# WHY it was keyed wrongly. Three of these were found by the fix breaking
	@# the pin, which is the cheap way to find them; the expensive way is a pin
	@# that silently stops protecting anything after a rename.
	@#
	@# ⛔ #1124 L=C PIN 1 -- the gate exists and the opt-in is what it reads.
	@#
	@# ⛔ RULING V=A: the gate reads the SESSION'S authorisation, not the staged
	@# one. The staged flag is cleared when the session arms, so a gate still
	@# reading the config would refuse the session that legitimately asked --
	@# and would let an SD:FILE from the other transport grant or revoke
	@# permission mid-rotation. This arm asserted `overwriteExisting` until r20,
	@# so it encoded the pre-ruling design; it now asserts the session copy.
	@#
	@# ⚠ AND THIS COMMENT LIVES HERE, NOT BESIDE THE ARM IT DESCRIBES. A `@#`
	@# line inside a `\`-continued recipe is NOT a comment -- make hands it to
	@# the shell as part of the command, and the apostrophe in "SESSION'S" then
	@# opens an unterminated quoted string. Twice this session. Comments go
	@# BEFORE the first line of a continued command.
	@# The model's entire premise: nothing is destroyed unless the client asked
	@# for THIS target, so if the gate stops consulting overwriteExisting the
	@# model is describing firmware that no longer exists.
	@$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null \
	   | awk '/^static bool sd_TargetSafeToOpenForWrite\(const char \*dataPath\) \{/{f=1} f{print} f&&/^\}/{exit}' \
	   > /tmp/.g1124.$$$$; \
	 test -s /tmp/.g1124.$$$$ \
	  || { echo "ERROR: sd_TargetSafeToOpenForWrite() not found in"; \
	       echo "       $(SD_MANAGER_SRC) (#1124 L=C). test_1124_overwrite_gate.c"; \
	       echo "       models THAT function; with it renamed or gone this pin"; \
	       echo "       measures nothing and must not report a pass."; \
	       rm -f /tmp/.g1124.$$$$; exit 1; }; \
	 grep -q 'overwriteAuthorizedForSession' /tmp/.g1124.$$$$ \
	  || { echo "ERROR: the #1124 gate no longer reads the SESSION's overwrite"; \
	       echo "       authorisation (ruling V=A). Reading the staged flag"; \
	       echo "       instead would refuse the session that asked -- the arm"; \
	       echo "       consumed it -- and would let a concurrent SD:FILE move"; \
	       echo "       the permission mid-rotation."; \
	       rm -f /tmp/.g1124.$$$$; exit 1; }; \
	 rm -f /tmp/.g1124.$$$$
	@# ⛔ PIN 2 -- FAIL CLOSED ON AN UNREADABLE PATH, TWICE: once for the data
	@# file and once for the manifest. r18 finding 3 was exactly the conflation
	@# of "cannot inspect" with "absent", and a two-valued existence test lands
	@# on the PERMISSIVE value when the third state appears. Counted, not merely
	@# present, because one of the two inspections having the guard tells you
	@# nothing about the other.
	@#
	@# ⛔⛔ ARM 2 ADDED AT r33, AND ARM 1 ALONE WAS A PRESENCE CHECK. Arm 1
	@# counts the guard's CONDITION. Mutant R30 -- re-anchored this round onto
	@# the LOG_E + return pair -- flipped one `return false` to `return true`:
	@# the condition stayed, the count stayed 2, and the ENTIRE SUITE passed
	@# while a stat fault was again read as an absence. The pin's own heading
	@# says FAIL CLOSED, which is a claim about the OUTCOME, so arm 2 asserts
	@# each guard actually returns false. Found because a mutant got CLEANER,
	@# not because anything was looking.
	@#
	@# ⚠ MEASURED OVER STATEMENTS, NOT OVER LINES OF THE PREPROCESSED TEXT.
	@# `cc -fpreprocessed -E` strips comments but PRESERVES THEIR LINE
	@# GEOMETRY, leaving blank lines behind, and it injects `# N "file"`
	@# markers. My first version of this arm used a 4-LINE window and fired on
	@# the UNMUTATED source, because the data-file guard carries a comment
	@# block between the condition and its return. Blank lines and line markers
	@# are dropped first, so the window counts statements and the distance
	@# means what it says.
	@$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null \
	   | awk '/^static bool sd_TargetSafeToOpenForWrite\(const char \*dataPath\) \{/{f=1} f{print} f&&/^\}/{exit}' \
	   > /tmp/.g1124b.$$$$; \
	 n=`grep -c 'SYS_FS_ERROR_NO_PATH && e != SYS_FS_ERROR_NO_FILE' /tmp/.g1124b.$$$$`; \
	 test "$$n" -eq 2 \
	  || { echo "ERROR: the #1124 gate has $$n fail-closed inspection guard(s),"; \
	       echo "       expected 2 -- one for the data file and one for the"; \
	       echo "       manifest. A stat failure that is not NO_FILE/NO_PATH is"; \
	       echo "       a FAULT, not an absence (r18 finding 3). Reading it as"; \
	       echo "       absence truncates a file that could not even be looked"; \
	       echo "       at, beside a manifest that still describes it."; \
	       rm -f /tmp/.g1124b.$$$$; exit 1; }; \
	 grep -vE '^[[:space:]]*$$|^# [0-9]+ ' /tmp/.g1124b.$$$$ > /tmp/.g1124c.$$$$; \
	 bad=0; \
	 for ln in `grep -n 'SYS_FS_ERROR_NO_PATH && e != SYS_FS_ERROR_NO_FILE' /tmp/.g1124c.$$$$ | cut -d: -f1`; do \
	   sed -n "$$ln,$$((ln+3))p" /tmp/.g1124c.$$$$ | grep -q 'return false;' || bad=$$((bad+1)); \
	 done; \
	 rm -f /tmp/.g1124c.$$$$; \
	 test "$$bad" -eq 0 \
	  || { echo "ERROR: #1124 r33 PIN 2 ARM 2: $$bad fail-closed inspection"; \
	       echo "       guard(s) do not RETURN FALSE within 4 lines."; \
	       echo "       ⛔ ARM 1 counts the guard's CONDITION and is blind to"; \
	       echo "       what the guard DOES. Mutant R30 flipped one of these"; \
	       echo "       'return false' to 'return true' -- the condition stayed,"; \
	       echo "       the count stayed 2, and the WHOLE SUITE passed while a"; \
	       echo "       stat fault was read as an absence again (r18 finding 3)."; \
	       echo "       This pin's heading says FAIL CLOSED, which is a claim"; \
	       echo "       about the OUTCOME; counting the condition only asserts"; \
	       echo "       that someone wrote an if. A presence-only guard guards"; \
	       echo "       nothing."; \
	       rm -f /tmp/.g1124b.$$$$; exit 1; }; \
	 rm -f /tmp/.g1124b.$$$$
	@# ⛔ PIN 3 -- EVERY refuse reason has a case in the text function.
	@# A reason with no case falls into its `default:` arm and reports "no
	@# refusal recorded" -- a silent WRONG answer about a refusal that did
	@# happen, and the compiler cannot warn because that default exists. The
	@# enum is the authority, so the list is DERIVED from the header rather
	@# than written out here, where it would drift the same way.
	@miss=''; \
	 for r in `sed -n '/typedef enum {/,/} SdWriteRefuseReason;/p' $(SD_MGR_HDR) \
	            | grep -oE 'SD_REFUSE_[A-Z_]+'`; do \
	   grep -q "case $$r:" $(SD_MANAGER_SRC) || miss="$$miss $$r"; \
	 done; \
	 test -z "$$miss" \
	  || { echo "ERROR: SdWriteRefuseReason value(s) with no case in"; \
	       echo "       sd_card_manager_WriteRefuseReasonText():$$miss"; \
	       echo "       They fall into its default: arm and report \"no refusal"; \
	       echo "       recorded\" -- telling a caller nothing happened while a"; \
	       echo "       refusal did. The default exists for SD_REFUSE_NONE, so"; \
	       echo "       the compiler cannot warn about the gap."; exit 1; }
	@# ⛔ PIN 4 -- the #1124 tag LEADS every refusal message. SYSTem:LOG? is the
	@# only way a client can tell this refusal from any other -200, and the
	@# logger clamps at 125 bytes by truncating the TAIL -- so a tag written
	@# anywhere but first can be the part that is lost. conv-ts matches on it.
	@bad=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null \
	       | grep -oE 'LOG_E\("[^"]*SD1124[^"]*"' | grep -vcE 'LOG_E\("\[SD1124\]'`; \
	 test "$$bad" -eq 0 \
	  || { echo "ERROR: $$bad #1124 LOG_E message(s) do not START with the"; \
	       echo "       [SD1124] tag. The logger truncates at 125 bytes from the"; \
	       echo "       TAIL, so a tag that is not first is exactly what gets"; \
	       echo "       lost on the longest paths -- and the tag is the only"; \
	       echo "       thing distinguishing this refusal from every other -200"; \
	       echo "       in SYSTem:LOG?."; exit 1; }
	@# ⛔ PIN 5 -- the opt-in DEFAULTS TO WITHDRAWN on every SD:FILE. If the
	@# parameter stops defaulting to 0, an authorisation granted for one target
	@# silently carries onto the next name the client sets -- and the whole
	@# reason it rides SD:FILE rather than being a standing mode is that it is
	@# bound to the name it authorises.
	@$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null \
	   | tr '\n' ' ' | tr -s ' ' \
	   | grep -q 'int overwriteParam = 0;' \
	  || { echo "ERROR: SD:FILE's overwrite parameter no longer defaults to 0"; \
	       echo "       (#1124 L=C). A one-argument client would then inherit"; \
	       echo "       whatever the last caller asked for, and a bare SD:FILE"; \
	       echo "       would carry a previous authorisation onto a new target."; \
	       exit 1; }
	@# ⛔ PIN 6 -- A REFUSAL MUST DISARM THE SESSION, and this is a WEDGE guard,
	@# not a tidiness one. sd_card_manager_IsBusyLocked() tests
	@# `mode != MODE_NONE` BEFORE any state, so a refusal that leaves mode ==
	@# WRITE keeps IsBusy() true for ever: the generic failed-open arm unmounts,
	@# re-INITs with the session still armed, re-enters OPEN_FILE and refuses
	@# again. Every SD command is then rejected -- INCLUDING the SD:DELete that
	@# would remove the file and the SD:FILE that would grant the opt-in. The
	@# refusal would wedge the card against its own remedy.
	@# Scoped to the refusal branch itself, because `mode = MODE_NONE` appears
	@# at ten other sites in this file and a file-wide grep could not tell them
	@# apart.
	@# #1366: the refusal branch is also entered when the default-name walk
	@# refused (`if (defaultNameRefused || !sd_TargetSafe...`), so the start
	@# anchor accepts the check as an `||` operand as well as the first one.
	@# Only `||` is accepted: an extra `||` operand can only ADD refusals,
	@# while an `&&` one could skip the check, and that form still fails here.
	@awk '/(if \(|\|\| )!sd_TargetSafeToOpenForWrite\(gSDCardData.filePath\)\)/{f=1} f{print} f&&/\} else \{/{exit}' \
	     $(SD_MANAGER_SRC) > /tmp/.g1124c.$$$$; \
	 test -s /tmp/.g1124c.$$$$ \
	  || { echo "ERROR: could not extract the #1124 refusal branch from"; \
	       echo "       $(SD_MANAGER_SRC) -- this pin measures nothing."; \
	       rm -f /tmp/.g1124c.$$$$; exit 1; }; \
	 grep -q 'mode = SD_CARD_MANAGER_MODE_NONE' /tmp/.g1124c.$$$$ \
	  || { echo "ERROR: the #1124 refusal no longer disarms the session"; \
	       echo "       (mode -> MODE_NONE). IsBusyLocked() tests mode BEFORE"; \
	       echo "       any state, so the card stays BUSY for ever and every SD"; \
	       echo "       command is refused -- including the SD:DELete and the"; \
	       echo "       SD:FILE opt-in that are the only ways out. A refusal"; \
	       echo "       that wedges the card against its own remedy is worse"; \
	       echo "       than the truncation it prevents."; \
	       rm -f /tmp/.g1124c.$$$$; exit 1; }; \
	 rm -f /tmp/.g1124c.$$$$
	@# #1366 (#1373 audit r1): the default-name walk's refusal reason is
	@# written INSIDE this refusal branch, not at the walk. sd_EnterBucket()
	@# resets writeRefuseReason to NONE on success and runs between the two, so
	@# a reason written at the walk reads back as "no refusal recorded".
	@awk '/(if \(|\|\| )!sd_TargetSafeToOpenForWrite\(gSDCardData.filePath\)\)/{f=1} f{print} f&&/\} else \{/{exit}' \
	     $(SD_MANAGER_SRC) > /tmp/.g1366r.$$$$; \
	 test -s /tmp/.g1366r.$$$$ \
	  || { echo "ERROR: could not extract the refusal branch -- the #1366 pin"; \
	       echo "       measures nothing."; rm -f /tmp/.g1366r.$$$$; exit 1; }; \
	 grep -q 'writeRefuseReason = defaultNameRefuseReason;' /tmp/.g1366r.$$$$ \
	  || { echo "ERROR: the #1366 default-name refusal reason is no longer written"; \
	       echo "       inside the refusal branch. Written earlier, sd_EnterBucket()"; \
	       echo "       resets it to NONE and the named reason is lost."; \
	       rm -f /tmp/.g1366r.$$$$; exit 1; }; \
	 rm -f /tmp/.g1366r.$$$$
	@# ⛔ PIN 7 -- r19 finding 1: ONE derivation for the gate AND creation.
	@# The gate stripped a subdirectory while sd_OpenSessionManifest did not, so
	@# SD:FILE "sub/exp.csv" made the gate ask about <dir>/exp.csv.mfst -- a
	@# different capture's sidecar. r19's body claimed one resolved path was
	@# used for both; it was not, so this pin asserts the structure instead of
	@# the intention. Both callers must go through sd_SessionManifestPath, and
	@# NEITHER may build a manifest name itself.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null`; \
	 n=`printf '%s' "$$pp" | grep -c 'sd_SessionManifestPath('`; \
	 test "$$n" -ge 3 \
	  || { echo "ERROR: sd_SessionManifestPath() is referenced $$n time(s),"; \
	       echo "       expected >= 3 (the definition, the gate, and"; \
	       echo "       sd_OpenSessionManifest). Fewer means a caller has gone"; \
	       echo "       back to building the manifest name itself, which is"; \
	       echo "       r18/r19 finding 1: the gate and the creation path"; \
	       echo "       disagreeing about which sidecar is in question."; exit 1; }
	@# ⛔ PIN 8 -- r19 finding 2: an opt-in on a part of a RECORDED SET is
	@# refused, UNCONDITIONALLY. SD:FILE "exp-1.csv",1 truncates a part that a
	@# previous session recorded in exp.csv.mfst, and that manifest is not at
	@# this target's manifest name, so nothing else in the gate sees it. The
	@# client authorised overwriting exp-1.csv; they did not authorise
	@# invalidating a base they may never have named.
	@#
	@# ⚠ THE INVARIANT IS THE CONDITION, NOT THE POSITION. My first version of
	@# this pin asserted the check appeared BEFORE the opt-in was honoured, and
	@# it fired on correct code: the check sits after the existence branch and
	@# refuses anyway, because its condition carries no opt-in term at all.
	@# Order is irrelevant to an unconditional refusal; what would break it is a
	@# conjunction. So this pins the exact condition -- the predicate alone --
	@# on the flattened text, so a reflow is not an input.
	@# ⛔ r21: the predicate now returns sd_InspectResult, so the call and the
	@# refusal are two statements and BOTH are pinned. The call must pass only
	@# the configured name (no opt-in term), and the refusal must test
	@# `!= SD_INSPECT_CLEAR`.
	@#
	@# ⚠ `!= SD_INSPECT_CLEAR` IS THE LOAD-BEARING SPELLING, not a style
	@# choice. `== SD_INSPECT_HAZARD` reads identically at a glance and
	@# reinstates the exact r20 fail-open r21 removed: a FAULT on the owning
	@# manifest would stop being a refusal and, with the opt-in, authorise the
	@# truncation. So the permissive spelling is named here and rejected.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"sd_NameIsRotationPartOfExistingManifest(gpSDCardSettings->file);"*) ;; \
	   *) echo "ERROR: the #1124 gate does not consult the recorded-part"; \
	      echo "       predicate on the configured name alone (r19 finding 2)."; \
	      echo "       Either the call is gone or it gained an argument."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"if (partOfOther != SD_INSPECT_CLEAR) {"*) ;; \
	   *) echo "ERROR: the #1124 gate does not refuse a recorded set's part on"; \
	      echo "       the predicate ALONE (r19 finding 2). Either the check is"; \
	      echo "       gone, or its condition gained a term -- most likely an"; \
	      echo "       opt-in conjunction, which is exactly what must NOT gate"; \
	      echo "       it: the opt-in cannot authorise invalidating a manifest"; \
	      echo "       whose base the client never named."; \
	      echo "       NOTE: '== SD_INSPECT_HAZARD' also fails here, and must:"; \
	      echo "       it would drop the FAULT arm and restore r20's fail-open."; \
	      exit 1;; \
	 esac
	@# ⛔ PIN 9 -- r19 finding 4 / RULING V=A: an SD:DIR change WITHDRAWS the
	@# authorisation, in the same critical section as the directory write. The
	@# authorisation is bound to the RESOLVED target; without this, a grant
	@# under one directory silently followed SD:DIR onto another directory's
	@# file. Checked on the flattened text so where the statement wraps is not
	@# an input.
	@$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' ' \
	   | grep -q 'overwriteExisting = false; } taskEXIT_CRITICAL' \
	  || { echo "ERROR: SD:DIR does not withdraw the overwrite authorisation in"; \
	       echo "       the same critical section as the directory write"; \
	       echo "       (#1124 r19 finding 4). A grant made under one directory"; \
	       echo "       would follow an SD:DIR onto a file the client never"; \
	       echo "       named, and a reader could observe the new directory"; \
	       echo "       still carrying the old authorisation."; exit 1; }
	@# ⛔ PIN 10 -- RULING V=A: the authorisation is CONSUMED at the arm, as one
	@# atomic transition. Two steps would be the #1182 read-modify-write race.
	@# Both halves are asserted -- the session copy taken AND the staged flag
	@# cleared -- because one without the other is either an authorisation that
	@# never expires or one that never applies.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"const bool granted = pSettings->overwriteExisting; gSDCardData.overwriteAuthorizedForSession = granted; pSettings->overwriteExisting = false;"*) ;; \
	   *) echo "ERROR: the #1124 overwrite authorisation is not consumed as one"; \
	      echo "       atomic transition at the arm (ruling V=A). The session"; \
	      echo "       copy must be taken and the staged flag cleared together;"; \
	      echo "       split, a concurrent SD:FILE is lost between them, or an"; \
	      echo "       authorisation the task already took is re-granted."; \
	      exit 1;; \
	 esac
	@# ⛔ PIN 11 -- r21 ITEM 1: THE GRANT AND ITS SUBJECT ARE PUBLISHED
	@# TOGETHER. A grant visible before the path it was granted for is an
	@# interval in which the authorisation reads as applying to the PREVIOUS
	@# session's target. Both halves are pinned: the conditional write of the
	@# subject, and the fact that the block's TAIL is still inside the critical
	@# section (so nothing in it was moved out from under the lock).
	@#
	@# The else-arm matters as much as the if-arm: a grant whose subject could
	@# not be formed must leave the subject EMPTY, which the compare at the open
	@# treats as a mismatch. Dropping the else would leave a stale path there
	@# and silently authorise it.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"if (granted && armManifestOk) { memcpy(gSDCardData.overwriteAuthorizedManifest, armManifest, sizeof(armManifest)); } else { gSDCardData.overwriteAuthorizedManifest[0] = '\\0'; }"*) ;; \
	   *) echo "ERROR: #1124 r21 item 1: the overwrite grant no longer records"; \
	      echo "       the resolved path it was granted FOR, or stopped clearing"; \
	      echo "       that path when it could not be formed. A grant with no"; \
	      echo "       subject, or a stale one, authorises a file the client"; \
	      echo "       never named."; \
	      exit 1;; \
	 esac
	@# ⛔⛔ STRUCTURAL, NOT A SEQUENCE KEY -- and mutant R38 is why.
	@# ⚠ NOTE THE LINE ABOVE ENDS `esac` WITH NO BACKSLASH. It used to carry
	@# one, joining this arm to the next, and these `@#` lines were then INSIDE
	@# that continuation -- where `@#` is not a comment at all: make hands it
	@# straight to the shell, which reported `@#: not found`. A comment block
	@# may only begin where a recipe line has actually ended.
	@#
	@# This arm first read: does the flattened text contain
	@#   "foreignScanPending = true; foreignManifestsPresent = false; }
	@#    taskEXIT_CRITICAL();"
	@# R38 moved the scan flag OUT of the critical section by closing the
	@# block early and reopening it, and that key STILL MATCHED -- the moved
	@# statement took its neighbours with it, so the sequence existed verbatim
	@# while a taskEXIT_CRITICAL() now sat BEFORE it. A key asserting that a
	@# sequence EXISTS cannot see something inserted EARLIER; the mutant came
	@# back <<NO ERROR>>, i.e. the pin was present and not effective.
	@#
	@# (#1367 removed the scan flag; the grant and its subject remain.)
	@#
	@# So the invariant is expressed as what it actually is: these writes
	@# must fall inside the FIRST critical section after the arm. The slice runs
	@# from the arm-kind branch to the first taskEXIT_CRITICAL(), and every
	@# write must be in it. An early unlock truncates the slice and the writes
	@# fall outside it, whatever order they are left in.
	@#
	@# Line markers are stripped: `-fpreprocessed -E` emits `# N "file"` where
	@# it removed comments, and those carry line numbers, so any multi-statement
	@# key spanning one would be brittle to edits elsewhere in the file.
	@$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | grep -v '^#' \
	   | awk '/if \(arm == SD_WRITE_ARM_STREAMING\) \{/{f=1} f{print} \
	          f&&/taskEXIT_CRITICAL\(\);/{exit}' > /tmp/.sd1124_cs.$$$$; \
	 ok=1; \
	 test -s /tmp/.sd1124_cs.$$$$ || ok=0; \
	 for w in 'gSDCardData.overwriteAuthorizedForSession = granted;' \
	          'gSDCardData.overwriteAuthorizedManifest'; do \
	   grep -qF -- "$$w" /tmp/.sd1124_cs.$$$$ || ok=0; \
	 done; \
	 rm -f /tmp/.sd1124_cs.$$$$; \
	 test "$$ok" -eq 1 \
	  || { echo "ERROR: #1124 r21: the grant and its subject are"; \
	       echo "       no longer all inside the FIRST critical section after the"; \
	       echo "       arm, so they are not one atomic transition. A reader can"; \
	       echo "       then observe a grant whose subject is still the previous"; \
	       echo "       session's. An empty slice means the arm-kind branch was"; \
	       echo "       renamed and this pin measured nothing."; \
	       exit 1; }
	@# ⛔ PIN 12 -- r21 ITEM 1: THE OPEN REFUSES ON A SUBJECT MISMATCH, and it
	@# compares the way the FILESYSTEM does. A plain strcmp here would let a
	@# config differing only in case read as a different path and refuse a
	@# legitimate session -- and, worse, is the same mistake #924 fixed in the
	@# self-collision guard. The empty-subject term is pinned too: without it
	@# an unformed subject compares equal to nothing and falls through.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"gSDCardData.overwriteAuthorizedManifest[0] == '\\0' || !SdManifest_PathsEqualCaseInsensitive( authNow, gSDCardData.overwriteAuthorizedManifest)"*) ;; \
	   *) echo "ERROR: #1124 r21 item 1: the open no longer refuses when the"; \
	      echo "       grant names a different resolved path, or stopped using"; \
	      echo "       the case-insensitive comparator, or dropped the"; \
	      echo "       empty-subject term. All three let a grant apply to a file"; \
	      echo "       it was not given for."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"SD_REFUSE_AUTH_PATH_CHANGED"*) ;; \
	   *) echo "ERROR: #1124 r21: the subject-mismatch refusal reason is gone."; \
	      exit 1;; \
	 esac
	@# ⛔⛔ PIN 15 -- r21 CONSTRAINT (c): SINGLE-SESSION EXCLUSIVITY. Written
	@# for the foreign scan's once-per-session prefilter (removed by #1367);
	@# kept because the overwrite grant's path binding cites it as its first
	@# line of defence (sd_TargetSafeToOpenForWrite).
	@#
	@# The prefilter is paid once and latched, which is only sound if no FOREIGN
	@# manifest can appear mid-session. Nothing creates a manifest except a
	@# session, and no second session can start while this one holds the
	@# manager -- that is #829's claim protocol: TryClaim consults BOTH the SCPI
	@# claim flag AND the busy predicate, inside ONE critical section, and the
	@# busy predicate tests `mode != MODE_NONE`.
	@#
	@# All three terms are pinned. Any one of them weakening turns the latched
	@# answer into a stale one, and the failure is silent: the session simply
	@# stops noticing a manifest that appeared after its scan.
	@# (fw#1361 clears its USB-abandon latch in the same block: a new claim
	@# means nothing is running, and it adds no path that skips either term.)
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"taskENTER_CRITICAL(); got = !gSdScpiClaim && !gSdOpTicketPending && !sd_card_manager_IsBusyLocked(); if (got) { gSdScpiClaim = true; gUsbReplyAbandoned = false; } taskEXIT_CRITICAL();"*) ;; \
	   *) echo "ERROR: #1124 r21 PIN 15: sd_card_manager_TryClaim no longer"; \
	      echo "       decides the claim from BOTH the claim flag and the busy"; \
	      echo "       predicate inside one critical section (#829), with"; \
	      echo "       #1479's unpublished-ticket term between them."; \
	      echo "       Single-session exclusivity is what stops a concurrent"; \
	      echo "       SD:FILE/SD:DIR moving a running session's name, and the"; \
	      echo "       overwrite grant's path binding relies on it."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"if (gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_NONE) { return true; }"*) ;; \
	   *) echo "ERROR: #1124 r21 PIN 15: sd_card_manager_IsBusyLocked no longer"; \
	      echo "       reports busy on an active mode, so a second session could"; \
	      echo "       arm while one is running."; \
	      exit 1;; \
	 esac
	@# ⛔ PIN 16 -- r21: THE AUTHORISATION IS ON THE #409 RETAINED-RAM SCRUB
	@# LIST. gSDCardData does not get its compile-time zero across an MCLR or an
	@# IPE flash (the #924 paragraph in sd_card_manager_Init says so), so the
	@# flag that decides whether an existing file is DESTROYED can come up set
	@# with no client having asked. Both fields are pinned together: the
	@# grant and its subject. (#1367 removed the two scan flags.)
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"gSDCardData.overwriteAuthorizedForSession = false; gSDCardData.overwriteAuthorizedManifest[0] = '\\0';"*) ;; \
	   *) echo "ERROR: #1124 r21 PIN 16: the overwrite authorisation and its"; \
	      echo "       its subject are no longer scrubbed in sd_card_manager_Init."; \
	      echo "       They live in gSDCardData, which that function's own #924"; \
	      echo "       comment says does NOT keep its compile-time zero across"; \
	      echo "       an MCLR or a flash -- so a device could boot already"; \
	      echo "       authorised to overwrite."; \
	      exit 1;; \
	 esac
	@# ⛔⛔ PIN 17 -- THE REFUSAL-REASON TOKEN CONTRACT.
	@#
	@# A client discriminates one #1124 refusal from another through
	@# SYSTem:LOG?, so the log line IS the contract. r21 grew this surface from 4
	@# sites to 24, and conv-ts found it had stopped discriminating:
	@#   - "refuse, recorded part" carried a COMMA on the second token, so an
	@#     exact token match for `refuse` MISSED it -- i.e. failed open;
	@#   - `refuse` was shared by three different reasons, and `recorded` by two
	@#     with OPPOSITE causes ("recorded elsewhere" = a foreign manifest,
	@#     "refuse, recorded part" = our own target).
	@#
	@# So the second whitespace token now NAMES THE REASON, is punctuation-free,
	@# and comes from a closed set. `note` is in the set deliberately and means
	@# THIS LINE IS NOT A REFUSAL -- without it a lock-slot diagnostic reads as
	@# one, which is the same fail-open in the other direction.
	@#
	@# Token -> reason: exists=TARGET_EXISTS, unreadable=TARGET_UNREADABLE,
	@# notours/ourpart=MANIFEST_NOT_OURS, authpath=AUTH_PATH_CHANGED,
	@# unparsable=the #1368 inspector's unseen first line (a FAULT),
	@# notafile=NAME_NOT_A_FILE, note=not a refusal. (foreign=FOREIGN_RECORD
	@# left with the foreign-manifest scan, #1367.)
	@# r21 audit: BOTH files are scanned now. The audit's scope fixes put
	@# [SD1124] lines in SCPIStorageSD.c, and a contract that covers only one
	@# of the two files a client can see lines from is not a contract.
	@# ⚠ BRACES, not just `;`. Written as `a; b | grep`, only b feeds the
	@# pipeline and a's whole preprocessed output lands in the variable -- the
	@# pin then reports garbage tokens like `&targetFsError);`. It FAILED
	@# rather than passing, which is the only reason that was cheap to find.
	@SD1124_ALL=`echo "$(SD1124_TOK_NOTE) $(SD1124_TOK_FAULT) $(SD1124_TOK_POLICY)" | tr ' ' '|'`; \
	 toks=`{ $(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null; \
	         $(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null; } \
	   | grep -oE 'LOG_E\("\[SD1124\] [^ "]+' \
	   | sed 's/.*\[SD1124\] //'`; \
	 n=`printf '%s\n' "$$toks" | grep -c .`; \
	 if [ "$$n" -lt 20 ]; then \
	   echo "ERROR: #1124 r21 PIN 17 found only $$n [SD1124] LOG_E sites."; \
	   echo "       It expects at least 20. Either the surface shrank a lot or"; \
	   echo "       the extraction broke -- and an extraction that matches"; \
	   echo "       nothing would pass the token check below vacuously."; \
	   exit 1; \
	 fi; \
	 bad=`printf '%s\n' "$$toks" | grep -vxE "$$SD1124_ALL" | sort -u`; \
	 if [ -n "$$bad" ]; then \
	   echo "ERROR: #1124 r21 PIN 17: these [SD1124] messages do not begin with"; \
	   echo "       a reason token from the closed set, or carry punctuation on"; \
	   echo "       it. A client reading SYSTem:LOG? then cannot tell which"; \
	   echo "       refusal it got -- and a token with a trailing comma fails an"; \
	   echo "       exact match, i.e. fails OPEN:"; \
	   printf '         %s\n' $$bad; \
	   echo "       NOT-A-REFUSAL: $(SD1124_TOK_NOTE)"; \
	   echo "       FAULT:         $(SD1124_TOK_FAULT)"; \
	   echo "       POLICY:        $(SD1124_TOK_POLICY)"; \
	   exit 1; \
	 fi; \
	 for a in $(SD1124_TOK_NOTE) $(SD1124_TOK_FAULT) $(SD1124_TOK_POLICY); do \
	   hits=0; \
	   for b in $(SD1124_TOK_NOTE) $(SD1124_TOK_FAULT) $(SD1124_TOK_POLICY); do \
	     [ "$$a" = "$$b" ] && hits=$$((hits+1)); \
	   done; \
	   if [ "$$hits" -ne 1 ]; then \
	     echo "ERROR: #1124 PIN 17 PARTITION: token '$$a' appears in $$hits of the"; \
	     echo "       three classes, not exactly 1. NOT-A-REFUSAL, FAULT and"; \
	     echo "       POLICY must be DISJOINT, or a client cannot decide what a"; \
	     echo "       line MEANS from its token -- which is the contract."; \
	     exit 1; \
	   fi; \
	 done; \
	 for cls in "$(SD1124_TOK_NOTE)" "$(SD1124_TOK_FAULT)" "$(SD1124_TOK_POLICY)"; do \
	   if [ -z "$$cls" ]; then \
	     echo "ERROR: #1124 PIN 17 PARTITION: a class is EMPTY, which makes the"; \
	     echo "       disjointness check above vacuous for it."; \
	     exit 1; \
	   fi; \
	 done; \
	 for tok in $$toks; do \
	   hits=0; \
	   for a in $(SD1124_TOK_NOTE) $(SD1124_TOK_FAULT) $(SD1124_TOK_POLICY); do \
	     [ "$$tok" = "$$a" ] && hits=$$((hits+1)); \
	   done; \
	   if [ "$$hits" -ne 1 ]; then \
	     echo "ERROR: #1124 PIN 17 PARTITION: the site token '$$tok' falls in"; \
	     echo "       $$hits classes, not exactly 1. Every [SD1124] line must be"; \
	     echo "       classifiable as informational, a FAULT, or a POLICY"; \
	     echo "       refusal -- a client keys its handling on exactly that."; \
	     exit 1; \
	   fi; \
	 done
	@# ⛔⛔ PIN 23 -- r21 AUDIT HIGH (:2874 / :2905): THE OPT-IN'S SCOPE IS
	@# NARROWED SO THE SCAN STAYS SOUND.
	@#
	@# The foreign-record scan reads the CONFIGURED directory only, and that is
	@# the complete set of relevant places just while two conditions hold:
	@#   - the configured NAME carries no '/', because `sub/exp.csv` puts our
	@#     manifest in <dir>/sub, which the scan never reads;
	@#   - no component of the configured DIR is a rotation bucket, because with
	@#     SD:DIR = D/P001 the manifest owning those records lives in D.
	@# Both are refused for the OPT-IN only, which is the agreed fix direction:
	@# NARROW the grant rather than widen the scan. Ordinary refuse-by-default
	@# logging in such a layout is untouched.
	@#
	@# ⚠ The audit measured `"sub/exp.csv",1` as ACCEPTED, i.e. this whitelist
	@# had never landed despite being described. Pinned now so the description
	@# and the code cannot part company again.
	@pp=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"if (memchr(pBuff, '/', fileLen) != NULL) {"*) ;; \
	   *) echo "ERROR: #1124 r21 PIN 23a: the opt-in accepts a SEPARATOR in the name."; \
	      echo "       SD:FILE no longer refuses the overwrite opt-in for a"; \
	      echo "       name containing '/'. The manifest for"; \
	      echo "       sub/exp.csv lives in <dir>/sub, which the foreign-record"; \
	      echo "       scan does not read, so the one check protecting it is"; \
	      echo "       blind (audit :2905)."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"if (fileLen == 0) {"*) ;; \
	   *) echo "ERROR: #1124 r22 PIN 23c: the opt-in accepts an EMPTY operand."; \
	      echo "       \`SD:FILE \"\",1\` then hands the grant to whatever name"; \
	      echo "       was already staged -- including one the '/' or '~' rules"; \
	      echo "       had just refused on its own command (audit :1129). A"; \
	      echo "       grant that names nothing cannot be checked against"; \
	      echo "       anything, and an unexaminable grant is not permission."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"if (SD_DirHasNonCanonicalForm(pSDCardRuntimeConfig->directory)) {"*) ;; \
	   *) echo "ERROR: #1124 r22 PIN 23e: the opt-in accepts a NON-CANONICAL"; \
	      echo "       directory form. '//', a '.' or '..' component, or a"; \
	      echo "       trailing '/' are spellings where the TEXT and the PATH"; \
	      echo "       diverge, and the record comparison is textual"; \
	      echo "       (audit :2862). Refuse the form; do not model the"; \
	      echo "       equivalence."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"if (SD_DirHasBucketComponent(pSDCardRuntimeConfig->directory)) {"*) ;; \
	   *) echo "ERROR: #1124 r21 PIN 23b: the opt-in accepts a BUCKET directory."; \
	      echo "       SD:FILE no longer refuses the overwrite opt-in while the"; \
	      echo "       configured directory is a rotation bucket. The manifest"; \
	      echo "       owning records in D/P001 lives in D,"; \
	      echo "       which the scan does not read (audit :2874)."; \
	      exit 1;; \
	 esac
	@# ⛔⛔⛔ PIN 23d, REPLACED AT r28: THE '~' REFUSAL IS NOT PART OF THE OPT-IN
	@# ANY MORE, AND PINNING IT THERE WAS PINNING THE DEFECT.
	@#
	@# r22 added `memchr(pBuff, '~', fileLen)` inside `if (overwriteAsked)` and
	@# this pin asserted that exact text in that exact place. r28's audit found
	@# the SCOPE wrong on both legs (main SCPIStorageSD.c:1119, blind
	@# SdManifest.h:501): an alias needs no grant to do damage, because a
	@# session rotates without one, and a session configured by alias WRITES
	@# alias-spelled records that outlive it. The refusal therefore moved to the
	@# configuration -- both setters, unconditionally, plus at use -- and the old
	@# pin would have FAILED THE FIX while reporting the defect as protected.
	@# That is the "a test can require the defect" shape, caught here by the fix
	@# breaking the pin; it is recorded rather than quietly edited.
	@#
	@# BY POSITION, not merely by presence: "the call exists somewhere in the
	@# file" cannot see that it has drifted back inside the grant block. The
	@# file-setter arm must sit AFTER the last opt-in-only check
	@# (SD_DirHasBucketComponent), which is the end of that block.
	@#
	@# Each arm by its OWN exact form -- fileLen for the name, pathLen for the
	@# directory -- because a by-name count cannot tell WHICH arm complies.
	@# ⚠ ONE ERROR LINE PER ARM. first_error() in pin1124_mutate.sh reads only
	@# the FIRST '^ERROR' line, so a single shared opening line makes three
	@# different mutants (R60, R78, R79) indistinguishable -- each would "come
	@# from this pin" while proving nothing about WHICH refusal was removed.
	@# That is the same by-name-vs-by-arm failure the pins themselves guard
	@# against, one level up, and it was found by those mutants.
	@pp=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null`; \
	 nalias=`printf '%s\n' "$$pp" | grep -c 'SdManifest_PathHasAliasRiskLen('`; \
	 lgrant=`printf '%s\n' "$$pp" | grep -n 'SD_DirHasBucketComponent(' | head -1 | cut -d: -f1`; \
	 lfile=`printf '%s\n' "$$pp" | grep -n 'SdManifest_PathHasAliasRiskLen(pBuff, fileLen)' | head -1 | cut -d: -f1`; \
	 ldir=`printf '%s\n' "$$pp" | grep -n 'SdManifest_PathHasAliasRiskLen(pBuff, pathLen)' | head -1 | cut -d: -f1`; \
	 lmfst=`printf '%s\n' "$$pp" | grep -n 'SdManifest_NameReservedForManifestsLen(pBuff, fileLen)' | head -1 | cut -d: -f1`; \
	 nold=`printf '%s\n' "$$pp" | grep -c "memchr(pBuff, '~', fileLen)"`; \
	 if [ -z "$$ldir" ]; then \
	   echo "ERROR: #1124 r28 PIN 23d: the DIRECTORY setter no longer refuses '~'."; \
	   echo "       SCPI_StorageSDDirectorySet must refuse it UNCONDITIONALLY."; \
	   echo "       r28 main :1119's repro names the alias AS THE DIRECTORY, with"; \
	   echo "       no opt-in in sight, and every manifest path is built from the"; \
	   echo "       configured directory text -- so this is also what makes the"; \
	   echo "       claim 'a device-written manifest cannot contain an alias'"; \
	   echo "       true by construction instead of by assumption (blind :501)."; \
	   exit 1; \
	 fi; \
	 if [ -z "$$lfile" ]; then \
	   echo "ERROR: #1124 r28 PIN 23d: the FILE setter no longer refuses '~' in the name."; \
	   echo "       An 8.3 alias names the same file as a long name while"; \
	   echo "       comparing textually unequal to it, and all record matching"; \
	   echo "       here is textual. Needed on the ORDINARY path, not just the"; \
	   echo "       grant: a session rotates without an opt-in."; \
	   exit 1; \
	 fi; \
	 if [ -z "$$lmfst" ]; then \
	   echo "ERROR: #1124 r28 PIN 23d: the FILE setter no longer refuses a name"; \
	   echo "       ending in the manifest extension."; \
	   echo "       The manifest name is '<file>' + SD_MANIFEST_EXT, so a DATA"; \
	   echo "       file 'exp.csv.mfst' is the manifest name of a session"; \
	   echo "       configured 'exp.csv' (r28 :3894). It also keeps the scan's"; \
	   echo "       name test and its first-line content test in agreement,"; \
	   echo "       which holds only while no data file bears the extension."; \
	   exit 1; \
	 fi; \
	 if [ "$$nalias" -ne 2 ]; then \
	   echo "ERROR: #1124 r28 PIN 23d: expected exactly 2 alias-risk call sites"; \
	   echo "       in $(SD_BENCH_SRC), found $$nalias -- one per setter."; \
	   exit 1; \
	 fi; \
	 if [ "$$nold" -ne 0 ]; then \
	   echo "ERROR: #1124 r28 PIN 23d: the superseded r22 memchr('~') form is"; \
	   echo "       back ($$nold site(s)) alongside the general refusal. A second"; \
	   echo "       copy makes the unconditional rule look conditional again."; \
	   exit 1; \
	 fi; \
	 ndir=`printf '%s\n' "$$pp" | grep -c 'SdManifest_PathHasNonAsciiLen(pBuff, pathLen)'`; \
	 nfile=`printf '%s\n' "$$pp" | grep -c 'SdManifest_PathHasNonAsciiLen(pBuff, fileLen)'`; \
	 if [ "$$nfile" -ne 1 ]; then \
	   echo "ERROR: #1124 AT PIN 23e: the FILE setter no longer refuses a"; \
	   echo "       non-ASCII NAME unconditionally (found $$nfile, expected 1)."; \
	   echo "       r25 scoped the ASCII rule to the overwrite opt-in; r30's"; \
	   echo "       blind leg showed that closes nothing -- an UNGRANTED session"; \
	   echo "       CREATES the non-ASCII file and FatFs stores a PURE-ASCII 8.3"; \
	   echo "       alias for it (ExCvt[0x02] is 'E' in the TBL_CT437 we ship,"; \
	   echo "       with no ~N tail), which a later ASCII-named session resolves"; \
	   echo "       to. Creation is what manufactures the alias."; \
	   exit 1; \
	 fi; \
	 if [ "$$ndir" -ne 1 ]; then \
	   echo "ERROR: #1124 AT PIN 23e: the DIRECTORY setter no longer refuses a"; \
	   echo "       non-ASCII path unconditionally (found $$ndir, expected 1)."; \
	   echo "       Both must be UNCONDITIONAL. r25 scoped the ASCII rule to the"; \
	   echo "       overwrite opt-in; r30's blind leg showed that closes nothing,"; \
	   echo "       because an UNGRANTED session CREATES the non-ASCII file and"; \
	   echo "       FatFs stores a PURE-ASCII 8.3 alias for it -- ExCvt[0x02] is"; \
	   echo "       'E' in the TBL_CT437 we ship, with no ~N tail -- which a"; \
	   echo "       later ASCII-named session resolves to. Creation is what"; \
	   echo "       manufactures the alias, so the grant is the wrong scope."; \
	   exit 1; \
	 fi; \
	 if [ -z "$$lgrant" ]; then \
	   echo "ERROR: #1124 r28 PIN 23d: cannot locate the end of the opt-in block"; \
	   echo "       (SD_DirHasBucketComponent), so the POSITION arm below cannot"; \
	   echo "       be evaluated. A pin that cannot evaluate its invariant fails."; \
	   exit 1; \
	 fi; \
	 if [ "$$lfile" -lt "$$lgrant" ] || [ "$$lmfst" -lt "$$lgrant" ]; then \
	   echo "ERROR: #1124 r28 PIN 23d: a refusal has drifted back INSIDE the"; \
	   echo "       overwrite opt-in block (name at $$lfile, .mfst at $$lmfst,"; \
	   echo "       block ends $$lgrant)."; \
	   echo "       Scoping these to the grant WAS the r28 defect: it protected"; \
	   echo "       only the destructive route while ordinary refuse-by-default"; \
	   echo "       logging both accepted an alias-spelled target and WROTE"; \
	   echo "       records spelled that way."; \
	   exit 1; \
	 fi
	@# ⛔⛔ PIN 23f -- r28: AND THE SAME TWO REFUSALS AT USE, WHICH IS THE HALF
	@# A SETTER-ONLY FIX MISSES. An NVM restore populates the settings struct
	@# directly and never reaches a setter -- the route-around that
	@# SD_ValidatePathParam's own header names as having sunk a setter-only fix
	@# for the directory half.
	@#
	@# ⚠ THE WRITE-ONLY GUARD IS PINNED TOO, because getting it wrong is a
	@# worse regression than the hazard: the same OPEN_FILE guard serves SD:GET,
	@# SD:CRC and SD:DELete through opFile, so an unguarded refusal would make a
	@# manifest unreadable and an in-the-way file undeletable.
	@#
	@# ⛔⛔ AND EACH ARM BY ITS EXACT FORM, NOT BY A COUNT OF CALL SITES. Found
	@# by mutant R81: prefixing the directory arm with `false &&` disables the
	@# refusal while LEAVING THE CALL TEXT PRESENT, so a count stays at 2 and a
	@# count-keyed pin passes with half the refusal gone. Matched on the
	@# whitespace-FLATTENED text, because the source wraps these lines at 80
	@# columns and `-E` preserves that geometry.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null \
	     | grep -v '^#' | tr '\n' ' ' | tr -s ' '`; \
	 lp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null`; \
	 lmode=`printf '%s\n' "$$lp" | grep -n 'if (!usesOperandName)' | head -1 | cut -d: -f1`; \
	 lrisk=`printf '%s\n' "$$lp" | grep -n 'SdManifest_PathHasAliasRisk(' | head -1 | cut -d: -f1`; \
	 case "$$pp" in \
	   *"const bool nonAsciiName = SdManifest_PathHasNonAscii(nameOperand);"*) ;; \
	   *) echo "ERROR: #1124 AT PIN 23h: the at-use non-ASCII NAME arm is gone or"; \
	      echo "       altered. A setter-only refusal is not a refusal: an NVM"; \
	      echo "       restore populates the settings struct directly and reaches"; \
	      echo "       no setter."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"const bool nonAsciiDir = SdManifest_PathHasNonAscii(gpSDCardSettings->directory);"*) ;; \
	   *) echo "ERROR: #1124 AT PIN 23h: the at-use non-ASCII DIRECTORY arm is gone"; \
	      echo "       or altered. Pinned by FORM, not by a call-site count:"; \
	      echo "       prefixing it with 'false &&' disables the refusal while"; \
	      echo "       leaving the call text present, which a count cannot see."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"if (nonAsciiName || nonAsciiDir) {"*) ;; \
	   *) echo "ERROR: #1124 AT PIN 23h: the two at-use non-ASCII arms are"; \
	      echo "       computed but no longer USED together. Two correct reads"; \
	      echo "       feeding nothing is the inert-guard shape."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"const bool aliasInName = SdManifest_PathHasAliasRisk(nameOperand);"*) ;; \
	   *) echo "ERROR: #1124 r28 PIN 23f: the at-use NAME arm is gone or altered."; \
	      echo "       Expected exactly:"; \
	      echo "         const bool aliasInName ="; \
	      echo "                 SdManifest_PathHasAliasRisk(nameOperand);"; \
	      echo "       A setter-only refusal is not a refusal: an NVM restore"; \
	      echo "       never passes through SCPI."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"const bool aliasInDir = SdManifest_PathHasAliasRisk(gpSDCardSettings->directory);"*) ;; \
	   *) echo "ERROR: #1124 r28 PIN 23f: the at-use DIRECTORY arm is gone or"; \
	      echo "       altered. Expected exactly:"; \
	      echo "         const bool aliasInDir ="; \
	      echo "                 SdManifest_PathHasAliasRisk(gpSDCardSettings->directory);"; \
	      echo "       Pinned by FORM, not by a call-site count: mutant R81"; \
	      echo "       prefixes this with 'false &&', which disables the refusal"; \
	      echo "       while leaving the call text present -- a count stays at 2"; \
	      echo "       and passes with half the refusal gone. main :1119's repro"; \
	      echo "       is the DIRECTORY arm specifically."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"if (aliasInName || aliasInDir) {"*) ;; \
	   *) echo "ERROR: #1124 r28 PIN 23f: the two at-use alias arms are computed"; \
	      echo "       but no longer USED together. Expected:"; \
	      echo "         if (aliasInName || aliasInDir) {"; \
	      echo "       Two correct reads feeding nothing is the inert-guard"; \
	      echo "       shape this row has hit before."; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"if (SdManifest_NameReservedForManifests(nameOperand)) {"*) ;; \
	   *) echo "ERROR: #1124 r28 PIN 23f: the at-use manifest-extension refusal"; \
	      echo "       is gone. A session whose configured name ends in"; \
	      echo "       SD_MANIFEST_EXT writes its data file over another"; \
	      echo "       session's manifest name (r28 :3894)."; \
	      exit 1;; \
	 esac; \
	 if [ -z "$$lmode" ]; then \
	   echo "ERROR: #1124 r28 PIN 23f: the WRITE-ONLY guard '!usesOperandName'"; \
	   echo "       is gone, so these refusals now also reject SD:GET, SD:CRC"; \
	   echo "       and SD:DELete operands. Refusing to READ a manifest, or to"; \
	   echo "       DELETE the file that is in the way, is a worse outcome than"; \
	   echo "       the hazard the refusals close."; \
	   exit 1; \
	 fi; \
	 if [ -n "$$lrisk" ] && [ "$$lrisk" -lt "$$lmode" ]; then \
	   echo "ERROR: #1124 r28 PIN 23f: an at-use alias check sits BEFORE the"; \
	   echo "       write-only guard (check at $$lrisk, guard at $$lmode), so it"; \
	   echo "       applies to the read/CRC/delete operands too."; \
	   exit 1; \
	 fi
	@# ⛔⛔⛔ PIN 23g -- r29 AUDIT HIGH (:232): EACH WRITE-PATH CONSUMER ASKS
	@# "IS THIS NAME RESERVED FOR MANIFESTS?", whose answer for the bare
	@# extension ".mfst" is YES. r28 refused a logging name by reusing the
	@# foreign scan's predicate, whose length carve-out answered NO for it -- so
	@# `SD:FILE ".mfst"` was accepted, extractBaseFilename gave an empty stem,
	@# rotation targeted "-1.mfst", and the grant truncated another capture's
	@# manifest. (#1367 removed the scan and its predicate.) Counted PER FILE.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null`; \
	 bp=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null`; \
	 mgr_write=`printf '%s\n' "$$pp" | grep -c 'SdManifest_NameReservedForManifests('`; \
	 scpi_write=`printf '%s\n' "$$bp" | grep -c 'SdManifest_NameReservedForManifestsLen('`; \
	 hdr=`$(CC) -fpreprocessed -E -I$(FW_UTIL) $(FW_UTIL)/SdManifest.h 2>/dev/null \
	      | grep -c 'SdManifest_NameReservedForManifestsLen('`; \
	 ok=1; \
	 test "$$mgr_write" -eq 1 || ok=0; \
	 test "$$scpi_write" -eq 1 || ok=0; \
	 test "$$hdr" -ge 2 || ok=0; \
	 test "$$ok" -eq 1 \
	  || { echo "ERROR: #1124 r29 PIN 23g: a write-path consumer stopped asking"; \
	       echo "       whether a name is RESERVED for manifests."; \
	       echo "         manager (NameReservedForManifests):          $$mgr_write (expect 1)"; \
	       echo "         SCPI    (NameReservedForManifestsLen, setter): $$scpi_write (expect 1)"; \
	       echo "         header, definition + use:                    $$hdr (expect >= 2)"; \
	       echo "       The bare \".mfst\" must be refused as a logging target:"; \
	       echo "       its empty stem makes rotation write \"-1.mfst\"."; \
	       exit 1; }
	@# ⛔⛔ PIN 24 -- r21 AUDIT HIGH (:972): THE DIRECTORY GENERATION IS
	@# SNAPSHOTTED BEFORE THE RESOLUTION AND RE-CHECKED AT THE COMMIT.
	@#
	@# SD:FILE resolves its operand against the configured directory early
	@# (SD_StripConfiguredDir accepts the "<dir>/<name>" form) and commits the
	@# name plus its grant late. It leaves the critical section several times in
	@# between, and USB SCPI at priority 7 preempts WiFi SCPI at 2 with no
	@# cross-transport dispatch mutex -- so an SD:DIR landing in the gap means
	@# the operand was stripped against one directory and committed under
	@# another, granting overwrite on a file the client never named.
	@#
	@# All three parts are pinned, because any one of them alone is inert: the
	@# snapshot, the bump INSIDE the directory write's own critical section, and
	@# the compare inside the COMMIT's critical section. A compare outside it
	@# would be another stale fast path, which is the defect itself.
	@pp=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 for probe in \
	   "const uint32_t dirGenAtStrip = gSdDirGeneration;" \
	   "pSDCardRuntimeConfig->directory[pathLen] = '\\0'; gSdDirGeneration++;" \
	   "dirMoved = (gSdDirGeneration != dirGenAtStrip); if (!benchOwnsTarget && !dirMoved && !nameBusy) {" \
	 ; do \
	   case "$$pp" in \
	     *"$$probe"*) ;; \
	     *) echo "ERROR: #1124 r21 PIN 24 lost: $$probe"; \
	        echo "       The SD:FILE directory-generation check (audit :972) is"; \
	        echo "       incomplete."; \
	        echo "       Without all three, an SD:DIR landing between the"; \
	        echo "       operand resolution and the commit grants overwrite on a"; \
	        echo "       file the client never named."; \
	        exit 1;; \
	   esac; \
	 done
	@# ⛔⛔ PIN 30 -- r24 AUDIT HIGH (:1111): '~' IS REFUSED IN THE DIRECTORY TOO.
	@#
	@# r22 refused the opt-in for a '~' in the FILENAME, because a FatFs 8.3
	@# alias names the same file as a long name while comparing unequal to it. I
	@# applied it to the name and stopped -- but the guard compares whole PATHS,
	@# so an alias in a DIRECTORY component diverges identically. A restriction
	@# derived from a property of path TEXT has no business being scoped to one
	@# component of the path, and that is the general form worth keeping.
	@pp=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 case "$$pp" in \
	   *"if (strchr(dir, '~') != NULL) { return true; }"*) ;; \
	   *) echo "ERROR: #1124 r24 PIN 30: a '~' in the configured DIRECTORY no"; \
	      echo "       longer refuses the overwrite opt-in (audit :1111). An 8.3"; \
	      echo "       alias in a directory component diverges from its long name"; \
	      echo "       exactly as one in the filename does; the guard compares"; \
	      echo "       whole paths."; \
	      exit 1;; \
	 esac
	@# ⛔⛔ PIN 32 -- r25 AUDIT HIGH (SdManifest.h:258): THE GRANT REQUIRES
	@# ASCII-ONLY, IN BOTH THE FILENAME AND THE DIRECTORY.
	@#
	@# SdManifest_FoldChar folds ASCII only, and says so. FatFs on a FAT volume
	@# folds the OEM code page (CP437 here), where e.g. 0x82 and 0x90 are the
	@# same character and our folder leaves them distinct. Two names FatFs calls
	@# equal therefore compare unequal to us -- the same divergence as an 8.3
	@# alias, with the same consequence: a foreign record naming our file is not
	@# matched.
	@#
	@# ⚠ REFUSE THE FORM; DO NOT MODEL CP437. A code-page table would be a
	@# fifth naming rule AND would have to agree with whatever FF_CODE_PAGE is
	@# set to, going silently wrong if that changes. Refusing the destructive
	@# opt-in for a non-ASCII name costs nothing anyone needs; ordinary
	@# refuse-by-default logging still accepts such names.
	@#
	@# ⚠ UNSIGNED BYTES ARE LOAD-BEARING: `char` is signed on this target, so a
	@# plain `c > 0x7E` is FALSE for every high byte and the check would pass
	@# exactly what it exists to catch. Pinned on the cast.
	@# ⛔⛔ r30 RE-KEYED THIS: THE ASCII TEST MOVED, SO COUNTING CASTS IN THE
	@# SCPI FILE NO LONGER FINDS IT.
	@#
	@# r25 pinned "at least 2 unsigned-char casts in $(SD_BENCH_SRC)", one for
	@# the filename and one for the directory, both inline there. r30 made the
	@# refusal unconditional and moved the byte test into
	@# SdManifest_PathHasNonAsciiLen, so the SCPI file has ONE cast (the
	@# directory arm in SD_DirHasNonCanonicalForm) and the header has the other.
	@# A count in one file would now fail on the correct change -- the fourth
	@# such pin this row has had, which is why the guidance at the head of this
	@# block exists.
	@#
	@# ⭐ AND THE CAST IS NO LONGER THE PRIMARY GUARD. test_924's
	@# non_ascii_is_detected_in_a_name_or_a_directory asserts the BEHAVIOUR over
	@# all 18 CP437 bytes that alias to pure ASCII, every one of them >= 0x80 --
	@# so a signed-char regression fails by VALUE, which no cast count can do.
	@# This pin is kept as the cheap structural half: the test exists wherever
	@# the comparison is written.
	@pp=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 hp=`$(CC) -fpreprocessed -E -I$(FW_UTIL) $(FW_UTIL)/SdManifest.h 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	 n=`printf '%s' "$$pp" | grep -o '(const unsigned char \*)' | grep -c .`; \
	 nh=`printf '%s' "$$hp" | grep -o '(const unsigned char \*)' | grep -c .`; \
	 if [ "$$n" -lt 1 ] || [ "$$nh" -lt 1 ]; then \
	   echo "ERROR: #1124 r30 PIN 32: an ASCII range check is not on UNSIGNED"; \
	   echo "       bytes. Casts found: $$n in $(SD_BENCH_SRC) (the DIRECTORY"; \
	   echo "       arm in SD_DirHasNonCanonicalForm), $$nh in SdManifest.h"; \
	   echo "       (SdManifest_PathHasNonAsciiLen, used for both the name and"; \
	   echo "       the directory at use)."; \
	   echo "       char is SIGNED here, so a high byte compares as negative and"; \
	   echo "       a signed test passes everything it exists to catch -- and all"; \
	   echo "       18 CP437 bytes that alias to pure ASCII are >= 0x80, i.e."; \
	   echo "       exactly the ones a signed test would wave through."; \
	   echo "       The behavioural guard is test_924's"; \
	   echo "       non_ascii_is_detected_in_a_name_or_a_directory."; \
	   exit 1; \
	 fi; \
	 case "$$pp" in \
	   *"if ((u[i] < 0x20u) || (u[i] > 0x7Eu)) { return true; }"*) ;; \
	   *) echo "ERROR: #1124 r25 PIN 32a: the DIRECTORY no longer refuses the"; \
	      echo "       grant on a non-ASCII byte (SdManifest.h:258). FatFs folds"; \
	      echo "       case by code page; this firmware folds ASCII only."; \
	      echo "       (r30: the NAME arm is PIN 32b below and is now"; \
	      echo "       unconditional; this is the DIRECTORY arm.)"; \
	      exit 1;; \
	 esac; \
	 case "$$pp" in \
	   *"[SD1124] nonascii in the name"*) ;; \
	   *) echo "ERROR: #1124 r30 PIN 32b: the FILENAME no longer refuses a"; \
	      echo "       non-ASCII byte."; \
	      echo "       ⛔ RE-KEYED AT r30, and the old key is the story: it was"; \
	      echo "       \"[SD1124] scope name is not ASCII\" -- the message from"; \
	      echo "       the OPT-IN-only check. r30's blind leg showed that scope"; \
	      echo "       closes nothing: an ungranted session CREATES the"; \
	      echo "       non-ASCII file, and FatFs stores a PURE-ASCII 8.3 alias"; \
	      echo "       for it (ExCvt[0x02] is 'E' in the TBL_CT437 we ship, with"; \
	      echo "       no ~N tail), which a later ASCII-named session resolves"; \
	      echo "       to. So the refusal is unconditional and the message no"; \
	      echo "       longer says \"scope\"."; \
	      echo "       The behavioural guard is test_924's"; \
	      echo "       non_ascii_is_detected_in_a_name_or_a_directory; this arm"; \
	      echo "       only checks the refusal is still WIRED UP."; \
	      exit 1;; \
	 esac
	@# ⛔ PIN 37 -- r28 AUDIT MEDIUM (:2728): ONLY A CANONICAL UNPADDED SUFFIX.
	@#
	@# generateFilename emits "%u", never padded, so `exp-01.csv` is a name this
	@# firmware cannot produce -- and the recorded-part check stripped "-01",
	@# found an unrelated exp.csv.mfst, and refused a fresh file even with the
	@# opt-in. 4th instance of a FOREIGN name tripping a refusal.
	@#
	@# ⚠ The rule already existed in SdManifest_PartIndexOf since r21 and was
	@# never propagated here. (#1367 removed PartIndexOf with the foreign scan,
	@# so the recorded-part check is now the parser's only consumer.) The
	@# bucket-name digit loop (SD_DirHasBucketComponent) must do the OPPOSITE --
	@# buckets are "P%03u" and `P001` is padded by design.
	@# ⛔⛔⛔ REWRITTEN AT r28's SECOND PASS: THE RULE IS NO LONGER WRITTEN HERE
	@# AT ALL, SO PINNING ITS TEXT HERE WOULD PIN A COPY.
	@#
	@# The first version of this pin asserted the literal
	@# `if ((dash[1] == '0') && ((end - dash) > 2))` in the manager. The audit
	@# then found that condition INCOMPLETE IN BOTH CONSUMERS -- it lets a lone
	@# "-0" through, and bounds nothing -- so pinning the text would have held
	@# the two copies in agreement about a rule that was wrong in both. The
	@# rule now has ONE body, SdManifest_ParsePartIndexDigits, and what is
	@# worth pinning is that both consumers CALL it and neither re-implements
	@# it.
	@#
	@# ⭐ THIS IS THE THIRD ROUND ON THIS ONE PREDICATE, and each round the
	@# defect was the copy rather than the condition: r21 fixed PartIndexOf,
	@# r28 found the manager's copy never updated, and r28's second pass found
	@# the freshly-copied rule still wrong in both. So the pin counts
	@# IMPLEMENTATIONS, not spellings.
	@#
	@# ⚠ ARM 2 IS THE OPPOSITE DIRECTION: SD_DirHasBucketComponent is a digit
	@# loop over names that must NOT get this rule, because buckets are
	@# "P%03u" and `P001` is padded BY DESIGN. If it ever calls the shared
	@# parser, bucket matching breaks silently -- so that is pinned to zero.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null`; \
	 ncall=`printf '%s\n' "$$pp" | grep -c 'SdManifest_ParsePartIndexDigits('`; \
	 nold=`printf '%s\n' "$$pp" | grep -c "dash\[1\] == '0'"`; \
	 hp=`$(CC) -fpreprocessed -E -I$(FW_UTIL) $(FW_UTIL)/SdManifest.h 2>/dev/null \
	     | grep -c 'SdManifest_ParsePartIndexDigits('`; \
	 nassert=`printf '%s\n' "$$pp" | grep -c '_Static_assert(SDMANIFEST_PART_INDEX_MAX'`; \
	 ok=1; \
	 test "$$ncall" -eq 1 || ok=0; \
	 test "$$nold" -eq 0 || ok=0; \
	 test "$$hp" -eq 1 || ok=0; \
	 test "$$nassert" -eq 1 || ok=0; \
	 test "$$ok" -eq 1 \
	  || { echo "ERROR: #1124 r28 PIN 37: the part-suffix rule is not SHARED."; \
	       echo "         SdManifest_ParsePartIndexDigits( calls in the manager:"; \
	       echo "           $$ncall (expected exactly 1 -- the recorded-part check)"; \
	       echo "         re-implemented \`dash[1] == '0'\` tests: $$nold (expected 0)"; \
	       echo "         mentions in the header: $$hp (expected 1, the definition)"; \
	       echo "         _Static_assert tying the ceiling to the rotation"; \
	       echo "           ceiling + probe span: $$nassert (expected 1)"; \
	       echo "       This predicate has cost THREE rounds, and every time the"; \
	       echo "       defect was a COPY of the rule rather than the rule:"; \
	       echo "         r21  PartIndexOf learns to reject a padded suffix;"; \
	       echo "         r28  the manager's copy is found never updated;"; \
	       echo "         r28  the fresh copy is found wrong in BOTH places --"; \
	       echo "              '-0' (counter 0 emits the UNSUFFIXED name) and an"; \
	       echo "              out-of-range index were still accepted."; \
	       echo "       So there is ONE body and both consumers call it. Do not"; \
	       echo "       re-inline the condition here, even 'temporarily'."; \
	       exit 1; }
	@# ARM 2 -- the OPPOSITE rule, pinned to zero. Buckets are "P%03u" and
	@# `P001` is padded BY DESIGN, so the bucket-name digit loop must never
	@# adopt the part-suffix rule.
	@bp=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null \
	     | grep -c 'SdManifest_ParsePartIndexDigits('`; \
	 test "$$bp" -eq 0 \
	  || { echo "ERROR: #1124 r28 PIN 37 ARM 2: a BUCKET-name check adopted the"; \
	       echo "       part-suffix rule: $$bp call(s) in $(SD_BENCH_SRC) (must be 0)."; \
	       echo "       Buckets are \"P%03u\" -- 'P001' is PADDED BY DESIGN, and"; \
	       echo "       the part-suffix parser rejects padding. Adopting it here"; \
	       echo "       makes every bucket stop matching, silently."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(GATE1124_BIN) test_1124_overwrite_gate.c

$(MANIFEST_BIN): test_924_sd_manifest.c test_framework.h $(FW_UTIL)/SdManifest.h \
                 $(FW_UTIL)/CRC32.h $(FW_UTIL)/CRC32.c $(SD_MANAGER_SRC) \
                 $(SD_BENCH_SRC) $(SD_MGR_HDR) $(FW_UTIL)/SdOperand.h $(RECIPES)
	@grep -q 'CRC32_Update(gSDCardData.fileCrcRunning' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: $(SD_MANAGER_SRC) no longer folds the write-path running"; \
	       echo "       CRC (expected 'CRC32_Update(gSDCardData.fileCrcRunning')."; \
	       echo "       #924's manifest records a CRC accumulated as the bytes are"; \
	       echo "       WRITTEN; without that fold the recorded value covers only"; \
	       echo "       part of each file and test_924_sd_manifest.c can no longer"; \
	       echo "       say anything about it. Re-derive both before proceeding."; \
	       exit 1; }
	@grep -q 'SdManifest_FormatLine' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: $(SD_MANAGER_SRC) no longer renders manifest lines through"; \
	       echo "       SdManifest_FormatLine, so the line format pinned by"; \
	       echo "       test_924_sd_manifest.c is not the one written to the card."; \
	       exit 1; }
	@# ⛔ #1124 r16: THE `SdManifest_RelativeName` POSITIVE GUARD IS DELETED,
	@# because it had become a pin satisfied ENTIRELY BY PROSE. r13 retired the
	@# helper (operator item 8 = B: record the FULL path, so retrieval strips
	@# once instead of twice). The only remaining occurrence of the name in
	@# this file is the sentence in the block comment that says it is gone --
	@# MEASURED: 1 raw grep hit, 0 occurrences in `cc -fpreprocessed -E`
	@# output. So the guard passed over a call that no longer exists, which is
	@# the exact failure mode a positive pin has.
	@#
	@# It also CONTRADICTED the negative pin further down, which asserts on the
	@# preprocessed text that SdManifest_RelativeName( is never called again.
	@# Two pins demanding opposite things both passed, one of them on a
	@# comment. The negative one encodes the ruling and stays; this one goes.
	@grep -q 'SdManifest_PathsEqualCaseInsensitive' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: $(SD_MANAGER_SRC) no longer compares the manifest path against"; \
	       echo "       the session's own stream file through"; \
	       echo "       SdManifest_PathsEqualCaseInsensitive (#924 post-merge audit,"; \
	       echo "       defect 2). FatFs's own duplicate-open lock (FF_FS_LOCK) is"; \
	       echo "       case-insensitive; a plain strcmp here misses a collision FatFs"; \
	       echo "       itself will refuse, silently losing the whole session's"; \
	       echo "       integrity records with no diagnostic."; \
	       exit 1; }
	@#1124: every path construction must go through the ONE canonicalising
	@# accessor, so no site can emit "dir//file" when the configured directory
	@# ends in '/'. KEYED ON THE FORMAT PREFIX, and read from the PREPROCESSED
	@# translation unit, for two measured reasons:
	@#   - an OPERAND key cannot work. `gpSDCardSettings->directory` sits on the
	@#     CONTINUATION line at 4 of the 8 sites, and 2 more never name it at all
	@#     (they receive a `directory` parameter), so an identifier grep found
	@#     2 of 8. `cc -E` does NOT fix that: it resolves the semantics and
	@#     PRESERVES THE GEOMETRY -- a newline inside parens is not a line
	@#     continuation and is never joined by any text pass.
	@#   - the FORMAT literal, unlike the operand, is on the snprintf( line at
	@#     every site. That is the one textual property that survives
	@#     continuation lines, so it is what this keys on.
	@# `-fpreprocessed` is here only to strip COMMENTS (verified: an operand
	@# inside a comment contributes 0), so prose quoting a format cannot count.
	@# ⛔ #1124: 9 -> 8 -> 9 -> 8 -> 9 across r17, r18, r20 and r21. Every
	@# movement is kept because the totals coincide and the sites do not:
	@#   +1 r21  sd_ScanForeignManifests() joins each foreign manifest's
	@#           directory entry onto the configured directory, to address a
	@#           file the directory walk found by leaf name only. Both counters
	@#           move together (+1 join, +1 accessor call), which is the
	@#           property this pin is for.
	@#   =0 r21  sd_SessionManifestPath()'s construction MOVED into
	@#           sd_ManifestPathFor(), the parameterised derivation the arm-time
	@#           authorisation snapshot needs (it resolves from `pSettings`,
	@#           which has not reached the globals yet). Still one construction
	@#           of that shape, now with two callers instead of one.
	@#   -1 r20  the gate's TWO constructions and sd_OpenSessionManifest's ONE
	@#           collapsed into sd_SessionManifestPath(), the single derivation
	@#           both now call -- which is the structural form of r18/r19
	@#           finding 1, where the gate stripped a subdirectory and the
	@#           creation path did not.
	@#   +1 r20  sd_NameIsRotationPartOfExistingManifest() builds the OWNING
	@#           base's manifest name, to refuse an opt-in on a part of a
	@#           recorded set (r19 finding 2).
	@# Net -1, and the two counters still move together, which is the property
	@# this pin exists for.
	@#   -1 r17  the FALLBACK name construction went with the two-candidate
	@#           scheme.
	@#   +1 r18  sd_TargetSafeToOpenForWrite() builds TWO names, not one: the
	@#           TARGET's manifest and this session's LIVE manifest, so it can
	@#           tell them apart and never delete its own.
	@# Both join through the same accessor and the same "%.*s/" format, which is
	@# why the two counts move together; a new site moving only ONE of them is
	@# the defect this pin exists to catch.
	@$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null > /tmp/.sd1124_pp.$$$$; \
	 raw=`grep -c '"%s/' /tmp/.sd1124_pp.$$$$`; \
	 canon=`grep -cF '"%.*s/' /tmp/.sd1124_pp.$$$$`; \
	 acc=`grep -c 'SdManifest_CanonicalDirLen(' /tmp/.sd1124_pp.$$$$`; \
	 rm -f /tmp/.sd1124_pp.$$$$; \
test "$$raw" -eq 0 && test "$$canon" -eq $(SD1124_CANON) && test "$$acc" -eq $(SD1124_ACC) \
	  || { echo "ERROR: $(SD_MANAGER_SRC)'s path construction is no longer"; \
	       echo "       uniformly canonical (#1124)."; \
	       echo "         raw \"%s/ joins:        $$raw (must be 0)"; \
	       echo "         canonical \"%.*s/ joins: $$canon (expected $(SD1124_CANON))"; \
	       echo "         accessor calls:        $$acc (expected $(SD1124_ACC))"; \
	       echo "       A raw \"%s/ join emits 'dir//file' whenever the configured"; \
	       echo "       directory ends in '/', which is reachable from config alone."; \
	       echo "       Route the new site through SdManifest_CanonicalDirLen() and"; \
	       echo "       build it with \"%.*s/\", or re-derive these counts if a site"; \
	       echo "       was deliberately added or removed."; \
	       exit 1; }
	@# The two sites a FORMAT key is structurally blind to, pinned BY NAME:
	@# both write a bare "%.*s" with no separator, so no join-shaped pattern can
	@# see them -- and both are PROPAGATION points. sd_BuildBucketPath's
	@# bucket==0 arm copies the directory into bucketPath, which generateFilename
	@# then joins onto without ever naming the settings field; the walk root
	@# seeds every deeper path the directory listing builds.
	@# ⛔ #1124 r8 finding 1: SdManifest.h did not COMPILE under -Wall -Werror.
	@# A nested `/`+`*` inside a comment is -Wcomment, which is -Werror in the
	@# firmware build -- so the header broke that build while this host suite
	@# stayed green, because the suite never compiled it under those flags.
	@#
	@# ⭐ MEASURED, not inferred, and the differential is why it is load-bearing:
	@# a clean build of the FIXED commit cannot distinguish "the fix closed a
	@# break" from "there was never a break", so both legs were run with the
	@# real compiler -- XC32 v4.60 (pic32m-gcc 8.3.1), -Wall -Werror
	@# -fsyntax-only -mprocessor=32MZ2048EFM144, same flags, same minute:
	@#     eef645af9 (pre-fix)  rc=1  SdManifest.h:329:9: error: "/*" within
	@#                                comment [-Werror=comment]
	@#     c4b01b04a (post-fix) rc=0  clean
	@# -Wcomment was separately confirmed to be inside XC32's OWN -Wall, rather
	@# than assuming gcc 8.3 matches the host's gcc 13. That agreement across
	@# both compilers, on this warning class, is the ONLY thing that licenses
	@# the cheap host check below as a proxy for the expensive one -- the proxy
	@# can claim no more than the classes it has been measured to agree on.
	@# A bench-free lane can run that check itself: xc32-gcc is at
	@# /opt/microchip/xc32/v4.60/bin/ on this station, no board required.
	@#
	@# The warning was seen and
	@# dismissed as pre-existing; the baseline checked was MY BRANCH's HEAD,
	@# which already contained the PR's own earlier commits. Against origin/main
	@# the header does not exist at all. One command, no board, ~1 s:
	@# ⛔ THIS CHECK REPORTS THREE STATES, NEVER TWO. `-fsyntax-only` on a
	@# firmware source that includes xc.h (the XC32 device header, absent from a
	@# host gcc) ABORTS at line 1. Collapsing that into "not an error" makes the
	@# check vacuous while it prints success -- measured on another row, where it
	@# reported ok for five files that had every one aborted on a missing
	@# include. An ABORTED compile is not evidence of a clean one.
	@#
	@# It is a REAL check here only because SdManifest.h is self-contained. If
	@# that stops being true the check silently stops checking, so the abort is
	@# detected and FAILS rather than passing. sd_card_manager.c is deliberately
	@# NOT compiled this way; the honest gate for the .c is an XC32 build.
	@printf '#include "SdManifest.h"\nint main(void){return 0;}\n' > /tmp/.sd1124_hdr.$$$$.c; \
	 $(CC) -Wall -Werror -fsyntax-only -I$(FW_UTIL) /tmp/.sd1124_hdr.$$$$.c \
	   >/tmp/.sd1124_hdr.$$$$.err 2>&1; \
	 rc=$$?; \
	 aborted=`grep -c 'No such file or directory' /tmp/.sd1124_hdr.$$$$.err`; \
	 if [ "$$aborted" -ne 0 ]; then \
	   echo "ERROR: the -Wall -Werror check on $(FW_UTIL)/SdManifest.h ABORTED on a"; \
	   echo "       missing include -- it compiled nothing and proves nothing."; \
	   echo "       This check is only valid while that header is SELF-CONTAINED."; \
	   echo "       Something now pulls in a device header (xc.h or similar):"; \
	   grep 'No such file or directory' /tmp/.sd1124_hdr.$$$$.err | sed 's/^/         /' | head -4; \
	   echo "       Either keep the header self-contained, or replace this gate"; \
	   echo "       with an XC32 build -- do NOT let it report success."; \
	   rm -f /tmp/.sd1124_hdr.$$$$.c /tmp/.sd1124_hdr.$$$$.err; exit 1; \
	 elif [ "$$rc" -ne 0 ]; then \
	   echo "ERROR: $(FW_UTIL)/SdManifest.h does not compile under -Wall -Werror,"; \
	   echo "       which is what the firmware build uses -- so this header breaks"; \
	   echo "       the firmware build even while this suite is green:"; \
	   sed 's/^/         /' /tmp/.sd1124_hdr.$$$$.err | head -6; \
	   rm -f /tmp/.sd1124_hdr.$$$$.c /tmp/.sd1124_hdr.$$$$.err; exit 1; \
	 fi; \
	 rm -f /tmp/.sd1124_hdr.$$$$.c /tmp/.sd1124_hdr.$$$$.err
	@# ⛔ #1124 r8 finding 2: C's invariant is about every USE of the configured
	@# directory, and the count arm above enumerates only JOINS. SdManifest_
	@# RelativeName SLICES it -- strlen + strncmp, no format -- so no join-keyed
	@# check can see it, and with a raw strlen it broke the MOMENT construction
	@# became canonical, because the doubled separator had been paying for the
	@# un-stripped length. Two defects cancelling; fixing one exposed the other.
	@#
	@# So: an ALLOWLIST BY COUNT over every raw read of the field. A new read
	@# changes the number and forces the author to classify it here. The 27 in
	@# the current head, all read and classified once:
	@#   4  the accessor's own argument                              canonical
	@#   8  "%.*s/" join operands                                    canonical
	@#   5  sd_EnterBucket / sd_BuildBucketPath arguments,   canonicalised at
	@#      and sd_OpenSessionManifest's bucket-name check             callee
	@#   5  LOG_* / "dir='%s'" message text                           cosmetic
	@#   2  strncpy -> SYS_FS_DirectoryMake, and #1124 r12's         benign: FatFs
	@#      CountDirEntries -> SYS_FS_DirOpen occupancy check
	@#      create_name() ignores a terminating separator (E3, ff.c:2880), so
	@#      f_mkdir("d/") and f_mkdir("d") name the same directory. Benign because
	@#      of a VENDOR behaviour, not because of anything we do -- which is
	@#      exactly why it is written down rather than left to be re-derived.
	@#   (sd_ListDirTarget's two returns are inside that 22; its only consumer is
	@#    the walk root, canonicalised there. A SECOND consumer would get a raw
	@#    value, so it is pinned by name below.)
	@#
	@# 20 -> 22 at #1124 r11 finding 4, both reads in sd_OpenSessionManifest:
	@# the SdManifest_DirShadowsBucketName argument (that predicate calls
	@# SdManifest_CanonicalDirLen itself, so it is the callee-canonicalised
	@# class, same as sd_EnterBucket's) and the directory named in the LOG_E
	@# that reports why the session gets no manifest (cosmetic). NEITHER
	@# constructs a path, which is the property this count protects.
	@#
	@# 22 -> 21 at #1124 r13, OPERATOR ITEM 8 = B (issuecomment-6450419546):
	@# THREE reads removed, not one. The ruling records every file by its FULL
	@# path and drops the P###-folder-name refusal, which retired (a) the
	@# SdManifest_RelativeName argument in sd_AppendManifestLine -- the record
	@# side no longer slices the directory at all -- and (b,c) the
	@# SdManifest_DirShadowsBucketName argument plus its diagnostic's read, both
	@# in sd_OpenSessionManifest, which the r11-finding-4 entry above added.
	@# The canonicalisation worry those two lines carried is GONE rather than
	@# relocated: with full paths there is no slice to get wrong.
	@# 22 -> 24 at #1124 r12 finding 1, both in the same function's new
	@# occupancy guard: the CountDirEntries argument and its LOG_E.
	@# ⚠ The CountDirEntries one is NOT callee-canonicalised -- that function
	@# hands the path straight to SYS_FS_DirOpen. It is in the FatFs-benign
	@# class for the SAME vendor reason as the DirectoryMake read above:
	@# create_name() ignores a terminating separator (E3, ff.c:2880), so
	@# f_opendir("d/") and f_opendir("d") name one directory. Classified by what
	@# the callee actually DOES, not by which class looks adjacent -- this file
	@# already records a round lost to classifying a read by its variable name.
	@# 21 -> 22 at #1124 r14: the manifest-open DELIMITER guard now scans the
	@# directory as well as the file, because r13 put the directory into every
	@# recorded name. CLASSIFICATION: canonicalisation-INDEPENDENT, and that is
	@# a property of the predicate rather than of the variable -- strpbrk() asks
	@# whether a ',' CR or LF appears ANYWHERE in the string, and a trailing
	@# separator cannot change that answer. So SdManifest_CanonicalDirLen() would
	@# add nothing here. (Contrast the join sites, where a doubled '/' changes
	@# the constructed path and the accessor is load-bearing.)
	@# 22 -> 24 at #1124 r16: both in sd_DiscardStaleManifests(), which builds
	@# the manifest name to REMOVE a previous session's record when this session
	@# refuses to create its own. The two reads are the accessor argument and
	@# the "%.*s" operand of one join.
	@# CLASSIFICATION: canonicalisation-DEPENDENT, and already routed through
	@# SdManifest_CanonicalDirLen() -- which is why the join and accessor counts
	@# above moved 8 -> 9 in the same edit. This is the ordinary join shape, not
	@# a new class: a doubled '/' here would name a file the create path never
	@# created, so the removal would silently miss the stale manifest it exists
	@# to delete, and the defect would present as the fix simply not working.
	@# 24 -> 22 -> 20 -> 22 -> 20 across #1124 r16/r17/r18/r20. Every movement
	@# stays listed; the totals repeat and the sites never do:
	@#   +2 r16  the stale-manifest sweep's join.
	@#   -2 r16  two LOG_E messages stopped printing the directory, after the
	@#           #1110 gate measured them at 128 and 144 bytes against 125.
	@#   -2 r17  the FALLBACK name construction was deleted.
	@#   +2 r18  the LIVE-manifest name is built alongside the TARGET's, so the
	@#           invalidation can refuse to delete this session's own record.
	@#   -6 r20  THREE joins collapsed into one. The gate built the TARGET and
	@#           LIVE names and sd_OpenSessionManifest built the session's,
	@#           each with its own pair of reads -- and the gate's differed
	@#           from creation's, which IS r18/r19 finding 1 (the gate stripped
	@#           a subdirectory, creation did not). They now call one
	@#           derivation, sd_SessionManifestPath(), so the agreement is
	@#           structural instead of a property three sites must remember.
	@#   +4 r20  TWO new joins: sd_SessionManifestPath() itself, and
	@#           sd_NameIsRotationPartOfExistingManifest(), which builds the
	@#           OWNING base's manifest name so an opt-in on a part of a
	@#           recorded set can be refused (r19 finding 2).
	@#           CLASSIFICATION for both: ordinary canonicalisation-DEPENDENT
	@#           join shape, and both ARE routed through
	@#           SdManifest_CanonicalDirLen() -- checked, not assumed, and the
	@#           join/accessor counters above moved 9 -> 8 in the same edit,
	@#           which is the coincidence this ledger is for.
	@#   +1 r21  sd_ScanForeignManifests()'s index pass hands the directory to
	@#           SdManifest_PartIndexOf(), to decide which of THIS session's
	@#           part indices a foreign record claims.
	@#           ⚠ I first wrote +2 here, counting the ->file argument that
	@#           goes to the same call. This grep counts ->directory and
	@#           ->opDirectory ONLY, so ->file is not in it -- and the ledger
	@#           caught the arithmetic, which is the entire reason it states a
	@#           number instead of a direction.
	@#           ⛔ CLASSIFICATION DIFFERS FROM EVERY ENTRY ABOVE, which is why
	@#           it is called out rather than folded in: this read is NOT a
	@#           join. It is a read that reaches a CALLEE, which is exactly the
	@#           case this ledger exists for and the join/accessor counters
	@#           above are structurally blind to. SdManifest_PartIndexOf()
	@#           canonicalises the directory ITSELF, with the same accessor
	@#           (SdManifest_CanonicalDirLen) -- verified by reading it, not
	@#           assumed from the argument's name -- so the invariant holds at
	@#           the point of use. The join counters did NOT move for this
	@#           edit, and that is correct, not a discrepancy.
	@# 21 -> 22 at #1124 r28 (AUDIT HIGH, SCPIStorageSD.c:1119 and
	@# SdManifest.h:501): the AT-USE alias refusal in the OPEN_FILE guard reads
	@# the configured directory to ask SdManifest_PathHasAliasRisk() whether it
	@# contains '~'.
	@# CLASSIFICATION: canonicalisation-INDEPENDENT, by the same argument the
	@# r14 delimiter-guard entry above makes and for the same kind of predicate
	@# -- memchr() asks whether '~' appears ANYWHERE in the string, and
	@# stripping a trailing or doubled separator can neither add nor remove one.
	@# SdManifest_CanonicalDirLen() would add nothing. Classified by what the
	@# predicate ASKS, not by the argument's name, which is the rule this ledger
	@# already records a lost round over.
	@# ⚠ The '~' refusal also exists in SCPI_StorageSDDirectorySet, and that one
	@# is NOT in this count (different file). Both are needed: the setter gives
	@# the operator an immediate error, and this one closes the NVM-restore
	@# route that never reaches a setter -- the route SD_ValidatePathParam's own
	@# header names as what sank a setter-only fix for the directory half.
	@# 22 -> 23 at #1124 r30 (AUDIT HIGH, blind SCPIStorageSD.c:1165): the
	@# AT-USE non-ASCII refusal reads the configured directory to ask
	@# SdManifest_PathHasNonAscii whether any of its bytes is outside
	@# 0x20..0x7E.
	@# CLASSIFICATION: canonicalisation-INDEPENDENT, by the same argument as the
	@# r28 alias read directly above and the r14 delimiter guard -- the question
	@# is whether a byte with a given value appears ANYWHERE, and stripping a
	@# trailing or doubled separator can neither add nor remove one.
	@# 23 -> 24 at #1124 r40 (finding 2): sd_NextTargetDirLessOneBucket reads
	@# the configured directory once. CLASSIFICATION: canonicalisation-DEPENDENT
	@# and callee-canonicalised at BOTH uses -- SdManifest_CanonicalDirLen()
	@# directly (for the offset of our own bucket component), and
	@# sd_BuildBucketPath(), which applies the same accessor before it formats
	@# (verified by reading it). No raw join is formed from it.
	@# 24 -> 21 at #1367: the foreign scan's three reads left with it -- the
	@# r21 index pass's SdManifest_PartIndexOf() argument in
	@# sd_ManifestRecordsName, sd_ScanForeignManifests' own read of the
	@# directory it walks, and r40's sd_NextTargetDirLessOneBucket.
	@# +3 at #1366 (21 -> 24 once #1367 and #1366 are both in): the default-name walk's three filesystem questions
	@# each read the configured directory once -- sd_DefNameManifest into
	@# sd_ManifestPathFor() (whose "%.*s/" operand is
	@# SdManifest_CanonicalDirLen()), sd_DefNameBucketDir and
	@# sd_DefNameDataInBucket into sd_BuildBucketPath() (same accessor before it
	@# formats). CLASSIFICATION: callee-canonicalised, the sd_EnterBucket class;
	@# the data-file path is then joined by generateFilename()'s canonical
	@# "%.*s/", so the join counters did not move. No raw join is formed.
	@# 24 -> 26 later in #1367: (1) sd_PartScan reads the configured directory
	@# once per bucket into sd_BuildBucketPath(), which applies
	@# SdManifest_CanonicalDirLen() before it formats; (2) the ",1"
	@# foreign-part test in sd_TargetSafeToOpenForWrite reads it once into
	@# generateFilename() (canonical "%.*s/" join) and SdManifest_CanonicalDirLen(),
	@# whose length SdPartGuard_Check only COMPARES. CLASSIFICATION: both
	@# callee-canonicalised, the sd_EnterBucket class. No raw join is formed.
	@# 26 -> 24 at #1387: the READ/CRC and DELETE operand joins read the
	@# configured directory twice each (once into SdManifest_CanonicalDirLen(),
	@# once as the "%.*s/" operand) -- 4 reads; they became ONE sd_OperandPath(),
	@# which reads cfg->directory the same two ways -- 2 reads. CLASSIFICATION:
	@# the ordinary canonicalisation-DEPENDENT join, routed through the accessor.
	@# Its root-anchored arm reads no directory at all: it formats opFile alone.
	@# 24 -> 27 at #1532: sd_ChooseSessionName copies the configured directory
	@# into the folder list twice (once for the scanned name, once for the name
	@# the walk commits), and the rotation search compares it with that copy.
	@# CLASSIFICATION: neither joined, sliced nor measured. Raw is compared with
	@# raw, and a different spelling of the same directory ("D" against "D/")
	@# only fails the compare, which means the full search.
	@# CLASSIFICATION: the rest are the ordinary canonicalisation-DEPENDENT
	@# join shape, already routed through SdManifest_CanonicalDirLen(). A NET
	@# would let a future edit add one read and drop an unrelated one unseen,
	@# which is the one thing a count ledger exists to notice.
	@n=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null \
	    | grep -oE '(gpSDCardSettings|cfg)->(directory|opDirectory)' | wc -l`; \
	 test "$$n" -eq 27 \
	  || { echo "ERROR: $(SD_MANAGER_SRC) now has $$n raw reads of ->directory /"; \
	       echo "       ->opDirectory, not the 27 classified in this recipe (#1124)."; \
	       echo "       The canonicalisation invariant is about every USE, not just"; \
	       echo "       every join: a read can reach a callee that neither joins nor"; \
	       echo "       canonicalises, and no join-keyed check sees it. (Until r13 the"; \
	       echo "       example here was SdManifest_RelativeName slicing the directory;"; \
	       echo "       item 8 = B deleted that function, so the example is gone but the"; \
	       echo "       invariant is not.) Read the new read, decide whether it needs"; \
	       echo "       SdManifest_CanonicalDirLen(), and update the classification"; \
	       echo "       above with the reason."; \
	       exit 1; }
	@# ⛔ #1124 r13: THE r8-FINDING-2 PIN IS RETIRED, not relaxed.
	@# It required SdManifest_RelativeName() to canonicalise the directory it
	@# sliced, because a strlen()-based slice returned the whole path. Operator
	@# item 8 = B deleted that function: nothing slices the directory any more,
	@# so there is no slice to get wrong and no accessor for the two sides to
	@# disagree about. The property it protected is now provided by construction
	@# rather than by a check -- the recorded name IS the constructed path.
	@# Its replacement is the full-path pin further up, which asserts the one
	@# line this now rests on. The absence of the function is pinned there too,
	@# so this cannot quietly come back half-done.
	@# ⛔⛔ #1124 r9: THE OPERAND MATRIX. A path join has TWO user-controlled
	@# operands and the count arm above covers only the DIRECTORY one. r9's
	@# finding was the NAME operand on the adjacent line of the same snprintf --
	@# the sixth instance of one generator, each round fixing the operand the
	@# previous finding happened to NAME. So this pins the matrix, not a site
	@# list: every operand of every join, against the rejection that applies to
	@# ITS half.
	@#
	@# ⚠ THE TWO HALVES NEED OPPOSITE TREATMENTS, which is why a uniform
	@# "canonicalise every path operand" would have been actively wrong:
	@#     DIRECTORY + trailing '/'  = a redundant spelling   -> STRIP
	@#     FILE NAME + trailing '/'  = names no file at all   -> REFUSE
	@#
	@# ARM 1 -- the NVM arm, and the one the operator called for. The refusal
	@# must exist at USE, in sd_card_manager.c, NOT only in the SCPI setter: an
	@# NVM restore writes the settings struct directly and never reaches
	@# SD_ValidatePathParam. That route-around is exactly what made a
	@# setter-only fix unacceptable for the directory half. Counting the USE
	@# site here is what makes "we validated it in the setter" insufficient.
	@n=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null \
	    | grep -c 'SdManifest_NameIsUsable('`; \
	 test "$$n" -eq 1 \
	  || { echo "ERROR: $(SD_MANAGER_SRC) calls SdManifest_NameIsUsable() $$n"; \
	       echo "       time(s), expected 1 (#1124 r10)."; \
	       echo "       ONE call, at the PROCESS_STATE_OPEN_FILE guard, where a"; \
	       echo "       user-supplied name becomes a STREAM-FILE path."; \
	       echo "       r9 had three. The two in sd_OpenSessionManifest were"; \
	       echo "       removed at r10: the manifest appends SD_MANIFEST_EXT, so"; \
	       echo "       its completed name cannot end in a separator, and"; \
	       echo "       checking the stripped intermediate refused three legal"; \
	       echo "       names (.csv, sub/.csv, noext/) while MISSING log.csv/,"; \
	       echo "       the case it was written for. Do not re-add them."; \
	       echo "       ⛔ This must hold IN THIS FILE, not only in the SCPI"; \
	       echo "       setter: an NVM restore populates the settings struct"; \
	       echo "       directly and never reaches SD_ValidatePathParam, which"; \
	       echo "       is the route-around that sank a setter-only fix for the"; \
	       echo "       directory half. A refusal that only exists in the setter"; \
	       echo "       is not a refusal."; \
	       exit 1; }
	@# ⛔⛔ #1124 r10 finding 3 (HIGH): THE UNMOUNT RECORD MUST BE MARKED WHEN
	@# ITS BYTES ARE IN DOUBT. FF_FS_TINY is 0 (ffconf.h:226), so FatFs keeps a
	@# per-file sector cache. If the unmount FileSync returned -1, or the close
	@# returned FAILURE, counted bytes may still be in that cache when the
	@# unmount discards them -- so the record would OVERSTATE the bytes and
	@# carry a CRC over data the card never received, which is the one failure
	@# mode a manifest exists to rule out. The code used to justify appending
	@# unmarked with "the bytes counted are the bytes sent either way"; that is
	@# false exactly when the sync failed.
	@#
	@# EVERY ARM BY POSITION, not by count: a count of assignments cannot see
	@# WHICH branch each one is in -- the r9 arm-1b lesson. Each failure LOG_E
	@# must be followed by the marker within a few lines.
	@#
	@# 3 -> 4 at #1124 r12's review leg, which added the HEADER-write arm: on an
	@# error there Harmony has already destroyed FatFs's partial count, so bytes
	@# may be on the card that neither currentFileBytes nor the CRC fold can
	@# account for -- the same mechanism as the data-write arm. The header is a
	@# separate site only because it is the one stream-file byte range that does
	@# not pass through SDCardWrite(). It gets its OWN position arm below, so the
	@# raised count still cannot be satisfied by assignments in wrong branches.
	@# Distances are measured on the PREPROCESSED text, where comments are gone:
	@# the header marker sits 6 lines past its LOG_E in that form and the nearest
	@# other assignment is ~500 lines away, so these windows cannot cross-match.
	@#
	@# 4 -> 5 at #1445: sd_BookUnsyncedTail marks a file closed with bytes that
	@# never reached the card, which covers the ROTATION's failed sync (it had no
	@# mark). Its position arm is the function itself.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null`; \
	 n=`printf '%s\n' "$$pp" | grep -c 'fileRecordIsPrefix = true'`; \
	 sl=`printf '%s\n' "$$pp" | grep -n 'Error flushing before unmount' | head -1 | cut -d: -f1`; \
	 cl=`printf '%s\n' "$$pp" | grep -n 'Failed to close file during unmount' | head -1 | cut -d: -f1`; \
	 hl=`printf '%s\n' "$$pp" | grep -n 'header write short' | head -1 | cut -d: -f1`; \
	 bl=`printf '%s\n' "$$pp" | grep -n 'static void sd_BookUnsyncedTail(void)' | head -1 | cut -d: -f1`; \
	 sm=0; cm=0; hm=0; bm=0; \
	 if [ -n "$$sl" ]; then sm=`printf '%s\n' "$$pp" | sed -n "$$sl,$$((sl+6))p" | grep -c 'fileRecordIsPrefix = true'`; fi; \
	 if [ -n "$$cl" ]; then cm=`printf '%s\n' "$$pp" | sed -n "$$cl,$$((cl+6))p" | grep -c 'fileRecordIsPrefix = true'`; fi; \
	 if [ -n "$$hl" ]; then hm=`printf '%s\n' "$$pp" | sed -n "$$hl,$$((hl+8))p" | grep -c 'fileRecordIsPrefix = true'`; fi; \
	 if [ -n "$$bl" ]; then bm=`printf '%s\n' "$$pp" | sed -n "$$bl,$$((bl+6))p" | grep -c 'fileRecordIsPrefix = true'`; fi; \
	 test "$$n" -eq 5 && test "$$sm" -ge 1 && test "$$cm" -ge 1 && test "$$hm" -ge 1 && test "$$bm" -ge 1 \
	  || { echo "ERROR: #1124 r10 finding 3 -- the unmount manifest record is no"; \
	       echo "       longer marked when its byte count is in doubt."; \
	       echo "         fileRecordIsPrefix = true assignments: $$n (expected 5)"; \
	       echo "         within 6 lines of the SYNC failure LOG_E:  $$sm (need >= 1)"; \
	       echo "         within 6 lines of the CLOSE failure LOG_E: $$cm (need >= 1)"; \
	       echo "         within 8 lines of the HEADER-write LOG_E:   $$hm (need >= 1)"; \
	       echo "         in sd_BookUnsyncedTail (#1445):             $$bm (need >= 1)"; \
	       echo "       FF_FS_TINY is 0, so a failed sync or close can leave"; \
	       echo "       counted bytes in FatFs's sector cache for the unmount to"; \
	       echo "       discard. An unmarked record then OVERSTATES the bytes and"; \
	       echo "       its CRC covers data the card never received."; \
	       echo "       Position is asserted, not just the count: five"; \
	       echo "       assignments in the wrong branches satisfy a count."; \
	       exit 1; }
	@# ARM 2 -- the asymmetry is not interchangeable. If someone ever "unifies"
	@# the two predicates, these go non-zero and this fails. That is the whole
	@# defence against the next round of this generator.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null`; \
	 bad1=`printf '%s\n' "$$pp" | grep -cE 'SdManifest_NameIsUsable\((gpSDCardSettings->|cfg->)?(directory|opDirectory)'`; \
	 bad2=`printf '%s\n' "$$pp" | grep -cE 'SdManifest_CanonicalDirLen\((gpSDCardSettings->|gSDCardData\.)?(file|opFile|baseFilename)'`; \
	 test "$$bad1" -eq 0 && test "$$bad2" -eq 0 \
	  || { echo "ERROR: #1124 r9 -- a path operand is being given the WRONG"; \
	       echo "       half's treatment in $(SD_MANAGER_SRC)."; \
	       echo "         NameIsUsable on a DIRECTORY field:  $$bad1 (must be 0)"; \
	       echo "         CanonicalDirLen on a FILE field:     $$bad2 (must be 0)"; \
	       echo "       A trailing '/' is a redundant spelling on a directory and"; \
	       echo "       is not a file name at all, so STRIP and REFUSE are not"; \
	       echo "       interchangeable. Refusing a directory breaks SD:DIR"; \
	       echo "       \"DAQiFi/\"; stripping a file name invents a target the"; \
	       echo "       caller never asked for."; \
	       exit 1; }
	@# BOTH arms of sd_BuildBucketPath, by exact form. A presence check that the
	@# function merely CALLS the accessor is not enough, and this was measured:
	@# reverting ONLY the bucket==0 arm to `"%s", dir` leaves raw=0 (no slash to
	@# key on), canon=8, accessor=8 and the call still present -- every count arm
	@# above passes while the propagation point is live again. That mutation is
	@# also caught by gen_1029_log_budget.py, which pins the same line for its own
	@# reasons, but relying on THAT would make this hole depend on a pin belonging
	@# to another ticket. Checked here so the two are independent.
	@awk '/^static bool sd_BuildBucketPath\(/{f=1} f{print} f&&/^\}/{exit}' \
	   $(SD_MANAGER_SRC) > /tmp/.sd1124_bb.$$$$; \
	 acc=`grep -c 'SdManifest_CanonicalDirLen(' /tmp/.sd1124_bb.$$$$`; \
	 cp0=`grep -cF '"%.*s", dirLen, dir' /tmp/.sd1124_bb.$$$$`; \
	 jn=`grep -cF '"%.*s/"' /tmp/.sd1124_bb.$$$$`; \
	 rm -f /tmp/.sd1124_bb.$$$$; \
	 test "$$acc" -eq 1 && test "$$cp0" -eq 1 && test "$$jn" -eq 1 \
	  || { echo "ERROR: sd_BuildBucketPath() in $(SD_MANAGER_SRC) no longer"; \
	       echo "       canonicalises BOTH arms (#1124)."; \
	       echo "         accessor calls:              $$acc (expected 1)"; \
	       echo "         bucket==0 canonical copy:    $$cp0 (expected 1)"; \
	       echo "         bucket!=0 canonical join:    $$jn (expected 1)"; \
	       echo "       The bucket==0 arm copies the directory into bucketPath, and"; \
	       echo "       generateFilename() joins onto that buffer WITHOUT naming the"; \
	       echo "       settings field -- so a trailing slash surviving here resurfaces"; \
	       echo "       as 'dir//file' two hops away, where no format-shaped or"; \
	       echo "       identifier-shaped check can see it."; \
	       exit 1; }
	@awk '/^static ListDirResult ListFilesInDirectoryChunked\(/{f=1} f{print} f&&/^\}/{exit}' \
	   $(SD_MANAGER_SRC) | grep -q 'SdManifest_CanonicalDirLen(' \
	  || { echo "ERROR: ListFilesInDirectoryChunked() in $(SD_MANAGER_SRC) no longer"; \
	       echo "       canonicalises its walk ROOT (#1124). The root is seeded from"; \
	       echo "       sd_ListDirTarget(), i.e. opDirectory or directory, and every"; \
	       echo "       deeper path is built by joining onto that frame -- which is why"; \
	       echo "       the join in this function is NOT the false positive it was"; \
	       echo "       first ruled to be."; \
	       exit 1; }
	@awk '/^static void sd_CloseSessionManifest\(void\) \{/{f=1} f{print} f&&/^\}/{exit}' \
	   $(SD_MANAGER_SRC) > /tmp/.sd924_close.$$$$; \
	 n=`grep -c 'manifestHandle = SYS_FS_HANDLE_INVALID;' /tmp/.sd924_close.$$$$`; \
	 clr=`grep -n 'manifestHandle = SYS_FS_HANDLE_INVALID;' /tmp/.sd924_close.$$$$ | head -1 | cut -d: -f1`; \
	 ret=`grep -n '^        return;' /tmp/.sd924_close.$$$$ | sed -n 2p | cut -d: -f1`; \
	 rm -f /tmp/.sd924_close.$$$$; \
	 test -n "$$clr" && test -n "$$ret" && test "$$n" -eq 1 && test "$$ret" -lt "$$clr" \
	  || { echo "ERROR: sd_CloseSessionManifest() in $(SD_MANAGER_SRC) no longer keeps"; \
	       echo "       the handle when SYS_FS_FileClose() FAILS (#924 round-2"; \
	       echo "       finding 4). This pin checks POSITION, not presence: the"; \
	       echo "       failure branch must 'return;' BEFORE the single"; \
	       echo "       'manifestHandle = ...' clear. The anchor is the SECOND"; \
	       echo "       'return;' -- the FIRST is the invalid-handle guard at the"; \
	       echo "       top, which precedes the clear in the BROKEN version too, so"; \
	       echo "       anchoring on it made this pin pass its own mutant."; \
	       echo "       'manifestHandle = SYS_FS_HANDLE_INVALID;' on the success path."; \
	       echo "       got: $$n clear(s), first clear at line $$clr, first return at $$ret."; \
	       echo "       WHY IT MATTERS, from the vendor source: SYS_FS_FileClose clears"; \
	       echo "       fileObj->inUse ONLY on success (sys_fs.c:951-960), and FatFs"; \
	       echo "       f_close skips 'fp->obj.fs = 0' when its leading f_sync fails"; \
	       echo "       (ff.c:4226-4242). So a failed close leaves the file OPEN in"; \
	       echo "       both layers; clearing the handle discards the only reference"; \
	       echo "       and burns one of SYS_FS_MAX_FILES (10) slots permanently."; \
	       exit 1; }
	@# ⛔ #1124 r16: SCOPED TO THE CREATE FUNCTION, and TIGHTENED rather than
	@# relaxed. The invariant is 'every manifest name this session will OPEN is
	@# length-checked', because the operand cap is about RETRIEVAL -- SD:GET,
	@# SD:CRC? and SD:DELete naming the file later. sd_DiscardStaleManifests()
	@# builds a name to REMOVE one, and must NOT be length-checked: refusing to
	@# delete a stale manifest because its name is too long to retrieve would
	@# leave the mismatched record on the card in exactly the case hardest to
	@# notice, which is the defect r16 exists to close.
	@# So the count equality now spans sd_OpenSessionManifest's body
	@# only (retargeted at r17, when the attempt/wrapper split was reverted\n	@# and the function took its original name back). It still catches the\n	@# original defect -- a THIRD creating path
	@# appearing unguarded -- because any such path is inside that function.
	@# THREE non-vacuity assertions, because a scoped count is exactly the
	@# shape that silently measures an EMPTY region (this file has lost a round
	@# to a pin whose awk range extracted nothing):
	@#   - the extracted body must be non-empty;
	@# ⛔ r20: WHAT COUNTS AS "PRODUCING A NAME" CHANGED, and this pin caught it
	@# by REFUSING TO RUN -- its body count went to 0 and the non-vacuity arm
	@# fired rather than letting the equality pass over nothing. That arm earned
	@# its keep, so this is re-expressed and not relaxed.
	@# The construction moved into sd_SessionManifestPath(), the ONE derivation
	@# the gate and this function now share (r18/r19 finding 1), so the name is
	@# no longer BUILT in this body -- it is REQUESTED here. The coupling the
	@# pin protects is unchanged: every manifest name this function produces,
	@# and therefore RECORDS, must be length-checked by
	@# SdManifest_NameFitsOperand, because buffer capacity and RETRIEVAL
	@# capacity are still different limits. So the construction count becomes a
	@# count of CALLS to the shared derivation and the equality still reads
	@# "every name produced here is checked here".
	@# The gate deliberately does NOT check NameFitsOperand: it only stats the
	@# name and never records it, so retrieval capacity does not apply there.
	@#   - it must build at least 1 name, so a range that clipped early cannot
	@#     read as a pass. This was 2 (primary and fallback) until r17 deleted
	@#     the second candidate; lowered with the reason rather than quietly,
	@#     because a bound that drops without one is how a count pin dies;
	@#   - the WHOLE-FILE count must EXCEED the body count, which is what
	@#     proves the removal site is genuinely outside the scope and the
	@#     scoping is doing something.
	@pp=`$(CC) -fpreprocessed -dD -E $(SD_MANAGER_SRC) 2>/dev/null`; \
	 body=`printf '%s\n' "$$pp" | awk '/^static void sd_OpenSessionManifest\(void\) \{/{f=1} f{print} f&&/^\}/{exit}'`; \
	 all=`printf '%s\n' "$$pp" | grep -c 'SD_MANIFEST_EXT,'`; \
	 g=`printf '%s\n' "$$body" | grep -c 'SdManifest_NameFitsOperand'`; \
	 n=`printf '%s\n' "$$body" | grep -c 'sd_SessionManifestPath('`; \
	 test -n "$$body" && test "$$n" -ge 1 && test "$$all" -gt "$$n" \
	  || { echo "ERROR: the scoped manifest-name count is not measuring what it"; \
	       echo "       claims (#1124 r16 non-vacuity)."; \
	       echo "         extracted body lines: `printf '%s\n' "$$body" | wc -l`"; \
	       echo "         names produced in body: $$n (must be >= 1)"; \
	       echo "         names built in file:  $$all (must exceed the body's)"; \
	       echo "       Either sd_OpenSessionManifest was renamed, or the"; \
	       echo "       awk range no longer spans it, or the removal site that"; \
	       echo "       justifies the scoping is gone. Re-derive before trusting"; \
	       echo "       the equality below -- an empty range makes it vacuous."; \
	       exit 1; }; \
	 test "$$g" = "$$n" \
	  || { echo "ERROR: $(SD_MANAGER_SRC) builds $$n manifest name(s) but length-"; \
	       echo "       checks $$g of them (#924 round-6 finding 2)."; \
	       echo "       EVERY path that produces a manifest name must pass through"; \
	       echo "       SdManifest_NameFitsOperand. Round 5 added that guard at the"; \
	       echo "       PRIMARY site and nowhere else, and the FALLBACK -- which keeps"; \
	       echo "       the whole filename, so it is LONGER by the extension -- went"; \
	       echo "       unguarded. Buffer capacity and RETRIEVAL capacity are"; \
	       echo "       different limits; the 'written >= sizeof(path)' check is the"; \
	       echo "       first and does not imply the second."; \
	       echo "       This pin is a COUNT EQUALITY, deliberately: a position pin"; \
	       echo "       cannot see a site that does not exist yet, and the whole"; \
	       echo "       defect was a THIRD path appearing without the guard."; \
	       echo "       Both counts are taken comment-STRIPPED (\$$(CC)"; \
	       echo "       -fpreprocessed), because the explanatory comments name both"; \
	       echo "       symbols -- a raw grep would be satisfied by prose."; \
	       exit 1; }
	@awk '/case SD_CARD_MANAGER_PROCESS_STATE_IDLE:/{f=1;a=""} \
	      f{a=a $$0 "\n"} \
	      f&&/^[[:space:]]*break;/{if(a ~ /manifestHandle = SYS_FS_HANDLE_INVALID;/) ok=1; f=0} \
	      END{exit ok?0:1}' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: no PROCESS_STATE_IDLE arm in $(SD_MANAGER_SRC) releases"; \
	       echo "       manifestHandle (#924 round-2 audit HIGH)."; \
	       echo "       THIS IS A CHOKE-POINT PIN, and it is scoped for two reasons."; \
	       echo "       (1) This file has SIX 'manifestHandle = SYS_FS_HANDLE_INVALID;'"; \
	       echo "           sites, so an unscoped grep is satisfied by any of them and"; \
	       echo "           asserts nothing -- the way an earlier pin here was satisfied"; \
	       echo "           by sd_CloseSessionManifest()'s invalid-handle GUARD return."; \
	       echo "       (2) There are THREE 'case ...PROCESS_STATE_IDLE:' lines; two are"; \
	       echo "           in other switches (one just returns the string \"IDLE\"), so"; \
	       echo "           this accepts ANY such arm containing the release rather than"; \
	       echo "           assuming which one comes first."; \
	       echo "       WHY A CHOKE POINT: this file has TWELVE assignments of"; \
	       echo "       PROCESS_STATE_IDLE and ONE sd_CloseSessionManifest() call."; \
	       echo "       Three successive fixes each enumerated the exits their author"; \
	       echo "       could see and each list agreed with the previous one and with"; \
	       echo "       nothing else. The IDLE arm is where every exit is dispatched on"; \
	       echo "       the next tick, so a new exit inherits the close without anyone"; \
	       echo "       remembering. Do not replace this with another exit list."; \
	       exit 1; }
	@awk '/if \(SYS_FS_Unmount\(SD_CARD_MANAGER_DISK_MOUNT_NAME\) == 0\)/{f=1;d=0} \
	      f{print; d+=gsub(/\{/,"{"); d-=gsub(/\}/,"}"); if(d==0 && NR>1 && f) exit}' \
	   $(SD_MANAGER_SRC) > /tmp/.sd924_umnt.$$$$; \
	 n=`grep -c 'manifestHandle = SYS_FS_HANDLE_INVALID;' /tmp/.sd924_umnt.$$$$`; \
	 rm -f /tmp/.sd924_umnt.$$$$; \
	 test "$$n" -ge 1 \
	  || { echo "ERROR: the SUCCESSFUL-unmount branch in $(SD_MANAGER_SRC) no longer"; \
	       echo "       releases manifestHandle (#924 round-2 audit HIGH). got $$n."; \
	       echo "       SCOPE MATTERS HERE: this file has several"; \
	       echo "       'manifestHandle = SYS_FS_HANDLE_INVALID;' sites, so the pin"; \
	       echo "       extracts ONLY the 'if (SYS_FS_Unmount(...) == 0) { ... }'"; \
	       echo "       block by brace depth. An unscoped grep would be satisfied by"; \
	       echo "       sd_CloseSessionManifest()'s own clear and assert nothing --"; \
	       echo "       the way an earlier pin here was satisfied by the function's"; \
	       echo "       invalid-handle GUARD return."; \
	       echo "       WHY: SYS_FS_Unmount clears inUse for every file object on the"; \
	       echo "       disk, but ONLY on success (sys_fs.c:725-731). A handle retained"; \
	       echo "       past that point is stale, its slot is already back, and"; \
	       echo "       SYS_FS_FileClose refuses it on the inUse==false guard"; \
	       echo "       (sys_fs.c:923-927) -- so sd_OpenSessionManifest would decline a"; \
	       echo "       manifest for every later session. Bounded leak -> permanent"; \
	       echo "       feature loss, which is worse than the defect the retention fixed."; \
	       exit 1; }
	@# ⛔ #1124 r16: RETARGETED. The body moved to
	@# sd_OpenSessionManifest(); at r16 that body lived in a separate
	@# ...Attempt() function behind a wrapper, and r17 reverted that split, so
	@# the anchor has moved twice. Each time the emptiness check below caught
	@# it rather than letting the pin pass while measuring nothing -- which is
	@# the whole reason it was added. Retargeting is the fix; weakening the
	@# check is not.
	@awk '/^static void sd_OpenSessionManifest\(void\) \{/{f=1} f{print} f&&/^\}/{exit}' \
	   $(SD_MANAGER_SRC) > /tmp/.sd924_open.$$$$; \
	 test -s /tmp/.sd924_open.$$$$ \
	  || { echo "ERROR: the close-before-open pin extracted an EMPTY body from"; \
	       echo "       $(SD_MANAGER_SRC) (#1124 r16). Its awk anchor names"; \
	       echo "       sd_OpenSessionManifest(void); if that is renamed or"; \
	       echo "       reshaped the pin measures NOTHING, which is the one way a"; \
	       echo "       position pin passes while blind."; \
	       rm -f /tmp/.sd924_open.$$$$; exit 1; }; \
	 cls=`grep -n 'SYS_FS_FileClose(' /tmp/.sd924_open.$$$$ | head -1 | cut -d: -f1`; \
	 opn=`grep -n 'SYS_FS_FileOpen(' /tmp/.sd924_open.$$$$ | head -1 | cut -d: -f1`; \
	 rm -f /tmp/.sd924_open.$$$$; \
	 test -n "$$cls" && test -n "$$opn" && test "$$cls" -lt "$$opn" \
	  || { echo "ERROR: sd_OpenSessionManifest() in $(SD_MANAGER_SRC) no longer retries"; \
	       echo "       a surviving close BEFORE opening (#924 round-2 finding 4)."; \
	       echo "       Position pin: a SYS_FS_FileClose( must precede the"; \
	       echo "       SYS_FS_FileOpen( that assigns manifestHandle."; \
	       echo "       got: first close at line $$cls, first open at line $$opn."; \
	       echo "       Without it the open OVERWRITES a handle kept for retry, which"; \
	       echo "       is where a pending leak becomes a permanent one -- and the"; \
	       echo "       leak stops being bounded at one slot for the whole boot."; \
	       exit 1; }
	@# r21: renamed to sd_InspectManifestPathOverwritable when it stopped
	@# answering a yes/no question -- it now returns sd_InspectResult, so its
	@# three answers (ours / not ours / could not tell) are in the value.
	@test $$(grep -c 'sd_InspectManifestPathOverwritable(' $(SD_MANAGER_SRC)) -ge 3 \
	  || { echo "ERROR: $(SD_MANAGER_SRC) calls sd_InspectManifestPathOverwritable fewer"; \
	       echo "       than 3 times (its own definition plus 2 call sites: the primary"; \
	       echo "       manifest path and the collision fallback path). #924's"; \
	       echo "       post-merge audit defect 1 (round 2) requires BOTH candidate"; \
	       echo "       paths checked before a truncating SYS_FS_FILE_OPEN_WRITE --"; \
	       echo "       checking only the primary leaves the fallback name as a second"; \
	       echo "       undefended way to destroy an unrelated file."; \
	       exit 1; }
	@grep -q 'SdManifest_FirstLineLooksLikeManifest' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: $(SD_MANAGER_SRC) no longer inspects an existing file's first"; \
	       echo "       line through SdManifest_FirstLineLooksLikeManifest (#924"; \
	       echo "       post-merge audit, defect 1). Without it, a manifest open would"; \
	       echo "       truncate whatever already sits at the manifest path, no matter"; \
	       echo "       what it is."; \
	       exit 1; }
	@test $$(grep -c 'SdManifest_FreshFileAccounting(' $(SD_MANAGER_SRC)) -ge 2 \
	  || { echo "ERROR: $(SD_MANAGER_SRC) calls SdManifest_FreshFileAccounting fewer"; \
	       echo "       than 2 times. OPEN_FILE must reset currentFileBytes/"; \
	       echo "       fileCrcRunning through it at BOTH places a new file becomes"; \
	       echo "       current -- the normal open, and an ABORTED rotation-open (the"; \
	       echo "       one #924's post-merge audit defect 3 found missing: without"; \
	       echo "       it, UNMOUNT_DISK's unconditional manifest line for the new,"; \
	       echo "       empty file it just closed carries the OLD file's byte count"; \
	       echo "       and CRC instead). If a real refactor legitimately drops one"; \
	       echo "       call site, re-derive whether the abort arm still resets before"; \
	       echo "       lowering this count."; \
	       exit 1; }
	@# ⛔ #1124 r11 finding 3: the #924 manifest gate must read a SNAPSHOT of
	@# gWriteSessionIsStreamingLog taken in the #782 critical section, never the
	@# live global.
	@#
	@# SCPI is priority 7 and the SD task 5, so a SYST:STR:STOP landing after
	@# that critical section clears the global -- and the gate sits ~200 lines
	@# below it, past the header SYS_FS_FileWrite. Reading the global there
	@# means a session that DID open its first stream file and write its header
	@# silently gets no manifest. openAborted already covers a STOP arriving
	@# BEFORE the section; this covers the window after it. The adjacent header
	@# write (openNeedsStreamHeader) has always snapshotted for exactly this
	@# reason -- the manifest gate just had not followed suit.
	@#
	@# COUNT BEFORE POSITION. The count is what makes the position meaningful:
	@# with exactly one assignment and exactly one use, "the assignment is
	@# inside the critical section and the use is after it" describes THE pair,
	@# not merely some pair. Pinning order alone would pass a second, live read
	@# added anywhere.
	@#
	@# AND THE ASSIGNMENT IS PINNED BY ITS EXACT FORM, both sides. A mutant
	@# measured during this pin's own development proves why: with
	@# `bool openIsStreamingLog = openNeedsStreamHeader;` the count is still 1,
	@# the order still holds and no live global is read in the success arm --
	@# every weaker arm of this guard passes -- yet openNeedsStreamHeader is
	@# ALSO gated on gSdRotating, false for the session's FIRST file, so the
	@# manifest would never open at all. A position-and-count pin cannot see
	@# which value it counted; only the exact form can.
	@#
	@# ⚠ ORDER, NOT LINE NUMBERS. `-fpreprocessed -E` deletes comment LINES
	@# (6406 -> 3589 here), so absolute numbering does NOT survive it; the
	@# existing "preserves the geometry" note above is about continuation lines
	@# WITHIN a statement, which is a different claim. Relative order does
	@# survive -- the preprocessor never reorders code -- and relative order is
	@# all this needs.
	@#
	@# A missing anchor FAILS. If the #782 critical section is refactored away
	@# this cannot evaluate its invariant, and "could not evaluate" must not
	@# read as "holds" (the third-state lesson this file's -Wall gate records).
	@#
	@# EACH FAILURE MODE EMITS ITS OWN FIRST `ERROR:` LINE, deliberately.
	@# pin1124_mutate.sh matches on the FIRST ^ERROR line, so one shared
	@# message would let every r11 mutant satisfy the same substring -- proving
	@# only that SOMETHING fired, never that the right arm did. A control that
	@# matches on both sides is not a control.
	@#
	@# ⚠ And the checks below are shell `if`s inside ONE backslash-continued
	@# command, so they carry NO inline comments: the continuation joins every
	@# line, and a `#` anywhere in it would comment out all the checks that
	@# follow. Explanation belongs here, above the command, not inside it.
	@$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null > /tmp/.sd1124r11.$$$$; \
	 n_snap=`grep -cF 'bool openIsStreamingLog = gWriteSessionIsStreamingLog;' /tmp/.sd1124r11.$$$$`; \
	 n_use=`grep -c 'if (openIsStreamingLog' /tmp/.sd1124r11.$$$$`; \
	 ord=`awk '/taskENTER_CRITICAL/{e=NR} \
	           /openAborted = \(gpSDCardSettings->mode/{a=NR; enter=e} \
	           /bool openIsStreamingLog *=/{s=NR} \
	           /taskEXIT_CRITICAL/{if(a&&!x)x=NR} \
	           /if \(openIsStreamingLog/{g=NR} \
	           END{if(!a||!enter||!x){print "ANCHOR"; exit} \
	               if(!s||!g){print "PARTIAL"; exit} \
	               print (enter<s && s<x && x<g) ? "OK" : "ORDER"}' \
	          /tmp/.sd1124r11.$$$$`; \
	 stale=`awk '/openAborted = \(gpSDCardSettings->mode/{a=1} \
	             a&&/taskEXIT_CRITICAL/{x=1} \
	             x&&/if \(openIsStreamingLog/{exit} \
	             x&&/gWriteSessionIsStreamingLog/{c++} \
	             END{print c+0}' /tmp/.sd1124r11.$$$$`; \
	 rm -f /tmp/.sd1124r11.$$$$; \
	 if [ "$$ord" = ANCHOR ]; then \
	   echo "ERROR: #1124 r11's snapshot invariant was NOT EVALUATED -- the #782"; \
	   echo "       critical section or the #924 gate is no longer where this guard"; \
	   echo "       can find it in $(SD_MANAGER_SRC)."; \
	   echo "       'Could not evaluate' must never read as 'holds'. Re-derive the"; \
	   echo "       anchors and this guard together."; \
	   exit 1; fi; \
	 if [ "$$n_snap" -ne 1 ]; then \
	   echo "ERROR: #1124 r11's latch snapshot is missing or not in its exact form"; \
	   echo "       in $(SD_MANAGER_SRC) (found $$n_snap, expected exactly 1 of"; \
	   echo "       'bool openIsStreamingLog = gWriteSessionIsStreamingLog;')."; \
	   echo "       BOTH SIDES are pinned: a snapshot of openNeedsStreamHeader sits"; \
	   echo "       in the right place with the right count and still breaks the"; \
	   echo "       feature outright -- that one is ALSO gated on gSdRotating, which"; \
	   echo "       is false for the session's FIRST file, so no manifest would ever"; \
	   echo "       open. Measured as a surviving mutant; hence the exact-form key."; \
	   exit 1; fi; \
	 if [ "$$n_use" -ne 1 ]; then \
	   echo "ERROR: the #924 manifest gate in $(SD_MANAGER_SRC) no longer reads the"; \
	   echo "       openIsStreamingLog snapshot (found $$n_use 'if (openIsStreamingLog',"; \
	   echo "       expected exactly 1) -- #1124 r11."; \
	   echo "       Reading the live global here is the defect itself: SCPI clears it"; \
	   echo "       at priority 7 while this task runs at 5, so a session that opened"; \
	   echo "       its first stream file would silently get no manifest."; \
	   exit 1; fi; \
	 if [ "$$ord" != OK ]; then \
	   echo "ERROR: #1124 r11's latch snapshot is taken OUTSIDE the #782 critical"; \
	   echo "       section in $(SD_MANAGER_SRC) (order check: $$ord)."; \
	   echo "       Required: taskENTER_CRITICAL < snapshot < taskEXIT_CRITICAL <"; \
	   echo "       the #924 gate. Outside it, the snapshot can be taken after a"; \
	   echo "       priority-7 SYST:STR:STOP has already cleared the latch, which is"; \
	   echo "       the exact race the snapshot exists to close."; \
	   exit 1; fi; \
	 if [ "$$stale" -ne 0 ]; then \
	   echo "ERROR: a LIVE gWriteSessionIsStreamingLog read is back in the OPEN_FILE"; \
	   echo "       success arm of $(SD_MANAGER_SRC) ($$stale found between the #782"; \
	   echo "       critical section and the #924 gate) -- #1124 r11."; \
	   echo "       Everything in that arm must use the snapshot; the global is"; \
	   echo "       clearable by SCPI at priority 7 while this task runs at 5."; \
	   exit 1; fi
	@# ⛔ #1124 r14: THE DELIMITER GUARD COVERS THE WHOLE RECORDED PATH.
	@# r13 put the configured DIRECTORY into every recorded name, which moved
	@# this guard's scope without moving the guard. SD_ValidatePathParam rejects
	@# control characters, backslash and colon -- but NOT a comma -- so
	@# SD:DIR "trial,1" was accepted and the line became
	@#     trial,1/exp.csv,20480,0x1A2B3C4D
	@# four fields where the format has three: a parser reads the name as
	@# "trial", the bytes as "1/exp.csv" and the CRC as "20480". A well-formed
	@# LOOKING lie, not a truncation.
	@#
	@# BOTH arms are pinned. The directory arm is the finding; the file arm is
	@# the pre-existing half, and dropping it while keeping the other would be
	@# the same defect mirrored. The bucket segment needs no arm -- it is
	@# generated as "P%03u" and cannot carry a delimiter -- so these two are
	@# between them the whole user-controlled surface of the recorded path.
	@#
	@# Comments stripped and the text flattened before matching, for the two
	@# reasons this file has now recorded twice: the removed names are still
	@# NAMED in nearby comments, and `-E` preserves the geometry so a wrapped
	@# call is invisible to a line-based grep.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr '\n' ' '`; \
	 for f in directory file; do \
	   printf '%s' "$$pp" \
	     | grep -qE "strpbrk\(gpSDCardSettings->$$f, *\",?.?.?\"\)|strpbrk\(gpSDCardSettings->$$f," \
	    || { echo "ERROR: $(SD_MANAGER_SRC)'s manifest-open guard no longer scans"; \
	         echo "       gpSDCardSettings->$$f for a manifest delimiter (#1124 r14)."; \
	         echo "       Since r13 the recorded name is the FULL path, so a ',' in"; \
	         echo "       EITHER the directory or the file produces a line with four"; \
	         echo "       fields instead of three -- which parses, wrongly, rather"; \
	         echo "       than failing. Both arms are required."; \
	         exit 1; }; \
	 done
	@# ⛔ #1124 r13 / OPERATOR ITEM 8 = B: THE RULING'S TWO HALVES, PINNED
	@# TOGETHER, because either one alone is the r11 defect again.
	@#
	@# Ruled 2026-10-27 (issuecomment-6450419546): record every file by its FULL
	@# path, and drop the P###-folder-name refusal. r11 recorded names RELATIVE
	@# to SD:DIR while retrieval ALSO strips SD:DIR, so the two strips composed
	@# into a different file -- which is what the refusal was guarding. Full
	@# paths mean exactly ONE strip, so the round trip is the identity for every
	@# directory and there is nothing left to refuse.
	@#
	@# Keeping the refusal AND full paths would merely be redundant; keeping the
	@# refusal and RELATIVE paths is r11; dropping the refusal while leaving
	@# relative paths is the defect with its guard removed. Only the pair is
	@# correct, so all three pins live in one block.
	@#
	@# Comments are stripped with `-fpreprocessed -E` before matching, because
	@# both removed names are still NAMED in the explanatory comments at each
	@# former site -- a bare literal grep would read those as live calls.
	@#
	@# ⚠ AND THE PREPROCESSED TEXT IS FLATTENED (`tr`), because `-E` strips
	@# comments but PRESERVES THE GEOMETRY: the record call wraps after
	@# `sizeof(line),` so the argument sits on the NEXT line, and grep is
	@# line-based. The unflattened form of this pin failed on correct source --
	@# measured, not hypothetical.
	@pp=`$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr '\n' ' '`; \
	 printf '%s' "$$pp" | grep -q 'SdManifest_FormatLine(line, sizeof(line),' \
	  || { echo "ERROR: $(SD_MANAGER_SRC) no longer formats the manifest line the"; \
	       echo "       way this pin reads it (#1124 r13) -- re-read the record site"; \
	       echo "       before trusting the two checks below."; \
	       exit 1; }; \
	 printf '%s' "$$pp" | grep -qE 'SdManifest_FormatLine\(line, sizeof\(line\),[[:space:]]*gSDCardData\.filePath' \
	  || { echo "ERROR: $(SD_MANAGER_SRC) does not record the FULL path (#1124"; \
	       echo "       r13, operator item 8 = B). sd_AppendManifestLine must pass"; \
	       echo "       gSDCardData.filePath to SdManifest_FormatLine. Recording a"; \
	       echo "       name relative to SD:DIR makes retrieval strip the directory"; \
	       echo "       TWICE, which opens a different file -- and the refusal that"; \
	       echo "       used to cover that is gone, by ruling."; \
	       exit 1; }; \
	 printf '%s' "$$pp" | grep -q 'SdManifest_RelativeName(' \
	  && { echo "ERROR: $(SD_MANAGER_SRC) calls SdManifest_RelativeName again"; \
	       echo "       (#1124 r13). The record side must not slice the configured"; \
	       echo "       directory at all; see the full-path pin above."; \
	       exit 1; } || true
	@for f in $(SD_MANAGER_SRC) $(SD_BENCH_SRC); do \
	   $(CC) -fpreprocessed -E $$f 2>/dev/null \
	     | grep -q 'SdManifest_DirShadowsBucketName(' \
	    && { echo "ERROR: $$f calls SdManifest_DirShadowsBucketName again (#1124"; \
	         echo "       r13). The bucket-name refusal was DROPPED by ruling -- the"; \
	         echo "       ambiguity it guarded is removed at source by recording"; \
	         echo "       full paths, so re-adding it would refuse a configuration"; \
	         echo "       that now works."; \
	         exit 1; } || true; \
	 done
	@# ⛔ Part 2 of 2: the test MODELS SD_StripConfiguredDir, because
	@# SCPIStorageSD.c is not host-compilable. Pin the two lines the model's
	@# fidelity rests on -- the prefix compare and the separator-run skip -- so
	@# the real function cannot drift into something the model no longer mirrors
	@# while every assertion in the suite stays green.
	@grep -q 'strncmp(p, directory, dirLen) != 0 || p\[dirLen\] != ' $(SD_BENCH_SRC) \
	  || { echo "ERROR: SD_StripConfiguredDir's prefix compare in $(SD_BENCH_SRC)"; \
	       echo "       changed shape. test_924_sd_manifest.c models that function to"; \
	       echo "       test the record->retrieve round trip; re-derive the model"; \
	       echo "       (strip_configured_dir_model) before trusting those results."; \
	       exit 1; }
	@# ⛔ #1124 r12 finding 1: the manifest's OCCUPANCY CEILING.
	@# The manifest is always created in the PARENT, never in the session's #689
	@# bucket, so once a session rolls into P001 nothing consults the parent's
	@# file count again and one manifest per session accumulates with no ceiling
	@# -- walking the parent's FatFs entry count back toward the O(directory
	@# size) create wedge #689 exists to escape.
	@#
	@# Pinned on the JOINED preprocessed text, deliberately. The `true` that
	@# selects files-only counting sits on a CONTINUATION line, and `cc -E`
	@# preserves that geometry (this file records the measurement), so no
	@# line-oriented grep can see the argument and the call together. Joining is
	@# the right instrument for an argument spanning lines -- what is wrong is
	@# ASSUMING the preprocessor already joined it.
	@#
	@# filesOnly is pinned as part of the call, not just the call: keying on the
	@# call alone would pass `false`, and `false` counts the bucket
	@# SUBDIRECTORIES too. Bucket 0 IS the parent, so the combined count is
	@# already ~MAX_DIR_FILES before the first bucket exists -- the guard would
	@# refuse every manifest from the moment bucketing began. That is not a
	@# ceiling, it is switching the feature off, and it would look like a
	@# working guard.
	@$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr -s '[:space:]' ' ' \
	  | grep -qE 'CountDirEntries\( *gpSDCardSettings->directory, *SD_CARD_MANAGER_MAX_DIR_FILES, *true' \
	  || { echo "ERROR: $(SD_MANAGER_SRC) no longer bounds manifest creation by the"; \
	       echo "       configured directory's FILE occupancy (#1124 r12 finding 1)."; \
	       echo "       Expected CountDirEntries(<directory>, MAX_DIR_FILES, true, ...)"; \
	       echo "       in sd_OpenSessionManifest. Note the THIRD argument: with"; \
	       echo "       false it counts bucket subdirectories too, and since bucket 0"; \
	       echo "       IS the parent that count is already ~MAX_DIR_FILES before any"; \
	       echo "       bucket exists -- the guard would then refuse EVERY manifest"; \
	       echo "       while still looking like it worked."; \
	       exit 1; }
	@# And the mode itself must still exist in the signature: without the
	@# parameter there is no files-only count to ask for, and the guard above
	@# would not compile -- but a default-valued or reordered parameter could
	@# compile and silently mean something else.
	@$(CC) -fpreprocessed -E $(SD_MANAGER_SRC) 2>/dev/null | tr -s '[:space:]' ' ' \
	  | grep -qE 'static uint32_t CountDirEntries\(const char\* dirPath, uint32_t cap, bool filesOnly, bool\* pFsError\)' \
	  || { echo "ERROR: CountDirEntries' signature in $(SD_MANAGER_SRC) changed."; \
	       echo "       #1124 r12 finding 1's occupancy guard needs the filesOnly"; \
	       echo "       mode, and the parent's entry budget has separate file and"; \
	       echo "       subdirectory terms that a combined count cannot separate."; \
	       echo "       Re-derive the guard with the signature."; \
	       exit 1; }
	@# The prefix the guard must match is the one buckets are NAMED with, so the
	@# test is handed the macro's real value rather than a hand-copied copy. Read
	@# from sd_card_manager.h -- where #1124 r11 moved it so the setter can see
	@# it. Extraction failing is FATAL, never a default: a guard checked against
	@# the wrong prefix would pass while covering nothing.
	@test -n '$(SD_BUCKET_PREFIX)' \
	  || { echo "ERROR: could not read SD_CARD_MANAGER_BUCKET_PREFIX out of"; \
	       echo "       $(SD_MGR_HDR). test_924_sd_manifest.c needs the REAL"; \
	       echo "       prefix (#1124 r11 finding 4) -- a hand-copied or defaulted"; \
	       echo "       value would let the bucket-name guard be checked against a"; \
	       echo "       string the firmware does not use. The test also carries an"; \
	       echo "       #error for the same reason, so neither half can default."; \
	       exit 1; }
	@# ⚠ HONEST SCOPE OF THAT GUARD: gen_1029_log_budget.py reads the SAME macro
	@# out of the SAME header and runs as an earlier build prerequisite, so for
	@# a rename or a removal IT aborts first and this never gets to speak. This
	@# is a fail-closed BACKSTOP, not an independently reachable arm, and
	@# pin1124_mutate.sh cannot demonstrate it firing -- stated here rather than
	@# left to look like a proven check. What R16 DOES prove is the other
	@# direction: an indented #define still extracts, because this sed now
	@# tolerates leading whitespace exactly as that generator's parser does. The
	@# two disagreeing is what would turn a harmless reformat into a build
	@# failure blaming the prefix.
	@# ⛔⛔ #1124 r17: INVALIDATE BEFORE TRUNCATE. r16 cleaned up AFTER a refusal
	@# and the audit found two windows that cannot reach: a STOP between the
	@# truncating open and the manifest call (the function never runs), and a
	@# SUCCESS that left the OTHER candidate name standing. Both are gone by
	@# construction now -- ONE name, removed BEFORE the data file is truncated --
	@# so these pins assert the new structure, and r16's PIN B (no bare `return;`
	@# in an attempt function) and PIN D (both candidate names swept) are DELETED
	@# rather than weakened: the attempt/wrapper split and the second candidate no
	@# longer exist, and a pin asserting a property the design dropped is the
	@# prose-satisfied guard this very recipe removed three of.
	@# PIN A -- the invalidation is called, and BEFORE the truncating open. A
	@# position pin, because calling it afterwards would delete the record of data
	@# this session just wrote. Scoped to the OPEN_FILE write arm.
	@awk '/\(SYS_FS_FILE_OPEN_WRITE_PLUS\)\)/{print NR": MARK_OPEN"} /sd_TargetSafeToOpenForWrite\(gSDCardData.filePath\)/{print NR": MARK_INV"}' \
	     $(SD_MANAGER_SRC) > /tmp/.sd1124_ord.$$$$; \
	 inv=`grep -m1 MARK_INV /tmp/.sd1124_ord.$$$$ | cut -d: -f1`; \
	 opn=`grep -m1 MARK_OPEN /tmp/.sd1124_ord.$$$$ | cut -d: -f1`; \
	 rm -f /tmp/.sd1124_ord.$$$$; \
	 test -n "$$inv" && test -n "$$opn" && test "$$inv" -lt "$$opn" \
	  || { echo "ERROR: the session manifest is not invalidated BEFORE the data file"; \
	       echo "       is truncated (#1124 r17 PIN A)."; \
	       echo "         sd_TargetSafeToOpenForWrite() at line $$inv"; \
	       echo "         the WRITE_PLUS open at line        $$opn"; \
	       echo "       The open is FA_CREATE_ALWAYS, so from that instant any"; \
	       echo "       manifest describing this name is wrong. Invalidating after it"; \
	       echo "       -- or not at all -- leaves a record that VALIDATES and"; \
	       echo "       describes bytes that are gone, which is worse than none."; \
	       echo "       An empty line number means the call or the open was renamed."; \
	       exit 1; }
	@# ⛔ PIN A2 -- INVERTED AT r18, and the inversion is the finding. r17 pinned
	@# that the invalidation was gated on isSessionFirstOpen. That gate was a PROXY
	@# for "do not delete our own live manifest", and the proxy failed where the
	@# two come apart: rotation reaches the SAME truncating open, and its
	@# existing-target search can land on a previous session's first file, which
	@# has a manifest of its own. So the gate is GONE and this pin now asserts its
	@# ABSENCE plus the real discriminator -- IDENTITY, keyed on the target path.
	@n=`grep -c 'sd_TargetSafeToOpenForWrite(gSDCardData.filePath)' $(SD_MANAGER_SRC)`; \
	 g=`grep -B6 'sd_TargetSafeToOpenForWrite(gSDCardData.filePath)' $(SD_MANAGER_SRC) \
	    | grep -c 'if (isSessionFirstOpen)'`; \
	 test "$$n" -eq 1 && test "$$g" -eq 0 \
	  || { echo "ERROR: the manifest invalidation is not keyed on the TARGET path, or"; \
	       echo "       a first-open gate came back (#1124 r18 PIN A2)."; \
	       echo "         calls keyed on gSDCardData.filePath: $$n (must be 1)"; \
	       echo "         isSessionFirstOpen gates above it:   $$g (must be 0)"; \
	       echo "       EVERY truncating open must invalidate ITS OWN target's"; \
	       echo "       manifest. A first-open gate skips rotation, whose target can"; \
	       echo "       be a previous session's first file -- the r17 defect."; \
	       exit 1; }
	@# PIN F -- A FAILED INVALIDATION REFUSES THE TRUNCATION. r17 logged the failure
	@# and truncated anyway, which is fail-OPEN on the one step that exists to stop
	@# a stale record. The refusal works by leaving the handle INVALID so the
	@# existing failed-open arm runs, so what is pinned is that the INVALID
	@# assignment sits between the check and the open.
	@# #1366: as PIN 6, the check may be an `||` operand after the default-name
	@# walk's refusal flag; an `&&` operand (which could skip it) does not match.
	@awk '/(if \(|\|\| )!sd_TargetSafeToOpenForWrite/{a=NR} \
	      /gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;/{if(a&&!b)b=NR} \
	      /\(SYS_FS_FILE_OPEN_WRITE_PLUS\)\)/{if(a&&!c)c=NR} \
	      END{print a" "b" "c}' $(SD_MANAGER_SRC) > /tmp/.sd1124_ref.$$$$; \
	 read a b c < /tmp/.sd1124_ref.$$$$; rm -f /tmp/.sd1124_ref.$$$$; \
	 test -n "$$a" && test -n "$$b" && test -n "$$c" \
	   && test "$$a" -lt "$$b" && test "$$b" -lt "$$c" \
	  || { echo "ERROR: a failed manifest invalidation no longer refuses the"; \
	       echo "       truncation (#1124 r18 PIN F)."; \
	       echo "         check at $$a, handle-INVALID at $$b, WRITE_PLUS open at $$c"; \
	       echo "       All three must be present in that order. If the refusal is"; \
	       echo "       gone, a .mfst that cannot be removed (read-only, FR_DENIED)"; \
	       echo "       is logged and the data is truncated beside it anyway."; \
	       exit 1; }
	@# PIN G -- the SETTER rejects a name FatFs would normalise. "exp.csv." opens and
	@# truncates exp.csv while every derived name keeps the dot, so the manifest
	@# goes to exp.csv..mfst and exp.csv's own record is neither invalidated nor
	@# written. Pinned in the VALIDATOR, which is the narrowest place that closes it.
	@# #1386 moved the validator's body to Util/SdOperand.h (SdOperand_ValidatePath;
	@# SD_ValidatePathParam is now a one-line wrapper, pinned by
	@# check_1386_operand_wiring.py), so this reads it there.
	@awk '/^static inline bool SdOperand_ValidatePath/{f=1} f{print} f&&/^\}/{exit}' \
	     $(FW_UTIL)/SdOperand.h > /tmp/.sd1124_val.$$$$; \
	 test -s /tmp/.sd1124_val.$$$$ \
	   && grep -q "p\[i - 1u\] == '\.' || p\[i - 1u\] == ' '" /tmp/.sd1124_val.$$$$ \
	  || { echo "ERROR: SdOperand_ValidatePath no longer rejects a path segment that"; \
	       echo "       FatFs would normalise (#1124 r18 PIN G) -- a trailing '.' or"; \
	       echo "       ' '. Without it, 'exp.csv.' truncates exp.csv while the"; \
	       echo "       manifest name keeps the dot, so the data file's real record"; \
	       echo "       is left stale and the new one lands at a name nothing reads."; \
	       echo "       An empty extraction means the function was renamed."; \
	       rm -f /tmp/.sd1124_val.$$$$; exit 1; }; \
	 rm -f /tmp/.sd1124_val.$$$$
	@# PIN C -- the unlink stays gated on the create path's own predicate, and the
	@# predicate stays able to say no. Unchanged from r16; still the check that
	@# keeps this from deleting a user file that occupies the manifest name.
	@#
	@# ⛔ r20, TWO updates, and the first one broke this recipe before it was
	@# noticed: the signature gained a FAULT out-param, so BOTH the awk range
	@# and the call pattern had to move with it. An awk range that no longer
	@# matches extracts NOTHING, and the `test -s` non-vacuity arm is the only
	@# reason that surfaced as a failure instead of a pass.
	@# Why the out-param: the predicate's `false` used to mean both "not a
	@# manifest" (safe -- leave it) and "could not tell" (a fault -- refuse),
	@# and this function picked the first meaning and returned TRUE, i.e.
	@# permission to truncate. r19's findings at :2246/:2249. The coupling this
	@# pin asserts is unchanged -- the unlink is still gated on the create
	@# path's own predicate -- it now also honours WHICH answer it got.
	@# ⛔ r21, THE THIRD update to this recipe, for the same reason as the
	@# first: the signature moved again. The out-param is gone -- the predicate
	@# now RETURNS sd_InspectResult, so the fault is in the value and a caller
	@# cannot reach the permissive answer by ignoring an argument. The range
	@# pattern, the callee name and the refusal spelling all move with it.
	@#
	@# The coupling this pin asserts is still the same one: the unlink is gated
	@# on the create path's OWN predicate, so the two cannot disagree about what
	@# is ours to destroy. What it additionally pins now is that the FAULT arm
	@# is distinguished -- `switch` with an explicit SD_INSPECT_FAULT case --
	@# because collapsing it back onto the permissive arm is precisely r19's
	@# :2249 defect.
	@# ⛔⛔ r21: THE FAULT ARM IS SLICED, not grepped for in the whole function
	@# -- mutant R23 proved the difference. Asking whether
	@# `return SD_INSPECT_FAULT;` appears ANYWHERE in this function is satisfied
	@# by the STAT-fault arm near the top, so deleting the switch's FAULT
	@# refusal (letting a fault fall through to the unlink, which is r19's
	@# :2249 defect exactly) left the pin GREEN. Grep-presence inside a
	@# function slice is satisfied by any arm, so it cannot see WHICH arm lost
	@# its refusal. The awk below reads only the FAULT case's own body, from
	@# `case SD_INSPECT_FAULT:` to the next `case`, and requires the refusal
	@# THERE. Same lesson as PIN 11: check that the thing which DECIDES
	@# decides, not that something similar exists nearby.
	@awk '/^static sd_InspectResult sd_RemoveStaleManifestAt\(const char \*path\) \{/{f=1} f{print} f&&/^\}/{exit}' \
	     $(SD_MANAGER_SRC) > /tmp/.sd1124_rm.$$$$; \
	 test -s /tmp/.sd1124_rm.$$$$ \
	   && grep -q 'sd_InspectManifestPathOverwritable(path)' /tmp/.sd1124_rm.$$$$ \
	   && grep -q 'SYS_FS_FileDirectoryRemove(path)' /tmp/.sd1124_rm.$$$$ \
	   && awk '/case SD_INSPECT_FAULT:/{f=1;next} f&&/case /{exit} \
	           f&&/return SD_INSPECT_FAULT;/{ok=1;exit} END{exit ok?0:1}' \
	          /tmp/.sd1124_rm.$$$$ \
	  || { echo "ERROR: sd_RemoveStaleManifestAt() no longer gates its unlink on the"; \
	       echo "       create path's predicate, or stopped distinguishing the"; \
	       echo "       FAULT answer (#1124 r17 PIN C, r21 update)."; \
	       rm -f /tmp/.sd1124_rm.$$$$; exit 1; }; \
	 rm -f /tmp/.sd1124_rm.$$$$
	@# PIN E -- a DIRECTORY is refused, and refused BEFORE the fsize==0 shortcut.
	@# ORDER IS THE WHOLE PIN: a directory stats with fsize == 0, so a check placed
	@# after that early `return true` never runs. The predicate was written to
	@# guard an open-for-write, where saying yes about a directory is harmless;
	@# r16 reused it to guard an UNLINK, where SYS_FS_FileDirectoryRemove removes
	@# directories too. Reusing a predicate is only sound where the guarded ACTION
	@# is the same.
	@# ⛔ r20: signature updated with the FAULT out-param. Third awk range on
	@# this row to need that, which is the cost of keying an extraction on a
	@# full signature -- precise, and it moves with every parameter change. Each
	@# one failed LOUDLY via its non-vacuity arm rather than measuring nothing,
	@# which is the only reason a signature change is a nuisance here instead of
	@# a silent hole.
	@awk '/^static sd_InspectResult sd_InspectManifestPathOverwritable\(const char \*path\) \{/{f=1} f{print} f&&/^\}/{exit}' \
	     $(SD_MANAGER_SRC) > /tmp/.sd1124_safe.$$$$; \
	 d=`grep -n 'SYS_FS_ATTR_DIR' /tmp/.sd1124_safe.$$$$ | head -1 | cut -d: -f1`; \
	 z=`grep -n 'st.fsize == 0u' /tmp/.sd1124_safe.$$$$ | head -1 | cut -d: -f1`; \
	 rm -f /tmp/.sd1124_safe.$$$$; \
	 test -n "$$d" && test -n "$$z" && test "$$d" -lt "$$z" \
	  || { echo "ERROR: sd_InspectManifestPathOverwritable() does not refuse a DIRECTORY"; \
	       echo "       before its zero-size shortcut (#1124 r17 PIN E)."; \
	       echo "         SYS_FS_ATTR_DIR check at line $$d"; \
	       echo "         'st.fsize == 0u' shortcut at  $$z"; \
	       echo "       A directory stats with fsize == 0 and would take the"; \
	       echo "       shortcut, so a later check is dead and the unlink it guards"; \
	       echo "       can remove a DIRECTORY. An empty line number means one of"; \
	       echo "       the two was renamed and this pin measures nothing."; \
	       exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -DFW_SD_BUCKET_PREFIX='$(SD_BUCKET_PREFIX)' -o $(MANIFEST_BIN) test_924_sd_manifest.c $(FW_UTIL)/CRC32.c

$(BENCH_BIN): test_943_bench_stall_bound.c test_framework.h $(SD_BENCH_SRC) $(RECIPES)
	@grep -qE '^#define[[:space:]]+SCPI_SD_BENCH_STALL_TIMEOUT_MS[[:space:]]+10000U[[:space:]]*$$' $(SD_BENCH_SRC) \
	  || { echo "ERROR: SCPI_SD_BENCH_STALL_TIMEOUT_MS is no longer '10000U' in $(SD_BENCH_SRC)."; \
	       echo "       Update FW_STALL_TIMEOUT_MS in test_943_bench_stall_bound.c and re-derive its numbers."; \
	       exit 1; }
	@# ⛔ #756 item 4 -> A (operator 2026-10-25): THIS PIN'S POLARITY IS INVERTED
	@# from what it was. It used to assert the presence WAIT existed and that it
	@# pumped USB before delaying (while < pump < delay). The wait is withdrawn,
	@# so that pin is not merely obsolete -- deleting it would leave the NEW
	@# invariant unguarded, and the new invariant is the safety-relevant one:
	@#
	@#   SCPI_CheckSDCardPresent() MUST NOT BLOCK.
	@#
	@# Over USB this function runs ON the USB task. A 500 ms park there filled
	@# the ring, blocked the encoder and overflowed the sample pool: ACQUIRED
	@# SAMPLES LOST. Pumping inside the wait divided the window by 20 and left
	@# the defect the same KIND, which is what the round-3 HIGH said. So the
	@# thing worth pinning is the absence of any wait, not the shape of one.
	@#
	@# ⚠ READ ON COMMENT-STRIPPED SOURCE, scoped to this ONE function.
	@#   - Stripped, because the call site necessarily EXPLAINS the withdrawn
	@#     wait, and that prose contains the words "while", "delay" and
	@#     "UsbCdc_PumpWrite". Measured: the raw count was 1 and the code count
	@#     0, the single hit being the word "while" in the new explanation. A
	@#     raw-text pin here would be re-broken by every future author who
	@#     documents WHY the wait is gone -- i.e. by doing the right thing.
	@#   - Scoped, because other functions in this file delay legitimately
	@#     (SD:BENCHmark's stall loop below is one), so a file-wide absence
	@#     check would be false on correct code.
	@#   - And the awk anchor matches the FULL SIGNATURE, not a name prefix.
	@#     Measured: with a prefix anchor, renaming the function to
	@#     SCPI_CheckSDCardPresentX STILL MATCHED, so the extraction still
	@#     succeeded and the vacuity guard below could never fire. An
	@#     unanchored pattern makes its own guard unreachable, and the mutant
	@#     that was supposed to prove the guard is what exposed it.
	@$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null \
	   | awk '/^static bool SCPI_CheckSDCardPresent\(scpi_t \*context\) \{$$/{f=1} f{print} f&&/^\}/{exit}' \
	   > /tmp/.sd756_fn.$$$$; \
	 n=`grep -c . /tmp/.sd756_fn.$$$$`; \
	 blk=`grep -cE 'vTaskDelay|UsbCdc_PumpWrite|while[[:space:]]*\(|for[[:space:]]*\(' /tmp/.sd756_fn.$$$$`; \
	 kick=`grep -c 'DRV_SDSPI_DetectPollExpireNow' /tmp/.sd756_fn.$$$$`; \
	 rm -f /tmp/.sd756_fn.$$$$; \
	 test "$$n" -gt 4 && test "$$blk" -eq 0 && test "$$kick" -eq 1 \
	  || { echo "ERROR: SCPI_CheckSDCardPresent() in $(SD_BENCH_SRC) no longer"; \
	       echo "       matches #756's withdrawn-wait invariant."; \
	       echo "         function lines extracted: $$n (must be > 4, else the"; \
	       echo "           extraction found nothing and this check is vacuous)"; \
	       echo "         blocking constructs:      $$blk (must be 0)"; \
	       echo "         detect-poll kicks:        $$kick (must be 1)"; \
	       echo "       A delay, pump or loop here parks the USB task and loses"; \
	       echo "       ACQUIRED SAMPLES (round-2/3 HIGHs). The kick must stay:"; \
	       echo "       without it a stale-DETACHED read is never corrected and"; \
	       echo "       the next query is as wrong as this one."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+SCPI_SD_BENCH_STALL_POLL_MS[[:space:]]+5U[[:space:]]*$$' $(SD_BENCH_SRC) \
	  || { echo "ERROR: SCPI_SD_BENCH_STALL_POLL_MS is no longer '5U' in $(SD_BENCH_SRC)."; \
	       echo "       Update FW_STALL_POLL_MS in test_943_bench_stall_bound.c and re-derive its numbers."; \
	       exit 1; }
	@# (#1124 r9 arm 3 lives HERE, not in $(MANIFEST_BIN)'s recipe, because
	@# SCPIStorageSD.c is a prerequisite of THIS target and not of that one.
	@# A pin that reads a file its target does not depend on passes STALE:
	@# the file changes, the target is still up to date, the check never
	@# re-runs. Same reason $(RECIPES) is a prerequisite elsewhere here.
	@# ⛔⛔ ARM 3 (REPLACED at r10) -- THE ROLE TABLE, PER CALLBACK, NOT A COUNT.
	@# r9's version asserted the call sites split "5 file / 1 directory" and it
	@# locked in a WRONG classification: SCPI_StorageSDListDir fills
	@# opDirectory, but its length variable is named `fileLen`, so it was
	@# counted as a file operand and given isFileName=true. LISt? "DAQiFi/" was
	@# then refused -- the exact directory-half regression the parameterisation
	@# existed to prevent, arriving through the one site whose variable name
	@# lies about its destination.
	@#
	@# ⭐ A COUNT CANNOT CARRY A CLASSIFICATION. "Five of these are file
	@# operands" is true of any five, so the count passed while the wrong five
	@# were chosen. Same family as r9's arm 1b ("a count cannot see which
	@# argument it counted"), one level up: here it could not see which SITE.
	@# So each callback is named, with the role its subject requires:
	@#
	@#   SCPI_StorageSDLoggingSet    -> file        the logging target
	@#   SCPI_StorageSDCrcStart      -> file        CRC of one stored file
	@#   SCPI_StorageSDGetData       -> file        retrieve one file
	@#   SCPI_StorageSDDelete        -> file        delete one file
	@#   SCPI_StorageSDListDir       -> DIRECTORY   lists a directory (opDirectory)
	@#   SCPI_StorageSDDirectorySet  -> DIRECTORY   sets the working directory
	@#
	@# A new caller fails this until it is added here WITH its role decided,
	@# which is the point: the decision is strip-vs-reject and it cannot be
	@# inferred from the surrounding variable names.
	@#
	@# ⚠ The extraction uses awk's index() against the FULL signature, not a
	@# dynamic regex. The first version passed `^scpi_result_t NAME\\(` through
	@# make -> shell -> awk and every escaping layer had its own opinion; all
	@# six extractions silently returned nothing. It FAILED CLOSED only because
	@# the test is `calls -ne 1`, which catches 0 -- had it been `-gt 0` or a
	@# flag-only comparison, a broken extraction would have passed six empty
	@# bodies as compliant. index($$0,nm)==1 has no metacharacters to lose.
	@pp=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null`; \
	 bad=""; \
	 for spec in LoggingSet:true CrcStart:true GetData:true Delete:true \
	             ListDir:false DirectorySet:false; do \
	   cb=SCPI_StorageSD`echo "$$spec" | cut -d: -f1`; \
	   want=`echo "$$spec" | cut -d: -f2`; \
	   body=`printf '%s\n' "$$pp" | awk -v nm="scpi_result_t $$cb(scpi_t * context)" 'index($$0,nm)==1{g=1} g{print} g&&/^\}/{exit}'`; \
	   n=`printf '%s\n' "$$body" | grep -c 'SD_ValidatePathParam('`; \
	   got=`printf '%s\n' "$$body" | grep -oE 'SD_ValidatePathParam\([^)]*, (true|false)\)' | grep -oE '(true|false)' | head -1`; \
	   if [ "$$n" -ne 1 ] || [ "$$got" != "$$want" ]; then \
	     bad="$$bad $$cb(calls=$$n,flag=$$got,want=$$want)"; \
	   fi; \
	 done; \
	 test -z "$$bad" \
	  || { echo "ERROR: #1124 r10 -- SD_ValidatePathParam's role table is violated"; \
	       echo "       in $(SD_BENCH_SRC):"; \
	       for b in $$bad; do echo "         $$b"; done; \
	       echo "       Each callback must validate its operand as the half its"; \
	       echo "       SUBJECT requires -- file operands reject a trailing '/',"; \
	       echo "       directory operands accept and strip it. ⛔ Do NOT infer the"; \
	       echo "       role from the length variable's name: SCPI_StorageSDListDir"; \
	       echo "       writes opDirectory while its variable is called fileLen,"; \
	       echo "       and reading that name instead of the destination is what"; \
	       echo "       broke LISt? \"DAQiFi/\" at r9."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(BENCH_BIN) test_943_bench_stall_bound.c

$(BIN970): check_ci_path_filters.py ../../.github/workflows/host-tests.yml \
           test_970_encoder_consume_accounting.c test_framework.h $(STREAMING_SRC) $(STREAMING_HDR) $(JSON_ENC_SRC) $(NANOPB_ENC_SRC) $(CSV_ENC_SRC) $(RECIPES)
	@python3 check_ci_path_filters.py >/dev/null \
	  || { python3 check_ci_path_filters.py; exit 1; }
	@for fld in encoderDroppedSamples encoderDroppedSamplesSteady; do \
	   n=`grep -oE "gStreamStats\.$$fld[[:space:]]*(\+\+|\+=|-=|=[^=])" $(STREAMING_SRC) | wc -l`; \
	   [ "$$n" -eq 1 ] \
	     || { echo "ERROR: $(STREAMING_SRC) has $$n write sites on gStreamStats.$$fld, expected exactly 1."; \
	          echo "       The #970 fix left ONE writer -- Streaming_ReportEncoderSampleLoss --"; \
	          echo "       and removed the increment the encoded==0 arm used to do on a"; \
	          echo "       zero-BYTE return. A second writer means that inference is back."; \
	          echo "       This counts ANY write operator, not the literal '++' it used to"; \
	          echo "       grep: a regression reintroduced as '+= 1' matched nothing and the"; \
	          echo "       pin stayed green (audit finding, executed both directions)."; \
	          exit 1; }; \
	 done
	@grep -qE 'void[[:space:]]+Streaming_ReportEncoderSampleLoss\(uint32_t samples\);' $(STREAMING_HDR) \
	  || { echo "ERROR: Streaming_ReportEncoderSampleLoss is no longer declared in $(STREAMING_HDR)."; \
	       echo "       This is the #970 entry point encoders use to book a loss they"; \
	       echo "       caused -- test_970_encoder_consume_accounting.c models it directly."; \
	       exit 1; }
	@set -- "$(JSON_ENC_SRC)" 1 "$(NANOPB_ENC_SRC)" 2 "$(CSV_ENC_SRC)" 1; \
	 while [ $$# -gt 0 ]; do \
	   f=$$1; want=$$2; shift 2; \
	   grep -qE '^[[:space:]]*#[[:space:]]*if[[:space:]]+0([[:space:]]|$$)' "$$f" \
	     && { echo "ERROR: $$f contains a '#if 0' region, and this pin cannot see it."; \
	          echo "       The count below comes from \$$(CC) -fpreprocessed, which strips"; \
	          echo "       COMMENTS but does NOT evaluate preprocessor conditionals -- a call"; \
	          echo "       inside '#if 0' is still counted (verified: it counts as 1). So the"; \
	          echo "       pin would vouch for a reporter call that never compiles."; \
	          echo "       Resolve by hand: delete the dead region, or re-derive this pin."; \
	          exit 1; } || true; \
	   got=`$(CC) -fpreprocessed -dD -E "$$f" 2>/dev/null | tr '\n' ' ' \
	        | grep -oE 'Streaming_ReportEncoderSampleLoss[[:space:]]*\(' | wc -l`; \
	   [ "$$got" -ge "$$want" ] \
	     || { echo "ERROR: $$f has $$got call(s) to Streaming_ReportEncoderSampleLoss, expected >= $$want."; \
	          echo "       #970 moved loss booking from the caller's zero-return guess"; \
	          echo "       to the encoder that destroyed the sample. Each count below is"; \
	          echo "       the number of distinct paths in that file that DESTROY a"; \
	          echo "       sample: JSON_Encoder.c 1 (the oversize-sample drop arm),"; \
	          echo "       NanoPB_Encoder.c 2 (the AIN-message encode failure and the"; \
	          echo "       standalone-DIO fallback). A per-file EXISTENCE check could not"; \
	          echo "       see one of two sites vanish -- the surviving call kept it"; \
	          echo "       green -- so either PB loss path could stop reaching the"; \
	          echo "       counter silently. The host test models the reporter; it never"; \
	          echo "       executes Nanopb_EncodeStreamingFast, so nothing else here"; \
	          echo "       observes these call sites."; \
	          echo "       ADDING a path is fine and raises the count; this only reds"; \
	          echo "       when a site DISAPPEARS, which is the regression it is for."; \
	          exit 1; }; \
	 done
	@# ⛔ #991 PART 3's NUMBERS COME FROM THE FIRMWARE, so pin them. Part 3
	@# asserts that one DIO+PB encode failure destroys TWO samples, and that
	@# figure is not a modelling choice -- it is read from NanoPB_Encoder.c's
	@# AIN-failure arm, whose own comment says "exactly one AIN sample dies
	@# here -- plus the DIO sample when this is the message carrying it
	@# (dioS > 0)". The count arm above proves there are >= 2 report CALLS in
	@# that file; it says nothing about what they report. If this argument
	@# became 1u, Part 3's expectations would be silently wrong and every
	@# assertion would still pass against the model.
	@#
	@# Same shape as the #1029 generator pinning the format its own test
	@# formats: a test that hard-codes a firmware constant must pin the
	@# constant, or it is testing its own copy of a number nobody checks.
	@grep -qF 'Streaming_ReportEncoderSampleLoss((dioS > 0) ? 2u : 1u);' $(NANOPB_ENC_SRC) \
	  || { echo "ERROR: $(NANOPB_ENC_SRC)'s AIN-failure arm no longer reports"; \
	       echo "       '(dioS > 0) ? 2u : 1u' samples destroyed (#991 Part 3)."; \
	       echo "       Part 3 of test_970_encoder_consume_accounting.c asserts that"; \
	       echo "       ONE DIO+PB encode failure destroys TWO samples, and it takes"; \
	       echo "       that 2 from this expression. If the arm now reports a"; \
	       echo "       different count, re-derive Part 3's expectNew column before"; \
	       echo "       changing this pin -- the test would otherwise keep passing"; \
	       echo "       against its own stale copy of the number."; \
	       exit 1; }
	@grep -qF 'Streaming_ReportEncoderSampleLoss(1u);' $(NANOPB_ENC_SRC) \
	  || { echo "ERROR: $(NANOPB_ENC_SRC)'s standalone-DIO arm no longer reports"; \
	       echo "       1 sample destroyed (#991 Part 3, the :1688 arm whose own"; \
	       echo "       comment records that it 'previously had no else at all:"; \
	       echo "       no counter, no log')."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(BIN970) test_970_encoder_consume_accounting.c
# Two separate failures with two separate messages: the function is GONE
# (renamed/moved -- the model has lost its subject) vs the function is there
# and its CODE CHANGED (the model may have gone stale). Collapsing them would
# report "hash mismatch" for a rename, sending the reader to diff a function
# that is no longer in the file.
# $(RECIPES) is a prerequisite because SD_ARM_HELPER and SD_ARM_HELPER_SHA live
# in the Makefile and CONTROL this target's guard: without it, editing either
# pin left an already-built binary up to date and make ran the stale one
# without the revised validation (#976 audit). Uses the shared RECIPES
# variable (#983) rather than a literal "Makefile", same as every other
# target below.
# `$(CDEF)` is a prerequisite because the definition RULE lives there now,
# not in hash_function.py: without it an edit to the rule would leave this
# binary up to date and the guard would run the previous rule, which is the
# same defect `$(RECIPES)` was added for one level down (#976).
CDEF := ../../tools/lint/cdef.py
# #756 r6 (audit MEDIUM, both legs): DRV_SDSPI_DetectPollExpireNow samples the
# time OUTSIDE its critical section, so a caller preempted between its sample
# and the lock can see a NEWER published detectForceAt, underflow the unsigned
# subtraction, pass the interval gate, and double-force an exclusive SPI4
# detection -- then rewind detectForceAt and mis-gate the next caller too.
#
# drv_sdspi.c is not host-compilable (Harmony/OSAL/SYS_TIME), so the test
# re-implements the gate's two shapes, same technique as $(BENCH_BIN) and
# $(BIN970). These greps are what stop the model from drifting away from the
# real one -- without them the test measures its own copy of the logic.
$(FORCEGATE_BIN): test_756_detect_force_rate_limit.c test_framework.h $(SDSPI_DRV_SRC) $(RECIPES)
	@# the STALE-SAMPLE ARM must be present, by exact form. This is the fix;
	@# if it goes, the test still passes (it models both shapes itself) while
	@# the firmware is broken again -- which is the whole failure mode a
	@# re-implementation test has.
	@grep -qF 'if (dObj->detectForceEver && (nowCount < dObj->detectForceAt))' $(SDSPI_DRV_SRC) \
	  || { echo "ERROR: $(SDSPI_DRV_SRC) no longer refuses a STALE time sample in"; \
	       echo "       DRV_SDSPI_DetectPollExpireNow (#756 r6)."; \
	       echo "       nowCount is sampled OUTSIDE the critical section, so without"; \
	       echo "       this arm a caller preempted before the lock computes"; \
	       echo "       nowCount - detectForceAt as an unsigned UNDERFLOW, passes the"; \
	       echo "       pollingIntervalMs gate, forces a second back-to-back exclusive"; \
	       echo "       SPI4 detection, and moves detectForceAt BACKWARDS."; \
	       echo "       test_756_detect_force_rate_limit.c models both shapes, so it"; \
	       echo "       keeps passing without this -- which is why the pin exists."; \
	       exit 1; }
	@# and the sample must still be taken outside the section: if someone
	@# "fixes" this by moving it inside, the arm above becomes dead and the
	@# test's premise is gone. Both facts, or neither is meaningful.
	@n=`grep -c 'const uint64_t nowCount = SYS_TIME_Counter64Get();' $(SDSPI_DRV_SRC)`; \
	 c=`grep -c 'critState = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);' $(SDSPI_DRV_SRC)`; \
	 test "$$n" -eq 1 && test "$$c" -ge 1 \
	  || { echo "ERROR: $(SDSPI_DRV_SRC)'s detect-force gate no longer has the"; \
	       echo "       shape test_756 models: nowCount samples=$$n (expected 1),"; \
	       echo "       OSAL_CRIT_Enter sites=$$c (expected >= 1)."; \
	       echo "       If the sample moved INSIDE the section the stale-sample arm"; \
	       echo "       is dead code and this test is measuring nothing -- re-derive"; \
	       echo "       both before changing this pin."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(FORCEGATE_BIN) test_756_detect_force_rate_limit.c

$(SDCRC_BIN): test_1217_sd_crc.c test_framework.h $(SDSPI_CRC_HDR) $(RECIPES)
	$(CC) $(CFLAGS) -I$(SDSPI_SRC_DIR) -o $(SDCRC_BIN) test_1217_sd_crc.c

$(MD5_1672_BIN): test_1672_md5.c test_framework.h $(FW_UTIL)/MD5.h $(FW_UTIL)/MD5.c $(RECIPES)
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(MD5_1672_BIN) test_1672_md5.c $(FW_UTIL)/MD5.c

# #1217 audit (PR #1228 round 2): no SD mount may start while an SD:PROTect
# change is pending. The exclusion lives in three SCPI handlers that are not
# host-compilable, so check_1217_mount_gate.py reads the REAL source and fails
# the build if any handler loses its half. Read its docstring before editing.
$(SDWRITE_BIN): test_1217_abandoned_write.c test_1217_driver_uut.c test_framework.h \
                $(SDSPI_DRV_SRC) $(SDSPI_IFACE_SRC) $(SDSPI_CRC_HDR) $(SDSPI_LOCAL_HDR) $(SDSPI_PUBLIC_HDR) \
                $(SDWRITE_STUBS) check_1217_mount_gate.py check_1235_rx_buffer_writes.py $(SD_BENCH_SRC) $(RECIPES) \
                check_1337_cancel_queued.py hash_function.py $(CDEF) \
                ../../firmware/src/services/SCPI/SCPIInterface.c \
                ../../firmware/src/services/sd_card_services/sd_card_manager.c \
                ../../firmware/src/config/default/driver/spi/src/drv_spi.c \
                ../../firmware/src/config/default/driver/spi/drv_spi.h
	@python3 check_1217_mount_gate.py --source $(SD_BENCH_SRC) >/dev/null \
	  || { python3 check_1217_mount_gate.py --source $(SD_BENCH_SRC); exit 1; }
	@# #1235 r5: every write into the resync's receive buffer goes through the
	@# guarded helper (scan what an aborted/late transfer left, THEN clear).
	@python3 check_1235_rx_buffer_writes.py --self-test >/dev/null \
	  || { python3 check_1235_rx_buffer_writes.py --self-test; exit 1; }
	@python3 check_1235_rx_buffer_writes.py >/dev/null \
	  || { python3 check_1235_rx_buffer_writes.py; exit 1; }
	@# #1337: the model replaces DRV_SPI, so the vendored
	@# DRV_SPI_TransferCancelQueued is pinned statically against a revert.
	@# Mutation proof of the driver gates: bash pin1337_mutate.sh.
	@python3 check_1337_cancel_queued.py --self-test >/dev/null \
	  || { python3 check_1337_cancel_queued.py --self-test; exit 1; }
	@python3 check_1337_cancel_queued.py >/dev/null \
	  || { python3 check_1337_cancel_queued.py; exit 1; }
	$(CC) -std=c11 -w -O0 -g $(SDWRITE_INCLUDES) -I$(SDSPI_SRC_DIR) -c test_1217_driver_uut.c -o $(SDWRITE_UUT_OBJ)
	$(CC) $(CFLAGS) $(SDWRITE_INCLUDES) -o $(SDWRITE_BIN) test_1217_abandoned_write.c $(SDWRITE_UUT_OBJ)

$(ARM_BIN): test_971_sd_arm_refusal_order.c test_framework.h $(SD_BENCH_SRC) hash_function.py $(CDEF) $(RECIPES)
	@python3 hash_function.py --find $(SD_BENCH_SRC) $(SD_ARM_HELPER) >/dev/null 2>&1 \
	  || { python3 hash_function.py --find $(SD_BENCH_SRC) $(SD_ARM_HELPER); \
	       echo "ERROR: $(SD_ARM_HELPER)() is not a single definition in $(SD_BENCH_SRC)."; \
	       echo "       test_971_sd_arm_refusal_order.c models that function, and the"; \
	       echo "       hash below extracts it from that line to its closing brace. If"; \
	       echo "       it was renamed, moved, or its signature reformatted, re-read it"; \
	       echo "       against the model and update SD_ARM_HELPER / SD_ARM_HELPER_SHA."; \
	       exit 1; }
	@python3 hash_function.py --self-test >/dev/null \
	  || { echo "ERROR: hash_function.py's own self-test fails, so the drift pin"; \
	       echo "       below cannot be trusted to see an edit. Fix the hasher"; \
	       echo "       before reading its verdict."; \
	       python3 hash_function.py --self-test; exit 1; }
	@got=$$(python3 hash_function.py $(SD_BENCH_SRC) 'static bool $(SD_ARM_HELPER)(') || exit 1; \
	 [ "$$got" = "$(SD_ARM_HELPER_SHA)" ] \
	  || { echo "ERROR: the CODE of $(SD_ARM_HELPER)() in $(SD_BENCH_SRC) has changed."; \
	       echo "         expected sha256 $(SD_ARM_HELPER_SHA)"; \
	       echo "         got      sha256 $$got"; \
	       echo "       This is a tripwire, not a verdict: the change may be perfectly"; \
	       echo "       correct. Re-read that function against the model in"; \
	       echo "       test_971_sd_arm_refusal_order.c -- if the model still describes"; \
	       echo "       it, update SD_ARM_HELPER_SHA; if it does not, fix the model."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(ARM_BIN) test_971_sd_arm_refusal_order.c

$(SYSINFO_BIN): test_947_sysinfo_write_abort.c test_framework.h $(SCPI_INTERFACE_SRC) $(FREERTOS_CONFIG_SRC) $(RECIPES)
	@grep -qE '^#define[[:space:]]+SCPI_WRITE_MAX_RETRIES[[:space:]]+200[[:space:]]*$$' $(SCPI_INTERFACE_SRC) \
	  || { echo "ERROR: SCPI_WRITE_MAX_RETRIES is no longer '200' in $(SCPI_INTERFACE_SRC)."; \
	       echo "       Update FW_WRITE_MAX_RETRIES in test_947_sysinfo_write_abort.c and re-derive its numbers."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+SCPI_WRITE_RETRY_DELAY_MS[[:space:]]+5[[:space:]]*$$' $(SCPI_INTERFACE_SRC) \
	  || { echo "ERROR: SCPI_WRITE_RETRY_DELAY_MS is no longer '5' in $(SCPI_INTERFACE_SRC)."; \
	       echo "       Update FW_WRITE_RETRY_DELAY_MS in test_947_sysinfo_write_abort.c and re-derive its numbers."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+SCPI_SYSINFO_WRITE_BUDGET_MS[[:space:]]+2000U[[:space:]]*$$' $(SCPI_INTERFACE_SRC) \
	  || { echo "ERROR: SCPI_SYSINFO_WRITE_BUDGET_MS is no longer '2000U' in $(SCPI_INTERFACE_SRC)."; \
	       echo "       Update FW_SYSINFO_BUDGET_MS in test_947_sysinfo_write_abort.c and re-derive its numbers."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+configTICK_RATE_HZ[[:space:]]+\( \( TickType_t \) 1000 \)[[:space:]]*$$' $(FREERTOS_CONFIG_SRC) \
	  || { echo "ERROR: configTICK_RATE_HZ is no longer '1000' in $(FREERTOS_CONFIG_SRC)."; \
	       echo "       This test's MS_TO_TICKS(ms) == ms identity (and #943's) assumes a 1000 Hz"; \
	       echo "       tick. Re-derive the timing model in test_947_sysinfo_write_abort.c (and"; \
	       echo "       test_943_bench_stall_bound.c) before trusting either against new firmware."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+configTICK_TYPE_WIDTH_IN_BITS[[:space:]]+TICK_TYPE_WIDTH_32_BITS[[:space:]]*$$' $(FREERTOS_CONFIG_SRC) \
	  || { echo "ERROR: configTICK_TYPE_WIDTH_IN_BITS is no longer TICK_TYPE_WIDTH_32_BITS in $(FREERTOS_CONFIG_SRC)."; \
	       echo "       This test's uint32_t elapsed-tick arithmetic (and #943's) assumes a 32-bit"; \
	       echo "       TickType_t. Re-derive the timing model before trusting either against new firmware."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(SYSINFO_BIN) test_947_sysinfo_write_abort.c

# THIS TARGET USED TO CARRY FIVE GREP GUARDS. THEY ARE GONE, AND SO IS WHAT
# THEY GUARDED. They pinned CONSTANTS, and that was all they ever claimed:
# review of #1009 was right that constants alone cannot catch the defect this
# suite exists for -- delete the fresh register read at expiry, move the
# deadline test after the yield, or drop the vTaskDelay(1), and every grep
# still passed while the modelled test stayed green.
#
# A SHAPE CHECKER WAS BUILT FOR EXACTLY THAT AND HAS BEEN DELETED. It went
# through five generations, each defeated by the next review round:
# constants-only, then file-scoped presence, then presence anchored to a
# signature within a 40-line window, then a self-test that asked only whether
# ANY problem came back, then one that named the expected problem text. The
# fifth round found the two holes that ended it. The window anchors on a
# signature and has no notion of where the function ENDS, so gutting the real
# wait function and leaving its loop in a same-shaped sibling ten lines below
# reported zero problems. And the self-test only ever exercised the spi shape,
# so the uart and i2c checks could both be deleted while it printed 9/9 passed.
#
# The first of those cannot be closed without finding function boundaries, i.e.
# PARSING C -- which is the mechanism #1032 exists to get this repo OUT of. So
# the checker was deleted rather than given a sixth generation, and #1056 took
# #889's route instead: make the wait loop host-compilable so the test
# exercises the REAL code, the way AD7609Scale.h was split out so
# test_ad7609_scale.c could include the shipped header directly.
#
# It now does. The loop lives once in $(WAITLOOP_H), the three drivers are thin
# wrappers injecting their own register read / clock / yield, and
# test_1056_wait_loop.c compiles that header -- so the mutations above turn
# this suite RED instead of leaving it green, and there is no copied constant
# left for a grep to pin. Each driver's own spin bound and budget are now
# ordinary tuning values, checked by nothing here, which is the correct amount
# of claim to make about them.
#
# The four drivers stay as PREREQUISITES so an edit to one must invalidate
# this binary for `make`'s incremental build to be trustworthy. DAC7718_SRC
# joined in #1108, when dac7718_WaitStat folded onto this same shared header
# instead of keeping its own grep-guarded copy (see the retired comment above
# DAC7718_SRC's definition, above) -- and gets two guards below, because they
# are the two things the retired target checked that compiling WaitLoop.h for
# real cannot. #1114 added a THIRD guarded fact, on the i2c/spi/uart trio:
# that i2c_WaitBudgetSpent calls the shared WaitLoop_BudgetSpent (one grep),
# and that spi_WaitBudgetSpent/uart_WaitBudgetSpent still carry their OWN
# inline '>=' rather than drifting to '>' unnoticed (one grep each) --
# test_1056_wait_loop.c's budget_spent_boundary_is_ge proves the shared
# function's own boundary and nothing about which driver's text still says
# what (worker STEP 3a review, PR #1119).
#
# GUARD 1 (unchanged by #1108's correction): that DAC7718.c itself still
# ROUTES every wait through dac7718_WaitStat rather than a call site reverting
# to bare polling. test_1056_wait_loop.c has no visibility into DAC7718.c's
# text at all -- it only proves the header's shapes -- so without this grep a
# reverted call site would rebuild and pass silently (Qodo /agentic_review,
# PR #1109).
#
# GUARD 2 (added correcting #1109's own regression): that dac7718_WaitStat
# calls WaitLoop_HoistedSpinThenYield specifically, not its RE-spinning
# sibling WaitLoop_SpinThenYield. #1108's first attempt folded DAC7718 onto
# the shape the other three drivers use, silently turning its one register
# read per 1 ms fault-path tick into up to DAC7718_SPI_FAST_SPIN_COUNT reads
# per tick -- a duty-cycle regression #913 exists to prevent (measured +316 B
# vs main; #1109 comment 5697480428). Both functions compile clean, both
# satisfy GUARD 1's call-count, and test_1056_wait_loop.c proves each shape's
# OWN correctness without knowing which one any driver actually calls -- so
# only this grep, naming the specific function, catches a call site silently
# swapped back to the wrong shape.
$(WAITLOOP_BIN): test_1056_wait_loop.c test_framework.h $(WAITLOOP_H) \
                 $(USER_SPI_SRC) $(USER_UART_SRC) $(USER_I2C_SRC) $(DAC7718_SRC) $(RECIPES)
	@test "$$(grep -cF 'dac7718_WaitStat(' $(DAC7718_SRC))" = "7" \
	  || { echo "ERROR: expected exactly 7 occurrences of 'dac7718_WaitStat(' in $(DAC7718_SRC)"; \
	       echo "       (1 definition + 6 call sites -- 3 in the write frame, 3 in the RW=1 NOP"; \
	       echo "       readback), found $$(grep -cF 'dac7718_WaitStat(' $(DAC7718_SRC)). A call"; \
	       echo "       site reverting to a bare register-poll spin would not otherwise be caught"; \
	       echo "       by anything here -- test_1056_wait_loop.c proves WaitLoop.h's shape, not"; \
	       echo "       that DAC7718.c still calls into it."; \
	       exit 1; }
	@grep -qF 'return WaitLoop_HoistedSpinThenYield(dac7718_WaitBitMet' $(DAC7718_SRC) \
	  || { echo "ERROR: dac7718_WaitStat no longer calls WaitLoop_HoistedSpinThenYield in $(DAC7718_SRC)."; \
	       echo "       PR #1109 folded it onto the RE-spinning WaitLoop_SpinThenYield instead -- the"; \
	       echo "       shape the other three drivers use -- which silently turned DAC7718's one"; \
	       echo "       register read per 1 ms fault-path tick into up to DAC7718_SPI_FAST_SPIN_COUNT"; \
	       echo "       reads per tick (measured +316 B vs main; #1109 comment 5697480428). Neither"; \
	       echo "       test_1056_wait_loop.c (proves WaitLoop.h's two shapes, not which one DAC7718.c"; \
	       echo "       calls) nor the guard above (matches either shape's call syntax identically)"; \
	       echo "       can see this coupling -- only this grep does."; \
	       exit 1; }
	@grep -qF 'return WaitLoop_BudgetSpent((uint32_t)(_CP0_GET_COUNT() - w->start),' $(USER_I2C_SRC) \
	  || { echo "ERROR: i2c_WaitBudgetSpent no longer returns WaitLoop_BudgetSpent(...) in $(USER_I2C_SRC)."; \
	       echo "       #1114 decided the I2C budget boundary should be '>=', shared with"; \
	       echo "       spi_WaitStat/uart_WaitSta via that function instead of an inline"; \
	       echo "       comparison of its own. test_1056_wait_loop.c's"; \
	       echo "       budget_spent_boundary_is_ge test proves the shared function's"; \
	       echo "       boundary directly, which says nothing about whether"; \
	       echo "       i2c_WaitBudgetSpent still calls it -- same blind spot as the DAC7718"; \
	       echo "       guards above, same fix: only this grep sees the call site. The pattern"; \
	       echo "       is the exact return statement (function + its first argument"; \
	       echo "       expression), not a bare file-wide occurrence of the function name --"; \
	       echo "       an unrelated comment or a stray call elsewhere in this file cannot"; \
	       echo "       satisfy it (Qodo /agentic_review, PR #1119 round 1)."; \
	       exit 1; }
	@grep -qF 'return (TickType_t)(xTaskGetTickCount() - w->start) >= w->timeoutTicks;' $(USER_SPI_SRC) \
	  || { echo "ERROR: spi_WaitBudgetSpent's inline '>=' comparison is no longer present in $(USER_SPI_SRC)."; \
	       echo "       #1114 decided the I2C budget boundary should align to spi/uart's existing"; \
	       echo "       '>=', NOT that spi/uart migrate onto WaitLoop_BudgetSpent -- WaitLoop.h says"; \
	       echo "       why (a TickType_t-vs-uint32_t width mismatch, latent not live). So this repo"; \
	       echo "       still has THREE copies of the boundary comparison, and"; \
	       echo "       test_1056_wait_loop.c's budget_spent_boundary_is_ge test exercises only"; \
	       echo "       WaitLoop_BudgetSpent -- it cannot see spi_WaitBudgetSpent's own inline text and"; \
	       echo "       would not notice it changing to '>' (worker STEP 3a review, PR #1119). Only"; \
	       echo "       this grep pins spi's operator; it is the exact return statement, not a bare"; \
	       echo "       substring, so an unrelated '>=' elsewhere in the file cannot satisfy it."; \
	       exit 1; }
	@grep -qF 'return (TickType_t)(xTaskGetTickCount() - w->start) >= w->timeoutTicks;' $(USER_UART_SRC) \
	  || { echo "ERROR: uart_WaitBudgetSpent's inline '>=' comparison is no longer present in $(USER_UART_SRC)."; \
	       echo "       Same guard, same reason, as the spi one immediately above -- see it for the"; \
	       echo "       full explanation. uart_WaitSta's copy is textually identical to spi_WaitStat's,"; \
	       echo "       which is why the two greps use the same pattern against different files."; \
	       exit 1; }
	$(CC) $(CFLAGS) -I$(FW_HAL) -o $(WAITLOOP_BIN) test_1056_wait_loop.c

$(DAC980_BIN): test_980_dac7718_error_paths.c test_framework.h $(DAC7718_SRC) $(SCPIDAC_SRC) $(RECIPES)
	@grep -qE '^[[:space:]]*bool lockHeld = false;' $(DAC7718_SRC) \
	  || { echo "ERROR: DAC7718_ReadWriteReg's 'lockHeld' local is gone from $(DAC7718_SRC)."; \
	       echo "       test_980_dac7718_error_paths.c Part A models exactly this variable -- re-derive it."; \
	       exit 1; }
	@grep -qE 'DAC7718_Unlock\(config, csAsserted, lockHeld\);' $(DAC7718_SRC) \
	  || { echo "ERROR: DAC7718_Unlock's call site no longer passes (config, csAsserted, lockHeld) in $(DAC7718_SRC)."; \
	       echo "       Part A's mock signature mirrors this exact call -- re-derive it."; \
	       exit 1; }
	@test "$$(grep -c 'goto cleanup;' $(DAC7718_SRC))" = "10" \
	  || { echo "ERROR: DAC7718.c's 'goto cleanup;' count in DAC7718_ReadWriteReg changed from 10."; \
	       echo "       Part A's read_write_reg_shape() models exactly 3 PRE-lock validations"; \
	       echo "       (RW, Reg, config) plus 7 post-lock SPI-timeout branches, all reaching the"; \
	       echo "       same cleanup label -- a branch added or removed changes what the mock's"; \
	       echo "       shape claims to cover. Re-derive the test against the new branch count."; \
	       exit 1; }
	@grep -qE '^#define MAX_DAC7718_CONFIG 1[[:space:]]*$$' $(DAC7718_SRC) \
	  || { echo "ERROR: MAX_DAC7718_CONFIG is no longer '1' in $(DAC7718_SRC)."; \
	       echo "       Part B's mock_new_config() models a ONE-slot allocator; a different capacity"; \
	       echo "       changes what 'the slot is retained on retry' even means -- re-derive the test."; \
	       exit 1; }
	@grep -qE 'static volatile bool dacInitInProgress = false;' $(SCPIDAC_SRC) \
	  || { echo "ERROR: dacInitInProgress is gone from $(SCPIDAC_SRC)."; \
	       echo "       test_980_dac7718_error_paths.c Part B models exactly this claim flag -- re-derive it."; \
	       exit 1; }
	@test "$$(grep -c 'BoardData_Get(BOARDDATA_POWER_DATA, 0)' $(SCPIDAC_SRC))" = "2" \
	  || { echo "ERROR: BoardData_Get(BOARDDATA_POWER_DATA, 0) call count in $(SCPIDAC_SRC) changed from 2."; \
	       echo "       Part B's ensure_hardware_initialized_ex(..., powerStillUpAtPublish) models the"; \
	       echo "       #980-pass-3 fix for the Qodo 'Power cycles leave the DAC marked ready' bug,"; \
	       echo "       which needs BOTH the top-of-function power check AND a second, FRESH read"; \
	       echo "       immediately before publishing dacHardwareInitialized=true. If this count is"; \
	       echo "       no longer 2, the pre-publish re-check may have been removed -- re-derive."; \
	       exit 1; }
	@test "$$(grep -c 'failedMask |= (1UL << i)' $(SCPIDAC_SRC))" = "2" \
	  || { echo "ERROR: failedMask |= (1UL << i) count in $(SCPIDAC_SRC) changed from 2."; \
	       echo "       Part C's all_channel_set_new_shape() models SCPI_DACVoltageSet's all-channel"; \
	       echo "       branch: EVERY per-channel failure (invalid hwChannel, failed register write)"; \
	       echo "       must record into failedMask and fall through to the NEXT channel, never abort"; \
	       echo "       the loop early. If this count changed, a failure path may now return before"; \
	       echo "       the unconditional latch call -- re-derive Part C against the new shape."; \
	       exit 1; }
	@test "$$(grep -c 'staged\[i\] = true;' $(SCPIDAC_SRC))" = "1" \
	  || { echo "ERROR: 'staged[i] = true;' count in $(SCPIDAC_SRC) changed from 1."; \
	       echo "       Part C's fidelity claim is that a channel is only ever marked staged AFTER"; \
	       echo "       both the hwChannel-validity check and the register write succeed, and that"; \
	       echo "       BoardData is published only for staged channels post-latch. Re-derive Part C"; \
	       echo "       if this shape moved."; \
	       exit 1; }
	@grep -qE 'const bool dacWriterPossible = \(pCfg != NULL\) && \(pCfg->BoardVariant == 3\);' $(SCPIDAC_SRC) \
	  || { echo "ERROR: SCPI_DACVoltageGet's dacWriterPossible gate is gone from $(SCPIDAC_SRC)."; \
	       echo "       Part D's getter_gated_shape() models exactly this predicate -- the fix for"; \
	       echo "       the PR #990 BLOCK-audit regression (unconditional lock failing every"; \
	       echo "       SOUR:VOLT:LEV? on NQ1/NQ2). Re-derive Part D if this moved."; \
	       exit 1; }
	@test "$$(grep -c 'SCPIDAC_UnlockCommand(lockHeld);' $(SCPIDAC_SRC))" = "1" \
	  || { echo "ERROR: 'SCPIDAC_UnlockCommand(lockHeld);' count in $(SCPIDAC_SRC) changed from 1."; \
	       echo "       SCPI_DACVoltageGet must thread lockHeld (not an unconditional true) through"; \
	       echo "       to Unlock, since dacWriterPossible == false deliberately skips the lock."; \
	       echo "       Part D's getter_gated_shape() models this -- re-derive it if this moved."; \
	       exit 1; }
	@grep -qE '^[[:space:]]*double allVoltages\[MAX_AOUT_CHANNEL\]' $(SCPIDAC_SRC) \
	  || { echo "ERROR: SCPI_DACVoltageGet's 'allVoltages[MAX_AOUT_CHANNEL]' local copy is gone"; \
	       echo "       from $(SCPIDAC_SRC). Part E (#1030) models copying every BoardData read"; \
	       echo "       into a local BEFORE releasing gDacCommandMutex -- re-derive it if this moved."; \
	       exit 1; }
	@a=`grep -nF 'SCPIDAC_UnlockCommand(lockHeld);' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 b=`grep -nF 'SCPI_ResultVoltage(context, singleVoltage, precision);' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 c=`grep -nF 'SCPI_ResultVoltage(context, allVoltages[i], precision);' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 test -n "$$a" && test -n "$$b" && test -n "$$c" \
	   && test "$$a" -lt "$$b" && test "$$a" -lt "$$c" \
	   || { echo "ERROR: SCPI_DACVoltageGet's Unlock->write ordering (#1030) is gone or reordered"; \
	        echo "       in $(SCPIDAC_SRC) (markers found at a='$$a' b='$$b' c='$$c')."; \
	        echo "       gDacCommandMutex must be released (line a) strictly BEFORE either transport"; \
	        echo "       write (lines b, c) -- Part E's differential test models exactly this ordering."; \
	        exit 1; }
# Part E2 (#1030 audit finding): the ERROR push must also land after the
# unlock. SCPI_ErrorPush reaches the transport (SCPI_ErrorEmit ->
# interface->error -> SCPI_WriteWithRetry), so pushing it under the lock is
# the same defect as writing a value under the lock. The original Part E
# guard pinned only the two SCPI_ResultVoltage sites, which is exactly why
# the out-of-range arm slipped past it.
# WHAT THIS DOES NOT COVER: it pins the ONE deferred push by its unique
# variable name. It cannot prove some future arm has not added a fresh
# SCPI_ErrorPush under the lock -- grep has no notion of the lock region.
	@d=`grep -nF 'SCPI_ErrorPush(context, deferredError);' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 a=`grep -nF 'SCPIDAC_UnlockCommand(lockHeld);' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 test -n "$$d" && test -n "$$a" && test "$$a" -lt "$$d" \
	   || { echo "ERROR: SCPI_DACVoltageGet's deferred error push (#1030) is gone or moved"; \
	        echo "       back under the lock in $(SCPIDAC_SRC) (unlock a='$$a', push d='$$d')."; \
	        echo "       SCPI_ErrorPush writes to the transport; it must run after the unlock."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(DAC980_BIN) test_980_dac7718_error_paths.c

$(DACREINIT_BIN): test_1034_dac_aout_invalidated_on_reinit.c test_framework.h $(SCPIDAC_SRC) $(AOUTSAMPLE_SRC) $(RECIPES)
	@grep -qE '^[[:space:]]*uint32_t Timestamp;' $(AOUTSAMPLE_SRC) \
	  || { echo "ERROR: AOutSample no longer has a 'uint32_t Timestamp;' field in $(AOUTSAMPLE_SRC)."; \
	       echo "       test_1034's MockAOutSample mirrors this exact field -- re-derive the test."; \
	       exit 1; }
	@test "$$(grep -c '\.Timestamp = SCPIDAC_ValidTimestamp()' $(SCPIDAC_SRC))" = "2" \
	  || { echo "ERROR: '.Timestamp = SCPIDAC_ValidTimestamp()' count in $(SCPIDAC_SRC) changed from 2."; \
	       echo "       SCPI_DACVoltageSet's single-channel AND all-channel branches must both stamp"; \
	       echo "       Timestamp on every successful publish -- test_1034's set_shape() models both."; \
	       echo "       If this count changed, one branch may have stopped stamping, or reverted to a"; \
	       echo "       bare xTaskGetTickCount() call (round-1 Qodo finding: tick 0 is a legitimate"; \
	       echo "       return value and collides with the Timestamp==0 unknown sentinel) -- re-derive."; \
	       exit 1; }
	@grep -qF 'return (tick == 0) ? 1u : (uint32_t)tick;' $(SCPIDAC_SRC) \
	  || { echo "ERROR: SCPIDAC_ValidTimestamp's tick-zero substitution is gone from $(SCPIDAC_SRC)."; \
	       echo "       test_1034's set_shape() models this exact remap -- re-derive the test if it moved."; \
	       exit 1; }
	@test "$$(grep -c 'pSample->Timestamp < 1' $(SCPIDAC_SRC))" = "2" \
	  || { echo "ERROR: 'pSample->Timestamp < 1' count in $(SCPIDAC_SRC) changed from 2."; \
	       echo "       Audit correction on PR #1147 (disposition fix_now) made the all-channel"; \
	       echo "       form of SCPI_DACVoltageGet use the IDENTICAL staleness check as the"; \
	       echo "       single-channel form (both now error a channel whose Timestamp is still 0,"; \
	       echo "       instead of the all-channel form substituting a fabricated 0.0V). test_1034's"; \
	       echo "       get_single_FIXED() and get_all_FIXED() both mirror this exact check --"; \
	       echo "       re-derive both if this moved, and re-derive the whole test file if only one"; \
	       echo "       of the two branches still uses it (that would reopen the asymmetry #1147"; \
	       echo "       exists to close)."; \
	       exit 1; }
	@grep -qF 'const AOutSample invalidatedSample = {0};' $(SCPIDAC_SRC) \
	  || { echo "ERROR: DAC_EnsureHardwareInitialized's post-reinit invalidation local"; \
	       echo "       ('invalidatedSample') is gone from $(SCPIDAC_SRC). test_1034's"; \
	       echo "       reinit_invalidate_shape() mirrors this loop -- re-derive the test."; \
	       exit 1; }
	@i=`grep -nF 'bool initSucceeded = DAC7718_Init(dacInstanceId, 1);' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 v=`grep -nF 'const AOutSample invalidatedSample = {0};' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 f=`grep -nF 'if (!initSucceeded) {' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 p=`grep -nF 'dacHardwareInitialized = true;   // publish READY ...' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 test -n "$$i" && test -n "$$v" && test -n "$$f" && test -n "$$p" \
	   && test "$$i" -lt "$$v" && test "$$v" -lt "$$f" && test "$$f" -lt "$$p" \
	   || { echo "ERROR: #1034's invalidation step is no longer ordered AFTER DAC7718_Init() runs,"; \
	        echo "       BEFORE the initSucceeded failure check, and BEFORE dacHardwareInitialized"; \
	        echo "       is published true in $(SCPIDAC_SRC) (init='$$i' invalidate='$$v'"; \
	        echo "       fail-check='$$f' publish='$$p')."; \
	        echo "       Invalidating before the reset actually happens, or skipping invalidation"; \
	        echo "       on a DAC7718_Init() FAILURE (round-2 Qodo finding, importance 10 --"; \
	        echo "       DAC7718_Init()'s post-reset-pulse failure paths still leave the hardware"; \
	        echo "       physically reset), or invalidating after READY is already published, all"; \
	        echo "       reopen the confidently-wrong readback #1034 exists to close -- re-derive"; \
	        echo "       the test against the new placement."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(DACREINIT_BIN) test_1034_dac_aout_invalidated_on_reinit.c

# #1154: build-time guard that the real SCPIADC.c still rejects a non-finite
# CONF:ADC:chanCALM/chanCALB coefficient -- see the comment above
# $(CALFINITE_BIN)'s definition and test_1154_adc_cal_coefficient_finite.c's
# header for what this fix is (and is deliberately not) in scope for.
#
# Tightened per PR #1157 review (worker pre-audit comment, 2026-09-21): the
# original guard was presence-only (`grep -qF`, no counts, no negative-form
# check, no comment-stripping), and TWO mutants of SCPIADC.c passed it AND
# the host test outright: (A) `if (isfinite(value))` -> `if (!isfinite(value))`
# -- accepts inf/NaN and rejects every finite value, worse than the #1154
# defect -- and (B) `if (!AdcCalCoefficientFinite(...)) {` ->
# `(void)AdcCalCoefficientFinite(...); if (0) {` -- reinstates the #1154
# defect exactly, since the helper is still called (and still logs) but its
# return value is discarded. Mirrors $(SCAN1112_BIN)'s technique in this
# SAME file: strip comment lines first, pin exact counts (not mere
# presence), pin an explicit negative-form's absence, and pin ordering.
#
# Tightened AGAIN, same PR, adversarial audit round 2 (2026-09-21): presence
# + count + ORDER still cannot see NESTING. Moving the closing brace of
# `if (isfinite(value)) {` down to sit right before `return true;` --
#     if (isfinite(value)) {
#     }
#     return true;             /* now unconditional */
#     LOG_E(...); SCPI_ErrorPush(...); return false;   /* both dead */
# -- keeps npos/nneg/nerr/nt/nf at 1/0/1/1/1 and keeps isfinite-line <
# true-line < false-line, so it passed every check above outright and is
# the #1154 defect again (accepts inf/NaN unconditionally). Setter-side
# guards (mbody/bbody below) were ALREADY immune to this exact trick --
# they pin that `return SCPI_RES_ERR;` is the line IMMEDIATELY after the
# call, i.e. adjacency, not just ordering. This gives the accept arm the
# same treatment: `if (isfinite(value)) {`, `return true;` and the closing
# `}` must be three CONSECUTIVE lines, checked the same line-oriented way
# (no parser) by indexing p+1/p+2 off the isfinite line already found above.
#
# That still isn't enough on its own: a `/* */` block comment or a
# `#if 0`/`#endif` span, with the delimiters on their own lines, hides the
# pinned text from a human and from the CPU while leaving it perfectly
# intact for `grep -v '^[[:space:]]*[*/]'` to find (that filter only drops
# lines that themselves OPEN with `*` or `/`, not a comment SPAN) -- so
# `if (isfinite(value)) { return true; }` sitting dead inside either wrapper
# still satisfies every check above, including the new adjacency one,
# while the compiler never runs it. Rather than hand-roll a second
# comment/preprocessor state machine (this project's own history is
# explicit that a hand-rolled parser-substitute is the wrong tool -- build
# the oracle from the reference implementation), this re-extracts the SAME
# range through the real C preprocessor (`$(CC) -E -P -xc -`, no headers
# included, so no macro surprises) and re-pins presence + the same
# adjacency triple against ITS output. Comments and disabled `#if 0` spans
# vanish under real preprocessing the way they vanish at actual compile
# time; live code does not, so this is a strict tightening, not a
# different check -- verified byte-identical to the plain-text extraction
# on the real (unmutated) source.
#
# Extended AGAIN, same PR (PR #1157 review comment
# https://github.com/daqifi/daqifi-nyquist-firmware/pull/1157#issuecomment-5764273765):
# the same comment/`#if 0` hiding trick reproduces against the CALM and CALB
# SETTER guards (mbody/bbody below) exactly as it did against the helper --
# `grep -v '^[[:space:]]*[*/]'` strips only the `/*`/`*/` delimiter lines
# themselves, not the guarded call-shape text between them, so wrapping
# either setter's `if (!AdcCalCoefficientFinite(...)) { return SCPI_RES_ERR;
# }` in a block comment or `#if 0`/`#endif` still satisfies every plain-text
# check below (presence, write-count, and check-before-write adjacency)
# while the compiler discards it, reinstating #1154 on that channel's
# setter. mbody/bbody now get the SAME preprocessor re-extraction and
# re-pin (call-shape presence + immediate `return SCPI_RES_ERR;` adjacency)
# against their own `$(CC) -E -P -xc -` output, right after each one's
# existing plain-text checks -- same instrument, same technique, applied to
# all three guarded bodies in this rule rather than fbody alone. Every
# existing plain-text check on mbody/bbody is unchanged; this only adds a
# second, stricter pass on top, per "keep every existing check that already
# works."
#
# KNOWN, ACCEPTED RESIDUAL (adversarial audit round on PR #1157, 2026-09-21,
# CONFIRMED and reproduced independently): every check below -- presence,
# counts, ordering, adjacency, and the preprocessor re-extraction above -- is
# a text/preprocessor scan, so none of it can observe RUNTIME control flow.
# Wrapping a setter's WHOLE `if (!AdcCalCoefficientFinite(...)) { return
# SCPI_RES_ERR; }` block in a runtime `if (0) { ... }` -- not the
# preprocessor's `#if 0`, which the pass above DOES catch -- leaves the
# guarded text, its ordering and its adjacency to the write completely
# intact, so it satisfies every check in this rule outright while the
# compiler never executes the block: the mutated setter accepts and stores a
# non-finite coefficient with no SCPI error, reinstating #1154 exactly, and
# this whole suite still reports green (`run_1154_tests` still passes 6
# tests / 18 assertions, because that binary only ever exercises its own
# re-implemented model, never this file). This is NOT a hypothetical --
# reproduced against the real source at this PR's head.
#
# This is intentionally NOT closed with a fourth special-cased text pattern.
# Arbitrary C admits unboundedly many ways to make matched text ineffective
# (this is the third or fourth shape found in this rule alone), and this
# guard is already ~190 Makefile lines pinning a 6-line helper -- the
# durable fix is not another pattern here but to stop proving firmware
# contracts by splicing and grepping, which is tracked project-wide as
# firmware issue #1033
# (https://github.com/daqifi/daqifi-nyquist-firmware/issues/1033) and is
# where this residual is recorded, not silently.
#
# Because this guard cannot close that class, it is NOT the authoritative
# proof that a non-finite coefficient is rejected on real firmware -- it is
# a fast, host-side check that the source has not visibly regressed in the
# shapes a text scan can see. The authoritative behavioural regression is
# daqifi-python-test-suite PR #464
# (https://github.com/daqifi/daqifi-python-test-suite/pull/464),
# test_1154_adc_cal_coefficient_finite.py, which drives the real BUILT
# firmware over SCPI on hardware and so catches every mutation class above,
# the runtime `if (0)` bypass included, because it observes what the device
# actually does rather than what its source text says. Bench-verified 8
# PASS / 0 FAIL at firmware crc32 `553E07E4`, built from firmware commit
# `39d1381a8` on this same branch; SCPIADC.c is byte-identical from that
# commit through this rule's own PR head. That test-suite regression is NOT
# run in CI (it needs a physical board), so in CI this Makefile guard is the
# ONLY continuously-enforced check of this behaviour, and it is the weaker
# of the two.
$(CALFINITE_BIN): test_1154_adc_cal_coefficient_finite.c test_framework.h $(SCPIADC_SRC) $(RECIPES)
	@fbody=`sed -n '/^static bool AdcCalCoefficientFinite(/,/^}/p' $(SCPIADC_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$fbody" \
	   || { echo "ERROR: AdcCalCoefficientFinite() was not found in $(SCPIADC_SRC),"; \
	        echo "       or no longer opens at column 0 -- the guards below can see"; \
	        echo "       nothing, and a guard that examines nothing must fail."; \
	        exit 1; }; \
	 npos=`printf '%s\n' "$$fbody" | grep -cF 'if (isfinite(value)) {'`; \
	 nneg=`printf '%s\n' "$$fbody" | grep -cF '!isfinite'`; \
	 nerr=`printf '%s\n' "$$fbody" | grep -cF 'SCPI_ERROR_DATA_OUT_OF_RANGE'`; \
	 nt=`printf '%s\n' "$$fbody" | grep -cE 'return[[:space:]]+true;'`; \
	 nf=`printf '%s\n' "$$fbody" | grep -cE 'return[[:space:]]+false;'`; \
	 test "$$npos" -eq 1 && test "$$nneg" -eq 0 && test "$$nerr" -eq 1 \
	   && test "$$nt" -eq 1 && test "$$nf" -eq 1 \
	   || { echo "ERROR: AdcCalCoefficientFinite() in $(SCPIADC_SRC) no longer has"; \
	        echo "       exactly the shape this guard pins (positive 'if (isfinite(value))"; \
	        echo "       {' occurrences=$$npos, negated '!isfinite' occurrences=$$nneg,"; \
	        echo "       SCPI_ERROR_DATA_OUT_OF_RANGE=$$nerr, return true=$$nt,"; \
	        echo "       return false=$$nf; want 1 0 1 1 1). An inverted branch"; \
	        echo "       (isfinite -> !isfinite) accepts inf/NaN and rejects every"; \
	        echo "       finite value -- worse than the #1154 defect -- and it used to"; \
	        echo "       pass this guard outright; test_1154's SetCalCoefficient()"; \
	        echo "       models the correct polarity and would pass regardless."; \
	        exit 1; }; \
	 p=`printf '%s\n' "$$fbody" | grep -nF 'if (isfinite(value)) {' | cut -d: -f1`; \
	 t=`printf '%s\n' "$$fbody" | grep -nE 'return[[:space:]]+true;' | cut -d: -f1`; \
	 f=`printf '%s\n' "$$fbody" | grep -nE 'return[[:space:]]+false;' | cut -d: -f1`; \
	 test "$$p" -lt "$$t" && test "$$t" -lt "$$f" \
	   || { echo "ERROR: AdcCalCoefficientFinite() in $(SCPIADC_SRC) no longer returns"; \
	        echo "       true INSIDE the isfinite() branch and false afterward"; \
	        echo "       (isfinite-line='$$p' return-true='$$t' return-false='$$f';"; \
	        echo "       want isfinite < true < false)."; \
	        exit 1; }; \
	 tadj=`printf '%s\n' "$$fbody" | sed -n "$$((p+1))p"`; \
	 badj=`printf '%s\n' "$$fbody" | sed -n "$$((p+2))p"`; \
	 printf '%s\n' "$$tadj" | grep -qE '^[[:space:]]*return[[:space:]]+true;[[:space:]]*$$' \
	   && printf '%s\n' "$$badj" | grep -qE '^[[:space:]]*}[[:space:]]*$$' \
	   || { echo "ERROR: AdcCalCoefficientFinite() in $(SCPIADC_SRC) no longer has"; \
	        echo "       'return true;' and the closing brace as the two lines"; \
	        echo "       IMMEDIATELY following 'if (isfinite(value)) {' (line"; \
	        echo "       $$p+1 got '$$tadj', line $$p+2 got '$$badj'; want"; \
	        echo "       'return true;' then '}')."; \
	        echo "       The count and ordering checks above pin PRESENCE and"; \
	        echo "       ORDER but not NESTING: moving the closing brace down to"; \
	        echo "       sit just above an unconditional 'return true;' still"; \
	        echo "       satisfies every one of them while turning the isfinite()"; \
	        echo "       test into a no-op that accepts inf/NaN unconditionally --"; \
	        echo "       this IS the #1154 defect, reinstated through the one"; \
	        echo "       shape those checks cannot see."; \
	        exit 1; }; \
	 fbodycpp=`sed -n '/^static bool AdcCalCoefficientFinite(/,/^}/p' $(SCPIADC_SRC) | tr -d '\r' | $(CC) -E -P -xc - 2>/dev/null`; \
	 pc=`printf '%s\n' "$$fbodycpp" | grep -cF 'if (isfinite(value)) {'`; \
	 test "$$pc" -eq 1 \
	   || { echo "ERROR: AdcCalCoefficientFinite() in $(SCPIADC_SRC): the"; \
	        echo "       'if (isfinite(value)) {' this guard pins survives the plain"; \
	        echo "       comment-stripping grep above (npos=1) but DISAPPEARS when the"; \
	        echo "       body is run through the real C preprocessor (occurrences=$$pc,"; \
	        echo "       want 1) -- that only happens when it is dead text: inside a"; \
	        echo "       /* block comment */ whose delimiters sit on their own lines, or"; \
	        echo "       inside a '#if 0' / '#endif' span. Either shape still SHOWS the"; \
	        echo "       check to every line-oriented grep above while the compiler"; \
	        echo "       discards it -- so the check never runs and a non-finite"; \
	        echo "       coefficient reaches the runtime array again. This IS the #1154"; \
	        echo "       defect, reinstated by disabling the guard rather than editing it."; \
	        exit 1; }; \
	 pc1=`printf '%s\n' "$$fbodycpp" | grep -nF 'if (isfinite(value)) {' | cut -d: -f1`; \
	 tadjc=`printf '%s\n' "$$fbodycpp" | sed -n "$$((pc1+1))p"`; \
	 badjc=`printf '%s\n' "$$fbodycpp" | sed -n "$$((pc1+2))p"`; \
	 printf '%s\n' "$$tadjc" | grep -qE '^[[:space:]]*return[[:space:]]+true;[[:space:]]*$$' \
	   && printf '%s\n' "$$badjc" | grep -qE '^[[:space:]]*}[[:space:]]*$$' \
	   || { echo "ERROR: AdcCalCoefficientFinite() in $(SCPIADC_SRC): after real"; \
	        echo "       preprocessing, 'return true;' and the closing brace are no"; \
	        echo "       longer the two lines immediately following"; \
	        echo "       'if (isfinite(value)) {' (line $$pc1+1 got '$$tadjc', line"; \
	        echo "       $$pc1+2 got '$$badjc') -- same defect as the plain-text adjacency"; \
	        echo "       check above, surviving because of an intervening comment or"; \
	        echo "       preprocessor directive that this preprocessed copy strips."; \
	        exit 1; }
	@mbody=`sed -n '/^static scpi_result_t ADCChanCalmSetClaimed(scpi_t \* context) {/,/^}/p' $(SCPIADC_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$mbody" \
	   || { echo "ERROR: ADCChanCalmSetClaimed() was not found in $(SCPIADC_SRC),"; \
	        echo "       or no longer opens at column 0."; \
	        exit 1; }; \
	 nc=`printf '%s\n' "$$mbody" | grep -cF 'if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALM")) {'`; \
	 nw=`printf '%s\n' "$$mbody" | grep -cF '.CalM = param2;'`; \
	 test "$$nc" -eq 1 && test "$$nw" -eq 1 \
	   || { echo "ERROR: ADCChanCalmSetClaimed() in $(SCPIADC_SRC) no longer calls"; \
	        echo "       AdcCalCoefficientFinite() in the exact guarded-call shape this"; \
	        echo "       guard pins, or CalM is written more/fewer than once (call-shape"; \
	        echo "       occurrences=$$nc, CalM writes=$$nw; want 1 1). Discarding the"; \
	        echo "       call's return value (e.g. '(void)Adc...; if (0) {') still calls"; \
	        echo "       the helper and still logs, but reinstates the #1154 defect"; \
	        echo "       exactly -- a non-finite coefficient reaches the runtime array"; \
	        echo "       again. A second, unguarded CalM write is the same defect by a"; \
	        echo "       different door."; \
	        exit 1; }; \
	 c=`printf '%s\n' "$$mbody" | grep -nF 'if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALM")) {' | cut -d: -f1`; \
	 w=`printf '%s\n' "$$mbody" | grep -nF '.CalM = param2;' | cut -d: -f1`; \
	 nextline=`printf '%s\n' "$$mbody" | sed -n "$$((c+1))p"`; \
	 test "$$c" -lt "$$w" \
	   && printf '%s\n' "$$nextline" | grep -qE 'return[[:space:]]+SCPI_RES_ERR;' \
	   || { echo "ERROR: ADCChanCalmSetClaimed() in $(SCPIADC_SRC) no longer returns"; \
	        echo "       SCPI_RES_ERR; as the line right after the finite-check, before"; \
	        echo "       the CalM write (check='$$c' CalM-write='$$w', next line after"; \
	        echo "       check='$$nextline'). An emptied-out if-block still shows the"; \
	        echo "       call but falls through to the write on a non-finite value --"; \
	        echo "       this IS the #1154 defect."; \
	        exit 1; }
	@mbodycpp=`sed -n '/^static scpi_result_t ADCChanCalmSetClaimed(scpi_t \* context) {/,/^}/p' $(SCPIADC_SRC) | tr -d '\r' | $(CC) -E -P -xc - 2>/dev/null`; \
	 ncc=`printf '%s\n' "$$mbodycpp" | grep -cF 'if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALM")) {'`; \
	 test "$$ncc" -eq 1 \
	   || { echo "ERROR: ADCChanCalmSetClaimed() in $(SCPIADC_SRC): the guarded-call"; \
	        echo "       shape this guard pins survives the plain comment-stripping grep"; \
	        echo "       above (nc=1) but DISAPPEARS when the body is run through the real"; \
	        echo "       C preprocessor (occurrences=$$ncc, want 1) -- that only happens"; \
	        echo "       when it is dead text: inside a /* block comment */ whose"; \
	        echo "       delimiters sit on their own lines, or inside a '#if 0' / '#endif'"; \
	        echo "       span. Either shape still SHOWS the check to every line-oriented"; \
	        echo "       grep above while the compiler discards it -- so the check never"; \
	        echo "       runs and a non-finite CALM coefficient reaches the runtime array"; \
	        echo "       again. This IS the #1154 defect, reinstated by disabling the"; \
	        echo "       guard rather than editing it."; \
	        exit 1; }; \
	 cc=`printf '%s\n' "$$mbodycpp" | grep -nF 'if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALM")) {' | cut -d: -f1`; \
	 nextlinec=`printf '%s\n' "$$mbodycpp" | sed -n "$$((cc+1))p"`; \
	 printf '%s\n' "$$nextlinec" | grep -qE 'return[[:space:]]+SCPI_RES_ERR;' \
	   || { echo "ERROR: ADCChanCalmSetClaimed() in $(SCPIADC_SRC): after real"; \
	        echo "       preprocessing, 'return SCPI_RES_ERR;' is no longer the line"; \
	        echo "       immediately following the finite-check (line $$cc+1 got"; \
	        echo "       '$$nextlinec') -- same defect as the plain-text adjacency check"; \
	        echo "       above, surviving because of an intervening comment or"; \
	        echo "       preprocessor directive that this preprocessed copy strips."; \
	        exit 1; }
	@bbody=`sed -n '/^static scpi_result_t ADCChanCalbSetClaimed(scpi_t \* context) {/,/^}/p' $(SCPIADC_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$bbody" \
	   || { echo "ERROR: ADCChanCalbSetClaimed() was not found in $(SCPIADC_SRC),"; \
	        echo "       or no longer opens at column 0."; \
	        exit 1; }; \
	 nc=`printf '%s\n' "$$bbody" | grep -cF 'if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALB")) {'`; \
	 nw=`printf '%s\n' "$$bbody" | grep -cF '.CalB = param2;'`; \
	 test "$$nc" -eq 1 && test "$$nw" -eq 1 \
	   || { echo "ERROR: ADCChanCalbSetClaimed() in $(SCPIADC_SRC) no longer calls"; \
	        echo "       AdcCalCoefficientFinite() in the exact guarded-call shape this"; \
	        echo "       guard pins, or CalB is written more/fewer than once (call-shape"; \
	        echo "       occurrences=$$nc, CalB writes=$$nw; want 1 1). Discarding the"; \
	        echo "       call's return value (e.g. '(void)Adc...; if (0) {') still calls"; \
	        echo "       the helper and still logs, but reinstates the #1154 defect"; \
	        echo "       exactly -- a non-finite coefficient reaches the runtime array"; \
	        echo "       again. A second, unguarded CalB write is the same defect by a"; \
	        echo "       different door."; \
	        exit 1; }; \
	 c=`printf '%s\n' "$$bbody" | grep -nF 'if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALB")) {' | cut -d: -f1`; \
	 w=`printf '%s\n' "$$bbody" | grep -nF '.CalB = param2;' | cut -d: -f1`; \
	 nextline=`printf '%s\n' "$$bbody" | sed -n "$$((c+1))p"`; \
	 test "$$c" -lt "$$w" \
	   && printf '%s\n' "$$nextline" | grep -qE 'return[[:space:]]+SCPI_RES_ERR;' \
	   || { echo "ERROR: ADCChanCalbSetClaimed() in $(SCPIADC_SRC) no longer returns"; \
	        echo "       SCPI_RES_ERR; as the line right after the finite-check, before"; \
	        echo "       the CalB write (check='$$c' CalB-write='$$w', next line after"; \
	        echo "       check='$$nextline'). An emptied-out if-block still shows the"; \
	        echo "       call but falls through to the write on a non-finite value --"; \
	        echo "       this IS the #1154 defect."; \
	        exit 1; }
	@bbodycpp=`sed -n '/^static scpi_result_t ADCChanCalbSetClaimed(scpi_t \* context) {/,/^}/p' $(SCPIADC_SRC) | tr -d '\r' | $(CC) -E -P -xc - 2>/dev/null`; \
	 nccb=`printf '%s\n' "$$bbodycpp" | grep -cF 'if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALB")) {'`; \
	 test "$$nccb" -eq 1 \
	   || { echo "ERROR: ADCChanCalbSetClaimed() in $(SCPIADC_SRC): the guarded-call"; \
	        echo "       shape this guard pins survives the plain comment-stripping grep"; \
	        echo "       above (nc=1) but DISAPPEARS when the body is run through the real"; \
	        echo "       C preprocessor (occurrences=$$nccb, want 1) -- that only happens"; \
	        echo "       when it is dead text: inside a /* block comment */ whose"; \
	        echo "       delimiters sit on their own lines, or inside a '#if 0' / '#endif'"; \
	        echo "       span. Either shape still SHOWS the check to every line-oriented"; \
	        echo "       grep above while the compiler discards it -- so the check never"; \
	        echo "       runs and a non-finite CALB coefficient reaches the runtime array"; \
	        echo "       again. This IS the #1154 defect, reinstated by disabling the"; \
	        echo "       guard rather than editing it."; \
	        exit 1; }; \
	 ccb=`printf '%s\n' "$$bbodycpp" | grep -nF 'if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALB")) {' | cut -d: -f1`; \
	 nextlinecb=`printf '%s\n' "$$bbodycpp" | sed -n "$$((ccb+1))p"`; \
	 printf '%s\n' "$$nextlinecb" | grep -qE 'return[[:space:]]+SCPI_RES_ERR;' \
	   || { echo "ERROR: ADCChanCalbSetClaimed() in $(SCPIADC_SRC): after real"; \
	        echo "       preprocessing, 'return SCPI_RES_ERR;' is no longer the line"; \
	        echo "       immediately following the finite-check (line $$ccb+1 got"; \
	        echo "       '$$nextlinecb') -- same defect as the plain-text adjacency check"; \
	        echo "       above, surviving because of an intervening comment or"; \
	        echo "       preprocessor directive that this preprocessed copy strips."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(CALFINITE_BIN) test_1154_adc_cal_coefficient_finite.c

$(SCPIDAC_RAILGATE_BIN): test_1100_scpidac_rail_enable_gate.c test_framework.h $(SCPIDAC_SRC) $(RECIPES)
	@grep -qE '^[[:space:]]*if \(pPowerState->powerState != POWERED_UP\) \{' $(SCPIDAC_SRC) \
	  || { echo "ERROR: DAC_EnsureHardwareInitialized's top-of-function powerState gate is gone"; \
	       echo "       from $(SCPIDAC_SRC). test_1100_scpidac_rail_enable_gate.c's model assumes"; \
	       echo "       the #1100 rail-enable gate sits immediately after this exact check -- re-derive."; \
	       exit 1; }
	@test "$$(grep -c 'BOARDRUNTIME_POWER_WRITE_VARIABLES' $(SCPIDAC_SRC))" = "2" \
	  || { echo "ERROR: BOARDRUNTIME_POWER_WRITE_VARIABLES lookup count in $(SCPIDAC_SRC) changed"; \
	       echo "       from 2 (added by #1100). The fix needs BOTH the top-of-function rail-enable"; \
	       echo "       gate AND a second, FRESH read immediately before publishing"; \
	       echo "       dacHardwareInitialized=true -- exactly the same two-checkpoint shape #980"; \
	       echo "       pass 3 established for powerState (see the sibling guard on \$$(DAC980_BIN))."; \
	       echo "       If this count is no longer 2, one checkpoint may have been removed -- re-derive."; \
	       exit 1; }
	@test "$$(grep -c 'pPowerWriteVars->EN_5_10V_Val' $(SCPIDAC_SRC))" = "2" \
	  || { echo "ERROR: pPowerWriteVars->EN_5_10V_Val reference count in $(SCPIDAC_SRC) changed"; \
	       echo "       from 2 (the top-of-function gate + the pre-publish re-check) -- #1100's"; \
	       echo "       rail-enable gate may have moved or lost a checkpoint. Re-derive the test."; \
	       exit 1; }
	@g1=`grep -nF 'pPowerWriteVars->EN_5_10V_Val' $(SCPIDAC_SRC) | head -1 | cut -d: -f1`; \
	 g2=`grep -nF 'pPowerWriteVars->EN_5_10V_Val' $(SCPIDAC_SRC) | tail -1 | cut -d: -f1`; \
	 i=`grep -nE 'DAC7718_Init\(dacInstanceId, 1\)' $(SCPIDAC_SRC) | head -1 | cut -d: -f1`; \
	 p=`grep -nF 'dacHardwareInitialized = true;' $(SCPIDAC_SRC) | cut -d: -f1`; \
	 test -n "$$g1" && test -n "$$g2" && test -n "$$i" && test -n "$$p" \
	   && test "$$g1" -lt "$$i" && test "$$i" -lt "$$g2" && test "$$g2" -lt "$$p" \
	   || { echo "ERROR: #1100's two rail-enable checkpoints are no longer ordered"; \
	        echo "       gate1 < DAC7718_Init < gate2 < publish in $(SCPIDAC_SRC)"; \
	        echo "       (found gate1='$$g1' init='$$i' gate2='$$g2' publish='$$p')."; \
	        echo "       The count guard above proves BOTH reads exist; this proves the SECOND is a"; \
	        echo "       FRESH re-read taken AFTER DAC7718_Init() returns and BEFORE the publish."; \
	        echo "       Hoisting both above Init would restore the mid-init rail-drop bug while"; \
	        echo "       leaving every occurrence count at 2 -- which is what this guard catches."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(SCPIDAC_RAILGATE_BIN) test_1100_scpidac_rail_enable_gate.c

# #988 added a FOURTH arm (the torn-down latch) between the live suspend reason
# and the card advisory, so this guard now pins four markers, not three. The
# order it pins IS the design decision the test asserts: dirFull -> suspend ->
# torn-down -> card. In particular the torn-down arm sits BELOW the suspend arm
# on purpose -- the WiFi/quarantine teardown clears `mode` on its way into
# APP_SD_STATE_SUSPENDED, so the latch is always set there too, and hoisting it
# would silence the #953 arm in exactly the case #953 shipped for.
#
# Two more markers pin the LATCH itself, which #988 put inside the poll loop and
# which the test now models as a loop rather than as an injected boolean: it must
# sit after the #690 early-exit and before the arm that consumes it.
#
# WHAT THESE GREPS DO NOT PIN, stated rather than implied: that the latch does
# not also `break`. Adding one would still satisfy every marker here while
# destroying the premise of the "cause already lifted" case -- breaking ends the
# wait at the instant the teardown becomes visible, which is also the instant the
# cause is still visible, so that case could never be reached. There is no cheap
# textual check for it; it is held by the test file's own FIDELITY note and by
# review. (A grep for `break` in the loop was tried and rejected: the #690
# early-exit is a legitimate `break` two lines above, so the check would have to
# know which one it was looking at, which is parsing C -- the thing #1032 exists
# to get this repo out of.)
$(SUSPEND_BIN): test_953_bench_suspend_diagnosis.c test_framework.h $(SD_BENCH_SRC) $(RECIPES)
	@a=`grep -nF 'SD:BENCH refused' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 r=`grep -nF 'sd_card_manager_LogWriteRefusal("SD:BENCH");' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 b=`grep -nF '} else if (why != NULL) {' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 d=`grep -nF '} else if (armTornDown) {' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 c=`grep -nF 'SD:BENCH - File not ready after timeout' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 test -n "$$a" && test -n "$$r" && test -n "$$b" && test -n "$$d" && test -n "$$c" \
	   && test "$$a" -lt "$$r" && test "$$r" -lt "$$b" \
	   && test "$$b" -lt "$$d" && test "$$d" -lt "$$c" \
	   || { echo "ERROR: the SD:BENCHmark file-not-ready cascade in $(SD_BENCH_SRC)"; \
	        echo "       is no longer dirFull -> recorded refusal -> suspend ->"; \
	        echo "       torn-down -> card, or an arm was reworded, moved or"; \
	        echo "       duplicated (markers found at"; \
	        echo "       a='$$a' r='$$r' b='$$b' d='$$d' c='$$c')."; \
	        echo "       test_953_bench_suspend_diagnosis.c models THAT ordering and"; \
	        echo "       its whole point is that the order is the fix -- re-read both"; \
	        echo "       before changing either."; \
	        exit 1; }
	@e=`grep -nF 'if (sd_card_manager_StartupDirFull() || sd_card_manager_WriteArmRefused()) {' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 f=`grep -nF 'armTornDown = true;' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 d=`grep -nF '} else if (armTornDown) {' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 test -n "$$e" && test -n "$$f" && test -n "$$d" \
	   && test "$$e" -lt "$$f" && test "$$f" -lt "$$d" \
	   || { echo "ERROR: #988's torn-down latch in $(SD_BENCH_SRC) is gone, moved out"; \
	        echo "       of the ready-wait poll loop, or duplicated (markers found at"; \
	        echo "       early-exit='$$e' latch='$$f' arm='$$d')."; \
	        echo "       test_953_bench_suspend_diagnosis.c models the latch as part of"; \
	        echo "       the LOOP -- that is how it distinguishes 'torn down, no cause"; \
	        echo "       ever observable' from 'torn down by a cause that has since"; \
	        echo "       lifted'. Re-read both before changing either."; \
	        exit 1; }
# #988's RECONCILIATION READ. The loop's latch has a sampling gap it cannot close
# itself -- the body samples `mode` and then yields 10 ms before the `readyWait <
# 500` bound is re-tested, so a teardown in that final delay is observed by
# nobody -- and the fix is one more sample at the head of the !IsWriteReady()
# block. Two properties, both grep-checkable and both load-bearing:
#
#   POSITION. It must sit AFTER the in-loop latch and BEFORE the arm that
#     consumes it. Moved above the loop it would sample the arm this callback
#     just published and could never observe a teardown at all.
#   THE `||`. Pinned by matching the literal `armTornDown = armTornDown ||`
#     rather than just the variable. A plain `armTornDown = (mode != WRITE)`
#     would satisfy a position-only check while overwriting the loop's finding
#     whenever a different caller had re-armed WRITE -- reintroducing #988
#     through its own fix. `the_reconciliation_ors_it_does_not_overwrite_the_
#     latch` is the test that models that mutation.
#
# WHAT THIS DOES NOT PIN: that the read is inside the !IsWriteReady() block
# rather than merely between the two markers, and that the loop's own latch was
# not deleted in favour of it (the guard above holds that one). Line order is all
# grep has; the rest is the comment at the firmware site and review.
	@f=`grep -nF 'armTornDown = true;' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 g=`grep -nF 'armTornDown = armTornDown ||' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 d=`grep -nF '} else if (armTornDown) {' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 test -n "$$f" && test -n "$$g" && test -n "$$d" \
	   && test "$$f" -lt "$$g" && test "$$g" -lt "$$d" \
	   || { echo "ERROR: #988's post-loop reconciliation read in $(SD_BENCH_SRC) is"; \
	        echo "       gone, moved out of the file-not-ready block, or rewritten as"; \
	        echo "       an assignment (markers found at latch='$$f'"; \
	        echo "       reconcile='$$g' arm='$$d')."; \
	        echo "       It must read 'armTornDown = armTornDown || (...)' and sit"; \
	        echo "       between the loop's latch and the arm that consumes it."; \
	        echo "       test_953_bench_suspend_diagnosis.c models it as a separate"; \
	        echo "       step (bench_reconcile) for exactly that reason. Re-read both"; \
	        echo "       before changing either."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(SUSPEND_BIN) test_953_bench_suspend_diagnosis.c

# Every suite, and every one of the TWENTY-EIGHT binaries: main's twenty-seven
# plus this PR's own #970/#991 $(BIN970). The count is DERIVED, not carried: it is
# `run`'s prerequisite count at this head, and the previous value (TWENTY-FOUR,
# true at the 2026-10-01 refresh) was already false by this one, because main
# added $(ARM_BIN), $(NAME_BIN), $(FAILNEXT_BIN) and $(FAILNEXT_REAL_BIN) and a
# hand-written total does not move with them. Re-derive it rather than trusting
# it -- the comment at the bottom of this file records both sides' counts being
# stale for the same reason once already. Resolved the way this block always is --
# every side's target rule kept INTACT, only `run` and `clean` unioned, because a
# duplicated rule here would silently shadow one of them. This branch's comment
# said "now seven binaries", true when written and false now; corrected rather
# than carried, since a stale count is simply false to the next reader. All five
# of this branch's own variables -- BIN970, STREAMING_SRC, STREAMING_HDR,
# JSON_ENC_SRC, NANOPB_ENC_SRC -- were checked to be branch-OWN additions and not
# names main has since renamed or retired, which is the trap fw#976 hit.
$(FAILNEXT_BIN): test_981_sd_failnext_hook.c test_framework.h $(SD_MANAGER_SRC) $(SD_BENCH_SRC) $(RECIPES)
	@grep -qF 'static volatile bool gFailNextWrite = false;' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: gFailNextWrite is no longer declared in $(SD_MANAGER_SRC)."; \
	       echo "       test_981_sd_failnext_hook.c models its one-shot semantics; re-read both."; \
	       exit 1; }
	@# #1013: the ARM is USB-ONLY. This hook exists to make an SD write fail,
	@# and SCPI over TCP has no authentication, so arming must cost physical
	@# presence at the bench. Nothing else in the host suite can see this: the
	@# C tests above drive sd_card_manager's arm/consume contract directly and
	@# never go through the SCPI handler, so removing the gate leaves every one
	@# of them green. Checked as a SHAPE inside the setter's own body rather
	@# than anywhere in the file -- a ContextIsTcp call in some other handler
	@# (there are two, for #598) must not satisfy this.
	@sed -n '/^scpi_result_t SCPI_StorageSDFailNextSet(/,/^}/p' $(SD_BENCH_SRC) \
	  | grep -qF 'wifi_tcp_server_ContextIsTcp(context)' \
	  || { echo "ERROR: SCPI_StorageSDFailNextSet no longer refuses the TCP transport."; \
	       echo "       #1013 gated this ARM to USB because the command's purpose is to"; \
	       echo "       cause a write failure and TCP SCPI is unauthenticated. If this is"; \
	       echo "       deliberate, the wiki row and that decision need updating together."; \
	       exit 1; }
	@# ... and that the refusal PRECEDES the parameter read, so a refused
	@# command does no work and leaves no state behind.
	@sed -n '/^scpi_result_t SCPI_StorageSDFailNextSet(/,/^}/p' $(SD_BENCH_SRC) \
	  | grep -nE 'ContextIsTcp|SCPI_ParamInt32' | head -2 \
	  | awk -F: 'NR==1 && $$2 !~ /ContextIsTcp/ { exit 1 }' \
	  || { echo "ERROR: the #1013 TCP refusal no longer precedes SCPI_ParamInt32 in"; \
	       echo "       SCPI_StorageSDFailNextSet. A command that will not be honoured"; \
	       echo "       must not consume its argument first."; \
	       exit 1; }
	@# The QUERY is deliberately NOT gated (health visibility). If a future
	@# edit gates it too, that is a decision about hiding an armed hazard from
	@# a remote operator and belongs in review, not in a silent diff.
	@sed -n '/^scpi_result_t SCPI_StorageSDFailNextGet(/,/^}/p' $(SD_BENCH_SRC) \
	  | grep -qF 'wifi_tcp_server_ContextIsTcp' \
	  && { echo "ERROR: SCPI_StorageSDFailNextGet is now transport-gated."; \
	       echo "       #1013 left the QUERY reachable on purpose: it answers 'is a fault"; \
	       echo "       injector armed on this device', which is health visibility a remote"; \
	       echo "       operator should have. Gating it hides the hazard instead of the arm."; \
	       exit 1; } || true
	@# #981 post-audit (PR #1013 BLOCKING finding 2): the four independent
	@# `grep -qF ... || ok=0` checks this replaced only proved every TOKEN was
	@# present somewhere in the block -- not that they occurred in the right
	@# ORDER or that the arm actually gets consumed. An audit mutated the real
	@# source in memory (moving taskEXIT_CRITICAL() before the armed test, and
	@# separately flipping the real `injectWriteFailure = true;` to `= false;`)
	@# and every one of the four old checks kept passing. This is a POSITIONAL
	@# check (line numbers within the bounded block, strictly increasing) and
	@# it now also checks for `injectWriteFailure = true;`, which the old
	@# version never looked for at all -- that omission is exactly what let
	@# the second mutation above through silently. Positional, not just
	@# present, also means the UNMOUNT_DISK gate token below cannot be
	@# reordered to after the clear/inject without failing this too.
	@sed -n '/bool injectWriteFailure = false;/,/if (injectWriteFailure) {/p' $(SD_MANAGER_SRC) > /tmp/.fw981_block.$$$$; \
	 enter=`grep -nF 'taskENTER_CRITICAL();' /tmp/.fw981_block.$$$$ | head -1 | cut -d: -f1`; \
	 gatestart=`grep -nF 'if (gFailNextWrite &&' /tmp/.fw981_block.$$$$ | head -1 | cut -d: -f1`; \
	 gatestate=`grep -nF 'SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK) {' /tmp/.fw981_block.$$$$ | head -1 | cut -d: -f1`; \
	 clear=`grep -nF 'gFailNextWrite = false;' /tmp/.fw981_block.$$$$ | head -1 | cut -d: -f1`; \
	 inject=`grep -nF 'injectWriteFailure = true;' /tmp/.fw981_block.$$$$ | head -1 | cut -d: -f1`; \
	 exitc=`grep -nF 'taskEXIT_CRITICAL();' /tmp/.fw981_block.$$$$ | head -1 | cut -d: -f1`; \
	 rm -f /tmp/.fw981_block.$$$$; \
	 test -n "$$enter" && test -n "$$gatestart" && test -n "$$gatestate" \
	   && test -n "$$clear" && test -n "$$inject" && test -n "$$exitc" \
	   && test "$$enter" -lt "$$gatestart" && test "$$gatestart" -lt "$$gatestate" \
	   && test "$$gatestate" -lt "$$clear" && test "$$clear" -lt "$$inject" \
	   && test "$$inject" -lt "$$exitc" \
	  || { echo "ERROR: the FAILNext consume site in $(SD_MANAGER_SRC) is no"; \
	       echo "       longer, IN THIS ORDER: taskENTER_CRITICAL() ->"; \
	       echo "       if(gFailNextWrite && ...UNMOUNT_DISK){ clear;"; \
	       echo "       inject=true } -> taskEXIT_CRITICAL(). Token PRESENCE"; \
	       echo "       alone is not enough -- moving taskEXIT_CRITICAL before"; \
	       echo "       the test still has every token present but destroys the"; \
	       echo "       read-modify-write atomicity, and dropping the"; \
	       echo "       UNMOUNT_DISK gate re-opens the truncation this hook was"; \
	       echo "       corrected to close (enter=$$enter gatestart=$$gatestart"; \
	       echo "       gatestate=$$gatestate clear=$$clear inject=$$inject"; \
	       echo "       exit=$$exitc)."; \
	       echo "       test_981_sd_failnext_hook.c models exactly this shape;"; \
	       echo "       re-read both before changing either."; \
	       exit 1; }
	@a=`grep -nF 'gFailNextWrite = false;' $(SD_MANAGER_SRC) | tail -1 | cut -d: -f1`; \
	 b=`grep -nF 'static bool isInitDone = false;' $(SD_MANAGER_SRC) | cut -d: -f1`; \
	 test -n "$$a" && test -n "$$b" && test "$$a" -lt "$$b" && test $$(($$b - $$a)) -lt 10 \
	  || { echo "ERROR: the #409 reset-scrub of gFailNextWrite in"; \
	       echo "       sd_card_manager_Init() is no longer immediately before the"; \
	       echo "       isInitDone guard in $(SD_MANAGER_SRC) (a='$$a' b='$$b') --"; \
	       echo "       a reboot may no longer clear an outstanding arm."; \
	       exit 1; }
	@sed -n '/void sd_card_manager_SetFailNextWrite(bool arm) {/,/bool sd_card_manager_FailNextWriteArmed(void) {/p' $(SD_MANAGER_SRC) > /tmp/.fw981_setter.$$$$; \
	 ok=1; \
	 grep -qF 'gFailNextWrite = arm;' /tmp/.fw981_setter.$$$$ || ok=0; \
	 grep -qF 'taskENTER_CRITICAL();' /tmp/.fw981_setter.$$$$ && ok=0; \
	 rm -f /tmp/.fw981_setter.$$$$; \
	 test "$$ok" = 1 \
	  || { echo "ERROR: sd_card_manager_SetFailNextWrite() in $(SD_MANAGER_SRC) is"; \
	       echo "       no longer a plain store (either the store moved, or a critical"; \
	       echo "       section was added) -- the #981 atomicity argument depends on"; \
	       echo "       this being a plain store; re-verify it before changing either."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(FAILNEXT_BIN) test_981_sd_failnext_hook.c

# #1124 r40: regenerated whenever the source or the splicer changes, so the
# binary always runs the functions as they are in the tree. The splicer FAILS
# (and so does the build) when a listed function is renamed, duplicated or
# loses its column-0 closing brace.
$(REALSCAN1124_GEN): splice_c_funcs.py $(SD_MANAGER_SRC) $(RECIPES)
	python3 splice_c_funcs.py $(SD_MANAGER_SRC) $@ $(REALSCAN1124_FUNCS)

$(REALSCAN1124_BIN): test_1124_r40_real_scan.c test_framework.h $(REALSCAN1124_GEN) \
                     $(FW_UTIL)/SdManifest.h $(FW_UTIL)/CRC32.h
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $@ test_1124_r40_real_scan.c

# #1368: the inspector and its one stale-manifest caller, copied verbatim with
# the REAL SD_MANIFEST_LINE_MAX / SD_MANIFEST_PEEK_CHUNK definitions, so the
# harness reads the buffer size the firmware reads. Each definition must be
# found exactly once or the build stops (a renamed macro must not leave the
# test compiling against nothing).
$(INSP1368_GEN): splice_c_funcs.py $(SD_MANAGER_SRC) $(RECIPES)
	@test `grep -c '^#define SD_MANIFEST_LINE_MAX ' $(SD_MANAGER_SRC)` = 1 \
	  && test `grep -c '^#define SD_MANIFEST_PEEK_CHUNK ' $(SD_MANAGER_SRC)` = 1 \
	  || { echo "ERROR: #1368: SD_MANIFEST_LINE_MAX / SD_MANIFEST_PEEK_CHUNK not each"; \
	       echo "       defined exactly once in $(SD_MANAGER_SRC)"; exit 1; }
	@# CR stripped first: .gitattributes checks *.c out CRLF, and with a
	@# trailing \r every line "ends in a non-backslash", so the range below
	@# stopped after the macro's FIRST line and swallowed the next #define
	@# into the continuation (CI, first push of #1368).
	@{ tr -d '\r' < $(SD_MANAGER_SRC) | sed -n '/^#define SD_MANIFEST_LINE_MAX /,/[^\\]$$/p'; \
	   tr -d '\r' < $(SD_MANAGER_SRC) | grep '^#define SD_MANIFEST_PEEK_CHUNK '; } > $@.defs
	python3 splice_c_funcs.py $(SD_MANAGER_SRC) $@.funcs \
	  sd_InspectManifestPathOverwritable sd_RemoveStaleManifestAt
	@cat $@.defs $@.funcs > $@ && rm -f $@.defs $@.funcs

$(INSP1368_BIN): test_1368_inspector_real.c test_framework.h $(INSP1368_GEN) \
                 $(FW_UTIL)/SdManifest.h
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $@ test_1368_inspector_real.c

# #981 (post-audit): the BEHAVIOURAL half -- see FAILNEXT_REAL_BIN's comment
# above. Extracts the whole real SDCardWrite() verbatim, splices it between
# the checked-in head/tail scaffolding, compiles the result, and RUNS it; a
# non-zero exit fails the build exactly like any other test binary here.
# `$(SD_MANAGER_SRC)` is a prerequisite so an edit to the real snippet
# re-triggers this; the head/tail files are prerequisites so an edit to the
# assertions does too.
$(SPIBUS1337_BIN): test_1337_spibus_stats_budget.head.c test_1337_spibus_stats_budget.tail.c \
                  ../../firmware/src/services/SCPI/ScpiBoundedWrite.h \
                   test_framework.h $(SCPI_IFACE_SRC) $(RECIPES) \
                   ../../firmware/src/config/default/driver/spi/drv_spi.h \
                   ../../firmware/src/config/default/driver/winc/include/dev/wdrv_winc_spi.h \
                   ../../firmware/src/config/default/driver/sdspi/drv_sdspi.h
	@grep -h '^#define \(WDRV_WINC_SPI_EXH_RING_LEN\|DRV_SPI_LONG_HOLD_RING_LEN\|DRV_SDSPI_DETECT_RING_LEN\) ' \
	   ../../firmware/src/config/default/driver/spi/drv_spi.h \
	   ../../firmware/src/config/default/driver/winc/include/dev/wdrv_winc_spi.h \
	   ../../firmware/src/config/default/driver/sdspi/drv_sdspi.h > $@.rings; \
	 test `wc -l < $@.rings` -eq 3 \
	  || { echo "ERROR: expected the three ring-length #defines in the driver headers"; \
	       rm -f $@.rings; exit 1; }; \
	 sed -n -e '/^\/\* #1234: longest SYSTem:DIAGnostic:SPIBus:STATs? reply/,/^}/p' \
	        -e '/^static scpi_result_t SCPI_DiagSpiBusStatsGet(scpi_t \* context)/,/^}/p' \
	        $(SCPI_IFACE_SRC) > $@.body; \
	 lines=`wc -l < $@.body | tr -d ' '`; \
	 last=`tail -1 $@.body | tr -d '[:space:]'`; \
	 grep -q '^static scpi_result_t SpiBusSdDetectStatsGet' $@.body && \
	 test `grep -c '^static scpi_result_t SCPI_DiagSpiBusStatsGet' $@.body` -eq 1 && \
	 test "$$lines" -ge 120 && test "$$lines" -le 330 && test "$$last" = "}" \
	  || { echo "ERROR: could not extract the SPIBus:STATs? budget blocks, the #1657"; \
	       echo "       SD view (SpiBusSdDetectStatsGet) and the handler"; \
	       echo "       from $(SCPI_IFACE_SRC): got $$lines lines ending in '$$last'."; \
	       rm -f $@.rings $@.body; exit 1; }; \
	 cat $@.rings test_1337_spibus_stats_budget.head.c $@.body test_1337_spibus_stats_budget.tail.c > $@.gen.c; \
	 rm -f $@.rings $@.body; \
	 $(CC) $(CFLAGS) -Wno-unused-function -I. -o $@ $@.gen.c; \
	 status=$$?; rm -f $@.gen.c; exit $$status

$(HANDOVER1657_BIN): test_1657_spi_handover.head.c test_1657_spi_handover.tail.c \
                    test_framework.h ../../firmware/src/config/default/driver/spi/src/drv_spi.c $(RECIPES)
	@# #1657: the capture helper and the arm/get pair, each from its signature
	@# through the next column-0 '}'.
	@sed -n -e '/^static void lDRV_SPI_HandoverNote(DRV_SPI_OBJ\* const dObj,/,/^}/p' \
	        -e '/^void DRV_SPI_HandoverArm(const DRV_HANDLE handle)[[:space:]]*$$/,/^}/p' \
	        -e '/^bool DRV_SPI_HandoverGet(const DRV_HANDLE handle, bool\* const prevOther,/,/^}/p' \
	        ../../firmware/src/config/default/driver/spi/src/drv_spi.c > $@.body; \
	 lines=`wc -l < $@.body | tr -d ' '`; \
	 last=`tail -1 $@.body | tr -d '[:space:]'`; \
	 grep -q '^static void lDRV_SPI_HandoverNote' $@.body && \
	 grep -q '^void DRV_SPI_HandoverArm' $@.body && \
	 grep -q '^bool DRV_SPI_HandoverGet' $@.body && \
	 test "$$lines" -ge 30 && test "$$lines" -le 120 && test "$$last" = "}" \
	  || { echo "ERROR: could not extract lDRV_SPI_HandoverNote(), DRV_SPI_HandoverArm()"; \
	       echo "       and DRV_SPI_HandoverGet() from drv_spi.c: got $$lines lines"; \
	       echo "       ending in '$$last'. Each range is its signature through the"; \
	       echo "       next column-0 '}'."; \
	       rm -f $@.body; exit 1; }; \
	 cat test_1657_spi_handover.head.c $@.body test_1657_spi_handover.tail.c > $@.gen.c; \
	 rm -f $@.body; \
	 $(CC) $(CFLAGS) -I. -o $@ $@.gen.c; \
	 status=$$?; rm -f $@.gen.c; exit $$status

$(DETECT1657_BIN): test_1657_detect_stats.head.c test_1657_detect_stats.tail.c \
                  test_framework.h $(SDSPI_DRV_SRC) $(RECIPES) \
                  ../../firmware/src/config/default/driver/sdspi/drv_sdspi.h
	@# #1657: the two poll helpers and the getter, each from its signature
	@# through the next column-0 '}', plus the real ring-length #define.
	@grep -h '^#define DRV_SDSPI_DETECT_RING_LEN ' \
	   ../../firmware/src/config/default/driver/sdspi/drv_sdspi.h > $@.ring; \
	 sed -n -e '/^static void lDRV_SDSPI_DetectPollDone(DRV_SDSPI_OBJ\* const dObj, uint8_t kind)[[:space:]]*$$/,/^}/p' \
	        -e '/^static uint8_t lDRV_SDSPI_DetectCmdErrorKind(const DRV_SDSPI_OBJ\* const dObj)[[:space:]]*$$/,/^}/p' \
	        -e '/^void DRV_SDSPI_GetDetectStats(SYS_MODULE_OBJ object, DRV_SDSPI_DETECT_STATS\* stats)[[:space:]]*$$/,/^}/p' \
	        $(SDSPI_DRV_SRC) > $@.body; \
	 lines=`wc -l < $@.body | tr -d ' '`; \
	 last=`tail -1 $@.body | tr -d '[:space:]'`; \
	 test `wc -l < $@.ring` -eq 1 && \
	 grep -q '^static void lDRV_SDSPI_DetectPollDone' $@.body && \
	 grep -q '^static uint8_t lDRV_SDSPI_DetectCmdErrorKind' $@.body && \
	 grep -q '^void DRV_SDSPI_GetDetectStats' $@.body && \
	 test "$$lines" -ge 60 && test "$$lines" -le 200 && test "$$last" = "}" \
	  || { echo "ERROR: could not extract lDRV_SDSPI_DetectPollDone(),"; \
	       echo "       lDRV_SDSPI_DetectCmdErrorKind() and DRV_SDSPI_GetDetectStats()"; \
	       echo "       (or DRV_SDSPI_DETECT_RING_LEN) from the SD driver: got $$lines"; \
	       echo "       lines ending in '$$last'. Each range is its signature through"; \
	       echo "       the next column-0 '}'."; \
	       rm -f $@.ring $@.body; exit 1; }; \
	 cat $@.ring test_1657_detect_stats.head.c $@.body test_1657_detect_stats.tail.c > $@.gen.c; \
	 rm -f $@.ring $@.body; \
	 $(CC) $(CFLAGS) -I. -o $@ $@.gen.c; \
	 status=$$?; rm -f $@.gen.c; exit $$status

$(BOIF1337_BIN): test_1337_buffer_op_in_flight.head.c test_1337_buffer_op_in_flight.tail.c \
                 test_framework.h $(SD_MANAGER_SRC) $(RECIPES)
	@# #1424 audit r2: BufferOpInFlight asks the driver through
	@# sd_card_manager_AbortedXferPending(), so that helper is extracted too.
	@sed -n -e '/^bool sd_card_manager_AbortedXferPending(void) {/,/^}/p' \
	        -e '/^bool sd_card_manager_BufferOpInFlight(void) {/,/^}/p' $(SD_MANAGER_SRC) > $@.body; \
	 lines=`wc -l < $@.body | tr -d ' '`; \
	 last=`tail -1 $@.body | tr -d '[:space:]'`; \
	 grep -q '^bool sd_card_manager_AbortedXferPending(void) {' $@.body && \
	 grep -q '^bool sd_card_manager_BufferOpInFlight(void) {' $@.body && \
	 test "$$lines" -ge 8 && test "$$lines" -le 90 && test "$$last" = "}" \
	  || { echo "ERROR: could not extract sd_card_manager_AbortedXferPending() and"; \
	       echo "       sd_card_manager_BufferOpInFlight() from"; \
	       echo "       $(SD_MANAGER_SRC): got $$lines lines ending in '$$last'."; \
	       echo "       Each range is its signature through the next column-0 '}'."; \
	       rm -f $@.body; exit 1; }; \
	 cat test_1337_buffer_op_in_flight.head.c $@.body test_1337_buffer_op_in_flight.tail.c > $@.gen.c; \
	 rm -f $@.body; \
	 $(CC) $(CFLAGS) -I. -o $@ $@.gen.c; \
	 status=$$?; rm -f $@.gen.c; exit $$status

$(FAILNEXT_REAL_BIN): test_981_sd_failnext_real_consume.head.c test_981_sd_failnext_real_consume.tail.c \
                     $(FW_UTIL)/CRC32.h $(FW_UTIL)/CRC32.c $(SD_MANAGER_SRC) $(RECIPES)
	@sed -n '/static int SDCardWrite() {/,/^}/p' $(SD_MANAGER_SRC) > /tmp/.fw981_real_body.$$$$; \
	 lines=`wc -l < /tmp/.fw981_real_body.$$$$ | tr -d ' '`; \
	 last=`tail -1 /tmp/.fw981_real_body.$$$$ | tr -d '[:space:]'`; \
	 test "$$lines" -ge 20 && test "$$lines" -le 300 && test "$$last" = "}" \
	  || { echo "ERROR: could not extract SDCardWrite() from $(SD_MANAGER_SRC)."; \
	       echo "       The range is 'static int SDCardWrite() {' through the"; \
	       echo "       next line starting in column 0 with '}', i.e. the WHOLE"; \
	       echo "       function; got $$lines lines ending in '$$last'. Either"; \
	       echo "       the signature was reworded (0 lines), or the closing"; \
	       echo "       brace is no longer in column 0 so the range ran to EOF."; \
	       echo "       DELIBERATELY a loose sanity bound, not an exact count:"; \
	       echo "       a tight count would fail the BUILD on the very source"; \
	       echo "       mutations this binary is supposed to catch by RUNNING"; \
	       echo "       the code, turning a precise behavioural verdict back"; \
	       echo "       into a text-shape one. See the head file's round-2/3"; \
	       echo "       history for why that distinction cost two rounds."; \
	       rm -f /tmp/.fw981_real_body.$$$$; \
	       exit 1; }; \
	 cat test_981_sd_failnext_real_consume.head.c /tmp/.fw981_real_body.$$$$ test_981_sd_failnext_real_consume.tail.c > /tmp/.fw981_real_gen.$$$$.c; \
	 rm -f /tmp/.fw981_real_body.$$$$; \
	 $(CC) $(CFLAGS) -I$(FW_UTIL) -o $(FAILNEXT_REAL_BIN) /tmp/.fw981_real_gen.$$$$.c $(FW_UTIL)/CRC32.c; \
	 status=$$?; \
	 rm -f /tmp/.fw981_real_gen.$$$$.c; \
	 exit $$status

# Every suite, and every one of the eight binaries. Merge conflict (fw#961
# JSONESC_BIN vs fw#983 SUSPEND_BIN, both merging around the same time)
# resolved by keeping each side's target intact and merging only `run` and
# `clean` -- a duplicated rule here would silently shadow one of them.
# Every suite, and every one of the TWENTY-FIVE binaries: main's twenty-three plus
# this PR's own #981 $(FAILNEXT_BIN) and $(FAILNEXT_REAL_BIN). Resolved as this block
# always is -- every side's target rule kept INTACT, only `run` and `clean` unioned.
# All three of this branch's own variables (FAILNEXT_BIN, FAILNEXT_REAL_BIN,
# SD_MANAGER_SRC) were verified defined on this head and absent from main, i.e.
# genuine additions rather than names main has renamed or retired -- the fw#976 trap.

# $(RECIPES) is main's (#983) fix and applies to SPI913_BIN too, because it
# carries grep guards: a guard re-run only when its SOURCE changes is not
# re-run when the GUARD changes.
#
# This used to open with a count of the binaries and a merge ordinal, both of
# which went stale the moment the next branch landed -- it still said "seven"
# and "Third merge" while the list above `run` had reached twelve and the
# eighth. A count belongs in exactly one place, and that place is the banner
# over `run`, which is the line a resolution actually has to touch.
# #1121: the same three guards as $(SUSPEND_BIN), against the OTHER file.
#
# GUARD 1 -- THE FIVE-ARM ORDER. This site's cascade is
# dirFull -> diskFull -> suspend -> tornDown -> generic, and every adjacent
# swap destroys a shipped fix: suspend above either recorded verdict
# re-diagnoses a refusal that a later suspension merely followed (#953's own
# mis-diagnosis, pointed the other way); tornDown above the suspend arm
# silences #953 in #953's headline case (the WiFi/FW-update/quarantine teardown
# publishes BOTH through one app_SDCard_GracefulShutdown() call, so the latch is
# always set there); tornDown above either recorded verdict swallows the #689
# refuse text or #851's `%llu B free < %llu B floor` numbers, because both of
# those refusals clear `mode` as part of themselves.
$(STARTARM_BIN): test_1121_start_streaming_arm_cascade.c test_framework.h \
                $(SCPI_INTERFACE_SRC) $(RECIPES)
	@a=`grep -nF 'SD start refused (#689): ' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 b=`grep -nF '} else if (sd_card_manager_StartupDiskFull()) {' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 r=`grep -nF 'sd_card_manager_LogWriteRefusal("STR:START");' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 c=`grep -nF '} else if (why != NULL) {' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 d=`grep -nF '} else if (armTornDown) {' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 e=`grep -nF 'SD file not ready after %d ms' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 test -n "$$a" && test -n "$$b" && test -n "$$r" && test -n "$$c" && test -n "$$d" \
	   && test -n "$$e" \
	   && test "$$a" -lt "$$b" && test "$$b" -lt "$$r" && test "$$r" -lt "$$c" \
	   && test "$$c" -lt "$$d" && test "$$d" -lt "$$e" \
	   || { echo "ERROR: the SYST:STR:START file-not-ready cascade in"; \
	        echo "       $(SCPI_INTERFACE_SRC) is no longer dirFull -> diskFull ->"; \
	        echo "       recorded refusal -> suspend -> torn-down -> generic, or an"; \
	        echo "       arm was reworded, moved or duplicated (markers found at"; \
	        echo "       a='$$a' b='$$b' r='$$r' c='$$c' d='$$d' e='$$e')."; \
	        echo "       test_1121_start_streaming_arm_cascade.c models THAT"; \
	        echo "       ordering and its whole point is that the order is the fix"; \
	        echo "       -- re-read both before changing either."; \
	        exit 1; }
# GUARD 2 -- THE IN-LOOP LATCH, between the early-exit and the arm that reads
# it. The early-exit marker is matched in FULL, including its
# `|| sd_card_manager_StartupDiskFull()` term: this site breaks on BOTH
# recorded flags where the SD:BENCHmark twin breaks on dir-full alone, and
# `the_loop_early_exits_on_either_recorded_flag` models it that way. Drop
# either term and this grep finds nothing and the build stops.
# #1480 added a third term, sd_card_manager_WriteArmRefused(), on the NEXT line
# (modelled by `the_wait_breaks_only_on_a_reason_and_a_dead_arm`); it is pinned
# as line f+1, so dropping it stops the build too.
	@f=`grep -nF 'if (sd_card_manager_StartupDirFull() || sd_card_manager_StartupDiskFull() ||' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 g=`grep -nF 'armTornDown = true;' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 d=`grep -nF '} else if (armTornDown) {' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 test -n "$$f" && test -n "$$g" && test -n "$$d" \
	   && sed -n "$$((f+1))p" $(SCPI_INTERFACE_SRC) | grep -qF 'sd_card_manager_WriteArmRefused()) {' \
	   && test "$$f" -lt "$$g" && test "$$g" -lt "$$d" \
	   || { echo "ERROR: #1121's torn-down latch in $(SCPI_INTERFACE_SRC) is gone,"; \
	        echo "       moved out of the ready-wait poll loop, duplicated, or the"; \
	        echo "       loop's early-exit no longer tests BOTH recorded flags"; \
	        echo "       (markers found at early-exit='$$f' latch='$$g' arm='$$d')."; \
	        echo "       test_1121_start_streaming_arm_cascade.c models the latch as"; \
	        echo "       part of the LOOP -- that is how it distinguishes 'torn down,"; \
	        echo "       no cause ever observable' from 'torn down by a cause that has"; \
	        echo "       since lifted'. Re-read both before changing either."; \
	        exit 1; }
# GUARD 3 -- THE RECONCILIATION READ. Position (after the in-loop latch, before
# the arm that consumes it) and the `||` (matched literally, not just the
# variable name -- a plain `armTornDown = (mode != WRITE)` would satisfy a
# position-only check while overwriting the loop's finding whenever a different
# caller had re-armed WRITE in the meantime). Same two properties, same reasons,
# as the twin's third guard.
#
# WHAT THIS DOES NOT PIN, identically to the twin: that the read is inside the
# !IsWriteReady() block rather than merely between the two markers, and that the
# loop's own latch was not deleted in favour of it (guard 2 holds that one).
# Line order is all grep has; the rest is the comment at the firmware site and
# review.
	@g=`grep -nF 'armTornDown = true;' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 h=`grep -nF 'armTornDown = armTornDown ||' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 d=`grep -nF '} else if (armTornDown) {' $(SCPI_INTERFACE_SRC) | cut -d: -f1`; \
	 test -n "$$g" && test -n "$$h" && test -n "$$d" \
	   && test "$$g" -lt "$$h" && test "$$h" -lt "$$d" \
	   || { echo "ERROR: #1121's post-loop reconciliation read in"; \
	        echo "       $(SCPI_INTERFACE_SRC) is gone, moved out of the"; \
	        echo "       file-not-ready block, or rewritten as an assignment"; \
	        echo "       (markers found at latch='$$g' reconcile='$$h' arm='$$d')."; \
	        echo "       It must read 'armTornDown = armTornDown || (...)' and sit"; \
	        echo "       between the loop's latch and the arm that consumes it."; \
	        echo "       test_1121_start_streaming_arm_cascade.c models it as a"; \
	        echo "       separate step (start_reconcile) for exactly that reason."; \
	        echo "       Re-read both before changing either."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(STARTARM_BIN) test_1121_start_streaming_arm_cascade.c

# #1098 guard helper. Counts LITERAL occurrences of a pattern inside ONE
# function body, bounded by the next column-0 `scpi_result_t` signature -- so
# the counts below are per-callback and cannot be satisfied by one of the ~17
# OTHER Take/Give sites elsewhere in the same file, which a whole-file
# `grep -c` could not distinguish. index() is literal, so `()` and `;` in the
# patterns need no regex escaping.
#   $(1)=source file   $(2)=function name   $(3)=literal pattern
# #908 (r9): like CNT_IN_FN but anchored on the DEFINITION, not the first
# declaration. CNT_IN_FN matches "^(static )?scpi_result_t <fn>[(]" and then
# exits at the next such line -- so for a function with a FORWARD DECLARATION
# it starts at the prototype and exits immediately, counting 0. Both
# ADCChanCalm/CalbSetClaimed are forward-declared, so the generic helper
# reports 0 for a body that plainly contains the pattern.
# ⚠ A guard that expects ABSENCE would PASS vacuously on that 0, so this is
# worth knowing beyond this row.
CNT_IN_FN_DEF = awk -v fn="$(2)" -v pat='$(3)' \
	'$$0 ~ "^(static )?scpi_result_t " fn "[(]" && /{[[:space:]]*$$/ { f=1; next } \
	 f && /^(static )?scpi_result_t .*{[[:space:]]*$$/                { exit } \
	 f && index($$0, pat)                                             { n++ } \
	 END { print n+0 }' $(1)

CNT_IN_FN = awk -v fn="$(2)" -v pat='$(3)' \
	'$$0 ~ "^(static )?scpi_result_t " fn "[(]" { f=1; next } \
	 f && /^(static )?scpi_result_t /           { exit } \
	 f && index($$0, pat)                       { n++ } \
	 END { print n+0 }' $(1)

# #1098 guard helper. Prints "<take line> <loop line> <give line>", relative to
# the file, for one function body -- 0 for any marker not found.
#   $(1)=source file   $(2)=function name
ORDER_IN_FN = awk -v fn="$(2)" \
	'$$0 ~ "^(static )?scpi_result_t " fn "[(]" { f=1; next } \
	 f && /^(static )?scpi_result_t /                { exit } \
	 f && index($$0, "SCPI_ResponseBuf_Take()")      { t=NR } \
	 f && index($$0, "LOG_MODULE_COUNT; i++")        { l=NR } \
	 f && index($$0, "SCPI_ResponseBuf_Give();")     { g=NR } \
	 END { print t+0, l+0, g+0 }' $(1)

# #1098: the Take/Give pairing of the four converted reply callbacks.
#
# GUARD 1 -- THE MIRRORED CONSTANT. test_1098 copies SCPI_RESPONSE_BUF_SIZE as
# FW_RESPONSE_BUF_SIZE and drives SCPI_StorageSDInfo's `len >= capacity`
# format-error branch off that exact value, so a stale copy would still build
# and still pass while testing the wrong boundary.
SCPI_BOUNDED_WRITE_H := ../../firmware/src/services/SCPI/ScpiBoundedWrite.h

$(REPLYBUF_BIN): test_1098_scpi_reply_buffer_pairing.c test_framework.h \
                $(SCPI_INTERFACE_SRC) $(SCPI_INTERFACE_H) $(SD_BENCH_SRC) \
                $(SCPI_BOUNDED_WRITE_H) $(FREERTOS_CONFIG_SRC) $(RECIPES)
	@grep -qE '^[[:space:]]*#define[[:space:]]+SCPI_RESPONSE_BUF_SIZE[[:space:]]+2048U' \
	     $(SCPI_INTERFACE_H) \
	   || { echo "ERROR: SCPI_RESPONSE_BUF_SIZE is no longer 2048U in"; \
	        echo "       $(SCPI_INTERFACE_H)."; \
	        echo "       test_1098_scpi_reply_buffer_pairing.c mirrors it as"; \
	        echo "       FW_RESPONSE_BUF_SIZE and drives SCPI_StorageSDInfo's"; \
	        echo "       format-error boundary off that exact value -- a stale"; \
	        echo "       copy tests the wrong boundary and still passes."; \
	        exit 1; }
# GUARD 2 -- EXACTLY ONE TAKE AND ONE GIVE PER LOG-LEVEL CALLBACK. This is the
# whole contract (SCPIInterface.h:141-182) reduced to something grep can hold:
# a second Give double-releases somebody else's hold, a missing one wedges
# gScpiRespMutex for every SCPI callback on BOTH transports (they wait
# portMAX_DELAY). Counted per function, so converting a NEIGHBOUR cannot
# satisfy this for a callback that was reverted.
	@for fn in SCPI_SysLogLevelSet SCPI_SysLogLevelGet SCPI_SysLogLevelAllSet; do \
	   t=`$(call CNT_IN_FN,$(SCPI_INTERFACE_SRC),$$fn,SCPI_ResponseBuf_Take())`; \
	   g=`$(call CNT_IN_FN,$(SCPI_INTERFACE_SRC),$$fn,SCPI_ResponseBuf_Give();)`; \
	   test "$$t" = "1" && test "$$g" = "1" \
	     || { echo "ERROR: $$fn in $(SCPI_INTERFACE_SRC) no longer holds the"; \
	          echo "       shared SCPI response buffer exactly once"; \
	          echo "       (found take=$$t give=$$g, both must be 1)."; \
	          echo "       Either it was reverted to a stack-local reply buffer"; \
	          echo "       (#1098, the bug) or its Take/Give no longer pair --"; \
	          echo "       a missing Give wedges gScpiRespMutex for every SCPI"; \
	          echo "       callback on both transports. test_1098 asserts the"; \
	          echo "       1:1 pairing on every return path; re-read both."; \
	          exit 1; }; \
	 done
# GUARD 3 -- ONE HOLD FOR THE WHOLE DUMP, in the two LOOP callbacks. Guard 2
# alone does not pin this: a take/give moved INSIDE the loop still counts 1 and
# 1 in the source while acquiring the mutex LOG_MODULE_COUNT times per query and
# dropping the hold between lines, letting a peer callback interleave its reply.
# Line order is what separates them -- take BEFORE the `for`, give AFTER it,
# which is the SCPI_SysInfoTextGet shape the fix follows.
# test_1098's per_iteration_syslog_get models the mutation this rejects.
	@for fn in SCPI_SysLogLevelGet SCPI_SysLogLevelAllSet; do \
	   set -- `$(call ORDER_IN_FN,$(SCPI_INTERFACE_SRC),$$fn)`; \
	   test "$$1" -gt 0 && test "$$2" -gt 0 && test "$$3" -gt 0 \
	     && test "$$1" -lt "$$2" && test "$$3" -gt "$$2" \
	     || { echo "ERROR: $$fn in $(SCPI_INTERFACE_SRC) no longer takes the"; \
	          echo "       shared buffer BEFORE its LOG_MODULE_COUNT loop and"; \
	          echo "       gives it back AFTER (take='$$1' for='$$2' give='$$3';"; \
	          echo "       0 means the marker is gone)."; \
	          echo "       A take/give moved INSIDE the loop still pairs 1:1 --"; \
	          echo "       guard 2 would not notice -- but blocks on the mutex"; \
	          echo "       once per module and drops the hold between lines."; \
	          echo "       test_1098 models that mutation"; \
	          echo "       (per_iteration_syslog_get) and asserts against it."; \
	          exit 1; }; \
	 done
# GUARD 4 -- SCPI_StorageSDInfo GIVES ON BOTH EXITS. The one site where the
# port is not mechanical: pre-#1098 its `len < 0 || len >= sizeof(result)`
# branch returned holding nothing, so it needed no release; post-fix it runs
# under the hold and GAINS one. Hence ONE take and TWO gives -- a count of 1
# means the error path leaks the mutex on every malformed CID.
# test_1098's leaky_sd_info models exactly that omission.
	@t=`$(call CNT_IN_FN,$(SD_BENCH_SRC),SCPI_StorageSDInfo,SCPI_ResponseBuf_Take())`; \
	 g=`$(call CNT_IN_FN,$(SD_BENCH_SRC),SCPI_StorageSDInfo,SCPI_ResponseBuf_Give();)`; \
	 test "$$t" = "1" && test "$$g" = "2" \
	   || { echo "ERROR: SCPI_StorageSDInfo in $(SD_BENCH_SRC) is no longer one"; \
	        echo "       take with a give on BOTH exits (found take=$$t give=$$g,"; \
	        echo "       must be 1 and 2)."; \
	        echo "       The second give is the format-error branch, which the"; \
	        echo "       pre-#1098 code did not need because it held nothing"; \
	        echo "       there. Drop it and a malformed CID wedges"; \
	        echo "       gScpiRespMutex permanently. test_1098 models that"; \
	        echo "       omission (leaky_sd_info) and asserts against it."; \
	        exit 1; }
# GUARD 5 -- THE THREE MIRRORED TIMING CONSTANTS. test_1098 copies
# SCPI_LOGLEVEL_WRITE_BUDGET_MS as FW_LOGLEVEL_BUDGET_MS, and derives
# MS_PER_STALLED_WRITE (1000) from SCPI_WRITE_MAX_RETRIES x
# SCPI_WRITE_RETRY_DELAY_MS. Drift in any of them silently moves where the
# guards fire while every assertion still passes -- guard2's "3 writes then
# latch" arithmetic is exactly 2000 / 900.
#
# NOTE the trailing [[:space:]]*$$ rather than a bare $$: these sources have
# CRLF line endings, so a `200$$` anchor never matches (the line ends "200\r").
# [[:space:]] covers the CR. A bare $$ here fails CLOSED -- the guard reports
# drift that has not happened -- which is the safe direction, but it would send
# the next reader hunting a constant that never moved.
	@grep -qE '^#define[[:space:]]+SCPI_LOGLEVEL_WRITE_BUDGET_MS[[:space:]]+2000U[[:space:]]*$$' \
	     $(SCPI_INTERFACE_SRC) \
	  && grep -qE '^#define[[:space:]]+SCPI_WRITE_MAX_RETRIES[[:space:]]+200[[:space:]]*$$' \
	     $(SCPI_INTERFACE_SRC) \
	  && grep -qE '^#define[[:space:]]+SCPI_WRITE_RETRY_DELAY_MS[[:space:]]+5[[:space:]]*$$' \
	     $(SCPI_INTERFACE_SRC) \
	   || { echo "ERROR: one of SCPI_LOGLEVEL_WRITE_BUDGET_MS (2000U),"; \
	        echo "       SCPI_WRITE_MAX_RETRIES (200) or"; \
	        echo "       SCPI_WRITE_RETRY_DELAY_MS (5) has changed in"; \
	        echo "       $(SCPI_INTERFACE_SRC)."; \
	        echo "       test_1098 mirrors all three (FW_LOGLEVEL_BUDGET_MS and"; \
	        echo "       MS_PER_STALLED_WRITE) and its guard-2 arithmetic depends"; \
	        echo "       on the exact values. Update both together."; \
	        exit 1; }
# GUARD 5b -- THE TICK MODEL. ScpiBoundedWrite_Decide bounds the hold with
# unsigned 32-bit subtraction and test_1098 asserts that across the wrap at
# 0xFFFFFFFF; both are exact only while TickType_t is 32 bits and one tick is
# one millisecond. Same two pins as test_947, against the same file.
	@grep -qE '^#define[[:space:]]+configTICK_RATE_HZ[[:space:]]+\( \( TickType_t \) 1000 \)[[:space:]]*$$' \
	     $(FREERTOS_CONFIG_SRC) \
	  && grep -qE '^#define[[:space:]]+configTICK_TYPE_WIDTH_IN_BITS[[:space:]]+TICK_TYPE_WIDTH_32_BITS[[:space:]]*$$' \
	     $(FREERTOS_CONFIG_SRC) \
	   || { echo "ERROR: the tick model changed in $(FREERTOS_CONFIG_SRC)"; \
	        echo "       (configTICK_RATE_HZ must be 1000 and"; \
	        echo "       configTICK_TYPE_WIDTH_IN_BITS TICK_TYPE_WIDTH_32_BITS)."; \
	        echo "       ScpiBoundedWrite_Decide's wrap arithmetic and"; \
	        echo "       test_1098's wrap assertions both assume 32-bit"; \
	        echo "       millisecond ticks; at another width the deadline is"; \
	        echo "       wrong in a way no assertion here would show."; \
	        exit 1; }
# GUARD 6 -- THE DUMP LOOPS STAY BOUNDED. Guard 3 pins only WHERE the take and
# give sit; it cannot see whether the writes between them are guarded. Both dump
# callbacks must route every write through SysLogLevelWrite (which latches on a
# short write and on the cumulative deadline) and must contain NO bare
# context->interface->write, which would reintroduce the ~10 s hold #1098's own
# fix created and this bound removes. test_1098 models the unbounded shape
# (new_syslog_get_unbounded) and asserts it reaches ~10 s.
	@for fn in SCPI_SysLogLevelGet SCPI_SysLogLevelAllSet; do \
	   w=`$(call CNT_IN_FN,$(SCPI_INTERFACE_SRC),$$fn,SysLogLevelWrite)`; \
	   b=`$(call CNT_IN_FN,$(SCPI_INTERFACE_SRC),$$fn,context->interface->write)`; \
	   test "$$w" = "1" && test "$$b" = "0" \
	     || { echo "ERROR: $$fn in $(SCPI_INTERFACE_SRC) no longer emits its"; \
	          echo "       dump through the bounded SysLogLevelWrite helper"; \
	          echo "       (found guarded=$$w bare-write=$$b; must be 1 and 0)."; \
	          echo "       A bare context->interface->write inside the hold"; \
	          echo "       restores the ~10 s worst-case stall that blocks every"; \
	          echo "       SCPI callback on BOTH transports. test_1098 models"; \
	          echo "       that unbounded shape and asserts against it."; \
	          exit 1; }; \
	 done
# GUARD 7 -- THE PRODUCTION HELPER USES THE HOST-TESTED DECISION.
#
# This is the guard that makes guards 2-6 mean something. Guard 6 proves the
# call sites NAME SysLogLevelWrite; it cannot see inside it. With the deadline
# and the short-write latch written inline there, deleting the deadline check
# was MEASURED to leave the entire host suite green -- the test was asserting
# against its own re-implementation, so the production logic was unguarded by
# construction (Qodo #1132 "Broken hold bounds can pass tests").
#
# The decision now lives in ScpiBoundedWrite.h, which the test compiles and
# calls directly. So this guard pins the one thing that would silently reopen
# the gap: SysLogLevelWrite reimplementing the decision inline instead of
# delegating to it. Both predicates must appear in its body, and the test must
# include the real header rather than a copy.
#
# Scoped by the helper's own signature -- it is `static void`, so the
# scpi_result_t-anchored CNT_IN_FN cannot reach it; the body runs to the first
# column-0 `}`.
	@d=`awk '/^static void SysLogLevelWrite\(/{f=1} f&&index($$0,"ScpiBoundedWrite_Decide"){n++} f&&/^\}/{exit} END{print n+0}' $(SCPI_INTERFACE_SRC)`; \
	 s=`awk '/^static void SysLogLevelWrite\(/{f=1} f&&index($$0,"ScpiBoundedWrite_IsShort"){n++} f&&/^\}/{exit} END{print n+0}' $(SCPI_INTERFACE_SRC)`; \
	 test "$$d" = "1" && test "$$s" = "1" \
	   || { echo "ERROR: SysLogLevelWrite in $(SCPI_INTERFACE_SRC) no longer"; \
	        echo "       delegates to the host-tested predicates in"; \
	        echo "       ScpiBoundedWrite.h (found Decide=$$d IsShort=$$s;"; \
	        echo "       both must be 1)."; \
	        echo "       Inlining that arithmetic again makes it untestable from"; \
	        echo "       tests/host: SCPIInterface.c is not host-includable, so"; \
	        echo "       the suite would silently go back to asserting against a"; \
	        echo "       COPY of the algorithm. Deleting the real deadline check"; \
	        echo "       was measured to leave the whole suite green that way."; \
	        exit 1; }
	@grep -q '#include "../../firmware/src/services/SCPI/ScpiBoundedWrite.h"' \
	     test_1098_scpi_reply_buffer_pairing.c \
	   || { echo "ERROR: test_1098_scpi_reply_buffer_pairing.c no longer includes"; \
	        echo "       the REAL ScpiBoundedWrite.h. Its deadline and"; \
	        echo "       short-write assertions would then be testing a local"; \
	        echo "       re-implementation again, which is exactly the defect"; \
	        echo "       the extraction closed."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(REPLYBUF_BIN) test_1098_scpi_reply_buffer_pairing.c

# #1353: the vendored parser.c calls SCPI_DispatchEnter/Exit around every
# callback. A harness that links the real parser.c without SCPIInterface.c
# links this pass-through (pre-#1353 dispatch, not a test of the gate).
SCPI_DISPATCH_STUB := stubs/scpi_dispatch_passthrough.c

SCPI999_WIRING_GUARD := check_999_createscpicontext_wiring.sh
SCPI999_ARG_EXTRACTOR := extract_call_args.pl
SCPI999_ARG_EXTRACTOR_TEST := test_extract_call_args.sh

# #1003/#1010: run_1003_tests links the real vendored libscpi (parser.c,
# error.c -- LIBSCPI_SRCS/LIBSCPI_HDRS above, unchanged from SCPI999_BIN's
# own set) against a mock scpi_interface_t that re-implements
# SCPI_FlushPendingDelimiter()'s one decision (SCPIInterface.c is not
# includable on a host, same reason SCPI999_BIN's own header explains).
# Kept honest by a grep guard, same shape as SUSPENDREASON_BIN's: it is not
# enough that SCPIInterface.c HAS a SCPI_FlushPendingDelimiter() that reads
# pending_delimiter -- both transports' own .write() implementations must
# still CALL it, or the mock in the test file would be testing a mechanism
# production no longer wires up.
SCPI1003_BIN := run_1003_tests

$(SCPI1003_BIN): test_1003_1010_compound_error_line.c test_framework.h ../../firmware/src/Util/SdReplyFraming.h \
                $(LIBSCPI_SRCS) $(LIBSCPI_HDRS) $(SCPI_INTERFACE_H) $(SCPI_INTERFACE_C) \
                $(USBCDC_SRC) $(WIFI_TCP_SRC) $(RECIPES) $(SCPI_DISPATCH_STUB) \
                ../../firmware/src/Util/Logger.c $(LOGGER_HDR) $(FW_UTIL)/LogRing.h
	@grep -qE 'pending_delimiter' $(LIBSCPI_DIR)/inc/scpi/types.h \
	  || { echo "ERROR: scpi_t no longer has a pending_delimiter field in"; \
	       echo "       $(LIBSCPI_DIR)/inc/scpi/types.h -- has #1003/#1010's fix been"; \
	       echo "       reverted or reshaped? test_1003_1010_compound_error_line.c's"; \
	       echo "       TestWrite() mock assumes this exact field."; \
	       exit 1; }
	@grep -qE 'line_open' $(LIBSCPI_DIR)/inc/scpi/types.h \
	  || { echo "ERROR: scpi_t no longer has a line_open field in"; \
	       echo "       $(LIBSCPI_DIR)/inc/scpi/types.h -- has #1003/#1010's round-1 fix"; \
	       echo "       (Qodo /agentic_review, 'Storage failures still add blank lines')"; \
	       echo "       been reverted or reshaped? test_1003_1010_compound_error_line.c's"; \
	       echo "       TestWrite() mock assumes this exact field."; \
	       exit 1; }
	@# Comments are stripped from each extracted body before the containment
	@# grep below (same technique check_999_createscpicontext_wiring.sh uses,
	@# and for the same reason): every one of these three functions' bodies
	@# carries a comment NAMING SCPI_FlushPendingDelimiter right next to the
	@# call it explains, so an ungrepped-for-comments check here would pass
	@# even with the real call deleted -- caught by manually deleting the
	@# call in SCPI_USB_Write() while developing this guard and watching an
	@# unstripped version of this same check pass anyway.
	@body=`sed -n '/^size_t SCPI_FlushPendingDelimiter(/,/^}/p' $(SCPI_INTERFACE_C) \
	        | sed -E 's@//.*$$@@' | perl -0pe 's{/\*.*?\*/}{}gs'`; \
	 test -n "$$body" \
	   || { echo "ERROR: SCPI_FlushPendingDelimiter() was not found in $(SCPI_INTERFACE_C),"; \
	        echo "       or no longer opens at column 0 -- the guard below can see"; \
	        echo "       nothing, and a guard that examines nothing must fail."; \
	        exit 1; }; \
	 printf '%s\n' "$$body" | grep -qF 'pending_delimiter' \
	   || { echo "ERROR: SCPI_FlushPendingDelimiter() in $(SCPI_INTERFACE_C) no longer"; \
	        echo "       reads pending_delimiter -- has #1003/#1010's fix been reshaped?"; \
	        exit 1; }
	@tlobody=`sed -n '/^void SCPI_TrackLineOpen(/,/^}/p' $(SCPI_INTERFACE_C) \
	        | sed -E 's@//.*$$@@' | perl -0pe 's{/\*.*?\*/}{}gs'`; \
	 test -n "$$tlobody" \
	   || { echo "ERROR: SCPI_TrackLineOpen() was not found in $(SCPI_INTERFACE_C), or no"; \
	        echo "       longer opens at column 0 -- the guard below can see nothing, and"; \
	        echo "       a guard that examines nothing must fail."; \
	        exit 1; }; \
	 printf '%s\n' "$$tlobody" | grep -qF 'line_open' \
	   || { echo "ERROR: SCPI_TrackLineOpen() in $(SCPI_INTERFACE_C) no longer writes"; \
	        echo "       line_open -- has #1003/#1010's round-1 fix been reshaped?"; \
	        exit 1; }
	@usbbody=`sed -n '/^static size_t SCPI_USB_Write(/,/^}/p' $(USBCDC_SRC) \
	           | sed -E 's@//.*$$@@' | perl -0pe 's{/\*.*?\*/}{}gs'`; \
	 test -n "$$usbbody" \
	   || { echo "ERROR: SCPI_USB_Write() was not found in $(USBCDC_SRC), or no longer"; \
	        echo "       opens at column 0."; \
	        exit 1; }; \
	 printf '%s\n' "$$usbbody" | grep -qE 'SCPI_TransportWrite *\(' \
	   || { echo "ERROR: SCPI_USB_Write() in $(USBCDC_SRC) no longer writes through"; \
	        echo "       SCPI_TransportWrite() outside a comment -- the separator flush,"; \
	        echo "       the line tracking (#1003/#1010) and the mid-stream framing rule"; \
	        echo "       (#1403) would no longer apply to the USB transport, and"; \
	        echo "       test_1003_1010_compound_error_line.c would be testing a funnel"; \
	        echo "       production has stopped using."; \
	        exit 1; }; \
	 printf '%s\n' "$$usbbody" | grep -qF 'Streaming_BeginUsbFraming' \
	   || { echo "ERROR: SCPI_USB_Write() in $(USBCDC_SRC) no longer passes Streaming_BeginUsbFraming"; \
	        echo "       as its framing gate (#1403) -- framing would be decided by the"; \
	        echo "       wrong transport's stream state."; \
	        exit 1; }
	@tcpbody=`sed -n '/^static size_t SCPI_TCP_Write(/,/^}/p' $(WIFI_TCP_SRC) \
	           | sed -E 's@//.*$$@@' | perl -0pe 's{/\*.*?\*/}{}gs'`; \
	 test -n "$$tcpbody" \
	   || { echo "ERROR: SCPI_TCP_Write() was not found in $(WIFI_TCP_SRC), or no longer"; \
	        echo "       opens at column 0."; \
	        exit 1; }; \
	 printf '%s\n' "$$tcpbody" | grep -qE 'SCPI_TransportWrite *\(' \
	   || { echo "ERROR: SCPI_TCP_Write() in $(WIFI_TCP_SRC) no longer writes through"; \
	        echo "       SCPI_TransportWrite() outside a comment -- the separator flush,"; \
	        echo "       the line tracking (#1003/#1010) and the mid-stream framing rule"; \
	        echo "       (#1403) would no longer apply to the TCP transport, and"; \
	        echo "       test_1003_1010_compound_error_line.c would be testing a funnel"; \
	        echo "       production has stopped using."; \
	        exit 1; }; \
	 printf '%s\n' "$$tcpbody" | grep -qF 'Streaming_BeginWifiFraming' \
	   || { echo "ERROR: SCPI_TCP_Write() in $(WIFI_TCP_SRC) no longer passes Streaming_BeginWifiFraming"; \
	        echo "       as its framing gate (#1403) -- framing would be decided by the"; \
	        echo "       wrong transport's stream state."; \
	        exit 1; }
	@twbody=`sed -n '/^size_t SCPI_TransportWrite(/,/^}/p' $(SCPI_INTERFACE_C) \
	         | sed -E 's@//.*$$@@' | perl -0pe 's{/\*.*?\*/}{}gs'`; \
	 test -n "$$twbody" \
	   || { echo "ERROR: SCPI_TransportWrite() was not found in $(SCPI_INTERFACE_C), or"; \
	        echo "       no longer opens at column 0 -- the guard below can see nothing."; \
	        exit 1; }; \
	 for call in 'SCPI_FlushPendingDelimiter *\(' 'SCPI_TrackLineOpen *\( *context, *data, *written'; do \
	   printf '%s\n' "$$twbody" | grep -qE "$$call" \
	     || { echo "ERROR: SCPI_TransportWrite() in $(SCPI_INTERFACE_C) no longer matches"; \
	          echo "       /$$call/ outside a comment -- the funnel stopped flushing the"; \
	          echo "       separator, or tracks the line from the requested length rather"; \
	          echo "       than the written one (#1403 T4)."; \
	          exit 1; }; \
	 done
	@# #1413: SYSTem:SYSInfoPB? is the one binary reply written through the
	@# funnel; it must go through SCPI_WriteBinary(), which the tests below
	@# compile for real, and not through a raw interface->write().
	@pbbody=`sed -n '/^static scpi_result_t SCPI_SysInfoGet(/,/^}/p' $(SCPI_INTERFACE_C) \
	          | tr -d '\r' | sed -E 's@//.*$$@@' | perl -0pe 's{/\*.*?\*/}{}gs'`; \
	 test -n "$$pbbody" \
	   || { echo "ERROR: SCPI_SysInfoGet() was not found in $(SCPI_INTERFACE_C), or no"; \
	        echo "       longer opens at column 0 -- the guard below can see nothing."; \
	        exit 1; }; \
	 printf '%s\n' "$$pbbody" | grep -qE 'SCPI_WriteBinary *\( *context, *buf, *count *\)' \
	   || { echo "ERROR: SCPI_SysInfoGet() in $(SCPI_INTERFACE_C) no longer writes its"; \
	        echo "       protobuf through SCPI_WriteBinary(context, buf, count) -- a reply"; \
	        echo "       ending in 0x0A would again close the line, and an error after it"; \
	        echo "       in the same message would be glued onto the payload (#1413)."; \
	        exit 1; }; \
	 if printf '%s\n' "$$pbbody" | grep -qE 'interface *-> *write'; then \
	   echo "ERROR: SCPI_SysInfoGet() in $(SCPI_INTERFACE_C) writes through a raw"; \
	   echo "       interface->write() -- binary bytes must go through SCPI_WriteBinary()"; \
	   echo "       so their last byte is not read as a line ending (#1413)."; \
	   exit 1; \
	 fi
	@# #1115 round 9: compile the REAL SCPI_TrackLineOpen(), not a mirror of it.
	@# Extracted between its column-0 signature and closing brace (the guard
	@# above already proved both exist), CRs stripped (SCPIInterface.c is
	@# checked out CRLF). Refuse an extraction that is empty or unclosed.
	@# #1115 round 9 (later): the line-closing decision moved out of libscpi's
	@# SCPI_ErrorEmit() into the transports' error callbacks, through
	@# SCPI_ErrorLineLead(). Both callbacks must still call it (comments
	@# stripped, as above), and the REAL helper is compiled into the mock's
	@# TestError() alongside SCPI_TrackLineOpen().
	@for f in "$(USBCDC_SRC):SCPI_USB_Error" "$(WIFI_TCP_SRC):SCPI_TCP_Error"; do \
	   src=$${f%%:*}; fn=$${f##*:}; \
	   body=`sed -n "/^static int $$fn(/,/^}/p" $$src \
	         | sed -E 's@//.*$$@@' | perl -0pe 's{/\*.*?\*/}{}gs'`; \
	   test -n "$$body" \
	     || { echo "ERROR: $$fn() was not found in $$src, or no longer opens at"; \
	          echo "       column 0 -- the guard below can see nothing."; \
	          exit 1; }; \
	   printf '%s\n' "$$body" | grep -qF 'SCPI_ErrorLineLead' \
	     || { echo "ERROR: $$fn() in $$src no longer calls SCPI_ErrorLineLead()"; \
	          echo "       outside a comment -- an error after an earlier unit's open"; \
	          echo "       value would be glued onto it on that transport (#1003)."; \
	          exit 1; }; \
	   printf '%s\n' "$$body" | grep -qE 'SCPI_WriteFraming *\( *context, *lead' \
	     || { echo "ERROR: $$fn() in $$src no longer writes an unechoed error's lead"; \
	          echo "       through SCPI_WriteFraming() -- mid-stream, a lead with no payload"; \
	          echo "       to close would land in the binary stream (#1403)."; \
	          exit 1; }; \
	 done
	@: > gen_1003_track_line_open.h.tmp; \
	 for fn in 'size_t SCPI_WriteWithRetry' 'static size_t SCPI_PendingDelimiterLen' \
	           'size_t SCPI_FlushPendingDelimiter' \
	           'void SCPI_TrackLineOpen' 'const char \* SCPI_ErrorLineLead' \
	           'static scpi_result_t SCPI_ShortReplyResult' \
	           'static bool SCPI_ReplyIssuerLive' \
	           'static void SCPI_ReplyCutPush' 'static bool SCPI_IsLineEndOnly' \
	           'static void SCPI_ReplyCut' 'void SCPI_ReplyCutLoss' \
	           'size_t SCPI_TransportWrite' 'size_t SCPI_WriteFraming' \
	           'size_t SCPI_WriteBinary'; do \
	   sed -n "/^$$fn(/,/^}/p" $(SCPI_INTERFACE_C) | tr -d '\r' > gen_1003_one.tmp; \
	   n=`grep -c "^$$fn(" gen_1003_one.tmp`; \
	   last=`tail -n 1 gen_1003_one.tmp`; \
	   [ "$$n" = "1" ] && [ "$$last" = "}" ] \
	     || { echo "ERROR: could not extract exactly one closed $$fn()"; \
	          echo "       from $(SCPI_INTERFACE_C) (found $$n, last line '$$last')."; \
	          exit 1; }; \
	   cat gen_1003_one.tmp >> gen_1003_track_line_open.h.tmp; \
	 done; \
	 mv gen_1003_track_line_open.h.tmp gen_1003_track_line_open.h
	@# #1689 (PR #1715 audit r1, finding 0): SYST:LOG? end to end through the
	@# real funnel -- the shipped SCPI_SysLogGet and LogMessageDump, spliced.
	@: > gen_1003_log_get.h.tmp; \
	 for pair in 'static scpi_result_t SCPI_SysLogGet|$(SCPI_INTERFACE_C)' \
	             'bool LogMessageDump|$(LOGGER_SRC)'; do \
	   fn=$${pair%%|*}; src=$${pair#*|}; \
	   sed -n "/^$$fn(/,/^}/p" $$src | tr -d '\r' > gen_1003_one.tmp; \
	   n=`grep -c "^$$fn(" gen_1003_one.tmp`; \
	   last=`tail -n 1 gen_1003_one.tmp`; \
	   [ "$$n" = "1" ] && [ "$$last" = "}" ] \
	     || { echo "ERROR: could not extract exactly one closed $$fn()"; \
	          echo "       from $$src (found $$n, last line '$$last')."; \
	          exit 1; }; \
	   cat gen_1003_one.tmp >> gen_1003_log_get.h.tmp; \
	 done; \
	 mv gen_1003_log_get.h.tmp gen_1003_log_get.h
	@test -n '$(LOG_MAX_ENTRIES)' && test -n '$(LOG_MSG_SIZE)' \
	  || { echo "ERROR: could not read LOG_MAX_ENTRY_COUNT / LOG_MESSAGE_SIZE"; \
	       echo "       out of Logger.h for test_1003's SYST:LOG? ring."; exit 1; }
	@# #1403: -Wno-unused-parameter for the extracted SCPI_FlushPendingDelimiter(),
	@# whose nextWriteLen is unused in production too (kept for its callers).
	$(CC) $(CFLAGS) -Wno-unused-parameter -DUSE_DEVICE_DEPENDENT_ERROR_INFORMATION=0 -I$(LIBSCPI_DIR)/inc \
	    -I$(FW_UTIL) -DLOG_MAX_ENTRY_COUNT=$(LOG_MAX_ENTRIES) -DLOG_MESSAGE_SIZE=$(LOG_MSG_SIZE) \
	    -o $(SCPI1003_BIN) test_1003_1010_compound_error_line.c $(LIBSCPI_SRCS) \
	    $(SCPI_DISPATCH_STUB) -lm

$(SCPI999_BIN): test_999_scpi_context_storage_isolation.c test_framework.h \
                $(LIBSCPI_SRCS) $(LIBSCPI_HDRS) $(SCPI_INTERFACE_H) $(SCPI_INTERFACE_C) \
                $(USBCDC_SRC) $(WIFI_TCP_SRC) $(SCPI999_WIRING_GUARD) \
                $(SCPI999_ARG_EXTRACTOR) $(SCPI999_ARG_EXTRACTOR_TEST) $(RECIPES) \
                $(SCPI_DISPATCH_STUB)
	@# extract_call_args.pl decides whether the caller checks below and
	@# check_999_createscpicontext_wiring.sh's check (c) can fail at all: they
	@# ask it for a call's own arguments and then require EQUALITY of one whole
	@# argument. A parser that returned the wrong list -- or the whole call as
	@# one argument -- would leave both guards running, green, and vacuous. So
	@# its own self-test runs FIRST, before anything it decides.
	@bash $(SCPI999_ARG_EXTRACTOR_TEST) > /dev/null \
	  || { echo "ERROR: $(SCPI999_ARG_EXTRACTOR_TEST) failed --"; \
	       echo "       extract_call_args.pl is the engine of the CreateSCPIContext()"; \
	       echo "       caller checks and of check_999_createscpicontext_wiring.sh's"; \
	       echo "       check (c). Until it is correct, neither guard can be trusted"; \
	       echo "       to fail. Run 'bash $(SCPI999_ARG_EXTRACTOR_TEST)' for detail."; \
	       exit 1; }
	@grep -qE 'typedef struct \{' $(SCPI_INTERFACE_H) \
	  && grep -qE 'char inputBuffer\[SCPI_INPUT_BUFFER_LENGTH\];' $(SCPI_INTERFACE_H) \
	  && grep -qE 'scpi_error_t errorQueue\[SCPI_ERROR_QUEUE_SIZE\];' $(SCPI_INTERFACE_H) \
	  && grep -qE '\} ScpiContextStorage;' $(SCPI_INTERFACE_H) \
	  || { echo "ERROR: ScpiContextStorage no longer has the {inputBuffer, errorQueue}"; \
	       echo "       shape this test assumes in $(SCPI_INTERFACE_H)."; \
	       echo "       Re-check #999's fix shape before updating this guard."; \
	       exit 1; }
	@grep -qE 'scpi_t CreateSCPIContext\(scpi_interface_t\* interface, void\* user_context,' $(SCPI_INTERFACE_H) \
	  || { echo "ERROR: CreateSCPIContext() in $(SCPI_INTERFACE_H) no longer takes a"; \
	       echo "       storage parameter -- #999's per-transport isolation may have"; \
	       echo "       been reverted."; \
	       exit 1; }
	@grep -qE '^\s*(static\s+)?char scpi_input_buffer\[' $(SCPI_INTERFACE_C) \
	  && { echo "ERROR: $(SCPI_INTERFACE_C) still declares the OLD file-scope"; \
	       echo "       scpi_input_buffer[] singleton -- #999's fix removes this."; \
	       exit 1; } || true
	@grep -qE '^\s*(static\s+)?scpi_error_t scpi_error_queue_data\[' $(SCPI_INTERFACE_C) \
	  && { echo "ERROR: $(SCPI_INTERFACE_C) still declares the OLD file-scope"; \
	       echo "       scpi_error_queue_data[] singleton -- #999's fix removes this."; \
	       exit 1; } || true
	@grep -qE 'static ScpiContextStorage gUsbScpiStorage;' $(USBCDC_SRC) \
	  || { echo "ERROR: $(USBCDC_SRC) no longer declares its own ScpiContextStorage --"; \
	       echo "       has #999's per-transport storage been reverted to sharing?"; \
	       exit 1; }
	@grep -qE 'static ScpiContextStorage gTcpScpiStorage;' $(WIFI_TCP_SRC) \
	  || { echo "ERROR: $(WIFI_TCP_SRC) no longer declares its own ScpiContextStorage --"; \
	       echo "       has #999's per-transport storage been reverted to sharing?"; \
	       exit 1; }
	@# The two checks below scope to the CreateSCPIContext() CALL SITE's own
	@# argument text, not "does &gUsbScpiStorage/&gTcpScpiStorage appear
	@# anywhere in the file" (that was this guard's shape until an opus
	@# adversarial pass on #1016 found the whole-file version defeatable: a
	@# new shared ScpiContextStorage instance both USB and TCP callers point
	@# their real CreateSCPIContext() call at, while the original
	@# gUsbScpiStorage/gTcpScpiStorage declaration is left dead in the file
	@# with a one-line `(void)&gUsbScpiStorage;` keep-alive -- that keep-alive
	@# satisfies a whole-file grep for the literal substring while the actual
	@# call wires up the shared instance instead, reintroducing #999 exactly.
	@# Requiring exactly one CreateSCPIContext() call per caller (same
	@# technique check_999_createscpicontext_wiring.sh's check (c) uses for
	@# SCPI_Init()) and then checking only that call's own extracted argument
	@# text closes it.
	@#
	@# Round 5 (this state) hardens that call-site scoping twice more, after
	@# a THIRD adversarial audit of #1016 found the round-4 version above
	@# still bypassable two ways:
	@#   F0: `usb_flat`/`tcp_flat` never stripped comments -- just \r removal
	@#       and newline flattening -- so
	@#       `CreateSCPIContext(&iface, ctx, /* &gUsbScpiStorage */ &gSharedScpiStorage);`
	@#       has the real (wrong) storage argument `&gSharedScpiStorage`, but
	@#       the surviving comment text made `grep -q '&gUsbScpiStorage'`
	@#       against the WHOLE call pass anyway. Comments are now stripped
	@#       (both `//` and `/* */`, the same technique
	@#       check_999_createscpicontext_wiring.sh already used for the
	@#       function BODY) before anything is extracted -- and a comma
	@#       inside an unstripped comment would also have corrupted argument
	@#       counting below, so this is load-bearing for extraction
	@#       correctness, not just this one example.
	@#   F1: `grep -q '&gUsbScpiStorage'` against the whole call's text is a
	@#       CONTAINMENT test, not an equality test -- a ternary argument
	@#       (`cond ? &gSharedScpiStorage : &gUsbScpiStorage`) contains the
	@#       literal substring while a true `cond` hands out shared storage
	@#       at runtime. `extract_call_args.pl` now extracts each argument's
	@#       own text by real paren-depth counting, and the checks below
	@#       require EQUALITY of one whole argument to the expected token
	@#       (a ternary's own concatenated text can never equal either of
	@#       its own branches) plus an explicit reject if any argument
	@#       contains `?` at all -- production has no legitimate use for a
	@#       conditional in this call's argument list.
	@# See extract_call_args.pl's own header for the full mechanism.
	@usb_lf=`tr -d '\r' < $(USBCDC_SRC)`; \
	 usb_nolinecomment=`printf '%s\n' "$$usb_lf" | sed -E 's@//.*$$@@'`; \
	 usb_nocomment=`printf '%s' "$$usb_nolinecomment" | perl -0pe 's{/\*.*?\*/}{}gs'`; \
	 usb_flat=`printf '%s' "$$usb_nocomment" | tr '\n' ' '`; \
	 usb_call_count=`printf '%s' "$$usb_flat" | grep -oE 'CreateSCPIContext[[:space:]]*\(' | wc -l`; \
	 test "$$usb_call_count" -eq 1 \
	  || { echo "ERROR: $(USBCDC_SRC) calls CreateSCPIContext() $$usb_call_count times"; \
	       echo "       (expected exactly 1). Re-check #999's fix shape before relaxing"; \
	       echo "       this guard."; \
	       exit 1; }; \
	 usb_args=`printf '%s' "$$usb_flat" | perl extract_call_args.pl CreateSCPIContext`; \
	 test -n "$$usb_args" \
	  || { echo "ERROR: $(USBCDC_SRC)'s CreateSCPIContext() call's arguments could not"; \
	       echo "       be extracted (unbalanced parens/brackets?). Re-check before"; \
	       echo "       relaxing this guard."; \
	       exit 1; }; \
	 printf '%s\n' "$$usb_args" | grep -qF '?' \
	  && { echo "ERROR: $(USBCDC_SRC)'s CreateSCPIContext() call has a"; \
	       echo "       conditional/ternary expression in one of its arguments. A"; \
	       echo "       ternary can make the storage argument resolve to different"; \
	       echo "       (e.g. shared) storage at runtime while still containing the"; \
	       echo "       expected text in an untaken branch -- forbidden outright."; \
	       exit 1; } || true; \
	 printf '%s\n' "$$usb_args" | grep -qxF '&gUsbScpiStorage' \
	  || { echo "ERROR: $(USBCDC_SRC)'s own CreateSCPIContext() call no longer passes"; \
	       echo "       &gUsbScpiStorage as one of its OWN arguments, exactly. A"; \
	       echo "       reference surviving elsewhere in the file (e.g. a dead"; \
	       echo "       keep-alive or a stale comment), or the text merely appearing"; \
	       echo "       inside a larger expression such as a ternary, does not"; \
	       echo "       satisfy this -- one whole argument must equal it."; \
	       exit 1; }
	@tcp_lf=`tr -d '\r' < $(WIFI_TCP_SRC)`; \
	 tcp_nolinecomment=`printf '%s\n' "$$tcp_lf" | sed -E 's@//.*$$@@'`; \
	 tcp_nocomment=`printf '%s' "$$tcp_nolinecomment" | perl -0pe 's{/\*.*?\*/}{}gs'`; \
	 tcp_flat=`printf '%s' "$$tcp_nocomment" | tr '\n' ' '`; \
	 tcp_call_count=`printf '%s' "$$tcp_flat" | grep -oE 'CreateSCPIContext[[:space:]]*\(' | wc -l`; \
	 test "$$tcp_call_count" -eq 1 \
	  || { echo "ERROR: $(WIFI_TCP_SRC) calls CreateSCPIContext() $$tcp_call_count times"; \
	       echo "       (expected exactly 1). Re-check #999's fix shape before relaxing"; \
	       echo "       this guard."; \
	       exit 1; }; \
	 tcp_args=`printf '%s' "$$tcp_flat" | perl extract_call_args.pl CreateSCPIContext`; \
	 test -n "$$tcp_args" \
	  || { echo "ERROR: $(WIFI_TCP_SRC)'s CreateSCPIContext() call's arguments could not"; \
	       echo "       be extracted (unbalanced parens/brackets?). Re-check before"; \
	       echo "       relaxing this guard."; \
	       exit 1; }; \
	 printf '%s\n' "$$tcp_args" | grep -qF '?' \
	  && { echo "ERROR: $(WIFI_TCP_SRC)'s CreateSCPIContext() call has a"; \
	       echo "       conditional/ternary expression in one of its arguments. A"; \
	       echo "       ternary can make the storage argument resolve to different"; \
	       echo "       (e.g. shared) storage at runtime while still containing the"; \
	       echo "       expected text in an untaken branch -- forbidden outright."; \
	       exit 1; } || true; \
	 printf '%s\n' "$$tcp_args" | grep -qxF '&gTcpScpiStorage' \
	  || { echo "ERROR: $(WIFI_TCP_SRC)'s own CreateSCPIContext() call no longer passes"; \
	       echo "       &gTcpScpiStorage as one of its OWN arguments, exactly. A"; \
	       echo "       reference surviving elsewhere in the file (e.g. a dead"; \
	       echo "       keep-alive or a stale comment), or the text merely appearing"; \
	       echo "       inside a larger expression such as a ternary, does not"; \
	       echo "       satisfy this -- one whole argument must equal it."; \
	       exit 1; }
	@bash check_999_createscpicontext_wiring.sh $(SCPI_INTERFACE_C)
	$(CC) $(CFLAGS) -DUSE_DEVICE_DEPENDENT_ERROR_INFORMATION=0 -I$(LIBSCPI_DIR)/inc \
	    -o $(SCPI999_BIN) test_999_scpi_context_storage_isolation.c $(LIBSCPI_SRCS) \
	    $(SCPI_DISPATCH_STUB) -lm

# Every suite, and every one of the seven binaries. Third merge around this
# same block (fw#961 JSONESC_BIN, fw#983 SUSPEND_BIN, fw#913 SPI913_BIN --
# since renamed to WAITLOOP_BIN by fw#1056), resolved the same way every time:
# keep each side's target INTACT and merge only `run` and `clean` -- a
# duplicated rule here would silently shadow one of them. $(RECIPES) is main's
# (#983) fix, applied to every target that carries grep guards: a guard re-run
# only when its SOURCE changes is not re-run when the GUARD changes. (#1056
# deleted WAITLOOP_BIN's five guards along with the copy they pinned, so for
# that one $(RECIPES) is now just ordinary recipe-change hygiene.)

$(HELP_BIN): test_1004_help_write_abort.c test_framework.h $(SCPI_IFACE_SRC) \
             $(SCPI_BOUNDED_WRITE_H) $(FW_RTOS_CFG) $(RECIPES)
	@grep -qE '^#define[[:space:]]+SCPI_WRITE_MAX_RETRIES[[:space:]]+200[[:space:]]*$$' $(SCPI_IFACE_SRC) \
	  || { echo "ERROR: SCPI_WRITE_MAX_RETRIES is no longer '200' in $(SCPI_IFACE_SRC)."; \
	       echo "       Update FW_WRITE_MAX_RETRIES in test_1004_help_write_abort.c and re-derive its numbers."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+SCPI_WRITE_RETRY_DELAY_MS[[:space:]]+5[[:space:]]*$$' $(SCPI_IFACE_SRC) \
	  || { echo "ERROR: SCPI_WRITE_RETRY_DELAY_MS is no longer '5' in $(SCPI_IFACE_SRC)."; \
	       echo "       Update FW_WRITE_RETRY_DELAY_MS in test_1004_help_write_abort.c and re-derive its numbers."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+SCPI_HELP_WRITE_BUDGET_MS[[:space:]]+2000U[[:space:]]*$$' $(SCPI_IFACE_SRC) \
	  || { echo "ERROR: SCPI_HELP_WRITE_BUDGET_MS is no longer '2000U' in $(SCPI_IFACE_SRC)."; \
	       echo "       Update FW_HELP_BUDGET_MS in test_1004_help_write_abort.c and re-derive its numbers."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+configTICK_RATE_HZ[[:space:]]+\( \( TickType_t \) 1000 \)[[:space:]]*$$' $(FW_RTOS_CFG) \
	  || { echo "ERROR: configTICK_RATE_HZ is no longer 1000 Hz in $(FW_RTOS_CFG) -- re-derive test_1004's ms<->tick assumption."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+configTICK_TYPE_WIDTH_IN_BITS[[:space:]]+TICK_TYPE_WIDTH_32_BITS[[:space:]]*$$' $(FW_RTOS_CFG) \
	  || { echo "ERROR: configTICK_TYPE_WIDTH_IN_BITS is no longer 32-bit in $(FW_RTOS_CFG) -- re-derive test_1004's wrap tests."; \
	       exit 1; }
	@# #1134 GUARD -- THE PRODUCTION HELPER USES THE HOST-TESTED DECISION.
	@#
	@# This is the guard that makes every OTHER assertion in test_1004 mean
	@# something. The five greps above pin the CONSTANTS the test mirrors;
	@# none of them can see inside ScpiHelpWrite. With the deadline and the
	@# short-write latch written inline there -- which is how it shipped from
	@# #1004 until #1134 -- the deadline check could be DELETED and this
	@# binary still reported 8/8 passing, because mock_help_write carried its
	@# own copy and was only ever checked against itself. That is not a
	@# hypothesis: the identical deletion was MEASURED on SysLogLevelWrite and
	@# left the ENTIRE host suite green (#1098, and the same guard there).
	@#
	@# So this pins the one thing that would silently reopen the gap:
	@# ScpiHelpWrite reimplementing the decision inline instead of delegating
	@# to ScpiBoundedWrite.h. Both predicates must appear in its body, exactly
	@# once each, and the test must include the REAL header rather than a copy.
	@#
	@# Scoped by the helper's own signature -- it is `static void`, and its
	@# body runs to the first column-0 `}`.
	@d=`awk '/^static void ScpiHelpWrite\(/{f=1} f&&index($$0,"ScpiBoundedWrite_Decide"){n++} f&&/^\}/{exit} END{print n+0}' $(SCPI_IFACE_SRC)`; \
	 s=`awk '/^static void ScpiHelpWrite\(/{f=1} f&&index($$0,"ScpiBoundedWrite_IsShort"){n++} f&&/^\}/{exit} END{print n+0}' $(SCPI_IFACE_SRC)`; \
	 test "$$d" = "1" && test "$$s" = "1" \
	   || { echo "ERROR: ScpiHelpWrite in $(SCPI_IFACE_SRC) no longer"; \
	        echo "       delegates to the host-tested predicates in"; \
	        echo "       ScpiBoundedWrite.h (found Decide=$$d IsShort=$$s;"; \
	        echo "       both must be 1)."; \
	        echo "       Inlining that arithmetic again makes it untestable from"; \
	        echo "       tests/host: SCPIInterface.c is not host-includable, so"; \
	        echo "       test_1004 would silently go back to asserting against a"; \
	        echo "       COPY of the algorithm. Deleting the real deadline check"; \
	        echo "       was measured to leave the whole suite green that way."; \
	        exit 1; }
	@grep -q '#include "../../firmware/src/services/SCPI/ScpiBoundedWrite.h"' \
	     test_1004_help_write_abort.c \
	   || { echo "ERROR: test_1004_help_write_abort.c no longer includes"; \
	        echo "       the REAL ScpiBoundedWrite.h. Its deadline and"; \
	        echo "       short-write assertions would then be testing a local"; \
	        echo "       re-implementation again, which is exactly the defect"; \
	        echo "       #1134 closed at this call site."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(HELP_BIN) test_1004_help_write_abort.c

$(NAME_BIN): test_958_sd_benchmark_filename_collision.c test_framework.h $(SD_BENCH_SRC) $(SD_MANAGER_SRC) $(SD_MGR_HDR) $(RECIPES)
	@tr -d '\r' < $(SD_BENCH_SRC) | tr '\n' ' ' \
	  | grep -qE '"benchmark_%lu_%lu\.dat",[[:space:]]*\(unsigned long\)xTaskGetTickCount\(\),[[:space:]]*\(unsigned long\)benchNameSeq[[:space:]]*\)[[:space:]]*;' \
	  || { echo "ERROR: the SD:BENCHmark scratch name in $(SD_BENCH_SRC) is no"; \
	       echo "       longer built from the tick AND the per-boot sequence as"; \
	       echo "       '\"benchmark_%lu_%lu.dat\", tick, benchNameSeq'."; \
	       echo "       test_958_sd_benchmark_filename_collision.c re-implements THAT"; \
	       echo "       format and asserts the names it produces -- update"; \
	       echo "       new_bench_name() and re-read the header's uniqueness argument"; \
	       echo "       before changing either. Newlines are squashed first, so the"; \
	       echo "       expression may wrap however it likes -- only the text matters."; \
	       echo "       The sequence must END the call: '... benchNameSeq);', so a"; \
	       echo "       trailing operator such as '& 0' cannot satisfy the pin (#1045)."; \
	       exit 1; }
	@grep -qE 'benchNameSeq[[:space:]]*=[[:space:]]*\+\+gBenchNameSeq[[:space:]]*;' $(SD_BENCH_SRC) \
	  || { echo "ERROR: $(SD_BENCH_SRC) no longer advances gBenchNameSeq per run."; \
	       echo "       The format pin above only proves the FIELD is in the name;"; \
	       echo "       this proves the field changes. A sequence left at its initial"; \
	       echo "       value prints the same digits every run, which is the 65.5 s"; \
	       echo "       collision again with a longer name."; \
	       exit 1; }
	@if grep -vE '^static uint32_t gBenchNameSeq' $(SD_BENCH_SRC) \
	     | grep -qE 'gBenchNameSeq[[:space:]]*=[^=]'; then \
	       echo "ERROR: gBenchNameSeq is assigned somewhere other than its"; \
	       echo "       definition in $(SD_BENCH_SRC). Its whole contract is that it"; \
	       echo "       is NEVER reset while the board is up -- that is what makes the"; \
	       echo "       scratch name unique within a boot (test_958 CASE 5). A reset,"; \
	       echo "       anywhere, reopens the collision it closes."; \
	       exit 1; \
	 fi
	@inc=`grep -n 'benchNameSeq = ++gBenchNameSeq;' $(SD_BENCH_SRC) | wc -l`; \
	 fmt=`grep -n '"benchmark_%lu_%lu.dat"' $(SD_BENCH_SRC) | wc -l`; \
	 [ "$$inc" -eq 1 ] && [ "$$fmt" -eq 1 ] \
	   || { echo "ERROR: cannot locate the #958 naming steps uniquely in"; \
	        echo "       $(SD_BENCH_SRC) (advance=$$inc, format=$$fmt; want 1 each)."; \
	        echo "       The order pin below compares their positions and needs"; \
	        echo "       exactly one of each to mean anything."; \
	        exit 1; }; \
	 i=`grep -n 'benchNameSeq = ++gBenchNameSeq;' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 f=`grep -n '"benchmark_%lu_%lu.dat"' $(SD_BENCH_SRC) | cut -d: -f1`; \
	 [ "$$i" -lt "$$f" ] \
	   || { echo "ERROR: $(SD_BENCH_SRC) formats the scratch name at line $$f BEFORE"; \
	        echo "       advancing gBenchNameSeq at line $$i."; \
	        echo "       Every name then carries the counter's INITIAL value, so two"; \
	        echo "       runs at one tick collide exactly as they did before #958 --"; \
	        echo "       the field is present and does nothing. A format pin cannot"; \
	        echo "       see this; the pre-merge audit reproduced it passing all six"; \
	        echo "       of the other guards and the whole host suite."; \
	        exit 1; }
	@n=`grep -vE '^[[:space:]]*uint32_t[[:space:]]+benchNameSeq' $(SD_BENCH_SRC) \
	      | grep -cE 'benchNameSeq[[:space:]]*=[^=]'`; \
	 [ "$$n" -eq 1 ] \
	   || { echo "ERROR: benchNameSeq is assigned $$n times in $(SD_BENCH_SRC)"; \
	        echo "       outside its declaration; exactly 1 is required."; \
	        echo "       The order pin above compares the POSITIONS of the advance"; \
	        echo "       and the format, which a SECOND assignment defeats: put"; \
	        echo "       'benchNameSeq = 0;' after the advance and every name"; \
	        echo "       carries 0 again, with the order pin still satisfied. The"; \
	        echo "       pre-merge audit reproduced exactly that, passing all seven"; \
	        echo "       other guards and the whole host suite."; \
	        exit 1; }
	@grep -qE 'probes[[:space:]]*>=[[:space:]]*SD_CARD_MANAGER_UNIQUE_TARGET_MAX' $(SD_MANAGER_SRC) \
	  && tr -d '\r' < $(SD_MANAGER_SRC) | tr '\n' ' ' \
	     | grep -qE 'e == SYS_FS_ERROR_NO_FILE[[:space:]]*[|][|][[:space:]]*e == SYS_FS_ERROR_NO_PATH[^{]*[{][[:space:]]*scratchNameFree = true' \
	  && grep -qE '(^|[^A-Za-z0-9_])statFault([^A-Za-z0-9_]|$$)' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: $(SD_MANAGER_SRC)'s uniqueness walk no longer carries"; \
	       echo "       BOTH properties a codex audit established it needs:"; \
	       echo "       (a) a budget of MAX ADVANCES, i.e. MAX+1 candidates"; \
	       echo "           EXAMINED, so it never stops while an unexamined"; \
	       echo "           candidate is still in budget. An earlier guard"; \
	       echo "           stopped one short and TRUNCATED an occupied name"; \
	       echo "           while the next candidate was FREE -- a regression"; \
	       echo "           against the code it replaced."; \
	       echo "       (b) NO_FILE/NO_PATH treated as absence and every other"; \
	       echo "           stat error treated as a FAULT (statFault), because"; \
	       echo "           one transient DISK_ERR read as absent let the open"; \
	       echo "           truncate silently, with the fallback log skipped."; \
	       echo "       test_958 CASES 7-10 model BOTH walks, so they pass"; \
	       echo "       whatever the firmware does: a host model cannot see which"; \
	       echo "       form shipped. THIS PIN ties the model to the source."; \
	       exit 1; }
	@grep -qE 'SD_CARD_MANAGER_UNIQUE_TARGET_MAX[[:space:]]+SD_CARD_MANAGER_MAX_DIR_FILES' $(SD_MANAGER_SRC) \
	  && grep -qE 'SD_CARD_MANAGER_MAX_DIR_FILES[[:space:]]+64u' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: the candidate bound is no longer tied to the bucket"; \
	       echo "       ceiling, or MAX_DIR_FILES is no longer 64u, in"; \
	       echo "       $(SD_MANAGER_SRC). test_958 mirrors it as"; \
	       echo "       FW_UNIQUE_TARGET_MAX and its POPULATION argument -- the"; \
	       echo "       seventeenth file is what makes the defect reproduce -- is"; \
	       echo "       derived from that number. Update the mirror together with"; \
	       echo "       the constant or CASE 7 silently stops testing exhaustion."; \
	       exit 1; }
	@if grep -qF '"benchmark_%lu.dat"' $(SD_BENCH_SRC); then \
	       echo "ERROR: the tick-ONLY benchmark filename is back in $(SD_BENCH_SRC)."; \
	       echo "       TickType_t is 32-bit here, so that name repeats after 49.7"; \
	       echo "       days of uptime and the truncating open destroys the earlier"; \
	       echo "       run's file -- the 16-bit defect again, on a longer period."; \
	       echo "       test_958 CASE 5 is that scenario. Keep the sequence field."; \
	       exit 1; \
	 fi
	@if grep -qE 'benchmark_%d\.dat|xTaskGetTickCount\(\)[[:space:]]*&[[:space:]]*0xFFFF' $(SD_BENCH_SRC); then \
	       echo "ERROR: the 16-bit MASKED benchmark filename is back in $(SD_BENCH_SRC)."; \
	       echo "       That is the #958 defect itself: the name then repeats every"; \
	       echo "       65536 ticks (65.5 s) and the truncating open destroys the"; \
	       echo "       earlier run's file silently. test_958's whole premise is that"; \
	       echo "       the mask is gone -- fix the firmware, do not relax this guard."; \
	       exit 1; \
	 fi
	@grep -qE '^#define[[:space:]]+SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX[[:space:]]+40[[:space:]]*$$' $(SD_MGR_HDR) \
	  || { echo "ERROR: SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX is no longer '40' in"; \
	       echo "       $(SD_MGR_HDR). test_958 copies it as FW_FILE_NAME_LEN_MAX and its"; \
	       echo "       no-truncation case is arithmetic on that number -- update both."; \
	       exit 1; }
	@if grep -qE 'if[[:space:]]*\([[:space:]]*bucketOk[[:space:]]*&&[[:space:]]*!uniqueTargetAtOpen' $(SD_MANAGER_SRC); then \
	       echo "ERROR: the bucket pre-walk in $(SD_MANAGER_SRC) is gated on"; \
	       echo "       !uniqueTargetAtOpen again. That block carries TWO things:"; \
	       echo "       the reopen-existing search (which a scratch open must NOT"; \
	       echo "       do) and the probeFsError/targetFsError refusals (which it"; \
	       echo "       MUST keep -- they exit through the #689 clean-stop BEFORE"; \
	       echo "       the open). Gating the whole block removes the refusals: a"; \
	       echo "       stat fault in that window then falls through to the"; \
	       echo "       truncating WRITE_PLUS instead of refusing. An adversarial"; \
	       echo "       audit found exactly that in BOTH legs, high/data_loss."; \
	       echo "       Gate the reopen ASSIGNMENT instead, not the walk."; \
	       exit 1; \
	 fi
	@tr -d '\n' < $(SD_MANAGER_SRC) \
	  | grep -qE 'if[[:space:]]*\([[:space:]]*!uniqueTargetAtOpen[[:space:]]*\)[[:space:]]*[{][[:space:]]*reopenExisting = true' \
	  || { echo "ERROR: the reopen-existing assignment in $(SD_MANAGER_SRC) is no"; \
	       echo "       longer guarded by !uniqueTargetAtOpen. A scratch open would"; \
	       echo "       then REOPEN an existing benchmark file, and the truncating"; \
	       echo "       WRITE_PLUS destroys it -- the #958 defect by another route."; \
	       echo "       Keep the pre-walk RUNNING (its fault refusals are load-"; \
	       echo "       bearing) and suppress only the reuse. These two pins are a"; \
	       echo "       PAIR: one refuses gating the walk, the other requires the"; \
	       echo "       assignment be gated. Neither alone states the property."; \
	       exit 1; }
	@w=`grep -nE 'if \(bucketOk && uniqueTargetAtOpen\) \{' $(SD_MANAGER_SRC) | cut -d: -f1`; \
	 c=`grep -nE '^[[:space:]]+if \(!bucketOk\) \{' $(SD_MANAGER_SRC) | cut -d: -f1`; \
	 if [ -z "$$w" ] || [ -z "$$c" ]; then \
	       echo "ERROR: cannot locate the #958 walk and the #689 clean-stop in"; \
	       echo "       $(SD_MANAGER_SRC) -- one of them was renamed or removed."; \
	       exit 1; \
	 fi; \
	 if [ "$$w" -ge "$$c" ]; then \
	       echo "ERROR: the #958 collision walk (line $$w) is no longer ABOVE the"; \
	       echo "       #689 clean-stop (line $$c) in $(SD_MANAGER_SRC)."; \
	       echo "       ORDER IS THE WHOLE MECHANISM. The walk refuses by setting"; \
	       echo "       bucketOk=false and FALLING INTO that block; below it the"; \
	       echo "       assignment is DEAD and the open truncates anyway -- a"; \
	       echo "       silent permissive failure that every existing test still"; \
	       echo "       passes, because the model cannot see statement order."; \
	       echo "       Three earlier attempts BUILT an exit here instead and"; \
	       echo "       each shipped a defect; reaching the existing one is the"; \
	       echo "       entire difference. Keep the walk above the clean-stop."; \
	       exit 1; \
	 fi
	@# The statFault branch must REFUSE. Checked WITHOUT spanning a comment:
	@# an earlier version of this pin used [^;]* between the `if` and the
	@# assignment, and a semicolon in the comment's own PROSE broke it -- a
	@# check whose correctness depended on comment punctuation. These three
	@# are code-only and state the property together.
	@# SITE-SCOPED to the walk. An unscoped version of this grep matched the
	@# PRE-WALK's identical writeRefuseReason/bucketOk pair ~150 lines above
	@# and so passed with the walk's refusal deleted -- it was vacuous, and
	@# only the A/B mutation found it. Extract the walk's own line range
	@# first; the adjacency is then unambiguous.
	@w=`grep -nE 'if \(bucketOk && uniqueTargetAtOpen\) \{' $(SD_MANAGER_SRC) | cut -d: -f1`; \
	 c=`grep -nE '^[[:space:]]+if \(!bucketOk\) \{' $(SD_MANAGER_SRC) | cut -d: -f1`; \
	 if [ -z "$$w" ] || [ -z "$$c" ] || [ "$$w" -ge "$$c" ]; then \
	       echo "ERROR: cannot delimit the #958 walk in $(SD_MANAGER_SRC)"; \
	       echo "       (walk='$$w' clean-stop='$$c'). The ordering pin below"; \
	       echo "       explains why the two must both exist, in that order."; \
	       exit 1; \
	 fi; \
	 sed -n "$$w,$$c p" $(SD_MANAGER_SRC) | tr -d '\n' \
	   | grep -qE 'writeRefuseReason[[:space:]]*=[[:space:]]*SD_REFUSE_BUCKET_UNREADABLE[[:space:]]*;[[:space:]]*bucketOk = false' \
	   || { echo "ERROR: the collision walk's statFault branch in"; \
	        echo "       $(SD_MANAGER_SRC) no longer REFUSES. Inside the walk"; \
	        echo "       itself (lines $$w-$$c) it must set writeRefuseReason"; \
	        echo "       AND bucketOk=false, adjacently, so the existing #689"; \
	        echo "       clean-stop skips the truncating open. A card that"; \
	        echo "       cannot ANSWER leaves the candidate UNKNOWN; both audit"; \
	        echo "       legs filed this high/data_loss."; \
	        exit 1; }
	@grep -qF -- '- refusing, retry or clear card' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: the #958 stat-fault message in $(SD_MANAGER_SRC) no"; \
	       echo "       longer says it REFUSES. The message and the behaviour"; \
	       echo "       are checked separately on purpose: a comment or a log"; \
	       echo "       line claiming a guarantee the code does not have is the"; \
	       echo "       defect this PR shipped once already."; \
	       exit 1; }
	@if grep -qF -- '- opening it, may truncate' $(SD_MANAGER_SRC); then \
	       echo "ERROR: the pre-refusal #958 stat-fault message is back in"; \
	       echo "       $(SD_MANAGER_SRC). That wording belongs to the behaviour"; \
	       echo "       where an unverifiable candidate reached the truncating"; \
	       echo "       open. If it is back, so is the data_loss both audit legs"; \
	       echo "       filed -- fix the firmware, do not relax this guard."; \
	       exit 1; \
	 fi
	$(CC) $(CFLAGS) -o $(NAME_BIN) test_958_sd_benchmark_filename_collision.c

$(SDLOG_BIN): test_1000_sd_log_arm_budget.c test_framework.h $(SCPI_IFACE_SRC) $(SD_BENCH_SRC) ../../firmware/src/services/SCPI/SDSuspendReasons.h $(FW_LOG_H) $(FW_LOG_C) $(RECIPES)
	@grep -qF 'SD_SUSPEND_REASON_MAX 76' ../../firmware/src/services/SCPI/SDSuspendReasons.h \
	  || { echo "ERROR: SD_SUSPEND_REASON_MAX is no longer 76 in SDSuspendReasons.h."; \
	       echo "       The log_budget max= annotations at SD_SuspendReasonText()'s"; \
	       echo "       callers assume 76 (#1001); change both together."; \
	       exit 1; }
	@n=`grep -c 'log_budget: max=76' $(SCPI_IFACE_SRC) || true`; \
	 test "$$n" -ge 3 \
	  || { echo "ERROR: expected >=3 'log_budget: max=76' annotations in $(SCPI_IFACE_SRC)"; \
	       echo "       (the SD_SuspendReasonText() callers), found $$n -- #1001."; \
	       exit 1; }
	@body=`sed -n '/^const char \*SD_SuspendReasonText(void)[[:space:]]*$$/,/^}/p' $(SD_BENCH_SRC) | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$body" \
	   || { echo "ERROR: SD_SuspendReasonText(void) not found in $(SD_BENCH_SRC)"; exit 1; }; \
	 nr=`printf '%s\n' "$$body" | grep -c 'return SD_SUSPEND_REASON_'`; \
	 nq=`printf '%s\n' "$$body" | grep -c '"'`; \
	 test "$$nr" -eq 4 && test "$$nq" -eq 0 \
	  || { echo "ERROR: SD_SuspendReasonText() must return exactly four SD_SUSPEND_REASON_*"; \
	       echo "       macros and hold no string literal of its own (returns=$$nr, quote lines=$$nq)."; \
	       echo "       An inline literal escapes the sizeof guard in SDSuspendReasons.h (#1001)."; \
	       exit 1; }
	@set -e; \
	 msgsz=$$(sed -n 's/^#define[[:space:]]\{1,\}LOG_MESSAGE_SIZE[[:space:]]\{1,\}\([0-9]\{1,\}\)[[:space:]]*$$/\1/p' $(FW_LOG_H)); \
	 vsnres=$$(sed -n 's/^[[:space:]]*size = vsnprintf(buffer, LOG_MESSAGE_SIZE - \([0-9]\{1,\}\), format, args);[[:space:]]*$$/\1/p' $(FW_LOG_C)); \
	 clampres=$$(sed -n 's/^[[:space:]]*size = min((LOG_MESSAGE_SIZE - \([0-9]\{1,\}\)), size);[[:space:]]*$$/\1/p' $(FW_LOG_C)); \
	 if [ -z "$$msgsz" ] || [ -z "$$vsnres" ] || [ -z "$$clampres" ]; then \
	   echo "ERROR: could not read Logger's message ceiling out of $(FW_LOG_H) / $(FW_LOG_C)"; \
	   echo "       (LOG_MESSAGE_SIZE='$$msgsz' vsnprintf reserve='$$vsnres' clamp reserve='$$clampres')."; \
	   echo "       test_1000_sd_log_arm_budget.c derives its entire budget from those"; \
	   echo "       three, and mirrors LogMessageFormatImpl's truncation. If that"; \
	   echo "       function was reshaped, re-derive the mirror before re-enabling."; \
	   exit 1; \
	 fi; \
	 nfb=$$(grep -cF '"the SD task is not accepting work");' $(SCPI_IFACE_SRC) || true); \
	 if [ "$$nfb" != "1" ]; then \
	   echo "ERROR: the #942 SD-log-arm refusal's NULL fallback string is not uniquely"; \
	   echo "       present in $(SCPI_IFACE_SRC) (found $$nfb occurrences)."; \
	   echo "       test_1000_sd_log_arm_budget.c anchors its prefix extraction on that"; \
	   echo "       line -- re-read both before changing either."; \
	   exit 1; \
	 fi; \
	 prefix=$$(grep -B1 -F '"the SD task is not accepting work");' $(SCPI_IFACE_SRC) \
	          | sed -n 's/^[[:space:]]*LOG_E("\(.*\)%s\\r\\n",[[:space:]]*$$/\1/p'); \
	 fallback=$$(grep -F '"the SD task is not accepting work");' $(SCPI_IFACE_SRC) \
	          | sed -n 's/^[[:space:]]*why ? why : "\(.*\)");[[:space:]]*$$/\1/p'); \
	 if [ -z "$$prefix" ] || [ -z "$$fallback" ]; then \
	   echo "ERROR: could not extract the #942 refusal's LOG_E prefix or its NULL"; \
	   echo "       fallback from $(SCPI_IFACE_SRC)."; \
	   echo "       prefix=[$$prefix] fallback=[$$fallback]"; \
	   echo "       The LOG_E format string must sit on ONE line, immediately above"; \
	   echo "       the fallback, ending in the %s and CRLF escapes. An empty"; \
	   echo "       extraction would pass every length assertion in"; \
	   echo "       test_1000_sd_log_arm_budget.c while checking nothing, so this"; \
	   echo "       refuses to build instead."; \
	   exit 1; \
	 fi; \
	 if printf '%s%s' "$$prefix" "$$fallback" | grep -q '["\]'; then \
	   echo "ERROR: the extracted prefix or fallback contains a quote or a backslash,"; \
	   echo "       which this recipe cannot faithfully re-emit as a C string literal"; \
	   echo "       in $(GEN_1000). Re-derive the extraction in tests/host/Makefile."; \
	   exit 1; \
	 fi; \
	 want="LOG_E(\"$$prefix%s\\r\\n\","; \
	 if ! grep -qF "$$want" $(SCPI_IFACE_SRC); then \
	   echo "ERROR: the extracted prefix does not round-trip into $(SCPI_IFACE_SRC)."; \
	   echo "       Reassembled as: $$want"; \
	   echo "       A partial extraction understates the prefix length, which would"; \
	   echo "       let test_1000_sd_log_arm_budget.c pass on a line the device cuts."; \
	   exit 1; \
	 fi; \
	 printf '/* GENERATED at build time by tests/host/Makefile ($(SDLOG_BIN)).\n' > $(GEN_1000); \
	 printf ' * Do not edit, do not commit -- see tests/host/.gitignore. */\n' >> $(GEN_1000); \
	 printf '#ifndef GEN_1000_LOG_BUDGET_H\n#define GEN_1000_LOG_BUDGET_H\n' >> $(GEN_1000); \
	 printf '#define FW_LOG_MESSAGE_SIZE      %s\n' "$$msgsz"    >> $(GEN_1000); \
	 printf '#define FW_LOG_VSNPRINTF_RESERVE %s\n' "$$vsnres"   >> $(GEN_1000); \
	 printf '#define FW_LOG_CLAMP_RESERVE     %s\n' "$$clampres" >> $(GEN_1000); \
	 printf '#define FW_1000_PREFIX           "%s"\n' "$$prefix" >> $(GEN_1000); \
	 printf '#define FW_1000_NULL_FALLBACK    "%s"\n' "$$fallback" >> $(GEN_1000); \
	 printf '#endif\n' >> $(GEN_1000)
	$(CC) $(CFLAGS) -o $(SDLOG_BIN) test_1000_sd_log_arm_budget.c

# Plus fw#1055's $(SUMBUDGET_BIN) (the session-end loss summary's 125-byte
# budget), unioned in on the same principle as every collision above: each
# side's target rule left INTACT, only `run` and `clean` merged.
$(LOG1039_GEN): gen_1039_log_budget.py $(LOG_BUDGET_GATE) $(FW_APP_SRC) \
                $(FW_ADC_SCPI) $(FW_WIFI_SRC) $(FW_LOG_H) $(FW_LOG_C) \
                $(RECIPES)
	# The generator's own invariants run FIRST, so a defect in the
	# extractor fails the build rather than producing a fixture that
	# measures a different string than the firmware ships (codex audit on
	# #1110: UTF-8 shrank the literal; a prefix match mis-read the ceiling;
	# backslash-newline was spliced after escapes instead of before).
	$(PYTHON) gen_1039_log_budget.py --self-test
	$(PYTHON) gen_1039_log_budget.py --out $(LOG1039_GEN)

$(LOG1039_BIN): test_1039_log_message_budget.c test_framework.h \
                $(LOG1039_GEN) $(RECIPES)
	$(CC) $(CFLAGS) -o $(LOG1039_BIN) test_1039_log_message_budget.c

# #1039: see the LOGCEIL_BIN comment block above for what this proves and
# why it is deliberately independent of the parked #1110 tooling.
$(LOGCEIL_BIN): test_1039_log_message_ceiling.c test_framework.h \
                $(LOGCEIL_SRC1) $(LOGCEIL_SRC2) $(LOGCEIL_SRC3) $(FW_LOG_H) $(FW_LOG_C) $(RECIPES)
	@grep -qE '^#define[[:space:]]+LOG_MESSAGE_SIZE[[:space:]]+128[[:space:]]*$$' $(FW_LOG_H) \
	  || { echo "ERROR: LOG_MESSAGE_SIZE is no longer '128' in $(FW_LOG_H)."; \
	       echo "       Update FW_LOG_MESSAGE_SIZE in test_1039_log_message_ceiling.c and"; \
	       echo "       re-derive LOG_BUDGET (and every asserted margin) before trusting it."; \
	       exit 1; }
	@grep -qE '^[[:space:]]*size = vsnprintf\(buffer, LOG_MESSAGE_SIZE - 2, format, args\);[[:space:]]*$$' $(FW_LOG_C) \
	  || { echo "ERROR: LogMessageFormatImpl's vsnprintf reserve is no longer"; \
	       echo "       'LOG_MESSAGE_SIZE - 2' in $(FW_LOG_C). Update"; \
	       echo "       FW_LOG_VSNPRINTF_RESERVE in test_1039_log_message_ceiling.c and"; \
	       echo "       re-derive LOG_BUDGET before trusting it."; \
	       exit 1; }
	@grep -qE '^[[:space:]]*size = min\(\(LOG_MESSAGE_SIZE - 3\), size\);[[:space:]]*$$' $(FW_LOG_C) \
	  || { echo "ERROR: LogMessageFormatImpl's clamp reserve is no longer"; \
	       echo "       'LOG_MESSAGE_SIZE - 3' in $(FW_LOG_C) -- this is the reserve that"; \
	       echo "       actually sets what survives. Update FW_LOG_CLAMP_RESERVE in"; \
	       echo "       test_1039_log_message_ceiling.c and re-derive LOG_BUDGET (and every"; \
	       echo "       asserted margin) before trusting it."; \
	       exit 1; }
# MSG1/MSG2's guards used to be two independent anchored grep pipelines
# (opening->middle, middle->mask) not tied to the same line position --
# audit wf_8f9d065d-2ef (CONFIRMED, medium) found that duplicating MSG2's
# middle literal line immediately before its "<mask>." line passes both
# pipelines (the duplicate itself satisfies the middle->mask pipeline)
# while the shipped string grows past the 125-byte budget. check_log_block
# below replaces both with ONE positional exact-block check per message:
# the opening LOG_E(...) line must occur exactly once in the file, then
# the N consecutive lines starting there (N = that message's literal line
# count) are compared to the expected block as a single whole-block string
# equality -- not a per-line or substring containment match, so an insert,
# delete, duplicate, or edit of any one line inside the block fails it.
#
# #888 split MSG2's literal in two without changing a single emitted byte:
# SCPIADC.c's nine channel-resolve sites now share one AdcChannelResolve
# helper, so the format lives on the helper's LOG_E ("%s: channel %d not
# addressable%s") and CONFigure:ADC:CHANnel's own text is passed in as the
# cmd and hint arguments. MSG2_FORMAT is still exactly what the device
# emits -- that is what this suite measures -- but it is now assembled from
# two places, so it takes TWO block checks. Both are needed and neither is
# sufficient: want2a alone would not notice the hint being dropped from the
# call, and want2b alone would not notice the helper's format changing
# around it. The hint exists precisely because converging nine sites onto
# one message must not silently delete the remedy #1039 sized for this one.
	@check_log_block() { \
	  f="$$1"; open_re="$$2"; n="$$3"; want="$$4"; label="$$5"; fmtname="$$6"; testfile="$$7"; \
	  count=$$(grep -cE "$$open_re" "$$f"); \
	  if [ "$$count" -ne 1 ]; then \
	    echo "ERROR: $$label's opening LOG_E(...) line in $$f is expected exactly"; \
	    echo "       once (anchored full-line match) but occurs $$count time(s)."; \
	    echo "       A duplicate (or missing) opening line means the positional"; \
	    echo "       block check below cannot trust where $$fmtname starts."; \
	    return 1; \
	  fi; \
	  start=$$(grep -nE "$$open_re" "$$f" | head -1 | cut -d: -f1); \
	  got=$$(sed -n "$${start},$$((start + n - 1))p" "$$f" | sed -E 's/^[[:space:]]+//; s/[[:space:]]+$$//'); \
	  got=$$(printf '%s' "$$got" | tr '\n' '\001'); \
	  wantnorm=$$(printf '%s' "$$want" | tr '\n' '\001'); \
	  if [ "$$got" != "$$wantnorm" ]; then \
	    echo "ERROR: $$label in $$f no longer matches $$fmtname in $$testfile exactly"; \
	    echo "       (this compares the whole $$n-line block by position, not a"; \
	    echo "       per-line or substring match -- an insert, delete, duplicate,"; \
	    echo "       or edit of any one literal line trips it). Update the copy"; \
	    echo "       and re-derive its length against LOG_BUDGET."; \
	    return 1; \
	  fi; \
	}; \
	want1=$$(printf '%s\n%s' \
	  'LOG_E("Clock mismatch (#716): PBCLK3 %u Hz, built for %u Hz - "' \
	  '"reprogram via PICkit/IPE, not a firmware update.",'); \
	check_log_block $(LOGCEIL_SRC1) \
	  '^[[:space:]]*LOG_E\("Clock mismatch \(#716\): PBCLK3 %u Hz, built for %u Hz - "[[:space:]]*$$' \
	  2 "$$want1" "the #716 clock-mismatch LOG_E" MSG1_FORMAT test_1039_log_message_ceiling.c \
	  || exit 1; \
	want2a=$$(printf '%s\n%s' \
	  'LOG_E("%s: channel %d not addressable%s", cmd, channel,' \
	  '(hint != NULL) ? hint : "");'); \
	check_log_block $(LOGCEIL_SRC2) \
	  '^[[:space:]]*LOG_E\("%s: channel %d not addressable%s", cmd, channel,[[:space:]]*$$' \
	  2 "$$want2a" "AdcChannelResolve's shared not-addressable LOG_E" \
	  "MSG2_FORMAT's format half" test_1039_log_message_ceiling.c \
	  || exit 1; \
	want2b=$$(printf '%s\n%s\n%s\n%s' \
	  'if (!AdcChannelResolve(context, param1, "CONFigure:ADC:CHANnel",' \
	  '"; two-arg form is <channel>,<state>, "' \
	  '"one-arg form is a <mask>.",' \
	  '&channelIndex)) {'); \
	check_log_block $(LOGCEIL_SRC2) \
	  '^[[:space:]]*if \(!AdcChannelResolve\(context, param1, "CONFigure:ADC:CHANnel",[[:space:]]*$$' \
	  4 "$$want2b" "the CONFigure:ADC:CHANnel cmd+hint arguments" \
	  "MSG2_FORMAT's substituted half" test_1039_log_message_ceiling.c \
	  || exit 1
	@grep -qF 'LOG_E("WiFi down and an SD card IS present on the shared bus - likely bus-incompatible; remove it (wiki: SD-Card-Compatibility)");' $(LOGCEIL_SRC3) \
	  || { echo "ERROR: the SD-present LOG_E hint in $(LOGCEIL_SRC3) no longer matches"; \
	       echo "       MSG3_TEXT in test_1039_log_message_ceiling.c. Update the copy and"; \
	       echo "       re-derive its length against LOG_BUDGET."; \
	       exit 1; }
	@grep -qF 'LOG_E("WiFi down but SPI4 probes read CLEAR - remove any SD card; transfer-speed interference is not probe-visible");' $(LOGCEIL_SRC3) \
	  || { echo "ERROR: the SPI4-clear LOG_E hint in $(LOGCEIL_SRC3) no longer matches"; \
	       echo "       MSG4_TEXT in test_1039_log_message_ceiling.c. Update the copy and"; \
	       echo "       re-derive its length against LOG_BUDGET."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(LOGCEIL_BIN) test_1039_log_message_ceiling.c
# #1125: gLogOneShot's bit claim (LOG_x_ONCE, ISR-callable) must be an atomic
# test-and-set, not a bare `|=` -- a preemption between an unguarded |='s load
# and store lets another context (task, or a higher-priority ISR) win its own
# bit, and the resumed store writes back the stale snapshot and ERASES it,
# re-arming that call site for a second fire and defeating the "at most once"
# contract the ISR flood-guard use depends on. Logger.c is not includable on
# the host as a whole (xc.h, SYSKEY, PIC32 __builtin_* intrinsics, Harmony's
# clock_config.h -- same reason $(SDLOG_BIN) above extracts rather than
# includes), so this extracts Logger_OneShotClaim's body VERBATIM -- the real
# function, not a re-implementation -- and compiles it against mocked
# taskENTER_CRITICAL[_FROM_ISR]/taskEXIT_CRITICAL[_FROM_ISR] in
# test_1125_log_once_claim.c.
#
# A single-threaded host test cannot literally interleave two contexts inside
# one function call, so what the guard below proves is STRUCTURAL rather than
# behavioural, mirroring tools/lint/scpi_claim_path.py's own "exactly one
# opener, one closer, test+set positioned between them" reasoning for this
# identical class of property (a claim granted outside its critical section):
# exactly one task-context and one ISR-context critical-section pair, and
# both of the function's test-and-set pairs positioned strictly BETWEEN their
# matching enter/exit -- refused, not silently passed, on any other count or a
# torn positional order. That is what rules the race out: a real critical
# section makes the interleaving unrepresentable, which is a claim about
# POSITION in the source, not something a host thread can exercise.
LOGONCE_BIN := run_1125_tests
GEN_1125    := gen_1125_log_once_claim.h

$(LOGONCE_BIN): test_1125_log_once_claim.c test_framework.h $(FW_LOG_C) $(RECIPES)
	@body=`sed -n '/^bool Logger_OneShotClaim(uint32_t bit) {/,/^}/p' $(FW_LOG_C) | tr -d '\r'`; \
	 test -n "$$body" \
	   || { echo "ERROR: Logger_OneShotClaim(uint32_t bit) was not found in $(FW_LOG_C),"; \
	        echo "       or no longer opens at column 0 with that exact signature -- the"; \
	        echo "       extraction below can see nothing, and a guard that examines"; \
	        echo "       nothing must fail rather than pass vacuously."; \
	        exit 1; }; \
	 n_enter_task=`printf '%s\n' "$$body" | grep -cF 'taskENTER_CRITICAL();'`; \
	 n_exit_task=`printf '%s\n' "$$body"  | grep -cF 'taskEXIT_CRITICAL();'`; \
	 n_enter_isr=`printf '%s\n' "$$body"  | grep -cF 'taskENTER_CRITICAL_FROM_ISR();'`; \
	 n_exit_isr=`printf '%s\n' "$$body"   | grep -cF 'taskEXIT_CRITICAL_FROM_ISR(saved);'`; \
	 n_test=`printf '%s\n' "$$body" | grep -cF 'if ((gLogOneShot & mask) == 0u) {'`; \
	 n_set=`printf '%s\n' "$$body"  | grep -cF 'gLogOneShot |= mask;'`; \
	 if [ "$$n_enter_task" != "1" ] || [ "$$n_exit_task" != "1" ] || \
	    [ "$$n_enter_isr" != "1" ] || [ "$$n_exit_isr" != "1" ] || \
	    [ "$$n_test" != "2" ] || [ "$$n_set" != "2" ]; then \
	   echo "ERROR: Logger_OneShotClaim's critical-section shape has changed"; \
	   echo "       (enter_task=$$n_enter_task exit_task=$$n_exit_task"; \
	   echo "        enter_isr=$$n_enter_isr exit_isr=$$n_exit_isr"; \
	   echo "        test=$$n_test set=$$n_set -- each wants 1/1/1/1/2/2)."; \
	   echo "       test_1125_log_once_claim.c's mocks and the positional check"; \
	   echo "       below assume exactly one task-context and one ISR-context"; \
	   echo "       critical-section pair, each guarding exactly one test-and-set."; \
	   exit 1; \
	 fi; \
	 enter_isr_ln=`printf '%s\n' "$$body" | grep -nF 'taskENTER_CRITICAL_FROM_ISR();' | cut -d: -f1`; \
	 exit_isr_ln=`printf '%s\n' "$$body"  | grep -nF 'taskEXIT_CRITICAL_FROM_ISR(saved);' | cut -d: -f1`; \
	 enter_task_ln=`printf '%s\n' "$$body" | grep -nF 'taskENTER_CRITICAL();' | cut -d: -f1`; \
	 exit_task_ln=`printf '%s\n' "$$body"  | grep -nF 'taskEXIT_CRITICAL();' | cut -d: -f1`; \
	 test_lns=`printf '%s\n' "$$body" | grep -nF 'if ((gLogOneShot & mask) == 0u) {' | cut -d: -f1`; \
	 set_lns=`printf '%s\n' "$$body"  | grep -nF 'gLogOneShot |= mask;' | cut -d: -f1`; \
	 isr_test_ln=`printf '%s\n' "$$test_lns" | awk -v lo="$$enter_isr_ln" -v hi="$$exit_isr_ln" '$$1>lo && $$1<hi'`; \
	 isr_set_ln=`printf '%s\n' "$$set_lns"  | awk -v lo="$$enter_isr_ln" -v hi="$$exit_isr_ln" '$$1>lo && $$1<hi'`; \
	 task_test_ln=`printf '%s\n' "$$test_lns" | awk -v lo="$$enter_task_ln" -v hi="$$exit_task_ln" '$$1>lo && $$1<hi'`; \
	 task_set_ln=`printf '%s\n' "$$set_lns"  | awk -v lo="$$enter_task_ln" -v hi="$$exit_task_ln" '$$1>lo && $$1<hi'`; \
	 if [ -z "$$isr_test_ln" ] || [ -z "$$isr_set_ln" ] || \
	    [ -z "$$task_test_ln" ] || [ -z "$$task_set_ln" ]; then \
	   echo "ERROR: Logger_OneShotClaim's test-and-set is no longer POSITIONED"; \
	   echo "       inside its matching critical-section pair (ISR test@[$$isr_test_ln]"; \
	   echo "       set@[$$isr_set_ln] between $$enter_isr_ln/$$exit_isr_ln; task"; \
	   echo "       test@[$$task_test_ln] set@[$$task_set_ln] between"; \
	   echo "       $$enter_task_ln/$$exit_task_ln) -- a claim outside its critical"; \
	   echo "       section is exactly the race this function exists to close."; \
	   exit 1; \
	 fi; \
	 printf '/* GENERATED at build time by tests/host/Makefile ($(LOGONCE_BIN)).\n' > $(GEN_1125); \
	 printf ' * Do not edit, do not commit -- see tests/host/.gitignore.\n' >> $(GEN_1125); \
	 printf ' * Verbatim body of Logger_OneShotClaim() extracted from $(FW_LOG_C). */\n' >> $(GEN_1125); \
	 printf '#ifndef GEN_1125_LOG_ONCE_CLAIM_H\n#define GEN_1125_LOG_ONCE_CLAIM_H\n' >> $(GEN_1125); \
	 printf '%s\n' "$$body" >> $(GEN_1125); \
	 printf '#endif\n' >> $(GEN_1125)
	$(CC) $(CFLAGS) -o $(LOGONCE_BIN) test_1125_log_once_claim.c

# #1403 (PR #1416 audit r2): the transport write gate's two modes. The REAL
# Streaming_BeginTransportWrite() and its four mode wrappers are extracted
# verbatim from streaming.c into $(GEN_1403G); test_1403_framing_gate.c
# supplies the globals and types their bodies name. An extraction that finds
# nothing fails, never passes vacuously.
FRAMEGATE1403_BIN := run_1403_gate_tests
GEN_1403G         := gen_1403_framing_gate.h

$(FRAMEGATE1403_BIN): test_1403_framing_gate.c test_framework.h $(STREAMING_SRC) Makefile
	@printf '/* GENERATED at build time by tests/host/Makefile ($(FRAMEGATE1403_BIN)).\n' > $(GEN_1403G); \
	 printf ' * Do not edit, do not commit. Verbatim from $(STREAMING_SRC). */\n' >> $(GEN_1403G); \
	 for fn in 'static bool Streaming_BeginTransportWrite' \
	           'bool Streaming_BeginUsbErrorEcho' 'bool Streaming_BeginWifiErrorEcho' \
	           'bool Streaming_BeginUsbFraming' 'bool Streaming_BeginWifiFraming'; do \
	   b=`sed -n "/^$$fn(/,/^}/p" $(STREAMING_SRC) | tr -d '\r'`; \
	   test -n "$$b" \
	     || { echo "ERROR: $$fn() was not found in $(STREAMING_SRC), or no longer"; \
	          echo "       opens at column 0 -- test_1403_framing_gate.c would test nothing."; \
	          rm -f $(GEN_1403G); exit 1; }; \
	   printf '%s\n' "$$b" | sed -E 's/^bool Streaming_Begin/static bool Streaming_Begin/' >> $(GEN_1403G); \
	 done
	$(CC) $(CFLAGS) -o $(FRAMEGATE1403_BIN) test_1403_framing_gate.c

# #1202: CONF:CAP:JSON? published current_max_rate_hz only when an ANALOG
# channel was enabled, while START also accepts DIO alone and applies the cap
# computation's zero-analog branch to it. Capabilities_HasStreamingInput() is
# now the one predicate for "START has an input"; both functions are
# extracted verbatim from Capabilities.c (not host-includable: BoardConfig.h,
# streaming.h) and run against mocks in test_1202_cap_json_streaming_input.c.
#
# Two pins on SCPIInterface.c, which no host test can compile:
#  - SCPI_CapabilitiesJsonGet's per-interface recompute is the SECOND gate on
#    the same decision. Before #1202 it re-tested `terms.totalChannels > 0`,
#    which would zero the DIO-only rate the summary had just published. It
#    must call the shared predicate, and must not carry its own count test.
#  - EmitAoutChannelJson must advertise user_override_supported:false. Every
#    CONF:DAC calibration command is SCPI_NotImplemented (-200) since
#    #993/#1002, and no AO-bearing board (NQ3) is on the bench to check it
#    end to end, so the wire text is pinned here instead.
CAP1202_BIN  := run_1202_tests
GEN_1202     := gen_1202_cap_streaming.h
FW_CAP_C     := ../../firmware/src/services/Capabilities.c
FW_CAP_DIR   := ../../firmware/src/services
FW_SCPI_IF_C := ../../firmware/src/services/SCPI/SCPIInterface.c

$(CAP1202_BIN): test_1202_cap_json_streaming_input.c test_framework.h $(FW_CAP_C) $(FW_CAP_DIR)/Capabilities.h $(FW_SCPI_IF_C) $(RECIPES)
	@pred=`sed -n '/^bool Capabilities_HasStreamingInput(uint16_t analogCount, bool dioOn) {/,/^}/p' $(FW_CAP_C) | tr -d '\r'`; \
	 summ=`sed -n '/^void Capabilities_GetStreamingSummary(CapabilitiesStreamingSummary\* out) {/,/^}/p' $(FW_CAP_C) | tr -d '\r'`; \
	 test -n "$$pred" && test -n "$$summ" \
	   || { echo "ERROR: Capabilities_HasStreamingInput(uint16_t analogCount, bool dioOn) or"; \
	        echo "       Capabilities_GetStreamingSummary(CapabilitiesStreamingSummary* out)"; \
	        echo "       was not found at column 0 in $(FW_CAP_C) -- a test that"; \
	        echo "       extracted nothing must fail rather than pass vacuously."; \
	        exit 1; }; \
	 json=`sed -n '/^static scpi_result_t SCPI_CapabilitiesJsonGet(scpi_t \* context) {/,/^}/p' $(FW_SCPI_IF_C) | tr -d '\r'`; \
	 test -n "$$json" || { echo "ERROR: SCPI_CapabilitiesJsonGet not found in $(FW_SCPI_IF_C)"; exit 1; }; \
	 n_pred=`printf '%s\n' "$$json" | grep -cF 'Capabilities_HasStreamingInput(terms.totalChannels, terms.dioOn != 0u)'`; \
	 n_own=`printf '%s\n' "$$json" | grep -cE 'totalChannels[[:space:]]*(>|!=)[[:space:]]*0'`; \
	 if [ "$$n_pred" != "1" ] || [ "$$n_own" != "0" ]; then \
	   echo "ERROR: SCPI_CapabilitiesJsonGet's recompute gate must be exactly one"; \
	   echo "       Capabilities_HasStreamingInput(terms.totalChannels, terms.dioOn != 0u)"; \
	   echo "       call (the DIO value the recompute read, #1653) and no"; \
	   echo "       count test of its own (found predicate=$$n_pred own=$$n_own) --"; \
	   echo "       an analog-only test there zeroes the DIO-only rate (#1202)."; \
	   exit 1; \
	 fi; \
	 aout=`sed -n '/^static void EmitAoutChannelJson(scpi_t\* context,/,/^}/p' $(FW_SCPI_IF_C) | tr -d '\r'`; \
	 test -n "$$aout" || { echo "ERROR: EmitAoutChannelJson not found in $(FW_SCPI_IF_C)"; exit 1; }; \
	 n_false=`printf '%s\n' "$$aout" | grep -cF '"\"user_override_supported\":false},"'`; \
	 n_any=`printf '%s\n' "$$aout" | grep -cF '\"user_override_supported\"'`; \
	 if [ "$$n_false" != "1" ] || [ "$$n_any" != "1" ]; then \
	   echo "ERROR: EmitAoutChannelJson must emit user_override_supported exactly"; \
	   echo "       once, as false (found false=$$n_false total=$$n_any). Every"; \
	   echo "       CONF:DAC calibration command answers -200 (#993/#1002)."; \
	   exit 1; \
	 fi; \
	 printf '/* GENERATED at build time by tests/host/Makefile ($(CAP1202_BIN)).\n' > $(GEN_1202); \
	 printf ' * Do not edit, do not commit -- see tests/host/.gitignore.\n' >> $(GEN_1202); \
	 printf ' * Verbatim Capabilities_HasStreamingInput() and\n' >> $(GEN_1202); \
	 printf ' * Capabilities_GetStreamingSummary() from $(FW_CAP_C). */\n' >> $(GEN_1202); \
	 printf '#ifndef GEN_1202_CAP_STREAMING_H\n#define GEN_1202_CAP_STREAMING_H\n' >> $(GEN_1202); \
	 printf '%s\n\n%s\n' "$$pred" "$$summ" >> $(GEN_1202); \
	 printf '#endif\n' >> $(GEN_1202)
	$(CC) $(CFLAGS) -I$(FW_CAP_DIR) -o $(CAP1202_BIN) test_1202_cap_json_streaming_input.c

# #1197: LogIsrInit created the ISR-log drain task BEFORE publishing
# gIsrLogQueue, and the task read that global -- so a scheduler that ran the
# new task first made it call xQueueReceive(NULL, ...) and hang the board at
# boot. The task now gets its queue through pvParameters. Same extraction
# constraint as $(LOGONCE_BIN) above: both functions are pulled out of
# Logger.c verbatim and compiled against mocks in
# test_1197_isr_log_init_order.c, whose xTaskCreate mock can run the new task
# BEFORE returning -- the ordering the defect needs, reproduced rather than
# inferred.
ISRLOG1197_BIN := run_1197_tests
GEN_1197       := gen_1197_isr_log_init.h

$(ISRLOG1197_BIN): test_1197_isr_log_init_order.c test_framework.h $(FW_LOG_C) $(RECIPES)
	@task=`sed -n '/^static void LogIsrDrainTask(void\* pvParameters) {/,/^}/p' $(FW_LOG_C) | tr -d '\r'`; \
	 init=`sed -n '/^void LogIsrInit(void) {/,/^}/p' $(FW_LOG_C) | tr -d '\r'`; \
	 test -n "$$task" && test -n "$$init" \
	   || { echo "ERROR: LogIsrDrainTask(void* pvParameters) or LogIsrInit(void) was not"; \
	        echo "       found at column 0 with that exact signature in $(FW_LOG_C) --"; \
	        echo "       the extraction would compile nothing, and a test of nothing"; \
	        echo "       must fail rather than pass vacuously."; \
	        exit 1; }; \
	 printf '/* GENERATED at build time by tests/host/Makefile ($(ISRLOG1197_BIN)).\n' > $(GEN_1197); \
	 printf ' * Do not edit, do not commit -- see tests/host/.gitignore.\n' >> $(GEN_1197); \
	 printf ' * Verbatim LogIsrDrainTask() and LogIsrInit() from $(FW_LOG_C). */\n' >> $(GEN_1197); \
	 printf '#ifndef GEN_1197_ISR_LOG_INIT_H\n#define GEN_1197_ISR_LOG_INIT_H\n' >> $(GEN_1197); \
	 printf '%s\n\n%s\n' "$$task" "$$init" >> $(GEN_1197); \
	 printf '#endif\n' >> $(GEN_1197)
	$(CC) $(CFLAGS) -o $(ISRLOG1197_BIN) test_1197_isr_log_init_order.c

# #985: build-time guard over SD_SuspendReasonText() -- see the merge-history
# comment above `run:` below for how this target's registration in run/clean
# was resolved.
$(SUSPENDREASON_BIN): test_985_suspend_reason_consistency.c test_framework.h $(SD_BENCH_SRC) $(RECIPES)
	@body=`sed -n '/^const char \*SD_SuspendReasonText(void)[[:space:]]*$$/,/^}/p' $(SD_BENCH_SRC) | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$body" \
	   || { echo "ERROR: SD_SuspendReasonText(void) was not found in $(SD_BENCH_SRC),"; \
	        echo "       or no longer opens at column 0 -- the guard below can see"; \
	        echo "       nothing, and a guard that examines nothing must fail."; \
	        exit 1; }; \
	 nq=`printf '%s\n' "$$body" | grep -o 'SpiBusHealth_IsSdQuarantined()' | wc -l | tr -d ' '`; \
	 nf=`printf '%s\n' "$$body" | grep -o 'wifi_manager_IsWifiFirmwareUpdateActive()' | wc -l | tr -d ' '`; \
	 nw=`printf '%s\n' "$$body" | grep -o 'app_SDCard_WifiStreamActive()' | wc -l | tr -d ' '`; \
	 ns=`printf '%s\n' "$$body" | grep -o 'SpiBusHealth_IsSdSuspended()' | wc -l | tr -d ' '`; \
	 nc=`printf '%s\n' "$$body" | grep -o 'app_SDCard_SpiOwnedByWifi()' | wc -l | tr -d ' '`; \
	 test "$$nq" -eq 1 && test "$$nf" -eq 1 && test "$$nw" -eq 1 \
	   && test "$$ns" -eq 1 && test "$$nc" -eq 0 \
	   || { echo "ERROR: SD_SuspendReasonText() in $(SD_BENCH_SRC) no longer reads"; \
	        echo "       each flag exactly once with no composed-gate call"; \
	        echo "       (quarantine=$$nq fwUpdate=$$nf wifiStream=$$nw"; \
	        echo "        suspended=$$ns SpiOwnedByWifi=$$nc; want 1 1 1 1 0)."; \
	        echo "       A second read of any of them, or a call to the composite"; \
	        echo "       that already ORs three of them, reintroduces #985 -- and"; \
	        echo "       test_985_suspend_reason_consistency.c models the"; \
	        echo "       single-snapshot shape, so it would pass regardless."; \
	        exit 1; }; \
	 q=`printf '%s\n' "$$body" | grep -n 'if (quarantined)' | cut -d: -f1`; \
	 f=`printf '%s\n' "$$body" | grep -n 'if (fwUpdate)' | cut -d: -f1`; \
	 w=`printf '%s\n' "$$body" | grep -n 'if (wifiStream)' | cut -d: -f1`; \
	 s=`printf '%s\n' "$$body" | grep -n 'if (suspended)' | cut -d: -f1`; \
	 test -n "$$q" && test -n "$$f" && test -n "$$w" && test -n "$$s" \
	   && test "$$q" -lt "$$f" && test "$$f" -lt "$$w" && test "$$w" -lt "$$s" \
	   || { echo "ERROR: the four arms of SD_SuspendReasonText() in $(SD_BENCH_SRC)"; \
	        echo "       are no longer quarantine -> fwUpdate -> wifiStream ->"; \
	        echo "       suspended, or an arm was renamed, moved or duplicated"; \
	        echo "       (markers at q='$$q' f='$$f' w='$$w' s='$$s')."; \
	        echo "       That order is the precedence test_985 asserts, and the"; \
	        echo "       quarantine-first part of it is load-bearing: it is the"; \
	        echo "       one cause that does not clear on its own."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(SUSPENDREASON_BIN) test_985_suspend_reason_consistency.c

# PR firmware#1112 round 3: build-time guard over BOTH halves of the scan-list
# enable-flag race -- see the comment above $(SCAN1112_BIN)'s definition.
$(SCAN1112_BIN): test_1112_scan_list_snapshot_race.c test_framework.h $(MC12BADC_SRC) $(SCPIADC_SRC) $(RECIPES)
	@body=`sed -n '/^uint32_t MC12b_ComputeScanList(/,/^}/p' $(MC12BADC_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$body" \
	   || { echo "ERROR: MC12b_ComputeScanList() was not found in $(MC12BADC_SRC),"; \
	        echo "       or no longer opens at column 0 -- the guards below can see"; \
	        echo "       nothing, and a guard that examines nothing must fail."; \
	        exit 1; }; \
	 ne=`printf '%s\n' "$$body" | grep -c 'taskENTER_CRITICAL()'`; \
	 nx=`printf '%s\n' "$$body" | grep -c 'taskEXIT_CRITICAL()'`; \
	 nlive=`printf '%s\n' "$$body" | grep -o 'pRt->Data\[' | wc -l | tr -d ' '`; \
	 test "$$ne" -eq 1 && test "$$nx" -eq 1 && test "$$nlive" -eq 1 \
	   || { echo "ERROR: MC12b_ComputeScanList() in $(MC12BADC_SRC) no longer captures"; \
	        echo "       the enable flags exactly once under exactly one critical"; \
	        echo "       section (taskENTER_CRITICAL=$$ne taskEXIT_CRITICAL=$$nx"; \
	        echo "        pRt->Data[]=$$nlive; want 1 1 1)."; \
	        echo "       More than one pRt->Data[] reference means the mask is being"; \
	        echo "       built from LIVE state again, which IS the #1112 race -- and"; \
	        echo "       test_1112_scan_list_snapshot_race.c models the snapshot"; \
	        echo "       shape, so it would pass regardless."; \
	        exit 1; }; \
	 e=`printf '%s\n' "$$body" | grep -n 'taskENTER_CRITICAL()' | cut -d: -f1`; \
	 s=`printf '%s\n' "$$body" | grep -n 'enabledSnapshot\[i\] = pRt->Data\[i\]\.IsEnabled;' | cut -d: -f1`; \
	 x=`printf '%s\n' "$$body" | grep -n 'taskEXIT_CRITICAL()' | cut -d: -f1`; \
	 u=`printf '%s\n' "$$body" | grep -n 'enabledSnapshot\[i\]' | cut -d: -f1 | awk -v x="$$x" '$$1 > x' | wc -l | tr -d ' '`; \
	 test -n "$$s" && test "$$e" -lt "$$s" && test "$$s" -lt "$$x" && test "$$u" -ge 2 \
	   || { echo "ERROR: MC12b_ComputeScanList() in $(MC12BADC_SRC) is no longer"; \
	        echo "       two-phase. The snapshot copy must sit INSIDE the critical"; \
	        echo "       section and the mask must be built from it AFTERWARDS"; \
	        echo "       (enter='$$e' snapshot='$$s' exit='$$x', $$u snapshot uses"; \
	        echo "        after the section; want enter < snapshot < exit, uses >= 2)."; \
	        exit 1; }
	@wbody=`sed -n '/^static scpi_result_t ADCChanEnableSetClaimed(scpi_t \* context) {/,/^}/p' $(SCPIADC_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$wbody" \
	   || { echo "ERROR: ADCChanEnableSetClaimed() was not found in $(SCPIADC_SRC),"; \
	        echo "       or no longer opens at column 0 -- the guards below can see"; \
	        echo "       nothing, and a guard that examines nothing must fail."; \
	        exit 1; }; \
	 nold=`printf '%s\n' "$$wbody" | grep -o 'channelRuntimeConfig->IsEnabled = value;' | wc -l | tr -d ' '`; \
	 nstage=`printf '%s\n' "$$wbody" | grep -o 'maskTargets\[index\] = channelRuntimeConfig;' | wc -l | tr -d ' '`; \
	 nsingle=`printf '%s\n' "$$wbody" | grep -o 'channelRuntimeConfig->IsEnabled = (param2 > 0);' | wc -l | tr -d ' '`; \
	 test "$$nold" -eq 0 && test "$$nstage" -eq 4 && test "$$nsingle" -eq 4 \
	   || { echo "ERROR: the bulk-mask loop of ADCChanEnableSetClaimed() in"; \
	        echo "       $(SCPIADC_SRC) no longer STAGES its per-channel writes"; \
	        echo "       (direct '= value' stores=$$nold, staged=$$nstage,"; \
	        echo "        single-channel stores=$$nsingle; want 0 4 4)."; \
	        echo "       A direct store is the torn writer back: the reader's own"; \
	        echo "       section then only NARROWS the #1112 window, which is the"; \
	        echo "       SNAPSHOT x TORN row of test_1112_scan_list_snapshot_race.c."; \
	        exit 1; }; \
	 we=`printf '%s\n' "$$wbody" | grep -c 'taskENTER_CRITICAL()'`; \
	 wx=`printf '%s\n' "$$wbody" | grep -c 'taskEXIT_CRITICAL()'`; \
	 napply=`printf '%s\n' "$$wbody" | grep -o 'maskTargets\[index\]->IsEnabled = maskValues\[index\];' | wc -l | tr -d ' '`; \
	 test "$$we" -eq 1 && test "$$wx" -eq 1 && test "$$napply" -eq 1 \
	   || { echo "ERROR: ADCChanEnableSetClaimed() in $(SCPIADC_SRC) no longer applies"; \
	        echo "       the staged mask exactly once under exactly one critical"; \
	        echo "       section (taskENTER_CRITICAL=$$we taskEXIT_CRITICAL=$$wx"; \
	        echo "        staged-apply stores=$$napply; want 1 1 1)."; \
	        exit 1; }; \
	 we=`printf '%s\n' "$$wbody" | grep -n 'taskENTER_CRITICAL()' | cut -d: -f1`; \
	 wx=`printf '%s\n' "$$wbody" | grep -n 'taskEXIT_CRITICAL()' | cut -d: -f1`; \
	 wa=`printf '%s\n' "$$wbody" | grep -n 'maskTargets\[index\]->IsEnabled = maskValues\[index\];' | cut -d: -f1`; \
	 wstage=`printf '%s\n' "$$wbody" | grep -n 'maskTargets\[index\] = channelRuntimeConfig;' | cut -d: -f1 | awk -v e="$$we" '$$1 > e' | wc -l | tr -d ' '`; \
	 wsingle=`printf '%s\n' "$$wbody" | grep -n 'channelRuntimeConfig->IsEnabled = (param2 > 0);' | cut -d: -f1 | awk -v e="$$we" '$$1 > e' | wc -l | tr -d ' '`; \
	 test "$$we" -lt "$$wa" && test "$$wa" -lt "$$wx" \
	   && test "$$wstage" -eq 0 && test "$$wsingle" -eq 0 \
	   || { echo "ERROR: ADCChanEnableSetClaimed() in $(SCPIADC_SRC) no longer keeps"; \
	        echo "       the table lookups out of, and the staged apply inside, its"; \
	        echo "       critical section (enter='$$we' apply='$$wa' exit='$$wx',"; \
	        echo "        $$wstage staging lines and $$wsingle single-channel stores"; \
	        echo "        after the section opens; want enter < apply < exit, 0, 0)."; \
	        echo "       The single-channel stores are OUTSIDE it deliberately -- one"; \
	        echo "       aligned bool store is already atomic on PIC32MZ -- so moving"; \
	        echo "       them means that claim was re-thought, not that this guard"; \
	        echo "       should be relaxed."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(SCAN1112_BIN) test_1112_scan_list_snapshot_race.c

# Every suite, and every one of the TWENTY-FOUR binaries. Another additive collision
# in this long-running block -- fw#958's $(NAME_BIN) against everything main
# accumulated while this branch sat parked. Resolved the same way as every one
# before it: each side's target rule kept INTACT and only `run` and `clean`
# unioned. Dropping a rule loses a suite silently; duplicating one silently
# shadows the other.
#
# THE BINARY COUNT IS DERIVED, NOT ASSERTED -- counted from the `run` recipe
# list below, which this merge did not conflict and which therefore already
# carried the union. NINE separate "every one of the N binaries" claims live in
# this file with nine different N, and all but one are stale.
#
# AND THE ORDINAL IS DELIBERATELY OMITTED, which departs from the eight
# comments above that each assert one. It CANNOT be computed correctly on a
# branch: every branch derives "next" from main, so two branches refreshed in
# parallel both claim the same ordinal and whichever merges second is wrong.
# That is happening right now -- fw#1110's refresh claims FIFTEENTH and main's
# highest is FOURTEENTH, so this branch would have had to claim FIFTEENTH too.
# The ordinal was never the load-bearing part; the convention it introduces is,
# and that is stated above without a number that cannot be kept true.
#
# #1108 RETIRED $(DAC1057_BIN) here (run_1057_tests, built from
# test_1057_dac7718_wait_stat.c, which this same block's history recorded
# across EIGHT prior additive collisions -- fw#961 vs fw#983, fw#913 vs
# fw#1004, fw#913 vs fw#1000, fw#913 vs fw#980, fw#913 vs fw#985, and the
# fw#913-accumulated head vs fw#947). Its five grep guards stood in for a loop
# shape a host build could not compile for real; dac7718_WaitStat now calls
# the shared $(WAITLOOP_H) that $(WAITLOOP_BIN) compiles directly (DAC7718_SRC
# is a prerequisite of that target, see above), so there is no copy left for a
# guard to pin. Same move #1056 made retiring the analogous grep guard that
# used to stand in for spi_WaitStat/uart_WaitSta/i2c_WaitMif.
# Every suite, and every one of the FIFTEEN binaries below. A new suite
# always touches this same `run:`/`clean:` pair, so any two branches that add
# a suite around the same time collide here. History, each resolved the same
# way (keep each side's target rule INTACT, union only `run` and `clean` --
# dropping a rule loses a suite silently, duplicating one silently shadows
# the other): fw#961 JSONESC_BIN vs fw#983 SUSPEND_BIN; fw#1012 vs fw#958;
# fw#913 vs fw#1004 HELP_BIN; fw#958 vs fw#1000 SDLOG_BIN; fw#980 DAC980_BIN
# landing on main alongside fw#1004 HELP_BIN and fw#1000 SDLOG_BIN; fw#958's
# NAME_BIN vs main's DAC980_BIN; fw#913 vs fw#1004/fw#1000/fw#980/fw#985
# (SPI913_BIN, SUSPENDREASON_BIN) landing together on main; fw#958's NAME_BIN
# with SPI913_BIN, SUSPENDREASON_BIN (#985) and DAC1057_BIN (#1057); fw#999's
# SCPI999_BIN vs fw#985 and vs fw#1057 on main; fw#958's NAME_BIN vs
# fw#999's SCPI999_BIN; and now fw#958's NAME_BIN vs fw#947's SYSINFO_BIN
# landing on main. Each branch numbered these collisions on its own, so
# two of them both claimed "NINTH"; the list is the record, not an ordinal.

# Four separate failures with four separate messages, because they send the
# reader to four different places: the slice is GONE or DUPLICATED (the model
# has lost, or can no longer name, its subject); the two anchors are in the
# wrong order (the extraction is ill-formed, so the hash below would report a
# misleading "code changed"); sha256sum is missing (a toolchain problem, not
# drift); or the slice is there and its CODE CHANGED (the model may have gone
# stale). Collapsing any of them into "hash mismatch" would send the reader to
# diff a region that is not there, or not the one they think.
$(START_BIN): test_998_start_streaming_claimed_order.c test_framework.h $(START_CLAIMED_SRC) Makefile
	@n=$$(grep -cF '$(START_CLAIMED_BEGIN)' $(START_CLAIMED_SRC) || true); \
	 [ "$$n" = "1" ] \
	  || { echo "ERROR: the slice's OPENING anchor occurs $$n times (want exactly 1)"; \
	       echo "       in $(START_CLAIMED_SRC). The anchor is:"; \
	       echo "         $(START_CLAIMED_BEGIN)"; \
	       echo "       0 means SCPI_StartStreamingClaimed()'s SD arm was moved,"; \
	       echo "       renamed or reshaped, and the model in"; \
	       echo "       test_998_start_streaming_claimed_order.c has lost its subject."; \
	       echo "       More than 1 means the extraction below can no longer name ONE"; \
	       echo "       region: re-anchor it on a line that is unique and re-derive"; \
	       echo "       START_CLAIMED_SHA. Either way, read the code against the model."; \
	       exit 1; }
	@n=$$(grep -cF '$(START_CLAIMED_END)' $(START_CLAIMED_SRC) || true); \
	 [ "$$n" = "1" ] \
	  || { echo "ERROR: the slice's CLOSING anchor occurs $$n times (want exactly 1)"; \
	       echo "       in $(START_CLAIMED_SRC). The anchor is:"; \
	       echo "         $(START_CLAIMED_END)"; \
	       echo "       If the readiness poll's 500-iteration bound changed, update"; \
	       echo "       BOTH this anchor and MODEL_POLL_MAX in"; \
	       echo "       test_998_start_streaming_claimed_order.c, then re-derive"; \
	       echo "       START_CLAIMED_SHA."; \
	       exit 1; }
	@b=$$(grep -nF '$(START_CLAIMED_BEGIN)' $(START_CLAIMED_SRC) | cut -d: -f1); \
	 e=$$(grep -nF '$(START_CLAIMED_END)' $(START_CLAIMED_SRC) | cut -d: -f1); \
	 [ "$$b" -lt "$$e" ] \
	  || { echo "ERROR: the closing anchor (line $$e) is not below the opening one"; \
	       echo "       (line $$b) in $(START_CLAIMED_SRC), so the sed range below"; \
	       echo "       would run to end-of-file and the hash would report a"; \
	       echo "       misleading 'the code changed'."; \
	       echo "       This is a WELL-FORMEDNESS check on the extraction, NOT an"; \
	       echo "       assertion about the ordering -- do not read a pass here as"; \
	       echo "       the poll being in the right place. Re-read the code against"; \
	       echo "       the model."; \
	       exit 1; }
	@command -v sha256sum >/dev/null 2>&1 \
	  || { echo "ERROR: sha256sum not found -- it is what pins the modelled slice of"; \
	       echo "       SCPI_StartStreamingClaimed() for"; \
	       echo "       test_998_start_streaming_claimed_order.c. Install GNU coreutils."; \
	       echo "       (Reported separately so it is not read as a drift failure.)"; \
	       exit 1; }
	@got=$$(sed -n '/^[[:space:]]*$(START_CLAIMED_BEGIN)/,/^[[:space:]]*$(START_CLAIMED_END)/p' $(START_CLAIMED_SRC) \
	        | sha256sum | cut -d' ' -f1); \
	 [ "$$got" = "$(START_CLAIMED_SHA)" ] \
	  || { echo "ERROR: the CODE of SCPI_StartStreamingClaimed()'s SD arm has changed"; \
	       echo "       in $(START_CLAIMED_SRC)."; \
	       echo "         expected sha256 $(START_CLAIMED_SHA)"; \
	       echo "         got      sha256 $$got"; \
	       echo "       This is a tripwire, not a verdict: the change may be perfectly"; \
	       echo "       correct. Re-read the slice between the two anchors against the"; \
	       echo "       model in test_998_start_streaming_claimed_order.c -- if the"; \
	       echo "       model still describes it (refusal before the poll, clear before"; \
	       echo "       release, claim once before the arm), update START_CLAIMED_SHA;"; \
	       echo "       if it does not, fix the model."; \
	       exit 1; }
	@# ⛔⛔ #969 / PR #1020: BOTH #861 STOP PINS UNDER **ONE** CRITICAL SECTION.
	@# This is the companion the operator ruled for this row (item M = A, 2026-10-27:
	@# "A for 1020 seems right") -- a SOURCE-LEVEL host check, because a black-box
	@# SCPI test cannot reach a preemption between two adjacent instructions and
	@# would pass on both the old and the new firmware.
	@#
	@# WHAT IS BEING PROTECTED. SCPI_StartStreaming pins the stop generation and the
	@# stops-active count, and the arm later re-reads them to decide whether a stop
	@# was in flight. Each load is individually atomic (aligned 32-bit on PIC32MZ),
	@# so the section is NOT there to make a load atomic -- it is there to make the
	@# PAIR describe ONE INSTANT. As two separate loads, a stop that bumped the
	@# generation before the first load and finished between the two made BOTH
	@# signals miss it, and the arm published IsEnabled over a running stop.
	@#
	@# ⭐ WHY THIS IS ONE SEQUENCE CHECK AND NOT THREE GREPS. The property is an
	@# ORDER, so it is pinned as an order: the four markers must appear as the
	@# CONSECUTIVE token run `ENTER GEN ACTIVE EXIT`. That single assertion refuses
	@# all three ways the fix can be lost, which three presence greps would not:
	@#   - REVERTED to bare loads   -> no ENTER/EXIT at all, run absent.
	@#   - ONE READ MOVED OUT       -> `GEN ENTER ACTIVE EXIT`, not consecutive.
	@#   - SPLIT INTO TWO SECTIONS  -> `ENTER GEN EXIT ENTER ACTIVE EXIT`. Both
	@#     reads are still inside a critical section, so a per-read "is it guarded"
	@#     check PASSES while the pair no longer describes one instant. This is the
	@#     mutant a naive guard misses, and it is the whole point of the ordering.
	@#
	@# Comment-STRIPPED via $(CC) -fpreprocessed -E (which strips comments without
	@# expanding includes), because the paragraphs above this fix in the source name
	@# every one of these four tokens -- a raw grep would be satisfied by the prose
	@# that explains the fix. MEASURED on the fixed source: 0 comment lines survive
	@# inside the extracted body. Token-based rather than line-anchored, so it is
	@# indifferent to CRLF. ⛔ r3 CORRECTION: an earlier revision of this guard
	@# used awk, and awk evaluates its rules ONCE PER LINE in RULE order -- so it
	@# collapsed within-line order and dropped duplicates. A ONE-LINE split
	@# emitted 'ENTER GEN ACTIVE EXIT' and PASSED: the exact torn snapshot this
	@# guard exists to block. MEASURED both ways on that line. `grep -o` emits
	@# every match left-to-right with repeats kept, so the stream is true source
	@# order, and the comparison is EXACT equality rather than a substring --
	@# which also refuses a stray ENTER/EXIT pair anywhere in the body.
	@# ⭐ THE LESSON, because it is general: a mutant set whose LAYOUT matches the
	@# matcher's UNIT cannot test the matcher. Every original mutant here was
	@# multi-line, so none of them probed per-line granularity. The one-line
	@# arms added to pin969_mutate.sh exist for exactly that.
	@$(CC) -fpreprocessed -E $(START_CLAIMED_SRC) 2>/dev/null \
	   | awk '/static scpi_result_t SCPI_StartStreaming\(scpi_t \* context\)/{f=1} \
	          f{print} f&&/^\}/{exit}' > /tmp/.sd969_fn.$$$$; \
	 test -s /tmp/.sd969_fn.$$$$ \
	  || { echo "ERROR: could not extract SCPI_StartStreaming's body from"; \
	       echo "       $(START_CLAIMED_SRC) (#969). The awk anchor is its"; \
	       echo "       signature; if that changed this check measures NOTHING,"; \
	       echo "       which is the one way an ordering pin passes while blind."; \
	       rm -f /tmp/.sd969_fn.$$$$; exit 1; }; \
	 stream=`grep -oE 'taskENTER_CRITICAL|taskEXIT_CRITICAL|gStreamStopGen|gStreamStopsActive' \
	           /tmp/.sd969_fn.$$$$ \
	         | sed -e 's/^taskENTER_CRITICAL$$/ENTER/' -e 's/^taskEXIT_CRITICAL$$/EXIT/' \
	               -e 's/^gStreamStopGen$$/GEN/'       -e 's/^gStreamStopsActive$$/ACTIVE/' \
	         | tr '\n' ' ' | sed 's/ *$$//'`; \
	 rm -f /tmp/.sd969_fn.$$$$; \
	 test "$$stream" = "ENTER GEN ACTIVE EXIT" \
	  || { echo "ERROR: #861's two stop pins are no longer taken under ONE critical"; \
	       echo "       section in SCPI_StartStreaming (#969, PR #1020)."; \
	       echo "         marker stream: $$stream"; \
	       echo "         required     : ENTER GEN ACTIVE EXIT  (exactly)"; \
	       echo "       Each load is atomic by itself; the section exists so the"; \
	       echo "       PAIR describes one instant. Without it a stop that bumps"; \
	       echo "       the generation before the first load and completes between"; \
	       echo "       the two is invisible to BOTH signals, and the arm publishes"; \
	       echo "       IsEnabled over a stop that was still running -- silently,"; \
	       echo "       which is the shape #861 exists to eliminate."; \
	       echo "       Two sections are NOT one: a stream reading"; \
	       echo "       'ENTER GEN EXIT ENTER ACTIVE EXIT' has each read guarded"; \
	       echo "       and the pair still torn."; \
	       echo "       The match is EXACT, so an extra critical section anywhere"; \
	       echo "       in this function also fails. If one is added on purpose,"; \
	       echo "       re-scope this stream to the run containing GEN rather than"; \
	       echo "       widening the expected string."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(START_BIN) test_998_start_streaming_claimed_order.c

$(SDLOG1029_GEN): gen_1029_log_budget.py $(SD_MGR_SRC) $(SD_MGR_HDR) $(FW_UTIL)/Logger.c $(FW_UTIL)/Logger.h $(RECIPES)
	$(PYTHON) gen_1029_log_budget.py --out $(SDLOG1029_GEN)

$(SDLOG1029_BIN): test_1029_sd_card_manager_log_budget.c test_framework.h $(SDLOG1029_GEN) $(RECIPES)
	$(CC) $(CFLAGS) -o $(SDLOG1029_BIN) test_1029_sd_card_manager_log_budget.c

# #1141 (fix/909-bootloader-lower-panel-erase): APP_ProgramHexRecord's
# per-chunk address bounds test in the bootloader's nvm.c. The FIRST
# bootloader coverage in this suite -- everything above tests firmware/src.
#
# nvm.c is not host-compilable: it #includes "peripheral/nvm/plib_nvm.h",
# "system/devcon/sys_devcon.h", "peripheral/int/plib_int.h" and <sys/kmem.h>,
# none of which exist outside the MPLAB X / XC32 install (confirmed
# empirically -- `gcc -c` on it fails immediately on the first missing
# header). So, like SCPIInterface.c and SCPIStorageSD.c above, this test
# re-implements the address-classification SHAPE as a pure function and the
# guards below pin that nvm.c's real branch structure still matches it.
#
# UNLIKE those, the two boundary CONSTANTS are not copied: system_config.h
# (in the same directory) has no #includes at all and is hardware-free, so
# test_1141_hex_record_upper_panel_error.c #includes it -- and nvm.h --
# directly for the real APP_FLASH_BASE_ADDRESS / APP_FLASH_END_ADDRESS /
# APP_FLASH_PFM_END_ADDRESS and the real HEX_RECORD_STATUS enum. Nothing
# firmware-numeric is a copy here.
#
# #909 narrowed APP_FLASH_END_ADDRESS to the lower flash panel so an in-app
# update stops erasing (and so destroying) the NVM settings pages, but left
# APP_ProgramHexRecord's existing bounds test as the ONLY thing standing
# between a record and an unerased write: an address in the upper panel
# (still application code space, 0x9D100000-0x9D1FFFFF) took the exact same
# "out of boundaries, skip it" path as a genuine boot-area/config-word
# address, and PROGRAM_FLASH still ACKed the record. The adversarial audit on
# PR #1141 confirmed this independently from two directions
# (issuecomment-5736996706). The fix adds a THIRD branch, between the write
# and the original skip, so an address still inside the application's 2 MB
# PFM span but above the erased window fails the record
# (HEX_REC_PGM_ERROR) instead of being silently dropped -- while an address
# genuinely outside that span (boot flash / config words) keeps the original
# skip-and-succeed path (#764's contract) untouched.
HEXWIN_BIN := run_1141_tests
BTL_SYSCFG_DIR := ../../bootloader/firmware/src/system_config/usbdevice_pic32mz_ef_sk
BTL_NVM_SRC := $(BTL_SYSCFG_DIR)/framework/bootloader/src/nvm.c
BTL_NVM_H := $(BTL_SYSCFG_DIR)/framework/bootloader/src/nvm.h
BTL_SYSCFG_H := $(BTL_SYSCFG_DIR)/system_config.h

$(HEXWIN_BIN): test_1141_hex_record_upper_panel_error.c test_framework.h \
               $(BTL_NVM_H) $(BTL_SYSCFG_H) $(BTL_NVM_SRC) $(RECIPES)
	@grep -qE '^#define[[:space:]]+APP_FLASH_PFM_END_ADDRESS[[:space:]]+\(APP_FLASH_END_ADDRESS \+ APP_FLASH_UPPER_PANEL_SIZE\)[[:space:]]*$$' $(BTL_SYSCFG_H) \
	  || { echo "ERROR: APP_FLASH_PFM_END_ADDRESS is missing or no longer exactly"; \
	       echo "       '(APP_FLASH_END_ADDRESS + APP_FLASH_UPPER_PANEL_SIZE)' in $(BTL_SYSCFG_H)."; \
	       echo "       This is #1141's fix for #909's silent-drop hazard: without this"; \
	       echo "       constant, nvm.c cannot tell an out-of-panel APPLICATION record from a"; \
	       echo "       genuine boot-area/config-word one, and both were silently dropped while"; \
	       echo "       PROGRAM_FLASH still ACKed. Re-derive"; \
	       echo "       test_1141_hex_record_upper_panel_error.c against whatever replaced it."; \
	       exit 1; }
	@grep -qF 'else if((ProgAddress > (void *)APP_FLASH_END_ADDRESS) && (ProgAddress <= (void *)APP_FLASH_PFM_END_ADDRESS))' $(BTL_NVM_SRC) \
	  || { echo "ERROR: $(BTL_NVM_SRC) no longer tests an out-of-panel application address"; \
	       echo "       against APP_FLASH_PFM_END_ADDRESS before falling through to the"; \
	       echo "       boot-area/config-word skip. This is #1141's fix; without this exact"; \
	       echo "       branch a hand-built hex whose application code exceeds the lower panel"; \
	       echo "       is silently dropped and PROGRAM_FLASH still ACKs it."; \
	       exit 1; }
	@awk '/else if\(\(ProgAddress > \(void \*\)APP_FLASH_END_ADDRESS\)/,/^[[:space:]]*\}/' $(BTL_NVM_SRC) \
	     | grep -qF 'return HEX_REC_PGM_ERROR;' \
	  || { echo "ERROR: #1141's new branch in $(BTL_NVM_SRC) no longer returns"; \
	       echo "       HEX_REC_PGM_ERROR -- the whole point is that PROGRAM_FLASH must fail"; \
	       echo "       the record (no ACK), not silently drop it."; \
	       exit 1; }
	@n=$$(grep -cF 'Out of boundaries' $(BTL_NVM_SRC)); \
	 [ "$$n" = "1" ] \
	  || { echo "ERROR: expected exactly 1 occurrence of 'Out of boundaries' in"; \
	       echo "       $(BTL_NVM_SRC), found $$n. #1141 must leave the ORIGINAL"; \
	       echo "       boot-area/config-word skip branch's behaviour completely unchanged"; \
	       echo "       (#764's contract) -- if it moved, was duplicated, or was removed,"; \
	       echo "       re-verify by hand that a standalone hex's config words are still"; \
	       echo "       silently dropped, not this test."; \
	       exit 1; }
	$(CC) $(CFLAGS) -I$(BTL_SYSCFG_DIR) -I$(BTL_SYSCFG_DIR)/framework/bootloader/src \
	      -o $(HEXWIN_BIN) test_1141_hex_record_upper_panel_error.c

# #1198: a PROGRAM_FLASH frame APP_ProgramHexRecord rejected (and any unknown
# command) left Bootloader_ProcessBuffer's state at PROCESS_COMMAND, so
# Bootloader_Tasks replayed the frame on every pass -- re-programming its
# earlier records with no erase, and never reading the host's retry -- until a
# USB reset. The fix drops the frame (GET_COMMAND, no ACK).
#
# Unlike $(HEXWIN_BIN), this compiles and RUNS the REAL datastream.c: its
# vendored Harmony headers are host-compilable except two, which
# stubs/btl_1198/ replaces (it goes first on the include path). Same technique
# as $(SDWRITE_BIN): the vendored code is its own TU built with warnings off
# (test_1198_datastream_uut.c, which also holds the stubs and the mirrors of
# Bootloader_Tasks' transitions -- bootloader.c itself is not host-compilable).
#
# Two guards, both build errors:
#  1. The replay the test models exists only because bootloader.c's
#     PROCESS_COMMAND case is a bare call that sets no state of its own. If
#     that case ever changes, t1198_DispatchPasses is modelling a dispatcher
#     that no longer exists -- re-derive it before touching this pin.
#  2. A MUTANT: the same test built against a copy of datastream.c with
#     #1198's two `handle->currentState = BOOTLOADER_GET_COMMAND;` lines
#     deleted (exactly the pre-fix behaviour) must FAIL. So every build shows
#     the test can still fail, not just the one run by hand when it was written.
#     The copy must differ by exactly those two lines; if a refactor renames or
#     moves them, the build says so rather than silently testing an unmutated
#     copy.
BTL1198_BIN := run_1198_tests
BTL1198_UUT_OBJ := run_1198_datastream_uut.o
BTL1198_MUT_DIR := run_1198_mutant
BTL1198_MUT_BIN := run_1198_mutant_tests
BTL1198_MUT_OBJ := run_1198_mutant_uut.o
BTL_SRC_DIR := $(BTL_SYSCFG_DIR)/framework/bootloader/src
BTL_DATASTREAM_SRC := $(BTL_SRC_DIR)/datastream/datastream.c
BTL_BOOTLOADER_SRC := $(BTL_SRC_DIR)/bootloader.c
BTL1198_INCLUDES := -Istubs/btl_1198 -I$(BTL_SYSCFG_DIR) -I$(BTL_SYSCFG_DIR)/framework -I$(BTL_SRC_DIR)
BTL1198_STUBS := stubs/btl_1198/sys/kmem.h stubs/btl_1198/system/reset/sys_reset.h

$(BTL1198_BIN): test_1198_bootloader_drop_rejected_frame.c test_1198_datastream_uut.c test_1198_uut.h \
                test_framework.h $(BTL1198_STUBS) $(BTL_DATASTREAM_SRC) $(BTL_BOOTLOADER_SRC) \
                $(BTL_SRC_DIR)/bootloader.h $(BTL_SRC_DIR)/datastream.h $(BTL_NVM_H) $(BTL_SYSCFG_H) $(RECIPES)
	@n=`grep -c 'case BOOTLOADER_PROCESS_COMMAND:' $(BTL_BOOTLOADER_SRC)`; \
	 blk=`awk '/case BOOTLOADER_PROCESS_COMMAND:/ { p = 1 } p { print } p && /break;/ { exit }' $(BTL_BOOTLOADER_SRC)`; \
	 test "$$n" = "1" \
	  && echo "$$blk" | grep -qF 'Bootloader_ProcessBuffer(&bootloaderData);' \
	  && ! echo "$$blk" | grep -q 'currentState' \
	  || { echo "ERROR: $(BTL_BOOTLOADER_SRC)'s PROCESS_COMMAND case is no longer exactly"; \
	       echo "       one Bootloader_ProcessBuffer(&bootloaderData) call with no state change"; \
	       echo "       (cases found: $$n). test_1198's t1198_DispatchPasses mirrors that case;"; \
	       echo "       re-derive it against the new dispatcher before changing this pin."; \
	       exit 1; }
	@rm -rf $(BTL1198_MUT_DIR) && mkdir -p $(BTL1198_MUT_DIR)/datastream
	@sed '/^[[:space:]]*handle->currentState = BOOTLOADER_GET_COMMAND;/d' $(BTL_DATASTREAM_SRC) \
	     > $(BTL1198_MUT_DIR)/datastream/datastream.c
	@d=`diff $(BTL_DATASTREAM_SRC) $(BTL1198_MUT_DIR)/datastream/datastream.c | grep -c '^<'`; \
	 test "$$d" = "2" \
	  || { echo "ERROR: the #1198 mutant should delete exactly the two"; \
	       echo "       'handle->currentState = BOOTLOADER_GET_COMMAND;' lines from"; \
	       echo "       $(BTL_DATASTREAM_SRC), and deleted $$d. 0 means the fix is"; \
	       echo "       gone (the replay is back) or was restructured: re-derive the mutant"; \
	       echo "       (it must reproduce the pre-#1198 replay) before changing this."; \
	       exit 1; }
	@# The mutant dir goes first, so test_1198_datastream_uut.c's
	@# #include "datastream/datastream.c" resolves to the copy; the extra
	@# -I.../datastream lets the copy's own "../datastream.h" reach the real one.
	$(CC) -std=c11 -w -O0 -g -I$(BTL1198_MUT_DIR) $(BTL1198_INCLUDES) -I$(BTL_SRC_DIR)/datastream \
	      -c test_1198_datastream_uut.c -o $(BTL1198_MUT_OBJ)
	$(CC) $(CFLAGS) -o $(BTL1198_MUT_BIN) test_1198_bootloader_drop_rejected_frame.c $(BTL1198_MUT_OBJ)
	@if ./$(BTL1198_MUT_BIN) >/dev/null; then \
	   echo "ERROR: test_1198 PASSED against the pre-#1198 mutant of $(BTL_DATASTREAM_SRC)."; \
	   echo "       A test that cannot fail on the defect it guards guards nothing."; \
	   exit 1; \
	 fi
	$(CC) -std=c11 -w -O0 -g $(BTL1198_INCLUDES) -c test_1198_datastream_uut.c -o $(BTL1198_UUT_OBJ)
	$(CC) $(CFLAGS) -o $(BTL1198_BIN) test_1198_bootloader_drop_rejected_frame.c $(BTL1198_UUT_OBJ)

# Bootloader: the application's reset quad-word (APP_RESET_ADDRESS, 16 bytes)
# is programmed LAST -- captured during the load and programmed as one
# quad-word operation, read back, on the END_OF_FILE record (or on JMP_TO_APP
# for a host that never sent one). app.c boots the application unless that
# word reads 0xFFFFFFFF, so an update cut off part-way now leaves the board in
# the bootloader instead of jumping into a partial image.
#
# Unlike #1141 (a model), this compiles the REAL nvm.c: stubs/btl_rvl/ replaces
# the PLIB/XC32 headers with ones that drive a fake flash array (see its
# README). btl_rvl_mutants.sh then rebuilds against seven one-line mutants of
# nvm.c and one of datastream.c (the JMP_TO_APP flush, which test_1198
# asserts) and fails the build if any of them survives.
BTLRVL_BIN := run_btl_rvl_tests
BTLRVL_UUT_OBJ := run_btl_rvl_nvm_uut.o
BTLRVL_INCLUDES := -Istubs/btl_rvl -I$(BTL_SYSCFG_DIR) -I$(BTL_SRC_DIR)
BTLRVL_STUBS := stubs/btl_rvl/sys/kmem.h stubs/btl_rvl/peripheral/nvm/plib_nvm.h \
                stubs/btl_rvl/peripheral/int/plib_int.h stubs/btl_rvl/system/devcon/sys_devcon.h

$(BTLRVL_BIN): test_btl_reset_vector_last.c test_btl_rvl_nvm_uut.c test_btl_rvl_uut.h \
               btl_rvl_mutants.sh test_framework.h $(BTLRVL_STUBS) $(BTL_NVM_SRC) $(BTL_NVM_H) \
               $(BTL_SYSCFG_H) $(BTL_DATASTREAM_SRC) test_1198_bootloader_drop_rejected_frame.c \
               test_1198_datastream_uut.c test_1198_uut.h $(BTL1198_STUBS) $(RECIPES)
	bash btl_rvl_mutants.sh $(CC) $(BTL_SRC_DIR) $(BTL_SYSCFG_DIR)
	$(CC) -std=c11 -w -O0 -g $(BTLRVL_INCLUDES) -c test_btl_rvl_nvm_uut.c -o $(BTLRVL_UUT_OBJ)
	$(CC) $(CFLAGS) -o $(BTLRVL_BIN) test_btl_reset_vector_last.c $(BTLRVL_UUT_OBJ)

# Every suite, and every one of the binaries named in `run` below. Additive
# collisions in this block as a LINEAGE rather than an ordinal -- main replaced the
# ordinal deliberately, because each branch numbered its own collisions, the ordinals
# disagreed (#971 said EIGHTH, main said NINTH), and three stale copies of this
# banner with three different counts had accumulated:
#   fw#961 vs fw#983; fw#913 vs fw#1004/fw#1000/fw#980/fw#985; fw#999 vs
#   fw#985/fw#1057; fw#971's ARM_BIN vs each of those as it landed; fw#971 vs
#   fw#947 (SYSINFO_BIN); fw#1039 vs fw#1108 (the first where one side APPENDS while
#   the other RETIRES from the same line); and now fw#1039 vs fw#958 (fw#1027,
#   merged 4ecb59e64), which brought $(ARM_BIN) and $(NAME_BIN).
# Resolved the same way every time: keep each side's target rule INTACT and union
# only `run` and `clean`. Dropping a rule loses a suite silently; duplicating one
# silently shadows the other.
# PR #1152 (the #1148 follow-up): CONF:ADC:USECal must not hand the STORED
# settings type to daqifi_settings_SaveToNvm.
#
# DaqifiSettings is { checksum[16], type, settings } and both integrity
# checks cover `.settings` only, so `type` is whatever bytes are physically
# at the flash address. #1148 reordered ADCUseCalSetClaimed() to install the
# new calibration coefficients BEFORE persisting the selector; a corrupted
# stored type then makes the persist fail after the install, which is the
# silent-wrong-data shape test_1152_usecal_type_trust.c reproduces.
#
# Same technique and same reason as $(SCAN1112_BIN) and $(SUSPENDREASON_BIN):
# neither SCPIADC.c nor daqifi_settings.c is host-includable (Harmony's
# configuration.h/definitions.h, the WINC driver headers, the board graph),
# so the load/install/save shape is re-implemented against an in-memory NVM
# and the pre-/post-fix shapes compared on identical fixtures.
#
# The CHECKSUM is not re-implemented. $(FW_UTIL)/CRC32.c includes only its
# own header (stdint.h + stddef.h), so this target compiles and links the
# REAL one -- which is what makes "the record validates and the type is still
# wrong" a demonstration rather than an assumption. It needs no stub on the
# include path at all, so this is -I$(FW_UTIL) and not $(INCLUDES).
#
# Three guard blocks, because the model rests on three claims it cannot check
# for itself:
#
#   A. THE FIX IS STILL THERE, AND STILL IN ORDER. One normalization of
#      tmpTopLevelSettings.type, sitting between the LoadFromNvm that produced
#      the struct and the SaveToNvm that consumes it. The ordering is checked
#      by line number rather than by presence alone: a normalization that
#      drifted BELOW the install would still satisfy a bare grep while
#      reopening the window the test models, and one below the save would do
#      nothing at all.
#   B. THE PREMISE IS STILL TRUE. Both of daqifi_settings.c's validators
#      (CRC32 and the legacy MD5 fallback) still span `.settings` rather than
#      the whole struct; LoadFromNvm still copies the WHOLE record out, which
#      is what carries `type` to the caller; and SaveToNvm still dispatches on
#      settings->type with a `default: return false` that precedes any flash
#      I/O. If any of those changed, this file's entire premise would be gone
#      and the build must say so rather than pass a stale model green.
#   C. THE ENUM IS STILL WHAT THE MODEL ASSUMES. The test hardcodes 0..3 for
#      the four types and sweeps "out of enum" against that bound, so the
#      guard pins the four enumerators, their order, and that none of them
#      carries an explicit value.
#
# Two more guards were added later, after this recipe's own coverage proved
# incomplete, and are not part of the "three claims" above -- they pin
# ADCUseCalSetClaimed()'s round 9+ recovery shape instead of the original
# type-trust premise: round 9 added a per-message LOG_E byte-budget check
# (below, near the end of this recipe), and round 10 added a check that
# daqifi_settings_TopLevelMatchesCommitted's own body still compares calVals
# alone (also below) -- the model and the ordering guard above only ever
# pinned that function's CALL SITE by presence and position, never its body.
#
# Comment lines are stripped before any search in A and B, because the
# firmware's own comments at both sites name these identifiers on purpose --
# #1152's rationale block mentions daqifi_settings_SaveToNvm and
# tmpTopLevelSettings.type in prose directly above the code that does them. A
# comment restyled so its lines do not begin with `*` or `/` therefore fails
# these guards, loudly, which is the right outcome for a guard whose job is to
# notice edits to these functions. CRs are stripped too: every firmware source
# in this repo is CRLF and this Makefile is not.
USECALTYPE_BIN      := run_1152_tests
DAQIFI_SETTINGS_SRC := $(FW_SVC)/daqifi_settings.c
DAQIFI_SETTINGS_H   := $(FW_SVC)/daqifi_settings.h
CRC32_SRC           := $(FW_UTIL)/CRC32.c
CRC32_H             := $(FW_UTIL)/CRC32.h

$(USECALTYPE_BIN): test_1152_usecal_type_trust.c test_framework.h \
                   $(SCPIADC_SRC) $(DAQIFI_SETTINGS_SRC) $(DAQIFI_SETTINGS_H) \
                   $(CRC32_SRC) $(CRC32_H) $(RECIPES)
	@body=`sed -n '/^static scpi_result_t ADCUseCalSetClaimed(scpi_t \* context) {/,/^}/p' $(SCPIADC_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$body" \
	   || { echo "ERROR: ADCUseCalSetClaimed() was not found in $(SCPIADC_SRC),"; \
	        echo "       or no longer opens at column 0 -- the guards below can see"; \
	        echo "       nothing, and a guard that examines nothing must fail."; \
	        exit 1; }; \
	 nnorm=`printf '%s\n' "$$body" | grep -o 'tmpTopLevelSettings\.type = DaqifiSettings_TopLevelSettings;' | wc -l | tr -d ' '`; \
	 test "$$nnorm" -eq 1 \
	   || { echo "ERROR: ADCUseCalSetClaimed() in $(SCPIADC_SRC) no longer normalizes"; \
	        echo "       the loaded settings type exactly once (found $$nnorm, want 1)."; \
	        echo "       That one line IS #1152: without it the struct handed to"; \
	        echo "       daqifi_settings_SaveToNvm carries whatever type byte NVM held,"; \
	        echo "       which the payload checksum does not cover -- and the save then"; \
	        echo "       fails, or writes another bank, AFTER the new coefficients are"; \
	        echo "       already live. test_1152_usecal_type_trust.c models the"; \
	        echo "       normalized shape, so it would pass regardless."; \
	        exit 1; }; \
	 l=`printf '%s\n' "$$body" | grep -n 'daqifi_settings_LoadFromNvm(DaqifiSettings_TopLevelSettings,' | cut -d: -f1`; \
	 n=`printf '%s\n' "$$body" | grep -n 'tmpTopLevelSettings\.type = DaqifiSettings_TopLevelSettings;' | cut -d: -f1`; \
	 v=`printf '%s\n' "$$body" | grep -n 'daqifi_settings_ValidateADCCalBank(calType)' | cut -d: -f1`; \
	 ni=`printf '%s\n' "$$body" | grep -c 'daqifi_settings_LoadADCCalSettings(calType, pRuntimeAInChannels)'`; \
	 i=`printf '%s\n' "$$body" | grep -n 'daqifi_settings_LoadADCCalSettings(calType, pRuntimeAInChannels)' | cut -d: -f1`; \
	 s=`printf '%s\n' "$$body" | grep -n 'daqifi_settings_SaveToNvm(&tmpTopLevelSettings)' | cut -d: -f1`; \
	 r=`printf '%s\n' "$$body" | grep -n 'daqifi_settings_TopLevelMatchesCommitted(&tmpTopLevelSettings)' | cut -d: -f1`; \
	 cr=`printf '%s\n' "$$body" | grep -n 'bool committedReadable = daqifi_settings_LoadFromNvm(' | cut -d: -f1`; \
	 cb=`printf '%s\n' "$$body" | grep -n 'LOG_E("CONF:ADC:USECal %d: continuing - committed rec matches "' | cut -d: -f1`; \
	 nrc=`printf '%s\n' "$$body" | grep -c 'pRunTimeStreamConfig->RawOutputMode = false;'`; \
	 rc=`printf '%s\n' "$$body" | grep -n 'pRunTimeStreamConfig->RawOutputMode = false;' | head -1 | cut -d: -f1`; \
	 test -n "$$l" && test -n "$$n" && test -n "$$v" && test -n "$$r" \
	   && test -n "$$cr" && test -n "$$cb" && test -n "$$i" && test -n "$$s" && test -n "$$rc" \
	   && test "$$ni" -eq 1 && test "$$nrc" -eq 1 \
	   && test "$$rc" -lt "$$l" \
	   && test "$$l" -lt "$$n" && test "$$n" -lt "$$v" \
	   && test "$$v" -lt "$$s" && test "$$s" -lt "$$r" \
	   && test "$$r" -lt "$$cr" && test "$$cr" -lt "$$cb" && test "$$cb" -lt "$$i" \
	   || { echo "ERROR: ADCUseCalSetClaimed() in $(SCPIADC_SRC) no longer runs"; \
	        echo "       RAW-MODE-CLEAR -> load -> normalize -> validate -> save ->"; \
	        echo "       VERIFY-COMMITTED -> re-read-committed -> CONTINUING-fallthrough ->"; \
	        echo "       final-install, in that order"; \
	        echo "       (rawClear='$$rc' nRawClear=$$nrc load='$$l' normalize='$$n'"; \
	        echo "        validate='$$v' save='$$s' verify='$$r' reread='$$cr'"; \
	        echo "        continuing='$$cb' finalInstall='$$i' nInstall=$$ni)."; \
	        echo "       Each adjacency carries a defect if it inverts:"; \
	        echo "         the raw-mode clear anywhere but FIRST (before the load) is"; \
	        echo "           #1152 round 8's regression -- ruling 9=A requires USECal"; \
	        echo "           0/1 to leave raw mode UNCONDITIONALLY, independent of"; \
	        echo "           whether the bank load below succeeds; a clear that drifted"; \
	        echo "           back to the end of the function (the pre-round-8 shape) or"; \
	        echo "           that got duplicated (nRawClear != 1) reopens the hardware"; \
	        echo "           repro: USECal 2 -> USECal 0/1 against a blank bank -> -200,"; \
	        echo "           still raw, forever, on a board with no populated cal bank;"; \
	        echo "         normalize below the save does nothing -- SaveToNvm would see"; \
	        echo "           the type NVM held, not the one we asked for;"; \
	        echo "         install ABOVE the save is the audited #1152 r1 defect -- the"; \
	        echo "           coefficients go live and then the persist fails, leaving"; \
	        echo "           USECal? reporting a selector that disagrees with what"; \
	        echo "           acquisition is using, with NO indication (a write-protected"; \
	        echo "           page leaves the old record VALID, and any later"; \
	        echo "           CONF:VOLT:SAVE erases the invalid-record indication);"; \
	        echo "         a MISSING or misplaced verify-committed step re-opens the"; \
	        echo "           r2 finding: SaveToNvm reports failure over a write that"; \
	        echo "           LANDED (its success test is a readback comparison against"; \
	        echo "           the shared staging buffer), so giving up there leaves the"; \
	        echo "           NEW selector stored and the OLD coefficients live;"; \
	        echo "         validate below the save re-opens #1148 -- a selector would"; \
	        echo "           persist for a bank that cannot be loaded;"; \
	        echo "         a MISSING re-read of the committed record (reread not strictly"; \
	        echo "           between verify and continuing), or a second occurrence of"; \
	        echo "           the install call (nInstall != 1), reopens round 8's own"; \
	        echo "           regression: round 8 installed the validated bank on EVERY"; \
	        echo "           TopLevelMatchesCommitted mismatch, on the false premise that"; \
	        echo "           the erase already ran either way -- it had not, on a"; \
	        echo "           write-protected page the OLD valid record survives, and"; \
	        echo "           round 8's install then overwrote live coefficients that"; \
	        echo "           already agreed with that surviving OLD selector. Round 9"; \
	        echo "           reads the committed record again and installs ONLY when it"; \
	        echo "           is reached via 'continuing' (the fallthrough for a record"; \
	        echo "           that DOES carry the intended selector) -- an install line"; \
	        echo "           that drifted back inside the mismatch branch (before"; \
	        echo "           'continuing') satisfies nInstall==1 but fails the"; \
	        echo "           cb < finalInstall ordering below, which is why that ordering"; \
	        echo "           is checked and not just presence;"; \
	        echo "         a missing or misordered final-install (final install not"; \
	        echo "           strictly after verify, re-read and continuing) reopens"; \
	        echo "           round 7's finding on the TopLevelMatchesCommitted mismatch"; \
	        echo "           branch -- returning without installing on a MATCHING"; \
	        echo "           (landed) record leaves the PREVIOUS bank live while the"; \
	        echo "           NEW selector is already committed, so USECal? reports the"; \
	        echo "           new selection while acquisition still applies the old slope."; \
	        echo "       All of these still satisfy the presence check above, which is"; \
	        echo "       why this one is positional."; \
	        echo "       If the body was legitimately restructured, re-read it against"; \
	        echo "       the model in test_1152_usecal_type_trust.c."; \
	        exit 1; }
	@grep -qF 'uint32_t crc = CRC32_Compute(&(tmpSettings.settings), dataSize);' $(DAQIFI_SETTINGS_SRC) \
	  || { echo "ERROR: daqifi_settings_LoadFromNvm's CRC32 in $(DAQIFI_SETTINGS_SRC)"; \
	       echo "       no longer spans '.settings' exactly. If the checksum now covers"; \
	       echo "       the WHOLE DaqifiSettings struct, a corrupted 'type' can no"; \
	       echo "       longer reach the caller and test_1152_usecal_type_trust.c's"; \
	       echo "       premise is gone -- retire or rewrite it rather than relaxing"; \
	       echo "       this guard."; \
	       exit 1; }
	@grep -qF 'uint32_t crc = CRC32_Compute(&(settings->settings), dataSize);' $(DAQIFI_SETTINGS_SRC) \
	  || { echo "ERROR: daqifi_settings_SaveToNvm's CRC32 in $(DAQIFI_SETTINGS_SRC)"; \
	       echo "       no longer spans '.settings' exactly -- see the message above."; \
	       exit 1; }
	@grep -qF 'MD5_Compute(&(tmpSettings.settings), dataSize, hash);' $(DAQIFI_SETTINGS_SRC) \
	  || { echo "ERROR: the legacy MD5 fallback in $(DAQIFI_SETTINGS_SRC) no longer"; \
	       echo "       spans '.settings' exactly. It is the SECOND validator on the"; \
	       echo "       load path, so it has to exclude 'type' for the same reason the"; \
	       echo "       CRC32 does; test_1152_usecal_type_trust.c models one span for"; \
	       echo "       both (its FIDELITY 2) and that would no longer be true."; \
	       exit 1; }
	@grep -qF 'memcpy(settings, &tmpSettings, sizeof (DaqifiSettings));' $(DAQIFI_SETTINGS_SRC) \
	  || { echo "ERROR: daqifi_settings_LoadFromNvm in $(DAQIFI_SETTINGS_SRC) no longer"; \
	       echo "       copies the WHOLE record out on a valid checksum. That copy is"; \
	       echo "       what carries the unchecked 'type' field to the caller -- it is"; \
	       echo "       the defect's carrier, and the model assumes it."; \
	       exit 1; }
	@sbody=`sed -n '/^bool daqifi_settings_SaveToNvm(DaqifiSettings\* settings) {/,/^}/p' $(DAQIFI_SETTINGS_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$sbody" \
	   || { echo "ERROR: daqifi_settings_SaveToNvm() was not found in"; \
	        echo "       $(DAQIFI_SETTINGS_SRC), or no longer opens at column 0 --"; \
	        echo "       the guard below can see nothing, so it must fail."; \
	        exit 1; }; \
	 printf '%s\n' "$$sbody" | grep -qF 'switch (settings->type) {' \
	   || { echo "ERROR: daqifi_settings_SaveToNvm() in $(DAQIFI_SETTINGS_SRC) no"; \
	        echo "       longer dispatches on settings->type. That dispatch is what"; \
	        echo "       makes an unchecked type field reach flash addressing at all,"; \
	        echo "       and the whole model is built on it."; \
	        exit 1; }; \
	 d=`printf '%s\n' "$$sbody" | grep -n '^[[:space:]]*default:' | head -1 | cut -d: -f1`; \
	 c=`printf '%s\n' "$$sbody" | grep -n 'daqifi_settings_ClearNvm(settings->type)' | cut -d: -f1`; \
	 nxt=`printf '%s\n' "$$sbody" | sed -n "$$((d+1))p" | tr -d '[:space:]'`; \
	 test -n "$$d" && test -n "$$c" && test "$$d" -lt "$$c" \
	   && test "$$nxt" = "returnfalse;" \
	   || { echo "ERROR: daqifi_settings_SaveToNvm() in $(DAQIFI_SETTINGS_SRC) no"; \
	        echo "       longer rejects an unknown type with 'return false' BEFORE the"; \
	        echo "       first daqifi_settings_ClearNvm() call"; \
	        echo "       (default:='$$d' next-line='$$nxt' ClearNvm='$$c')."; \
	        echo "       test_1152_usecal_type_trust.c asserts that this failure erases"; \
	        echo "       and writes NOTHING -- that is what distinguishes it from the"; \
	        echo "       flash-I/O residual #1148 documents and accepts. If the"; \
	        echo "       rejection moved below the erase, that distinction is gone and"; \
	        echo "       the model, not this guard, is what needs fixing."; \
	        exit 1; }
	@ebody=`sed -n '/typedef enum eDaqifiSettingsType {/,/} DaqifiSettingsType;/p' $(DAQIFI_SETTINGS_H) | tr -d '\r'`; \
	 test -n "$$ebody" \
	   || { echo "ERROR: the eDaqifiSettingsType enum was not found in"; \
	        echo "       $(DAQIFI_SETTINGS_H) -- the guard below can see nothing."; \
	        exit 1; }; \
	 got=`printf '%s\n' "$$ebody" | grep -o 'DaqifiSettings_[A-Za-z]*' | tr '\n' ','`; \
	 want='DaqifiSettings_TopLevelSettings,DaqifiSettings_Wifi,DaqifiSettings_FactAInCalParams,DaqifiSettings_UserAInCalParams,'; \
	 neq=`printf '%s\n' "$$ebody" | grep -c '=' || true`; \
	 test "$$got" = "$$want" && test "$$neq" -eq 0 \
	   || { echo "ERROR: eDaqifiSettingsType in $(DAQIFI_SETTINGS_H) is no longer the"; \
	        echo "       four implicitly-numbered enumerators the model assumes."; \
	        echo "         want $$want (and no explicit values)"; \
	        echo "         got  $$got ($$neq lines carrying '=')"; \
	        echo "       test_1152_usecal_type_trust.c hardcodes 0..3 for these and"; \
	        echo "       sweeps 'out of enum' against that bound, and maps each type"; \
	        echo "       onto its NVM page by that same value -- adding, renumbering"; \
	        echo "       or reordering a type invalidates all three."; \
	        exit 1; }
# #1152 round 10 (finding a): the host model only exercises a REIMPLEMENTATION
# of daqifi_settings_TopLevelMatchesCommitted (model_TopLevelMatchesCommitted,
# test_1152_usecal_type_trust.c), and the ordering guard above only pins that
# function's CALL SITE in $(SCPIADC_SRC) by presence and position -- neither
# touches the real function's OWN body in $(DAQIFI_SETTINGS_SRC). Pin that body
# directly: it must keep comparing calVals alone, never the whole payload (the
# r5 defect -- a whole-payload compare makes every OTHER legitimate TopLevel
# writer, e.g. CONF:VOLT:SAVE / SYST:DEVICE:NAME:SAVE, a false negative; see the
# function's own doc comment in $(DAQIFI_SETTINGS_H)).
	@tlbody=`sed -n '/^bool daqifi_settings_TopLevelMatchesCommitted(const DaqifiSettings\* expected)/,/^}/p' $(DAQIFI_SETTINGS_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$tlbody" \
	   || { echo "ERROR: daqifi_settings_TopLevelMatchesCommitted() was not found in"; \
	        echo "       $(DAQIFI_SETTINGS_SRC), or no longer opens at column 0 --"; \
	        echo "       the guard below can see nothing, so it must fail."; \
	        exit 1; }; \
	 printf '%s\n' "$$tlbody" | grep -qF 'committed.settings.topLevelSettings.calVals ==' \
	   && printf '%s\n' "$$tlbody" | grep -qF 'expected->settings.topLevelSettings.calVals' \
	   || { echo "ERROR: daqifi_settings_TopLevelMatchesCommitted() in"; \
	        echo "       $(DAQIFI_SETTINGS_SRC) no longer compares calVals against"; \
	        echo "       expected->...calVals. The model and the ordering guard"; \
	        echo "       above only pin this function's CALL SITE by presence and"; \
	        echo "       position -- neither exercises the real body, so a changed"; \
	        echo "       comparison here would pass every test in this file"; \
	        echo "       silently."; \
	        exit 1; }; \
	 if printf '%s\n' "$$tlbody" | grep -q 'memcmp'; then \
	   echo "ERROR: daqifi_settings_TopLevelMatchesCommitted() in"; \
	   echo "       $(DAQIFI_SETTINGS_SRC) appears to compare more than calVals"; \
	   echo "       now (found a memcmp) -- a whole-payload comparison is the"; \
	   echo "       r5 defect this function exists to avoid."; \
	   exit 1; \
	 fi
# #1152 round 11: committedMatchesIntended (added in round 10, fixing round
# 9's own unchecked premise) is pinned only by the ordering guard's call
# sites above (reread, continuing) -- neither touches this LOCAL variable's
# own derivation, or what it gates. Round 9's actual regression was
# classifying this exact branch by readability ALONE; pin the three facts
# that regression would undo: the variable exists, it is derived from
# comparing calVals on BOTH sides (committed vs. intended) rather than
# readability alone, and that derivation -- not some other condition --
# gates the branch deciding whether to fall through to the shared
# "continuing" install.
	@body=`sed -n '/^static scpi_result_t ADCUseCalSetClaimed(scpi_t \* context) {/,/^}/p' $(SCPIADC_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$body" \
	   || { echo "ERROR: ADCUseCalSetClaimed() was not found in $(SCPIADC_SRC) for"; \
	        echo "       the committedMatchesIntended guard -- it can see nothing."; \
	        exit 1; }; \
	 cmidecl=`printf '%s\n' "$$body" | grep -n 'bool committedMatchesIntended = committedReadable &&' | cut -d: -f1`; \
	 cmicommitted=`printf '%s\n' "$$body" | grep -n 'committedSettings\.settings\.topLevelSettings\.calVals ==' | cut -d: -f1`; \
	 cmiintended=`printf '%s\n' "$$body" | grep -n 'tmpTopLevelSettings\.settings\.topLevelSettings\.calVals;' | cut -d: -f1`; \
	 cmigate=`printf '%s\n' "$$body" | grep -n 'if (!committedMatchesIntended)' | cut -d: -f1`; \
	 test -n "$$cmidecl" && test -n "$$cmicommitted" && test -n "$$cmiintended" && test -n "$$cmigate" \
	   && test "$$cmicommitted" -eq "$$((cmidecl+1))" \
	   && test "$$cmiintended" -eq "$$((cmidecl+2))" \
	   && test "$$cmigate" -gt "$$cmidecl" \
	   || { echo "ERROR: ADCUseCalSetClaimed() in $(SCPIADC_SRC) no longer derives"; \
	        echo "       committedMatchesIntended from a two-sided calVals comparison"; \
	        echo "       (committedSettings...calVals == tmpTopLevelSettings...calVals)"; \
	        echo "       directly below its own declaration, with that declaration"; \
	        echo "       gating the 'if (!committedMatchesIntended)' branch below it"; \
	        echo "       (decl='$$cmidecl' committedSide='$$cmicommitted'"; \
	        echo "        intendedSide='$$cmiintended' gate='$$cmigate')."; \
	        echo "       Round 9's own regression classified this branch by"; \
	        echo "       committedReadable ALONE -- i.e. exactly this calVals"; \
	        echo "       derivation removed -- so a guard that cannot see it cannot"; \
	        echo "       see round 9's bug coming back either."; \
	        exit 1; }
# #1152 round 9: every LOG_E in ADCUseCalSetClaimed() must render at or under
# the 125-byte usable payload (LOG_MESSAGE_SIZE 128, Logger.h:361, clamped to
# LOG_MESSAGE_SIZE-3 in LogMessageFormatImpl, Logger.c:398,405 -- the tail past
# that is silently dropped). Unlike $(LOGCEIL_BIN)'s check_log_block, which
# pins an exact expected copy, this extracts the REAL text from $(SCPIADC_SRC)
# and measures IT -- a message can be edited freely as long as it still fits,
# which is the actual constraint, rather than frozen verbatim. Each call finds
# its LOG_E's opening line (asserted unique and present), walks forward to the
# statement's closing '");' or ');', and concatenates every pure
# string-literal continuation line (one whose first non-blank character is
# '"') -- deliberately skipping lines like '(param1 == 1) ? "user" :
# "factory");' whose quotes are substitution ARGUMENTS, not format text, which
# a naive one-quote-pair-per-line extraction would misread as part of the
# message. %d is always a single digit here (param1 is 0 or 1 by this point),
# so its widening is fixed at one char; %s widens to whichever named argument
# renders longest (checked against validation_fail's "factory" vs "user").
	@check_usecal_log_len() { \
	  f="$$1"; anchor="$$2"; dwide="$$3"; swide="$$4"; label="$$5"; \
	  start=$$(grep -n "$$anchor" "$$f" | tr -d '\r' | head -1 | cut -d: -f1); \
	  if [ -z "$$start" ]; then \
	    echo "ERROR: $$label's LOG_E anchor was not found in $$f -- either"; \
	    echo "       it was edited, removed, or no longer opens on its own"; \
	    echo "       line, and the byte-budget check below can measure"; \
	    echo "       nothing. anchor=[$$anchor]"; \
	    return 1; \
	  fi; \
	  end=$$(awk -v s="$$start" 'NR>=s { line=$$0; gsub(/\r$$/,"",line); if (line ~ /\);/) { print NR; exit } }' "$$f"); \
	  block=$$(sed -n "$${start},$${end}p" "$$f" | tr -d '\r'); \
	  anchorline=$$(printf '%s\n' "$$block" | head -1); \
	  piece1=$$(printf '%s' "$$anchorline" | sed -n 's/^[^"]*"\(.*\)"[^"]*$$/\1/p'); \
	  rest=$$(printf '%s\n' "$$block" | tail -n +2); \
	  contlines=$$(printf '%s\n' "$$rest" | grep '^[[:space:]]*"' || true); \
	  pieces2=""; \
	  if [ -n "$$contlines" ]; then \
	    pieces2=$$(printf '%s\n' "$$contlines" | sed -n 's/^[[:space:]]*"\(.*\)"[^"]*$$/\1/p' | tr -d '\n'); \
	  fi; \
	  text="$${piece1}$${pieces2}"; \
	  wide=$$(printf '%s' "$$text" | sed "s/%d/$$dwide/g; s/%s/$$swide/g"); \
	  len=$$(printf '%s' "$$wide" | wc -c); \
	  if [ "$$len" -gt 125 ]; then \
	    echo "ERROR: $$label's LOG_E in $$f renders to $$len usable bytes"; \
	    echo "       with the widest substitution, over the 125-byte ceiling"; \
	    echo "       (LOG_MESSAGE_SIZE 128, Logger.h:361, clamped -3 in"; \
	    echo "       LogMessageFormatImpl, Logger.c:398,405). Rendered text:"; \
	    echo "       [$$wide]"; \
	    echo "       Shorten it -- the tail past byte 125 is silently"; \
	    echo "       dropped, so whatever falls past there never reaches a"; \
	    echo "       log reader. Remedy-first wording survives truncation"; \
	    echo "       best; keep it at the front of the message."; \
	    return 1; \
	  fi; \
	}; \
	check_usecal_log_len $(SCPIADC_SRC) 'LOG_E("CONF:ADC:USECal %d: top-level settings NVM read failed; "' 1 '' top_level_read_fail || exit 1; \
	check_usecal_log_len $(SCPIADC_SRC) 'LOG_E("CONF:ADC:USECal %d: no calibration bank for this value",' 1 '' unreachable_bank || exit 1; \
	check_usecal_log_len $(SCPIADC_SRC) 'LOG_E("CONF:ADC:USECal %d: %s cal bank failed validation "' 1 factory validation_fail || exit 1; \
	check_usecal_log_len $(SCPIADC_SRC) 'LOG_E("CONF:ADC:USECal %d: selection unchanged - prior "' 1 '' round9_case_a_selection_unchanged || exit 1; \
	check_usecal_log_len $(SCPIADC_SRC) 'LOG_E("CONF:ADC:USECal %d: selection unreadable - reboot "' 1 '' round9_case_c_selection_unreadable || exit 1; \
	check_usecal_log_len $(SCPIADC_SRC) 'LOG_E("CONF:ADC:USECal %d: continuing - committed rec matches "' 1 '' case_b_continuing || exit 1; \
	check_usecal_log_len $(SCPIADC_SRC) 'LOG_E("CONF:ADC:USECal %d: reboot or re-select - bank re-read "' 1 '' reload_fail || exit 1
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $(USECALTYPE_BIN) \
	      test_1152_usecal_type_trust.c $(CRC32_SRC)

# Every suite, and every one of the 28 binaries. Additive collisions in
# this block so far: fw#961 vs fw#983, fw#913 vs fw#1004, fw#913 vs fw#1000,
# fw#913 vs fw#980, fw#913 vs fw#985, fw#999 vs fw#985, fw#999 vs fw#1057, and
# fw#971's own ARM_BIN colliding with fw#913/fw#980/fw#1000/fw#985 and then
# fw#999/fw#1057 as each landed on main, and now fw#971 vs fw#947 (SYSINFO_BIN,
# main's independent branch) as this PR re-merges main a second time -- every
# one of them two branches appending a line to these same two lists. The
# lineage replaces an ordinal
# because each branch numbered its own collisions and the ordinals disagreed
# (#971 said EIGHTH, main said NINTH), and three stale copies of this banner
# with three different counts had accumulated here. Resolved the same way every
# time: keep each side's target rule INTACT and union only `run` and `clean`.
# Dropping a rule loses a suite silently; duplicating one silently shadows the
# other. Update the count above whenever a resolution touches `run`.
# fw#1152 adds $(USECALTYPE_BIN); the count above is the RESOLVED union, counted
# from `run` rather than carried from either side -- both sides' banners disagreed
# with each other and with the list (HEAD said TWENTY-FOUR, main said FIFTEEN).
#
# #1026 is the ticket to stop this and PR #1040 implements it, moving each
# target into tests/host/tests/<issue>-<slug>.mk so a new suite appends to an
# accumulator instead of editing a shared line. Whichever lands first, the rest
# re-express their target as a fragment -- a mechanical move of one recipe,
# NOT A PLAIN UNION, and the exception is the point. This branch's `run`/`clean`
# lists are 40 commits stale and name two binaries that NO LONGER EXIST on main:
#   $(SPI913_BIN)  -- RENAMED to $(WAITLOOP_BIN) by fw#1056.
#   $(DAC1057_BIN) -- RETIRED by fw#1108 together with run_1057_tests and
#                     test_1057_dac7718_wait_stat.c, both deleted on main.
# Unioning them in would reference two undefined variables and resurrect a
# deleted test. So main's list is taken whole and only this branch's OWN
# addition is added to it: $(ARM_BIN) := run_971_tests. TWENTY-FOUR binaries.
# which is strictly cheaper than this resolution has been nine times running.
#
# Every suite, and every one of the SIXTEEN binaries: main's fifteen plus
# #998's $(START_BIN). #998 (the claim/arm/refusal/poll order of
# SCPI_StartStreamingClaimed()'s SD arm) collided with fw#947, fw#1056, fw#980,
# fw#1004, fw#1000, fw#999, fw#985, fw#1112 and fw#1121 here, and was resolved
# the same way as every earlier collision: keep each side's target rule INTACT
# and union only `run` and `clean`. #971's suite (run_971_tests, PR #976) is
# still landing independently on another branch; when it meets this, same rule.
#
# Every suite, and every one of the SEVENTEEN binaries: the sixteen above plus
# #1039's $(LOGCEIL_BIN) (PR #1116, the host guard for the four LOG_E messages
# shortened under Logger's 125-byte ceiling). TENTH additive collision in this
# block -- #1039/#1116 collided here with fw#998, fw#1112 and fw#1121, all
# three already on main by the time this branch refreshed its base -- resolved
# the same way as every earlier collision: keep each side's target rule INTACT
# and union only `run` and `clean`.
#
# Every suite, and every one of the TWENTY-SIX binaries. SIXTEENTH additive
# collision in this block, resolved the same way as the fifteen before it:
# each side's target rule kept INTACT and only `run` and `clean` unioned.
# This refresh unions #1110's $(LOG1039_BIN) (the log-budget lint tool) with
# #1013's $(FAILNEXT_BIN)/$(FAILNEXT_REAL_BIN), which main gained on
# 2026-10-12 while this row sat at its reviewed head.
#
# THE COUNT IS DERIVED, NOT ASSERTED -- 28 binaries in `run`, counted from
# the resolved prerequisite list below by the resolver rather than written by hand.
# Both sides' stated counts were stale for this result (ours TWENTY-SIX, main's
# TWENTY-FOUR, each right about its own side) -- the trap the thirteenth collision
# recorded and every one since has restated.
#
# ALSO FIXED HERE, and NOT a union: the `clean:` recipe's $(SDLOG1029_GEN).tmp
# line was missing its line-continuation backslash, so make parsed the
# following tab-indented line as a SECOND recipe command and tried to EXECUTE
# `run_1039_tests gen_1039_log_budget.h` instead of deleting the two files.
# `make clean` therefore failed with "No such file or directory" / Error 127 at
# the reviewed head, and the two 1039 artifacts were never removed. CI runs
# only `make run`, never `clean`, so no gate on this row could observe it.
#
# $(LOG1039_BIN)/$(LOG1039_GEN) carry the 1039 suffix so they cannot shadow
# #1029's $(SDLOG1029_BIN)/$(SDLOG1029_GEN); #1029's in turn carry 1029 so they
# cannot shadow #1000's $(SDLOG_BIN)/$(GEN_1000). main's side of THIS collision is
# $(ARM_BIN) and $(NAME_BIN), from fw#958/fw#1027.
# BOTH SIDES' COUNTS WERE STALE FOR THE RESULT -- ours said TWENTY-ONE, main's
# said TWENTY-TWO, and each was right about its own side. The union is
# TWENTY-SEVEN. Corrected here rather than carried, for the reason the
# thirteenth collision already recorded: a stale count in a comment is simply
# false to the next reader.
#
#
# FIFTEENTH additive collision in this block, resolved the same way as the
# fourteen before it: each side's target rule kept INTACT and only `run` and
# `clean` unioned. This branch adds #1100's $(SCPIDAC_RAILGATE_BIN) (the
# DAC_EnsureHardwareInitialized rail-enable gate) while main added $(ARM_BIN),
# $(NAME_BIN), $(FAILNEXT_BIN) and $(FAILNEXT_REAL_BIN) via the fw#1027 merge.
#
# COUNTS, DERIVED FROM THE LISTS RATHER THAN CARRIED: main's side had
# TWENTY-SEVEN run prerequisites and this branch's had TWENTY-FOUR, each right
# about itself. The union is TWENTY-EIGHT -- main's twenty-seven plus this
# branch's one. Verified by cross-check rather than by eye: every one of the 28
# prerequisites has a `./$(X)` recipe line and an entry in `clean` (30/30/35),
# with no duplicates -- the check that catches a dropped or doubled entry, which
# is the failure this block's own history keeps recording.
# #1029's names carry the 1029 suffix so they cannot shadow #1000's
# $(SDLOG_BIN)/$(GEN_1000).
#
# SIXTEENTH additive collision, same resolution: each side's target rule kept
# INTACT, only `run` and `clean` unioned. This branch adds #908's
# $(SEQ908_BIN) (the cal-source seqlock guard); main added #904's
# $(TEAR904_BIN) and $(FORCEGATE_BIN).
#
# COUNTS, MEASURED ON THE MERGED LISTS -- 31 run prerequisites, 31 `./$(X)`
# recipe lines, 36 `clean` entries (35 unique). Base had 28/28/33, so main's
# two and this branch's one account for all three deltas exactly. The
# parenthetical in the FIFTEENTH paragraph above is superseded: it was bumped
# by one when main's merge added two, and read 29/29/34 against a tree that
# measured 30/30/35.
#
# ⚠ WHAT THIS PARAGRAPH IS ACTUALLY FOR. My first attempt at this merge
# unioned the two conflict regions as TEXT and produced 29 prerequisites with
# ONE `./$(X)` line -- every other test's invocation deleted, while the
# prerequisite list still named them. That builds all 29 binaries and runs one,
# so `make run` EXITS 0 having executed a single test: a green suite that tests
# almost nothing. Nothing in this file would have objected.
#
# So the resolution is not complete until prerequisites and invocations are
# measured and AGREE -- as SETS, both directions, not as totals, since equal
# totals are reachable from a swapped pair. `clean` additionally holds four
# generated artifacts that are not run prerequisites ($(UUT), $(GEN_1000),
# $(GEN_1125), $(SDLOG1029_GEN)), which is why only its number differs; the
# $(SDLOG1029_GEN) duplicate predates the merge base and is a harmless
# second `rm -f`, not something this merge introduced.
# ---------------------------------------------------------------------------
# PR firmware#1048 (issue #904): the CalM/CalB 64-bit pair, BOTH halves.
#
# This row was `blocked` on an operator ruling that it is "UNVALIDATABLE on
# this station's hardware" -- every board here holds IDENTITY coefficients, and
# a torn read of 1.0 / 0.0 is indistinguishable from a clean one. The ruling
# named two exits: a calibrated board, or a host-level test injecting the pair
# directly. test_904_cal_pair_tear.c is the second, so this target is what
# discharges the block.
#
# The guards below pin the WRITE half across all three writer sites, because
# the model cannot see the firmware. #1054 shipped the read half; #1086's
# read-side comment states the rule the matrix encodes -- "neither half is
# sufficient alone".
TEAR904_BIN := run_904_tests

# ⚠ THIS DEFINITION MUST STAY ABOVE THE RULE BELOW. make expands a
# PREREQUISITE list when it READS the rule, so a variable defined later in
# the file expands to NOTHING there and the dependency silently disappears.
# It was defined below `run:` and did exactly that: daqifi_settings.c was not
# a dependency of run_904_tests, so an edit to the file the guards grep
# reused the stale binary and the guards did not run.
#
# The recipe's uses were unaffected, which is what made it invisible -- recipe
# lines expand at EXECUTION time, after the whole file is parsed, so the greps
# always had the right path. Correct recipe, absent dependency.
#
# And do not verify this by printing the variable: `make -np` reports
# SETTINGS_SRC_904 as a valid path even while broken, because that dump also
# happens after the parse. The only evidence is the EXPANDED RULE line
# (`make -np | grep '^run_904_tests:'`), which must name this file.
SETTINGS_SRC_904 := ../../firmware/src/services/daqifi_settings.c

# Comment-stripper for the order guard below. `-fpreprocessed` is what makes
# this work on a Harmony .c: it does NOT resolve the #includes (nothing on this
# station can) and does NOT expand macros, so taskENTER_CRITICAL() is seen as
# written -- it only removes comments, which is the whole requirement.
STRIP904 := $(CC) -fpreprocessed -E -P

# ⚠ cal_order_904.awk IS A PREREQUISITE BELOW because the guards READ it.
# A guard that reads a file it does not depend on does not re-run when that
# file changes -- make reuses the binary and the check is silently skipped.
# That is the defect this row was pulled up on one round earlier; it applies
# to the checker itself exactly as it applied to the sources it checks.
$(TEAR904_BIN): test_904_cal_pair_tear.c test_framework.h cal_order_904.awk cal_order_904_cases.c $(SETTINGS_SRC_904) $(SCPIADC_SRC) $(RECIPES)
	@for spec in "daqifi_settings_LoadADCCalSettings:$(SETTINGS_SRC_904):EMBX" \
	             "daqifi_settings_SaveADCCalSettings:$(SETTINGS_SRC_904):EMBX" \
	             "ADCChanCalmSetClaimed:$(SCPIADC_SRC):EMX" \
	             "ADCChanCalbSetClaimed:$(SCPIADC_SRC):EBX"; do \
	   fn=`echo $$spec | cut -d: -f1`; src=`echo $$spec | cut -d: -f2`; \
	   want=`echo $$spec | cut -d: -f3`; \
	   got=`$(STRIP904) $$src 2>/dev/null | awk -v fn=$$fn -f cal_order_904.awk`; \
	   test "$$got" = "$$want" \
	     || { echo "ERROR: $$fn in $$src no longer brackets its 64-bit cal"; \
	          echo "       access in a critical section IN ORDER."; \
	          echo "       event sequence: got '$$got', want '$$want'"; \
	          echo "         E=taskENTER_CRITICAL  M=.CalM  B=.CalB  X=taskEXIT_CRITICAL"; \
	          echo "       A missing letter is a missing (or COMMENTED-OUT) call;"; \
	          echo "       a reordered one means a store sits OUTSIDE the section"; \
	          echo "       -- and that case has the same token COUNTS as a correct"; \
	          echo "       one, which is why this checks order, not counts."; \
	          echo "       #1054 guards the READERS, so an unguarded WRITER does"; \
	          echo "       not leave a symmetric gap -- it hands a protected"; \
	          echo "       reader a TORN pair, which the critical section then"; \
	          echo "       makes it confident in. See the 2x2 matrix in"; \
	          echo "       test_904_cal_pair_tear.c: neither half suffices alone."; \
	          exit 1; }; \
	 done
#	⚠ THE GUARD'S OWN ARMS -- it proves it can ACCEPT and REJECT, every build.
#	The guard this replaced passed with both critical-section calls commented
#	out, and nothing in the build would ever have said so. A positive check
#	alone cannot distinguish "the code is correct" from "the check is inert",
#	so both directions are asserted here rather than claimed in a commit
#	message, against the named shapes in cal_order_904_cases.c.
#
#	The two ACCEPT rows are load-bearing, not padding: a checker tightened
#	until it rejects everything is not a checker, and `oneline_correct` exists
#	because the fix for the one-line defect could easily have become "reject
#	anything with several events on one line".
	@fail=0; \
	 for case in case_multiline_correct:EMBX \
	             case_oneline_correct:EMBX \
	             case_oneline_store_outside:MEBX \
	             case_enter_commented:MBX \
	             case_missing_exit:EMB \
	             case_reordered_multiline:MEBX \
	             case_access_after_exit:EMBXM; do \
	   fn=`echo $$case | cut -d: -f1`; want=`echo $$case | cut -d: -f2`; \
	   got=`$(STRIP904) -x c cal_order_904_cases.c 2>/dev/null \
	          | awk -v fn=$$fn -f cal_order_904.awk`; \
	   test "$$got" = "$$want" || { \
	     echo "ERROR: the #904 order guard's own arm '$$fn' is wrong:"; \
	     echo "       got '$$got', want '$$want'."; \
	     echo "       The guard above cannot be trusted until this passes --"; \
	     echo "       an arm that no longer behaves means the checker, not the"; \
	     echo "       firmware, has changed. See cal_order_904_cases.c."; \
	     fail=1; }; \
	 done; \
	 test "$$fail" -eq 0
	$(CC) $(CFLAGS) -o $(TEAR904_BIN) test_904_cal_pair_tear.c

# CNT_IN_FN_DEF_904 lived here and is GONE: the order guard replaced its only
# two call sites, so it was a definition nothing called. Its lesson -- that the
# shared CNT_IN_FN returns 0 for a FORWARD-DECLARED function, because it
# anchors on the prototype and exits at the next match, so a guard expecting
# ABSENCE passes VACUOUSLY on that false 0 -- is kept in cal_order_904.awk's
# header, where the definition-vs-prototype rule is actually implemented.

# ⛔ #1110 r8 review LOW: THE SPELLED-OUT COUNTS ABOVE ARE HISTORICAL, AND
# NONE OF THEM IS A CLAIM ABOUT THIS LIST. Each belongs to one past merge and
# was true at that merge -- TWENTY-FOUR, TWENTY-FIVE, TWENTY-SIX, TWENTY-SEVEN
# are a lineage, not a running total, and the block already records twice that
# both sides' counts were stale for the result. Read as a current total the
# most recent one is simply false: `make -n run` expands to 31 today.
#
# So the live number is DERIVED ON DEMAND and deliberately written nowhere:
#
#     make -n run | grep -c '^\./run_'
#
# and the ordinals are superseded for the reason this block gives further up --
# each branch numbered its own collisions, so two merges claimed the same
# ordinal and whichever landed second was wrong. The LIST is the record.
# Do not add another count here; it is stale the next time anyone merges.
#
# MERGE (fw#1152 round 9 x fw#1048/#904): the two `run:` prerequisite lists
# are UNIONED rather than picked -- main's 30 (this TEAR904_BIN block plus 29
# others) union this branch's 30 (the same 29 plus USECALTYPE_BIN) is 31,
# verified by cross-check against the `./$(X)` invocation list and `clean:`
# below, which both already carried the full union untouched by this conflict.
# ---------------------------------------------------------------------------
# PR firmware#1077 round 8 (issue #908): identity.cal.source composite
# coherence. The reported source is a pair of facts -- "are the live
# coefficients identity" and "which bank did they come from" -- and
# daqifi_settings_LoadADCCalSettings changes them in that order, publishing
# the bank LAST (round 3's fix, so the bank cannot name a load that did not
# land). A reader pre-empting between the two therefore sees the OLD bank
# while scanning the NEW coefficients.
#
# Round 6 compared the bank before and after the scan, which catches a
# COMPLETED load and is blind to one IN PROGRESS. Round 8 brackets the whole
# composite update with a generation counter and the reader takes a seqlock
# read. test_908_cal_source_seqlock.c models all three reader shapes and
# asserts the middle one's blindness, so the file fails if the seqlock is
# weakened back to a bank comparison.
#
# The model cannot see the FIRMWARE, so the guards below pin the real thing:
# two increments in the writer with the first BEFORE the copy, and both arms
# of the seqlock in the reader. An order check, not a presence check -- a
# presence check passes if someone moves the pre-copy increment after the loop,
# which is precisely the mutation that reopens the defect.
SETTINGS_SRC := ../../firmware/src/services/daqifi_settings.c
BUTTONLATCH_BIN := run_1092_tests
# ⛔ WRITTEN OUT IN FULL, NOT COMPOSED WITH $(FW_HAL), SO check_ci_path_filters.py
# CAN SEE THEM. That checker harvests firmware paths by matching the literal
# text `../../firmware/src/...` in this Makefile, which is what makes it
# independent of anyone's mental model of which files matter (#991). A path
# assembled from a variable never appears as that literal, so these three were
# invisible to it: it reported "all 25 firmware files covered" while reading
# 28, and the three it could not see were covered only because they had been
# added to both filters BY HAND -- the very thing the checker exists to replace.
# Spelling them out costs one longer line each and puts them back under the
# mechanical check. $(FW_HAL) is still right for -I flags, which name a
# directory rather than a file the tests read.
FW_POWER_SRC := ../../firmware/src/HAL/Power/PowerApi.c
FW_UI_SRC    := ../../firmware/src/HAL/UI/UI.c
FW_BQ_SRC    := ../../firmware/src/HAL/BQ24297/BQ24297.c
PIN1092_I2C  := pin_1092_no_blocking_before_powerdown.py

SEQ908_BIN := run_908_tests

# fw#1008 (issue #995): the SYST:LOG:CMDHistory? write-abort bound.
CMDHIST_BIN := run_995_tests

# ⚠ BOTH sources are prerequisites because BOTH are read by the guards below:
# SETTINGS_SRC for the load-order and reader-yield checks, SCPIADC_SRC for the
# setter-bracket check. A guard that reads a file it does not depend on does
# not run when that file changes -- make reuses the binary and the check is
# silently skipped, which is a guard that cannot fail rather than a guard.
$(SEQ908_BIN): test_908_cal_source_seqlock.c test_framework.h $(SETTINGS_SRC) $(SCPIADC_SRC) $(SCPI_IFACE_SRC) cal_compose_908.awk check_seq908_order.py seq908_order_fixture.c check_comment_integrity.py $(RECIPES)
	@sed -n '/^bool daqifi_settings_LoadADCCalSettings/,/^}/p' $(SETTINGS_SRC) \
	   > /tmp/.fw908_load.$$$$; \
	 n=`grep -cE 'daqifi_settings_(Begin|End)CalWrite' /tmp/.fw908_load.$$$$`; \
	 gen1=`grep -n 'daqifi_settings_BeginCalWrite' /tmp/.fw908_load.$$$$ | head -1 | cut -d: -f1`; \
	 cpy=`grep -n '\.CalM = calArray' /tmp/.fw908_load.$$$$ | head -1 | cut -d: -f1`; \
	 bank=`grep -n 'gActiveCalBank = type' /tmp/.fw908_load.$$$$ | head -1 | cut -d: -f1`; \
	 gen2=`grep -n 'daqifi_settings_EndCalWrite' /tmp/.fw908_load.$$$$ | tail -1 | cut -d: -f1`; \
	 rm -f /tmp/.fw908_load.$$$$; \
	 test "$$n" = "2" && test -n "$$gen1" && test -n "$$cpy" && test -n "$$bank" \
	   && test "$$gen1" -lt "$$cpy" && test "$$gen2" -gt "$$bank" \
	  || { echo "ERROR: daqifi_settings_LoadADCCalSettings in $(SETTINGS_SRC) no"; \
	       echo "       longer brackets its composite update with exactly one"; \
	       echo "       daqifi_settings_BeginCalWrite BEFORE the coefficient copy"; \
	       echo "       and one EndCalWrite AFTER gActiveCalBank is published."; \
	       echo "       (found n=$$n gen1=$$gen1 copy=$$cpy bank=$$bank gen2=$$gen2)"; \
	       echo "       Without the PRE-copy increment the generation never goes"; \
	       echo "       odd, so a reader cannot see an update IN PROGRESS and"; \
	       echo "       reports the old bank against the new coefficients --"; \
	       echo "       the SHAPE_BANKCMP row of test_908_cal_source_seqlock.c."; \
	       exit 1; }
	@sed -n '/^DaqifiCalSource daqifi_settings_GetCalSource/,/^}/p' $(SETTINGS_SRC) \
	   > /tmp/.fw908_rd.$$$$; \
	 ok=1; \
	 grep -qF '& 1u' /tmp/.fw908_rd.$$$$ || ok=0; \
	 grep -qF 'gCalGeneration != genBefore' /tmp/.fw908_rd.$$$$ || ok=0; \
	 rm -f /tmp/.fw908_rd.$$$$; \
	 test "$$ok" = 1 \
	  || { echo "ERROR: daqifi_settings_GetCalSource in $(SETTINGS_SRC) is missing"; \
	       echo "       an arm of its seqlock read: it must REFUSE an odd"; \
	       echo "       generation (& 1u) AND require the generation unchanged"; \
	       echo "       across the scan. Either arm alone is insufficient --"; \
	       echo "       the odd check misses a load that starts and finishes"; \
	       echo "       during the scan, and the unchanged check misses one"; \
	       echo "       already in flight when the scan begins."; \
	       exit 1; }
	@sed -n '/^DaqifiCalSource daqifi_settings_GetCalSource/,/^}/p' $(SETTINGS_SRC) \
	   > /tmp/.fw908_yield.$$$$; \
	 y=`grep -c 'vTaskDelay' /tmp/.fw908_yield.$$$$`; \
	 rm -f /tmp/.fw908_yield.$$$$; \
	 test "$$y" -ge 1 \
	  || { echo "ERROR: daqifi_settings_GetCalSource in $(SETTINGS_SRC) retries"; \
	       echo "       without yielding. It runs on a SCPI transport task at"; \
	       echo "       priority 7; a bank load runs at priority 2, so spinning is"; \
	       echo "       a priority inversion -- the writer it waits for cannot be"; \
	       echo "       scheduled, every attempt sees the same odd generation, and"; \
	       echo "       a suspended load turns real calibration into a permanent"; \
	       echo "       source:\"none\". Yield (bounded) between attempts."; \
	       exit 1; }
	@for fn in ADCChanCalmSetClaimed ADCChanCalbSetClaimed; do \
	   b=`$(call CNT_IN_FN_DEF,$(SCPIADC_SRC),$$fn,daqifi_settings_BeginCalWrite)`; \
	   e=`$(call CNT_IN_FN_DEF,$(SCPIADC_SRC),$$fn,daqifi_settings_EndCalWrite)`; \
	   test "$$b" = "1" && test "$$e" = "1" \
	     || { echo "ERROR: $$fn in $(SCPIADC_SRC) does not bracket its CalM/CalB"; \
	          echo "       store with daqifi_settings_BeginCalWrite/EndCalWrite"; \
	          echo "       (found begin=$$b end=$$e, want 1 and 1)."; \
	          echo "       ONE setter alone yields a genuine before-or-after, so"; \
	          echo "       this looks exempt and is not: TWO setters let an"; \
	          echo "       early-exiting identity scan read channel 0 as identity,"; \
	          echo "       then one clears a later channel while the other sets"; \
	          echo "       channel 0, and the scan concludes ALL identity -- a view"; \
	          echo "       that held at no instant. See test_908's two-setter case."; \
	          exit 1; }; \
	 done
	@sed -n '/^DaqifiCalSource daqifi_settings_GetCalSource/,/^}/p' $(SETTINGS_SRC) \
	   > /tmp/.fw908_unk.$$$$; \
	 nu=`grep -c 'DAQIFI_CAL_SOURCE_UNKNOWN' /tmp/.fw908_unk.$$$$`; \
	 lastret=`grep -n 'return ' /tmp/.fw908_unk.$$$$ | tail -1 | cut -d: -f2-`; \
	 rm -f /tmp/.fw908_unk.$$$$; \
	 case "$$lastret" in *DAQIFI_CAL_SOURCE_UNKNOWN*) ok=1;; *) ok=0;; esac; \
	 test "$$ok" = 1 && test "$$nu" = "1" \
	  || { echo "ERROR: daqifi_settings_GetCalSource in $(SETTINGS_SRC) does not"; \
	       echo "       end by returning DAQIFI_CAL_SOURCE_UNKNOWN."; \
	       echo "       (last return was:$$lastret ; UNKNOWN mentions=$$nu, want 1)"; \
	       echo "       That final return is the RETRIES-EXHAUSTED path: every"; \
	       echo "       attempt saw a load in flight, so no coherent scan"; \
	       echo "       completed and nothing is known about the coefficients."; \
	       echo "       Returning DAQIFI_CAL_SOURCE_NONE there -- which is what"; \
	       echo "       it did before r10 -- is not a cautious understatement,"; \
	       echo "       it is the POSITIVE claim \"every channel is identity,"; \
	       echo "       readings are unscaled\", asserted by a reader that never"; \
	       echo "       looked. The state is reachable exactly while a bank is"; \
	       echo "       LOADING, i.e. when real coefficients are most likely"; \
	       echo "       present, so the worst answer was reachable in the case"; \
	       echo "       that mattered most."; \
	       echo "       Exactly ONE mention is required so UNKNOWN stays"; \
	       echo "       unreachable from the scan-completed paths above: if it"; \
	       echo "       can also be returned after a successful scan, then"; \
	       echo "       'unknown' on the wire stops meaning 'the read did not"; \
	       echo "       complete' and the value is no longer diagnostic."; \
	       exit 1; }
	@sed -n '/switch (daqifi_settings_GetCalSource/,/^    }/p' $(SCPI_IFACE_SRC) \
	   > /tmp/.fw908_sw.$$$$; \
	 nc=`grep -c 'case DAQIFI_CAL_SOURCE_' /tmp/.fw908_sw.$$$$`; \
	 dflt=`grep 'default:' /tmp/.fw908_sw.$$$$`; \
	 rm -f /tmp/.fw908_sw.$$$$; \
	 case "$$dflt" in *unknown*) dok=1;; *) dok=0;; esac; \
	 test "$$nc" = "4" && test "$$dok" = 1 \
	  || { echo "ERROR: the identity.cal.source switch in $(SCPI_IFACE_SRC) must"; \
	       echo "       name all FOUR DaqifiCalSource values explicitly and its"; \
	       echo "       default arm must answer \"unknown\"."; \
	       echo "       (found cases=$$nc want 4; default arm:$$dflt)"; \
	       echo "       ⚠ THIS GUARD EXISTS BECAUSE -Wswitch CANNOT CATCH IT. A"; \
	       echo "       switch with a default arm is exhaustive by definition, so"; \
	       echo "       adding a value to the enum produces no warning -- the new"; \
	       echo "       value is absorbed SILENTLY by whatever default says. The"; \
	       echo "       pre-r10 form was exactly that: FACTORY, USER, and"; \
	       echo "       default->\"none\", which would have reported the new"; \
	       echo "       UNKNOWN state as \"none\" and reintroduced the very"; \
	       echo "       collapse the fourth value was added to remove, while a"; \
	       echo "       reviewer saw a switch that handled every case."; \
	       echo "       The default must say \"unknown\" and not \"none\" because"; \
	       echo "       that is the fail-safe direction: an enum value this code"; \
	       echo "       cannot interpret is something it knows nothing about."; \
	       exit 1; }
	@$(CC) -fpreprocessed -E -P -x c - < $(SCPIADC_SRC) > /tmp/.fw908_fp.$$$$ 2>/dev/null; \
	 tot=`grep -cE 'daqifi_settings_((Clear|Mark)FactoryCalMissing|PublishFactoryCal)\(' /tmp/.fw908_fp.$$$$`; \
	 inref=`sed -n '/^static void RefreshFactoryCalPresence/,/^}/p' /tmp/.fw908_fp.$$$$ \
	        | grep -cE 'daqifi_settings_((Clear|Mark)FactoryCalMissing|PublishFactoryCal)\('`; \
	 val=`sed -n '/^static void RefreshFactoryCalPresence/,/^}/p' /tmp/.fw908_fp.$$$$ \
	      | grep -c 'daqifi_settings_ValidateADCCalBank('`; \
	 sav=`sed -n '/^static scpi_result_t CalSaveCommon/,/^}/p' /tmp/.fw908_fp.$$$$ \
	      | grep -c 'RefreshFactoryCalPresence()'`; \
	 lod=`sed -n '/^static scpi_result_t CalLoadCommon/,/^}/p' /tmp/.fw908_fp.$$$$ \
	      | grep -c 'RefreshFactoryCalPresence()'`; \
	 rm -f /tmp/.fw908_fp.$$$$; \
	 test "$$tot" = "1" && test "$$inref" = "1" && test "$$val" = "1" \
	   && test "$$sav" = "1" && test "$$lod" = "1" \
	  || { echo "ERROR: factory_present is no longer derived from the PAGE by a"; \
	       echo "       single writer in $(SCPIADC_SRC)."; \
	       echo "       (presence writers: $$tot in the file, $$inref inside"; \
	       echo "        RefreshFactoryCalPresence; ValidateADCCalBank in it:"; \
	       echo "        $$val; RefreshFactoryCalPresence calls -- save: $$sav"; \
	       echo "        load: $$lod. Want 1 / 1 / 1 / 1 / 1.)"; \
	       echo "       ⛔ EQUAL COUNTS ARE THE POINT: every presence writer in the"; \
	       echo "       file must be INSIDE the one helper. factory_present is a"; \
	       echo "       claim about what is ON THE PAGE, and any other call site"; \
	       echo "       would be deriving it from something else -- which is the"; \
	       echo "       r13 defect: it came from SaveADCCalSettings's RETURN"; \
	       echo "       VALUE, a claim about the WRITE. #1153's race (LAN:SAVE"; \
	       echo "       takes no claim and shares gTempFflashBuffer) makes that"; \
	       echo "       return true over a corrupt slot or false over an intact"; \
	       echo "       one, and the flag then stays wrong in BOTH directions."; \
	       echo "       The LOAD call site is pinned too: before r13 that path"; \
	       echo "       touched the flag at all, so a stale 'missing' survived a"; \
	       echo "       successful LOADFcal -- the one operation that proves the"; \
	       echo "       page is valid."; \
	       exit 1; }
	@$(CC) -fpreprocessed -E -P -x c - < $(SCPIADC_SRC) > /tmp/.fw908_cmp.$$$$ 2>/dev/null; \
	 bad=; \
	 for fn in ADCChanCalmSetClaimed ADCChanCalbSetClaimed; do \
	   seq=`awk -v fn=$$fn -f cal_compose_908.awk /tmp/.fw908_cmp.$$$$`; \
	   test "$$seq" = "GEVXH" || bad="$$bad $$fn=[$$seq]"; \
	 done; \
	 rm -f /tmp/.fw908_cmp.$$$$; \
	 test -z "$$bad" \
	  || { echo "ERROR: a calibration setter in $(SCPIADC_SRC) does not COMPOSE"; \
	       echo "       the generation bracket with the critical section as"; \
	       echo "       G E V X H (begin / enter / store / exit / end)."; \
	       echo "       Offending:$$bad"; \
	       echo "       Read as: G=BeginCalWrite E=taskENTER_CRITICAL"; \
	       echo "       V=the .CalM/.CalB store X=taskEXIT_CRITICAL"; \
	       echo "       H=EndCalWrite, in SOURCE order, adjacent repeats"; \
	       echo "       collapsed. An EMPTY sequence means the function"; \
	       echo "       DEFINITION was not found, not that it is clean."; \
	       echo "       ⚠ NEITHER EXISTING GUARD SET CAN SEE THIS, and the gap"; \
	       echo "       was authored by the #1048 merge rather than by an edit,"; \
	       echo "       so no diff line reveals it: cal_order_904.awk emits no"; \
	       echo "       token for BeginCalWrite, so EVX scores the same whether"; \
	       echo "       the bracket is outside the section, inside it, or gone;"; \
	       echo "       and the 908 bracket check above counts begin/end without"; \
	       echo "       regard to position. Each set is satisfied by the"; \
	       echo "       arrangement the other was meant to exclude."; \
	       echo "       Both orderings are load-bearing: the generation must"; \
	       echo "       span the WHOLE write, or a reader samples an even"; \
	       echo "       generation mid-write and believes it; and the critical"; \
	       echo "       section must be INNERMOST around the store, or the"; \
	       echo "       64-bit CalM/CalB pair can tear (#904)."; \
	       exit 1; }
	@$(PYTHON) check_comment_integrity.py $(SETTINGS_SRC) $(SCPIADC_SRC) $(SCPI_IFACE_SRC) \
	  || { echo "ERROR: a firmware file this target's guards READ no longer has"; \
	       echo "       intact comment structure, so it almost certainly does not"; \
	       echo "       compile. See the line(s) above."; \
	       echo "       ⚠ WHY THIS GUARD EXISTS: every other #908 source check"; \
	       echo "       below reads these files with sed/grep/awk, and NOTHING in"; \
	       echo "       tests/host COMPILES them. On 2026-10-27 a #define inserted"; \
	       echo "       into the middle of a block comment closed it early and"; \
	       echo "       stranded 13 lines at file scope; the firmware did not"; \
	       echo "       build, and this suite reported 31 binaries / 318 tests /"; \
	       echo "       0 failed with every position pin PASSING, because a pin"; \
	       echo "       over grep line numbers is happy with invalid C."; \
	       echo "       ⛔ A pass here is NOT a compile. Only a build is."; \
	       exit 1; }
	@$(PYTHON) check_seq908_order.py $(CC) seq908_order_fixture.c \
	  || { echo "ERROR: the cal-source seqlock's ORDERING property failed."; \
	       echo "       See the two lines above: the guard is differential, and"; \
	       echo "       WHICH line failed decides what is wrong. A failure on"; \
	       echo "       reader_barriered means the firmware property is broken;"; \
	       echo "       a failure on reader_unbarriered means this compiler did"; \
	       echo "       not reorder, so the other line proves nothing."; \
	       exit 1; }
	@sed -n '/^DaqifiCalSource daqifi_settings_GetCalSource/,/^}/p' $(SETTINGS_SRC) \
	   > /tmp/.fw908_bar.$$$$; \
	 g1=`grep -n 'genBefore = gCalGeneration' /tmp/.fw908_bar.$$$$ | head -1 | cut -d: -f1`; \
	 b1=`grep -n 'CAL_BARRIER' /tmp/.fw908_bar.$$$$ | head -1 | cut -d: -f1`; \
	 sc=`grep -n 'daqifi_settings_CalIsIdentity' /tmp/.fw908_bar.$$$$ | head -1 | cut -d: -f1`; \
	 bk=`grep -n 'bank = gActiveCalBank' /tmp/.fw908_bar.$$$$ | head -1 | cut -d: -f1`; \
	 b2=`grep -n 'CAL_BARRIER' /tmp/.fw908_bar.$$$$ | tail -1 | cut -d: -f1`; \
	 g2=`grep -n 'gCalGeneration != genBefore' /tmp/.fw908_bar.$$$$ | head -1 | cut -d: -f1`; \
	 nb=`grep -c 'CAL_BARRIER' /tmp/.fw908_bar.$$$$`; \
	 rm -f /tmp/.fw908_bar.$$$$; \
	 test "$$nb" = "2" && test -n "$$g1" && test -n "$$bk" && test -n "$$g2" \
	   && test "$$g1" -lt "$$b1" && test "$$b1" -lt "$$sc" \
	   && test "$$sc" -lt "$$bk" && test "$$bk" -lt "$$b2" \
	   && test "$$b2" -lt "$$g2" \
	  || { echo "ERROR: daqifi_settings_GetCalSource in $(SETTINGS_SRC) no longer"; \
	       echo "       brackets its snapshot with exactly two CAL_BARRIER()s in"; \
	       echo "       the required POSITIONS."; \
	       echo "       (barriers=$$nb want 2; order read=$$g1 bar=$$b1 scan=$$sc"; \
	       echo "        bank=$$bk bar=$$b2 check=$$g2, each must increase)"; \
	       echo "       ⚠ THE FIXTURE GUARD ABOVE CANNOT CATCH THIS. It compiles"; \
	       echo "       seq908_order_fixture.c, which is a MODEL -- it would keep"; \
	       echo "       passing with the firmware's barriers deleted. Position is"; \
	       echo "       pinned rather than presence because two barriers in the"; \
	       echo "       wrong places constrain nothing: the second one is what"; \
	       echo "       keeps the bank load above the closing generation read,"; \
	       echo "       and a barrier after that read is free of charge."; \
	       exit 1; }
	@bb=`sed -n '/^void daqifi_settings_BeginCalWrite/,/^}/p' $(SETTINGS_SRC) \
	      | grep -n 'gCalGeneration++\|CAL_BARRIER' | head -2 | cut -d: -f2- | tr -d ' \t' | paste -sd,`; \
	 ee=`sed -n '/^void daqifi_settings_EndCalWrite/,/^}/p' $(SETTINGS_SRC) \
	      | grep -n 'gCalGeneration++\|CAL_BARRIER' | head -2 | cut -d: -f2- | tr -d ' \t' | paste -sd,`; \
	 case "$$bb" in gCalGeneration++*,CAL_BARRIER*) ok=1;; *) ok=0;; esac; \
	 case "$$ee" in CAL_BARRIER*,gCalGeneration++*) ;; *) ok=0;; esac; \
	 test "$$ok" = 1 \
	  || { echo "ERROR: the generation bracket's own barriers are missing or"; \
	       echo "       mis-ordered in $(SETTINGS_SRC)."; \
	       echo "       BeginCalWrite must be increment-then-barrier (saw: $$bb)"; \
	       echo "       EndCalWrite   must be barrier-then-increment (saw: $$ee)"; \
	       echo "       They are MIRROR IMAGES, and swapping either one makes the"; \
	       echo "       mark useless without making it absent: nothing may sink"; \
	       echo "       below the ODD increment and nothing may rise above the"; \
	       echo "       EVEN one, or a reader that correctly observes an even"; \
	       echo "       generation can still see a partially-applied write."; \
	       echo "       Marking an update does not help if the optimiser may"; \
	       echo "       move the update out of the marks."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(SEQ908_BIN) test_908_cal_source_seqlock.c

# ---------------------------------------------------------------------------
# PR firmware#1008 (issue #995): SCPI_GetCommandHistory must not hold the
# shared response buffer. Re-applied on top of main during the 2026-10-28
# refresh: this branch adds exactly ONE binary, so the merge took main's
# file whole and re-applied this rule, rather than text-unioning a 700-line
# conflict region. The run/clean note below records the measured counts.
$(CMDHIST_BIN): test_995_cmdhistory_write_abort.c test_framework.h $(SCPI_IFACE_SRC) $(FW_RTOS_CFG) $(RECIPES)
	@grep -qE '^#define[[:space:]]+SCPI_WRITE_MAX_RETRIES[[:space:]]+200[[:space:]]*$$' $(SCPI_IFACE_SRC) \
	  || { echo "ERROR: SCPI_WRITE_MAX_RETRIES is no longer '200' in $(SCPI_IFACE_SRC)."; \
	       echo "       Update FW_WRITE_MAX_RETRIES in test_995_cmdhistory_write_abort.c and re-derive its numbers."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+SCPI_WRITE_RETRY_DELAY_MS[[:space:]]+5[[:space:]]*$$' $(SCPI_IFACE_SRC) \
	  || { echo "ERROR: SCPI_WRITE_RETRY_DELAY_MS is no longer '5' in $(SCPI_IFACE_SRC)."; \
	       echo "       Update FW_WRITE_RETRY_DELAY_MS in test_995_cmdhistory_write_abort.c and re-derive its numbers."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+SCPI_CMDHISTORY_WRITE_BUDGET_MS[[:space:]]+2000U[[:space:]]*$$' $(SCPI_IFACE_SRC) \
	  || { echo "ERROR: SCPI_CMDHISTORY_WRITE_BUDGET_MS is no longer '2000U' in $(SCPI_IFACE_SRC)."; \
	       echo "       Update FW_CMDHISTORY_BUDGET_MS in test_995_cmdhistory_write_abort.c and re-derive its numbers."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+configTICK_RATE_HZ[[:space:]]+\( \( TickType_t \) 1000 \)[[:space:]]*$$' $(FW_RTOS_CFG) \
	  || { echo "ERROR: configTICK_RATE_HZ is no longer 1000 Hz in $(FW_RTOS_CFG) -- re-derive test_995's ms<->tick assumption."; \
	       exit 1; }
	@grep -qE '^#define[[:space:]]+configTICK_TYPE_WIDTH_IN_BITS[[:space:]]+TICK_TYPE_WIDTH_32_BITS[[:space:]]*$$' $(FW_RTOS_CFG) \
	  || { echo "ERROR: configTICK_TYPE_WIDTH_IN_BITS is no longer 32-bit in $(FW_RTOS_CFG) -- re-derive test_995's wrap tests."; \
	       exit 1; }
	$(CC) $(CFLAGS) -o $(CMDHIST_BIN) test_995_cmdhistory_write_abort.c

# #1787: SCPI_ResponseBuf_Give must yield after the give. Splices the SHIPPED
# function out of SCPIInterface.c and records the order of give and yield.
GIVEYIELD1787_BIN := run_1787_give_tests
$(GIVEYIELD1787_BIN): test_1787_give_yields.c test_framework.h $(SCPI_INTERFACE_C) $(RECIPES)
	@sed -n '/^void SCPI_ResponseBuf_Give(void)/,/^}/p' $(SCPI_INTERFACE_C) | tr -d '\r' > gen_1787_give.h.tmp; \
	 n=`grep -c '^void SCPI_ResponseBuf_Give(void)' gen_1787_give.h.tmp`; \
	 last=`tail -n 1 gen_1787_give.h.tmp`; \
	 [ "$$n" = "1" ] && [ "$$last" = "}" ] \
	   || { echo "ERROR: could not extract exactly one closed SCPI_ResponseBuf_Give()"; \
	        echo "       from $(SCPI_INTERFACE_C) (found $$n, last line '$$last')."; exit 1; }; \
	 mv gen_1787_give.h.tmp gen_1787_give.h
	$(CC) $(CFLAGS) -o $(GIVEYIELD1787_BIN) test_1787_give_yields.c

# ⛔⛔ #1084 / #1092: A BUTTON POWER-OFF MUST STICK.
# test_1092_button_poweroff_latch.c models Power_UpdateState /
# Power_HandleStandbyState / the button arm and runs every fixture through the
# OLD and NEW shape, so each arm fails on the pre-fix code by construction.
# PowerApi.c is not host-includable (definitions.h, BoardConfig.h, the BQ24297
# driver, the WINC headers), so the guards below pin every structural claim the
# model rests on. If one fails, the model describes firmware that no longer
# exists and this build says so instead of passing a stale model green.
#
# Comment-STRIPPED via $(CC) -fpreprocessed -E wherever the token also appears
# in the prose that explains the fix -- which, in these two files, it does for
# every one of them.
$(BUTTONLATCH_BIN): test_1092_button_poweroff_latch.c test_framework.h \
                   $(FW_POWER_SRC) $(FW_UI_SRC) $(SCPI_INTERFACE_C) \
                   $(FW_BQ_SRC) $(PIN1092_I2C) $(RECIPES)
	@# PIN 1 -- the common DO_POWER_DOWN handler must NOT clear the request.
	@# A NEGATIVE pin, so it is scoped to that handler's own body rather than
	@# the file: there are five other legitimate `= NO_CHANGE` writes in
	@# PowerApi.c and a file-wide grep could not tell them apart.
	@$(CC) -fpreprocessed -E $(FW_POWER_SRC) 2>/dev/null \
	   | awk '/requestedPowerState == DO_POWER_DOWN/{f=1} f{print} f&&/\}/{n++} n>=1{exit}' \
	   > /tmp/.p1092a.$$$$; \
	 test -s /tmp/.p1092a.$$$$ \
	  || { echo "ERROR: could not extract the DO_POWER_DOWN handler from"; \
	       echo "       $(FW_POWER_SRC) (#1092) -- this pin measures nothing."; \
	       rm -f /tmp/.p1092a.$$$$; exit 1; }; \
	 grep -q 'requestedPowerState = NO_CHANGE' /tmp/.p1092a.$$$$ \
	  && { echo "ERROR: the common DO_POWER_DOWN handler clears"; \
	       echo "       requestedPowerState again (#1092). That tells every"; \
	       echo "       consumer no shutdown is pending while one is -- the LED"; \
	       echo "       takeover and SCPI_PowerStatusGet's shutdown diagnostic"; \
	       echo "       both read it -- and it restores the conflation, so a"; \
	       echo "       poster of DO_POWER_DOWN that forgets the suppression"; \
	       echo "       latch makes the STANDBY pass power the board UP instead"; \
	       echo "       of down. Power_Down() clears it where it is serviced."; \
	       rm -f /tmp/.p1092a.$$$$; exit 1; } || true; \
	 rm -f /tmp/.p1092a.$$$$
	@# PIN 2 -- Power_Down() is the executor and clears the request.
	@$(CC) -fpreprocessed -E $(FW_POWER_SRC) 2>/dev/null \
	   | awk '/^void Power_Down\(void\)/{f=1} f{print} f&&/^\}/{exit}' \
	   > /tmp/.p1092b.$$$$; \
	 test -s /tmp/.p1092b.$$$$ \
	   && grep -q 'requestedPowerState = NO_CHANGE' /tmp/.p1092b.$$$$ \
	  || { echo "ERROR: Power_Down() no longer clears requestedPowerState"; \
	       echo "       (#1092). With PIN 1 forbidding the early clear, this is"; \
	       echo "       the ONLY place it happens -- without it the request"; \
	       echo "       stays DO_POWER_DOWN forever and every later pass"; \
	       echo "       re-enters the power-down arm."; \
	       rm -f /tmp/.p1092b.$$$$; exit 1; }; \
	 rm -f /tmp/.p1092b.$$$$
	@# PIN 3 -- the model's premises about the auto-promote gate: it reads the
	@# request as NO_CHANGE, it also requires the latch to be clear, and it
	@# re-arms the latch when VBUS is absent. The SECOND is the one that
	@# refuted r2's framing, and the THIRD is what makes setting the latch
	@# unconditionally harmless -- so both are load-bearing for the model.
	@pp=`$(CC) -fpreprocessed -E $(FW_POWER_SRC) 2>/dev/null`; \
	 printf '%s' "$$pp" | grep -q 'autoPowerOnUsb && pData->requestedPowerState == NO_CHANGE' \
	  || { echo "ERROR: the auto-promote gate no longer reads the request as"; \
	       echo "       NO_CHANGE (#1092). The model's whole premise."; exit 1; }; \
	 printf '%s' "$$pp" | grep -q '!pData->autoPromotedThisVbusSession' \
	  || { echo "ERROR: the auto-promote gate no longer consults the"; \
	       echo "       suppression latch (#1092). That term is why the clear"; \
	       echo "       is not reachable as the auto-promote defect today, and"; \
	       echo "       the model's DEFECT A section says so. Without it the"; \
	       echo "       latch fixes nothing and the correction is wrong."; exit 1; }; \
	 printf '%s' "$$pp" | grep -q 'autoPromotedThisVbusSession = false' \
	  || { echo "ERROR: Power_HandleStandbyState no longer re-arms the latch"; \
	       echo "       when VBUS is absent (#1092). That re-arm is the ONLY"; \
	       echo "       reason setting the latch unconditionally in the button"; \
	       echo "       path is harmless -- without it a battery-only press"; \
	       echo "       would suppress auto-promote forever."; exit 1; }
	@# PIN 4/5 -- BOTH posters of DO_POWER_DOWN set the suppression latch from
	@# a FRESH PHY read, never from the CACHED pgStat.
	@#
	@# ⛔ THE RULE CHANGED IN r6 AND SO DID THIS PIN. Earlier revisions demanded
	@# a literal `= true`, because the then-current rule was "set it
	@# unconditionally and let the standby pass re-arm it". r5 showed that rule
	@# is unfixable in principle: it depends on a later pass OBSERVING VBUS
	@# absent, and a battery-only press with USB plugged in before the next pass
	@# means no such observation ever happens. The latch is now decided at the
	@# moment of the press -- latch = "is VBUS present right now" -- so a
	@# constant is exactly what must NOT be there.
	@#
	@# What stays forbidden is the CACHE: `= pgStat` is the r1 defect and
	@# `if (pgStat)` the r2 residual, and both read a value that can be stale in
	@# either direction. The r1/r2 defect was never "a variable", it was "the
	@# wrong source".
	@#
	@# ⛔ MATCHED OVER THE FLATTENED STATEMENT, NOT PER LINE. The r6 assignment
	@# does not fit in 80 columns, so it spans two lines -- and the previous
	@# negative arm (`grep -qE '... = [^t]'`) would have passed VACUOUSLY on it,
	@# because with the `=` last on its line there is no character after it for
	@# the pattern to reject. A negative pin that cannot see its subject reports
	@# success. Flattening newlines to spaces makes every arm here independent
	@# of where the statement happens to wrap.
	@for src in $(FW_UI_SRC) $(SCPI_INTERFACE_C); do \
	   flat=`$(CC) -fpreprocessed -E $$src 2>/dev/null | tr '\n' ' ' | tr -s ' '`; \
	   case "$$flat" in \
	     *autoPromotedThisVbusSession*) ;; \
	     *) echo "ERROR: $$src no longer writes the AUTOOn suppression latch"; \
	        echo "       at all (#1084). With AUTOOn on and VBUS present the"; \
	        echo "       STANDBY pass auto-promotes the board straight back up,"; \
	        echo "       undoing the power-off. This pin found NO write, so it"; \
	        echo "       is not measuring a changed rule -- the writer is gone."; \
	        exit 1;; \
	   esac; \
	   case "$$flat" in \
	     *"autoPromotedThisVbusSession = pData->BQ24297Data.status.pgStat"*|\
	     *"autoPromotedThisVbusSession = gpPowerData->BQ24297Data.status.pgStat"*|\
	     *"autoPromotedThisVbusSession = pPowerData->BQ24297Data.status.pgStat"*) \
	        echo "ERROR: $$src sets the suppression latch from the CACHED"; \
	        echo "       pgStat (#1092 round 1). The cache can be stale in"; \
	        echo "       EITHER direction: a stale FALSE writes false and"; \
	        echo "       cancels the very shutdown this exists to make stick."; \
	        echo "       Use Power_IsVbusPresentFresh() -- same question, read"; \
	        echo "       from the PHY, cannot be stale."; \
	        exit 1;; \
	   esac; \
	   case "$$flat" in \
	     *"if (gpPowerData->BQ24297Data.status.pgStat) { gpPowerData->autoPromotedThisVbusSession"*) \
	        echo "ERROR: $$src gates the latch on the cached pgStat again"; \
	        echo "       (#1092 round 2). A stale-FALSE reading leaves the"; \
	        echo "       latch clear, Power_Tasks refreshes pgStat to true, and"; \
	        echo "       the next STANDBY pass auto-promotes -- the shutdown is"; \
	        echo "       undone. Decide at the press from the PHY instead."; \
	        exit 1;; \
	   esac; \
	   case "$$flat" in \
	     *"autoPromotedThisVbusSession = Power_IsVbusPresentFresh();"*) ;; \
	     *) echo "ERROR: $$src does not set the AUTOOn suppression latch from"; \
	        echo "       Power_IsVbusPresentFresh() (#1092 r6). The latch must"; \
	        echo "       record whether VBUS was present AT THE MOMENT of the"; \
	        echo "       power-off request. A constant cannot: set true, a"; \
	        echo "       battery-only press suppresses a later plug-in unless"; \
	        echo "       some pass happens to observe VBUS absent first, and r5"; \
	        echo "       proved none is guaranteed. Set false, the shutdown is"; \
	        echo "       undone outright."; \
	        exit 1;; \
	   esac; \
	 done
	@# PIN 5b -- the fresh read must stay NON-BLOCKING, because it is now called
	@# from the button path and from a SCPI handler. If it ever grew an I2C read
	@# it would put an unbounded wait on the press path; PIN 7 guards the
	@# shutdown pass, and this guards the accessor itself.
	@pp=`$(CC) -fpreprocessed -E $(FW_POWER_SRC) 2>/dev/null`; \
	 printf '%s' "$$pp" \
	   | awk '/^bool Power_IsVbusPresentFresh\(void\)/{f=1} f{print} f&&/^\}/{exit}' \
	   > /tmp/.p1092g.$$$$; \
	 test -s /tmp/.p1092g.$$$$ \
	  || { echo "ERROR: Power_IsVbusPresentFresh() not found in"; \
	       echo "       $(FW_POWER_SRC) (#1092 r6) -- both latch posters call"; \
	       echo "       it, so this pin measures nothing and must not pass."; \
	       rm -f /tmp/.p1092g.$$$$; exit 1; }; \
	 grep -qE 'BQ24297_(Read|Write)_I2C|DRV_I2C_|portMAX_DELAY|OSAL_WAIT_FOREVER' \
	      /tmp/.p1092g.$$$$ \
	  && { echo "ERROR: Power_IsVbusPresentFresh() can now BLOCK (#1092 r6)."; \
	       echo "       It is called from the button path and from the SCPI"; \
	       echo "       POWer:STATe handler, and the whole point of it is that"; \
	       echo "       it reads one USB PHY register and cannot wait. Keep the"; \
	       echo "       I2C and the mutex in Power_UpdateStatusFromGPIO()."; \
	       rm -f /tmp/.p1092g.$$$$; exit 1; } || true; \
	 rm -f /tmp/.p1092g.$$$$
	@# PIN 6 -- r4: the re-arm must be OUTSIDE the auto-promote gate, and the
	@# handler must refresh VBUS before either. ⛔ THIS IS AN ORDER PROPERTY,
	@# so PIN 3's by-name grep cannot express it: `= false` is present in BOTH
	@# the r3 shape (re-arm inside the gate, where a pending DO_POWER_DOWN
	@# makes it unreachable) and the r4 shape, and PIN 3 passes on both. The
	@# position IS the fix, so the position is what is pinned -- plus an
	@# exactly-one count, or a re-arm re-added inside the gate would satisfy
	@# an order check that only looked at the first match.
	@$(CC) -fpreprocessed -E $(FW_POWER_SRC) 2>/dev/null \
	   | awk '/^static void Power_HandleStandbyState\(void\)/{f=1} f{print} f&&/^\}/{exit}' \
	   > /tmp/.p1092f.$$$$; \
	 test -s /tmp/.p1092f.$$$$ \
	  || { echo "ERROR: could not extract Power_HandleStandbyState from"; \
	       echo "       $(FW_POWER_SRC) (#1092 r4) -- this pin measures nothing."; \
	       rm -f /tmp/.p1092f.$$$$; exit 1; }; \
	 n=`grep -c 'autoPromotedThisVbusSession = false' /tmp/.p1092f.$$$$`; \
	 test "$$n" = "1" \
	  || { echo "ERROR: expected exactly ONE re-arm of the AUTOOn latch in"; \
	       echo "       Power_HandleStandbyState, found $$n (#1092 r4). Two"; \
	       echo "       re-arms let one sit inside the auto-promote gate --"; \
	       echo "       where a pending DO_POWER_DOWN makes it unreachable --"; \
	       echo "       while the order check below still passes on the other."; \
	       rm -f /tmp/.p1092f.$$$$; exit 1; }; \
	 r=`grep -n 'autoPromotedThisVbusSession = false' /tmp/.p1092f.$$$$ | cut -d: -f1`; \
	 g=`grep -n 'autoPowerOnUsb &&' /tmp/.p1092f.$$$$ | head -1 | cut -d: -f1`; \
	 v=`grep -n 'Power_RefreshVbusFromPhy' /tmp/.p1092f.$$$$ | head -1 | cut -d: -f1`; \
	 test -n "$$g" && test -n "$$v" \
	  || { echo "ERROR: Power_HandleStandbyState no longer contains the"; \
	       echo "       auto-promote gate and/or a Power_RefreshVbusFromPhy()"; \
	       echo "       entry refresh (#1092 r4b). The refresh must be the"; \
	       echo "       PHY-ONLY helper: the full Power_UpdateStatusFromGPIO()"; \
	       echo "       reaches BQ24297_Read_I2C and must never precede"; \
	       echo "       Power_Down() -- see PIN 7."; \
	       rm -f /tmp/.p1092f.$$$$; exit 1; }; \
	 test "$$r" -lt "$$g" \
	  || { echo "ERROR: the AUTOOn latch re-arm is INSIDE the auto-promote"; \
	       echo "       gate again (#1092 r4: line $$r vs gate $$g). That gate"; \
	       echo "       requires requestedPowerState == NO_CHANGE, so on the"; \
	       echo "       shutdown pass -- where the request is still pending,"; \
	       echo "       because PIN 1 forbids the early clear -- the re-arm"; \
	       echo "       never runs. A battery-only long-press held until USB"; \
	       echo "       arrives then strands the board in STANDBY for ever."; \
	       echo "       A latch set by a press must be cleared by the FIRST"; \
	       echo "       observation of VBUS absent, whichever pass makes it."; \
	       rm -f /tmp/.p1092f.$$$$; exit 1; }; \
	 test "$$v" -lt "$$r" \
	  || { echo "ERROR: Power_HandleStandbyState decides the latch re-arm"; \
	       echo "       before refreshing VBUS (#1092 r4: refresh $$v vs"; \
	       echo "       re-arm $$r). The re-arm would then read a CACHED"; \
	       echo "       pgStat, and a stale FALSE and a truthful FALSE are"; \
	       echo "       indistinguishable from the cache while demanding"; \
	       echo "       OPPOSITE actions: the stale one must not clear the"; \
	       echo "       latch (r2 residual), the truthful one must (r3"; \
	       echo "       regression). The fresh PHY read is what makes the"; \
	       echo "       discriminator sound; no predicate over the cache can."; \
	       echo "       It must be Power_RefreshVbusFromPhy(), not the full"; \
	       echo "       status refresh -- that one does I2C (PIN 7)."; \
	       rm -f /tmp/.p1092f.$$$$; exit 1; }; \
	 rm -f /tmp/.p1092f.$$$$
	@# PIN 7 -- r4b: nothing that can block unboundedly may run on the
	@# shutdown pass before Power_Down(). A CALL-GRAPH pin, not a grep: r4
	@# hoisted Power_UpdateStatusFromGPIO() to the handler's entry for a fresh
	@# VBUS reading, and that put BQ24297_Read_I2C(REG08) -- I2C mutex with
	@# portMAX_DELAY, then a blocking transfer -- ahead of the power-down, so a
	@# stuck bus would leave the rails and the MCU self-hold ON. The function's
	@# NAME gives none of that away; the I2C is two calls down, which is why
	@# this derives the dangerous set from the callees transitively.
	@# Its own self-test runs FIRST, so a pin that has stopped working cannot
	@# report a pass -- including the arm that proves it accepts main's shape
	@# (an unconditional blocking call AFTER Power_Down is fine).
	@$(PYTHON) $(PIN1092_I2C) --self-test >/dev/null \
	  || { echo "ERROR: $(PIN1092_I2C) --self-test FAILED. The #1092 r4b"; \
	       echo "       blocking-call pin is broken, so its verdict on the"; \
	       echo "       firmware below would be meaningless. Fix the pin."; \
	       $(PYTHON) $(PIN1092_I2C) --self-test; exit 1; }
	@$(PYTHON) $(PIN1092_I2C) --power-src $(FW_POWER_SRC) --bq-src $(FW_BQ_SRC)
	$(CC) $(CFLAGS) -o $(BUTTONLATCH_BIN) test_1092_button_poweroff_latch.c


# =====================================================================
# #1201: StopRequestedSince() -- the ONE stop-request predicate.
#
# TWO INSTRUMENTS, because the property splits in two and one tool cannot do
# both halves honestly:
#
#   $(STOP1201_BIN)  compiles the REAL predicate, spliced verbatim out of
#                    SCPIInterface.c, and tests its LOGIC -- in particular the
#                    claim that each of its three terms covers a case the other
#                    two cannot, which until #1201 was asserted in prose in
#                    three separate places because the test was copy-pasted.
#                    ⭐ Not a model. Almost every other SCPIInterface.c test
#                    here has to be one (the file is 10,000+ lines and pulls in
#                    FreeRTOS, Harmony, the WINC driver, nanopb and libscpi, so
#                    it is not host-includable); this predicate is six lines
#                    over two file-scope globals with no includes of its own, so
#                    it escapes that and is tested as itself.
#
#   $(PIN1201)       checks the WIRING, which no host test can see: that the
#                    predicate takes no critical section of its own, that all
#                    four call sites ask it rather than re-typing the three
#                    terms, and -- the complement, because it is the easy wrong
#                    fix -- that the two PIN sites still read the globals
#                    directly, since pinning is not the predicate.
#
# Its own --self-test runs FIRST, so a pin that has stopped working cannot
# report a pass. Ten arms, three of which exist only to prove the comment
# stripper is not the weak link: the source prose around this fix names every
# identifier the checks look for, so a raw grep would be satisfied by the
# paragraphs EXPLAINING the fix rather than by the fix. That is the failure mode
# this directory has hit most often.
#
# $(RECIPES) is in the prerequisites because a guard re-run only when its
# SUBJECT changes is not re-run when the GUARD changes.
STOP1201_BIN := run_1201_tests
STOP1201_GEN := gen_1201_stop_predicate.h
STOP1201_SRC := ../../firmware/src/services/SCPI/SCPIInterface.c
PIN1201      := check_1201_predicate_wiring.py

$(STOP1201_BIN): test_1201_stop_requested_since.c test_framework.h \
                 $(STOP1201_SRC) $(PIN1201) $(RECIPES)
	@$(PYTHON) $(PIN1201) --self-test >/dev/null \
	  || { echo "ERROR: $(PIN1201) --self-test FAILED, so its verdict on the"; \
	       echo "       firmware below would be meaningless. Fix the pin"; \
	       echo "       before reading anything it says about #1201."; \
	       $(PYTHON) $(PIN1201) --self-test; exit 1; }
	@$(PYTHON) $(PIN1201) --src $(STOP1201_SRC)
	@# Splice the REAL predicate. The range is its signature line through the
	@# next line starting in column 0 with '}', i.e. the whole function. The
	@# bound is deliberately LOOSE: a tight line count would fail the BUILD on
	@# the very source changes this binary is meant to catch by RUNNING the
	@# code, turning a behavioural verdict back into a text-shape one (the
	@# #981 lesson, which cost two review rounds there).
	@sed -n '/^static inline bool StopRequestedSince(uint32_t pinnedGen, bool pinnedActive,/,/^}/p' \
	     $(STOP1201_SRC) | tr -d '\r' > $(STOP1201_GEN)
	@lines=`wc -l < $(STOP1201_GEN) | tr -d ' '`; \
	 last=`tail -1 $(STOP1201_GEN) | tr -d '[:space:]'`; \
	 test "$$lines" -ge 4 && test "$$lines" -le 40 && test "$$last" = "}" \
	  || { echo "ERROR: could not splice StopRequestedSince() out of"; \
	       echo "       $(STOP1201_SRC): got $$lines line(s) ending in '$$last'."; \
	       echo "       0 lines means the signature was reworded or is no"; \
	       echo "       longer at column 0; a run to EOF means its closing"; \
	       echo "       brace left column 0. Either way"; \
	       echo "       test_1201_stop_requested_since.c would compile against"; \
	       echo "       nothing, and a test that tests nothing must not pass."; \
	       rm -f $(STOP1201_GEN); exit 1; }
	$(CC) $(CFLAGS) -o $(STOP1201_BIN) test_1201_stop_requested_since.c

# #1504: SYST:STR:BENCHmark 2 forces the midscale test pattern when none is
# set, and before #1504 BENCHmark 0 never cleared it, so later sessions
# recorded synthetic data unmarked.
#   $(BENCH1504_BIN)  compiles the REAL test-mode block of streaming.c,
#                     spliced verbatim from its BEGIN marker to its END marker
#                     into $(BENCH1504_GEN), and runs the rule against it.
#   $(PIN1504)        pins the wiring the binary cannot see: no SCPI path
#                     restores through the two setters, both save sites
#                     restore on every exit, boot clears the flag, the block
#                     holds all six functions, and the test's struct matches
#                     streaming.h. Its --self-test runs its mutants first.
BENCH1504_BIN := run_1504_tests
BENCH1504_GEN := gen_1504_test_mode.h
BENCH1504_SRC := ../../firmware/src/services/streaming.c
PIN1504       := check_1504_test_mode_wiring.py

$(BENCH1504_BIN): test_1504_bench_forced_pattern.c test_framework.h $(BENCH1504_SRC) \
                  ../../firmware/src/services/streaming.h \
                  ../../firmware/src/services/SCPI/SCPIInterface.c $(PIN1504) $(RECIPES)
	@$(PYTHON) $(PIN1504) --self-test >/dev/null \
	  || { echo "ERROR: $(PIN1504) --self-test FAILED, so its verdict on the"; \
	       echo "       #1504 wiring cannot be trusted:"; \
	       $(PYTHON) $(PIN1504) --self-test; exit 1; }
	@$(PYTHON) $(PIN1504)
	@# Splice the block between its markers. The bound is LOOSE on purpose
	@# (the #981 lesson): a tight line count would fail the BUILD on the very
	@# source changes this binary exists to catch by RUNNING them.
	@sed -n '/^\/\* #1504 TEST-MODE BLOCK BEGIN\./,/^\/\* #1504 TEST-MODE BLOCK END \*\//p' \
	     $(BENCH1504_SRC) | tr -d '\r' > $(BENCH1504_GEN)
	@lines=`wc -l < $(BENCH1504_GEN) | tr -d ' '`; \
	 test "$$lines" -ge 20 && test "$$lines" -le 400 \
	   && grep -q 'void Streaming_SetBenchmarkMode(' $(BENCH1504_GEN) \
	   && tail -1 $(BENCH1504_GEN) | grep -q 'TEST-MODE BLOCK END' \
	  || { echo "ERROR: could not splice the #1504 test-mode block out of"; \
	       echo "       $(BENCH1504_SRC): got $$lines line(s). A marker was"; \
	       echo "       reworded or left column 0, and a test that compiles"; \
	       echo "       against nothing must not pass."; \
	       rm -f $(BENCH1504_GEN); exit 1; }
	$(CC) $(CFLAGS) -o $(BENCH1504_BIN) test_1504_bench_forced_pattern.c

# #936: SYST:STOR:SD:BENCHmark must CHECK the arm's suspend-refusal. Like
# $(BENCH_BIN) and $(SUSPEND_BIN), SCPIStorageSD.c is not host-compilable
# (FreeRTOS + libscpi + Harmony + the board graph), so test_936 re-implements
# the refusal branch's SHAPE against mocks and carries its own negative
# control. A model is a COPY, so the model cannot be what makes this
# two-sided -- these two greps are. They read the REAL source and fail the
# BUILD, not just the test.
#
# ⛔ THE SYMBOL APPEARS IN THAT FUNCTION'S OWN PROSE, so a plain symbol grep
# is a PROXY and would be defeated exactly as $(BIN970)'s pin v1 was. Measured
# on this file: 4 raw matches at the pre-fix revision and 3 on main, against
# ONE real call site in both. So the pins ask the COMPILER to strip comments
# ($(CC) -fpreprocessed -E, which removes them without resolving any include)
# and flatten newlines before matching, per the mechanism that replaced the
# two hand-rolled regexes above.
#
#   1. The arm's return is NOT DISCARDED. A call site counts as discarded only
#      when there is nothing but whitespace between the previous `;{}` and the
#      call -- i.e. the statement IS the bare call. Requires ZERO. Measured:
#      4e5e5c592^ (pre-fix) scores 1 and FAILS the build; main scores 0.
#
#      ⛔ THE FIRST VERSION OF THIS PIN ASKED WHETHER THE CALL WAS PRECEDED BY
#      `=`, AND WOULD HAVE RED A CORRECT TREE. `if (!sd_card_manager_...(c))`
#      checks the return perfectly well and has no `=`, so inlining the call --
#      a legitimate refactor -- would have failed the build. Caught by asking
#      "could a CORRECT change break this pin?" before shipping it. The
#      whitespace-only form accepts all four shapes that check the return
#      (local, const local, inlined `if`, `== false`) and reds only the bare
#      statement, which is the actual defect.
#
#   2. The refusal is REPORTED. Pin 1 alone passes on a tree that checks the
#      return and then does nothing operator-visible with it. This pin requires
#      the refusal's log line to be present in the comment-stripped source.
#      Measured: main 1, pre-fix 0 -- so this pin is independently two-sided.
#
#      It deliberately pins the user-facing MESSAGE rather than the local
#      `benchArmed`. An earlier version counted references to that identifier
#      and required two, which breaks on the inlined shape above (no local at
#      all, zero references) -- the same false-alarm trap as pin 1 v1, one line
#      apart. A log string is behaviour, and this one is the only channel an
#      operator has for distinguishing "the SD task is not running" from "your
#      card is incompatible", which is the entire point of #936.
#
$(ARMREFUSE_BIN): test_936_bench_arm_refusal.c test_framework.h $(SD_BENCH_SRC) $(RECIPES)
	@discarded=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null \
	   | tr '\n' ' ' \
	   | grep -coE '[;{}][[:space:]]*sd_card_manager_UpdateSettingsForPlainWrite[[:space:]]*\(' \
	   || true`; \
	if [ "$$discarded" != "0" ]; then \
	   echo "FAIL: #936 pin 1 -- SCPIStorageSD.c has $$discarded call site(s) of"; \
	   echo "      sd_card_manager_UpdateSettingsForPlainWrite() reached as a BARE"; \
	   echo "      STATEMENT, so its return is discarded. That is the pre-#936 shape:"; \
	   echo "      the arm can be refused by the #589 suspend gate, and an unchecked"; \
	   echo "      refusal falls into the file-ready wait loop, burns its whole"; \
	   echo "      timeout, and then blames the CARD for an SD task that was never"; \
	   echo "      running. Checking the return in an if() is fine; dropping it is not."; \
	   echo "      test_936_bench_arm_refusal.c models the required shape; read both."; \
	   exit 1; \
	fi
	@reported=`$(CC) -fpreprocessed -E $(SD_BENCH_SRC) 2>/dev/null \
	   | grep -c 'SD:BENCH - could not arm the operation' || true`; \
	if [ "$$reported" -lt 1 ]; then \
	   echo "FAIL: #936 pin 2 -- the refused arm is no longer REPORTED."; \
	   echo "      SCPIStorageSD.c has no \"SD:BENCH - could not arm the operation\""; \
	   echo "      log line. Pin 1 only proves the return is not thrown away; this"; \
	   echo "      one proves an operator can still tell \"the SD task is not"; \
	   echo "      running\" from \"your card is incompatible\", which is what #936"; \
	   echo "      exists to make distinguishable."; \
	   exit 1; \
	fi
	$(CC) $(CFLAGS) -o $(ARMREFUSE_BIN) test_936_bench_arm_refusal.c

# #1160: does a REFUSED SD arm EXIT the handler? Compiles and RUNS the real text
# of every arm site (six handlers whole, the SD:BENCHmark and SYST:STR:START arms
# as slices) against host stand-ins, then proves the cases can fail by running the
# four unchecked shapes (bare call, (void) cast, captured-never-tested, guard whose
# branch does not exit) as mutants of each site. See check_1160_arm_exit.py -- the
# extraction, the mutants and the per-region sha256 drift pin all live there, so
# there is ONE extraction rule and it fails loudly (exit 2 = REFUSED, never a pass).
ARMEXIT_BIN := run_1160_tests
# fw#1265: defined HERE, ahead of its first use as a prerequisite (see the
# README on why a later definition would silently drop the dependency). The
# #1160 scaffold includes this header for the handler's tag parser.
SDGETFRAME_HDR := ../../firmware/src/services/sd_card_services/sd_get_frame.h
$(ARMEXIT_BIN): check_1160_arm_exit.py test_1160_sd_arm_exit.scaffold.c ../../firmware/src/Util/SdReplyFraming.h test_framework.h hash_function.py $(CDEF) $(SD_BENCH_SRC) $(SCPI_INTERFACE_SRC) $(RECIPES) $(SDGETFRAME_HDR)
	python3 check_1160_arm_exit.py --out $(ARMEXIT_BIN)

# fw#1265: the TAGGED SD:GET. Two binaries, both published only after every one
# of their mutants is killed (a case that cannot fail is not a case).
#  - SDGETFRAME_BIN: the REAL sd_get_frame.h (header-only, no firmware
#    dependencies) driven by a scripted file and transport: header and block
#    framing, exact length, zero padding on a short read ending
#    `FAILED read <k>`, `FAILED size <k>` on a size change, the OK path, the
#    open/buffer failures, abort, a transport that stops, and tag parsing (0,
#    negative, malformed, out of range). check_1265_mutants.py recompiles it
#    against 16 mutants of the header.
#  - SDGETHANDLER_BIN: the REAL text of SCPI_StorageSDGetData, extracted from
#    SCPIStorageSD.c, against host stand-ins: the tag at the command boundary,
#    absent = untagged, tag 0 a real tag, the tagged-GET refusal while a stream
#    runs (no claim, no arm), an untagged GET during a stream unchanged.
#    10 mutants of the handler text.
# Neither covers the SD task's glue in sd_card_manager.c (FreeRTOS + FatFs); the
# untagged statements there are unchanged, and the diff shows it.
SDGETFRAME_BIN := run_1265_frame_tests
SDGETHANDLER_BIN := run_1265_handler_tests
$(SDGETFRAME_BIN): check_1265_mutants.py test_1265_sd_get_frame.c test_framework.h $(SDGETFRAME_HDR) $(RECIPES)
	python3 check_1265_mutants.py --out $(SDGETFRAME_BIN)
$(SDGETHANDLER_BIN): check_1265_sd_get_handler.py test_1265_sd_get_handler.scaffold.c test_framework.h hash_function.py $(CDEF) $(SD_BENCH_SRC) $(SDGETFRAME_HDR) $(RECIPES)
	python3 check_1265_sd_get_handler.py --out $(SDGETHANDLER_BIN)

# fw#1265 round 2: the same handler text behind the REAL libscpi lexer and
# parser. The stand-in SCPI_Parameter above replays what libscpi's source says;
# it could not show that a trailing comma (`"f.csv",5,`) collapses the whole
# parameter list so that both optional reads report "absent" (the r1 audit
# finding). This binary feeds LITERAL lines through SCPI_Input -> SCPI_Parse
# (LIBSCPI_SRCS, the list and the defines SCPI999_BIN uses) and observes what
# the handler arms. check_1265_sd_get_parse.py publishes it only after all of
# its mutants are killed.
SDGETPARSE_BIN := run_1265_parse_tests
$(SDGETPARSE_BIN): check_1265_sd_get_parse.py test_1265_sd_get_parse.scaffold.c test_framework.h hash_function.py $(CDEF) $(SD_BENCH_SRC) $(SDGETFRAME_HDR) $(LIBSCPI_SRCS) $(LIBSCPI_HDRS) $(RECIPES) $(SCPI_DISPATCH_STUB)
	python3 check_1265_sd_get_parse.py --out $(SDGETPARSE_BIN)

# fw#1777: SD:GET, SD:CRC and SD:DELete resolve "<dir>/<name>" against the live
# SD:DIRectory before they claim; a directory write from the other transport in
# that gap made the op act on the same name in the NEW directory (a DELete of a
# file nobody named, answered OK). The REAL handlers, SD_ResolveOperand, the
# claim helpers and sd_card_manager.c's sd_OperandPath, extracted verbatim; the
# TryClaim stand-in lands the directory write just before granting the claim.
# check_1777_operand_dir_race.py publishes the binary only after every mutant is
# killed; `--must-fail-on <rev>` shows the race reproducing before the fix.
OPDIR1777_BIN := run_1777_operand_dir_race_tests
OPDIR1777_MGR := ../../firmware/src/services/sd_card_services/sd_card_manager.c
$(OPDIR1777_BIN): check_1777_operand_dir_race.py test_1777_operand_dir_race.scaffold.c test_framework.h hash_function.py $(CDEF) $(SD_BENCH_SRC) $(OPDIR1777_MGR) $(SDGETFRAME_HDR) ../../firmware/src/Util/SdOperand.h $(RECIPES)
	python3 check_1777_operand_dir_race.py --out $(OPDIR1777_BIN)

# #1395: LAN:PASs and LAN:SSID refuse a value they must not stage -- a WPA
# passphrase under 8 characters, a 64-character key that is not hex, a second
# parameter -- BEFORE staging it, so SAVE/APPLY never see it. The REAL setters
# (extracted verbatim from SCPILAN.c) behind the REAL libscpi, fed LITERAL
# lines, the fw#1265 parse-test pattern. The WINC bounds are read from the
# vendor headers named below, so each is a prerequisite. check_1395_lan_cred.py
# publishes the binary only after every mutant of the setter text is killed.
LANCRED1395_BIN := run_1395_lan_cred_tests
LANCRED1395_SRC := ../../firmware/src/services/SCPI/SCPILAN.c
LANCRED1395_HDRS := ../../firmware/src/config/default/driver/winc/include/wdrv_winc_common.h \
                    ../../firmware/src/config/default/driver/winc/include/drv/driver/m2m_types.h
$(LANCRED1395_BIN): check_1395_lan_cred.py test_1395_lan_cred.scaffold.c test_framework.h hash_function.py $(CDEF) $(LANCRED1395_SRC) $(LANCRED1395_HDRS) $(LIBSCPI_SRCS) $(LIBSCPI_HDRS) $(RECIPES) $(SCPI_DISPATCH_STUB)
	python3 check_1395_lan_cred.py --out $(LANCRED1395_BIN)

# fw#1073 (PR #1406): the four guards for a TCP client closed while its chunk
# still runs -- the backlog drop, the issuer-gated writes, the partial-line
# reset and SCPI_DispatchEnter's refusal -- run as their REAL text against host
# stand-ins, one close injected at an exact point per case. On the device the
# refusal masks the others, so this is where each is shown alone.
# #1428 r4: also the receive re-arm mailbox (WifiTask requests, the WINC task
# arms), the idle gate's no-pacing rule for a pending re-arm, and a structural
# pin that recv() on the client socket has no caller outside the WINC task --
# which reads every firmware .c, hence the wider dependency list.
TCPISSUER1073_BIN := run_1073_tcp_issuer_tests
TCPISSUER1073_SRCS := ../../firmware/src/services/wifi_services/wifi_tcp_server.c \
                      ../../firmware/src/services/SCPI/SCPIInterface.c \
                      ../../firmware/src/app_freertos.c \
                      ../../firmware/src/config/default/tasks.c \
                      ../../firmware/src/config/default/driver/winc/wdrv_winc.c \
                      $(shell find ../../firmware/src -name '*.c' -not -path '*/driver/winc/*' -not -path '*/third_party/*' -not -path '*/libraries/*')
# #1401: the scaffold includes the real SCPIGateValue.h for the
# parameter-count predicate SCPI_DispatchEnter now calls.
# Defined here, before its first use: make expands a prerequisite list when it
# READS the rule, so a later definition would leave this one empty.
GATEVALUE1401_HDR := ../../firmware/src/services/SCPI/SCPIGateValue.h
$(TCPISSUER1073_BIN): check_1073_tcp_issuer.py test_1073_tcp_issuer.scaffold.c ../../firmware/src/Util/SdReplyFraming.h test_framework.h hash_function.py $(CDEF) $(TCPISSUER1073_SRCS) $(GATEVALUE1401_HDR) $(RECIPES)
	python3 check_1073_tcp_issuer.py --out $(TCPISSUER1073_BIN)

# fw#1410: a socket the WINC accepts under the number the server still holds
# means the held connection is gone at the chip, so it is adopted without
# shutdown() instead of refused; since #1790 an adoption is closed when a
# receive was still outstanding at the accept, or when its first reply is the
# old client's data. check_1410 runs the REAL admission decision
# (wifi_tcp_server_AdmitAccepted) against stand-ins with its mutants and pins
# the accept and receive handlers' calls. test_1410 drives the REAL socket.c accept
# handler: a reused entry whose recv() was outstanding must still arm one
# (fails on the vendor file, which never clears bIsRecvPending on accept).
ADMIT1410_BIN := run_1410_admit_tests
ADMIT1410_SRCS := ../../firmware/src/services/wifi_services/wifi_tcp_server.c \
                  ../../firmware/src/services/wifi_services/wifi_manager.c
$(ADMIT1410_BIN): check_1410_same_number_accept.py test_1410_same_number_accept.scaffold.c test_framework.h hash_function.py $(CDEF) $(ADMIT1410_SRCS) $(RECIPES)
	python3 check_1410_same_number_accept.py --out $(ADMIT1410_BIN)

# fw#1410: test_1410_accept_recv_pending (the real socket.c) is defined below the
# #881 SPI rules, after HIF881_DIR/HIF881_INC exist.

# #1401: a program unit with more parameters than its row's SCPI_MAXP(n) is
# refused BEFORE its callback runs. The REAL SCPI_DispatchUncounted / Enter /
# Exit (extracted verbatim from SCPIInterface.c) and the whole of
# SCPIGateValue.h behind the REAL libscpi -- no dispatch pass-through, the
# hooks are the subject -- fed LITERAL lines, the fw#1265 parse-test pattern.
# Covers the refusal's order against the mid-stream gate and that a maximum in
# .tag changes no gate decision. check_1401_param_bound.py publishes the binary
# only after every mutant (12) is killed.
PARAMBOUND1401_BIN := run_1401_param_bound_tests
$(PARAMBOUND1401_BIN): check_1401_param_bound.py test_1401_param_bound.scaffold.c test_framework.h hash_function.py $(CDEF) $(SCPI_IFACE_SRC) $(GATEVALUE1401_HDR) $(LIBSCPI_SRCS) $(LIBSCPI_HDRS) $(RECIPES)
	python3 check_1401_param_bound.py --out $(PARAMBOUND1401_BIN)

# fw#1265 round 4: a TAGGED SD:GET arms as PENDING and the issuing transport
# starts it when its command LINE has ended, so the header cannot land inside
# the line's own output (the r3 audit's prompt-inside-the-block finding). Two
# halves, both in the handler/parse binaries above (the pending record, the
# release and every resolve path, with compound lines through the real libscpi
# parser), and this one: the REAL microrl.c, whose order (execute, the prompt,
# line_done) and once-per-line behaviour the release depends on, plus the
# registration in each transport. check_1265_microrl.py reads microrl.c/.h,
# config.h, UsbCdc.c and wifi_tcp_server.c, so each is a prerequisite.
MICRORL_SRC_DIR := ../../firmware/src/libraries/microrl/src
MICRORL1265_BIN := run_1265_microrl_tests
$(MICRORL1265_BIN): check_1265_microrl.py test_1265_microrl_line_done.c test_framework.h hash_function.py $(CDEF) $(MICRORL_SRC_DIR)/microrl.c $(MICRORL_SRC_DIR)/microrl.h $(MICRORL_SRC_DIR)/config.h ../../firmware/src/services/UsbCdc/UsbCdc.c ../../firmware/src/services/wifi_services/wifi_tcp_server.c $(RECIPES)
	python3 check_1265_microrl.py --out $(MICRORL1265_BIN)

# #1248: SYSTem:LOG? must not lose a record to a short write. Two layers of
# REAL code: LogRing.h is included unchanged, and LogMessageDump is spliced
# out of Logger.c (not host-includable: FreeRTOS + libscpi + xc.h) and compiled
# against test_1248_log_ring.c's prelude -- a stub transport and mutex, and a
# counting Logger_ResetOneShots -- so "a short write keeps the record" and
# "one-shots reset only on a complete dump" run against the shipped function.
# Both sizes are read out of Logger.h, never hand-copied: the 64/64 case is the
# one the coordinator asked for, and a stale capacity would test another ring.
LOGRING1248_BIN := run_1248_tests
LOGRING1248_GEN := gen_1248_log_dump.h
LOGGER_SRC      := ../../firmware/src/Util/Logger.c
LOG_MAX_ENTRIES := $(shell sed -n 's/^[[:space:]]*#define[[:space:]]\{1,\}LOG_MAX_ENTRY_COUNT[[:space:]]\{1,\}\([0-9]\{1,\}\).*/\1/p' ../../firmware/src/Util/Logger.h | head -1)

$(LOGRING1248_BIN): test_1248_log_ring.c test_framework.h $(FW_UTIL)/LogRing.h \
                    $(LOGGER_SRC) $(LOGGER_HDR) $(RECIPES)
	@test -n '$(LOG_MAX_ENTRIES)' && test -n '$(LOG_MSG_SIZE)' \
	  || { echo "ERROR: could not read LOG_MAX_ENTRY_COUNT / LOG_MESSAGE_SIZE"; \
	       echo "       out of Logger.h; test_1248 would size the ring wrong."; \
	       exit 1; }
	@sed -n '/^bool LogMessageDump(scpi_t \* context) {/,/^}/p' $(LOGGER_SRC) \
	     | tr -d '\r' > $(LOGRING1248_GEN)
	@lines=`wc -l < $(LOGRING1248_GEN) | tr -d ' '`; \
	 last=`tail -1 $(LOGRING1248_GEN) | tr -d '[:space:]'`; \
	 test "$$lines" -ge 10 && test "$$lines" -le 120 && test "$$last" = "}" \
	  || { echo "ERROR: could not splice LogMessageDump() out of"; \
	       echo "       $(LOGGER_SRC): got $$lines line(s) ending in '$$last'."; \
	       echo "       Its signature was reworded or left column 0; a test"; \
	       echo "       that compiles against nothing must not pass."; \
	       rm -f $(LOGRING1248_GEN); exit 1; }
	$(CC) $(CFLAGS) -I$(FW_UTIL) -DLOG_MAX_ENTRY_COUNT=$(LOG_MAX_ENTRIES) \
	      -DLOG_MESSAGE_SIZE=$(LOG_MSG_SIZE) -o $(LOGRING1248_BIN) test_1248_log_ring.c

# #881: a WINC message the host cannot read or parse must still get RX done,
# or the WINC goes silent until reset. Builds the REAL m2m_hif.c (included
# into the test, because its register addresses are file-private) against a
# fake WINC register file. Stubs in stubs/hif_881 replace OSAL, Logger and the
# Harmony definitions.h that wdrv_winc_debug.h would otherwise pull in.
HIF881_BIN  := run_881_tests
HIF881_DIR  := ../../firmware/src/config/default/driver/winc
HIF881_INC  := -Istubs/hif_881 -Istubs/sdspi_1217 -I$(HIF881_DIR)/drv/driver \
               $(addprefix -I,$(shell find $(HIF881_DIR)/include -type d))
$(HIF881_BIN): test_881_hif_rx_done.c test_framework.h $(HIF881_DIR)/drv/driver/m2m_hif.c \
               stubs/hif_881/osal/osal.h stubs/hif_881/Util/Logger.h stubs/hif_881/definitions.h
	$(CC) $(CFLAGS) $(HIF881_INC) -o $@ test_881_hif_rx_done.c

# #881 (codex r4 on #1259): the same RX done, through the REAL layers above and
# below m2m_hif.c -- nmbus.c, nmspi.c (whose retry loop resends a write whose
# response was lost) and socket.c (which drops the app callback when
# hif_receive() fails). The fake sits at WDRV_WINC_SPISend/Receive and plays
# the WINC's side of the SPI protocol. stubs/hif_881_spi replaces the two
# Harmony headers nmspi.c includes.
HIF881SPI_BIN := run_881_spi_tests
HIF881SPI_SRC := $(addprefix $(HIF881_DIR)/drv/,driver/m2m_hif.c driver/nmbus.c driver/nmspi.c socket/socket.c)
$(HIF881SPI_BIN): test_881_spi_socket.c test_framework.h $(HIF881SPI_SRC) \
                  stubs/hif_881/osal/osal.h stubs/hif_881/Util/Logger.h stubs/hif_881/definitions.h \
                  stubs/hif_881_spi/wdrv_winc_common.h stubs/hif_881_spi/wdrv_winc_spi.h
	$(CC) $(CFLAGS) -Istubs/hif_881_spi $(HIF881_INC) -I$(HIF881_DIR)/drv/socket -o $@ test_881_spi_socket.c

# #1592: the WINC TX buffer handshake (hif_send) through the same real HIF,
# bus and SPI layers, against a fake WINC with a pool of TX buffers: a lost
# SPI response must never make the host ask for, or hand back, a buffer twice.
HIF1592_BIN := run_1592_tests
$(HIF1592_BIN): test_1592_hif_send_grant.c test_framework.h \
                $(addprefix ../../firmware/src/config/default/driver/winc/drv/,driver/m2m_hif.c driver/nmbus.c driver/nmspi.c) \
                ../../firmware/src/Util/TestHooks.h stubs/hif_881/Util/TestHooks.h \
                stubs/hif_881/osal/osal.h stubs/hif_881/Util/Logger.h stubs/hif_881/definitions.h \
                stubs/hif_881_spi/wdrv_winc_common.h stubs/hif_881_spi/wdrv_winc_spi.h
	$(CC) $(CFLAGS) -Istubs/hif_881_spi $(HIF881_INC) -o $@ test_1592_hif_send_grant.c
	$(CC) $(CFLAGS) -DDAQIFI_HOOK_WINC_FAULT=0 -Istubs/hif_881_spi $(HIF881_INC) -o $@_nohook test_1592_hif_send_grant.c

# fw#1410: the REAL socket.c accept handler leaves a reused entry able to arm a
# recv() (see the ADMIT1410 comment above).
RECVPEND1410_BIN := run_1410_recv_pending_tests
$(RECVPEND1410_BIN): test_1410_accept_recv_pending.c test_framework.h $(HIF881_DIR)/drv/socket/socket.c \
                     stubs/hif_881/osal/osal.h stubs/hif_881/Util/Logger.h stubs/hif_881/definitions.h
	$(CC) $(CFLAGS) $(HIF881_INC) -I$(HIF881_DIR)/drv/socket -o $@ test_1410_accept_recv_pending.c

# #881 (codex r4/r5 on #1259): nothing may re-arm a WINC hard reset after
# LAN:POWer 0 -- not the HIF layer's reset request, not iperf2's auto-reset,
# not LAN:HRESet. wifi_manager.c and iperf2.c are not host-includable, so the
# functions involved are spliced out of BOTH (same technique as
# $(LOGRING1248_GEN)) -- including the real Iperf2_Stop()/MaybeAutoReset(),
# where the r5 finding lived -- and compiled against test_881_wifi_reset.c's
# prelude. Each must be found exactly once and end in a closing brace, or the
# build fails: a test that compiles against nothing must not pass.
WIFI881_BIN := run_881_wifi_tests
WIFI881_GEN := gen_881_wifi_reset.h
WIFI881_DEFS := gen_881_wifi_defs.h
IPERF2_SRC  := ../../firmware/src/services/wifi_services/iperf2/iperf2.c
WIFI881_FNS := 'static bool ArmHardResetForLocked(uint32_t delayMs) {' \
               'static bool ArmHardResetLocked(void) {' \
               'static void WincInitFaultEpisodeEndLocked(void) {' \
               'static bool MaybeResetWincForInitFault(void) {' \
               'static bool StandbyReinitRequestLocked(bool userEnabled) {' \
               'static hard_reset_result_t HardResetImpl(void) {' \
               'static void DeinitCommit(void) {' \
               'bool wifi_manager_Deinit() {' 'bool wifi_manager_PowerOff(void) {' \
               'bool wifi_manager_HardReset(void) {' 'static void MaybeResetWincForRxDone(void) {' \
               'static void ZeroGrantWindowRestart(void) {' \
               'static void MaybeResetWincForZeroGrants(void) {'
IPERF881_FNS := 'static void MaybeAutoReset(void) {' 'void Iperf2_Stop(void) {'
$(WIFI881_BIN): test_881_wifi_reset.c test_framework.h $(WIFI_MGR_SRC) $(IPERF2_SRC) $(RECIPES)
	@rm -f $(WIFI881_GEN) $(WIFI881_DEFS); \
	 splice() { src=$$1; f=$$2; \
	   n=`tr -d '\r' < $$src | grep -cxF "$$f"`; \
	   test "$$n" = 1 || { echo "ERROR: '$$f' found $$n time(s) in"; \
	     echo "       $$src; test_881_wifi_reset needs exactly one."; \
	     rm -f $(WIFI881_GEN) $(WIFI881_GEN).part; exit 1; }; \
	   tr -d '\r' < $$src \
	     | awk -v f="$$f" '$$0 == f { p = 1 } p { print } p && /^}/ { p = 0 }' > $(WIFI881_GEN).part; \
	   last=`tail -1 $(WIFI881_GEN).part | tr -d '[:space:]'`; \
	   test "$$last" = "}" || { echo "ERROR: '$$f' did not end in '}'"; \
	     rm -f $(WIFI881_GEN) $(WIFI881_GEN).part; exit 1; }; \
	   cat $(WIFI881_GEN).part >> $(WIFI881_GEN); }; \
	 for f in $(WIFI881_FNS); do splice $(WIFI_MGR_SRC) "$$f" || exit 1; done; \
	 for f in $(IPERF881_FNS); do splice $(IPERF2_SRC) "$$f" || exit 1; done; \
	 n=`tr -d '\r' < $(WIFI_MGR_SRC) | grep -cE '^#define WINC_ZERO_GRANT_[A-Z_]+ '`; \
	 test "$$n" = 6 || { echo "ERROR: the six #1592 WINC_ZERO_GRANT_* defines"; \
	   echo "       found $$n time(s) in $(WIFI_MGR_SRC); need exactly six."; \
	   rm -f $(WIFI881_GEN) $(WIFI881_GEN).part; exit 1; }; \
	 tr -d '\r' < $(WIFI_MGR_SRC) | grep -E '^#define WINC_ZERO_GRANT_[A-Z_]+ ' > $(WIFI881_DEFS); \
	 n=`tr -d '\r' < $(WIFI_MGR_SRC) | grep -cE '^#define WINC_INIT_FAULT_BACKOFF_M[AI][XN]_MS '`; \
	 test "$$n" = 2 || { echo "ERROR: the two #1602 WINC_INIT_FAULT_BACKOFF_* defines"; \
	   echo "       found $$n time(s) in $(WIFI_MGR_SRC); need exactly two."; \
	   rm -f $(WIFI881_GEN) $(WIFI881_DEFS) $(WIFI881_GEN).part; exit 1; }; \
	 tr -d '\r' < $(WIFI_MGR_SRC) | grep -E '^#define WINC_INIT_FAULT_BACKOFF_M[AI][XN]_MS ' >> $(WIFI881_DEFS); \
	 rm -f $(WIFI881_GEN).part
	$(CC) $(CFLAGS) -o $@ test_881_wifi_reset.c

# #1190 (fw#1334 audit r1): the crash-record reader reports a record only if its
# own snapshot validates. Compiles Util/CrashRecordCore.h unchanged and pins the
# critical-section shape of exceptions.c's reader and clear.
CRASH1190_BIN := run_1190_tests

$(CRASH1190_BIN): test_1190_crash_snapshot.c test_framework.h $(FW_UTIL)/CrashRecordCore.h \
                  $(FW_UTIL)/CrashRecord.h ../../firmware/src/config/default/exceptions.c $(RECIPES)
	$(CC) $(CFLAGS) -I$(FW_UTIL) -DEXCEPTIONS_C='"../../firmware/src/config/default/exceptions.c"' \
	      -o $@ test_1190_crash_snapshot.c

# #1187: the extension of a log filename comes from the LEAF only. The three
# functions are spliced out of the real sd_card_manager.c (same technique as
# $(WIFI881_BIN)); each must be found exactly once and end in a closing brace.
SDLEAF1187_BIN := run_1187_tests
SDLEAF1187_GEN := gen_1187_leaf.h
SDLEAF1187_FNS := 'static const char* sd_leafExtension(const char* path) {' \
                  'static void extractBaseFilename(const char* filename) {' \
                  'static void generateFilename(char* outPath, size_t maxLen, uint32_t counter,'
$(SDLEAF1187_BIN): test_1187_sd_leaf_extension.c test_framework.h $(SD_MGR_SRC) $(FW_UTIL)/SdManifest.h $(RECIPES)
	@rm -f $(SDLEAF1187_GEN); \
	 for f in $(SDLEAF1187_FNS); do \
	   n=`tr -d '\r' < $(SD_MGR_SRC) | grep -cxF "$$f"`; \
	   test "$$n" = 1 || { echo "ERROR: '$$f' found $$n time(s) in $(SD_MGR_SRC)"; rm -f $(SDLEAF1187_GEN); exit 1; }; \
	   tr -d '\r' < $(SD_MGR_SRC) \
	     | awk -v f="$$f" '$$0 == f { p = 1 } p { print } p && /^}/ { p = 0 }' > $(SDLEAF1187_GEN).part; \
	   last=`tail -1 $(SDLEAF1187_GEN).part | tr -d '[:space:]'`; \
	   test "$$last" = "}" || { echo "ERROR: '$$f' did not end in '}'"; rm -f $(SDLEAF1187_GEN) $(SDLEAF1187_GEN).part; exit 1; }; \
	   cat $(SDLEAF1187_GEN).part >> $(SDLEAF1187_GEN); \
	 done; rm -f $(SDLEAF1187_GEN).part
	$(CC) $(CFLAGS) -I$(FW_UTIL) -o $@ test_1187_sd_leaf_extension.c

# #62: PB streaming analog_in_data_mask (tag 76). The REAL
# encode_streaming_fields() and the PB_*/STREAMING_MSG_MAX_SIZE block are
# spliced verbatim out of NanoPB_Encoder.c and linked against the REAL nanopb
# encoder/decoder and the REAL generated DaqifiOutMessage.pb.c, so the test
# reads actual wire bytes. On a tree without the fix the splice still succeeds
# but the test does not compile (the new parameters and tag macro are absent).
#
# The mask itself is computed in Nanopb_EncodeStreamingFast, which needs the
# sample pool and FreeRTOS and so is not host-compilable. Two pins hold that
# call site still, scoped to that ONE function (a file-scoped grep would match
# the encode_streaming_fields definition and pass on a tree where the caller
# was reverted): it must capture the mask BEFORE the list returns to the pool
# and must pass it together with the enabled count (chCount).
PBMASK62_BIN := run_62_tests
PBMASK62_DEFS := gen_62_defs.h
PBMASK62_FIELDS := gen_62_fields.h
PBMASK62_SRC := ../../firmware/src/services/DaqifiPB/NanoPB_Encoder.c
PBMASK62_PB := ../../firmware/src/services/DaqifiPB/DaqifiOutMessage.pb.c
PBMASK62_NANOPB := ../../firmware/src/libraries/nanopb

$(PBMASK62_BIN): test_62_pb_analog_in_data_mask.c test_framework.h $(PBMASK62_SRC) \
                 $(PBMASK62_PB) ../../firmware/src/services/DaqifiPB/DaqifiOutMessage.pb.h \
                 $(PBMASK62_NANOPB)/pb_encode.c $(PBMASK62_NANOPB)/pb_decode.c \
                 $(PBMASK62_NANOPB)/pb_common.c $(RECIPES)
	@sed -n '/^#define PB_VARINT32_MAX/,/^)/p' $(PBMASK62_SRC) | tr -d '\r' > $(PBMASK62_DEFS)
	@sed -n '/^static bool encode_streaming_fields(/,/^}/p' $(PBMASK62_SRC) | tr -d '\r' > $(PBMASK62_FIELDS)
	@d=`wc -l < $(PBMASK62_DEFS) | tr -d ' '`; f=`wc -l < $(PBMASK62_FIELDS) | tr -d ' '`; \
	 lf=`tail -1 $(PBMASK62_FIELDS) | tr -d '[:space:]'`; \
	 if [ "$$d" -lt 8 ] || [ "$$d" -gt 40 ] || [ "$$f" -lt 20 ] || [ "$$f" -gt 200 ] || [ "$$lf" != "}" ]; then \
	   echo "ERROR: #62 -- could not splice the PB streaming encoder out of $(PBMASK62_SRC):"; \
	   echo "       defs block $$d line(s), encode_streaming_fields $$f line(s) ending in '$$lf'."; \
	   rm -f $(PBMASK62_DEFS) $(PBMASK62_FIELDS); exit 1; \
	 fi
	@fn=`sed -n '/^size_t Nanopb_EncodeStreamingFast(/,/^}/p' $(PBMASK62_SRC) | tr -d '\r'`; \
	 echo "$$fn" | grep -q 'validMaskForMsg, chCount' \
	   || { echo "ERROR: #62 -- Nanopb_EncodeStreamingFast no longer passes the valid mask and the"; \
	        echo "       enabled count (validMaskForMsg, chCount) to encode_streaming_msg_delimited."; exit 1; }; \
	 pool=`echo "$$fn" | grep -n 'AInSampleList_FreeToPool' | head -1 | cut -d: -f1`; \
	 cap=`echo "$$fn" | grep -n 'validMaskForMsg =' | head -1 | cut -d: -f1`; \
	 { [ -n "$$pool" ] && [ -n "$$cap" ] && [ "$$cap" -lt "$$pool" ]; } \
	   || { echo "ERROR: #62 -- validMaskForMsg must be captured BEFORE AInSampleList_FreeToPool"; \
	        echo "       (cap line '$$cap', pool-free line '$$pool')."; exit 1; }
	$(CC) $(CFLAGS) -I. -I../../firmware/src -I../../firmware/src/services/DaqifiPB -I$(PBMASK62_NANOPB) $(INCLUDES) -o $@ \
	  test_62_pb_analog_in_data_mask.c $(PBMASK62_PB) \
	  $(PBMASK62_NANOPB)/pb_encode.c $(PBMASK62_NANOPB)/pb_decode.c $(PBMASK62_NANOPB)/pb_common.c

# #1689: HELP's chunks are capped at SCPI_HELP_CHUNK_MAX so each one fits the
# smallest ring of either transport, and the REAL ExecWrite (wifi_tcp_server.c)
# starts a send on a refused write (drain-on-refusal). The REAL defines,
# asserts, ScpiHelpWrite, scpi_help_append and SCPI_Help are spliced out of
# SCPIInterface.c, and ExecWrite out of wifi_tcp_server.c, and run against a
# model of each transport's drain rule; the ring floors come from the REAL
# StreamingBufferPool.h, the WiFi sizes from the REAL wifi_tcp_server.h. See
# test_1689_help_chunk_cap.c. HELP1689_SRC / HELP1689_WSRC are overridable so
# a mutant run can point them at a broken copy.
HELP1689_BIN := run_1689_help_chunk_cap_tests
HELP1689_SRC ?= ../../firmware/src/services/SCPI/SCPIInterface.c
HELP1689_HDR := ../../firmware/src/services/SCPI/SCPIInterface.h
HELP1689_WSRC ?= ../../firmware/src/services/wifi_services/wifi_tcp_server.c
HELP1689_WHDR := ../../firmware/src/services/wifi_services/wifi_tcp_server.h
HELP1689_SOCK := ../../firmware/src/config/default/driver/winc/include/drv/socket/socket.h
$(HELP1689_BIN): test_1689_help_chunk_cap.c test_framework.h $(HELP1689_SRC) $(HELP1689_HDR) \
                 $(HELP1689_WSRC) $(HELP1689_WHDR) $(HELP1689_SOCK) \
                 $(FW_UTIL)/StreamingBufferPool.h ../../firmware/src/services/SCPI/ScpiBoundedWrite.h \
                 $(RECIPES)
	@{ tr -d '\r' < $(HELP1689_SOCK) | grep -E '^#define SOCKET_BUFFER_MAX_LENGTH[[:space:]]'; \
	   tr -d '\r' < $(HELP1689_WHDR) | grep -E '^#define (WIFI_WBUFFER_SIZE|WIFI_TCP_MAX_IN_FLIGHT) '; \
	 } > gen_1689_wifi.h; \
	 [ "`wc -l < gen_1689_wifi.h | tr -d ' '`" = 3 ] \
	  || { echo "ERROR: #1689 -- expected one each of SOCKET_BUFFER_MAX_LENGTH ($(HELP1689_SOCK)),"; \
	       echo "       WIFI_WBUFFER_SIZE and WIFI_TCP_MAX_IN_FLIGHT ($(HELP1689_WHDR))."; \
	       rm -f gen_1689_wifi.h; exit 1; }; \
	 [ "`tr -d '\r' < $(HELP1689_WSRC) | grep -cF 'bool shouldFlush = (bytesInBuffer > (WIFI_WBUFFER_SIZE * 3 / 10));'`" = 1 ] \
	  || { echo "ERROR: #1689 -- WriteBufferChecked no longer flushes at WIFI_WBUFFER_SIZE*3/10, the"; \
	       echo "       threshold test_1689_help_chunk_cap.c models ($(HELP1689_WSRC))."; \
	       rm -f gen_1689_wifi.h; exit 1; }; \
	 tr -d '\r' < $(HELP1689_WSRC) \
	   | awk 'index($$0, "static size_t ExecWrite(") == 1 { p = 1 } p { print } p && /^}/ { exit }' \
	   > gen_1689_execwrite.h; \
	 [ "`grep -c 'static size_t ExecWrite(' gen_1689_execwrite.h`" = 1 ] && [ "`tail -1 gen_1689_execwrite.h`" = "}" ] \
	  || { echo "ERROR: #1689 -- could not splice ExecWrite() out of $(HELP1689_WSRC)."; \
	       rm -f gen_1689_execwrite.h; exit 1; }
	@tr -d '\r' < $(HELP1689_HDR) | grep -E '^[[:space:]]*#define SCPI_RESPONSE_BUF_SIZE ' > gen_1689_bufsize.h; \
	 [ "`wc -l < gen_1689_bufsize.h | tr -d ' '`" = 1 ] \
	  || { echo "ERROR: #1689 -- SCPI_RESPONSE_BUF_SIZE is not defined exactly once in $(HELP1689_HDR)."; \
	       rm -f gen_1689_bufsize.h; exit 1; }
	@tr -d '\r' < $(HELP1689_SRC) \
	  | awk '/^#define SCPI_HELP_WRITE_BUDGET_MS / {p=1} /^\/\* #1004: self-gating transport write/ {exit} p {print}' \
	  > gen_1689_help.h; \
	 a=`grep -c '^_Static_assert(SCPI_HELP_CHUNK_MAX <= ' gen_1689_help.h`; \
	 w=`grep -c '^_Static_assert(SCPI_HELP_CHUNK_MAX <= STREAMING_WIFI_MIN,' gen_1689_help.h`; \
	 u=`grep -c '^_Static_assert(SCPI_HELP_CHUNK_MAX <= STREAMING_USB_MIN,' gen_1689_help.h`; \
	 d=`grep -c '^#define SCPI_HELP_CHUNK_MAX ' gen_1689_help.h`; \
	 [ "$$a" = 3 ] && [ "$$w" = 1 ] && [ "$$u" = 1 ] && [ "$$d" = 1 ] \
	  || { echo "ERROR: #1689 -- SCPIInterface.c must define SCPI_HELP_CHUNK_MAX once, right after"; \
	       echo "       SCPI_HELP_WRITE_BUDGET_MS, with three asserts under it: STREAMING_WIFI_MIN,"; \
	       echo "       STREAMING_USB_MIN and SCPI_RESPONSE_BUF_SIZE (define=$$d asserts=$$a wifi=$$w usb=$$u)."; \
	       rm -f gen_1689_help.h; exit 1; }; \
	 for f in 'static scpi_result_t SCPI_ShortReplyResult(' 'static void ScpiHelpWrite(' \
	          'static size_t scpi_help_append(' 'scpi_result_t SCPI_Help(scpi_t* context) {'; do \
	   tr -d '\r' < $(HELP1689_SRC) \
	     | awk -v f="$$f" 'index($$0, f) == 1 { p = 1 } p { print } p && /^}/ { exit }' > gen_1689_help.part; \
	   n=`grep -cF -- "$$f" gen_1689_help.part`; last=`tail -1 gen_1689_help.part | tr -d '[:space:]'`; \
	   [ "$$n" = 1 ] && [ "$$last" = "}" ] \
	    || { echo "ERROR: #1689 -- could not splice '$$f' out of $(HELP1689_SRC)."; \
	         rm -f gen_1689_help.h gen_1689_help.part; exit 1; }; \
	   cat gen_1689_help.part >> gen_1689_help.h; \
	 done; rm -f gen_1689_help.part; \
	 [ "`grep -c 'count + cmdSize >= SCPI_HELP_CHUNK_MAX' gen_1689_help.h`" = 1 ] \
	  || { echo "ERROR: #1689 -- scpi_help_append no longer flushes at SCPI_HELP_CHUNK_MAX."; \
	       rm -f gen_1689_help.h; exit 1; }
	$(CC) $(CFLAGS) -I. -I$(FW_UTIL) -I../../firmware/src/services/SCPI \
	    -o $@ test_1689_help_chunk_cap.c

# #1567: PB streaming pairs each digital value with its own tick's analog
# message, also after a backlog. The REAL Nanopb_EncodeStreamingFast and its
# helpers (encode_streaming_fields, encode_streaming_msg_delimited,
# encode_dio_standalone), and the STREAMING_MSG_MAX_SIZE
# block, are spliced verbatim out of NanoPB_Encoder.c and linked with the REAL
# nanopb and generated DaqifiOutMessage.pb.c; the test stubs only the two
# sample queues, the board configuration and the stats hooks. Each splice must
# end in '}' (or ')' for the defs) and stay within a sane size, or the build
# stops rather than compile a fragment.
#
# The test MODELS the producer: a tick stamps its analog set and its digital
# sample with the same trigStamp, the encoder matches them on that, and a tick
# whose set is not queued queues no digital sample (tickStamp stays 0 until
# the push succeeds, and DIO.c skips its push on 0) -- the encoder relies on
# that to never order the two queues by stamp. The greps below pin all of it,
# so a change to either stamp or to that gate reds the build instead of
# leaving the test checking a pairing the firmware no longer makes.
PB1567_BIN := run_1567_tests
PB1567_STREAMING := ../../firmware/src/services/streaming.c
PB1567_AINSAMPLE := ../../firmware/src/state/data/AInSample.h
PB1567_DEFS := gen_1567_defs.h
PB1567_FNS := gen_1567_fns.h

$(PB1567_BIN): test_1567_pb_dio_pairing.c test_framework.h $(PBMASK62_SRC) \
               $(PBMASK62_PB) ../../firmware/src/services/DaqifiPB/DaqifiOutMessage.pb.h \
               $(PBMASK62_NANOPB)/pb_encode.c $(PBMASK62_NANOPB)/pb_decode.c \
               $(PBMASK62_NANOPB)/pb_common.c $(PB1567_STREAMING) $(PB1567_AINSAMPLE) $(RECIPES)
	@# #1570: the producer side this test models -- the set is stamped with the
	@# tick's stamp, and the tick's digital sample is written into the set's
	@# slot BEFORE the set is pushed (one write, one push, in that order).
	@src=`tr -d '\r' < $(PB1567_STREAMING)`; \
	 n_ts=`printf '%s\n' "$$src" | grep -cF 'pPublicSampleList->Timestamp = trigStamp;'`; \
	 slot=`printf '%s\n' "$$src" | grep -nF '*AInSample_DioSlot(pPublicSampleList) = AInSample_PackDio(' | cut -d: -f1`; \
	 push=`printf '%s\n' "$$src" | grep -nF 'if(!AInSampleList_PushBack(pPublicSampleList)){' | cut -d: -f1`; \
	 [ "$$n_ts" = 1 ] && [ `echo "$$slot" | wc -w` = 1 ] && [ `echo "$$push" | wc -w` = 1 ] \
	   && [ "$$slot" -lt "$$push" ] \
	  || { echo "ERROR: #1570 -- streaming.c no longer stamps the set with trigStamp and"; \
	       echo "       writes the tick's digital sample into its slot BEFORE pushing it"; \
	       echo "       (ts=$$n_ts slot=$$slot push=$$push). test_1567_pb_dio_pairing.c"; \
	       echo "       models exactly that. Re-derive the test first."; \
	       exit 1; }
	@tr -d '\r' < $(PB1567_AINSAMPLE) \
	  | awk '/static inline uint32_t AInSample_PackDio\(/ {p=1} p {print} p && /return &set->Values\[set->channelCount\];/ {q=1; next} q && /^    }$$/ {exit}' \
	  > gen_1567_slot.h; \
	 n=`grep -c 'static inline' gen_1567_slot.h`; \
	 [ "$$n" = 4 ] && [ "`tail -1 gen_1567_slot.h | tr -d '[:space:]'`" = "}" ] \
	  || { echo "ERROR: #1570 -- could not splice the 4 slot accessors out of $(PB1567_AINSAMPLE) (got $$n)."; rm -f gen_1567_slot.h; exit 1; }
	@sed -n '/^#define PB_VARINT32_MAX/,/^)/p' $(PBMASK62_SRC) | tr -d '\r' > $(PB1567_DEFS)
	@: > $(PB1567_FNS); \
	 for f in 'static bool encode_streaming_fields(' 'static size_t encode_streaming_msg_delimited(' 'static bool encode_dio_standalone(' 'size_t Nanopb_EncodeStreamingFast('; do \
	   tr -d '\r' < $(PBMASK62_SRC) \
	     | awk -v f="$$f" 'index($$0, f) == 1 { p = 1 } p { print } p && /^}/ { exit }' > $(PB1567_FNS).part; \
	   n=`wc -l < $(PB1567_FNS).part | tr -d ' '`; last=`tail -1 $(PB1567_FNS).part | tr -d '[:space:]'`; \
	   if [ "$$n" -lt 15 ] || [ "$$n" -gt 400 ] || [ "$$last" != "}" ]; then \
	     echo "ERROR: #1567 -- could not splice '$$f' out of $(PBMASK62_SRC) ($$n line(s), ending in '$$last')."; \
	     rm -f $(PB1567_FNS) $(PB1567_FNS).part; exit 1; \
	   fi; \
	   cat $(PB1567_FNS).part >> $(PB1567_FNS); \
	 done; rm -f $(PB1567_FNS).part
	@d=`wc -l < $(PB1567_DEFS) | tr -d ' '`; \
	 if [ "$$d" -lt 8 ] || [ "$$d" -gt 40 ]; then \
	   echo "ERROR: #1567 -- the STREAMING_MSG_MAX_SIZE block splice is $$d line(s)."; \
	   rm -f $(PB1567_DEFS); exit 1; \
	 fi
	$(CC) $(CFLAGS) -I. -I../../firmware/src -I../../firmware/src/services/DaqifiPB -I$(PBMASK62_NANOPB) -o $@ \
	  test_1567_pb_dio_pairing.c $(PBMASK62_PB) \
	  $(PBMASK62_NANOPB)/pb_encode.c $(PBMASK62_NANOPB)/pb_decode.c $(PBMASK62_NANOPB)/pb_common.c

# #1377 (DIO half): the SD header's digital_port_logged (tag 77). The REAL
# NanopbSdSession typedef (NanoPB_Encoder.h) and the REAL
# encode_digital_port_logged() (NanoPB_Encoder.c) are spliced verbatim and
# linked against the REAL nanopb and the REAL generated DaqifiOutMessage.pb.c,
# so the test reads actual wire bytes: tag 77 present with 1/0, and absent when
# there is no session. DIO1377_MUT_BIN is the same test built against a splice
# whose value is forced to `true`; check-1377-dio-mutant requires it to FAIL,
# so the "false is encoded as false" cases are shown to bite on every run.
# Where the value comes from (the frozen mapping, not the live config) and that
# the header's field list carries tag 77 are in streaming.c, which is not
# host-compilable: check_1377_dio_wiring.py pins them on comment-stripped
# source, with its own mutants (check-1377-dio-wiring).
DIO1377_BIN := run_1377_dio_tests
DIO1377_MUT_BIN := run_1377_dio_mutant
DIO1377_SESSION := gen_1377_session.h
DIO1377_FUNC := gen_1377_dio.h
DIO1377_ENC := ../../firmware/src/services/DaqifiPB/NanoPB_Encoder.c
DIO1377_ENC_H := ../../firmware/src/services/DaqifiPB/NanoPB_Encoder.h
DIO1377_DEPS := test_1377_sd_header_digital_port.c test_framework.h $(DIO1377_ENC) \
                $(DIO1377_ENC_H) $(PBMASK62_PB) \
                ../../firmware/src/services/DaqifiPB/DaqifiOutMessage.pb.h \
                $(PBMASK62_NANOPB)/pb_encode.c $(PBMASK62_NANOPB)/pb_decode.c \
                $(PBMASK62_NANOPB)/pb_common.c $(RECIPES)
DIO1377_CC = $(CC) $(CFLAGS) -I. -I../../firmware/src -I../../firmware/src/services/DaqifiPB \
             -I$(PBMASK62_NANOPB) $(INCLUDES) -o $@ test_1377_sd_header_digital_port.c \
             $(PBMASK62_PB) $(PBMASK62_NANOPB)/pb_encode.c $(PBMASK62_NANOPB)/pb_decode.c \
             $(PBMASK62_NANOPB)/pb_common.c

# One recipe writes BOTH headers, so they are a GROUPED target (`&:`, GNU
# make >= 4.3): an ordinary two-target rule runs its recipe once per target,
# and under -j the two runs rewrite each other's files mid-validation (audit
# r1).
$(DIO1377_SESSION) $(DIO1377_FUNC) &: $(DIO1377_ENC) $(DIO1377_ENC_H) $(RECIPES)
	@tr -d '\r' < $(DIO1377_ENC_H) | awk '/^typedef struct \{/{buf=""; on=1} \
	   on{buf=buf $$0 "\n"} /^\} NanopbSdSession;/{printf "%s", buf; on=0}' > $(DIO1377_SESSION)
	@tr -d '\r' < $(DIO1377_ENC) | sed -n '/^static void encode_digital_port_logged(/,/^}/p' > $(DIO1377_FUNC)
	@t=`grep -c 'NanopbSdSession;' $(DIO1377_SESSION)`; f=`wc -l < $(DIO1377_FUNC) | tr -d ' '`; \
	 v=`grep -c 'pSession->digitalPortLogged' $(DIO1377_FUNC)`; lf=`tail -1 $(DIO1377_FUNC) | tr -d '[:space:]'`; \
	 if [ "$$t" != 1 ] || [ "$$f" -lt 5 ] || [ "$$f" -gt 30 ] || [ "$$v" != 1 ] || [ "$$lf" != "}" ]; then \
	   echo "ERROR: #1377 -- could not splice the SD-session encoder: typedef $$t, helper $$f line(s)"; \
	   echo "       ending in '$$lf', value reads $$v (want 1, 5..30, '}', 1)."; \
	   rm -f $(DIO1377_SESSION) $(DIO1377_FUNC); exit 1; \
	 fi

$(DIO1377_BIN): $(DIO1377_DEPS) $(DIO1377_SESSION) $(DIO1377_FUNC)
	$(DIO1377_CC)

# The mutant: the same sources with the spliced value forced to `true`.
$(DIO1377_MUT_BIN): $(DIO1377_DEPS) $(DIO1377_SESSION) $(DIO1377_FUNC)
	@# The test .c is COPIED into mut1377/: a quoted #include searches the
	@# including file's own directory first, so compiling the original would
	@# pick up the unmutated splice beside it whatever -I says.
	@mkdir -p mut1377
	@cp $(DIO1377_SESSION) test_1377_sd_header_digital_port.c mut1377/
	@sed 's/pSession->digitalPortLogged/true/' $(DIO1377_FUNC) > mut1377/$(DIO1377_FUNC)
	@! cmp -s $(DIO1377_FUNC) mut1377/$(DIO1377_FUNC) \
	   || { echo "ERROR: #1377 -- the always-true mutant changed nothing"; exit 1; }
	$(CC) $(CFLAGS) -I. -I../../firmware/src -I../../firmware/src/services/DaqifiPB \
	  -I$(PBMASK62_NANOPB) $(INCLUDES) -o $@ mut1377/test_1377_sd_header_digital_port.c \
	  $(PBMASK62_PB) $(PBMASK62_NANOPB)/pb_encode.c $(PBMASK62_NANOPB)/pb_decode.c \
	  $(PBMASK62_NANOPB)/pb_common.c

.PHONY: check-1377-dio-mutant
check-1377-dio-mutant: $(DIO1377_MUT_BIN)
	@if ./$(DIO1377_MUT_BIN) >/dev/null; then \
	   echo "ERROR: #1377 -- the always-true mutant PASSED test_1377_sd_header_digital_port.c"; exit 1; \
	 else echo "#1377 always-true mutant: killed"; fi

# #1550: the JSON stream's number writing is byte-identical to the host's
# snprintf (not XC32's at exact ties, #1748). The
# real functions, cut out of JSON_Encoder.c.
JSONFMT1550_BIN := run_1550_json_fmt_tests
JSONFMT1550_GEN := gen_1550_json_fmt.h

$(JSONFMT1550_GEN): gen_1550_json_fmt.py $(JSON_ENC_SRC) $(RECIPES)
	python3 gen_1550_json_fmt.py $(JSON_ENC_SRC) > $@ || { rm -f $@; exit 1; }

$(JSONFMT1550_BIN): test_1550_json_fmt.c $(JSONFMT1550_GEN) $(FW_UTIL)/FixedPointFmt.h $(FW_UTIL)/IntFmt.h $(RECIPES)
	$(CC) $(CFLAGS) -I. -I$(FW_UTIL) -o $@ test_1550_json_fmt.c -lm

# #1544: the PWM pin does what DUTY? and FREQuency? say. The real setters and
# SCPI callbacks, cut out of their files, against a model of TMR3 and the output
# compare units.
PWM1544_BIN := run_1544_pwm_tests
PWM1544_GEN := gen_1544_pwm.h
PWM1544_SRCS := ../../firmware/src/HAL/DIO.h ../../firmware/src/HAL/DIO.c \
                ../../firmware/src/services/SCPI/SCPIDIO.c

$(PWM1544_GEN): gen_1544_pwm.py $(PWM1544_SRCS) $(RECIPES)
	python3 gen_1544_pwm.py $(PWM1544_SRCS) > $@ || { rm -f $@; exit 1; }

$(PWM1544_BIN): test_1544_pwm_duty.c $(PWM1544_GEN) ../../firmware/src/HAL/DioPwmMath.h $(RECIPES)
	$(CC) $(CFLAGS) -I. -I../../firmware/src -o $@ test_1544_pwm_duty.c

# #1547: PWM off drives an output pin at once and leaves an input floating. The
# real PWM on/off path, cut out of its files, against a model of one terminal,
# plus mutants of the PWM-off branch (each must fail, the control must pass).
PWMOFF1547_BIN := run_1547_pwm_off_tests
PWMOFF1547_GEN := gen_1547_pwm_off.h
PWMOFF1547_SRCS := ../../firmware/src/HAL/DIO.c ../../firmware/src/services/SCPI/SCPIDIO.c

$(PWMOFF1547_GEN): gen_1547_pwm_off.py $(PWMOFF1547_SRCS) $(RECIPES)
	python3 gen_1547_pwm_off.py $(PWMOFF1547_SRCS) > $@ || { rm -f $@; exit 1; }

$(PWMOFF1547_BIN): test_1547_pwm_off.c $(PWMOFF1547_GEN) $(RECIPES)
	$(CC) $(CFLAGS) -I. -o $@ test_1547_pwm_off.c

.PHONY: check-1547-pwm-off-mutants
check-1547-pwm-off-mutants: check_1547_mutants.py gen_1547_pwm_off.py test_1547_pwm_off.c $(PWMOFF1547_SRCS) $(RECIPES)
	@CC="$(CC)" python3 check_1547_mutants.py

.PHONY: check-1377-dio-wiring
check-1377-dio-wiring: check_1377_dio_wiring.py ../../firmware/src/services/streaming.c ../../firmware/src/services/SCPI/SCPIInterface.c $(DIO1377_ENC) $(RECIPES)
	@python3 check_1377_dio_wiring.py --self-test >/dev/null \
	  || { python3 check_1377_dio_wiring.py --self-test; exit 1; }
	@python3 check_1377_dio_wiring.py

# #1561: GPIO_PortWrite() must not write back pins outside its mask. The real
# function, cut out of the generated file, plus mutants of it.
.PHONY: check-1561-port-write
check-1561-port-write: check_1561_port_write.py test_1561_port_write.c test_framework.h ../../firmware/src/config/default/peripheral/gpio/plib_gpio.c $(RECIPES)
	@CC="$(CC)" python3 check_1561_port_write.py

# #1626: GPIO_Initialize() must leave every DIO terminal output buffer disabled.
# Reads the DIO table, plib_gpio.c, the MCC core.yml and the bootloader's
# port setup, then requires its mutants to fail.
.PHONY: check-1626-dio-enable-latch
check-1626-dio-enable-latch: check_1626_dio_enable_boot_latch.py ../../firmware/src/config/default/peripheral/gpio/plib_gpio.c ../../firmware/src/config/default/peripheral/gpio/plib_gpio.h ../../firmware/src/state/board/CommonBoardConfig.h ../../firmware/src/state/board/CommonBoardPinDefs.h ../../firmware/daqifi.X/daqifi_default/components/core.yml ../../bootloader/firmware/src/system_config/usbdevice_pic32mz_ef_sk/system_config.h $(RECIPES)
	@python3 check_1626_dio_enable_boot_latch.py

run: $(HELP1689_BIN) $(PB1567_BIN) $(JSONFMT1550_BIN) check-1561-port-write check-1626-dio-enable-latch check-1547-pwm-off-mutants $(PWMOFF1547_BIN) $(PWM1544_BIN) $(SEQ908_BIN) $(TEAR904_BIN) $(BIN) $(FMT_BIN) $(AD7609_BIN) $(BENCH_BIN) $(JSONESC_BIN) $(LOGCHUNK1480_BIN) $(BOOTPREC910_BIN) $(SYSINFO_BIN) $(SUSPEND_BIN) $(DAC980_BIN) \
     $(HELP_BIN) $(WAITLOOP_BIN) $(SDLOG_BIN) $(SCPI999_BIN) $(SUSPENDREASON_BIN) $(LOGCEIL_BIN) \
     $(SCAN1112_BIN) $(STARTARM_BIN) $(START_BIN) $(REPLYBUF_BIN) $(HEXWIN_BIN) $(BTL1198_BIN) $(BTLRVL_BIN) $(LOGONCE_BIN) $(FRAMEGATE1403_BIN) $(CAP1202_BIN) $(ISRLOG1197_BIN) $(STOP1201_BIN) $(BENCH1504_BIN) $(DEFNAME1366_BIN) $(OPERAND1386_BIN) $(MASK1427_BIN) $(REMOUNT1422_BIN) $(MANIFEST1422_BIN) $(TAIL1445_BIN) $(IDLE1443_BIN) $(MEAS1443B_BIN) $(STALE1485_BIN) $(SINGLE1434_BIN) $(SDFREE1167_BIN) $(PARTSCAN1367_BIN) $(FOLDERS1532_BIN) $(SPACE1801_BIN) $(MOUNT1797_BIN) $(SWAP1390_BIN) $(STATICQ1727_BIN) $(STANDBY1353_BIN) $(SDIDLE1279_BIN) $(RINGMET1621_BIN) $(USBLOW1641_BIN) $(OUT1279_BIN) $(WINCSWAP1279_BIN) $(SENDPATH1388_BIN) $(BENCHREP1336_BIN) $(STANDBY1362_BIN) $(STANDBY1439_BIN) \
     $(DACREINIT_BIN) $(CALFINITE_BIN) $(SDLOG1029_BIN) $(USECALTYPE_BIN) $(ARM_BIN) $(NAME_BIN) \
     $(FAILNEXT_BIN) $(FAILNEXT_REAL_BIN) $(SCPI1003_BIN) $(SCPIDAC_RAILGATE_BIN) $(FORCEGATE_BIN) $(LOG1039_BIN) $(MANIFEST_BIN) $(GATE1124_BIN) $(BIN970) $(SUMBUDGET_BIN) $(BUTTONLATCH_BIN) $(APSTA1060_BIN) $(EVTFLAG1182_BIN) $(APPLY1583_BIN) $(CLEAR1580_BIN) $(LINK1580_BIN) $(UPDATE1580_BIN) $(DISABLE945_BIN) $(SUFFIX1585_BIN) $(EMIT1199_BIN) $(PREC1748_BIN) $(STAGE1347_BIN) $(EVICT996_BIN) $(FMT1156_BIN) $(TEXT1364_BIN) $(DIGITS1375_BIN) check-1200-parity check-885-savecal-claim check-1266-suffix-flag check-1399-list-timeout-framing check-1474-mount-failure-reported check-1478-drive-select-bound check-1479-op-completion-bound check-1124-r40-ownership check-1124-r41-name-grant check-1124-r42-empty-part check-1365-recovery-ceiling check-1455-rx-halt-clear check-1449-usb-rx-diag check-1385-list-reopen check-1490-dtr-wait-cancel check-1569-json-backlog check-1569-dio-json-cap check-1628-sd-logging-cap check-1653-digital-only-cap \
     $(NVM1153_BIN) $(NVM1206_BIN) $(ARMREFUSE_BIN) $(SDCRC_BIN) $(MD5_1672_BIN) $(SDWRITE_BIN) $(BOIF1337_BIN) $(SPIBUS1337_BIN) $(DETECT1657_BIN) $(HANDOVER1657_BIN) check-1657-detect-wiring $(LOGRING1248_BIN) $(HIF881_BIN) \
     $(HIF881SPI_BIN) $(HIF1592_BIN) $(WIFI881_BIN) $(ARMEXIT_BIN) $(SDGETFRAME_BIN) $(SDGETHANDLER_BIN) $(SDGETPARSE_BIN) $(OPDIR1777_BIN) $(MICRORL1265_BIN) $(LANCRED1395_BIN) $(TCPISSUER1073_BIN) $(PARAMBOUND1401_BIN) $(ADMIT1410_BIN) $(RECVPEND1410_BIN) \
     $(CMDHIST_BIN) $(GIVEYIELD1787_BIN) $(PBMASK62_BIN) check-power-hold-retaken \
     $(SDLEAF1187_BIN) $(CRASH1190_BIN) $(REALSCAN1124_BIN) $(INSP1368_BIN) check-1368-inspector-visible \
     $(DIO1377_BIN) check-1377-dio-mutant check-1377-dio-wiring \
     $(POWERSET1481_BIN) check-1481-power-set-wiring check-1602-init-fault-wiring check-1494-no-power-self-copy check-1767-build-kind check-1556-low-battery check-1485-standby-health check-1492-find-issuer-binding check-1425-usb-sd check-1648-grace-single-read check-1656-listen-uptime-sentinel check-1723-usb-copy-unmasked check-1723-timer-ticks-lost check-1726-stamps-after-lost-tick check-1650-autostop-sd-teardown check-1651-dropped-tick-triggers check-1629-sd-file-settling $(IFACE1536_BIN) check-1536-stream-iface-wiring $(STALL1492_BIN) $(SESSION1492_BIN) $(UNDELIV1021_BIN)
	./$(HELP1689_BIN)
	./$(PB1567_BIN)
	./$(JSONFMT1550_BIN)
	./$(PWM1544_BIN)
	./$(PWMOFF1547_BIN)
	./$(STALL1492_BIN)
	./$(SESSION1492_BIN)
	./$(UNDELIV1021_BIN)
	./$(POWERSET1481_BIN)
	./$(HIF881_BIN)
	./$(HIF881SPI_BIN)
	./$(HIF1592_BIN)
	./$(HIF1592_BIN)_nohook
	./$(WIFI881_BIN)
	./$(SDLEAF1187_BIN)
	./$(CRASH1190_BIN)
	./$(LOGRING1248_BIN)
	./$(SDCRC_BIN)
	./$(MD5_1672_BIN)
	./$(SDWRITE_BIN)
	./$(BOIF1337_BIN)
	./$(SPIBUS1337_BIN)
	./$(DETECT1657_BIN)
	./$(HANDOVER1657_BIN)
	./$(ARMREFUSE_BIN)
	./$(ARMEXIT_BIN)
	./$(SDGETFRAME_BIN)
	./$(SDGETHANDLER_BIN)
	./$(SDGETPARSE_BIN)
	./$(OPDIR1777_BIN)
	./$(MICRORL1265_BIN)
	./$(LANCRED1395_BIN)
	./$(TCPISSUER1073_BIN)
	./$(ADMIT1410_BIN)
	./$(RECVPEND1410_BIN)
	./$(PARAMBOUND1401_BIN)
	./$(NVM1153_BIN)
	./$(NVM1206_BIN)
	./$(SEQ908_BIN)
	./$(CMDHIST_BIN)
	./$(GIVEYIELD1787_BIN)
	./$(PBMASK62_BIN)
	./$(DIO1377_BIN)
	./$(APSTA1060_BIN)
	./$(EVTFLAG1182_BIN)
	./$(APPLY1583_BIN)
	./$(CLEAR1580_BIN)
	./$(LINK1580_BIN)
	./$(UPDATE1580_BIN)
	./$(DISABLE945_BIN)
	./$(SUFFIX1585_BIN)
	./$(BUTTONLATCH_BIN)
	./$(TEAR904_BIN)
	./$(SUMBUDGET_BIN)
	./$(BIN)
	./$(FMT_BIN)
	./$(EMIT1199_BIN)
	./$(PREC1748_BIN)
	./$(STAGE1347_BIN)
	./$(EVICT996_BIN)
	./$(FMT1156_BIN)
	./$(TEXT1364_BIN)
	./$(DIGITS1375_BIN)
	./$(AD7609_BIN)
	./$(BENCH_BIN)
	./$(ARM_BIN)
	./$(FORCEGATE_BIN)
	./$(JSONESC_BIN)
	./$(LOGCHUNK1480_BIN)
	./$(BOOTPREC910_BIN)
	./$(SYSINFO_BIN)
	./$(SUSPEND_BIN)
	./$(DAC980_BIN)
	./$(HELP_BIN)
	./$(NAME_BIN)
	./$(WAITLOOP_BIN)
	./$(SDLOG_BIN)
	./$(SCPI999_BIN)
	./$(SUSPENDREASON_BIN)
	./$(LOGCEIL_BIN)
	./$(SCAN1112_BIN)
	./$(STARTARM_BIN)
	./$(START_BIN)
	./$(MANIFEST_BIN)
	@# r40: AFTER test_924 on purpose -- pin1124_mutate R82 asserts that
	@# test_924 is the FIRST to catch a leading-zero parser, and this binary
	@# (a_padded_suffix_is_still_not_a_part) catches it too. Two catchers is
	@# fine; running this one first made the arm prove only the backstop.
	./$(REALSCAN1124_BIN)
	./$(INSP1368_BIN)
	./$(SENDPATH1388_BIN)
	./$(GATE1124_BIN)
	./$(REPLYBUF_BIN)
	./$(HEXWIN_BIN)
	./$(BTL1198_BIN)
	./$(BTLRVL_BIN)
	./$(LOGONCE_BIN)
	./$(FRAMEGATE1403_BIN)
	./$(STOP1201_BIN)
	./$(BENCH1504_BIN)
	./$(DEFNAME1366_BIN)
	./$(BENCHREP1336_BIN)
	./$(OPERAND1386_BIN)
	./$(MASK1427_BIN)
	./$(REMOUNT1422_BIN)
	./$(MANIFEST1422_BIN)
	./$(TAIL1445_BIN)
	./$(IDLE1443_BIN)
	./$(MEAS1443B_BIN)
	./$(STALE1485_BIN)
	./$(SINGLE1434_BIN)
	./$(STANDBY1362_BIN)
	./$(STANDBY1439_BIN)
	./$(SDFREE1167_BIN)
	./$(PARTSCAN1367_BIN)
	./$(FOLDERS1532_BIN)
	./$(MOUNT1797_BIN)
	./$(SPACE1801_BIN)
	./$(SWAP1390_BIN)
	./$(STATICQ1727_BIN)
	./$(STANDBY1353_BIN)
	./$(IFACE1536_BIN)
	./$(SDIDLE1279_BIN)
	./$(RINGMET1621_BIN)
	./$(USBLOW1641_BIN)
	./$(OUT1279_BIN)
	./$(WINCSWAP1279_BIN)
	./$(CAP1202_BIN)
	./$(ISRLOG1197_BIN)
	@# #1158: no AD7609 rate override in START (SCPIInterface.c is not
	@# host-compilable; see the script's header). Self-test first, so a guard
	@# that can no longer fail is caught before it is trusted.
	@bash check_1158_no_ad7609_rate_override.sh --self-test
	@bash check_1158_no_ad7609_rate_override.sh $(SCPISD_START_SRC)
	@# #1227: Streaming_Start() must not clear the encoder buffer on the STOP
	@# path (streaming.c is not host-compilable; see the script's header).
	@$(PYTHON) check_1227_stop_no_buffer_clear.py --self-test >/dev/null
	@$(PYTHON) check_1227_stop_no_buffer_clear.py ../../firmware/src/services/streaming.c
	@# #1437: a teardown after a rotation's new file OPENED keeps the buffered
	@# tail and the part's header (sd_card_manager.c is not host-compilable;
	@# see the script's header). Self-test first: 17 mutants must be caught.
	@$(PYTHON) check_1437_mid_open_keep.py --self-test ../../firmware/src/services/sd_card_services/sd_card_manager.c ../../firmware/src/services/SCPI/SCPIStorageSD.c >/dev/null
	@$(PYTHON) check_1437_mid_open_keep.py ../../firmware/src/services/sd_card_services/sd_card_manager.c ../../firmware/src/services/SCPI/SCPIStorageSD.c
	@# #1419: SD:INFO? must END with CrcOn,Resyncs -- released daqifi-core
	@# builds read the CRC flag from the end of the reply. Runs the REAL
	@# snprintf from SCPI_StorageSDInfo; --self-test also kills 3 mutants.
	@$(PYTHON) check_1419_sdinfo_field_order.py --self-test >/dev/null \
	  || { $(PYTHON) check_1419_sdinfo_field_order.py --self-test; exit 1; }
	./$(USECALTYPE_BIN)
	./$(DACREINIT_BIN)
	./$(CALFINITE_BIN)
	./$(SDLOG1029_BIN)
	./$(LOG1039_BIN)
	./$(BIN970)
	./$(FAILNEXT_BIN)
	./$(FAILNEXT_REAL_BIN)
	./$(SCPI1003_BIN)
	./$(SCPIDAC_RAILGATE_BIN)

$(SUMBUDGET_BIN): test_1055_stream_end_summary_budget.c test_framework.h \
                 $(STREAMING_SRC) $(LOGGER_HDR) $(SCPISD_START_SRC) \
                 $(APP_FREERTOS_SRC) $(SD_MANAGER_SRC) $(RECIPES)
	@# The three formats are COPIED into the test (streaming.c is not
	@# host-compilable: FreeRTOS, Harmony, the board graph). A copy that drifts
	@# is a test of itself, so each literal must still be present in the real
	@# source -- a reword comes back as a BUILD error that forces re-measurement
	@# against the ceiling, not as a silently stale pass.
	@for s in 'Stream end (post-grace): lost %u/%llu samples (%u%%) before output; ' \
	          'Stream end (post-grace) bytes lost in output: USB=%u WiFi=%u SD=%u' \
	          'Stream end (post-grace) samples lost: encDrop=%u dioDrop=%u' \
	          'Stream end (post-grace) encoder events: encFail=%u (drops already counted in loss above)' \
	          'eos=%u not lost' \
	          'Stream end (post-grace): SD teardown incomplete after %u ms; ' \
	          'SD discards not included'; do \
	   grep -qF "$$s" $(STREAMING_SRC) \
	    || { echo "ERROR: $(STREAMING_SRC) no longer contains the session-end"; \
	         echo "       summary line test_1055_stream_end_summary_budget.c measures:"; \
	         echo "         $$s"; \
	         echo "       That test carries a COPY of each format, so a reword here"; \
	         echo "       leaves it measuring text the firmware no longer emits."; \
	         echo "       Re-measure the new wording against Logger's 125-byte"; \
	         echo "       content ceiling and update both."; \
	         exit 1; }; \
	 done
	@# And the defect must not come back as ONE line: the pre-split format is
	@# the test's negative control, so its presence in the source means the
	@# split was reverted.
	@grep -qF 'bytes, encFail=%u encDrop=%u dioDrop=%u eos=%u (all post-grace)' $(STREAMING_SRC) \
	  && { echo "ERROR: $(STREAMING_SRC) has the PRE-SPLIT 212-byte session-end"; \
	       echo "       summary back in one LOG_E (#1055). Logger truncates the"; \
	       echo "       TAIL at 125 bytes, which is where the breakdown and the"; \
	       echo "       '(all post-grace)' qualifier live."; \
	       exit 1; } || true
	@test -n '$(LOG_MSG_SIZE)' \
	  || { echo "ERROR: could not read LOG_MESSAGE_SIZE out of $(LOGGER_HDR)."; \
	       echo "       test_1055_stream_end_summary_budget.c measures the summary"; \
	       echo "       against a ceiling derived from it; a defaulted capacity"; \
	       echo "       would make that measurement meaningless. The test also"; \
	       echo "       carries an #error, so neither half can default."; \
	       exit 1; }
	@# ⛔ #1055 r4 finding 1: EVERY POST-STOP RETURN GOES THROUGH THE NAMED EXIT.
	@# SCPI_StartStreamingClaimed tears the previous session down early, which
	@# snapshots its counters into the pending record, and then has THIRTEEN
	@# error returns after that point. r3 added an emit to the ONE the audit
	@# named and left twelve siblings owing a summary nothing would print. So
	@# the rule is structural: after the teardown there must be NO bare
	@# `return SCPI_RES_ERR;` -- all of them route through
	@# SCPI_StartFailedAfterStop(), which emits.
	@#
	@# ⚠ `[ \t\r]*$$`, not `[ \t]*$$`: these sources are CRLF, so a trailing
	@# \r sits before the newline and an anchor without it makes the bare-return
	@# arm DEAD -- it read 0 while a bare return was sitting right there, and
	@# only the routed count caught the mutant. A guard arm that cannot fire is
	@# worse than no arm, because the other arm makes the pair look healthy.
	@#
	@# ⚠ THE RANGE ENDS AT THE NEXT TOP-LEVEL DEFINITION, not at a named later
	@# function. Ending it at SCPI_StopStreaming swept in the legitimate bare
	@# returns of every function in between, so the pin FAILED ON CLEAN SOURCE --
	@# found only because a mutant's RESTORE did not go back to green. Checking
	@# that the restore is clean is part of the mutant, not a formality.
	@#
	@# COUNT BEFORE POSITION, both directions: zero bare returns AND at least
	@# thirteen routed ones. The zero alone would also be satisfied by deleting
	@# the returns, and the count alone cannot see a NEW bare one added later.
	@awk '/Streaming_UpdateState\(\);  \/\/ Stop timer/{f=1} \
	     f && /^[A-Za-z_][A-Za-z0-9_ \t*]*\(/{f=0} \
	     f && /^[ \t]*return SCPI_RES_ERR;[ \t\r]*$$/{bare++} \
	     f && /return SCPI_StartFailedAfterStop\(\);/{routed++} \
	     END{printf "%d %d\n", bare+0, routed+0}' $(SCPISD_START_SRC) > /tmp/.p1055.$$$$; \
	 read bare routed < /tmp/.p1055.$$$$; rm -f /tmp/.p1055.$$$$; \
	 test "$$bare" -eq 0 && test "$$routed" -ge 13 \
	  || { echo "ERROR: $(SCPISD_START_SRC): a post-stop error return in"; \
	       echo "       SCPI_StartStreamingClaimed does not emit the owed session"; \
	       echo "       summary (#1055 r4 finding 1)."; \
	       echo "         bare 'return SCPI_RES_ERR;' after the teardown: $$bare (must be 0)"; \
	       echo "         routed through SCPI_StartFailedAfterStop():      $$routed (need >= 13)"; \
	       echo "       That function tears the PREVIOUS session down before it can"; \
	       echo "       fail, so every failure exit after that point owes a summary."; \
	       echo "       Route it through SCPI_StartFailedAfterStop() rather than"; \
	       echo "       returning directly -- fixing one named site and leaving its"; \
	       echo "       siblings is the mistake this row has already made twice."; \
	       exit 1; }
	@# ⛔ #1055 r4 finding 1, THE OTHER HALF: A SLOW TEARDOWN STILL OWES EXACTLY
	@# ONE SUMMARY, so something must keep ASKING after STOP has given up.
	@# Streaming_Stop() snapshots the record and raises the SD hold; the unforced
	@# emitter then declines while the teardown drains. When the teardown outlives
	@# SCPI_PerformStreamingStop()'s bounded wait, that call site has returned and
	@# r3 left nothing to ask again -- a silent no-summary.
	@#
	@# The poll lives in app_SDCardTask's own while(1), the loop whose progress IS
	@# the teardown. Verified: streaming.c has NO periodic path that survives a
	@# stop -- streaming_Task blocks on ulTaskNotifyTake(portMAX_DELAY) and its
	@# ONLY notifier is in the ISR-driven sampling chain, so post-stop it parks
	@# forever. A poll there would have been dead code.
	@#
	@# POSITION, not presence: the call must be INSIDE that while(1). Mutant-
	@# verified, all four arms, 2026-10-26 -- clean 1; call deleted 0; call moved
	@# to another function 0; call moved into the task PROLOGUE (runs once, never
	@# polls -- the plausible regression) 0; call duplicated 2, so a double poll
	@# is visible too. The RESTORE returns to 1.
	@#
	@# ⚠ The range STARTS at the definition line (ends with `{`), not the name:
	@# app_freertos.c forward-declares app_SDCardTask ~400 lines earlier, and
	@# keying on the name alone would open the window there. It ENDS at the next
	@# top-level definition, for the reason the pin above records.
	@# ⚠ `[ \t\r]*$$` throughout: these sources are CRLF.
	@n=`awk '/^static void app_SDCardTask\(.*\{[ \t\r]*$$/ { f=1; next } \
	         f && /^[A-Za-z_][A-Za-z0-9_ \t*]*\(/ { f=0 } \
	         f && /^[ \t]*while[ \t]*\(1\)[ \t]*\{[ \t\r]*$$/ { inloop=1 } \
	         f && inloop && /Streaming_EmitSessionSummary\(\)[ \t]*;/ { n++ } \
	         END { printf "%d\n", n+0 }' $(APP_FREERTOS_SRC)`; \
	 test "$$n" -eq 1 \
	  || { echo "ERROR: $(APP_FREERTOS_SRC): app_SDCardTask's while(1) loop has"; \
	       echo "       $$n Streaming_EmitSessionSummary() calls, expected exactly 1."; \
	       echo "       0 means a session whose SD teardown outlives STOP's bounded"; \
	       echo "       wait never prints its loss summary at all (#1055 r4): the"; \
	       echo "       record stays pending and nothing asks again. Note a call in"; \
	       echo "       the task PROLOGUE also reads as 0 -- it must be in the loop,"; \
	       echo "       because the point is to keep asking until the SD manager is"; \
	       echo "       idle. More than 1 means the loop polls twice per iteration;"; \
	       echo "       harmless for correctness (the emitter test-and-clears) but"; \
	       echo "       it means two authors each added one, so re-read both."; \
	       exit 1; }
	@# ⛔ #1055 r6 PIN A: THE SD HOLD IS CONDITIONAL, NOT UNCONDITIONAL.
	@# r4 set it with a literal `true` and justified that by claiming a non-SD
	@# session would find the manager already idle. False: sd_card_manager_IsIdle()
	@# is true for IDLE and INIT only, so a manager parked in DEINIT after a
	@# power-down plus SD:ENA 0 held the summary FOREVER -- the failure the hold
	@# was added to prevent. Both arms are pinned, because either alone passes the
	@# wrong tree: the assignment must be from the predicate AND the literal form
	@# must be absent.
	@grep -qE '^[ \t]*gSessionRecordSdHold = sessionWasSdLogging;' $(STREAMING_SRC) \
	  || { echo "ERROR: $(STREAMING_SRC): the SD hold is no longer set from the"; \
	       echo "       sessionWasSdLogging predicate (#1055 r6). A hold on a"; \
	       echo "       non-SD session can never be released by observing the SD"; \
	       echo "       manager, because that manager may be parked off-idle."; \
	       exit 1; }
	@grep -qE '^[ \t]*gSessionRecordSdHold = true;' $(STREAMING_SRC) \
	  && { echo "ERROR: $(STREAMING_SRC): the SD hold is set UNCONDITIONALLY"; \
	       echo "       again (#1055 r6 regression). See PIN A's comment."; \
	       exit 1; } || true
	@# ⛔ #1055 r6 PIN B: THE HOLD IS BOUNDED. Without the bound, PIN A still
	@# leaves "forever" reachable -- ActiveInterface can say SD while the SD
	@# interface is disabled, and a real SD session can park its manager off-idle.
	@# The bound must be COMPARED, not merely defined: a #define nothing reads is
	@# the shape this row has already shipped once.
	@grep -qE '^[ \t]*#define[ \t]+STREAMING_SD_HOLD_MAX_MS' $(STREAMING_SRC) \
	  && grep -qE 'waited < pdMS_TO_TICKS\(STREAMING_SD_HOLD_MAX_MS\)' $(STREAMING_SRC) \
	   || { echo "ERROR: $(STREAMING_SRC): the SD hold is unbounded (#1055 r6)."; \
	        echo "       STREAMING_SD_HOLD_MAX_MS must be defined AND compared"; \
	        echo "       against the elapsed hold, or a manager parked off-idle"; \
	        echo "       withholds the summary indefinitely."; \
	        exit 1; }
	@# ⛔ #1055 r6 PIN C: NO FORCED FLUSH. A forced consume takes the record
	@# MID-DRAIN, so a teardown still calling Streaming_ReportSdDiscard() writes
	@# into a record nobody is waiting on and the loss is never printed OR
	@# flagged. Keyed on the CALL at statement position, so the historical
	@# mentions in comments (which begin ` * `) do not trip it -- a negative pin
	@# keyed on a bare literal would fail on clean source here.
	@grep -qE '^[ \t]*Streaming_FlushOwedSessionSummary\(\);' \
	     $(STREAMING_SRC) $(SCPISD_START_SRC) \
	  && { echo "ERROR: the forced session-summary flush is back (#1055 r6)."; \
	       echo "       It consumes the record while the SD teardown may still"; \
	       echo "       be reporting discards, and loses them silently. The"; \
	       echo "       bounded hold plus app_SDCardTask's poll replace it."; \
	       exit 1; } || true
	@n=`grep -cE 'Streaming_EmitSessionSummaryImpl\(true\)' $(STREAMING_SRC)`; \
	 test "$$n" -eq 1 \
	  || { echo "ERROR: $(STREAMING_SRC) has $$n EmitSessionSummaryImpl(true)"; \
	       echo "       call(s), expected exactly 1 -- Streaming_Start()'s"; \
	       echo "       backstop, the only caller that must not wait because it"; \
	       echo "       is about to wipe the record. 0 means that backstop lost"; \
	       echo "       its emit and a restart drops the owed summary; more than"; \
	       echo "       1 means a new path skips the wait (#1055 r6)."; \
	       exit 1; }
	@# ⛔ #1055 r7 PIN E: THE HOLD PREDICATE IS THE SESSION LATCH.
	@# r6 keyed it on `ActiveInterface == SD || UsbAndSd`, which misses
	@# `STR:INT 0` (USB) with SD enabled and a filename -- a session that DOES
	@# log to SD, got no hold, and lost a stop-time discard. Both arms: the
	@# derivation must read gSdExpectedThisSession AND must not mention
	@# ActiveInterface, because a predicate that ORs the two back together
	@# reintroduces r6's other error (iface == SD with the interface disabled
	@# writes nothing, so there is nothing to wait for).
	@grep -qE '^[ \t]*const bool sessionWasSdLogging = gSdExpectedThisSession;' $(STREAMING_SRC) \
	  || { echo "ERROR: $(STREAMING_SRC): the SD hold predicate is no longer"; \
	       echo "       gSdExpectedThisSession (#1055 r7). An ActiveInterface"; \
	       echo "       test cannot see USB streaming that also logs to SD."; \
	       exit 1; }
	@awk '/const bool sessionWasSdLogging/ && /ActiveInterface/{n++} \
	      END{exit (n+0)==0 ? 0 : 1}' $(STREAMING_SRC) \
	  || { echo "ERROR: $(STREAMING_SRC): the SD hold derivation mentions"; \
	       echo "       ActiveInterface again (#1055 r7). The latch already"; \
	       echo "       folds in `iface != WiFi`; re-adding an interface test"; \
	       echo "       can only make the predicate wrong again."; \
	       exit 1; }
	@# ⛔ #1055 r7 PIN F: THE LATCH FORMULA IS THE ONE THE TEST MODELS.
	@# test_1055 copies `enable && mode == WRITE && iface != WiFi` because
	@# streaming.c is not host-compilable. All three terms are checked
	@# INDEPENDENTLY -- mutating any one flips exactly its own digit (verified
	@# 2026-10-26), so a term silently dropped cannot hide behind the others.
	@# ⚠ `[\r\n \t]`, NOT `[\n \t]`: the iface term wraps onto the next line
	@# and these sources are CRLF, so the joined buffer carries a bare \r at the
	@# wrap. Without \r in the class this pin read 110 on CLEAN source. Caught
	@# only by running it against the real tree -- the version developed outside
	@# the Makefile had been fed `sed 's/\r$$//'` output, so it passed there.
	@f=`awk '/gSdExpectedThisSession[ \t]*=/{inasg=1} \
	         inasg{buf = buf " " $$0} \
	         inasg && /;/{inasg=0} \
	         END{ e=(buf ~ /sdCfg->enable/); \
	              w=(buf ~ /sdCfg->mode[ \t]*==[ \t]*SD_CARD_MANAGER_MODE_WRITE/); \
	              i=(buf ~ /ActiveInterface[ \t]*!=[\r\n \t]*StreamingInterface_WiFi/); \
	              printf "%d%d%d\n", e, w, i }' $(STREAMING_SRC)`; \
	 test "$$f" = "111" \
	  || { echo "ERROR: $(STREAMING_SRC): gSdExpectedThisSession's formula changed"; \
	       echo "       (enable/mode-WRITE/iface-not-WiFi = $$f, expected 111)."; \
	       echo "       test_1055_stream_end_summary_budget.c carries a COPY of it"; \
	       echo "       as sd_hold_expected() and asserts both the SD-only and the"; \
	       echo "       USB-plus-SD-logging cases against it. A formula change here"; \
	       echo "       leaves that test modelling a predicate the firmware no"; \
	       echo "       longer uses -- re-derive both together."; \
	       exit 1; }
	@# ⛔ #1055 r9 PIN G: NO sd_AbandonRotationWindow() CALL MAY BE PRECEDED BY A
	@# PUBLISH OF AN IsIdle STATE (IDLE or INIT -- sd_card_manager_IsIdle accepts
	@# both). That function reports its dropped bytes via
	@# Streaming_ReportSdDiscard(), and streaming.c holds the session record until
	@# sd_card_manager_IsIdle(). Publishing idle BEFORE the report opens a window
	@# where an emitter observes idle, consumes the record, and the discard
	@# survives only in the live counters -- r8 found exactly that in the
	@# no-writable-bucket branch.
	@#
	@# A SWEEP, not a check of the single site r8 named: a twin added later would
	@# be invisible, and "fix the named site, leave the sibling" is a mistake this
	@# row has made twice. Calibrated 2026-10-26 -- a 20-line window gives 0 on
	@# the fixed file and 1 on the pre-fix file, so it passes clean source and is
	@# PROVEN able to fire. The presence check first stops the sweep passing
	@# vacuously if the abandon call is simply deleted.
	@grep -qF 'sd_AbandonRotationWindow("no writable bucket")' $(SD_MANAGER_SRC) \
	  || { echo "ERROR: $(SD_MANAGER_SRC): the no-writable-bucket rotation abort"; \
	       echo "       no longer abandons the rotation window (#757/#1055 r9)."; \
	       echo "       Its buffered bytes would then never be reported at all,"; \
	       echo "       and PIN G's sweep below would pass vacuously."; \
	       exit 1; }
	@n=`awk '{ hist[NR] = $$0 } \
	         /sd_AbandonRotationWindow\(/ && !/static void/ && $$0 !~ /^[ \t]*\*/ { \
	           for (k = NR - 1; k >= NR - 20 && k > 0; k--) { \
	             if (hist[k] ~ /currentProcessState[ \t]*=[ \t]*SD_CARD_MANAGER_PROCESS_STATE_(IDLE|INIT)[ \t]*;/) { bad++; break } \
	           } \
	         } \
	         END { printf "%d\n", bad+0 }' $(SD_MANAGER_SRC)`; \
	 test "$$n" -eq 0 \
	  || { echo "ERROR: $(SD_MANAGER_SRC): $$n sd_AbandonRotationWindow() call(s)"; \
	       echo "       publish an IsIdle state BEFORE reporting discarded bytes"; \
	       echo "       (#1055 r9, expected 0). sd_card_manager_IsIdle() is what"; \
	       echo "       releases streaming.c's session-record hold, so it must mean"; \
	       echo "       'done reporting'. Publish the state AFTER the abandon call,"; \
	       echo "       which is what every other site in this file already does."; \
	       exit 1; }
	$(CC) $(CFLAGS) -DFW_LOG_MESSAGE_SIZE=$(LOG_MSG_SIZE) -o $(SUMBUDGET_BIN) test_1055_stream_end_summary_budget.c

# PR firmware#1153: one recursive mutex for the NVM API, guarding every
# TopLevelSettings/Wifi load-modify-save against the stale-load race
# between transports (#1153: a saver's LoadFromNvm -> modify one field ->
# SaveToNvm has no synchronization, so a concurrent saver's own stale load
# can silently revert the first saver's field).
#
# Neither nvm.c nor daqifi_settings.c is host-includable (Harmony,
# FreeRTOS, the PIC32 SFR headers), so -- same technique as $(SEQ908_BIN)
# and $(USECALTYPE_BIN) -- test_1153_nvm_recursive_lock.c models the lock
# span itself against an in-memory backing store, and the guards below pin
# the REAL sources: the recursive mutex and its three write/erase entry
# points in nvm.c, daqifi_settings_Update()'s lock/load/callback/save/unlock
# order in daqifi_settings.c, the 5 call sites this PR routes through it
# (app_SystemInit()'s 2 boot sequences, SCPIInterface.c's 3 savers), and
# ADCUseCalSetClaimed()'s own direct lock/unlock bracket in SCPIADC.c (not
# routed through daqifi_settings_Update() -- its sequence is interleaved
# with a second NVM read (daqifi_settings_ValidateADCCalBank) and a #1152
# readback-recovery path that must run AFTER the save but OUTSIDE this
# lock, and $(USECALTYPE_BIN) already pins that function's existing call
# sites and their order by exact text, so this reuses the same mutex
# directly instead of restructuring it).
#
# Comment lines are stripped before any "does X still call Y directly"
# search, same reason and same technique as $(USECALTYPE_BIN): this PR's
# own comments mention daqifi_settings_LoadFromNvm/SaveToNvm by name right
# next to the code that used to call them directly.
#
# NVM_SRC / NVM1153_BIN are assigned near the top of this file (with the
# other _BIN variables), not here -- see the comment at that assignment
# for why a prerequisite-list use in `run:` needs it defined before that
# point textually.
$(NVM1153_BIN): test_1153_nvm_recursive_lock.c test_framework.h \
                $(NVM_SRC) $(SETTINGS_SRC) $(APP_FREERTOS_SRC) \
                $(SCPI_IFACE_SRC) $(SCPIADC_SRC) $(RECIPES)
	@grep -qE 'xSemaphoreCreateRecursiveMutex(Static)?\(' $(NVM_SRC) \
	  || { echo "ERROR: $(NVM_SRC) no longer creates a RECURSIVE mutex."; \
	       echo "       A plain (non-recursive) mutex taken in both"; \
	       echo "       nvm_WriteRowtoAddr and the nvm_ErasePage it calls"; \
	       echo "       FROM INSIDE daqifi_settings_SaveToNvm would"; \
	       echo "       self-deadlock on every save, boot's included."; \
	       exit 1; }
	@grep -qF 'xSemaphoreTakeRecursive(' $(NVM_SRC) \
	  && grep -qF 'xSemaphoreGiveRecursive(' $(NVM_SRC) \
	  || { echo "ERROR: $(NVM_SRC)'s nvm_Lock()/nvm_Unlock() no longer use"; \
	       echo "       the recursive take/give pair -- see the recursive-"; \
	       echo "       mutex check above for why that matters."; \
	       exit 1; }
	@body=`sed -n '/^bool nvm_ErasePage(/,/^}/p' $(NVM_SRC) | tr -d '\r'`; \
	 test -n "$$body" \
	   || { echo "ERROR: nvm_ErasePage() was not found in $(NVM_SRC), or no"; \
	        echo "       longer opens at column 0."; exit 1; }; \
	 lk=`printf '%s\n' "$$body" | grep -n 'nvm_Lock();' | head -1 | cut -d: -f1`; \
	 ul=`printf '%s\n' "$$body" | grep -n 'nvm_Unlock();' | head -1 | cut -d: -f1`; \
	 test -n "$$lk" && test -n "$$ul" && test "$$lk" -lt "$$ul" \
	   || { echo "ERROR: nvm_ErasePage() in $(NVM_SRC) no longer brackets its"; \
	        echo "       body with nvm_Lock() ... nvm_Unlock() (lock='$$lk'"; \
	        echo "       unlock='$$ul')."; exit 1; }
	@body=`sed -n '/^bool nvm_WriteWordtoAddr(/,/^}/p' $(NVM_SRC) | tr -d '\r'`; \
	 test -n "$$body" \
	   || { echo "ERROR: nvm_WriteWordtoAddr() was not found in $(NVM_SRC),"; \
	        echo "       or no longer opens at column 0."; exit 1; }; \
	 lk=`printf '%s\n' "$$body" | grep -n 'nvm_Lock();' | head -1 | cut -d: -f1`; \
	 ul=`printf '%s\n' "$$body" | grep -n 'nvm_Unlock();' | head -1 | cut -d: -f1`; \
	 test -n "$$lk" && test -n "$$ul" && test "$$lk" -lt "$$ul" \
	   || { echo "ERROR: nvm_WriteWordtoAddr() in $(NVM_SRC) no longer"; \
	        echo "       brackets its body with nvm_Lock() ... nvm_Unlock()"; \
	        echo "       (lock='$$lk' unlock='$$ul'). This function has zero"; \
	        echo "       callers today, but the lock belongs at the owning"; \
	        echo "       layer regardless of today's call graph -- a future"; \
	        echo "       direct caller must not bypass it."; exit 1; }
	@body=`sed -n '/^bool nvm_WriteRowtoAddr(/,/^}/p' $(NVM_SRC) | tr -d '\r'`; \
	 test -n "$$body" \
	   || { echo "ERROR: nvm_WriteRowtoAddr() was not found in $(NVM_SRC),"; \
	        echo "       or no longer opens at column 0."; exit 1; }; \
	 lk=`printf '%s\n' "$$body" | grep -n 'nvm_Lock();' | head -1 | cut -d: -f1`; \
	 ul=`printf '%s\n' "$$body" | grep -n 'nvm_Unlock();' | head -1 | cut -d: -f1`; \
	 test -n "$$lk" && test -n "$$ul" && test "$$lk" -lt "$$ul" \
	   || { echo "ERROR: nvm_WriteRowtoAddr() in $(NVM_SRC) no longer"; \
	        echo "       brackets its body with nvm_Lock() ... nvm_Unlock()"; \
	        echo "       (lock='$$lk' unlock='$$ul'). daqifi_settings_SaveToNvm"; \
	        echo "       stages into the shared gTempFflashBuffer right before"; \
	        echo "       calling this -- without the lock, two concurrent"; \
	        echo "       saves can corrupt each other's readback comparison."; \
	        exit 1; }
	@ubody=`sed -n '/^bool daqifi_settings_Update(/,/^}/p' $(SETTINGS_SRC) | tr -d '\r'`; \
	 test -n "$$ubody" \
	   || { echo "ERROR: daqifi_settings_Update() was not found in"; \
	        echo "       $(SETTINGS_SRC), or no longer opens at column 0."; \
	        exit 1; }; \
	 lk=`printf '%s\n' "$$ubody" | grep -n 'nvm_Lock();' | head -1 | cut -d: -f1`; \
	 ld=`printf '%s\n' "$$ubody" | grep -n 'daqifi_settings_LoadFromNvm(type, settings)' | head -1 | cut -d: -f1`; \
	 fc=`printf '%s\n' "$$ubody" | grep -n 'fn(settings, loaded, context)' | head -1 | cut -d: -f1`; \
	 sv=`printf '%s\n' "$$ubody" | grep -n 'daqifi_settings_SaveToNvm(settings)' | head -1 | cut -d: -f1`; \
	 ul=`printf '%s\n' "$$ubody" | grep -n 'nvm_Unlock();' | head -1 | cut -d: -f1`; \
	 test -n "$$lk" && test -n "$$ld" && test -n "$$fc" && test -n "$$sv" && test -n "$$ul" \
	   && test "$$lk" -lt "$$ld" && test "$$ld" -lt "$$fc" \
	   && test "$$fc" -lt "$$sv" && test "$$sv" -lt "$$ul" \
	   || { echo "ERROR: daqifi_settings_Update() in $(SETTINGS_SRC) no"; \
	        echo "       longer runs LOCK -> load -> callback -> SaveToNvm ->"; \
	        echo "       UNLOCK in that order (lock='$$lk' load='$$ld'"; \
	        echo "       callback='$$fc' save='$$sv' unlock='$$ul'). This IS"; \
	        echo "       the #1153 fix: a lock that does not span the whole"; \
	        echo "       load-modify-save sequence leaves the stale-load"; \
	        echo "       window open."; exit 1; }
	@sbody=`sed -n '/^static scpi_result_t SCPI_SaveAutoPowerOnUsb(scpi_t \* context) {/,/^}/p' $(SCPI_IFACE_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$sbody" \
	   || { echo "ERROR: SCPI_SaveAutoPowerOnUsb() was not found in"; \
	        echo "       $(SCPI_IFACE_SRC), or no longer opens at column 0."; \
	        exit 1; }; \
	 printf '%s\n' "$$sbody" | grep -qF 'daqifi_settings_Update(' \
	   || { echo "ERROR: SCPI_SaveAutoPowerOnUsb() in $(SCPI_IFACE_SRC) no"; \
	        echo "       longer calls daqifi_settings_Update() -- #1153 routes"; \
	        echo "       its load-modify-save through that, not a bare"; \
	        echo "       LoadFromNvm/SaveToNvm pair."; exit 1; }; \
	 printf '%s\n' "$$sbody" | grep -q 'daqifi_settings_LoadFromNvm\|daqifi_settings_SaveToNvm' \
	   && { echo "ERROR: SCPI_SaveAutoPowerOnUsb() in $(SCPI_IFACE_SRC) still"; \
	        echo "       calls LoadFromNvm/SaveToNvm directly, alongside"; \
	        echo "       daqifi_settings_Update() -- an UNLOCKED second"; \
	        echo "       sequence on the same record."; exit 1; } || true
	@sbody=`sed -n '/^static scpi_result_t SCPI_SaveDataPrecision(scpi_t \* context) {/,/^}/p' $(SCPI_IFACE_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$sbody" \
	   || { echo "ERROR: SCPI_SaveDataPrecision() was not found in"; \
	        echo "       $(SCPI_IFACE_SRC), or no longer opens at column 0."; \
	        exit 1; }; \
	 printf '%s\n' "$$sbody" | grep -qF 'daqifi_settings_Update(' \
	   || { echo "ERROR: SCPI_SaveDataPrecision() in $(SCPI_IFACE_SRC) no"; \
	        echo "       longer calls daqifi_settings_Update() (#1153)."; \
	        exit 1; }; \
	 printf '%s\n' "$$sbody" | grep -q 'daqifi_settings_LoadFromNvm\|daqifi_settings_SaveToNvm' \
	   && { echo "ERROR: SCPI_SaveDataPrecision() in $(SCPI_IFACE_SRC) still"; \
	        echo "       calls LoadFromNvm/SaveToNvm directly, alongside"; \
	        echo "       daqifi_settings_Update()."; exit 1; } || true
	@sbody=`sed -n '/^static scpi_result_t SCPI_SaveDeviceName(scpi_t \* context) {/,/^}/p' $(SCPI_IFACE_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$sbody" \
	   || { echo "ERROR: SCPI_SaveDeviceName() was not found in"; \
	        echo "       $(SCPI_IFACE_SRC), or no longer opens at column 0."; \
	        exit 1; }; \
	 printf '%s\n' "$$sbody" | grep -qF 'daqifi_settings_Update(' \
	   || { echo "ERROR: SCPI_SaveDeviceName() in $(SCPI_IFACE_SRC) no longer"; \
	        echo "       calls daqifi_settings_Update() (#1153)."; exit 1; }; \
	 printf '%s\n' "$$sbody" | grep -q 'daqifi_settings_LoadFromNvm\|daqifi_settings_SaveToNvm' \
	   && { echo "ERROR: SCPI_SaveDeviceName() in $(SCPI_IFACE_SRC) still"; \
	        echo "       calls LoadFromNvm/SaveToNvm directly, alongside"; \
	        echo "       daqifi_settings_Update()."; exit 1; } || true
	@abody=`sed -n '/^void app_SystemInit() {/,/^}/p' $(APP_FREERTOS_SRC) | tr -d '\r'`; \
	 test -n "$$abody" \
	   || { echo "ERROR: app_SystemInit() was not found in"; \
	        echo "       $(APP_FREERTOS_SRC), or no longer opens at column 0."; \
	        exit 1; }; \
	 n=`printf '%s\n' "$$abody" | grep -v '^[[:space:]]*[*/]' | grep -cF 'daqifi_settings_Update('`; \
	 test "$$n" -eq 2 \
	   || { echo "ERROR: app_SystemInit() in $(APP_FREERTOS_SRC) calls"; \
	        echo "       daqifi_settings_Update() $$n time(s), want 2 (the"; \
	        echo "       TopLevelSettings boot sequence and the Wifi boot"; \
	        echo "       sequence -- #1153 routes BOTH through it, even"; \
	        echo "       though boot runs single-threaded, deliberately not"; \
	        echo "       carving out an exception to the pattern)."; exit 1; }; \
	 printf '%s\n' "$$abody" | grep -v '^[[:space:]]*[*/]' | grep -q 'daqifi_settings_LoadFromNvm\|daqifi_settings_SaveToNvm' \
	   && { echo "ERROR: app_SystemInit() in $(APP_FREERTOS_SRC) still calls"; \
	        echo "       LoadFromNvm/SaveToNvm directly -- #1153 routes both"; \
	        echo "       boot sequences through daqifi_settings_Update()"; \
	        echo "       instead, which calls those for you."; exit 1; } || true
	@cbody=`sed -n '/^static scpi_result_t ADCUseCalSetClaimed(scpi_t \* context) {/,/^}/p' $(SCPIADC_SRC) | tr -d '\r'`; \
	 test -n "$$cbody" \
	   || { echo "ERROR: ADCUseCalSetClaimed() was not found in"; \
	        echo "       $(SCPIADC_SRC), or no longer opens at column 0."; \
	        exit 1; }; \
	 lk=`printf '%s\n' "$$cbody" | grep -n 'daqifi_settings_Lock();' | head -1 | cut -d: -f1`; \
	 ld=`printf '%s\n' "$$cbody" | grep -n 'daqifi_settings_LoadFromNvm(DaqifiSettings_TopLevelSettings,' | head -1 | cut -d: -f1`; \
	 sv=`printf '%s\n' "$$cbody" | grep -n 'daqifi_settings_SaveToNvm(&tmpTopLevelSettings)' | head -1 | cut -d: -f1`; \
	 ul=`printf '%s\n' "$$cbody" | grep -c 'daqifi_settings_Unlock();'`; \
	 ulpos=`printf '%s\n' "$$cbody" | grep -n 'daqifi_settings_Unlock();' | tail -1 | cut -d: -f1`; \
	 test -n "$$lk" && test -n "$$ld" && test -n "$$sv" && test -n "$$ul" && test "$$ul" -ge 3 \
	   && test "$$lk" -lt "$$ld" && test "$$ld" -lt "$$sv" && test "$$sv" -lt "$$ulpos" \
	   || { echo "ERROR: ADCUseCalSetClaimed() in $(SCPIADC_SRC) no longer"; \
	        echo "       brackets load..save with daqifi_settings_Lock() /"; \
	        echo "       daqifi_settings_Unlock() (lock='$$lk' load='$$ld'"; \
	        echo "       save='$$sv' unlocks=$$ul lastUnlock='$$ulpos')."; \
	        echo "       Expect >= 3 unlocks: one per early-return out of the"; \
	        echo "       locked span (load failure, validate failure, the"; \
	        echo "       unreachable default case) plus the one after save."; \
	        exit 1; }
# #1153 round 2: the round-1 guards above pin daqifi_settings_Update()'s
# lock and nvm.c's own internal write/erase locks -- neither covers
# daqifi_settings_SaveToNvm()'s OWN erase -> stage-into-gTempFflashBuffer ->
# write span, which a DIRECT caller of SaveToNvm() (SCPILAN.c's two WiFi
# savers, daqifi_settings_SaveADCCalSettings()) reaches WITHOUT ever taking
# daqifi_settings_Update()'s lock. The two guards below pin the round-2 fix:
# SaveToNvm() and ClearNvm() now each take nvm_Lock() themselves, around
# their own whole body, nesting (recursive) with any outer hold. See
# test_1153_nvm_recursive_lock.c's Pin 4 for the model this fix closes.
#
# Both guards ALSO assert there is no 'return' between the lock and the
# unlock they find: a return in that span that does not itself call
# nvm_Unlock() first permanently deadlocks every future NVM operation, and
# -Werror cannot catch it (see the PR description). This is why both
# functions were restructured to a single exit point (set a result
# variable, unlock once, return it once) rather than unlocking before each
# early return -- the guard enforces that shape instead of trusting every
# return site to carry its own unlock.
	@sbody=`sed -n '/^bool daqifi_settings_SaveToNvm(DaqifiSettings\* settings) {/,/^}/p' $(SETTINGS_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$sbody" \
	   || { echo "ERROR: daqifi_settings_SaveToNvm() was not found in"; \
	        echo "       $(SETTINGS_SRC), or no longer opens at column 0."; \
	        exit 1; }; \
	 lk=`printf '%s\n' "$$sbody" | grep -n 'nvm_Lock();' | head -1 | cut -d: -f1`; \
	 cl=`printf '%s\n' "$$sbody" | grep -n 'daqifi_settings_ClearNvm(settings->type)' | head -1 | cut -d: -f1`; \
	 wr=`printf '%s\n' "$$sbody" | grep -n 'nvm_WriteRowtoAddr(address, gTempFflashBuffer)' | head -1 | cut -d: -f1`; \
	 ul=`printf '%s\n' "$$sbody" | grep -n 'nvm_Unlock();' | head -1 | cut -d: -f1`; \
	 test -n "$$lk" && test -n "$$cl" && test -n "$$wr" && test -n "$$ul" \
	   && test "$$lk" -lt "$$cl" && test "$$cl" -lt "$$wr" && test "$$wr" -lt "$$ul" \
	   || { echo "ERROR: daqifi_settings_SaveToNvm() in $(SETTINGS_SRC) no"; \
	        echo "       longer brackets ClearNvm() -> stage -> nvm_WriteRowtoAddr()"; \
	        echo "       with its OWN nvm_Lock() ... nvm_Unlock() (lock='$$lk'"; \
	        echo "       clear='$$cl' write='$$wr' unlock='$$ul')."; \
	        echo "       This is the #1153 round 2 fix: round 1's lock lived inside"; \
	        echo "       nvm.c's write/erase entry points only, which is AFTER"; \
	        echo "       this function has already staged the record into the"; \
	        echo "       shared gTempFflashBuffer -- a direct caller (SCPILAN.c's"; \
	        echo "       two WiFi savers, or SaveADCCalSettings) racing another"; \
	        echo "       direct caller in that window can have its own staged"; \
	        echo "       bytes overwritten before its own write reads them back"; \
	        echo "       out. See test_1153_nvm_recursive_lock.c Pin 4."; \
	        exit 1; }; \
	 nret=`printf '%s\n' "$$sbody" | awk -v lk="$$lk" -v ul="$$ul" 'NR>=lk && NR<ul { s=$$0; if (NR==lk) sub(/.*nvm_Lock\(\);/,"",s); if (s ~ /return/) print s }'`; \
	 test -z "$$nret" \
	   || { echo "ERROR: daqifi_settings_SaveToNvm() in $(SETTINGS_SRC) has a"; \
	        echo "       'return' between its nvm_Lock() (body line $$lk) and"; \
	        echo "       its nvm_Unlock() (body line $$ul): '$$nret'."; \
	        echo "       A return in that span that skips nvm_Unlock() first"; \
	        echo "       permanently deadlocks every future NVM operation --"; \
	        echo "       set 'result' and fall through to the single"; \
	        echo "       unlock-then-return at the bottom instead."; \
	        exit 1; }
	@cbody=`sed -n '/^bool daqifi_settings_ClearNvm(DaqifiSettingsType type) {/,/^}/p' $(SETTINGS_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	 test -n "$$cbody" \
	   || { echo "ERROR: daqifi_settings_ClearNvm() was not found in"; \
	        echo "       $(SETTINGS_SRC), or no longer opens at column 0."; \
	        exit 1; }; \
	 lk=`printf '%s\n' "$$cbody" | grep -n 'nvm_Lock();' | head -1 | cut -d: -f1`; \
	 er=`printf '%s\n' "$$cbody" | grep -n 'nvm_ErasePage(address)' | head -1 | cut -d: -f1`; \
	 ul=`printf '%s\n' "$$cbody" | grep -n 'nvm_Unlock();' | head -1 | cut -d: -f1`; \
	 test -n "$$lk" && test -n "$$er" && test -n "$$ul" \
	   && test "$$lk" -lt "$$er" && test "$$er" -lt "$$ul" \
	   || { echo "ERROR: daqifi_settings_ClearNvm() in $(SETTINGS_SRC) no"; \
	        echo "       longer brackets its nvm_ErasePage() call with its OWN"; \
	        echo "       nvm_Lock() ... nvm_Unlock() (lock='$$lk' erase='$$er'"; \
	        echo "       unlock='$$ul')."; \
	        echo "       ClearNvm() is a public entry point in its own right,"; \
	        echo "       exactly like nvm_WriteWordtoAddr() in nvm.c (which"; \
	        echo "       stays locked despite zero callers today) -- a future"; \
	        echo "       direct caller must not be able to bypass this lock by"; \
	        echo "       skipping SaveToNvm()."; \
	        exit 1; }; \
	 nret=`printf '%s\n' "$$cbody" | awk -v lk="$$lk" -v ul="$$ul" 'NR>=lk && NR<ul { s=$$0; if (NR==lk) sub(/.*nvm_Lock\(\);/,"",s); if (s ~ /return/) print s }'`; \
	 test -z "$$nret" \
	   || { echo "ERROR: daqifi_settings_ClearNvm() in $(SETTINGS_SRC) has a"; \
	        echo "       'return' between its nvm_Lock() (body line $$lk) and"; \
	        echo "       its nvm_Unlock() (body line $$ul): '$$nret' -- a missed"; \
	        echo "       unlock deadlocks every future NVM operation."; \
	        exit 1; }
	$(CC) $(CFLAGS) -o $(NVM1153_BIN) test_1153_nvm_recursive_lock.c

# #1206: nvm.c's nine waits are bounded and nvm_ErasePage reports a failed
# erase. Unlike $(NVM1153_BIN) this is not a model: the test LINKS the real
# nvm.c (NVM1206_SRC), built against stubs/nvm_1206/, whose register and PLIB
# accessors are test functions that drive a simulated CP0 clock. Each case runs
# in a forked child under alarm(), so a wait that never ends shows up as a
# failed case instead of hanging the suite -- which is what the pre-#1206
# source does. clock_config.h is forwarded to the real one, so the budget the
# test exercises is the firmware's.
#
# The guard below is the one the #1206 issue thread asked for: #1153's guards
# pin only that nvm_Lock() precedes nvm_Unlock() in these three functions, not
# that every exit releases it. #1206 gave each a single exit (set `result`,
# restore DMA, unlock once, return once), so -- as $(NVM1153_BIN)'s round-2
# guards already do for SaveToNvm/ClearNvm -- this asserts no `return` sits
# between the lock and the unlock. The behavioural cases in the test cover the
# exits that exist today; this covers an early return added tomorrow.
NVM1206_STUB_HDRS := $(wildcard stubs/nvm_1206/*.h)
$(NVM1206_BIN): test_1206_nvm_bounded_waits.c test_framework.h $(NVM1206_SRC) \
                ../../firmware/src/HAL/NVM/nvm.h \
                ../../firmware/src/config/default/clock_config.h \
                $(NVM1206_STUB_HDRS) $(RECIPES)
	@for fn in nvm_ErasePage nvm_WriteWordtoAddr nvm_WriteRowtoAddr; do \
	  body=`sed -n "/^bool $$fn(/,/^}/p" $(NVM_SRC) | tr -d '\r' | grep -v '^[[:space:]]*[*/]'`; \
	  test -n "$$body" \
	    || { echo "ERROR: $$fn() was not found in $(NVM_SRC), or no longer"; \
	         echo "       opens at column 0."; exit 1; }; \
	  lk=`printf '%s\n' "$$body" | grep -n 'nvm_Lock();' | head -1 | cut -d: -f1`; \
	  ul=`printf '%s\n' "$$body" | grep -n 'nvm_Unlock();' | head -1 | cut -d: -f1`; \
	  nul=`printf '%s\n' "$$body" | grep -c 'nvm_Unlock();'`; \
	  test -n "$$lk" && test -n "$$ul" && test "$$lk" -lt "$$ul" && test "$$nul" = 1 \
	    || { echo "ERROR: $$fn() in $(NVM_SRC) no longer has exactly one"; \
	         echo "       nvm_Lock() ... nvm_Unlock() bracket (lock='$$lk'"; \
	         echo "       unlock='$$ul' unlocks=$$nul). #1206 gave it ONE exit."; \
	         exit 1; }; \
	  nret=`printf '%s\n' "$$body" | awk -v lk="$$lk" -v ul="$$ul" 'NR>lk && NR<ul && /return/'`; \
	  test -z "$$nret" \
	    || { echo "ERROR: $$fn() in $(NVM_SRC) has a 'return' between its"; \
	         echo "       nvm_Lock() and nvm_Unlock(): '$$nret'."; \
	         echo "       A return there leaves the NVM mutex held (every later"; \
	         echo "       NVM operation deadlocks) and can leave DMA suspended"; \
	         echo "       device-wide. Set 'result' and fall through to the"; \
	         echo "       single nvm_OpEnd() / nvm_Unlock() / return instead."; \
	         exit 1; }; \
	done
	$(CC) $(CFLAGS) -Wno-unused-parameter -Wno-old-style-declaration -Istubs/nvm_1206 -I../../firmware/src/HAL/NVM \
	  -o $@ test_1206_nvm_bounded_waits.c $(NVM1206_SRC)

clean:
	rm -f run_1767_build_kind
	rm -f $(HELP1689_BIN) gen_1689_bufsize.h gen_1689_help.h gen_1689_help.part gen_1689_wifi.h gen_1689_execwrite.h
	rm -f $(PB1567_BIN) $(PB1567_DEFS) $(PB1567_FNS)
	rm -f $(RINGMET1621_BIN) $(RINGMET1621_NOTE) $(RINGMET1621_DEFS)
	rm -f $(USBLOW1641_BIN) $(USBLOW1641_GEN)
	rm -f $(JSONFMT1550_BIN) $(JSONFMT1550_GEN)
	rm -f $(PWM1544_BIN) $(PWM1544_GEN) $(PWMOFF1547_BIN) $(PWMOFF1547_GEN)
	rm -f $(REALSCAN1124_BIN) $(REALSCAN1124_GEN)
	rm -f $(POWERSET1481_BIN)
	rm -f $(IFACE1536_BIN)
	rm -f $(SENDPATH1388_BIN) gen_1388_defs.h gen_1388_types.h gen_1388_funcs.h CircularBuffer_1388_uut.c
	rm -f $(INSP1368_BIN) $(INSP1368_GEN)
	rm -rf $(DIO1377_BIN) $(DIO1377_MUT_BIN) $(DIO1377_SESSION) $(DIO1377_FUNC) mut1377
	rm -f $(HIF881_BIN) $(HIF881SPI_BIN) $(HIF1592_BIN) $(HIF1592_BIN)_nohook $(WIFI881_BIN) $(WIFI881_GEN) $(WIFI881_DEFS)
	rm -f $(LOGRING1248_BIN) $(LOGRING1248_GEN)
	rm -f $(SDCRC_BIN) $(MD5_1672_BIN) $(SDWRITE_BIN) $(SDWRITE_UUT_OBJ) $(BOIF1337_BIN) $(SPIBUS1337_BIN) $(DETECT1657_BIN) $(HANDOVER1657_BIN)
	rm -f $(NVM1153_BIN) $(NVM1206_BIN)
	rm -f $(BTL1198_BIN) $(BTL1198_UUT_OBJ) $(BTL1198_MUT_BIN) $(BTL1198_MUT_OBJ)
	rm -rf $(BTL1198_MUT_DIR)
	rm -f $(BTLRVL_BIN) $(BTLRVL_UUT_OBJ)
	rm -rf run_btl_rvl_mutant
	rm -f $(SEQ908_BIN) \
	      $(CMDHIST_BIN) $(PBMASK62_BIN) $(PBMASK62_DEFS) $(PBMASK62_FIELDS)
	rm -f $(GIVEYIELD1787_BIN) gen_1787_give.h gen_1787_give.h.tmp
	rm -f $(TEAR904_BIN)
	rm -f $(SCPI1003_BIN) gen_1003_track_line_open.h gen_1003_track_line_open.h.tmp gen_1003_log_get.h gen_1003_log_get.h.tmp
	rm -f $(CRASH1190_BIN)
	rm -f $(SDLEAF1187_BIN) $(SDLEAF1187_GEN) $(BIN) $(UUT) $(FMT_BIN) $(AD7609_BIN) $(BENCH_BIN) $(JSONESC_BIN) $(LOGCHUNK1480_BIN) $(BOOTPREC910_BIN) $(SYSINFO_BIN) $(SUSPEND_BIN) $(DAC980_BIN) $(HELP_BIN) \
	      $(WAITLOOP_BIN) $(SDLOG_BIN) $(SCPI999_BIN) $(SUSPENDREASON_BIN) $(GEN_1000) $(LOGCEIL_BIN) \
	      $(SCAN1112_BIN) $(STARTARM_BIN) $(START_BIN) $(REPLYBUF_BIN) $(HEXWIN_BIN) $(LOGONCE_BIN) $(GEN_1125) $(FRAMEGATE1403_BIN) $(GEN_1403G) $(CAP1202_BIN) $(GEN_1202) $(ISRLOG1197_BIN) $(GEN_1197) \
	      $(STOP1201_BIN) $(STOP1201_GEN) $(STALL1492_BIN) $(STALL1492_GEN) $(SESSION1492_BIN) $(SESSION1492_GEN) $(UNDELIV1021_BIN) $(UNDELIV1021_GEN) $(BENCH1504_BIN) $(BENCH1504_GEN) $(DEFNAME1366_BIN) $(BENCHREP1336_BIN) $(OPERAND1386_BIN) $(OPERAND1386_GEN) $(OPERAND1386_DGEN) $(MASK1427_BIN) $(REMOUNT1422_BIN) $(MANIFEST1422_BIN) $(TAIL1445_BIN) $(IDLE1443_BIN) $(MEAS1443B_BIN) $(STALE1485_BIN) $(SINGLE1434_BIN) $(SDFREE1167_BIN) $(SDFREE1167_GEN) $(PARTSCAN1367_BIN) $(FOLDERS1532_BIN) $(SPACE1801_BIN) $(MOUNT1797_BIN) $(MOUNT1797_GEN) $(SWAP1390_BIN) $(SWAP1390_GEN) $(STATICQ1727_BIN) gen_1727_pool.c gen_1727_slot.h gen_1727_idx.h gen_1279_slot.h $(STANDBY1353_BIN) $(STANDBY1362_BIN) $(STANDBY1439_BIN) \
	      $(SDIDLE1279_BIN) $(SDIDLE1279_AUTOBUF) $(SDIDLE1279_DUE) $(SDIDLE1279_DEFS) \
	      $(WINCSWAP1279_BIN) $(WINCSWAP1279_GEN) $(OUT1279_BIN) $(OUT1279_DUE) $(OUT1279_RESTORE) $(OUT1279_DEFS) \
	      $(DACREINIT_BIN) $(CALFINITE_BIN) $(SDLOG1029_BIN) $(SDLOG1029_GEN) $(SDLOG1029_GEN).tmp \
	      $(USECALTYPE_BIN) $(NAME_BIN) $(FAILNEXT_BIN) $(FAILNEXT_REAL_BIN) $(ARM_BIN) $(SCPIDAC_RAILGATE_BIN) \
	      $(FORCEGATE_BIN) $(LOG1039_BIN) $(LOG1039_GEN) $(MANIFEST_BIN) $(GATE1124_BIN) $(BIN970) $(SUMBUDGET_BIN) $(BUTTONLATCH_BIN) $(APSTA1060_BIN) $(EVTFLAG1182_BIN) $(EVTFLAG1182_HELPERS) $(EVTFLAG1182_FLAGS) $(APPLY1583_BIN) $(APPLY1583_FNS) $(APPLY1583_FLAGS) $(APPLY1583_WIN) $(CLEAR1580_BIN) $(CLEAR1580_FNS) $(LINK1580_BIN) $(UPDATE1580_BIN) $(UPDATE1580_FN) $(DISABLE945_BIN) $(DISABLE945_UPD) $(DISABLE945_COLD) $(SUFFIX1585_BIN) $(SUFFIX1585_FN) $(EMIT1199_BIN) $(PREC1748_BIN) $(STAGE1347_BIN) $(EVICT996_BIN) $(FMT1156_BIN) $(TEXT1364_BIN) $(DIGITS1375_BIN) $(DIGITS1375_BIN).tmp $(ARMREFUSE_BIN) $(ARMEXIT_BIN) $(SDGETFRAME_BIN) $(SDGETHANDLER_BIN) $(SDGETPARSE_BIN) $(OPDIR1777_BIN) $(MICRORL1265_BIN) $(LANCRED1395_BIN) $(TCPISSUER1073_BIN) $(PARAMBOUND1401_BIN) $(ADMIT1410_BIN) $(RECVPEND1410_BIN)

# #1200: the three encoders must book the same loss for the same discard.
# A source-derived check rather than a mock, because a model of the encoders
# is a COPY that drifts -- same reasoning as $(BENCH_BIN)'s constant greps.
# #885: CONF:ADC:SAVEcal must stay behind the streaming claim guard. A static
# pin, like check-1200-parity -- there is no model to compile, because what is
# being held still is the guard's own text.
#
# ⛔ FUNCTION-SCOPED, and that is load-bearing rather than tidy. At
# 61a631745^ Streaming_BeginConfigChange appears TEN times in SCPIADC.c
# (other setters already used it) while CalSaveCommon did not exist at all,
# so a file-scoped grep for the guard PASSES on the broken revision.
.PHONY: check-885-savecal-claim
check-885-savecal-claim: check_885_savecal_claim_guard.py \
                   $(SCPIADC_SRC) $(SCPI_IFACE_SRC) $(RECIPES)
	@python3 check_885_savecal_claim_guard.py >/dev/null \
	  || { python3 check_885_savecal_claim_guard.py; exit 1; }

# #1266/#1351: the default name "DAQiFi" is reported as the suffixed name the
# WINC will use ("" before the MAC is known), on every interface. Pins the
# writer set of the cached MAC suffix (set where the WINC applies it, scrubbed
# at boot, NOT cleared where the WINC closes), its critical sections, and that
# LAN:SSID?, LAN:HOST?, SYSInfoPB ssid/host_name and SYSTem:INFo? all report
# through wifi_manager_ReportedName. Not host-includable, so the real sources
# are read (comments stripped) and the check proves its own mutants.
# #1124 r40 finding 1: the structure test_1124_overwrite_gate.c's
# `ownershipOutlivesHandle` model rests on, pinned against the real source
# (comments stripped). --self-test first: each pin must kill its mutant.
.PHONY: check-1124-r40-ownership
check-1124-r40-ownership: check_1124_r40_ownership.py $(SD_MANAGER_SRC) $(RECIPES)
	@python3 check_1124_r40_ownership.py --self-test $(SD_MANAGER_SRC) >/dev/null \
	  || { python3 check_1124_r40_ownership.py --self-test $(SD_MANAGER_SRC); exit 1; }
	@python3 check_1124_r40_ownership.py $(SD_MANAGER_SRC)

# #1124 r41: every write of the SD target NAME in SCPIStorageSD.c decides the
# overwrite grant in the same critical section (the r40 SD:BENCHmark HIGH: a
# ",1" staged for one name transferred to the benchmark's). Self-test first,
# so a check that has stopped seeing its subject cannot pass.
.PHONY: check-1124-r41-name-grant
check-1124-r41-name-grant: check_1124_r41_name_grant.py $(SD_BENCH_SRC) $(RECIPES)
	@python3 check_1124_r41_name_grant.py --self-test $(SD_BENCH_SRC) >/dev/null \
	  || { python3 check_1124_r41_name_grant.py --self-test $(SD_BENCH_SRC); exit 1; }
	@python3 check_1124_r41_name_grant.py $(SD_BENCH_SRC)

# #1124 r42: #1031's recovery advances past an EMPTY part a session start or
# rotation opened, once (bounded by partOpenedByRecovery), so a first write
# that fails with 0 bytes continues instead of meeting its own empty file at
# the overwrite gate. Pins the firmware to test_1124_overwrite_gate.c's model.
.PHONY: check-1124-r42-empty-part
check-1124-r42-empty-part: check_1124_r42_empty_part.py $(SD_MANAGER_SRC) $(RECIPES)
	@python3 check_1124_r42_empty_part.py --self-test $(SD_MANAGER_SRC) >/dev/null \
	  || { python3 check_1124_r42_empty_part.py --self-test $(SD_MANAGER_SRC); exit 1; }
	@python3 check_1124_r42_empty_part.py $(SD_MANAGER_SRC)

# #1365: #1031's recovery ends the session at the rotation ceiling
# (fileCounter >= SD_CARD_MANAGER_MAX_SPLIT_FILES) instead of advancing past
# it, out of the foreign-record range (#1124 Residual 9). Pins the firmware to
# test_1124_overwrite_gate.c's model, including the ceiling's value.
.PHONY: check-1365-recovery-ceiling
check-1365-recovery-ceiling: check_1365_recovery_ceiling.py $(SD_MANAGER_SRC) test_1124_overwrite_gate.c $(RECIPES)
	@python3 check_1365_recovery_ceiling.py --self-test $(SD_MANAGER_SRC) test_1124_overwrite_gate.c >/dev/null \
	  || { python3 check_1365_recovery_ceiling.py --self-test $(SD_MANAGER_SRC) test_1124_overwrite_gate.c; exit 1; }
	@python3 check_1365_recovery_ceiling.py $(SD_MANAGER_SRC) test_1124_overwrite_gate.c

# #1368: sd_InspectManifestPathOverwritable peeks SD_MANIFEST_PEEK_CHUNK and
# returns FAULT when the first line was not fully visible, before it
# classifies. Self-test first: each pin must kill its mutant.
.PHONY: check-1368-inspector-visible
check-1368-inspector-visible: check_1368_inspector_visible.py $(SD_MANAGER_SRC) $(RECIPES)
	@python3 check_1368_inspector_visible.py --self-test $(SD_MANAGER_SRC) >/dev/null \
	  || { python3 check_1368_inspector_visible.py --self-test $(SD_MANAGER_SRC); exit 1; }
	@python3 check_1368_inspector_visible.py $(SD_MANAGER_SRC)

# #1455: a host CLEAR_FEATURE(ENDPOINT_HALT) on the OUT endpoint is counted
# (gDrvUsbhsRxHaltClearCount, SYST:STR:STATS? UsbHostRxHaltClears) and the
# vendored RX clear is otherwise unchanged. The driver does not compile on the
# host, so this pins the real sources. Self-test first: each pin kills a mutant.
.PHONY: check-1455-rx-halt-clear
RXHALT1455_SRCS := ../../firmware/src/config/default/driver/usb/usbhs/src/drv_usbhs_device.c \
                   ../../firmware/src/config/default/driver/usb/usbhs/drv_usbhs.h \
                   ../../firmware/src/services/UsbCdc/UsbCdc.c \
                   ../../firmware/src/services/SCPI/SCPIInterface.c
check-1455-rx-halt-clear: check_1455_rx_halt_clear_wiring.py check_1427_mask_width_wiring.py $(RXHALT1455_SRCS) $(RECIPES)
	@python3 check_1455_rx_halt_clear_wiring.py --self-test >/dev/null \
	  || { python3 check_1455_rx_halt_clear_wiring.py --self-test; exit 1; }
	@python3 check_1455_rx_halt_clear_wiring.py

# #1449: the USB receive-path fields of SYST:STR:STATS? are wired to what they
# name, and the vendored driver additions behind them only observe. Self-test
# first: each pin kills a mutant.
.PHONY: check-1449-usb-rx-diag
check-1449-usb-rx-diag: check_1449_usb_rx_diag_wiring.py check_1455_rx_halt_clear_wiring.py check_1427_mask_width_wiring.py $(RXHALT1455_SRCS) $(RECIPES)
	@python3 check_1449_usb_rx_diag_wiring.py --self-test >/dev/null \
	  || { python3 check_1449_usb_rx_diag_wiring.py --self-test; exit 1; }
	@python3 check_1449_usb_rx_diag_wiring.py

# #1399: the SD:LISt? timeout reconciles the line state from the bytes the
# transport accepted. test_1003_1010 proves the helper (Util/SdReplyFraming.h);
# this pins that app_freertos.c records the word, SCPI_StorageSDListDir resets
# it before arming, and the timeout branch reconciles before its error.
.PHONY: check-1399-list-timeout-framing
CHECK1399_SRCS = --app $(APP_FREERTOS_SRC) --sd $(SD_BENCH_SRC)
check-1399-list-timeout-framing: check_1399_list_timeout_framing.py $(APP_FREERTOS_SRC) \
                                 $(SD_BENCH_SRC) $(RECIPES)
	@python3 check_1399_list_timeout_framing.py --self-test >/dev/null \
	  || { python3 check_1399_list_timeout_framing.py --self-test; exit 1; }
	@python3 check_1399_list_timeout_framing.py $(CHECK1399_SRCS) >/dev/null \
	  || { python3 check_1399_list_timeout_framing.py $(CHECK1399_SRCS); exit 1; }
	@python3 check_1399_list_timeout_framing.py $(CHECK1399_SRCS) --mutants >/dev/null \
	  || { python3 check_1399_list_timeout_framing.py $(CHECK1399_SRCS) --mutants; exit 1; }

# #1385: a USB SD:LISt? whose opener left sends the new opener nothing. Pins
# the pumped wait's per-slice latch check and SCPI_StorageSDListDir's re-check
# after a successful wait (audit r2: the wait's success return skips its own).
.PHONY: check-1385-list-reopen
CHECK1385_SRCS = --sd-manager $(SD_MANAGER_SRC) --sd-scpi $(SD_BENCH_SRC) --usb $(USBCDC_SRC)
check-1385-list-reopen: check_1385_list_reopen_wiring.py check_1399_list_timeout_framing.py \
                        test_1385_reopen_flush.py $(SD_MANAGER_SRC) $(SD_BENCH_SRC) $(USBCDC_SRC) $(RECIPES)
	@python3 check_1385_list_reopen_wiring.py --self-test >/dev/null \
	  || { python3 check_1385_list_reopen_wiring.py --self-test; exit 1; }
	@python3 check_1385_list_reopen_wiring.py $(CHECK1385_SRCS) >/dev/null \
	  || { python3 check_1385_list_reopen_wiring.py $(CHECK1385_SRCS); exit 1; }
	@python3 check_1385_list_reopen_wiring.py $(CHECK1385_SRCS) --mutants >/dev/null \
	  || { python3 check_1385_list_reopen_wiring.py $(CHECK1385_SRCS) --mutants; exit 1; }
	@python3 test_1385_reopen_flush.py --usb $(USBCDC_SRC) >/dev/null \
	  || { python3 test_1385_reopen_flush.py --usb $(USBCDC_SRC); exit 1; }
	@python3 test_1385_reopen_flush.py --usb $(USBCDC_SRC) --mutants >/dev/null \
	  || { python3 test_1385_reopen_flush.py --usb $(USBCDC_SRC) --mutants; exit 1; }

# fw#1490: a DTR edge (either direction) ends a USB-task write wait and cancels
# the previous opener's armed transfer AT the edge. Runs the real UsbCdc.c
# waits through test_1385's extractor, plus the handler's latch/wake wiring.
.PHONY: check-1490-dtr-wait-cancel
check-1490-dtr-wait-cancel: test_1490_dtr_wait_cancel.py test_1385_reopen_flush.py \
                            check_1399_list_timeout_framing.py $(USBCDC_SRC) $(RECIPES)
	@python3 test_1490_dtr_wait_cancel.py --usb $(USBCDC_SRC) >/dev/null \
	  || { python3 test_1490_dtr_wait_cancel.py --usb $(USBCDC_SRC); exit 1; }
	@python3 test_1490_dtr_wait_cancel.py --usb $(USBCDC_SRC) --mutants >/dev/null \
	  || { python3 test_1490_dtr_wait_cancel.py --usb $(USBCDC_SRC) --mutants; exit 1; }

# #1474 (GET half): an SD:GET that fails before its file is open (mount retries
# exhausted, unsupported filesystem, drive select, failed open) latches its
# error and then ends. SD:LISt? is deferred to #1479. Behavioural: compiles the
# REAL sd_get_fail_before_open() and each failure arm out of sd_card_manager.c
# and runs them; --self-test requires every mutant to fail a named case.
.PHONY: check-1474-mount-failure-reported
check-1474-mount-failure-reported: check_1474_mount_failure_reported.py \
                                   check_1427_mask_width_wiring.py $(SD_MANAGER_SRC) \
                                   $(FW_SVC)/sd_card_services/sd_card_manager.h \
                                   $(FW_SVC)/sd_card_services/sd_get_frame.h \
                                   $(RECIPES)
	@python3 check_1474_mount_failure_reported.py >/dev/null \
	  || { python3 check_1474_mount_failure_reported.py; exit 1; }
	@python3 check_1474_mount_failure_reported.py --self-test >/dev/null \
	  || { python3 check_1474_mount_failure_reported.py --self-test; exit 1; }

# #1478: a drive select that keeps failing gives the armed operation up after
# SD_DRIVE_SELECT_MAX_FAILURES consecutive failures, instead of re-mounting
# forever (INIT zeroes mountRetryCount, so nothing bounded it). Behavioural:
# compiles the REAL sd_SelectDrive, sd_DriveSelectStep and failure arm, pins
# the recovery budget after a give-up and that INIT cannot reset the count;
# --self-test requires every mutant to fail a named case.
.PHONY: check-1478-drive-select-bound
check-1478-drive-select-bound: check_1478_drive_select_bound.py \
                               check_1474_mount_failure_reported.py \
                               check_1427_mask_width_wiring.py $(SD_MANAGER_SRC) \
                               $(FW_SVC)/sd_card_services/sd_card_manager.h \
                               $(FW_SVC)/sd_card_services/sd_get_frame.h \
                               $(RECIPES)
	@python3 check_1478_drive_select_bound.py >/dev/null \
	  || { python3 check_1478_drive_select_bound.py; exit 1; }
	@python3 check_1478_drive_select_bound.py --self-test >/dev/null \
	  || { python3 check_1478_drive_select_bound.py --self-test; exit 1; }

# #1479: an SD waiter (SD:LISt?, SD:DELete, SD:SPACe?) accepts only its OWN
# operation's completion and result. Behavioural: compiles the REAL ticket code
# out of sd_card_manager.c (signal helpers, both waits, open/abandon, TryClaim)
# and runs the cross-transport race from the issue plus the edge cases; pins
# every give site and the three handlers; --self-test requires every mutant to
# fail a named case.
.PHONY: check-1479-op-completion-bound
check-1479-op-completion-bound: check_1479_op_completion_bound.py \
                                check_1474_mount_failure_reported.py \
                                check_1427_mask_width_wiring.py $(SD_MANAGER_SRC) \
                                $(FW_SVC)/sd_card_services/sd_card_manager.h \
                                $(SD_BENCH_SRC) $(RECIPES)
	@python3 check_1479_op_completion_bound.py >/dev/null \
	  || { python3 check_1479_op_completion_bound.py; exit 1; }
	@python3 check_1479_op_completion_bound.py --self-test >/dev/null \
	  || { python3 check_1479_op_completion_bound.py --self-test; exit 1; }

.PHONY: check-1266-suffix-flag
CHECK1266_SRCS = --src $(WIFI_MGR_SRC) --scpilan $(SCPILAN1266_SRC) \
                 --pbenc $(NANOPB_ENC_SRC) --iface $(SCPI_IFACE_SRC)
SCPILAN1266_SRC := ../../firmware/src/services/SCPI/SCPILAN.c
check-1266-suffix-flag: check_1266_default_suffix_flag.py $(WIFI_MGR_SRC) \
                        $(SCPILAN1266_SRC) $(NANOPB_ENC_SRC) $(SCPI_IFACE_SRC) $(RECIPES)
	@python3 check_1266_default_suffix_flag.py --self-test >/dev/null \
	  || { python3 check_1266_default_suffix_flag.py --self-test; exit 1; }
	@python3 check_1266_default_suffix_flag.py $(CHECK1266_SRCS) >/dev/null \
	  || { python3 check_1266_default_suffix_flag.py $(CHECK1266_SRCS); exit 1; }
	@python3 check_1266_default_suffix_flag.py $(CHECK1266_SRCS) --mutants >/dev/null \
	  || { python3 check_1266_default_suffix_flag.py $(CHECK1266_SRCS) --mutants; exit 1; }

# #1569/#1570: a JSON client gets every sample set, also after a backlog, and
# each tick's digital value in its own set's object. The REAL Json_Encode and
# its helpers are taken verbatim (only the switch cases for fields streaming
# never asks for are cut, and the check verifies both halves of that), with
# AInSample.h's slot accessors, driven by streaming.c's own batch-loop
# constants, and the output is parsed as a stream of JSON objects with every
# repeated key reported. The self-test's first mutant is #1569's main
# behaviour (every queued sample set into one object).
.PHONY: check-1569-json-backlog
check-1569-json-backlog: check_1569_json_backlog.py ../../firmware/src/services/JSON_Encoder.c \
                         ../../firmware/src/services/streaming.c \
                         ../../firmware/src/Util/StreamingBufferPool.h \
                         ../../firmware/src/state/data/AInSample.h $(RECIPES)
	@python3 check_1569_json_backlog.py --self-test ../../firmware/src/services/JSON_Encoder.c >/dev/null \
	  || { python3 check_1569_json_backlog.py --self-test ../../firmware/src/services/JSON_Encoder.c; exit 1; }
	@python3 check_1569_json_backlog.py ../../firmware/src/services/JSON_Encoder.c

# #1569 (A): the 1-channel JSON-over-USB cap with the digital port on is 70 % of
# the 8602 Hz additive cap, derived from the same 93001 ns period. The REAL
# Streaming_TransportMaxFreq and its two constants are taken verbatim from
# streaming.h and run over every interface/encoding/variant; the call site in
# streaming.c is pinned to pass the DIO global-enable flag. The first mutant is
# main's function.
.PHONY: check-1569-dio-json-cap
check-1569-dio-json-cap: check_1569_dio_json_cap.py ../../firmware/src/services/streaming.h \
                         ../../firmware/src/services/streaming.c \
                         ../../firmware/src/Util/StreamingBufferPool.h $(RECIPES)
	@CC="$(CC)" python3 check_1569_dio_json_cap.py

# #1628: a USB stream that also logs to SD is capped for the SD log too: the
# cap and START share one SD-logging predicate, and USB + log is bounded by the
# min of the USB, SD and USB+SD transport curves plus the NQ1 SD writer term.
.PHONY: check-1628-sd-logging-cap
check-1628-sd-logging-cap: check_1628_sd_logging_cap.py ../../firmware/src/services/streaming.h \
                           ../../firmware/src/services/streaming.c \
                           ../../firmware/src/services/SCPI/SCPIInterface.c $(RECIPES)
	@CC="$(CC)" python3 check_1628_sd_logging_cap.py --self-test >/dev/null \
	  || { CC="$(CC)" python3 check_1628_sd_logging_cap.py --self-test; exit 1; }
	@CC="$(CC)" python3 check_1628_sd_logging_cap.py

# #1653: a digital-only session is capped as one channel by the transport and
# SD writer terms.
.PHONY: check-1653-digital-only-cap
check-1653-digital-only-cap: check_1653_digital_only_cap.py ../../firmware/src/services/streaming.h \
                             ../../firmware/src/services/streaming.c $(RECIPES)
	@CC="$(CC)" python3 check_1653_digital_only_cap.py --self-test >/dev/null \
	  || { CC="$(CC)" python3 check_1653_digital_only_cap.py --self-test; exit 1; }
	@CC="$(CC)" python3 check_1653_digital_only_cap.py

.PHONY: check-1200-parity
check-1200-parity: check_1200_eviction_loss_parity.py \
                   $(CSV_ENC_SRC) $(NANOPB_ENC_SRC) $(JSON_ENC_SRC) $(STREAMING_HDR) \
                   ../../docs/STREAMING_AND_ADC.md $(RECIPES)
	@python3 check_1200_eviction_loss_parity.py >/dev/null \
	  || { python3 check_1200_eviction_loss_parity.py; exit 1; }

.PHONY: run clean
