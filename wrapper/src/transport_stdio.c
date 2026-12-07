/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

#include "transport_stdio.h"

#include "log.h"
#include "mcp.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct stdio_self {
    const char       *cmd;
    char *const      *argv;
    pid_t             pid;          /* server pid, or -1 */
    pid_t             monitor_pid;  /* parent of the server, or -1 */
    int               death_fd;     /* wrapper's write end; EOF means we died */
    int               status_fd;    /* monitor writes the server's wait status */
    int               status_got;   /* bytes of the status word read so far */
    unsigned char     status_bytes[sizeof(int32_t)];
    int               stdin_fd;     /* parent-side write end of child's stdin */
    int               stdout_fd;    /* parent-side read  end of child's stdout */
    int               stdout_eof;   /* 1 once stdout has returned 0 */
    int               reader_live;  /* 1 when `reader` is initialised */
    struct mcp_reader reader;       /* framing buffer for pump() */
};

/* ---------- fd plumbing helpers ---------- */

/* Set FD_CLOEXEC on an fd. We inherit it across exec only for the
 * child's own ends of the pipes, which are dup2'd into stdin/stdout
 * and therefore explicitly cleared. All other fds we open stay
 * FD_CLOEXEC so they do not leak into the child. */
static int set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags == -1) {
        return -1;
    }
    return fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

/* Create a pipe with both ends FD_CLOEXEC. We can't use pipe2 —
 * it's Linux/BSD-only and not strictly POSIX. */
static int make_pipe_cloexec(int fds[2]) {
    if (pipe(fds) == -1) {
        return -1;
    }
    if (set_cloexec(fds[0]) == -1 || set_cloexec(fds[1]) == -1) {
        int saved = errno;
        close(fds[0]);
        close(fds[1]);
        errno = saved;
        return -1;
    }
    return 0;
}

static void close_fd(int *fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static int read_full(int fd, void *buf, size_t n) {
    char *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r == 0) {
            errno = EPIPE;
            return -1;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int fd_kept(const int *keep, int nkeep, int fd) {
    for (int i = 0; i < nkeep; i++) {
        if (keep[i] == fd) {
            return 1;
        }
    }
    return 0;
}

/* List currently open descriptors. Closing while readdir runs mutates
 * the directory, so the numbers are snapshotted first. The directory
 * fd itself is omitted; the caller closedir's it. Returns 0 and a
 * malloc'd list the caller frees, or -1. */
static int snapshot_open_fds(const char *dirpath, int **out, int *nout) {
    DIR *dir = opendir(dirpath);
    if (dir == NULL) {
        return -1;
    }
    int self = dirfd(dir);
    size_t cap = 32;
    size_t n = 0;
    int *fds = malloc(cap * sizeof(fds[0]));
    if (fds == NULL) {
        closedir(dir);
        return -1;
    }
    int failed = 0;
    errno = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        char *end = NULL;
        errno = 0;
        long value = strtol(ent->d_name, &end, 10);
        if (end == ent->d_name || *end != '\0') {
            continue;
        }
        if (value < 0 || value > INT_MAX) {
            continue;
        }
        int fd = (int)value;
        if (fd == self) {
            continue;
        }
        if (n == cap) {
            if (cap > (SIZE_MAX / 2) / sizeof(fds[0])) {
                failed = 1;
                break;
            }
            cap *= 2;
            int *grown = realloc(fds, cap * sizeof(fds[0]));
            if (grown == NULL) {
                failed = 1;
                break;
            }
            fds = grown;
        }
        fds[n++] = fd;
        errno = 0;
    }
    if (errno != 0) {
        failed = 1;
    }
    closedir(dir);
    if (failed) {
        free(fds);
        return -1;
    }
    *out = fds;
    *nout = (int)n;
    return 0;
}

/* Drop every fd the monitor must not hold. FD_CLOEXEC does not fire
 * on fork, and this process does not exec, so an inherited daemon
 * socket would stay open here for the life of the child. Listing
 * /dev/fd (or /proc/self/fd) visits the open descriptors rather than
 * a prefix of RLIMIT_NOFILE, so a high limit cannot hide one. */
static void close_fds_except(const int *keep, int nkeep) {
    int *open_fds = NULL;
    int nopen = 0;
    if (snapshot_open_fds("/dev/fd", &open_fds, &nopen) != 0
        && snapshot_open_fds("/proc/self/fd", &open_fds, &nopen) != 0) {
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) != 0
            || rl.rlim_cur == RLIM_INFINITY
            || rl.rlim_cur == 0
            || rl.rlim_cur > (rlim_t)INT_MAX) {
            /* A walk of an infinite ceiling cannot be finished, and
             * stopping early is how the daemon socket used to leak.
             * Refuse to run the child with inherited descriptors. */
            log_error("stdio: cannot list open descriptors; refusing to keep inherited fds");
            _exit(127);
        }
        int max_fd = (int)rl.rlim_cur;
        for (int fd = 0; fd < max_fd; fd++) {
            if (!fd_kept(keep, nkeep, fd)) {
                close(fd);
            }
        }
        return;
    }
    for (int i = 0; i < nopen; i++) {
        if (!fd_kept(keep, nkeep, open_fds[i])) {
            close(open_fds[i]);
        }
    }
    free(open_fds);
}

