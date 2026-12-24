# mcpbridge config schema

Version: **2**

Per-server JSON config files describe one wrapped MCP server: how
to reach it. Two consumers read the same file:

- **The wrapper** (`mcpbridge connect <path>`) reads exactly the
  file it's pointed at and uses the connection fields to bring up
  the backend.
- **The daemon** (`mcpbridge-daemon`) scans well-known directories,
  reads every `*.json` file it finds, and uses the `name` field to
  route reload broadcasts to the right wrapper when the binary
  changes on disk.

The wrapper takes a path on the command line, so it has no
discovery convention. The daemon's discovery dirs (in order) are:

1. `$MCPBRIDGE_CONFIG_DIR` when set. It replaces the list below.
2. `$HOME/.config/mcpbridge/`
3. `/opt/homebrew/share/mcpbridge/`
4. `/usr/local/share/mcpbridge/`

`HOMEBREW_PREFIX` is not read. A failed home lookup uses `/tmp`
as the home directory for the user path. Missing directories are
skipped.

Filename is irrelevant to identity — the daemon reads `name` from
inside the file. Conventionally, file name matches `name` for
grep-ability.

## Envelope

```json
{
  "schema": 2,
  "name": "mnemo",
  "command": "/opt/homebrew/bin/mnemo",
  "args": []
}
```

| Field | Type | Required | Default | Description |
|---|---|---|---|---|
| `schema` | int | yes | — | Schema version. Must be the integer `2` (not `2.0` or `"2"`). Schema v1 is no longer accepted. |
| `name` | string | yes | — | Identifier the wrapper sends to the daemon on registration; the daemon routes reload broadcasts by this name. Must be unique across all loaded configs. |
| `command` | string | one of `command`/`url` | — | **Stdio backend.** Absolute path to the wrapped server's binary. Tilde-expanded (`~/...`, `~user/...`) at parse time. |
| `args` | array of string | no | `[]` | **Stdio backend.** Arguments passed verbatim to `execvp`; no shell expansion. |
| `url` | string | one of `command`/`url` | — | **HTTP backend.** Plain `http://` URL to a localhost MCP Streamable HTTP endpoint. Host must be `localhost`, `127.0.0.1`, or the bracketed IPv6 loopback `[::1]` (`http://[::1]:9000/mcp`). `https://` and remote hosts are out of scope for v1. See "The `url` grammar" below. |
| `tool_call_timeout_ms` | int | no | `300000` | Bounds how long any single tool call may wait for the upstream, including connect-retry backoff. A non-negative integer; `0` disables the per-call deadline. Only the wrapper uses the value. The daemon checks it the same way, so a config the daemon lists is one the wrapper will start on. |
| `headers` | object | no | — | **HTTP backend only** (a `command` backend with this key, even `{}`, is rejected). Extra request headers, name to literal value. For non-secret values only: the config file carries the value in the clear. |
| `headers_from_file` | object | no | — | **HTTP backend only** (rejected on a `command` backend, even as `{}`). Extra request headers, name to the **absolute** path of a file (`~` and `~user` are expanded; a path that is still relative afterwards is rejected) whose contents are the value. Needs mcpbridge v0.11.0 or later. See below. |

Exactly one of `command` or `url` must be set. The wrapper picks
the backend based on which field is populated. A field set to `null`
counts as absent, and so does `command` or `url` set to `""`.

Every field that is present (and not `null`) must have the type in the
table, whether or not the chosen backend uses it: `"args": 5` is
refused on a `url` backend too. Keys are case-sensitive. A key that
differs from a field name only in letter case (`"URL"`, `"Name"`) is
refused, because it would otherwise be an unknown key and silently
ignored. Any other unknown key is ignored.

### The strict JSON subset

A config file is read by two JSON parsers: cJSON in the wrapper and
Go's `encoding/json` in the daemon. They do not read every input the
same way, so both validators first run the same byte-level check and
refuse any file outside a subset on which the two parsers cannot
disagree. The check is written out twice, function for function
(`wrapper/src/strict_json.c`, `daemon/internal/config/strict.go`):

- The file is one JSON object. Only space, tab, LF and CR may appear
  before it, after it, or between tokens: no byte-order mark, no NUL,
  no vertical tab or form feed, nothing after the closing brace.
