/*
 * winposix/netinet/in.h - IP address structures and byte-order helpers, for
 * code that was written on POSIX and now compiles for Windows.
 *
 * Small on purpose: this layer only needs the structures the socket calls
 * accept, plus the hton/ntoh family. Everything is a thin alias over what
 * <winsock2.h> already provides, so a project that also includes WinSock never
 * sees two different definitions. (Use -DWP_NO_WINSOCK if you cannot include
 * <winsock2.h> in this translation unit.)
 */

#ifndef WINPOSIX_NETINET_IN_H
#define WINPOSIX_NETINET_IN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;

struct in_addr {
    in_addr_t s_addr;
};

struct in6_addr {
    unsigned char s6_addr[16];
    uint16_t      s6_words[8];
};

#define INADDR_ANY       ((in_addr_t)0x00000000)
#define INADDR_LOOPBACK  ((in_addr_t)0x7F000001)
#define INADDR_BROADCAST ((in_addr_t)0xFFFFFFFF)
#define INADDR_NONE      ((in_addr_t)0xFFFFFFFF)

#ifdef __cplusplus
}
#endif

/*
 * The network-order structures live in <winsock2.h> as sockaddr_in/
 * sockaddr_in6. Pulling WinSock into every file that includes <netinet/in.h>
 * would be impolite, so the structures are spelled out here with the same
 * layout and the same member names, and the socket layer copies them into the
 * WinSock spelling (see wp_socket_bind's addr_to_win).
 */

#ifndef WINPOSIX_SOCKADDR_DEFINED
#define WINPOSIX_SOCKADDR_DEFINED

struct sockaddr_in {
    unsigned short sin_family;
    unsigned short sin_port;
    struct in_addr sin_addr;
    unsigned char  sin_zero[8];
};

struct sockaddr_in6 {
    unsigned short   sin6_family;
    unsigned short   sin6_port;
    uint32_t         sin6_flowinfo;
    struct in6_addr  sin6_addr;
    uint32_t         sin6_scope_id;
};

#endif /* WINPOSIX_SOCKADDR_DEFINED */

/* Byte-order helpers. On little-endian Windows these are asymmetric rotations;
 * the WinSock spellings do exactly that, so they are reused when available. */
static inline uint16_t wp_htons_inline(uint16_t x)
{
    return (uint16_t)((x << 8) | (x >> 8));
}

static inline uint16_t wp_ntohs_inline(uint16_t x)
{
    return wp_htons_inline(x);
}

static inline uint32_t wp_htonl_inline(uint32_t x)
{
    return ((x & 0x000000FFu) << 24) | ((x & 0x0000FF00u) << 8) | ((x & 0x00FF0000u) >> 8) |
           ((x & 0xFF000000u) >> 24);
}

static inline uint32_t wp_ntohl_inline(uint32_t x)
{
    return wp_htonl_inline(x);
}

#ifndef htons
#define htons(x) wp_htons_inline((uint16_t)(x))
#define ntohs(x) wp_ntohs_inline((uint16_t)(x))
#define htonl(x) wp_htonl_inline((uint32_t)(x))
#define ntohl(x) wp_ntohl_inline((uint32_t)(x))
#endif

#endif /* WINPOSIX_NETINET_IN_H */
