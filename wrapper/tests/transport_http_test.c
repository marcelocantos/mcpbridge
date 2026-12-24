/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

/* Integration test for the HTTP transport.
 *
 * Forks a tiny fake MCP server that speaks enough of Streamable
 * HTTP to answer an initialize POST (plain JSON response + MCP-
 * Session-Id header), a follow-up tools/list POST (SSE response
 * carrying a response event AND a notification event before close),
 * and rejects requests that omit the session id after initialize.
 * The parent process drives transport_http against it:
 *
 *   1. transport_send(initialize) -> pump collects initialize result
 *      and the transport captures the session id.
 *   2. transport_send(tools/list) -> pump collects two messages: the
 *      response and the SSE notification, in that order.
 *   3. transport_send(tools/list) against a port with no listener
 *      fails cleanly.
 *
 * A 5s watchdog via SIGALRM aborts the process on hang. */

#include "../src/log.h"
#include "../src/transport.h"
#include "../src/transport_http.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/stat.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* glibc marks read/write warn_unused_result, which a (void) cast does not
 * silence under -Werror; assigning the result does. These calls are test
 * peers whose failure shows up as the test failing. */
#define IGNORE_RESULT(call) do { ssize_t ignored_ = (call); (void)ignored_; } while (0)

static int fail_count = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            fail_count++;                                                  \
        }                                                                  \
    } while (0)

static void install_watchdog(void) {
    struct sigaction sa = {0};
    sa.sa_handler = SIG_DFL;
    sigaction(SIGALRM, &sa, NULL);
    /* Generous: the payload sweep moves several megabytes through
     * loopback. Still short enough to catch a hang. */
    alarm(30);
}

/* ==========================================================
 * Fake server (runs in child process).
 *
 * Binds 127.0.0.1:0, writes the bound port to the supplied fd as
 * a 4-byte big-endian integer, then serves two requests and exits.
 * ========================================================== */

/* Write all n bytes or die. */
static int write_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
    size_t left = n;
    while (left > 0) {
        ssize_t w = write(fd, p, left);
        if (w > 0) { p += w; left -= (size_t)w; continue; }
        if (w == -1 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

/* Read until CRLF-CRLF. Returns header byte count on success (bytes
 * after header go to *trail_len at trail_buf), -1 on error. */
static int read_headers(int fd, char *buf, size_t cap,
                        size_t *total_out, size_t *header_end_out) {
    size_t have = 0;
    for (;;) {
        if (have >= cap) return -1;
        ssize_t r = read(fd, buf + have, cap - have);
        if (r <= 0) return -1;
        have += (size_t)r;
        for (size_t i = 3; i < have; i++) {
            if (buf[i-3] == '\r' && buf[i-2] == '\n'
             && buf[i-1] == '\r' && buf[i]   == '\n') {
                *header_end_out = i + 1;
                *total_out = have;
                return 0;
            }
        }
    }
}

static int parse_content_length(const char *hdr, size_t n) {
    const char *p = hdr;
    const char *end = hdr + n;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (eol == NULL) break;
        size_t line_len = (size_t)(eol - p);
        if (line_len > 15 && strncasecmp(p, "Content-Length:", 15) == 0) {
            return (int)strtol(p + 15, NULL, 10);
        }
        p = eol + 1;
    }
    return -1;
}

/* Check if header block contains `name: value` (case-insensitive
 * on the name, literal on the value). */
static int has_header(const char *hdr, size_t n,
                      const char *name, const char *value) {
    size_t nlen = strlen(name);
    size_t vlen = strlen(value);
    const char *p = hdr;
    const char *end = hdr + n;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (eol == NULL) break;
        size_t line_len = (size_t)(eol - p);
        if (line_len > nlen + 1
         && strncasecmp(p, name, nlen) == 0
         && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            if ((size_t)(eol - v) >= vlen
             && memcmp(v, value, vlen) == 0) {
                return 1;
            }
        }
        p = eol + 1;
    }
    return 0;
}

/* Serve one request. Returns 1 if this was the initialize request,
 * 0 for a follow-up, -1 on error. */
/* When non-zero, the non-initialize response carries an SSE event
 * whose result string is this many bytes. Set before fork_server so
 * the server child inherits it. Used by the payload-ceiling sweep:
 * the wrapper used to assemble SSE events into a fixed 64 KiB buffer
 * and truncate silently past that, which downstream dropped as
 * unparseable JSON — leaving the agent waiting forever. */
static size_t g_payload_bytes = 0;

/* The fixed text around the payload in the large-response body. */
static const char big_prefix[] =
    "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"text\":\"";
static const char big_suffix[] = "\"}}";

/* Length of the JSON message the server emits for a given payload. */
static size_t big_msg_len(size_t payload) {
    return (sizeof(big_prefix) - 1) + payload + (sizeof(big_suffix) - 1);
}

/* Write one HTTP chunk with the given body bytes. */
static int write_chunk(int fd, const char *bytes, size_t n) {
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "%zx\r\n", n);
    if (write_all(fd, hdr, (size_t)hn) != 0) return -1;
    if (write_all(fd, bytes, n) != 0) return -1;
    return write_all(fd, "\r\n", 2);
}

/* Emit a chunked SSE response whose single data event carries a
 * result string of g_payload_bytes bytes. Deliberately split across
 * many small chunks so the chunked decoder and the SSE parser both
 * see the payload arrive in pieces. */
static void serve_big(int client_fd) {
    const char resp_hdr[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: close\r\n"
        "\r\n";
    write_all(client_fd, resp_hdr, sizeof(resp_hdr) - 1);

    char head[128];
    int hn = snprintf(head, sizeof(head), "data: %s", big_prefix);
    write_chunk(client_fd, head, (size_t)hn);

    char filler[8192];
    memset(filler, 'x', sizeof(filler));
    size_t left = g_payload_bytes;
    while (left > 0) {
        size_t take = left < sizeof(filler) ? left : sizeof(filler);
        if (write_chunk(client_fd, filler, take) != 0) return;
        left -= take;
    }

    char tail[32];
    int tn = snprintf(tail, sizeof(tail), "%s\n\n", big_suffix);
    write_chunk(client_fd, tail, (size_t)tn);
    write_all(client_fd, "0\r\n\r\n", 5);
}

static int serve_one(int client_fd, int is_first) {
    char hdr_buf[4096];
    size_t total = 0, hdr_end = 0;
    if (read_headers(client_fd, hdr_buf, sizeof(hdr_buf),
                     &total, &hdr_end) != 0) {
        return -1;
    }
    int clen = parse_content_length(hdr_buf, hdr_end);
    if (clen < 0) clen = 0;

    /* Consume (and discard) body. We don't inspect it beyond the
     * method-name sniff below. */
    char body[8192];
    int body_have = (int)(total - hdr_end);
    if (body_have > 0) {
        memmove(body, hdr_buf + hdr_end, (size_t)body_have);
    }
    while (body_have < clen) {
        ssize_t r = read(client_fd, body + body_have,
                         (size_t)(clen - body_have));
        if (r <= 0) return -1;
        body_have += (int)r;
    }
    body[body_have < (int)sizeof(body) ? body_have : (int)sizeof(body) - 1] = '\0';

    int is_initialize = (strstr(body, "\"initialize\"") != NULL);

    /* After the first (initialize) request, every subsequent request
     * MUST carry an MCP-Session-Id header. Verify; if missing, 400. */
    if (!is_first) {
        if (!has_header(hdr_buf, hdr_end, "MCP-Session-Id", "sess-abc")) {
            const char err[] =
                "HTTP/1.1 400 Bad Request\r\n"
                "Content-Length: 0\r\n\r\n";
            write_all(client_fd, err, sizeof(err) - 1);
            return 0;
        }
    }

    if (is_initialize) {
        /* Plain JSON response + session id. */
        const char json_body[] =
            "{\"jsonrpc\":\"2.0\",\"id\":1,"
            "\"result\":{\"protocolVersion\":\"2025-11-25\"}}";
        char resp[512];
        int n = snprintf(resp, sizeof(resp),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/json\r\n"
            "MCP-Session-Id: sess-abc\r\n"
            "Content-Length: %zu\r\n"
            "Connection: close\r\n"
            "\r\n%s",
            sizeof(json_body) - 1, json_body);
        write_all(client_fd, resp, (size_t)n);
        return 1;
    }

    if (g_payload_bytes > 0) {
        serve_big(client_fd);
        return 0;
    }

    /* tools/list (or any follow-up) → SSE body with one response and
     * one notification, both chunked so the test exercises chunked
     * dechunking. */
    const char resp_hdr[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: close\r\n"
        "\r\n";
    write_all(client_fd, resp_hdr, sizeof(resp_hdr) - 1);

    /* Chunk 1: response event. */
    const char evt1[] =
        "data: {\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"tools\":[]}}\n\n";
    char chunk[256];
    int cn = snprintf(chunk, sizeof(chunk),
                      "%zx\r\n%s\r\n", sizeof(evt1) - 1, evt1);
    write_all(client_fd, chunk, (size_t)cn);

    /* Chunk 2: notification event. */
    const char evt2[] =
        "data: {\"jsonrpc\":\"2.0\","
        "\"method\":\"notifications/tools/list_changed\"}\n\n";
    cn = snprintf(chunk, sizeof(chunk),
                  "%zx\r\n%s\r\n", sizeof(evt2) - 1, evt2);
    write_all(client_fd, chunk, (size_t)cn);

    /* Terminator. */
    const char term[] = "0\r\n\r\n";
    write_all(client_fd, term, sizeof(term) - 1);
    return 0;
}

/* Child entry: binds, reports port, serves N requests, exits. */
static void run_server(int report_fd, int request_count) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) _exit(10);
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family      = AF_INET;
    /* 127.0.0.1 — spelled out rather than via INADDR_LOOPBACK, which
     * needs platform-specific feature-test macros beyond
     * _POSIX_C_SOURCE=200809L. */
    addr.sin_addr.s_addr = htonl(0x7F000001);
    addr.sin_port        = 0;
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) _exit(11);
    if (listen(srv, 1) != 0) _exit(12);

    socklen_t alen = sizeof(addr);
    if (getsockname(srv, (struct sockaddr *)&addr, &alen) != 0) _exit(13);
    uint16_t port_net = addr.sin_port; /* network order */
    uint32_t port_be  = (uint32_t)port_net; /* 16-bit in 32-bit slot */
    write_all(report_fd, &port_be, sizeof(port_be));

    int is_first = 1;
    for (int i = 0; i < request_count; i++) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) _exit(14);
        serve_one(c, is_first);
        is_first = 0;
        close(c);
    }
    close(srv);
    _exit(0);
}

/* ==========================================================
 * Parent-side: launches server, runs transport, collects
 * ========================================================== */

/* Fork a server that handles `request_count` requests and return
 * its port plus pid. */
