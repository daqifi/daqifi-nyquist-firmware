/* ==========================================================================
 * test_1003_1010_compound_error_line.c
 *
 * #1003 ("A compound message's error line is written into the unterminated
 * query response, corrupting the reply") and #1010 ("An error inside a
 * compound program message is glued onto the previous result") -- same root
 * defect, reported independently.
 *
 * Root cause: processCommand() (parser.c) wrote a compound-message ';'
 * separator SPECULATIVELY, before knowing whether the unit it precedes would
 * succeed. SCPI_ErrorPushEx() -> SCPI_ErrorEmit() (error.c) then emits an
 * error SYNCHRONOUSLY, through the very same interface->write() a query
 * result uses, while SCPI_Parse() defers a successful query's own line
 * ending to a single end-of-message writeNewLine(). Three shapes, all
 * reachable on `main` from any callback that raises after an earlier unit in
 * the same compound message succeeded -- not specific to one command:
 *   1. is_query unit fails: the speculative ';' is already on the wire,
 *      immediately ahead of the error text ("value;**ERROR: ...").
 *   2. non-query unit fails: no separator was ever written (the speculative
 *      write is gated on is_query), so the error glues straight onto the
 *      prior result ("value**ERROR: ...").
 *   3. an undefined header is rejected directly in SCPI_Parse(), bypassing
 *      processCommand()'s separator logic entirely -- same glue as (2).
 * Every case also leaves a spurious blank line at message end: the error's
 * own hardcoded line ending plus SCPI_Parse()'s deferred writeNewLine() both
 * fire, because nothing marks the still-open result as "closed".
 *
 * Fix shape (see docs/BUILD_AND_TOOLCHAIN.md's #1003/#1010 rows):
 *   - New scpi_t.pending_delimiter (types.h). processCommand() ARMS it
 *     instead of writing ';' immediately.
 *   - SCPI_ErrorEmit() (error.c) discards a still-armed flag before it can
 *     reach the wire, and -- when an earlier unit's result is unterminated
 *     (first_output == FALSE) at the moment a real error (err != 0) is
 *     emitted -- writes SCPI_LINE_ENDING to close it out first, then marks
 *     it closed so the deferred writeNewLine() does not add a second, blank
 *     line.
 *   - writeNewLine() re-arms first_output = TRUE after writing, and
 *     SCPI_Init() sets first_output = TRUE over the zeroing memset, so an
 *     error raised OUTSIDE a parse (SCPI_Input()'s own buffer-overrun push,
 *     or simply before the first parse ever runs) does not inherit a stale
 *     FALSE and get a spurious leading blank line of its own.
 *   - The armed flag is consumed at the ONE point every write funnels
 *     through regardless of path: SCPI_FlushPendingDelimiter()
 *     (SCPIInterface.c), which both transports' interface->write()
 *     implementations (SCPI_USB_Write, SCPI_TCP_Write) call before their own
 *     payload. That covers a query's SCPI_ResultXxx() output AND a
 *     callback's direct interface->write() calls (SYSTem:STORage:SD:LISt?,
 *     SYST:LOG?, and the rest of the ~20 direct-write query callbacks) with
 *     the SAME mechanism, so the compound separator lands correctly for
 *     either shape without auditing each callback individually.
 *
 * Round 1 fix (Qodo /agentic_review on this PR, "Storage failures still add
 * blank lines"): the FIRST cut of the above used !first_output, not
 * line_open, to decide whether an error needs a closing line first --
 * first_output answers "has ANY unit in this compound message produced
 * output yet" (message-level), which is the wrong question for THIS
 * decision. A direct-write callback that closes its OWN line before raising
 * (SCPIStorageSD.c's SCPI_CheckSDCardPresent() writes a message that already
 * ends "\r\n", then pushes an error) was still seeing first_output FALSE
 * from an EARLIER, unrelated unit's still-open result, and got a second,
 * spurious "\r\n" inserted ahead of its already-terminated diagnostic. New
 * scpi_t.line_open, tracked at the same transport-write funnel
 * (SCPI_TrackLineOpen(), called after the real payload write) answers the
 * narrower, correct question -- does the wire right now end in a terminator
 * -- for BOTH write shapes. See TestTerminatedFailQuery() below, which
 * mirrors SCPI_CheckSDCardPresent()'s exact shape.
 *
 * #1115 CORRECTION: the "That covers ... (SYSTem:STORage:SD:LISt?, ...)"
 * claim two paragraphs up was wrong. SD:LISt?'s payload is delivered by the
 * SD task (sd_card_manager_DataReadyCB(), app_freertos.c) straight into
 * UsbCdc_WriteToBuffer()/wifi_tcp_server_WriteBuffer() -- it never reaches
 * interface->write() at all, so neither pending_delimiter nor line_open was
 * ever tracked for it. See the #1115 section below (TEST:BYPASS? and its
 * tests) for the fix and the four findings it closes.
 *
 * #1115 ROUND 3 (audit round 2, arbiter verdict comment 5703331367): three
 * more defects, all in round 1/2's OWN code -- the round-3 signal that a
 * per-callback patch was the wrong shape. Fixed instead at the two places
 * every unit and every transport write actually crosses:
 *   - processCommand() (parser.c) now flushes a still-armed
 *     pending_delimiter through writeData() itself, right before the
 *     top-of-function assignment would otherwise silently overwrite it --
 *     covers ANY callback that returns SCPI_RES_OK having made zero writes
 *     at all (finding 0/2), not just the ones round 2 special-cased through
 *     writeData()'s len==0 branch.
 *   - The line_open reconciliation the round-2 Qodo finding added is now
 *     gated on is_query -- it exists to place the ';' between QUERY result
 *     fields, and a non-query unit's own direct write must not be misread
 *     as one (finding 4).
 *   - TestWrite()'s mirror of SCPI_TrackLineOpen() now tracks a flush-only
 *     zero-length write as opening the line, matching the real fix
 *     (finding 1/3) -- see its own updated comment.
 * See the new tests after the #1115 round-1 section below.
 *
 * Host-testability: same situation as #999's own test (see that file's
 * header) -- SCPIInterface.c, UsbCdc.c and wifi_tcp_server.c are not
 * includable on a host (FreeRTOS + the full USB/WiFi driver graph), but
 * parser.c/error.c (the actual vendored fix) are plain portable C and link
 * standalone. TestWrite() below re-implements SCPI_FlushPendingDelimiter()'s
 * one decision (not merely something similar -- the identical
 * "pending_delimiter -> write ';', clear flag, then the payload" shape,
 * #1115: no longer gated on len > 0, see TestWrite()'s own comment) so this
 * test exercises the REAL parser.c/error.c and a faithful stand-in for the
 * transport side. The Makefile's run_1003_tests recipe
 * greps the real SCPIInterface.c/UsbCdc.c/wifi_tcp_server.c to keep that
 * stand-in honest -- see its own comment for what it pins.
 *
 * "Prove the fix fails before it passes" (per this fire's brief) was done
 * interactively, not as a committed test: parser.c/error.c/types.h were
 * reverted to pristine origin/main and a throwaway probe using this same
 * capture-everything shape was run against them, reproducing all three wire
 * shapes above byte-for-byte before the fix was reapplied. Reported in the
 * PR body rather than carried here, because a pre-fix build of THIS file
 * cannot even compile (pending_delimiter does not exist yet on that source).
 * ========================================================================== */
#include "test_framework.h"

#include <stdio.h>
#include <string.h>

#include "scpi/scpi.h"

/* #1115 round 9: the REAL SCPI_TrackLineOpen(), extracted verbatim from
 * SCPIInterface.c by the Makefile's run_1003_tests recipe (sed between its
 * column-0 signature and closing brace). It needs only libscpi's scpi_t,
 * SCPI_LINE_ENDING and <string.h>, so it compiles on a host where the rest
 * of SCPIInterface.c cannot. Until round 9 TestWrite() carried a hand MIRROR
 * of it, which is how its LF-only blind spot (item 6 below) could be fixed
 * in one copy and not the other. */
void SCPI_TrackLineOpen(scpi_t * context, const char * data, size_t len,
                        scpi_bool_t delimiterFlushed);

/* #1403: the REAL transport funnel too -- SCPI_WriteWithRetry,
 * SCPI_FlushPendingDelimiter, SCPI_TransportWrite and SCPI_WriteFraming are
 * extracted from SCPIInterface.c into the same generated header, so TestWrite()
 * below is production's write path, not a mirror of it. What they need from
 * FreeRTOS and streaming.c is faked here. */
#include <stdbool.h>
#include <stdint.h>
typedef size_t (*ScpiTransportWriteFn)(const char* data, size_t len);
typedef bool (*ScpiFramingGateFn)(bool* pCounted);
#define SCPI_WRITE_MAX_RETRIES      200
#define SCPI_WRITE_RETRY_DELAY_MS   5
#define pdMS_TO_TICKS(ms) (ms)
/* #1689: the retry loop's sleeps are where the WINC task can close the
 * issuer's connection or accept a new one; gOnDelayAt fires gOnDelay once on
 * that numbered sleep (1-based). */
static int gDelays;
static int gOnDelayAt;
static void (*gOnDelay)(void);
static void vTaskDelay(unsigned ticks) {
    (void) ticks;
    if (++gDelays == gOnDelayAt && gOnDelay != NULL) {
        gOnDelay();
    }
}

/* #1689: the TCP connection, as wifi_tcp_server.c publishes it -- a socket
 * (-1 = none) and a generation bumped on every accept -- and the generation
 * of the client that issued the running command. The predicate is
 * ConnIsCurrent's (#599): the issuer still owns the slot only if a client is
 * connected AND the generation is the issuer's. (unused: so a mutant that
 * drops a call still builds and has to FAIL.) */
static bool gCtxIsTcp;
static int gSocket;
static unsigned gConnGen, gIssuerGen;
static int gLogE;
#define LOG_E(...) (gLogE++)
__attribute__((unused)) static bool wifi_tcp_server_ContextIsTcp(const scpi_t * c) { (void) c; return gCtxIsTcp; }
__attribute__((unused)) static unsigned wifi_tcp_server_GetIssuerGeneration(void) { return gIssuerGen; }
__attribute__((unused)) static bool wifi_tcp_server_ConnIsCurrent(unsigned g) { return gSocket >= 0 && gConnGen == g; }
static void CloseIssuer(void) { gSocket = -1; }
static void CloseIssuerAndAcceptAnother(void) { gSocket = -1; gConnGen++; gSocket = 5; }

/* The transport's stream state, and the in-flight count its gate raises. */
static bool gStreamOnMe;
static int gGateOutstanding;
static void Streaming_ExitGatedCommand(void) { gGateOutstanding--; }
/* Mirrors Streaming_BeginErrorEcho()'s two outcomes that matter here: quiet
 * (a stream on this transport, nothing counted) or write, counted. */
static bool FakeGate(bool * pCounted) {
    if (gStreamOnMe) {
        *pCounted = false;
        return false;
    }
    *pCounted = true;
    gGateOutstanding++;
    return true;
}

size_t SCPI_WriteWithRetry(ScpiTransportWriteFn writeFn, const char* data, size_t len);
size_t SCPI_FlushPendingDelimiter(scpi_t * context, ScpiTransportWriteFn writeFn,
                                  size_t nextWriteLen);
const char * SCPI_ErrorLineLead(const scpi_t * context);
size_t SCPI_TransportWrite(scpi_t * context, ScpiTransportWriteFn writeFn,
                           ScpiFramingGateFn mayFrame, const char * data, size_t len);
size_t SCPI_WriteFraming(scpi_t * context, const char * data, size_t len);
size_t SCPI_WriteBinary(scpi_t * context, const void * data, size_t len);
void SCPI_ReplyCutLoss(scpi_t * context);  /* SCPIInterface.h; defined below */
#include "gen_1003_track_line_open.h"

/* #1689 (PR #1715 audit r1, finding 0): SYST:LOG? end to end. The shipped
 * SCPI_SysLogGet and LogMessageDump are spliced in (gen_1003_log_get.h) over
 * the real LogRing, sized from Logger.h by the Makefile; one task here, so the
 * mutex is a stub, and there is no crash record. */
#define LOG_RING_CAPACITY LOG_MAX_ENTRY_COUNT
#define LOG_RING_MSG_SIZE LOG_MESSAGE_SIZE
#include "LogRing.h"
typedef void * SemaphoreHandle_t;
#define portMAX_DELAY 0xFFFFFFFFu
#define pdTRUE 1
static int xSemaphoreTake(SemaphoreHandle_t m, uint32_t t) { (void) m; (void) t; return pdTRUE; }
static int xSemaphoreGive(SemaphoreHandle_t m) { (void) m; return pdTRUE; }
static struct {
    LogRing ring;
    SemaphoreHandle_t mutex;
} logBuffer = { .mutex = (SemaphoreHandle_t) 1 };
static int gResetOneShots;
static void Logger_ResetOneShots(void) { gResetOneShots++; }
typedef struct { int unused; } CrashRecordView;
#define CRASH_LINE_MAX 160
static bool CrashRecord_Read(CrashRecordView * v) { (void) v; return false; }
static size_t CrashRecord_Format(char * out, size_t cap, const CrashRecordView * v) {
    (void) out; (void) cap; (void) v;
    return 0;
}
static bool LogMessageDumpBegin(void) { return false; }
static void LogMessageDumpEnd(void) { }
bool LogMessageDump(scpi_t * context);
#include "gen_1003_log_get.h"
/* #1399: the listing-timeout reconcile the device runs, compiled as is. */
#include "../../firmware/src/Util/SdReplyFraming.h"

/* ---- minimal scpi_interface_t: mirrors the #1003/#1010 fix's transport
 * side (SCPI_USB_Write/SCPI_TCP_Write + SCPI_FlushPendingDelimiter +
 * SCPI_TrackLineOpen), capture everything else --------------------------- */

#define CAPTURE_SIZE 512

typedef struct {
    char   data[CAPTURE_SIZE];
    size_t len;
} WriteCapture;

static WriteCapture gCapture;

/* #1403 (T4): a stall. Once the capture reaches gStallFrom bytes, the next
 * gStallBudget calls accept nothing -- enough for SCPI_WriteWithRetry() to
 * give up short, as it does when the host stops reading. */
static size_t gStallFrom = SIZE_MAX;
static int gStallBudget;

/* #1689: every call into the transport, accepted or refused -- what a cut
 * message must stop spending. */
static int gTransportCalls;

static size_t CaptureWrite(const char * data, size_t len) {
    size_t n = len;
    gTransportCalls++;
    if (gStallBudget > 0 && gCapture.len + n > gStallFrom) {
        if (gCapture.len >= gStallFrom) {
            gStallBudget--;
            return 0;
        }
        n = gStallFrom - gCapture.len;
    }
    if (gCapture.len + n > CAPTURE_SIZE) {
        n = CAPTURE_SIZE - gCapture.len;
    }
    memcpy(gCapture.data + gCapture.len, data, n);
    gCapture.len += n;
    return n;
}

/* #1403: production's write path itself (SCPI_USB_Write/SCPI_TCP_Write are
 * now one call to it; the Makefile pins that). */
static size_t TestWrite(scpi_t * context, const char * data, size_t len) {
    return SCPI_TransportWrite(context, CaptureWrite, FakeGate, data, len);
}

/* Mirrors SCPI_USB_Error/SCPI_TCP_Error's echoed path: the REAL
 * SCPI_ErrorLineLead() (extracted with SCPI_TrackLineOpen, see the include at
 * the top) ahead of the same format string, in one write through
 * context->interface->write() -- so the error's text also passes through
 * TestWrite() above, exactly as in production. (The mid-stream branch that
 * writes only the lead is not modelled: there is no stream here.) */
static int TestError(scpi_t * context, int_fast16_t err) {
    if (err != 0) {
        char ip[100];
        const char * err_str = SCPI_ErrorTranslate(err);
        if (err_str == NULL) {
            err_str = "Unknown";
        }
        const char * lead = SCPI_ErrorLineLead(context);
        bool counted = false;
        /* #1403: the mid-stream branch, as SCPI_USB_Error/SCPI_TCP_Error:
         * no error line, the lead alone as framing (Makefile-pinned). */
        if (!FakeGate(&counted)) {
            if (lead[0] != '\0') {
                (void) SCPI_WriteFraming(context, lead, strlen(lead));
            }
            return 0;
        }
        int n = snprintf(ip, sizeof(ip), "%s**ERROR: %d, \"%s\"\r\n",
                         lead, (int32_t) err, err_str);
        if (n > 0) {
            context->interface->write(context, ip, (size_t) n);
        }
        if (counted) {
            Streaming_ExitGatedCommand();
        }
    }
    return 0;
}

