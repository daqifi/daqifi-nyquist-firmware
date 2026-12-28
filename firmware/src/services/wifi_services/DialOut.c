#include "DialOut.h"

#include <stdio.h>
#include <string.h>

#include "Util/Sha256.h"

/** The whole answer of the web server, before the login. */
#define MAX_HEADER_BYTES 2048u

static const char GREETING[] = "DAQIFI-LINK 1 ";

static void ToHex(const uint8_t* data, size_t len, char* text) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        text[2u * i] = digits[data[i] >> 4];
        text[2u * i + 1u] = digits[data[i] & 0x0Fu];
    }
    text[2u * len] = '\0';
}

static int HexDigit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/** Exactly `len` bytes as digits, with nothing after them. */
static bool FromHex(const char* text, uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        const int high = HexDigit(text[2u * i]);
        const int low = (high < 0) ? -1 : HexDigit(text[2u * i + 1u]);
        if (low < 0) {
            return false;
        }
        data[i] = (uint8_t) ((high << 4) | low);
    }
    return text[2u * len] == '\0';
}

static void Enter(DialOut_t* ctx, DialOut_State state, uint32_t nowMs) {
    ctx->state = state;
    ctx->since = nowMs;
}

/** Up to a quarter less, so that many boards do not come back in the same second. */
static uint32_t Spread(const DialOut_t* ctx, uint32_t wait) {
    uint8_t r;
    return ctx->random(&r, 1u) ? wait - (wait / 4u) * r / 255u : wait;
}

static DialOut_Action Fail(DialOut_t* ctx, DialOut_Problem problem, uint32_t nowMs) {
    uint32_t wait = DIAL_OUT_FIRST_WAIT_MS;
    for (uint32_t i = 0; i < ctx->failures && wait < DIAL_OUT_LONGEST_WAIT_MS; i++) {
        wait *= 2u;
    }
    if (wait > DIAL_OUT_LONGEST_WAIT_MS) {
        wait = DIAL_OUT_LONGEST_WAIT_MS;
    }
    ctx->failures++;
    if (problem == DIAL_OUT_NO_CONNECTION || problem == DIAL_OUT_TIMEOUT) {
        ctx->failuresSinceReset++;
    }
    ctx->problem = problem;
    ctx->wait = Spread(ctx, wait);
    Enter(ctx, DIAL_OUT_WAITING, nowMs);
    return DIAL_OUT_CLOSE;
}

bool DialOut_ParseKey(const char* text, uint8_t key[DIAL_OUT_KEY_SIZE]) {
    return FromHex(text, key, DIAL_OUT_KEY_SIZE);
}

void DialOut_Proof(const uint8_t key[DIAL_OUT_KEY_SIZE], const char* side, const char* serial,
                   const char* serverNonce, const char* boardNonce, char proof[65]) {
    char text[128];
    uint8_t mac[SHA256_DIGEST_SIZE];
    const int length = snprintf(text, sizeof (text), "%s%s %s %s %s", GREETING, side, serial, serverNonce, boardNonce);
    Sha256_Hmac(key, DIAL_OUT_KEY_SIZE, text, (size_t) length, mac);
    ToHex(mac, sizeof (mac), proof);
}

/** A host goes into a header line and into a DNS question. */
static bool IsHost(const char* host) {
    size_t length = 0;
    while (length < DIAL_OUT_HOST_SIZE && host[length] != '\0') {
        const char c = host[length];
        const bool fits = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!fits) {
            return false;
        }
        length++;
    }
    return length > 0u && length < DIAL_OUT_HOST_SIZE;
}

static bool IsSerial(const char* serial) {
    size_t length = 0;
    while (length < DIAL_OUT_SERIAL_SIZE && serial[length] >= '0' && serial[length] <= '9') {
        length++;
    }
    return length > 0u && length < DIAL_OUT_SERIAL_SIZE && serial[length] == '\0';
}

