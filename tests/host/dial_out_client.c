/* Plays the board of docs/DIAL_OUT.md on a computer: the real DialOut.c on
 * POSIX sockets. It logs in at a server and then connects it to a (simulated)
 * board that listens on this computer, as the firmware would connect it to its
 * own SCPI console. Not a test by itself, and without TLS.
 *
 *   ./run_dial_out_client HOST PORT KEY SERIAL BOARD_PORT
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "services/wifi_services/DialOut.h"

static bool Random(uint8_t* data, size_t len)
{
    return getrandom(data, len, 0) == (ssize_t)len;
}

static uint32_t Now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)((uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u);
}

static int Open(const char* host, const char* port)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    struct addrinfo* found;
    if (getaddrinfo(host, port, &hints, &found) != 0)
    {
        return -1;
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s >= 0 && connect(s, found->ai_addr, found->ai_addrlen) != 0)
    {
        close(s);
        s = -1;
    }
    freeaddrinfo(found);
    return s;
}

static bool SendAll(int s, const void* data, size_t len)
{
    const char* p = data;
    while (len > 0u)
    {
        const ssize_t n = send(s, p, len, MSG_NOSIGNAL);
        if (n <= 0)
        {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

/* Until one side ends. */
static void Join(int server, int board)
{
    struct pollfd fds[2] = {{.fd = server, .events = POLLIN}, {.fd = board, .events = POLLIN}};
    char buffer[1400];
    while (poll(fds, 2, -1) > 0)
    {
        for (int i = 0; i < 2; i++)
        {
            if (fds[i].revents != 0)
            {
                const ssize_t n = recv(fds[i].fd, buffer, sizeof(buffer), 0);
                if (n <= 0 || !SendAll(fds[1 - i].fd, buffer, (size_t)n))
                {
                    return;
                }
            }
        }
    }
}

int main(int argc, char** argv)
{
    DialOut_Config config = {0};
    DialOut_t link;
    int server = -1;
    if (argc != 6 || !DialOut_ParseKey(argv[3], config.key))
    {
        fprintf(stderr, "Usage: %s HOST PORT KEY SERIAL BOARD_PORT\n", argv[0]);
        return 2;
    }
    snprintf(config.host, sizeof(config.host), "%s", argv[1]);
    config.port = (uint16_t)atoi(argv[2]);
    snprintf(config.serial, sizeof(config.serial), "%s", argv[4]);
    if (!DialOut_Configure(&link, &config, Random, Now()))
    {
        fprintf(stderr, "These settings can't work.\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (;;)
    {
        uint8_t data[1400];
        size_t length = 0, used = 0;
        DialOut_Action action = DialOut_Step(&link, Now(), true, true);
        if (action == DIAL_OUT_NOTHING && server >= 0)
        {
            struct pollfd fd = {.fd = server, .events = POLLIN};
            if (poll(&fd, 1, 50) > 0)
            {
                const ssize_t n = recv(server, data, sizeof(data), 0);
                if (n <= 0)
                {
                    close(server);
                    server = -1;
                    DialOut_Closed(&link, Now());
                    printf("ended, problem %d, next try in %u ms\n", (int)link.problem, (unsigned)link.wait);
                    continue;
                }
                length = (size_t)n;
                action = DialOut_Received(&link, data, length, &used, Now());
            }
        }
        if (action == DIAL_OUT_OPEN)
        {
            server = Open(argv[1], argv[2]);
            if (server < 0)
            {
                DialOut_Closed(&link, Now());
                printf("no connection, next try in %u ms\n", (unsigned)link.wait);
                continue;
            }
            action = DialOut_Connected(&link);
        }
        switch (action)
        {
            case DIAL_OUT_SEND:
                (void)SendAll(server, link.out, link.outLength);    /* recv sees the end */
                break;
            case DIAL_OUT_HAND_OVER:
            {
                const int board = Open("127.0.0.1", argv[5]);
                printf("linked\n");
                if (board >= 0 && SendAll(board, data + used, length - used))
                {
                    Join(server, board);
                }
                if (board >= 0)
                {
                    close(board);
                }
                close(server);
                server = -1;
                DialOut_Closed(&link, Now());
                printf("link ended, next try in %u ms\n", (unsigned)link.wait);
                break;
            }
            case DIAL_OUT_CLOSE:
                close(server);
                server = -1;
                printf("closed, problem %d, next try in %u ms\n", (int)link.problem, (unsigned)link.wait);
                break;
            case DIAL_OUT_RESET_MODULE:
                printf("the firmware would reset the WiFi module here\n");
                break;
            default:
                if (server < 0)
                {
                    usleep(20000);
                }
                break;
        }
    }
}
