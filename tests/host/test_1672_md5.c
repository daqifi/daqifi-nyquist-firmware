/* #1672: Util/MD5.c, the MD5 the settings load path uses to read records
 * saved before #306, after wolfSSL left the build.
 *
 * The digest must be standard MD5, byte for byte, or settings stored by older
 * firmware stop validating after a field update. Vectors: RFC 1321 section A.5,
 * plus runs of 'a' at every padding boundary (55/56/57 bytes put the length
 * field in the first or a second final block; 63/64/65 straddle a whole block),
 * computed with Python's hashlib.md5. Before wolfSSL was removed, the same
 * function was compared with wolfSSL v5.4.0's wc_Md5 over every length from 0
 * to 1000 bytes plus 2 KB, 4 KB and 64 KB-1 of random data: no differences
 * (recorded in #1672's PR). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "MD5.h"
#include "test_framework.h"

static void toHex(const uint8_t d[MD5_DIGEST_SIZE], char out[33])
{
    for (unsigned i = 0; i < MD5_DIGEST_SIZE; i++)
    {
        snprintf(out + 2 * i, 3, "%02x", d[i]);
    }
}

static int digestIs(const void* data, size_t len, const char* expect)
{
    uint8_t d[MD5_DIGEST_SIZE];
    char hex[33];
    MD5_Compute(data, len, d);
    toHex(d, hex);
    if (strcmp(hex, expect) != 0)
    {
        printf("    len %zu: got %s, want %s\n", len, hex, expect);
        return 0;
    }
    return 1;
}

static int runOfA(size_t n, const char* expect)
{
    char* buf = malloc(n ? n : 1);
    if (buf == NULL)
    {
        return 0;
    }
    memset(buf, 'a', n);
    int ok = digestIs(buf, n, expect);
    free(buf);
    return ok;
}

TEST(rfc1321_a5_vectors)
{
    ASSERT_TRUE(digestIs("", 0, "d41d8cd98f00b204e9800998ecf8427e"));
    ASSERT_TRUE(digestIs("a", 1, "0cc175b9c0f1b6a831c399e269772661"));
    ASSERT_TRUE(digestIs("abc", 3, "900150983cd24fb0d6963f7d28e17f72"));
    ASSERT_TRUE(digestIs("message digest", 14, "f96b697d7cb7938d525a2f31aaf161d0"));
    ASSERT_TRUE(digestIs("abcdefghijklmnopqrstuvwxyz", 26,
                         "c3fcd3d76192e4007dfb496cca67e13b"));
    const char* alnum =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    ASSERT_TRUE(digestIs(alnum, strlen(alnum), "d174ab98d277d9f5a5611c2c9f419d9f"));
    const char* digits =
        "1234567890123456789012345678901234567890"
        "1234567890123456789012345678901234567890";
    ASSERT_TRUE(digestIs(digits, strlen(digits), "57edf4a22be3c955ac49da2e2107b67a"));
}

TEST(padding_boundaries)
{
    ASSERT_TRUE(runOfA(55, "ef1772b6dff9a122358552954ad0df65"));
    ASSERT_TRUE(runOfA(56, "3b0c8ac703f828b04c6c197006d17218"));
    ASSERT_TRUE(runOfA(57, "652b906d60af96844ebd21b674f35e93"));
    ASSERT_TRUE(runOfA(63, "b06521f39153d618550606be297466d5"));
    ASSERT_TRUE(runOfA(64, "014842d480b571495a4a0363793f7367"));
    ASSERT_TRUE(runOfA(65, "c743a45e0d2e6a95cb859adae0248435"));
    ASSERT_TRUE(runOfA(119, "8a7bd0732ed6a28ce75f6dabc90e1613"));
    ASSERT_TRUE(runOfA(120, "5f61c0ccad4cac44c75ff505e1f1e537"));
    ASSERT_TRUE(runOfA(128, "e510683b3f5ffe4093d021808bc6ff70"));
}

TEST(one_million_a)
{
    ASSERT_TRUE(runOfA(1000000u, "7707d6ae4e027c70eea2a935c2296f21"));
}

int main(void)
{
    RUN(rfc1321_a5_vectors);
    RUN(padding_boundaries);
    RUN(one_million_a);
    return TEST_SUMMARY();
}
