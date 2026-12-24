// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

// Package config loads per-server JSON config files. Each file
// describes one wrapped MCP server: how to reach it (stdio child or
// HTTP upstream).
//
// Two consumers read these files:
//
//   - The wrapper, which is launched as `mcpbridge connect <path>`
//     and reads the file pointed at by <path>. It cares about the
//     connection fields (command/args or url) and the name (used
//     to register with the daemon).
//   - The daemon, which scans well-known directories, reads every
//     *.json file, and uses the name to route reload broadcasts to
//     the right wrapper.
//
// Schema is shared between both consumers and documented in
// docs/config-schema.md (authoritative reference).
package config

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"os"
	"os/user"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
)

// SchemaVersion is the config schema version this build understands.
// v2 adds connection metadata (command/args/url) to the envelope so
// the wrapper can find its backend without argv flags. v1 is no
// longer accepted; pre-1.0 release notes describe the migration.
const SchemaVersion = 2

// BackendKind names the connection style declared by a Config.
type BackendKind int

const (
	// BackendStdio: the wrapper fork/execs Command with Args and
	// bridges stdin/stdout. Command is an absolute path after
	// tilde expansion.
	BackendStdio BackendKind = iota + 1
	// BackendHTTP: the wrapper opens an HTTP MCP Streamable session
	// against URL.
	BackendHTTP
)

// Config describes a single wrapped MCP server.
//
// Exactly one of {Command, URL} is set after a successful parse;
// callers can distinguish via Backend().
type Config struct {
	Schema int    `json:"schema"`
	Name   string `json:"name"`

	// Connection — exactly one of Command or URL is set.
	Command string   `json:"command,omitempty"`
	Args    []string `json:"args,omitempty"`
	URL     string   `json:"url,omitempty"`

	// HTTP backend only: extra request headers. Headers holds literal
	// values; HeadersFromFile maps a header name to a file whose
	// contents (read by the wrapper before every request) are the
	// value. The daemon only validates them.
	Headers         map[string]string `json:"headers,omitempty"`
	HeadersFromFile map[string]string `json:"headers_from_file,omitempty"`

	Path string `json:"-"` // absolute path of the source file

	// hasHeaderKeys records that "headers" or "headers_from_file" was
	// present and not null, even as an empty object, so a stdio
	// backend that carries one is refused the same way the wrapper
	// refuses it.
	hasHeaderKeys bool
}

// Backend reports which connection style this config declares.
// Panics on a config that hasn't gone through ParseBytes — validation
// guarantees exactly one of Command or URL is set after parsing.
func (c *Config) Backend() BackendKind {
	switch {
	case c.Command != "":
		return BackendStdio
	case c.URL != "":
		return BackendHTTP
	default:
		panic("config: Backend() called on unvalidated Config")
	}
}

// migrationHintV1 is what we tell users who have a schema:1 file on
// disk. Pre-1.0, no auto-migration; the user edits the file once and
// moves on.
const migrationHintV1 = `Schema v1 is no longer supported. Migrate by:
- Setting "schema": 2
- Adding "command": "/path/to/binary" and optional "args": [...] for stdio servers,
  or "url": "http://localhost:PORT/path" for HTTP servers.
The file's existing "name" field is unchanged. See docs/config-schema.md.`

// fieldType is the JSON type a config field must have.
type fieldType int

const (
	fieldInt fieldType = iota
	fieldString
	fieldStringArray
	fieldStringMap
)

// knownFields is every field the schema defines, with its JSON type.
// Mirrors known_fields in wrapper/src/config.c. Two rules follow from
// the table and hold for every field, on both sides:
//
//   - a field that is present and not null must have exactly this
//     type, whether or not the chosen backend uses it;
//   - a key that differs from a field name only in letter case is
//     refused. Keys are matched exactly, so "URL" would otherwise be
//     an unknown key, silently ignored.
//
// Any other unknown key is ignored.
var knownFields = []struct {
	key      string
	typ      fieldType
	typeName string
}{
	{"schema", fieldInt, "an integer"},
	{"name", fieldString, "a string"},
	{"command", fieldString, "a string"},
	{"args", fieldStringArray, "an array of strings"},
	{"url", fieldString, "a string"},
	{"tool_call_timeout_ms", fieldInt, "an integer"},
	{"headers", fieldStringMap, "an object of header name to string"},
	{"headers_from_file", fieldStringMap, "an object of header name to string"},
}

