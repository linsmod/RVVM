/*
winposix_socket.c - WinSock backend behind winposix's BSD socket shim
Copyright (C) 2024  RVVM contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <https://www.gnu.org/licenses/>.
*/

/*
 * Why this layer exists
 * ---------------------
 * WinSock sockets are not CRT files: they have their own handle type, and
 * almost every constant differs from the POSIX spelling (SO_REUSEADDR 2 vs 4,
 * AF_INET6 10 vs 23, MSG_WAITALL 0x100 vs 8, POLLIN 1 vs 0x300, ...). Code
 * written against POSIX - a server loop, a socketpair between threads, an
 * fd held next to ordinary files - needs one numbering for both.
 *
 * So every socket is anchored onto a CRT fd coming from the CRT table and
 * translated here:
 *
 *      user fd  --(wsock_fds[])-->  SOCKET
 *
 * The anchor fd itself is backed by a throw-away "NUL" handle, which keeps the
 * CRT fd allocation (and therefore close()/dup() bookkeeping) authoritative
 * while leaving the socket itself under this layer's control.
 *
 * Only this file includes <winsock2.h>. The public surface is wp_socket_*
 * (see winposix_socket.h); the POSIX spellings are redirected there behind
 * WP_SOCKET_MACROS, so a project that already talks to WinSock directly never
 * sees a conflicting (function-like) macro.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>   // WSAStartup(), WSASocketW(), WSAPoll(), ...
#include <ws2tcpip.h>   // sockaddr_in6, IPPROTO_*, ...
#include <windows.h>

#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "winposix_util.h"
#include "winposix_wchar.h"
#include "winposix_socket.h"

#ifndef AF_UNIX
#define AF_UNIX 1       /* WinSock spells it the same, some SDKs omit it */
#endif

/* Winsock has no <sys/un.h> here, and <winsock2.h> does not declare
 * struct sockaddr_un under WIN32_LEAN_AND_MEAN. Spelled out for reading a
 * guest-supplied AF_UNIX address; the first two fields are what every
 * implementation agrees on. */
struct wsock_sockaddr_un {
    unsigned short sun_family;
    char           sun_path[108];
};

/* ------------------------------------------------------------------------ */
/* Guest (Linux UAPI) numbering                                              */
/*                                                                           */
/* These are the Linux UAPI numbers winposix exposes in WP_GUEST_UAPI mode.  */
/* They cannot come from its own header here (that header redefines names     */
/* <winsock2.h> already owns), so they are spelled out with the LK_ prefix.   */
/* ------------------------------------------------------------------------ */

#define LK_AF_UNIX    1
#define LK_AF_INET    2
#define LK_AF_INET6   10

#define LK_SOCK_TYPE_MASK 0xF
#define LK_SOCK_STREAM    1
#define LK_SOCK_DGRAM     2
#define LK_SOCK_SEQPACKET 5
#define LK_SOCK_NONBLOCK  0x800
#define LK_SOCK_CLOEXEC   0x80000

#define LK_SOL_SOCKET     1
#define LK_SO_DEBUG       1
#define LK_SO_REUSEADDR   2
#define LK_SO_TYPE        3
#define LK_SO_ERROR       4
#define LK_SO_DONTROUTE   5
#define LK_SO_BROADCAST   6
#define LK_SO_SNDBUF      7
#define LK_SO_RCVBUF      8
#define LK_SO_KEEPALIVE   9
#define LK_SO_OOBINLINE   10
#define LK_SO_LINGER      13
#define LK_SO_REUSEPORT   15
#define LK_SO_RCVTIMEO    20
#define LK_SO_SNDTIMEO    21

#define LK_IPPROTO_IP     0
#define LK_IPPROTO_TCP    6
#define LK_IPPROTO_IPV6   41
/* Linux netinet/in.h: IP_TOS 1, IP_TTL 2, IP_HDRINCL 3, IP_OPTIONS 4.
 * WinSock's IP_OPTIONS is 1, so this value must not be forwarded as-is. */
#define LK_IP_OPTIONS     4

#define LK_MSG_OOB        1
#define LK_MSG_PEEK       2
#define LK_MSG_DONTROUTE  4
#define LK_MSG_WAITALL    0x100

#define LK_FIONBIO        0x5421
#define LK_FIONREAD       0x541B

/* ------------------------------------------------------------------------ */
/* fd anchors                                                                */
/* ------------------------------------------------------------------------ */

/* CRT fd table is bounded by the UCRT at 8192 entries */
#define WSOCK_MAX_FD 8192

/* Anchor numbers live in their own range, well above any CRT descriptor. They
 * used to *be* CRT numbers (whatever _open("NUL") returned): the two meanings
 * shared one number space, so every caller had to ask "is this a socket?"
 * before acting, and a wrong answer wrote into a file or closed a listener.
 *
 * Nothing is opened for an anchor any more. An anchor is an index into this
 * table, so taking or giving one never touches the CRT's number space - which
 * also means it can neither hand a free number to, nor take one from, a
 * descriptor. The NUL handle that used to back each anchor was only ever
 * written and closed, never waited on (waiting goes through the SOCKET), so it
 * was one CRT number held open for no reader - and its _close() ran outside
 * the CRT lock the descriptor paths use. */
#define WSOCK_ANCHOR_BASE 0x40000000

/* WSAPoll() takes an array; cap the batch size and let the caller fall back */
#define WSOCK_POLL_MAX 128

static SRWLOCK wsock_lock = SRWLOCK_INIT;
static SOCKET  wsock_fds[WSOCK_MAX_FD];

/* Whether an index is spoken for. It stays set between wp_socket_alloc_anchor()
 * and the moment the socket is bound, and again after the socket is closed while
 * a slot still names the anchor - so two allocations cannot land on one index,
 * and an anchor whose socket is gone is not handed out again. */
static bool wsock_anchor_taken[WSOCK_MAX_FD];

/* The table index behind @fd, or -1 when @fd is not an anchor number. Every
 * entry point goes through this: a number outside the range is somebody else's
 * descriptor, not a socket, and must not be looked up in the table. */
static int wsock_index(int fd)
{
    if (fd < WSOCK_ANCHOR_BASE || fd >= WSOCK_ANCHOR_BASE + WSOCK_MAX_FD) {
        return -1;
    }
    return fd - WSOCK_ANCHOR_BASE;
}

/* What each anchor was last bound to, so a stale guest slot can tell "my socket"
 * from "whatever now sits on my number" (see wp_socket_anchor_gen). Bumped on
 * every bind; a guest slot remembers the value it saw when it was filed. */
