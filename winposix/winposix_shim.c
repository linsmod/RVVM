/*
 * winposix_shim.c - three kinds of bridges:
 *
 *  1. wp_* names that winposix/include/sys/socket.h promises but whose
 *     implementation lives in winposix_socket.c under wp_socket_* names.
 *  2. POSIX names MinGW/Winsock does not provide (socketpair/accept4/sendmsg/
 *     recvmsg) and ENOSYS stubs for calls with no Win32 equivalent.
 *  3. system calls a Linux caller spells through syscall(): the ones Win32
 *     can answer are dispatched to the wp_* implementation (getdents64 is
 *     the file-system walk), the rest still fail with ENOSYS.
 *
 * The Winsock-provided spellings (socket/bind/listen/accept/connect/...) are
 * deliberately NOT defined here: defining a global bind() next to Winsock's
 * dllimport bind() makes every internal Winsock call resolve to this shim.
 */

#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include "winposix_socket.h"

int wp_bind(int fd, const struct sockaddr* addr, socklen_t len)
{
    return wp_socket_bind(fd, addr, len);
}

int wp_listen(int fd, int backlog)
{
    return wp_socket_listen(fd, backlog);
}

int wp_accept(int fd, struct sockaddr* addr, socklen_t* addrlen)
{
    return wp_socket_accept(fd, addr, (int*)addrlen, 0);
}

int wp_accept4(int fd, struct sockaddr* addr, socklen_t* addrlen, int flags)
{
    return wp_socket_accept(fd, addr, (int*)addrlen, flags);
}

int wp_connect(int fd, const struct sockaddr* addr, socklen_t len)
{
    return wp_socket_connect(fd, addr, len);
}

int wp_getsockname(int fd, struct sockaddr* addr, socklen_t* addrlen)
{
    return wp_socket_getsockname(fd, addr, (int*)addrlen);
}

int wp_getpeername(int fd, struct sockaddr* addr, socklen_t* addrlen)
{
    return wp_socket_getpeername(fd, addr, (int*)addrlen);
}

ssize_t wp_sendto(int fd, const void* buf, size_t len, int flags,
                  const struct sockaddr* addr, socklen_t addrlen)
{
    return wp_socket_sendto(fd, buf, len, flags, addr, addrlen);
}

ssize_t wp_recvfrom(int fd, void* buf, size_t len, int flags,
                    struct sockaddr* addr, socklen_t* addrlen)
{
    return wp_socket_recvfrom(fd, buf, len, flags, addr, (int*)addrlen);
}

int wp_setsockopt(int fd, int level, int optname, const void* optval, socklen_t optlen)
{
    return wp_socket_setsockopt(fd, level, optname, optval, optlen);
}

int wp_getsockopt(int fd, int level, int optname, void* optval, socklen_t* optlen)
{
    return wp_socket_getsockopt(fd, level, optname, optval, (int*)optlen);
}

int wp_shutdown(int fd, int how)
{
    return wp_socket_shutdown(fd, how);
}

ssize_t wp_sendmsg(int fd, const struct msghdr* msg, int flags)
{
    /* No Win32 bridge for SCM_RIGHTS; report it the way the documented
     * limitation says instead of silently dropping the control buffer. */
    if (msg->msg_control && msg->msg_controllen) {
        errno = EINVAL;
        return -1;
    }
    return wp_socket_send_iov(fd, msg->msg_iov, (int)msg->msg_iovlen, flags,
                              msg->msg_name, (int)msg->msg_namelen);
}

ssize_t wp_recvmsg(int fd, struct msghdr* msg, int flags)
{
    int namelen = (int)msg->msg_namelen;
    ssize_t ret = wp_socket_recv_iov(fd, msg->msg_iov, (int)msg->msg_iovlen, flags,
                                     msg->msg_name, msg->msg_name ? &namelen : NULL);
    if (ret >= 0 && msg->msg_name) {
        msg->msg_namelen = (socklen_t)namelen;
    }
    msg->msg_controllen = 0;
    msg->msg_flags = 0;
    return ret;
}

/* Winsock has no socketpair()/accept4()/sendmsg()/recvmsg(). The header's
 * macros call wp_* directly; these spellings exist for callers that suppress
 * the macros or take a function address. */
#undef socketpair
#undef accept4
#undef sendmsg
#undef recvmsg

int socketpair(int domain, int type, int protocol, int sv[2])
{
    return wp_socket_pair(domain, type, protocol, sv);
}

int accept4(int fd, struct sockaddr* addr, socklen_t* addrlen, int flags)
{
    return wp_accept4(fd, addr, addrlen, flags);
}

ssize_t sendmsg(int fd, const struct msghdr* msg, int flags)
{
    return wp_sendmsg(fd, msg, flags);
}

ssize_t recvmsg(int fd, struct msghdr* msg, int flags)
{
    return wp_recvmsg(fd, msg, flags);
}

/* System V shared memory, ioctl and syscall have no Win32 equivalent; the
 * headers promise an ENOSYS stub so portable callers compile and fail
 * predictably. syscall() is the exception where a Win32 answer exists: the
 * guest-facing getdents64 walk. */
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/shm.h>
#include <unistd.h>

int shmget(key_t key, size_t size, int shmflg)
{
    (void)key; (void)size; (void)shmflg;
    errno = ENOSYS;
    return -1;
}

int shmctl(int shmid, int cmd, struct shmid_ds* buf)
{
    (void)shmid; (void)cmd; (void)buf;
    errno = ENOSYS;
    return -1;
}

void* shmat(int shmid, const void* shmaddr, int shmflg)
{
    (void)shmid; (void)shmaddr; (void)shmflg;
    errno = ENOSYS;
    return NULL;
}

int shmdt(const void* shmaddr)
{
    (void)shmaddr;
    errno = ENOSYS;
    return -1;
}

int ioctl(int fd, unsigned long request, ...)
{
    (void)fd; (void)request;
    errno = ENOSYS;
    return -1;
}

long syscall(long number, ...)
{
    va_list ap;
    long long a1 = 0, a2 = 0, a3 = 0;

    va_start(ap, number);
    a1 = va_arg(ap, long long);
    a2 = va_arg(ap, long long);
    a3 = va_arg(ap, long long);
    va_end(ap);

    switch (number) {
    case SYS_getdents64:
        /* The directory walk lives in winposix_fs.c; Linux callers reach it
         * through syscall(SYS_getdents64, ...) and must keep doing so here. */
        return (long)wp_getdents64((int)a1, (void*)(uintptr_t)a2, (size_t)a3);
    default:
        errno = ENOSYS;
        return -1;
    }
}
