/*
 * sys/stat.h - POSIX-shaped struct stat plus the *at() family.
 *
 * MinGW's struct stat has no st_blksize/st_blocks and its *_stat64 helpers do
 * not report the same thing for directories as a file descriptor does, so the
 * layer fills a struct stat of its own on top of the Win32 handle APIs.
 *
 * With WP_REDIRECT_STAT=1 (see winposix.h) the names stat/fstat/lstat are
 * redirected to wp_stat/wp_fstat/wp_lstat and struct stat becomes wp_stat.
 * That is what an emulator needs; a normal program can leave it off and call
 * wp_stat() by name.
 */

#ifndef WINPOSIX_SYS_STAT_H
#define WINPOSIX_SYS_STAT_H

#ifdef __has_include
#if __has_include("winposix.h")
#include "winposix.h"
#endif
#endif

#include_next <sys/stat.h>

#include <sys/types.h>

/* uid_t/gid_t are missing from MinGW entirely (shared guard with
 * unistd.h/grp.h shims) */
#ifndef WINPOSIX_UIDGID
#define WINPOSIX_UIDGID
typedef unsigned int uid_t;
typedef unsigned int gid_t;
#endif

/* Avoid clashes with MinGW's stat macros/typedefs */
#undef stat
#undef fstat
#undef lstat

struct wp_stat {
    unsigned long long st_dev;
    unsigned long long st_ino;
    unsigned int       st_mode;
    unsigned int       st_nlink;
    unsigned int       st_uid;
    unsigned int       st_gid;
    unsigned long long st_rdev;
    long long          st_size;
    long long          st_blksize;
    long long          st_blocks;
    long long          st_atime;
    long long          st_mtime;
    long long          st_ctime;
};

int wp_stat(const char* path, struct wp_stat* buf);
int wp_lstat(const char* path, struct wp_stat* buf);
int wp_fstat(int fd, struct wp_stat* buf);

int fstatat(int dirfd, const char* path, struct wp_stat* buf, int flags);
int fchmod(int fd, mode_t mode);
int fchmodat(int dirfd, const char* path, mode_t mode, int flags);
int fchown(int fd, uid_t owner, gid_t group);
int fchownat(int dirfd, const char* path, uid_t owner, gid_t group, int flags);
int mkdirat(int dirfd, const char* path, mode_t mode);
int mknodat(int dirfd, const char* path, mode_t mode, unsigned long long dev);
int unlinkat(int dirfd, const char* path, int flags);
int umask(int mask);

#ifndef WP_REDIRECT_STAT
#define WP_REDIRECT_STAT 0
#endif

#if WP_REDIRECT_STAT
#define stat  wp_stat
#define fstat wp_fstat
#define lstat wp_lstat
#endif

#endif /* WINPOSIX_SYS_STAT_H */
