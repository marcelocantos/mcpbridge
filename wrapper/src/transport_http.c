/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

#include "transport_http.h"

#include "log.h"
#include "mcp.h"
#include "url.h"
#include "util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* MCP wire-protocol-version we advertise. Tracked by the mcp-go
 * server as the header `MCP-Protocol-Version`. The daemon expects
 * the client to send it on every request once initialize has
 * settled — we just send it unconditionally, which the server
 * tolerates on pre-initialize requests too. */
#define MCP_PROTOCOL_VERSION "2025-11-25"

/* Upper bound on a single response body we will assemble: one SSE
 * event's data payload, one SSE line, or one plain-JSON body. Set to
 * the stdio transport's line cap so a message that fits through one
 * transport fits through the other.
 *
 * Exceeding it fails the request with EPROTO. It must never truncate
 * silently: a truncated response is dropped downstream as unparseable
 * JSON, and the agent then waits forever for a reply that will never
 * arrive. A hang is indistinguishable from slow work, which is how
 * the old fixed 64 KiB buffers hid for so long. */
#define HTTP_BODY_MAX MCP_LINE_MAX_DEFAULT

/* Starting capacity for the growable SSE buffers. */
#define HTTP_BODY_INITIAL_CAP 4096u

/* =============================================================
 * TCP connect
 * ============================================================= */

/* Monotonic clock helper (milliseconds). Used by the connect-retry
 * loop to enforce the per-call deadline. */
static long long http_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
}

/* Sleep for `ms` milliseconds. A shutdown signal aborts the sleep
 * (returns -1, errno EINTR). Any other EINTR restarts the remainder. */
static int http_sleep_ms(int ms) {
    struct timespec req, rem;
    req.tv_sec  = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&req, &rem) == -1 && errno == EINTR) {
        if (mcpbridge_shutdown_requested()) {
            errno = EINTR;
            return -1;
        }
        req = rem;
    }
    return 0;
}

/* Connect a blocking TCP socket to host:port. Returns a connected
 * fd on success, -1 on error (errno set). */
static int tcp_connect(const char *host, int port) {
    char portbuf[16];
    snprintf(portbuf, sizeof(portbuf), "%d", port);

    struct addrinfo hints = {0};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, portbuf, &hints, &res);
    if (gai != 0) {
        log_error("tcp_connect: getaddrinfo(%s:%d): %s",
                  host, port, gai_strerror(gai));
        errno = EIO;
        return -1;
    }

    int fd = -1;
    int saved_errno = ECONNREFUSED;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            saved_errno = errno;
            continue;
        }
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        saved_errno = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        errno = saved_errno;
        return -1;
    }
    return fd;
}

/* =============================================================
 * Full-read / full-write helpers
 *
 * Both sides wait in poll so a stalled peer is bounded by the call
 * deadline, and so SIGINT/SIGTERM is noticed while the socket buffer
 * is full. A blocking write is not interrupted on this kernel, so
 * the deadline and the shutdown flag have to be checked from poll
 * (🎯T57).
 * ============================================================= */

static int poll_remaining_ms(long long deadline_ms);

static int write_all_fd(int fd, const void *buf, size_t n,
                        long long deadline_ms) {
    /* A blocking write of the remainder waits until the peer has
     * taken all of it, so the deadline never runs. Non-blocking
     * for this call only: the following read still wants the
     * socket in blocking mode. */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    int flipped = 0;
    if ((flags & O_NONBLOCK) == 0) {
        if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
            return -1;
        }
        flipped = 1;
    }

    const char *p = buf;
    size_t left = n;
    int rc = 0;
    while (left > 0) {
        if (mcpbridge_shutdown_requested()) {
            errno = EINTR;
            rc = -1;
            break;
        }
        int timeout = poll_remaining_ms(deadline_ms);
        if (timeout == 0) {
            errno = ETIMEDOUT;
            rc = -1;
            break;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, timeout);
        if (pr == 0) {
            if (deadline_ms > 0 && http_monotonic_ms() >= deadline_ms) {
                errno = ETIMEDOUT;
                rc = -1;
                break;
            }
            continue;
        }
        if (pr < 0) {
            if (errno == EINTR) {
                if (mcpbridge_shutdown_requested()) {
                    errno = EINTR;
                    rc = -1;
                    break;
                }
                continue;
            }
            rc = -1;
            break;
        }
        ssize_t w = write(fd, p, left);
        if (w > 0) {
            p    += (size_t)w;
            left -= (size_t)w;
            continue;
        }
        if (w == -1 && errno == EINTR) {
            if (mcpbridge_shutdown_requested()) {
                errno = EINTR;
                rc = -1;
                break;
            }
            continue;
        }
        if (w == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        rc = -1;
        break;
    }

    if (flipped) {
        int saved = errno;
        if (fcntl(fd, F_SETFL, flags) != 0 && rc == 0) {
            rc = -1;
        } else {
            errno = saved;
        }
    }
    return rc;
}

/* Milliseconds to block in poll, or -1 when the call has no deadline.
 * 0 means the deadline has already passed. Slices longer than 60s are
 * capped so a changed clock is noticed; shutdown still wakes poll
 * via EINTR. */
static int poll_remaining_ms(long long deadline_ms) {
    if (deadline_ms <= 0) {
        return -1;
    }
    long long remain = deadline_ms - http_monotonic_ms();
    if (remain <= 0) {
        return 0;
    }
    if (remain > 60000) {
        return 60000;
    }
    return (int)remain;
}

/* Read up to n bytes. Returns bytes read (>0), 0 on EOF, -1 on error.
 * deadline_ms is the absolute monotonic deadline from the call budget
 * (0 = no budget). EINTR is retried unless shutdown was requested, in
 * which case it is returned as EINTR so the event loop can exit.
 * A budget expiry is ETIMEDOUT. */
static ssize_t read_some(int fd, void *buf, size_t n, long long deadline_ms) {
    for (;;) {
        if (mcpbridge_shutdown_requested()) {
            errno = EINTR;
            return -1;
        }
        int timeout = poll_remaining_ms(deadline_ms);
        if (timeout == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout);
        if (pr == 0) {
            if (deadline_ms > 0 && http_monotonic_ms() >= deadline_ms) {
                errno = ETIMEDOUT;
                return -1;
            }
            continue;
        }
        if (pr < 0) {
            if (errno == EINTR) {
                if (mcpbridge_shutdown_requested()) {
                    errno = EINTR;
                    return -1;
                }
                continue;
            }
            return -1;
        }
        ssize_t r = read(fd, buf, n);
        if (r == -1 && errno == EINTR) {
            if (mcpbridge_shutdown_requested()) {
                errno = EINTR;
                return -1;
            }
            continue;
        }
        return r;
    }
}

/* =============================================================
 * Response parser
 *
 * Reads HTTP/1.1 response headers into a growable buffer until the
 * CRLF-CRLF terminator, parses the status line and headers, then
 * streams the body. Body delivery depends on Transfer-Encoding and
 * Content-Length — both are supported; anything else (identity with
 * no length, multipart, etc.) is rejected.
 * ============================================================= */

#define HTTP_STATUS_UNAUTHORIZED 401
#define HTTP_STATUS_FORBIDDEN    403

