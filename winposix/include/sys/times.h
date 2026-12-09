/*
 * sys/times.h - POSIX layer (times, uses wall clock).
 */

#ifndef WINPOSIX_SYS_TIMES_H
#define WINPOSIX_SYS_TIMES_H

#include <sys/types.h>

#ifndef CLK_TCK
#define CLK_TCK 100
#endif

struct tms {
    clock_t tms_utime;
    clock_t tms_stime;
    clock_t tms_cutime;
    clock_t tms_cstime;
};

clock_t times(struct tms* buf);

#endif /* WINPOSIX_SYS_TIMES_H */