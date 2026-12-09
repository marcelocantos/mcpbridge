# Steady-state lens pass — mcpbridge

- **Date:** 2026-12-09
- **Lens:** `steady-state` (version 1)
- **Product class:** Daemon (`mcpbridge-daemon`, Go LaunchAgent `com.marcelocantos.mcpbridge-daemon`) + long-lived per-session proxy wrapper (`mcpbridge`, C; forks a per-server stdio `monitor_run` child process on `master`)
- **Repository HEAD:** `1afc68676a75310b6b241969d13059d23fd31cb5` (branch `filler/lens-steady-state-2026-12-09`, branched from `master`)
- **Mode:** Record-only, read-only pass (no builds, no test runs, no second daemon instance, no client connections, no credential/config/keychain reads)

## Installed binary lineage

**The installed daemon does not match `master` HEAD.**

- **Installed binary:** `/Users/marcelo/.local/libexec/pinned/mcpbridge/bin/mcpbridge-daemon` (PID `8235`, started `2026-12-09 05:57:48 +11:00`, `svc status mcpbridge-daemon` → `running`)
- **Build info (`go version -m`):** `go1.24.13`, `main.Version=0.10.0`, `vcs.revision=9d38988056145fec632b0c4ef3c69f49e716c371`, `vcs.time=2026-09-17T07:30:41Z`, `vcs.modified=false`
- **Gap vs `master` (`1afc686`):** 8 commits behind `master`.
  - In `daemon/`: only `daemon/internal/socket/path.go` (6 lines) and `daemon/internal/watcher/watcher.go` (46 lines: `ErrEventOverflow` rescan, `T54`) changed between `9d38988` and `1afc686`. Neither adds timers, tickers, or idle background work, so the installed daemon's zero-client steady-state profile is representative of `master`.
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
- **Evidence:** Every stdio-backed `mcpbridge` wrapper forks a long-lived `monitor_run` process whose steady-state loop calls `poll(&pfd, 1, 50)` followed by `waitpid(server, &st, WNOHANG)`. While both the wrapper and MCP server are completely idle, every stdio wrapper's monitor wakes up **20 times per second** (`72,000` idle wakeups/hour per wrapped stdio server). With 10 concurrent wrapped stdio servers across agent sessions, this produces **200 idle wakeups/second** continuously while nothing is happening. (Runtime wakeups not measured in read-only mode.)
- **Trade-off:** Replacing the 50 ms poll with an event-driven child-exit path (portable `SIGCHLD` self-pipe written from a signal handler into the same `poll(..., -1)` as `death_rd`, or macOS `kqueue` `EVFILT_PROC` + `EVFILT_READ`) adds a signal/event delivery path and requires careful handling of `SIGCHLD` arriving before `poll` is entered, while eliminating idle wakeups and cutting exit-detection latency from up to 50 ms to immediate.
- **Classification:** **design** (polling → events, per `steady-state.md`).

### 2. macOS `fsnotify` directory watch opens `1 + N_dir_files` FDs and wakes on unrelated binaries — **design** (daemon)

