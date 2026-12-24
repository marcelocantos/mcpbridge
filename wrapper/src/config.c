/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

#include "config.h"

#include "util.h"

#include <cJSON.h>

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* ---------- File slurp ---------- */

/* A config file is a few hundred bytes. The cap bounds memory when the
 * path names something unexpected (a device, an endless file). */
#define CONFIG_FILE_MAX (1024 * 1024)

/* Read the entire contents of `path` into a freshly allocated null-
 * terminated buffer, storing the byte count in *len_out. Only a
 * regular file is read: opening a FIFO, a device or a tty would block
 * or hang the wrapper before it could say why, so the open is
 * non-blocking and the type is checked on the descriptor itself.
 * Returns NULL on error after writing a message to stderr. */
static char *slurp(const char *path, size_t *len_out) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "mcpbridge: %s: %s\n", path, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        fprintf(stderr, "mcpbridge: %s: %s\n", path, strerror(errno));
        close(fd);
        return NULL;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "mcpbridge: %s: not a regular file\n", path);
        close(fd);
        return NULL;
    }
    size_t cap = 4096;
    size_t len = 0;
    char *buf = xmalloc(cap);
    for (;;) {
        if (len + 1 >= cap) {
            if (cap >= CONFIG_FILE_MAX) {
                fprintf(stderr, "mcpbridge: %s: larger than %d bytes\n",
                        path, CONFIG_FILE_MAX);
                free(buf);
                close(fd);
                return NULL;
            }
            cap *= 2;
            buf = xrealloc(buf, cap);
        }
        ssize_t r = read(fd, buf + len, cap - len - 1);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r < 0) {
            fprintf(stderr, "mcpbridge: %s: read: %s\n", path, strerror(errno));
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) {
            break;
        }
        len += (size_t)r;
    }
    close(fd);
    buf[len] = '\0';
    *len_out = len;
    return buf;
}

/* ---------- Document-level shape checks ---------- */

/* Reject a document with a \u0000 escape or a raw control byte
 * (below 0x20) inside a string. cJSON stores strings NUL-terminated,
 * so the first would be silently truncated where Go's decoder keeps
 * the byte, and cJSON accepts the second where Go's rejects it;
 * neither validator accepts either. Returns 1 if the text has none.
 * Mirrors stringBytesOK in daemon/internal/config/config.go. */
static int string_bytes_ok(const char *s) {
    int in_string = 0;
    for (; *s != '\0'; s++) {
        if (!in_string) {
            if (*s == '"') {
                in_string = 1;
            }
            continue;
        }
        if ((unsigned char)*s < 0x20) {
            return 0;
        }
        if (*s == '"') {
            in_string = 0;
        } else if (*s == '\\') {
            if (s[1] == 'u' && s[2] == '0' && s[3] == '0' &&
                s[4] == '0' && s[5] == '0') {
                return 0;
            }
            if (s[1] == '\0') {
                return 1;
            }
            s++;
        }
    }
    return 1;
}

