/*
 * winposix_thread.c - threads, futexes, events and sleeping on Win32.
 *
 * Why the shape below
 * -------------------
 * Win32 has threads but no futex: there is no "sleep while this word equals
 * this value" primitive. Two approaches are possible - poll the word from a
 * timer loop, or give every waiter its own kernel event and let the waker
 * signal it. The second is used here: it costs one event object per
 * concurrent waiter (a small, bounded set) and turns a wait into a real block
 * that wakes at once, instead of a 1 ms poll that burns CPU and adds latency.
 *
 * The waiters are kept in a small hash table keyed on the futex address. A
 * spinlock protects each bucket; it is never held across a blocking call, and
 * the wait itself drops it around the block.
 *
 * Sleeping uses a per-thread high-resolution waitable timer where available
 * (Win10 1803+), with a plain Sleep() fallback that rounds up to 1 ms.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* Per-thread storage: the DLL import with a TLS directory on mingw, __thread
 * elsewhere. Plain `static` would make every thread share one timer handle,
 * which is harmless but wasteful - a manual-reset timer per thread is what
 * lets two sleeps run with independent deadlines. */
#if defined(__GNUC__) && (defined(_WIN32) || defined(__CYGWIN__))
#define THREAD_LOCAL __thread
#elif defined(_MSC_VER)
#define THREAD_LOCAL __declspec(thread)
#else
#define THREAD_LOCAL
#endif

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "winposix_util.h"
#include "winposix_thread.h"

/* ------------------------------------------------------------------ */
/* Threads                                                             */
/* ------------------------------------------------------------------ */

struct wp_thread {
    HANDLE handle;
    void*  result;
};

/* CreateThread takes a DWORD-returning __stdcall function; the public body is
 * a plain void* -> void* call, so it is wrapped here rather than asking every
 * caller to know the ABI. */
typedef struct {
    wp_thread_func_t func;
    void*            arg;
    wp_thread_t*     thread;
} wp_thread_start_t;

static DWORD WINAPI wp_thread_trampoline(LPVOID arg)
{
    wp_thread_start_t start = *(wp_thread_start_t*)arg;
    void*             result;
    free(arg);
    result = start.func(start.arg);
    /* The body's return value has to outlive the thread object, because the
     * join happens after the thread has already exited - the object is freed
     * by join/detach, never here. */
    start.thread->result = result;
    return 0;
}

wp_thread_t* wp_thread_create(wp_thread_func_t func, void* arg, size_t stack_size)
{
    wp_thread_start_t* start;
    wp_thread_t*       thread;

    if (!func) {
        errno = EINVAL;
        return NULL;
    }
    thread = (wp_thread_t*)calloc(1, sizeof(*thread));
    start  = (wp_thread_start_t*)calloc(1, sizeof(*start));
    if (!thread || !start) {
        free(thread);
        free(start);
        errno = ENOMEM;
        return NULL;
    }
    start->func   = func;
    start->arg    = arg;
    start->thread = thread;

    /* STACK_SIZE_PARAM_IS_A_RESERVATION: stack_size is reserved, not committed,
     * which is what a thread with a deep call path (a parser, an emulator
     * loop) wants. A zero stack_size means "use the default". */
    thread->handle = CreateThread(NULL, (SIZE_T)stack_size, wp_thread_trampoline, start,
                                  STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!thread->handle) {
        wp_set_errno_from_last_error();
        free(start);
        free(thread);
        return NULL;
    }
    return thread;
}

void* wp_thread_join(wp_thread_t* thread)
{
    void* result;
    if (!thread) {
        return NULL;
    }
    WaitForSingleObject(thread->handle, INFINITE);
    result = thread->result;
    CloseHandle(thread->handle);
    free(thread);
    return result;
}

void wp_thread_detach(wp_thread_t* thread)
{
    if (!thread) {
        return;
    }
    CloseHandle(thread->handle);
    free(thread);
}

uint64_t wp_thread_current_id(void)
{
    return (uint64_t)GetCurrentThreadId();
}

void* wp_thread_current_handle(void)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    return (h == INVALID_HANDLE_VALUE) ? NULL : (void*)h;
}

/* CancelSynchronousIo() exists from Vista on; resolved at run time so that a
 * binary still loads on an older system (and simply cannot interrupt there). */
static BOOL(WINAPI* wp_cancel_sync_io)(HANDLE) = NULL;
static bool wp_cancel_sync_io_looked = false;

int wp_thread_interrupt_syscall(wp_thread_t* thread)
{
    if (!thread || !thread->handle) {
        errno = EINVAL;
        return -1;
    }
    if (!wp_cancel_sync_io_looked) {
        wp_cancel_sync_io = (BOOL(WINAPI*)(HANDLE))(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"),
                                                                    "CancelSynchronousIo");
        wp_cancel_sync_io_looked = true;
    }
    if (!wp_cancel_sync_io) {
        errno = ENOSYS;
        return -1;
    }
    if (!wp_cancel_sync_io(thread->handle)) {
        wp_set_errno_from_last_error();
        return -1;
    }
    return 0;
}

