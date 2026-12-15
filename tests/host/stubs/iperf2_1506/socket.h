/* Host stand-in for the WINC driver's socket.h, for #1506's test only:
 * iperf2.h and the spliced Iperf2_Context need SOCKET and sockaddr_in. */
#ifndef IPERF2_1506_SOCKET_STUB_H
#define IPERF2_1506_SOCKET_STUB_H
#include <stdint.h>
typedef int8_t SOCKET;
struct in_addr_1506 { uint32_t s_addr; };
struct sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;
    struct in_addr_1506 sin_addr;
    uint8_t sin_zero[8];
};
#endif
