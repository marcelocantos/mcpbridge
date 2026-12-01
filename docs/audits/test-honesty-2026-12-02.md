# Test honesty audit — mcpbridge — 2026-12-02

Kind: `tests`. Method: reading only. No build, no test run, no daemon, no live state. Every finding is argued from the code and marked **by reading**.

Branch `filler/audit-tests-2026-12-02`. Vendored cJSON (`wrapper/vendor/cjson/`) is out of scope. In-scope checklist is `git ls-files` minus that tree: **103 files**.

Coverage: **103 of 103 files**.

## Checklist

- [x] .github/workflows/ci.yml
- [x] .github/workflows/release.yml
- [x] .gitignore
- [x] AGENTS.md
- [x] LICENSE
- [x] Makefile
- [x] NOTICES.md
- [x] README.md
- [x] STABILITY.md
- [x] agents-guide.md
- [x] bullseye.yaml
- [x] daemon/cmd/mcpbridge-daemon/main.go
- [x] daemon/cmd/mcpbridge-daemon/main_test.go
- [x] daemon/go.mod
- [x] daemon/go.sum
- [x] daemon/internal/config/config.go
- [x] daemon/internal/config/config_test.go
- [x] daemon/internal/config/corpus_test.go
- [x] daemon/internal/config/doc.go
- [x] daemon/internal/config/stability_doc_test.go
- [x] daemon/internal/socket/doc.go
- [x] daemon/internal/socket/path.go
- [x] daemon/internal/socket/path_test.go
- [x] daemon/internal/socket/protocol.go
- [x] daemon/internal/socket/protocol_test.go
- [x] daemon/internal/socket/race_test.go
- [x] daemon/internal/socket/server.go
- [x] daemon/internal/socket/server_test.go
- [x] daemon/internal/socket/singleton_test.go
- [x] daemon/internal/watcher/watcher.go
- [x] daemon/internal/watcher/watcher_test.go
- [x] docs/audit-log.md
- [x] docs/audit/fable-2026-07.md
- [x] docs/audits/entropy-audit-2026-08-22.md
- [x] docs/config-schema.md
- [x] docs/packaging.md
- [x] docs/wire-protocol.md
- [x] go.work
- [x] hygiene.yaml
- [x] launchd/com.marcelocantos.mcpbridge-daemon.plist
- [x] launchd/install.sh
- [x] launchd/run-mcpbridge-daemon.sh
- [x] packaging/homebrew/mcpbridge.rb
- [x] scripts/sign.sh
- [x] testdata/config-validation/cases.json
- [x] testdata/config-validation/configs/both-command-and-url.json
- [x] testdata/config-validation/configs/http-https-scheme.json
- [x] testdata/config-validation/configs/http-ipv4-loopback.json
- [x] testdata/config-validation/configs/http-ipv6-loopback-no-port.json
- [x] testdata/config-validation/configs/http-ipv6-loopback-port.json
- [x] testdata/config-validation/configs/http-localhost-suffix.json
- [x] testdata/config-validation/configs/http-localhost.json
- [x] testdata/config-validation/configs/http-missing-host.json
- [x] testdata/config-validation/configs/http-remote-host.json
- [x] testdata/config-validation/configs/missing-name.json
- [x] testdata/config-validation/configs/neither-command-nor-url.json
- [x] testdata/config-validation/configs/schema-v1.json
- [x] testdata/config-validation/configs/stdio-absolute.json
- [x] testdata/config-validation/configs/vestigial-scheduler-fields.json
- [x] wrapper/Makefile
- [x] wrapper/compile_flags.txt
- [x] wrapper/src/config.c
- [x] wrapper/src/config.h
- [x] wrapper/src/daemon_client.c
- [x] wrapper/src/daemon_client.h
- [x] wrapper/src/dispatch.c
- [x] wrapper/src/dispatch.h
- [x] wrapper/src/fsm.c
- [x] wrapper/src/fsm.h
- [x] wrapper/src/log.c
- [x] wrapper/src/log.h
- [x] wrapper/src/main.c
- [x] wrapper/src/mcp.c
- [x] wrapper/src/mcp.h
- [x] wrapper/src/transport.h
- [x] wrapper/src/transport_http.c
- [x] wrapper/src/transport_http.h
- [x] wrapper/src/transport_stdio.c
- [x] wrapper/src/transport_stdio.h
- [x] wrapper/src/util.c
- [x] wrapper/src/util.h
- [x] wrapper/tests/config_test.c
- [x] wrapper/tests/daemon_client_test.c
- [x] wrapper/tests/dispatch_test.c
- [x] wrapper/tests/e2e_child_death_inflight_test.sh
- [x] wrapper/tests/e2e_child_death_running_test.sh
- [x] wrapper/tests/e2e_daemon_outage_test.sh
- [x] wrapper/tests/e2e_http_dead_upstream_test.sh
- [x] wrapper/tests/e2e_http_reload_test.sh
- [x] wrapper/tests/e2e_http_session_invalid_call_test.sh
- [x] wrapper/tests/e2e_http_session_invalid_test.sh
- [x] wrapper/tests/e2e_http_upstream_error_test.sh
- [x] wrapper/tests/e2e_reload_inflight_test.sh
- [x] wrapper/tests/e2e_reload_test.sh
- [x] wrapper/tests/e2e_wrapper_test.sh
- [x] wrapper/tests/fake_echo.c
- [x] wrapper/tests/fake_http_mcp.c
- [x] wrapper/tests/fake_mcp.c
- [x] wrapper/tests/fsm_test.c
- [x] wrapper/tests/mcp_test.c
- [x] wrapper/tests/smoke_test.c
- [x] wrapper/tests/transport_http_test.c
- [x] wrapper/tests/transport_stdio_test.c

## Findings

### The wire round-trip keeps every payload field

Severity: **high**. These envelopes are the whole daemon protocol. A marshal or unmarshal that drops `name`, `child_binary`, `reason`, `code`, versions, or pids still passes, so a broken reload or register stays green.

File: [daemon/internal/socket/protocol_test.go](daemon/internal/socket/protocol_test.go) lines 39–51. **By reading.**

`TestEnvelopeRoundTrip` builds envelopes that carry `WrapperVersion`, `Pid`, `Name`, `ChildPid`, `ChildBinary`, `ConfigFound`, `OldVersion`, `NewVersion`, `Reason`, `AckSeq`, `Status`, `Code`, and `Detail`. After `Marshal` and `Unmarshal` it compares only `Type` and `Seq`. `protocol.go` `Marshal` is `json.Marshal` of the struct (lines 78–82) and `Unmarshal` is `json.Unmarshal` into the same struct (lines 87–98). Nothing else in this file checks that a non-zero payload field survives. `TestMarshalDefaultsVersion` checks only `V`.

Why it cannot fail: any change that still emits `"t"` and `"seq"` — dropping the rest, renaming a json tag, or zeroing a field before marshal — keeps this test green.

Smallest honest change, in `TestEnvelopeRoundTrip` after a successful unmarshal:

```go
if !reflect.DeepEqual(got, &want) {
    t.Errorf("round trip lost fields:\n got %+v\nwant %+v", got, want)
}
```

Add `"reflect"` to the import. The fixtures already set `V: 1`, and the zero-value fields (`ConfigFound: false`, empty strings) are what `omitempty` produces on the way back, so `DeepEqual` matches a correct codec and fails a codec that drops `Name` or `ChildBinary`.

### The race test fails when no client actually registers

Severity: **high**. [Makefile](Makefile) lines 37–43 say `-race` is the only enforcement of the conn-state contract, and this is the test that is supposed to exercise it. A handshake that never completes produces no race report and a pass.

File: [daemon/internal/socket/race_test.go](daemon/internal/socket/race_test.go) lines 59–88. **By reading.**

On dial failure the goroutine calls `registered.Done()` and returns (lines 61–64). On a later marshal, write, or read failure `ok` becomes false and is discarded (`_ = ok`, line 88). The parent only waits for `registered` and then 30ms (lines 94–96). There is no `t.Error`, no count of successful registers, and no check that `srv.Registrations()` is non-empty. `go test -race` fails only when the detector prints a race. Zero successful `register` messages means the `c.reg` write the comment describes never happens.

Why it cannot fail: stop the socket accepting, break `TypeRegister` handling, or drop every write, and the test still returns.

Smallest honest change, inside the client goroutine:

```go
c, err := net.Dial("unix", sock)
if err != nil {
    t.Errorf("dial: %v", err)
    registered.Done()
    return
}
// ... keep writeEnv / readLine ...
if !ok {
    t.Errorf("client %d never completed hello+register", i)
}
registered.Done()
```

