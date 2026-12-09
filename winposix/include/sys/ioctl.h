/*
 * sys/ioctl.h - POSIX layer (ioctl stub, returns ENOSYS).
 */

#ifndef WINPOSIX_SYS_IOCTL_H
#define WINPOSIX_SYS_IOCTL_H

int ioctl(int fd, unsigned long request, ...);

#endif /* WINPOSIX_SYS_IOCTL_H */