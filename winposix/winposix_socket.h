/*
winposix_socket.h - BSD socket API on top of WinSock 2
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

#ifndef WINPOSIX_SOCKET_H
#define WINPOSIX_SOCKET_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Every entry point below takes POSIX numbering (AF_INET, SOCK_STREAM,
 * SO_REUSEADDR, MSG_WAITALL, POLLIN, ...) and translates it to the WinSock
 * spelling inside winposix_socket.c, which is the only translation unit that
 * includes <winsock2.h>. Two modes:
 *
 *  - WP_GUEST_UAPI=1 (see winposix.h): the numbers are the Linux UAPI ones,
 *    for an emulator forwarding guest syscalls untouched.
 *  - WP_GUEST_UAPI=0 (default): the numbers are MinGW's / POSIX's own, which
 *    is what ordinary code passes.
 *
 * All functions return -1 and set errno on failure, unless stated otherwise.
 */

/* Idempotent WSAStartup(); called lazily by every creating entry point */
void wp_socket_init(void);

/* Non-zero when this CRT fd is a WinSock socket owned by this layer */
int  wp_socket_is_fd(int fd);

/* The anchor's generation, or 0 when the number is not a live anchor.
 *
 * An anchor number is reused the instant it is freed, and every guest process of
 * a run shares this one table - so a guest slot that remembers "host fd 9" says
 * nothing about *which* socket 9 is by the time it is used again. A caller that
 * filed a descriptor under an anchor number remembers the generation it saw and
 * compares it against this one, which is what tells it apart from an anchor that
 * has since been handed to somebody else. */
uint64_t wp_socket_anchor_gen(int fd);

/* CRT fd anchor: a slot taken from the CRT fd table so that socket descriptors
 * get a numbering that cannot collide with ordinary files (and that read()/
 * close()/dup() can be dispatched on). Used for sockets and epoll instances. */
int  wp_socket_alloc_anchor(void);
void wp_socket_free_anchor(int fd);
void wp_socket_anchor_ref(int fd);
void wp_socket_anchor_unref(int fd);
/* The far end of this anchor's socket as "host:port", "?" if it has none.
 * Traces call this: a socket pointer is not an identity (the address is reused
 * the moment the socket is freed), but the peer is, and it survives a fork. */
const char* wp_socket_peer_str(int fd);

/* Creation */
int  wp_socket_create(int domain, int type, int protocol);
int  wp_socket_pair(int domain, int type, int protocol, int sv[2]);
int  wp_socket_dup(int fd);

/* Connection setup / metadata */
int  wp_socket_bind(int fd, const void* addr, int len);
int  wp_socket_listen(int fd, int backlog);
int  wp_socket_accept(int fd, void* addr, int* len, int flags);
int  wp_socket_connect(int fd, const void* addr, int len);
int  wp_socket_getsockname(int fd, void* addr, int* len);
int  wp_socket_getpeername(int fd, void* addr, int* len);
int  wp_socket_shutdown(int fd, int how);
int  wp_socket_setsockopt(int fd, int level, int opt, const void* val, int len);
int  wp_socket_getsockopt(int fd, int level, int opt, void* val, int* len);
int  wp_socket_ioctl(int fd, unsigned long request, void* arg);

/* Data path */
long wp_socket_read(int fd, void* buf, size_t len);
long wp_socket_write(int fd, const void* buf, size_t len);
long wp_socket_sendto(int fd, const void* buf, size_t len, int flags,
                       const void* addr, int alen);
long wp_socket_recvfrom(int fd, void* buf, size_t len, int flags,
                         void* addr, int* alen);
long wp_socket_send_iov(int fd, const void* iov, int iovcnt, int flags,
                         const void* addr, int alen);
long wp_socket_recv_iov(int fd, const void* iov, int iovcnt, int flags,
                         void* addr, int* alen);

/* Complete teardown of a socket fd: closesocket() + releases the CRT slot */
int  wp_socket_close(int fd);

/* Non-blocking mode */
int  wp_socket_set_nonblock(int fd, int on);

/* Readiness bits as this layer reports them. With WP_GUEST_UAPI=1 they are the
 * Linux UAPI values; otherwise they are WP_POLL_VALUE() of POLLIN etc., so that
 * a caller comparing against POLLIN sees the same bit it passed in. */
#if WP_GUEST_UAPI
#define wp_POLLIN   0x001
#define wp_POLLPRI  0x002
#define wp_POLLOUT  0x004
#define wp_POLLERR  0x008
#define wp_POLLHUP  0x010
#define wp_POLLNVAL 0x020
#endif

/* Readiness of a single socket fd.
 * Returns 0 on timeout, a wp_POLL* bit mask when ready, -1 on error. */
int  wp_socket_wait(int fd, short events, int timeout_ms);

/* Wait on a set of socket fds at once (WSAPoll). @ready receives a wp_POLL*
 * bit mask per entry. Returns the number of ready fds, 0 on timeout. */
int  wp_socket_wait_many(const int* fds, const short* events, short* ready,
                          int count, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif

