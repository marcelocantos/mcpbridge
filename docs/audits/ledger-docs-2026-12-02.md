# Ledger and docs audit — mcpbridge — 2026-12-02

Read-only. No build, test, or daemon was run. Every finding is by reading,
with file and line. A separate run owns test honesty; this report does not
judge whether tests can fail.

Branch `filler/audit-ledger-docs-2026-12-02` at `d040b2a` (local `master`).
Ledger read from `bullseye.yaml` in this worktree (58 targets). The ledger
was not edited.

There is no `CLAUDE.md` in the tree. `wrapper/Makefile:6` cites one.

## Counts

| Verdict | Count | Meaning |
|---|---|---|
| holds | 29 | Achieved, and the acceptance still matches the code |
| acceptance-stale | 19 | Achieved, but a later change left the acceptance text false |
| false-achieved | 7 | 🎯T4 and 🎯T4.1–🎯T4.5, plus 🎯T29 |
| live | 1 | Not achieved, and the code does not yet meet it (🎯T12) |
| stale (set aside, still right) | 2 | 🎯T6, 🎯T14 |
| open and already met | 0 | |

58 targets: 29 + 19 + 7 + 1 + 2. Docs: 16 claims the current code
contradicts, plus one header comment. Listed under Docs.

## Checklist

In-scope product and docs, excluding `wrapper/vendor/` (vendored cJSON) and
the test suite (out of scope for this run). A tick means the file was read
through. A half-mark means the parts cited below were read and the rest was
sampled, not every line.

- [x] AGENTS.md
- [x] LICENSE
- [x] Makefile
- [x] NOTICES.md
- [x] README.md
- [x] STABILITY.md
- [x] agents-guide.md
- [x] bullseye.yaml
- [x] go.work
- [x] hygiene.yaml (header and the test item only; not a hygiene audit)
- [x] .github/workflows/ci.yml
- [x] .github/workflows/release.yml
- [x] .gitignore (listed by `git ls-files`; contents not behaviour-bearing)
- [~] daemon/cmd/mcpbridge-daemon/main.go (through the signal loop)
- [x] daemon/go.mod
- [x] daemon/internal/config/config.go
- [x] daemon/internal/config/doc.go
- [x] daemon/internal/socket/doc.go
- [x] daemon/internal/socket/path.go
- [x] daemon/internal/socket/protocol.go (through the Envelope fields)
- [~] daemon/internal/socket/server.go (NewServer, Close, register, reload_ack)
- [~] daemon/internal/watcher/watcher.go (Track, handleEvent, changedLocked, URL skip)
- [x] docs/audit-log.md
- [x] docs/config-schema.md
- [x] docs/packaging.md
- [x] docs/wire-protocol.md
- [~] docs/audit/fable-2026-07.md (used as history; line numbers in it are stale)
- [~] docs/audits/entropy-audit-2026-08-22.md (used as history; several findings are already fixed)
- [x] launchd/com.marcelocantos.mcpbridge-daemon.plist
- [x] launchd/install.sh
- [x] launchd/run-mcpbridge-daemon.sh
- [x] packaging/homebrew/mcpbridge.rb
- [x] scripts/sign.sh
- [x] wrapper/Makefile (through the link rule)
- [x] wrapper/compile_flags.txt
- [x] wrapper/src/config.h
- [~] wrapper/src/config.c (IPv6 host scan and timeout field)
- [x] wrapper/src/daemon_client.h
- [~] wrapper/src/daemon_client.c (connect, handshake, envelope parse)
- [~] wrapper/src/dispatch.c (replay-safe list, -32001/-32002/-32003, list_changed)
- [x] wrapper/src/dispatch.h (header comments)
- [x] wrapper/src/fsm.h
- [~] wrapper/src/fsm.c (STARTING transitions and the absorb-default)
- [x] wrapper/src/log.h
- [~] wrapper/src/log.c (not behaviour-bearing for this audit)
- [x] wrapper/src/mcp.h
- [~] wrapper/src/mcp.c (line cap, list_changed builder)
- [~] wrapper/src/main.c (usage, help, socket path, reload drop, connect, HTTP child_bin)
- [x] wrapper/src/transport.h
- [~] wrapper/src/transport_http.c (body cap, backoff table, loopback host)
- [x] wrapper/src/transport_http.h
- [~] wrapper/src/transport_stdio.c (EPROTO on oversized line)
- [x] wrapper/src/transport_stdio.h
- [x] wrapper/src/util.h
- [~] wrapper/src/util.c
- [x] testdata/config-validation/cases.json and the fixture JSONs (names only)

Not read in full, on purpose: `wrapper/tests/*`, `daemon/**/*_test.go`.
The launch message excludes the tests kind.

## Targets

### Non-achieved

| Target | Status | Verdict | Evidence | Proposed action |
|---|---|---|---|---|
| 🎯T12 | identified | live | `wrapper/src/main.c:75-97` is still a hardcoded `agent_help_text`. `main.c:783-784` prints only that string. The daemon does what T12 asks: `Makefile:23-28` copies `agents-guide.md` to `help_agent.md`, `daemon/cmd/mcpbridge-daemon/main.go:32-33` embeds it, and `main.go:114-124` prints usage then the guide. | Keep open. Next step is a generated header from `agents-guide.md` in `wrapper/Makefile`, and `--help-agent` printing `usage_text` then that string. Touches `wrapper/Makefile`, `wrapper/src/main.c`, `.gitignore`. No owner decision: the target already names the shape. Confirm with `mcpbridge --help-agent` containing an H1 from `agents-guide.md` (unrun). |
| 🎯T6 | set_aside | stale, and the reason still holds | `set_aside_reason` says no synthetic JSON-RPC ping. `wrapper/src/transport_http.c:884-888` is connect backoff, not a keepalive timer. The only `ping` in the wrapper is the replay-safe method list at `dispatch.c:309`. | Leave set aside. Do not reopen. |
| 🎯T14 | set_aside | stale as a bug; the nit remains | `Close` still `os.Remove`s the socket (`daemon/internal/socket/server.go:217`). The lock is released only after that (`server.go:218-220`), and `NewServer` will not unlink a socket whose sibling `.lock` is held (`server.go:126-146`). A successor cannot own the path until the old process has both unlinked and unlocked. The set-aside note (Go's listener also unlinks; launchd serialises restarts) still matches. | Leave set aside. If the acceptance is ever rewritten, the property that is true is "the lock outlives the unlink", not "Close does not call os.Remove". |

No open target is already met.

### False achieved

| Target | Verdict | Evidence | Proposed action |
|---|---|---|---|
| 🎯T4, 🎯T4.1, 🎯T4.2, 🎯T4.3, 🎯T4.4, 🎯T4.5 | false-achieved | Status is `achieved` (dated 2026-04-22) with `actual_cost: 0`. 🎯T4's own context says the user abandoned the dumb T-piece the same day and "T4 and its sub-targets are retired as abandoned rather than achieved." `docs/audit-log.md:97-100` records the same, including that the v2 wire draft was reverted. The code is the opposite of the acceptance: `wrapper/src/` still parses MCP (`mcp.c`), speaks HTTP (`transport_http.c`), and vendors cJSON (`wrapper/vendor/cjson/`, `NOTICES.md:6-15`). `docs/wire-protocol.md:3` is version 1 only. There is no `set_state`, no snapshot, no v2 instruction set. Hand-written C is far past the "under 1,000 lines" acceptance (`git ls-files` line counts: `main.c` 955, `mcp.c` 1026, `transport_http.c` 1223, `dispatch.c` 744, plus the rest). | Reclassify the family as set aside or abandoned. Do not leave `achieved`. The context paragraph is the record; the status field contradicts it. |
| 🎯T29 | false-achieved | Acceptance requires a checked-in Supervisor program and `supervisorctl status mcpbridge-daemon` RUNNING. `git ls-files` has no `supervisor/`. The running shape is a LaunchAgent: `launchd/install.sh:1-7` and `launchd/com.marcelocantos.mcpbridge-daemon.plist`. `install.sh:33-42` deletes an old supervisord program if it finds one. | Mark the Supervisor acceptance as no longer true. File a successor target for the LaunchAgent (see "behaviour with no target"). Do not treat 🎯T29 as evidence the daemon runs under supervisord. |

### Achieved, acceptance no longer what the code does

These were true when closed, then a later target changed the product and
left the old acceptance in place. Reading the acceptance as a current
contract is how the ledger misleads.

| Target | What the acceptance still says | What the code does | Proposed action |
|---|---|---|---|
| 🎯T1 | Prepend `mcpbridge`, optional `--config NAME`. Active upgrade detection for `brew`, `github`, and `cmd`. Default mode `notify`; `auto` opt-in. Passive detection via fswatch inside the wrapper. | CLI is `mcpbridge connect <path>` (`wrapper/src/main.c:56-73`). `--config` is rejected (`main.c:807-808`). No `daemon/internal/source/` and no `daemon/internal/scheduler/`. `wrapper/Makefile:27-33` sets `WATCH_SRC` empty. The daemon watches with fsnotify (`daemon/internal/watcher/watcher.go`) and does not install (`daemon/cmd/mcpbridge-daemon/main.go:8-10`). 🎯T11 recorded the retirement; 🎯T5 recorded the CLI. | Treat 🎯T1 as historical. Do not use its acceptance as the roadmap. A one-line note on the target that 🎯T5 and 🎯T11 superseded the CLI and the installers would stop the lie. |
| 🎯T1.4 | Respawn bookkeeping, cap, transition to FAILED on exhaustion. | 🎯T27 deleted that state. `wrapper/src/fsm.h:59-65` is STARTING, RUNNING, DRAINING, SWAPPING, FAILED. RUNNING + CHILD_EXIT goes to FAILED (`fsm.h:32`). | Acceptance is superseded by 🎯T27, which holds. |
| 🎯T1.7 | `main.c` parses `--` and treats the tail as the child command. | `main.c:802` calls `migration_die` on `--`. The child comes from the config file (`main.c:860-868`). | Superseded by 🎯T5.2, which holds. |
| 🎯T1.11 | `Config` is a discriminated `source` union (`brew` formula, `github` repo/asset) plus `upgrade` and `check_interval`. Unknown source types rejected. | `daemon/internal/config/config.go:57-67` has schema, name, command, args, url, path. Unknown JSON keys are ignored, which is how old `source` blocks still load (`config.go` has no those fields; the vestigial-fields fixture is the test of that). | Superseded by 🎯T11. The discovery and earlier-dir-wins half (`config.go:224-270`) still holds. |
| 🎯T1.12, 🎯T1.13, 🎯T1.14 | `daemon/internal/source/brew.go`, `github.go`, `daemon/internal/scheduler/scheduler.go`, and `main` running the scheduler. | None of those files are in `git ls-files`. `main.go:178-188` starts only the watcher. | Same as 🎯T11. Status `achieved` describes a deleted tree. |
| 🎯T1.15 | Watcher runs "alongside the scheduler". | Watcher runs; scheduler does not (`main.go:178-188`). The watch, debounce, and `binary_changed` behaviour in `watcher.go` still matches the rest of the acceptance, as later tightened by 🎯T16 and 🎯T20. | Strike the scheduler clause only. |
| 🎯T1.16 | `docs/config-schema.md` documents source types, upgrade modes, and `check_interval` as the schema. | `docs/config-schema.md:62-66` says those fields are ignored since v0.8.0. The formula, service block, and quick start still exist (`packaging/homebrew/mcpbridge.rb:19-46`, `README.md:52-80`), with the caveats bug under Docs. | The packaging half holds. The schema-doc bullet is superseded by 🎯T5.4 and 🎯T11. |
| 🎯T2 | Brew-binary lookup under launchd, including `brew_path` / common prefixes. | The brew source backend is gone with 🎯T1.12. No `MCPBRIDGE_BREW_PATH` in `*.go`, `*.c`, or `*.h`. | Superseded by 🎯T11. `docs/audit-log.md:91-96` is a dated release note, not current behaviour. |
| 🎯T3, 🎯T3.3 | `main.c` accepts `--url URL`. Manual form `mcpbridge --url … --config mnemo`. | `--url` is rejected (`main.c:804-805`). HTTP is selected by the config `url` field (`main.c:870-878`). The transport, reload, and e2e-file half of 🎯T3 still exists (`transport_http.c`, `wrapper/tests/e2e_http_reload_test.sh` is in the tree; not run). | Superseded by 🎯T5.2 for the flag. Do not reopen HTTP itself. |
| 🎯T3.4 | `agents-guide.md` shows `mcpbridge --url … --config <name>`. | `agents-guide.md:19` and `:156-166` show `connect <path>`. 🎯T5.4 rewrote the docs on purpose. | Superseded by 🎯T5.4. The acceptance is unmet because the docs moved forward, not because they drifted backward. |
| 🎯T5 | Front door is `mcpbridge connect <name>`, and the wrapper looks that name up. The name field is stored with the HTML escapes `&lt;name&gt;`. | `main.c:56` and `config_load` (`main.c:844`) take a filesystem path. The wrapper does not scan `~/.config/mcpbridge` for a bare name. 🎯T5.2's acceptance (the path form) holds. | Fix the parent name and the first acceptance bullet so they say `<path>`, matching 🎯T5.2. The HTML escapes are an ill-formed name, not a product bug. |
| 🎯T5.1 | Context still shows `source`, `upgrade`, and `check_interval` as part of the v2 envelope. | The acceptance bullets (parse schema 2, reject both or neither command/url, reject non-loopback and https, reject schema 1) match `config.go:102-163`. The context example does not. | Leave achieved. Replace the context envelope so it does not teach the retired fields. |
| 🎯T5.3 | "Daemon loads schema v2 configs for upgrade polling" and "scheduler / source / watcher tests still pass". | The daemon loads schema 2 (`main.go:149-156`). There is no scheduler and no source package to test. | Rename off "upgrade polling". The load half holds. |
| 🎯T7 | On HTTP 4xx, silently retry the in-flight tool call. Unreachable for more than N seconds, default 30s. | Side-effecting methods get `-32002` and are not replayed (`dispatch.c:294-328`, the call at `dispatch.c:470`). Default timeout is 300000 ms (`wrapper/src/config.h:56-57`). 🎯T7.1 and 🎯T9 narrowed this. README matches the code, not 🎯T7. | Point 🎯T7's acceptance at 🎯T7.1 / 🎯T9. Do not "fix" the code back to a silent tools/call retry. |
| 🎯T7.1 | Backoff `1s -> 5s -> 30s`. | `transport_http.c:884-888` is 100, 500, 1000, 2000, 5000 ms. README (`README.md:136-137`) and STABILITY (`STABILITY.md:176`) match the code. The idle-no-poll, 5-minute default, and `-32001` halves of 🎯T7.1 still match (`config.h:42-49`, `dispatch.c:393`). | Correct the backoff bullet to the table in `transport_http.c`. |
| 🎯T8 | For a URL backend, if a binary is worth watching, resolve it via `source.formula`. | `main.c:879-882` sends no `child_binary` for HTTP. `watcher.go:152-159` skips URL-shaped paths and never consults a formula. Not lstat'ing the URL (the first bullet) holds. | The third bullet died with the source backends. The resulting gap (HTTP upgrades are invisible to fsnotify) has no target. See below. |

### Achieved, and the acceptance still matches

By reading, not by running. 🎯T1.1 (two trees, top-level `Makefile`), 🎯T1.2
(the wire doc exists; several of its claims are wrong — that is a docs
finding, not a missing document), 🎯T1.3 (`mcp.h` / `mcp.c`, 4 MiB cap at
`mcp.h:31`), 🎯T1.5 (stdio transport), 🎯T1.6 and 🎯T1.6.1 (dispatch; the
initialize-forward special case was not re-traced line by line), 🎯T1.8
(UDS server, SIGHUP at `main.go:198-200`), 🎯T1.9 (daemon client), 🎯T1.10
and 🎯T1.10.1 and 🎯T1.10.2 (reload, replay, 1s→5s daemon backoff at
`main.c:201-202`), 🎯T3.1 (message vtable is `pump`/`send`/`poll_fd` at
`transport.h:50-80`, which the acceptance allows as "or equivalent"),
🎯T3.2 (HTTP transport, plain `http://` loopback, cap `HTTP_BODY_MAX` at
`transport_http.c:41`), 🎯T5.2, 🎯T5.4 (the four named docs use
`connect <path>`; the formula caveats are outside that list and are a docs
finding), 🎯T10 (`dispatch.c:249` area builds `-32001` `data`), 🎯T11 (the
decision is recorded in the target and the backends are gone), 🎯T13
(`server.go:115-146`), 🎯T15 (publish `c.reg` under `s.mu` at
`server.go:428-430`), 🎯T16 (`watcher.go:182-187`), 🎯T17 (HTTP errno mapped
off the fatal path at `main.c:280-288`), 🎯T20 (Chmod excluded at
`watcher.go:299`, size+mtime at `watcher.go:325-340`), 🎯T21 (`-32003` at
`dispatch.c:420` and `:598`), 🎯T25 and 🎯T26 (EPROTO past the cap,
`transport_http.c:36-41`, `transport_stdio.c:275-284`), 🎯T27 (`fsm.h`
has no RESPAWN; STABILITY `222-226` documents the exit), 🎯T28 (scanner
claimed at `mcp.h:95`; the allocation test was not re-read), 🎯T30
(`scripts/sign.sh:14-15` identity `N29CRQ669R`, `Makefile:21`,
`wrapper/Makefile:69`).

🎯T9's acceptance (re-handshake, replay reads, error on writes, cycling log,
regression test file present) matches `dispatch.c` and
`main.c:321-334`. One clause, "restore any tool-result subscriptions", is
not a separate mechanism: `resources/subscribe` is on the replay-safe list
(`dispatch.c:317`) and is replayed only if it was in flight. A subscription
that is not an in-flight request is not restored. That is narrower than the
sentence. Not given its own row because the operational contract agents
see is the replay list, which STABILITY documents.

### Important behaviour with no target

1. **Fixed signed daemon path.** `launchd/run-mcpbridge-daemon.sh:21-27`
   runs `daemon-pin path mcpbridge bin/mcpbridge-daemon …` when that
   command exists, otherwise the Homebrew opt binary. Nothing in the
   ledger names this. It is the behaviour of `d040b2a`.

2. **LaunchAgent replaced Supervisor.** 🎯T29's acceptance is now false
   and no successor target says "one LaunchAgent owns the user socket,
   and `launchd/install.sh` stops the Homebrew job first."

3. **An upgrade during daemon downtime is not replayed.** `watcher.go:216-221`
   baselines size+mtime at `Track`. A binary replaced while no watch was
   held becomes the baseline and does not fire `binary_changed`.
   `docs/wire-protocol.md:281-283` claims the opposite. `docs/audit/fable-2026-07.md`
   called this F7; it never became a target. 🎯T20 forbids reloads on
   exec, which is what makes a pure reconnect insufficient.

4. **A second reload during a cycle is dropped.** `main.c:397-398` logs
   "reload already in progress; ignoring new one" and does not remember
   the seq. No target.

5. **`reload_ack` is only ever `ok`.** The only send is `main.c:311-312`.
   `drain_timeout`, `spawn_failed`, and `init_failed` are named in
   `docs/wire-protocol.md:227-229` and `STABILITY.md:122-123` and are a
   written 1.0 gap at `STABILITY.md:294-300`, with no target.

6. **Capabilities diff across reload** is the same 1.0 gap
   (`STABILITY.md:277-292`) and has no target. The code emits three
   `list_changed` notifications unconditionally (`dispatch.c:541-543`)
   and does not compare `capabilities` or `protocolVersion`.

7. **HTTP backends are not watched.** `main.c:879-882` registers no
   child path, so a `brew upgrade` of an HTTP server does not produce a
   daemon reload. Session survival for those servers is the 4xx
   self-reload path only. 🎯T8's `source.formula` bullet was the last
   wording that tried to watch them, and 🎯T11 deleted `source`.

## Docs

Claim, where it is written, what the code does, proposed wording.

### D1. The wrapper checks socket ownership

`docs/wire-protocol.md:37-38` says the wrapper verifies ownership and mode
and refuses a socket it does not exclusively own.

`wrapper/src/daemon_client.c:145-154` calls `socket` and `connect` and
returns. There is no `stat`, `fstat`, or mode test in that file.

Proposed: delete the sentence. Keep the daemon's `0700` directory and
`0600` socket (`daemon/internal/socket/server.go:155`, `path.go:64-72`).

### D2. Linux socket path is used only when writable, and macOS falls back

`docs/wire-protocol.md:28-33` and `STABILITY.md:77-83` say Linux uses
`$XDG_RUNTIME_DIR` when it is set and writable, and that both platforms
fall back to `$TMPDIR/mcpbridge-$UID` when the preferred place is
unavailable. `daemon/internal/socket/path.go:18-21` repeats the writable
claim in a comment.

`path.go:39-45` returns the XDG path whenever the variable is non-empty.
It does not check writability. On darwin (`path.go:33-38`) a resolved home
never falls through to `tmpSocketPath`. The wrapper matches that
(`main.c:141-160`): macOS always uses `~/Library/Caches/mcpbridge/daemon.sock`
when `HOME` is set.

Proposed: "macOS: `$HOME/Library/Caches/mcpbridge/daemon.sock`. Linux:
`$XDG_RUNTIME_DIR/mcpbridge/daemon.sock` when `XDG_RUNTIME_DIR` is
non-empty, otherwise `$TMPDIR/mcpbridge-$UID/daemon.sock` (or `/tmp` when
`TMPDIR` is unset). Neither binary probes whether the directory is
writable."

### D3. `register.name` comes from the basename or from `--config`

`docs/wire-protocol.md:144-147` says `name` is `basename(argv[1])` in stdio
mode or `--config NAME`, and that the daemon looks up the file to find
upgrade metadata.

