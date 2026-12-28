#include "Sha256.h"

#include <string.h>

static const uint32_t K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t Ror(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void Block(uint32_t state[8], const uint8_t* p) {
    uint32_t w[64];
    uint32_t v[8];
    for (unsigned i = 0; i < 16u; i++) {
        w[i] = ((uint32_t) p[4u * i] << 24) | ((uint32_t) p[4u * i + 1u] << 16)
             | ((uint32_t) p[4u * i + 2u] << 8) | (uint32_t) p[4u * i + 3u];
    }
    for (unsigned i = 16u; i < 64u; i++) {
        const uint32_t s0 = Ror(w[i - 15u], 7) ^ Ror(w[i - 15u], 18) ^ (w[i - 15u] >> 3);
        const uint32_t s1 = Ror(w[i - 2u], 17) ^ Ror(w[i - 2u], 19) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    memcpy(v, state, sizeof (v));
    for (unsigned i = 0; i < 64u; i++) {
        const uint32_t s1 = Ror(v[4], 6) ^ Ror(v[4], 11) ^ Ror(v[4], 25);
        const uint32_t ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
        const uint32_t t1 = v[7] + s1 + ch + K[i] + w[i];
        const uint32_t s0 = Ror(v[0], 2) ^ Ror(v[0], 13) ^ Ror(v[0], 22);
        const uint32_t maj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
        memmove(&v[1], &v[0], 7u * sizeof (v[0]));
        v[4] += t1;
        v[0] = t1 + s0 + maj;
    }
    for (unsigned i = 0; i < 8u; i++) {
        state[i] += v[i];
    }
}

void Sha256_Begin(Sha256_t* ctx) {
    static const uint32_t start[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    memcpy(ctx->state, start, sizeof (start));
    ctx->length = 0;
}

void Sha256_Add(Sha256_t* ctx, const void* data, size_t len) {
    const uint8_t* p = data;
    while (len > 0u) {
        const size_t used = (size_t) (ctx->length % SHA256_BLOCK_SIZE);
        size_t part = SHA256_BLOCK_SIZE - used;
        if (part > len) {
            part = len;
        }
        memcpy(&ctx->block[used], p, part);
        ctx->length += part;
        p += part;
        len -= part;
        if (used + part == SHA256_BLOCK_SIZE) {
            Block(ctx->state, ctx->block);
        }
    }
}

void Sha256_End(Sha256_t* ctx, uint8_t digest[SHA256_DIGEST_SIZE]) {
    static const uint8_t pad[SHA256_BLOCK_SIZE] = {0x80u};
    const uint64_t bits = ctx->length * 8u;
    const size_t used = (size_t) (ctx->length % SHA256_BLOCK_SIZE);
    uint8_t length[8];
    for (unsigned i = 0; i < 8u; i++) {
        length[i] = (uint8_t) (bits >> (56u - 8u * i));
    }
    Sha256_Add(ctx, pad, (used < 56u ? 56u : 120u) - used);
    Sha256_Add(ctx, length, sizeof (length));
    for (unsigned i = 0; i < SHA256_DIGEST_SIZE; i++) {
        digest[i] = (uint8_t) (ctx->state[i / 4u] >> (24u - 8u * (i % 4u)));
    }
}

void Sha256_Hmac(const uint8_t* key, size_t keyLen, const void* data, size_t len,
                 uint8_t mac[SHA256_DIGEST_SIZE]) {
    Sha256_t ctx;
    uint8_t pad[SHA256_BLOCK_SIZE] = {0};
    if (keyLen > SHA256_BLOCK_SIZE) {
        Sha256_Begin(&ctx);
        Sha256_Add(&ctx, key, keyLen);
        Sha256_End(&ctx, pad);
    } else {
        memcpy(pad, key, keyLen);
    }
    for (unsigned i = 0; i < SHA256_BLOCK_SIZE; i++) {
        pad[i] ^= 0x36u;
    }
    Sha256_Begin(&ctx);
    Sha256_Add(&ctx, pad, sizeof (pad));
    Sha256_Add(&ctx, data, len);
    Sha256_End(&ctx, mac);
    for (unsigned i = 0; i < SHA256_BLOCK_SIZE; i++) {
        pad[i] ^= 0x36u ^ 0x5cu;
    }
    Sha256_Begin(&ctx);
    Sha256_Add(&ctx, pad, sizeof (pad));
    Sha256_Add(&ctx, mac, SHA256_DIGEST_SIZE);
    Sha256_End(&ctx, mac);
}

bool Sha256_Equal(const uint8_t a[SHA256_DIGEST_SIZE], const uint8_t b[SHA256_DIGEST_SIZE]) {
    uint8_t differ = 0;
    for (unsigned i = 0; i < SHA256_DIGEST_SIZE; i++) {
        differ |= (uint8_t) (a[i] ^ b[i]);
    }
    return differ == 0u;
}
