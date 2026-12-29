#ifndef _WIFI_TCP_SERVER_H    /* Guard against multiple inclusion */
#define _WIFI_TCP_SERVER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "configuration.h"
#include "definitions.h"
#include "libraries/microrl/src/microrl.h"
#include "libraries/scpi/libscpi/inc/scpi/scpi.h"
#include "Util/CircularBuffer.h"
#include "wdrv_winc_client_api.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_MAX_CLIENT 1
#define WIFI_RBUFFER_SIZE ((SOCKET_BUFFER_MAX_LENGTH/2)-1)
#define WIFI_WBUFFER_SIZE SOCKET_BUFFER_MAX_LENGTH  // Use full WINC1500 buffer capacity (1400 bytes)
#define WIFI_CIRCULAR_BUFF_SIZE SOCKET_BUFFER_MAX_LENGTH*10

// Max simultaneous m2m_send packets queued at WINC.  hif_send is synchronous
// (writes to WINC SPI before returning), so our local writeBuffer is free
// right after send() returns — the only constraint is WINC's internal HIF
// queue depth.  Microchip's reference iperf uses 2 for UDP TX queue.
// Empirically N=3 lifts 1-channel WiFi PB ceiling from ~14 kHz → ~17 kHz on
// Tesla AP (no further gain at N=4); the previous N=2 was the WiFi
// pipelining bottleneck.  Multi-channel ceilings (8ch+) are unchanged
// because they're sample-queue-limited upstream of WiFi.
#define WIFI_TCP_MAX_IN_FLIGHT 4

/**
 * Data for a particular TCP client
 */
