/* Copyright 2026 Marcelo Cantos
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef MCPBRIDGE_STRICT_JSON_H
#define MCPBRIDGE_STRICT_JSON_H

#include <stddef.h>

/* The strict JSON subset a config file must be written in.
 *
 * The wrapper reads configs with cJSON and the daemon with Go's
 * encoding/json. Those two parsers read some inputs differently (a
 * byte-order mark, a vertical tab between tokens, `02`, `2.0` for an
 * integer, a lone surrogate, invalid UTF-8, deep nesting, a NUL), and
 * every such input is a config one side accepts and the other refuses
 * or reads differently. Rather than chase them one by one, both sides
 * first run this same byte-level check, written out identically here
 * and in daemon/internal/config/strict.go, and refuse anything outside
 * a subset on which the two parsers cannot disagree:
 *
 *   - the whole input is one JSON object, with nothing before or after
 *     it except space, tab, LF and CR (so no BOM, no NUL, no VT/FF);
 *   - containers nest at most STRICT_JSON_MAX_DEPTH deep;
 *   - a string holds no raw byte below 0x20, only valid UTF-8, only the
 *     escapes \" \\ \/ \b \f \n \r \t \uXXXX, never \u0000, and
 *     surrogate escapes only as a high-then-low pair;
 *   - a number is a plain integer: optional '-', no leading zero, at
 *     most STRICT_JSON_MAX_DIGITS digits, no fraction and no exponent
 *     (every numeric config field is an integer, and this keeps the
 *     value exact in a C int and a Go int alike).
 *
 * Duplicate keys are checked separately, on the parsed tree.
 *
 * Returns NULL when `text` (len bytes) is inside the subset, else a
 * fixed reason string. */
const char *strict_json_check(const char *text, size_t len);

#define STRICT_JSON_MAX_DEPTH  64
#define STRICT_JSON_MAX_DIGITS 9

#endif /* MCPBRIDGE_STRICT_JSON_H */
