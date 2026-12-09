/*
 * compat_aliases.c - RVVM-side names on top of winposix.
 *
 * The POSIX-on-Win32 layer itself is winposix/ (its own project, its own
 * Makefile, its own header set). This file is the one place where RVVM's older
 * win_socket_* spellings are mapped onto wp_socket_*, so rvvm_user.c and the
 * win32 hosts keep compiling unchanged.
 *
 * Two names have no winposix equivalent and stay RVVM-only: the anchor
 * generation (win_socket_anchor_gen) and the readiness bit aliases
 * (WIN_POLLIN / WIN_POLLOUT), both of which exist because a guest fd table
 * needs to tell "which socket is fd 9 now" apart from "what fd 9 was".
 *
 * Nothing here is a second implementation: each function is a call through.
 */

#include "winposix_socket.h"

/* Socket layer: the anchor table has RVVM-specific semantics (generations,
 * references, an "is this number one of ours" test) that the standalone
 * library does not need, so the wrappers are here rather than there. */

void wp_socket_init(void);

int win_socket_init(void)
{
    wp_socket_init();
    return 0;
}

int win_socket_is_fd(int fd)
{
    return wp_socket_is_fd(fd);
}

int win_socket_alloc_anchor(void)
{
    return wp_socket_alloc_anchor();
}

void win_socket_free_anchor(int fd)
{
    wp_socket_free_anchor(fd);
}

void win_socket_anchor_ref(int fd)
{
    wp_socket_anchor_ref(fd);
}

void win_socket_anchor_unref(int fd)
{
    wp_socket_anchor_unref(fd);
}

uint64_t win_socket_anchor_gen(int fd)
{
    return wp_socket_anchor_gen(fd);
}

const char* win_socket_peer_str(int fd)
{
    return wp_socket_peer_str(fd);
}

int win_socket_create(int domain, int type, int protocol)
{
    return wp_socket_create(domain, type, protocol);
}

int win_socket_pair(int domain, int type, int protocol, int sv[2])
{
    return wp_socket_pair(domain, type, protocol, sv);
}

int win_socket_dup(int fd)
{
    return wp_socket_dup(fd);
}

int win_socket_close(int fd)
{
    return wp_socket_close(fd);
}

int win_socket_bind(int fd, const void* addr, int len)
{
    return wp_socket_bind(fd, addr, len);
}

int win_socket_listen(int fd, int backlog)
{
    return wp_socket_listen(fd, backlog);
}

int win_socket_accept(int fd, void* addr, int* len, int flags)
{
    return wp_socket_accept(fd, addr, len, flags);
}

int win_socket_connect(int fd, const void* addr, int len)
{
    return wp_socket_connect(fd, addr, len);
}

int win_socket_getsockname(int fd, void* addr, int* len)
{
    return wp_socket_getsockname(fd, addr, len);
}

int win_socket_getpeername(int fd, void* addr, int* len)
{
    return wp_socket_getpeername(fd, addr, len);
}

int win_socket_shutdown(int fd, int how)
{
    return wp_socket_shutdown(fd, how);
}

int win_socket_setsockopt(int fd, int level, int opt, const void* val, int len)
{
    return wp_socket_setsockopt(fd, level, opt, val, len);
}

int win_socket_getsockopt(int fd, int level, int opt, void* val, int* len)
{
    return wp_socket_getsockopt(fd, level, opt, val, len);
}

int win_socket_ioctl(int fd, unsigned long request, void* arg)
{
    return wp_socket_ioctl(fd, request, arg);
}

long win_socket_read(int fd, void* buf, size_t len)
{
    return wp_socket_read(fd, buf, len);
}

long win_socket_write(int fd, const void* buf, size_t len)
{
    return wp_socket_write(fd, buf, len);
}

long win_socket_sendto(int fd, const void* buf, size_t len, int flags,
                       const void* addr, int alen)
{
    return wp_socket_sendto(fd, buf, len, flags, addr, alen);
}

long win_socket_recvfrom(int fd, void* buf, size_t len, int flags,
                         void* addr, int* alen)
{
    return wp_socket_recvfrom(fd, buf, len, flags, addr, alen);
}

long win_socket_send_iov(int fd, const void* iov, int iovcnt, int flags,
                         const void* addr, int alen)
{
    return wp_socket_send_iov(fd, iov, iovcnt, flags, addr, alen);
}

long win_socket_recv_iov(int fd, void* iov, int iovcnt, int flags,
                         void* addr, int* alen)
{
    return wp_socket_recv_iov(fd, iov, iovcnt, flags, addr, alen);
}

int win_socket_set_nonblock(int fd, int on)
{
    return wp_socket_set_nonblock(fd, on);
}

int win_socket_wait(int fd, short events, int timeout_ms)
{
    return wp_socket_wait(fd, events, timeout_ms);
}

int win_socket_wait_many(const int* fds, const short* events, short* ready,
                         int count, int timeout_ms)
{
    return wp_socket_wait_many(fds, events, ready, count, timeout_ms);
}

/* Readability of a socket anchor, in the "1 ready / 0 timed out / -1 error"
 * shape rvvm_user.c's blocking-read slice loop expects. */
int win_socket_wait_readable(int fd, int timeout_ms)
{
    int r = wp_socket_wait(fd, 1 /* POLLIN */, timeout_ms);
    if (r <= 0) {
        return r;
    }
    return (r & 1) || (r & 0x10) /* POLLHUP counts as readable: read sees EOF */ ? 1 : 0;
}