The wrapper sends the config file's `name` (`main.c:354-359` passes
`c->config_name`). `--config` is a migration error (`main.c:807-808`).
The daemon uses the name for `config_found` (`main.go:158-165`) and does
not read an upgrade block.

Proposed: "`name` is the config file's `name` field. The daemon sets
`config_found` from that lookup. It does not read upgrade metadata from
the file."

### D4. Deregister may stop polling

`docs/wire-protocol.md:172-174` says the daemon MAY stop polling that
server when the last wrapper for the name goes away.

The daemon does not poll (`main.go:163-165`). Deregister drops that
connection's watch (`watcher.go:174-179`).

Proposed: "The daemon drops that connection's fsnotify watch. It does not
poll."

### D5. Reload means the daemon installed a build and the wrapper diffs tools

`docs/wire-protocol.md:191-193` says the daemon has installed a new
version, and the wrapper should diff the tool list.

The daemon does not install (`main.go:8-10`). After a successful replay
the wrapper emits `tools`, `prompts`, and `resources` `list_changed`
unconditionally (`dispatch.c:541-543`). There is no byte compare.

Proposed: "The daemon has seen the watched binary change, or a manual
SIGHUP. The wrapper drains, cycles the backend, replays `initialize`,
emits the three `list_changed` notifications, and acks. It does not diff
the tool list."

### D6. A reload lost during a daemon restart is noticed later

`docs/wire-protocol.md:279-283` says an unacked reload is recovered
because the next fsnotify event re-detects the change.

`watcher.go:216-221` records the signature at track time. A file that
already changed while the daemon was down is the baseline, so no event
fires. Separately, a reload that arrives mid-cycle is ignored
(`main.c:397-398`) and not queued.

Proposed: "A `reload` that was in flight is not retried. A binary that
changes while the daemon is down is not detected on the next register:
the watcher baselines the file as it is at `Track`. A later content
change is required. A second `reload` that arrives while one cycle is in
progress is ignored."

### D7. The `register_ok` example sets `polling` true

`docs/wire-protocol.md:158` shows `"polling": true`. The next paragraph
(`166-168`) says the field is always false. `main.go:163-165` returns
`false`.

Proposed: set the example to `false`.

### D8. STABILITY still says the C wrapper rejects IPv6

`STABILITY.md:315-316` says `::1` is named in the schema and the C wrapper
currently rejects IPv6 forms. The same file at line 140 says both
validators accept bracketed `::1` from v0.10.0.

`wrapper/src/config.c:120-123` special-cases a bracketed host.
`config.go:166-170` accepts `::1` via `url.Hostname()`. The fixtures
include `http-ipv6-loopback-port.json` and `http-ipv6-loopback-no-port.json`.

Proposed: delete the "currently rejects" sentence in gap 4. Point at the
table on line 140. Widening TLS, remote hosts, and a standing GET SSE
stream is still the real gap.

### D9. STABILITY still names a RESPAWN path

`STABILITY.md:218` says the FSM's RESPAWN path is not driven.
`wrapper/src/fsm.h:59-65` has no such state. Lines 222-226 of STABILITY
already state the real rule (stdio child death while RUNNING exits the
wrapper).

Proposed: delete the RESPAWN parenthetical. Keep lines 222-226.

### D10. Homebrew caveats still show the v0.3 argv

`packaging/homebrew/mcpbridge.rb:57-62` tells the user to pass
`"--"`, `"real-mcp-server"`. `main.c:802` rejects `--` with a migration
message. The formula comment at `mcpbridge.rb:35-38` still calls the
daemon "a long-lived upgrade poller."

`docs/packaging.md` and `agents-guide.md` already show `connect <path>`.
The caveats are what `brew info` prints, so they override those docs for
anyone installing from the tap copy of this text. The release workflow
does not install from this file's `caveats` block (`release.yml:101-112`
supplies its own `install` and `formula_includes`, with no caveats).

Proposed caveats args: `["connect", "~/.config/mcpbridge/<name>.json"]`.
Replace "upgrade poller" with "fsnotify watcher".

### D11. Packaging says the Homebrew release is still a manual follow-up

`docs/packaging.md:184-196` says to hand-edit `url` and `sha256` in the
formula and that a GitHub Actions workflow is a follow-up.
`.github/workflows/release.yml:87-120` publishes the tap with
`homebrew-releaser` on `release: published`. `STABILITY.md:322-324`
already says that automation exists.

The checked-in formula is a stale template: `url` is the v0.1.0 tarball
and `sha256` is `REPLACE_ME_ON_RELEASE` (`mcpbridge.rb:12-13`). It is not
what the workflow uploads.

Proposed: "Tag a release. `.github/workflows/release.yml` builds the
three platform tarballs and homebrew-releaser updates
`marcelocantos/homebrew-tap`. `packaging/homebrew/mcpbridge.rb` in this
repo is a template (placeholder sha256, old caveats) and is not the
formula users install."

### D12. The LaunchAgent is documented as running the Homebrew binary

`AGENTS.md:20-21`, `docs/packaging.md:76-77`, and `agents-guide.md:84-85`
say the agent runs the installed Homebrew daemon, or `MCPBRIDGE_DAEMON_BIN`
if set.

`launchd/run-mcpbridge-daemon.sh:13-27`: `MCPBRIDGE_DAEMON_BIN` wins;
otherwise, when `daemon-pin` is on `PATH`, the binary is that command's
fixed signed copy; otherwise it is `$(brew --prefix)/opt/mcpbridge/bin/mcpbridge-daemon`.