/* Parent of the MCP server. The wrapper holds the write end of
 * death_rd's pipe. When the wrapper is SIGKILLed that end closes,
 * this process SIGTERMs the server and waitpids it. stdio_stop cannot
 * run after SIGKILL, so it is not the mechanism. A normal server exit
 * is reported to the wrapper as the wait status. */
static void monitor_run(int death_rd, int status_wr, pid_t server) {
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        struct pollfd pfd = { .fd = death_rd, .events = POLLIN };
        int pr = poll(&pfd, 1, 50);
        int wrapper_dead = 0;
        if (pr > 0) {
            char b;
            ssize_t n = read(death_rd, &b, 1);
            if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                wrapper_dead = 1;
            }
        } else if (pr < 0 && errno != EINTR) {
            wrapper_dead = 1;
        }
        int st = 0;
        pid_t r = waitpid(server, &st, WNOHANG);
        if (r == server) {
            int32_t out = (int32_t)st;
            (void)!write(status_wr, &out, sizeof(out));
            _exit(0);
        }
        if (!wrapper_dead) {
            continue;
        }
        kill(server, SIGTERM);
        r = 0;
        for (int i = 0; i < 50; i++) {
            r = waitpid(server, &st, WNOHANG);
            if (r == server || (r == -1 && errno == ECHILD)) break;
            struct timespec ts = { .tv_nsec = 10 * 1000 * 1000L };
            nanosleep(&ts, NULL);
        }
        if (r != server) {
            kill(server, SIGKILL);
            do {
                r = waitpid(server, &st, 0);
            } while (r == -1 && errno == EINTR);
        }
        int32_t out = (int32_t)st;
        (void)!write(status_wr, &out, sizeof(out));
        _exit(0);
    }
}

