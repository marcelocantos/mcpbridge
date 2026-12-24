/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

/* Integration test for the stdio transport.
 *
 * Spawns the fake_echo child via the transport, sends a newline-
 * framed MCP-shaped message, then pumps to collect the echoed
 * message via the transport's on_message callback. Verifies the
 * round-trip preserves payload bytes (without the wire-level
 * newline, which framing consumes). Then stops cleanly and checks
 * the exit status. If anything hangs for longer than a short
 * deadline, the test aborts the process itself so a regression
 * shows up as a timeout rather than a silent hang. */

#include "../src/mcp.h"
#include "../src/transport.h"
#include "../src/transport_stdio.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fail_count = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            fail_count++;                                                  \
        }                                                                  \
    } while (0)

/* Global hang-buster. SIGALRM terminates us so a hang surfaces as
 * a timeout rather than a silent stall. 30 s matches the HTTP
 * payload tests: the over-cap case moves just over 4 MiB through
 * a pipe, which is fast when the transport fails loudly and a
 * hang if it swallows the line. */
static void install_watchdog(void) {
    struct sigaction sa = {0};
    sa.sa_handler = SIG_DFL; /* default action for SIGALRM is termination */
    sigaction(SIGALRM, &sa, NULL);
    alarm(30);
}

/* Collector for pump() callbacks. Concatenates every message body
 * delivered (each one already stripped of its trailing newline) into
 * a fixed buffer with inter-message '\n' separators, so the test can
 * assert exact expected payloads. */
struct collector {
    char   buf[256];
    size_t len;
    int    count;
};

static void collect_message(void *vctx, const char *line, size_t len) {
    struct collector *c = vctx;
    if (c->count > 0 && c->len < sizeof(c->buf)) {
        c->buf[c->len++] = '\n';
    }
    size_t room = sizeof(c->buf) - c->len;
    size_t take = len < room ? len : room;
    memcpy(c->buf + c->len, line, take);
    c->len += take;
    c->count++;
}

/* Pump until the collector has seen at least `want_messages` complete
 * messages or the deadline elapses. Returns the number of messages
 * collected. */
static int pump_until(struct transport *t, struct collector *c,
                      int want_messages, int timeout_ms) {
    int fd = transport_poll_fd(t);
    const int step_ms = timeout_ms;
    while (c->count < want_messages) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, step_ms);
        if (pr == 0) {
            break; /* timeout */
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int r = transport_pump(t, collect_message, c);
        if (r == 1 || r < 0) {
            break;
        }
    }
    return c->count;
}

static void test_round_trip(void) {
    char *argv[] = { (char *)"./tests/fake_echo", NULL };
    struct transport *t = transport_stdio_new("./tests/fake_echo", argv);
    CHECK(t != NULL, "transport created");

    int rc = transport_start(t);
    CHECK(rc == 0, "transport started");
    CHECK(transport_poll_fd(t) >= 0, "poll_fd set");
    CHECK(transport_stdio_pid(t) > 0, "pid recorded");

    const char payload[] = "hello, transport\n";
    const size_t plen = sizeof(payload) - 1;

    rc = transport_send(t, payload, plen);
    CHECK(rc == 0, "payload sent");

    struct collector coll = {0};
    int got = pump_until(t, &coll, 1, 2000);
    CHECK(got == 1, "one complete message collected");
    /* The transport strips the trailing newline as part of framing,
     * so the collector sees "hello, transport" without the \n. */
    CHECK(coll.len == plen - 1, "collected length matches payload minus framing newline");
    CHECK(memcmp(coll.buf, payload, plen - 1) == 0, "bytes match verbatim");

    /* Before stopping, verify reap reports still-running. */
    int status = -1;
    int reap = transport_stdio_reap(t, &status);
    CHECK(reap == 0, "reap reports child still running");

    rc = transport_stop(t);
    CHECK(rc == 0, "transport stopped");
    CHECK(transport_stdio_pid(t) == -1, "pid cleared after stop");

    transport_destroy(t);
}

static void test_destroy_without_start(void) {
    /* Creating and destroying a transport without ever starting it
     * must not crash or leak fds. */
    char *argv[] = { (char *)"./tests/fake_echo", NULL };
    struct transport *t = transport_stdio_new("./tests/fake_echo", argv);
    CHECK(t != NULL, "transport created");
    transport_destroy(t);
}

/* no-op callback: we only care about EOF detection in this test. */
static void ignore_message(void *vctx, const char *line, size_t len) {
    (void)vctx; (void)line; (void)len;
}