// asciiCIEq is ASCII-only case-insensitive equality. strings.EqualFold
// would also fold non-ASCII letters (the Kelvin sign onto "k"), which
// the wrapper does not.
func asciiCIEq(a, b string) bool {
	if len(a) != len(b) {
		return false
	}
	for i := 0; i < len(a); i++ {
		ca, cb := a[i], b[i]
		if ca >= 'A' && ca <= 'Z' {
			ca += 'a' - 'A'
		}
		if cb >= 'A' && cb <= 'Z' {
			cb += 'a' - 'A'
		}
		if ca != cb {
			return false
		}
	}
	return true
}

func fieldTypeOK(v any, typ fieldType) bool {
	switch typ {
	case fieldInt:
		// strictJSONCheck has already refused every number that is
		// not a plain integer.
		_, ok := v.(json.Number)
		return ok
	case fieldString:
		_, ok := v.(string)
		return ok
	case fieldStringArray:
		arr, ok := v.([]any)
		if !ok {
			return false
		}
		for _, e := range arr {
			if _, ok := e.(string); !ok {
				return false
			}
		}
		return true
	case fieldStringMap:
		m, ok := v.(map[string]any)
		if !ok {
			return false
		}
		for _, e := range m {
			if _, ok := e.(string); !ok {
				return false
			}
		}
		return true
	}
	return false
}

// fieldsOK applies the two table rules to the top-level object.
func fieldsOK(path string, root map[string]any) error {
	for key, v := range root {
		for _, f := range knownFields {
			if key == f.key {
				if v != nil && !fieldTypeOK(v, f.typ) {
					return fmt.Errorf("%s: %q must be %s", path, f.key, f.typeName)
				}
			} else if asciiCIEq(key, f.key) {
				return fmt.Errorf("%s: a key differs from %q only in letter case; keys are case-sensitive", path, f.key)
			}
		}
	}
	return nil
}

// ParseBytes parses one file's bytes into a validated Config. The
// `path` parameter is used for error messages and stored on the
// returned Config; it is not required to point at a real file.
//
// The steps and their order mirror config_load in wrapper/src/config.c;
// testdata/config-validation pins the two to the same verdicts.
func ParseBytes(path string, data []byte) (*Config, error) {
	// Refuse anything outside the strict subset before encoding/json
	// sees it (see strict.go).
	if err := strictJSONCheck(data); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	if dup, err := hasDuplicateKey(data); err != nil {
		return nil, fmt.Errorf("%s: invalid JSON: %w", path, err)
	} else if dup {
		return nil, fmt.Errorf("%s: a key appears more than once in one object", path)
	}

	// Decode into a plain map, never into the Config struct: struct
	// decoding matches keys case-insensitively (and folds some
	// non-ASCII letters), and quietly accepts null for any type.
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.UseNumber()
	var root map[string]any
	if err := dec.Decode(&root); err != nil {
		return nil, fmt.Errorf("%s: invalid JSON: %w", path, err)
	}
	if err := fieldsOK(path, root); err != nil {
		return nil, err
	}

	// fieldsOK has checked the type of every field that is present, so
	// from here a field is either absent (or null) or well typed.
	c := Config{Path: path}
	schema, ok := root["schema"].(json.Number)
	if !ok {
		return nil, fmt.Errorf("%s: missing required field \"schema\"", path)
	}
	c.Schema, _ = strconv.Atoi(schema.String())
	if c.Schema == 1 {
		return nil, fmt.Errorf("%s: schema v1 is not supported.\n%s",
			path, migrationHintV1)
	}
	if c.Schema != SchemaVersion {
		return nil, fmt.Errorf(
			"%s: unsupported schema version %d (this build speaks %d)",
			path, c.Schema, SchemaVersion)
	}

	c.Name, _ = root["name"].(string)
	if c.Name == "" {
		return nil, fmt.Errorf("%s: missing required field \"name\"", path)
	}

	if timeout, ok := root["tool_call_timeout_ms"].(json.Number); ok {
		if n, _ := strconv.Atoi(timeout.String()); n < 0 {
			return nil, fmt.Errorf("%s: \"tool_call_timeout_ms\" must be a non-negative integer", path)
		}
	}

	c.Command, _ = root["command"].(string)
	c.URL, _ = root["url"].(string)
	if args, ok := root["args"].([]any); ok {
		for _, a := range args {
			c.Args = append(c.Args, a.(string))
		}
	}
	c.Headers = stringMap(root["headers"])
	c.HeadersFromFile = stringMap(root["headers_from_file"])
	c.hasHeaderKeys = root["headers"] != nil || root["headers_from_file"] != nil

	if err := validateConnection(path, &c); err != nil {
		return nil, err
	}

	return &c, nil
}

