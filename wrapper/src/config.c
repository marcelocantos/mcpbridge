/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

#include "config.h"

#include "strict_json.h"
#include "url.h"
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
    /* Read at most one byte past the cap: that byte is how a file of
     * exactly CONFIG_FILE_MAX bytes (accepted) is told from a longer
     * one (refused). The daemon's readRegularFile draws the same line. */
    size_t cap = 4096;
    size_t len = 0;
    char *buf = xmalloc(cap + 1);
    for (;;) {
        if (len == cap) {
            cap *= 2;
            if (cap > CONFIG_FILE_MAX + 1) {
                cap = CONFIG_FILE_MAX + 1;
            }
            buf = xrealloc(buf, cap + 1);
        }
        ssize_t r = read(fd, buf + len, cap - len);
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
        if (len > CONFIG_FILE_MAX) {
            fprintf(stderr, "mcpbridge: %s: larger than %d bytes\n",
                    path, CONFIG_FILE_MAX);
            free(buf);
            close(fd);
            return NULL;
        }
    }
    close(fd);
    buf[len] = '\0';
    *len_out = len;
    return buf;
}

/* ---------- Document-level shape checks ---------- */

/* The byte-level rules live in strict_json.c; what is left here needs
 * the parsed tree. */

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

/* ---------- Field table ---------- */

/* Every field the schema defines, with its JSON type. Mirrors
 * knownFields in daemon/internal/config/config.go. Two rules follow
 * from the table and hold for every field, on both sides:
 *
 *   - a field that is present and not null must have exactly this
 *     type, whether or not the chosen backend uses it;
 *   - a key that differs from a field name only in letter case is
 *     refused. Keys are matched exactly, so "URL" would otherwise be
 *     an unknown key, silently ignored.
 *
 * Any other unknown key is ignored. */
enum field_type {
    FIELD_INT,
    FIELD_STRING,
    FIELD_STRING_ARRAY,
    FIELD_STRING_MAP,
};

static const struct {
    const char     *key;
    enum field_type type;
    const char     *type_name;
} known_fields[] = {
    { "schema",               FIELD_INT,          "an integer" },
    { "name",                 FIELD_STRING,       "a string" },
    { "command",              FIELD_STRING,       "a string" },
    { "args",                 FIELD_STRING_ARRAY, "an array of strings" },
    { "url",                  FIELD_STRING,       "a string" },
    { "tool_call_timeout_ms", FIELD_INT,          "an integer" },
    { "headers",              FIELD_STRING_MAP,   "an object of header name to string" },
    { "headers_from_file",    FIELD_STRING_MAP,   "an object of header name to string" },
};

/* ASCII-only case-insensitive equality; never locale-dependent. */
static int ascii_ci_eq(const char *a, const char *b) {
    for (; *a != '\0' && *b != '\0'; a++, b++) {
        unsigned char ca = (unsigned char)*a;
        unsigned char cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) {
            return 0;
        }
    }
    return *a == '\0' && *b == '\0';
}

static int all_children_are_strings(const cJSON *node) {
    for (const cJSON *child = node->child; child != NULL; child = child->next) {
        if (!cJSON_IsString(child)) {
            return 0;
        }
    }
    return 1;
}

static int field_type_ok(const cJSON *v, enum field_type type) {
    switch (type) {
    case FIELD_INT:
        /* strict_json_check has already refused every number that is
         * not a plain integer. */
        return cJSON_IsNumber(v);
    case FIELD_STRING:
        return cJSON_IsString(v);
    case FIELD_STRING_ARRAY:
        return cJSON_IsArray(v) && all_children_are_strings(v);
    case FIELD_STRING_MAP:
        return cJSON_IsObject(v) && all_children_are_strings(v);
    }
    return 0;
}

/* Apply the two table rules to the top-level object. Returns 1 if it
 * passes, 0 after writing a message to stderr. */
static int fields_ok(const cJSON *root, const char *path) {
    for (const cJSON *child = root->child; child != NULL; child = child->next) {
        const char *key = child->string != NULL ? child->string : "";
        for (size_t i = 0; i < array_len(known_fields); i++) {
            if (strcmp(key, known_fields[i].key) == 0) {
                if (!cJSON_IsNull(child) &&
                    !field_type_ok(child, known_fields[i].type)) {
                    fprintf(stderr, "mcpbridge: %s: \"%s\" must be %s\n",
                            path, known_fields[i].key, known_fields[i].type_name);
                    return 0;
                }
            } else if (ascii_ci_eq(key, known_fields[i].key)) {
                fprintf(stderr,
                        "mcpbridge: %s: a key differs from \"%s\" only in letter case; "
                        "keys are case-sensitive\n",
                        path, known_fields[i].key);
                return 0;
            }
        }
    }
    return 1;
}

