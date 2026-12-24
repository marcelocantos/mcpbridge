/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

#ifndef MCPBRIDGE_TRANSPORT_HTTP_H
#define MCPBRIDGE_TRANSPORT_HTTP_H

/* HTTP transport: speak MCP Streamable HTTP against a localhost
 * endpoint (POST + per-POST SSE responses). Intended for wrapping
 * MCP servers that listen on http://localhost:PORT/mcp rather than
 * on stdio.
 *
 * Scope for v1 (🎯T3.2):
 *   - Plain `http://` to localhost/127.0.0.1/::1 only. https and
 *     remote hosts are rejected at construction.
 *   - POST-only. Every outbound MCP message is sent as a POST; the
 *     response body may be plain application/json (single reply) or
 *     text/event-stream (one or more events streamed before the
 *     server closes the connection). Both shapes are parsed and
 *     their inbound messages routed to pump()'s callback.
 *   - NO standing GET SSE stream for server-initiated notifications.
 *     Unsolicited server pushes outside of a POST response will be
 *     missed — acceptable for v1 because session continuity across
 *     upgrades does not depend on them.
 *   - MCP-Session-Id assigned by the server on the initialize
 *     response is captured from the headers and echoed on every
 *     subsequent request.
 *   - MCP-Protocol-Version header is sent on every request.
 *
 * The transport is single-threaded. An internal self-pipe is the
 * stable poll_fd exposed to the event loop; send() writes one byte
 * to it whenever it queues inbound messages so the next poll()
 * wakes the loop and pump() drains the queue. */

#include "transport.h"

/* A failed send() sets errno to one of exactly these, and to nothing
 * else once the transport is started:
 *
 *   ESTALE        the upstream refused the session id (a 4xx with a
 *                 session in use); the id has been dropped.
 *   ETIMEDOUT     the upstream was unreachable, or silent, past the
 *                 call timeout.
 *   EINTR         a shutdown signal arrived mid-request.
 *   ECONNREFUSED  the connection was refused (no call timeout set).
 *   EPROTO        the request cannot be made or the response is not
 *                 usable: an unreadable header file, a non-2xx status,
 *                 malformed or oversized framing, no JSON-RPC message.
 *   ECONNABORTED  the connection failed in any other way: closed or
 *                 reset before the response was complete, or a local
 *                 socket error.
 *
 * None of them means the transport is broken: each POST opens its own
 * connection, so the next send may succeed. Only EBADF, from a send on
 * a transport that was never started, is outside this list. */

/* Create an HTTP transport for the given URL. Must be of the form
 * `http://host[:port]/path` where host is localhost / 127.0.0.1 /
 * [::1]. Scheme, host, and port are rejected otherwise; errno is
 * set to EINVAL and NULL is returned.
 *
 * The URL is copied — the caller can free its input after the call.
 * Must be started with transport_start() before any I/O.
 * Free with transport_destroy(). */
struct transport *transport_http_new(const char *url);

/* Set the per-tool-call timeout (milliseconds). Bounds how long any
 * single send() may wait for the upstream — including any retry
 * loop triggered by transient connect failures. 0 means "no timeout"
 * (retry indefinitely). Default 300000 (5 minutes). See 🎯T7.1.
 *
 * Safe to call before or after transport_start. The new timeout
 * takes effect on the next send. */
void transport_http_set_call_timeout(struct transport *t, int timeout_ms);

/* One extra request header. Exactly one of `value` (literal) and
 * `file` is non-NULL. A `file` header takes its value from the
 * contents of that file, read afresh before every request (so a
 * rotated credential is picked up without a restart); leading and
 * trailing whitespace is trimmed, and the value is never logged or
 * echoed in an error. */
struct transport_http_header {
    const char *name;
    const char *value;
    const char *file;
};

/* Copy `n` extra headers onto every request. Replaces any earlier
 * set. Names must already be validated (config.c does so). */
void transport_http_set_headers(struct transport *t,
                                const struct transport_http_header *hdrs,
                                int n);

/* Why the most recent send() failed with a cause worth showing the
 * agent (an unreadable header file, a non-2xx status), or NULL. Valid
 * until the next send(). Every word of it is the transport's own: it
 * never contains a header value, and never any text the upstream sent
 * (a reason phrase, a header, a body), which could be that value
 * echoed back. */
const char *transport_http_last_error(const struct transport *t);

#endif /* MCPBRIDGE_TRANSPORT_HTTP_H */