typedef struct s_tcpClientContext
{
    /** #1073: volatile, like connGeneration -- the pair is published by
     *  wifi_tcp_server_PublishAccepted and read by wifi_tcp_server_ConnIsCurrent
     *  in a fixed order across tasks, and the compiler must keep that order. */
    volatile SOCKET clientSocket;
    /** Client read buffer */
    uint8_t readBuffer[WIFI_RBUFFER_SIZE+1];

    /** The current length of the read buffer */
    size_t readBufferLength;

    /** Client write buffer */
    uint8_t writeBuffer[WIFI_WBUFFER_SIZE+1];

    /** The current length of the write buffer */
    size_t writeBufferLength;

    CircularBuf_t wCirbuf;
    SemaphoreHandle_t wMutex;
    
    /** The Microrl console */
    microrl_t console;

    /** The associated SCPI context */
    scpi_t scpiContext;
    
    /** Count of m2m_send calls queued at WINC, decremented by SOCKET_MSG_SEND
     *  callback.  Caps at WIFI_TCP_MAX_IN_FLIGHT.  Replaces the prior
     *  `bool tcpSendPending` (which capped at 1).  Updated under
     *  taskENTER_CRITICAL — concurrent writers are streaming_Task (priority 6)
     *  and WDRV_WINC_Tasks (DRV_WIFI_WINC_RTOS_TASK_PRIORITY, currently 1 per
     *  PR #492 — formerly 2).  Reference the macro rather than hard-coding to
     *  avoid stale comment drift if priority changes again. */
    volatile uint8_t tcpInFlight;

    /** #437: pending CircularBuf_Reset deferred from a context that
     *  couldn't acquire wMutex (notably WINC driver task running
     *  CloseClientSocket from SocketEventCallback).  Drained by the
     *  next wMutex holder before its operation, ensuring the reset
     *  happens under lock without ever blocking the WINC driver task. */
    volatile bool pendingBufferReset;

    /** Bytes handed to radio send() successfully (64-bit for long sessions) */
    uint64_t wifiTcpBytesSent;
    /** Bytes confirmed by radio send callback (64-bit for long sessions) */
    uint64_t wifiTcpBytesConfirmed;
    /** Radio send errors (negative sentBytes in callback — real failures) */
    uint32_t wifiTcpSendErrors;
    /** Partial sends (callback confirmed fewer bytes than requested).  #500: an
     *  elevated band around 23-26 KB/s of WIRE BYTE RATE is EXPECTED — it keys
     *  on byte rate rather than sample rate (1xT1 @ 2250 Hz and 5xT1 @ 1250 Hz
     *  peak together), is near-zero below ~22 KB/s and low again by ~33 KB/s,
     *  and is not circular-buffer-size dependent.  **#935/#956: this counter is
     *  NOT a loss indicator — it is inflated by a send-completion ring-pairing
     *  defect** (see wifiPartialBytesMissing below and #956 for the mechanism),
     *  which is also why the band is byte-rate-keyed: the pairing only shows up
     *  when consecutive send lengths differ, which peaks mid-band and vanishes
     *  once sends saturate to a constant 1400 B above it.  Treat a rise as a
     *  diagnostic-counter artifact, not stream damage, until #956 lands.  See
     *  docs/STREAMING_AND_ADC.md, "WiFi characterization — lessons that survive".
     *
     *  #956 STATUS: the two producer-side pairing defects it named are now
     *  closed in source (the unlocked cap check moved into TcpServerFlush; the
     *  two SCPI sites no longer reset the live ring AT ALL -- see
     *  SCPI_ClearStreamStats for why resetting both halves is worse than
     *  resetting neither, and why only socket teardown may reset a live ring).  The caution above is deliberately LEFT
     *  STANDING rather than replaced: the band has not been re-measured on
     *  fixed firmware, and two things #956 did NOT fix still detach this
     *  counter from real loss — the Sent/Confirmed reset asymmetry documented
     *  on wifiPartialBytesMissing below, and the never-retried short send.
     *  Re-measure before promoting a rise here to evidence of loss. */
    uint32_t wifiTcpPartialSends;
    /** #367 diagnostics: cumulative byte shortfall (sendSize - sentBytes) across
     *  all partial sends, summed only where the difference is positive
     *  (wifi_tcp_server_SendCompleted's `<` test at the increment site silently discards the
     *  negative direction).  **#935/#956: this is NOT a permanent-loss counter.**
     *  It assumes `inflightSizes[inflightTail]` (popped in SOCKET_MSG_SEND)
     *  always belongs to the completion currently firing; #956 documents two
     *  independently-verified ways that pairing breaks (an unlocked
     *  WIFI_TCP_MAX_IN_FLIGHT check racing the ring push in TcpServerFlush, and
     *  SYST:STR:START / SYST:STR:STATS:CLEar zeroing the ring without
     *  tcpInFlight — the missed twin of #519's ResetInflightRing fix). When
     *  mis-paired, this field sums the positive half of a length difference
     *  between two UNRELATED sends and the matching negative half is discarded,
     *  so it grows with no byte actually lost.  The counter that DOES bound
     *  real un-confirmed payload is wifiTcpBytesSent - wifiTcpBytesConfirmed.
     *  That difference ALREADY INCLUDES payload still in flight -- BytesSent is
     *  incremented when the send is issued and BytesConfirmed only when the
     *  completion fires -- so do not add the in-flight amount to it again.
     *  Outstanding payload is NOMINALLY bounded by WIFI_TCP_MAX_IN_FLIGHT *
     *  WIFI_WBUFFER_SIZE = 5600 B, but that is design intent, NOT a guaranteed
     *  ceiling: TransmitBufferedData() tests tcpInFlight BEFORE taking the
     *  mutex while TcpServerFlush() increments it inside a later critical
     *  section, so two producers can pass the same check at 3 and both
     *  increment -- the same unlocked cap that mis-pairs the ring (#956).  So a
     *  difference under that figure is CONSISTENT WITH zero loss, not proof of
     *  it; the reading the race cannot inflate is one taken after outstanding
     *  completions have drained.
     *
     *  PRECONDITION, and it is stronger than "no reset in the window".  THE
     *  ABSOLUTE TOTALS ARE VALID ONLY SINCE A RESET TAKEN WITH NOTHING IN
     *  FLIGHT (tcpInFlight == 0).
     *
     *  SYST:STR:START and SYST:STR:STATS:CLEar zero BytesSent and
     *  BytesConfirmed WITHOUT draining outstanding sends (SCPIInterface.c) --
     *  the same reset asymmetry #956 names for the ring, applied to these two
     *  counters.  A completion landing after such a reset adds to Confirmed
     *  while its Sent contribution was erased, and NOTHING EVER PUTS IT BACK:
     *  BytesSent is written in exactly three places, the += at flush and the
     *  two resets.  The offset is PERMANENT for the rest of the session, so a
     *  later drain does not repair it and a later reset-free window inherits
     *  it.
     *
     *  Both directions of that offset are bad, and the SILENT one is the
     *  likelier hazard.  Confirmed > Sent makes the difference negative, and
     *  since both are uint64_t an unsigned subtraction WRAPS to ~1.8e19,
     *  which reads as catastrophic loss.  But the offset can equally CANCEL a
     *  real loss: 100 B sent, CLEar before its completion, drain (Sent=0,
     *  Confirmed=100), then a clean window of 1400 issued and 1300 confirmed
     *  leaves Sent == Confirmed == 1400 with 100 bytes genuinely gone.  That
     *  reads as zero loss and satisfies "no reset in this window".
     *
     *  BEFORE #956 it was invisible in the partial counters too, and that half
     *  NO LONGER HOLDS.  The old claim, stated so it is withdrawn rather than
     *  quietly swapped: CLEar zeroed the ring, so the popped sendSize was 0,
     *  the `sendSize > 0` guard below suppressed the partial-send flag, and
     *  only Confirmed moved.
     *
     *  #956 stopped CLEar touching the ring at all, so a completion landing
     *  after a mid-flight CLEar pops its ORIGINAL sendSize and a genuine short
     *  send increments wifiTcpPartialSends and this field normally.  Concretely:
     *  issue 1400 B, CLEar while it is outstanding, then a 1300 B completion
     *  now yields PartialSends 1 and PartialBytesMissing 100, where it
     *  previously yielded 0 and 0.
     *
     *  The old sentence was also wrong in a second way once wifiTcpOverBytesExtra
     *  existed: its arm below is deliberately UNGUARDED on sendSize, so even a
     *  sendSize == 0 pop moved that counter.  "Only Confirmed moves" failed
     *  either way.
     *
     *  The Sent/Confirmed offset described above is a DIFFERENT pair of counters
     *  with its own reset sites, is untouched by #956, and remains exactly as
     *  silent as described.  Do not read the partial counters as blind after a
     *  clear on post-#956 firmware.
     *
     *  WHAT IS SAFE: a DELTA between two drained snapshots inside one
     *  uncontaminated epoch.  To re-establish one, reset with the ring
     *  drained.
     *
     *  SEPARATELY, and NOT fixed by #956: a genuine short send is never
     *  retried.  TcpServerFlush zeroes writeBufferLength immediately after a
     *  successful send(), and no resend path exists -- so bytes the WINC did
     *  not accept are gone whatever the ring pairing does.  That is a second,
     *  independent risk source; do not let the ring-pairing story absorb it.
     *
     *  #935 measured 187 B and 190 B in two
     *  independent bench runs (~0.016-0.017% of bytes sent), far inside that
     *  figure and far below this field's reading in the same run.  Until #956
     *  lands, do not cite a rise here as evidence of lost stream bytes.
     *
     *  #956 STATUS: its two producer-side defects are fixed (see
     *  wifiTcpPartialSends above), and the new wifiTcpOverBytesExtra below now
     *  counts the negative half this field discards, so
     *  BytesSent - BytesConfirmed == PartialBytesMissing - OverBytesExtra is
     *  checkable rather than merely hoped for -- but ONLY CONDITIONALLY.  An
     *  errored completion, or a client teardown with sends outstanding, leaves
     *  a permanent positive difference that no pairing fault caused, so the
     *  identity is exact only with WifiTcpSendErrors == 0, no teardown inside
     *  the epoch, and a drained snapshot.  The full statement and the bound
     *  that still holds when errors are non-zero are on wifiTcpOverBytesExtra
     *  below.  An earlier revision of this sentence stated the identity
     *  unconditionally, which was false (PR #1024's own pre-merge audit).
     *  This status paragraph supersedes
     *  EXACTLY ONE claim above -- the partial-counter blindness after a CLEar,
     *  corrected in place two paragraphs up -- and nothing else.  An earlier
     *  revision of this line reaffirmed everything above unchanged, which was
     *  false once the ring stopped being reset.  Still standing and NOT
     *  superseded: the epoch precondition, the permanent Sent/Confirmed offset a
     *  reset taken with sends outstanding leaves behind, the two directions that
     *  offset can take, and the independent never-retried short send (now filed
     *  as #1041).  Nothing here has been re-measured on fixed firmware. */
    uint32_t wifiPartialBytesMissing;
    /** #956: the OPPOSITE direction of wifiPartialBytesMissing — cumulative
     *  (sentBytes - sendSize) where the completion confirms MORE bytes than the
     *  popped ring slot claims were sent.  Arithmetically impossible when the
     *  pairing is correct, so any non-zero reading is direct evidence that a
     *  completion was matched to the wrong slot (or to no slot at all, which is
     *  the sendSize == 0 case left deliberately UNGUARDED below).
     *
     *  Counting both directions is what restores the accounting identity the
     *  one-sided `<` test broke: for a bijection between pushes and pops,
     *  sum(sendSize) over pops equals sum(sendSize) over pushes REGARDLESS of the
     *  order they are paired in, so
     *      wifiTcpBytesSent - wifiTcpBytesConfirmed
     *          == wifiPartialBytesMissing - wifiTcpOverBytesExtra
     *  holds even under a permuted ring — it is only the discarded negative half
     *  that made a mis-pair look like loss.  Reset alongside
     *  wifiPartialBytesMissing (same epoch, or the identity is meaningless).
     *
     *  CORRECTION: the paragraph above states the identity with no conditions.
     *  That is false (PR #1024's own pre-merge audit), and it is withdrawn here
     *  rather than quietly reworded.  The bijection argument is sound, but it
     *  covers only the pops that REACH these counters, and two kinds of push
     *  never do:
     *    - An ERRORED completion (sentBytes < 0).  SOCKET_MSG_SEND pops its
     *      slot BEFORE testing the sign, then only increments
     *      wifiTcpSendErrors.  The popped sendSize is added to none of
     *      Confirmed, this field or wifiPartialBytesMissing, although its push
     *      already added it to Sent (V, wifi_tcp_server_SendCompleted's
     *      else-arm).
     *    - A send OUTSTANDING AT CLIENT TEARDOWN.  The three teardown sites zero
     *      tcpInFlight and the ring but not Sent (wifi_tcp_server.c).  The WINC
     *      driver then discards any later completion for the closed session:
     *      shutdown() memsets the socket entry, and the SOCKET_CMD_SEND reply
     *      path forwards only a matching u16SessionID (V, socket.c).  So no pop
     *      ever answers that push.
     *  With the ring intact (no overrun and no desyncing reset, which are the
     *  faults this identity exists to expose), inside one epoch begun by a
     *  reset with nothing in flight, the relation is exactly:
     *      (Sent - Confirmed) - (PartialBytesMissing - OverBytesExtra)
     *          ==   bytes still in flight
     *             + sendSize of every errored completion's popped slot
     *             + sendSize of every slot a teardown discarded
     *  Every term is >= 0.  No errored completion contributes more than
     *  WIFI_WBUFFER_SIZE, because TcpServerFlush clamps writeBufferLength to
     *  it before the push (V).  So, for a DRAINED snapshot from an epoch with
     *  no client teardown:
     *    - WifiTcpSendErrors == 0:     the identity must hold exactly.
     *    - WifiTcpSendErrors == E > 0: the difference must lie in
     *                                  [0, E * WIFI_WBUFFER_SIZE].
     *  A difference outside that range is a fault whatever E is.  A difference
     *  inside it with E > 0 is INCONCLUSIVE, because no counter records the
     *  errored bytes themselves.
     *  Charging an errored send to wifiPartialBytesMissing was considered and
     *  NOT done, for two reasons.  It would make the identity exact for errors
     *  only, since teardown would still break it.  And it would redefine that
     *  counter partway through the #367/#935 measurement history. */
    uint32_t wifiTcpOverBytesExtra;
    /** #371 diagnostics: count of wifi_tcp_server_WriteBuffer calls that returned 0
     *  because the circular buffer didn't have enough free space.  Streaming task
     *  charges the same packet to wifiDroppedBytes; if these don't match the
     *  per-call mismatch is a bug in the silent-loss path. */
    uint32_t wifiWriteBufferRejectedCalls;
    uint32_t wifiWriteBufferRejectedBytes;
    /** FIFO ring of in-flight send sizes — one slot per concurrent send.
     *  Producer (TcpServerFlush) writes at inflightHead, consumer (SOCKET_MSG_SEND
     *  callback) reads at inflightTail.  Both indices wrap mod WIFI_TCP_MAX_IN_FLIGHT.
     *  Replaces the prior scalar `lastSendSize` which raced under N>1 concurrent sends. */
    volatile uint16_t inflightSizes[WIFI_TCP_MAX_IN_FLIGHT];
    volatile uint8_t inflightHead;
    volatile uint8_t inflightTail;

    /** #1492: sends accepted by the WINC, and completions that confirmed at
     *  least one byte. Event counts, not statistics: SYST:STR:STATS:CLEar
     *  leaves them alone, and a reader compares two readings for change, so
     *  wrapping is harmless. Written under taskENTER_CRITICAL with tcpInFlight
     *  (TcpServerFlush, wifi_tcp_server_SendCompleted); read through
     *  wifi_tcp_server_GetSendProgress. */
    uint32_t sendsHanded;
    uint32_t sendsConfirmed;

    /** #956: flush attempts refused by TcpServerFlush's own authoritative
     *  WIFI_TCP_MAX_IN_FLIGHT check, taken under taskENTER_CRITICAL.
     *
     *  READ IT AS A COUNT OF PREVENTED RING OVERRUNS, NOT OF RESIDUAL ONES.
     *  Each increment is one attempt that the OLD code would have let through —
     *  the callers' cap checks were unlocked reads taken before wMutex, so a
     *  producer could pass at 3, queue on wMutex behind another producer that
     *  pushed to 4, and then push a 5th onto a 4-slot ring.  That attempt is now
     *  refused instead: the bytes stay in wCirbuf and the next drain retries
     *  them, exactly as SOCK_ERR_BUFFER_FULL already behaves.
     *
     *  So NON-ZERO UNDER WIFI STREAMING LOAD IS EXPECTED and is not a fault —
     *  it measures producer contention at the cap.  It should read 0 on an idle
     *  or control-only channel, where the ring never fills.  What WOULD be a
     *  finding is this counter rising while the ring is provably not full, or a
     *  ratio to WifiTcpBytesSent large enough to mean sends are being deferred
     *  often enough to cost throughput. */
    uint32_t wifiTcpInflightOverflow;

    /** #599: monotonically-increasing accepted-connection counter.  Bumped
     *  once per SOCKET_MSG_ACCEPT that installs a client (single writer:
     *  SocketEventCallback on the WINC driver task — same pattern as
     *  acceptRefused/acceptFails, so a plain ++ is safe; the 32-bit read is
     *  atomic).  Lets an in-flight async SD GET/LIST reply verify it still
     *  targets the connection that issued it, so a later client inheriting
     *  the single slot can never receive it. */
    volatile uint32_t connGeneration;

    /** #1492: the WINC driver's session ID for clientSocket. Stored at
     *  PublishAccepted, before the generation and the socket. Never 0 while a
     *  client holds the slot. An addition to connGeneration, not a
     *  replacement: the driver's count restarts at socketInit. */
    volatile uint16_t sessionId;

    /** #663: tick of the last RX or TX activity on this connection. Stamped at
     *  ACCEPT, on every SOCKET_MSG_RECV, and on every successful send(). The
     *  console idle-timeout watchdog (wifi_manager) closes a client that has
     *  had no RX *or* TX for the configured deadline — the connect-and-never-
     *  send DoS. Because a streaming client is continuously TX-active it is
     *  never idle by this definition, so streaming is never torn down. */
    volatile TickType_t lastActivityTick;

    /** #663 health counter: connections closed by the idle-timeout watchdog
     *  (single writer: app_WifiTask ProcessState). Sibling of acceptRefused/
     *  acceptFails for #560-style listener observability. */
    uint32_t idleClosed;
} wifi_tcp_server_clientContext_t;