- **Where:** `daemon/internal/watcher/watcher.go:216-223` (`w.fs.Add(dir)`), `watcher.go:296-332` (`handleEvent`), `launchd/com.marcelocantos.mcpbridge-daemon.plist:32` (`NumberOfFiles = 8192`).
- **Symptom:** Resource and event amplification proportional to unrelated files in shared bin directories.
- **Evidence:** `Watcher.Track` watches the parent directory of each registered `child_binary` so atomic renames and Homebrew symlink retargets are observed. On macOS, `github.com/fsnotify/fsnotify@v1.9.0/backend_kqueue.go:569` (`watchDirectoryFiles`) implements directory watching by calling `os.ReadDir(dir)` and opening an `O_EVTONLY` file descriptor for **every entry** in that directory; any later directory change triggers `dirChange`, which re-reads the entire directory and stats every entry. On this host, `/opt/homebrew/bin` contains **2,128** entries (`/usr/local/bin`: 66; `~/.local/bin`: 89). While 0 wrappers are connected (current baseline), `w.dirs` is empty and open FDs stay at `11`. Registering a single stdio wrapper pointing into `/opt/homebrew/bin` expands daemon FDs from `11` to **~2,140** (explaining why the LaunchAgent plist raises `NumberOfFiles` to `8192`), and every unrelated `brew install`/`brew upgrade` wakes `handleEvent`, locks `w.mu`, allocates `seen := make(map[string]bool)`, and scans `w.byConn`.
- **Trade-off:** On macOS, watching only the parent directory vnode (`EVFILT_VNODE` `NOTE_WRITE|NOTE_RENAME|NOTE_EXTEND`) plus each registered target file (`1 + K` FDs for `K` registered binaries instead of `1 + N_dir_files`), or using FSEvents, introduces a macOS-specific watcher path and must preserve detection of both symlink retargets and in-place overwrites.
- **Classification:** **design** (new platform event delivery path).

### 3. 1 Hz unconditional wake-and-read loop in every wrapper's `run_loop` — **design** (wrapper)

- **Where:** `wrapper/src/main.c:631-698` (`run_loop`).
- **Symptom:** Fixed-interval polling of stdin for EOF + unconditional non-blocking `read(STDIN_FILENO, ...)` on every wakeup.
- **Evidence:** `run_loop` hardcodes `int timeout_ms = 1000` in `poll(pfds, nfds, timeout_ms)` and unconditionally calls `pump_read(STDIN_FILENO, &up_reader)` on every iteration. Every running `mcpbridge` wrapper (both stdio and HTTP backends) therefore wakes **1 time per second** (`3,600` idle wakeups/hour per wrapper) forever while idle, issuing `read(0, ...)` → `EAGAIN` every second. The comment cites macOS `poll()` not reliably raising `POLLHUP` on the reader side of a named **FIFO**; production MCP clients attach stdin via anonymous pipes, not FIFOs, and macOS `kqueue` `EVFILT_READ` delivers `EV_EOF` on both pipes and FIFOs without a polling timeout. (Runtime wakeups not measured in read-only mode.)
- **Trade-off:** Blocking indefinitely (`timeout_ms = -1` when `ctx->daemon != NULL`) via `kqueue` on macOS (or restricting the 1 s poll workaround to named FIFOs) changes the EOF-detection delivery path and must be verified against both pipe and FIFO e2e tests.
- **Classification:** **design** (polling → events).

### 4. High-water-mark heap retention in `mcp_reader` buffers (up to 4 MiB each, never shrunk) — **mechanical** (wrapper)

- **Where:** `wrapper/src/mcp.c:721-830` (`mcp_reader_init`, `reader_reserve`), `wrapper/src/mcp.c:920-925` (`mcp_reader_pop`), `wrapper/src/main.c:601` (`up_reader`), `wrapper/src/transport_stdio.c:38` (`s->reader`), `wrapper/src/daemon_client.c:23` (`dc->reader`).
- **Symptom:** Peak transient buffer allocation retained permanently while idle.
- **Evidence:** `mcp_reader` starts at 4 KiB (`MCP_READER_INITIAL_CAP`) and doubles up to `MCP_LINE_MAX_DEFAULT + 1` (4 MiB + 1 B) for `up_reader` and stdio `s->reader` (256 KiB for `dc->reader`). When `mcp_reader_pop` empties the buffer (`r->head == r->len`), it resets `head = len = 0` but never shrinks `r->buf`. One large tool request or response permanently pins up to 4 MiB in `up_reader` for the wrapper's entire lifetime (and 4 MiB in `s->reader` until a backend swap calls `reader_reset`). Across 10 long-lived wrappers, a single large payload per wrapper permanently pins 40–80 MiB of idle RSS.
- **Trade-off:** Shrinking `r->buf` back to a small floor (e.g. 4–64 KiB) when drained costs a `realloc` if a session alternates between multi-megabyte and small messages.
- **Classification:** **mechanical**.

