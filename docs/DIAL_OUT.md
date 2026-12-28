# The board calls a server (draft)

**Status: a proposal.** `DialOut.c` and `Sha256.c` exist and are tested on a computer. They are not in the firmware
image: no project file names them, nothing calls them, and no board has run them. The maintainer decides if and how
this continues.

A person who leaves a board at a far machine needs a computer beside it today, because the board only answers and never
connects. Behind a home or company router, nothing on the internet can reach it. With this change the board opens the
connection itself. [DAQiFi Monitor](https://github.com/daqifi/daqifi-monitor) takes it on a server and collects the
recordings of the SD card as before.

Letters after a claim say how we know it, as `CLAUDE.md` asks: **V** read in the source, **E** measured, **I** inferred.

## The idea

After the login, the connection is an ordinary SCPI client. The same console, the same one-client slot, the same
`SYSTem:STORage:SD:GET`. The server sends commands, and the board answers. Only the direction of the first packet is new,
so no command and no reply changes.

```mermaid
sequenceDiagram
    participant B as Board
    participant S as Server
    B->>S: TCP and TLS, port 443
    B->>S: GET /link/board, Upgrade: daqifi-scpi
    S->>B: 101 Switching Protocols
    S->>B: DAQIFI-LINK 1 (server nonce)
    B->>S: (serial) (board nonce) (proof of the board)
    S->>B: OK (proof of the server)
    S->>B: *IDN?
    B->>S: DAQiFi,Nq1,…
```

The HTTP request at the start lets the server share port 443 with a web page. There is no WebSocket framing: it would
make the board mask each byte it sends and would need a second path beside the console.

## The login

- The key has 256 bits. The server makes it, and the user sends it to the board once over USB. It never crosses the network.
- A proof is `HMAC-SHA256(key, "DAQIFI-LINK 1 <side> <serial> <server nonce> <board nonce>")` in lowercase hex. `<side>` is
  `board` or `server`, so a proof can't be sent back to its maker. Nonces have 16 bytes.
- The board runs no command before the server has proved the key.
- Issue #1606 plans the same kind of login for the whole WiFi port. Both should become one protocol. If #1606 is built
  first, this file follows it.

The login alone does not protect what follows: someone on the path could read it and add commands. TLS does that. So the
link should refuse to run without TLS, unless the address of the server is a private one.

## TLS in the WiFi module

The WINC1500 has a TLS client, and the vendored driver exposes it (`SOCKET_CONFIG_SSL_ON`, `SO_SSL_SNI`) (V, `socket.h`).
What follows from the driver's comments:

- Without a crypto chip, which the driver calls an ECC math engine, it offers only RSA and DHE-RSA ciphers (V). The server
  therefore needs a certificate with an RSA key and `DHE-RSA-AES128-GCM-SHA256`. nginx can do this. Servers without DHE
  can't, and that includes programs in Go such as Caddy (I, not tried).
- The module checks the name of the server only if `SO_SSL_ENABLE_SNI_VALIDATION` is set, and only against the common name of
  the certificate (V). Some authorities no longer write a common name (I).
- The authorities that it trusts are in the flash of the module. Which ones our boards have is **not known**.
- A name has at most 63 characters (V, `HOSTNAME_MAX_SIZE`).

These four points decide if the plan works. Test them first, on a board, before any other firmware work.

## When the board calls

`DialOut_Step` decides. It runs in the WiFi task and never waits.

| Situation | What it does |
| --- | --- |
| Joined to a network, slot free | Call. One attempt has 45 s for DNS, TCP, TLS and login together. |
| An attempt failed | Wait 5 s, then twice as long each time, up to 5 minutes. Each wait is up to a quarter shorter by chance, so that many boards don't call in the same second. |
| The link ended after more than 60 s | Start again with 5 s. |
| A program in the same network holds the slot | Don't call. If it comes during an attempt, give up the attempt. |
| 4 connections failed in a row | Reset the WiFi module before the next one. |

The last row comes from #383: after about six failed connections the board could not connect out again until it lost power
(E, there). A reset after each failed session cured it (E). A reset takes the board off the network for some seconds, so it
happens only while no client is connected. With a dead server that is about every 20 minutes. If it is too often, find the
real cause of #383 first.

## What is missing in the firmware

| Part | Where | Note |
| --- | --- | --- |
| Settings | a record of its own in the settings flash, `daqifi_settings.h` | Don't add fields to `wifi_manager_settings_t`: older records would change their size. 4 of the 8 pages are in use (V). |
| Command | `SYSTem:COMMunicate:LAN:LINK "host",port,"key"`, with `""` to turn it off, and `LINK?` for the state and the last problem | One new command. Accept the setter over USB only, and never show the key. Needs the wiki row. |
| Random numbers | the hardware generator of the PIC32MZ | `rand()` is not good enough. See the note in #1606. |
| Look up and connect | the WiFi task, `gethostbyname`, `socket`, `connect` | The answers come in the socket callback, on the WINC task. Pass them on with flags, as `gTcpRxPending` does. |
| Socket events | `SocketEventCallback` in `wifi_manager.c` | Claim the events of this socket before the TCP server sees them, as iperf2 and mDNS do. Nothing handles `SOCKET_MSG_CONNECT` for the console today. |
| Hand-over | a sibling of `wifi_tcp_server_AdmitAccepted` | Same critical section and `wifi_tcp_server_PublishAccepted`. Feed the bytes after `used` to the console first. |
| End of the link | `wifi_tcp_server_CloseClientSocket`, `wifi_tcp_server_ClientGone` | Call `DialOut_Closed`. |
| Reset | `wifi_manager_HardReset` | It exists. |

The console closes a client that is silent for 300 s. The Monitor asks once a minute, so the link stays, and so do the
entries in most routers (I).

A `DialOut_t` needs less than 1 KB of RAM. There is no heap and no new task.

## Tests

- `tests/host/test_dial_out.c`: 17 tests of the real source, with published vectors for SHA-256 and HMAC.
- `tests/host/dial_out_client.c` is the same source on the sockets of a computer. With it, the server part of DAQiFi Monitor
  recorded on a simulated board and copied the file byte for byte, and the link came back after a break. It also worked
  through nginx with TLS 1.2 and `DHE-RSA-AES128-GCM-SHA256`, where another program did the TLS (E, 2026-12-28).
- Two proofs with fixed values are in the tests of both repositories, so the two programs can't drift apart unseen.

On a board, in this order: the four TLS questions; 50 failed connections in a row; a link of 24 hours while the SD card
records; the server away for a day; a second program in the same network.

## Decisions for the maintainer

1. Is a program in the same network refused while the board is linked? Today it is, because there is one slot. The draft
   keeps that. The other choice is a second slot, which needs RAM and a second console.
2. Is TLS required for every address, or may a private address do without? The draft expects the second.
3. Does this wait for the login of #1606, or go first with the same proof?