/**
 * Tracks TCP Server Data
 */
typedef struct s_tcpServerContext
{
    //TcpServerState state;

    SOCKET serverSocket;

    wifi_tcp_server_clientContext_t client;

    /* #560/#475 listener-health observability (Opt 0).  uint32_t counters
     * surfaced in SYST:STReam:STATS? (read there under taskENTER_CRITICAL).
     * They PERSIST across streaming sessions (deliberately NOT reset at stream
     * start) so the slow PATH-1 listen-slot leak stays visible cross-session;
     * zeroed at boot (wifi_manager_BootInit memset) and on operator STATS:CLEar.
     *
     * Writer model / atomicity (PIC32MZ):
     *  - socketOpenFails is written from TWO tasks: wifi_tcp_server_OpenSocket()
     *    on app_WifiTask (pri 2) AND SocketEventCallback()'s SOCKET_MSG_BIND
     *    handler on the WINC driver task lWDRV_WINC_Tasks (pri 1).  Cross-task
     *    RMW → guarded by taskENTER_CRITICAL at every write site (matches the
     *    team pattern in #223/#451).
     *  - listenFails / acceptFails / acceptRefused are written ONLY from
     *    SocketEventCallback (single task) — plain ++ is safe; the 32-bit read
     *    is atomic and the SCPI reader's critical section keeps the snapshot
     *    coherent.
     *  - clientForceClosed: #1790 closes of an adopted connection, written
     *    from SocketEventCallback inside a critical section (STATS:CLEar
     *    zeroes it from the SCPI task).
     *  - listenReopens / listenHardResets: self-heal action counts,
     *    single-writer (0 until Opt 2/3 land). */
    uint32_t socketOpenFails;   /* socket()/bind() HIF-send failure in OpenSocket — nonzero = WINC TCP-table exhaustion (the H2 smoking gun). CROSS-TASK: guard with taskENTER_CRITICAL */
    uint32_t listenFails;       /* SOCKET_MSG_LISTEN reported status != 0 (single-writer: SocketEventCallback) */
    uint32_t acceptFails;       /* SOCKET_MSG_ACCEPT arrived with a NULL message (single-writer: SocketEventCallback) */
    uint32_t acceptRefused;     /* one-client policy refused a 2nd connect — climbing = PATH-2 zombie churn (single-writer: SocketEventCallback) */
    uint32_t acceptAdopted;     /* #1428: accept reused the held number and adopted it (#1410) (single-writer: SocketEventCallback) */
    uint32_t adoptLatchedAbortSkips; /* #1418: an adopted client's first CONN_ABORTED skipped as its predecessor's (writer: SocketEventCallback, critical section) */
    uint32_t clientForceClosed; /* #1790: an adopted connection closed -- the old client's data came first, or a receive was pending at the accept (writer: SocketEventCallback, critical section) */
    uint32_t listenReopens;     /* self-heal: host re-listen count (0 until Opt 2) */
    uint32_t listenHardResets;  /* self-heal: WINC HardReset escalations (0 until Opt 3) */
} wifi_tcp_server_context_t;