static int set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) {
        return -1;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void reader_reset(struct stdio_self *s) {
    if (s->reader_live) {
        mcp_reader_free(&s->reader);
        s->reader_live = 0;
    }
    mcp_reader_init(&s->reader, 0);
    s->reader_live = 1;
}

/* ---------- vtable ---------- */

static int stdio_start(void *vself) {
    struct stdio_self *s = vself;
    if (s->pid != -1) {
        errno = EALREADY;
        return -1;
    }
    if (s->cmd == NULL || s->argv == NULL) {
        errno = EINVAL;
        return -1;
    }

    int in_pipe[2]  = {-1, -1}; /* wrapper writes to in_pipe[1]; child reads in_pipe[0] */
    int out_pipe[2] = {-1, -1}; /* child writes to out_pipe[1]; wrapper reads out_pipe[0] */

    if (make_pipe_cloexec(in_pipe) == -1) {
        log_error("stdio_start: pipe(stdin) failed: %s", strerror(errno));
        return -1;
    }
    if (make_pipe_cloexec(out_pipe) == -1) {
        int saved = errno;
        log_error("stdio_start: pipe(stdout) failed: %s", strerror(saved));
        close(in_pipe[0]);
        close(in_pipe[1]);
        errno = saved;
        return -1;
    }

    int death_pipe[2] = {-1, -1};
    int status_pipe[2] = {-1, -1};
    if (make_pipe_cloexec(death_pipe) == -1 || make_pipe_cloexec(status_pipe) == -1) {
        int saved = errno;
        log_error("stdio_start: monitor pipe failed: %s", strerror(saved));
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(death_pipe[0]);
        close(death_pipe[1]);
        close(status_pipe[0]);
        close(status_pipe[1]);
        errno = saved;
        return -1;
    }

    pid_t mon = fork();
    if (mon == -1) {
        int saved = errno;
        log_error("stdio_start: fork failed: %s", strerror(saved));
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(death_pipe[0]);
        close(death_pipe[1]);
        close(status_pipe[0]);
        close(status_pipe[1]);
        errno = saved;
        return -1;
    }

    if (mon == 0) {
        /* Monitor. Parent of the server, so a SIGKILL of the wrapper
         * still leaves someone who can reap the server. */
        close(death_pipe[1]);
        close(status_pipe[0]);
        int keep[] = {
            death_pipe[0], status_pipe[1],
            in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1],
            STDERR_FILENO,
        };
        close_fds_except(keep, (int)(sizeof(keep) / sizeof(keep[0])));
        pid_t srv = fork();
        if (srv == -1) {
            int32_t bad = -1;
            (void)!write(status_pipe[1], &bad, sizeof(bad));
            _exit(127);
        }
        if (srv == 0) {
            if (dup2(in_pipe[0], STDIN_FILENO) == -1) _exit(127);
            if (dup2(out_pipe[1], STDOUT_FILENO) == -1) _exit(127);
            int extras[] = {
                in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1],
                death_pipe[0], status_pipe[1],
            };
            for (size_t i = 0; i < sizeof(extras) / sizeof(extras[0]); i++) {
                if (extras[i] > STDERR_FILENO) close(extras[i]);
            }
            execvp(s->cmd, s->argv);
            const char msg1[] = "mcpbridge: exec failed: ";
            (void)!write(STDERR_FILENO, msg1, sizeof(msg1) - 1);
            (void)!write(STDERR_FILENO, s->cmd, strlen(s->cmd));
            (void)!write(STDERR_FILENO, "\n", 1);
            _exit(127);
        }
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        int32_t sp = (int32_t)srv;
        if (write(status_pipe[1], &sp, sizeof(sp)) != (ssize_t)sizeof(sp)) {
            kill(srv, SIGKILL);
            _exit(127);
        }
        monitor_run(death_pipe[0], status_pipe[1], srv);
        _exit(0);
    }

    /* Wrapper. Keep the parent ends and the death-pipe write end. */
    close(in_pipe[0]);
    close(out_pipe[1]);
    close(death_pipe[0]);
    close(status_pipe[1]);

    int32_t sp = -1;
    if (read_full(status_pipe[0], &sp, sizeof(sp)) != 0 || sp <= 0) {
        int saved = errno != 0 ? errno : ECHILD;
        kill(mon, SIGKILL);
        waitpid(mon, NULL, 0);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(death_pipe[1]);
        close(status_pipe[0]);
        errno = saved;
        log_error("stdio_start: monitor did not report a server pid");
        return -1;
    }
    int fl = fcntl(status_pipe[0], F_GETFL, 0);
    if (fl >= 0) {
        fcntl(status_pipe[0], F_SETFL, fl | O_NONBLOCK);
    }

    /* Both ends are non-blocking so a large write can drain stdout
     * instead of stalling the loop thread. A blocking write of the
     * whole frame deadlocks when the child fills the stdout pipe
     * before it finishes reading the request (🎯T48). */
    if (set_nonblock(in_pipe[1]) != 0 || set_nonblock(out_pipe[0]) != 0) {
        int saved = errno;
        kill(mon, SIGKILL);
        waitpid(mon, NULL, 0);
        kill((pid_t)sp, SIGKILL);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(death_pipe[1]);
        close(status_pipe[0]);
        errno = saved;
        log_error("stdio_start: O_NONBLOCK: %s", strerror(saved));
        return -1;
    }

    s->stdin_fd     = in_pipe[1];
    s->stdout_fd    = out_pipe[0];
    s->stdout_eof   = 0;
    s->pid          = (pid_t)sp;
    s->monitor_pid  = mon;
    s->death_fd     = death_pipe[1];
    s->status_fd    = status_pipe[0];
    s->status_got   = 0;

    /* Fresh framing buffer for this child. A previous stop() may
     * have left a reader behind holding partial bytes from the old
     * child; those are meaningless against a new child. */
    reader_reset(s);

    log_debug("stdio_start: spawned %s (pid %d, monitor %d)",
              s->cmd, (int)s->pid, (int)s->monitor_pid);
    return 0;
}

/* Read the monitor's wait-status word. 1 = got it, 0 = not yet,
 * -1 = the status pipe failed. timeout_ms 0 is a single non-blocking
 * try. The server is the monitor's child, so the wrapper cannot
 * waitpid it. */