### 5. Standalone-mode daemon reconnect loop caps at 5 s forever — **design** (wrapper)

- **Where:** `wrapper/src/main.c:199-212` (`BACKOFF_INITIAL_MS=1000`, `BACKOFF_MAX_MS=5000`), `wrapper/src/main.c:751-761`.
- **Symptom:** Constant-rate polling when the daemon is absent.
- **Evidence:** When `ctx->daemon == NULL`, `run_loop` caps `poll` timeout at `next_reconnect_at` and runs `try_connect_daemon` (`socket` + `fcntl` + `connect` + `close`) every 5 seconds indefinitely (**720 UDS dial cycles/hour per wrapper** forever in standalone mode; and if `connect` succeeds while the handshake fails, logs a `WARN` every 5 s). Note that `STABILITY.md:213` and `docs/wire-protocol.md:275-277` currently document `1s → 2s → 4s → 5s` as a **stable** contract.
- **Trade-off:** Raising the long-outage backoff cap (e.g. to 60 s after sustained absence) or watching the socket directory reduces standalone-mode wakeups and syscalls, at the cost of slower re-registration after a daemon starts and a documented-contract change.
- **Classification:** **design** (owner decision required; touches documented contract in `STABILITY.md` and `docs/wire-protocol.md`).

### 6. Pre-handshake UDS connections in daemon have no read deadline or cap — **mechanical** (daemon)

- **Where:** `daemon/internal/socket/server.go:353-415` (`startConn`, `serve`).
- **Symptom:** Per-connection state (`*conn`, `32 KiB` `bufio.Reader`, `4 KiB` `bufio.Writer`, goroutine, FD, `s.conns[id]` entry) with no timeout or eviction if a local peer connects and never completes `hello` / `register`.
- **Evidence:** `c.readEnvelope()` at lines `379` (`hello`) and `405` (`register`) sets no `SetReadDeadline` on `c.raw`, and `s.conns` has no entry bound. By contrast, the wrapper's `daemon_client.c:233,268` already enforces a 5 s deadline on `hello_ok` and `register_ok`. (Once registered, idle wrappers intentionally stay open indefinitely, so any deadline must be cleared before entering the operational read loop at line `463`.)
- **Trade-off:** A local client that takes longer than the handshake deadline to send `hello` + `register` is disconnected and must reconnect.
- **Classification:** **mechanical**.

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

## Proposed targets (ratchet first)

No targets were filed during this record-only pass. For intake review:

1. **[mechanical] Steady-state soak ratchet (`mcpbridge-daemon` + `mcpbridge` wrapper)** *(first target; all below depend on it)*
   - **Desired state:** The repository has a standing steady-state soak check (wired into a slow gate target / detached `cv` job, not `make test`) that launches the release `mcpbridge-daemon` and `mcpbridge` (both stdio and HTTP modes) against a temporary socket and config directory, holds an idle session for a fixed window (at least 10 min for CPU/wakeups/FDs/footprint, plus a separate manual 4 h leak-slope target), and fails if CPU seconds/hr, idle wakeups/s, open FDs, or end-of-run footprint exceed the locked baseline plus measured spread.
   - **Evidence:** Read-only mode could not build or run a side-by-side daemon or wrapper soak; establishing this ratchet locks the current daemon zero-client baseline (`0` idle wakeups/s, `<= 0.01 CPU-s/hr`, `<= 4 MiB` footprint, `11` FDs) and captures the first measured baseline for `mcpbridge` wrappers before optimizing Findings 1–6.