static int fork_server(int request_count, pid_t *child_out) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(pipefd[0]);
        run_server(pipefd[1], request_count);
        _exit(99);
    }
    close(pipefd[1]);
    uint32_t port_be = 0;
    if (read(pipefd[0], &port_be, sizeof(port_be)) != sizeof(port_be)) {
        close(pipefd[0]);
        return -1;
    }
    close(pipefd[0]);
    *child_out = pid;
    return (int)ntohs((uint16_t)port_be);
}

struct collector {
    char   buf[8192];
    size_t lens[8];
    size_t count;
    size_t total;
};

static void collect(void *vctx, const char *line, size_t len) {
    struct collector *c = vctx;
    if (c->count >= sizeof(c->lens) / sizeof(c->lens[0])) return;
    size_t room = sizeof(c->buf) - c->total;
    size_t take = len < room ? len : room;
    memcpy(c->buf + c->total, line, take);
    c->lens[c->count++] = take;
    c->total += take;
}

/* Pump until `*count` reaches want_msgs or the poll times out.
 * `count` points at the collector's own tally, so this works for any
 * collector shape. */
static int pump_until(struct transport *t,
                      transport_on_message on_msg, void *ctx,
                      const size_t *count,
                      size_t want_msgs, int timeout_ms) {
    int fd = transport_poll_fd(t);
    while (*count < want_msgs) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr == 0) break;
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int r = transport_pump(t, on_msg, ctx);
        if (r < 0) return -1;
    }
    return 0;
}

/* Verify a buffer contains substring `needle`. */
static int contains(const char *buf, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (len < nlen) return 0;
    for (size_t i = 0; i + nlen <= len; i++) {
        if (memcmp(buf + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static void test_round_trip(void) {
    pid_t child = 0;
    int port = fork_server(2, &child);
    CHECK(port > 0, "server started and reported port");
    if (port <= 0) return;

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);

    struct transport *t = transport_http_new(url);
    CHECK(t != NULL, "transport created");

    int rc = transport_start(t);
    CHECK(rc == 0, "transport started");
    CHECK(transport_poll_fd(t) >= 0, "poll_fd set (self-pipe)");

    /* 1. initialize (plain JSON response). */
    const char init_msg[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{}}\n";
    rc = transport_send(t, init_msg, sizeof(init_msg) - 1);
    CHECK(rc == 0, "initialize sent");

    struct collector coll = {0};
    rc = pump_until(t, collect, &coll, &coll.count, 1, 2000);
    CHECK(rc == 0, "pump succeeded");
    CHECK(coll.count == 1, "one message collected for initialize");
    CHECK(contains(coll.buf, coll.total, "\"result\""),
          "initialize response contains a result");
    CHECK(contains(coll.buf, coll.total, "2025-11-25"),
          "initialize response echoes protocol version");

    /* 2. tools/list (SSE chunked response: response + notification). */
    memset(&coll, 0, sizeof(coll));
    const char list_msg[] =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n";
    rc = transport_send(t, list_msg, sizeof(list_msg) - 1);
    CHECK(rc == 0, "tools/list sent (session id propagated)");

    rc = pump_until(t, collect, &coll, &coll.count, 2, 2000);
    CHECK(rc == 0, "pump succeeded for tools/list");
    CHECK(coll.count == 2, "two messages collected (response + notification)");

    /* The response came first per send order; the notification
     * followed. Both messages end up concatenated into coll.buf; we
     * just verify both payloads are present somewhere in the buffer. */
    CHECK(contains(coll.buf, coll.total, "\"tools\":[]"),
          "tools/list response present");
    CHECK(contains(coll.buf, coll.total, "list_changed"),
          "list_changed notification present");

    rc = transport_stop(t);
    CHECK(rc == 0, "transport stopped");
    transport_destroy(t);

    int status = 0;
    waitpid(child, &status, 0);
}

/* Records only the shape of each delivered message, so the sweep can
 * run at megabyte sizes without a megabyte-sized buffer. */
struct big_collector {
    size_t count;
    size_t len;        /* length of the first message */
    int    head_ok;    /* first message starts with the expected prefix */
    int    tail_ok;    /* ...and ends with the expected suffix */
};

static void collect_big(void *vctx, const char *line, size_t len) {
    struct big_collector *c = vctx;
    if (c->count++ > 0) return;
    c->len = len;
    c->head_ok = len >= sizeof(big_prefix) - 1
              && memcmp(line, big_prefix, sizeof(big_prefix) - 1) == 0;
    c->tail_ok = len >= sizeof(big_suffix) - 1
              && memcmp(line + len - (sizeof(big_suffix) - 1),
                        big_suffix, sizeof(big_suffix) - 1) == 0;
}

/* Drive one request/response pair at the given payload size and
 * report what came back. Returns the transport_send result for the
 * second (large) request; *out is filled from the pump. */
static int drive_payload(size_t payload, struct big_collector *out,
                         int *send_errno) {
    g_payload_bytes = payload;
    pid_t child = 0;
    int port = fork_server(2, &child);
    if (port <= 0) {
        g_payload_bytes = 0;
        return -2;
    }

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
    struct transport *t = transport_http_new(url);
    transport_start(t);

    const char init_msg[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{}}\n";
    transport_send(t, init_msg, sizeof(init_msg) - 1);
    struct collector coll = {0};
    pump_until(t, collect, &coll, &coll.count, 1, 2000);

    const char list_msg[] =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n";
    errno = 0;
    int rc = transport_send(t, list_msg, sizeof(list_msg) - 1);
    *send_errno = errno;
    if (rc == 0) {
        pump_until(t, collect_big, out, &out->count, 1, 2000);
    }

    transport_stop(t);
    transport_destroy(t);
    int status = 0;
    waitpid(child, &status, 0);
    g_payload_bytes = 0;
    return rc;
}

/* A response of any size up to the cap crosses the transport whole.
 *
 * The sizes bracket the old fixed 64 KiB SSE buffer: 32 KiB passed
 * before this test existed, everything at or above 64 KiB was
 * silently truncated. */
static void test_payload_sizes(void) {
    static const size_t sizes[] = {
        1024u,
        32u * 1024u,
        64u * 1024u,
        200u * 1024u,
        1024u * 1024u,
    };

    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        struct big_collector got = {0};
        int send_errno = 0;
        int rc = drive_payload(sizes[i], &got, &send_errno);

        char msg[128];
        snprintf(msg, sizeof(msg),
                 "%zu-byte payload: send succeeded", sizes[i]);
        CHECK(rc == 0, msg);
        snprintf(msg, sizeof(msg),
                 "%zu-byte payload: exactly one message delivered",
                 sizes[i]);
        CHECK(got.count == 1, msg);
        snprintf(msg, sizeof(msg),
                 "%zu-byte payload: delivered whole (%zu of %zu bytes)",
                 sizes[i], got.len, big_msg_len(sizes[i]));
        CHECK(got.len == big_msg_len(sizes[i]), msg);
        snprintf(msg, sizeof(msg),
                 "%zu-byte payload: message intact end to end", sizes[i]);
        CHECK(got.head_ok && got.tail_ok, msg);
    }
}

/* Past the cap the request fails loudly. It must not hang, and it
 * must not deliver a truncated message that downstream would drop. */
static void test_payload_over_cap(void) {
    struct big_collector got = {0};
    int send_errno = 0;
    int rc = drive_payload(5u * 1024u * 1024u, &got, &send_errno);

    CHECK(rc < 0, "over-cap response fails the send rather than hanging");
    CHECK(send_errno == EPROTO,
          "over-cap response reports EPROTO so dispatch can answer the "
          "agent with an error");
    CHECK(got.count == 0, "no truncated message is delivered");
}

static void test_bad_url(void) {
    struct transport *t;

    t = transport_http_new("ftp://localhost:1/x");
    CHECK(t == NULL, "non-http scheme rejected");

    t = transport_http_new("http://example.com/mcp");
    CHECK(t == NULL, "non-loopback host rejected");

    t = transport_http_new("http://localhost:99999/mcp");
    CHECK(t == NULL, "out-of-range port rejected");

    t = transport_http_new("http://localhost");
    CHECK(t != NULL, "default path accepted");
    if (t) transport_destroy(t);

    t = transport_http_new("http://127.0.0.1:1/mcp\r\nX-Injected: 1");
    CHECK(t == NULL, "CR/LF in the url rejected");
    t = transport_http_new("http://127.0.0.1:1/m cp");
    CHECK(t == NULL, "a space in the url rejected");
    t = transport_http_new("http://127.0.0.1:1/m\177cp");
    CHECK(t == NULL, "DEL in the url rejected");

    /* The transport parses with the function the config validator
     * uses, so these mirror corpus cases rather than define anything. */
    t = transport_http_new("http://[::1]:9000/mcp");
    CHECK(t != NULL, "bracketed IPv6 loopback accepted");
    if (t) transport_destroy(t);
    t = transport_http_new("http://[127.0.0.1]:9000/mcp");
    CHECK(t == NULL, "brackets around an IPv4 address rejected");
    t = transport_http_new("http://[localhost]/mcp");
    CHECK(t == NULL, "brackets around a name rejected");
    t = transport_http_new("http://::1/mcp");
    CHECK(t == NULL, "an unbracketed IPv6 literal rejected");
    t = transport_http_new("http://user:pw@localhost/mcp");
    CHECK(t == NULL, "a userinfo rejected");

    char url[512];
    char path[300];
    memset(path, 'a', sizeof(path));
    path[0] = '/';
    path[255] = '\0';
    snprintf(url, sizeof(url), "http://127.0.0.1:1%s", path);
    t = transport_http_new(url);
    CHECK(t != NULL, "a 255-byte path accepted");
    if (t) transport_destroy(t);
    path[255] = 'a';
    path[256] = '\0';
    snprintf(url, sizeof(url), "http://127.0.0.1:1%s", path);
    t = transport_http_new(url);
    CHECK(t == NULL, "a 256-byte path rejected");
}

/* Peer that accepts one connection, optionally writes a 200 with a
 * huge Content-Length, then pauses. Reports the port, then one byte
 * once accept has returned, so the parent can tell the client is
 * connected. */
static int start_stalling_peer(int huge_content_length, pid_t *child_out,
                               int *ready_fd) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) _exit(10);
        int opt = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(0x7F000001);
        addr.sin_port = 0;
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) _exit(11);
        if (listen(srv, 1) != 0) _exit(12);
        socklen_t alen = sizeof(addr);
        if (getsockname(srv, (struct sockaddr *)&addr, &alen) != 0) _exit(13);
        uint32_t port_be = (uint32_t)addr.sin_port;
        if (write_all(pipefd[1], &port_be, sizeof(port_be)) != 0) _exit(14);
        int c = accept(srv, NULL, NULL);
        if (c < 0) _exit(15);
        char ready = 1;
        if (write_all(pipefd[1], &ready, 1) != 0) _exit(16);
        if (huge_content_length) {
            const char hdr[] =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: 1000000000\r\n"
                "Connection: close\r\n"
                "\r\n";
            if (write_all(c, hdr, sizeof(hdr) - 1) != 0) _exit(17);
        }
        for (;;) pause();
    }
    close(pipefd[1]);
    uint32_t port_be = 0;
    if (read(pipefd[0], &port_be, sizeof(port_be)) != (ssize_t)sizeof(port_be)) {
        close(pipefd[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return -1;
    }
    *child_out = pid;
    *ready_fd = pipefd[0];
    return (int)ntohs((uint16_t)port_be);
}

static void stop_peer(pid_t peer) {
    if (peer > 0) {
        kill(peer, SIGKILL);
        waitpid(peer, NULL, 0);
    }
}

/* The send runs in a child with a 2s alarm. A peer that accepts and
 * stays silent must make transport_send return ETIMEDOUT inside that
 * alarm. If the budget is ignored, the child dies with SIGALRM and
 * this process records the failure instead of hanging the suite. */
static void test_read_is_inside_the_call_budget(void) {
    pid_t peer = 0;
    int ready_fd = -1;
    int port = start_stalling_peer(0, &peer, &ready_fd);
    CHECK(port > 0, "stalling peer started");
    if (port <= 0) return;

    pid_t kid = fork();
    if (kid < 0) {
        stop_peer(peer);
        close(ready_fd);
        CHECK(0, "fork budget child");
        return;
    }
    if (kid == 0) {
        close(ready_fd);
        char url[64];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
        struct transport *t = transport_http_new(url);
        if (t == NULL) _exit(3);
        transport_http_set_call_timeout(t, 200);
        if (transport_start(t) != 0) _exit(4);
        const char body[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n";
        alarm(2);
        errno = 0;
        int rc = transport_send(t, body, sizeof(body) - 1);
        int err = errno;
        alarm(0);
        _exit(rc == -1 && err == ETIMEDOUT ? 0 : 2);
    }
    int st = 0;
    waitpid(kid, &st, 0);
    stop_peer(peer);
    close(ready_fd);
    if (WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM) {
        CHECK(0, "a peer that accepts and stays silent hits the call budget "
                 "(send blocked past the 2s alarm)");
        return;
    }
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "a peer that accepts and stays silent hits the call budget");
}

/* Same budget, after headers have arrived. A Content-Length larger
 * than the body cap must not turn into an unbounded read. */
static void test_body_read_is_inside_the_call_budget(void) {
    pid_t peer = 0;
    int ready_fd = -1;
    int port = start_stalling_peer(1, &peer, &ready_fd);
    CHECK(port > 0, "huge-length peer started");
    if (port <= 0) return;

    pid_t kid = fork();
    if (kid < 0) {
        stop_peer(peer);
        close(ready_fd);
        CHECK(0, "fork body-budget child");
        return;
    }
    if (kid == 0) {
        close(ready_fd);
        char url[64];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
        struct transport *t = transport_http_new(url);
        if (t == NULL) _exit(3);
        transport_http_set_call_timeout(t, 200);
        if (transport_start(t) != 0) _exit(4);
        const char body[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n";
        alarm(2);
        errno = 0;
        int rc = transport_send(t, body, sizeof(body) - 1);
        int err = errno;
        alarm(0);
        _exit(rc == -1 && err == ETIMEDOUT ? 0 : 2);
    }
    int st = 0;
    waitpid(kid, &st, 0);
    stop_peer(peer);
    close(ready_fd);
    if (WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM) {
        CHECK(0, "body read with a huge Content-Length hits the call budget "
                 "(send blocked past the 2s alarm)");
        return;
    }
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "body read with a huge Content-Length hits the call budget");
}

/* A body larger than the loopback socket buffer. The peer never
 * reads, so write blocks once the buffer fills. 1 MiB is past the
 * 128 KiB default send space even if the kernel doubles it. */
enum { k_blocking_body = 1024 * 1024 };

/* The send runs in a child with a 2s alarm. A write that ignores the
 * call budget dies with SIGALRM. A write that honours it returns
 * ETIMEDOUT inside the alarm. */
static void test_write_is_inside_the_call_budget(void) {
    pid_t peer = 0;
    int ready_fd = -1;
    int port = start_stalling_peer(0, &peer, &ready_fd);
    CHECK(port > 0, "write-stall peer started");
    if (port <= 0) return;

    pid_t kid = fork();
    if (kid < 0) {
        stop_peer(peer);
        close(ready_fd);
        CHECK(0, "fork write-budget child");
        return;
    }
    if (kid == 0) {
        close(ready_fd);
        char url[64];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
        struct transport *t = transport_http_new(url);
        if (t == NULL) _exit(3);
        transport_http_set_call_timeout(t, 200);
        if (transport_start(t) != 0) _exit(4);
        char *body = malloc(k_blocking_body);
        if (body == NULL) _exit(5);
        memset(body, 'x', k_blocking_body);
        alarm(2);
        errno = 0;
        int rc = transport_send(t, body, k_blocking_body);
        int err = errno;
        alarm(0);
        _exit(rc == -1 && err == ETIMEDOUT ? 0 : 2);
    }
    int st = 0;
    waitpid(kid, &st, 0);
    stop_peer(peer);
    close(ready_fd);
    if (WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM) {
        CHECK(0, "a write the peer never reads hits the call budget "
                 "(send blocked past the 2s alarm)");
        return;
    }
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "a write the peer never reads hits the call budget");
}