/* A field's value, or NULL when it is absent or null. Call only after
 * fields_ok: the value then has the table's type. */
static cJSON *field(const cJSON *root, const char *key) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(root, key);
    return (v == NULL || cJSON_IsNull(v)) ? NULL : v;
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
    cJSON *obj = field(root, key);
    if (obj == NULL) {
        return 1;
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
        if (item->valuestring[0] == '\0') {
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
    free(c->url_display);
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
    /* Refuse anything outside the strict subset before cJSON sees it.
     * cJSON alone would stop at a NUL, skip any byte below 0x21
     * between tokens, read `02` and `2.9` as the integer 2, and keep a
     * lone surrogate or invalid UTF-8 — each a place the daemon's
     * parser answers differently. */
    const char *why = strict_json_check(body, body_len);
    if (why != NULL) {
        fprintf(stderr, "mcpbridge: %s: %s\n", path, why);
        free(body);
        return NULL;
    }
    cJSON *root = cJSON_ParseWithOpts(body, NULL, 1);
    free(body);
    if (root == NULL || !cJSON_IsObject(root)) {
        fprintf(stderr, "mcpbridge: %s: invalid JSON\n", path);
        cJSON_Delete(root);
        return NULL;
    }

    const char *dup_key = NULL;
    if (!no_duplicate_keys(root, &dup_key)) {
        fprintf(stderr, "mcpbridge: %s: a key appears more than once in one object\n",
                path);
        cJSON_Delete(root);
        return NULL;
    }
    if (!fields_ok(root, path)) {
        cJSON_Delete(root);
        return NULL;
    }

    struct config *c = xcalloc(1, sizeof(*c));
    c->source_path = xstrdup(path);
    c->tool_call_timeout_ms = CONFIG_DEFAULT_TOOL_CALL_TIMEOUT_MS;

    /* fields_ok has checked the type of every field that is present,
     * so from here a field is either absent (or null) or well typed. */
    cJSON *schema = field(root, "schema");
    if (schema == NULL) {
        fprintf(stderr, "mcpbridge: %s: missing required field \"schema\"\n", path);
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

    cJSON *name = field(root, "name");
    if (name == NULL || name->valuestring[0] == '\0') {
        fprintf(stderr, "mcpbridge: %s: missing or empty \"name\"\n", path);
        goto fail;
    }
    c->name = xstrdup(name->valuestring);

    cJSON *timeout = field(root, "tool_call_timeout_ms");
    if (timeout != NULL) {
        if (timeout->valueint < 0) {
            fprintf(stderr,
                    "mcpbridge: %s: \"tool_call_timeout_ms\" must be a non-negative integer\n",
                    path);
            goto fail;
        }
        c->tool_call_timeout_ms = timeout->valueint;
    }

    cJSON *cmd = field(root, "command");
    cJSON *url = field(root, "url");
    int has_cmd = cmd != NULL && cmd->valuestring[0] != '\0';
    int has_url = url != NULL && url->valuestring[0] != '\0';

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

        /* Build args[]: args[0] is basename of command, then the
         * entries of the JSON args array. Terminated by NULL for
         * execvp convention. */
        cJSON *args_arr = field(root, "args");
        int nargs = args_arr != NULL ? cJSON_GetArraySize(args_arr) : 0;
        c->args = xcalloc((size_t)nargs + 2, sizeof(char *));
        c->args[0] = basename_dup(c->command);
        for (int i = 0; i < nargs; i++) {
            c->args[1 + i] = xstrdup(cJSON_GetArrayItem(args_arr, i)->valuestring);
        }
        c->args[1 + nargs] = NULL;
        c->args_count = 1 + nargs;
    } else {
        c->backend = CONFIG_BACKEND_HTTP;
        /* The same parser the transport uses, so an accepted URL is a
         * usable one. The message carries the reason only: a refused
         * URL may hold a credential. */
        struct mcpb_url parsed;
        const char *url_why = mcpb_url_parse(url->valuestring, &parsed);
        if (url_why != NULL) {
            fprintf(stderr, "mcpbridge: %s: %s\n", path, url_why);
            goto fail;
        }
        c->url = xstrdup(url->valuestring);
        c->url_display = mcpb_url_display(&parsed);
        if (!load_headers(c, root, "headers", 0, path) ||
            !load_headers(c, root, "headers_from_file", 1, path)) {
            goto fail;
        }
    }
    if (has_cmd) {
        static const char *const http_only[] = {"headers", "headers_from_file"};
        for (size_t i = 0; i < array_len(http_only); i++) {
            if (field(root, http_only[i]) != NULL) {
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
