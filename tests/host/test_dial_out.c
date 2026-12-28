/* The link that the board opens itself (docs/DIAL_OUT.md): the real
 * DialOut.c and Sha256.c, against a server written here from the design.
 *
 * Vectors: FIPS 180-4 "abc" and the empty text, RFC 4231 cases 1, 2 and 6,
 * and runs of 'a' at every padding boundary and the two proofs from Python's
 * hashlib and hmac. The proofs are also a test of DAQiFi Monitor, so the two
 * programs can't drift apart unseen. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Util/Sha256.h"
#include "services/wifi_services/DialOut.h"
#include "test_framework.h"

#define SERIAL "1234567890123456789"
#define SERVER_NONCE "00112233445566778899aabbccddeeff"
#define BOARD_NONCE "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"
#define BOARD_PROOF "d42aa266044c1a87b7300abfd96a09ef5291bb80b29977e0f19025b066a81a51"
#define SERVER_PROOF "7943a71d4fffe926c7889ddebaf9f0e91a25a5ede659570c538d1f4d6a240575"
#define UPGRADED "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: daqifi-scpi\r\n\r\n"
#define GREETING "DAQIFI-LINK 1 " SERVER_NONCE "\r\n"

static bool g_randomWorks = true;

/* a0 a1 a2 …; a single byte (the spread of the waits) is 0, so that waits are exact. */
static bool Random(uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        data[i] = (len == 1u) ? 0u : (uint8_t)(0xA0u + i);
    }
    return g_randomWorks;
}

static DialOut_Config Config(void)
{
    DialOut_Config c;
    memset(&c, 0, sizeof(c));
    strcpy(c.host, "monitor.example.com");
    c.port = 443;
    strcpy(c.serial, SERIAL);
    for (unsigned i = 0; i < DIAL_OUT_KEY_SIZE; i++)
    {
        c.key[i] = (uint8_t)i;
    }
    return c;
}

static DialOut_Action Say(DialOut_t* d, const char* text, size_t* used, uint32_t now)
{
    return DialOut_Received(d, (const uint8_t*)text, strlen(text), used, now);
}

static uint32_t g_now;

static void Start(DialOut_t* d)
{
    const DialOut_Config c = Config();
    g_randomWorks = true;
    g_now = 1000;
    ASSERT_TRUE(DialOut_Configure(d, &c, Random, g_now));
}

/* Up to and with our proof. */
static void Login(DialOut_t* d)
{
    size_t used;
    g_now += d->wait;
    ASSERT_EQ(DialOut_Step(d, g_now, true, true), DIAL_OUT_OPEN);
    ASSERT_EQ(DialOut_Connected(d), DIAL_OUT_SEND);
    ASSERT_EQ(Say(d, UPGRADED GREETING, &used, g_now), DIAL_OUT_SEND);
}

static void FailToConnect(DialOut_t* d)
{
    g_now += d->wait;
    ASSERT_EQ(DialOut_Step(d, g_now, true, true), DIAL_OUT_OPEN);
    DialOut_Closed(d, g_now);
}

static int HashIs(const void* data, size_t len, const char* expected)
{
    Sha256_t ctx;
    uint8_t digest[32];
    char hex[65];
    Sha256_Begin(&ctx);
    Sha256_Add(&ctx, data, len / 3u);   /* in two parts */
    Sha256_Add(&ctx, (const uint8_t*)data + len / 3u, len - len / 3u);
    Sha256_End(&ctx, digest);
    for (unsigned i = 0; i < 32u; i++)
    {
        snprintf(hex + 2u * i, 3, "%02x", digest[i]);
    }
    return strcmp(hex, expected) == 0;
}

static int MacIs(const void* key, size_t keyLen, const char* text, const char* expected)
{
    uint8_t mac[32];
    char hex[65];
    Sha256_Hmac(key, keyLen, text, strlen(text), mac);
    for (unsigned i = 0; i < 32u; i++)
    {
        snprintf(hex + 2u * i, 3, "%02x", mac[i]);
    }
    return strcmp(hex, expected) == 0;
}