/* SIGTERM while the wrapper is blocked in the post-connect read must
 * make run_loop return. The call budget is far longer than the wait,
 * so a pass is the signal path, not the timeout path. */
static void test_sigterm_aborts_stuck_read(void) {
    if (access("./mcpbridge", X_OK) != 0) {
        CHECK(0, "./mcpbridge is built");
        return;
    }
    pid_t peer = 0;
    int ready_fd = -1;
    int port = start_stalling_peer(0, &peer, &ready_fd);
    CHECK(port > 0, "stalling peer started for SIGTERM");
    if (port <= 0) return;

    char cfg[] = "/tmp/mcpb-t47-XXXXXX";
    int cfd = mkstemp(cfg);
    CHECK(cfd >= 0, "config temp file");
    if (cfd < 0) {
        stop_peer(peer);
        close(ready_fd);
        return;
    }
    char text[256];
    int n = snprintf(text, sizeof(text),
        "{\n"
        "  \"schema\": 2,\n"
        "  \"name\": \"t47\",\n"
        "  \"url\": \"http://127.0.0.1:%d/mcp\",\n"
        "  \"tool_call_timeout_ms\": 60000\n"
        "}\n", port);
    CHECK(n > 0 && (size_t)n < sizeof(text), "config fits");
    if (write_all(cfd, text, (size_t)n) != 0) {
        CHECK(0, "wrote config");
    }
    close(cfd);

    int inpipe[2];
    if (pipe(inpipe) != 0) {
        CHECK(0, "stdin pipe");
        stop_peer(peer);
        close(ready_fd);
        unlink(cfg);
        return;
    }
    pid_t wrapper = fork();
    if (wrapper < 0) {
        CHECK(0, "fork wrapper");
        stop_peer(peer);
        close(ready_fd);
        close(inpipe[0]);
        close(inpipe[1]);
        unlink(cfg);
        return;
    }
    if (wrapper == 0) {
        dup2(inpipe[0], STDIN_FILENO);
        close(inpipe[0]);
        close(inpipe[1]);
        close(ready_fd);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        setenv("MCPBRIDGE_SOCKET", "/tmp/mcpb-t47-no-such-daemon.sock", 1);
        execl("./mcpbridge", "mcpbridge", "connect", cfg, (char *)NULL);
        _exit(127);
    }
    close(inpipe[0]);
    /* initialize is forwarded in STARTING. Any other method is queued
     * and the wrapper never dials, so the peer would not accept. */
    const char body[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n";
    (void)write_all(inpipe[1], body, sizeof(body) - 1);

    struct pollfd ready_pfd = { .fd = ready_fd, .events = POLLIN };
    int ready_pr = poll(&ready_pfd, 1, 2000);
    char ready = 0;
    ssize_t got = (ready_pr > 0) ? read(ready_fd, &ready, 1) : 0;
    close(ready_fd);
    ready_fd = -1;
    CHECK(got == 1, "peer accepted the wrapper connection");
    if (got != 1) {
        kill(wrapper, SIGKILL);
        waitpid(wrapper, NULL, 0);
        stop_peer(peer);
        close(inpipe[1]);
        unlink(cfg);
        return;
    }
    /* Let the wrapper finish writing the request and block in read. */
    struct timespec pause = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000L };
    nanosleep(&pause, NULL);

    CHECK(kill(wrapper, SIGTERM) == 0, "SIGTERM delivered to wrapper");
    int st = 0;
    int exited = 0;
    for (int i = 0; i < 40; i++) {
        pid_t r = waitpid(wrapper, &st, WNOHANG);
        if (r == wrapper) {
            exited = 1;
            break;
        }
        nanosleep(&pause, NULL);
    }
    if (!exited) {
        kill(wrapper, SIGKILL);
        waitpid(wrapper, &st, 0);
    }
    stop_peer(peer);
    close(inpipe[1]);
    unlink(cfg);
    CHECK(exited, "SIGINT or SIGTERM during the stuck read leaves run_loop");
}

/* SIGTERM while the POST body is still in write_all_fd. The timeout
 * is a minute, so leaving the loop is the signal, not the budget. */
