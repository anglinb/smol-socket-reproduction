/* POSIX.1-2008 for nanosleep, etc. Must come before any system includes. */
#define _POSIX_C_SOURCE 200809L

/*
 * smol-socket-reproduction: minimal repro for smolvm guest-kernel NULL deref
 * in `tsi_stream_setsockopt` when setsockopt() is called on a TCP socket.
 *
 * Observed crash (smolvm guest kernel 6.12.62, arm64):
 *
 *   Unable to handle kernel NULL pointer dereference at virtual address 0x18
 *   CPU: 0 UID: 999 PID: 330 Comm: TCPHandler
 *   pc : sock_setsockopt+0xc/0x20
 *   lr : tsi_stream_setsockopt+0x138/0x160
 *   x0 : 0                   (sock* was NULL → dereference faults)
 *   x1 : 1                   (level = SOL_SOCKET)
 *   x2 : 0x14                (optname = 20 = SO_RCVTIMEO on arm64)
 *
 * `tsi_stream_setsockopt` is NOT in mainline Linux — it is a smolvm-patched
 * socket hook. It passes a NULL `sock*` to the generic sock_setsockopt()
 * helper for (at least) SO_RCVTIMEO, which crashes the guest kernel and
 * takes the VM down with it ("unreachable" in `smolvm machine status`).
 *
 * This program walks a series of setsockopt() calls on a plain TCP socket,
 * flushing stderr before each so the agent-console serial log shows the
 * last thing attempted before the kernel dies. It then does the same on a
 * server-side ACCEPTed socket (mirroring ClickHouse's TCPHandler path).
 *
 * Exit codes:
 *   0 — all tests returned to userspace (kernel did NOT crash — bug fixed?)
 *   The guest kernel crashing will take the VM with it; this program will
 *   never exit in that case. The harness treats "VM unreachable" as
 *   evidence that the bug is still present.
 *
 * Build: `make` (produces ./repro)
 * Run:   `./repro`        — runs all tests in order
 *        `./repro basic`  — only unconnected-socket tests
 *        `./repro accept` — only listen/accept/server-side tests
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

/* Flushed-stderr step marker so the serial log shows the last attempted
 * op before a kernel panic swallows the VM. */
#define STEP(fmt, ...)                                                       \
    do {                                                                     \
        fprintf(stderr, "[repro] " fmt "\n", ##__VA_ARGS__);                 \
        fflush(stderr);                                                      \
    } while (0)

/* Describe a (level, optname) pair in human-readable form so the log makes
 * sense even to someone not holding a socket.h reference. */
static const char *optname_str(int level, int optname) {
    if (level == SOL_SOCKET) {
        switch (optname) {
        case SO_KEEPALIVE:
            return "SO_KEEPALIVE";
        case SO_REUSEADDR:
            return "SO_REUSEADDR";
        case SO_RCVBUF:
            return "SO_RCVBUF";
        case SO_SNDBUF:
            return "SO_SNDBUF";
        case SO_RCVTIMEO:
            return "SO_RCVTIMEO";
        case SO_SNDTIMEO:
            return "SO_SNDTIMEO";
        case SO_LINGER:
            return "SO_LINGER";
        }
    }
    if (level == IPPROTO_TCP) {
        switch (optname) {
        case TCP_NODELAY:
            return "TCP_NODELAY";
        }
    }
    return "?";
}

static int call_setsockopt(int fd, int level, int optname, const void *val,
                           socklen_t len, const char *context) {
    STEP("  → setsockopt(%s, %s) on %s fd=%d", level == SOL_SOCKET ? "SOL_SOCKET" : "IPPROTO_TCP",
         optname_str(level, optname), context, fd);
    int rc = setsockopt(fd, level, optname, val, len);
    if (rc != 0) {
        fprintf(stderr, "[repro]     setsockopt failed: %s\n", strerror(errno));
        fflush(stderr);
    } else {
        STEP("     ok");
    }
    return rc;
}

/* Exercise setsockopt on a plain, unconnected TCP socket. If the bug is
 * triggered on ANY TCP socket (not just accepted ones), one of these will
 * take down the VM. */
static void run_basic(void) {
    STEP("=== basic: unconnected TCP socket ===");
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("[repro] socket");
        exit(1);
    }
    STEP("created TCP socket fd=%d", fd);

    int one = 1;
    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    struct linger lg = {.l_onoff = 1, .l_linger = 0};
    int bufsz = 65536;

    call_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one), "unconnected");
    call_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one), "unconnected");
    call_setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz), "unconnected");
    call_setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz), "unconnected");
    call_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one), "unconnected");
    call_setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg), "unconnected");
    /* The ClickHouse TCPHandler crash was SO_RCVTIMEO (optname=20). Call
     * this last so the trace points straight at the smoking gun. */
    call_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv), "unconnected");
    call_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv), "unconnected");

    close(fd);
    STEP("basic: all setsockopt calls returned to userspace");
}

