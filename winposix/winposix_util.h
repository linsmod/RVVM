/*
 * winposix_util.h - the small amount of "runtime support" every layer needs:
 * atomics, a spinlock, alignment helpers, and errno mapping from Win32 codes.
 *
 * Deliberately self-contained: no RVVM headers, no <stdatomic.h> requirement
 * (GCC's __atomic builtins are used), no C11 threads. That keeps winposix
 * compilable with a bare MinGW-w64 toolchain and nothing else.
 */

#ifndef WINPOSIX_UTIL_H
#define WINPOSIX_UTIL_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef WINPOSIX_H
#include "winposix.h"
#endif

/* ------------------------------------------------------------------ */
/* Atomics                                                             */
/* ------------------------------------------------------------------ */
/*
 * These are the operations this layer actually uses, not a general atomic
 * API: a relaxed load, a compare-and-swap, and fences. GCC/clang provide them
 * through __atomic builtins on every architecture MinGW supports.
 */

#ifndef __ATOMIC_RELAXED
#define __ATOMIC_RELAXED 0
#define __ATOMIC_ACQUIRE 2
#define __ATOMIC_RELEASE 3
#define __ATOMIC_ACQ_REL 4
#define __ATOMIC_SEQ_CST 5
#endif

static inline uint32_t wp_atomic_load_u32(const void* addr)
{
    return __atomic_load_n((const uint32_t*)addr, __ATOMIC_RELAXED);
}

static inline uint32_t wp_atomic_load_u32_acq(const void* addr)
{
    return __atomic_load_n((const uint32_t*)addr, __ATOMIC_ACQUIRE);
}

static inline void wp_atomic_store_u32(void* addr, uint32_t val)
{
    __atomic_store_n((uint32_t*)addr, val, __ATOMIC_RELEASE);
}

static inline uint32_t wp_atomic_swap_u32(void* addr, uint32_t val)
{
    return __atomic_exchange_n((uint32_t*)addr, val, __ATOMIC_ACQ_REL);
}

static inline uint32_t wp_atomic_add_u32(void* addr, uint32_t val)
{
    return __atomic_add_fetch((uint32_t*)addr, val, __ATOMIC_ACQ_REL);
}

/* Returns true when the swap happened (old value equalled @expected). */
static inline bool wp_atomic_cas_u32(void* addr, uint32_t expected, uint32_t desired)
{
    return __atomic_compare_exchange_n((uint32_t*)addr, &expected, desired, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline void wp_atomic_fence(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline void wp_cpu_relax(void)
{
#if defined(__i386__) || defined(__x86_64__)
    __asm__ __volatile__("pause" : : : "memory");
#elif defined(__aarch64__)
    __asm__ __volatile__("isb sy" : : : "memory");
#else
    wp_atomic_fence();
#endif
}

/* ------------------------------------------------------------------ */
/* Spinlock                                                            */
/* ------------------------------------------------------------------ */
/*
 * A busy-wait lock, for regions that only ever take a few instructions and
 * are never held across a blocking call. Everything else in this layer that
 * can block must not run under one.
 *
 * Zero-initialised: `static wp_spinlock_t lock;` is valid.
 */

typedef struct {
    uint32_t flag;
} wp_spinlock_t;

#define WP_SPINLOCK_INIT {0}

static inline void wp_spin_lock(wp_spinlock_t* lock)
{
    uint32_t expected = 0;
    for (;;) {
        if (__atomic_compare_exchange_n(&lock->flag, &expected, 1, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return;
        }
        while (wp_atomic_load_u32(&lock->flag)) {
            wp_cpu_relax();
        }
        expected = 0;
    }
}

static inline bool wp_spin_try_lock(wp_spinlock_t* lock)
{
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&lock->flag, &expected, 1, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static inline void wp_spin_unlock(wp_spinlock_t* lock)
{
    __atomic_store_n(&lock->flag, 0, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------------ */
/* Alignment                                                           */
/* ------------------------------------------------------------------ */

static inline size_t wp_align_up(size_t x, size_t align)
{
    return (x + align - 1) & ~(align - 1);
}

static inline size_t wp_align_down(size_t x, size_t align)
{
    return x & ~(align - 1);
}

/* ------------------------------------------------------------------ */
/* Win32 -> errno                                                      */
/* ------------------------------------------------------------------ */

/* Translate GetLastError() into errno. Unknown codes become EIO, which is
 * what POSIX callers expect from "the OS said something we cannot name". */
void wp_set_errno_from_last_error(void);

/* Translate one Win32 error code into errno without touching GetLastError. */
int wp_errno_from_win32(unsigned long err);

#endif /* WINPOSIX_UTIL_H */
