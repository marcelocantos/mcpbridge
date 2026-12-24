/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef MCPBRIDGE_URL_H
#define MCPBRIDGE_URL_H

/* The one backend-URL grammar on the wrapper side. The config
 * validator and the HTTP transport both call mcpb_url_parse, so a URL
 * the validator accepts is one the transport can use, by construction.
 * validateURL in daemon/internal/config mirrors it, and the shared
 * corpus in testdata/config-validation pins the two together.
 *
 *   url  = "http://" host [ ":" port ] [ path ]
 *   host = "localhost" | "127.0.0.1" | "[::1]"
 *   port = 1 to 5 digits, value 1..65535 (default 80)
 *   path = "/" then anything, query included; at most
 *          MCPB_URL_PATH_MAX bytes (default "/")
 *
 * No byte of the URL may be a space, a control byte or DEL. Brackets
 * are for the IPv6 literal only: "[127.0.0.1]" and "[localhost]" are
 * refused, and so is a bare "::1". */

#define MCPB_URL_PATH_MAX 255

struct mcpb_url {
    char host[16];  /* "localhost", "127.0.0.1" or "::1" (no brackets) */
    int  ipv6;      /* 1 when the host was the bracketed ::1 */
    int  port;
    char path[MCPB_URL_PATH_MAX + 1];  /* never empty; includes any query */
};

/* Parse `url` into `out`. Returns NULL on success, or a fixed reason
 * string on failure. The reason never contains any part of the URL: a
 * rejected URL may hold a credential (userinfo, a query token). */
const char *mcpb_url_parse(const char *url, struct mcpb_url *out);

/* The form of a parsed URL that may be logged or shown to the agent:
 * scheme, host, port and path, with any query or fragment replaced by
 * "?<redacted>". Caller frees. */
char *mcpb_url_display(const struct mcpb_url *u);

/* mcpb_url_display for a URL string; "<invalid url>" if it does not
 * parse. Caller frees. */
char *mcpb_url_display_str(const char *url);

#endif /* MCPBRIDGE_URL_H */