static uint64_t wsock_fds_gen[WSOCK_MAX_FD];
static volatile LONG64 wsock_fds_gen_next;

/* How many guest fd-table slots still name each anchor.
 *
 * The anchor's number comes from the CRT fd table (_open("NUL")), which is
 * process-global: while a socket anchor holds a number, *any* guest process in
 * the run that opens a file can be handed that same number, and once the anchor
 * gives it back the file owns it. A guest slot, on the other hand, keeps the
 * anchor number for as long as it lives - and every guest process of a run
 * shares one fd table and one CRT table, so a slot's number can be recycled out
 * from under it by an unrelated process. That is not theoretical: it is how the
 * sshd master ended up writing its privsep data into a client's connection.
 *
 * So an anchor is only given back to the CRT when the last slot naming it goes
 * away, and a recycled number can no longer be one somebody still holds. The
 * socket object is still closed on the first wp_socket_close() - only the number
 * is kept reserved. */
static LONG wsock_fds_refs[WSOCK_MAX_FD];

/* Whether any guest slot has *ever* named this number since it was taken. The
 * count alone cannot tell a legitimate release from a bug: an anchor that was
 * bound but never filed into a slot is closed with the count still at zero, and
 * that has to keep working. Once a slot has claimed the number, though, a
 * release at zero means one slot let go more than once - and acting on it closes
 * a CRT descriptor that something else may hold by then, which is how a number
 * gets handed back to the pool under a live slot (see wsock_anchor_release). */
static bool wsock_fds_claimed[WSOCK_MAX_FD];

/* Release an anchor, once nothing names it any more. @why says which path is
 * letting go, so an over-release names itself. */
static void wsock_anchor_release(int fd, const char* why)
{
    bool last;
    int  i = wsock_index(fd);
    if (i < 0) {
        return;
    }
    AcquireSRWLockExclusive(&wsock_lock);
    if (!wsock_fds_claimed[i]) {
        /* No slot ever named this number, so there is no reference to drop and
         * the count was never anything but the zero it was born with. This is
         * the ordinary teardown of an anchor that was bound and then dropped
         * before it was filed (a failed dup, an accept that gave up), and it is
         * why this cannot simply refuse to close at zero. */
        last = true;
    } else if (wsock_fds_refs[i] <= 0) {
        /* A slot named this number and has now let go more times than it took
         * it. The bookkeeping above has lost track somewhere, and the number is
         * no longer evidence of anything: _close()ing it here is what hands it
         * to the CRT while another slot still points at it, and the next
         * _open() gives it straight back - which is how a privsep child ends up
         * dup()ing a descriptor that has silently become somebody else's.
         *
         * So say so, loudly and with the count, and leave the number alone. A
         * leaked CRT handle is recoverable; a closed stranger's is not. */
        long held = wsock_fds_refs[i];
        ReleaseSRWLockExclusive(&wsock_lock);
        WP_WARN("anchor %d released with no reference (%s, count %ld): a slot "
                  "is letting go more often than it takes - not closing it",
                  fd, why, held);
        return;
    } else {
        last = (--wsock_fds_refs[i] == 0);
    }
    if (last) {
        wsock_anchor_taken[i] = false;
    }
    ReleaseSRWLockExclusive(&wsock_lock);
    if (last) {
        WP_TRACE("free anchor %d (last reference)", fd);
    } else {
        WP_TRACE("anchor %d kept (still referenced)", fd);
    }
}

/* Defined with the anchors below; needed by the public peer query above. */
static const char* wsock_peer_str(SOCKET s);

/* 0: not started, 1: WSAStartup in flight, 2: ready (see wp_socket_init) */
static LONG wsock_init_state;

static SOCKET wsock_fd_get(int fd)
{
    SOCKET s = INVALID_SOCKET;
    int    i = wsock_index(fd);
    if (i < 0) {
        return INVALID_SOCKET;
    }
    AcquireSRWLockShared(&wsock_lock);
    s = wsock_fds[i];
    ReleaseSRWLockShared(&wsock_lock);
    return s;
}

static SOCKET wsock_fd_take(int fd)
{
    SOCKET s = INVALID_SOCKET;
    int    i = wsock_index(fd);
    if (i < 0) {
        return INVALID_SOCKET;
    }
    AcquireSRWLockExclusive(&wsock_lock);
    s = wsock_fds[i];
    wsock_fds[i] = INVALID_SOCKET;
    /* Burn the generation as the anchor goes away, so whoever still names this
     * number finds 0 and can tell the binding is gone (wp_socket_anchor_gen). */
    wsock_fds_gen[i] = 0;
    ReleaseSRWLockExclusive(&wsock_lock);
    return s;
}

uint64_t wp_socket_anchor_gen(int fd)
{
    uint64_t gen = 0;
    int      i   = wsock_index(fd);
    if (i < 0) {
        return 0;
    }
    if (wsock_init_state != 2) {
        wp_socket_init();
    }
    AcquireSRWLockShared(&wsock_lock);
    gen = (wsock_fds[i] != INVALID_SOCKET) ? wsock_fds_gen[i] : 0;
    ReleaseSRWLockShared(&wsock_lock);
    return gen;
}

int wp_socket_is_fd(int fd)
{
    /* Called for every fd on the read/write/close/poll paths, including before
     * any socket exists */
    if (wsock_init_state != 2) {
        wp_socket_init();
    }
    return wsock_fd_get(fd) != INVALID_SOCKET;
}

const char* wp_socket_peer_str(int fd)
{
    if (wsock_init_state != 2) {
        wp_socket_init();
    }
    return wsock_peer_str(wsock_fd_get(fd));
}

/* ------------------------------------------------------------------------ */
/* Init / error translation                                                  */
/* ------------------------------------------------------------------------ */

void wp_socket_init(void)
{
    int i;
    if (wsock_init_state == 2) {
        return;
    }
    if (InterlockedCompareExchange(&wsock_init_state, 1, 0) == 0) {
        WSADATA wsa;
        /* INVALID_SOCKET is ~0, not 0, so the table cannot be left zeroed:
         * wp_socket_is_fd() would report every unrelated fd as a socket. */
        for (i = 0; i < WSOCK_MAX_FD; i++) {
            wsock_fds[i] = INVALID_SOCKET;
            wsock_anchor_taken[i] = false;
        }
        WSAStartup(MAKEWORD(2, 2), &wsa);
        InterlockedExchange(&wsock_init_state, 2);
    } else {
        while (wsock_init_state != 2) {
            Sleep(0);
        }
    }
}