/**
 * Resize the WiFi TCP circular write buffer.
 * Must only be called when streaming is stopped (no data in flight).
 * @param newSize New buffer size in bytes (minimum WIFI_WBUFFER_SIZE)
 * @return true if resized, false if failed or same size
 */
bool wifi_tcp_server_ResizeWriteBuffer(uint32_t newSize);

/** Queue bytes to the TCP client write buffer (drained by WifiTask).
 *  Returns bytes accepted (0 = buffer full or no client - see #371 counters). */
size_t wifi_tcp_server_WriteBuffer(const char* data, size_t len);

/**
 * #1073: as wifi_tcp_server_WriteBuffer, but only while the connection of
 * `generation` holds the slot, checked under the write mutex so that nothing
 * queued here for a closed connection can reach the client accepted after it.
 * Returns 0 once that connection is gone. For output that belongs to one
 * connection (command replies, echo, SD GET/LIST replies); the device-wide
 * stream keeps wifi_tcp_server_WriteBuffer.
 */
size_t wifi_tcp_server_WriteBufferFor(uint32_t generation, const char* data, size_t len);

/**
 * #1492: the device-wide stream writer. Unbound (the default), it is
 * wifi_tcp_server_WriteBuffer: the stream goes to whichever client holds the
 * slot. Bound with wifi_tcp_server_BindStream, it is
 * wifi_tcp_server_WriteBufferFor that generation: a stream that belongs to one
 * connection -- a SYSTem:STReam:WIFI:FINd? sweep a TCP client issued -- is
 * refused once its issuer is gone, and what was queued before is not sent to a
 * client the host has accepted since (TcpServerFlush). NOT COVERED: sends made
 * before the host has processed the accept of a number the WINC already reused.
 * The chip delivers them to the NEW client despite their old session ID: 55-121
 * bytes in 8 of 8 tries on a delay image, 6-10 ms after it connected (3 timed).
 */