/* The phrase shown for a status code. It comes from this table, never
 * from the response: nothing the upstream writes in a failed response
 * (reason phrase, headers, body) is copied into a log line or an error
 * for the agent. An upstream that answers `401 bad token <the header
 * it was sent>` would otherwise hand the credential to the agent. */
static const char *status_phrase(int status) {
    static const struct {
        int         status;
        const char *phrase;
    } known[] = {
        { 400, "Bad Request" },
        { HTTP_STATUS_UNAUTHORIZED, "Unauthorized" },
        { HTTP_STATUS_FORBIDDEN, "Forbidden" },
        { 404, "Not Found" },
        { 405, "Method Not Allowed" },
        { 406, "Not Acceptable" },
        { 408, "Request Timeout" },
        { 409, "Conflict" },
        { 413, "Content Too Large" },
        { 415, "Unsupported Media Type" },
        { 429, "Too Many Requests" },
        { 500, "Internal Server Error" },
        { 501, "Not Implemented" },
        { 502, "Bad Gateway" },
        { 503, "Service Unavailable" },
        { 504, "Gateway Timeout" },
    };
    for (size_t i = 0; i < array_len(known); i++) {
        if (known[i].status == status) {
            return known[i].phrase;
        }
    }
    if (status >= 500) return "Server Error";
    if (status >= 400) return "Client Error";
    if (status >= 300) return "Redirection";
    return "Unexpected Status";
}

struct http_response {
    int    status;            /* e.g. 200 */
    int    is_sse;            /* 1 if Content-Type: text/event-stream */
    long   content_length;    /* -1 if unknown / chunked */
    int    is_chunked;
    char  *session_id;        /* heap copy of MCP-Session-Id; NULL if none */
    int    session_id_bad;    /* 1 if a session id had a byte outside
                               * visible ASCII; nothing is stored */
};

/* The MCP transport spec limits a session id to visible ASCII. The
 * value is copied into every later request header, where a bare CR
 * or LF would start a header line of the upstream's choosing. */
#define SESSION_ID_BYTE_MIN 0x21
#define SESSION_ID_BYTE_MAX 0x7E

static int session_id_is_visible_ascii(const char *value) {
    for (const unsigned char *p = (const unsigned char *)value;
         *p != '\0'; p++) {
        if (*p < SESSION_ID_BYTE_MIN || *p > SESSION_ID_BYTE_MAX) {
            return 0;
        }
    }
    return 1;
}

/* Case-insensitive ASCII compare. strcasecmp is in POSIX but not
 * strict C99 — be explicit to avoid portability surprises. */
static int ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Trim leading whitespace in-place (returns a pointer into the
 * argument). Trailing whitespace is zeroed. */
static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t'
                  || s[n-1] == '\r' || s[n-1] == '\n')) {
        s[--n] = '\0';
    }
    return s;
}

/* Read from fd until we have CRLF-CRLF in the buffer. Returns the
 * number of bytes consumed (up to and including the terminator) on
 * success, -1 on error/EOF. `*leftover` gets the bytes already read
 * past the terminator (0..n), and they're at buf[consumed..buf_len). */
static int read_until_headers_done(int fd, char *buf, size_t buf_cap,
                                   size_t *buf_len_out,
                                   size_t *header_end_out,
                                   long long deadline_ms) {
    size_t have = 0;
    for (;;) {
        if (have >= buf_cap) {
            log_error("http: response headers exceed %zu bytes", buf_cap);
            errno = EMSGSIZE;
            return -1;
        }
        ssize_t r = read_some(fd, buf + have, buf_cap - have, deadline_ms);
        if (r == 0) {
            log_error("http: unexpected EOF before end of headers");
            errno = ECONNABORTED;
            return -1;
        }
        if (r < 0) {
            int saved = errno;
            log_error("http: read headers: %s", strerror(saved));
            errno = saved;
            return -1;
        }
        have += (size_t)r;
        /* Look for CRLF-CRLF. Scan the whole buffer on every
         * iteration — cheap for headers we expect to be under 4 KB. */
        for (size_t i = 3; i < have; i++) {
            if (buf[i-3] == '\r' && buf[i-2] == '\n'
             && buf[i-1] == '\r' && buf[i]   == '\n') {
                *header_end_out = i + 1;
                *buf_len_out    = have;
                return 0;
            }
        }
    }
}

/* Parse the status line + headers, populate out. The header block
 * is nul-terminated in-place (replacing \r with \0). */
static int parse_response_headers(char *hdr, size_t hdr_len,
                                  struct http_response *out) {
    memset(out, 0, sizeof(*out));
    out->content_length = -1;

    /* Split into lines by replacing \r\n with \0\0. */
    size_t i = 0;
    char *line = hdr;
    char *line_start = hdr;
    int line_index = 0;
    while (i + 1 < hdr_len) {
        if (hdr[i] == '\r' && hdr[i+1] == '\n') {
            hdr[i]   = '\0';
            hdr[i+1] = '\0';
            if (line_index == 0) {
                /* "HTTP/1.1 200 OK" */
                char *sp = strchr(line, ' ');
                if (sp == NULL) {
                    log_error("http: malformed status line");
                    errno = EPROTO;
                    return -1;
                }
                /* The reason phrase after the code is the upstream's
                 * text and is not kept (see status_phrase). */
                out->status = (int)strtol(sp + 1, NULL, 10);
                if (out->status < 100 || out->status > 599) {
                    log_error("http: invalid status %d", out->status);
                    errno = EPROTO;
                    return -1;
                }
            } else if (line[0] != '\0') {
                char *colon = strchr(line, ':');
                if (colon != NULL) {
                    *colon = '\0';
                    char *name  = line;
                    char *value = trim(colon + 1);
                    if (ci_eq(name, "Content-Length")) {
                        char *endp = NULL;
                        long n = strtol(value, &endp, 10);
                        if (endp != value && n >= 0) {
                            out->content_length = n;
                        }
                    } else if (ci_eq(name, "Transfer-Encoding")) {
                        if (strstr(value, "chunked") != NULL) {
                            out->is_chunked = 1;
                        }
                    } else if (ci_eq(name, "Content-Type")) {
                        if (strstr(value, "text/event-stream") != NULL) {
                            out->is_sse = 1;
                        }
                    } else if (ci_eq(name, "MCP-Session-Id")
                            || ci_eq(name, "Mcp-Session-Id")) {
                        /* The whole value. A fixed buffer kept a
                         * prefix, and the next POST then looked like
                         * a different session (🎯T55). */
                        free(out->session_id);
                        out->session_id = NULL;
                        if (!session_id_is_visible_ascii(value)) {
                            out->session_id_bad = 1;
                        } else if (value[0] != '\0') {
                            out->session_id = xstrdup(value);
                        }
                    }
                }
            }
            line_index++;
            i += 2;
            line_start = hdr + i;
            line = line_start;
            continue;
        }
        i++;
    }
    return 0;
}

/* =============================================================
 * Chunked transfer decoder
 *
 * Feed raw bytes; emit chunk-body bytes via the callback. Returns
 * 1 when the terminating zero-chunk has been consumed, 0 on
 * progress (more bytes needed), -1 on malformed input.
 * ============================================================= */

enum chunk_state {
    CHUNK_WANT_SIZE,     /* reading the hex length line */
    CHUNK_WANT_DATA,     /* reading `remaining` bytes of chunk data */
    CHUNK_WANT_CRLF,     /* reading the trailing CRLF after chunk data */
    CHUNK_DONE,
};