struct conn_args {
    uint16_t port;
};

static void *connector(void *arg) {
    struct conn_args *a = arg;
    /* Give the server a moment to reach accept(). */
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 50 * 1000 * 1000};
    nanosleep(&ts, NULL);

    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (c < 0) {
        perror("[repro] connector: socket");
        return NULL;
    }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(a->port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(c, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "[repro] connector: connect: %s\n", strerror(errno));
        close(c);
        return NULL;
    }
    /* Keep the connection open until the parent is done poking it. */
    struct timespec hold = {.tv_sec = 2, .tv_nsec = 0};
    nanosleep(&hold, NULL);
    close(c);
    return NULL;
}

/* Exercise setsockopt on an accept()ed server-side socket. This mirrors the
 * exact path that crashed the VM when ClickHouse's TCPHandler thread ran
 * setsockopt on a newly-accepted client connection. */
static void run_accept(void) {
    STEP("=== accept: setsockopt on a server-side accepted TCP socket ===");
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("[repro] socket");
        exit(1);
    }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; /* ephemeral port */
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("[repro] bind");
        exit(1);
    }
    socklen_t alen = sizeof(addr);
    if (getsockname(srv, (struct sockaddr *)&addr, &alen) != 0) {
        perror("[repro] getsockname");
        exit(1);
    }
    uint16_t port = ntohs(addr.sin_port);
    STEP("listening on 127.0.0.1:%u", port);

    if (listen(srv, 1) != 0) {
        perror("[repro] listen");
        exit(1);
    }

    pthread_t tid;
    struct conn_args ca = {.port = port};
    if (pthread_create(&tid, NULL, connector, &ca) != 0) {
        fprintf(stderr, "[repro] pthread_create failed\n");
        exit(1);
    }

    STEP("calling accept()");
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int c = accept(srv, (struct sockaddr *)&peer, &plen);
    if (c < 0) {
        perror("[repro] accept");
        exit(1);
    }
    STEP("accepted connection fd=%d", c);

    int bufsz = 65536;
    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    call_setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one), "accepted");
    call_setsockopt(c, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one), "accepted");
    call_setsockopt(c, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz), "accepted");
    call_setsockopt(c, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz), "accepted");
    call_setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv), "accepted");
    /* The specific ClickHouse crash case — last, so the "last attempted"
     * log line pins the exact optname. */
    call_setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv), "accepted");

    STEP("accept: all setsockopt calls returned to userspace");
    close(c);
    close(srv);
    pthread_join(tid, NULL);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "all";
    STEP("mode=%s", mode);

    /* Unbuffered so the serial console sees every line. */
    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);

    if (strcmp(mode, "basic") == 0 || strcmp(mode, "all") == 0) {
        run_basic();
    }
    if (strcmp(mode, "accept") == 0 || strcmp(mode, "all") == 0) {
        run_accept();
    }

    STEP("DONE — all tests completed without kernel panic");
    STEP("VERDICT: bug appears FIXED (or never triggered on this build)");
    return 0;
}