Proposed, for all three places: "The LaunchAgent runs
`launchd/run-mcpbridge-daemon.sh`. That script uses
`MCPBRIDGE_DAEMON_BIN` when set, otherwise `daemon-pin`'s fixed copy of
the Homebrew release when `daemon-pin` is installed, otherwise the
Homebrew opt binary."

### D13. Agent-guide daemon help omits `--help-agent`

`agents-guide.md:266-278` lists the daemon flags and stops at `--help`.
`daemon/cmd/mcpbridge-daemon/main.go:76` and `:114-124` implement
`--help-agent` and print the usage text plus the embedded guide.

The wrapper's own `--help-agent` (`main.c:75-97`, printed at `:784`) is a
short paraphrase, not `agents-guide.md`. That is 🎯T12, not a second bug.
The guide should not imply the two flags print the same text until T12
lands.

Proposed: add `--help-agent` to the daemon block, and one sentence that
the daemon's flag includes this guide while the wrapper's flag does not
yet.

### D14. Troubleshooting says `config_found` is in the daemon log

`agents-guide.md:210-214` and `docs/packaging.md:171-176` say to read
`config_found` from the daemon log, in verbose mode.

`server.go:455-459` logs `conn: registered` with id, name, child_pid, and
child_binary. `config_found` is only a field on the `register_ok`
envelope (`server.go:435-441`). The wrapper copies it into the event
(`daemon_client.c:348-351`) and does not log it.

Proposed: "The daemon log line is `conn: registered name=… child_binary=…`.
`config_found` is on the `register_ok` envelope to the wrapper, not in
that log line. A URL backend registers with an empty `child_binary`
(`main.c:879-882`); the watcher then has nothing to track, so a missing
reload is not evidence that `config_found` was false."

### D15. Config discovery is `$HOMEBREW_PREFIX`

`docs/config-schema.md:17-23` lists `~/.config/mcpbridge/`, then
`$HOMEBREW_PREFIX/share/mcpbridge/`, then `/usr/local/share/mcpbridge/`.
It does not mention `MCPBRIDGE_CONFIG_DIR`.

`main.go:42-60` uses `MCPBRIDGE_CONFIG_DIR` alone when set, otherwise
`~/.config/mcpbridge`, `/opt/homebrew/share/mcpbridge`, and
`/usr/local/share/mcpbridge`. The prefix is not read from Homebrew.
`STABILITY.md:149-154` matches the code.

Proposed: replace the discovery list in `docs/config-schema.md` with the
four STABILITY rows.

### D16. README states the HTTP outage contract as if it covered stdio

`README.md:131-141` says that while a tool call is waiting the wrapper
retries the upstream connect on a 100ms→5s backoff, and on timeout
returns `-32001`, in a section that is not marked HTTP-only.

That backoff and the timeout are the HTTP transport
(`transport_http.c:884-888`, applied from `main.c:878`). A stdio child
that dies while RUNNING is FAILED and the wrapper exits (`fsm.h:32`,
`STABILITY.md:222-226`). STABILITY puts this table under "Resilience
guarantees (HTTP backend)" (`STABILITY.md:165`), which is the accurate
scope.

Proposed: start the outage paragraph with "For a URL backend".

### Header comment that reads as a contract

`wrapper/src/config.h:13-16` says the daemon validates `source`,
`upgrade`, and `check_interval`. `config.go:57-67` does not have those
fields and does not validate them. `docs/config-schema.md:62-66` is the
right sentence: they are ignored.

Proposed comment: "Unknown JSON fields, including the retired `source`,
`upgrade`, and `check_interval` keys, are ignored. The daemon does not
validate them."

## Appendix — source files

What each file does, and what was wrong in it for this audit. Test
honesty is out of scope; "tests" here is only which test file names the
target, not whether those tests can fail.

### `daemon/cmd/mcpbridge-daemon/main.go`

Loads configs, listens on the UDS, runs the fsnotify watcher, broadcasts
reload on SIGHUP. Does not poll or install. `polling` in `register_ok` is
hard-coded false. Help text matches the binary except where D12 and D13
describe the LaunchAgent and `--help-agent` in the agent guide. Nothing
else wrong in the file.

### `daemon/internal/config/config.go`

Schema v2 parse and discovery. Earlier directory wins. Loopback is
`localhost`, `127.0.0.1`, `::1`. No source backends. Holds for 🎯T5.1's
acceptance; the target context is stale.

### `daemon/internal/config/doc.go`

Package comment. Read. No contradiction found.

### `daemon/internal/socket/path.go`

Socket path rules. The comment claims an XDG writability check the
function does not perform (D2).

### `daemon/internal/socket/protocol.go`

Wire envelope, version 1, the nine message types. `Polling` and the
failure `reload_ack` statuses are fields the types allow; the daemon
does not decide them. Nothing else wrong.

### `daemon/internal/socket/server.go`

Listener, flock singleton (🎯T13), register, broadcast. `Close` unlinks
then unlocks (🎯T14). Does not log `config_found` (D14). `sendError` is
only called with `bad_envelope` (`server.go:385`, `:411`). The wire doc's
list of known error codes is wider than what this file sends; that is a
doc overclaim of the reserved vocabulary, not a second behaviour bug.
Oversized lines fail the read (`server.go:496-498`) and drop the
connection without a `line_too_long` envelope.

### `daemon/internal/socket/doc.go`

Package comment. Read. No contradiction found.

### `daemon/internal/watcher/watcher.go`

Per-connection watches, URL skip, Chmod ignored, size+mtime baseline.
The baseline-at-track rule is the missed-upgrade behaviour with no
target. Comment at the top still says "the scheduler didn't drive the
upgrade" (`watcher.go:5-6`); there is no scheduler. Comment only.

