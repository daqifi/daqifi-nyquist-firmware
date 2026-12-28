/**
 * @file Sha256.h
 * @brief SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104).
 *
 * For the login of the dial-out link (services/wifi_services/DialOut.h). The
 * login planned in #1606 needs the same two functions. No heap, no RTOS.
 * Tested against published vectors in tests/host/test_dial_out.c.
 */
#ifndef UTIL_SHA256_H
#define UTIL_SHA256_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SHA256_DIGEST_SIZE 32u
#define SHA256_BLOCK_SIZE 64u

typedef struct {
    uint32_t state[8];
    uint64_t length;                    /**< Bytes taken so far */
    uint8_t block[SHA256_BLOCK_SIZE];
} Sha256_t;

void Sha256_Begin(Sha256_t* ctx);
void Sha256_Add(Sha256_t* ctx, const void* data, size_t len);
void Sha256_End(Sha256_t* ctx, uint8_t digest[SHA256_DIGEST_SIZE]);

/** HMAC of data[0..len). A key longer than one block is hashed first. */
void Sha256_Hmac(const uint8_t* key, size_t keyLen, const void* data, size_t len,
                 uint8_t mac[SHA256_DIGEST_SIZE]);

/** Compare two digests in a time that does not depend on where they differ. */
bool Sha256_Equal(const uint8_t a[SHA256_DIGEST_SIZE], const uint8_t b[SHA256_DIGEST_SIZE]);

#ifdef __cplusplus
}
#endif

#endif /* UTIL_SHA256_H */
