/*
 * winposix/posix/sys/socket.h - the POSIX spelling of the socket API, for code
 * that was written on Linux and is being compiled for Windows.
 *
 * Put winposix/include on the include path ahead of the toolchain and
 * `#include <sys/socket.h>` keeps working. Everything is an alias of the
 * wp_socket_* implementation in winposix_socket.c; nothing here is a second
 * implementation.
 *
 * Two modes (see winposix.h):
 *
 *  - WP_GUEST_UAPI=0 (default): the constants are MinGW's own, so mixed code
 *    (WinSock headers, ordinary POSIX code, this layer) agrees on the numbers.
 *  - WP_GUEST_UAPI=1: the constants are the Linux UAPI ones, for an emulator
 *    that forwards guest syscall arguments without translation.
 *
 * AF_INET6 and SO_* are the ones that actually differ (AF_INET6 is 23 in
 * WinSock, 10 in Linux); the rest are the same in both worlds and are only
 * spelled out so that a missing MinGW declaration does not break the build.
 */

#ifndef WINPOSIX_POSIX_SYS_SOCKET_H
#define WINPOSIX_POSIX_SYS_SOCKET_H

/* The feature switches live in winposix.h; this header keeps working when it
 * is included on its own by re-reading them, with the same defaults. */
#ifdef __has_include
#if __has_include("winposix.h")
#include "winposix.h"
#endif
#endif

#ifndef WP_GUEST_UAPI
#define WP_GUEST_UAPI 0
#endif
#ifndef WP_SOCKET_MACROS
#define WP_SOCKET_MACROS 1
#endif

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef socklen_t
typedef int socklen_t;
#endif

#ifndef ssize_t
typedef long long ssize_t;
#endif

struct sockaddr {
    unsigned short sa_family;
    char           sa_data[14];
};

struct sockaddr_storage {
    unsigned short ss_family;
    char           __ss_pad[126];
};

struct iovec {
    void*  iov_base;
    size_t iov_len;
};

struct msghdr {
    void*         msg_name;
    socklen_t     msg_namelen;
    struct iovec* msg_iov;
    size_t        msg_iovlen;
    void*         msg_control;
    size_t        msg_controllen;
    int           msg_flags;
};

#if WP_GUEST_UAPI

/* Linux UAPI values. AF_INET6 is 10 here and 23 in WinSock; SO_REUSEADDR is 2
 * here and 4 there, which is why the socket layer translates before calling
 * into WinSock at all. */
#define AF_UNSPEC     0
#define AF_UNIX       1
#define AF_LOCAL      1
#define AF_INET       2
#define AF_INET6      10

#define SOCK_NONBLOCK  0x800
#define SOCK_CLOEXEC   0x80000

#define SOL_SOCKET    1
#define SO_DEBUG      1
#define SO_REUSEADDR  2
#define SO_TYPE       3
#define SO_ERROR      4
#define SO_DONTROUTE  5
#define SO_BROADCAST  6
#define SO_SNDBUF     7
#define SO_RCVBUF     8
#define SO_KEEPALIVE  9
#define SO_OOBINLINE  10
#define SO_LINGER     13
#define SO_REUSEPORT  15
#define SO_RCVTIMEO   20
#define SO_SNDTIMEO   21
#define SO_PROTOCOL   38
#define SO_DOMAIN     39

#define MSG_OOB       1
#define MSG_PEEK      2
#define MSG_DONTROUTE 4
#define MSG_CTRUNC    8
#define MSG_DONTWAIT  0x40
#define MSG_WAITALL   0x100
#define MSG_NOSIGNAL  0x4000

#define FIONBIO  0x5421
#define FIONREAD 0x541B

#else /* !WP_GUEST_UAPI: MinGW's own values */

#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK  0x800
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC   0x80000
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL   0x4000
#endif
#ifndef SO_REUSEPORT
#define SO_REUSEPORT   SO_REUSEADDR /* no WinSock equivalent */
#endif

#endif /* WP_GUEST_UAPI */

