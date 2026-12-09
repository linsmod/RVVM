/*
 * winposix_shim.c - POSIX spellings on top of the wp_socket_* entry points.
 *
 * The POSIX header (include/sys/socket.h) declares socket()/bind()/... as
 * function-like macros; this file provides the symbols for callers that take
 * the address of one of those names, or that suppress the macros. Every
 * function is a one-line forward, so there is no second implementation to
 * keep in sync.
 */

#include <sys/socket.h>

#undef socket
#undef socketpair
#undef bind
#undef listen
#undef accept
#undef accept4
#undef connect
#undef getsockname
#undef getpeername
#undef sendto
#undef recvfrom
#undef setsockopt
#undef getsockopt
#undef shutdown
#undef sendmsg
#undef recvmsg

int socket(int domain, int type, int protocol)
{
    return wp_socket_create(domain, type, protocol);
}

int socketpair(int domain, int type, int protocol, int sv[2])
{
    return wp_socket_pair(domain, type, protocol, sv);
}

int bind(int fd, const struct sockaddr* addr, socklen_t len)
{
    return wp_bind(fd, addr, len);
}

int listen(int fd, int backlog)
{
    return wp_listen(fd, backlog);
}

int accept(int fd, struct sockaddr* addr, socklen_t* addrlen)
{
    return wp_accept(fd, addr, addrlen);
}

int accept4(int fd, struct sockaddr* addr, socklen_t* addrlen, int flags)
{
    return wp_accept4(fd, addr, addrlen, flags);
}

int connect(int fd, const struct sockaddr* addr, socklen_t len)
{
    return wp_connect(fd, addr, len);
}

int getsockname(int fd, struct sockaddr* addr, socklen_t* addrlen)
{
    return wp_getsockname(fd, addr, addrlen);
}

int getpeername(int fd, struct sockaddr* addr, socklen_t* addrlen)
{
    return wp_getpeername(fd, addr, addrlen);
}

ssize_t sendto(int fd, const void* buf, size_t len, int flags,
               const struct sockaddr* addr, socklen_t addrlen)
{
    return wp_sendto(fd, buf, len, flags, addr, addrlen);
}

ssize_t recvfrom(int fd, void* buf, size_t len, int flags,
                 struct sockaddr* addr, socklen_t* addrlen)
{
    return wp_recvfrom(fd, buf, len, flags, addr, addrlen);
}

int setsockopt(int fd, int level, int optname, const void* optval, socklen_t optlen)
{
    return wp_setsockopt(fd, level, optname, optval, optlen);
}

int getsockopt(int fd, int level, int optname, void* optval, socklen_t* optlen)
{
    return wp_getsockopt(fd, level, optname, optval, optlen);
}

int shutdown(int fd, int how)
{
    return wp_shutdown(fd, how);
}

ssize_t sendmsg(int fd, const struct msghdr* msg, int flags)
{
    return wp_sendmsg(fd, msg, flags);
}

ssize_t recvmsg(int fd, struct msghdr* msg, int flags)
{
    return wp_recvmsg(fd, msg, flags);
}