static scpi_result_t TestControl(scpi_t * context, scpi_ctrl_name_t ctrl, scpi_reg_val_t val) {
    (void) context; (void) ctrl; (void) val;
    return SCPI_RES_OK;
}

static scpi_result_t TestFlush(scpi_t * context) {
    (void) context;
    return SCPI_RES_OK;
}

static scpi_interface_t gTestInterface = {
    .error = TestError,
    .write = TestWrite,
    .control = TestControl,
    .flush = TestFlush,
    .reset = NULL,
};

/* ---- test command table -------------------------------------------------
 * *OK?         -- succeeds via SCPI_ResultCharacters (the "mediated" path
 *                 the majority of query callbacks use). A COMMON command
 *                 (leading '*'), used as every scenario's first unit for the
 *                 same reason every #1003/#1010 reproduction below leads
 *                 with *IDN?: composeCompoundCommand() (utils.c) treats a
 *                 second unit that starts with neither '*' nor ':' as a
 *                 RELATIVE header under the previous unit's own path --
 *                 "TEST:OK?;TEST:FAIL?" is composed into "TEST:TEST:FAIL?"
 *                 and (correctly) rejected as an undefined header, not what
 *                 this file means to test. "Previous command was common
 *                 command -- nothing to do" (utils.c) short-circuits that
 *                 composition, exactly as it does for real *IDN?-led
 *                 compound messages, so every unit after the first is
 *                 written out in full below.
 * TEST:FAIL?   -- a query that always fails without writing anything, e.g.
 *                 SCPI_NotImplemented (SYSTem:COMMunicate:LAN:DNS2?, #1003's
 *                 own reproduction).
 * TEST:FAILSET -- a non-query command that always fails without writing
 *                 anything, e.g. an argument-range reject
 *                 (SYSTem:COMMunicate:LAN:MAC with a bad value).
 * TEST:DIRECT? -- succeeds by writing straight through
 *                 context->interface->write(), bypassing SCPI_ResultXxx() --
 *                 the shape SYST:LOG? and ~19 other registered query
 *                 callbacks use (SD:LISt? does NOT -- see the #1115
 *                 correction above and TEST:BYPASS? below), and exactly the
 *                 shape that broke a round-1 attempt at this fix (moving the
 *                 ';' write into SCPI_ResultXxx()'s own delimiter helper
 *                 silently dropped it for every one of these). This fix's
 *                 flush point (interface->write() itself) does not have
 *                 that gap.
 * TEST:TERMFAIL? -- mirrors SCPIStorageSD.c's SCPI_CheckSDCardPresent()
 *                 exactly: writes an ALREADY CRLF-terminated diagnostic
 *                 straight through interface->write(), then pushes an
 *                 error. Regression case for this PR's own round-1 Qodo
 *                 finding ("Storage failures still add blank lines") --
 *                 see line_open in types.h/error.c.
 * TEST:EMPTY?  -- #1115 findings 1/2: succeeds via SCPI_ResultCharacters()
 *                 with len == 0 (the exact shape of SYSTem:COMMunicate:
 *                 UART:READ? 0 and SYST:LOG? on an empty buffer) --
 *                 exercises writeData()'s (parser.c) real zero-length flush
 *                 path directly, no mock needed.
 * TEST:PARTIALERR? -- #1115 finding 3: mirrors SCPI_SysInfoGet()
 *                 (SCPIInterface.c) exactly -- pushes a real error
 *                 mid-callback (synchronously emitted, error.c) but keeps
 *                 going, writing real payload straight through
 *                 interface->write() afterward, then still reports
 *                 success. Exercises processCommand()'s (parser.c) real
 *                 line_open/first_output reconciliation directly.
 * TEST:BYPASS? -- #1115 finding 0: mirrors SCPIStorageSD.c's
 *                 SCPI_StorageSDListDir() exactly, AS FIXED by this PR --
 *                 an explicit zero-length flush through the real funnel,
 *                 then a payload write that lands straight in the capture
 *                 buffer bypassing TestWrite() entirely (SD:LIST?'s async
 *                 SD-task callback has no scpi_t* and cannot reach
 *                 interface->write() at all -- the same reason this
 *                 function, not TestWrite(), does the bypass here), then a
 *                 hand-reconciled line_open = TRUE. SCPIStorageSD.c and
 *                 app_freertos.c are not host-includable (FreeRTOS + the
 *                 full SD driver graph) -- see this file's header -- so
 *                 this is a faithful stand-in for the ACTUAL fix's shape,
 *                 the same way TEST:DIRECT?/TEST:TERMFAIL? stand in for
 *                 their production callbacks.
 * TEST:NOWRITE? -- #1115 round 3, finding 0/2: mirrors SCPI_SysLogGet() ->
 *                 LogMessageDump() (Util/Logger.c) on an EMPTY log buffer
 *                 exactly -- a query callback that returns SCPI_RES_OK
 *                 having made LITERALLY ZERO calls to interface->write(),
 *                 not even a zero-length one. A DIFFERENT shape from
 *                 TEST:EMPTY? above, which calls SCPI_ResultCharacters(...,
 *                 0) and so DOES reach writeData()'s zero-length branch --
 *                 the round-2 #1115 fix covers that shape but not this one.
 * TEST:LOGCLEAR -- #1115 round 3, finding 4: mirrors SCPI_SysLogClear()
 *                 (SCPIInterface.c) exactly -- a NON-query command that
 *                 writes a real, non-CRLF-terminated acknowledgement
 *                 straight through interface->write(), then reports
 *                 success.
 * TEST:ARM     -- PR #1416 audit r4: a non-query command that writes
 *                 nothing and arms a stream on THIS transport, as a
 *                 successful SYSTem:STReam:START does.
 * ------------------------------------------------------------------------- */
static scpi_result_t TestOkQuery(scpi_t * context) {
    SCPI_ResultCharacters(context, "OK", 2);
    return SCPI_RES_OK;
}

static scpi_result_t TestFailQuery(scpi_t * context) {
    (void) context;
    return SCPI_RES_ERR;
}

static scpi_result_t TestFailSet(scpi_t * context) {
    (void) context;
    return SCPI_RES_ERR;
}

static scpi_result_t TestDirectQuery(scpi_t * context) {
    context->interface->write(context, "DIRECT", 6);
    return SCPI_RES_OK;
}

#define TEST_TERMFAIL_MSG "\r\nError !! Diagnostic\r\n"

static scpi_result_t TestTerminatedFailQuery(scpi_t * context) {
    context->interface->write(context, TEST_TERMFAIL_MSG, strlen(TEST_TERMFAIL_MSG));
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return SCPI_RES_ERR;
}

static scpi_result_t TestEmptyQuery(scpi_t * context) {
    SCPI_ResultCharacters(context, "", 0);
    return SCPI_RES_OK;
}

#define TEST_PARTIALERR_PAYLOAD "PAYLOAD"

static scpi_result_t TestPartialErrQuery(scpi_t * context) {
    /* Mirrors SCPI_SysInfoGet's (SCPIInterface.c) exact shape: an optional
     * parameter parser failure pushes a real SCPI error SYNCHRONOUSLY
     * (SCPI_ErrorPush() -> SCPI_ErrorEmit(), error.c, which writes the
     * error text to the wire immediately), but the callback substitutes a
     * default and keeps going -- writing a real payload straight through
     * interface->write() afterward -- then still reports success. */
    SCPI_ErrorPush(context, SCPI_ERROR_DATA_TYPE_ERROR);
    context->interface->write(context, TEST_PARTIALERR_PAYLOAD, strlen(TEST_PARTIALERR_PAYLOAD));
    return SCPI_RES_OK;
}

#define TEST_BYPASS_PAYLOAD "\r\n__END_OF_LIST__ OK"

static scpi_result_t TestBypassQuery(scpi_t * context) {
    /* Mirrors SCPIStorageSD.c's SCPI_StorageSDListDir(), AS FIXED by this
     * PR: flush any armed separator through the real funnel BEFORE the
     * bypass write starts (SCPI_StorageSDListDir does this by calling
     * interface->write(context, "", 0) itself, strictly before arming the
     * SD task), then the payload write goes straight to the wire outside
     * interface->write() (sd_card_manager_DataReadyCB() -> sd_reply_write_
     * usb/tcp, app_freertos.c, have no scpi_t* to call it with -- here,
     * straight into gCapture instead of through TestWrite()), then a
     * hand-reconciled line_open = TRUE (none of sd_card_manager.c's
     * SD_LIST_END_OK/INCOMPLETE/FAILED markers end in SCPI_LINE_ENDING,
     * exactly like TEST_BYPASS_PAYLOAD below). */
    context->interface->write(context, "", 0);
    /* PR #1715 audit r4 (finding 2), as SCPI_StorageSDListDir: that flush
     * can be the write that cuts. The listing bypasses the latch, so it is
     * not started at all. */
    if (context->reply_cut) {
        SCPI_ReplyCutLoss(context);
        return SCPI_RES_OK;
    }
    WriteCapture * cap = (WriteCapture *) context->user_context;
    if (cap != NULL) {
        size_t n = strlen(TEST_BYPASS_PAYLOAD);
        if (cap->len + n > CAPTURE_SIZE) {
            n = CAPTURE_SIZE - cap->len;
        }
        memcpy(cap->data + cap->len, TEST_BYPASS_PAYLOAD, n);
        cap->len += n;
    }
    context->line_open = TRUE;
    context->line_multiline = TRUE; /* #1400, as SCPIStorageSD.c */
    context->unit_output = TRUE;    /* #1403, as SCPIStorageSD.c */
    context->msg_payload = TRUE;
    return SCPI_RES_OK;
}

static scpi_result_t TestNoWriteQuery(scpi_t * context) {
    (void) context;
    /* Mirrors LogMessageDump() (Util/Logger.c) on an empty log buffer:
     * interface->write() is called ONLY inside `if (hasMessage)` in its
     * pop-and-print loop, so an empty buffer makes ZERO calls -- not even
     * the zero-length one TEST:EMPTY? above makes via
     * SCPI_ResultCharacters(..., 0). A callback with truly nothing to send
     * never reaches writeData() (parser.c) at all. */
    return SCPI_RES_OK;
}

#define TEST_LOGCLEAR_MSG "Log cleared\n"

static scpi_result_t TestLogClearSet(scpi_t * context) {
    /* Mirrors SCPI_SysLogClear() (SCPIInterface.c) exactly: a non-query
     * command writing a real acknowledgement -- no SCPI_LINE_ENDING tail --
     * straight through interface->write(), then reporting success. */
    context->interface->write(context, TEST_LOGCLEAR_MSG, strlen(TEST_LOGCLEAR_MSG));
    return SCPI_RES_OK;
}

/* #1689: a setting command with a visible side effect, to show that a unit
 * after a cut reply still EXECUTES. */
static int gCountRuns;
static scpi_result_t TestCountSet(scpi_t * context) {
    (void) context;
    gCountRuns++;
    return SCPI_RES_OK;
}

static scpi_result_t TestArmSet(scpi_t * context) {
    (void) context;
    gStreamOnMe = true;
    return SCPI_RES_OK;
}

static scpi_result_t TestBypassTimeoutQuery(scpi_t * context) {
    /* Mirrors SCPIStorageSD.c's SCPI_StorageSDListDir() timeout branch, AS
     * FIXED by this PR's round-2 Qodo finding ("Early SD timeouts add a
     * blank line"): the entry flush still runs (mirrors the real code
     * unconditionally reaching it before arming), but NO bypass bytes are
     * ever written -- mirroring a timeout that fires before
     * sd_card_manager_DataReadyCB() ran even once -- and line_open is left
     * completely untouched, unlike TestBypassQuery()'s success path above.
     * A round-1 cut of the real fix forced line_open = TRUE here
     * unconditionally, fabricating "the wire is open" and making the
     * SCPI_ErrorPush() below prepend a spurious blank CRLF. */
    context->interface->write(context, "", 0);
    /* PR #1715 audit r4 (finding 2), as SCPI_StorageSDListDir: that flush
     * can be the write that cuts. The listing bypasses the latch, so it is
     * not started at all. */
    if (context->reply_cut) {
        SCPI_ReplyCutLoss(context);
        return SCPI_RES_OK;
    }
    /* #1399: the real timeout branch now reconciles through the shared
     * helper; with no byte accepted the word is 0 and it changes nothing. */
    SdReplyFraming_ReconcileTimeout(0u, &context->line_open,
                                    &context->unit_output,
                                    &context->msg_payload);
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return SCPI_RES_ERR;
}

/* #1399: a listing that delivered part of itself, then timed out. Mirrors
 * SCPI_StorageSDListDir()'s timeout branch with bytes accepted: the entry
 * flush, the bypass bytes straight into the capture (as DataReadyCB writes
 * them into the ring), the word DataReadyCB records for them
 * (SdReplyFraming_AfterAccept), then the shared reconcile and the error. */
#define TEST_STALL_MIDENTRY "DAQiFi/a.csv\r\nDAQiFi/b.c"
#define TEST_STALL_ATLINE   "DAQiFi/a.csv\r\n"

static scpi_result_t TestBypassStall(scpi_t * context, const char * bytes) {
    context->interface->write(context, "", 0);
    /* PR #1715 audit r4 (finding 2), as SCPI_StorageSDListDir: that flush
     * can be the write that cuts. The listing bypasses the latch, so it is
     * not started at all. */
    if (context->reply_cut) {
        SCPI_ReplyCutLoss(context);
        return SCPI_RES_OK;
    }
    WriteCapture * cap = (WriteCapture *) context->user_context;
    size_t n = strlen(bytes);
    if (cap != NULL) {
        if (cap->len + n > CAPTURE_SIZE) {
            n = CAPTURE_SIZE - cap->len;
        }
        memcpy(cap->data + cap->len, bytes, n);
        cap->len += n;
    }
    SdReplyFraming_ReconcileTimeout(SdReplyFraming_AfterAccept(bytes, n),
                                    &context->line_open,
                                    &context->unit_output,
                                    &context->msg_payload);
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return SCPI_RES_ERR;
}

static scpi_result_t TestBypassStallMidEntryQuery(scpi_t * context) {
    return TestBypassStall(context, TEST_STALL_MIDENTRY);
}

static scpi_result_t TestBypassStallAtLineQuery(scpi_t * context) {
    return TestBypassStall(context, TEST_STALL_ATLINE);
}

#define TEST_QUEUEONLY_REPLY "0,0,START_REFUSED,0,0\r\n"

static scpi_result_t TestQueueOnlyQuery(scpi_t * context) {
    /* Mirrors SCPI_WifiFindRateClaimed() (SCPIInterface.c) when a stop
     * refuses the sweep: the error is pushed QUEUE-ONLY -- through a copy of
     * the interface whose .error is NULL, so SCPI_ErrorEmit() (error.c)
     * reaches no transport callback and nothing is written -- and the real
     * interface is restored before the five-field reply is written through
     * interface->write() (scpi_printf, SCPIInterface.h), self-terminated. */
    scpi_interface_t * const realInterface = context->interface;
    scpi_interface_t queueOnlyInterface = *realInterface;
    queueOnlyInterface.error = NULL;
    context->interface = &queueOnlyInterface;
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    context->interface = realInterface;
    context->interface->write(context, TEST_QUEUEONLY_REPLY,
                              strlen(TEST_QUEUEONLY_REPLY));
    return SCPI_RES_OK;
}

#define TEST_SELFTERM_REPLY "LINE\r\n"

static scpi_result_t TestSelfTermQuery(scpi_t * context) {
    /* A successful query whose direct write closes its own line, as
     * scpi_printf(..."\r\n") callers do (SCPIInterface.c). */
    context->interface->write(context, TEST_SELFTERM_REPLY,
                              strlen(TEST_SELFTERM_REPLY));
    return SCPI_RES_OK;
}

/* #1413: a binary reply that ends in 0x0A, with 0x0A inside it too, written
 * as SYSTem:SYSInfoPB? writes its protobuf (SCPI_WriteBinary(), the REAL one,
 * extracted with the funnel). No NUL byte, so the capture asserts can strlen
 * it. */
#define TEST_BINARY_REPLY "\x08" "\x0a" "\x01" "\x0a"

static scpi_result_t TestBinaryQuery(scpi_t * context) {
    (void) SCPI_WriteBinary(context, TEST_BINARY_REPLY,
                            strlen(TEST_BINARY_REPLY));
    return SCPI_RES_OK;
}

/* #1452: replies that end their own last line, in the shapes the firmware's
 * direct writers use. */