// stringMap converts a field fieldsOK has passed as fieldStringMap.
// Nil for an absent or null field.
func stringMap(v any) map[string]string {
	m, ok := v.(map[string]any)
	if !ok {
		return nil
	}
	out := make(map[string]string, len(m))
	for k, e := range m {
		out[k] = e.(string)
	}
	return out
}

// validateConnection enforces exactly-one-of {Command, URL}, expands
// `~` in Command, and rejects HTTP URLs that aren't plain http:// to
// a loopback host.
func validateConnection(path string, c *Config) error {
	hasCmd := c.Command != ""
	hasURL := c.URL != ""
	switch {
	case hasCmd && hasURL:
		return fmt.Errorf("%s: \"command\" and \"url\" are mutually exclusive", path)
	case !hasCmd && !hasURL:
		return fmt.Errorf("%s: exactly one of \"command\" or \"url\" is required", path)
	}

	if hasCmd {
		if c.hasHeaderKeys {
			return fmt.Errorf("%s: \"headers\" and \"headers_from_file\" apply only to a \"url\" backend", path)
		}
		expanded, err := ExpandTilde(c.Command)
		if err != nil {
			return fmt.Errorf("%s: expand command: %w", path, err)
		}
		c.Command = expanded
		// Args expand via the child's own argv handling — we don't
		// shell-expand them here. Document this in config-schema.md.
		return nil
	}

	// hasURL case.
	if err := validateURL(path, c.URL); err != nil {
		return err
	}
	return validateHeaders(path, c)
}

// reservedHeaders are written by the wrapper itself, or change how the
// upstream frames and reads the request. Mirrors reserved_headers in
// wrapper/src/config.c.
var reservedHeaders = map[string]bool{
	"host": true, "content-length": true, "content-type": true,
	"accept": true, "connection": true, "transfer-encoding": true,
	"mcp-session-id": true, "mcp-protocol-version": true,
	"expect": true, "upgrade": true, "te": true, "trailer": true,
	"content-encoding": true,
}

const headerTokenPunct = "!#$%&'*+-.^_`|~"

func validHeaderName(n string) bool {
	if n == "" {
		return false
	}
	for _, r := range n {
		switch {
		case r >= '0' && r <= '9', r >= 'A' && r <= 'Z', r >= 'a' && r <= 'z':
		case strings.ContainsRune(headerTokenPunct, r):
		default:
			return false
		}
	}
	return true
}

// validateHeaders mirrors load_headers in wrapper/src/config.c. Error
// messages name headers, never values.
func validateHeaders(path string, c *Config) error {
	seen := map[string]bool{}
	for _, set := range []struct {
		key      string
		m        map[string]string
		fromFile bool
	}{{"headers", c.Headers, false}, {"headers_from_file", c.HeadersFromFile, true}} {
		for name, v := range set.m {
			if !validHeaderName(name) {
				return fmt.Errorf("%s: %q: invalid header name", path, set.key)
			}
			lower := strings.ToLower(name)
			if reservedHeaders[lower] {
				return fmt.Errorf("%s: %q: header %s is set by mcpbridge and cannot be overridden", path, set.key, name)
			}
			if seen[lower] {
				return fmt.Errorf("%s: header %s is configured more than once", path, name)
			}
			seen[lower] = true
			if v == "" {
				return fmt.Errorf("%s: %q: header %s must be a non-empty string", path, set.key, name)
			}
			if set.fromFile {
				expanded, err := ExpandTilde(v)
				if err != nil {
					return fmt.Errorf("%s: %q: header %s: %w", path, set.key, name, err)
				}
				// A relative path would be read from whatever directory
				// the agent session runs in.
				if !strings.HasPrefix(expanded, "/") {
					return fmt.Errorf("%s: %q: header %s: the path must be absolute (or start with ~) after expansion", path, set.key, name)
				}
				continue
			}
			for i := 0; i < len(v); i++ {
				if v[i] < 0x20 || v[i] > 0x7e {
					return fmt.Errorf("%s: %q: header %s has a byte outside printable ASCII", path, set.key, name)
				}
			}
		}
	}
	return nil
}