/* Address families and socket types. Windows has no AF_* at all, and the
 * values are the POSIX ones in both modes (WinSock's own numbers are
 * internal to winposix_socket.c and never reach a caller). */
#ifndef AF_UNSPEC
#define AF_UNSPEC     0
#endif
#ifndef AF_UNIX
#define AF_UNIX       1
#define AF_LOCAL      1
#endif
#ifndef AF_INET
#define AF_INET       2
#endif
#ifndef AF_INET6
#define AF_INET6      10
#endif

#ifndef SOCK_STREAM
#define SOCK_STREAM    1
#define SOCK_DGRAM     2
#define SOCK_RAW       3
#define SOCK_RDM       4
#define SOCK_SEQPACKET 5
#endif

#ifndef IPPROTO_IP
#define IPPROTO_IP    0
#define IPPROTO_TCP   6
#define IPPROTO_UDP   17
#define IPPROTO_IPV6  41
#endif

#ifndef SHUT_RD
#define SHUT_RD   0
#define SHUT_WR   1
#define SHUT_RDWR 2
#endif

int     wp_socket_create(int domain, int type, int protocol);
int     wp_socket_pair(int domain, int type, int protocol, int sv[2]);
int     wp_bind(int fd, const struct sockaddr* addr, socklen_t len);
int     wp_listen(int fd, int backlog);
int     wp_accept(int fd, struct sockaddr* addr, socklen_t* addrlen);
int     wp_accept4(int fd, struct sockaddr* addr, socklen_t* addrlen, int flags);
int     wp_connect(int fd, const struct sockaddr* addr, socklen_t len);
int     wp_getsockname(int fd, struct sockaddr* addr, socklen_t* addrlen);
int     wp_getpeername(int fd, struct sockaddr* addr, socklen_t* addrlen);
ssize_t wp_sendto(int fd, const void* buf, size_t len, int flags,
                  const struct sockaddr* addr, socklen_t addrlen);
ssize_t wp_recvfrom(int fd, void* buf, size_t len, int flags,
                    struct sockaddr* addr, socklen_t* addrlen);
int     wp_setsockopt(int fd, int level, int optname, const void* optval, socklen_t optlen);
int     wp_getsockopt(int fd, int level, int optname, void* optval, socklen_t* optlen);
int     wp_shutdown(int fd, int how);
ssize_t wp_sendmsg(int fd, const struct msghdr* msg, int flags);
ssize_t wp_recvmsg(int fd, struct msghdr* msg, int flags);

#ifdef __cplusplus
}
#endif

/*
 * The POSIX spellings. Function-like macros only expand on a call, so a
 * struct member or an unrelated local that happens to be called `socket`
 * still compiles.
 */
#if WP_SOCKET_MACROS
#define socket(...)      wp_socket_create(__VA_ARGS__)
#define socketpair(...)  wp_socket_pair(__VA_ARGS__)
#define bind(...)        wp_bind(__VA_ARGS__)
#define listen(...)      wp_listen(__VA_ARGS__)
#define accept(...)      wp_accept(__VA_ARGS__)
#define accept4(...)     wp_accept4(__VA_ARGS__)
#define connect(...)     wp_connect(__VA_ARGS__)
#define getsockname(...) wp_getsockname(__VA_ARGS__)
#define getpeername(...) wp_getpeername(__VA_ARGS__)
#define sendto(...)      wp_sendto(__VA_ARGS__)
#define recvfrom(...)    wp_recvfrom(__VA_ARGS__)
#define setsockopt(...)  wp_setsockopt(__VA_ARGS__)
#define getsockopt(...)  wp_getsockopt(__VA_ARGS__)
#define shutdown(...)    wp_shutdown(__VA_ARGS__)
#define sendmsg(...)     wp_sendmsg(__VA_ARGS__)
#define recvmsg(...)     wp_recvmsg(__VA_ARGS__)
#endif /* WP_SOCKET_MACROS */

#endif /* WINPOSIX_POSIX_SYS_SOCKET_H */