#define TEST_TWOLINE_REPLY "A\r\n\r\n"     /* SYSTem:LOG:CMDHistory?'s body */
#define TEST_LFJSON_REPLY  "{\"a\":1}\n"     /* SCPILAN.c's JSON, value API */

static scpi_result_t TestTwoLineQuery(scpi_t * context) {
    context->interface->write(context, TEST_TWOLINE_REPLY,
                              strlen(TEST_TWOLINE_REPLY));
    return SCPI_RES_OK;
}

static scpi_result_t TestLfJsonQuery(scpi_t * context) {
    SCPI_ResultMnemonic(context, TEST_LFJSON_REPLY);
    return SCPI_RES_OK;
}

static scpi_result_t TestSplitCrlfQuery(scpi_t * context) {
    /* The line ending in two writes: the tracker sees only the last one. */
    context->interface->write(context, "LINE\r", 5);
    context->interface->write(context, "\n", 1);
    return SCPI_RES_OK;
}

static scpi_result_t TestLeaveSet(scpi_t * context);   /* #1689 */
static scpi_result_t TestFramingQuery(scpi_t * context);   /* #1689 */
static scpi_result_t TestTwoWritesQuery(scpi_t * context); /* #1689 */
static scpi_result_t TestCrlfLastQuery(scpi_t * context);  /* PR #1715 r4 */
static scpi_result_t TestInfoShapeQuery(scpi_t * context); /* PR #1715 r5 */
static scpi_result_t TestCrlfThenQuery(scpi_t * context);  /* PR #1715 r4 */
static const scpi_command_t gTestCommands[] = {
    {.pattern = "TEST:TWOLINE?", .callback = TestTwoLineQuery},
    {.pattern = "TEST:LFJSON?", .callback = TestLfJsonQuery},
    {.pattern = "TEST:SPLITCRLF?", .callback = TestSplitCrlfQuery},
    {.pattern = "*OK?", .callback = TestOkQuery},
    {.pattern = "TEST:FAIL?", .callback = TestFailQuery},
    {.pattern = "TEST:FAILSET", .callback = TestFailSet},
    {.pattern = "TEST:DIRECT?", .callback = TestDirectQuery},
    {.pattern = "TEST:EMPTY?", .callback = TestEmptyQuery},
    {.pattern = "TEST:PARTIALERR?", .callback = TestPartialErrQuery},
    {.pattern = "TEST:BYPASS?", .callback = TestBypassQuery},
    {.pattern = "TEST:BYPASSTIMEOUT?", .callback = TestBypassTimeoutQuery},
    {.pattern = "TEST:STALLMID?", .callback = TestBypassStallMidEntryQuery},
    {.pattern = "TEST:STALLLINE?", .callback = TestBypassStallAtLineQuery},
    {.pattern = "TEST:TERMFAIL?", .callback = TestTerminatedFailQuery},
    {.pattern = "TEST:NOWRITE?", .callback = TestNoWriteQuery},
    {.pattern = "TEST:LOGCLEAR", .callback = TestLogClearSet},
    {.pattern = "TEST:QUEUEONLY?", .callback = TestQueueOnlyQuery},
    {.pattern = "TEST:SELFTERM?", .callback = TestSelfTermQuery},
    {.pattern = "TEST:BINARY?", .callback = TestBinaryQuery},
    {.pattern = "TEST:ARM", .callback = TestArmSet},
    {.pattern = "TEST:COUNT", .callback = TestCountSet},
    {.pattern = "TEST:LEAVE", .callback = TestLeaveSet},
    {.pattern = "TEST:FRAMING?", .callback = TestFramingQuery},
    {.pattern = "TEST:TWOWRITES?", .callback = TestTwoWritesQuery},
    {.pattern = "TEST:CRLFLAST?", .callback = TestCrlfLastQuery},
    {.pattern = "TEST:INFOSHAPE?", .callback = TestInfoShapeQuery},
    {.pattern = "TEST:CRLFTHEN?", .callback = TestCrlfThenQuery},
    {.pattern = "SYSTem:ERRor[:NEXT]?", .callback = SCPI_SystemErrorNextQ},
    {.pattern = "*ESR?", .callback = SCPI_CoreEsrQ},
    {.pattern = "TEST:LOG?", .callback = SCPI_SysLogGet},   /* #1689: the shipped one */
    SCPI_CMD_LIST_END,
};

static const scpi_unit_def_t gTestUnits[] = {
    SCPI_UNITS_LIST_END,
};

/* ---- helpers -------------------------------------------------------------
 * Same shape as test_999_scpi_context_storage_isolation.c's FeedLine/
 * InitTestContext -- real commands always arrive newline-terminated in one
 * SCPI_Input() call (microrl appends ENDL before calling execute()). */
static void FeedLine(scpi_t * context, const char * line) {
    char buf[160];
    size_t n = strlen(line);
    memcpy(buf, line, n);
    buf[n] = '\n';
    SCPI_Input(context, buf, (int) (n + 1));
}

static void InitTestContext(scpi_t * context, char * inputBuffer, size_t inputBufferLen,
                             scpi_error_t * errorQueue, int16_t errorQueueLen) {
    SCPI_Init(context, gTestCommands, &gTestInterface, gTestUnits,
              "TEST", "1003", "0", "00-00",
              inputBuffer, inputBufferLen,
              errorQueue, errorQueueLen);
    context->user_context = &gCapture;
}

#define ASSERT_CAPTURE_EQ(expected) do {                                   \
    const char * _exp = (expected);                                       \
    size_t _expLen = strlen(_exp);                                        \
    ASSERT_EQ(gCapture.len, _expLen);                                      \
    ASSERT_BYTES(gCapture.data, _exp, _expLen);                            \
} while (0)

#define NEW_TEST_CONTEXT(ctxVar) \
    static char ctxVar##_inputBuffer[512]; \
    static scpi_error_t ctxVar##_errorQueue[17]; \
    scpi_t ctxVar; \
    memset(&gCapture, 0, sizeof(gCapture)); \
    gStreamOnMe = false; gGateOutstanding = 0; \
    gStallFrom = SIZE_MAX; gStallBudget = 0; \
    gTransportCalls = 0; gCountRuns = 0; \
    gDelays = 0; gOnDelayAt = 0; gOnDelay = NULL; gLogE = 0; \
    gCtxIsTcp = false; gSocket = 3; gConnGen = gIssuerGen = 7; \
    LogRing_Init(&logBuffer.ring); gResetOneShots = 0; \
    InitTestContext(&ctxVar, ctxVar##_inputBuffer, sizeof(ctxVar##_inputBuffer), \
                     ctxVar##_errorQueue, 17)

/* ---- #1003 shape 1 / #1010: is_query unit fails after a success --------- */

TEST(query_fails_after_success_terminates_cleanly) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:FAIL?");

    /* The first query's value is terminated before the error text, no
     * stray ';' introduces the error, and no extra blank line follows --
     * #1003's three acceptance bullets, this shape. */
    ASSERT_CAPTURE_EQ("OK\r\n**ERROR: -200, \"Execution error\"\r\n");

    /* #1003 acceptance: "the error queue is unaffected -- still exactly one
     * entry per reject". */
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 1);
}

/* ---- #1003 shape 2 / #1010's own reproduction: non-query unit fails ----- */

TEST(command_fails_after_success_gets_a_separator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:FAILSET");

    /* Pre-fix this glued directly onto the prior result with NO separator
     * at all (main never wrote one for a non-query unit). */
    ASSERT_CAPTURE_EQ("OK\r\n**ERROR: -200, \"Execution error\"\r\n");
}

/* ---- #1003 shape 3 / #1010's illustrated case: undefined header -------- */

TEST(undefined_header_after_success_terminates_cleanly) {
    NEW_TEST_CONTEXT(ctx);

    /* Mirrors #1010's own hardware reproduction, "*IDN?;FOO:BAR?". This
     * path bypasses processCommand() entirely (SCPI_Parse() pushes
     * SCPI_ERROR_UNDEFINED_HEADER directly), which is exactly why #1003's
     * fix lives in SCPI_ErrorEmit() rather than only in processCommand(). */
    FeedLine(&ctx, "*OK?;NOSUCH:HEADER?");

    ASSERT_CAPTURE_EQ("OK\r\n**ERROR: -113, \"Undefined header\"\r\n");
}

/* ---- round-1 Qodo finding: a direct writer that already terminates its
 * own diagnostic before raising must not get a second, spurious blank line
 * from an EARLIER, unrelated unit's still-open result. Mirrors
 * SCPIStorageSD.c's SCPI_CheckSDCardPresent() exactly. ------------------- */

TEST(terminated_direct_write_failure_after_success_has_no_blank_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:TERMFAIL?");

    /* *OK? left first_output FALSE (its own "OK" is still awaiting the
     * deferred end-of-message newline) but the wire is now properly closed
     * -- TEST:TERMFAIL? closed ITS OWN line before raising. A first-cut fix
     * keyed on !first_output would have inserted a second "\r\n" here,
     * between the diagnostic and the error line. */
    ASSERT_CAPTURE_EQ("OK;" TEST_TERMFAIL_MSG "**ERROR: -200, \"Execution error\"\r\n");
}

TEST(terminated_direct_write_failure_as_single_command_unchanged) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:TERMFAIL?");

    /* Single-command control: no earlier unit, first_output was already
     * TRUE, so this shape was never broken by the round-1 finding -- pinned
     * anyway so a future change to line_open can't quietly break it. */
    ASSERT_CAPTURE_EQ(TEST_TERMFAIL_MSG "**ERROR: -200, \"Execution error\"\r\n");
}

/* ---- #1003 acceptance: "the single-command case is unchanged" ---------- */

TEST(single_command_error_is_unchanged) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:FAIL?");

    /* Exactly one **ERROR line, no leading blank line from the new
     * termination logic (first_output is still TRUE -- nothing precedes
     * this error in the message). */
    ASSERT_CAPTURE_EQ("**ERROR: -200, \"Execution error\"\r\n");
}

/* ---- #1010 acceptance: "two successful queries keep their ';' separator
 * -- that part is correct today and must not regress" -------------------- */

TEST(two_successful_queries_keep_semicolon_mediated_path) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;*OK?");

    ASSERT_CAPTURE_EQ("OK;OK\r\n");
}

/* Same acceptance bullet, but the SECOND unit writes through the
 * direct-write path (interface->write() straight from the callback) instead
 * of SCPI_ResultXxx() -- the shape a naive "move the ';' write into
 * SCPI_ResultXxx()'s delimiter helper" fix regresses (found by Qodo against
 * PR #1096's round-1 cut: "*IDN?;SYST:LOG? ran together with no
 * separator"). This fix's flush point is interface->write() itself, which
 * both paths funnel through, so there is nothing direct-write-specific to
 * regress. */
TEST(two_successful_queries_keep_semicolon_direct_write_path) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:DIRECT?");

    ASSERT_CAPTURE_EQ("OK;DIRECT\r\n");
}

/* ---- a third unit after a failure is not further corrupted ------------- */

TEST(success_after_a_failure_starts_clean) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:FAIL?;*OK?");

    ASSERT_CAPTURE_EQ("OK\r\n**ERROR: -200, \"Execution error\"\r\nOK\r\n");
}

/* ---- SCPI_Init()'s first_output = TRUE fix: an error before the very
 * first parse must not get a spurious leading blank line ----------------- */

TEST(error_before_any_parse_has_no_leading_blank_line) {
    NEW_TEST_CONTEXT(ctx);

    /* No FeedLine() at all -- push directly, the way a boot-time or
     * pre-parse diagnostic would. Without SCPI_Init()'s explicit
     * first_output = TRUE (it is FALSE straight out of the zeroing memset),
     * SCPI_ErrorEmit() would misread that as "an earlier unit's result is
     * still unterminated" and prefix this first-ever error with "\r\n". */
    SCPI_ErrorPush(&ctx, SCPI_ERROR_EXECUTION_ERROR);

    ASSERT_CAPTURE_EQ("**ERROR: -200, \"Execution error\"\r\n");
}

/* ---- writeNewLine()'s first_output re-arm: an error between two SEPARATE
 * top-level parses must not inherit the previous parse's stale FALSE ----- */

TEST(error_between_two_parses_has_no_leading_blank_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    memset(&gCapture, 0, sizeof(gCapture));

    /* This mirrors SCPI_Input()'s own input-buffer-overrun push, which can
     * fire between parses rather than during one. Without writeNewLine()'s
     * re-arm, first_output stays FALSE forever after the parse above (that
     * function writes the line ending but never used to reset the flag),
     * and this unrelated, later error would wrongly inherit it. */
    SCPI_ErrorPush(&ctx, SCPI_ERROR_EXECUTION_ERROR);

    ASSERT_CAPTURE_EQ("**ERROR: -200, \"Execution error\"\r\n");
}

/* ==========================================================================
 * #1115 round-1 audit findings (PR #1115, https://github.com/daqifi/
 * daqifi-nyquist-firmware/pull/1115 comment 5702308898): the choke-point
 * design above is sound only if EVERY write path funnels through it, and
 * the audit found real gaps. See this fire's own report for the full
 * enumeration of write paths; these four tests pin the fix for each
 * CONFIRMED finding, and were run against the pre-fix head (dd732511a,
 * this PR's round-1 commit) to confirm each one FAILS there before the
 * fix (reported in the PR body, not carried here -- same convention the
 * #1003/#1010 tests above document in this file's own header).
 * ========================================================================== */

/* ---- finding 0: SD:LIST? bypasses the funnel entirely -------------------
 * (TEST:BYPASS? stands in for SCPI_StorageSDListDir(); see its own comment
 * above for exactly what it mirrors and why it can't be the real function
 * on a host build.) -------------------------------------------------------- */

TEST(bypass_writer_gets_its_leading_separator_and_closes_the_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:BYPASS?");

    /* Pre-fix (no entry flush, no line_open reconciliation): the SD task's
     * bypass write never sees the armed ';', so it lands AFTER the listing
     * instead of before it, and the wire ends "...OK" with no closing CRLF
     * -- "OK\r\n__END_OF_LIST__ OK;\r\n" (matches the audit's own
     * reproduction of the real SD:LIST? corruption byte-for-byte, with
     * "OK" standing in for *OPC?'s "1"). */
    ASSERT_CAPTURE_EQ("OK;" TEST_BYPASS_PAYLOAD "\r\n");
}

TEST(bypass_writer_as_only_unit_is_unaffected) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:BYPASS?");

    /* No predecessor -- the entry flush is a genuine no-op (pending_delimiter
     * was never armed). Pinned so a future change can't quietly make the
     * single-command case grow a stray leading ';'. */
    ASSERT_CAPTURE_EQ(TEST_BYPASS_PAYLOAD "\r\n");
}

/* ---- #1400: a ';' after SD:LISt? starts a line of its own ---------------
 * The listing leaves its LAST line (the end marker) open, so the next unit's
 * separator used to land on it: "__END_OF_LIST__ OK;1" (bench, *OPC? for
 * the "1"), which a client matching the marker as a whole line misses. The
 * separator now starts a new line ("\r\n;"), the shape every
 * self-terminating multi-line writer (SYST:INFo?, SYST:LOG?, ...) already
 * gives. A lone listing and single-line results are unchanged. */

TEST(bypass_writer_then_query_puts_the_separator_on_a_new_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:BYPASS?;*OK?");

    /* Pre-fix: TEST_BYPASS_PAYLOAD ";OK\r\n". */
    ASSERT_CAPTURE_EQ(TEST_BYPASS_PAYLOAD "\r\n;OK\r\n");
}

TEST(bypass_writer_between_queries_as_reported) {
    NEW_TEST_CONTEXT(ctx);

    /* The issue's own shape: *OPC?;SD:LISt?;*OPC?. The separator AHEAD of
     * the listing follows a single-line result and stays a bare ';'. */
    FeedLine(&ctx, "*OK?;TEST:BYPASS?;*OK?");

    ASSERT_CAPTURE_EQ("OK;" TEST_BYPASS_PAYLOAD "\r\n;OK\r\n");
}

TEST(bypass_writer_rule_applies_to_one_separator_only) {
    NEW_TEST_CONTEXT(ctx);

    /* The result after the listing is single-line, so the separator after
     * IT is a bare ';' again. */
    FeedLine(&ctx, "TEST:BYPASS?;*OK?;*OK?");

    ASSERT_CAPTURE_EQ(TEST_BYPASS_PAYLOAD "\r\n;OK;OK\r\n");
}