/*
 * Translate the pending WinSock error into errno.
 *
 * The WinSock error codes are not the C runtime's errno codes (WSAEWOULDBLOCK
 * is 10035, EWOULDBLOCK is not), so every code the socket layer can surface is
 * mapped explicitly. A caller that compares errno against EAGAIN/EPIPE/...
 * must see the C runtime spelling.
 */
static int wsock_errno_of(int wsa)
{
    switch (wsa) {
    case WSAEWOULDBLOCK:      return EWOULDBLOCK;      /* -> guest EAGAIN */
    case WSAEINPROGRESS:      return EINPROGRESS;
    case WSAEALREADY:         return EALREADY;
    case WSAENOTSOCK:         return ENOTSOCK;
    case WSAEDESTADDRREQ:     return EDESTADDRREQ;
    case WSAEMSGSIZE:         return EMSGSIZE;
    case WSAEPROTOTYPE:       return EPROTOTYPE;
    case WSAENOPROTOOPT:      return ENOPROTOOPT;
    case WSAEPROTONOSUPPORT:  return EPROTONOSUPPORT;
    case WSAESOCKTNOSUPPORT:  return EPROTONOSUPPORT;  /* MinGW has no ESOCKTNOSUPPORT */
    case WSAEOPNOTSUPP:       return EOPNOTSUPP;
    case WSAEAFNOSUPPORT:     return EAFNOSUPPORT;
    case WSAEADDRINUSE:       return EADDRINUSE;
    case WSAEADDRNOTAVAIL:    return EADDRNOTAVAIL;
    case WSAENETDOWN:         return ENETDOWN;
    case WSAENETUNREACH:      return ENETUNREACH;
    case WSAENETRESET:        return ENETRESET;
    case WSAECONNABORTED:     return ECONNABORTED;
    case WSAECONNRESET:       return ECONNRESET;
    case WSAENOBUFS:          return ENOBUFS;
    case WSAEISCONN:          return EISCONN;
    case WSAENOTCONN:         return ENOTCONN;
    case WSAESHUTDOWN:        return ENOTCONN;         /* MinGW has no ESHUTDOWN */
    case WSAETOOMANYREFS:     return EMFILE;           /* MinGW has no ETOOMANYREFS */
    case WSAETIMEDOUT:        return ETIMEDOUT;
    case WSAECONNREFUSED:     return ECONNREFUSED;
    case WSAEHOSTDOWN:        return EHOSTUNREACH;     /* MinGW has no EHOSTDOWN */
    case WSAEHOSTUNREACH:     return EHOSTUNREACH;
    case WSAEINTR:            return EINTR;
    case WSAEINVAL:           return EINVAL;
    case WSAEACCES:           return EACCES;
    case WSAEFAULT:           return EFAULT;
    case WSAEMFILE:           return EMFILE;
    default:                  return EIO;
    }
}

static void wsock_set_errno(void)
{
    errno = wsock_errno_of(WSAGetLastError());
}

/* ------------------------------------------------------------------------ */
/* Anchors                                                                   */
/* ------------------------------------------------------------------------ */

int wp_socket_alloc_anchor(void)
{
    int i;

    if (wsock_init_state != 2) {
        wp_socket_init();
    }
    /* An anchor is an index into this table, nothing more: no CRT descriptor is
     * opened for it, so allocating one can neither consume nor release a number
     * in the CRT's space. */
    AcquireSRWLockExclusive(&wsock_lock);
    for (i = 0; i < WSOCK_MAX_FD; ++i) {
        if (!wsock_anchor_taken[i]) {
            wsock_anchor_taken[i] = true;
            /* Zero: the reference belongs to whichever guest slot gets filed
             * onto this anchor, and takes it in userland_fd_install() / the
             * inherit paths. */
            wsock_fds_refs[i]    = 0;
            wsock_fds_claimed[i] = false;
            break;
        }
    }
    ReleaseSRWLockExclusive(&wsock_lock);
    if (i == WSOCK_MAX_FD) {
        errno = EMFILE;
        return -1;
    }
    WP_TRACE("anchor %d allocated", WSOCK_ANCHOR_BASE + i);
    return WSOCK_ANCHOR_BASE + i;
}

/* One more guest slot now names @fd. The CRT number stays reserved until the
 * matching unrefs bring the count back to zero (see wsock_fds_refs). */
void wp_socket_anchor_ref(int fd)
{
    int i = wsock_index(fd);
    if (i < 0) {
        return;
    }
    AcquireSRWLockExclusive(&wsock_lock);
    InterlockedIncrement(&wsock_fds_refs[i]);
    wsock_fds_claimed[i] = true;
    ReleaseSRWLockExclusive(&wsock_lock);
}

void wp_socket_free_anchor(int fd)
{
    int  i = wsock_index(fd);
    bool was_claimed;
    long held;
    if (i < 0) {
        return;
    }
    AcquireSRWLockExclusive(&wsock_lock);
    /* Not a guest-held slot (a failed alloc, a dup that could not be bound):
     * give the anchor straight back. One that *was* held means the caller is
     * discarding a live reference, which is the same bookkeeping fault
     * wsock_anchor_release() reports - say which anchor it was. */
    was_claimed = wsock_fds_claimed[i];
    held        = wsock_fds_refs[i];
    wsock_fds_claimed[i] = false;
    wsock_fds_refs[i]    = 0;
    wsock_anchor_taken[i] = false;
    ReleaseSRWLockExclusive(&wsock_lock);
    if (was_claimed) {
        WP_WARN("anchor %d given back while %ld slot(s) still named it", fd, held);
    }
    WP_TRACE("free anchor %d", fd);
}

/* A guest slot that named @fd is going away without closing a socket (an epoll
 * instance, say): drop its reference so the number can be reused. */
void wp_socket_anchor_unref(int fd)
{
    if (wsock_index(fd) < 0) {
        return;
    }
    wsock_anchor_release(fd, "slot dropped without closing");
}

/* The far end of @s as "host:port", or "?" when it has none. Every address space
 * of a run shares this one anchor table, so a bare anchor number does not say
 * *which* connection a descriptor is - this is what makes a trace readable
 * when a guest forks and both sides hold ends of the same connection. */