size_t wifi_tcp_server_WriteStream(const char* data, size_t len);

/** #1492: bind the stream to `generation` until wifi_tcp_server_UnbindStream.
 *  Call only while no stream is running (the binder holds the session claim),
 *  so the streaming task never sees the pair change under a write. */
void wifi_tcp_server_BindStream(uint32_t generation);

/** #1492: release wifi_tcp_server_BindStream; the stream is device-wide again. */
void wifi_tcp_server_UnbindStream(void);

/** #1492: is the link delivering? One consistent snapshot of sends handed to
 *  the WINC, completions that confirmed at least one byte, and sends still in
 *  flight. A client that left with a command pending is not reported as a
 *  disconnect (no receive is armed until that command runs), but its sends
 *  stop being confirmed: they fail, or, if it merely stopped reading, they
 *  stay in flight. */
typedef struct {
    uint32_t handed;
    uint32_t confirmed;
    uint8_t  inFlight;
} wifi_tcp_server_sendProgress_t;
void wifi_tcp_server_GetSendProgress(wifi_tcp_server_sendProgress_t* out);

/** #598: true when the given SCPI context is the WiFi TCP console's. */
bool wifi_tcp_server_ContextIsTcp(const scpi_t* context);

/** #599/#1073: generation of the connection that ISSUED the TCP command now
 *  executing (0 before any TCP chunk has run).  Captured at SD GET/LIST time
 *  to bind an async reply.  Not the current connection: since #1073 the
 *  issuer can be closed mid-line and a new client accepted while the rest of
 *  its line runs, and a capture of the new generation would hand the issuer's
 *  reply to the new client.  Only meaningful from a TCP SCPI callback. */