TEST(bypass_writer_then_direct_writer_puts_the_separator_on_a_new_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:BYPASS?;:TEST:DIRECT?");

    ASSERT_CAPTURE_EQ(TEST_BYPASS_PAYLOAD "\r\n;DIRECT\r\n");
}

TEST(bypass_writer_twice_puts_the_separator_on_a_new_line) {
    NEW_TEST_CONTEXT(ctx);

    /* The second listing's own entry flush writes the separator. */
    FeedLine(&ctx, "TEST:BYPASS?;:TEST:BYPASS?");

    ASSERT_CAPTURE_EQ(TEST_BYPASS_PAYLOAD "\r\n;" TEST_BYPASS_PAYLOAD "\r\n");
}

TEST(bypass_writer_then_no_write_query_keeps_both_fields) {
    NEW_TEST_CONTEXT(ctx);

    /* The no-write unit's separator is flushed late, by the next unit
     * (flushStaleDelimiter(), parser.c); it still starts the new line, and
     * the separator after the empty field is a bare ';'. */
    FeedLine(&ctx, "TEST:BYPASS?;:TEST:NOWRITE?;*OK?");

    ASSERT_CAPTURE_EQ(TEST_BYPASS_PAYLOAD "\r\n;;OK\r\n");
}

TEST(bypass_writer_then_failing_query_is_unchanged) {
    NEW_TEST_CONTEXT(ctx);

    /* A failing unit's separator is discarded and the error closes the
     * listing's line itself: exactly today's bytes. */
    FeedLine(&ctx, "TEST:BYPASS?;:TEST:FAIL?");

    ASSERT_CAPTURE_EQ(TEST_BYPASS_PAYLOAD
                      "\r\n**ERROR: -200, \"Execution error\"\r\n");
}

TEST(single_line_results_keep_the_bare_separator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:DIRECT?;*OK?");

    ASSERT_CAPTURE_EQ("DIRECT;OK\r\n");
}

TEST(self_terminated_writer_then_query_is_unchanged) {
    NEW_TEST_CONTEXT(ctx);

    /* SYST:INFo?, SYST:LOG?, SYST:LOG:LEVel?, SYST:LOG:CMDHistory? and
     * SD:INFO? close their own last line; the ';' already starts a new line
     * (bench, 2026-12-11) and must not gain a second line ending. */
    FeedLine(&ctx, "TEST:SELFTERM?;*OK?");

    ASSERT_CAPTURE_EQ(TEST_SELFTERM_REPLY ";OK\r\n");
}

TEST(bypass_writer_flag_does_not_leak_into_the_next_message) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:BYPASS?");
    memset(&gCapture, 0, sizeof(gCapture));
    FeedLine(&ctx, "*OK?;*OK?");

    ASSERT_CAPTURE_EQ("OK;OK\r\n");
}

/* ---- round-2 Qodo finding ("Early SD timeouts add a blank line"): a
 * timeout with ZERO bytes delivered must not fabricate an open line ------- */

TEST(bypass_timeout_with_no_bytes_delivered_has_no_blank_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:BYPASSTIMEOUT?");

    /* No predecessor, no bypass bytes ever written -- line_open stays at its
     * untouched default (FALSE), so SCPI_ErrorEmit() (error.c) correctly
     * skips the closing-CRLF branch. A round-1 cut that forced
     * line_open = TRUE unconditionally in the real timeout branch would have
     * produced a leading "\r\n" here. */
    ASSERT_CAPTURE_EQ("**ERROR: -200, \"Execution error\"\r\n");
}

TEST(bypass_timeout_after_a_success_carries_the_disclosed_stray_separator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:BYPASSTIMEOUT?");

    /* A predecessor DID leave an open line ("OK", unterminated), arming a
     * pending_delimiter for this unit. The entry flush (which must run
     * BEFORE arming the SD task, not after -- see SCPIStorageSD.c's own
     * #1115 comment on why: on the TCP transport the SD task, priority 5,
     * outranks WifiTask, priority 2, and really can preempt between any two
     * statements once the SD task's mode is set, so there is no later safe
     * point to defer to) has ALREADY consumed that ';' by the time the
     * timeout is discovered and the error is pushed -- so it lands right
     * before the closing CRLF instead of vanishing. This is the disclosed
     * residual from finding 6 ("Arm failures leave a stray separator"),
     * generalised: ANY failure reachable after the unconditional entry
     * flush (not just SD_ArmOrRefuse() being refused) carries it. Declined
     * with rationale on the PR rather than fixed -- see this fire's report.
     * Pinned here so it is a known, asserted state rather than an
     * unexamined one. */
    ASSERT_CAPTURE_EQ("OK;\r\n**ERROR: -200, \"Execution error\"\r\n");
}

/* ---- #1399: a timeout AFTER part of the listing reached the wire ------- */

TEST(bypass_timeout_mid_entry_starts_the_error_on_its_own_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:STALLMID?");

    /* The listing stalled inside an entry. Before #1399 line_open was left
     * FALSE here and the error was glued on: "...DAQiFi/b.c**ERROR: ...". */
    ASSERT_CAPTURE_EQ(TEST_STALL_MIDENTRY "\r\n**ERROR: -200, \"Execution error\"\r\n");
}

TEST(bypass_timeout_at_a_line_end_adds_no_blank_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:STALLLINE?");

    /* The last accepted byte was LF: the line is closed, so no lead. */
    ASSERT_CAPTURE_EQ(TEST_STALL_ATLINE "**ERROR: -200, \"Execution error\"\r\n");
}

TEST(bypass_timeout_mid_entry_after_a_predecessor) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:STALLMID?");

    /* The ';' the predecessor armed goes out at the entry flush, ahead of the
     * listing; the error then starts its own line after the partial entry. */
    ASSERT_CAPTURE_EQ("OK;" TEST_STALL_MIDENTRY "\r\n**ERROR: -200, \"Execution error\"\r\n");
}

/* #1399 audit r1: the word the SD task publishes after one write attempt.
 * BUSY is cleared by that store whatever was accepted; accepted bytes replace
 * the line state; a refused attempt keeps the state from before it. The
 * audit's case: a closed line, then the end marker accepted -- the published
 * word must say OPEN, or the error glues onto "__END_OF_LIST__ OK". */
TEST(bypass_publish_after_an_attempt) {
    const uint32_t D = SD_REPLY_FRAMING_DELIVERED, O = SD_REPLY_FRAMING_LINE_OPEN,
                   B = SD_REPLY_FRAMING_BUSY;
    const char *marker = TEST_BYPASS_PAYLOAD;
    ASSERT_EQ(SdReplyFraming_AfterAttempt(D | B, marker, strlen(marker)), D | O);
    ASSERT_EQ(SdReplyFraming_AfterAttempt(D | O | B, TEST_STALL_ATLINE,
                                          strlen(TEST_STALL_ATLINE)), D);
    ASSERT_EQ(SdReplyFraming_AfterAttempt(D | O | B, marker, 0u), D | O);
    ASSERT_EQ(SdReplyFraming_AfterAttempt(D | B, marker, 0u), D);
    ASSERT_EQ(SdReplyFraming_AfterAttempt(B, marker, 0u), 0u);
    /* The listing's generation survives every attempt. */
    const uint32_t G = 5u << SD_REPLY_FRAMING_GEN_SHIFT;
    ASSERT_EQ(SdReplyFraming_AfterAttempt(G | D | B, marker, strlen(marker)), G | D | O);
    ASSERT_EQ(SdReplyFraming_AfterAttempt(G | D | O | B, marker, 0u), G | D | O);
}

/* #1399 audit r2: the reader picks its own listing's word by generation. The
 * audit's case: the reader slept out BUSY, the listing ended open, and a
 * second listing reset the word -- the answer must come from `prev`. */
TEST(bypass_reader_selects_by_generation) {
    const uint32_t D = SD_REPLY_FRAMING_DELIVERED, O = SD_REPLY_FRAMING_LINE_OPEN,
                   B = SD_REPLY_FRAMING_BUSY, S = SD_REPLY_FRAMING_GEN_SHIFT;
    uint32_t f = 0xEEu;
    /* own word, settled */
    ASSERT_TRUE(SdReplyFraming_Settled((7u << S) | D | O, 0u, 7u, &f));
    ASSERT_EQ(f, D | O);
    /* own word, attempt in flight: not settled, *flags untouched */
    f = 0xEEu;
    ASSERT_TRUE(!SdReplyFraming_Settled((7u << S) | D | B, 0u, 7u, &f));
    ASSERT_EQ(f, 0xEEu);
    /* reset by a newer listing: the replaced word answers */
    ASSERT_TRUE(SdReplyFraming_Settled(8u << S, (7u << S) | D | O, 7u, &f));
    ASSERT_EQ(f, D | O);
    ASSERT_TRUE(SdReplyFraming_Settled(8u << S, (7u << S) | D, 7u, &f));
    ASSERT_EQ(f, D);
    /* two newer listings: nothing known, frame as nothing delivered */
    ASSERT_TRUE(SdReplyFraming_Settled(9u << S, (8u << S) | D | O, 7u, &f));
    ASSERT_EQ(f, 0u);
    /* the newer listing's own BUSY does not hold up an older reader */
    ASSERT_TRUE(SdReplyFraming_Settled((8u << S) | B, (7u << S) | D, 7u, &f));
    ASSERT_EQ(f, D);
    /* generations advance and wrap without reaching the flag bits */
    ASSERT_EQ(SdReplyFraming_NextGen(7u << S), 8u);
    ASSERT_EQ(SdReplyFraming_NextGen(0xFFFFFF00u | D | O), 0u);
}

/* #1399 audit r3: a closed generation stops its own listing's writer and no
 * other. The zero-initialised closed word closes nothing, not even gen 0. */
TEST(bypass_close_is_per_generation) {
    const uint32_t D = SD_REPLY_FRAMING_DELIVERED, O = SD_REPLY_FRAMING_LINE_OPEN,
                   B = SD_REPLY_FRAMING_BUSY, S = SD_REPLY_FRAMING_GEN_SHIFT;
    const uint32_t closed7 = SdReplyFraming_ClosedWord(7u);
    ASSERT_TRUE(SdReplyFraming_IsClosed(closed7, (7u << S) | B));
    ASSERT_TRUE(SdReplyFraming_IsClosed(closed7, (7u << S) | D | O | B));
    ASSERT_TRUE(!SdReplyFraming_IsClosed(closed7, (8u << S) | B));
    ASSERT_TRUE(!SdReplyFraming_IsClosed(closed7, (6u << S) | B));
    ASSERT_TRUE(!SdReplyFraming_IsClosed(0u, 0u | B));
    ASSERT_TRUE(SdReplyFraming_IsClosed(SdReplyFraming_ClosedWord(0u), 0u | B));
}

/* #1399 audit r4: past the wait, an attempt still in flight has an unknown
 * outcome; the answer is "delivered, open" -- the error then starts its own
 * line whatever was accepted -- never the stale published flags. */
TEST(bypass_unsettled_attempt_answers_open) {
    const uint32_t D = SD_REPLY_FRAMING_DELIVERED, O = SD_REPLY_FRAMING_LINE_OPEN,
                   B = SD_REPLY_FRAMING_BUSY, S = SD_REPLY_FRAMING_GEN_SHIFT;
    /* the audit's case: last published closed, attempt in flight */
    ASSERT_EQ(SdReplyFraming_Unsettled((7u << S) | D | B, 0u, 7u), D | O);
    ASSERT_EQ(SdReplyFraming_Unsettled((7u << S) | B, 0u, 7u), D | O);
    /* settled: the real flags, including "nothing delivered" and "closed" */
    ASSERT_EQ(SdReplyFraming_Unsettled((7u << S) | D, 0u, 7u), D);
    ASSERT_EQ(SdReplyFraming_Unsettled(7u << S, 0u, 7u), 0u);
    /* reset by a newer listing whose own attempt is in flight: still ours */
    ASSERT_EQ(SdReplyFraming_Unsettled((8u << S) | B, (7u << S) | D, 7u), D);
}

/* ---- findings 1 and 2: an empty successful query loses its own
 * compound-response field (same root cause, two different real callbacks --
 * SYSTem:COMMunicate:UART:READ? 0 and SYST:LOG? on an empty buffer; TEST:
 * EMPTY? exercises the one shared fix, writeData()'s real zero-length flush
 * path, directly -- no mock needed for this one). ------------------------- */

TEST(empty_successful_query_keeps_its_own_separator_slot) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:EMPTY?;*OK?");

    /* Pre-fix: writeData() returned before ever calling interface->write()
     * for the len==0 result, so TEST:EMPTY?'s own armed pending_delimiter
     * was never flushed -- it stayed armed and was silently ASSIGNED over
     * (not merged with) the third unit's own freshly computed value
     * (parser.c:~152, both units happen to compute TRUE here, so the
     * overwrite is invisible in the boolean but the flush that should have
     * fired for unit 2 never did) -- "OK;OK\r\n" (one semicolon, the empty
     * middle field silently dropped) instead of "OK;;OK\r\n" (two
     * semicolons -- one per boundary between three units). */
    ASSERT_CAPTURE_EQ("OK;;OK\r\n");
}

TEST(empty_successful_query_as_last_unit_still_gets_leading_separator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:EMPTY?");

    /* Same root cause, no third unit to expose the dropped field via a
     * missing ';' -- pinned anyway so the entry-flush-only half of the fix
     * (TEST:EMPTY? as the LAST unit, no unit afterward to "inherit" a
     * correct-by-coincidence value) can't silently regress. */
    ASSERT_CAPTURE_EQ("OK;\r\n");
}

/* ---- finding 3: output after an error loses its terminator and the next
 * unit's separator (TEST:PARTIALERR? mirrors SCPI_SysInfoGet() exactly --
 * see its own comment above). ---------------------------------------------- */

TEST(payload_after_partial_error_keeps_next_units_separator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:PARTIALERR?;*OK?");

    /* Pre-fix: SCPI_ErrorEmit() (error.c) forced first_output = TRUE the
     * moment the -104 was pushed, and processCommand() (parser.c) skipped
     * the branch that would have cleared it because cmd_error was set --
     * even though the callback went on to write real payload afterward.
     * The third unit's own pending_delimiter arm then read the wrongly-TRUE
     * first_output and came up FALSE, fusing "OK" straight onto "PAYLOAD"
     * with no separator: "...PAYLOADOK\r\n" instead of "...PAYLOAD;OK\r\n". */
    ASSERT_CAPTURE_EQ("OK\r\n**ERROR: -104, \"Data type error\"\r\nPAYLOAD;OK\r\n");
}

TEST(payload_after_partial_error_still_gets_final_terminator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:PARTIALERR?");

    /* Same finding, the other symptom: with no unit after it to expose the
     * missing separator, the wrongly-TRUE first_output instead made the
     * deferred end-of-message writeNewLine() (parser.c) skip the payload's
     * own closing CRLF entirely -- pre-fix the wire ended bare
     * "...PAYLOAD", unterminated, ready to run into whatever the next
     * command's response put on the wire next. */
    ASSERT_CAPTURE_EQ("OK\r\n**ERROR: -104, \"Data type error\"\r\nPAYLOAD\r\n");
}

/* ==========================================================================
 * #1115 round-2 audit findings (PR #1115, arbiter verdict comment 5703331367,
 * /mnt/c/daqifi/wt/nq-c/.claude/audit-1115-r2.json): all three surviving
 * defects live in code round 1/2 themselves wrote or failed to cover. Fixed
 * at the ONE place every unit crosses (processCommand()'s top-of-function
 * arm, and its line_open reconciliation) plus the ONE funnel both
 * transports share (SCPI_TrackLineOpen()'s mirror, TestWrite() above) --
 * not three more per-callback special cases. Run against the pre-round-3
 * head (a6fb2436a) to confirm each of the three new cases below FAILS there
 * before the fix (reported in this fire's own report, same convention the
 * sections above document in this file's own header).
 * ========================================================================== */

/* ---- finding 0/2: a query that makes literally ZERO write calls (not even
 * a zero-length one) still loses its own compound-response field. Different
 * shape from TEST:EMPTY? above (which DOES reach writeData()'s zero-length
 * branch, the round-2 fix's actual coverage) -- TEST:NOWRITE? mirrors
 * LogMessageDump() on an empty log buffer, which never calls
 * interface->write() at all. ------------------------------------------------ */