struct chunk_dec {
    enum chunk_state state;
    long             remaining;
    char             line[64];
    size_t           line_len;
    int              crlf_seen;
};

static void chunk_dec_init(struct chunk_dec *c) {
    memset(c, 0, sizeof(*c));
    c->state = CHUNK_WANT_SIZE;
}

typedef void (*body_sink_fn)(void *ctx, const char *bytes, size_t n);

static int chunk_dec_feed(struct chunk_dec *c,
                          const char *bytes, size_t n,
                          body_sink_fn sink, void *ctx) {
    size_t i = 0;
    while (i < n) {
        switch (c->state) {
        case CHUNK_WANT_SIZE: {
            char b = bytes[i++];
            if (b == '\n') {
                /* End of size line. Parse hex. */
                c->line[c->line_len] = '\0';
                /* Strip any \r. */
                if (c->line_len > 0 && c->line[c->line_len-1] == '\r') {
                    c->line[c->line_len-1] = '\0';
                }
                /* Cut off any chunk extension (after ';'). */
                char *semi = strchr(c->line, ';');
                if (semi != NULL) *semi = '\0';
                char *endp = NULL;
                long size = strtol(c->line, &endp, 16);
                if (endp == c->line || size < 0) {
                    /* The line is the upstream's text: not logged. */
                    log_error("http: malformed chunk size line (%zu bytes)",
                              strlen(c->line));
                    errno = EPROTO;
                    return -1;
                }
                c->line_len  = 0;
                c->remaining = size;
                if (size == 0) {
                    /* Zero-chunk: body ends here. Trailers would
                     * follow before the final CRLF, but we ignore
                     * them — mark done and return. The server sends
                     * Connection: close so any remaining bytes get
                     * swallowed by the read-loop's subsequent EOF. */
                    c->state = CHUNK_DONE;
                    return 1;
                }
                c->state = CHUNK_WANT_DATA;
                break;
            }
            if (c->line_len + 1 >= sizeof(c->line)) {
                log_error("http: chunk size line too long");
                errno = EPROTO;
                return -1;
            }
            c->line[c->line_len++] = b;
            break;
        }
        case CHUNK_WANT_DATA: {
            size_t avail = n - i;
            size_t take  = avail < (size_t)c->remaining
                         ? avail : (size_t)c->remaining;
            if (sink != NULL && take > 0) {
                sink(ctx, bytes + i, take);
            }
            i            += take;
            c->remaining -= (long)take;
            if (c->remaining == 0) {
                c->state     = CHUNK_WANT_CRLF;
                c->crlf_seen = 0;
            }
            break;
        }
        case CHUNK_WANT_CRLF: {
            char b = bytes[i++];
            if (b == '\r') {
                c->crlf_seen = 1;
                break;
            }
            if (b == '\n' && c->crlf_seen) {
                c->state     = CHUNK_WANT_SIZE;
                c->crlf_seen = 0;
                break;
            }
            log_error("http: expected CRLF after chunk data");
            errno = EPROTO;
            return -1;
        }
        case CHUNK_DONE:
            /* Leftover bytes after the terminator are unexpected but
             * benign; we've already returned 1. */
            return 1;
        }
    }
    return c->state == CHUNK_DONE ? 1 : 0;
}

/* =============================================================
 * SSE parser
 *
 * Feed bytes from the (already-dechunked) body; emit one callback
 * per SSE event when the terminating blank line arrives. We track
 * `data:` only — other fields (event:, id:, retry:) are ignored in
 * v1 since MCP uses unnamed events with bare data payloads.
 * ============================================================= */

struct sse_parser {
    char  *data;      /* accumulated data field for the current event */
    size_t data_len;
    size_t data_cap;
    char  *line;      /* current line being accumulated */
    size_t line_len;
    size_t line_cap;
    int    overflow;  /* 1 once a line or event exceeded HTTP_BODY_MAX */
};

static void sse_parser_init(struct sse_parser *s) {
    memset(s, 0, sizeof(*s));
}

static void sse_parser_free(struct sse_parser *s) {
    free(s->data);
    free(s->line);
    memset(s, 0, sizeof(*s));
}

/* Grow *buf to hold at least `need` bytes. Returns 0 on success, -1
 * if `need` exceeds HTTP_BODY_MAX (the caller then fails the
 * request rather than dropping bytes). */
static int body_buf_grow(char **buf, size_t *cap, size_t need) {
    if (need > HTTP_BODY_MAX) {
        return -1;
    }
    if (need <= *cap) {
        return 0;
    }
    size_t new_cap = (*cap == 0) ? HTTP_BODY_INITIAL_CAP : *cap;
    while (new_cap < need) {
        new_cap *= 2;
    }
    if (new_cap > HTTP_BODY_MAX) {
        new_cap = HTTP_BODY_MAX;
    }
    *buf = xrealloc(*buf, new_cap);
    *cap = new_cap;
    return 0;
}

/* Handle one complete line (the terminating LF has been stripped
 * and any trailing CR removed). */
static void sse_handle_line(struct sse_parser *s,
                            const char *line, size_t len,
                            transport_on_message on_msg, void *ctx) {
    if (len == 0) {
        /* Blank line: event terminator. Emit the accumulated data,
         * then reset. We only emit if we saw at least one data line;
         * pure empty events (keepalives) are discarded. */
        if (s->data_len > 0) {
            if (on_msg != NULL) {
                on_msg(ctx, s->data, s->data_len);
            }
            s->data_len = 0;
        }
        return;
    }
    /* Skip comments (lines starting with ':'). */
    if (line[0] == ':') {
        return;
    }
    /* Parse `field[:[ value]]`. */
    const char *colon = memchr(line, ':', len);
    const char *value;
    size_t      value_len;
    size_t      name_len;
    if (colon == NULL) {
        /* Whole line is the field name, empty value. */
        value     = "";
        value_len = 0;
        name_len  = len;
    } else {
        name_len  = (size_t)(colon - line);
        value     = colon + 1;
        value_len = len - name_len - 1;
        /* SSE: leading space is stripped if present. */
        if (value_len > 0 && value[0] == ' ') {
            value++;
            value_len--;
        }
    }
    /* Only handle the `data` field in v1. */
    if (name_len == 4 && memcmp(line, "data", 4) == 0) {
        /* Append value with a newline separator between lines (per
         * the SSE spec: multi-line data fields are joined with \n,
         * but the trailing \n after the last data line is NOT kept).
         * We approximate this by prefixing a \n before every data
         * line after the first within the same event. */
        size_t sep = (s->data_len > 0) ? 1 : 0;
        if (body_buf_grow(&s->data, &s->data_cap,
                          s->data_len + sep + value_len) != 0) {
            log_error("sse: event data exceeds %u bytes; failing the "
                      "request", (unsigned)HTTP_BODY_MAX);
            s->overflow = 1;
            return;
        }
        if (sep > 0) {
            s->data[s->data_len++] = '\n';
        }
        memcpy(s->data + s->data_len, value, value_len);
        s->data_len += value_len;
    }
}