- Objects and arrays nest at most 64 deep.
- A string holds no raw byte below 0x20 and only valid UTF-8. Its
  escapes are `\"`, `\\`, `\/`, `\b`, `\f`, `\n`, `\r`, `\t` and
  `\uXXXX`, never `\u0000`, and a surrogate escape only as a
  high-then-low pair.
- A number is a plain integer: an optional `-`, no leading zero, at
  most 9 digits, no fraction and no exponent. This holds for the whole
  file, unknown keys included, so `"weight": 1.5` anywhere is refused.
- No key is repeated within one object (compared after escapes are
  decoded).

The file itself must be a regular file of at most 1048576 bytes. A
FIFO, directory or device at a config path is opened without blocking
and then refused, so it fails at once instead of hanging the reader.

### The `url` grammar

```
url  = "http://" host [ ":" port ] [ path ]
host = "localhost" | "127.0.0.1" | "[::1]"
port = 1 to 5 digits, value 1 to 65535 (default 80)
path = "/" then anything, a query included (default "/")
```

- The scheme is lower case. The host is matched exactly: no userinfo,
  no other spelling of a loopback address, and brackets only around
  `::1` (`[127.0.0.1]`, `[localhost]` and a bare `::1` are refused).
- The path is everything from the first `/` and is sent as the request
  target, so a query is kept: `http://localhost:19419/mcp?user=me`.
  A query needs a path before it (`http://localhost?x=1` is refused).
  The path may be at most 255 bytes.
- No byte may be a space, a control byte or DEL (the URL is copied into
  the HTTP request line).
- The wrapper's HTTP transport parses the URL with the same function
  the wrapper's validator uses (`wrapper/src/url.c`), so a URL that
  passes validation is one the transport can connect to.
- A refused URL is never repeated in an error message, and a query is
  shown as `?<redacted>` wherever the wrapper logs the URL or names the
  backend in an error to the agent. Do not put a credential in the
  URL all the same; use `headers_from_file`.

### Two validators, one verdict

Two independent implementations validate this schema: the wrapper's
`wrapper/src/config.c` and the daemon's `daemon/internal/config`.
Prose alone did not keep them in step. `testdata/config-validation/cases.json`
is the executable counterpart to this page: it names each fixture
config and whether it is valid, and both validators load every fixture
from disk and are tested against it (`wrapper/tests/config_test.c`,
`daemon/internal/config/corpus_test.go`). Change a validation rule
here and the corpus must change with it, or `make test` goes red.

> **Note on backwards compatibility**: the `source`, `upgrade`, and
> `check_interval` fields from older configs are silently ignored —
> they were removed in v0.8.0 when the daemon's upgrade-polling
> backends were retired. Existing config files with these fields
> continue to load without error.

## Request headers and credentials

An HTTP backend that gates verbs on a header (for example spyder's
`X-Spyder-Local-Auth`) needs the wrapper to send it. Put the **path**
of the credential file in `headers_from_file`; the credential itself
never enters the config. Requires mcpbridge v0.11.0 or later. Older
builds ignore the key, so the header is silently not sent; check
`mcpbridge --version`.

```json
{
  "schema": 2,
  "name": "spyder",
  "url": "http://127.0.0.1:3030/mcp",
  "headers_from_file": { "X-Spyder-Local-Auth": "~/.spyder/local-auth" }
}
```

### The credential file

- It is read **before every request**, so a rotated credential is
  picked up without restarting anything. Leading and trailing
  whitespace (including the final newline) is trimmed.
- It must be a **regular file** (a FIFO, directory, tty or device is
  refused without being waited on), **owned by the user running the
  wrapper**, with **no group or other permission bits** (mode `0600`;
  anything with `& 077` set is refused and the error names the mode),
  at most 4096 bytes, non-empty after trimming, and printable ASCII
  only. Symlinks are followed and the target is judged.