### `wrapper/src/main.c`

Event loop, CLI, daemon reconnect, reload. Findings: hardcoded
`--help-agent` (🎯T12), dropped overlapping reload (`397-398`), HTTP
`child_bin` NULL (`879-882`), `--` / `--url` / `--config` rejected.
Daemon backoff 1s→5s matches the wire doc.

### `wrapper/src/config.c` and `config.h`

Schema v2 for the wrapper, including `tool_call_timeout_ms` and
bracketed IPv6. The header comment about daemon-side validation is
wrong (see above). The parser itself matches `docs/config-schema.md`.

### `wrapper/src/daemon_client.c` and `daemon_client.h`

Dial, hello, register, read envelopes. No ownership check (D1).
`reload_ack` sender accepts any status string; `main.c` only passes
`"ok"`.

### `wrapper/src/dispatch.c` and `dispatch.h`

Forward, queue, replay, `-32001`/`-32002`/`-32003`, unconditional
`list_changed`. The header comment at `dispatch.h:28` still says
"tools/list caching, diffing". The code does not diff (`dispatch.c:541-543`).
Comment only; the user-facing claim is D5.

### `wrapper/src/fsm.c` and `fsm.h`

Five states, no RESPAWN. Matches 🎯T27 and contradicts 🎯T1.4 and
`STABILITY.md:218` (D9).

### `wrapper/src/mcp.c` and `mcp.h`

Frame and classify MCP messages. Default line cap 4 MiB. `list_changed`
builder for tools, prompts, resources. No doc contradiction in the
module itself.

### `wrapper/src/transport.h`

Message-oriented vtable (`poll_fd`, `pump`, `send`). Matches 🎯T3.1's
"or equivalent". The "two kinds are planned" wording is historical; both
exist.

### `wrapper/src/transport_http.c` and `transport_http.h`

Streamable HTTP, loopback only, body cap equal to the stdio line cap,
backoff 100ms→5s. No client ping (🎯T6). MCP protocol version string
`2025-11-25` (`transport_http.c:29`) is not mentioned in STABILITY or
the agent guide. That is an omission, not a contradiction: the header
is an implementation detail of the HTTP backend. Noted so it is not
invisible. No target.

### `wrapper/src/transport_stdio.c` and `transport_stdio.h`

fork/exec, stop escalates to SIGKILL, oversized line is EPROTO (🎯T26).
Nothing in the docs contradicted by this file beyond the stdio-death
rule already corrected in STABILITY lines 222-226.

### `wrapper/src/log.c`, `log.h`, `util.c`, `util.h`

Logging and small helpers. No behaviour the docs mis-state.

### `Makefile`, `wrapper/Makefile`, `scripts/sign.sh`

`make` builds both binaries and signs them on macOS. The daemon stages
`agents-guide.md` for `go:embed`. The wrapper does not. `wrapper/Makefile:6`
points at a `CLAUDE.md` this repo does not contain. `WATCH_SRC` is empty
on both platforms (`wrapper/Makefile:27-33`); the comment above it still
describes a compile-time kqueue/inotify choice that selects no file.

### `launchd/install.sh`, `launchd/run-mcpbridge-daemon.sh`, the plist

Render and load the user LaunchAgent, stop Homebrew and an old
supervisord unit, exec the pinned or Homebrew daemon. Documented
incompletely (D12). 🎯T29 does not describe this.

### `packaging/homebrew/mcpbridge.rb`

Template formula. Caveats are the v0.3 CLI (D10). Service block itself
(run the daemon, keep alive, log under `var/log`) matches
`docs/packaging.md` section 2.

### `.github/workflows/ci.yml`

`make` then `make test` on ubuntu-latest and macos-latest, Go 1.24.
Matches `README.md:174` and `AGENTS.md:4-5`. Not a behaviour doc.

### `.github/workflows/release.yml`

Three platform tarballs plus homebrew-releaser. Contradicts
`docs/packaging.md` section "Release workflow" (D11). Does not sign
with the Developer ID; `AGENTS.md:17-19` says that plainly and matches.

### `README.md`

Two-process model, `connect <path>`, fsnotify, no installer, resilience
section. The outage paragraph is HTTP behaviour written as general
(D16). "Work in progress" (`README.md:163`) is taste, not a false
command. The quick start matches the code aside from D16.

### `AGENTS.md`

Build, signing, LaunchAgent. Signing section matches `scripts/sign.sh`
and 🎯T30. The LaunchAgent sentence omits `daemon-pin` (D12). Short
enough that this is the whole file.

### `agents-guide.md`

Install walkthrough matches `connect <path>` and the LaunchAgent, with
D12, D13, and D14. The "does not" list matches the code. The
`0.0.0-dev` gotcha matches `Makefile:8` and `main.go:36`.

### `STABILITY.md`

The CLI, schema v2, vestigial `polling`, retired source fields, and the
HTTP resilience table match the code, except D2 (writable XDG), D8
(IPv6 rejection), and D9 (RESPAWN). Gap 5's remark that publishing is
automated matches `release.yml` and contradicts `docs/packaging.md`.

### `docs/config-schema.md`

Field table matches both parsers, including timeout and `::1`. Discovery
list does not (D15). The ignored-fields note is right.

### `docs/wire-protocol.md`

Framing, 256 KiB cap (`server.go:26`, `daemon_client.c:159`), envelope,
hello/register/reload/shutdown, and the 1s→5s reconnect match. D1–D7
are the contradictions.

### `docs/packaging.md`