static void test_sigterm_aborts_stuck_write(void) {
    if (access("./mcpbridge", X_OK) != 0) {
        CHECK(0, "./mcpbridge is built");
        return;
    }
    pid_t peer = 0;
    int ready_fd = -1;
    int port = start_stalling_peer(0, &peer, &ready_fd);
    CHECK(port > 0, "write-stall peer started for SIGTERM");
    if (port <= 0) return;

    char cfg[] = "/tmp/mcpb-t57-XXXXXX";
    int cfd = mkstemp(cfg);
    CHECK(cfd >= 0, "config temp file");
    if (cfd < 0) {
        stop_peer(peer);
        close(ready_fd);
        return;
    }
    char text[256];
    int n = snprintf(text, sizeof(text),
        "{\n"
        "  \"schema\": 2,\n"
        "  \"name\": \"t57\",\n"
        "  \"url\": \"http://127.0.0.1:%d/mcp\",\n"
        "  \"tool_call_timeout_ms\": 60000\n"
        "}\n", port);
    CHECK(n > 0 && (size_t)n < sizeof(text), "config fits");
    if (write_all(cfd, text, (size_t)n) != 0) {
        CHECK(0, "wrote config");
    }
    close(cfd);

    int inpipe[2];
    if (pipe(inpipe) != 0) {
        CHECK(0, "stdin pipe");
        stop_peer(peer);
        close(ready_fd);
        unlink(cfg);
        return;
    }
    pid_t wrapper = fork();
    if (wrapper < 0) {
        CHECK(0, "fork wrapper");
        stop_peer(peer);
        close(ready_fd);
        close(inpipe[0]);
        close(inpipe[1]);
        unlink(cfg);
        return;
    }
    if (wrapper == 0) {
        dup2(inpipe[0], STDIN_FILENO);
        close(inpipe[0]);
        close(inpipe[1]);
        close(ready_fd);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        setenv("MCPBRIDGE_SOCKET", "/tmp/mcpb-t57-no-such-daemon.sock", 1);
        execl("./mcpbridge", "mcpbridge", "connect", cfg, (char *)NULL);
        _exit(127);
    }
    close(inpipe[0]);

    const char prefix[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"pad\":\"";
    const char suffix[] = "\"}}\n";
    size_t blen = sizeof(prefix) - 1 + (size_t)k_blocking_body + sizeof(suffix) - 1;
    char *body = malloc(blen);
    CHECK(body != NULL, "blocking body allocated");
    if (body == NULL) {
        kill(wrapper, SIGKILL);
        waitpid(wrapper, NULL, 0);
        stop_peer(peer);
        close(ready_fd);
        close(inpipe[1]);
        unlink(cfg);
        return;
    }
    memcpy(body, prefix, sizeof(prefix) - 1);
    memset(body + sizeof(prefix) - 1, 'a', (size_t)k_blocking_body);
    memcpy(body + sizeof(prefix) - 1 + (size_t)k_blocking_body,
           suffix, sizeof(suffix) - 1);
    int wrote = write_all(inpipe[1], body, blen);
    free(body);
    CHECK(wrote == 0, "wrote the blocking initialize");

    struct pollfd ready_pfd = { .fd = ready_fd, .events = POLLIN };
    int ready_pr = poll(&ready_pfd, 1, 2000);
    char ready = 0;
    ssize_t got = (ready_pr > 0) ? read(ready_fd, &ready, 1) : 0;
    close(ready_fd);
    ready_fd = -1;
    CHECK(got == 1, "peer accepted the wrapper connection");
    if (got != 1 || wrote != 0) {
        kill(wrapper, SIGKILL);
        waitpid(wrapper, NULL, 0);
        stop_peer(peer);
        close(inpipe[1]);
        unlink(cfg);
        return;
    }

    CHECK(kill(wrapper, SIGTERM) == 0, "SIGTERM delivered during the write");
    int st = 0;
    int exited = 0;
    struct timespec pause = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000L };
    for (int i = 0; i < 40; i++) {
        pid_t r = waitpid(wrapper, &st, WNOHANG);
        if (r == wrapper) {
            exited = 1;
            break;
        }
        nanosleep(&pause, NULL);
    }
    if (!exited) {
        kill(wrapper, SIGKILL);
        waitpid(wrapper, &st, 0);
    }
    stop_peer(peer);
    close(inpipe[1]);
    unlink(cfg);
    CHECK(exited, "SIGINT or SIGTERM during the stuck write leaves run_loop");
}

/* One POST, then HTTP/1.1 202 with an empty body. */
static int start_202_empty(void) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) {
            _exit(10);
        }
        int opt = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(0x7F000001);
        addr.sin_port = 0;
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            _exit(11);
        }
        if (listen(srv, 1) != 0) {
            _exit(12);
        }
        socklen_t alen = sizeof(addr);
        if (getsockname(srv, (struct sockaddr *)&addr, &alen) != 0) {
            _exit(13);
        }
        uint32_t port_be = (uint32_t)addr.sin_port;
        if (write(pipefd[1], &port_be, sizeof(port_be)) != (ssize_t)sizeof(port_be)) {
            _exit(14);
        }
        int c = accept(srv, NULL, NULL);
        if (c < 0) {
            _exit(15);
        }
        char buf[4096];
        IGNORE_RESULT(read(c, buf, sizeof(buf)));
        const char resp[] =
            "HTTP/1.1 202 Accepted\r\n"
            "Content-Length: 0\r\n"
            "Connection: close\r\n"
            "\r\n";
        IGNORE_RESULT(write(c, resp, sizeof(resp) - 1));
        close(c);
        close(srv);
        _exit(0);
    }
    close(pipefd[1]);
    uint32_t port_be = 0;
    if (read(pipefd[0], &port_be, sizeof(port_be)) != (ssize_t)sizeof(port_be)) {
        close(pipefd[0]);
        return -1;
    }
    close(pipefd[0]);
    return (int)ntohs((uint16_t)port_be);
}

static void count_msg(void *vctx, const char *line, size_t len) {
    (void)line;
    (void)len;
    int *n = vctx;
    (*n)++;
}

/* 🎯T50. A 202 with no JSON-RPC body is not a completed tool call. */
static void test_empty_202_fails_the_request(void) {
    int port = start_202_empty();
    CHECK(port > 0, "202 peer started");
    if (port <= 0) {
        return;
    }
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
    struct transport *t = transport_http_new(url);
    CHECK(t != NULL, "transport created");
    transport_http_set_call_timeout(t, 1000);
    CHECK(transport_start(t) == 0, "start");
    const char body[] =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\"}\n";
    errno = 0;
    int rc = transport_send(t, body, sizeof(body) - 1);
    int err = errno;
    CHECK(rc == -1 && err == EPROTO,
          "202 with an empty body is not a completed tool call");
    int n = 0;
    transport_pump(t, count_msg, &n);
    CHECK(n == 0, "no JSON-RPC result was delivered");
    transport_destroy(t);
}

/* When set, the fixed-response peer resets the connection after its
 * response instead of closing it. */
static int fixed_response_reset = 0;

/* Speak one fixed HTTP response, then exit. */
static int start_fixed_response(const char *resp) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) {
            _exit(10);
        }
        int opt = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(0x7F000001);
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            _exit(11);
        }
        if (listen(srv, 1) != 0) {
            _exit(12);
        }
        socklen_t alen = sizeof(addr);
        if (getsockname(srv, (struct sockaddr *)&addr, &alen) != 0) {
            _exit(13);
        }
        uint32_t port_be = (uint32_t)addr.sin_port;
        if (write(pipefd[1], &port_be, sizeof(port_be))
                != (ssize_t)sizeof(port_be)) {
            _exit(14);
        }
        int c = accept(srv, NULL, NULL);
        if (c < 0) {
            _exit(15);
        }
        /* Read the whole request first. The client writes the header
         * and the body separately; answering and closing after one
         * read could leave the body unread, and a close with unread
         * data resets the connection. Whether that happened depended
         * on timing, and so did the tests built on this peer. */
        char buf[8192];
        size_t have = 0;
        size_t want = 0;   /* header + body length, once known */
        while (have + 1 < sizeof(buf) && (want == 0 || have < want)) {
            ssize_t r = read(c, buf + have, sizeof(buf) - 1 - have);
            if (r <= 0) {
                break;
            }
            have += (size_t)r;
            buf[have] = '\0';
            const char *end = strstr(buf, "\r\n\r\n");
            if (want == 0 && end != NULL) {
                const char *cl = strstr(buf, "Content-Length:");
                long body = (cl != NULL && cl < end)
                          ? strtol(cl + 15, NULL, 10) : 0;
                want = (size_t)(end + 4 - buf) + (size_t)(body > 0 ? body : 0);
            }
        }
        IGNORE_RESULT(write(c, resp, strlen(resp)));
        if (fixed_response_reset) {
            /* Zero linger: close sends RST, not FIN. */
            struct linger lg = { .l_onoff = 1, .l_linger = 0 };
            setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        }
        close(c);
        close(srv);
        _exit(0);
    }
    close(pipefd[1]);
    uint32_t port_be = 0;
    if (read(pipefd[0], &port_be, sizeof(port_be)) != (ssize_t)sizeof(port_be)) {
        close(pipefd[0]);
        return -1;
    }
    close(pipefd[0]);
    return (int)ntohs((uint16_t)port_be);
}

struct one_msg {
    char   buf[1024];
    size_t len;
    int    count;
};

static void capture_one(void *vctx, const char *line, size_t len) {
    struct one_msg *m = vctx;
    m->count++;
    if (m->count > 1) {
        return;
    }
    size_t take = len < sizeof(m->buf) ? len : sizeof(m->buf);
    memcpy(m->buf, line, take);
    m->len = take;
}

/* 🎯T53. One data line closed by EOF, with no blank line, is still
 * one MCP message. A blank-line-terminated event is delivered once. */
static void test_sse_event_flushed_at_eof(void) {
    const char *bodies[] = {
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Content-Length: 42\r\n"
        "Connection: close\r\n"
        "\r\n"
        "data: {\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{}}\n",
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Content-Length: 43\r\n"
        "Connection: close\r\n"
        "\r\n"
        "data: {\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{}}\n\n",
    };
    /* Content-Length must match the body. Compute it instead of
     * trusting the literals above if they drift. */
    for (int i = 0; i < 2; i++) {
        const char *hdr_end = strstr(bodies[i], "\r\n\r\n");
        CHECK(hdr_end != NULL, "response has a header end");
        if (hdr_end == NULL) {
            return;
        }
        const char *body = hdr_end + 4;
        char resp[512];
        int n = snprintf(resp, sizeof(resp),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Content-Length: %zu\r\n"
            "Connection: close\r\n"
            "\r\n"
            "%s",
            strlen(body), body);
        CHECK(n > 0 && (size_t)n < sizeof(resp), "response fits");
        int port = start_fixed_response(resp);
        CHECK(port > 0, "sse peer started");
        if (port <= 0) {
            return;
        }
        char url[64];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
        struct transport *t = transport_http_new(url);
        transport_http_set_call_timeout(t, 1000);
        CHECK(transport_start(t) == 0, "start");
        const char ping[] =
            "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}\n";
        int rc = transport_send(t, ping, sizeof(ping) - 1);
        CHECK(rc == 0, "send succeeded");
        struct one_msg got = {0};
        transport_pump(t, capture_one, &got);
        CHECK(got.count == 1, "event delivered once");
        CHECK(got.len >= 10 && memcmp(got.buf, "{\"jsonrpc\"", 10) == 0,
              "delivered bytes are the data payload");
        CHECK(memchr(got.buf, '3', got.len) != NULL,
              "a data line closed by EOF is still one MCP message");
        transport_destroy(t);
        (void)bodies;
    }
}

/* An event stream cut before its final chunk gives the POST one
 * outcome. With the answer already delivered: success, and the answer.
 * Without it: failure, and none of the events it carried. The failure
 * used to leave its events queued, so the caller answered the request
 * with an error and then forwarded the real result too. */