static int cmp_keys(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* Reject an object that repeats a key, at any depth. cJSON keeps both
 * copies and answers lookups with the first; Go's decoder keeps the
 * last. With no duplicates there is one answer. Returns 1 if clean. */
static int no_duplicate_keys(const cJSON *node, const char **dup) {
    if (!cJSON_IsObject(node) && !cJSON_IsArray(node)) {
        return 1;
    }
    int n = cJSON_GetArraySize(node);
    const char **keys = NULL;
    if (cJSON_IsObject(node) && n > 1) {
        keys = xcalloc((size_t)n, sizeof(*keys));
    }
    int i = 0;
    int clean = 1;
    for (const cJSON *child = node->child; child != NULL && clean; child = child->next) {
        if (keys != NULL) {
            keys[i++] = child->string != NULL ? child->string : "";
        }
        clean = no_duplicate_keys(child, dup);
    }
    if (clean && keys != NULL) {
        qsort(keys, (size_t)n, sizeof(*keys), cmp_keys);
        for (int k = 1; k < n; k++) {
            if (strcmp(keys[k - 1], keys[k]) == 0) {
                *dup = keys[k];
                clean = 0;
                break;
            }
        }
    }
    free(keys);
    return clean;
}

/* ---------- Tilde expansion ---------- */

char *expand_tilde(const char *p) {
    if (p == NULL) {
        return NULL;
    }
    if (p[0] != '~') {
        return xstrdup(p);
    }
    /* Locate the segment terminator. */
    const char *slash = strchr(p, '/');
    size_t headlen = slash != NULL ? (size_t)(slash - p) : strlen(p);

    const char *home = NULL;
    if (headlen == 1) {
        /* Bare `~`. */
        home = getenv("HOME");
        if (home == NULL || home[0] == '\0') {
            struct passwd *pw = getpwuid(getuid());
            if (pw == NULL) {
                fprintf(stderr,
                        "mcpbridge: cannot resolve `~` (no $HOME, no passwd entry)\n");
                return NULL;
            }
            home = pw->pw_dir;
        }
    } else {
        /* `~user`. */
        char *uname = xmalloc(headlen);
        memcpy(uname, p + 1, headlen - 1);
        uname[headlen - 1] = '\0';
        struct passwd *pw = getpwnam(uname);
        if (pw == NULL) {
            fprintf(stderr, "mcpbridge: ~%s: no such user\n", uname);
            free(uname);
            return NULL;
        }
        home = pw->pw_dir;
        free(uname);
    }

    const char *tail = slash != NULL ? slash : "";
    size_t out_len = strlen(home) + strlen(tail) + 1;
    char *out = xmalloc(out_len);
    snprintf(out, out_len, "%s%s", home, tail);
    return out;
}

/* ---------- URL validation ---------- */

/* Bytes a URL may never contain: everything up to and including space,
 * and DEL. */
#define URL_BYTE_MAX_BANNED 0x20
#define URL_BYTE_DEL        0x7f

/* A TCP port is at most five digits. */
#define URL_PORT_MAX_DIGITS 5
#define URL_PORT_MAX        65535

/* Reject any url that isn't plain http:// to a loopback host. Returns
 * 1 if valid, 0 otherwise. On failure, writes a clear error to
 * stderr. */
static int validate_url(const char *url, const char *path) {
    /* The URL is copied into the HTTP request line. A space, CR, LF,
     * NUL or other control byte would end or split that line. */
    for (const unsigned char *p = (const unsigned char *)url; *p != '\0'; p++) {
        if (*p <= URL_BYTE_MAX_BANNED || *p == URL_BYTE_DEL) {
            fprintf(stderr,
                    "mcpbridge: %s: url has a space or control byte at offset %zu\n",
                    path, (size_t)((const char *)p - url));
            return 0;
        }
    }
    /* Scheme. */
    static const char http[] = "http://";
    if (strncmp(url, http, sizeof(http) - 1) != 0) {
        fprintf(stderr,
                "mcpbridge: %s: url scheme must be http (got %s); https and remote hosts are out of scope for v1\n",
                path, url);
        return 0;
    }
    const char *host_start = url + sizeof(http) - 1;
    const char *host_end;
    if (*host_start == '[') {
        /* RFC 3986 bracketed IPv6 literal: the host is everything
         * between the brackets, and colons inside it are part of the
         * address, not a port separator. Without this branch
         * `http://[::1]/mcp` tokenizes to the host "[" and is
         * rejected, while the daemon's url.Parse accepts it — the
         * exact split the shared corpus in
         * testdata/config-validation now pins down. */
        host_start++;
        host_end = host_start;
        while (*host_end != '\0' && *host_end != ']') {
            host_end++;
        }
        if (*host_end != ']') {
            fprintf(stderr, "mcpbridge: %s: url has an unterminated '[' in the host\n", path);
            return 0;
        }
        /* Only a port, a path, or end-of-string may follow the ']'. */
        char after = *(host_end + 1);
        if (after != '\0' && after != ':' && after != '/') {
            fprintf(stderr, "mcpbridge: %s: unexpected text after the bracketed host in %s\n",
                    path, url);
            return 0;
        }
    } else {
        /* Host runs until ':' (port), '/' (path), or end. */
        host_end = host_start;
        while (*host_end != '\0' && *host_end != ':' && *host_end != '/') {
            host_end++;
        }
    }
    size_t host_len = (size_t)(host_end - host_start);
    if (host_len == 0) {
        fprintf(stderr, "mcpbridge: %s: url missing host\n", path);
        return 0;
    }
    int ok = 0;
    if (host_len == strlen("localhost") &&
        memcmp(host_start, "localhost", host_len) == 0) {
        ok = 1;
    } else if (host_len == strlen("127.0.0.1") &&
               memcmp(host_start, "127.0.0.1", host_len) == 0) {
        ok = 1;
    } else if (host_len == strlen("::1") &&
               memcmp(host_start, "::1", host_len) == 0) {
        ok = 1;
    }
    if (!ok) {
        char host[64];
        size_t copy = host_len < sizeof(host) - 1 ? host_len : sizeof(host) - 1;
        memcpy(host, host_start, copy);
        host[copy] = '\0';
        fprintf(stderr,
                "mcpbridge: %s: url host must be loopback (localhost / 127.0.0.1 / ::1); got %s\n",
                path, host);
        return 0;
    }

    /* Port, when present: one to five digits, 1..65535. `after` is the
     * text following the host. */
    const char *after = (*(url + sizeof(http) - 1) == '[') ? host_end + 1 : host_end;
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
            fprintf(stderr, "mcpbridge: %s: url has an invalid port\n", path);
            return 0;
        }
    }
    return 1;
}