void wp_thread_yield(void)
{
    Sleep(0);
}

void wp_cpu_pause(void)
{
    wp_cpu_relax();
}

/* ------------------------------------------------------------------ */
/* Futex                                                               */
/* ------------------------------------------------------------------ */

typedef struct wp_futex_waiter {
    struct wp_futex_waiter* prev;
    struct wp_futex_waiter* next;
    void*                   ptr;   /* NULL once woken */
    HANDLE                  event; /* auto-reset, per waiter */
} wp_futex_waiter_t;

typedef struct {
    wp_futex_waiter_t* waiters;
    wp_spinlock_t      lock;
} wp_futex_queue_t;

#define WP_FUTEX_BUCKETS 64

static wp_futex_queue_t wp_futex_table[WP_FUTEX_BUCKETS];

/* The table is static and zero-initialised; WP_SPINLOCK_INIT is {0}, so no
 * runtime init is needed. */

static wp_futex_queue_t* wp_futex_queue(void* ptr)
{
    size_t k = (size_t)ptr;
    k ^= k >> 21;
    k ^= k >> 17;
    return &wp_futex_table[k & (WP_FUTEX_BUCKETS - 1)];
}

static void wp_futex_erase(wp_futex_queue_t* queue, wp_futex_waiter_t* waiter)
{
    if (queue->waiters == waiter) {
        queue->waiters = waiter->next;
    }
    if (waiter->prev) {
        waiter->prev->next = waiter->next;
    }
    if (waiter->next) {
        waiter->next->prev = waiter->prev;
    }
    waiter->prev = waiter->next = NULL;
}

uint32_t wp_futex_wait(void* ptr, uint32_t val, uint64_t timeout_ns)
{
    wp_futex_queue_t*   queue;
    wp_futex_waiter_t*  self;
    uint32_t            wake = WP_FUTEX_MISMATCH;
    DWORD               wait_ms = INFINITE;

    if (!ptr) {
        return WP_FUTEX_MISMATCH;
    }
    queue = wp_futex_queue(ptr);
    self  = (wp_futex_waiter_t*)calloc(1, sizeof(*self));
    if (!self) {
        /* Cannot block without a waiter object; report as a timeout rather
         * than hanging the caller on a word nobody can wake. */
        return WP_FUTEX_TIMEOUT;
    }
    self->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!self->event) {
        free(self);
        return WP_FUTEX_TIMEOUT;
    }
    self->ptr = ptr;

    wp_spin_lock(&queue->lock);
    /* The word is re-read under the lock: a waker that ran between the
     * caller's check and here would find nobody to wake, so this is the point
     * that decides whether the wait is still needed. */
    if (wp_atomic_load_u32_acq(ptr) == val) {
        self->next     = queue->waiters;
        queue->waiters = self;
        if (self->next) {
            self->next->prev = self;
        }
        wp_spin_unlock(&queue->lock);

        if (timeout_ns != WP_FUTEX_INFINITE) {
            uint64_t ms = (timeout_ns + 999999ULL) / 1000000ULL;
            wait_ms     = ms > 0x7FFFFFFFULL ? 0x7FFFFFFF : (DWORD)ms;
        }
        WaitForSingleObject(self->event, wait_ms);

        wp_spin_lock(&queue->lock);
        if (self->ptr) {
            /* Still registered: the timeout (or a spurious wake) ended the
             * wait, so it has to be taken out of the queue here. */
            wake = WP_FUTEX_TIMEOUT;
            wp_futex_erase(queue, self);
        } else {
            wake = WP_FUTEX_WAKEUP;
        }
    }
    wp_spin_unlock(&queue->lock);

    CloseHandle(self->event);
    free(self);
    return wake;
}

uint32_t wp_futex_wake(void* ptr, uint32_t num)
{
    wp_futex_queue_t*  queue;
    wp_futex_waiter_t* waiter;
    uint32_t           wake = 0;

    if (!ptr || !num) {
        return 0;
    }
    queue = wp_futex_queue(ptr);
    wp_spin_lock(&queue->lock);
    waiter = queue->waiters;
    while (waiter && wake < num) {
        wp_futex_waiter_t* next = waiter->next;
        if (waiter->ptr == ptr) {
            waiter->ptr = NULL;
            wp_futex_erase(queue, waiter);
            /* Signalled under the lock: the waiter cannot time out and close
             * the event between this SetEvent and the erase above. */
            SetEvent(waiter->event);
            wake++;
        }
        waiter = next;
    }
    wp_spin_unlock(&queue->lock);
    return wake;
}