TEST(query_with_no_writes_at_all_keeps_its_own_separator_slot) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:NOWRITE?;*OK?");

    /* Pre-round-3: TEST:NOWRITE? never reaches writeData() (parser.c) at
     * all, so its own armed pending_delimiter sits unconsumed until the
     * THIRD unit's own top-of-processCommand assignment silently overwrites
     * -- not merges with -- it, and only ONE ';' ever reaches the wire:
     * "OK;OK\r\n" (the empty middle field's own separator dropped) instead
     * of "OK;;OK\r\n". Exactly SYST:LOG?'s real bug: *OPC?;SYST:LOG?;*OPC?
     * on an empty log returns "1;1\r\n" instead of "1;;1\r\n". */
    ASSERT_CAPTURE_EQ("OK;;OK\r\n");
}

TEST(query_with_no_writes_at_all_as_last_unit_still_gets_leading_separator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:NOWRITE?");

    /* No third unit to expose the dropped field via a missing ';' -- the
     * deferred end-of-message writeNewLine() (parser.c) still writes real
     * bytes (SCPI_LINE_ENDING) through the same funnel, which flushes the
     * stale pending_delimiter on its own; pinned so the top-of-function
     * half of the round-3 fix can't silently regress this shape. */
    ASSERT_CAPTURE_EQ("OK;\r\n");
}

/* ---- finding 1/3: a bare ';' flushed with no payload following it is not
 * tracked as open output, so a subsequent error skips its own leading CRLF
 * and glues onto the separator. General form of the #1003/#1010 invariant,
 * reachable through TEST:EMPTY? (SYSTem:COMMunicate:UART:READ? 0's real
 * shape) -- NOT the narrower, already-declined SD:LISt? arm/timeout case
 * (TEST:BYPASSTIMEOUT? above), which this does not reopen. --------------- */

TEST(separator_only_flush_is_tracked_as_open_line) {
    NEW_TEST_CONTEXT(ctx);

    /* Leading ':' on units 2/3 forces an ABSOLUTE header (utils.c's
     * composeCompoundCommand(): "Common command or command root -- nothing
     * to do") -- without it, "TEST:EMPTY?;TEST:EMPTY?" composes the second
     * unit as RELATIVE under the first's own path ("TEST:TEST:EMPTY?", an
     * undefined header), since neither unit here is a leading-'*' common
     * command. TEST:EMPTY? leads (not *OK?) so line_open is genuinely FALSE
     * going into the flush-only write below -- *OK? would leave line_open
     * TRUE from its own "OK", which would make the buggy and fixed
     * behaviors produce the SAME bytes and this test would not discriminate. */
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:EMPTY?;:NOSUCH:HEADER?");

    /* Unit 1 (first unit, pending_delimiter FALSE): SCPI_ResultCharacters(
     * ctx, "", 0) never reaches interface->write() at all (writeData()'s
     * len==0 branch requires pending_delimiter TRUE) -- zero bytes, wire
     * state unchanged. Unit 2: pending_delimiter TRUE (armed behind unit
     * 1's success) -> the flush-only write ';' -- with the round-3 fix,
     * TRACKED as opening the line; without it, line_open is left FALSE
     * (the pre-fix "len == 0 is always a no-op" rule). Unit 3: undefined
     * header -> SCPI_ErrorEmit() (error.c) reads line_open to decide
     * whether to prepend a closing CRLF before the error text.
     * Pre-fix: ";**ERROR: -113, \"Undefined header\"\r\n" (glued).
     * Fixed:   ";\r\n**ERROR: -113, \"Undefined header\"\r\n". */
    ASSERT_CAPTURE_EQ(";\r\n**ERROR: -113, \"Undefined header\"\r\n");
}

/* ---- finding 4: the round-2 first_output/line_open reconciliation
 * (processCommand(), parser.c) was not gated on is_query, so a successful
 * NON-query unit that writes real, non-CRLF-terminated payload direct to
 * interface->write() wrongly armed the NEXT query's separator. ----------- */

TEST(nonquery_direct_write_does_not_arm_next_querys_separator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:LOGCLEAR;*OK?");

    /* Pre-round-3: line_open TRUE after TEST:LOGCLEAR's own unterminated
     * write (no CRLF tail) made the UNGATED reconciliation force
     * first_output = FALSE even though is_query is FALSE for this unit --
     * so *OK?'s own arm read "a query result is open" and added a spurious
     * separator: "Log cleared\n;OK\r\n" instead of "Log cleared\nOK\r\n".
     * Exactly SYST:LOG:CLEar;*OPC?'s real bug ("Log cleared\n;1\r\n"
     * instead of "Log cleared\n1\r\n"). */
    ASSERT_CAPTURE_EQ(TEST_LOGCLEAR_MSG "OK\r\n");
}

TEST(nonquery_direct_write_alone_gets_no_spurious_blank_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:LOGCLEAR");

    /* Second symptom of the same finding: pre-round-3, the ungated
     * reconciliation wrongly cleared first_output for this single non-query
     * unit, so the deferred end-of-message writeNewLine() (parser.c) saw
     * !first_output == TRUE and appended an extra, spurious blank
     * "\r\n" after the already-\n-terminated message: "Log cleared\n\r\n"
     * instead of just "Log cleared\n". */
    ASSERT_CAPTURE_EQ(TEST_LOGCLEAR_MSG);
}

/* ---- round 9: r3 D1 -- a parser-level reject bypasses processCommand(),
 * so a no-write query's armed separator is discarded, not flushed --------
 * SCPI_Parse() pushes SCPI_ERROR_UNDEFINED_HEADER (and, for a header the
 * lexer cannot tokenize, SCPI_ERROR_INVALID_CHARACTER) directly, never
 * entering processCommand() and so never reaching its flush-before-clobber.
 * SCPI_ErrorEmit() (error.c) then clears pending_delimiter for itself, and
 * the empty middle field's ';' is gone. Hardware shape: SYST:LOG:CLEar, then
 * *OPC?;SYST:LOG?;:NOSUCH:HEADER? answered "1\r\n**ERROR: -113..." instead
 * of "1;\r\n**ERROR: -113...". ------------------------------------------ */

TEST(undefined_header_after_no_write_query_keeps_its_separator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:NOWRITE?;:NOSUCH:HEADER?");

    /* Pre-fix: "OK\r\n**ERROR: -113, ..." -- TEST:NOWRITE?'s field lost. */
    ASSERT_CAPTURE_EQ("OK;\r\n**ERROR: -113, \"Undefined header\"\r\n");
}

TEST(invalid_header_after_no_write_query_keeps_its_separator) {
    NEW_TEST_CONTEXT(ctx);

    /* The OTHER parser-level reject, same bypass: a header the lexer cannot
     * tokenize (programHeader.type == SCPI_TOKEN_INVALID). The lexer then
     * reports what follows the bad character as an undefined header -- a
     * second error, unchanged by this PR (the same input on a pristine
     * parser emits both); what is pinned here is the ';' ahead of them.
     * Pre-fix: "OK\r\n**ERROR: -101, ..." -- TEST:NOWRITE?'s field lost. */
    FeedLine(&ctx, "*OK?;TEST:NOWRITE?;:TE%ST?");

    ASSERT_CAPTURE_EQ("OK;\r\n**ERROR: -101, \"Invalid character\"\r\n"
                      "**ERROR: -113, \"Undefined header\"\r\n");
}

TEST(undefined_header_with_nothing_armed_is_unchanged) {
    NEW_TEST_CONTEXT(ctx);

    /* The flush must be a no-op when nothing is armed: the same reject
     * behind a query that DID write gets no extra ';'. */
    FeedLine(&ctx, "*OK?;:NOSUCH:HEADER?");

    ASSERT_CAPTURE_EQ("OK\r\n**ERROR: -113, \"Undefined header\"\r\n");
}

/* ---- round 9: r3 item 6 -- SCPI_TrackLineOpen() recognised only
 * SCPI_LINE_ENDING (CRLF), so SCPI_SysLogClear()'s LF-terminated
 * "Log cleared\n" was taken as leaving the line OPEN, and a following
 * error's SCPI_ErrorEmit() prepended a spurious blank line -- a regression
 * against main, which inserted nothing there. ---------------------------- */

TEST(lf_terminated_write_closes_the_line_before_an_error) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:LOGCLEAR;:NOSUCH:HEADER?");

    /* Pre-fix: "Log cleared\n\r\n**ERROR: -113, ..." (a blank line). */
    ASSERT_CAPTURE_EQ(TEST_LOGCLEAR_MSG
                      "**ERROR: -113, \"Undefined header\"\r\n");
}

/* ---- round 10 (r9 audit, both legs): a QUEUE-ONLY error must not touch
 * framing. SCPI_ErrorEmit() discarded the pending separator and closed the
 * line unconditionally, though with no ->error callback nothing reaches the
 * wire -- so the WiFi finder's stop-refused reply, written AFTER its
 * queue-only push, lost its ';' and merged into the previous field:
 * *OPC?;SYST:STR:WIFI:FIND? answered "10,0,START_REFUSED,0,0". ----------- */

TEST(queue_only_error_keeps_the_units_separator) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "*OK?;TEST:QUEUEONLY?");

    /* Pre-fix: "OK0,0,START_REFUSED,0,0\r\n" -- two fields merged. #1452:
     * the reply closed its own line, so libscpi's end-of-message terminator
     * no longer follows it with an empty line (it did until #1452, as main
     * did then; first_output is FALSE behind *OK?). */
    ASSERT_CAPTURE_EQ("OK;" TEST_QUEUEONLY_REPLY);
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 1);
}

TEST(queue_only_error_as_only_unit_is_unchanged) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:QUEUEONLY?");

    /* Identical before and after the fix, and to main: the error is queued,
     * nothing of it is written, and cmd_error keeps first_output TRUE. */
    ASSERT_CAPTURE_EQ(TEST_QUEUEONLY_REPLY);
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 1);
}

/* ---- round 10 (r9 audit, blind leg): a successful query that writes
 * NOTHING still owns a response line -- a lone TEST:EMPTY? or
 * TEST:NOWRITE? answers "\r\n" -- but line_open only saw bytes, so an
 * error in the next unit got no closing CRLF, and SCPI_ErrorEmit()'s
 * first_output = TRUE then suppressed the end-of-message one: the empty
 * line vanished. Hardware shape: SYST:COMM:UART:READ? 0;:NOSUCH:HEADER?
 * answered ONE line where main answered two. --------------------------- */

TEST(empty_query_then_undefined_header_keeps_its_empty_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:EMPTY?;:NOSUCH:HEADER?");

    /* Pre-fix: "**ERROR: -113, ..." alone. */
    ASSERT_CAPTURE_EQ("\r\n**ERROR: -113, \"Undefined header\"\r\n");
}

TEST(no_write_query_then_undefined_header_keeps_its_empty_line) {
    NEW_TEST_CONTEXT(ctx);

    FeedLine(&ctx, "TEST:NOWRITE?;:NOSUCH:HEADER?");

    ASSERT_CAPTURE_EQ("\r\n**ERROR: -113, \"Undefined header\"\r\n");
}

TEST(empty_query_then_failing_query_keeps_its_empty_line) {
    NEW_TEST_CONTEXT(ctx);

    /* The processCommand() path rather than the parser-level reject: the
     * second unit is dispatched, fails, and processCommand() pushes -200. */
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:FAIL?");

    ASSERT_CAPTURE_EQ("\r\n**ERROR: -200, \"Execution error\"\r\n");
}

TEST(failing_query_alone_still_gets_no_leading_line) {
    NEW_TEST_CONTEXT(ctx);

    /* The guard for the fix above: a query that FAILS owns no response
     * line, so its own error must not be led by a CRLF. */
    FeedLine(&ctx, "TEST:FAIL?");

    ASSERT_CAPTURE_EQ("**ERROR: -200, \"Execution error\"\r\n");
}

TEST(self_terminated_query_then_error_gets_no_blank_line) {
    NEW_TEST_CONTEXT(ctx);

    /* The other side of the empty-line rule: a query that WROTE and closed
     * its own line (unit_output TRUE, line_open FALSE) is not reopened, so
     * the error follows with no blank line between. */
    FeedLine(&ctx, "TEST:SELFTERM?;:NOSUCH:HEADER?");

    ASSERT_CAPTURE_EQ(TEST_SELFTERM_REPLY
                      "**ERROR: -113, \"Undefined header\"\r\n");
}

TEST(empty_line_rule_is_per_unit_not_per_session) {
    NEW_TEST_CONTEXT(ctx);

    /* unit_output must be cleared for EVERY unit: an earlier message's write
     * must not make a later empty query look as if it had written and
     * closed its own line. */
    FeedLine(&ctx, "TEST:SELFTERM?");
    memset(&gCapture, 0, sizeof(gCapture));
    FeedLine(&ctx, "TEST:NOWRITE?;:NOSUCH:HEADER?");

    ASSERT_CAPTURE_EQ("\r\n**ERROR: -113, \"Undefined header\"\r\n");
}

/* ---- #1403: framing while a stream runs on this transport -------------- */

#define PARAM_NOT_ALLOWED_LINE "**ERROR: -108, \"Parameter not allowed\"\r\n"
#define UNDEFINED_LINE "**ERROR: -113, \"Undefined header\"\r\n"

TEST(midstream_empty_query_adds_nothing_to_the_stream) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    /* Producer 1: the empty reply's terminator was the stray "\r\n" a frame
     * reader took for a length. */
    FeedLine(&ctx, "TEST:EMPTY?");
    ASSERT_CAPTURE_EQ("");
}

TEST(midstream_no_write_query_adds_nothing_to_the_stream) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:NOWRITE?");
    ASSERT_CAPTURE_EQ("");
}

TEST(midstream_empty_query_then_undefined_header_adds_nothing) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    /* Producer 2 (#1115 F1): the unechoed error's lead, written alone. The
     * error is still queued. */
    FeedLine(&ctx, "TEST:EMPTY?;:NOSUCH:HEADER?");
    ASSERT_CAPTURE_EQ("");
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 1);
}

TEST(midstream_payload_reply_is_unchanged) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
}

TEST(midstream_payload_then_error_keeps_the_lead_that_closes_it) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "*OK?;:NOSUCH:HEADER?");
    ASSERT_CAPTURE_EQ("OK\r\n");
}

TEST(midstream_empty_then_payload_matches_idle) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:EMPTY?;*OK?");
    ASSERT_CAPTURE_EQ(";OK\r\n");
    memset(&gCapture, 0, sizeof(gCapture));
    gStreamOnMe = false;
    FeedLine(&ctx, "TEST:EMPTY?;*OK?");
    ASSERT_CAPTURE_EQ(";OK\r\n");
    ASSERT_EQ(gGateOutstanding, 0);
}

/* PR #1416 audit r1 (both legs): a dropped framing write's ';' is OWED, not
 * discarded -- each marks an empty unit's response field. */
TEST(midstream_two_empties_then_payload_keeps_both_fields) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:EMPTY?;*OK?");
    ASSERT_CAPTURE_EQ(";;OK\r\n");
    memset(&gCapture, 0, sizeof(gCapture));
    gStreamOnMe = false;
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:EMPTY?;*OK?");
    ASSERT_CAPTURE_EQ(";;OK\r\n");
    ASSERT_EQ(gGateOutstanding, 0);
}

TEST(midstream_three_no_write_units_then_payload_keep_every_field) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:NOWRITE?;:TEST:NOWRITE?;:TEST:EMPTY?;*OK?");
    ASSERT_CAPTURE_EQ(";;;OK\r\n");
    memset(&gCapture, 0, sizeof(gCapture));
    gStreamOnMe = false;
    FeedLine(&ctx, "TEST:NOWRITE?;:TEST:NOWRITE?;:TEST:EMPTY?;*OK?");
    ASSERT_CAPTURE_EQ(";;;OK\r\n");
}

TEST(midstream_owed_separators_without_payload_add_nothing) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:EMPTY?;:TEST:EMPTY?");
    ASSERT_CAPTURE_EQ("");
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:EMPTY?;:NOSUCH:HEADER?");
    ASSERT_CAPTURE_EQ("");
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 1);
}

/* PR #1416 audit r2: an error closes the response its owed separators
 * belonged to; the next unit starts a new response with no ';'. */
/* PR #1416 audit r4 (blind): a separator written while idle starts the
 * message's line, so a stream armed later in the same message must not take
 * its terminator -- the line would be left open ahead of the samples. */
TEST(separator_written_before_an_arm_keeps_its_terminator) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:EMPTY?;:TEST:ARM");
    ASSERT_CAPTURE_EQ(";\r\n");
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 0);
}

/* Its control: with nothing written before the arm, the message's framing
 * still drops once the stream is armed. */
TEST(nothing_written_before_an_arm_drops_the_terminator) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:NOWRITE?;:TEST:ARM");
    ASSERT_CAPTURE_EQ("");
}