static void sse_parser_feed(struct sse_parser *s,
                            const char *bytes, size_t n,
                            transport_on_message on_msg, void *ctx) {
    if (s->overflow) {
        return; /* already failed; the caller will surface EPROTO */
    }
    for (size_t i = 0; i < n; i++) {
        char b = bytes[i];
        if (b == '\n') {
            /* End of line. Strip trailing \r if present. */
            size_t len = s->line_len;
            if (len > 0 && s->line[len-1] == '\r') {
                len--;
            }
            sse_handle_line(s, s->line == NULL ? "" : s->line, len,
                            on_msg, ctx);
            s->line_len = 0;
            if (s->overflow) {
                return;
            }
            continue;
        }
        if (body_buf_grow(&s->line, &s->line_cap, s->line_len + 1) != 0) {
            log_error("sse: line exceeds %u bytes; failing the request",
                      (unsigned)HTTP_BODY_MAX);
            s->overflow = 1;
            return;
        }
        s->line[s->line_len++] = b;
    }
}

/* =============================================================
 * Inbound message queue
 *
 * Messages parsed from POST responses are held in a singly-linked
 * list until pump() drains them. Each node owns its bytes.
 * ============================================================= */

struct msg_node {
    struct msg_node *next;
    size_t           len;
    char             bytes[];
};

struct msg_queue {
    struct msg_node *head;
    struct msg_node *tail;
};

static void msg_queue_push(struct msg_queue *q, const char *bytes, size_t n) {
    struct msg_node *node = xcalloc(1, sizeof(*node) + n);
    node->len = n;
    memcpy(node->bytes, bytes, n);
    if (q->tail != NULL) {
        q->tail->next = node;
    } else {
        q->head = node;
    }
    q->tail = node;
}

static struct msg_node *msg_queue_pop(struct msg_queue *q) {
    struct msg_node *node = q->head;
    if (node == NULL) return NULL;
    q->head = node->next;
    if (q->head == NULL) q->tail = NULL;
    node->next = NULL;
    return node;
}

static void msg_queue_clear(struct msg_queue *q) {
    struct msg_node *node = q->head;
    while (node != NULL) {
        struct msg_node *next = node->next;
        free(node);
        node = next;
    }
    q->head = q->tail = NULL;
}

/* Drop every message queued after `mark` (all of them when `mark` is
 * NULL). `mark` is a tail captured earlier and still in the queue. */
static void msg_queue_truncate(struct msg_queue *q, struct msg_node *mark) {
    struct msg_node *node = (mark != NULL) ? mark->next : q->head;
    while (node != NULL) {
        struct msg_node *next = node->next;
        free(node);
        node = next;
    }
    if (mark != NULL) {
        mark->next = NULL;
    } else {
        q->head = NULL;
    }
    q->tail = mark;
}

/* 1 when a message queued after `mark` is the JSON-RPC response to the
 * request in `req_bytes`. */
static int msg_queue_has_response_to(const struct msg_queue *q,
                                     const struct msg_node *mark,
                                     const void *req_bytes, size_t req_len) {
    struct mcp_msg req = {0};
    int found = 0;
    if (req_bytes != NULL
        && mcp_msg_parse((const char *)req_bytes, req_len, &req) == MCP_PARSE_OK
        && req.kind == MCP_KIND_REQUEST) {
        const struct msg_node *node = (mark != NULL) ? mark->next : q->head;
        for (; node != NULL && !found; node = node->next) {
            struct mcp_msg m = {0};
            if (mcp_msg_parse(node->bytes, node->len, &m) == MCP_PARSE_OK
                && m.kind == MCP_KIND_RESPONSE && mcp_id_eq(&m.id, &req.id)) {
                found = 1;
            }
            mcp_msg_free(&m);
        }
    }
    mcp_msg_free(&req);
    return found;
}

/* =============================================================
 * transport_http: self and vtable
 * ============================================================= */

struct extra_header {
    char *name;
    char *value;   /* literal, or NULL */
    char *file;    /* read per request, or NULL */
};

struct http_self {
    struct mcpb_url   url;
    char             *url_display;      /* query redacted; for logs */

    /* Extra request headers (config "headers" / "headers_from_file"). */
    struct extra_header *extra;
    int                  extra_count;

    /* Reason for the last failed send, for the agent. Never a value. */
    char              last_error[512];
    char             *session_id;       /* NULL until initialize response */
    int               started;

    /* Per-tool-call deadline budget (milliseconds). A POST that
     * cannot reach the upstream within this many ms (across any
     * connect-retry-with-backoff) returns ETIMEDOUT instead of
     * EPROTO/ECONNREFUSED. 0 means "retry forever". See 🎯T7.1. */
    int               call_timeout_ms;

    /* Self-pipe used to wake poll() when messages have been queued. */
    int               wake_fds[2];       /* [0]=read, [1]=write */

    /* Inbound messages from POST responses, awaiting pump(). */
    struct msg_queue  queue;
};

/* Append one parsed message to the transport's inbound queue and
 * wake the event loop via the self-pipe. Safe to call from within
 * the SSE/chunked body parsing. */
static void http_enqueue(struct http_self *h, const char *bytes, size_t n) {
    if (n == 0) return;
    msg_queue_push(&h->queue, bytes, n);
    /* Non-blocking best-effort: if the pipe is full, the poll is
     * already ready to fire so the byte is redundant anyway. */
    if (h->wake_fds[1] >= 0) {
        char b = 'x';
        ssize_t w;
        do {
            w = write(h->wake_fds[1], &b, 1);
        } while (w == -1 && errno == EINTR);
        (void)w;
    }
}

/* Adapter: the SSE parser emits each complete data-event body via
 * transport_on_message. We rebind that to the queue instead,
 * because pump() delivers to the real on_msg later. */
/* Adapter for the chunked body sink: feed raw chunk-body bytes into
 * either the SSE parser or directly accumulate into a buffer (for
 * plain application/json responses). */
struct body_ctx {
    struct http_self  *h;
    int                is_sse;
    struct sse_parser  sse;
    char              *json_buf;
    size_t             json_len;
    size_t             json_cap;
    int                json_overflow;  /* body exceeded HTTP_BODY_MAX */
    int                emitted;        /* JSON-RPC messages queued */
};

static void sse_to_queue(void *vctx, const char *line, size_t len) {
    struct body_ctx *b = vctx;
    b->emitted++;
    http_enqueue(b->h, line, len);
}

static void body_accept(void *vctx, const char *bytes, size_t n) {
    struct body_ctx *b = vctx;
    if (b->is_sse) {
        sse_parser_feed(&b->sse, bytes, n, sse_to_queue, b);
        return;
    }
    /* Accumulate plain JSON body for single-shot delivery. */
    if (b->json_overflow) {
        return;
    }
    if (body_buf_grow(&b->json_buf, &b->json_cap, b->json_len + n) != 0) {
        log_error("http: JSON response body exceeds %u bytes; failing "
                  "the request", (unsigned)HTTP_BODY_MAX);
        b->json_overflow = 1;
        return;
    }
    memcpy(b->json_buf + b->json_len, bytes, n);
    b->json_len += n;
}

/* Read the body of a response into the body_ctx, honouring
 * Transfer-Encoding and Content-Length. Returns 0 on success,
 * -1 on error. `initial` + `initial_len` are any bytes already read
 * past the header terminator. */
