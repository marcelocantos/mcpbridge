// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

package config

import (
	"bytes"
	"errors"
	"strings"
	"unicode/utf8"
)

// The strict JSON subset a config file must be written in.
//
// The wrapper reads configs with cJSON and the daemon with
// encoding/json. Those two parsers read some inputs differently (a
// byte-order mark, a vertical tab between tokens, `02`, `2.0` for an
// integer, a lone surrogate, invalid UTF-8, deep nesting, a NUL), and
// every such input is a config one side accepts and the other refuses
// or reads differently. Rather than chase them one by one, both sides
// first run this same byte-level check, written out identically here
// and in wrapper/src/strict_json.c, and refuse anything outside a
// subset on which the two parsers cannot disagree:
//
//   - the whole input is one JSON object, with nothing before or after
//     it except space, tab, LF and CR (so no BOM, no NUL, no VT/FF);
//   - containers nest at most strictMaxDepth deep;
//   - a string holds no raw byte below 0x20, only valid UTF-8, only the
//     escapes \" \\ \/ \b \f \n \r \t \uXXXX, never \u0000, and
//     surrogate escapes only as a high-then-low pair;
//   - a number is a plain integer: optional '-', no leading zero, at
//     most strictMaxDigits digits, no fraction and no exponent (every
//     numeric config field is an integer, and this keeps the value
//     exact in a C int and a Go int alike).
//
// Duplicate keys are checked separately, on the token stream.
//
// Keep this file and wrapper/src/strict_json.c the same, function for
// function.
const (
	strictMaxDepth  = 64
	strictMaxDigits = 9
)

type strictScan struct {
	data []byte
	pos  int
}

// strictJSONCheck returns nil when data is inside the subset.
func strictJSONCheck(data []byte) error {
	s := &strictScan{data: data}
	s.skipWS()
	if s.pos >= len(s.data) || s.data[s.pos] != '{' {
		return errors.New("the file must hold one JSON object (no byte-order mark or other bytes before it)")
	}
	if err := s.value(0); err != nil {
		return err
	}
	s.skipWS()
	if s.pos != len(s.data) {
		return errors.New("unexpected bytes after the JSON object")
	}
	return nil
}

func (s *strictScan) skipWS() {
	for s.pos < len(s.data) {
		switch s.data[s.pos] {
		case ' ', '\t', '\n', '\r':
			s.pos++
		default:
			return
		}
	}
}

func (s *strictScan) peek(b byte) bool {
	return s.pos < len(s.data) && s.data[s.pos] == b
}

func hexVal(c byte) int {
	switch {
	case c >= '0' && c <= '9':
		return int(c - '0')
	case c >= 'a' && c <= 'f':
		return int(c-'a') + 10
	case c >= 'A' && c <= 'F':
		return int(c-'A') + 10
	}
	return -1
}

// hex4 reads the four hex digits of a \u escape. Returns the code
// unit, or -1.
func (s *strictScan) hex4() int {
	if len(s.data)-s.pos < 4 {
		return -1
	}
	v := 0
	for i := 0; i < 4; i++ {
		h := hexVal(s.data[s.pos+i])
		if h < 0 {
			return -1
		}
		v = v*16 + h
	}
	s.pos += 4
	return v
}