static const char* wsock_peer_str(SOCKET s)
{
    /* An IPv6 literal is at most 45 characters, plus "[...]:port" and a NUL;
     * 128 leaves room for anything inet_ntop can produce. */
    static char buf[128];
    struct sockaddr_in6 a6;
    struct sockaddr_in  a4;
    int len;

    if (s == INVALID_SOCKET) {
        return "?";
    }
    len = sizeof(a6);
    if (getpeername(s, (struct sockaddr*)&a6, &len) == 0) {
        if (a6.sin6_family == AF_INET6) {
            char ip[64];
            if (inet_ntop(AF_INET6, &a6.sin6_addr, ip, sizeof(ip))) {
                snprintf(buf, sizeof(buf), "[%s]:%u", ip, ntohs(a6.sin6_port));
                return buf;
            }
        }
    }
    len = sizeof(a4);
    if (getpeername(s, (struct sockaddr*)&a4, &len) == 0 &&
        a4.sin_family == AF_INET) {
        char ip[32];
        if (inet_ntop(AF_INET, &a4.sin_addr, ip, sizeof(ip))) {
            snprintf(buf, sizeof(buf), "%s:%u", ip, ntohs(a4.sin_port));
            return buf;
        }
    }
    return "?";
}

static int wsock_fd_alloc(SOCKET s)
{
    int fd = wp_socket_alloc_anchor();
    int i;
    if (fd < 0) {
        return -1;
    }
    i = wsock_index(fd);
    AcquireSRWLockExclusive(&wsock_lock);
    wsock_fds[i] = s;
    /* A fresh generation, never 0 (0 reads as "not a live anchor"): this is what
     * a guest slot files alongside the anchor number, so that a slot outliving
     * its anchor can recognise the number has been handed to someone else. */
    wsock_fds_gen[i] = (uint64_t)InterlockedIncrement64(&wsock_fds_gen_next);
    ReleaseSRWLockExclusive(&wsock_lock);
    WP_TRACE("fd %d <- socket %p (gen %llu)", fd, (void*)s,
             (unsigned long long)wsock_fds_gen[i]);
    return fd;
}

/* ------------------------------------------------------------------------ */
/* Enumeration translation                                                   */
/* ------------------------------------------------------------------------ */

static int lk_domain_to_win(int domain)
{
    switch (domain) {
    case LK_AF_UNIX:  return AF_UNIX;
    case LK_AF_INET:  return AF_INET;
    case LK_AF_INET6: return AF_INET6;
    default:          return -1;
    }
}

static int win_domain_to_lk(int domain)
{
    switch (domain) {
    case AF_UNIX:  return LK_AF_UNIX;
    case AF_INET:  return LK_AF_INET;
    case AF_INET6: return LK_AF_INET6;
    default:       return domain;
    }
}

static int lk_type_to_win(int type)
{
    /* The SOCK_* base values agree; only the Linux-only flags have to go */
    switch (type & LK_SOCK_TYPE_MASK) {
    case LK_SOCK_STREAM:    return SOCK_STREAM;
    case LK_SOCK_DGRAM:     return SOCK_DGRAM;
    case LK_SOCK_SEQPACKET: return SOCK_SEQPACKET;
    default:                return -1;
    }
}

static DWORD lk_msg_to_win(int flags)
{
    DWORD win = 0;
    if (flags & LK_MSG_OOB)       win |= MSG_OOB;
    if (flags & LK_MSG_PEEK)      win |= MSG_PEEK;
    if (flags & LK_MSG_DONTROUTE) win |= MSG_DONTROUTE;
    if (flags & LK_MSG_WAITALL)   win |= MSG_WAITALL;
    /* MSG_DONTWAIT / MSG_NOSIGNAL have no WinSock equivalent: the former is
     * covered by setting the socket non-blocking, the latter is meaningless
     * without SIGPIPE. */
    return win;
}

static int lk_level_to_win(int level)
{
    /* Only SOL_SOCKET differs (Linux 1, WinSock 0xffff); the IPPROTO_* levels
     * keep their values */
    return (level == LK_SOL_SOCKET) ? SOL_SOCKET : level;
}

static int lk_sockopt_to_win(int level, int opt)
{
    if (level != LK_SOL_SOCKET) {
        /* IPPROTO_TCP / IPPROTO_IP / IPPROTO_IPV6 option values agree for the
         * ones in use (TCP_NODELAY 1, IPV6_V6ONLY 27, ...) */
        return (level == LK_IPPROTO_IP || level == LK_IPPROTO_TCP ||
                level == LK_IPPROTO_IPV6) ? opt : -1;
    }
    switch (opt) {
    case LK_SO_DEBUG:     return SO_DEBUG;
    case LK_SO_REUSEADDR: return SO_REUSEADDR;
    case LK_SO_TYPE:      return SO_TYPE;
    case LK_SO_ERROR:     return SO_ERROR;
    case LK_SO_DONTROUTE: return SO_DONTROUTE;
    case LK_SO_BROADCAST: return SO_BROADCAST;
    case LK_SO_SNDBUF:    return SO_SNDBUF;
    case LK_SO_RCVBUF:    return SO_RCVBUF;
    case LK_SO_KEEPALIVE: return SO_KEEPALIVE;
    case LK_SO_OOBINLINE: return SO_OOBINLINE;
    case LK_SO_LINGER:    return SO_LINGER;
    case LK_SO_RCVTIMEO:  return SO_RCVTIMEO;
    case LK_SO_SNDTIMEO:  return SO_SNDTIMEO;
    case LK_SO_REUSEPORT: return SO_REUSEADDR;  /* no WinSock equivalent */
    default:              return -1;
    }
}

#if WP_GUEST_UAPI
#define wp_POLLIN   0x001
#define wp_POLLPRI  0x002
#define wp_POLLOUT  0x004
#define wp_POLLERR  0x008
#define wp_POLLHUP  0x010
#define wp_POLLNVAL 0x020
#else
/* The caller's numbering is the POSIX one (winposix/include/poll.h). MinGW
 * spells POLLIN as POLLRDNORM|POLLRDBAND in <winsock2.h>, so taking POLLIN
 * from there would turn a single caller bit into a two-bit mask. The layer
 * therefore uses its own values here and only folds WinSock's aliases on the
 * way out (win_poll_to_lk). */
#define wp_POLLIN   0x001
#define wp_POLLPRI  0x002
#define wp_POLLOUT  0x004
#define wp_POLLERR  0x008
#define wp_POLLHUP  0x010
#define wp_POLLNVAL 0x020
#endif

static short lk_poll_to_win(short events)
{
    short win = 0;
    if (events & wp_POLLIN)  win |= POLLRDNORM;
    if (events & wp_POLLPRI) win |= POLLRDBAND;
    if (events & wp_POLLOUT) win |= POLLWRNORM;
    return win;
}

