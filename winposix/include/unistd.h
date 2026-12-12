/*
 * unistd.h - the POSIX calls MinGW's own unistd.h does not declare.
 *
 * MinGW covers read/write/close/lseek/dup/access/getcwd; what is added here is
 * the pread/pwrite/pipe2/fdatasync family and the *at() calls, the identity
 * stubs, and the bits of the Windows-compatible subset that portable code
 * references. Implemented in winposix_fs.c.
 */

#ifndef WINPOSIX_UNISTD_H
#define WINPOSIX_UNISTD_H

#include_next <unistd.h>

#include <sys/types.h>

/* uid_t/gid_t are missing from MinGW entirely (shared guard with
 * sys/stat.h/grp.h shims) */
#ifndef WINPOSIX_UIDGID
#define WINPOSIX_UIDGID
typedef unsigned int uid_t;
typedef unsigned int gid_t;
#endif

int     pipe(int fds[2]);
int     pipe2(int fds[2], int flags);
ssize_t pread(int fd, void* buf, size_t count, long long offset);
ssize_t pwrite(int fd, const void* buf, size_t count, long long offset);
int     fsync(int fd);
int     fdatasync(int fd);
int     fchdir(int fd);
int     fcntl(int fd, int cmd, ...);
int     dup3(int oldfd, int newfd, int flags);
/* Always fails with ENOSYS: Windows has no process model to copy. Kept so
 * that portable code referencing fork() still compiles and fails at runtime
 * instead of at build time. Marked as an ordinary function signature so
 * GCC's built-in declaration check does not trip on it. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wbuiltin-declaration-mismatch"
#endif
extern pid_t fork(void);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
int     kill(pid_t pid, int sig);
long    gettid(void);
pid_t   getppid(void);
pid_t   setsid(void);
uid_t   getuid(void);
uid_t   geteuid(void);
gid_t   getgid(void);
gid_t   getegid(void);
int     setuid(uid_t uid);
int     setgid(gid_t gid);
ssize_t getrandom(void* buf, size_t len, unsigned flags);
int     memfd_create(const char* name, unsigned flags);
ssize_t readlinkat(int dirfd, const char* path, char* buf, size_t bufsiz);
int     symlinkat(const char* target, int dirfd, const char* linkpath);
ssize_t linkat(int fd1, const char* path1, int fd2, const char* path2, int flags);
int     renameat(int olddirfd, const char* oldpath, int newdirfd, const char* newpath);
int     faccessat(int dirfd, const char* path, int mode, int flags);
int     getpagesize(void);
long    syscall(long number, ...);

#ifndef SYS_getdents64
#define SYS_getdents64 217
#endif
/* The Win32 walk behind SYS_getdents64. It is a wp_* name rather than a POSIX
 * one because there is no getdents64() in MinGW; syscall(SYS_getdents64, ...)
 * forwards to it so callers written for Linux keep one spelling. */
ssize_t wp_getdents64(int fd, void* out, size_t size);

#endif /* WINPOSIX_UNISTD_H */