// str scans a string; s.pos is just past the opening quote.
func (s *strictScan) str() error {
	for {
		if s.pos >= len(s.data) {
			return errors.New("a string is not closed")
		}
		c := s.data[s.pos]
		if c == '"' {
			s.pos++
			return nil
		}
		if c < 0x20 {
			return errors.New("a string holds a raw control byte")
		}
		if c >= 0x80 {
			// DecodeRune applies the same well-formedness rules as
			// utf8_seq_len: no overlong forms, no encoded surrogates,
			// nothing past U+10FFFF.
			r, n := utf8.DecodeRune(s.data[s.pos:])
			if r == utf8.RuneError && n <= 1 {
				return errors.New("a string holds invalid UTF-8")
			}
			s.pos += n
			continue
		}
		s.pos++
		if c != '\\' {
			continue
		}
		if s.pos >= len(s.data) {
			return errors.New("a string is not closed")
		}
		e := s.data[s.pos]
		s.pos++
		if e != 'u' {
			if !strings.ContainsRune(`"\/bfnrt`, rune(e)) || e >= 0x80 {
				return errors.New("a string holds an unknown escape")
			}
			continue
		}
		u := s.hex4()
		if u < 0 {
			return errors.New(`a string holds a malformed \u escape`)
		}
		if u == 0 {
			return errors.New("a string holds a NUL escape")
		}
		if u >= 0xDC00 && u <= 0xDFFF {
			return errors.New("a string holds a lone surrogate escape")
		}
		if u >= 0xD800 && u <= 0xDBFF {
			if !bytes.HasPrefix(s.data[s.pos:], []byte(`\u`)) {
				return errors.New("a string holds a lone surrogate escape")
			}
			s.pos += 2
			if low := s.hex4(); low < 0xDC00 || low > 0xDFFF {
				return errors.New("a string holds a lone surrogate escape")
			}
		}
	}
}

func isDigit(c byte) bool { return c >= '0' && c <= '9' }

// number scans a number; s.pos is at '-' or a digit.
func (s *strictScan) number() error {
	why := errors.New("a number must be a plain integer of at most 9 digits (no leading zero, fraction or exponent)")
	if s.data[s.pos] == '-' {
		s.pos++
	}
	if s.pos >= len(s.data) || !isDigit(s.data[s.pos]) {
		return why
	}
	digits := 1
	first := s.data[s.pos]
	s.pos++
	if first != '0' {
		for s.pos < len(s.data) && isDigit(s.data[s.pos]) {
			s.pos++
			digits++
			if digits > strictMaxDigits {
				return why
			}
		}
	}
	if s.pos < len(s.data) {
		if c := s.data[s.pos]; isDigit(c) || c == '.' || c == 'e' || c == 'E' {
			return why
		}
	}
	return nil
}

func (s *strictScan) literal(word string) error {
	if !bytes.HasPrefix(s.data[s.pos:], []byte(word)) {
		return errors.New("unexpected text where a value should be")
	}
	s.pos += len(word)
	return nil
}

// object scans an object; s.pos is just past '{'.
func (s *strictScan) object(depth int) error {
	s.skipWS()
	if s.peek('}') {
		s.pos++
		return nil
	}
	for {
		s.skipWS()
		if !s.peek('"') {
			return errors.New("an object key must be a string")
		}
		s.pos++
		if err := s.str(); err != nil {
			return err
		}
		s.skipWS()
		if !s.peek(':') {
			return errors.New("an object key must be followed by ':'")
		}
		s.pos++
		if err := s.value(depth); err != nil {
			return err
		}
		s.skipWS()
		if s.peek(',') {
			s.pos++
			continue
		}
		if s.peek('}') {
			s.pos++
			return nil
		}
		return errors.New("an object is not closed")
	}
}

// array scans an array; s.pos is just past '['.
func (s *strictScan) array(depth int) error {
	s.skipWS()
	if s.peek(']') {
		s.pos++
		return nil
	}
	for {
		if err := s.value(depth); err != nil {
			return err
		}
		s.skipWS()
		if s.peek(',') {
			s.pos++
			continue
		}
		if s.peek(']') {
			s.pos++
			return nil
		}
		return errors.New("an array is not closed")
	}
}

// value scans one value. depth counts the containers already open
// around it.
func (s *strictScan) value(depth int) error {
	s.skipWS()
	if s.pos >= len(s.data) {
		return errors.New("unexpected end of file")
	}
	c := s.data[s.pos]
	switch {
	case c == '{' || c == '[':
		if depth >= strictMaxDepth {
			return errors.New("nesting is deeper than 64 levels")
		}
		s.pos++
		if c == '{' {
			return s.object(depth + 1)
		}
		return s.array(depth + 1)
	case c == '"':
		s.pos++
		return s.str()
	case c == '-' || isDigit(c):
		return s.number()
	case c == 't':
		return s.literal("true")
	case c == 'f':
		return s.literal("false")
	case c == 'n':
		return s.literal("null")
	}
	return errors.New("unexpected byte where a value should be (only space, tab and newlines may separate tokens; no byte-order mark)")
}
