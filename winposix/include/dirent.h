/*
 * dirent.h - POSIX layer additions (fdopendir; MinGW already provides
 * opendir/readdir/closedir). Implementation lives in winposix_fs.c.
 */

#ifndef WINPOSIX_DIRENT_H
#define WINPOSIX_DIRENT_H

#include_next <dirent.h>

DIR* fdopendir(int fd);

#endif /* WINPOSIX_DIRENT_H */