Install and `connect <path>` walkthrough match, including the LaunchAgent
section except D12. Troubleshooting has D14. The release section is D11.
The sample log line `version=0.4.0` (`docs/packaging.md:56`) is an
illustration, not a claim about this tree's version injection
(`Makefile:8`).

### `docs/audit-log.md`

Dated release notes. The v0.3.0 entry describes `--url` and
`MCPBRIDGE_BREW_PATH` as what that release shipped. That was true then.
It is not current behaviour. The file does not say it is. No proposed
edit. The v0.5.0 entry calls 🎯T6 "identified, not yet implemented"; the
ledger has since set it aside. One clause, historical.

### `docs/audit/fable-2026-07.md` and `docs/audits/entropy-audit-2026-08-22.md`

Point-in-time. Several findings they name are fixed (RESPAWN deleted,
IPv6 accepted, STABILITY's `source` rows rewritten, `conn.reg` locked).
They are not current contracts. Not given proposed wording. 🎯T27,
🎯T15, and the schema corpus post-date them.

### `NOTICES.md`

cJSON MIT, fsnotify BSD, x/sys BSD. `daemon/go.mod` requires fsnotify
v1.9.0. Matches.

### `hygiene.yaml`

Declares `make test` on push/PR. `ci.yml` runs that. Not audited further.

## Confirming commands left unrun

- `mcpbridge --help-agent` and `mcpbridge-daemon --help-agent`, to show
  the wrapper text is the C string and the daemon text contains an
  `agents-guide.md` heading (🎯T12).
- A daemon restart across a replaced binary, to show no `binary_changed`
  reload when the new inode is the first `Track` baseline.
- `brew info mcpbridge` on a tap install, to show the caveats argv.
  Not run: this audit must not touch Homebrew.

## Intake

Read against the tree on this branch. No target was re-achieved: several restated bullets still say `make test` passes, and this intake did not run it. Achieved text is immutable, so a restatement reopens the target.

False achieved. 🎯T4–🎯T4.5 confirmed: the context already records the 2026-04-22 abandonment, and the wrapper still parses MCP and HTTP. Set aside. 🎯T29 confirmed: no `supervisor/` tree; `launchd/install.sh` is the owner of the socket. Set aside. Successor is 🎯T39.

Acceptance stale, reopened and restated, not re-achieved. 🎯T1, 🎯T1.4, 🎯T1.7, 🎯T1.11, 🎯T1.15, 🎯T1.16, 🎯T3, 🎯T3.3, 🎯T3.4, 🎯T5, 🎯T5.3, 🎯T7, 🎯T7.1, 🎯T8 confirmed. 🎯T5.1 confirmed for the context example only; its acceptance bullets were left as written. The `&lt;name&gt;` spelling on 🎯T5 is rejected as a product bug; it was an ill-formed name, and the path form is what was restated.

Superseded, set aside rather than reopened. 🎯T1.12, 🎯T1.13, 🎯T1.14, and 🎯T2 confirmed: the source and scheduler packages are gone, which is 🎯T11.

Still the contract, reopened only because an achieved target cannot depend on an open one. Acceptance unchanged: 🎯T1.6 (depends on 🎯T1.4), 🎯T1.6.1 (depends on 🎯T1.7), 🎯T1.10.1, 🎯T1.10.2, 🎯T1.10, 🎯T5.2, 🎯T5.4, and 🎯T9 (depends on 🎯T8). 🎯T1.6.1's `depends_on` was cleared so 🎯T1.6 can list that child without a cycle through 🎯T1.7. 🎯T5 now depends on 🎯T5.1–🎯T5.4 and 🎯T7 on 🎯T7.1, which validate requires of a dotted family. 🎯T9's "restore any tool-result subscriptions" stays: it is narrower than the sentence (`resources/subscribe` is replayed only while in flight) and was not weakened.

Left as they were. 🎯T12 confirmed still open (hardcoded `agent_help_text`). 🎯T6 and 🎯T14 confirmed set aside. The "acceptance still matches" rows other than the parents above are confirmed holds: 🎯T1.1–🎯T1.3, 🎯T1.5, 🎯T1.8, 🎯T1.9, 🎯T3.1, 🎯T3.2, 🎯T10, 🎯T11, 🎯T13, 🎯T15–🎯T17, 🎯T20, 🎯T21, 🎯T25–🎯T28, 🎯T30.

Behaviour with no target. Fixed signed daemon path and the LaunchAgent replacement: confirmed, 🎯T39. A second reload dropped, `reload_ack` only `ok`, and the capabilities diff: confirmed, 🎯T41. HTTP binaries unwatched: confirmed, 🎯T37, without restoring `source.formula`. An upgrade during daemon downtime: partly confirmed as behaviour, rejected as a new defect. 🎯T20 baselines size and mtime at `Track` on purpose. D6 was corrected to say that.

Docs corrected to the code. D1, D2 (including the `path.go` comment), D3, D4, D5, D7, D9, D10 (caveats and the poller comment; url and sha256 untouched), D11, D12, D13, D14, D15, D16, and the `config.h` header. D8 partly confirmed: both validators accept bracketed `::1`; the dialer still rejects it. The gap paragraph now says that, and 🎯T38 is the dialer. The 256 KiB line cap stays the contract; the reader is 🎯T43. `command` stays absolute in the schema; both validators accepting a relative command is 🎯T32. `wrapper/Makefile` no longer cites `CLAUDE.md` or a kqueue/inotify watcher. `hygiene.yaml` `agent.repo-agents-md` is `present` because `AGENTS.md` is in the tree. Dated audit-log and entropy-audit files were left as point-in-time notes.