// URL byte, port and path limits; mirror wrapper/src/url.c.
const (
	urlByteMaxBanned = 0x20 // space and every control byte
	urlByteDEL       = 0x7f
	urlPortMax       = 65535
	urlPortMaxDigits = 5
	urlPathMax       = 255
)

// urlHosts are the only host spellings accepted. Brackets are for the
// IPv6 literal only: "[127.0.0.1]", "[localhost]" and a bare "::1" are
// refused.
var urlHosts = []string{"localhost", "127.0.0.1", "[::1]"}

// validateURL mirrors mcpb_url_parse in wrapper/src/url.c, which is
// also the parser the wrapper's HTTP transport connects with:
//
//	url  = "http://" host [ ":" port ] [ path ]
//	host = "localhost" | "127.0.0.1" | "[::1]"
//	port = 1 to 5 digits, value 1..65535
//	path = "/" then anything, query included; at most 255 bytes
//
// with no space, control byte or DEL anywhere. It does not use net/url,
// which accepts a userinfo, a bare query, an upper-case scheme, an
// empty port and a space in the path. Error messages give the reason
// only, never any part of the URL: a refused URL may hold a credential.
func validateURL(path, raw string) error {
	for i := 0; i < len(raw); i++ {
		if raw[i] <= urlByteMaxBanned || raw[i] == urlByteDEL {
			return fmt.Errorf("%s: url has a space or control byte", path)
		}
	}
	const prefix = "http://"
	if !strings.HasPrefix(raw, prefix) {
		return fmt.Errorf("%s: url scheme must be http (lower case); https and remote hosts are out of scope for v1", path)
	}
	rest := raw[len(prefix):]
	after, found := "", false
	for _, h := range urlHosts {
		if tail, ok := strings.CutPrefix(rest, h); ok &&
			(tail == "" || tail[0] == ':' || tail[0] == '/') {
			after, found = tail, true
			break
		}
	}
	if !found {
		if rest == "" || rest[0] == ':' || rest[0] == '/' {
			return fmt.Errorf("%s: url missing host", path)
		}
		return fmt.Errorf("%s: url host must be loopback: localhost, 127.0.0.1 or [::1]", path)
	}
	if strings.HasPrefix(after, ":") {
		digits := after[1:]
		if slash := strings.IndexByte(digits, '/'); slash >= 0 {
			digits = digits[:slash]
		}
		port, err := strconv.Atoi(digits)
		if digits == "" || len(digits) > urlPortMaxDigits || err != nil ||
			strings.Trim(digits, "0123456789") != "" || port < 1 || port > urlPortMax {
			return fmt.Errorf("%s: url has an invalid port (1 to 65535)", path)
		}
		after = after[1+len(digits):]
	}
	if len(after) > urlPathMax {
		return fmt.Errorf("%s: url path is longer than %d bytes", path, urlPathMax)
	}
	return nil
}

// hasDuplicateKey reports whether any object in the document repeats a
// key. The wrapper's parser answers a lookup with the first copy and
// Go's with the last; rejecting duplicates leaves one answer. Keys are
// compared exactly, as decoded. strictJSONCheck has already bounded the
// nesting, so the recursion is bounded too.
func hasDuplicateKey(data []byte) (bool, error) {
	return dupWalk(json.NewDecoder(bytes.NewReader(data)))
}

func dupWalk(dec *json.Decoder) (bool, error) {
	tok, err := dec.Token()
	if err != nil {
		return false, err
	}
	delim, ok := tok.(json.Delim)
	if !ok {
		return false, nil
	}
	switch delim {
	case '[':
		for dec.More() {
			if dup, err := dupWalk(dec); err != nil || dup {
				return dup, err
			}
		}
	case '{':
		seen := map[string]bool{}
		for dec.More() {
			keyTok, err := dec.Token()
			if err != nil {
				return false, err
			}
			key, _ := keyTok.(string)
			if seen[key] {
				return true, nil
			}
			seen[key] = true
			if dup, err := dupWalk(dec); err != nil || dup {
				return dup, err
			}
		}
	}
	_, err = dec.Token() // closing delimiter
	return false, err
}