TEST(midstream_owed_separators_do_not_cross_an_error) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:EMPTY?;:NOSUCH:HEADER?;*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 1);
    memset(&gCapture, 0, sizeof(gCapture));
    gStreamOnMe = false;
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:EMPTY?;:NOSUCH:HEADER?;*OK?");
    ASSERT_CAPTURE_EQ(";\r\n" UNDEFINED_LINE "OK\r\n");
}

/* PR #1416 audit r3 (both legs): a dropped error lead must still close the
 * empty reply's line, or the next query gets a phantom ';'. */
TEST(midstream_failing_query_after_empty_reply_leaves_no_phantom_field) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:FAIL?;*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 1);
}

TEST(midstream_undefined_header_after_empty_reply_leaves_no_phantom_field) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:EMPTY?;:NOSUCH:HEADER?;*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 1);
}

TEST(midstream_owed_separators_do_not_leak_into_the_next_message) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:EMPTY?;:TEST:EMPTY?");
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
}

TEST(idle_empty_query_keeps_its_empty_line_and_releases_the_gate) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:EMPTY?");
    ASSERT_CAPTURE_EQ("\r\n");
    ASSERT_EQ(gGateOutstanding, 0);
}

/* ---- #1403 B1: a stray parameter on a query that wrote nothing --------- */

TEST(stray_parameter_on_empty_query_answers_only_the_error) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:EMPTY? 123");
    ASSERT_CAPTURE_EQ(PARAM_NOT_ALLOWED_LINE);
}

TEST(stray_parameter_on_no_write_query_answers_only_the_error) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:NOWRITE? 123");
    ASSERT_CAPTURE_EQ(PARAM_NOT_ALLOWED_LINE);
}

TEST(stray_parameter_after_payload_keeps_the_payload_and_its_lead) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "*OK? 123");
    ASSERT_CAPTURE_EQ("OK\r\n" PARAM_NOT_ALLOWED_LINE);
}

TEST(stray_parameter_on_bypass_listing_keeps_the_listing_and_its_lead) {
    NEW_TEST_CONTEXT(ctx);
    /* The listing reached the wire past the funnel; it must not be
     * withdrawn, or the error would be glued onto it. */
    FeedLine(&ctx, "TEST:BYPASS? 123");
    ASSERT_CAPTURE_EQ(TEST_BYPASS_PAYLOAD "\r\n" PARAM_NOT_ALLOWED_LINE);
}

TEST(stray_parameter_on_empty_query_after_a_success_keeps_its_flushed_separator) {
    NEW_TEST_CONTEXT(ctx);
    /* Disclosed: the empty unit's ';' is already on the wire when the
     * refusal comes, so it stays, closed by the lead. */
    FeedLine(&ctx, "*OK?;TEST:EMPTY? 123");
    ASSERT_CAPTURE_EQ("OK;\r\n" PARAM_NOT_ALLOWED_LINE);
}

TEST(stray_parameter_after_a_self_terminated_reply_closes_the_flushed_separator) {
    NEW_TEST_CONTEXT(ctx);
    /* The previous reply closed its own line, so the line was CLOSED when
     * this unit began; its ';' then reopened it. Withdrawing to the state
     * before the unit would glue the error onto that ';'. */
    FeedLine(&ctx, "TEST:SELFTERM?;:TEST:EMPTY? 123");
    ASSERT_CAPTURE_EQ(TEST_SELFTERM_REPLY ";\r\n" PARAM_NOT_ALLOWED_LINE);
}

/* ---- #1403 T4: the line is tracked from the bytes WRITTEN -------------- */

/* #1689: a write that comes back short now CUTS the message's reply -- one
 * -400 is queued and every later write of that message is dropped at once
 * (SCPI_ReplyCut, SCPI_TransportWrite). So a stall that clears inside the same
 * message no longer lets a later error line reach the wire, which is what the
 * #1403 T4 tests below used to observe (the lead deciding from the bytes
 * written). They now pin the cut instead: the wire keeps what got through, and
 * the queue holds -400 ahead of the unit's own error. Line tracking after a cut
 * no longer matters: nothing else of the message is written, and SCPI_Parse()
 * resets the line state before the next one. */
static int16_t PopErr(scpi_t * context) {
    scpi_error_t e;
    return SCPI_ErrorPop(context, &e) ? e.error_code : 0;
}

TEST(short_write_tracks_the_bytes_written_not_requested) {
    NEW_TEST_CONTEXT(ctx);
    /* "LINE\r\n" stalls after "LINE\r" for a whole retry budget: cut. */
    gStallFrom = 5;
    gStallBudget = SCPI_WRITE_MAX_RETRIES;
    FeedLine(&ctx, "TEST:SELFTERM?;:NOSUCH:HEADER?");
    ASSERT_CAPTURE_EQ("LINE\r\n");      /* the cut after the CR gets only the LF */
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), -113);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ---- #1413: a binary reply's last byte is data, not a line ending -------- */

TEST(binary_reply_ending_in_lf_then_error_starts_its_own_line) {
    NEW_TEST_CONTEXT(ctx);
    /* Read by its last byte, the 0x0A closed the line and the error was
     * glued onto the payload. */
    FeedLine(&ctx, "TEST:BINARY?;:NOSUCH:HEADER?");
    ASSERT_CAPTURE_EQ(TEST_BINARY_REPLY "\r\n" UNDEFINED_LINE);
}

TEST(binary_reply_with_a_stray_parameter_error_starts_its_own_line) {
    NEW_TEST_CONTEXT(ctx);
    /* The -108 raised after the callback (parser.c) reads the same state. */
    FeedLine(&ctx, "TEST:BINARY? 5");
    ASSERT_CAPTURE_EQ(TEST_BINARY_REPLY "\r\n" PARAM_NOT_ALLOWED_LINE);
}

TEST(short_binary_write_ending_in_lf_still_leaves_the_line_open) {
    NEW_TEST_CONTEXT(ctx);
    /* The host stops reading after "\x08\x0a" for a whole budget: cut
     * (#1689), so no lead and no error line follow the binary prefix. */
    gStallFrom = 2;
    gStallBudget = SCPI_WRITE_MAX_RETRIES;
    FeedLine(&ctx, "TEST:BINARY?;:NOSUCH:HEADER?");
    ASSERT_CAPTURE_EQ("\x08" "\x0a");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), -113);
}

TEST(binary_write_that_writes_nothing_leaves_the_line_as_it_was) {
    NEW_TEST_CONTEXT(ctx);
    /* Nothing reached the wire, so nothing opened a line (#1403 T4): the
     * write is cut (#1689) and reports what it sent -- nothing (PR #1715
     * audit r1, finding 0) -- -400 is queued, and the next message starts
     * clean, with no catch-up line end for a line that was never open. */
    ctx.line_open = FALSE;
    gStallFrom = 0;
    gStallBudget = SCPI_WRITE_MAX_RETRIES;
    ASSERT_EQ(SCPI_WriteBinary(&ctx, TEST_BINARY_REPLY,
                               strlen(TEST_BINARY_REPLY)), 0u);
    ASSERT_EQ(ctx.cut_line_open, FALSE);
    ASSERT_CAPTURE_EQ("");
    ASSERT_EQ(PopErr(&ctx), -400);
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
}

/* ---- #1689: a short write cuts the message's reply, loudly, once -------- */

TEST(a_cut_reply_queues_one_error_and_drops_the_rest_without_retrying) {
    NEW_TEST_CONTEXT(ctx);
    /* Three replies; the first stalls for a whole budget. Before #1689 each
     * later reply spent its own budget and nothing was queued. */
    gStallFrom = 0;
    gStallBudget = SCPI_WRITE_MAX_RETRIES + 1000;
    FeedLine(&ctx, "*OK?;*OK?;*OK?");
    ASSERT_CAPTURE_EQ("");
    ASSERT_EQ(gTransportCalls, SCPI_WRITE_MAX_RETRIES);   /* ONE budget, not three */
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);                           /* once per message */
}