static void test_truncated_stream_has_one_outcome(void) {
    static const char *const events[] = {
        "data: {\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"x\":\"REAL\"}}\n\n",
        "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"}\n\n"
        "data: {\"jsonrpc\":\"2.0\",\"id\":4,\"result\":{}}\n\n",
    };
    for (int i = 0; i < 2; i++) {
        char resp[512];
        int n = snprintf(resp, sizeof(resp),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: close\r\n"
            "\r\n"
            "%zx\r\n%s\r\n",   /* one chunk, no terminating 0-chunk */
            strlen(events[i]), events[i]);
        CHECK(n > 0 && (size_t)n < sizeof(resp), "response fits");
        int port = start_fixed_response(resp);
        CHECK(port > 0, "truncating peer started");
        if (port <= 0) {
            return;
        }
        char url[64];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
        struct transport *t = transport_http_new(url);
        transport_http_set_call_timeout(t, 1000);
        CHECK(transport_start(t) == 0, "start");
        const char call[] =
            "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\"}\n";
        errno = 0;
        int rc = transport_send(t, call, sizeof(call) - 1);
        int saved = errno;
        struct one_msg got = {0};
        transport_pump(t, capture_one, &got);
        if (i == 0) {
            CHECK(rc == 0, "the answer arrived: the send succeeds");
            CHECK(got.count == 1, "and the answer is delivered once");
            int real = 0;
            if (got.len < sizeof(got.buf)) {
                got.buf[got.len] = '\0';
                real = strstr(got.buf, "REAL") != NULL;
            }
            CHECK(real, "it is the real result");
        } else {
            CHECK(rc != 0 && saved == ECONNABORTED,
                  "no answer for this id: the send fails");
            CHECK(got.count == 0,
                  "and nothing the failed stream carried is delivered");
        }
        transport_destroy(t);
    }
}

/* One POST against a peer that speaks `resp` and then closes (or
 * resets, when `reset`). Returns the send's result; *err is its errno
 * and *got what the pump then delivered. */
static int post_to_fixed_response(const char *resp, int reset,
                                  int *err, struct one_msg *got) {
    fixed_response_reset = reset;
    int port = start_fixed_response(resp);
    fixed_response_reset = 0;
    CHECK(port > 0, "fixed-response peer started");
    if (port <= 0) {
        *err = 0;
        return -2;
    }
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
    struct transport *t = transport_http_new(url);
    transport_http_set_call_timeout(t, 2000);
    CHECK(transport_start(t) == 0, "start");
    const char call[] =
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\"}\n";
    errno = 0;
    int rc = transport_send(t, call, sizeof(call) - 1);
    *err = errno;
    transport_pump(t, capture_one, got);
    transport_destroy(t);
    return rc;
}

#define SSE_CHUNKED_HEAD \
    "HTTP/1.1 200 OK\r\n" \
    "Content-Type: text/event-stream\r\n" \
    "Transfer-Encoding: chunked\r\n" \
    "Connection: close\r\n" \
    "\r\n"

/* A connection reset while the response is being read is a failed
 * request, reported with the errno the caller answers and survives
 * (ECONNABORTED). ECONNRESET used to pass through: main.c did not know
 * it, and the wrapper exited with the request unanswered. Whether the
 * reset is seen on the header read, the body read, or after an event,
 * the outcome is the same, so this does not depend on timing. */
static void test_reset_is_a_failed_request(void) {
    const char progress[] =
        "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"}\n\n";
    char after_event[256];
    snprintf(after_event, sizeof(after_event),
             SSE_CHUNKED_HEAD "%zx\r\n%s\r\n", strlen(progress), progress);
    const char *const responses[] = {
        /* Reset straight after the headers. */
        SSE_CHUNKED_HEAD,
        /* Reset after one event that is not the answer. */
        after_event,
        /* Reset part-way through a Content-Length body. */
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 500\r\n"
        "Connection: close\r\n"
        "\r\n"
        "{\"jsonrpc\":\"2.0\",",
        /* Reset before any response at all. */
        "",
    };
    for (size_t i = 0; i < sizeof(responses) / sizeof(responses[0]); i++) {
        int err = 0;
        struct one_msg got = {0};
        int rc = post_to_fixed_response(responses[i], 1, &err, &got);
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "reset case %zu: the send fails with ECONNABORTED (got %s)",
                 i, strerror(err));
        CHECK(rc == -1 && err == ECONNABORTED, msg);
        CHECK(got.count == 0, "and nothing is delivered");
    }
}

/* Every failure of a started transport's send reports one of the six
 * errnos transport_http.h lists. Response headers past the cap used to
 * surface as EMSGSIZE, which the caller treated as fatal. */
static void test_oversized_headers_are_a_failed_request(void) {
    static char resp[6000];
    int n = snprintf(resp, sizeof(resp), "HTTP/1.1 200 OK\r\nX-Pad: ");
    memset(resp + n, 'a', 5000);
    snprintf(resp + n + 5000, sizeof(resp) - (size_t)n - 5000,
             "\r\nContent-Length: 0\r\n\r\n");
    int err = 0;
    struct one_msg got = {0};
    int rc = post_to_fixed_response(resp, 0, &err, &got);
    CHECK(rc == -1 && err == EPROTO,
          "response headers past the cap fail the request with EPROTO");
    CHECK(got.count == 0, "and nothing is delivered");
}

/* A stream that fails after its answer arrived is reported as success
 * so the answer is delivered. Its last event, cut before the blank
 * line that ends it, is not a message: it must not be flushed the way
 * a cleanly ended stream's last event is. It used to be, and the agent
 * got a second message from a stream that had failed. */
static void test_failed_stream_drops_its_unfinished_event(void) {
    const char events[] =
        "data: {\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"x\":\"REAL\"}}\n\n"
        "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/cut\"}\n";
    char resp[512];
    int n = snprintf(resp, sizeof(resp),
                     SSE_CHUNKED_HEAD "%zx\r\n%s\r\n",  /* no 0-chunk */
                     strlen(events), events);
    CHECK(n > 0 && (size_t)n < sizeof(resp), "response fits");
    /* The peer closes cleanly (a reset may discard bytes it has not
     * yet sent, which would make this depend on timing). */
    int err = 0;
    struct one_msg got = {0};
    int rc = post_to_fixed_response(resp, 0, &err, &got);
    CHECK(rc == 0, "the answer arrived: the send succeeds");
    CHECK(got.count == 1,
          "only the answer is delivered, not the unfinished event");
    int real = 0;
    if (got.len < sizeof(got.buf)) {
        got.buf[got.len] = '\0';
        real = strstr(got.buf, "REAL") != NULL;
    }
    CHECK(real, "and it is the real result");
}

/* True when hdr[0, hdr_end) has an MCP-Session-Id whose value is
 * exactly `want`, ending at the header's CRLF. */
static int session_header_is(const char *hdr, size_t hdr_end, const char *want) {
    const char key[] = "MCP-Session-Id:";
    size_t key_len = sizeof(key) - 1;
    size_t want_len = strlen(want);
    for (size_t i = 0; i + key_len <= hdr_end; i++) {
        if (memcmp(hdr + i, key, key_len) != 0) {
            continue;
        }
        size_t v = i + key_len;
        while (v < hdr_end && (hdr[v] == ' ' || hdr[v] == '\t')) {
            v++;
        }
        if (v + want_len > hdr_end) {
            return 0;
        }
        if (memcmp(hdr + v, want, want_len) != 0) {
            return 0;
        }
        size_t end = v + want_len;
        return end == hdr_end || hdr[end] == '\r' || hdr[end] == '\n';
    }
    return 0;
}

static int read_req_headers(int fd, char *buf, size_t cap, size_t *hdr_end) {
    size_t have = 0;
    while (have + 1 < cap) {
        ssize_t r = read(fd, buf + have, cap - 1 - have);
        if (r <= 0) {
            return -1;
        }
        have += (size_t)r;
        buf[have] = '\0';
        char *p = strstr(buf, "\r\n\r\n");
        if (p != NULL) {
            *hdr_end = (size_t)(p - buf);
            return 0;
        }
    }
    return -1;
}

/* Two requests. The first response carries `sid`. The second request
 * is checked against that exact id; the match byte is written to
 * report_fd (1 or 0) before the response. */
static int start_session_peer(const char *sid, int *match_fd, pid_t *child) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) {
            _exit(10);
        }
        int opt = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(0x7F000001);
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            _exit(11);
        }
        if (listen(srv, 2) != 0) {
            _exit(12);
        }
        socklen_t alen = sizeof(addr);
        if (getsockname(srv, (struct sockaddr *)&addr, &alen) != 0) {
            _exit(13);
        }
        uint32_t port_be = (uint32_t)addr.sin_port;
        if (write(pipefd[1], &port_be, sizeof(port_be))
                != (ssize_t)sizeof(port_be)) {
            _exit(14);
        }
        for (int req = 0; req < 2; req++) {
            int c = accept(srv, NULL, NULL);
            if (c < 0) {
                _exit(15);
            }
            char buf[8192];
            size_t hdr_end = 0;
            if (read_req_headers(c, buf, sizeof(buf), &hdr_end) != 0) {
                _exit(16);
            }
            if (req == 0) {
                const char *json =
                    "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
                char resp[1024];
                int n = snprintf(resp, sizeof(resp),
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "MCP-Session-Id: %s\r\n"
                    "Content-Length: %zu\r\n"
                    "Connection: close\r\n"
                    "\r\n"
                    "%s",
                    sid, strlen(json), json);
                if (n <= 0 || (size_t)n >= sizeof(resp)) {
                    _exit(17);
                }
                if (write(c, resp, (size_t)n) != n) {
                    _exit(18);
                }
            } else {
                char match = session_header_is(buf, hdr_end, sid) ? 1 : 0;
                if (write(pipefd[1], &match, 1) != 1) {
                    _exit(19);
                }
                if (match) {
                    const char *json =
                        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"ok\":true}}";
                    char resp[512];
                    int n = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n"
                        "%s",
                        strlen(json), json);
                    IGNORE_RESULT(write(c, resp, (size_t)n));
                } else {
                    const char err[] =
                        "HTTP/1.1 400 Bad Request\r\n"
                        "Content-Length: 0\r\n"
                        "Connection: close\r\n"
                        "\r\n";
                    IGNORE_RESULT(write(c, err, sizeof(err) - 1));
                }
            }
            close(c);
        }
        close(srv);
        close(pipefd[1]);
        _exit(0);
    }
    close(pipefd[1]);
    *child = pid;
    *match_fd = pipefd[0];
    uint32_t port_be = 0;
    if (read(pipefd[0], &port_be, sizeof(port_be)) != (ssize_t)sizeof(port_be)) {
        close(pipefd[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return -1;
    }
    return (int)ntohs((uint16_t)port_be);
}

static void check_session_roundtrip(const char *sid, const char *label) {
    int match_fd = -1;
    pid_t child = -1;
    int port = start_session_peer(sid, &match_fd, &child);
    CHECK(port > 0, label);
    if (port <= 0) {
        return;
    }
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
    struct transport *t = transport_http_new(url);
    transport_http_set_call_timeout(t, 1000);
    CHECK(transport_start(t) == 0, "start");
    const char init[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}\n";
    int rc = transport_send(t, init, sizeof(init) - 1);
    CHECK(rc == 0, "initialize send");
    struct one_msg got = {0};
    transport_pump(t, capture_one, &got);
    const char call[] =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\"}\n";
    errno = 0;
    rc = transport_send(t, call, sizeof(call) - 1);
    int err = errno;
    CHECK(rc == 0 && err != ESTALE, label);
    got = (struct one_msg){0};
    transport_pump(t, capture_one, &got);
    CHECK(got.count == 1 && memchr(got.buf, '2', got.len) != NULL,
          "tools/call result is the server's reply");
    char match = 0;
    ssize_t nr = read(match_fd, &match, 1);
    CHECK(nr == 1 && match == 1, "next POST sends the session id whole");
    transport_destroy(t);
    close(match_fd);
    int st = 0;
    waitpid(child, &st, 0);
}

/* 🎯T55. A 200-byte MCP-Session-Id is sent whole on the next POST.
 * A 36-byte id is unchanged. A prefix is not treated as the id:
 * the peer 400s it, which would otherwise become ESTALE. */
static void test_long_session_id_is_not_truncated(void) {
    char long_id[201];
    memset(long_id, 'a', 200);
    long_id[200] = '\0';
    check_session_roundtrip(long_id, "200-byte session id is sent whole");

    char short_id[37];
    memset(short_id, 'b', 36);
    short_id[36] = '\0';
    check_session_roundtrip(short_id, "36-byte session id is unchanged");
}

/* The session id is the only credential the upstream issues. Debug
 * logging goes to stderr, which agents and launchd redirect to files,
 * so the id must not be written there. The run is at debug level with
 * stderr in a temp file; the capture line proves the log was read. */
static void test_session_id_is_not_logged(void) {
    const char sid[] = "FAKE-SESSION-0123456789-not-a-real-credential";
    char path[] = "/tmp/mcpb-sidlog-XXXXXX";
    int log_fd = mkstemp(path);
    CHECK(log_fd >= 0, "log temp file");
    if (log_fd < 0) return;

    fflush(stderr);
    int saved_err = dup(STDERR_FILENO);
    dup2(log_fd, STDERR_FILENO);
    log_set_level(LOG_DEBUG);
    check_session_roundtrip(sid, "session id round trip at debug level");
    fflush(stderr);
    log_set_level(LOG_INFO);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);

    enum { k_log_cap = 64 * 1024 };
    char *text = calloc(1, k_log_cap);
    ssize_t got = (text != NULL) ? pread(log_fd, text, k_log_cap - 1, 0) : -1;
    close(log_fd);
    unlink(path);
    CHECK(got > 0, "debug log was captured");
    if (got > 0) {
        text[got] = '\0';
        CHECK(strstr(text, "session id captured") != NULL,
              "the capture is logged at debug level");
        CHECK(strstr(text, sid) == NULL,
              "the session id itself is not in the log");
    }
    free(text);
}

