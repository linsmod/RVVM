/*
 * winposix.h - Win32 implementations of a POSIX-shaped API, for cores that
 * want to be developed once and run on Windows without pulling in MSYS or
 * Cygwin.
 *
 * What this is: a small C library that gives you open()/read()/write()/
 * stat()/mkdtemp()/mmap()/poll()/socket()/socketpair()/threads/futex on top
 * of Win32 primitives. What this is not: a POSIX emulator. fork() does not
 * exist, POSIX signals are not delivered, and the places where Windows has
 * no answer are documented in README.md rather than emulated.
 *
 * Integration:
 *
 *   1. Add -Iwinposix/include -Iwinposix to the compile line.
 *   2. Compile winposix_fs.c winposix_socket.c winposix_thread.c
 *      (or link libwinposix.a).
 *   3. Call wp_winposix_init() once at startup if you want WSAStartup done
 *      early; every creating entry point does it lazily anyway.
 *
 * This file only holds the common configuration: logging hooks, feature
 * switches, and small helpers every layer uses. Each layer has its own
 * header next to it (winposix_fs.h, winposix_socket.h, winposix_thread.h).
 */

#ifndef WINPOSIX_H
#define WINPOSIX_H

/*
 * Logging
 * -------
 * The layer emits diagnostics through WP_TRACE (per-event, high volume) and
 * WP_WARN (something went wrong that the caller may have to act on). Both are
 * compiled in unless WP_NO_LOG is defined, and both go to stderr by default.
 *
 * To route them elsewhere, define WP_LOG_IMPL before including any winposix
 * header, or pass -DWP_LOG_IMPL=your_function and implement:
 *
 *     void your_function(const char* level, const char* fmt, va_list ap);
 *
 * RVVM does exactly this to keep its RVVM_TRC/RVVM_VERBOSE behaviour.
 */

#ifndef WP_NO_LOG
#include <stdarg.h>
#include <stdio.h>

#ifndef WP_LOG_IMPL
#define WP_LOG_IMPL wp_log_stderr
#endif

static inline void wp_log_stderr(const char* level, const char* fmt, va_list ap)
{
    fprintf(stderr, "[winposix %s] ", level);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
}

static inline void wp_log_emit(const char* level, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    WP_LOG_IMPL(level, fmt, ap);
    va_end(ap);
}

#define WP_TRACE(...) wp_log_emit("trace", __VA_ARGS__)
#define WP_WARN(...)  wp_log_emit("warn", __VA_ARGS__)
#else
#define WP_TRACE(...) ((void)0)
#define WP_WARN(...)  ((void)0)
#endif /* WP_NO_LOG */

/*
 * Feature switches
 * ----------------
 * All default to 0 so that a plain `cc winposix_*.c` behaves like a MinGW
 * program: no macros renamed under you.
 *
 * WP_REDIRECT_STAT   #define stat/fstat/lstat to wp_stat/wp_fstat/wp_lstat,
 *                    and struct stat to a POSIX-shaped wp_stat. RVVM needs
 *                    this; a normal caller usually does not.
 * WP_SOCKET_MACROS   #define socket()/bind()/... to the wp_* spellings, for
 *                    code written against the POSIX names.
 * WP_GUEST_UAPI      keep the Linux UAPI constant values (AF_INET6=10,
 *                    SO_REUSEADDR=2, POLLIN=1...) instead of MinGW's own.
 *                    Only an emulator forwarding guest syscalls wants this.
 */

#ifndef WP_REDIRECT_STAT
#define WP_REDIRECT_STAT 0
#endif

#ifndef WP_SOCKET_MACROS
#define WP_SOCKET_MACROS 1
#endif

#ifndef WP_GUEST_UAPI
#define WP_GUEST_UAPI 0
#endif

/*
 * Library-wide init/teardown
 * --------------------------
 * Idempotent. wp_winposix_init() does WSAStartup() and creates the shared
 * kernel objects; wp_winposix_deinit() is only needed if you unload the
 * library or want to release those before exit. Every creating entry point
 * calls wp_winposix_init() lazily, so calling it yourself is optional.
 */

void wp_winposix_init(void);
void wp_winposix_deinit(void);

/* Version of this layer, for "which copy is this" questions in bug reports. */
#define WP_VERSION "0.1.0"

#endif /* WINPOSIX_H */