static int read_response_body(int fd,
                              const struct http_response *resp,
                              const char *initial, size_t initial_len,
                              struct body_ctx *b,
                              long long deadline_ms) {
    if (resp->is_chunked) {
        struct chunk_dec dec;
        chunk_dec_init(&dec);
        if (initial_len > 0) {
            int r = chunk_dec_feed(&dec, initial, initial_len,
                                   body_accept, b);
            if (r < 0) return -1;
            if (r == 1) return 0;
        }
        char buf[8192];
        for (;;) {
            ssize_t r = read_some(fd, buf, sizeof(buf), deadline_ms);
            if (r == 0) {
                log_error("http: unexpected EOF mid-chunk");
                errno = ECONNABORTED;
                return -1;
            }
            if (r < 0) {
                int saved = errno;
                log_error("http: body read: %s", strerror(saved));
                errno = saved;
                return -1;
            }
            int done = chunk_dec_feed(&dec, buf, (size_t)r,
                                      body_accept, b);
            if (done < 0) return -1;
            if (done == 1) return 0;
        }
    }

    if (resp->content_length >= 0) {
        long need = resp->content_length;
        if (initial_len > 0) {
            size_t take = initial_len < (size_t)need
                        ? initial_len : (size_t)need;
            body_accept(b, initial, take);
            need -= (long)take;
        }
        char buf[8192];
        while (need > 0) {
            size_t want = (size_t)(need < (long)sizeof(buf)
                                  ? need : (long)sizeof(buf));
            ssize_t r = read_some(fd, buf, want, deadline_ms);
            if (r == 0) {
                log_error("http: unexpected EOF (body short by %ld)", need);
                errno = ECONNABORTED;
                return -1;
            }
            if (r < 0) {
                int saved = errno;
                log_error("http: body read: %s", strerror(saved));
                errno = saved;
                return -1;
            }
            body_accept(b, buf, (size_t)r);
            need -= r;
        }
        return 0;
    }

    /* No Content-Length and not chunked. Read until EOF — only
     * valid with Connection: close, but we don't parse that header
     * explicitly: we treat EOF as end-of-body. Acceptable for
     * localhost servers that close the connection on streaming
     * responses. */
    if (initial_len > 0) {
        body_accept(b, initial, initial_len);
    }
    char buf[8192];
    for (;;) {
        ssize_t r = read_some(fd, buf, sizeof(buf), deadline_ms);
        if (r == 0) return 0;
        if (r < 0) {
            int saved = errno;
            log_error("http: body read: %s", strerror(saved));
            errno = saved;
            return -1;
        }
        body_accept(b, buf, (size_t)r);
    }
}

/* Connect to the upstream, retrying transient failures (refused,
 * unreachable, network down) with bounded backoff until either the
 * connect succeeds or the per-call deadline elapses. Returns a
 * connected fd, or -1 with errno set (ETIMEDOUT if the deadline was
 * exceeded; the underlying connect errno otherwise).
 *
 * deadline_ms is the absolute monotonic-ms point at which we give
 * up. Pass <= 0 (i.e. when call_timeout_ms is 0) to disable the
 * deadline entirely — retry forever. The back-off pattern is
 * 100ms -> 500ms -> 1s -> 2s -> 5s, capped at 5s; the first attempt
 * is unwasted (no sleep before it). */
static int tcp_connect_with_backoff(const char *host, int port,
                                    long long deadline_ms) {
    static const int backoff_steps_ms[] = {100, 500, 1000, 2000, 5000};
    static const int backoff_count =
        (int)(sizeof(backoff_steps_ms) / sizeof(backoff_steps_ms[0]));
    int attempt = 0;
    int last_errno = ECONNREFUSED;

    for (;;) {
        int fd = tcp_connect(host, port);
        if (fd >= 0) {
            return fd;
        }
        last_errno = errno;
        /* Only retry on errors that are plausibly transient. A
         * gai_strerror or EINVAL means the URL is wrong; a thousand
         * retries won't fix it. */
        if (last_errno != ECONNREFUSED
         && last_errno != ETIMEDOUT
         && last_errno != EHOSTUNREACH
         && last_errno != ENETUNREACH
         && last_errno != ENETDOWN
         && last_errno != EAGAIN
         && last_errno != EIO) {
            errno = last_errno;
            return -1;
        }

        /* Pick a backoff step. */
        int step_ms = backoff_steps_ms[
            attempt < backoff_count ? attempt : backoff_count - 1];
        attempt++;

        /* Decide whether the next sleep+attempt fits inside the
         * deadline. With deadline_ms <= 0 (disabled), we always go
         * round again — the agent's session is the safety valve. */
        if (deadline_ms > 0) {
            long long now = http_monotonic_ms();
            long long remain = deadline_ms - now;
            if (remain <= 0) {
                log_warn("http: connect deadline exceeded (host=%s port=%d "
                         "last_errno=%s)",
                         host, port, strerror(last_errno));
                errno = ETIMEDOUT;
                return -1;
            }
            if ((long long)step_ms > remain) {
                step_ms = (int)remain;
            }
        }
        log_debug("http: connect %s:%d failed (%s), retrying in %d ms",
                  host, port, strerror(last_errno), step_ms);
        if (http_sleep_ms(step_ms) != 0) {
            return -1;
        }
    }
}

/* =============================================================
 * Extra request headers
 * ============================================================= */

#define HEADER_FILE_MAX 4096

/* A credential file must be readable by its owner alone: any group or
 * other permission bit means someone else could have read or replaced
 * it. Spyder applies the same rule to its own file. */
#define HEADER_FILE_FORBIDDEN_MODE (S_IRWXG | S_IRWXO)
#define HEADER_FILE_MODE_MASK      07777

/* Free a buffer that held credential bytes, zeroing `n` bytes first. */
static void wipe_free(char *p, size_t n) {
    mcpb_secure_zero(p, n);
    free(p);
}

/* Read a header value from `e->file` into `out` (cap bytes, NUL-
 * terminated), trimming surrounding whitespace. Returns 0, or -1 after
 * writing a reason to h->last_error. The value is never written to any
 * message. The caller zeroes `out` whether or not this succeeds.
 *
 * The open is non-blocking and never adopts a controlling terminal: a
 * FIFO, tty or device at this path would otherwise hold the request
 * until the writer or the user showed up, ignoring the tool timeout.
 * The type, mode and owner are then checked on the open descriptor, so
 * the file cannot change between the check and the read. */
