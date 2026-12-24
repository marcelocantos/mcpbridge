// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

package config

import (
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

const stdioNoSource = `{
	"schema": 2,
	"name": "mnemo",
	"command": "/opt/homebrew/bin/mnemo"
}`

const stdioWithArgs = `{
	"schema": 2,
	"name": "mcp-foo",
	"command": "/usr/local/bin/mcp-foo",
	"args": ["--config", "/etc/foo.conf", "--quiet"]
}`

const httpBackend = `{
	"schema": 2,
	"name": "vellum",
	"url": "http://localhost:9000/mcp"
}`

// vestigialFields is a config with the old source/upgrade/check_interval
// fields that must still load successfully (forward compat).
const vestigialFields = `{
	"schema": 2,
	"name": "legacy",
	"command": "/opt/homebrew/bin/legacy",
	"source": {"type": "github", "repo": "foo/bar"},
	"upgrade": "auto",
	"check_interval": "1h"
}`

func TestParseStdio(t *testing.T) {
	cfg, err := ParseBytes("test.json", []byte(stdioNoSource))
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if cfg.Backend() != BackendStdio {
		t.Errorf("backend: got %v", cfg.Backend())
	}
	if cfg.Command != "/opt/homebrew/bin/mnemo" {
		t.Errorf("command: got %q", cfg.Command)
	}
	if len(cfg.Args) != 0 {
		t.Errorf("args: got %v", cfg.Args)
	}
	if cfg.URL != "" {
		t.Errorf("url should be empty for stdio config, got %q", cfg.URL)
	}
}

func TestParseStdioWithArgs(t *testing.T) {
	cfg, err := ParseBytes("test.json", []byte(stdioWithArgs))
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	want := []string{"--config", "/etc/foo.conf", "--quiet"}
	if len(cfg.Args) != len(want) {
		t.Fatalf("args length: got %d, want %d", len(cfg.Args), len(want))
	}
	for i, a := range want {
		if cfg.Args[i] != a {
			t.Errorf("args[%d]: got %q, want %q", i, cfg.Args[i], a)
		}
	}
}

func TestParseHTTP(t *testing.T) {
	cfg, err := ParseBytes("test.json", []byte(httpBackend))
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if cfg.Backend() != BackendHTTP {
		t.Errorf("backend: got %v", cfg.Backend())
	}
	if cfg.URL != "http://localhost:9000/mcp" {
		t.Errorf("url: got %q", cfg.URL)
	}
	if cfg.Command != "" {
		t.Errorf("command should be empty for http config, got %q", cfg.Command)
	}
}

func TestParseTildeExpansion(t *testing.T) {
	home, err := os.UserHomeDir()
	if err != nil {
		t.Skip("no HOME")
	}
	body := `{
		"schema": 2, "name": "x",
		"command": "~/bin/x"
	}`
	cfg, err := ParseBytes("test.json", []byte(body))
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	want := home + "/bin/x"
	if cfg.Command != want {
		t.Errorf("expanded command: got %q, want %q", cfg.Command, want)
	}
}

func TestParseRejectsConnectionShape(t *testing.T) {
	cases := map[string]string{
		"both command and url": `{
			"schema": 2, "name": "x",
			"command": "/bin/x", "url": "http://localhost/x"
		}`,
		"neither command nor url": `{
			"schema": 2, "name": "x"
		}`,
		"https url": `{
			"schema": 2, "name": "x",
			"url": "https://localhost/x"
		}`,
		"non-loopback url": `{
			"schema": 2, "name": "x",
			"url": "http://example.com/x"
		}`,
	}
	for label, body := range cases {
		t.Run(label, func(t *testing.T) {
			_, err := ParseBytes("test.json", []byte(body))
			if err == nil {
				t.Fatalf("expected error for %s", label)
			}
		})
	}
}

func TestParseRejectsSchemaV1WithMigration(t *testing.T) {
	data := []byte(`{
		"schema": 1, "name": "x"
	}`)
	_, err := ParseBytes("test.json", data)
	if err == nil {
		t.Fatal("expected error on schema v1")
	}
	if !strings.Contains(err.Error(), "schema v1 is not supported") {
		t.Errorf("error should mention schema v1: %v", err)
	}
	if !strings.Contains(err.Error(), `"command"`) {
		t.Errorf("error should mention command field as part of migration: %v", err)
	}
}

func TestParseRejectsBadSchema(t *testing.T) {
	data := []byte(`{
		"schema": 99, "name": "x",
		"command": "/bin/x"
	}`)
	_, err := ParseBytes("test.json", data)
	if err == nil {
		t.Fatal("expected error on unknown schema version")
	}
}

func TestParseRejectsMalformedJSON(t *testing.T) {
	_, err := ParseBytes("test.json", []byte(`{not json`))
	if err == nil {
		t.Fatal("expected error on malformed JSON")
	}
}

func TestParseRejectsMissingFields(t *testing.T) {
	cases := map[string]string{
		"missing schema": `{
			"name": "x", "command": "/bin/x"
		}`,
		"missing name": `{
			"schema": 2, "command": "/bin/x"
		}`,
	}
	for label, body := range cases {
		t.Run(label, func(t *testing.T) {
			_, err := ParseBytes("test.json", []byte(body))
			if err == nil {
				t.Fatalf("expected error for %s", label)
			}
		})
	}
}

// TestVestigialFieldsLoadSilently verifies that configs with the old
// source/upgrade/check_interval fields still load successfully.
// These fields were removed in T11; existing configs must not break.
func TestVestigialFieldsLoadSilently(t *testing.T) {
	cfg, err := ParseBytes("test.json", []byte(vestigialFields))
	if err != nil {
		t.Fatalf("old config with source/upgrade/check_interval should load: %v", err)
	}
	if cfg.Name != "legacy" {
		t.Errorf("name: got %q, want %q", cfg.Name, "legacy")
	}
	if cfg.Backend() != BackendStdio {
		t.Errorf("backend: got %v", cfg.Backend())
	}
}

func TestExpandTildeNoPrefix(t *testing.T) {
	got, err := ExpandTilde("/abs/path")
	if err != nil {
		t.Fatal(err)
	}
	if got != "/abs/path" {
		t.Errorf("non-tilde path mutated: got %q", got)
	}
}

func TestExpandTildeHome(t *testing.T) {
	home, err := os.UserHomeDir()
	if err != nil {
		t.Skip("no HOME")
	}
	got, err := ExpandTilde("~/bin/foo")
	if err != nil {
		t.Fatal(err)
	}
	if got != home+"/bin/foo" {
		t.Errorf("expanded: got %q", got)
	}
	got, err = ExpandTilde("~")
	if err != nil {
		t.Fatal(err)
	}
	if got != home {
		t.Errorf("bare ~ : got %q, want %q", got, home)
	}
}

func TestExpandTildeUnknownUser(t *testing.T) {
	_, err := ExpandTilde("~no-such-user-xyz/bin")
	if err == nil {
		t.Fatal("expected error for unknown user")
	}
}

func TestLoadDiscoversMultipleDirs(t *testing.T) {
	dirA := t.TempDir()
	dirB := t.TempDir()

	if err := os.WriteFile(filepath.Join(dirA, "mnemo.json"), []byte(`{
		"schema": 2, "name": "mnemo", "command": "/bin/mnemo"
	}`), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dirB, "foo.json"), []byte(`{
		"schema": 2, "name": "foo", "command": "/bin/foo"
	}`), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dirB, "mnemo.json"), []byte(`{
		"schema": 2, "name": "mnemo", "command": "/bin/mnemo-other"
	}`), 0o644); err != nil {
		t.Fatal(err)
	}

	res := Load(dirA, dirB)
	if len(res.Errors) != 0 {
		t.Errorf("unexpected errors: %v", res.Errors)
	}
	if len(res.Configs) != 2 {
		t.Errorf("want 2 configs, got %d: %v", len(res.Configs), res.Configs)
	}
	mnemo, ok := res.Configs["mnemo"]
	if !ok {
		t.Fatal("mnemo missing")
	}
	if mnemo.Command != "/bin/mnemo" {
		t.Errorf("earlier-dir-wins violated: got %q", mnemo.Command)
	}
	if _, ok := res.Configs["foo"]; !ok {
		t.Error("foo missing from second dir")
	}
}