static short win_poll_to_lk(short events)
{
    short lk = 0;
    if (events & (POLLRDNORM | POLLRDBAND)) lk |= wp_POLLIN;
    if (events & POLLWRNORM) lk |= wp_POLLOUT;
    if (events & POLLERR)    lk |= wp_POLLERR;
    if (events & POLLHUP)    lk |= wp_POLLHUP;
    if (events & POLLNVAL)   lk |= wp_POLLNVAL;
    return lk;
}

/*
 * sockaddr conversion: the layouts are identical (the guest is LP64 as well),
 * only the address-family *values* differ for IPv6. Unknown families are
 * rejected instead of leaking a raw number WinSock would misinterpret.
 */
static int addr_to_win(const void* src, int len, struct sockaddr_storage* dst, int* out_len)
{
    if (!src || len <= 0) {
        *out_len = 0;
        return 0;
    }
    if (len > (int)sizeof(*dst)) {
        len = (int)sizeof(*dst);
    }
    memset(dst, 0, sizeof(*dst));
    memcpy(dst, src, (size_t)len);
    switch (dst->ss_family) {
    case LK_AF_UNIX:
    case LK_AF_INET:
        break;
    case LK_AF_INET6:
        dst->ss_family = AF_INET6;
        break;
    default:
        errno = EAFNOSUPPORT;
        return -1;
    }
    *out_len = len;
    return 1;
}

static void addr_from_win(void* dst, int* len, const struct sockaddr_storage* src, int src_len)
{
    struct sockaddr_storage tmp;
    int n = src_len;
    if (!dst || !len || n <= 0) {
        return;
    }
    if (n > (int)sizeof(tmp)) n = (int)sizeof(tmp);
    memcpy(&tmp, src, (size_t)n);
    tmp.ss_family = (ADDRESS_FAMILY)win_domain_to_lk(tmp.ss_family);
    if (*len < n) {
        n = *len;
    }
    memcpy(dst, &tmp, (size_t)n);
    *len = n;
}

/* ------------------------------------------------------------------------ */
/* Data path helpers                                                         */
/* ------------------------------------------------------------------------ */

/* Layout of the POSIX iovec winposix hands over; this file does not include
 * the POSIX headers, so it must match winposix/include/sys/uio.h */
struct wsock_iov {
    void*  base;
    size_t len;
};

static int iov_to_wsabuf(const void* iov, int count, WSABUF* out)
{
    const struct wsock_iov* v = (const struct wsock_iov*)iov;
    int i;
    if (count < 0 || count > WSOCK_POLL_MAX) {
        errno = EINVAL;
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (v[i].len > (size_t)ULONG_MAX) {
            errno = EINVAL;
            return -1;
        }
        out[i].buf = (char*)v[i].base;
        out[i].len = (ULONG)v[i].len;
    }
    return count;
}

/* ------------------------------------------------------------------------ */
/* Creation                                                                  */
/* ------------------------------------------------------------------------ */

int wp_socket_create(int domain, int type, int protocol)
{
    int wd, wt, fd;
    int nonblock = (type & LK_SOCK_NONBLOCK) ? 1 : 0;
    SOCKET s;

    wp_socket_init();
    wd = lk_domain_to_win(domain);
    if (wd < 0) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    wt = lk_type_to_win(type);
    if (wt < 0) {
        errno = EPROTONOSUPPORT;
        return -1;
    }
    s = WSASocketW(wd, wt, protocol, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (s == INVALID_SOCKET) {
        wsock_set_errno();
        return -1;
    }
    if (wd == AF_INET6) {
        /* Windows defaults an IPv6 socket to v6-only, Linux to dual-stack: a
         * guest that binds "::" (busybox nc, many servers) expects the latter,
         * and with the Windows default its listener silently refuses every
         * IPv4 connection. Best effort - a socket that will not take the
         * option is still usable. */
        DWORD off = 0;
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&off, sizeof(off));
    }
    if (nonblock) {
        u_long nb = 1;
        if (ioctlsocket(s, FIONBIO, &nb) == SOCKET_ERROR) {
            wsock_set_errno();
            closesocket(s);
            return -1;
        }
    }
    fd = wsock_fd_alloc(s);
    if (fd < 0) {
        closesocket(s);
    }
    return fd;
}