bool DialOut_Configure(DialOut_t* ctx, const DialOut_Config* config, DialOut_RandomFn random, uint32_t nowMs) {
    memset(ctx, 0, sizeof (*ctx));
    if (config == NULL) {
        return true;
    }
    if (random == NULL || config->port == 0u || !IsHost(config->host) || !IsSerial(config->serial)) {
        return false;
    }
    ctx->config = *config;
    ctx->random = random;
    Enter(ctx, DIAL_OUT_WAITING, nowMs);
    return true;
}

DialOut_Action DialOut_Step(DialOut_t* ctx, uint32_t nowMs, bool online, bool slotFree) {
    const uint32_t age = nowMs - ctx->since;
    switch (ctx->state) {
        case DIAL_OUT_OFF:
        case DIAL_OUT_LINKED:
            return DIAL_OUT_NOTHING;
        case DIAL_OUT_WAITING:
            if (!online || !slotFree || age < ctx->wait) {
                return DIAL_OUT_NOTHING;
            }
            if (ctx->failuresSinceReset >= DIAL_OUT_FAILURES_BEFORE_RESET) {
                ctx->failuresSinceReset = 0;
                return DIAL_OUT_RESET_MODULE;
            }
            Enter(ctx, DIAL_OUT_OPENING, nowMs);
            return DIAL_OUT_OPEN;
        default:
            if (!online) {
                return Fail(ctx, DIAL_OUT_NO_CONNECTION, nowMs);
            }
            if (!slotFree) {
                // Someone in the same network connected in the meantime, and goes first. Nothing failed.
                ctx->wait = DIAL_OUT_FIRST_WAIT_MS;
                Enter(ctx, DIAL_OUT_WAITING, nowMs);
                return DIAL_OUT_CLOSE;
            }
            // `since` stays at the start of the attempt, so a slow server can't stretch it.
            return age < DIAL_OUT_ATTEMPT_LIMIT_MS ? DIAL_OUT_NOTHING : Fail(ctx, DIAL_OUT_TIMEOUT, nowMs);
    }
}

DialOut_Action DialOut_Connected(DialOut_t* ctx) {
    ctx->outLength = (size_t) snprintf(ctx->out, sizeof (ctx->out),
            "GET /link/board HTTP/1.1\r\nHost: %s\r\nConnection: Upgrade\r\nUpgrade: daqifi-scpi\r\n\r\n",
            ctx->config.host);
    ctx->lineLength = 0;
    ctx->headerBytes = 0;
    ctx->accepted = false;
    ctx->state = DIAL_OUT_UPGRADING;
    return DIAL_OUT_SEND;
}

static DialOut_Action Greeted(DialOut_t* ctx, uint32_t nowMs) {
    uint8_t nonce[DIAL_OUT_NONCE_SIZE];
    const size_t start = sizeof (GREETING) - 1u;
    if (strncmp(ctx->line, GREETING, start) != 0 || !FromHex(&ctx->line[start], nonce, sizeof (nonce))) {
        return Fail(ctx, DIAL_OUT_NOT_A_MONITOR, nowMs);
    }
    ToHex(nonce, sizeof (nonce), ctx->serverNonce);
    if (!ctx->random(nonce, sizeof (nonce))) {
        return Fail(ctx, DIAL_OUT_NO_RANDOM, nowMs);
    }
    ToHex(nonce, sizeof (nonce), ctx->boardNonce);
    char proof[65];
    DialOut_Proof(ctx->config.key, "board", ctx->config.serial, ctx->serverNonce, ctx->boardNonce, proof);
    ctx->outLength = (size_t) snprintf(ctx->out, sizeof (ctx->out), "%s %s %s\r\n",
            ctx->config.serial, ctx->boardNonce, proof);
    ctx->state = DIAL_OUT_PROVING;
    return DIAL_OUT_SEND;
}