/* ------------------------------------------------------------------ */
/* Events                                                              */
/* ------------------------------------------------------------------ */

/* Set the flag to @flag and report whether it was a transition. */
static inline bool wp_event_set(wp_event_t* event, uint32_t flag)
{
    if (wp_atomic_load_u32(&event->flag) != flag) {
        return wp_atomic_swap_u32(&event->flag, flag) != flag;
    }
    return false;
}

void wp_event_init(wp_event_t* event)
{
    if (event) {
        wp_atomic_store_u32(&event->flag, 0);
        wp_atomic_store_u32(&event->waiters, 0);
    }
}

bool wp_event_wait(wp_event_t* event, uint64_t timeout_ns)
{
    bool woken = false;
    if (!event) {
        return false;
    }
    if (wp_event_set(event, 0)) {
        return true; /* already signalled */
    }
    if (!timeout_ns) {
        return false;
    }

    wp_atomic_add_u32(&event->waiters, 1);
    if (!wp_event_set(event, 0)) {
        woken = wp_futex_wait(&event->flag, 0, timeout_ns) == WP_FUTEX_WAKEUP;
        /* A wake that set the flag between the wait returning and here still
         * counts: the flag is cleared by the same expression. */
        woken = wp_event_set(event, 0) || woken;
    }
    wp_atomic_add_u32(&event->waiters, (uint32_t)-1);
    return woken;
}

bool wp_event_wake(wp_event_t* event)
{
    if (!event) {
        return false;
    }
    if (wp_event_set(event, 1) && wp_atomic_load_u32(&event->waiters)) {
        return wp_futex_wake(&event->flag, 1) != 0;
    }
    return false;
}

uint32_t wp_event_waiters(wp_event_t* event)
{
    return event ? wp_atomic_load_u32(&event->waiters) : 0;
}

/* ------------------------------------------------------------------ */
/* Sleeping                                                            */
/* ------------------------------------------------------------------ */

/* High-resolution waitable timers arrive with Win10 1803; the entry points are
 * looked up once and the timer falls back to Sleep() when missing. */
static HANDLE(WINAPI* wp_create_wtimer_ex)(void*, const void*, DWORD, DWORD)                 = NULL;
static BOOL(WINAPI* wp_set_wtimer)(HANDLE, const LARGE_INTEGER*, LONG, void*, void*, BOOL)    = NULL;
static int  wp_timer_looked;

static THREAD_LOCAL HANDLE wp_tls_timer = NULL;

static HANDLE wp_timer_for_this_thread(uint64_t ns)
{
    LARGE_INTEGER due;

    if (!wp_timer_looked) {
        wp_create_wtimer_ex = (HANDLE(WINAPI*)(void*, const void*, DWORD, DWORD))(void*)GetProcAddress(
            GetModuleHandleA("kernel32.dll"), "CreateWaitableTimerExW");
        wp_set_wtimer = (BOOL(WINAPI*)(HANDLE, const LARGE_INTEGER*, LONG, void*, void*, BOOL))(void*)GetProcAddress(
            GetModuleHandleA("kernel32.dll"), "SetWaitableTimer");
        wp_timer_looked = true;
    }
    if (!wp_create_wtimer_ex || !wp_set_wtimer) {
        return NULL;
    }
    if (!wp_tls_timer) {
        wp_tls_timer = wp_create_wtimer_ex(NULL, NULL, 0x3 /* HIGH_RESOLUTION */, 0x1F0003);
        if (wp_tls_timer == INVALID_HANDLE_VALUE) {
            wp_tls_timer = NULL;
        }
    }
    if (!wp_tls_timer) {
        return NULL;
    }
    /* A manual-reset timer gets one absolute due time; negative means
     * "relative, in 100 ns units". A failure here would leave the timer in its
     * previous state, so hand the caller the Sleep() fallback instead. */
    due.QuadPart = -(int64_t)(ns / 100ULL);
    if (!wp_set_wtimer(wp_tls_timer, &due, 0, NULL, NULL, FALSE)) {
        CloseHandle(wp_tls_timer);
        wp_tls_timer = NULL;
        return NULL;
    }
    return wp_tls_timer;
}

void wp_sleep_ns(uint64_t ns)
{
    HANDLE timer;
    if (!ns) {
        wp_thread_yield();
        return;
    }
    timer = wp_timer_for_this_thread(ns);
    if (timer) {
        WaitForSingleObject(timer, INFINITE);
        return;
    }
    Sleep((DWORD)((ns + 999999ULL) / 1000000ULL));
}

void wp_sleep_ms(uint32_t ms)
{
    wp_sleep_ns((uint64_t)ms * 1000000ULL);
}

uint64_t wp_uptime_ms(void)
{
    return (uint64_t)GetTickCount64();
}