uint32_t wifi_tcp_server_GetIssuerGeneration(void);

/** #599: true only if a client is currently connected AND its generation
 *  equals `generation` — i.e. the originating connection still owns the
 *  single TCP slot.  False after that client disconnects, or once a
 *  different client has taken the slot.  Backpressure (buffer full while the
 *  same client stays connected) does NOT flip this false. */
bool wifi_tcp_server_ConnIsCurrent(uint32_t generation);

/**
 * #1073: make `sock` the current client: stamp the idle clock, bump the
 * connection generation, THEN publish the socket. Called only from
 * wifi_tcp_server_AdmitAccepted, once the slot is empty (or emptied by a
 * reused number, #1410). The order is the writer half of the protocol
 * wifi_tcp_server_ConnIsCurrent reads.
 */
void wifi_tcp_server_PublishAccepted(SOCKET sock);

/**
 * #1410: the one-client admission decision for a socket the WINC just
 * accepted. Returns true when `sock` now owns the slot (published), false
 * when it was refused (shut down, counted in acceptRefused) or, after an
 * adoption, closed by #1790 (shut down, counted in clientForceClosed).
 *
 *  - slot empty: publish `sock`.
 *  - slot held by a DIFFERENT number: refuse `sock`, as before (#452).
 *  - slot held by the SAME number: the WINC only hands out a number it has
 *    freed, so the held connection is already gone at the chip. Forget it
 *    WITHOUT shutdown() -- that would close `sock`, the new connection, at the
 *    WINC, and memset the entry we are about to use -- reset the client
 *    buffers, and publish `sock`. Refusing here held the slot, with no live
 *    client, until the idle watchdog (#1410: 6/6 holds, 0/11 otherwise).
 *    #1790: if a receive was still outstanding at the module for the old
 *    connection, close `sock` instead of publishing it (see the .c).
 *
 * Called only from SocketEventCallback (the accept handler), which is the
 * single writer of acceptRefused and connGeneration.
 */
