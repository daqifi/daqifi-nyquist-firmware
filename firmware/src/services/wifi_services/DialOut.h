/**
 * @file DialOut.h
 * @brief The board calls a server, so that no computer is needed beside it.
 *
 * DRAFT, see docs/DIAL_OUT.md. Not part of the firmware image yet: no project
 * file names it, and nothing calls it.
 *
 * This is the part that decides: when to call, what to say, whom to believe
 * and when to try again. It owns no socket. The caller (WifiTask) does what
 * DialOut_Step asks for and reports back. After DIAL_OUT_HAND_OVER the
 * connection is an ordinary SCPI client that happens to have been opened from
 * this side.
 *
 * No heap, no RTOS, no WINC header, so the same source runs on a computer:
 * tests/host/test_dial_out.c, and tests/host/dial_out_client.c, which connects
 * to a real server. All calls must come from one task.
 */
#ifndef DIAL_OUT_H
#define DIAL_OUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DIAL_OUT_KEY_SIZE 32u
#define DIAL_OUT_NONCE_SIZE 16u
/** HOSTNAME_MAX_SIZE of the WINC driver, with the NUL. */
#define DIAL_OUT_HOST_SIZE 64u
#define DIAL_OUT_SERIAL_SIZE 21u        /* 64 bits in decimal, and a NUL */

#define DIAL_OUT_FIRST_WAIT_MS 5000u
#define DIAL_OUT_LONGEST_WAIT_MS 300000u
/** DNS, TCP, TLS and the login together. */
#define DIAL_OUT_ATTEMPT_LIMIT_MS 45000u
/** A link that lived this long was a good one: the waits start again. */
#define DIAL_OUT_GOOD_LINK_MS 60000u
/** #383: about six failed connects in a row left the module unable to connect
 *  until it was reset. Reset it before that. */
#define DIAL_OUT_FAILURES_BEFORE_RESET 4u

typedef enum {
    DIAL_OUT_NOTHING,
    DIAL_OUT_OPEN,          /**< Look the host up and connect. Then DialOut_Connected or DialOut_Closed. */
    DIAL_OUT_SEND,          /**< Send ctx->out[0..outLength). */
    DIAL_OUT_HAND_OVER,     /**< The login is done. Publish the socket as the SCPI client. */
    DIAL_OUT_CLOSE,         /**< Close the socket. The state is already waiting: no DialOut_Closed is needed. */
    DIAL_OUT_RESET_MODULE,  /**< wifi_manager_HardReset, then go on calling DialOut_Step. */
} DialOut_Action;

typedef enum {
    DIAL_OUT_OFF,
    DIAL_OUT_WAITING,
    DIAL_OUT_OPENING,
    DIAL_OUT_UPGRADING,     /**< Asked for the link, reads the answer of the web server */
    DIAL_OUT_GREETED,       /**< Waits for the nonce of the server */
    DIAL_OUT_PROVING,       /**< Sent our proof, waits for the proof of the server */
    DIAL_OUT_LINKED,
} DialOut_State;

typedef enum {
    DIAL_OUT_OK,
    DIAL_OUT_NO_CONNECTION,
    DIAL_OUT_TIMEOUT,
    DIAL_OUT_NOT_A_MONITOR, /**< Something answered, and not in this protocol */
    DIAL_OUT_WRONG_KEY,     /**< The server does not have our key, or refused ours */
    DIAL_OUT_NO_RANDOM,     /**< Without a fresh nonce there is no login */
} DialOut_Problem;

/** Fill data[0..len) from the hardware random number generator. False if it can't. */
typedef bool (*DialOut_RandomFn)(uint8_t* data, size_t len);

typedef struct {
    char host[DIAL_OUT_HOST_SIZE];
    uint16_t port;
    uint8_t key[DIAL_OUT_KEY_SIZE];
    char serial[DIAL_OUT_SERIAL_SIZE];
} DialOut_Config;

typedef struct {
    DialOut_Config config;
    DialOut_RandomFn random;
    DialOut_State state;
    DialOut_Problem problem;    /**< Of the last attempt. For SYSTem:COMMunicate:LAN:LINK? */
    uint32_t since;             /**< When the state began. While waiting: when the wait began. */
    uint32_t wait;
    uint32_t failures;          /**< In a row. */
    uint32_t failuresSinceReset;
    char line[160];             /**< The line that arrives */
    size_t lineLength;
    size_t headerBytes;
    bool accepted;              /**< The first line of the answer was a 101 */
    char serverNonce[2u * DIAL_OUT_NONCE_SIZE + 1u];
    char boardNonce[2u * DIAL_OUT_NONCE_SIZE + 1u];
    char out[256];
    size_t outLength;
} DialOut_t;

/** Turn the link on with a config, or off with NULL. Closes nothing: if the state was not
 *  OFF or WAITING, the caller closes its socket first. False if the config can't be used. */
bool DialOut_Configure(DialOut_t* ctx, const DialOut_Config* config, DialOut_RandomFn random, uint32_t nowMs);

/**
 * Call it on every pass of the WiFi task.
 * @param online  Joined to a network, with an address
 * @param slotFree  No TCP client holds the only SCPI slot. A client in the same network always goes first.
 */
DialOut_Action DialOut_Step(DialOut_t* ctx, uint32_t nowMs, bool online, bool slotFree);

/** The connection is open (with TLS: the certificate was accepted). Always returns DIAL_OUT_SEND. */
DialOut_Action DialOut_Connected(DialOut_t* ctx);

/** Bytes arrived before the hand-over. `used` says how many belong to the login: after
 *  DIAL_OUT_HAND_OVER the rest is already SCPI. */
DialOut_Action DialOut_Received(DialOut_t* ctx, const uint8_t* data, size_t len, size_t* used, uint32_t nowMs);

/** The connection could not be opened, or it ended, in any state. */
void DialOut_Closed(DialOut_t* ctx, uint32_t nowMs);

/** 64 hexadecimal digits to a key. False if it is anything else. */
bool DialOut_ParseKey(const char* text, uint8_t key[DIAL_OUT_KEY_SIZE]);

/** The proof of one side, as 64 digits and a NUL. `side` is "board" or "server". */
void DialOut_Proof(const uint8_t key[DIAL_OUT_KEY_SIZE], const char* side, const char* serial,
                   const char* serverNonce, const char* boardNonce, char proof[65]);

#ifdef __cplusplus
}
#endif

#endif /* DIAL_OUT_H */
