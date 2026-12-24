/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */

/* Keep this file and daemon/internal/config/strict.go the same,
 * function for function. See strict_json.h for the rules and why. */

#include "strict_json.h"

#include <string.h>

struct scan {
    const unsigned char *p;
    const unsigned char *end;
};

static const char *scan_value(struct scan *s, int depth);

static void skip_ws(struct scan *s) {
    while (s->p < s->end &&
           (*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r')) {
        s->p++;
    }
}

static int hex_val(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Read the four hex digits of a \u escape at s->p. Returns the code
 * unit, or -1. */
static long scan_hex4(struct scan *s) {
    if (s->end - s->p < 4) {
        return -1;
    }
    long v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hex_val(s->p[i]);
        if (h < 0) {
            return -1;
        }
        v = v * 16 + h;
    }
    s->p += 4;
    return v;
}

/* Length of the well-formed UTF-8 sequence starting at p (2 to 4), or
 * 0. Overlong forms, encoded surrogates and values past U+10FFFF are
 * not well formed. */
static size_t utf8_seq_len(const unsigned char *p, const unsigned char *end) {
    size_t avail = (size_t)(end - p);
    unsigned char b0 = p[0];
    unsigned char lo = 0x80, hi = 0xBF;
    size_t n;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        n = 2;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        n = 3;
        if (b0 == 0xE0) lo = 0xA0;
        if (b0 == 0xED) hi = 0x9F;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        n = 4;
        if (b0 == 0xF0) lo = 0x90;
        if (b0 == 0xF4) hi = 0x8F;
    } else {
        return 0;
    }
    if (avail < n || p[1] < lo || p[1] > hi) {
        return 0;
    }
    for (size_t i = 2; i < n; i++) {
        if (p[i] < 0x80 || p[i] > 0xBF) {
            return 0;
        }
    }
    return n;
}

/* s->p is just past the opening quote. */
static const char *scan_string(struct scan *s) {
    for (;;) {
        if (s->p >= s->end) {
            return "a string is not closed";
        }
        unsigned char c = *s->p;
        if (c == '"') {
            s->p++;
            return NULL;
        }
        if (c < 0x20) {
            return "a string holds a raw control byte";
        }
        if (c >= 0x80) {
            size_t n = utf8_seq_len(s->p, s->end);
            if (n == 0) {
                return "a string holds invalid UTF-8";
            }
            s->p += n;
            continue;
        }
        s->p++;
        if (c != '\\') {
            continue;
        }
        if (s->p >= s->end) {
            return "a string is not closed";
        }
        unsigned char e = *s->p++;
        if (e != 'u') {
            if (strchr("\"\\/bfnrt", e) == NULL || e == '\0') {
                return "a string holds an unknown escape";
            }
            continue;
        }
        long u = scan_hex4(s);
        if (u < 0) {
            return "a string holds a malformed \\u escape";
        }
        if (u == 0) {
            return "a string holds a NUL escape";
        }
        if (u >= 0xDC00 && u <= 0xDFFF) {
            return "a string holds a lone surrogate escape";
        }
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (s->end - s->p < 2 || s->p[0] != '\\' || s->p[1] != 'u') {
                return "a string holds a lone surrogate escape";
            }
            s->p += 2;
            long low = scan_hex4(s);
            if (low < 0xDC00 || low > 0xDFFF) {
                return "a string holds a lone surrogate escape";
            }
        }
    }
}

/* s->p is at '-' or a digit. */
static const char *scan_number(struct scan *s) {
    static const char why[] =
        "a number must be a plain integer of at most 9 digits "
        "(no leading zero, fraction or exponent)";
    if (*s->p == '-') {
        s->p++;
    }
    if (s->p >= s->end || *s->p < '0' || *s->p > '9') {
        return why;
    }
    int digits = 1;
    if (*s->p++ != '0') {
        while (s->p < s->end && *s->p >= '0' && *s->p <= '9') {
            s->p++;
            if (++digits > STRICT_JSON_MAX_DIGITS) {
                return why;
            }
        }
    }
    if (s->p < s->end &&
        ((*s->p >= '0' && *s->p <= '9') || *s->p == '.' || *s->p == 'e' || *s->p == 'E')) {
        return why;
    }
    return NULL;
}

static const char *scan_literal(struct scan *s, const char *word) {
    size_t n = strlen(word);
    if ((size_t)(s->end - s->p) < n || memcmp(s->p, word, n) != 0) {
        return "unexpected text where a value should be";
    }
    s->p += n;
    return NULL;
}

/* s->p is just past '{'. */
static const char *scan_object(struct scan *s, int depth) {
    skip_ws(s);
    if (s->p < s->end && *s->p == '}') {
        s->p++;
        return NULL;
    }
    for (;;) {
        skip_ws(s);
        if (s->p >= s->end || *s->p != '"') {
            return "an object key must be a string";
        }
        s->p++;
        const char *why = scan_string(s);
        if (why != NULL) {
            return why;
        }
        skip_ws(s);
        if (s->p >= s->end || *s->p != ':') {
            return "an object key must be followed by ':'";
        }
        s->p++;
        why = scan_value(s, depth);
        if (why != NULL) {
            return why;
        }
        skip_ws(s);
        if (s->p < s->end && *s->p == ',') {
            s->p++;
            continue;
        }
        if (s->p < s->end && *s->p == '}') {
            s->p++;
            return NULL;
        }
        return "an object is not closed";
    }
}

/* s->p is just past '['. */
static const char *scan_array(struct scan *s, int depth) {
    skip_ws(s);
    if (s->p < s->end && *s->p == ']') {
        s->p++;
        return NULL;
    }
    for (;;) {
        const char *why = scan_value(s, depth);
        if (why != NULL) {
            return why;
        }
        skip_ws(s);
        if (s->p < s->end && *s->p == ',') {
            s->p++;
            continue;
        }
        if (s->p < s->end && *s->p == ']') {
            s->p++;
            return NULL;
        }
        return "an array is not closed";
    }
}

/* `depth` counts the containers already open around this value. */
static const char *scan_value(struct scan *s, int depth) {
    skip_ws(s);
    if (s->p >= s->end) {
        return "unexpected end of file";
    }
    unsigned char c = *s->p;
    if (c == '{' || c == '[') {
        if (depth >= STRICT_JSON_MAX_DEPTH) {
            return "nesting is deeper than 64 levels";
        }
        s->p++;
        return c == '{' ? scan_object(s, depth + 1) : scan_array(s, depth + 1);
    }
    if (c == '"') {
        s->p++;
        return scan_string(s);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        return scan_number(s);
    }
    if (c == 't') return scan_literal(s, "true");
    if (c == 'f') return scan_literal(s, "false");
    if (c == 'n') return scan_literal(s, "null");
    return "unexpected byte where a value should be (only space, tab and "
           "newlines may separate tokens; no byte-order mark)";
}

const char *strict_json_check(const char *text, size_t len) {
    struct scan s = {
        .p   = (const unsigned char *)text,
        .end = (const unsigned char *)text + len,
    };
    skip_ws(&s);
    if (s.p >= s.end || *s.p != '{') {
        return "the file must hold one JSON object (no byte-order mark or "
               "other bytes before it)";
    }
    const char *why = scan_value(&s, 0);
    if (why != NULL) {
        return why;
    }
    skip_ws(&s);
    if (s.p != s.end) {
        return "unexpected bytes after the JSON object";
    }
    return NULL;
}