// ParseFile reads and parses one config file.
func ParseFile(path string) (*Config, error) {
	data, err := readRegularFile(path)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return ParseBytes(path, data)
}

// maxConfigFile bounds how much of a config file is read. A config is
// a few hundred bytes; the cap stops an unexpected path (a device, an
// endless file) from exhausting memory. Mirrors CONFIG_FILE_MAX in
// wrapper/src/config.c.
const maxConfigFile = 1 << 20

// readRegularFile reads a regular file. The open is non-blocking and
// the type is checked on the open descriptor: a FIFO or tty named
// *.json in a config directory would otherwise block the daemon's
// discovery walk before it could say why.
func readRegularFile(path string) ([]byte, error) {
	f, err := os.OpenFile(path, os.O_RDONLY|syscall.O_NONBLOCK|syscall.O_NOCTTY, 0)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() {
		return nil, errors.New("not a regular file")
	}
	data, err := io.ReadAll(io.LimitReader(f, maxConfigFile+1))
	if err != nil {
		return nil, err
	}
	if len(data) > maxConfigFile {
		return nil, fmt.Errorf("larger than %d bytes", maxConfigFile)
	}
	return data, nil
}

// ExpandTilde resolves a leading `~` or `~user` path segment to an
// absolute path. Paths without a leading `~` are returned unchanged.
// Errors only on a `~user` segment that doesn't resolve.
func ExpandTilde(p string) (string, error) {
	if p == "" || p[0] != '~' {
		return p, nil
	}
	// Split the leading segment from the rest.
	slash := strings.IndexByte(p, '/')
	var head, tail string
	if slash < 0 {
		head, tail = p, ""
	} else {
		head, tail = p[:slash], p[slash:]
	}
	switch {
	case head == "~":
		home, err := os.UserHomeDir()
		if err != nil {
			// No $HOME: fall back to the passwd entry, as the wrapper does.
			u, uerr := user.Current()
			if uerr != nil {
				return "", err
			}
			home = u.HomeDir
		}
		return home + tail, nil
	default:
		// `~user` — look up the named user's home directory.
		u, err := user.Lookup(head[1:])
		if err != nil {
			return "", fmt.Errorf("expand %q: %w", p, err)
		}
		return u.HomeDir + tail, nil
	}
}

// LoadResult summarises a Load call: the map of successfully parsed
// configs keyed by name, plus any per-file errors. One broken file
// does not prevent discovery of the rest — the daemon logs the
// errors and carries on.
type LoadResult struct {
	Configs map[string]*Config
	Errors  []error
}

// Load walks each listed directory in order, reads *.json files,
// parses them, and returns a LoadResult. Directories that do not
// exist are silently skipped. Name collisions are resolved by
// earlier-dir-wins, which implements the
// "~/.config/mcpbridge beats $prefix/share/mcpbridge" precedence
// the wire protocol spec documents.
func Load(dirs ...string) *LoadResult {
	out := &LoadResult{
		Configs: make(map[string]*Config),
	}

	for _, dir := range dirs {
		entries, err := os.ReadDir(dir)
		if err != nil {
			if errors.Is(err, os.ErrNotExist) {
				continue
			}
			out.Errors = append(out.Errors,
				fmt.Errorf("read dir %s: %w", dir, err))
			continue
		}

		sortDirEntries(entries)

		for _, e := range entries {
			if e.IsDir() {
				continue
			}
			name := e.Name()
			if !strings.HasSuffix(name, ".json") {
				continue
			}
			path := filepath.Join(dir, name)
			cfg, err := ParseFile(path)
			if err != nil {
				out.Errors = append(out.Errors, err)
				continue
			}
			if existing, ok := out.Configs[cfg.Name]; ok {
				slog.Warn("config: duplicate name; keeping earlier",
					"name", cfg.Name,
					"kept", existing.Path,
					"discarded", cfg.Path)
				continue
			}
			out.Configs[cfg.Name] = cfg
		}
	}

	return out
}

// Sort helper separated so it's easy to replace if we ever want a
// different ordering.
func sortDirEntries(entries []os.DirEntry) {
	for i := 1; i < len(entries); i++ {
		j := i
		for j > 0 && entries[j-1].Name() > entries[j].Name() {
			entries[j-1], entries[j] = entries[j], entries[j-1]
			j--
		}
	}
}
