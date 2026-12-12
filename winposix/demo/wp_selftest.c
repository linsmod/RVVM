/*
 * wp_selftest - what the layer promises, checked in a few seconds.
 *
 * Each stage prints PASS/FAIL and the process exits non-zero if any failed.
 * The test is deliberately self-contained: no argv, no fixtures, no network
 * beyond a loopback socketpair, so it can run anywhere the library builds.
 */

#include <stdio.h>
#include <string.h>

#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <winposix.h>
#include <winposix_socket.h>
#include <winposix_thread.h>
#include <winposix_util.h>

/* send/recv are POSIX names the socket header does not redirect (only the
 * socket-management calls are); spell them out via the layer's data path. */
#define recv(fd, buf, len, flags) wp_socket_read((fd), (buf), (len))
#define send(fd, buf, len, flags) wp_socket_write((fd), (buf), (len))

static int failures = 0;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (cond) {                                                                                                    \
            printf("  ok   %s\n", #cond);                                                                              \
        } else {                                                                                                       \
            printf("  FAIL %s (%s:%d)\n", #cond, __FILE__, __LINE__);                                                  \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

/* ------------------------------------------------------------------ */
/* Stage 1: socketpair                                                 */
/* ------------------------------------------------------------------ */

static void stage_socketpair(void)
{
    int sv[2] = {-1, -1};
    char buf[64] = {0};
    const char* msg = "hello winposix";

    printf("socketpair\n");
    CHECK(socketpair(AF_INET, SOCK_STREAM, 0, sv) == 0);
    CHECK(sv[0] >= 0 && sv[1] >= 0);
    CHECK(sv[0] != sv[1]);

    CHECK(wp_socket_is_fd(sv[0]) == 1);
    CHECK(wp_socket_is_fd(sv[1]) == 1);

    CHECK(send(sv[0], msg, strlen(msg), 0) == (int)strlen(msg));
    CHECK(recv(sv[1], buf, sizeof(buf), 0) == (int)strlen(msg));
    CHECK(strcmp(buf, msg) == 0);

    /* the reply direction, so neither half is a one-way street */
    memset(buf, 0, sizeof(buf));
    CHECK(send(sv[1], "pong", 4, 0) == 4);
    CHECK(recv(sv[0], buf, sizeof(buf), 0) == 4);
    CHECK(memcmp(buf, "pong", 4) == 0);

    CHECK(wp_socket_close(sv[0]) == 0);
    CHECK(wp_socket_close(sv[1]) == 0);
    CHECK(wp_socket_is_fd(sv[0]) == 0);
}

/* ------------------------------------------------------------------ */
/* Stage 2: blocking wait, timeout                                     */
/* ------------------------------------------------------------------ */

static void stage_wait(void)
{
    int sv[2] = {-1, -1};
    int rc;

    printf("wait / timeout\n");
    CHECK(socketpair(AF_INET, SOCK_STREAM, 0, sv) == 0);

    /* Nothing written: must time out, not hang. */
    rc = wp_socket_wait(sv[0], POLLIN, 50);
    CHECK(rc == 0);

    CHECK(send(sv[1], "x", 1, 0) == 1);
    rc = wp_socket_wait(sv[0], POLLIN, 1000);
    CHECK(rc > 0);
    CHECK((rc & POLLIN) != 0);

    wp_socket_close(sv[0]);
    wp_socket_close(sv[1]);
}

/* ------------------------------------------------------------------ */
/* Stage 3: TCP connect / accept on loopback                           */
/* ------------------------------------------------------------------ */

static void stage_tcp(void)
{
    struct sockaddr_in addr;
    int listener = -1, client = -1, accepted = -1;
    int len = sizeof(addr);
    char buf[16] = {0};

    printf("tcp loopback\n");

    listener = wp_socket_create(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    if (listener < 0) {
        return;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = (unsigned short)AF_INET;
    addr.sin_addr.s_addr = htonl(0x7F000001); /* 127.0.0.1, network order */
    addr.sin_port        = 0;                 /* let the OS pick */

    CHECK(wp_socket_bind(listener, &addr, sizeof(addr)) == 0);
    CHECK(wp_socket_listen(listener, 4) == 0);

    len = sizeof(addr);
    CHECK(wp_socket_getsockname(listener, &addr, &len) == 0);
    CHECK(addr.sin_port != 0);

    client = wp_socket_create(AF_INET, SOCK_STREAM, 0);
    CHECK(client >= 0);
    CHECK(wp_socket_connect(client, &addr, sizeof(addr)) == 0);

    accepted = wp_socket_accept(listener, NULL, NULL, 0);
    CHECK(accepted >= 0);

    if (accepted >= 0) {
        CHECK(wp_socket_write(client, "ping", 4) == 4);
        CHECK(wp_socket_read(accepted, buf, sizeof(buf)) == 4);
        CHECK(memcmp(buf, "ping", 4) == 0);
        wp_socket_close(accepted);
    }

    wp_socket_close(client);
    wp_socket_close(listener);
}


/* ------------------------------------------------------------------ */
/* Stage 4: files and directories                                     */
/* ------------------------------------------------------------------ */

static void stage_files(void)
{
    char dir[] = "wp_selftest_dir_XXXXXX";
    char path[512];
    struct wp_stat st;
    char buf[32] = {0};
    int fd;

    printf("files\n");

    if (mkdtemp(dir) == NULL) {
        printf("  FAIL mkdtemp\n");
        failures++;
        return;
    }
    printf("  ok   mkdtemp -> %s\n", dir);

    snprintf(path, sizeof(path), "%s\\hello.txt", dir);
    fd = open(path, O_CREAT | O_WRONLY | O_BINARY, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, "winposix", 8) == 8);
    CHECK(close(fd) == 0);

    CHECK(wp_fstat(fd, &st) != 0); /* closed fd: must fail, not crash */
    fd = open(path, O_RDONLY | O_BINARY);
    CHECK(fd >= 0);
    CHECK(wp_fstat(fd, &st) == 0);
    CHECK(st.st_size == 8);
    CHECK((st.st_mode & 0170000) == 0100000); /* S_IFREG */
    CHECK(read(fd, buf, sizeof(buf)) == 8);
    CHECK(memcmp(buf, "winposix", 8) == 0);
    close(fd);

    CHECK(wp_stat(path, &st) == 0);
    CHECK(st.st_size == 8);
    CHECK(wp_stat(dir, &st) == 0);
    CHECK((st.st_mode & 0170000) == 0040000); /* S_IFDIR from the handle */

    /* A directory opened through the CRT is refused on Windows; openat() is
     * the layer's answer, and getdents64 walks it. Both spellings are
     * promised: the Linux syscall() form is what an emulator's guest path
     * calls, so it must not fall through to an ENOSYS stub. */
    fd = openat(AT_FDCWD, dir, O_RDONLY | O_DIRECTORY, 0);
    printf("  info openat(dir) -> %d\n", fd);
    if (fd >= 0) {
        struct wp_test_dirent64 {
            uint64_t d_ino;
            int64_t  d_off;
            uint16_t d_reclen;
            uint8_t  d_type;
            char     d_name[1];
        };
        char dbuf[4096];
        bool saw_hello = false;
        long n = syscall(SYS_getdents64, fd, dbuf, sizeof(dbuf));
        CHECK(n > 0);
        for (long off = 0; n > 0 && off < n; ) {
            const struct wp_test_dirent64* de = (const void*)(dbuf + off);
            if (!de->d_reclen) {
                break;
            }
            if (!strcmp(de->d_name, "hello.txt")) {
                saw_hello = true;
            }
            off += de->d_reclen;
        }
        CHECK(saw_hello);
        close(fd);
    }

    CHECK(unlink(path) == 0);
    CHECK(rmdir(dir) == 0);
}

/* ------------------------------------------------------------------ */
/* Stage 5: mmap                                                      */
/* ------------------------------------------------------------------ */

static void stage_mmap(void)
{
    char* p;
    const size_t len = 64 * 1024;

    printf("mmap\n");
    p = (char*)mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    if (p == MAP_FAILED) {
        return;
    }
    memset(p, 0x5A, len);
    CHECK(p[0] == 0x5A);
    CHECK(p[len - 1] == 0x5A);
    CHECK(mprotect(p, len, PROT_READ) == 0);
    CHECK(p[1234] == 0x5A);
    CHECK(munmap(p, len) == 0);
}

/* ------------------------------------------------------------------ */
/* Stage 6: poll over a pipe                                          */
/* ------------------------------------------------------------------ */

static void stage_pipe(void)
{
    int fds[2] = {-1, -1};
    struct pollfd p;
    int rc;

    printf("pipe + poll\n");
    CHECK(pipe(fds) == 0);
    if (fds[0] < 0) {
        return;
    }

    p.fd = fds[0];
    p.events = POLLIN;
    p.revents = 0;
    rc = wp_poll(&p, 1, 50);
    CHECK(rc == 0); /* nothing written yet */

    CHECK(write(fds[1], "abc", 3) == 3);
    p.revents = 0;
    rc = wp_poll(&p, 1, 1000);
    CHECK(rc == 1);
    CHECK((p.revents & POLLIN) != 0);

    close(fds[0]);
    close(fds[1]);
}

/* ------------------------------------------------------------------ */
/* Stage 7: vector I/O                                                */
/* ------------------------------------------------------------------ */

static void stage_iov(void)
{
    int fds[2] = {-1, -1};
    struct iovec wv[2], rv[2];
    char a[4] = {0}, b[4] = {0};
    const char* x = "AB";
    const char* y = "CD";

    printf("vector I/O\n");
    CHECK(pipe(fds) == 0);
    if (fds[0] < 0) {
        return;
    }
    wv[0].iov_base = (void*)x;
    wv[0].iov_len = 2;
    wv[1].iov_base = (void*)y;
    wv[1].iov_len = 2;
    CHECK(writev(fds[1], wv, 2) == 4);

    rv[0].iov_base = a;
    rv[0].iov_len = 2;
    rv[1].iov_base = b;
    rv[1].iov_len = 2;
    CHECK(readv(fds[0], rv, 2) == 4);
    CHECK(memcmp(a, "AB", 2) == 0);
    CHECK(memcmp(b, "CD", 2) == 0);

    close(fds[0]);
    close(fds[1]);
}


/* ------------------------------------------------------------------ */
/* Stage 8: threads and futex                                         */
/* ------------------------------------------------------------------ */

#define NTHREADS 4
#define NPUSHES 1000

static uint32_t counter_word;
static uint32_t futex_word;
static uint32_t futex_ready;

static void* push_worker(void* arg)
{
    (void)arg;
    for (int i = 0; i < NPUSHES; i++) {
        /* Read-modify-write must be atomic: 4 threads x 1000 pushes is the
         * classic lost-update test. */
        for (;;) {
            uint32_t old = wp_atomic_load_u32(&counter_word);
            if (wp_atomic_cas_u32(&counter_word, old, old + 1)) {
                break;
            }
        }
        wp_atomic_add_u32(&futex_word, 1);
        wp_futex_wake(&futex_word, 1);
        wp_thread_yield();
    }
    return (void*)(size_t)NPUSHES;
}

static void* wait_worker(void* arg)
{
    uint32_t seen = 0;
    (void)arg;
    wp_atomic_store_u32(&futex_ready, 1);
    while (seen < NTHREADS * NPUSHES) {
        uint32_t cur = wp_atomic_load_u32(&futex_word);
        if (cur != seen) {
            seen = cur;
            continue;
        }
        /* Wait for the word to change; the predicate is re-checked after
         * every wake, so a missed wake costs one more wait, never a spin
         * forever. */
        wp_futex_wait(&futex_word, seen, 5000000000ULL);
    }
    return (void*)(size_t)seen;
}

static void stage_threads(void)
{
    wp_thread_t* workers[NTHREADS];
    wp_thread_t* waiter;
    uint64_t     started = wp_uptime_ms();

    printf("threads + futex\n");
    wp_atomic_store_u32(&futex_word, 0);
    wp_atomic_store_u32(&counter_word, 0);
    wp_atomic_store_u32(&futex_ready, 0);

    waiter = wp_thread_create(wait_worker, NULL, 0);
    CHECK(waiter != NULL);

    /* Let the waiter park before the producers start, so that at least one
     * wait actually blocks. */
    for (int i = 0; i < 200 && !wp_atomic_load_u32(&futex_ready); i++) {
        wp_sleep_ms(1);
    }
    CHECK(wp_atomic_load_u32(&futex_ready) == 1);

    for (int i = 0; i < NTHREADS; i++) {
        workers[i] = wp_thread_create(push_worker, NULL, 0);
        CHECK(workers[i] != NULL);
    }
    for (int i = 0; i < NTHREADS; i++) {
        if (workers[i]) {
            CHECK(wp_thread_join(workers[i]) == (void*)(size_t)NPUSHES);
        }
    }
    if (waiter) {
        CHECK(wp_thread_join(waiter) == (void*)(size_t)(NTHREADS * NPUSHES));
    }

    CHECK(wp_atomic_load_u32(&counter_word) == (uint32_t)(NTHREADS * NPUSHES));
    CHECK(wp_atomic_load_u32(&futex_word) == (uint32_t)(NTHREADS * NPUSHES));
    printf("  info %llu ms\n", (unsigned long long)(wp_uptime_ms() - started));
}

/* ------------------------------------------------------------------ */
/* Stage 9: event + sleep precision                                   */
/* ------------------------------------------------------------------ */

static wp_event_t wake_event;
static uint64_t   waker_stamp;

static void* waker_thread(void* arg)
{
    (void)arg;
    wp_sleep_ms(20);
    waker_stamp = wp_uptime_ms();
    wp_event_wake(&wake_event);
    return NULL;
}

static void stage_event(void)
{
    wp_thread_t* t;
    uint64_t     began;
    bool         woke;

    printf("event + sleep\n");
    wp_event_init(&wake_event);

    began = wp_uptime_ms();
    t = wp_thread_create(waker_thread, NULL, 0);
    CHECK(t != NULL);
    woke = wp_event_wait(&wake_event, 1000000000ULL);
    CHECK(woke);
    printf("  info waited %llu ms, woken at +%llu ms\n",
           (unsigned long long)(wp_uptime_ms() - began),
           (unsigned long long)(waker_stamp - began));
    CHECK(wp_uptime_ms() - began < 200); /* not a pathological wait */
    if (t) {
        wp_thread_join(t);
    }

    /* Already-signalled event: must return at once, not block. */
    wp_event_wake(&wake_event);
    CHECK(wp_event_wait(&wake_event, 0));

    /* GetTickCount64() resolves to ~15.6 ms by default, so a 5 ms sleep can
     * legitimately read back as 0 or 16 depending on where the tick boundary
     * falls. The wait must not return early; the upper bound is what can be
     * asserted without a high-resolution clock. */
    began = wp_uptime_ms();
    wp_sleep_ms(5);
    CHECK(wp_uptime_ms() - began <= 100);
}

int main(void)
{
    wp_winposix_init();

    stage_socketpair();
    stage_wait();
    stage_tcp();
    stage_files();
    stage_mmap();
    stage_pipe();
    stage_iov();
    stage_threads();
    stage_event();

    printf("\n%s (%d failure(s))\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