- A file that fails any of these fails **that request** with a
  JSON-RPC error (`-32003`, "mcpbridge: upstream request failed:
  request header <name>: file <path> <reason>") and a line on the
  wrapper's stderr. The request is not sent. The next request reads
  the file again.
- The path must be absolute after `~` expansion. A relative path would
  be read from whatever directory the agent session runs in, so a file
  planted there would supply the credential; it is rejected when the
  config is loaded.
- The value is never logged, echoed in an error, or stored in the
  config, and the wrapper overwrites its own copies of it before
  freeing them (it cannot reach copies made by the C library or the
  kernel). Only the header name and file path appear in messages.

### What the header protects, and what it does not

- **The credential goes to whoever holds the port.** It is read before
  the connection is made, and a connection that fails is retried until
  the call timeout. If the real server is down, another local process
  that binds the port receives the header on the next retry. The
  wrapper does not authenticate the server it is talking to.
- **`localhost` is checked by name only.** The wrapper accepts the
  string `localhost` and then lets the system resolver choose the
  address, so a changed hosts file or resolver configuration decides
  where the credential goes. Use `127.0.0.1` in `url` for any
  backend that has `headers_from_file`.
- **An agent that talks to the backend through the bridge acts as the
  credential's owner.** The wrapper adds the header to every request it
  sends, whatever the agent asked for. Anything the credential
  authorises, every agent session using this config can do. Do not
  point `headers_from_file` at a credential broader than the agents
  using the config should hold.
- The file's mode and owner checks stop another local user from
  planting or reading the credential. They do not stop other processes
  running as you.

### Header names

A header name must be an RFC 7230 token and may appear once across both
objects (case-insensitive, and also within one object: a repeated key
is rejected). Literal values in `headers` must be printable ASCII.
The headers mcpbridge writes itself or that change how the upstream
frames the request cannot be set: `Host`, `Content-Length`,
`Content-Type`, `Accept`, `Connection`, `Transfer-Encoding`,
`MCP-Session-Id`, `MCP-Protocol-Version`, `Expect`, `Upgrade`, `TE`,
`Trailer` and `Content-Encoding`. The daemon validates both objects
the same way but never reads the files.

### Upstream refusals

A `401` or `403` from the upstream is reported to the agent as a
`-32003` error carrying the status ("upstream answered HTTP 401
Unauthorized (the request was refused; ...)"). It is never treated
as a lost session, so it does not trigger a re-initialise. Other `4xx`
answers with a live session still do, as before.

The words after the status code are the wrapper's own, chosen from the
code. Nothing the upstream writes in a failed response (its reason
phrase, headers or body) is copied into the error or the log: an
upstream that answers `401 bad token <the header it was sent>` would
otherwise hand the credential to the agent.

A request the wrapper answers with an error is answered once. A
refused call is not answered again when the backend is next reloaded.
A response stream that breaks after the answer arrived delivers that
answer and no error; one that breaks before it yields the error alone,
and nothing else the stream carried.

A request the upstream rejects as a lost session is replayed once,
after one re-initialise, and only when its method is read-only. If the
upstream rejects it again, the agent gets a `-32002` error and the
wrapper does not re-initialise again for that request. The session is
then gone, so the next request from the agent re-initialises first and
is sent once on the new session. Each request from the agent causes at
most one re-initialise.

After a re-initialise of this kind the agent is sent the three
`list_changed` notifications only when the new session accepts a method
the old one refused. An upstream that refuses a request on every
session causes no notification, however often the agent asks.

A connection the upstream resets while its response is being read
fails that request with a `-32003` error; the wrapper stays up.

## Example configs

### mnemo via brew, stdio backend

```json
{
  "schema": 2,
  "name": "mnemo",
  "command": "/opt/homebrew/bin/mnemo"
}
```

### vellum, HTTP backend

```json
{
  "schema": 2,
  "name": "vellum",
  "url": "http://localhost:9000/mcp"
}
```

### tilde expansion for command

```json
{
  "schema": 2,
  "name": "my-dev-server",
  "command": "~/code/my-mcp-server/bin/my-mcp-server",
  "args": ["--config", "~/code/my-mcp-server/dev.toml"]
}
```

`command` is tilde-expanded at parse time; `args` are not (no
shell expansion — they're passed verbatim to `execvp`).

## Migration from schema v1

Schema v1 (the v0.3.0 form) had no connection metadata in the
config file — connection details came from argv (`-- COMMAND` or
`--url URL`). Pre-1.0, no auto-migration is provided. Edit each
file once:

1. Set `"schema": 2`.
2. Add `"command": "/path/to/binary"` (and optional `"args": [...]`)
   for stdio servers, or `"url": "http://localhost:PORT/path"` for
   HTTP servers.
3. Update your MCP client config to use `mcpbridge connect <path>`
   instead of `mcpbridge -- COMMAND` / `mcpbridge --url URL --config NAME`.

The `name` field is unchanged.
