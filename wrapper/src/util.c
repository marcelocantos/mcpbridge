/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

/* memset_s is C11 Annex K; Apple's libc declares it only on request. */
#ifdef __APPLE__
#define __STDC_WANT_LIB_EXT1__ 1
#endif

#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile sig_atomic_t shutdown_requested = 0;

void mcpbridge_request_shutdown(void) {
    shutdown_requested = 1;
}

int mcpbridge_shutdown_requested(void) {
    return shutdown_requested != 0;
}

#ifndef __APPLE__
/* Calling memset through a volatile pointer stops the compiler proving
 * the store dead. explicit_bzero would need _DEFAULT_SOURCE, which the
 * strict -std=c11 build does not define. */
static void *(*volatile secure_memset)(void *, int, size_t) = memset;
#endif

void mcpb_secure_zero(void *p, size_t n) {
    if (p == NULL || n == 0) {
        return;
    }
#ifdef __APPLE__
    (void)memset_s(p, n, 0, n);
#else
    (void)secure_memset(p, 0, n);
#endif
}

int str_eq(const char *a, const char *b) {
    if (a == NULL || b == NULL) {
        return 0;
    }
    return strcmp(a, b) == 0;
}

int str_has_prefix(const char *s, const char *prefix) {
    if (s == NULL || prefix == NULL) {
        return 0;
    }
    size_t pn = strlen(prefix);
    return strncmp(s, prefix, pn) == 0;
}

static void die_oom(size_t n) {
    fprintf(stderr, "mcpbridge: out of memory (allocating %zu bytes)\n", n);
    abort();
}

void *xmalloc(size_t n) {
    if (n == 0) {
        n = 1;
    }
    void *p = malloc(n);
    if (p == NULL) {
        die_oom(n);
    }
    return p;
}

void *xcalloc(size_t nmemb, size_t size) {
    if (nmemb == 0 || size == 0) {
        nmemb = 1;
        size = 1;
    }
    void *p = calloc(nmemb, size);
    if (p == NULL) {
        die_oom(nmemb * size);
    }
    return p;
}

void *xrealloc(void *p, size_t n) {
    if (n == 0) {
        n = 1;
    }
    void *q = realloc(p, n);
    if (q == NULL) {
        die_oom(n);
    }
    return q;
}

char *xstrdup(const char *s) {
    if (s == NULL) {
        return NULL;
    }
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}
