/*
 * winposix_thread.h - threads, futexes and events on Win32.
 *
 * A thread pool member is a real OS thread (CreateThread); a futex wait blocks
 * on a per-waiter event object, so a waiter costs no CPU and wakes at once.
 * This is the Windows answer to pthread + futex, and the only piece of the
 * layer that is about concurrency rather than about file descriptors.
 *
 * Not provided on purpose: no CRT per-thread initialisation (CreateThread, not
 * _beginthreadex - see README), no thread-local storage helpers, no
 * cancellation. A thread that must be stoppable checks a flag it polls, or is
 * interrupted through wp_thread_interrupt_syscall().
 */

#ifndef WINPOSIX_THREAD_H
#define WINPOSIX_THREAD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wp_thread wp_thread_t;

/* The thread body. Returns a value wp_thread_join() hands back. */
typedef void* (*wp_thread_func_t)(void* arg);

/* Create and start a thread. @stack_size 0 uses the default (1 MiB reserved).
 * Returns NULL and sets errno on failure. */
wp_thread_t* wp_thread_create(wp_thread_func_t func, void* arg, size_t stack_size);

/* Wait for @thread and release it. The return value is what @func returned. */
void* wp_thread_join(wp_thread_t* thread);

/* Release a thread that will not be joined. Its handle is closed when the
 * thread exits; the memory of the wp_thread_t is released at the same time. */
void wp_thread_detach(wp_thread_t* thread);

/* The current thread's id, and a handle to it (close it when done). */
uint64_t wp_thread_current_id(void);
void*    wp_thread_current_handle(void);

/* Cancel a blocking Win32 call in @thread (accept/recv/read). Only affects
 * synchronous I/O issued by that thread; a thread in the interpreter loop is
 * not interrupted by it (use a stop flag for that). Returns 0 on success. */
int wp_thread_interrupt_syscall(wp_thread_t* thread);

/* Cooperative yield, and the CPU relax hint for spin loops. */
void wp_thread_yield(void);
void wp_cpu_pause(void);

/*
 * Futex
 * -----
 * A futex word is a uint32_t the caller owns. wait blocks while it equals
 * @val; wake wakes @num waiters. Timeout is in nanoseconds, WP_FUTEX_INFINITE
 * waits forever.
 *
 * A wait returns the reason it ended:
 *   WP_FUTEX_WAKEUP   the word was changed and a wake was received
 *   WP_FUTEX_TIMEOUT  the timeout expired first
 *   WP_FUTEX_MISMATCH the word did not equal @val when the wait began
 */

#define WP_FUTEX_INFINITE ((uint64_t)-1)

#define WP_FUTEX_TIMEOUT  0x00
#define WP_FUTEX_WAKEUP   0x01
#define WP_FUTEX_MISMATCH 0x02

uint32_t wp_futex_wait(void* ptr, uint32_t val, uint64_t timeout_ns);
/* Returns how many waiters were woken. */
uint32_t wp_futex_wake(void* ptr, uint32_t num);

/*
 * Event
 * -----
 * A one-shot flag that any number of threads can wait on. Zero-initialised:
 * `static wp_event_t ev;` is valid.
 */

typedef struct {
    uint32_t flag;
    uint32_t waiters;
} wp_event_t;

#define WP_EVENT_INIT {0, 0}
#define WP_EVENT_INFINITE WP_FUTEX_INFINITE

void     wp_event_init(wp_event_t* event);
/* Returns true when the event was (or became) signalled, false on timeout. */
bool     wp_event_wait(wp_event_t* event, uint64_t timeout_ns);
/* Returns true when a waiter was actually woken. */
bool     wp_event_wake(wp_event_t* event);
uint32_t wp_event_waiters(wp_event_t* event);

/*
 * Sleeping
 * --------
 * Sub-millisecond precision where the OS provides a high-resolution waitable
 * timer (Win10 1803+), millisecond granularity otherwise. Both accept 0.
 */

void wp_sleep_ns(uint64_t ns);
void wp_sleep_ms(uint32_t ms);

/* Milliseconds since the process started (monotonic, never goes backwards). */
uint64_t wp_uptime_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* WINPOSIX_THREAD_H */