/* The MCP transport spec limits a session id to visible ASCII
 * (0x21 to 0x7E). The id is copied into every later request header,
 * so a bare LF inside it would let the upstream add request header
 * lines. Such a response fails with EPROTO and nothing is stored:
 * the next POST carries no session id, and its 400 is not ESTALE. */
static void test_session_id_outside_visible_ascii_is_rejected(void) {
    const char sid[] = "fake-sid\nX-Injected: 1";
    int match_fd = -1;
    pid_t child = -1;
    int port = start_session_peer(sid, &match_fd, &child);
    CHECK(port > 0, "session peer started with a bare LF in the id");
    if (port <= 0) return;

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
    struct transport *t = transport_http_new(url);
    transport_http_set_call_timeout(t, 1000);
    CHECK(transport_start(t) == 0, "start");
    const char init[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}\n";
    errno = 0;
    int rc = transport_send(t, init, sizeof(init) - 1);
    int err = errno;
    CHECK(rc == -1 && err == EPROTO,
          "a response whose session id has a bare LF fails with EPROTO");
    struct one_msg got = {0};
    transport_pump(t, capture_one, &got);
    CHECK(got.count == 0, "the failed response delivers no message");

    const char call[] =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\"}\n";
    errno = 0;
    rc = transport_send(t, call, sizeof(call) - 1);
    err = errno;
    char match = 1;
    ssize_t nr = read(match_fd, &match, 1);
    CHECK(nr == 1 && match == 0,
          "the next POST does not carry the injected session id");
    CHECK(rc == -1 && err != ESTALE,
          "no session id was stored, so the 400 is not a stale session");
    transport_destroy(t);
    close(match_fd);
    int st = 0;
    waitpid(child, &st, 0);
}

/* ==========================================================
 * Extra request headers (config "headers" / "headers_from_file").
 * ========================================================== */

/* Serves `nreq` POSTs on a fresh loopback port. For each, writes one
 * byte to the returned fd: 1 if the request carried "X-Test: <expect[i]>"
 * and "X-Static: literal", else 0. Answers 200 with a JSON result. */
static int start_header_peer(const char *const *expect, int nreq,
                             int *match_fd, pid_t *child) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]); return -1; }
    if (pid == 0) {
        close(pipefd[0]);
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        int opt = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(0x7F000001);
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) _exit(11);
        if (listen(srv, 2) != 0) _exit(12);
        socklen_t alen = sizeof(addr);
        if (getsockname(srv, (struct sockaddr *)&addr, &alen) != 0) _exit(13);
        uint32_t port_be = (uint32_t)addr.sin_port;
        if (write(pipefd[1], &port_be, sizeof(port_be)) != (ssize_t)sizeof(port_be)) _exit(14);
        for (int req = 0; req < nreq; req++) {
            int c = accept(srv, NULL, NULL);
            if (c < 0) _exit(15);
            char buf[8192];
            size_t hdr_end = 0;
            if (read_req_headers(c, buf, sizeof(buf), &hdr_end) != 0) _exit(16);
            char match = (has_header(buf, hdr_end, "X-Test", expect[req])
                       && has_header(buf, hdr_end, "X-Static", "literal")
                       && !has_header(buf, hdr_end, "X-Injected", "1")) ? 1 : 0;
            if (write(pipefd[1], &match, 1) != 1) _exit(19);
            const char *json = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
            char resp[512];
            int n = snprintf(resp, sizeof(resp),
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                strlen(json), json);
            IGNORE_RESULT(write(c, resp, (size_t)n));
            close(c);
        }
        _exit(0);
    }
    close(pipefd[1]);
    *child = pid;
    *match_fd = pipefd[0];
    uint32_t port_be = 0;
    if (read(pipefd[0], &port_be, sizeof(port_be)) != (ssize_t)sizeof(port_be)) {
        close(pipefd[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return -1;
    }
    return (int)ntohs((uint16_t)port_be);
}

/* Write `n` bytes to `path` with mode 0600, the only mode the
 * transport accepts for a credential file. */
static void write_cred(const char *path, const char *text, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    (void)fchmod(fd, 0600);
    IGNORE_RESULT(write(fd, text, n));
    close(fd);
}

static int send_init(struct transport *t) {
    const char init[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}\n";
    return transport_send(t, init, sizeof(init) - 1);
}

#define HEADER_FILE_LIMIT 4096

/* The credential file is read before every request, so a missing or
 * bad file fails that request visibly (EPROTO plus a reason naming the
 * header and file, never the value) and the next request recovers once
 * the file is fixed; a rotated value is picked up without a restart;
 * a value at the 4096-byte limit is sent whole; and the value is never
 * logged. */
static void test_headers_from_file(void) {
    const char secret1[] = "FAKE-LOCAL-AUTH-0123456789-not-real";
    const char secret2[] = "FAKE-ROTATED-9876543210-not-real";
    static char biggest[HEADER_FILE_LIMIT + 1];
    memset(biggest, 'A', HEADER_FILE_LIMIT);
    const char *expect[] = { secret1, secret2, biggest };
    int match_fd = -1;
    pid_t child = -1;
    int port = start_header_peer(expect, 3, &match_fd, &child);
    CHECK(port > 0, "header peer started");
    if (port <= 0) return;

    char path[] = "/tmp/mcpb-hdrfile-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0, "credential temp file");
    if (fd < 0) return;
    close(fd);
    unlink(path);                       /* start with the file missing */

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
    struct transport *t = transport_http_new(url);
    transport_http_set_call_timeout(t, 1000);
    struct transport_http_header hh[] = {
        { "X-Test",   NULL,      path },
        { "X-Static", "literal", NULL },
    };
    transport_http_set_headers(t, hh, 2);
    CHECK(transport_start(t) == 0, "start");

    char logpath[] = "/tmp/mcpb-hdrlog-XXXXXX";
    int log_fd = mkstemp(logpath);
    fflush(stderr);
    int saved_err = dup(STDERR_FILENO);
    dup2(log_fd, STDERR_FILENO);
    log_set_level(LOG_DEBUG);

    /* Each reason is copied out the moment it is produced: the next
     * send() overwrites it. */
    char reasons[3][512] = {{0}};

    errno = 0;
    int rc = send_init(t);
    int err = errno;
    CHECK(rc == -1 && err == EPROTO, "a missing credential file fails the request");
    const char *why = transport_http_last_error(t);
    snprintf(reasons[0], sizeof(reasons[0]), "%s", why != NULL ? why : "");
    CHECK(strstr(reasons[0], path) != NULL && strstr(reasons[0], "X-Test") != NULL,
          "the failure names the file and the header");

    char body[128];
    snprintf(body, sizeof(body), "  %s \n\n", secret1);   /* trimmed on read */
    write_cred(path, body, strlen(body));
    rc = send_init(t);
    CHECK(rc == 0, "the request succeeds once the file exists");
    char m = 0;
    CHECK(read(match_fd, &m, 1) == 1 && m == 1,
          "the file's trimmed contents and the literal header were sent");
    struct one_msg got = {0};
    transport_pump(t, capture_one, &got);

    write_cred(path, secret2, strlen(secret2));
    rc = send_init(t);
    CHECK(rc == 0, "rotated credential: request succeeds");
    m = 0;
    CHECK(read(match_fd, &m, 1) == 1 && m == 1, "the rotated value is sent");

    write_cred(path, biggest, HEADER_FILE_LIMIT);
    rc = send_init(t);
    CHECK(rc == 0, "a credential of exactly 4096 bytes is accepted");
    m = 0;
    CHECK(read(match_fd, &m, 1) == 1 && m == 1, "the 4096-byte value is sent whole");

    write_cred(path, "bad\nX-Injected: 1", 17);
    errno = 0;
    rc = send_init(t);
    CHECK(rc == -1 && errno == EPROTO, "a value with a newline is refused");
    why = transport_http_last_error(t);
    snprintf(reasons[1], sizeof(reasons[1]), "%s", why != NULL ? why : "");
    CHECK(strstr(reasons[1], "printable ASCII") != NULL, "the newline reason names the rule");

    write_cred(path, "   \n", 4);
    errno = 0;
    rc = send_init(t);
    CHECK(rc == -1 && errno == EPROTO, "an empty credential file is refused");
    why = transport_http_last_error(t);
    snprintf(reasons[2], sizeof(reasons[2]), "%s", why != NULL ? why : "");
    CHECK(strstr(reasons[2], "is empty") != NULL, "the empty-file reason says so");

    fflush(stderr);
    log_set_level(LOG_INFO);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);
    char *text = calloc(1, 64 * 1024);
    ssize_t n = text != NULL ? pread(log_fd, text, 64 * 1024 - 1, 0) : -1;
    close(log_fd);
    unlink(logpath);
    CHECK(n > 0, "log was captured");
    if (n > 0) {
        CHECK(strstr(text, path) != NULL, "the failure was logged");
        CHECK(strstr(text, secret1) == NULL && strstr(text, secret2) == NULL,
              "no credential value is in the log");
    }
    for (int i = 0; i < 3; i++) {
        CHECK(strstr(reasons[i], secret1) == NULL && strstr(reasons[i], secret2) == NULL,
              "no reason carries a credential value");
    }
    free(text);

    unlink(path);
    transport_destroy(t);
    close(match_fd);
    int st = 0;
    waitpid(child, &st, 0);
}