TEST(a_unit_after_a_cut_reply_still_executes) {
    NEW_TEST_CONTEXT(ctx);
    gStallFrom = 0;
    gStallBudget = SCPI_WRITE_MAX_RETRIES + 1000;
    FeedLine(&ctx, "*OK?;:TEST:COUNT;:TEST:COUNT");
    ASSERT_EQ(gCountRuns, 2);
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

TEST(a_refusal_that_clears_on_a_retry_never_trips_the_cut) {
    NEW_TEST_CONTEXT(ctx);
    /* The link stalls, then drains inside the budget: slow, not cut. */
    gStallFrom = 0;
    gStallBudget = SCPI_WRITE_MAX_RETRIES - 1;
    FeedLine(&ctx, "*OK?;*OK?");
    ASSERT_CAPTURE_EQ("OK;OK\r\n");
    ASSERT_EQ(ctx.reply_cut, FALSE);
    ASSERT_EQ(PopErr(&ctx), 0);
}

TEST(a_separator_that_cannot_be_written_cuts_before_the_payload) {
    NEW_TEST_CONTEXT(ctx);
    /* "OK" gets through, then the link stops: the ';' ahead of the second
     * reply is short, so the payload is not offered at all. */
    gStallFrom = 2;
    gStallBudget = SCPI_WRITE_MAX_RETRIES + 1000;
    FeedLine(&ctx, "*OK?;*OK?");
    ASSERT_CAPTURE_EQ("OK");
    /* the cut's budget, then the message's own line end's (option C) */
    ASSERT_EQ(gTransportCalls, 1 + 2 * SCPI_WRITE_MAX_RETRIES);
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

TEST(the_next_message_after_a_cut_is_answered_in_full) {
    NEW_TEST_CONTEXT(ctx);
    gStallFrom = 0;
    gStallBudget = SCPI_WRITE_MAX_RETRIES;
    FeedLine(&ctx, "*OK?");
    ASSERT_EQ(ctx.reply_cut, FALSE);                      /* reset at message end */
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

TEST(a_tcp_cut_with_the_issuer_still_connected_queues_its_error) {
    NEW_TEST_CONTEXT(ctx);
    gCtxIsTcp = true;
    gStallFrom = 0;
    gStallBudget = SCPI_WRITE_MAX_RETRIES + 1000;
    FeedLine(&ctx, "*OK?;*OK?");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(gLogE, 0);
}

TEST(an_issuer_that_disconnects_during_the_retries_leaves_no_error) {
    NEW_TEST_CONTEXT(ctx);
    /* The client goes on the LAST sleep, after the final refused write: only
     * a check at cut time sees it. */
    gCtxIsTcp = true;
    gStallFrom = 0;
    gStallBudget = SCPI_WRITE_MAX_RETRIES + 1000;
    gOnDelayAt = SCPI_WRITE_MAX_RETRIES;
    gOnDelay = CloseIssuer;
    FeedLine(&ctx, "*OK?;*OK?");
    ASSERT_EQ(PopErr(&ctx), 0);
    ASSERT_EQ(gLogE, 1);                                  /* logged instead */
    ASSERT_EQ(gTransportCalls, SCPI_WRITE_MAX_RETRIES);   /* and still cut */
}

TEST(a_new_client_accepted_during_the_retries_inherits_no_error) {
    NEW_TEST_CONTEXT(ctx);
    /* A client IS connected when the latch trips -- just not the issuer. */
    gCtxIsTcp = true;
    gStallFrom = 0;
    gStallBudget = SCPI_WRITE_MAX_RETRIES + 1000;
    gOnDelayAt = 3;
    gOnDelay = CloseIssuerAndAcceptAnother;
    FeedLine(&ctx, "*OK?");
    ASSERT_TRUE(gSocket >= 0);
    ASSERT_EQ(PopErr(&ctx), 0);
    ASSERT_EQ(gLogE, 1);
}

TEST(a_usb_cut_queues_its_error_whatever_the_tcp_slot_holds) {
    NEW_TEST_CONTEXT(ctx);
    gCtxIsTcp = false;
    gSocket = -1;
    gStallFrom = 0;
    gStallBudget = SCPI_WRITE_MAX_RETRIES + 1000;
    FeedLine(&ctx, "*OK?");
    ASSERT_EQ(PopErr(&ctx), -400);
}

/* ---- #1689, PR #1715 audit r1 ------------------------------------------ */

static void StallFrom(size_t at) {
    gStallFrom = at;
    gStallBudget = SCPI_WRITE_MAX_RETRIES + 1000;
}
static void Unstall(void) {
    gStallFrom = SIZE_MAX;
    gStallBudget = 0;
}
/* A stall that lasts exactly one retry budget: the cut spends it, so the
 * message's own line end (option C, its own budget) gets through. */
static void StallOneBudgetFrom(size_t at) {
    gStallFrom = at;
    gStallBudget = SCPI_WRITE_MAX_RETRIES;
}
static void LogPushIds(int from, int to) {
    for (int i = from; i < to; i++) {
        char m[16];
        int n = snprintf(m, sizeof m, "r%d\r\n", i);
        LogRing_Push(&logBuffer.ring, m, (size_t) n);
    }
}
static size_t AppendIds(char * out, size_t at, int from, int to) {
    for (int i = from; i < to; i++) {
        at += (size_t) sprintf(out + at, "r%d\r\n", i);
    }
    return at;
}
static int LogTailId(void) {
    char buf[LOG_MESSAGE_SIZE];
    uint32_t seq;
    int id = -1;
    if (LogRing_Peek(&logBuffer.ring, buf, sizeof buf, &seq)) {
        sscanf(buf, "r%d", &id);
    }
    return id;
}

/* Finding 0: the cut write and every write after it report what they really
 * sent, so LogMessageDump keeps each record that did not go out whole. Before
 * the fix every write "succeeded" and the dump popped all 50. */
TEST(a_cut_log_dump_keeps_every_record_it_did_not_send_whole) {
    NEW_TEST_CONTEXT(ctx);
    LogPushIds(0, 50);
    StallOneBudgetFrom(42);               /* r0..r9 (40 B), then "r1" of r10 */
    FeedLine(&ctx, "TEST:LOG?");
    ASSERT_EQ(logBuffer.ring.count, 40);  /* r10..r49 */
    ASSERT_EQ(LogTailId(), 10);
    ASSERT_EQ(gResetOneShots, 0);         /* an incomplete dump re-arms nothing */
    ASSERT_EQ(PopErr(&ctx), -400);        /* the cut's one error, no -200 */
    ASSERT_EQ(PopErr(&ctx), 0);

    Unstall();
    FeedLine(&ctx, "TEST:LOG?");
    char want[CAPTURE_SIZE];
    size_t at = AppendIds(want, 0, 0, 10);
    at += (size_t) sprintf(want + at, "r1\r\n");   /* its own line end (C) */
    AppendIds(want, at, 10, 50);
    ASSERT_CAPTURE_EQ(want);
    ASSERT_EQ(logBuffer.ring.count, 0);
    ASSERT_EQ(gResetOneShots, 1);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* A query after the cut in the same message is not run (PR #1715 r2,
 * finding 0): its dump sends nothing, keeps everything, and adds no error. */
TEST(a_log_dump_after_a_cut_unit_keeps_everything_quietly) {
    NEW_TEST_CONTEXT(ctx);
    LogPushIds(0, 5);
    StallFrom(0);
    FeedLine(&ctx, "*OK?;:TEST:LOG?");
    ASSERT_EQ(logBuffer.ring.count, 5);
    ASSERT_EQ(gTransportCalls, SCPI_WRITE_MAX_RETRIES);
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* PR #1715 r2, option C: a cut that falls on a line end sends nothing --
 * between writes ... (the stall lasts one budget, so a line end sent here
 * would land and show) */
TEST(a_cut_on_a_line_end_between_writes_adds_no_terminator) {
    NEW_TEST_CONTEXT(ctx);
    LogPushIds(0, 50);
    StallOneBudgetFrom(40);               /* r10 gets no byte at all */
    FeedLine(&ctx, "TEST:LOG?");
    ASSERT_EQ(logBuffer.ring.count, 40);
    ASSERT_EQ(gTransportCalls, 10 + SCPI_WRITE_MAX_RETRIES);
    FeedLine(&ctx, "TEST:LOG?");
    char want[CAPTURE_SIZE];
    AppendIds(want, 0, 0, 50);
    ASSERT_CAPTURE_EQ(want);
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ... or inside one write, right after a line feed. */
TEST(a_cut_on_a_line_end_inside_a_write_adds_no_terminator) {
    NEW_TEST_CONTEXT(ctx);
    LogRing_Push(&logBuffer.ring, "a\r\nb\r\n", 6);
    StallOneBudgetFrom(3);
    FeedLine(&ctx, "TEST:LOG?");
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("a\r\nOK\r\n");
}

/* The audit's repro (r1 finding 1): before, "1,OK\r\n" -- the next reply
 * glued to the fragment. The cut message now ends its own line, before the
 * next message, on its own retry budget. */
TEST(a_cut_mid_line_ends_its_line_at_the_messages_end) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(gTransportCalls, 1 + SCPI_WRITE_MAX_RETRIES + 1);
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK\r\nOK\r\n");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

TEST(a_tcp_cut_mid_line_ends_its_line_for_its_issuer) {
    NEW_TEST_CONTEXT(ctx);
    gCtxIsTcp = true;
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
}

/* A line end the link also refuses is given up: at most two budgets, no
 * second error, nothing owed -- the next reply starts on the fragment's
 * line, exactly as on v3.10.0. */
TEST(a_refused_line_end_is_given_up_quietly) {
    NEW_TEST_CONTEXT(ctx);
    StallFrom(2);
    FeedLine(&ctx, "*OK?;*OK?");
    ASSERT_EQ(gTransportCalls, 1 + 2 * SCPI_WRITE_MAX_RETRIES);
    Unstall();
    gTransportCalls = 0;
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OKOK\r\n");
    ASSERT_EQ(gTransportCalls, 2);        /* "OK", "\r\n": no catch-up */
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OKOK\r\nOK\r\n");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* PR #1715 audit r3 (finding 2): a cut on the message's terminator alone
 * has lost no reply byte once the line end that follows gets through, so it
 * queues no -400 ... */
TEST(a_cut_on_the_terminator_alone_queues_no_error_once_the_line_end_gets_through) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(gTransportCalls, 1 + SCPI_WRITE_MAX_RETRIES + 1);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ... nor between its CR and its LF, once the LF gets through ... */
TEST(a_cut_inside_the_terminator_queues_no_error_once_its_lf_gets_through) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(3);
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ... and when that line end is refused too, the -400 it owed is queued,
 * once, with no error line written through the cut and no third budget. */
TEST(a_cut_terminator_whose_line_end_is_refused_queues_its_error) {
    NEW_TEST_CONTEXT(ctx);
    StallFrom(2);
    FeedLine(&ctx, "*OK?");
    ASSERT_EQ(gTransportCalls, 1 + 2 * SCPI_WRITE_MAX_RETRIES);
    Unstall();
    ASSERT_CAPTURE_EQ("OK");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* A reply ending in a bare LF still gets the terminator (#1452), and no line
 * end follows a closed line: that terminator, cut, is lost for good, so its
 * -400 is queued at once. (An empty reply is not this case: its empty field
 * leaves the line open, so its line end is re-sent and it arrives whole.) */
TEST(a_cut_terminator_after_a_closed_line_queues_its_error) {
    NEW_TEST_CONTEXT(ctx);
    LogRing_Push(&logBuffer.ring, "a\n", 2);
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "TEST:LOG?");
    ASSERT_CAPTURE_EQ("a\n");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* A separator the terminator write flushes is reply data: lost to the
 * stall, the -400 is queued even though the line end then gets through ... */
TEST(a_separator_lost_with_the_terminator_still_queues_its_error) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;TEST:NOWRITE?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ... but once it is out, only the terminator was refused. */
TEST(a_separator_out_and_the_terminator_cut_queues_no_error) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(3);
    FeedLine(&ctx, "*OK?;TEST:NOWRITE?");
    ASSERT_CAPTURE_EQ("OK;\r\n");
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* A terminator cut for a TCP issuer that has already left owes nothing. */
TEST(a_cut_terminator_for_a_departed_issuer_queues_nothing) {
    NEW_TEST_CONTEXT(ctx);
    gCtxIsTcp = true;
    StallFrom(2);
    FeedLine(&ctx, "TEST:LEAVE;*OK?");
    Unstall();
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ---- PR #1715 audit r4: one cut rule for every write site ------------------
 * [0] processCommand's own stale-separator flush is a write, and can be the
 * one that cuts: the query it precedes must not run. SYSTem:ERRor? would pop
 * the cut's -400 into a dropped reply, and the host would see neither. */
TEST(a_query_is_not_run_when_the_separator_flush_before_it_cuts) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;:TEST:LOG?;:SYST:ERR?");   /* the log is empty */
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(PopErr(&ctx), -400);       /* still queued: ERR? never ran */
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ... and an older error is not destroyed either, when the earlier units
 * wrote nothing and the link is stalled from the start. */
TEST(an_older_error_survives_a_cut_on_the_flush_before_syst_err) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:FAILSET");      /* queues -200 */
    StallFrom(gCapture.len);
    FeedLine(&ctx, "TEST:LOG?;:TEST:LOG?;:SYST:ERR?");
    Unstall();
    ASSERT_EQ(PopErr(&ctx), -200);
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* [1] An error's mid-stream lead is line-end bytes alone, like the
 * terminator: cut, it owes the -400, and the message's line end settles it.
 * Delivered, the host has the whole reply: only the setter's own error. */
TEST(a_cut_mid_stream_error_lead_queues_no_error_once_the_line_end_gets_through) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;:TEST:FAILSET");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(PopErr(&ctx), -200);
    ASSERT_EQ(PopErr(&ctx), 0);
    ASSERT_EQ(gGateOutstanding, 0);
}

/* ... refused too, the owed -400 is queued. */
TEST(a_cut_mid_stream_error_lead_whose_line_end_is_refused_queues_its_error) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    StallFrom(2);
    FeedLine(&ctx, "*OK?;:TEST:FAILSET");
    Unstall();
    ASSERT_CAPTURE_EQ("OK");
    ASSERT_EQ(PopErr(&ctx), -200);
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
    ASSERT_EQ(gGateOutstanding, 0);
}

/* An owed -400 falls due at the next loss: a query the cut stops ... */
TEST(an_owed_error_falls_due_when_a_later_query_is_not_run) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;:TEST:FAILSET;*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(PopErr(&ctx), -200);
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ... or a later write carrying a reply byte ("B"), which the latch drops. */
static scpi_result_t TestCrlfThenQuery(scpi_t * context) {
    context->interface->write(context, "A", 1);
    context->interface->write(context, "\r\n", 2);
    context->interface->write(context, "B", 1);
    return SCPI_RES_OK;
}
TEST(an_owed_error_falls_due_when_a_later_write_is_dropped) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(1);
    FeedLine(&ctx, "TEST:CRLFTHEN?");
    ASSERT_CAPTURE_EQ("A\r\n");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* A writer's own bare "\r\n" as its last write (SD:INFO's shape) is
 * line-end bytes alone: cut, the line end replaces it, nothing is lost. */
static scpi_result_t TestCrlfLastQuery(scpi_t * context) {
    context->interface->write(context, "A", 1);
    context->interface->write(context, "\r\n", 2);
    return SCPI_RES_OK;
}
TEST(a_writers_own_line_end_cut_last_queues_no_error_once_the_line_end_gets_through) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(1);
    FeedLine(&ctx, "TEST:CRLFLAST?");
    ASSERT_CAPTURE_EQ("A\r\n");
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* PR #1715 audit r5: SYSTem:INFo?'s shape -- a line built from pieces, closed
 * by a bare "\r\n", and a callback that stops at its first short write and
 * returns through SCPI_ShortReplyResult. A cut on that bare line end leaves
 * the rest of the reply unsent with nothing later offered, so the callback's
 * incomplete result must make the owed -400 fall due. */
static scpi_result_t TestInfoShapeQuery(scpi_t * context) {
    static const char * const parts[] = { "  DIO state: ", "1", "\r\n",
                                          "  Battery: 80\r\n" };
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        size_t n = strlen(parts[i]);
        if (context->interface->write(context, parts[i], n) < n) {
            return SCPI_ShortReplyResult(context, false);
        }
    }
    return SCPI_ShortReplyResult(context, true);
}
TEST(a_reply_abandoned_after_a_cut_bare_line_end_queues_its_error) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(14);                  /* the bare "\r\n" after "1" */
    FeedLine(&ctx, "TEST:INFOSHAPE?");
    ASSERT_CAPTURE_EQ("  DIO state: 1\r\n"); /* the line end still went out */
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}
TEST(a_whole_info_shaped_reply_queues_nothing) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:INFOSHAPE?");
    ASSERT_CAPTURE_EQ("  DIO state: 1\r\n  Battery: 80\r\n");
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* A payload write ending in a line end is still payload: a cut that loses
 * only its "\r\n" queues the -400 at once (a LOG? record keeps itself on a
 * short write, so treating it as owed could deliver it twice). */
TEST(a_payload_write_that_loses_only_its_line_end_queues_its_error) {
    NEW_TEST_CONTEXT(ctx);
    LogRing_Push(&logBuffer.ring, "rec\r\n", 5);
    StallOneBudgetFrom(3);
    FeedLine(&ctx, "TEST:LOG?");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* An owed -400 never outlives its message: when its TCP issuer leaves before
 * it is settled, it is dropped, not left for the next client ... */
TEST(an_owed_error_is_dropped_when_the_issuer_leaves_before_it_settles) {
    NEW_TEST_CONTEXT(ctx);
    gCtxIsTcp = true;
    gStreamOnMe = true;
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;:TEST:FAILSET;:TEST:LEAVE");
    ASSERT_CAPTURE_EQ("OK");             /* no line end: not its connection */
    ASSERT_EQ(PopErr(&ctx), -200);       /* queued while it was the issuer */
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ... including when a later loss makes it fall due after the issuer left. */
TEST(an_owed_error_falling_due_after_the_issuer_left_is_dropped) {
    NEW_TEST_CONTEXT(ctx);
    gCtxIsTcp = true;
    gStreamOnMe = true;
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;:TEST:FAILSET;:TEST:LEAVE;*OK?");
    ASSERT_EQ(PopErr(&ctx), -200);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* [2] SD:LISt?'s entry flush is a write: when it cuts, the listing (which
 * bypasses the latch) is not started. */
TEST(a_listing_is_not_started_when_its_entry_flush_cuts) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;:TEST:BYPASS?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* ... and after a self-terminated reply the next reply is not glued onto an
 * unterminated end marker (the r4 reproduction). */
TEST(a_listing_cut_at_its_entry_after_a_closed_line_leaves_the_next_reply_clean) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(9);
    FeedLine(&ctx, "*OK?;:TEST:SELFTERM?;:TEST:BYPASS?");
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK;" TEST_SELFTERM_REPLY "OK\r\n");
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* A TCP issuer that leaves after the cut, before the message ends, gets no
 * line end: it is not its connection any more. */
static scpi_result_t TestLeaveSet(scpi_t * context) {
    (void) context;
    CloseIssuerAndAcceptAnother();
    return SCPI_RES_OK;
}
TEST(a_line_end_is_not_sent_once_the_issuer_has_left) {
    NEW_TEST_CONTEXT(ctx);
    gCtxIsTcp = true;
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;*OK?;:TEST:LEAVE");
    ASSERT_CAPTURE_EQ("OK");
    ASSERT_EQ(gTransportCalls, 1 + SCPI_WRITE_MAX_RETRIES);
    ASSERT_EQ(PopErr(&ctx), -400);        /* queued while it was the issuer */
}

/* Mid-stream the line end follows the rule the uncut terminator follows: a
 * message that put payload on the wire ends its line (main does) ... */
TEST(a_mid_stream_cut_after_payload_ends_its_line) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    StallOneBudgetFrom(2);
    FeedLine(&ctx, "*OK?;*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
    ASSERT_EQ(gGateOutstanding, 0);
}

/* The cut write's own bytes count as payload: a cut inside the message's
 * first reply ends its line mid-stream too. */
TEST(a_mid_stream_cut_inside_the_first_reply_ends_its_line) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    StallOneBudgetFrom(1);
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("O\r\n");
    ASSERT_EQ(gGateOutstanding, 0);
}

/* ... and a cut where nothing went out adds none among the samples. */
TEST(a_mid_stream_cut_with_nothing_out_adds_no_line_end) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    StallOneBudgetFrom(0);
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("");
    ASSERT_EQ(gTransportCalls, SCPI_WRITE_MAX_RETRIES);
    ASSERT_EQ(gGateOutstanding, 0);
}

/* A framing write (an error lead) is not payload. Cut mid-line off-stream,
 * its line end goes through the framing gate like any framing write, and
 * the gate's count is released ... */
static scpi_result_t TestFramingQuery(scpi_t * context) {
    (void) SCPI_WriteFraming(context, "**ERROR", 7);
    return SCPI_RES_OK;
}
TEST(a_cut_framing_line_is_ended_through_the_gate) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(3);
    FeedLine(&ctx, "TEST:FRAMING?");
    ASSERT_CAPTURE_EQ("**E\r\n");
    ASSERT_EQ(gGateOutstanding, 0);
}

/* ... and mid-stream the gate keeps framing off the wire, so there is no
 * cut and no line end among the samples. */
TEST(a_mid_stream_framing_write_makes_no_cut_and_no_line_end) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    StallOneBudgetFrom(3);
    FeedLine(&ctx, "TEST:FRAMING?");
    ASSERT_CAPTURE_EQ("");
    ASSERT_EQ(gTransportCalls, 0);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* A cut log dump whose TCP issuer left during the retries queues nothing:
 * not the -400 (nobody to read it) and not the -200 a non-OK result would
 * make libscpi push for the next client. */
TEST(a_cut_log_dump_for_a_departed_issuer_queues_nothing) {
    NEW_TEST_CONTEXT(ctx);
    gCtxIsTcp = true;
    LogPushIds(0, 5);
    StallFrom(0);
    gOnDelayAt = SCPI_WRITE_MAX_RETRIES;
    gOnDelay = CloseIssuerAndAcceptAnother;
    FeedLine(&ctx, "TEST:LOG?");
    ASSERT_EQ(logBuffer.ring.count, 5);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* A writer that carries on after its own cut gets true counts (0), so it
 * cannot take an unsent record as sent. */
static size_t gSecondWrite;
static scpi_result_t TestTwoWritesQuery(scpi_t * context) {
    (void) context->interface->write(context, "AB", 2);
    gSecondWrite = context->interface->write(context, "CD", 2);
    return SCPI_RES_OK;
}
TEST(a_write_after_the_cut_reports_nothing_written) {
    NEW_TEST_CONTEXT(ctx);
    gSecondWrite = 99;
    StallOneBudgetFrom(1);
    FeedLine(&ctx, "TEST:TWOWRITES?");
    ASSERT_EQ(gSecondWrite, 0);
    ASSERT_CAPTURE_EQ("A\r\n");
}

/* PR #1715 r2 finding 0: queries after a cut are not run, so a destructive
 * read is not consumed into a reply nobody gets. The -400 stays queued for
 * the next message ... */
TEST(an_error_query_after_a_cut_keeps_the_error_queued) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(0);
    FeedLine(&ctx, "*OK?;:SYST:ERR?");
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 1);
    FeedLine(&ctx, "SYST:ERR?");
    ASSERT_TRUE(strstr(gCapture.data, "-400") != NULL);
    ASSERT_EQ(SCPI_ErrorCount(&ctx), 0);
}

/* ... and an event register is not read and cleared: *ESR? keeps the query
 * error bit the cut's -400 set. */
TEST(an_event_register_query_after_a_cut_is_not_cleared) {
    NEW_TEST_CONTEXT(ctx);
    StallOneBudgetFrom(0);
    FeedLine(&ctx, "*OK?;*ESR?");
    ASSERT_TRUE((SCPI_RegGet(&ctx, SCPI_REG_ESR) & ESR_QER) != 0);
    FeedLine(&ctx, "*ESR?");
    ASSERT_CAPTURE_EQ("4\r\n");
}

/* Finding 2: owed separators on a stalled link cost ONE budget, not one each
 * (three here, so three budgets before the fix). */
TEST(owed_separators_on_a_stalled_link_cost_one_budget) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    StallFrom(0);
    FeedLine(&ctx, "TEST:NOWRITE?;:TEST:NOWRITE?;:TEST:EMPTY?;*OK?");
    ASSERT_CAPTURE_EQ("");
    ASSERT_EQ(gTransportCalls, SCPI_WRITE_MAX_RETRIES);
    ASSERT_EQ(PopErr(&ctx), -400);
    ASSERT_EQ(PopErr(&ctx), 0);
}

/* Without an error the wire is unchanged: the end-of-message terminator and
 * the next field's ';' follow first_output, not line_open. These two answer
 * exactly what main answers. */
TEST(binary_reply_ending_in_lf_alone_keeps_one_terminator) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:BINARY?");
    ASSERT_CAPTURE_EQ(TEST_BINARY_REPLY "\r\n");
}

TEST(binary_reply_ending_in_lf_then_query_keeps_its_separator) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:BINARY?;*OK?");
    ASSERT_CAPTURE_EQ(TEST_BINARY_REPLY ";OK\r\n");
}