Capture the loop index (`for i := 0; i < clients; i++ { i := i` or use the Go 1.22 loop var, which this module's `go 1.24` already does). `testing.T` is safe to call from these goroutines. A follow-up assertion after `registered.Wait()` that `len(srv.Registrations())` is not zero would catch a server that accepts TCP-level connections and then ignores the handshake. That call is on `server.go`, which this batch has not finished reading; add it only if `Registrations` is safe to call once the clients are idle.

### The default socket path is the per-user path the comment names

Severity: **high**. The socket is the trust boundary between every wrapper and the daemon. A path that moved to `/tmp/daemon.sock` is still absolute and still ends in `daemon.sock`, so this test stays green while the endpoint is replaceable by another user.

File: [daemon/internal/socket/path_test.go](daemon/internal/socket/path_test.go) lines 24–38, against [daemon/internal/socket/path.go](daemon/internal/socket/path.go) lines 14–45. **By reading.**

`TestDefaultSocketPath_EnvOverride` is a real assertion (the env value comes back unchanged). `TestDefaultSocketPath_PlatformDefault` clears `MCPBRIDGE_SOCKET` and then checks only `strings.HasSuffix(got, "/daemon.sock")` and `strings.HasPrefix(got, "/")`. `DefaultSocketPath` on darwin returns `$HOME/Library/Caches/mcpbridge/daemon.sock`. On linux it returns `$XDG_RUNTIME_DIR/mcpbridge/daemon.sock` or `$TMPDIR/mcpbridge-$UID/daemon.sock`. None of those segments are asserted. `TestEnsureSocketDir_CreatesWith0700` uses `t.TempDir()`, not the default path, so it does not lock this either.

Smallest honest change, replacing the two suffix/prefix checks:

```go
home, err := os.UserHomeDir()
if err != nil {
    t.Fatal(err)
}
var want string
switch runtime.GOOS {
case "darwin":
    want = filepath.Join(home, "Library", "Caches", "mcpbridge", "daemon.sock")
case "linux":
    if xdg := os.Getenv("XDG_RUNTIME_DIR"); xdg != "" {
        want = filepath.Join(xdg, "mcpbridge", "daemon.sock")
    } else {
        u, err := user.Current()
        if err != nil {
            t.Fatal(err)
        }
        tmp := os.Getenv("TMPDIR")
        if tmp == "" {
            tmp = "/tmp"
        }
        want = filepath.Join(tmp, "mcpbridge-"+u.Uid, "daemon.sock")
    }
default:
    t.Fatalf("no expected path for GOOS %s", runtime.GOOS)
}
if got != want {
    t.Errorf("got %q, want %q", got, want)
}
```

### Tightening an existing socket directory is what the test checks

Severity: **medium**. The chmod exists because `MkdirAll` will not tighten a directory that is already there (`path.go` lines 69–72). The test never builds that situation, and it treats mode `0000` as success. Deleting the chmod, or ignoring a failed chmod on a fresh directory, stays green under a normal umask because `MkdirAll(dir, 0o700)` already created `0700`.

File: [daemon/internal/socket/path_test.go](daemon/internal/socket/path_test.go) lines 41–57 and [daemon/internal/socket/path.go](daemon/internal/socket/path.go) lines 64–73. **By reading.**

The assertion is `perm&0o077 != 0`. That passes for `0700` and also for `0000`, `0100`, and `0600`. The function comment promises mode `0700`. The error from `os.Chmod` is discarded, so a caller cannot observe a failed tighten; this test cannot observe it either, because the parent is created by the function under test.

Smallest honest change: create the directory first, loose, then call the function, and demand `0700`.

```go
func TestEnsureSocketDir_TightensExistingDir(t *testing.T) {
    tmp := t.TempDir()
    dir := filepath.Join(tmp, "loose")
    if err := os.Mkdir(dir, 0o777); err != nil {
        t.Fatal(err)
    }
    got, err := EnsureSocketDir(filepath.Join(dir, "daemon.sock"))
    if err != nil {
        t.Fatal(err)
    }
    info, err := os.Stat(got)
    if err != nil {
        t.Fatal(err)
    }
    if info.Mode().Perm() != 0o700 {
        t.Errorf("socket dir mode = %o, want 0700", info.Mode().Perm())
    }
}
```

Making the product honest as well means returning the `Chmod` error instead of `_ = os.Chmod(...)`. The test above fails if that line is removed, which the current test does not. Confirm with `cd daemon && go test -count=1 -run TestEnsureSocketDir ./internal/socket/` (not run here).

### A missing corpus fixture is a failure, including for invalid cases

Severity: **medium**. The C and Go corpus tests are the only thing that forces the two validators to agree ([wrapper/Makefile](wrapper/Makefile) lines 120–122). The Go test fails if a fixture cannot be read ([corpus_test.go](daemon/internal/config/corpus_test.go) lines 45–48). The C test does not.

File: [wrapper/tests/config_test.c](wrapper/tests/config_test.c) lines 96–114. **By reading.**

`config_load` of a missing path returns NULL. For a case with `"valid": false` the test treats NULL as the expected rejection (`accepted != want` is false) and passes. A typo in `cases.json` `"file"`, or a deleted invalid fixture, makes the C gate green while the case was not executed. Valid cases still fail, so the hole is one-sided. A short `fread` in `read_file` (lines 60–62) also accepts a truncated buffer with no check that `got == size`; that can turn a valid fixture into a parse error. The Go side reads with `os.ReadFile` and would not match that false rejection, so the two gates can disagree for a reason that is the test, not the validators.

Smallest honest change, before `config_load`:

```c
char *body = read_file(config_path);
if (body == NULL) {
    fprintf(stderr, "FAIL %s: fixture missing or unreadable\n",
            file->valuestring);
    fail_count++;
    continue;
}
free(body);
```

And in `read_file`, after `fread`:

```c
if (got != (size_t)size) {
    free(buf);
    fclose(f);
    return NULL;
}
```

(`fclose` is currently before the length check; move it to after the comparison, or `fclose` once on every path.)

### codesign failure fails the macOS build when signing is required

Severity: **medium**. macOS CI runs `make`, which runs this script for both binaries. A missing Developer ID or a `codesign` error leaves an ad-hoc binary and a green build. The script says that on purpose for local checkouts; CI never sets a switch that means the opposite.

File: [scripts/sign.sh](scripts/sign.sh) lines 10–11 and 30–36, called from [Makefile](Makefile) line 21 and [wrapper/Makefile](wrapper/Makefile) line 69. **By reading.**

Both call sites are guarded by `uname -s = Darwin`, so Ubuntu CI never runs the script. macOS CI does. On failure the script prints and falls off the end, which is exit 0 under `set -e` because the last `echo` succeeds. There is no test that the built binary's identifier or team matches.

Smallest honest change, at the failure branch of `sign.sh`:

```sh
else
  echo "could not sign $target as $identifier; it stays ad hoc: $out" >&2
  if [ "${SIGN_REQUIRED:-}" = 1 ]; then
    exit 1
  fi
fi
```

In [.github/workflows/ci.yml](.github/workflows/ci.yml), on the Build step:

```yaml
- name: Build
  env:
    SIGN_REQUIRED: ${{ matrix.os == 'macos-latest' && '1' || '0' }}
  run: make
```

Linux does not call the script, so the variable is harmless there. Confirm with a dry reading of `make -n` on Darwin, or by running `SIGN_IDENTITY=bogus SIGN_REQUIRED=1 scripts/sign.sh com.marcelocantos.mcpbridge /bin/ls` on a Mac (not run here). A bogus identity is what the script comment says tests use; today that command exits 0.

### A release tarball without its docs fails packaging

Severity: **low**. The Test step still runs `make test`. The Package step can upload a tarball that silently dropped `LICENSE`, `README.md`, `agents-guide.md`, and `docs/`.

File: [.github/workflows/release.yml](.github/workflows/release.yml) lines 71–74. **By reading.**

```yaml
cp LICENSE NOTICES.md README.md agents-guide.md "$STAGE/" 2>/dev/null || true
mkdir -p "$STAGE/docs"
cp docs/wire-protocol.md docs/config-schema.md docs/packaging.md \
   "$STAGE/docs/" 2>/dev/null || true
```

`|| true` turns a missing source into success. The same job's `homebrew` step sets `skip_checksum: true` (line 119) and its `test:` block (lines 116–118) only runs `--version` on both binaries. **By reading** [packaging/homebrew/mcpbridge.rb](packaging/homebrew/mcpbridge.rb) lines 12–13, `sha256` is the literal `REPLACE_ME_ON_RELEASE`. The releaser is told not to fill it. The formula's own `test do` (lines 68–71) does `assert_match version` on both binaries and can fail, and no `make test` or pull-request job runs `brew test`. [docs/packaging.md](docs/packaging.md) still describes the checksum as a manual follow-up. The checked-in formula is also a v0.1.0 fossil (tag URL, and caveats that still show `"args": ["--", "real-mcp-server"]`). The releaser does not install this file; CI stays green while the template rots. That is a second source of the formula, not a second hollow test.

Smallest honest change: delete both `2>/dev/null || true` suffixes so `cp` failing the step is the gate. Leave `skip_checksum` for the packaging-doc batch unless the action's contract is already known to the owner.

### STABILITY.md exemptions are checked against the file they name

Severity: **medium**. This test is the ratchet that caught scheduler fields left in the contract after v0.8.0 (the comment at lines 15–18). The escape hatch is an in-test map the test never opens.

File: [daemon/internal/config/stability_doc_test.go](daemon/internal/config/stability_doc_test.go) lines 34–41 and 92–107 and 129–131. **By reading.** The finding is about the test's own inputs. [STABILITY.md](STABILITY.md) was read afterwards; the test still never opens it.

`wrapperOnlyFields` maps `tool_call_timeout_ms` to `wrapper/src/config.h`. The test copies those keys into `known` and then skips any documented field that is in the map. It never reads `config.h`. Adding a name to the map makes a stale contract row pass. The path string is unused.

`TestStabilityDocEnvVarsExist` uses `strings.Contains(source, name)` (line 101). `source` is every non-test `.go`, `.c`, and `.h` file concatenated. A longer token that contains the documented name (`MCPBRIDGE_SOCKET` inside `MCPBRIDGE_SOCKET_PATH`, or the name in a comment) satisfies the check. A line of the doc that contains the substring `retired` anywhere (line 97, case-insensitive) skips every env var on that line, including a row that says a variable is not retired.

The zero-row guard on the config table (lines 170–173) is honest: a renamed heading fails `TestStabilityDocConfigFieldsExist` via the fatal at line 146, and a table the regex no longer matches fails the `found == 0` check.

Smallest honest change:

```go
for name, rel := range wrapperOnlyFields {
    data, err := os.ReadFile(filepath.Join(repoRoot, rel))
    if err != nil || !bytes.Contains(data, []byte(name)) {
        t.Errorf("wrapperOnlyFields[%q] not present in %s", name, rel)
    }
    known[name] = true
}
```

And for env vars, reject a substring hit:

```go
pat := regexp.MustCompile(`(?:^|[^A-Z0-9_])` + regexp.QuoteMeta(name) + `(?:[^A-Z0-9_]|$)`)
if !pat.MatchString(source) {
    t.Errorf(...)
}
```

Drop the `retired` skip, or require the cell to be exactly the word `retired` in its own column, so the word in a neighbour cell cannot hide the name. `config.h` is unread in this batch; if the identifier is absent there, the new check fails on the current tree. That is the point. Confirm with `cd daemon && go test -count=1 -run 'TestStabilityDoc' ./internal/config/` (not run here).

### Hygiene claims that CI never executes

Severity: **medium**. Items marked `enforce: blocking` for GitHub settings are not a gate unless someone runs `/hygiene` by hand. A regression in secret scanning or merge settings stays green on every push.

File: [hygiene.yaml](hygiene.yaml) lines 115–134 and 335–342, against [.github/workflows/ci.yml](.github/workflows/ci.yml) lines 34–38 and [Makefile](Makefile) lines 30–43. **By reading.**

CI's only steps are checkout, setup-go, an environment print, `make`, and `make test`. `make test` is `wrapper-test` plus `go test -race ./...`. `make bullseye` (gofmt, `go vet`, and a clean-tree check, Makefile lines 66–76) is not a CI step. Nothing in `Makefile`, `wrapper/Makefile`, `ci.yml`, or `release.yml` invokes the hygiene skill or `gh api` for:

- `security.github-secret-scan` and `security.secret-scan-push` (`state: enforced`, `enforce: blocking`)
- `governance.squash-only` (`state: enforced`, `enforce: blocking`)

`release.semver-minor` (hygiene.yaml lines 269–277) is a real command (`git tag` must all match `vMAJOR.MINOR.0`), and it also does not appear in CI or either Makefile. `quality.gofmt-ci` (lines 207–218) already records that formatting is not in CI. That record is accurate. The enforced GitHub-setting items have no such honesty: their `evidence` is a live account setting, and no workflow fetches it.

This is not "the yaml text cannot fail." It is a gate that no gate runs.

Smallest honest change: a CI job that runs the repo's hygiene checker, or, if that stays manual, stop marking those three items `enforce: blocking` until a workflow runs them. Do not invent a checker in this audit.

`agent.repo-agents-md` (lines 510–520) says `AGENTS.md` is absent and `state: planned`. `git ls-files` lists `AGENTS.md`, and the file is the 21-line agent note at the repo root. The absence claim is already false.

`tool_call_timeout_ms` is present in [wrapper/src/config.h](wrapper/src/config.h) line 50. The stricter stability check in the previous finding would pass on this tree. The hole is the next name added to the map.

### A rejected hello is a closed connection, not a timeout

Severity: **high**. Version negotiation is the first byte a wrapper sends. A daemon that accepts `v=99` and sits in `readEnvelope` forever is green.

File: [daemon/internal/socket/server_test.go](daemon/internal/socket/server_test.go) lines 249–261, against [daemon/internal/socket/server.go](daemon/internal/socket/server.go) lines 374–388. **By reading.**

The test writes a hello with `v=99` and ignores the write error. It then reads with a one-second deadline. The only failure is `err == nil && n > 0`. `os.ErrDeadlineExceeded`, `EAGAIN`, `ECONNRESET`, and a zero-length read all pass. [protocol.go](daemon/internal/socket/protocol.go) lines 92–94 reject `v != 1` inside `Unmarshal`, and `serve` returns without `sendError`, so today's code closes the socket and the read sees EOF. Delete that `return` (or stop closing on unmarshal failure) and the read hits the deadline. The deadline error is not `nil`, so the test passes.

Smallest honest change, replacing the read check:

```go
n, err := c.Read(buf)
if errors.Is(err, os.ErrDeadlineExceeded) || (err == nil && n == 0) {
    t.Fatalf("server left the v=99 connection open (n=%d err=%v)", n, err)
}
if err == nil && n > 0 {
    t.Fatalf("server answered a bad version with %q, want a closed connection", buf[:n])
}
```

Check the write too (`if _, err := c.Write(...); err != nil { t.Fatal(err) }`). Confirm with `cd daemon && go test -count=1 -run TestServer_RejectsHelloWithBadVersion ./internal/socket/` after temporarily ignoring unknown versions (not run here).

### Deregister drops the registration while the client still holds the socket

Severity: **medium**. `TypeDeregister` and "the TCP connection closed" both end in `cleanup`, which deletes `s.conns` ([server.go](daemon/internal/socket/server.go) lines 474–476 and 539–549). The test closes from the client, so it cannot tell those apart.

File: [daemon/internal/socket/server_test.go](daemon/internal/socket/server_test.go) lines 222–236. **By reading.**

`data, _ := env.Marshal()` and `_, _ = conn.Write(...)` discard a failed write. `conn.Close()` then makes `serve` see EOF and return. A server that logs `TypeDeregister` as "unexpected" and keeps reading still passes, because the client's `Close` is what removes the registration. A wrapper that sends deregister and keeps the socket open (waiting for the server to drop it) would stay in `Registrations` and keep receiving reloads.

Smallest honest change: do not close from the client until the assertion has had a chance to fail.

```go
data, err := env.Marshal()
if err != nil {
    t.Fatal(err)
}
if _, err := conn.Write(append(data, '\n')); err != nil {
    t.Fatal(err)
}
_ = conn.SetReadDeadline(time.Now().Add(time.Second))
buf := make([]byte, 8)
if _, err := conn.Read(buf); errors.Is(err, os.ErrDeadlineExceeded) {
    t.Fatal("server ignored deregister and left the socket open")
}
deadline := time.Now().Add(time.Second)
for time.Now().Before(deadline) {
    if len(srv.Registrations()) == 0 {
        return
    }
    time.Sleep(10 * time.Millisecond)
}
t.Fatalf("registration still present: %+v", srv.Registrations())
```

### register_ok reports the lookup's polling bit for both names

Severity: **medium**. `polling` is vestigial but still on the wire. `main` always sends false ([main.go](daemon/cmd/mcpbridge-daemon/main.go) lines 158–166). The one test that passes a lookup which returns true never checks the false side.

File: [daemon/internal/socket/server_test.go](daemon/internal/socket/server_test.go) lines 123–146. **By reading.**

For `"mnemo"` both `ConfigFound` and `Polling` are asserted true. For `"unknown"` only `ConfigFound` is asserted false. A server that sets `Polling: true` for every successful register passes. `dialAndHandshake` (lines 77–90) also checks only the envelope type, so `AckSeq` and `DaemonVersion` on `hello_ok` are never compared with the hello's `Seq` or with `DaemonVersion`. A hello_ok that acks the wrong sequence stays green. `TestServer_BroadcastReload` does check `Type`, `Name`, and `Reason` on a reload (lines 196–204). That one is honest.

Smallest honest change, after the unknown handshake:

```go
if ok2.Polling {
    t.Errorf("unknown: want polling=false, got true")
}
if ok.AckSeq != 2 {
    t.Errorf("register_ok ack_seq = %d, want 2", ok.AckSeq)
}
```

And in `dialAndHandshake`, after reading `helloOK`:

```go
if helloOK.AckSeq != 1 {
    t.Fatalf("hello_ok ack_seq = %d, want 1", helloOK.AckSeq)
}
if helloOK.DaemonVersion != DaemonVersion {
    t.Fatalf("hello_ok daemon_version = %q, want %q", helloOK.DaemonVersion, DaemonVersion)
}
```

### A symlink retarget is what the watcher calls a binary change

Severity: **high**. The production event is Homebrew repointing `bin/<name>` at a new Cellar path. The tests overwrite a regular file. `os.Stat` and `os.Lstat` agree on a regular file, so replacing `Stat` with `Lstat` in `statSig` stays green and then misses the upgrade the comment exists for.

File: [daemon/internal/watcher/watcher_test.go](daemon/internal/watcher/watcher_test.go) lines 64–101, against [daemon/internal/watcher/watcher.go](daemon/internal/watcher/watcher.go) lines 343–350. **By reading.**

`TestWatcher_DetectsWriteAndFiresReload` does `os.WriteFile` on the tracked path. `statSig` documents why it uses `Stat` and not `Lstat`: "a Homebrew upgrade repoints bin/<name> at a new Cellar path, and it is the target's revision that matters." No test creates that symlink. `TestWatcher_ChangeDetectionRequiresRealChange` also writes a regular file. `fakeBcast.ReloadName` always returns 1 and records the last name; the watcher ignores the return value (lines 363–365), so the fake does not hide a routing bug inside the watcher. It also does not exercise `socket.Server.ReloadName`, which is a different untested path below.

Smallest honest change, a new test:

```go
func TestWatcher_SymlinkRetargetFiresReload(t *testing.T) {
    dir := shortTempDir(t)
    v1 := filepath.Join(dir, "v1")
    v2 := filepath.Join(dir, "v2")
    link := filepath.Join(dir, "mnemo")
    if err := os.WriteFile(v1, []byte("one"), 0o755); err != nil {
        t.Fatal(err)
    }
    if err := os.WriteFile(v2, []byte("two!!"), 0o755); err != nil {
        t.Fatal(err)
    }
    if err := os.Symlink(v1, link); err != nil {
        t.Fatal(err)
    }
    bc := &fakeBcast{}
    w, _ := startWatcher(t, bc)
    if err := w.Track(1, "mnemo", link); err != nil {
        t.Fatal(err)
    }
    if err := os.Remove(link); err != nil {
        t.Fatal(err)
    }
    if err := os.Symlink(v2, link); err != nil {
        t.Fatal(err)
    }
    deadline := time.Now().Add(time.Second)
    for time.Now().Before(deadline) && bc.count.Load() == 0 {
        time.Sleep(20 * time.Millisecond)
    }
    if bc.count.Load() == 0 {
        t.Fatal("repointing the symlink did not reload")
    }
}
```

The two targets have different sizes so a one-second mtime granularity cannot hide the change. Confirm with `cd daemon && go test -count=1 -run TestWatcher_SymlinkRetarget ./internal/watcher/` (not run here). On a platform where replacing a symlink does not emit `Write|Create|Rename`, this test fails closed instead of skipping; that failure is the evidence the event source needs a different op mask, which a skip would bury.

### Watcher negative tests fail when the setup write did not happen

Severity: **medium**. A test that accepts "no reload" after ignoring the error from the write that was supposed to prove a negative is green when the write never reached disk.

File: [daemon/internal/watcher/watcher_test.go](daemon/internal/watcher/watcher_test.go) lines 104–170. **By reading.**

`TestWatcher_IgnoresUnrelatedFiles` ignores both `os.WriteFile` errors. If neither write happens, `count` stays 0 and the test passes. `TestWatcher_UntrackStopsFiring` ignores the `WriteFile` error and the `Track` error. If `Track` fails, `Untrack` is a no-op, the later write (even if it succeeds) is unwatched, `count` stays 0, and the test passes. `TestWatcher_CoalescesRapidEvents` ignores `Track`'s error too, but it expects `count == 1`, so a failed `Track` fails the test. The positive tests are the honest pattern: `TestWatcher_DetectsWriteAndFiresReload` uses `t.Fatal` on setup errors.

`TestWatcher_ExecutingBinaryDoesNotFireReload` calls `buildHelperBinary`, which `t.Skipf`s when `go build` fails (lines 299–301). The comment explains why a copied `/bin/echo` or a shell script would make this regression pass vacuously. Skip is better than that fake. It still lets `go test` exit 0 when the only test of "exec must not reload" did not run. CI has a Go toolchain, so this does not always fire. It fires whenever the helper build fails, and the package stays green.

Smallest honest change: `t.Fatal` on every `WriteFile` and `Track` in the three tests above, and replace the `t.Skipf` with `t.Fatalf` so a missing helper fails the gate that already requires Go.

### smoke_test runs the wrapper binary

Severity: **high**. The file header is the claim a reader (and a green `make test` line that prints `smoke_test: ok`) treats as the harness check. The body never creates a process.

File: [wrapper/tests/smoke_test.c](wrapper/tests/smoke_test.c) lines 4–6 and 66–77. **By reading.**

The comment says the built `mcpbridge` binary answers `--version` and `--help` with exit 0, and that this proves the harness is wired. `main` calls `test_str_eq`, `test_str_has_prefix`, `test_xalloc`, and `test_log_level`. Those four have real assertions and can fail. Nothing in [wrapper/Makefile](wrapper/Makefile) `test` (lines 140–166) execs `./mcpbridge --version` or `--help`. CI runs that target and nothing else. `xmalloc`'s `CHECK(p != NULL)` cannot fail on its own: [util.c](wrapper/src/util.c) lines 30–38 abort on `NULL`, so the check is true whenever the call returns. That part is harmless. The missing binary invocation is not.

`test_names` in [wrapper/tests/fsm_test.c](wrapper/tests/fsm_test.c) lines 201–207 has the same shape for a smaller surface: it checks `fsm_state_name(...) != NULL`. [fsm.c](wrapper/src/fsm.c) lines 91–112 never return NULL; the fallback is `"?"`. A function that returns `"nope"` for `FSM_RUNNING` passes. The transition tests compare enum values and are honest; they cover every outgoing edge drawn in [fsm.h](wrapper/src/fsm.h) lines 26–41. They do not cover `fsm_step(NULL)` (returns `FSM_FAILED`, [fsm.c](wrapper/src/fsm.c) lines 20–22) or `STARTING` absorbing `TRANSPORT_STARTED`. Low next to the smoke gap.

Smallest honest change for the smoke file: keep the util checks, and add a spawn of the built binary. The Makefile already builds `mcpbridge` before `test`.

```c
static void test_cli(const char *flag) {
    pid_t pid = fork();
    CHECK(pid >= 0, "fork");
    if (pid == 0) {
        execl("./mcpbridge", "mcpbridge", flag, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid, "wait");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, flag);
}
```

Call `test_cli("--version")` and `test_cli("--help")` from `main`. Needs `unistd.h` and `sys/wait.h`. Confirm with `cd wrapper && make test` (not run here). A binary that fails to link still fails earlier in `make`; a binary that exits 2 on `--help` fails this check, which nothing does today.

### The stdio transport test's over-cap case can fail

Severity: none as a dishonest test. Recorded so a later reader does not re-derive it. **By reading** [wrapper/tests/transport_stdio_test.c](wrapper/tests/transport_stdio_test.c) lines 242–281.

`test_payload_over_cap` asserts `EPROTO`, `coll.count == 0`, and that a later in-cap line still round-trips. `test_exec_failure` asserts EOF and exit status 127. `test_round_trip` compares payload bytes. `collect_message` silently truncates into a 256-byte buffer (lines 61–70) but every asserted payload is shorter than that, and the over-cap case asserts that nothing was delivered, so the truncation cannot turn a delivered prefix into a pass. [transport_stdio.c](wrapper/src/transport_stdio.c) lines 275–285 set `errno` to `EPROTO` and return -1 on `MCP_READER_TOO_LONG`, so an implementation that swallowed the over-cap line would fail this test. [mcp.c](wrapper/src/mcp.c) lines 900–935 pop every complete line first, then return `MCP_READER_TOO_LONG` once and leave later lines poppable (`test_reader_overflow` in [mcp_test.c](wrapper/tests/mcp_test.c) lines 489–506 asserts that). `stdio_pump` returns -1 without resetting the reader, so the follow-up `still-alive` line in this test can fail if resync breaks. That is the honest direction. `e2e_child_death_running_test.sh` exits 0 only after `kill -0` shows the wrapper is gone (lines 90–94), and `fail`s if it is still alive at 2 seconds. That `exit 0` is the success path, not a swallowed failure. It does not check the wrapper's status word, only that the process exited. A crash for an unrelated reason after initialize would also pass. Ranked below.

### The daemon-client integration test fails when the daemon does not start

Severity: **high**. This is the only test that fork/execs the real `mcpbridge-daemon` ([wrapper/Makefile](wrapper/Makefile) lines 131–135). A daemon that crashes before `listen`, or a test run whose binary is missing, is a pass.

File: [wrapper/tests/daemon_client_test.c](wrapper/tests/daemon_client_test.c) lines 125–130 and 191–202. **By reading.**

`test_handshake` prints `SKIP: daemon could not be started` and returns. `fail_count` is unchanged. `main` then prints `daemon_client_test: ok` and returns 0. `start_daemon` returns -1 both when the binary is absent (lines 85–87) and when the socket does not appear within 5 seconds (lines 107–111), which is the crash-before-listen case. `make test` builds the daemon first, so a missing binary is rare in CI. A daemon that exits during startup is not rare, and this test is the one that would have seen it.

The handshake assertions that do run are real: reload kind, reason `"manual"`, and `reload_ack` send (lines 157–172). They are skipped along with the rest.

Smallest honest change:

```c
if (start_daemon(&cd) != 0) {
    fprintf(stderr, "FAIL: daemon could not be started\n");
    return 1;
}
```

`test_handshake` is `void`. Make it return `int`, and in `main`:

```c
if (test_handshake() != 0) {
    return 1;
}
```

### The two config validators agree on userinfo and on tool_call_timeout_ms

Severity: **high**. The shared corpus exists because the validators already drifted once on `http://[::1]/mcp` ([config.c](wrapper/src/config.c) lines 119–126). The same split is open on two shapes the corpus does not name, so both gates stay green.

Files: [wrapper/src/config.c](wrapper/src/config.c) lines 108–176 and 257–268, [daemon/internal/config/config.go](daemon/internal/config/config.go) lines 150–163, [testdata/config-validation/cases.json](testdata/config-validation/cases.json). **By reading.**

`validate_url` takes the host as the bytes after `http://` until `:`, `/`, or the IPv6 brackets. `http://user@127.0.0.1/mcp` has host `user@127.0.0.1`, which is not `127.0.0.1`, so the wrapper rejects it. Go's `url.Parse` then `Hostname()` strips userinfo and returns `127.0.0.1`, and `isLoopback` accepts it. A config the daemon discovers and the wrapper refuses at `connect` is the failure the corpus comment describes.

`tool_call_timeout_ms` is parsed by the wrapper (negative rejected, default 300000). The Go `Config` struct has no such field. `json.Unmarshal` ignores it, so `{"schema":2,"name":"x","command":"/bin/x","tool_call_timeout_ms":-1}` is valid to the daemon and invalid to the wrapper. [e2e_http_dead_upstream_test.sh](wrapper/tests/e2e_http_dead_upstream_test.sh) lines 111–120 write that field and only the wrapper reads it. No corpus case covers it. Relative commands are accepted by both (`expand_tilde` duplicates a path that does not start with `~`; Go does the same). That part is agreement, still untested.

Smallest honest change: add two fixtures and two `cases.json` rows.

`testdata/config-validation/configs/http-userinfo.json`:

```json
{"schema":2,"name":"http-userinfo","url":"http://user@127.0.0.1/mcp"}
```

`testdata/config-validation/configs/timeout-negative.json`:

```json
{"schema":2,"name":"timeout-negative","command":"/bin/echo","tool_call_timeout_ms":-1}
```

```json
{"file":"http-userinfo.json","valid":false,"why":"userinfo is not part of the loopback host"},
{"file":"timeout-negative.json","valid":false,"why":"tool_call_timeout_ms must be a non-negative integer"}
```

The C test will reject both today. The Go test will accept both today, and `make test` goes red until `ParseBytes` rejects userinfo and a negative timeout. Rejecting userinfo in Go is `if u.User != nil { return error }`. The timeout check belongs in `ParseBytes` even though the daemon does not use the value, because this package is the second validator of one schema. Confirm with `cd daemon && go test -count=1 -run TestSharedCorpus ./internal/config/` and `cd wrapper && ./tests/config_test` (not run here).

### An oversized or corrupt daemon envelope is not a success-shaped "no event"

Severity: **medium**. The stdio and HTTP transports treat an over-cap line as `EPROTO` so the agent gets an error. The daemon client drops it and tells the caller to poll again.

File: [wrapper/src/daemon_client.c](wrapper/src/daemon_client.c) lines 73–75 and 323–334, header contract at [daemon_client.h](wrapper/src/daemon_client.h) lines 89–92. **By reading.** No test feeds these inputs. [daemon_client_test.c](wrapper/tests/daemon_client_test.c) only does the happy handshake.

`read_line_blocking` on `MCP_READER_TOO_LONG` logs "dropped oversized envelope line" and `continue`s. The next line is then eligible to be the `hello_ok`. A daemon that prefixes a huge line in front of a real `hello_ok` still handshakes. `daemon_client_try_read` on the same code sets `DAEMON_EV_NONE` and returns 0, which the header defines as "no complete envelope buffered". Bad JSON does the same (lines 331–334) instead of the documented `-1`. The event loop cannot tell "need more bytes" from "threw away a line".

Smallest honest change: on `MCP_READER_TOO_LONG` and on parse failure, return `-1` with `errno = EPROTO`, and stop the handshake. A unit test can feed `mcp_reader` only if `try_read` is given a socketpair; the paste-ready assertion is the return code:

```c
/* after writing an over-cap line then a real {"t":"reload",...}\n to the peer */
int r = daemon_client_try_read(dc, &ev);
CHECK(r == -1 && errno == EPROTO, "over-cap envelope is an error, not 'no event'");
```

`mcp_reader_pop` does return the following line after `TOO_LONG` ([mcp.c](wrapper/src/mcp.c) lines 900–935), so a huge prefix plus a real `hello_ok` still handshakes today. The assertion above fails on that code.

### stdio stop reports the child dead only when waitpid says so

Severity: **medium**. `test_round_trip` treats return 0 and `pid == -1` as "stopped" ([transport_stdio_test.c](wrapper/tests/transport_stdio_test.c) lines 127–129).

File: [wrapper/src/transport_stdio.c](wrapper/src/transport_stdio.c) lines 217–229. **By reading.**

After `SIGKILL`, if `waitpid_with_deadline` returns 0 the function logs and falls through to `done`, which sets `s->pid = -1` and returns 0. The test cannot fail. A child that survives the kill looks stopped.

Smallest honest change, before `done`:

```c
if (r == 0) {
    log_error("stdio_stop: child %d did not die even after SIGKILL", (int)s->pid);
    errno = ETIMEDOUT;
    close_fd(&s->stdout_fd);
    return -1;
}
```

Leave `s->pid` set so a later `transport_stdio_reap` can still collect it.

### A reload-during-call test fails when no reload happened

Severity: **high**. This script is the regression for "a reload stranded the in-flight id". If the SIGHUP hits before the wrapper has registered, or `BroadcastReload` notifies nobody, the original child still answers both calls and the script prints ok.

File: [wrapper/tests/e2e_reload_inflight_test.sh](wrapper/tests/e2e_reload_inflight_test.sh) lines 108–127. **By reading.**

It checks `'"id":2'` and `'"id":3'` in stdout. [fake_mcp.c](wrapper/tests/fake_mcp.c) `handle_tools_call` sleeps `FAKE_MCP_CALL_DELAY_MS` and then returns a normal result (lines 94–123). That delay makes the window real when the reload arrives. Nothing checks `reload_ack`, a second child, or `list_changed`. [e2e_reload_test.sh](wrapper/tests/e2e_reload_test.sh) lines 158–190 does check a single `serverInfo`, three `list_changed` notifications, and `reload_ack`. The in-flight script dropped those. [e2e_child_death_inflight_test.sh](wrapper/tests/e2e_child_death_inflight_test.sh) kills the child, so a missed reload exits the wrapper (the running-death contract) and the later id fails. That one can fail. The plain in-flight one cannot, when the reload is a no-op.

Smallest honest change, after the id 3 check, copied from the idle reload script:

```sh
init_count=$(grep -c '"serverInfo"' "$WRAPPER_OUT" || true)
if [ "$init_count" != "1" ]; then
    fail "expected the replayed initialize to be consumed, saw $init_count serverInfo"
fi
if ! grep -q 'reload_ack' "$DAEMON_ERR"; then
    fail "daemon never logged reload_ack — the in-flight window was not a reload"
fi
```

### Dead-upstream recovery is not optional

Severity: **medium**. The recovery assertions do run against the fake this tree ships. The skip that would delete them is dead with that fake, and it still prints success if it ever runs. The idle check keys off one log substring.

File: [wrapper/tests/e2e_http_dead_upstream_test.sh](wrapper/tests/e2e_http_dead_upstream_test.sh) lines 169–180, 182–216, and 266–292. **By reading**, with [fake_http_mcp.c](wrapper/tests/fake_http_mcp.c) lines 424–442.

`start_server` defaults to `--port 0`. After a successful bind the fake prints `getsockname`'s port and the script restarts with that port. Bind failure `return 1` with no stdout line, and the script then `exit 1` (lines 104–107). `SO_REUSEADDR` is set, so a rebind of the same port is the path this fake takes. The skip (printed port differs) is unreachable here. If a later fake printed a different port, both subtests would echo a skip, kill the wrapper, and fall through to `echo "e2e_http_dead_upstream_test: ok"` (line 401). Subtest C has no skip and checks `-32001` with `jq`.

The idle check (lines 169–180) fails only when stderr contains `http: connect 127.0.0.1` after the kill. A wrapper that polls under any other log line stays green. That is the live weak assertion.

Smallest honest change: replace both skip branches with `exit 1` and the two port numbers. The idle check should count connect attempts the wrapper itself logs under a stable token, or fail when any `http:` connect line appears, rather than one IPv4 string.

### A corpus-valid bracketed loopback URL constructs an HTTP transport

Severity: **high**. Both config validators accept `http://[::1]:9000/mcp` and `http://[::1]/mcp` (corpus rows `http-ipv6-loopback-port.json` and `http-ipv6-loopback-no-port.json`, `valid: true`). `transport_http_new` rejects both, and no test constructs them. A config the corpus calls valid cannot be dialed.

File: [wrapper/src/transport_http.c](wrapper/src/transport_http.c) lines 59–64 and 85–106. **By reading.** [wrapper/tests/transport_http_test.c](wrapper/tests/transport_http_test.c) `test_bad_url` lines 581–595.

`http_url_parse` takes the host as the bytes until `:` or `/`. `http://[::1]:9000/mcp` stops at the first colon inside the brackets, so the host is `"["`. `http://[::1]/mcp` keeps the brackets, so the host is `"[::1]"`. `is_local_host` accepts only `localhost`, `127.0.0.1`, and `::1`. Both return `-1` with `EINVAL`. `test_bad_url` rejects `ftp`, `example.com`, and port `99999`, and accepts `http://localhost` with the default path. It never passes a bracketed URL. The entropy audit's claim that `config.c` rejects every `::1` URL is stale: the corpus marks these valid and both validators agree. The dialer is the remaining failure. `http://::1/mcp` (no port, no brackets) parses, because there is no colon after the host.

Smallest honest change, in `test_bad_url`:

```c
t = transport_http_new("http://[::1]:9000/mcp");
CHECK(t != NULL, "bracketed IPv6 loopback with a port is accepted");
if (t) transport_destroy(t);
```

Today that transport is `NULL`, so `make test` goes red until the parser treats `[...]` as the host, strips the brackets before `is_local_host`, and does not treat colons inside the brackets as the port separator. Confirm with `cd wrapper && ./tests/transport_http_test` (not run here).

### An upstream error removes the request from the outstanding list

Severity: **high**. The counter and the list are documented as the same quantity. One path updates only the counter. The test checks the counter.

File: [wrapper/src/dispatch.c](wrapper/src/dispatch.c) lines 37–41 and 408–417. **By reading.** The test is [wrapper/tests/dispatch_test.c](wrapper/tests/dispatch_test.c) lines 796–807.

The struct comment says `in_flight` is the length of `inflight_head`, kept in step. `DISPATCH_SEND_TIMEOUT` calls `inflight_remove` (lines 389–391). `DISPATCH_SEND_UPSTREAM_ERROR` does `d->in_flight--` and leaves the id on the list. `dispatch_settle_in_flight` (lines 589–608) walks that list and writes another error for the same id. `test_upstream_error_surfaces_error_and_survives` asserts the counter is 0, the `-32003` text, and that no FSM event fired. A later settle would answer id 77 again and the test would still have passed.

Smallest honest change, in place of the bare decrement:

```c
if (m->kind == MCP_KIND_REQUEST) {
    inflight_remove(d, &m->id);
```

And after the existing checks in that test:

```c
sink_state.up_len = 0;
dispatch_settle_in_flight(d, "later");
CHECK(strstr(sink_state.up_buf, "\"id\":77") == NULL,
      "the id was removed, so settle does not answer it again");
```

Today the second `strstr` finds `"id":77`. Confirm with `cd wrapper && ./tests/dispatch_test` (not run here).

### A request drained from the queue is tracked as in-flight

Severity: **high**. Queued requests are delivered and then forgotten. A child death cannot name them, and the test that drains the queue never looks at the counter.

File: [wrapper/src/dispatch.c](wrapper/src/dispatch.c) `drain_queue` lines 625–639. **By reading.** The test is [wrapper/tests/dispatch_test.c](wrapper/tests/dispatch_test.c) lines 148–185. The stale-replay drain (lines 672–683) has the same gap.

The comment says to count the queued entries as requests. The function calls `send_raw_with_newline`, ignores the return, frees the bytes, and does not call `inflight_push`. A `STALE`, `TIMEOUT`, or `UPSTREAM_ERROR` on a drained request is swallowed. `is_replay_safe_method` requeues `tools/list` and `dispatch_on_state_change(RUNNING)` delivers it through this path, so the replayed id is not on the outstanding list. `test_queue_while_starting_drain_on_running` checks that `ping` appears before `tools/list` in the child buffer. `dispatch_in_flight` stays 0 and the test passes. `dispatch_settle_in_flight` then has nothing to answer.

Smallest honest change, after a successful send of a queued request: parse the bytes and `inflight_push` when the kind is `REQUEST`. On any other send result, synthesise the same error the live path synthesises and do not free the request as if it had landed. In the queue test, after the RUNNING drain:

```c
CHECK(dispatch_in_flight(d) == 2,
      "both queued requests are outstanding after the drain");
```

Today the counter is 0. Confirm with `cd wrapper && ./tests/dispatch_test` (not run here).

### The dispatch fake reports a dropped send as failure

Severity: **medium**. The fake returns success when its buffer is full and the bytes are gone. Current tests use short payloads, so the lie is latent. A test that grew a payload past 16 KiB would stay green while the assertion read a truncated buffer.

File: [wrapper/tests/dispatch_test.c](wrapper/tests/dispatch_test.c) lines 53–77. **By reading.**

`fake_send_upstream` returns without copying when `up_len + n` exceeds `FAKE_BUF_CAP`. `fake_send_child` returns `DISPATCH_SEND_OK` in the same case. The real sink writes or returns an error. `fake_emit_event` drops events past 32 without failing the test itself; the later `CHECK`s on `event_count` still fail if an expected event is missing, so that one is fail-closed.

Smallest honest change:

```c
if (s->up_len + n > FAKE_BUF_CAP) {
    fprintf(stderr, "FAIL: fake upstream buffer dropped %zu bytes\n", n);
    fail_count++;
    return;
}
```

```c
if (s->child_len + n > FAKE_BUF_CAP) {
    fprintf(stderr, "FAIL: fake child buffer dropped %zu bytes\n", n);
    fail_count++;
    return DISPATCH_SEND_FATAL;
}
```

## Ranked untested paths

Only paths whose implementation was read in this batch. Ranked by how bad a silent failure is.

1. **Daemon process wiring in `main`.** [daemon/cmd/mcpbridge-daemon/main.go](daemon/cmd/mcpbridge-daemon/main.go) lines 83–215. The only test is `TestVersionDefined`, which checks `Version != ""` ([main_test.go](daemon/cmd/mcpbridge-daemon/main_test.go) lines 12–16). Untested: flag parsing, `--help-agent` embedding `help_agent.md`, `resolveConfigDirs` falling back to `/tmp` when `UserHomeDir` fails (lines 47–49), continuing after config parse errors (lines 151–153), SIGHUP `BroadcastReload("manual")`, and SIGINT/SIGTERM `BroadcastShutdown` plus cancel. `TestServer_BroadcastReload` covers `Server.BroadcastReload` with a reason string. It does not cover the signal goroutine. `BroadcastShutdown` ([server.go](daemon/internal/socket/server.go) lines 318–336) sends `TypeShutdown` and does not close the connections, despite the comment on line 319. No test reads a shutdown envelope. A daemon that exits without telling wrappers has no failing test.

2. **Reload routing on the real server.** `ReloadName` (returns a count, [server.go](daemon/internal/socket/server.go) lines 277–298) and `ChildBinaryForName` (lines 307–316) are called by the race test and never asserted. Two wrappers on one name, "first binary wins", and "reload reaches only that name" have no test. `fakeBcast` in the watcher tests always returns 1 for every name.

3. **The socket file is mode 0600, and a line over the reader buffer dies.** `NewServer` chmods the socket to `0600` ([server.go](daemon/internal/socket/server.go) lines 153–157). No test stats it. `conn.br` is a 32 KiB `bufio.Reader` (line 361). `readEnvelope` reports `MaxLineBytes` (256 KiB, line 26 and lines 497–498) when `ReadSlice` hits `ErrBufferFull`, which fires at the reader size, 32 KiB. No test sends a line between those two sizes, so a register or reload that is legal under the constant and illegal under the reader stays green, and so does a reader accidentally left at 32 bytes.

4. **Homebrew symlink retarget.** See the finding above. Same-size content changes are also untested: `fileSig` is size plus mtime (watcher.go lines 56–59). Two writes of equal length inside one mtime tick compare equal and `changedLocked` returns false. The content tests use different lengths (`"v1"` versus `"v2 (brew upgrade)"`), so they do not lock this.

5. **`log_msg` output.** [log.c](wrapper/src/log.c) lines 31–74 truncate with `"..."`, return on a failed `strftime` prefix, and `fflush` stderr. [smoke_test.c](wrapper/tests/smoke_test.c) only checks `log_enabled` after an explicit `log_set_level`. A truncation bug or a missing flush has no test. `xcalloc` and `xrealloc` ([util.c](wrapper/src/util.c) lines 41–62) have no call site in the smoke test.

6. **Relative `command` values.** [config.go](daemon/internal/config/config.go) lines 139–147 expand `~` and accept the result. The struct comment (lines 43–46) says the command is an absolute path after tilde expansion. [config.c](wrapper/src/config.c) `expand_tilde` likewise leaves a path that does not start with `~` unchanged, and `validate` does not require a leading `/`. Both sides accept `command: "echo"`. Nothing in `config_test.go` or `cases.json` rejects it. Userinfo and a negative `tool_call_timeout_ms`, where the two validators disagree, are a finding above, not only a gap.

7. **`Load` paths not in `config_test.go`.** Non-`.json` files, subdirectories, a directory that exists but is unreadable (the non-`ErrNotExist` branch, `config.go` lines 237–243), two files in one directory that share `name` (the warn-and-keep-earlier branch, lines 262–268), and args that contain `~` (documented as not expanded, lines 145–146). `TestLoadDiscoversMultipleDirs` does cover earlier-directory-wins across two directories, and `TestLoadCollectsPerFileErrors` does cover one bad file beside a good one. Those two are honest.

8. **`~user` expansion success.** `TestExpandTildeUnknownUser` checks the error path. No test points `~user` at a user that exists. Low: the code calls `user.Lookup` and concatenates `HomeDir`.

9. **URL shapes absent from the corpus.** The 14 fixtures cover loopback name, IPv4, bracketed IPv6 with and without port, a non-loopback suffix, https, an empty host (`http://:9000/mcp`), remote host, both/neither connection fields, schema v1, missing name, absolute stdio, and vestigial scheduler fields. Userinfo and a negative `tool_call_timeout_ms` are the finding above. Bracketed IPv6 is valid to both config validators and invalid to `http_url_parse`; that is the transport finding above, not a config-validator split. Still uncovered, and agreed by both validators where that was checked: `http://127.1/`, a non-http scheme other than https (`file://`), an uppercase scheme, a relative command, a tilde command. The boolean corpus is a committed verdict table, not a file the test rewrites, so it is not an executor-owned regenerated input. Both validators can still be wrong together if `cases.json` is edited to match a shared bug. That is ordinary golden-file risk, not a same-run regeneration.

10. **gofmt and `go vet` on pull requests.** Present only on `make bullseye`. CI does not run that target. Already recorded in `hygiene.yaml` `quality.gofmt-ci`. A format-only or vet-only break is green in GitHub Actions.

11. **LaunchAgent render and the brew-pinned daemon path.** [launchd/install.sh](launchd/install.sh) and [launchd/run-mcpbridge-daemon.sh](launchd/run-mcpbridge-daemon.sh) have no test in the files read so far. `install.sh` retries `launchctl bootstrap` up to ten times and then runs it once more without swallowing the error (lines 53–60), so that retry does not turn a lasting failure into success. `run-mcpbridge-daemon.sh` exits 1 when the chosen binary is not executable. Neither script is invoked by `make test`. A wrong `daemon-pin` invocation or a plist placeholder left unexpanded (`@REPO@`) is invisible to CI. Ranked under the socket-path item: this is how the installed daemon is actually started on the owner's machine, and CI never renders the plist.

`TestNewServer_RefusesSecondDaemon` and `TestNewServer_ReclaimsAfterClose` ([singleton_test.go](daemon/internal/socket/singleton_test.go)) assert on `NewServer`'s error and on `net.Dial` of the first socket after a rejected second bind. They are honest for the singleton claim. `NewServer` listens on the path it was given ([server.go](daemon/internal/socket/server.go) lines 148–160). A second successful bind fails the test. The lockfile mode `0600` (line 127) is not asserted.

`TestVersionDefined` fails if `Version` is emptied. It does not lock the placeholder `0.0.0-dev` (`main.go` line 36). The comment asks only for non-empty. Not listed as a dishonest test.

`corpus_test.go` fails closed on an empty manifest, a bad manifest, a missing fixture, and a verdict mismatch. It does not check error text, so a valid file rejected for the wrong reason still fails the valid case. That is enough for agreement with the corpus.

12. **The wrapper never checks socket ownership or mode.** [docs/wire-protocol.md](docs/wire-protocol.md) lines 35–38 say the wrapper verifies that the socket is mode `0600` and owned by the user, and refuses otherwise. [daemon_client.c](wrapper/src/daemon_client.c) has no `stat` or `fstat`. A mode `0666` socket is accepted. [agents-guide.md](agents-guide.md) tells the operator to confirm the mode with `ls`. That is not a test of the wrapper. No unit test builds a loose socket and expects refusal.

13. **An oversized line on the agent's stdin is dropped.** [main.c](wrapper/src/main.c) `drain_reader` lines 550–552 logs and `continue`s on `MCP_READER_TOO_LONG`. The child side (lines 708–721) settles in-flight requests on `EPROTO`. The agent gets silence for that line and the session continues. There is no unit test of `main`. The stdio transport test locks the opposite behaviour for the child.

14. **`reload_ack` is `"ok"` after a replay that did not finish.** [main.c](wrapper/src/main.c) lines 478–491 emit `FSM_EV_INITIALIZE_OK` when `dispatch_replay_initialize` returns -1, and lines 309–318 send `reload_ack` with status `"ok"` whenever the FSM returns to `RUNNING` with `pending_reload_seq` set. A timed-out replay still acks success. No test captures a non-ok status (`drain_timeout`, `spawn_failed`, `init_failed` are named in the wire doc and in STABILITY as not-yet a health signal). A second reload while `pending_reload_seq != 0` is logged and dropped (lines 397–401). Untested.

15. **`main` itself.** Flags, `connect <path>`, tilde expansion of the socket path, stdio versus HTTP selection, the best-effort daemon handshake, `set_nonblock(stdin)` warn-and-continue (lines 854–856), and `drain_daemon` returning 0 on `DAEMON_EV_NONE` (lines 386–388), which stops the read while a later envelope may already be buffered. No unit test drives `main`. The e2e scripts cover some of the happy paths and can fail on those paths.

16. **The HTTP wake pipe's write end stays blocking.** [transport_http.c](wrapper/src/transport_http.c) lines 1098–1102 set `O_NONBLOCK` only on `wake_fds[0]`, and ignore `fcntl` failure. `http_enqueue` (lines 735–747) writes one byte to `wake_fds[1]` and the comment calls that non-blocking. A response that enqueues more wake bytes than the pipe buffer holds blocks `http_post_once`, which is the only thing that drains the pipe. The HTTP unit tests use small payloads, so they never fill it. `http_start` also returns success if the read-end `fcntl` fails.

17. **The queue has no cap.** `enqueue` in [dispatch.c](wrapper/src/dispatch.c) grows for as long as the FSM stays out of `RUNNING`. A child that stays in `STARTING` accepts agent requests until the process is out of memory. No test counts a bound.

18. **Replay-safe methods are spot-checked.** `is_replay_safe_method` (dispatch.c lines 302–328) whitelists `prompts/get`, `resources/read`, and several others. The unit tests arm `tools/list` (requeue) and `tools/call` (error `-32002`). The rest of the whitelist has no direct assertion. `sampling/createMessage` is named in the comment and is not in the array, which is the intended refusal, and it is not asserted either. `e2e_http_upstream_error_test.sh` covers a live 503 on a normal call. A 5xx during `dispatch_replay_initialize` (lines 709–727) drains the queue with `-32003` and is not in `dispatch_test`.

19. **`--help-agent` is not compared with `agents-guide.md`.** Bullseye T12 (status `identified`) accepts that `mcpbridge --help-agent` prints the full `agents-guide.md` and that the wrapper does not keep a hardcoded copy. That test does not exist. Drift of the agent help is not a silent protocol failure.

20. **Share directories ignore `$HOMEBREW_PREFIX`.** The config schema names that variable. The wrapper and daemon hardcode `/opt/homebrew` and `/usr/local`. No test of `resolveConfigDirs` sets a custom prefix.

21. **Crash recovery that the event loop no longer drives.** `rg RESPAWN wrapper/src` is empty. Bullseye T27 achieved that on purpose: unexpected child death while `RUNNING` is `FAILED`, and [main.c](wrapper/src/main.c) lines 703–705 break the loop. `fsm_test` locks that table. The entropy audit's ENT-003 ("backoff never driven") is closed. Do not re-file it.

## Appendix (every in-scope file)

Each note is by reading. "Nothing found" means no dishonest test in that file. Untested paths are in the ranked list, not repeated here unless the file is the test.

- `.github/workflows/ci.yml` — checkout, Go 1.24, `make`, `make test` on Ubuntu and macOS. Nothing found beyond the gates section: it does not run `make bullseye`, hygiene, or `sign.sh`'s required mode.
- `.github/workflows/release.yml` — build, `make test`, package, Homebrew releaser. Finding: `|| true` on doc copies; `skip_checksum: true` leaves the formula's `REPLACE_ME_ON_RELEASE` digest unchecked. The releaser's `test:` block only runs `--version`.
- `Makefile` — delegates wrapper and daemon. `daemon-test` is `go test -race ./...`. `bullseye` also demands a clean tree. Nothing found in the test recipe itself.
- `wrapper/Makefile` — builds every `TEST_BINS` entry and runs every `e2e_*.sh` that `git ls-files` lists. Nothing found: no e2e script is omitted.
- `hygiene.yaml` — declared posture. Finding: blocking GitHub-setting items are not run here.
- `scripts/sign.sh` — finding: failure exits 0. Bullseye T30's acceptance explicitly wants a missing identity to leave the build passing, so the hole is that CI never proves a signature exists, not that the fallback is an accident.
- `launchd/install.sh` — renders the plist, retries bootstrap, then fails. Not a test. No test runs it.
- `launchd/run-mcpbridge-daemon.sh` — picks brew or `daemon-pin` and execs. Not a test. No test runs it.
- `launchd/com.marcelocantos.mcpbridge-daemon.plist` — placeholders `@REPO@`, `@HOME@`, `@USER@`. Not a test.
- `daemon/cmd/mcpbridge-daemon/main.go` — process entry. See ranked path 1. `TestVersionDefined` is the only test and it can fail.
- `daemon/cmd/mcpbridge-daemon/main_test.go` — non-empty `Version`. Nothing found.
- `daemon/go.mod`, `daemon/go.sum`, `go.work` — module graph, fsnotify v1.9.0. Not tests.
- `daemon/internal/config/config.go` — parse and `Load`. Tests in `config_test.go` assert real parse results and directory precedence. Nothing found in the test file. Relative commands are untested (ranked).
- `daemon/internal/config/corpus_test.go` — reads the shared corpus and fails on a missing fixture. Nothing found.
- `daemon/internal/config/doc.go`, `daemon/internal/socket/doc.go` — package comments. Not tests.
- `daemon/internal/config/stability_doc_test.go` — finding: allowlist and substring match.
- `daemon/internal/socket/path.go`, `path_test.go` — findings: default path and existing-directory mode.
- `daemon/internal/socket/protocol.go`, `protocol_test.go` — finding: round-trip compares type and seq only. Reject-bad-version and reject-missing-type can fail.
- `daemon/internal/socket/race_test.go` — finding: ignored dial and handshake errors.
- `daemon/internal/socket/singleton_test.go` — second `NewServer` must error; dial of the first socket must keep working. Nothing found.
- `daemon/internal/socket/server.go`, `server_test.go` — findings: bad-version timeout, deregister versus close, polling bit. `TestServer_HandshakeAndRegistration` and `TestServer_BroadcastReload` fail when the registration or the reload does not show up.
- `daemon/internal/watcher/watcher.go`, `watcher_test.go` — findings: symlink, ignored setup errors, `t.Skipf` on the helper build. `TestWatcher_ChangeDetectionRequiresRealChange` calls `changedLocked` directly and can fail. `TestWatcher_SharedNameDeregisterKeepsLiveWatch` can fail and matches the conn-id bookkeeping in `removeConnLocked`.
- `testdata/config-validation/cases.json` and the 14 configs — committed verdicts, not rewritten by the test. Nothing found. Shapes not in the corpus are in the ranked list.
- `wrapper/tests/config_test.c` — finding: missing invalid fixture looks like a correct rejection.
- `wrapper/compile_flags.txt` — editor flags. Not a gate. No `-Werror`. CI uses the Makefile.
- `wrapper/src/config.h` — `tool_call_timeout_ms` and `config_load`. The identifier the stability test names is here.
- `wrapper/src/config.c` — `validate_url` exact-matches host bytes; negative `tool_call_timeout_ms` is rejected. Finding: Go accepts userinfo and ignores the timeout field.
- `wrapper/src/daemon_client.h`, `daemon_client.c` — handshake checks type strings and discards `ack_seq`, daemon version, and `config_found`. Finding: `TOO_LONG` is logged and skipped during hello; `try_read` maps `TOO_LONG` and bad JSON to return 0. `set_nonblock` failure is non-fatal. `send_deregister` is void.
- `wrapper/src/transport_stdio.c` — over-cap returns -1 with `EPROTO`. Finding: `stdio_stop` clears `pid` and returns 0 when `waitpid` says the child survived `SIGKILL`.
- `wrapper/tests/daemon_client_test.c` — finding: `SKIP` returns 0. Connect-failure asserts `NULL` and does not check `errno`.
- `wrapper/tests/fake_mcp.c` — sleeps via `FAKE_MCP_CALL_DELAY_MS`, emits with cJSON, drops malformed lines. `emit` returns if `printf` fails, which makes the e2e miss the id and fail. No prompts or resources lists; the wrapper emits `list_changed` itself. Nothing found as a hiding fake. `read` does not retry `EINTR` (flake, not a hidden pass).
- `wrapper/tests/e2e_reload_test.sh`, `e2e_http_reload_test.sh` — single `serverInfo`, three `list_changed`, `reload_ack`, and the replayed initialize is consumed. `wait || true` discards a later non-zero wrapper status after those lines. The reload claim itself can fail.
- `wrapper/tests/e2e_reload_inflight_test.sh` — finding: ids 2 and 3 with no proof a reload occurred.
- `wrapper/tests/e2e_child_death_inflight_test.sh` — kills the child, so a missed reload exits the wrapper and the later id fails. Can fail. `wait || true` after the expected lines.
- `wrapper/tests/e2e_daemon_outage_test.sh` — requires `daemon connected` at least twice and a disconnect log line, plus a `tools/list` during the outage. The id succeeding does not by itself need the daemon; the log lines do. `kill -0` is checked once. `wait || true` at the end. Nothing found beyond that discarded exit status.
- `wrapper/tests/e2e_http_session_invalid_test.sh`, `e2e_http_session_invalid_call_test.sh` — one `serverInfo`, `list_changed`, `-32002` on `tools/call`, and a "not safe to replay" log. Can fail. Same-line `"error"` grep and `wait || true`.
- `wrapper/tests/e2e_http_upstream_error_test.sh` — id 3 must share a line with `"error"`; id 4 must be a result. Can fail. Timing sleeps can false-fail, not false-pass.
- `wrapper/tests/e2e_http_dead_upstream_test.sh` — finding: the port-mismatch skip is dead with `fake_http_mcp` and would still print ok if taken. The idle check matches one log string. Subtest C checks `-32001` and `error.data.backend` with `jq`.
- `wrapper/src/fsm.c`, `fsm.h`, `wrapper/tests/fsm_test.c` — transitions match the header and the tests can fail. Name checks are non-NULL only (smoke finding).
- `wrapper/src/log.c`, `log.h` — `log_enabled` tested; `log_msg` not.
- `wrapper/src/util.c`, `util.h` — `str_eq`, `str_has_prefix`, `xstrdup` tested with real comparisons. `xcalloc` and `xrealloc` untested.
- `wrapper/tests/fake_echo.c` — raw echo plus `--emit-bytes`. `write` of 0 is an error; `EINTR` is not retried, which can flake a test, not hide a pass. Nothing found.
- `wrapper/src/transport.h`, `transport_stdio.h` — vtable comments. No behaviour to test in the header.
- `wrapper/tests/transport_stdio_test.c` — assertions can fail, including the over-cap follow-up. The reader resyncs; the pump does not reset it.
- `wrapper/tests/smoke_test.c` — finding: does not run the binary.
- `wrapper/tests/e2e_wrapper_test.sh` — fails if the wrapper exits non-zero or if stdout lacks `"id":1`, `"serverInfo"`, `"id":2`, and `"tools"`. Those are substrings. An error object that happens to contain them would pass. The other e2e scripts were read; the ones that only grep an id have the same shape, and the ones that also require `reload_ack` or `jq` error codes can fail.
- `wrapper/tests/e2e_child_death_running_test.sh` — fails if the wrapper is still alive. Does not check the exit status. See the stdio-test note.
- `.gitignore` — artifact ignores, the generated `help_agent.md` embed, `bullseye.yaml.lock`. Not a test. Nothing found.
- `AGENTS.md` — states that a signing failure leaves the binary ad hoc and does not fail the build. Confirms the `sign.sh` finding. Not a test.
- `LICENSE` — Apache-2.0, copyright 2026 Marcelo Cantos. Nothing found.
- `NOTICES.md` — cJSON, fsnotify, `x/sys`. Not a test. Nothing found.
- `README.md` — two-process model and the resilience prose. Names `make test` and tells the reader to run `--version`, which `smoke_test` does not. Nothing found as a dishonest test.
- `STABILITY.md` — contract text. The schema table says both validators accept bracketed IPv6; a later paragraph still says the C wrapper rejects IPv6 URL forms. That is a doc contradiction, not a test. `stability_doc_test.go` never opens this file (finding above).
- `agents-guide.md` — install and troubleshooting. Documents socket mode `0600` as an `ls` check and documents `-32003`. Not a test. T12 says `--help-agent` does not print this file.
- `docs/audit-log.md` — release notes that name e2e scripts. Those scripts exist and `make test` runs them. Nothing found as a hollow gate.
- `docs/audit/fable-2026-07.md` — historical defect list, not a test. F1, F3, F4, and F5 match tests already judged in this report (singleton, shared-name watcher, upstream 5xx). F2 was refuted in the ledger. Open leftovers that still match the code are ranked above: the 32 KiB daemon reader, `drain_queue`, `drain_daemon` returning on `DAEMON_EV_NONE`, the blocking wake-pipe write end, `reload_ack` `"ok"` after a failed replay, and the unbounded queue. Line numbers in that file are stale. The HTTP body cap it called unbounded is now `EPROTO` on an over-cap body ([transport_http.c](wrapper/src/transport_http.c) lines 1061–1067); an identity body with no length still reads until EOF.
- `docs/audits/entropy-audit-2026-08-22.md` — historical, against tag v0.9.0. Its "no hygiene.yaml" is stale: the file exists and is the hygiene finding. Its claim that `config.c` rejects `::1` is stale relative to the corpus. ENT-003 is closed by T27. ENT-005, ENT-007, and ENT-008 match ranked items and the `drain_queue` finding. Not itself a dishonest test. It reports `make test` green on 2026-08-22; this audit did not re-run it.
- `docs/config-schema.md` — schema v2. Says `command` is an absolute path; both validators accept a relative one (ranked). Names `$HOMEBREW_PREFIX` for the share dir. Not a test.
- `docs/packaging.md` — install and a manual release checklist (lines 184–196) that still says automating the formula checksum is a follow-up. The release workflow exists and skips the checksum. Not a test.
- `docs/wire-protocol.md` — newline-delimited envelopes, 256 KiB line cap, socket mode `0600` that the wrapper must verify. The mode sentence is ranked item 12. Not a test.
- `bullseye.yaml` — target ledger, not a gate `make test` runs. Achieved T1.x acceptance text still describes the retired scheduler, a 4 MB reader, and `--` argv; those texts are historical records. T4 and its children are marked `achieved` while the context says the rewrite was abandoned. T12 is `identified` and names a `--help-agent` test that does not exist. T20's attestation says size-plus-mtime misses a same-size replacement. T21's attestation says a backend that stays alive and never answers still blocks drain, and the new e2e is stdio only. T27 deleted `RESPAWN` on purpose. T30 wants the ad hoc signing fallback. Nothing here is an executor-owned input to `make test`. `make bullseye` is not a CI step (hygiene finding).
- `packaging/homebrew/mcpbridge.rb` — `sha256 "REPLACE_ME_ON_RELEASE"`, url tag `v0.1.0`, caveats still show `"args": ["--", ...]`. `test do` can fail and is not in `make test`. The releaser does not use this file. See the release finding.
- `wrapper/src/dispatch.h` — sink return codes and the in-flight comment. Matches `dispatch.c`. Nothing found in the header.
- `wrapper/src/dispatch.c` — findings: upstream-error decrements the counter without removing the id; `drain_queue` forwards and does not track. Timeout and stale paths call `inflight_remove`. Settle walks the list.
- `wrapper/tests/dispatch_test.c` — the tests that exist compare ids, FIFO order, FSM events, replay consumption, and `-32002`/`-32003` text, and `main` returns 1 when `fail_count` is non-zero. Findings: the upstream-error test checks the counter only; the queue test checks bytes only; the fake returns success when it drops a send. `test_settle_answers_abandoned_requests` can fail if settle does not name both ids.
- `wrapper/src/mcp.h` — reader contract: `TOO_LONG` is returned once, then later lines pop. Matches `mcp.c`.
- `wrapper/src/mcp.c` — scanner, cJSON fallback, reader, builders. Nothing found as a dishonest test. The reader resyncs after an oversized line.
- `wrapper/tests/mcp_test.c` — parse rejections, first-wins, escaped id, zero cJSON allocations on a 64 KiB result, and a differential against an independent `ref_parse`. Reader tests compare bytes, including the line after `TOO_LONG`. `test_reader_growth` checks the length of a 600 KiB line and not the bytes; a corrupted payload of the right length would pass. `test_build_error_response_none_id_frees_data` checks the NULL return; the comment says valgrind would catch a leaked `data` object, and this test would not. Both are low and do not hide a protocol fault. `test_parse_hot_path_no_cjson_tree` increments `fail_count` if the buffer allocation fails, then returns.
- `wrapper/src/main.c` — event loop. Ranked: agent-side `TOO_LONG` is dropped, replay timeout emits `INITIALIZE_OK` and the reload acks `"ok"`, a second reload is dropped, `drain_daemon` returns on `DAEMON_EV_NONE`, stdin `set_nonblock` failure is a warning. No unit test.
- `wrapper/src/transport_http.h` — constructor and timeout setter. Nothing found.
- `wrapper/src/transport_http.c` — finding: bracketed IPv6 is rejected. Chunked and SSE decoding match the unit test's fake. Over-cap body sets `EPROTO`. Default `call_timeout_ms` is 0 (retry forever); `test_connection_refused` sets 200 ms and expects `ETIMEDOUT`. Wake write end stays blocking (ranked).
- `wrapper/tests/transport_http_test.c` — `test_bad_url`, refused connect, round trip, size sweep, and over-cap (`EPROTO`, count 0) can fail. `drive_payload` returns -2 if fork or bind fails and the callers `CHECK` `rc == 0`. `collect` truncates past 8 messages or 8 KiB; the round trip expects two short messages and checks the count, so truncation would fail those assertions. `test_round_trip`'s `if (port <= 0) return` sits after `CHECK(port > 0)`, so `fail_count` is already incremented. The IPv6 gap is the finding. No follow-up "session still alive" assertion on the HTTP over-cap path; `count == 0` still fails if a truncated body was delivered.
- `wrapper/tests/fake_http_mcp.c` — `--port` required; bind failure exits 1 with no port line; success prints the bound port. Speaks chunked SSE, rotates the session id on `SIGUSR1`, and returns 503 for `--fail-5xx-method`. `write_sse_chunk` ignores write errors; the e2e then misses the id and fails. Not a hiding fake. Qualifies the dead-upstream skip.

## Coverage

Read in full (103 of 103): every ticked path.

Skimmed: none. Not reached: none.

Confirmations left unrun:

- `cd daemon && go test -count=1 -race -run 'TestEnvelopeRoundTrip|TestServer_ConnRegNoRace|TestDefaultSocketPath|TestEnsureSocketDir|TestStabilityDoc|TestSharedCorpus|TestVersion' ./...`
- `cd daemon && go test -count=1 -run TestSharedCorpus ./internal/config/` and `cd wrapper && ./tests/config_test` after the userinfo and negative-timeout fixtures exist. Go accepts both today; the C test rejects both today.
- `cd wrapper && make tests/config_test && ./tests/config_test` after deleting one invalid fixture, which should fail once the missing-file check exists and passes today.
- `SIGN_IDENTITY=bogus SIGN_REQUIRED=1 scripts/sign.sh com.marcelocantos.mcpbridge daemon/mcpbridge-daemon` once a binary exists. Not run; this audit does not build.
- `cd wrapper && ./tests/transport_http_test` after the bracketed-IPv6 assertion exists. `transport_http_new("http://[::1]:9000/mcp")` is NULL today.
- `cd wrapper && ./tests/dispatch_test` after the settle-again check and the post-drain `in_flight == 2` check exist. Both fail on today's code.

## Intake

Checked by reading. New targets are desired states. None were marked achieved.

Confirmed, filed together. Envelope fields, the race handshake, a bad-version hello, deregister while the socket stays open, `polling` false, `hello_ok` ack_seq, `ReloadName`, the first `child_binary`, `MaxLineBytes`, and modes 0600: 🎯T43. Default socket path and tightening an existing directory to 0700: 🎯T42. Symlink retarget, setup-write failures, and a helper build that skips: 🎯T45. Missing or short corpus fixtures, userinfo, a negative `tool_call_timeout_ms`, and a command that is not absolute after tilde expansion, plus the `Load` branches: 🎯T32. Wrapper-only fields read from the named file, and env vars as whole tokens: 🎯T44. `smoke_test` exec, `fsm_state_name`, log truncation, `xcalloc`/`xrealloc`, the daemon-client skip, a bad daemon envelope, and `stdio_stop`: 🎯T46. Upstream-error removal, drain-queue accounting, the dispatch fake, `DISPATCH_QUEUE_MAX`, and the replay-safe list: 🎯T35. Bracketed `::1` and the wake pipe: 🎯T38. `reload_ack` in the in-flight script, dead-upstream port mismatch and idle check, and a FAILED log on child death (exit status may stay 0): 🎯T36. Daemon signals and `--help-agent` on a temporary socket: 🎯T33. LaunchAgent render and `--print-bin`: 🎯T39. Release doc copy, release `TeamIdentifier`, and the blocking hygiene settings: 🎯T40. Second reload, non-ok `reload_ack`, and a capabilities diff: 🎯T41. Agent stdin over-cap: 🎯T31. A buffered daemon envelope after no-event, and a logged stdin `set_nonblock` failure: 🎯T34.

Partly confirmed. Watcher negatives: `TestWatcher_CoalescesRapidEvents` already fails if `Track` fails; the ignored writes and the helper `t.Skipf` are the hole, and 🎯T45 covers those. Stability doc: the test does open `STABILITY.md`; it does not open `wrapper/src/config.h`. 🎯T44 is that hole, not "the test never opens the doc". Dead-upstream: with `--port 0` the port-mismatch branch is usually unreachable, and it still prints ok if it runs. 🎯T36. Codesign: `scripts/sign.sh` does exit 0 after a failed sign. 🎯T30 requires that for a local build, so this is not a local-`make` failure. 🎯T40 checks `TeamIdentifier` on the release job only. `~user` success is the tilde-expansion bullet of 🎯T32, not its own target.

Rejected, no target. The stdio over-cap test asserts `EPROTO` and a later in-cap line; it can fail. Same-size same-mtime replacement is the residual already on 🎯T20. `file://`, an uppercase scheme, and `http://127.1/` have no verdict in the schema. gofmt on CI is already `quality.gofmt-ci`. `--help-agent` versus `agents-guide.md` is 🎯T12. `$HOMEBREW_PREFIX` was a doc claim; `docs/config-schema.md` now lists the directories the daemon reads. The wrapper refusing a mode 0666 socket was D1; the wire doc now says the wrapper dials. `RESPAWN` is 🎯T27. `test_reader_growth` comparing length only, and the error-builder leak comment, are the appendix's low notes and do not hide a protocol fault.

`agent.repo-agents-md` said `AGENTS.md` was absent. Confirmed false, and `hygiene.yaml` now says `present`. The blocking enforce flags were not downgraded.