static long long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* One refused-credential-file case: the request fails with EPROTO
 * before any connect (the port is closed, so a connect would be a
 * different error), quickly, and the reason contains `want`. */
static void refuse_case(const char *label, const char *path, const char *want) {
    struct transport *t = transport_http_new("http://127.0.0.1:1/mcp");
    transport_http_set_call_timeout(t, 1000);
    struct transport_http_header hh[] = { { "X-Test", NULL, path } };
    transport_http_set_headers(t, hh, 1);
    transport_start(t);
    long long t0 = mono_ms();
    errno = 0;
    int rc = send_init(t);
    int err = errno;
    long long took = mono_ms() - t0;
    const char *why = transport_http_last_error(t);
    char msg[160];
    snprintf(msg, sizeof(msg), "%s: refused with EPROTO", label);
    CHECK(rc == -1 && err == EPROTO, msg);
    snprintf(msg, sizeof(msg), "%s: refused promptly, not after the tool timeout", label);
    CHECK(took < 500, msg);
    snprintf(msg, sizeof(msg), "%s: reason mentions \"%s\"", label, want);
    CHECK(why != NULL && strstr(why, want) != NULL, msg);
    transport_destroy(t);
}

/* Shape of the credential file: the transport refuses anything but a
 * regular file with no group or other permission bits, owned by the
 * caller, within the size limit and printable ASCII. */
static void test_headers_from_file_refusals(void) {
    /* mkdtemp is hidden under strict POSIX feature macros on macOS. */
    char dir[64];
    snprintf(dir, sizeof(dir), "/tmp/mcpb-hdrdir-%ld", (long)getpid());
    if (mkdir(dir, 0700) != 0) {
        CHECK(0, "mkdir test directory");
        return;
    }
    char p[256];

    /* FIFO with no writer: open(2) without O_NONBLOCK would hold the
     * request until a writer arrived. */
    snprintf(p, sizeof(p), "%s/fifo", dir);
    CHECK(mkfifo(p, 0600) == 0, "mkfifo");
    refuse_case("FIFO", p, "not a regular file");

    /* A directory. */
    snprintf(p, sizeof(p), "%s/sub", dir);
    CHECK(mkdir(p, 0700) == 0, "mkdir");
    refuse_case("directory", p, "not a regular file");

    /* Group- or other-accessible. The reason names the mode. */
    snprintf(p, sizeof(p), "%s/loose", dir);
    write_cred(p, "FAKE-not-real", 13);
    chmod(p, 0644);
    refuse_case("mode 0644", p, "mode 0644");
    chmod(p, 0660);
    refuse_case("mode 0660", p, "mode 0660");
    chmod(p, 0604);
    refuse_case("mode 0604", p, "mode 0604");
    chmod(p, 0640);
    refuse_case("mode 0640", p, "mode 0640");

    /* One byte over the limit. */
    static char big[HEADER_FILE_LIMIT + 1];
    memset(big, 'A', sizeof(big));
    snprintf(p, sizeof(p), "%s/big", dir);
    write_cred(p, big, HEADER_FILE_LIMIT + 1);
    refuse_case("4097 bytes", p, "larger than 4096");

    /* A NUL inside the value. */
    snprintf(p, sizeof(p), "%s/nul", dir);
    write_cred(p, "abc\0def", 7);
    refuse_case("embedded NUL", p, "printable ASCII");

    /* A symlink to a loose file is judged by its target. */
    char link[256];
    snprintf(link, sizeof(link), "%s/link", dir);
    snprintf(p, sizeof(p), "%s/loose", dir);
    CHECK(symlink(p, link) == 0, "symlink");
    refuse_case("symlink to a loose file", link, "mode 0640");

    snprintf(p, sizeof(p), "%s/fifo", dir); unlink(p);
    snprintf(p, sizeof(p), "%s/sub", dir);  rmdir(p);
    snprintf(p, sizeof(p), "%s/loose", dir); unlink(p);
    snprintf(p, sizeof(p), "%s/big", dir);   unlink(p);
    snprintf(p, sizeof(p), "%s/nul", dir);   unlink(p);
    unlink(link);
    rmdir(dir);
}

/* A 401 or 403 is a refusal, not a lost session: it must not trigger
 * the stale-session reinit (ESTALE), and the status reaches the agent
 * through transport_http_last_error with a phrase of the transport's
 * own, not the upstream's. */
static void test_auth_refusal_is_not_stale(void) {
    int port = -1;
    for (int variant = 0; variant < 2; variant++) {
        static const int status[] = { 401, 403 };
        /* What the upstream writes after the code, and what the
         * transport must say instead: its own phrase for the code. */
        static const char *const reason[] = { "nope", "go away" };
        static const char *const phrase[] = { "Unauthorized", "Forbidden" };
        int pipefd[2];
        if (pipe(pipefd) != 0) { CHECK(0, "pipe"); return; }
        pid_t pid = fork();
        if (pid == 0) {
            close(pipefd[0]);
            int srv = socket(AF_INET, SOCK_STREAM, 0);
            int opt = 1;
            setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
            struct sockaddr_in addr = {0};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(0x7F000001);
            if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) _exit(11);
            if (listen(srv, 2) != 0) _exit(12);
            socklen_t alen = sizeof(addr);
            getsockname(srv, (struct sockaddr *)&addr, &alen);
            uint32_t port_be = (uint32_t)addr.sin_port;
            IGNORE_RESULT(write(pipefd[1], &port_be, sizeof(port_be)));
            /* First request: initialize, succeeds with a session id.
             * Second: the refusal. */
            for (int req = 0; req < 2; req++) {
                int c = accept(srv, NULL, NULL);
                if (c < 0) _exit(15);
                char buf[8192];
                size_t hdr_end = 0;
                if (read_req_headers(c, buf, sizeof(buf), &hdr_end) != 0) _exit(16);
                char resp[512];
                int rn;
                if (req == 0) {
                    const char *json = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";
                    rn = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                        "MCP-Session-Id: sess-auth\r\n"
                        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                        strlen(json), json);
                } else {
                    rn = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 %d %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                        status[variant], reason[variant]);
                }
                IGNORE_RESULT(write(c, resp, (size_t)rn));
                close(c);
            }
            _exit(0);
        }
        close(pipefd[1]);
        uint32_t port_be = 0;
        if (read(pipefd[0], &port_be, sizeof(port_be)) != (ssize_t)sizeof(port_be)) {
            CHECK(0, "auth peer port");
            close(pipefd[0]);
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            return;
        }
        close(pipefd[0]);
        port = (int)ntohs((uint16_t)port_be);
        char url[64];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
        struct transport *t = transport_http_new(url);
        transport_http_set_call_timeout(t, 2000);
        transport_start(t);
        CHECK(send_init(t) == 0, "auth: initialize succeeds and captures a session");
        struct one_msg got = {0};
        transport_pump(t, capture_one, &got);
        errno = 0;
        int rc = send_init(t);
        int err = errno;
        char want[32];
        snprintf(want, sizeof(want), "HTTP %d %s", status[variant], phrase[variant]);
        const char *why = transport_http_last_error(t);
        CHECK(rc == -1 && err == EPROTO,
              "a 401/403 with a live session is EPROTO, not ESTALE (no reinit)");
        CHECK(why != NULL && strstr(why, want) != NULL,
              "the status is surfaced with a locally derived phrase");
        CHECK(why != NULL && strstr(why, reason[variant]) == NULL,
              "the upstream's own reason phrase is not repeated");
        transport_destroy(t);
        int st = 0;
        waitpid(pid, &st, 0);
    }
}

/* ---------- Upstream text never reaches errors or logs ---------- */

/* A peer that answers every request by handing the X-Test header value
 * it was sent straight back, in the place `shape` names. A careless or
 * hostile upstream does exactly this ("401 bad token <token>"). */
enum echo_shape {
    ECHO_REASON_401,      /* HTTP/1.1 401 bad token <value> */
    ECHO_REASON_500,      /* HTTP/1.1 500 <value> */
    ECHO_REASON_400,      /* HTTP/1.1 400 <value> (no session: not stale) */
    ECHO_CHUNK_SIZE,      /* 200 chunked, <value> where the size goes */
    ECHO_STATUS_LINE,     /* <value> where the status code goes */
    ECHO_SHAPES,
};

