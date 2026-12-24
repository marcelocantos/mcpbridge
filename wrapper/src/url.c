/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

#include "url.h"

#include "util.h"

#include <stdio.h>
#include <string.h>

/* Bytes a URL may never contain: everything up to and including space,
 * and DEL. The URL is copied into the HTTP request line, where a
 * space, CR, LF or other control byte would end or split the line. */
#define URL_BYTE_MAX_BANNED 0x20
#define URL_BYTE_DEL        0x7f

/* A TCP port is at most five digits. */
#define URL_PORT_MAX_DIGITS 5
#define URL_PORT_MAX        65535
#define URL_PORT_DEFAULT    80

const char *mcpb_url_parse(const char *url, struct mcpb_url *out) {
    if (url == NULL || out == NULL) {
        return "url is missing";
    }
    memset(out, 0, sizeof(*out));
    for (const unsigned char *b = (const unsigned char *)url; *b != '\0'; b++) {
        if (*b <= URL_BYTE_MAX_BANNED || *b == URL_BYTE_DEL) {
            return "url has a space or control byte";
        }
    }
    static const char scheme[] = "http://";
    if (strncmp(url, scheme, sizeof(scheme) - 1) != 0) {
        return "url scheme must be http (lower case); https and remote "
               "hosts are out of scope for v1";
    }
    const char *p = url + sizeof(scheme) - 1;

    /* Host: one of three exact spellings, then ':' (port), '/' (path)
     * or the end. Anything else — a userinfo, a bare query, a longer
     * name, brackets around a non-IPv6 host — is not a loopback host. */
    static const struct {
        const char *text;   /* as written in the URL */
        const char *host;   /* as connected to */
        int         ipv6;
    } hosts[] = {
        { "localhost", "localhost", 0 },
        { "127.0.0.1", "127.0.0.1", 0 },
        { "[::1]",     "::1",       1 },
    };
    const char *after = NULL;
    for (size_t i = 0; i < array_len(hosts); i++) {
        size_t n = strlen(hosts[i].text);
        if (strncmp(p, hosts[i].text, n) == 0 &&
            (p[n] == '\0' || p[n] == ':' || p[n] == '/')) {
            snprintf(out->host, sizeof(out->host), "%s", hosts[i].host);
            out->ipv6 = hosts[i].ipv6;
            after = p + n;
            break;
        }
    }
    if (after == NULL) {
        if (*p == '\0' || *p == ':' || *p == '/') {
            return "url missing host";
        }
        return "url host must be loopback: localhost, 127.0.0.1 or [::1]";
    }

    out->port = URL_PORT_DEFAULT;
    if (*after == ':') {
        const char *digits = after + 1;
        size_t nd = 0;
        long port = 0;
        while (digits[nd] >= '0' && digits[nd] <= '9' && nd <= URL_PORT_MAX_DIGITS) {
            port = port * 10 + (digits[nd] - '0');
            nd++;
        }
        if (nd == 0 || nd > URL_PORT_MAX_DIGITS || port < 1 || port > URL_PORT_MAX ||
            (digits[nd] != '\0' && digits[nd] != '/')) {
            return "url has an invalid port (1 to 65535)";
        }
        out->port = (int)port;
        after = digits + nd;
    }

    if (*after == '\0') {
        out->path[0] = '/';
        out->path[1] = '\0';
        return NULL;
    }
    size_t path_len = strlen(after);
    if (path_len > MCPB_URL_PATH_MAX) {
        return "url path is longer than 255 bytes";
    }
    memcpy(out->path, after, path_len + 1);
    return NULL;
}

char *mcpb_url_display(const struct mcpb_url *u) {
    size_t path_len = strcspn(u->path, "?#");
    int cut = u->path[path_len] != '\0';
    size_t cap = sizeof("http://[]:65535?<redacted>") + sizeof(u->host) + path_len;
    char *out = xmalloc(cap);
    snprintf(out, cap, "http://%s%s%s:%d%.*s%s",
             u->ipv6 ? "[" : "", u->host, u->ipv6 ? "]" : "", u->port,
             (int)path_len, u->path, cut ? "?<redacted>" : "");
    return out;
}

char *mcpb_url_display_str(const char *url) {
    struct mcpb_url u;
    if (mcpb_url_parse(url, &u) != NULL) {
        return xstrdup("<invalid url>");
    }
    return mcpb_url_display(&u);
}
