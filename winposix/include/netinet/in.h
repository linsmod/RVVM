/*
 * netinet/in.h - IPv4/IPv6 address types and byte-order helpers, in the
 * spelling POSIX code expects.
 *
 * The layout is fixed: a 16-bit family, a 16-bit big-endian port, a 4-byte
 * big-endian address. winposix_socket.c translates from these into the WinSock
 * spelling.
 *
 * The hton/ntoh family and inet_addr are functions declared here (implemented in
 * winposix_fs.c) rather than macros, because ws2_32 already exports those names
 * and the two must not meet in one translation unit - which is also why the
 * whole header stays quiet once <winsock2.h> has been seen.
 */

#ifndef WINPOSIX_NETINET_IN_H
#define WINPOSIX_NETINET_IN_H

#if !defined(_WINSOCKAPI_) && !defined(_WINSOCK2API_) && !defined(_WS2TCPIP_H_)

#include <stdint.h>
#include <sys/socket.h> /* AF_INET, IPPROTO_*, socklen_t, sockaddr */

typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;

struct in_addr {
    in_addr_t s_addr; /* network byte order */
};

struct in6_addr {
    uint8_t s6_addr[16];
};

struct sockaddr_in {
    uint16_t       sin_family;
    in_port_t      sin_port; /* network byte order */
    struct in_addr sin_addr; /* network byte order */
    unsigned char  sin_zero[8];
};

struct sockaddr_in6 {
    uint16_t        sin6_family;   /* AF_INET6 */
    in_port_t       sin6_port;     /* network byte order */
    uint32_t        sin6_flowinfo; /* IPv6 flow information */
    struct in6_addr sin6_addr;     /* IPv6 address */
    uint32_t        sin6_scope_id; /* scope ID */
};

#define INADDR_ANY       ((in_addr_t)0x00000000u)
#define INADDR_LOOPBACK  ((in_addr_t)0x7f000001u) /* host order, as POSIX has it */
#define INADDR_BROADCAST ((in_addr_t)0xffffffffu)
#define INADDR_NONE      ((in_addr_t)0xffffffffu)

uint16_t   htons(uint16_t v);
uint16_t   ntohs(uint16_t v);
uint32_t   htonl(uint32_t v);
uint32_t   ntohl(uint32_t v);
in_addr_t  inet_addr(const char* cp);

#endif /* winsock guards */

#endif /* WINPOSIX_NETINET_IN_H */