static int start_echo_peer(enum echo_shape shape, pid_t *child) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        int opt = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(0x7F000001);
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) _exit(11);
        if (listen(srv, 1) != 0) _exit(12);
        socklen_t alen = sizeof(addr);
        getsockname(srv, (struct sockaddr *)&addr, &alen);
        uint32_t port_be = (uint32_t)addr.sin_port;
        IGNORE_RESULT(write(pipefd[1], &port_be, sizeof(port_be)));
        int c = accept(srv, NULL, NULL);
        if (c < 0) _exit(15);
        char buf[8192];
        size_t hdr_end = 0;
        if (read_req_headers(c, buf, sizeof(buf), &hdr_end) != 0) _exit(16);
        char value[256] = "";
        const char *h = strstr(buf, "X-Test: ");
        if (h != NULL) {
            h += strlen("X-Test: ");
            size_t n = strcspn(h, "\r\n");
            if (n >= sizeof(value)) n = sizeof(value) - 1;
            memcpy(value, h, n);
            value[n] = '\0';
        }
        char resp[1024];
        int rn = 0;
        switch (shape) {
        case ECHO_REASON_401:
            rn = snprintf(resp, sizeof(resp),
                "HTTP/1.1 401 bad token %s\r\nWWW-Authenticate: Bearer realm=\"%s\"\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                value, value, strlen(value), value);
            break;
        case ECHO_REASON_500:
            rn = snprintf(resp, sizeof(resp),
                "HTTP/1.1 500 %s\r\nX-Debug: %s\r\nContent-Length: 0\r\n"
                "Connection: close\r\n\r\n", value, value);
            break;
        case ECHO_REASON_400:
            rn = snprintf(resp, sizeof(resp),
                "HTTP/1.1 400 %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                value);
            break;
        case ECHO_CHUNK_SIZE:
            rn = snprintf(resp, sizeof(resp),
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n%s\r\n",
                value);
            break;
        case ECHO_STATUS_LINE:
            rn = snprintf(resp, sizeof(resp),
                "HTTP/1.1 %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                value);
            break;
        case ECHO_SHAPES:
            break;
        }
        IGNORE_RESULT(write(c, resp, (size_t)rn));
        close(c);
        _exit(0);
    }
    close(pipefd[1]);
    uint32_t port_be = 0;
    if (read(pipefd[0], &port_be, sizeof(port_be)) != (ssize_t)sizeof(port_be)) {
        close(pipefd[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return -1;
    }
    close(pipefd[0]);
    *child = pid;
    return (int)ntohs((uint16_t)port_be);
}

/* Whatever the upstream writes in a failed response, the credential it
 * was sent must not come back out of the transport: not in the reason
 * handed to the agent, and not in the log, at any level. The request
 * still fails, with a reason of the transport's own. */
static void test_upstream_echo_of_credential_is_not_surfaced(void) {
    /* Starts with a letter that is not a hex digit, so it cannot pass
     * for a chunk size. */
    const char secret[] = "zq-FAKE-ECHO-SECRET-0123456789-not-real";
    char dir[64];
    snprintf(dir, sizeof(dir), "/tmp/mcpb-echo-%ld", (long)getpid());
    if (mkdir(dir, 0700) != 0) { CHECK(0, "mkdir echo dir"); return; }
    char cred[128];
    snprintf(cred, sizeof(cred), "%s/cred", dir);
    write_cred(cred, secret, strlen(secret));

    char log_path[] = "/tmp/mcpb-echolog-XXXXXX";
    int log_fd = mkstemp(log_path);
    CHECK(log_fd >= 0, "log temp file");
    if (log_fd < 0) return;

    char reasons[ECHO_SHAPES][512];
    int  rcs[ECHO_SHAPES];
    fflush(stderr);
    int saved_err = dup(STDERR_FILENO);
    dup2(log_fd, STDERR_FILENO);
    log_set_level(LOG_DEBUG);
    for (int shape = 0; shape < ECHO_SHAPES; shape++) {
        reasons[shape][0] = '\0';
        rcs[shape] = 0;
        pid_t peer = -1;
        int port = start_echo_peer((enum echo_shape)shape, &peer);
        if (port < 0) { rcs[shape] = -99; continue; }
        char url[64];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", port);
        struct transport *t = transport_http_new(url);
        transport_http_set_call_timeout(t, 2000);
        struct transport_http_header hdr = { .name = "X-Test", .value = NULL, .file = cred };
        transport_http_set_headers(t, &hdr, 1);
        transport_start(t);
        rcs[shape] = send_init(t);
        const char *why = transport_http_last_error(t);
        snprintf(reasons[shape], sizeof(reasons[shape]), "%s", why != NULL ? why : "");
        transport_destroy(t);
        waitpid(peer, NULL, 0);
    }
    fflush(stderr);
    log_set_level(LOG_INFO);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);

    for (int shape = 0; shape < ECHO_SHAPES; shape++) {
        CHECK(rcs[shape] == -1, "an echoing failure response fails the request");
        CHECK(strstr(reasons[shape], secret) == NULL,
              "the reason for the agent does not carry the echoed credential");
        CHECK(strstr(reasons[shape], "FAKE-ECHO") == NULL,
              "nor any part of it");
    }
    CHECK(strstr(reasons[ECHO_REASON_401], "HTTP 401 Unauthorized") != NULL,
          "a 401 is reported with the transport's own phrase");
    CHECK(strstr(reasons[ECHO_REASON_500], "HTTP 500 Internal Server Error") != NULL,
          "a 500 is reported with the transport's own phrase");
    CHECK(strstr(reasons[ECHO_REASON_400], "HTTP 400 Bad Request") != NULL,
          "a 400 is reported with the transport's own phrase");

    enum { k_log_cap = 64 * 1024 };
    char *text = calloc(1, k_log_cap);
    ssize_t got = (text != NULL) ? pread(log_fd, text, k_log_cap - 1, 0) : -1;
    close(log_fd);
    unlink(log_path);
    CHECK(got > 0, "the debug log was captured");
    if (got > 0) {
        text[got] = '\0';
        CHECK(strstr(text, "non-2xx status 401") != NULL,
              "the failures were logged");
        CHECK(strstr(text, "malformed chunk size") != NULL,
              "the malformed chunk size was logged");
        CHECK(strstr(text, "FAKE-ECHO") == NULL,
              "the log does not carry the echoed credential");
    }
    free(text);
    unlink(cred);
    rmdir(dir);
}

/* ---------- Bracketed IPv6 loopback, end to end ---------- */

/* `http://[::1]:PORT/mcp` passes both config validators, so the
 * transport has to be able to use it: connect over IPv6 and send a
 * bracketed Host header. Skipped (with a note) on a machine with no
 * IPv6 loopback. */
static void test_ipv6_loopback_round_trip(void) {
    int pipefd[2];
    if (pipe(pipefd) != 0) { CHECK(0, "pipe"); return; }
    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        uint32_t port_be = 0;
        int srv = socket(AF_INET6, SOCK_STREAM, 0);
        struct sockaddr_in6 addr = {0};
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_loopback;
        if (srv < 0 || bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0
            || listen(srv, 1) != 0) {
            IGNORE_RESULT(write(pipefd[1], &port_be, sizeof(port_be))); /* 0: no IPv6 */
            _exit(0);
        }
        socklen_t alen = sizeof(addr);
        getsockname(srv, (struct sockaddr *)&addr, &alen);
        port_be = (uint32_t)addr.sin6_port;
        IGNORE_RESULT(write(pipefd[1], &port_be, sizeof(port_be)));
        int c = accept(srv, NULL, NULL);
        if (c < 0) _exit(15);
        char buf[8192];
        size_t hdr_end = 0;
        if (read_req_headers(c, buf, sizeof(buf), &hdr_end) != 0) _exit(16);
        char want_host[64];
        snprintf(want_host, sizeof(want_host), "Host: [::1]:%d\r\n",
                 (int)ntohs(addr.sin6_port));
        const char *json = strstr(buf, want_host) != NULL
            ? "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"host\":\"bracketed\"}}"
            : "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"host\":\"wrong\"}}";
        char resp[512];
        int rn = snprintf(resp, sizeof(resp),
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
            "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
            strlen(json), json);
        IGNORE_RESULT(write(c, resp, (size_t)rn));
        close(c);
        _exit(0);
    }
    close(pipefd[1]);
    uint32_t port_be = 0;
    ssize_t got = read(pipefd[0], &port_be, sizeof(port_be));
    close(pipefd[0]);
    if (got != (ssize_t)sizeof(port_be)) {
        CHECK(0, "ipv6 peer port");
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return;
    }
    if (port_be == 0) {
        fprintf(stderr, "transport_http_test: no IPv6 loopback here; "
                        "skipping the [::1] round trip\n");
        waitpid(pid, NULL, 0);
        return;
    }
    char url[64];
    snprintf(url, sizeof(url), "http://[::1]:%d/mcp", (int)ntohs((uint16_t)port_be));
    struct transport *t = transport_http_new(url);
    CHECK(t != NULL, "ipv6: transport created");
    if (t == NULL) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); return; }
    transport_http_set_call_timeout(t, 2000);
    transport_start(t);
    CHECK(send_init(t) == 0, "ipv6: the request reaches a peer bound to ::1");
    struct one_msg msg = {0};
    transport_pump(t, capture_one, &msg);
    msg.buf[msg.len < sizeof(msg.buf) ? msg.len : sizeof(msg.buf) - 1] = '\0';
    CHECK(strstr(msg.buf, "bracketed") != NULL,
          "ipv6: the Host header is [::1]:port");
    transport_destroy(t);
    waitpid(pid, NULL, 0);
}

static void test_connection_refused(void) {
    /* Port 1 is privileged and reliably unbound on dev machines;
     * a connect attempt gets ECONNREFUSED. Under 🎯T7.1 the
     * transport retries refused connects with backoff up to the
     * per-call timeout — so we set a short timeout here and expect
     * the send to fail with ETIMEDOUT after at least one backoff
     * round, not immediately. */
    struct transport *t = transport_http_new("http://127.0.0.1:1/mcp");
    CHECK(t != NULL, "transport created");
    transport_http_set_call_timeout(t, 200);
    int rc = transport_start(t);
    CHECK(rc == 0, "transport_start succeeds (no connection yet)");

    const char msg[] = "{\"jsonrpc\":\"2.0\",\"id\":1,"
                       "\"method\":\"initialize\"}\n";
    errno = 0;
    rc = transport_send(t, msg, sizeof(msg) - 1);
    CHECK(rc < 0, "send returns error when server is unreachable");
    CHECK(errno == ETIMEDOUT,
          "send fails with ETIMEDOUT once the per-call deadline expires");

    transport_stop(t);
    transport_destroy(t);
}

int main(void) {
    install_watchdog();

    /* Reap children on SIGCHLD defaults; we explicitly waitpid. */
    signal(SIGPIPE, SIG_IGN);

    test_bad_url();
    test_empty_202_fails_the_request();
    test_sse_event_flushed_at_eof();
    test_truncated_stream_has_one_outcome();
    test_reset_is_a_failed_request();
    test_oversized_headers_are_a_failed_request();
    test_failed_stream_drops_its_unfinished_event();
    test_long_session_id_is_not_truncated();
    test_session_id_is_not_logged();
    test_session_id_outside_visible_ascii_is_rejected();
    test_headers_from_file();
    test_headers_from_file_refusals();
    test_auth_refusal_is_not_stale();
    test_upstream_echo_of_credential_is_not_surfaced();
    test_ipv6_loopback_round_trip();
    test_connection_refused();
    test_round_trip();
    test_payload_sizes();
    test_payload_over_cap();
    /* The payload sweep above can consume most of the process alarm.
     * These tests bound themselves; give them a fresh watchdog. */
    alarm(30);
    test_read_is_inside_the_call_budget();
    test_body_read_is_inside_the_call_budget();
    test_write_is_inside_the_call_budget();
    test_sigterm_aborts_stuck_read();
    test_sigterm_aborts_stuck_write();

    if (fail_count > 0) {
        fprintf(stderr, "%d transport_http_test assertion(s) failed\n",
                fail_count);
        return 1;
    }
    puts("transport_http_test: ok");
    return 0;
}