static int read_header_file(struct http_self *h, const struct extra_header *e,
                            char *out, size_t cap) {
    int fd = open(e->file, O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(h->last_error, sizeof(h->last_error),
                 "request header %s: cannot read file %s: %s",
                 e->name, e->file, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        snprintf(h->last_error, sizeof(h->last_error),
                 "request header %s: cannot read file %s: %s",
                 e->name, e->file, strerror(errno));
        close(fd);
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        snprintf(h->last_error, sizeof(h->last_error),
                 "request header %s: file %s is not a regular file",
                 e->name, e->file);
        close(fd);
        return -1;
    }
    if ((st.st_mode & HEADER_FILE_FORBIDDEN_MODE) != 0) {
        snprintf(h->last_error, sizeof(h->last_error),
                 "request header %s: file %s has mode %04o; it must be "
                 "readable by its owner only (0600)",
                 e->name, e->file,
                 (unsigned)(st.st_mode & HEADER_FILE_MODE_MASK));
        close(fd);
        return -1;
    }
    if (st.st_uid != geteuid()) {
        snprintf(h->last_error, sizeof(h->last_error),
                 "request header %s: file %s is owned by uid %u, not the "
                 "current user (uid %u)",
                 e->name, e->file, (unsigned)st.st_uid, (unsigned)geteuid());
        close(fd);
        return -1;
    }
    size_t len = 0;
    for (;;) {
        ssize_t r = read(fd, out + len, cap - len);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) {
            snprintf(h->last_error, sizeof(h->last_error),
                     "request header %s: cannot read file %s: %s",
                     e->name, e->file, strerror(errno));
            close(fd);
            return -1;
        }
        if (r == 0) break;
        len += (size_t)r;
        if (len >= cap) {
            snprintf(h->last_error, sizeof(h->last_error),
                     "request header %s: file %s is larger than %d bytes",
                     e->name, e->file, HEADER_FILE_MAX);
            close(fd);
            return -1;
        }
    }
    close(fd);
    size_t start = 0;
    while (start < len && isspace((unsigned char)out[start])) start++;
    while (len > start && isspace((unsigned char)out[len - 1])) len--;
    if (len == start) {
        snprintf(h->last_error, sizeof(h->last_error),
                 "request header %s: file %s is empty",
                 e->name, e->file);
        return -1;
    }
    memmove(out, out + start, len - start);
    len -= start;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)out[i];
        if (ch < 0x20 || ch > 0x7e) {
            snprintf(h->last_error, sizeof(h->last_error),
                     "request header %s: file %s has a byte outside "
                     "printable ASCII", e->name, e->file);
            return -1;
        }
    }
    out[len] = '\0';
    return 0;
}

/* Render every extra header as "Name: value\r\n" lines into a fresh
 * string (caller frees with wipe_free). File-backed values are read
 * now. Returns NULL on failure with h->last_error set. */
static char *build_extra_headers(struct http_self *h) {
    size_t cap = 1;
    for (int i = 0; i < h->extra_count; i++) {
        cap += strlen(h->extra[i].name) + 4
             + (h->extra[i].file != NULL ? HEADER_FILE_MAX + 1
                                         : strlen(h->extra[i].value));
    }
    char *out = xmalloc(cap);
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < h->extra_count; i++) {
        const struct extra_header *e = &h->extra[i];
        char fbuf[HEADER_FILE_MAX + 1];
        const char *value = e->value;
        if (e->file != NULL) {
            int rc = read_header_file(h, e, fbuf, sizeof(fbuf));
            if (rc != 0) {
                mcpb_secure_zero(fbuf, sizeof(fbuf));
                wipe_free(out, cap);
                return NULL;
            }
            value = fbuf;
        }
        used += (size_t)snprintf(out + used, cap - used, "%s: %s\r\n",
                                 e->name, value);
        if (e->file != NULL) {
            mcpb_secure_zero(fbuf, sizeof(fbuf));
        }
    }
    return out;
}

/* "id 7" / "id "abc"" / "no id" for the JSON-RPC message in `bytes`,
 * for a log line. A string id is the agent's text: bytes outside
 * printable ASCII are shown as '?' and a long one is cut. */
static void describe_request_id(const void *bytes, size_t len,
                                char *out, size_t cap) {
    struct mcp_msg req = {0};
    snprintf(out, cap, "no id");
    if (bytes != NULL
        && mcp_msg_parse((const char *)bytes, len, &req) == MCP_PARSE_OK) {
        if (req.id.tag == MCP_ID_INT) {
            snprintf(out, cap, "id %lld", (long long)req.id.v.i);
        } else if (req.id.tag == MCP_ID_STRING && req.id.v.s != NULL) {
            char shown[48];
            size_t n = 0;
            for (const char *p = req.id.v.s;
                 *p != '\0' && n + 1 < sizeof(shown); p++) {
                unsigned char ch = (unsigned char)*p;
                shown[n++] = (ch >= 0x20 && ch <= 0x7e && ch != '"')
                               ? (char)ch : '?';
            }
            shown[n] = '\0';
            snprintf(out, cap, "id \"%s\"", shown);
        }
    }
    mcp_msg_free(&req);
}

/* Build and write the POST request, then read and parse the
 * response. Queues any inbound MCP messages into h->queue and
 * captures the session id. Returns 0 on success, -1 on error. */
