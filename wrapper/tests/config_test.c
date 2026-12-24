/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

/* Shared config-validation corpus, wrapper side.
 *
 * The wrapper (src/config.c) and the daemon (daemon/internal/config)
 * are two independent implementations of one schema. Nothing in the
 * build used to force them to agree, and they had already drifted:
 * the daemon accepted `http://[::1]/mcp`, the wrapper refused to
 * start on it.
 *
 * ../testdata/config-validation/cases.json is the single verdict
 * table. This test and daemon/internal/config/corpus_test.go both
 * read it. A case added there without fixing both validators turns
 * the build red — that is the point. */

#include "../src/config.h"

#include "cJSON.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Corpus lives at the repo root; the wrapper's tests run with cwd
 * set to wrapper/, so one level up. */
#define CORPUS_DIR "../testdata/config-validation"

static int fail_count = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            fail_count++;                                                  \
        }                                                                  \
    } while (0)

/* read_file slurps path into a NUL-terminated heap buffer, or returns
 * NULL. Caller frees. */
static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *buf = malloc((size_t)size + 1);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[got] = '\0';
    return buf;
}

/* The loader opens only regular files. A FIFO or directory at the
 * config path must fail at once with a message, not hang waiting for a
 * writer. SIGALRM (default action) ends the test if it does hang. */
static void check_non_regular_config(void) {
    /* mkdtemp is hidden under strict POSIX feature macros on macOS. */
    char dir[64];
    snprintf(dir, sizeof(dir), "/tmp/mcpb-cfgtest-%ld", (long)getpid());
    if (mkdir(dir, 0700) != 0) {
        CHECK(0, "mkdir test directory");
        return;
    }
    char fifo[256];
    snprintf(fifo, sizeof(fifo), "%s/fifo.json", dir);
    CHECK(mkfifo(fifo, 0600) == 0, "mkfifo");

    alarm(5);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    struct config *c = config_load(fifo);
    CHECK(c == NULL, "a FIFO is not loaded as a config");
    config_free(c);
    c = config_load(dir);
    CHECK(c == NULL, "a directory is not loaded as a config");
    config_free(c);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    alarm(0);
    long ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
    CHECK(ms < 500, "non-regular config paths fail without blocking");

    unlink(fifo);
    rmdir(dir);
}

/* Copy `src` to `dst`, padded with trailing spaces to exactly `size`
 * bytes. Returns 1 on success. */
static int write_padded(const char *src, const char *dst, size_t size) {
    char *text = read_file(src);
    if (text == NULL) {
        return 0;
    }
    size_t len = strlen(text);
    FILE *f = len <= size ? fopen(dst, "wb") : NULL;
    if (f == NULL) {
        free(text);
        return 0;
    }
    char *buf = malloc(size + 1);
    int ok = buf != NULL;
    if (ok) {
        memcpy(buf, text, len);
        memset(buf + len, ' ', size - len);
        ok = fwrite(buf, 1, size, f) == size;
    }
    free(buf);
    free(text);
    return fclose(f) == 0 && ok;
}

/* A refused URL may hold a credential (a userinfo, a token in the
 * query), so config_load's message gives the reason and no part of the
 * URL. stderr is captured to check. */
