/**
 * @file MD5.h
 * @brief MD5 (RFC 1321), one-shot, for reading legacy settings checksums.
 *
 * #1672: settings saved before #306 carry a 16-byte MD5 over their payload.
 * The load path still accepts them (the next save rewrites the record with
 * CRC32), and this was the firmware's only use of wolfSSL. A self-contained
 * implementation lets wolfSSL leave the build. Not for any security use:
 * MD5 is broken as a cryptographic hash and is kept here only to read
 * records written by older firmware.
 *
 * Output is the standard MD5 digest, byte for byte (RFC 1321 section A.5
 * vectors, tests/host/test_1672_md5.c).
 */
#ifndef UTIL_MD5_H
#define UTIL_MD5_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MD5_DIGEST_SIZE 16u

/** Write the MD5 digest of data[0..len) to digest[0..MD5_DIGEST_SIZE). */
void MD5_Compute(const void* data, size_t len, uint8_t digest[MD5_DIGEST_SIZE]);

#ifdef __cplusplus
}
#endif

#endif /* UTIL_MD5_H */