/* ---------- Extra request headers ---------- */

/* Headers the transport writes itself; a config may not override them. */
static const char *const reserved_headers[] = {
    "host", "content-length", "content-type", "accept", "connection",
    "transfer-encoding", "mcp-session-id", "mcp-protocol-version",
    /* Framing and hop-by-hop headers: they change how the upstream
     * reads the request, so a config may not set them. */
    "expect", "upgrade", "te", "trailer", "content-encoding",
};

static int header_name_ok(const char *n) {
    if (n[0] == '\0') {
        return 0;
    }
    for (const char *p = n; *p != '\0'; p++) {
        unsigned char ch = (unsigned char)*p;
        if (!((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= 'a' && ch <= 'z') || strchr("!#$%&'*+-.^_`|~", ch) != NULL)) {
            return 0;
        }
    }
    return 1;
}

static int header_value_ok(const char *v) {
    for (const char *p = v; *p != '\0'; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch < 0x20 || ch > 0x7e) {
            return 0;
        }
    }
    return 1;
}

static int header_taken(const struct config *c, const char *name) {
    for (int i = 0; i < c->headers_count; i++) {
        if (strcasecmp(c->headers[i].name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Parse one of the two header objects ("headers" holds literal values,
 * "headers_from_file" holds file paths) into c->headers. Returns 1 on
 * success, 0 after writing a message to stderr. Error messages name
 * the header and the key, never a value. */
static int load_headers(struct config *c, cJSON *root, const char *key,
                        int from_file, const char *path) {
    cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, key);
    if (obj == NULL || cJSON_IsNull(obj)) {
        return 1;
    }
    if (!cJSON_IsObject(obj)) {
        fprintf(stderr, "mcpbridge: %s: \"%s\" must be an object of header name to string\n",
                path, key);
        return 0;
    }
    cJSON *item;
    cJSON_ArrayForEach(item, obj) {
        const char *name = item->string;
        if (name == NULL || !header_name_ok(name)) {
            fprintf(stderr, "mcpbridge: %s: \"%s\": invalid header name\n", path, key);
            return 0;
        }
        for (size_t i = 0; i < array_len(reserved_headers); i++) {
            if (strcasecmp(name, reserved_headers[i]) == 0) {
                fprintf(stderr, "mcpbridge: %s: \"%s\": header %s is set by mcpbridge and cannot be overridden\n",
                        path, key, name);
                return 0;
            }
        }
        if (header_taken(c, name)) {
            fprintf(stderr, "mcpbridge: %s: header %s is configured more than once\n", path, name);
            return 0;
        }
        if (!cJSON_IsString(item) || item->valuestring[0] == '\0') {
            fprintf(stderr, "mcpbridge: %s: \"%s\": header %s must be a non-empty string\n",
                    path, key, name);
            return 0;
        }
        struct config_header h = {0};
        h.name = xstrdup(name);
        if (from_file) {
            h.file = expand_tilde(item->valuestring);
            if (h.file == NULL) {
                free(h.name);
                return 0;
            }
            /* A relative path would be read from whatever directory the
             * agent session happens to run in, so a file planted there
             * would supply the credential. */
            if (h.file[0] != '/') {
                fprintf(stderr,
                        "mcpbridge: %s: \"%s\": header %s: the path must be absolute (or start with ~) after expansion\n",
                        path, key, name);
                free(h.file);
                free(h.name);
                return 0;
            }
        } else {
            if (!header_value_ok(item->valuestring)) {
                fprintf(stderr, "mcpbridge: %s: \"%s\": header %s has a byte outside printable ASCII\n",
                        path, key, name);
                free(h.name);
                return 0;
            }
            h.value = xstrdup(item->valuestring);
        }
        c->headers = xrealloc(c->headers,
                              (size_t)(c->headers_count + 1) * sizeof(*c->headers));
        c->headers[c->headers_count++] = h;
    }
    return 1;
}

/* ---------- Loader ---------- */

static const char migration_hint_v1[] =
    "Schema v1 is no longer supported. Migrate by:\n"
    "  - Setting \"schema\": 2\n"
    "  - Adding \"command\": \"/path/to/binary\" and optional \"args\": [...]\n"
    "    for stdio servers, or \"url\": \"http://localhost:PORT/path\" for HTTP.\n"
    "See docs/config-schema.md.";

void config_free(struct config *c) {
    if (c == NULL) {
        return;
    }
    free(c->name);
    free(c->command);
    if (c->args != NULL) {
        for (int i = 0; c->args[i] != NULL; i++) {
            free(c->args[i]);
        }
        free(c->args);
    }
    free(c->url);
    for (int i = 0; i < c->headers_count; i++) {
        free(c->headers[i].name);
        free(c->headers[i].value);
        free(c->headers[i].file);
    }
    free(c->headers);
    free(c->source_path);
    free(c);
}

/* basename helper that doesn't mutate its argument and returns a
 * freshly-allocated string. */
static char *basename_dup(const char *path) {
    const char *slash = strrchr(path, '/');
    return xstrdup(slash != NULL ? slash + 1 : path);
}

struct config *config_load(const char *path) {
    size_t body_len = 0;
    char *body = slurp(path, &body_len);
    if (body == NULL) {
        return NULL;
    }
    /* A raw NUL would end the C string and hide whatever follows it,
     * where Go's decoder rejects the file. */
    if (memchr(body, '\0', body_len) != NULL) {
        fprintf(stderr, "mcpbridge: %s: contains a NUL byte\n", path);
        free(body);
        return NULL;
    }
    if (!string_bytes_ok(body)) {
        fprintf(stderr, "mcpbridge: %s: a string holds a NUL escape or a raw control byte\n", path);
        free(body);
        return NULL;
    }

    /* Require the document to be the whole file: cJSON_Parse alone
     * ignores anything after the first value, which Go rejects. */
    cJSON *root = cJSON_ParseWithOpts(body, NULL, 1);
    if (root == NULL) {
        const char *err = cJSON_GetErrorPtr();
        fprintf(stderr, "mcpbridge: %s: invalid JSON%s%s\n",
                path,
                err != NULL ? ": near " : "",
                err != NULL ? err : "");
        free(body);
        return NULL;
    }
    free(body);

    const char *dup_key = NULL;
    if (!no_duplicate_keys(root, &dup_key)) {
        fprintf(stderr, "mcpbridge: %s: key \"%s\" appears more than once in one object\n",
                path, dup_key);
        cJSON_Delete(root);
        return NULL;
    }

    struct config *c = xcalloc(1, sizeof(*c));
    c->source_path = xstrdup(path);
    c->tool_call_timeout_ms = CONFIG_DEFAULT_TOOL_CALL_TIMEOUT_MS;

    cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schema");
    if (!cJSON_IsNumber(schema)) {
        fprintf(stderr, "mcpbridge: %s: missing or non-numeric \"schema\"\n", path);
        goto fail;
    }
    int schema_n = schema->valueint;
    if (schema_n == 1) {
        fprintf(stderr, "mcpbridge: %s: schema v1 is not supported.\n%s\n",
                path, migration_hint_v1);
        goto fail;
    }
    if (schema_n != 2) {
        fprintf(stderr, "mcpbridge: %s: unsupported schema version %d (this build speaks 2)\n",
                path, schema_n);
        goto fail;
    }

    cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
    if (!cJSON_IsString(name) || name->valuestring[0] == '\0') {
        fprintf(stderr, "mcpbridge: %s: missing or empty \"name\"\n", path);
        goto fail;
    }
    c->name = xstrdup(name->valuestring);

    cJSON *timeout = cJSON_GetObjectItemCaseSensitive(
        root, "tool_call_timeout_ms");
    if (timeout != NULL && !cJSON_IsNull(timeout)) {
        if (!cJSON_IsNumber(timeout) || timeout->valueint < 0) {
            fprintf(stderr,
                    "mcpbridge: %s: \"tool_call_timeout_ms\" must be a non-negative integer\n",
                    path);
            goto fail;
        }
        c->tool_call_timeout_ms = timeout->valueint;
    }

    cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON *url = cJSON_GetObjectItemCaseSensitive(root, "url");
    int has_cmd = cJSON_IsString(cmd) && cmd->valuestring[0] != '\0';
    int has_url = cJSON_IsString(url) && url->valuestring[0] != '\0';

    if (has_cmd && has_url) {
        fprintf(stderr,
                "mcpbridge: %s: \"command\" and \"url\" are mutually exclusive\n",
                path);
        goto fail;
    }
    if (!has_cmd && !has_url) {
        fprintf(stderr,
                "mcpbridge: %s: exactly one of \"command\" or \"url\" is required\n",
                path);
        goto fail;
    }

    if (has_cmd) {
        c->backend = CONFIG_BACKEND_STDIO;
        c->command = expand_tilde(cmd->valuestring);
        if (c->command == NULL) {
            goto fail;
        }

        /* Build args[]: args[0] is basename of command, then any
         * entries from the JSON args array (which must be strings).
         * Terminated by NULL for execvp convention. */
        cJSON *args_arr = cJSON_GetObjectItemCaseSensitive(root, "args");
        int nargs = 0;
        if (cJSON_IsArray(args_arr)) {
            nargs = cJSON_GetArraySize(args_arr);
        } else if (args_arr != NULL && !cJSON_IsNull(args_arr)) {
            fprintf(stderr, "mcpbridge: %s: \"args\" must be an array of strings\n",
                    path);
            goto fail;
        }
        c->args = xcalloc((size_t)nargs + 2, sizeof(char *));
        c->args[0] = basename_dup(c->command);
        for (int i = 0; i < nargs; i++) {
            cJSON *item = cJSON_GetArrayItem(args_arr, i);
            if (!cJSON_IsString(item)) {
                fprintf(stderr, "mcpbridge: %s: \"args\"[%d] is not a string\n",
                        path, i);
                goto fail;
            }
            c->args[1 + i] = xstrdup(item->valuestring);
        }
        c->args[1 + nargs] = NULL;
        c->args_count = 1 + nargs;
    } else {
        c->backend = CONFIG_BACKEND_HTTP;
        if (!validate_url(url->valuestring, path)) {
            goto fail;
        }
        c->url = xstrdup(url->valuestring);
        if (!load_headers(c, root, "headers", 0, path) ||
            !load_headers(c, root, "headers_from_file", 1, path)) {
            goto fail;
        }
    }
    if (has_cmd) {
        static const char *const http_only[] = {"headers", "headers_from_file"};
        for (size_t i = 0; i < array_len(http_only); i++) {
            cJSON *o = cJSON_GetObjectItemCaseSensitive(root, http_only[i]);
            if (o != NULL && !cJSON_IsNull(o)) {
                fprintf(stderr, "mcpbridge: %s: \"%s\" applies only to a \"url\" backend\n",
                        path, http_only[i]);
                goto fail;
            }
        }
    }

    cJSON_Delete(root);
    return c;

fail:
    cJSON_Delete(root);
    config_free(c);
    return NULL;
}