/* ---- #1452: a reply that ended its own line with CRLF gets no second,
 * empty line from the end-of-message terminator. Hardware shape:
 * SYSTem:STORage:SD:BENCHmark? answered "65536,77,851116\r\n\r\n", and a
 * client reading one line per query fell one reply behind. ------------- */

TEST(self_terminated_reply_alone_gets_one_line_ending) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:SELFTERM?");
    /* Pre-fix: "LINE\r\n\r\n". */
    ASSERT_CAPTURE_EQ(TEST_SELFTERM_REPLY);
}

TEST(self_terminated_reply_after_a_value_gets_one_line_ending) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "*OK?;TEST:SELFTERM?");
    /* Pre-fix: "OK;LINE\r\n\r\n". */
    ASSERT_CAPTURE_EQ("OK;" TEST_SELFTERM_REPLY);
}

TEST(self_terminated_reply_then_value_is_unchanged) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:SELFTERM?;*OK?");
    /* The value's line is open, so the terminator is still owed. */
    ASSERT_CAPTURE_EQ(TEST_SELFTERM_REPLY ";OK\r\n");
}

TEST(multi_line_reply_keeps_its_own_lines_and_loses_only_the_extra_one) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:TWOLINE?");
    /* Pre-fix: "A\r\n\r\n\r\n". The body's own blank line is the
     * callback's, not libscpi's, and stays. */
    ASSERT_CAPTURE_EQ(TEST_TWOLINE_REPLY);
}

TEST(empty_reply_alone_keeps_its_lone_terminator) {
    NEW_TEST_CONTEXT(ctx);
    /* SYSTem:LOG? on an empty log answers exactly "\r\n": nothing was
     * written, so the terminator IS the reply, and clients read it as one. */
    FeedLine(&ctx, "TEST:EMPTY?");
    ASSERT_CAPTURE_EQ("\r\n");
    memset(&gCapture, 0, sizeof(gCapture));
    FeedLine(&ctx, "TEST:NOWRITE?");
    ASSERT_CAPTURE_EQ("\r\n");
}

TEST(empty_reply_after_a_self_terminated_one_keeps_its_field) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:SELFTERM?;:TEST:EMPTY?");
    /* The ';' opens the empty unit's field, so the terminator closes it. */
    ASSERT_CAPTURE_EQ(TEST_SELFTERM_REPLY ";\r\n");
}

TEST(empty_reply_after_a_self_terminated_message_keeps_its_terminator) {
    NEW_TEST_CONTEXT(ctx);
    /* The rule is per message: the previous message's CRLF must not make a
     * later empty reply look closed. */
    FeedLine(&ctx, "TEST:SELFTERM?");
    memset(&gCapture, 0, sizeof(gCapture));
    FeedLine(&ctx, "TEST:EMPTY?");
    ASSERT_CAPTURE_EQ("\r\n");
}

TEST(value_reply_alone_is_unchanged) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "*OK?");
    ASSERT_CAPTURE_EQ("OK\r\n");
}

TEST(reply_ending_in_a_bare_lf_keeps_the_terminator) {
    NEW_TEST_CONTEXT(ctx);
    /* Out of #1452's rule (CRLF only): SCPILAN.c's JSON replies end "\n" and
     * keep libscpi's CRLF after it, byte-identical to before. */
    FeedLine(&ctx, "TEST:LFJSON?");
    ASSERT_CAPTURE_EQ(TEST_LFJSON_REPLY "\r\n");
}

TEST(crlf_split_across_two_writes_keeps_the_terminator) {
    NEW_TEST_CONTEXT(ctx);
    /* The disclosed fail-safe: the tracker cannot see a CR from an earlier
     * write, so the reply reads as LF-ended and keeps today's bytes. */
    FeedLine(&ctx, "TEST:SPLITCRLF?");
    ASSERT_CAPTURE_EQ("LINE\r\n\r\n");
}

TEST(binary_reply_ending_in_crlf_bytes_keeps_the_terminator) {
    NEW_TEST_CONTEXT(ctx);
    /* SCPI_WriteBinary() leaves the line open, so binary data that happens
     * to end 0x0D 0x0A is never taken for a closed line. */
    FeedLine(&ctx, "TEST:BINARY?");
    ASSERT_CAPTURE_EQ(TEST_BINARY_REPLY "\r\n");
}

TEST(self_terminated_reply_mid_stream_gets_one_line_ending) {
    NEW_TEST_CONTEXT(ctx);
    gStreamOnMe = true;
    FeedLine(&ctx, "TEST:SELFTERM?");
    ASSERT_CAPTURE_EQ(TEST_SELFTERM_REPLY);
}

TEST(self_terminated_reply_then_error_is_unchanged) {
    NEW_TEST_CONTEXT(ctx);
    FeedLine(&ctx, "TEST:SELFTERM?;:TEST:FAIL?");
    ASSERT_CAPTURE_EQ(TEST_SELFTERM_REPLY "**ERROR: -200, \"Execution error\"\r\n");
}

TEST(empty_reply_after_an_error_line_keeps_its_terminator) {
    NEW_TEST_CONTEXT(ctx);
    /* The error line ends CRLF, so line_end_crlf is TRUE when the empty
     * query opens its field (no ';' after an error). Only line_open says
     * that field is still owed its terminator. */
    FeedLine(&ctx, "TEST:SELFTERM?;:TEST:FAIL?;:TEST:EMPTY?");
    ASSERT_CAPTURE_EQ(TEST_SELFTERM_REPLY
                      "**ERROR: -200, \"Execution error\"\r\n" "\r\n");
}

int main(void) {
    RUN(query_fails_after_success_terminates_cleanly);
    RUN(command_fails_after_success_gets_a_separator);
    RUN(undefined_header_after_success_terminates_cleanly);
    RUN(terminated_direct_write_failure_after_success_has_no_blank_line);
    RUN(terminated_direct_write_failure_as_single_command_unchanged);
    RUN(single_command_error_is_unchanged);
    RUN(two_successful_queries_keep_semicolon_mediated_path);
    RUN(two_successful_queries_keep_semicolon_direct_write_path);
    RUN(success_after_a_failure_starts_clean);
    RUN(error_before_any_parse_has_no_leading_blank_line);
    RUN(error_between_two_parses_has_no_leading_blank_line);
    RUN(bypass_writer_gets_its_leading_separator_and_closes_the_line);
    RUN(bypass_writer_as_only_unit_is_unaffected);
    RUN(bypass_writer_then_query_puts_the_separator_on_a_new_line);
    RUN(bypass_writer_between_queries_as_reported);
    RUN(bypass_writer_rule_applies_to_one_separator_only);
    RUN(bypass_writer_then_direct_writer_puts_the_separator_on_a_new_line);
    RUN(bypass_writer_twice_puts_the_separator_on_a_new_line);
    RUN(bypass_writer_then_no_write_query_keeps_both_fields);
    RUN(bypass_writer_then_failing_query_is_unchanged);
    RUN(single_line_results_keep_the_bare_separator);
    RUN(self_terminated_writer_then_query_is_unchanged);
    RUN(bypass_writer_flag_does_not_leak_into_the_next_message);
    RUN(bypass_timeout_with_no_bytes_delivered_has_no_blank_line);
    RUN(bypass_timeout_after_a_success_carries_the_disclosed_stray_separator);
    RUN(bypass_timeout_mid_entry_starts_the_error_on_its_own_line);
    RUN(bypass_timeout_at_a_line_end_adds_no_blank_line);
    RUN(bypass_timeout_mid_entry_after_a_predecessor);
    RUN(bypass_publish_after_an_attempt);
    RUN(bypass_reader_selects_by_generation);
    RUN(bypass_close_is_per_generation);
    RUN(bypass_unsettled_attempt_answers_open);
    RUN(empty_successful_query_keeps_its_own_separator_slot);
    RUN(empty_successful_query_as_last_unit_still_gets_leading_separator);
    RUN(payload_after_partial_error_keeps_next_units_separator);
    RUN(payload_after_partial_error_still_gets_final_terminator);
    RUN(query_with_no_writes_at_all_keeps_its_own_separator_slot);
    RUN(query_with_no_writes_at_all_as_last_unit_still_gets_leading_separator);
    RUN(separator_only_flush_is_tracked_as_open_line);
    RUN(nonquery_direct_write_does_not_arm_next_querys_separator);
    RUN(nonquery_direct_write_alone_gets_no_spurious_blank_line);
    RUN(undefined_header_after_no_write_query_keeps_its_separator);
    RUN(invalid_header_after_no_write_query_keeps_its_separator);
    RUN(undefined_header_with_nothing_armed_is_unchanged);
    RUN(lf_terminated_write_closes_the_line_before_an_error);
    RUN(queue_only_error_keeps_the_units_separator);
    RUN(queue_only_error_as_only_unit_is_unchanged);
    RUN(empty_query_then_undefined_header_keeps_its_empty_line);
    RUN(no_write_query_then_undefined_header_keeps_its_empty_line);
    RUN(empty_query_then_failing_query_keeps_its_empty_line);
    RUN(failing_query_alone_still_gets_no_leading_line);
    RUN(self_terminated_query_then_error_gets_no_blank_line);
    RUN(empty_line_rule_is_per_unit_not_per_session);
    RUN(midstream_empty_query_adds_nothing_to_the_stream);
    RUN(midstream_no_write_query_adds_nothing_to_the_stream);
    RUN(midstream_empty_query_then_undefined_header_adds_nothing);
    RUN(midstream_payload_reply_is_unchanged);
    RUN(midstream_payload_then_error_keeps_the_lead_that_closes_it);
    RUN(midstream_empty_then_payload_matches_idle);
    RUN(midstream_two_empties_then_payload_keeps_both_fields);
    RUN(midstream_three_no_write_units_then_payload_keep_every_field);
    RUN(midstream_owed_separators_without_payload_add_nothing);
    RUN(midstream_owed_separators_do_not_leak_into_the_next_message);
    RUN(midstream_owed_separators_do_not_cross_an_error);
    RUN(separator_written_before_an_arm_keeps_its_terminator);
    RUN(nothing_written_before_an_arm_drops_the_terminator);
    RUN(midstream_failing_query_after_empty_reply_leaves_no_phantom_field);
    RUN(midstream_undefined_header_after_empty_reply_leaves_no_phantom_field);
    RUN(idle_empty_query_keeps_its_empty_line_and_releases_the_gate);
    RUN(stray_parameter_on_empty_query_answers_only_the_error);
    RUN(stray_parameter_on_no_write_query_answers_only_the_error);
    RUN(stray_parameter_after_payload_keeps_the_payload_and_its_lead);
    RUN(stray_parameter_on_bypass_listing_keeps_the_listing_and_its_lead);
    RUN(stray_parameter_on_empty_query_after_a_success_keeps_its_flushed_separator);
    RUN(stray_parameter_after_a_self_terminated_reply_closes_the_flushed_separator);
    RUN(short_write_tracks_the_bytes_written_not_requested);
    RUN(binary_reply_ending_in_lf_then_error_starts_its_own_line);
    RUN(binary_reply_with_a_stray_parameter_error_starts_its_own_line);
    RUN(short_binary_write_ending_in_lf_still_leaves_the_line_open);
    RUN(binary_write_that_writes_nothing_leaves_the_line_as_it_was);
    RUN(a_cut_reply_queues_one_error_and_drops_the_rest_without_retrying);
    RUN(a_unit_after_a_cut_reply_still_executes);
    RUN(a_refusal_that_clears_on_a_retry_never_trips_the_cut);
    RUN(a_separator_that_cannot_be_written_cuts_before_the_payload);
    RUN(the_next_message_after_a_cut_is_answered_in_full);
    RUN(a_tcp_cut_with_the_issuer_still_connected_queues_its_error);
    RUN(an_issuer_that_disconnects_during_the_retries_leaves_no_error);
    RUN(a_new_client_accepted_during_the_retries_inherits_no_error);
    RUN(a_usb_cut_queues_its_error_whatever_the_tcp_slot_holds);
    RUN(a_cut_log_dump_keeps_every_record_it_did_not_send_whole);
    RUN(a_log_dump_after_a_cut_unit_keeps_everything_quietly);
    RUN(a_cut_on_a_line_end_between_writes_adds_no_terminator);
    RUN(a_cut_on_a_line_end_inside_a_write_adds_no_terminator);
    RUN(a_cut_mid_line_ends_its_line_at_the_messages_end);
    RUN(a_tcp_cut_mid_line_ends_its_line_for_its_issuer);
    RUN(a_refused_line_end_is_given_up_quietly);
    RUN(a_cut_on_the_terminator_alone_queues_no_error_once_the_line_end_gets_through);
    RUN(a_cut_inside_the_terminator_queues_no_error_once_its_lf_gets_through);
    RUN(a_cut_terminator_whose_line_end_is_refused_queues_its_error);
    RUN(a_cut_terminator_for_a_departed_issuer_queues_nothing);
    RUN(a_query_is_not_run_when_the_separator_flush_before_it_cuts);
    RUN(an_older_error_survives_a_cut_on_the_flush_before_syst_err);
    RUN(a_cut_mid_stream_error_lead_queues_no_error_once_the_line_end_gets_through);
    RUN(a_cut_mid_stream_error_lead_whose_line_end_is_refused_queues_its_error);
    RUN(an_owed_error_falls_due_when_a_later_query_is_not_run);
    RUN(an_owed_error_falls_due_when_a_later_write_is_dropped);
    RUN(a_writers_own_line_end_cut_last_queues_no_error_once_the_line_end_gets_through);
    RUN(a_reply_abandoned_after_a_cut_bare_line_end_queues_its_error);
    RUN(a_whole_info_shaped_reply_queues_nothing);
    RUN(a_payload_write_that_loses_only_its_line_end_queues_its_error);
    RUN(an_owed_error_is_dropped_when_the_issuer_leaves_before_it_settles);
    RUN(an_owed_error_falling_due_after_the_issuer_left_is_dropped);
    RUN(a_listing_is_not_started_when_its_entry_flush_cuts);
    RUN(a_listing_cut_at_its_entry_after_a_closed_line_leaves_the_next_reply_clean);
    RUN(a_cut_terminator_after_a_closed_line_queues_its_error);
    RUN(a_separator_lost_with_the_terminator_still_queues_its_error);
    RUN(a_separator_out_and_the_terminator_cut_queues_no_error);
    RUN(a_line_end_is_not_sent_once_the_issuer_has_left);
    RUN(a_mid_stream_cut_after_payload_ends_its_line);
    RUN(a_mid_stream_cut_inside_the_first_reply_ends_its_line);
    RUN(a_mid_stream_cut_with_nothing_out_adds_no_line_end);
    RUN(a_cut_framing_line_is_ended_through_the_gate);
    RUN(a_mid_stream_framing_write_makes_no_cut_and_no_line_end);
    RUN(a_cut_log_dump_for_a_departed_issuer_queues_nothing);
    RUN(a_write_after_the_cut_reports_nothing_written);
    RUN(an_error_query_after_a_cut_keeps_the_error_queued);
    RUN(an_event_register_query_after_a_cut_is_not_cleared);
    RUN(owed_separators_on_a_stalled_link_cost_one_budget);
    RUN(binary_reply_ending_in_lf_alone_keeps_one_terminator);
    RUN(binary_reply_ending_in_lf_then_query_keeps_its_separator);
    RUN(self_terminated_reply_alone_gets_one_line_ending);
    RUN(self_terminated_reply_after_a_value_gets_one_line_ending);
    RUN(self_terminated_reply_then_value_is_unchanged);
    RUN(multi_line_reply_keeps_its_own_lines_and_loses_only_the_extra_one);
    RUN(empty_reply_alone_keeps_its_lone_terminator);
    RUN(empty_reply_after_a_self_terminated_one_keeps_its_field);
    RUN(empty_reply_after_a_self_terminated_message_keeps_its_terminator);
    RUN(value_reply_alone_is_unchanged);
    RUN(reply_ending_in_a_bare_lf_keeps_the_terminator);
    RUN(crlf_split_across_two_writes_keeps_the_terminator);
    RUN(binary_reply_ending_in_crlf_bytes_keeps_the_terminator);
    RUN(self_terminated_reply_mid_stream_gets_one_line_ending);
    RUN(self_terminated_reply_then_error_is_unchanged);
    RUN(empty_reply_after_an_error_line_keeps_its_terminator);
    return test_summary();
}