static int http_post_once(struct http_self *h,
                          const void *body_bytes, size_t body_len) {
    long long deadline_ms = 0;
    if (h->call_timeout_ms > 0) {
        deadline_ms = http_monotonic_ms() + (long long)h->call_timeout_ms;
    }
    /* Resolve configured headers first: a missing credential file
     * fails this request at once and visibly, not after a connect
     * retry loop. */
    h->last_error[0] = '\0';
    char *extra = build_extra_headers(h);
    if (extra == NULL) {
        log_error("http: %s", h->last_error);
        errno = EPROTO;
        return -1;
    }
    int fd = tcp_connect_with_backoff(h->url.host, h->url.port,
                                      deadline_ms);
    if (fd < 0) {
        wipe_free(extra, strlen(extra) + 1);
        return -1;
    }

    /* Build request. The session id is unbounded apart from the
     * response-header cap, so the request buffer is sized to it
     * rather than a fixed 1 KiB that could drop the tail. */
    const char *sid = (h->session_id != NULL) ? h->session_id : "";
    size_t header_cap = 256 + sizeof(h->url.host) + sizeof(h->url.path)
                      + strlen(sid) + strlen(extra);
    /* An IPv6 literal is bracketed in Host, as it was in the URL. */
    const char *hb_open  = h->url.ipv6 ? "[" : "";
    const char *hb_close = h->url.ipv6 ? "]" : "";
    char *header = xmalloc(header_cap);
    int n = snprintf(header, header_cap,
        "POST %s HTTP/1.1\r\n"
        "Host: %s%s%s:%d\r\n"
        "Content-Type: application/json\r\n"
        "Accept: application/json, text/event-stream\r\n"
        "MCP-Protocol-Version: %s\r\n"
        "%s%s%s"
        "%s"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        h->url.path,
        hb_open, h->url.host, hb_close, h->url.port,
        MCP_PROTOCOL_VERSION,
        sid[0] ? "MCP-Session-Id: " : "",
        sid[0] ? sid : "",
        sid[0] ? "\r\n" : "",
        extra,
        body_len);
    wipe_free(extra, strlen(extra) + 1);
    if (n <= 0 || (size_t)n >= header_cap) {
        log_error("http: request header overflow (n=%d)", n);
        wipe_free(header, header_cap);
        close(fd);
        errno = EMSGSIZE;
        return -1;
    }

    if (write_all_fd(fd, header, (size_t)n, deadline_ms) != 0) {
        int saved = errno;
        log_error("http: write request header: %s", strerror(saved));
        wipe_free(header, header_cap);
        close(fd);
        errno = saved;
        return -1;
    }
    wipe_free(header, header_cap);
    if (body_len > 0 && write_all_fd(fd, body_bytes, body_len, deadline_ms) != 0) {
        int saved = errno;
        log_error("http: write request body: %s", strerror(saved));
        close(fd);
        errno = saved;
        return -1;
    }

    /* Read response headers. */
    char  hdr_buf[4096];
    size_t buf_len       = 0;
    size_t header_end    = 0;
    if (read_until_headers_done(fd, hdr_buf, sizeof(hdr_buf),
                                &buf_len, &header_end, deadline_ms) != 0) {
        close(fd);
        return -1;
    }

    struct http_response resp;
    if (parse_response_headers(hdr_buf, header_end, &resp) != 0) {
        free(resp.session_id);
        close(fd);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        /* Distinguish "session is no longer valid" (recoverable) from
         * other non-2xx (fatal). Session loss is the canonical 4xx
         * response shape used by mcp-go's session middleware and by
         * the MCP spec — typically 400 with a body of "Bad Request:
         * Invalid session ID", or 404 if the server's session table
         * was wiped on restart. Treat any 4xx with a session id
         * already in flight as stale: the upstream lost track of us,
         * and the wrapper's reinit path can recover transparently.
         * Without a session id (the very first request), 4xx is a
         * genuine error — we have nothing to re-handshake from. */
        /* 401 and 403 are refusals, not session loss: reinitialising
         * would only repeat the refusal and hide the status behind a
         * bare error. */
        int stale = (resp.status >= 400 && resp.status < 500
                  && resp.status != HTTP_STATUS_UNAUTHORIZED
                  && resp.status != HTTP_STATUS_FORBIDDEN
                  && h->session_id != NULL && h->session_id[0] != '\0');
        free(resp.session_id);
        if (stale) {
            log_info("http: status %d from %s with active session "
                     "id; upstream session is stale, signalling "
                     "reinit", resp.status, h->url_display);
            free(h->session_id);
            h->session_id = NULL;
            close(fd);
            errno = ESTALE;
            return -1;
        }
        log_error("http: non-2xx status %d from POST %s",
                  resp.status, h->url_display);
        snprintf(h->last_error, sizeof(h->last_error),
                 "upstream answered HTTP %d %s%s", resp.status,
                 status_phrase(resp.status),
                 (resp.status == HTTP_STATUS_UNAUTHORIZED
               || resp.status == HTTP_STATUS_FORBIDDEN)
                     ? " (the request was refused; check the credentials "
                       "it needs)" : "");
        close(fd);
        errno = EPROTO;
        return -1;
    }

    /* A session id that cannot be sent back safely fails the
     * response. Nothing is stored, and the id is not logged. */
    if (resp.session_id_bad) {
        log_error("http: MCP-Session-Id from %s has a byte outside "
                  "visible ASCII; failing the response", h->url_display);
        free(resp.session_id);
        close(fd);
        errno = EPROTO;
        return -1;
    }

    /* Capture session id if this was initialize (or any response
     * carrying one — we don't try to be clever about when). The id
     * is a credential for the upstream session: log its length, not
     * its value. */
    if (resp.session_id != NULL && resp.session_id[0] != '\0') {
        char *copy = xstrdup(resp.session_id);
        free(h->session_id);
        h->session_id = copy;
        log_debug("http: session id captured (%zu bytes)",
                  strlen(h->session_id));
    }
    free(resp.session_id);

    /* Stream the body into the queue. */
    struct body_ctx body = {0};
    body.h      = h;
    body.is_sse = resp.is_sse;
    if (body.is_sse) {
        sse_parser_init(&body.sse);
    }

    const char *initial     = hdr_buf + header_end;
    size_t      initial_len = buf_len - header_end;

    /* Everything this POST queues comes after this node. */
    struct msg_node *mark = h->queue.tail;

    int rc = read_response_body(fd, &resp, initial, initial_len, &body,
                                deadline_ms);
    close(fd);

    /* An over-cap body is a failed request, never a truncated one.
     * EPROTO makes dispatch synthesise a JSON-RPC error for this
     * call, so the agent gets an answer instead of waiting on a
     * response that will never come. */
    if (rc == 0 && (body.json_overflow
                 || (body.is_sse && body.sse.overflow))) {
        rc    = -1;
        errno = EPROTO;
    }

    /* A POST has one outcome. An event stream can deliver events and
     * then fail (dropped before the final chunk, read past the
     * deadline, an oversized later event). Returning the failure with
     * those events still queued gave the agent two answers: the
     * synthesised error, then the real result.
     *
     * If the answer to this request already arrived whole, the
     * request succeeded: deliver it and report success. The error
     * would be false, and would invite the agent to repeat a tool
     * call the backend has already carried out. Otherwise the request
     * failed, and nothing it queued is delivered: the error is the one
     * answer. */
    int stream_failed = (rc != 0);
    if (stream_failed && body.emitted > 0) {
        int saved = errno;
        char idbuf[80];
        describe_request_id(body_bytes, body_len, idbuf, sizeof(idbuf));
        if (msg_queue_has_response_to(&h->queue, mark, body_bytes, body_len)) {
            log_warn("http: response stream for request %s failed after "
                     "the answer arrived (%s); delivering the answer",
                     idbuf, strerror(saved));
            rc = 0;
        } else {
            log_warn("http: response stream for request %s failed before "
                     "the answer arrived; discarding %d message(s) it "
                     "delivered", idbuf, body.emitted);
            msg_queue_truncate(&h->queue, mark);
            errno = saved;
        }
    }

    if (rc == 0 && !body.is_sse && body.json_len > 0) {
        /* Plain JSON response: a single MCP message. Strip any
         * trailing newline (mcp_reader_pop expects the body without
         * framing) though JSON usually has none. */
        size_t m = body.json_len;
        while (m > 0 && (body.json_buf[m-1] == '\n'
                      || body.json_buf[m-1] == '\r')) {
            m--;
        }
        http_enqueue(h, body.json_buf, m);
        body.emitted++;
    }
    /* A data line closed by EOF never sees the blank line the parser
     * uses as an event terminator. Flush it once. An event that
     * already ended on a blank line has data_len 0, so this does not
     * deliver it twice. Overflow is already EPROTO and is not flushed
     * (🎯T53).
     *
     * Only for a stream that ended cleanly. A stream that failed and
     * is reported as success because its answer had arrived
     * (stream_failed with rc 0) was cut at an arbitrary byte: its
     * unfinished last event is not a message, and is dropped. */
    if (rc == 0 && !stream_failed && body.is_sse && body.sse.data_len > 0
        && !body.sse.overflow) {
        sse_to_queue(&body, body.sse.data, body.sse.data_len);
        body.sse.data_len = 0;
    }
    /* The errno of a failed request survives the cleanup below. */
    int rc_errno = errno;
    if (body.is_sse) {
        sse_parser_free(&body.sse);
    }
    free(body.json_buf);

    /* A request that produced no JSON-RPC message (an empty 202 is
     * the usual shape) must not look like success. The id was
     * already counted, and nothing will ever decrement it.
     * Notifications are allowed to complete with an empty 202. */
    if (rc == 0 && body.emitted == 0) {
        struct mcp_msg req = {0};
        int is_request = 0;
        if (body_bytes != NULL
            && mcp_msg_parse((const char *)body_bytes, body_len, &req)
                   == MCP_PARSE_OK) {
            is_request = (req.kind == MCP_KIND_REQUEST);
        }
        mcp_msg_free(&req);
        if (is_request) {
            log_error("http: 2xx response carried no JSON-RPC message");
            errno = EPROTO;
            return -1;
        }
    }
    if (rc != 0) {
        errno = rc_errno;
    }
    return rc;
}

