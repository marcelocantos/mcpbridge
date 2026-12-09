# Steady-state lens pass — mcpbridge

- **Date:** 2026-12-09
- **Lens:** `steady-state` (version 1)
- **Product class:** Daemon (`mcpbridge-daemon`, Go LaunchAgent `com.marcelocantos.mcpbridge-daemon`) + long-lived per-session proxy wrapper (`mcpbridge`, C; forks a per-server stdio `monitor_run` child process on `master`)
- **Repository HEAD:** `1afc68676a75310b6b241969d13059d23fd31cb5` (branch `filler/lens-steady-state-2026-12-09`, branched from `master`)
- **Mode:** Record-only, read-only pass (no builds, no test runs, no second daemon instance, no client connections, no credential/config/keychain reads)
- **Intake:** 2026-12-09, verified against `5f62c3b` (the record commit; product sources are `1afc686`). Corrections are in [Intake corrections](#intake-corrections-2026-12-09). Targets filed there. No product code changed.

## Installed binary lineage

**The installed daemon does not match `master` HEAD.**

- **Installed binary:** `/Users/marcelo/.local/libexec/pinned/mcpbridge/bin/mcpbridge-daemon` (PID `8235`, started `2026-12-09 05:57:48 +11:00`, `svc status mcpbridge-daemon` → `running`)
- **Build info (`go version -m`):** `go1.24.13`, `main.Version=0.10.0`, `vcs.revision=9d38988056145fec632b0c4ef3c69f49e716c371`, `vcs.time=2026-09-17T07:30:41Z`, `vcs.modified=false`
- **Gap vs `master` (`1afc686`):** 8 commits behind `master`.
  - In `daemon/`: `daemon/internal/socket/path.go` (6 lines) and `daemon/internal/watcher/watcher.go` (46 lines: `ErrEventOverflow` rescan, `T54`) changed between `9d38988` and `1afc686`, plus `daemon/internal/watcher/watcher_test.go` (158 lines). The test file is not in the binary. Neither production file adds timers, tickers, or idle background work, so the installed daemon's zero-client steady-state profile is representative of `master`.
  - In `wrapper/`: substantial changes landed in `bc26507` and `1afc686`, notably the stdio `monitor_run` child process (`wrapper/src/transport_stdio.c:210-255`), which is present on `master` HEAD and not yet shipped in `v0.10.0`.

## Baseline measurements

### Scope and conditions

- **Typical live load observed:** Installed `mcpbridge-daemon` (PID `8235`, `v0.10.0`) sampled every 60 s over **33.39 minutes** (`2026-12-09T08:55:55Z` to `2026-12-09T09:29:18Z`, `2003.4 s`, 33 samples total) via `.lens/sample.py` (uncommitted) run under two detached `cv` jobs:
  - `cv` job `766`: samples `0..20` (`08:55:55Z–09:15:55Z`, 20 min; terminated by `cv` after losing its `default` pool lease during a `cvd`/pool interruption)
  - `cv` job `783`: samples `21..32` (`--append --count 12`, `09:18:18Z–09:29:18Z`, completed exit 0)
- **Client state during sampling:** `unix_sockets == 1` (the listening UDS only) and `pgrep -l mcpbridge` showed only PID `8235` (`0` running `mcpbridge` wrappers). The host's live typical load during the pass was therefore **zero connected clients (idle)**.
- **Idle beside the installed one:** *Not measured* — read-only mode and credential-isolation rules forbid starting a second instance or connecting to the live daemon.
- **Wrapper (`mcpbridge`) runtime baseline:** *Not measured* — zero `mcpbridge` wrapper processes were running on the host during the pass, and read-only mode forbids building or launching a wrapper. All wrapper findings below are source-verified on `master` HEAD (`1afc686`) and require baseline measurement by the ratchet target.

### Measured numbers — installed `mcpbridge-daemon` (PID 8235, 0 connected clients)

| Metric | Measured value | Spread / notes | Method |
|---|---|---|---|
| CPU seconds per hour (`ps`) | `0.0000 CPU-s/hr` (window); `0.0034 CPU-s/hr` (14.53 h lifetime avg) | `0:00.05` → `0:00.05` over `2003.4 s` (`etime` `13:58:07` → `14:31:31`); 10 ms `ps` resolution | `ps -o etime=,time= -p 8235` at start and end (`n=33`) |
| CPU seconds per hour (Loadmon, 1 h) | `0.00193 CPU-s/hr` (`cpu_cores = 5.35e-7`) | `cpu_peak_cores = 1.13e-5`; 60 sub-ms Go-runtime blips at median interval `60.88 s` (`41.24–83.26 s`) | Loadmon `GET /v1/workloads/svc%3Amcpbridge-daemon?window=3600` & `GET /v1/processes/0000202b-0000-0000-6b18-532c00097496/samples` |
| Idle wakeups per second | `0.000 /s` | `min=0`, `max=0`, `sum=0` across `28/33` completed 30 s captures (`840 s` total); 5 captures hit the 55 s subprocess timeout under heavy host load | `top -l 2 -s 30 -pid 8235 -stats pid,idlew` (second sample) |
| Physical footprint | `3,671,040 B` (`3,585 KB`) | Flat across all `33/33` samples (`phys_footprint_peak: 3,703,808 B` / `3,617 KB`; `3,585 KB` dirty, `1,424 KB` clean, `0 B` reclaimable). Loadmon 1 h: `3,670,544 B` flat (`n=60`) | `footprint 8235` every minute (`n=33`); Loadmon process samples |
| Resident memory (RSS) | `2,416–2,624 KB` | `2,624 KB` for initial samples, compressed to `2,416 KB` under host memory pressure (`n=33`) | `ps -o rss= -p 8235` every minute (`n=33`) |
| Memory slope (33-min window) | `0.00 B/hr` | Exact `0.000000 B/s` OLS slope over `t >= 10 min` (`n=23` footprint samples) | Least-squares fit on `footprint 8235` samples |
| Memory slope (4-hour / multi-day) | *Not measured continuously* | Loadmon 30-day workload series returned only 2 persisted minute rows (`2026-11-27T22:21Z` and `2026-12-01T23:55Z`, both `mem_bytes = 4,194,304 B`, `written_bytes = 0`), because Loadmon persists minute rows only above its notability threshold (`100 ms` CPU/min, `1 MiB` disk/net, or `≥64 MiB` memory moving 10%). 14.5 h uptime peak (`3,617 KB`) vs current (`3,585 KB`) shows no idle growth | Loadmon `GET /v1/workloads/svc%3Amcpbridge-daemon/series?from=<30d>&to=<now>` |
| Threads | `9` | Constant `9` across all `33/33` samples (Go runtime M pool) | `ps -M -p 8235` (excluding header, `n=33`) |
| Open files / FDs | `14` `lsof` entries (`11` numeric FDs, `1` unix socket) | Constant across all `32/32` completed captures (`1` timed out at 15 s under host load): `0r` chr, `1u`/`2u` log, `3u` lockfile, `4u` unix listener, `5u`/`6u` kqueues, `7–10` pipes | `lsof -n -P -p 8235` (excluding header, `n=32`) |
| Disk bytes per hour | `0 B/hr` read, `0 B/hr` written | `0 B` in 1 h Loadmon window and both 30-day persisted rows | Loadmon `GET /v1/workloads/svc%3Amcpbridge-daemon?window=3600` |
| Child processes | `0` | Constant `0` across all `33/33` samples; Loadmon `procs=1`, `reaped_cpu_ns=0` | `pgrep -P 8235` (`n=33`); Loadmon workload detail |

### Unmeasured items (explicit)

1. **Idle beside the installed daemon** (3 runs, 30 min each): not measured (read-only / no second instance).
2. **4-hour continuous leak slope** (daemon with connected wrappers, and wrapper under active/idle cycles): not measured.
3. **Wrapper (`mcpbridge`) + stdio monitor runtime CPU, wakeups, footprint, and FDs**: not measured (no live wrappers on host; read-only mode forbids running test instances).
4. **Daemon FD count and wakeup rate with a live stdio wrapper watching `/opt/homebrew/bin`**: not measured live (no live wrappers connected; quantified from `fsnotify` source and host directory size below).

---

## Findings (ranked)

The daemon itself is near-zero cost when no client is connected (`0` idle wakeups/s, `0.00193 CPU-s/hr`, flat `3.5 MiB` footprint). The real steady-state costs live in (a) the C wrapper and its stdio monitor process on `master`, which scale with every active wrapped MCP server, and (b) the daemon's macOS `fsnotify` directory watch once a stdio wrapper registers a binary in a shared bin directory.

### 1. 20 Hz idle polling loop in every stdio `monitor_run` process — **design** (wrapper, `master`)

- **Where:** `wrapper/src/transport_stdio.c:210-255` (`monitor_run`), introduced in commit `bc26507` (present on `master`, not yet shipped in installed `v0.10.0`).
- **Symptom:** Fixed-interval polling of a child process for exit.
- **Evidence:** Every stdio-backed `mcpbridge` wrapper forks a long-lived `monitor_run` process. The loop waits on `death_rd` (`POLLIN`), the pipe the wrapper holds open, with a **50 ms** timeout, then calls `waitpid(server, &st, WNOHANG)`. The poll does not wait on the child. The timeout is what makes a child exit visible between death-pipe events. While both the wrapper and the MCP server are idle, the timeout fires and the monitor wakes **20 times per second** (`72,000` idle wakeups/hour per wrapped stdio server). With 10 concurrent wrapped stdio servers across agent sessions, this produces **200 idle wakeups/second** while nothing is happening. Runtime wakeups were not measured: no wrapper process was running.
- **Trade-off:** Replacing the 50 ms poll with an event-driven child-exit path (portable `SIGCHLD` self-pipe written from a signal handler into the same `poll(..., -1)` as `death_rd`, or macOS `kqueue` `EVFILT_PROC` + `EVFILT_READ`) adds a signal/event delivery path and requires careful handling of `SIGCHLD` arriving before `poll` is entered, while eliminating idle wakeups and cutting exit-detection latency from up to 50 ms to immediate.
- **Classification:** **design** (polling → events, per `steady-state.md`).

### 2. macOS `fsnotify` directory watch opens `1 + N_dir_files` FDs and wakes on unrelated binaries — **design** (daemon)

- **Where:** `daemon/internal/watcher/watcher.go:216-223` (`w.fs.Add(dir)`), `watcher.go:296-332` (`handleEvent`), `launchd/com.marcelocantos.mcpbridge-daemon.plist:32` (`NumberOfFiles = 8192`).
- **Symptom:** Resource and event amplification proportional to unrelated files in shared bin directories.
- **Evidence:** `Watcher.Track` watches the parent directory of each registered `child_binary` so atomic renames and Homebrew symlink retargets are observed. On macOS, `github.com/fsnotify/fsnotify@v1.9.0/backend_kqueue.go:569` (`watchDirectoryFiles`) calls `os.ReadDir(dir)` and `addWatch` opens an `O_EVTONLY` descriptor for every entry that is not a socket or a named pipe (`backend_kqueue.go:347`, `system_darwin.go` `openMode`). `O_SYMLINK` is not set, so `open` follows a symlink and the descriptor is the target inode. A later directory `NOTE_WRITE` runs `dirChange` (`backend_kqueue.go:608`), which re-reads the directory and stats every entry. Intake on 2026-12-09 counted **2,129** entries in `/opt/homebrew/bin` (2,102 symlinks, 27 other, 0 sockets, 0 fifos), **66** in `/usr/local/bin`, and **90** in `~/.local/bin`. The pass snapshot was 2,128 / 66 / 89; the directory changed by the time of intake. While 0 wrappers are connected, `w.dirs` is empty and open FDs stay at `11`. Registering one stdio wrapper whose binary lives in `/opt/homebrew/bin` adds about **1 + 2,129** descriptors (directory plus every entry), about **2,141** on top of the idle set, which is why the LaunchAgent plist raises `NumberOfFiles` to `8192`. A `Write`, `Create`, or `Rename` for any of those entries reaches `handleEvent`, which then locks `w.mu`, allocates `seen`, and scans `w.byConn`. The live descriptor count with a wrapper attached was not measured.
- **Trade-off:** On macOS, watching only the parent directory vnode (`EVFILT_VNODE` `NOTE_WRITE|NOTE_RENAME|NOTE_EXTEND`) plus each registered target file (`1 + K` FDs for `K` registered binaries instead of `1 + N_dir_files`), or using FSEvents, introduces a macOS-specific watcher path and must preserve detection of both symlink retargets and in-place overwrites.
- **Classification:** **design** (new platform event delivery path).

### 3. 1 Hz unconditional wake-and-read loop in every wrapper's `run_loop` — **design** (wrapper)

- **Where:** `wrapper/src/main.c:631-698` (`run_loop`).
- **Symptom:** Fixed-interval polling of stdin for EOF + unconditional non-blocking `read(STDIN_FILENO, ...)` on every wakeup.
- **Evidence:** `run_loop` sets `timeout_ms = 1000` and polls three descriptors when they exist: stdin, the transport fd, and the daemon fd. It then calls `pump_read(STDIN_FILENO, &up_reader)` on every iteration, including when `poll` reported nothing. An idle wrapper connected to the daemon therefore wakes **1 time per second** (`3,600` idle wakeups/hour per wrapper), stdio and HTTP, and the read returns `EAGAIN`. The comment cites macOS `poll()` not reliably raising `POLLHUP` on the reader side of a named **FIFO**. Production MCP clients attach stdin via anonymous pipes. When the daemon client is absent, the timeout shrinks only if the reconnect remainder is under 1000 ms. It does not stretch to the 5 s cap, so the 1 Hz wake continues in standalone mode. Runtime wakeups were not measured: no wrapper process was running.
- **Trade-off:** Blocking indefinitely (`timeout_ms = -1` when `ctx->daemon != NULL`) via `kqueue` on macOS (or restricting the 1 s poll workaround to named FIFOs) changes the EOF-detection delivery path and must be verified against both pipe and FIFO e2e tests.
- **Classification:** **design** (polling → events).

### 4. High-water-mark heap retention in `mcp_reader` buffers (up to 4 MiB each, never shrunk) — **mechanical** (wrapper)

- **Where:** `wrapper/src/mcp.c:721-830` (`mcp_reader_init`, `reader_reserve`), `wrapper/src/mcp.c:920-925` (`mcp_reader_pop`), `wrapper/src/main.c:601` (`up_reader`), `wrapper/src/transport_stdio.c:38` (`s->reader`), `wrapper/src/daemon_client.c:23` (`dc->reader`).
- **Symptom:** Peak transient buffer allocation retained permanently while idle.
- **Evidence:** `mcp_reader` starts at 4 KiB (`MCP_READER_INITIAL_CAP`) and doubles up to `MCP_LINE_MAX_DEFAULT + 1` (4 MiB + 1 B) for `up_reader` and stdio `s->reader` (256 KiB for `dc->reader`). When `mcp_reader_pop` empties the buffer (`r->head == r->len`), it resets `head = len = 0` but never shrinks `r->buf`. One large tool request or response permanently pins up to 4 MiB in `up_reader` for the wrapper's entire lifetime (and 4 MiB in `s->reader` until a backend swap calls `reader_reset`). Across 10 long-lived wrappers, a single large payload per wrapper permanently pins 40–80 MiB of idle RSS.
- **Trade-off:** Shrinking `r->buf` back to a small floor (e.g. 4–64 KiB) when drained costs a `realloc` if a session alternates between multi-megabyte and small messages.
- **Classification:** **mechanical**.

### 5. Standalone-mode daemon reconnect loop caps at 5 s forever — **security** (wrapper)

- **Where:** `wrapper/src/main.c:199-211` (`BACKOFF_INITIAL_MS=1000`, `BACKOFF_MAX_MS=5000`), `wrapper/src/main.c:751-761`.
- **Symptom:** Constant-rate dialling when the daemon is absent.
- **Evidence:** Once `bump_backoff` has reached `BACKOFF_MAX_MS`, `try_connect_daemon` (`socket` + `fcntl` + `connect` + `close`) runs every 5 seconds for the life of the wrapper (**720 UDS dial cycles/hour per wrapper**). Each success sends `hello` and `register`. The poll timeout is a different timer: it starts at 1000 ms and shrinks only when the reconnect remainder is shorter, so a 5 s cap does not make `poll` sleep for 5 s. `STABILITY.md:213` and `docs/wire-protocol.md:275-277` document `1s → 2s → 4s → 5s` with no retry ceiling as a **stable** contract. Standalone wrappers were not measured: none were running.
- **Trade-off:** Raising the long-outage backoff cap, or watching the socket directory, reduces dials, at the cost of slower re-registration after a daemon starts and a change to that stable contract. It does not remove the 1 Hz `run_loop` wake.
- **Classification:** **security** (owner decision required). The pass called this design. Intake marks it security because the schedule is the published wire reconnect contract, and every attempt speaks `hello` / `register`.

### 6. Pre-handshake UDS connections in daemon have no read deadline or cap — **security** (daemon)

- **Where:** `daemon/internal/socket/server.go:353-415` (`startConn`, `serve`).
- **Symptom:** Per-connection state (`*conn`, `32 KiB` `bufio.Reader`, `4 KiB` `bufio.Writer`, goroutine, FD, `s.conns[id]` entry) with no timeout or eviction if a local peer connects and never completes `hello` / `register`.
- **Evidence:** `c.readEnvelope()` at lines `379` (`hello`) and `405` (`register`) sets no `SetReadDeadline` on `c.raw`, and `s.conns` has no entry bound. By contrast, the wrapper's `daemon_client.c:233,268` already enforces a 5 s deadline on `hello_ok` and `register_ok`. (Once registered, idle wrappers intentionally stay open indefinitely, so any deadline must be cleared before entering the operational read loop at line `463`.)
- **Trade-off:** A local client that takes longer than the handshake deadline to send `hello` + `register` is disconnected and must reconnect.
- **Classification:** **security** (owner review). The pass called this mechanical. Intake marks it security because `hello` and `register` are the daemon wire protocol, and a deadline disconnects a slow peer. That is protocol behaviour. The resource cost (an unbounded unregistered `conn`) is why it showed up on this lens.

### 7. Daemon retains full parsed `config.Config` structs (including `URL` query strings) for process lifetime — **security** (daemon)

- **Where:** `daemon/cmd/mcpbridge-daemon/main.go:150-166`.
- **Category:** **security** (touches how potential upstream HTTP URL credentials/tokens — cf. open target `T59` — are retained in long-lived daemon heap memory).
- **Evidence:** `cfgLoad := config.Load(configDirs...)` parses every `*.json` file in `~/.config/mcpbridge/` and system share dirs into `map[string]*config.Config` and retains the entire map in the `lookup` closure for the daemon's lifetime. However, `lookup` (`main.go:158-166`) checks only key existence (`_, ok := cfgLoad.Configs[name]`) and never reads `URL`, `Command`, `Args`, or `Path` after startup.
- **Desired state (no fix proposed beyond desired state):** After startup config loading and validation, `mcpbridge-daemon` retains only the minimal set of known config names needed to answer `register_ok` (`config_found`) and does not hold unused `URL`, `Command`, or `Args` values in long-lived memory.
- **Classification:** **security** (owner/security review).

### 8. Per-session unbounded state in `dispatch` and stalled `stdio_send` — **mechanical** (already tracked: `T35`, `T60`)

- **Where:** `wrapper/src/dispatch.c:91-103` (`enqueue`), `wrapper/src/dispatch.c:416-417` (`DISPATCH_SEND_UPSTREAM_ERROR`), `wrapper/src/transport_stdio.c:663-690` (`stdio_send`).
- **Symptom:** Per-session lists/buffers with no eviction or bound.
- **Evidence:**
  - On `DISPATCH_SEND_UPSTREAM_ERROR` (HTTP 5xx, truncated body, malformed framing, refused connection), `dispatch.c:417` executes `d->in_flight--` without calling `inflight_remove(d, &m->id)`, leaking a `struct inflight_req` node (and heap string `id`) on `d->inflight_head` on every upstream error until a swap (`dispatch_settle_in_flight`), which also emits duplicate `-32003` errors for those leaked IDs.
  - `enqueue()` (`dispatch.c:91-103`) grows without bound while the wrapper is not `RUNNING`.
  - `stdio_send()` (`transport_stdio.c:667`) drains child stdout into `s->reader` without bound if the child stops reading stdin while writing stdout.
- **Status:** Already tracked in `bullseye.yaml` by **`T35`** (in-flight leak + `DISPATCH_QUEUE_MAX` bound) and **`T60`** (bounded stdout drain during stalled `stdio_send`). Listed here for completeness; **do not file duplicate targets**.

---

## Filed targets

Filed 2026-12-09 by intake. No product code changed.

- 🎯T61 mechanical ratchet. Depends on nothing. Locks the zero-client daemon quantities that did not move (0 idle wakeups/s, 11 numeric fds with nothing watched, footprint at or under 3,703,808 bytes). CPU-s/h is reported and is not a fail threshold: ten runs, including load, were not taken. Wrapper CPU, wakeups, footprint, and fds have no baseline. The four-hour slope has no sample. Both gaps are written into the acceptance.
- 🎯T65 design, owner decision, depends on 🎯T61. Idle `monitor_run` wakes only for the death pipe or a child exit (from 20/s). Wrapper wakeups were not measured.
- 🎯T63 design, owner decision, depends on 🎯T61. macOS watcher fds follow registered binaries, not directory entries.
- 🎯T68 design, owner decision, depends on 🎯T61. An idle connected wrapper does not wake on the 1 s timer. Wrapper wakeups were not measured.
- 🎯T64 mechanical, depends on 🎯T61. An empty `mcp_reader` keeps at most 64 KiB. Wrapper RSS was not measured.
- 🎯T66 security, owner review. A connection that never finishes `hello` and `register` is closed. A registered wrapper keeps its connection. Reclassified from mechanical because this is the daemon wire protocol. Does not depend on 🎯T61.
- 🎯T67 security, owner decision, depends on 🎯T61. Standalone reconnect dials fewer than 720 times an hour, and the docs match the code. Reclassified from design because the 5 s cap is the stable wire schedule. Standalone wrappers were not measured.
- 🎯T62 security, owner review. After load, the daemon keeps config names only. Desired state only. Does not depend on 🎯T61.

🎯T35 and 🎯T60 were confirmed in source and were not refiled. The session-credential observation under Not findings stays an observation: the values are freed on stale, stop, and exit, and are not scrubbed before `free`.

## Intake corrections (2026-12-09)

Verified against the product sources at `1afc686` (this file's parent commit; `5f62c3b` adds the record only).

- The 20 Hz loop waits on `death_rd`, then `waitpid(WNOHANG)`. The 50 ms timeout is how a child exit is noticed. Confirmed at `wrapper/src/transport_stdio.c:214-236`.
- The 1 Hz loop waits on stdin, the transport fd, and the daemon fd, with a 1000 ms timeout, then reads stdin whether or not `poll` reported it. Confirmed at `wrapper/src/main.c:636-698`. When the daemon is absent the timeout only shrinks. The record's sentence that `run_loop` caps `poll` at `next_reconnect_at` was wrong for a remainder of 1000 ms or more, including the steady 5 s cap.
- `fsnotify@v1.9.0` opens one `O_EVTONLY` fd per directory entry, skipping sockets and fifos. `/opt/homebrew/bin` had 2,129 entries at intake (2,102 symlinks, 0 sockets, 0 fifos), so the open follows the symlink. The pass said 2,128 entries and ~2,140 fds. Intake's formula is 11 idle numeric fds plus 1 + 2,129. `~/.local/bin` was 90, not 89. `/usr/local/bin` stayed 66. The attached-wrapper fd count was not measured.
- The daemon diff from `9d38988` to `1afc686` also adds `watcher_test.go` (158 lines). It is not in the installed binary. The eight-commit product gap is right.
- `mcp_reader` growth and the empty-buffer non-shrink are as written. `dc->reader` is initialised at `daemon_client.c:170` with a 256 KiB cap; line 23 is the struct field.
- `lookup` uses only map-key membership, and the closure retains the whole `config.Config`, including `URL`. Confirmed. Live config files were not opened.
- Pre-handshake `readEnvelope` sets no deadline and `s.conns` has no cap. Confirmed. Classified security on intake.
- 🎯T35's upstream-error path decrements `in_flight` without `inflight_remove`. 🎯T60's `stdio_send` drains stdout into `s->reader` while the child pipe is full. Both confirmed. Not refiled.

---

## Not findings

- **Installed `mcpbridge-daemon` zero-client idle posture:** `0` idle wakeups/s, `0.00193 CPU-s/hr`, `0 B/hr` disk I/O, flat `3,585 KB` footprint, `0` children, `11` FDs. `daemon/` has zero application tickers, keepalive loops, or periodic `exec` calls. The ~60.88 s sub-millisecond Loadmon blips (~30 µs each) are Go 1.24 runtime housekeeping, not daemon code.
- **Watcher bookkeeping eviction (`daemon/internal/watcher/watcher.go:247-280`):** `byConn`, `sigs`, `dirs`, and `pending` all have matching cleanup in `removeConnLocked` on `OnDeregister`, and `fs.Remove(e.dir)` runs when the last registration in a directory leaves.
- **HTTP transport idle behavior (`wrapper/src/transport_http.c`):** Zero upstream I/O while idle, zero keepalive pings (`T6` is `set_aside`), and `Connection: close` closes each TCP socket immediately after each POST response.
- **Security note (bounded wrapper session state):** `http_self.session_id` (`wrapper/src/transport_http.c:877,1238-1245`) and `dispatch.cached_init_req` / `cached_initialized_notif` (`wrapper/src/dispatch.c:49-52`) are bounded to one entry per wrapper session, replaced/freed on stale/stop/exit, and required by mcpbridge's session-continuity contract. Marked **security** as an observation only: desired state is that session credentials held in wrapper memory are not retained past session end or stale reset (currently freed on stale/stop/exit; not scrubbed prior to `free`).

## Seen, not examined

Outside the `steady-state` lens (noted for separate passes):

- `daemon/internal/socket/server.go:258-297, 510-524`: `c.send()` writes to wrapper UDS connections with no write deadline; a stopped/stalled wrapper whose socket buffer fills can block `BroadcastReload` on the signal-handling goroutine (`main.go:195-208`, which also handles `SIGINT`/`SIGTERM`) and delay `ReloadName`.
- `daemon/internal/socket/server.go:361,495-508`: `bufio.NewReaderSize(raw, 32*1024)` returns `ErrBufferFull` at 32 KiB despite `MaxLineBytes = 256 * 1024` (already tracked by `T43`).
