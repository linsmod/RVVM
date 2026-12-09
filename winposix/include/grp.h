/*
 * grp.h - getgroups()/setgroups() stubs (Windows has no supplementary groups).
 */

#ifndef WINPOSIX_GRP_H
#define WINPOSIX_GRP_H

#include <sys/types.h>

/* uid_t/gid_t are missing from MinGW entirely (shared guard with
 * unistd.h/sys/stat.h shims) */
#ifndef WINPOSIX_UIDGID
#define WINPOSIX_UIDGID
typedef unsigned int uid_t;
typedef unsigned int gid_t;
#endif

int getgroups(int size, gid_t list[]);
int setgroups(size_t size, const gid_t* list);

#endif /* WINPOSIX_GRP_H */