static void test_exec_failure(void) {
    /* A nonexistent command should fail either at fork time (rare)
     * or at exec time (the child exits 127 immediately). The parent
     * sees start() succeed (fork worked) but subsequent pumps hit
     * EOF quickly, and reap reports exit 127. */
    char *argv[] = { (char *)"/nonexistent/mcpbridge-fake-binary", NULL };
    struct transport *t = transport_stdio_new(
        "/nonexistent/mcpbridge-fake-binary", argv);
    CHECK(t != NULL, "transport created");

    int rc = transport_start(t);
    CHECK(rc == 0, "fork path succeeded (exec failure is in the child)");

    /* Poll for readability (which will show up as POLLHUP once the
     * child has exited), then pump until we see the EOF return. */
    int saw_eof = 0;
    for (int i = 0; i < 100 && !saw_eof; i++) {
        int fd = transport_poll_fd(t);
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 50);
        if (pr == 0) continue;
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int r = transport_pump(t, ignore_message, NULL);
        if (r == 1) {
            saw_eof = 1;
            break;
        }
        if (r < 0) break;
    }
    CHECK(saw_eof, "pump sees EOF after child exec failure");

    int status = 0;
    /* The child may take a moment to be reaped; give it up to 1s. */
    int reap = 0;
    for (int i = 0; i < 100; i++) {
        reap = transport_stdio_reap(t, &status);
        if (reap == 1) break;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000L };
        nanosleep(&ts, NULL);
    }
    CHECK(reap == 1, "child reaped");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 127,
          "child exited 127 (exec failure)");

    transport_destroy(t);
}

/* Pump until the child is idle, EOF, or pump itself fails.
 * Returns the last transport_pump rc (0 idle, 1 EOF, -1 error).
 * On -1, *out_errno holds the errno from that pump. */
static int pump_until_idle_or_error(struct transport *t, struct collector *c,
                                    int timeout_ms, int *out_errno) {
    int fd = transport_poll_fd(t);
    int last = 0;
    if (out_errno != NULL) {
        *out_errno = 0;
    }
    for (;;) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr == 0) {
            return last; /* idle: no more bytes, last pump was 0 */
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            if (out_errno != NULL) {
                *out_errno = errno;
            }
            return -1;
        }
        last = transport_pump(t, collect_message, c);
        if (last < 0) {
            if (out_errno != NULL) {
                *out_errno = errno;
            }
            return last;
        }
        if (last == 1) {
            return last;
        }
    }
}

/* Past the line cap the child response must fail loudly. The old
 * reader warned-and-continued, delivered nothing, and left the
 * request hanging — the same silence the HTTP 64 KiB ceiling hid
 * behind.
 *
 * The child emits the oversized line itself. The parent only
 * pumps: sending 4 MiB into a pipe whose read end is not yet
 * being drained deadlocks both sides. */
static void test_payload_over_cap(void) {
    const size_t body = (size_t)MCP_LINE_MAX_DEFAULT + 1u;
    char nbytes[32];
    snprintf(nbytes, sizeof(nbytes), "%zu", body);

    char *argv[] = {
        (char *)"./tests/fake_echo",
        (char *)"--emit-bytes",
        nbytes,
        NULL,
    };
    struct transport *t = transport_stdio_new("./tests/fake_echo", argv);
    CHECK(t != NULL, "transport created");

    int rc = transport_start(t);
    CHECK(rc == 0, "transport started");

    struct collector coll = {0};
    int pump_errno = 0;
    int prc = pump_until_idle_or_error(t, &coll, 2000, &pump_errno);

    CHECK(prc < 0, "over-cap line fails the pump rather than hanging");
    CHECK(pump_errno == EPROTO,
          "over-cap line reports EPROTO so the event loop can answer "
          "the agent with an error");
    CHECK(coll.count == 0, "no truncated message is delivered");

    /* The child is still alive; a later in-cap line must still
     * round-trip so one oversize response does not kill the session. */
    const char ok[] = "still-alive\n";
    rc = transport_send(t, ok, sizeof(ok) - 1);
    CHECK(rc == 0, "in-cap follow-up sent");

    struct collector follow = {0};
    int got = pump_until(t, &follow, 1, 2000);
    CHECK(got == 1, "in-cap follow-up collected after over-cap failure");
    CHECK(follow.len == sizeof(ok) - 2, "follow-up length matches");
    CHECK(memcmp(follow.buf, "still-alive", sizeof(ok) - 2) == 0,
          "follow-up bytes match");

    transport_destroy(t);
}

/* The monitor used to stop at descriptor 256 whenever RLIMIT_NOFILE
 * was infinite or at least this large, so a daemon socket numbered
 * 256 or higher stayed open for the life of the child. 512 is above
 * that old ceiling. The soft limit is raised into the range the old
 * code refused to scan (infinite, or at least k_skipped_nofile). */
enum {
    k_inherited_fd_floor = 512,
    k_skipped_nofile     = 100000
};

/* 🎯T48. A child that fills the stdout pipe before it reads the
 * request, and a parent that writes the whole request before it
 * reads stdout, block each other. The outer alarm is 5 seconds:
 * exit 0 means both sides finished; SIGALRM is the deadlock. */