static int take_status(struct stdio_self *s, int timeout_ms, int *st) {
    if (s->status_fd < 0) {
        errno = ECHILD;
        return -1;
    }
    int waited = 0;
    for (;;) {
        while (s->status_got < (int)sizeof(int32_t)) {
            ssize_t r = read(s->status_fd,
                             s->status_bytes + s->status_got,
                             sizeof(int32_t) - (size_t)s->status_got);
            if (r > 0) {
                s->status_got += (int)r;
                continue;
            }
            if (r == 0) {
                errno = EPIPE;
                return -1;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return -1;
        }
        if (s->status_got == (int)sizeof(int32_t)) {
            int32_t v = 0;
            memcpy(&v, s->status_bytes, sizeof(v));
            s->status_got = 0;
            *st = (int)v;
            return 1;
        }
        if (waited >= timeout_ms) return 0;
        int slice = timeout_ms - waited;
        if (slice > 50) slice = 50;
        struct pollfd pfd = { .fd = s->status_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, slice);
        if (pr < 0 && errno == EINTR) continue;
        waited += slice;
    }
}

static void finish_monitor(struct stdio_self *s) {
    if (s->monitor_pid > 0) {
        int waited = 0;
        while (waited < 1500) {
            pid_t r = waitpid(s->monitor_pid, NULL, WNOHANG);
            if (r == s->monitor_pid || (r == -1 && errno == ECHILD)) {
                s->monitor_pid = -1;
                break;
            }
            if (r == -1 && errno == EINTR) continue;
            struct timespec ts = { .tv_nsec = 10 * 1000 * 1000L };
            nanosleep(&ts, NULL);
            waited += 10;
        }
        if (s->monitor_pid > 0) {
            kill(s->monitor_pid, SIGKILL);
            while (waitpid(s->monitor_pid, NULL, 0) == -1 && errno == EINTR) {
            }
            s->monitor_pid = -1;
        }
    }
    close_fd(&s->death_fd);
    close_fd(&s->status_fd);
    s->status_got = 0;
}

static int stdio_stop(void *vself) {
    struct stdio_self *s = vself;
    /* Close stdin first so the child sees EOF and (hopefully) exits
     * gracefully. Then escalate. The monitor waitpids the server and
     * writes the status; we do not waitpid the server ourselves. */
    close_fd(&s->stdin_fd);

    if (s->pid == -1 && s->monitor_pid <= 0) {
        close_fd(&s->stdout_fd);
        finish_monitor(s);
        return 0;
    }

    int status = 0;
    int r = take_status(s, 200, &status);
    if (r == 0 && s->pid > 0) {
        log_debug("stdio_stop: SIGTERM pid %d", (int)s->pid);
        kill(s->pid, SIGTERM);
        r = take_status(s, 500, &status);
    }
    if (r == 0 && s->pid > 0) {
        log_warn("stdio_stop: SIGKILL pid %d", (int)s->pid);
        kill(s->pid, SIGKILL);
        r = take_status(s, 500, &status);
    }
    if (r == 0) {
        log_error("stdio_stop: child %d did not die even after SIGKILL",
                  (int)s->pid);
        /* Closing the death pipe makes the monitor finish the reap
         * if our signals did not. */
        close_fd(&s->death_fd);
    }

    s->pid = -1;
    finish_monitor(s);
    close_fd(&s->stdout_fd);
    return 0;
}

static int stdio_poll_fd(void *vself) {
    struct stdio_self *s = vself;
    return s->stdout_fd;
}

/* Read every byte currently available on stdout into the framing
 * buffer. Returns 0 on EAGAIN or EOF, -1 on a hard read error.
 * Bytes read here stay in the reader until pump pops them, including
 * bytes pulled in while send is unblocking a full pipe. */
static int fill_reader_from_stdout(struct stdio_self *s) {
    if (s->stdout_fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (s->stdout_eof) {
        return 0;
    }
    if (!s->reader_live) {
        reader_reset(s);
    }
    char buf[8192];
    for (;;) {
        ssize_t r;
        do {
            r = read(s->stdout_fd, buf, sizeof(buf));
        } while (r == -1 && errno == EINTR);
        if (r == 0) {
            s->stdout_eof = 1;
            return 0;
        }
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            log_error("stdio: read(fd=%d): %s",
                      s->stdout_fd, strerror(errno));
            return -1;
        }
        mcp_reader_feed(&s->reader, buf, (size_t)r);
    }
}

static int pop_stdout_messages(struct stdio_self *s,
                               transport_on_message on_msg, void *ctx) {
    if (!s->reader_live) {
        return 0;
    }
    for (;;) {
        const char *line = NULL;
        size_t      len  = 0;
        int rc = mcp_reader_pop(&s->reader, &line, &len);
        if (rc == MCP_READER_EMPTY) {
            return 0;
        }
        if (rc == MCP_READER_TOO_LONG) {
            /* Same contract as the HTTP transport: an over-cap
             * message is a failed request, never a silently dropped
             * one. EPROTO lets the event loop settle in-flight
             * calls with a JSON-RPC error so the agent is not left
             * waiting on a reply that will never come. */
            log_error("stdio_pump: line exceeded %u-byte cap; "
                      "failing the read so the request is not left hanging",
                      (unsigned)s->reader.max);
            errno = EPROTO;
            return -1;
        }
        if (on_msg != NULL) {
            on_msg(ctx, line, len);
        }
    }
}

static int stdio_pump(void *vself,
                      transport_on_message on_msg, void *ctx) {
    struct stdio_self *s = vself;
    if (s->stdout_fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (fill_reader_from_stdout(s) != 0) {
        return -1;
    }
    int popped = pop_stdout_messages(s, on_msg, ctx);
    if (popped != 0) {
        return popped;
    }
    if (s->stdout_eof) {
        return 1;
    }
    return 0;
}

static int stdio_send(void *vself, const void *bytes, size_t n) {
    struct stdio_self *s = vself;
    if (s->stdin_fd < 0) {
        errno = EBADF;
        return -1;
    }
    const char *p = bytes;
    size_t left = n;
    while (left > 0) {
        ssize_t w;
        do {
            w = write(s->stdin_fd, p, left);
        } while (w == -1 && errno == EINTR);
        if (w > 0) {
            p    += (size_t)w;
            left -= (size_t)w;
            continue;
        }
        if (w == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            /* The request pipe is full. The child is often blocked
             * writing stdout. Drain that pipe, then wait until either
             * side can move. */
            if (fill_reader_from_stdout(s) != 0) {
                return -1;
            }
            struct pollfd pfds[2];
            pfds[0].fd = s->stdin_fd;
            pfds[0].events = POLLOUT;
            pfds[0].revents = 0;
            nfds_t np = 1;
            if (!s->stdout_eof && s->stdout_fd >= 0) {
                pfds[1].fd = s->stdout_fd;
                pfds[1].events = POLLIN;
                pfds[1].revents = 0;
                np = 2;
            }
            int pr;
            do {
                pr = poll(pfds, np, -1);
            } while (pr < 0 && errno == EINTR);
            if (pr < 0) {
                log_error("stdio_send: poll: %s", strerror(errno));
                return -1;
            }
            continue;
        }
        log_error("stdio_send: write: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static void stdio_destroy(void *vself) {
    struct stdio_self *s = vself;
    if (s == NULL) {
        return;
    }
    /* stop is idempotent; calling it here ensures we never leak an
     * unreaped child if the caller forgot to stop first. */
    stdio_stop(s);
    if (s->reader_live) {
        mcp_reader_free(&s->reader);
        s->reader_live = 0;
    }
    free(s);
}

static const struct transport_ops stdio_ops = {
    .start    = stdio_start,
    .stop     = stdio_stop,
    .poll_fd  = stdio_poll_fd,
    .pump     = stdio_pump,
    .send     = stdio_send,
    .destroy  = stdio_destroy,
};

/* ---------- public constructors ---------- */

struct transport *transport_stdio_new(const char *cmd, char *const argv[]) {
    if (cmd == NULL || argv == NULL) {
        errno = EINVAL;
        return NULL;
    }
    struct stdio_self *s = xcalloc(1, sizeof(*s));
    s->cmd          = cmd;
    s->argv         = argv;
    s->pid          = -1;
    s->monitor_pid  = -1;
    s->death_fd     = -1;
    s->status_fd    = -1;
    s->status_got   = 0;
    s->stdin_fd     = -1;
    s->stdout_fd    = -1;
    s->reader_live  = 0;

    struct transport *t = xcalloc(1, sizeof(*t));
    t->ops  = &stdio_ops;
    t->self = s;
    return t;
}

pid_t transport_stdio_pid(const struct transport *t) {
    if (t == NULL || t->ops != &stdio_ops) {
        return -1;
    }
    const struct stdio_self *s = t->self;
    return s->pid;
}

int transport_stdio_reap(struct transport *t, int *status) {
    if (t == NULL || t->ops != &stdio_ops) {
        errno = EINVAL;
        return -1;
    }
    struct stdio_self *s = t->self;
    if (s->pid == -1) {
        return 0;
    }
    int st = 0;
    int r = take_status(s, 0, &st);
    if (r == 0) {
        return 0;
    }
    if (r < 0) {
        if (errno == ECHILD || errno == EPIPE) {
            s->pid = -1;
            finish_monitor(s);
            if (status != NULL) {
                *status = 0;
            }
            return 1;
        }
        return -1;
    }
    s->pid = -1;
    finish_monitor(s);
    if (status != NULL) {
        *status = st;
    }
    return 1;
}