bool wifi_tcp_server_AdmitAccepted(SOCKET sock);

/**
 * #1428 r4: ask the WINC task to re-arm the client receive for `generation`.
 * Called from WifiTask (ProcessReceivedBuff). One slot; a later request
 * overwrites an earlier one.
 */
void wifi_tcp_server_RequestRearm(uint32_t generation);

/** #1428 r4: true while a re-arm request waits (WincIdleGate: do not pace). */
bool wifi_tcp_server_RearmPending(void);

/**
 * #1428 r4: take the pending re-arm, if any, and recv() on the client socket
 * if `generation` is still current. Called ONLY from the WINC task loop
 * (lWDRV_WINC_Tasks, after WDRV_WINC_Tasks) -- with the accept-path arm in
 * SocketEventCallback, the only callers of recv() on the client socket.
 * #1733: a refused recv() (SOCK_ERR_BUFFER_FULL) is tried again every
 * REARM_RETRY_MS while the client is current; REARM_MAX_TRIES refusals in a
 * row close it, and any success or fresh request resets the count. Any other
 * failure closes the client at once.
 */
void wifi_tcp_server_ServiceRearm(void);

/**
 * #1418: true, at most once per adoption, for an adopted client's first
 * receive reply with SOCK_ERR_CONN_ABORTED before any data, when the previous
 * connection had no receive outstanding at the WiFi module. The caller then
 * re-arms recv() instead of closing. Every other reply returns false and
 * disarms. WINC task only (SocketEventCallback).
 */
bool wifi_tcp_server_TakeAdoptedLatchedAbort(SOCKET sock, int16_t status);

/**
 * #1407: the WiFi module reported `sock` ended (SOCK_ERR_CONN_ABORTED). Frees
 * the client slot like CloseClientSocket, but sends the module no close: it may
 * already have given the number to the next client. WINC task only.
 */
void wifi_tcp_server_ClientGone(SOCKET sock);

/** #1418: the client delivered data; any later error is its own.
 *  WINC task only (SocketEventCallback). */
void wifi_tcp_server_NoteRecvData(void);

/** #1790: true, at most once per adoption, when an adopted client's first
 *  receive reply is data while the #1418 skip is armed: the old client's
 *  unread commands. The client has then been closed (counted in
 *  clientForceClosed), and the caller must drop the data unprocessed.
 *  WINC task only (SocketEventCallback). */
bool wifi_tcp_server_TakeAdoptedLeftoverData(SOCKET sock);

/** #1428: STATS:CLEar's reset of the WINC driver's session-discard count. */
void wifi_tcp_server_ClearRecvSessionDiscards(void);

/**
 * #1223: first half of a WiFi TX ring swap.  Takes the write-ring mutex and
 * moves the bytes still queued in the ring into a staging area outside the
 * streaming pool, then RETURNS WITH THE MUTEX HELD.  Call it while the old
 * pool slice is still intact -- after StreamingBufferPool_Partition, before
 * any other subsystem is pointed at its new slice -- and follow it, in the same
 * task and with no return in between, with wifi_tcp_server_SetWriteBuffer,
 * which releases the mutex.  Until then every TCP writer blocks.
 */
void wifi_tcp_server_BeginWriteBufferSwap(void);

/**
 * Swap the WiFi TCP circular write buffer to pool-managed memory.
 * Output queued before the swap is re-queued in the new ring ahead of anything
 * written later (#1223); whatever does not fit is counted in a LOG_E.  Queued
 * output of a connection that closed during the swap is discarded.  Completes
 * a swap opened by wifi_tcp_server_BeginWriteBufferSwap; called alone, it opens
 * one itself.  Called by PrepareStreamingBuffers after partitioning.
 * @param buf Pointer to buffer memory (must remain valid)
 * @param size Buffer size in bytes
 */
void wifi_tcp_server_SetWriteBuffer(uint8_t* buf, uint32_t size);

/**
 * #1727: the TCP write ring's current region (base, and its size in *pSize),
 * for the evacuation before the coherent pool is reset and for
 * SYSTem:MEMory:FREE?.  NULL, size 0, before the server is initialized.
 */
const uint8_t* wifi_tcp_server_WriteBufferRegion(uint32_t* pSize);

/**
 * #1727: the TCP write ring's capacity in bytes, lock-free, for the streaming
 * hot path. Not the streaming pool's WiFi slice: the WiFi-only text layout
 * keeps the ring in the coherent pool and leaves that slice at 1,400 B.
 * Before the server is initialized it is that slice, the ring Initialize
 * will install, never 0.
 */
uint32_t wifi_tcp_server_WriteBufferSize(void);

