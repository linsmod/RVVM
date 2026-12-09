/*
 * winposix/poll.h - poll(2) in the POSIX spelling.
 *
 * The values are the POSIX ones (POLLIN=1, POLLPRI=2, POLLOUT=4, ...) in both
 * modes; with WP_GUEST_UAPI=1 they happen to coincide with the Linux UAPI
 * numbering, which is why an emulator forwarding guest pollfd structs works
 * either way. The implementation is in winposix_fs.c.
 */

#ifndef WINPOSIX_POLL_H
#define WINPOSIX_POLL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define POLLIN   0x001
#define POLLPRI  0x002
#define POLLOUT  0x004
#define POLLERR  0x008
#define POLLHUP  0x010
#define POLLNVAL 0x020

typedef unsigned long nfds_t;

struct pollfd {
    int   fd;
    short events;
    short revents;
};

int wp_poll(struct pollfd* fds, nfds_t nfds, int timeout_ms);

#ifdef __cplusplus
}
#endif

#ifndef WP_NO_POLL_MACRO
#define poll(...) wp_poll(__VA_ARGS__)
#endif

#endif /* WINPOSIX_POLL_H */
