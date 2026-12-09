/*
 * wp_selftest - what the layer promises, checked in a few seconds.
 *
 * Each stage prints PASS/FAIL and the process exits non-zero if any failed.
 * The test is deliberately self-contained: no argv, no fixtures, no network
 * beyond a loopback socketpair, so it can run anywhere the library builds.
 */

#include <stdio.h>
#include <string.h>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#include <winposix.h>
#include <winposix_socket.h>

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

int main(void)
{
    wp_winposix_init();

    stage_socketpair();
    stage_wait();
    stage_tcp();

    printf("\n%s (%d failure(s))\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