int wp_socket_pair(int domain, int type, int protocol, int sv[2])
{
    SOCKET listener = INVALID_SOCKET, client = INVALID_SOCKET, server = INVALID_SOCKET;
    struct sockaddr_in addr;
    int addrlen = sizeof(addr);
    int nonblock = (type & LK_SOCK_NONBLOCK) ? 1 : 0;
    int fd0, fd1;
    const char* step = "init";

    (void)protocol;
    if (!sv) {
        errno = EFAULT;
        return -1;
    }
    if (domain != LK_AF_UNIX && domain != LK_AF_INET && domain != LK_AF_INET6) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    if ((type & LK_SOCK_TYPE_MASK) != LK_SOCK_STREAM) {
        /* Only stream pairs are emulated (over a loopback TCP connection) */
        errno = EOPNOTSUPP;
        return -1;
    }

    wp_socket_init();

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    step = "WSASocketW(listener)";
    listener = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (listener == INVALID_SOCKET) {
        goto fail;
    }
    step = "bind";
    if (bind(listener, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        goto fail;
    }
    step = "getsockname";
    if (getsockname(listener, (struct sockaddr*)&addr, &addrlen) == SOCKET_ERROR) {
        goto fail;
    }
    step = "listen";
    if (listen(listener, 1) == SOCKET_ERROR) {
        goto fail;
    }

    step = "WSASocketW(client)";
    client = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (client == INVALID_SOCKET) {
        goto fail;
    }
    step = "connect";
    if (connect(client, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        goto fail;
    }
    step = "accept";
    server = accept(listener, NULL, NULL);
    if (server == INVALID_SOCKET) {
        goto fail;
    }
    {
        struct sockaddr_in la = {}; int ll = sizeof(la);
        getsockname(listener, (struct sockaddr*)&la, &ll);
        struct sockaddr_in ca = {}; int cl = sizeof(ca);
        getpeername(server, (struct sockaddr*)&ca, &cl);
        WP_TRACE("pair: listener port %d, server peer 127.0.0.1:%d",
                    ntohs(la.sin_port), ntohs(ca.sin_port));
    }
    closesocket(listener);
    listener = INVALID_SOCKET;

    if (nonblock) {
        u_long nb = 1;
        ioctlsocket(client, FIONBIO, &nb);
        ioctlsocket(server, FIONBIO, &nb);
    }

    step = "wsock_fd_alloc(client)";
    fd0 = wsock_fd_alloc(client);
    if (fd0 < 0) {
        goto fail;
    }
    step = "wsock_fd_alloc(server)";
    fd1 = wsock_fd_alloc(server);
    if (fd1 < 0) {
        wp_socket_close(fd0);
        goto fail;
    }
    sv[0] = fd0;
    sv[1] = fd1;
    return 0;

fail:
    WP_WARN("socketpair failed at %s (WSA error %d)", step, WSAGetLastError());
    if (listener != INVALID_SOCKET) closesocket(listener);
    if (client != INVALID_SOCKET)   closesocket(client);
    if (server != INVALID_SOCKET)   closesocket(server);
    wsock_set_errno();
    return -1;
}

int wp_socket_dup(int fd)
{
    SOCKET s = wsock_fd_get(fd);
    WSAPROTOCOL_INFOW info;
    SOCKET dup;
    int nfd;

    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (WSADuplicateSocketW(s, GetCurrentProcessId(), &info) != 0) {
        wsock_set_errno();
        return -1;
    }
    dup = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
                     &info, 0, WSA_FLAG_OVERLAPPED);
    if (dup == INVALID_SOCKET) {
        wsock_set_errno();
        return -1;
    }
    nfd = wsock_fd_alloc(dup);
    if (nfd < 0) {
        closesocket(dup);
    }
    return nfd;
}

int wp_socket_close(int fd)
{
    SOCKET s = wsock_fd_take(fd);
    WP_TRACE("close anchor %d (socket %p)", fd, (void*)s);
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    /* The socket goes first: its handle value may be recycled immediately, and
     * the anchor (a plain CRT "NUL" file) is what _close() actually releases. */
    {
        struct sockaddr_storage peer;
        int plen = (int)sizeof(peer);
        if (getpeername(s, (struct sockaddr*)&peer, &plen) == 0) {
            struct sockaddr_in* in = (struct sockaddr_in*)&peer;
            unsigned char* ip = (unsigned char*)&in->sin_addr;
            WP_TRACE("close: peer=%d.%d.%d.%d:%d", ip[0], ip[1], ip[2], ip[3], ntohs(in->sin_port));
        } else {
            WP_TRACE("close: getpeername err=%d (not connected?)", WSAGetLastError());
        }
    }
    if (closesocket(s) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        WP_TRACE("closesocket FAILED on fd %d (socket %p) err=%d", fd, (void*)s, err);
        wsock_anchor_release(fd, "closesocket failed");
        errno = wsock_errno_of(err);
        return -1;
    }
    WP_TRACE("closesocket OK on fd %d (socket %p)", fd, (void*)s);
    /* The socket is gone with this call, but the CRT *number* only goes back to
     * the fd table when the last guest slot naming it is gone too - otherwise a
     * still-live slot would find its number handed to an unrelated file (see
     * wsock_fds_refs). This call drops the closing slot's own reference. */
    wsock_anchor_release(fd, "socket closed");
    return 0;
}

int wp_socket_set_nonblock(int fd, int on)
{
    SOCKET s = wsock_fd_get(fd);
    u_long nb = on ? 1 : 0;
    WP_TRACE("set_nonblock(fd=%d on=%d sock=%p)", fd, on, (void*)(uintptr_t)s);
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (ioctlsocket(s, FIONBIO, &nb) == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Connection setup                                                          */
/* ------------------------------------------------------------------------ */

int wp_socket_bind(int fd, const void* addr, int len)
{
    SOCKET s = wsock_fd_get(fd);
    struct sockaddr_storage st;
    int wlen = 0;
    int have;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    have = addr_to_win(addr, len, &st, &wlen);
    if (have < 0) {
        return -1;
    }
    if (bind(s, (struct sockaddr*)&st, wlen) == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    return 0;
}

int wp_socket_listen(int fd, int backlog)
{
    SOCKET s = wsock_fd_get(fd);
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (listen(s, backlog) == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    return 0;
}

int wp_socket_accept(int fd, void* addr, int* len, int flags)
{
    SOCKET s = wsock_fd_get(fd);
    struct sockaddr_storage st;
    int stlen = sizeof(st);
    SOCKET n;
    int nfd;
    int nonblock;

    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    /* SOCK_NONBLOCK arrives in the Linux flag position; SOCK_CLOEXEC has no
     * Windows equivalent (handles are not inherited by exec here). */
    nonblock = (flags & LK_SOCK_NONBLOCK) ? 1 : 0;

    n = accept(s, addr ? (struct sockaddr*)&st : NULL, addr ? &stlen : NULL);
    if (n == INVALID_SOCKET) {
        wsock_set_errno();
        return -1;
    }
    if (addr && len) {
        addr_from_win(addr, len, &st, stlen);
    }
    if (nonblock) {
        u_long nb = 1;
        ioctlsocket(n, FIONBIO, &nb);
    }
    nfd = wsock_fd_alloc(n);
    if (nfd < 0) {
        closesocket(n);
    }
    WP_TRACE("accept -> anchor %d (socket %p)", nfd, (void*)n);
    return nfd;
}

int wp_socket_connect(int fd, const void* addr, int len)
{
    SOCKET s = wsock_fd_get(fd);
    struct sockaddr_storage st;
    int wlen = 0;
    int have;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    have = addr_to_win(addr, len, &st, &wlen);
    if (have < 0) {
        return -1;
    }
    /* Connecting a datagram socket to the unspecified address means the local
     * host, and Linux says so in the kernel: __ip4_datagram_connect() rewrites
     * INADDR_ANY to INADDR_LOOPBACK and __ip6_datagram_connect() does the same
     * for in6addr_any, so the call *succeeds*. WinSock has no such rule and
     * answers WSAEADDRNOTAVAIL.
     *
     * Making the substitution here rather than failing is what a guest expects:
     * musl probes with exactly this connect (a UDP socket, then the same over
     * IPv6, before falling back to an nscd socket), and the refusal left errno
     * set to a network error that the caller then reported as the reason its
     * own, entirely unrelated, call had failed. */
    if (st.ss_family == AF_INET) {
        const struct sockaddr_in* in4 = (const struct sockaddr_in*)&st;
        if (in4->sin_addr.s_addr == htonl(INADDR_ANY)) {
            struct sockaddr_in* m4 = (struct sockaddr_in*)&st;
            m4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        }
    } else if (st.ss_family == AF_INET6) {
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)&st;
        if (IN6_IS_ADDR_UNSPECIFIED(&in6->sin6_addr)) {
            struct sockaddr_in6* m6 = (struct sockaddr_in6*)&st;
            m6->sin6_addr = in6addr_loopback;
        }
    } else if (st.ss_family == AF_UNIX) {
        /* A unix socket whose path is not there is ENOENT on Linux, and musl
         * leans on that hard: __nscd_query() reads only EACCES, ECONNREFUSED
         * and ENOENT as "no nscd is running" and falls back to the passwd
         * files, while *any* other errno makes it give up. WinSock answers
         * WSAENETDOWN, so getgrouplist() bailed out before it ever opened
         * /etc/group and returned nothing but the caller's primary gid.
         *
         * That was silent for every guest process - busybox `id -G root`
         * printed just "0" - until OpenSSH's initgroups() made it fatal, which
         * is where it was finally noticed. So the lookup Linux does is done
         * here instead of trusting whichever code the host happens to pick.
         * The path is already host-mapped by the time it gets here. */
        const struct wsock_sockaddr_un* un = (const struct wsock_sockaddr_un*)&st;
        if (un->sun_path[0] != '\0') {
            uint16_t* wpath = wp_utf8_to_utf16(un->sun_path);
            DWORD attrs = wpath ? GetFileAttributesW(wpath) : INVALID_FILE_ATTRIBUTES;
            free(wpath);
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                errno = ENOENT;
                return -1;
            }
        }
    }
    if (connect(s, (struct sockaddr*)&st, wlen) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        /* A non-blocking connect that is *in progress* is not a failure: Winsock
         * reports WSAEWOULDBLOCK where POSIX says EINPROGRESS, and a guest that
         * distinguishes the two - which is what makes connect() + poll() work -
         * would take the EAGAIN for "try again later" and drop the attempt. */
        if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
            errno = EINPROGRESS;
            return -1;
        }
        wsock_set_errno();
        return -1;
    }
    return 0;
}

int wp_socket_getsockname(int fd, void* addr, int* len)
{
    SOCKET s = wsock_fd_get(fd);
    struct sockaddr_storage st;
    int stlen = sizeof(st);
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (getsockname(s, (struct sockaddr*)&st, &stlen) == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    addr_from_win(addr, len, &st, stlen);
    return 0;
}

int wp_socket_getpeername(int fd, void* addr, int* len)
{
    SOCKET s = wsock_fd_get(fd);
    struct sockaddr_storage st;
    int stlen = sizeof(st);
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (getpeername(s, (struct sockaddr*)&st, &stlen) == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    addr_from_win(addr, len, &st, stlen);
    return 0;
}

int wp_socket_shutdown(int fd, int how)
{
    SOCKET s = wsock_fd_get(fd);
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (shutdown(s, how) == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    return 0;
}

int wp_socket_setsockopt(int fd, int level, int opt, const void* val, int len)
{
    SOCKET s = wsock_fd_get(fd);
    int wopt;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    wopt = lk_sockopt_to_win(level, opt);
    if (wopt < 0) {
        errno = ENOPROTOOPT;
        return -1;
    }
    if (setsockopt(s, lk_level_to_win(level), wopt, (const char*)val, len) == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    return 0;
}

int wp_socket_getsockopt(int fd, int level, int opt, void* val, int* len)
{
    SOCKET s = wsock_fd_get(fd);
    int wopt;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    /* IP_OPTIONS is the one option whose *get* has to be synthesised.
     *
     * Linux reports the IP options the peer actually put on the connection, and
     * for a plain TCP peer there are none: the call succeeds and reports a
     * length of 0. WinSock instead succeeds with a length of 4 and leaves the
     * caller's buffer untouched, so the guest reads back whatever was on its
     * stack. Guest sockets here are direct loopback forwards, so no peer can
     * ever attach options: report the empty answer Linux would.
     *
     * This is not cosmetic. OpenSSH's check_ip_options() treats a non-zero
     * length as a routing-source attack and calls fatal() - so sshd exited 255
     * on the "Connection from ... with IP opts: 80 00 00 00" line, before
     * sshd_exchange_identification() ever sent a banner, and the client saw a
     * bare RST (kex_exchange_identification: Connection reset by peer).
     */
    if (level == LK_IPPROTO_IP && opt == LK_IP_OPTIONS) {
        *len = 0;
        return 0;
    }
    wopt = lk_sockopt_to_win(level, opt);
    if (wopt < 0) {
        errno = ENOPROTOOPT;
        return -1;
    }
    if (getsockopt(s, lk_level_to_win(level), wopt, (char*)val, len) == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    return 0;
}

int wp_socket_ioctl(int fd, unsigned long request, void* arg)
{
    SOCKET s = wsock_fd_get(fd);
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (request == LK_FIONBIO) {
        u_long nb = (arg && *(int*)arg) ? 1 : 0;
        if (ioctlsocket(s, FIONBIO, &nb) == SOCKET_ERROR) {
            wsock_set_errno();
            return -1;
        }
        return 0;
    }
    if (request == LK_FIONREAD) {
        u_long avail = 0;
        if (!arg) {
            errno = EFAULT;
            return -1;
        }
        if (ioctlsocket(s, FIONREAD, &avail) == SOCKET_ERROR) {
            wsock_set_errno();
            return -1;
        }
        *(int*)arg = (int)avail;
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

/* ------------------------------------------------------------------------ */
/* Data path                                                                 */
/* ------------------------------------------------------------------------ */

/* Is there a byte waiting on the socket behind @fd? 1 yes, 0 after @timeout_ms
 * with nothing, -1 on error (errno set).
 *
 * The userland calls this in front of a blocking recv() so the wait can be
 * sliced: the host recv() blocks inside the emulator, and the emulator's guest
 * signals cannot reach it there (see userland_wait_socket_readable()). A
 * readiness probe is the portable way to give that loop a heartbeat - Winsock
 * select() takes the SOCKET, not the CRT anchor the guest's number stands for. */
int wp_socket_wait_readable(int fd, int timeout_ms)
{
    SOCKET s = wsock_fd_get(fd);
    fd_set rf;
    struct timeval tv;

    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    FD_ZERO(&rf);
    FD_SET(s, &rf);
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int rc = select(0, &rf, NULL, NULL, &tv);
    if (rc == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    return rc > 0 ? 1 : 0;
}

long wp_socket_read(int fd, void* buf, size_t len)
{
    SOCKET s = wsock_fd_get(fd);
    int n;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (len > (size_t)INT_MAX) {
        len = (size_t)INT_MAX;
    }
    n = recv(s, (char*)buf, (int)len, 0);
    if (n == 0) {
        WP_TRACE("recv EOF on fd %d (socket %p)", fd, (void*)s);
    } else if (n > 0) {
        WP_TRACE("recv %ld byte(s) on fd %d (peer %s)", n, fd, wsock_peer_str(s));
    }
    if (n == SOCKET_ERROR) {
        int werr = WSAGetLastError();
        wsock_set_errno();
        if (werr != WSAEWOULDBLOCK) {
            WP_TRACE("recv err %d on fd %d (socket %p) errno=%d", werr, fd, (void*)s, errno);
        }
        return -1;
    }
    return n;
}

long wp_socket_write(int fd, const void* buf, size_t len)
{
    SOCKET s = wsock_fd_get(fd);
    int n;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (len > (size_t)INT_MAX) {
        len = (size_t)INT_MAX;
    }
    n = send(s, (const char*)buf, (int)len, 0);
    if (n == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    WP_TRACE("sent %ld byte(s) on fd %d (peer %s)", n, fd, wsock_peer_str(s));
    return n;
}

long wp_socket_sendto(int fd, const void* buf, size_t len, int flags,
                       const void* addr, int alen)
{
    SOCKET s = wsock_fd_get(fd);
    struct sockaddr_storage st;
    int wlen = 0;
    int have;
    int n;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    have = addr_to_win(addr, alen, &st, &wlen);
    if (have < 0) {
        return -1;
    }
    if (len > (size_t)INT_MAX) {
        len = (size_t)INT_MAX;
    }
    n = sendto(s, (const char*)buf, (int)len, lk_msg_to_win(flags),
               have ? (struct sockaddr*)&st : NULL, wlen);
    if (n == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    return n;
}

long wp_socket_recvfrom(int fd, void* buf, size_t len, int flags,
                         void* addr, int* alen)
{
    SOCKET s = wsock_fd_get(fd);
    struct sockaddr_storage st;
    int stlen = sizeof(st);
    int n;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (len > (size_t)INT_MAX) {
        len = (size_t)INT_MAX;
    }
    n = recvfrom(s, (char*)buf, (int)len, lk_msg_to_win(flags),
                 addr ? (struct sockaddr*)&st : NULL, addr ? &stlen : NULL);
    if (n == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    if (addr && alen) {
        addr_from_win(addr, alen, &st, stlen);
    }
    return n;
}

long wp_socket_send_iov(int fd, const void* iov, int iovcnt, int flags,
                         const void* addr, int alen)
{
    SOCKET s = wsock_fd_get(fd);
    WSABUF bufs[WSOCK_POLL_MAX];
    DWORD sent = 0;
    int r;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (iov_to_wsabuf(iov, iovcnt, bufs) < 0) {
        return -1;
    }
    if (addr) {
        struct sockaddr_storage st;
        int wlen = 0;
        int have = addr_to_win(addr, alen, &st, &wlen);
        if (have < 0) {
            return -1;
        }
        r = WSASendTo(s, bufs, (DWORD)iovcnt, &sent, lk_msg_to_win(flags),
                      (struct sockaddr*)&st, wlen, NULL, NULL);
    } else {
        r = WSASend(s, bufs, (DWORD)iovcnt, &sent, lk_msg_to_win(flags), NULL, NULL);
    }
    if (r == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    return (long)sent;
}

long wp_socket_recv_iov(int fd, const void* iov, int iovcnt, int flags,
                         void* addr, int* alen)
{
    SOCKET s = wsock_fd_get(fd);
    WSABUF bufs[WSOCK_POLL_MAX];
    struct sockaddr_storage st;
    int stlen = sizeof(st);
    DWORD recvd = 0;
    DWORD wflags = lk_msg_to_win(flags);
    int r;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    if (iov_to_wsabuf(iov, iovcnt, bufs) < 0) {
        return -1;
    }
    if (addr) {
        r = WSARecvFrom(s, bufs, (DWORD)iovcnt, &recvd, &wflags,
                        (struct sockaddr*)&st, &stlen, NULL, NULL);
    } else {
        r = WSARecv(s, bufs, (DWORD)iovcnt, &recvd, &wflags, NULL, NULL);
    }
    if (r == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    if (addr && alen) {
        addr_from_win(addr, alen, &st, stlen);
    }
    return (long)recvd;
}

/* ------------------------------------------------------------------------ */
/* Readiness                                                                 */
/* ------------------------------------------------------------------------ */

int wp_socket_wait(int fd, short events, int timeout_ms)
{
    SOCKET s = wsock_fd_get(fd);
    WSAPOLLFD p;
    int r;
    if (s == INVALID_SOCKET) {
        errno = ENOTSOCK;
        return -1;
    }
    p.fd = s;
    p.events = lk_poll_to_win(events);
    p.revents = 0;
    r = WSAPoll(&p, 1, timeout_ms);
    if (r == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    if (r == 0) {
        return 0;
    }
    return win_poll_to_lk(p.revents);
}

int wp_socket_wait_many(const int* fds, const short* events, short* ready,
                         int count, int timeout_ms)
{
    WSAPOLLFD p[WSOCK_POLL_MAX];
    int i, r, n = 0;
    if (count < 0 || count > WSOCK_POLL_MAX) {
        errno = EINVAL;
        return -1;
    }
    for (i = 0; i < count; i++) {
        SOCKET s = wsock_fd_get(fds[i]);
        ready[i] = 0;
        if (s == INVALID_SOCKET) {
            continue;
        }
        p[n].fd = s;
        p[n].events = lk_poll_to_win(events[i]);
        p[n].revents = 0;
        n++;
    }
    if (!n) {
        return 0;
    }
    r = WSAPoll(p, (ULONG)n, timeout_ms);
    if (r == SOCKET_ERROR) {
        wsock_set_errno();
        return -1;
    }
    if (r == 0) {
        return 0;
    }
    {
        int k = 0;
        for (i = 0; i < count; i++) {
            if (wsock_fd_get(fds[i]) == INVALID_SOCKET) {
                continue;
            }
            if (p[k].revents) {
                ready[i] = win_poll_to_lk(p[k].revents);
            }
            k++;
        }
    }
    return r;
}