static int http_start(void *vself) {
    struct http_self *h = vself;
    if (h->started) {
        errno = EALREADY;
        return -1;
    }
    if (pipe(h->wake_fds) != 0) {
        log_error("http_start: pipe: %s", strerror(errno));
        return -1;
    }
    /* Non-blocking on the read end so pump() can drain safely. */
    int flags = fcntl(h->wake_fds[0], F_GETFL, 0);
    if (flags >= 0) {
        fcntl(h->wake_fds[0], F_SETFL, flags | O_NONBLOCK);
    }
    h->started = 1;
    free(h->session_id);
    h->session_id = NULL;
    log_debug("http_start: target=%s", h->url_display);
    return 0;
}

static int http_stop(void *vself) {
    struct http_self *h = vself;
    if (h->wake_fds[0] >= 0) { close(h->wake_fds[0]); h->wake_fds[0] = -1; }
    if (h->wake_fds[1] >= 0) { close(h->wake_fds[1]); h->wake_fds[1] = -1; }
    msg_queue_clear(&h->queue);
    h->started = 0;
    free(h->session_id);
    h->session_id = NULL;
    return 0;
}

static int http_poll_fd(void *vself) {
    struct http_self *h = vself;
    return h->wake_fds[0];
}

/* Drain the wake byte(s) from the pipe so poll() doesn't spin
 * trivially on an empty queue next iteration. */
static void drain_wake(struct http_self *h) {
    if (h->wake_fds[0] < 0) return;
    char buf[64];
    for (;;) {
        ssize_t r = read(h->wake_fds[0], buf, sizeof(buf));
        if (r > 0) continue;
        break; /* EAGAIN or EOF — both mean nothing more to drain. */
    }
}

static int http_pump(void *vself,
                     transport_on_message on_msg, void *ctx) {
    struct http_self *h = vself;
    drain_wake(h);
    for (;;) {
        struct msg_node *node = msg_queue_pop(&h->queue);
        if (node == NULL) break;
        if (on_msg != NULL) {
            on_msg(ctx, node->bytes, node->len);
        }
        free(node);
    }
    return 0;
}

/* The errno a failed send reports, from the errno the failure raised.
 *
 * A POST opens its own connection, so no failure of one POST makes the
 * transport unusable, and the caller must never treat one as the end
 * of the session. The caller can only tell by errno, so every failure
 * is reported as one of the six the caller handles (transport_http.h).
 * Anything else, such as ECONNRESET or EPIPE from a peer that reset
 * the connection, or EMFILE from socket(), becomes ECONNABORTED: this
 * request failed, try the next one. ECONNRESET used to pass through,
 * and the wrapper exited with the request unanswered. */
static int http_send_errno(int raw) {
    switch (raw) {
    case ESTALE:
    case ETIMEDOUT:
    case EPROTO:
    case ECONNABORTED:
    case ECONNREFUSED:
        return raw;
    case EINTR:
        /* Only as "shutdown was requested". */
        return mcpbridge_shutdown_requested() ? EINTR : ECONNABORTED;
    case EMSGSIZE:
        /* Response headers past the cap: a malformed response. */
        return EPROTO;
    default:
        return ECONNABORTED;
    }
}

static int http_send(void *vself, const void *bytes, size_t n) {
    struct http_self *h = vself;
    if (!h->started) {
        errno = EBADF;
        return -1;
    }
    /* Strip a single trailing newline: the wrapper frames outbound
     * messages with a newline (matching the stdio contract), but
     * HTTP bodies carry no framing. */
    size_t body_len = n;
    const char *body = bytes;
    if (body_len > 0 && body[body_len-1] == '\n') {
        body_len--;
    }
    int rc = http_post_once(h, body, body_len);
    if (rc != 0) {
        int raw = errno;
        int mapped = http_send_errno(raw);
        if (mapped != raw) {
            log_warn("http: request failed (%s); reporting it as a failed "
                     "request (%s)", strerror(raw), strerror(mapped));
        }
        errno = mapped;
    }
    return rc;
}

static void http_destroy(void *vself) {
    struct http_self *h = vself;
    if (h == NULL) return;
    http_stop(h);
    for (int i = 0; i < h->extra_count; i++) {
        free(h->extra[i].name);
        free(h->extra[i].value);
        free(h->extra[i].file);
    }
    free(h->extra);
    free(h->url_display);
    free(h);
}

static const struct transport_ops http_ops = {
    .start   = http_start,
    .stop    = http_stop,
    .poll_fd = http_poll_fd,
    .pump    = http_pump,
    .send    = http_send,
    .destroy = http_destroy,
};

/* =============================================================
 * Public constructor
 * ============================================================= */

struct transport *transport_http_new(const char *url) {
    if (url == NULL) {
        errno = EINVAL;
        return NULL;
    }
    struct http_self *h = xcalloc(1, sizeof(*h));
    /* The same parser config.c validates with. The reason is logged
     * without the URL, which may hold a credential. */
    const char *why = mcpb_url_parse(url, &h->url);
    if (why != NULL) {
        log_error("http_url: %s", why);
        free(h);
        errno = EINVAL;
        return NULL;
    }
    h->url_display = mcpb_url_display(&h->url);
    h->wake_fds[0] = -1;
    h->wake_fds[1] = -1;
    /* Default: no per-call timeout. The wrapper sets the configured
     * value via transport_http_set_call_timeout right after
     * construction. Tests that build a transport without going
     * through main.c get the "retry forever" behaviour, which keeps
     * unit tests deterministic — they do not exercise outage paths. */
    h->call_timeout_ms = 0;

    struct transport *t = xcalloc(1, sizeof(*t));
    t->ops  = &http_ops;
    t->self = h;
    return t;
}

void transport_http_set_call_timeout(struct transport *t, int timeout_ms) {
    if (t == NULL || t->ops != &http_ops) {
        return;
    }
    struct http_self *h = t->self;
    if (timeout_ms < 0) timeout_ms = 0;
    h->call_timeout_ms = timeout_ms;
}

void transport_http_set_headers(struct transport *t,
                                const struct transport_http_header *hdrs,
                                int n) {
    if (t == NULL || t->ops != &http_ops) {
        return;
    }
    struct http_self *h = t->self;
    for (int i = 0; i < h->extra_count; i++) {
        free(h->extra[i].name);
        free(h->extra[i].value);
        free(h->extra[i].file);
    }
    free(h->extra);
    h->extra = n > 0 ? xcalloc((size_t)n, sizeof(*h->extra)) : NULL;
    h->extra_count = n > 0 ? n : 0;
    for (int i = 0; i < h->extra_count; i++) {
        h->extra[i].name  = xstrdup(hdrs[i].name);
        h->extra[i].value = hdrs[i].value != NULL ? xstrdup(hdrs[i].value) : NULL;
        h->extra[i].file  = hdrs[i].file  != NULL ? xstrdup(hdrs[i].file)  : NULL;
    }
}

const char *transport_http_last_error(const struct transport *t) {
    if (t == NULL || t->ops != &http_ops) {
        return NULL;
    }
    const struct http_self *h = t->self;
    return h->last_error[0] != '\0' ? h->last_error : NULL;
}