func TestLoadCollectsPerFileErrors(t *testing.T) {
	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, "ok.json"), []byte(`{
		"schema": 2, "name": "ok", "command": "/bin/ok"
	}`), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "bad.json"),
		[]byte(`{not json`), 0o644); err != nil {
		t.Fatal(err)
	}

	res := Load(dir)
	if len(res.Configs) != 1 {
		t.Errorf("want 1 config, got %d", len(res.Configs))
	}
	if _, ok := res.Configs["ok"]; !ok {
		t.Error("ok config should be discovered despite bad neighbour")
	}
	if len(res.Errors) != 1 {
		t.Errorf("want 1 error, got %d", len(res.Errors))
	}
}

func TestLoadSkipsMissingDirs(t *testing.T) {
	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, "ok.json"), []byte(`{
		"schema": 2, "name": "ok", "command": "/bin/ok"
	}`), 0o644); err != nil {
		t.Fatal(err)
	}
	res := Load("/nonexistent/xyz", dir)
	if len(res.Errors) != 0 {
		t.Errorf("missing dir should be silent, got %v", res.Errors)
	}
	if len(res.Configs) != 1 {
		t.Errorf("want 1 config, got %d", len(res.Configs))
	}
}

// A FIFO or directory named *.json in a config directory must fail the
// load promptly: opening a FIFO with no writer blocks, and the
// daemon's discovery walk would hang before it could report why.
func TestLoadRefusesNonRegularFiles(t *testing.T) {
	dir := t.TempDir()
	if err := syscall.Mkfifo(filepath.Join(dir, "fifo.json"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Mkdir(filepath.Join(dir, "sub.json"), 0o700); err != nil {
		t.Fatal(err)
	}
	good := filepath.Join(dir, "good.json")
	if err := os.WriteFile(good, []byte(httpBackend), 0o600); err != nil {
		t.Fatal(err)
	}

	done := make(chan *LoadResult, 1)
	go func() { done <- Load(dir) }()
	if _, err := ParseFile(filepath.Join(dir, "sub.json")); err == nil ||
		!strings.Contains(err.Error(), "not a regular file") {
		t.Errorf("ParseFile on a directory: %v", err)
	}
	select {
	case res := <-done:
		// Load skips directories itself; the FIFO is the file it opens.
		if len(res.Errors) != 1 {
			t.Errorf("want 1 error (the FIFO), got %d: %v", len(res.Errors), res.Errors)
		}
		for _, e := range res.Errors {
			if !strings.Contains(e.Error(), "not a regular file") {
				t.Errorf("error should say not a regular file: %v", e)
			}
		}
		if _, ok := res.Configs["vellum"]; !ok {
			t.Error("the good config beside them should still load")
		}
	case <-time.After(5 * time.Second):
		t.Fatal("Load blocked on a FIFO")
	}
}

func TestParseRejectsHeaderShapes(t *testing.T) {
	cases := map[string]string{
		"relative path": `{"schema":2,"name":"x","url":"http://127.0.0.1:1/m",
			"headers_from_file":{"X-A":"creds/token"}}`,
		"unknown ~user": `{"schema":2,"name":"x","url":"http://127.0.0.1:1/m",
			"headers_from_file":{"X-A":"~no-such-user-mcpbridge/t"}}`,
		"duplicate key in one object": `{"schema":2,"name":"x","url":"http://127.0.0.1:1/m",
			"headers":{"X-A":"1","X-A":"2"}}`,
		"NUL escape": `{"schema":2,"name":"x","url":"http://127.0.0.1:1/m",
			"headers":{"X-A":"a\u0000b"}}`,
		"empty headers on a command backend": `{"schema":2,"name":"x","command":"/bin/echo",
			"headers":{}}`,
		"reserved Expect": `{"schema":2,"name":"x","url":"http://127.0.0.1:1/m",
			"headers":{"Expect":"100-continue"}}`,
		"CRLF in url": `{"schema":2,"name":"x","url":"http://127.0.0.1:1/m\r\nX: 1"}`,
	}
	for name, text := range cases {
		if _, err := ParseBytes("t.json", []byte(text)); err == nil {
			t.Errorf("%s: accepted", name)
		}
	}
	// Errors name headers, never a value.
	_, err := ParseBytes("t.json", []byte(`{"schema":2,"name":"x","url":"http://127.0.0.1:1/m",
		"headers":{"X-A":"secret-value\u0001"}}`))
	if err == nil || strings.Contains(err.Error(), "secret-value") {
		t.Errorf("error must exist and not echo the value: %v", err)
	}
}

// A refused URL may hold a credential (a userinfo, a token in the
// query). The error gives the reason and no part of the URL.
func TestRefusedURLIsNotEchoed(t *testing.T) {
	urls := []string{
		"http://user:SECRETPASSWORD@localhost/mcp",
		"http://SECRETTOKEN@127.0.0.1:9000/mcp",
		"https://localhost/mcp?token=SECRETQUERY",
		"http://example.com/SECRETPATH",
		"http://localhost:99999/mcp?token=SECRETQUERY",
		"http://[::1]x/SECRETPATH",
	}
	for _, u := range urls {
		_, err := ParseBytes("t.json", []byte(`{"schema":2,"name":"x","url":"`+u+`"}`))
		if err == nil {
			t.Errorf("%s: accepted", u)
			continue
		}
		if strings.Contains(err.Error(), "SECRET") {
			t.Errorf("the error repeats part of the url: %v", err)
		}
	}
}

// Keys are matched exactly. Struct decoding used to match "URL" onto
// url (and fold some non-ASCII letters), where the wrapper saw an
// unknown key.
func TestKeysAreCaseSensitive(t *testing.T) {
	if _, err := ParseBytes("t.json", []byte(
		`{"schema":2,"name":"x","command":"/bin/true","URL":"http://localhost/"}`)); err == nil {
		t.Error("a case-variant of a field name was accepted")
	}
	cfg, err := ParseBytes("t.json", []byte(
		`{"schema":2,"name":"x","command":"/bin/true","ſchema":1,"url2":"http://localhost/"}`))
	if err != nil {
		t.Fatalf("unknown keys must be ignored: %v", err)
	}
	if cfg.Schema != 2 || cfg.URL != "" || cfg.Backend() != BackendStdio {
		t.Errorf("unknown keys leaked into the config: %+v", cfg)
	}
}

// ParseBytes fills the same fields struct decoding used to.
func TestParsePopulatesHTTPFields(t *testing.T) {
	cfg, err := ParseBytes("t.json", []byte(`{"schema":2,"name":"s",
		"url":"http://[::1]:3030/mcp?user=me",
		"tool_call_timeout_ms":1000,
		"headers":{"X-A":"v"},
		"headers_from_file":{"X-B":"/tmp/cred"}}`))
	if err != nil {
		t.Fatal(err)
	}
	if cfg.URL != "http://[::1]:3030/mcp?user=me" || cfg.Headers["X-A"] != "v" ||
		cfg.HeadersFromFile["X-B"] != "/tmp/cred" || cfg.Name != "s" || cfg.Path != "t.json" {
		t.Errorf("fields not populated: %+v", cfg)
	}
}