TEST(sha256_matches_the_published_vectors)
{
    static const struct { size_t length; const char* digest; } runs[] = {
        {55, "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318"},
        {56, "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a"},
        {63, "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34"},
        {64, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb"},
        {65, "635361c48bb9eab14198e76ea8ab7f1a41685d6ad62aa9146d301d4f17eb0ae0"},
        {119, "31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb"},
        {120, "2f3d335432c70b580af0e8e1b3674a7c020d683aa5f73aaaedfdc55af904c21c"},
        {1000, "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3"},
    };
    char a[1000];
    memset(a, 'a', sizeof(a));
    ASSERT_TRUE(HashIs("", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    ASSERT_TRUE(HashIs("abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++)
    {
        ASSERT_TRUE(HashIs(a, runs[i].length, runs[i].digest));
    }
}

TEST(hmac_matches_rfc_4231)
{
    uint8_t key[131];
    memset(key, 0x0b, 20);
    ASSERT_TRUE(MacIs(key, 20, "Hi There", "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
    ASSERT_TRUE(MacIs("Jefe", 4, "what do ya want for nothing?", "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
    memset(key, 0xaa, sizeof(key));
    ASSERT_TRUE(MacIs(key, sizeof(key), "Test Using Larger Than Block-Size Key - Hash Key First",
                      "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));
}

TEST(both_sides_prove_the_key_and_then_scpi_starts)
{
    DialOut_t d;
    size_t used;
    Start(&d);
    ASSERT_EQ(DialOut_Step(&d, g_now, true, true), DIAL_OUT_OPEN);
    ASSERT_EQ(DialOut_Connected(&d), DIAL_OUT_SEND);
    ASSERT_TRUE(strcmp(d.out, "GET /link/board HTTP/1.1\r\nHost: monitor.example.com\r\n"
                              "Connection: Upgrade\r\nUpgrade: daqifi-scpi\r\n\r\n") == 0);
    ASSERT_EQ(d.outLength, strlen(d.out));
    ASSERT_EQ(Say(&d, UPGRADED, &used, g_now), DIAL_OUT_NOTHING);
    ASSERT_EQ(Say(&d, GREETING, &used, g_now), DIAL_OUT_SEND);
    ASSERT_TRUE(strcmp(d.out, SERIAL " " BOARD_NONCE " " BOARD_PROOF "\r\n") == 0);

    /* What comes after the proof in the same packet is for SCPI. */
    ASSERT_EQ(Say(&d, "OK " SERVER_PROOF "\r\n*IDN?\r\n", &used, g_now), DIAL_OUT_HAND_OVER);
    ASSERT_EQ(used, strlen("OK " SERVER_PROOF "\r\n"));
    ASSERT_EQ(d.state, DIAL_OUT_LINKED);
    ASSERT_EQ(d.problem, DIAL_OUT_OK);
    ASSERT_EQ(DialOut_Step(&d, g_now + 10000000u, true, false), DIAL_OUT_NOTHING);
}

TEST(the_login_works_byte_by_byte)
{
    static const char all[] = UPGRADED GREETING "OK " SERVER_PROOF "\r\n";
    DialOut_t d;
    unsigned sends = 0, handOvers = 0;
    Start(&d);
    (void)DialOut_Step(&d, g_now, true, true);
    (void)DialOut_Connected(&d);
    for (size_t i = 0; i < sizeof(all) - 1u; i++)
    {
        size_t used;
        const DialOut_Action a = DialOut_Received(&d, (const uint8_t*)&all[i], 1, &used, g_now);
        sends += (a == DIAL_OUT_SEND);
        handOvers += (a == DIAL_OUT_HAND_OVER);
        ASSERT_EQ(used, 1);
    }
    ASSERT_EQ(sends, 1);
    ASSERT_EQ(handOvers, 1);
}

TEST(a_server_without_the_key_gets_no_scpi)
{
    static const char* const answers[] = {
        "OK 7943a71d4fffe926c7889ddebaf9f0e91a25a5ede659570c538d1f4d6a240574\r\n",  /* one bit */
        "OK " BOARD_PROOF "\r\n",               /* our own proof, sent back */
        "OK \r\n", "OK\r\n", "\r\n", "*IDN?\r\n",
        "OK " SERVER_PROOF "00\r\n",
    };
    for (size_t i = 0; i < sizeof(answers) / sizeof(answers[0]); i++)
    {
        DialOut_t d;
        size_t used;
        Start(&d);
        Login(&d);
        ASSERT_EQ(Say(&d, answers[i], &used, g_now), DIAL_OUT_CLOSE);
        ASSERT_EQ(d.problem, DIAL_OUT_WRONG_KEY);
        ASSERT_EQ(d.state, DIAL_OUT_WAITING);
    }
}

TEST(a_server_that_hangs_up_on_our_proof_has_another_key)
{
    DialOut_t d;
    Start(&d);
    Login(&d);
    DialOut_Closed(&d, g_now);
    ASSERT_EQ(d.problem, DIAL_OUT_WRONG_KEY);
}

TEST(other_servers_are_left_at_once)
{
    static const char* const answers[] = {
        "HTTP/1.1 404 Not Found\r\n", "HTTP/1.1 200 OK\r\n", "SSH-2.0-OpenSSH\r\n",
        UPGRADED "hello\r\n",
        UPGRADED "DAQIFI-LINK 2 " SERVER_NONCE "\r\n",      /* another version */
        UPGRADED "DAQIFI-LINK 1 0011\r\n",                  /* a short nonce */
        UPGRADED "DAQIFI-LINK 1 " SERVER_NONCE "00\r\n",
    };
    for (size_t i = 0; i < sizeof(answers) / sizeof(answers[0]); i++)
    {
        DialOut_t d;
        size_t used;
        Start(&d);
        (void)DialOut_Step(&d, g_now, true, true);
        (void)DialOut_Connected(&d);
        ASSERT_EQ(Say(&d, answers[i], &used, g_now), DIAL_OUT_CLOSE);
        ASSERT_EQ(d.problem, DIAL_OUT_NOT_A_MONITOR);
    }
}

TEST(endless_headers_and_long_lines_fit_in_memory)
{
    char junk[5000];
    DialOut_t d;
    size_t used;
    memset(junk, 'x', sizeof(junk));
    Start(&d);
    (void)DialOut_Step(&d, g_now, true, true);
    (void)DialOut_Connected(&d);
    ASSERT_EQ(Say(&d, "HTTP/1.1 101 Switching Protocols\r\n", &used, g_now), DIAL_OUT_NOTHING);
    ASSERT_EQ(DialOut_Received(&d, (const uint8_t*)junk, sizeof(junk), &used, g_now), DIAL_OUT_CLOSE);
    ASSERT_TRUE(used < 2100u);

    /* One long header is fine. A login line that is too long is not. */
    Start(&d);
    (void)DialOut_Step(&d, g_now, true, true);
    (void)DialOut_Connected(&d);
    (void)Say(&d, "HTTP/1.1 101 Switching Protocols\r\n", &used, g_now);
    ASSERT_EQ(DialOut_Received(&d, (const uint8_t*)junk, 1000, &used, g_now), DIAL_OUT_NOTHING);
    ASSERT_EQ(Say(&d, "\r\n\r\n" GREETING, &used, g_now), DIAL_OUT_SEND);
    ASSERT_EQ(DialOut_Received(&d, (const uint8_t*)junk, sizeof(junk), &used, g_now), DIAL_OUT_NOTHING);
    ASSERT_EQ(Say(&d, "\r\n", &used, g_now), DIAL_OUT_CLOSE);
}

TEST(without_random_numbers_there_is_no_login)
{
    DialOut_t d;
    size_t used;
    Start(&d);
    (void)DialOut_Step(&d, g_now, true, true);
    (void)DialOut_Connected(&d);
    g_randomWorks = false;
    ASSERT_EQ(Say(&d, UPGRADED GREETING, &used, g_now), DIAL_OUT_CLOSE);
    ASSERT_EQ(d.problem, DIAL_OUT_NO_RANDOM);
}

TEST(the_waits_grow_to_five_minutes_and_a_good_link_resets_them)
{
    static const uint32_t waits[] = {5000, 10000, 20000, 40000};
    DialOut_t d;
    size_t used;
    Start(&d);
    for (size_t i = 0; i < 4; i++)
    {
        FailToConnect(&d);
        ASSERT_EQ(d.wait, waits[i]);
        ASSERT_EQ(DialOut_Step(&d, g_now + d.wait - 1u, true, true), DIAL_OUT_NOTHING);
    }
    for (unsigned i = 0; i < 40u; i++)
    {
        if (DialOut_Step(&d, g_now + d.wait, true, true) == DIAL_OUT_OPEN)
        {
            g_now += d.wait;
            DialOut_Closed(&d, g_now);
        }
    }
    ASSERT_EQ(d.wait, DIAL_OUT_LONGEST_WAIT_MS);

    d.failuresSinceReset = 0;
    Login(&d);
    ASSERT_EQ(Say(&d, "OK " SERVER_PROOF "\r\n", &used, g_now), DIAL_OUT_HAND_OVER);
    DialOut_Closed(&d, g_now + DIAL_OUT_GOOD_LINK_MS);
    ASSERT_EQ(d.wait, DIAL_OUT_FIRST_WAIT_MS);
}

TEST(a_link_that_ends_at_once_does_not_reset_the_waits)
{
    DialOut_t d;
    size_t used;
    Start(&d);
    for (unsigned i = 0; i < 3u; i++)
    {
        Login(&d);
        ASSERT_EQ(Say(&d, "OK " SERVER_PROOF "\r\n", &used, g_now), DIAL_OUT_HAND_OVER);
        g_now += 100u;
        DialOut_Closed(&d, g_now);
    }
    ASSERT_EQ(d.wait, 20000);
}

TEST(the_module_is_reset_before_failed_connects_wedge_it)
{
    DialOut_t d;
    Start(&d);
    for (unsigned i = 0; i < DIAL_OUT_FAILURES_BEFORE_RESET; i++)
    {
        FailToConnect(&d);
    }
    g_now += d.wait;
    /* Not while someone in the same network is connected: the reset would cut them off. */
    ASSERT_EQ(DialOut_Step(&d, g_now, true, false), DIAL_OUT_NOTHING);
    ASSERT_EQ(DialOut_Step(&d, g_now, true, true), DIAL_OUT_RESET_MODULE);
    ASSERT_EQ(DialOut_Step(&d, g_now, true, true), DIAL_OUT_OPEN);
}

TEST(a_wrong_key_does_not_reset_the_module)
{
    DialOut_t d;
    size_t used;
    Start(&d);
    for (unsigned i = 0; i < 10u; i++)
    {
        Login(&d);
        ASSERT_EQ(Say(&d, "NO\r\n", &used, g_now), DIAL_OUT_CLOSE);
    }
}

TEST(a_client_in_the_same_network_goes_first)
{
    DialOut_t d;
    Start(&d);
    ASSERT_EQ(DialOut_Step(&d, g_now, true, false), DIAL_OUT_NOTHING);
    ASSERT_EQ(DialOut_Step(&d, g_now, true, true), DIAL_OUT_OPEN);
    ASSERT_EQ(DialOut_Step(&d, g_now, true, false), DIAL_OUT_CLOSE);
    ASSERT_EQ(d.failures, 0);
    ASSERT_EQ(DialOut_Step(&d, g_now + d.wait, true, true), DIAL_OUT_OPEN);
}

TEST(a_slow_server_can_not_stretch_the_attempt)
{
    DialOut_t d;
    size_t used;
    Start(&d);
    ASSERT_EQ(DialOut_Step(&d, g_now, true, true), DIAL_OUT_OPEN);
    (void)DialOut_Connected(&d);
    (void)Say(&d, UPGRADED, &used, g_now + 40000u);
    ASSERT_EQ(DialOut_Step(&d, g_now + DIAL_OUT_ATTEMPT_LIMIT_MS - 1u, true, true), DIAL_OUT_NOTHING);
    ASSERT_EQ(DialOut_Step(&d, g_now + DIAL_OUT_ATTEMPT_LIMIT_MS, true, true), DIAL_OUT_CLOSE);
    ASSERT_EQ(d.problem, DIAL_OUT_TIMEOUT);
}

TEST(the_clock_may_wrap)
{
    DialOut_t d;
    const DialOut_Config c = Config();
    ASSERT_TRUE(DialOut_Configure(&d, &c, Random, 0xFFFFFF00u));
    ASSERT_EQ(DialOut_Step(&d, 0xFFFFFF00u, true, true), DIAL_OUT_OPEN);
    DialOut_Closed(&d, 0xFFFFFF00u);
    ASSERT_EQ(DialOut_Step(&d, 100u, true, true), DIAL_OUT_NOTHING);
    ASSERT_EQ(DialOut_Step(&d, 0xFFFFFF00u + 5000u, true, true), DIAL_OUT_OPEN);
}

TEST(settings_that_can_not_work_are_refused)
{
    DialOut_t d;
    DialOut_Config c = Config();
    uint8_t key[DIAL_OUT_KEY_SIZE];
    strcpy(c.host, "a.example\r\nX: 1");
    ASSERT_FALSE(DialOut_Configure(&d, &c, Random, 0));
    c = Config();
    c.host[0] = '\0';
    ASSERT_FALSE(DialOut_Configure(&d, &c, Random, 0));
    c = Config();
    memset(c.host, 'a', sizeof(c.host));                    /* no NUL */
    ASSERT_FALSE(DialOut_Configure(&d, &c, Random, 0));
    c = Config();
    c.port = 0;
    ASSERT_FALSE(DialOut_Configure(&d, &c, Random, 0));
    c = Config();
    ASSERT_FALSE(DialOut_Configure(&d, &c, NULL, 0));
    ASSERT_EQ(DialOut_Step(&d, 0, true, true), DIAL_OUT_NOTHING);
    ASSERT_TRUE(DialOut_Configure(&d, NULL, NULL, 0));      /* off */
    ASSERT_EQ(DialOut_Step(&d, 0, true, true), DIAL_OUT_NOTHING);

    ASSERT_TRUE(DialOut_ParseKey("000102030405060708090a0b0c0d0e0f101112131415161718191A1B1C1D1E1F", key));
    ASSERT_EQ(key[31], 0x1f);
    ASSERT_FALSE(DialOut_ParseKey("0001", key));
    ASSERT_FALSE(DialOut_ParseKey("", key));
    ASSERT_FALSE(DialOut_ParseKey("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f0", key));
    ASSERT_FALSE(DialOut_ParseKey("zz0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", key));
}

int main(void)
{
    RUN(sha256_matches_the_published_vectors);
    RUN(hmac_matches_rfc_4231);
    RUN(both_sides_prove_the_key_and_then_scpi_starts);
    RUN(the_login_works_byte_by_byte);
    RUN(a_server_without_the_key_gets_no_scpi);
    RUN(a_server_that_hangs_up_on_our_proof_has_another_key);
    RUN(other_servers_are_left_at_once);
    RUN(endless_headers_and_long_lines_fit_in_memory);
    RUN(without_random_numbers_there_is_no_login);
    RUN(the_waits_grow_to_five_minutes_and_a_good_link_resets_them);
    RUN(a_link_that_ends_at_once_does_not_reset_the_waits);
    RUN(the_module_is_reset_before_failed_connects_wedge_it);
    RUN(a_wrong_key_does_not_reset_the_module);
    RUN(a_client_in_the_same_network_goes_first);
    RUN(a_slow_server_can_not_stretch_the_attempt);
    RUN(the_clock_may_wrap);
    RUN(settings_that_can_not_work_are_refused);
    return TEST_SUMMARY();
}