static DialOut_Action Proved(DialOut_t* ctx, uint32_t nowMs) {
    uint8_t expected[SHA256_DIGEST_SIZE];
    uint8_t received[SHA256_DIGEST_SIZE];
    char proof[65];
    DialOut_Proof(ctx->config.key, "server", ctx->config.serial, ctx->serverNonce, ctx->boardNonce, proof);
    // SCPI starts only after this: whoever can't prove that it has the key never gets to send a command.
    if (!FromHex(proof, expected, sizeof (expected)) || strncmp(ctx->line, "OK ", 3) != 0
            || !FromHex(&ctx->line[3], received, sizeof (received)) || !Sha256_Equal(expected, received)) {
        return Fail(ctx, DIAL_OUT_WRONG_KEY, nowMs);
    }
    ctx->problem = DIAL_OUT_OK;
    ctx->failuresSinceReset = 0;
    Enter(ctx, DIAL_OUT_LINKED, nowMs);
    return DIAL_OUT_HAND_OVER;
}

static DialOut_Action LineArrived(DialOut_t* ctx, uint32_t nowMs) {
    switch (ctx->state) {
        case DIAL_OUT_UPGRADING:
            if (!ctx->accepted) {
                ctx->accepted = strncmp(ctx->line, "HTTP/1.1 101", 12) == 0;
                return ctx->accepted ? DIAL_OUT_NOTHING : Fail(ctx, DIAL_OUT_NOT_A_MONITOR, nowMs);
            }
            if (ctx->line[0] == '\0') {
                ctx->state = DIAL_OUT_GREETED;
            }
            return DIAL_OUT_NOTHING;
        case DIAL_OUT_GREETED:
            return Greeted(ctx, nowMs);
        case DIAL_OUT_PROVING:
            return Proved(ctx, nowMs);
        default:
            return DIAL_OUT_NOTHING;
    }
}

DialOut_Action DialOut_Received(DialOut_t* ctx, const uint8_t* data, size_t len, size_t* used, uint32_t nowMs) {
    *used = 0;
    while (*used < len) {
        if (ctx->state != DIAL_OUT_UPGRADING && ctx->state != DIAL_OUT_GREETED && ctx->state != DIAL_OUT_PROVING) {
            return DIAL_OUT_NOTHING;
        }
        const char c = (char) data[(*used)++];
        if (ctx->state == DIAL_OUT_UPGRADING && ++ctx->headerBytes > MAX_HEADER_BYTES) {
            return Fail(ctx, DIAL_OUT_NOT_A_MONITOR, nowMs);
        }
        if (c != '\n') {
            // A long header is legal and none of our business, so its end is dropped. A long line of the login
            // is cut too, and then does not have the length that it must have.
            if (ctx->lineLength < sizeof (ctx->line) - 1u) {
                ctx->line[ctx->lineLength++] = c;
            }
            continue;
        }
        if (ctx->lineLength > 0u && ctx->line[ctx->lineLength - 1u] == '\r') {
            ctx->lineLength--;
        }
        ctx->line[ctx->lineLength] = '\0';
        ctx->lineLength = 0;
        const DialOut_Action action = LineArrived(ctx, nowMs);
        if (action != DIAL_OUT_NOTHING) {
            return action;
        }
    }
    return DIAL_OUT_NOTHING;
}

void DialOut_Closed(DialOut_t* ctx, uint32_t nowMs) {
    if (ctx->state == DIAL_OUT_OFF || ctx->state == DIAL_OUT_WAITING) {
        return;
    }
    if (ctx->state == DIAL_OUT_LINKED && nowMs - ctx->since >= DIAL_OUT_GOOD_LINK_MS) {
        ctx->failures = 0;
    }
    // A server that hangs up on our proof does not have our key.
    (void) Fail(ctx, ctx->state == DIAL_OUT_PROVING ? DIAL_OUT_WRONG_KEY
            : DIAL_OUT_NO_CONNECTION, nowMs);
}