static void check_refused_url_is_not_echoed(void) {
    static const char *const urls[] = {
        "http://user:SECRETPASSWORD@localhost/mcp",
        "http://SECRETTOKEN@127.0.0.1:9000/mcp",
        "https://localhost/mcp?token=SECRETQUERY",
        "http://example.com/SECRETPATH",
        "http://localhost:99999/mcp?token=SECRETQUERY",
        "http://[::1]x/SECRETPATH",
    };
    char cfg[64], errf[64];
    snprintf(cfg, sizeof(cfg), "/tmp/mcpb-cfgtest-url-%ld.json", (long)getpid());
    snprintf(errf, sizeof(errf), "/tmp/mcpb-cfgtest-url-%ld.err", (long)getpid());
    for (size_t i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
        FILE *f = fopen(cfg, "wb");
        if (f == NULL) {
            CHECK(0, "write url fixture");
            return;
        }
        fprintf(f, "{\"schema\":2,\"name\":\"x\",\"url\":\"%s\"}\n", urls[i]);
        fclose(f);

        fflush(stderr);
        int saved = dup(STDERR_FILENO);
        int fd = open(errf, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        dup2(fd, STDERR_FILENO);
        close(fd);
        struct config *c = config_load(cfg);
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
        close(saved);

        CHECK(c == NULL, "a non-loopback or malformed url is refused");
        config_free(c);
        char *msg = read_file(errf);
        CHECK(msg != NULL && msg[0] != '\0', "the refusal says why");
        CHECK(msg != NULL && strstr(msg, "SECRET") == NULL,
              "the refusal does not repeat any part of the url");
        free(msg);
    }
    unlink(cfg);
    unlink(errf);
}

/* A config that loads exposes a display form of its url with the query
 * redacted; that is the form main.c logs and hands to dispatch. */
static void check_display_url_redacts_query(void) {
    char cfg[64];
    snprintf(cfg, sizeof(cfg), "/tmp/mcpb-cfgtest-disp-%ld.json", (long)getpid());
    FILE *f = fopen(cfg, "wb");
    if (f == NULL) {
        CHECK(0, "write display fixture");
        return;
    }
    fputs("{\"schema\":2,\"name\":\"x\","
          "\"url\":\"http://localhost:19419/mcp?token=SECRETQUERY\"}\n", f);
    fclose(f);
    struct config *c = config_load(cfg);
    CHECK(c != NULL, "a url with a query loads");
    if (c != NULL) {
        CHECK(strcmp(c->url, "http://localhost:19419/mcp?token=SECRETQUERY") == 0,
              "the url the transport uses keeps its query");
        CHECK(strcmp(c->url_display, "http://localhost:19419/mcp?<redacted>") == 0,
              "the display url has the query redacted");
    }
    config_free(c);
    unlink(cfg);
}

int main(void) {
    int case_count = 0;
    check_non_regular_config();
    check_refused_url_is_not_echoed();
    check_display_url_redacts_query();

    char manifest_path[512];
    snprintf(manifest_path, sizeof(manifest_path), "%s/cases.json", CORPUS_DIR);
    char *manifest_text = read_file(manifest_path);
    if (manifest_text == NULL) {
        fprintf(stderr, "FAIL: cannot read corpus manifest %s\n", manifest_path);
        return 1;
    }
    cJSON *manifest = cJSON_Parse(manifest_text);
    free(manifest_text);
    if (manifest == NULL) {
        fprintf(stderr, "FAIL: corpus manifest is not valid JSON\n");
        return 1;
    }
    cJSON *cases = cJSON_GetObjectItemCaseSensitive(manifest, "cases");
    if (!cJSON_IsArray(cases) || cJSON_GetArraySize(cases) == 0) {
        fprintf(stderr, "FAIL: corpus manifest has no cases\n");
        cJSON_Delete(manifest);
        return 1;
    }

    cJSON *item = NULL;
    cJSON_ArrayForEach(item, cases) {
        cJSON *file = cJSON_GetObjectItemCaseSensitive(item, "file");
        cJSON *valid = cJSON_GetObjectItemCaseSensitive(item, "valid");
        if (!cJSON_IsString(file) || !cJSON_IsBool(valid)) {
            fprintf(stderr, "FAIL: malformed corpus case entry\n");
            fail_count++;
            continue;
        }
        char config_path[512];
        snprintf(config_path, sizeof(config_path), "%s/configs/%s",
                 CORPUS_DIR, file->valuestring);

        /* "pad_to": N pads the fixture with trailing spaces to exactly
         * N bytes in a scratch file. It keeps the megabyte file-size
         * boundary cases out of the repository. */
        cJSON *pad_to = cJSON_GetObjectItemCaseSensitive(item, "pad_to");
        char padded_path[64] = "";
        if (cJSON_IsNumber(pad_to)) {
            snprintf(padded_path, sizeof(padded_path),
                     "/tmp/mcpb-cfgtest-pad-%ld.json", (long)getpid());
            if (!write_padded(config_path, padded_path,
                              (size_t)pad_to->valueint)) {
                fprintf(stderr, "FAIL %s: cannot build the padded fixture\n",
                        file->valuestring);
                fail_count++;
                continue;
            }
            snprintf(config_path, sizeof(config_path), "%s", padded_path);
        }

        /* config_load writes its own diagnostics to stderr on the
         * reject cases; that noise is expected and harmless. */
        struct config *c = config_load(config_path);
        int accepted = (c != NULL);
        config_free(c);
        if (padded_path[0] != '\0') {
            unlink(padded_path);
        }
        case_count++;

        int want = cJSON_IsTrue(valid);
        if (accepted != want) {
            fprintf(stderr,
                    "FAIL %s: corpus says %s, wrapper %s\n",
                    file->valuestring,
                    want ? "valid" : "invalid",
                    accepted ? "accepted" : "rejected");
            fail_count++;
        }
    }
    cJSON_Delete(manifest);

    if (fail_count > 0) {
        fprintf(stderr, "config_test: %d failure(s)\n", fail_count);
        return 1;
    }
    printf("config_test: ok (%d corpus cases)\n", case_count);
    return 0;
}
