# mcpbridge

## Build and signing

- `make` builds the C wrapper (`wrapper/mcpbridge`) and the Go daemon
  (`daemon/mcpbridge-daemon`); `make test` is the gate for build changes.
- On macOS every locally built binary is signed with Canticode's Developer ID
  by `scripts/sign.sh`, under a fixed identifier: `com.marcelocantos.mcpbridge`
  and `com.marcelocantos.mcpbridge-daemon` (`com.marcelocantos.<binary name>`,
  same for dev and release builds). A fixed identifier plus team keeps the
  designated requirement stable across rebuilds, so macOS privacy grants
  survive. Do not invent other identifiers; a new binary gets its own
  `sign.sh` call in the build.
- A missing Developer ID leaves the binary ad hoc and does not fail the build.
  A Keychain lookup error or a codesign error fails the build and leaves the
  previous binary in place. `SIGN_IDENTITY` overrides the identity; a name that
  is not in the Keychain is absence, not a signing error.
- Release tarballs are built in GitHub Actions (`.github/workflows/release.yml`),
  which has no certificate, so released binaries are not Developer ID signed.
  Open item.
- The LaunchAgent runs `launchd/run-mcpbridge-daemon.sh`. That script
  uses `MCPBRIDGE_DAEMON_BIN` when set, otherwise `daemon-pin`'s fixed
  copy of the Homebrew release when `daemon-pin` is installed,
  otherwise the Homebrew opt binary.