static void test_large_write_does_not_deadlock(void) {
    const size_t n = 1024u * 1024u;
    pid_t tester = fork();
    if (tester < 0) {
        CHECK(0, "forked deadlock probe");
        return;
    }
    if (tester == 0) {
        if (setpgid(0, 0) != 0) {
            _exit(4);
        }
        alarm(5);
        char nbytes[32];
        snprintf(nbytes, sizeof(nbytes), "%zu", n);
        char *argv[] = {
            (char *)"./tests/fake_echo",
            (char *)"--fill-then-read",
            nbytes,
            NULL,
        };
        struct transport *t = transport_stdio_new("./tests/fake_echo", argv);
        if (t == NULL || transport_start(t) != 0) {
            _exit(4);
        }
        char *payload = malloc(n + 1);
        if (payload == NULL) {
            _exit(4);
        }
        memset(payload, 'B', n);
        payload[n] = '\n';
        int rc = transport_send(t, payload, n + 1);
        free(payload);
        if (rc != 0) {
            _exit(2);
        }
        int status = 0;
        int reap = 0;
        for (int i = 0; i < 50; i++) {
            reap = transport_stdio_reap(t, &status);
            if (reap == 1) {
                break;
            }
            struct timespec ts = { .tv_nsec = 20 * 1000 * 1000L };
            nanosleep(&ts, NULL);
        }
        transport_destroy(t);
        if (reap == 1 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            _exit(0);
        }
        _exit(3);
    }
    if (setpgid(tester, tester) != 0 && errno != EACCES) {
        /* The child may have won the race and already set the group. */
    }
    int st = 0;
    while (waitpid(tester, &st, 0) < 0 && errno == EINTR) {
    }
    kill(-tester, SIGKILL);
    int exited = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    CHECK(exited,
          "1 MiB request against a child that writes 1 MiB first "
          "finishes inside 5s");
}

static void test_monitor_closes_high_fd(void) {
    struct rlimit saved;
    int have_saved = getrlimit(RLIMIT_NOFILE, &saved) == 0;
    CHECK(have_saved, "read RLIMIT_NOFILE");

    if (have_saved) {
        struct rlimit high = saved;
        high.rlim_cur = RLIM_INFINITY;
        if (setrlimit(RLIMIT_NOFILE, &high) != 0) {
            /* A hard limit below the skipped range (Linux CI runners)
             * caps what the test can reach: raise to that instead. */
            high.rlim_cur = k_skipped_nofile;
            if (saved.rlim_max != RLIM_INFINITY &&
                saved.rlim_max < high.rlim_cur) {
                high.rlim_cur = saved.rlim_max;
            }
            CHECK(setrlimit(RLIMIT_NOFILE, &high) == 0,
                  "raise RLIMIT_NOFILE into the range the old cap skipped");
        }
    }

    int probe[2] = {-1, -1};
    int high_fd = -1;
    if (pipe(probe) != 0) {
        CHECK(0, "probe pipe");
    } else {
        high_fd = fcntl(probe[1], F_DUPFD, k_inherited_fd_floor);
        CHECK(high_fd >= k_inherited_fd_floor,
              "opened a descriptor at or above 512");
        if (probe[1] != high_fd) {
            close(probe[1]);
            probe[1] = -1;
        }
    }

    char *argv[] = { (char *)"./tests/fake_echo", NULL };
    struct transport *t = NULL;
    if (high_fd >= k_inherited_fd_floor) {
        t = transport_stdio_new("./tests/fake_echo", argv);
        CHECK(t != NULL, "transport created");
        if (t != NULL) {
            int rc = transport_start(t);
            CHECK(rc == 0, "transport started with the high descriptor open");
            if (rc == 0) {
                pid_t server = transport_stdio_pid(t);
                CHECK(server > 0 && kill(server, 0) == 0,
                      "server is still running, so EOF is not its exit");
            }
        }
    }

    /* Drop our copy. The monitor inherited the write end. If it
     * closed that end, the read end is at EOF while the server is
     * still alive. A surviving copy (the old 256 cap, or no close
     * at all) leaves the poll idle. */
    if (high_fd >= 0) {
        close(high_fd);
        high_fd = -1;
    }

    if (probe[0] >= 0 && t != NULL && transport_stdio_pid(t) > 0) {
        struct pollfd pfd = { .fd = probe[0], .events = POLLIN };
        int pr = poll(&pfd, 1, 1000);
        pid_t server = transport_stdio_pid(t);
        CHECK(server > 0 && kill(server, 0) == 0,
              "server still running after the probe");
        CHECK(pr == 1, "probe read end is readable once the monitor closes the high fd");
        char discard;
        ssize_t n = -1;
        if (pr == 1) {
            n = read(probe[0], &discard, 1);
        }
        CHECK(n == 0, "high descriptor is closed in the monitor (EOF, not a leftover byte)");
    }

    if (probe[0] >= 0) {
        close(probe[0]);
    }
    if (t != NULL) {
        transport_destroy(t);
    }
    if (have_saved) {
        if (setrlimit(RLIMIT_NOFILE, &saved) != 0) {
            CHECK(0, "restore RLIMIT_NOFILE");
        }
    }
}

int main(void) {
    install_watchdog();

    test_round_trip();
    test_destroy_without_start();
    test_exec_failure();
    test_payload_over_cap();
    test_monitor_closes_high_fd();
    test_large_write_does_not_deadlock();

    if (fail_count > 0) {
        fprintf(stderr, "%d transport_stdio_test assertion(s) failed\n", fail_count);
        return 1;
    }
    puts("transport_stdio_test: ok");
    return 0;
}