2. **[design] Zero idle wakeups in stdio `monitor_run`** *(depends on Target 1; owner decision required)*
   - **Desired state:** An idle stdio-backed `mcpbridge` wrapper's `monitor_run` child produces `0` idle wakeups/s (from `20/s` on `master`), while still terminating and reaping the wrapped server promptly on wrapper `SIGKILL` and reporting normal server exit status.
   - **Evidence:** `wrapper/src/transport_stdio.c:214-236` polls `death_rd` with a 50 ms timeout and calls `waitpid(..., WNOHANG)` 20 times/s forever while idle.

3. **[design] O(registered binaries) file descriptors in daemon watcher on macOS** *(depends on Target 1; owner decision required)*
   - **Desired state:** Watching `K` registered binaries in shared directories (such as `/opt/homebrew/bin`) holds `O(K + watched dirs)` open FDs in `mcpbridge-daemon` rather than `O(total entries in watched dirs)`, and unrelated file changes in those directories do not wake `handleEvent` or rescan the directory.
   - **Evidence:** `daemon/internal/watcher/watcher.go:219` calls `fsnotify.Watcher.Add(dir)`, which opens an `O_EVTONLY` FD per directory entry on macOS (`fsnotify@v1.9.0/backend_kqueue.go:569`); `/opt/homebrew/bin` has 2,128 entries on this host.

4. **[design] Zero idle wakeups in `mcpbridge` wrapper `run_loop`** *(depends on Target 1; owner decision required)*
   - **Desired state:** An idle `mcpbridge` wrapper connected to the daemon produces `0` idle wakeups/s (from `1/s`), while still detecting upstream stdin EOF promptly on both anonymous pipes and named FIFOs.
   - **Evidence:** `wrapper/src/main.c:636,677,690` wakes `poll` every 1000 ms to probe stdin non-blocking for FIFO EOF.

5. **[mechanical] Reclaim `mcp_reader` buffer capacity after large messages drain** *(depends on Target 1)*
   - **Desired state:** After a multi-megabyte line is popped and `mcp_reader` becomes empty (`head == len`), its backing buffer shrinks back to a bounded floor (e.g. `<= 64 KiB`) instead of pinning up to `4 MiB` per reader for the wrapper's lifetime.
   - **Evidence:** `wrapper/src/mcp.c:786-830, 920-925` grows `r->buf` up to `4 MiB + 1` and resets indices on empty without shrinking.

6. **[mechanical] Bound pre-handshake UDS connections in `mcpbridge-daemon`** *(depends on Target 1)*
   - **Desired state:** A local UDS client that connects to `mcpbridge-daemon` and fails to complete `hello` and `register` within a bounded handshake deadline (matching the wrapper's 5 s handshake timeout) is closed and removed from `s.conns`, while registered idle wrappers remain connected without timeout.
   - **Evidence:** `daemon/internal/socket/server.go:353-415` has no `SetReadDeadline` on pre-registration reads and no cap on `s.conns`.

7. **[design] Adaptive standalone-mode daemon reconnect backoff** *(depends on Target 1; owner decision required)*
   - **Desired state:** A `mcpbridge` wrapper running without `mcpbridge-daemon` backs off beyond 5 s during prolonged daemon absence (or reacts to socket creation) so standalone wrappers do not perform 720 UDS dial cycles/hour indefinitely. Requires updating the `BACKOFF_MAX_MS=5000` contract in `STABILITY.md` and `docs/wire-protocol.md`.
   - **Evidence:** `wrapper/src/main.c:199-212, 751-761` caps reconnect backoff at `5000 ms` forever.

8. **[security] Minimize long-lived config state held by `mcpbridge-daemon`** *(security; owner review)*
   - **Desired state:** After startup config loading and validation, `mcpbridge-daemon` retains only the set of known config names needed by `lookup` and does not hold unused `URL`, `Command`, or `Args` fields in long-lived heap memory.
   - **Evidence:** `daemon/cmd/mcpbridge-daemon/main.go:150-166` retains `cfgLoad.Configs` (`map[string]*config.Config`) in the `lookup` closure while only checking map key membership.

*(No targets proposed for Finding 8: already covered by `T35` and `T60`.)*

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