/**
 * True when a TCP client is currently connected (socket open).
 * Used by the WINC idle-gate (#331) to skip pacing when the control
 * plane is in use.
 */
bool wifi_tcp_server_HasActiveClient(void);


/**
 * Returns the current count of bytes sitting in the WiFi TCP write
 * circular buffer (queued for send() but not yet drained).
 * Used by Streaming_Stop to capture session-end "tail" bytes for the
 * #367 accounting reconciliation. Returns 0 if not initialized.
 */
uint32_t wifi_tcp_server_GetCircularBufferAvailable(void);

/**
 * #1279: bytes queued in the TCP write circular buffer that a write-buffer
 * swap would have to stage (and may drop, #1223), read under wMutex. 0 when no
 * client is connected (those bytes are undeliverable and the close path
 * discards them anyway).
 */
uint32_t wifi_tcp_server_PendingWriteBytes(void);

/**
 * Drain one chunk of the TCP write circular buffer to send(). Called each
 * WifiTask loop, from the SOCKET_MSG_SEND chain and by producers; #1279's idle
 * re-partition calls it on WifiTask to send a TCP command's own queued replies
 * before discarding the ring.
 */
bool wifi_tcp_server_TransmitBufferedData(void);

/**
 * #1388: account one SOCKET_MSG_SEND completion for the client socket, then
 * re-arm the drain.  wifi_manager's socket callback calls it, and only for the
 * client's own socket.  `sentBytes` is the WINC's s16SentBytes: < 0 is a send
 * error.
 *
 * The in-flight decrement and the Confirmed / error accounting happen in ONE
 * critical section.  They used to be two, with the re-arm between them, and a
 * STATS? snapshot taken in that gap saw the send neither in flight nor
 * confirmed: a drained-looking reading with Sent > Confirmed.
 */
void wifi_tcp_server_SendCompleted(int16_t sentBytes);

/**
 * #1388: one consistent reading of the TCP send path and the listener
 * counters, for SYST:STReam:STATS?.  See wifi_tcp_server_GetStats.
 */
typedef struct {
    uint64_t bytesSent;          /* wifiTcpBytesSent */
    uint64_t bytesConfirmed;     /* wifiTcpBytesConfirmed */
    uint32_t inFlight;           /* tcpInFlight: sends the WINC still owes a completion for */
    uint32_t sendErrors;
    uint32_t partialSends;
    uint32_t partialMissing;
    uint32_t overBytesExtra;
    uint32_t inflightOverflow;
    uint32_t rejectedCalls;
    uint32_t rejectedBytes;
    uint32_t cirbufProduced;
    uint32_t cirbufConsumed;
    uint32_t cirbufBufSize;
    uint32_t socketOpenFails;
    uint32_t listenFails;
    uint32_t acceptFails;
    uint32_t acceptRefused;
    uint32_t acceptAdopted;        /* #1428 */
    uint32_t adoptLatchedAbortSkips;  /* #1418 */
    uint32_t recvSessionDiscards;  /* #1428: RECV replies the WINC driver discarded on a session mismatch */
    uint32_t clientForceClosed;    /* #1790: adopted connections closed */
    uint32_t listenReopens;
    uint32_t listenHardResets;
    uint32_t listenState;        /* 0 = closed, 1 = open */
    uint32_t idleClosed;
} wifi_tcp_server_stats_t;

/**
 * #1388: fill `out` (all zero before the server is initialised).
 *
 * Every field is read in ONE critical section, taken while holding wMutex.
 * The lock is what makes `inFlight == 0 && cirbufProduced == cirbufConsumed`
 * mean that the send path holds no byte:
 *   - every byte queued for the client is in the ring (produced - consumed),
 *     in the WINC awaiting a completion (inFlight), or, only during a
 *     write-buffer swap, parked in the swap's staging buffer, which neither
 *     count sees.  The swap holds wMutex from staging to re-queueing, so a
 *     snapshot under wMutex can never fall inside it.
 *   - a send's ring consume follows its in-flight increment, and its
 *     completion's decrement shares a critical section with its Confirmed
 *     update (wifi_tcp_server_SendCompleted), so no snapshot sees a send in
 *     neither place.
 * A reset deferred by a close that could not take wMutex (#437) is applied
 * first, as by every wMutex holder, so a closed connection's discarded bytes
 * do not read as pending.
 *
 * Takes wMutex with no timeout, like wifi_tcp_server_PendingWriteBytes.  Call
 * it only from a task that holds neither wMutex nor any lock a wMutex holder
 * waits for (the swap takes the USB write lock while holding this one).
 */
void wifi_tcp_server_GetStats(wifi_tcp_server_stats_t* out);

    /* Provide C++ Compatibility */
#ifdef __cplusplus
}
#endif

#endif /* _WIFI_TCP_SERVER_H */

/* *****************************************************************************
 End of File
 */
