/*
 * fcntl.h - the fcntl command and *at() constants MinGW lacks.
 *
 * The O_* flag values are MinGW's own: callers open files with the CRT
 * spelling and the layer passes it straight through to _open/openat().
 */

#ifndef WINPOSIX_FCNTL_H
#define WINPOSIX_FCNTL_H

#include_next <fcntl.h>

#ifndef F_GETFD
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
#define F_SETOWN        8
#define F_GETOWN        9
#define F_DUPFD         0
#define F_DUPFD_CLOEXEC 1030
#define FD_CLOEXEC      1
#endif

/* Linux's O_DIRECTORY (00200000) has no CRT equivalent; openat() handles it by
 * opening the directory handle itself. Spelled out so portable code compiles. */
#ifndef O_DIRECTORY
#define O_DIRECTORY 00200000
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 00400000
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0x80000
#endif

int mkstemp(char* templ);
char* mkdtemp(char* templ);

#ifndef AT_FDCWD
#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_FOLLOW   0x400
#define AT_EMPTY_PATH       0x1000
#endif

int openat(int dirfd, const char* path, int flags, ...);

#endif /* WINPOSIX_FCNTL_H */
