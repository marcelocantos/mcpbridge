# Independent fix review, 2026-12-02

Scope: c142522..d658c11 on filler/fix-hunt-2026-12-02. Initial git status was clean. Reviewed f202eb0 (T47), 5e88923 (T49), and d658c11 (test retargeting), against bullseye_query target acceptance. No push, merge, install, service restart, or thread organisation.

## Verdicts

- 🎯T47: confirmed for its explicit read acceptance. Pueue 2775 reverted only transport_http.c to c142522, retaining all tests and other fixes. It exited 1 with three failures at transport_http_test.c:703, :748, :868: silent headers and huge Content-Length exceeded the outer SIGALRM, and SIGTERM failed to leave run_loop. The fixed suite passed in 2766. Header, chunked, length-delimited and EOF body reads share the monotonic deadline; shutdown propagates EINTR to main.c's exit path.
- 🎯T49: not achieved; reopened in the ledger. The FD_CLOEXEC fix is real: reverting daemon_client.c and transport_stdio.c to c142522 in 2774 produced failures at daemon_client_test.c:228 and :244. However, e2e_sigkill_reap_test still printed ok with both fixes removed. That test cannot establish the claimed reaping mechanism. The literal /dev/fd reproduction was replaced with an exec/fcntl probe for a documented macOS reason; that replacement is reasonable, but its exec-failure path also accepts exit 127.

## Findings

1. High priority: wrapper/src/transport_stdio.c:98–105 uses a fallback maximum of 256 when RLIMIT_NOFILE is infinite or at least 100000. The monitor never execs, so FD_CLOEXEC cannot close a daemon descriptor numbered 256 or higher in that case. Such an inherited connection remains open until the monitor exits. Remove the arbitrary truncation and test a high descriptor with a high resource limit.
2. High priority: wrapper/tests/e2e_sigkill_reap_test.sh:145–168 passes without the monitor (2774). The cooperative fake can exit when its stdin closes; this proves eventual disappearance for that fake, not forced termination/reaping of a server that survives EOF. Use an EOF-resistant child and require the undo experiment to fail.
3. Residue outside T47's explicit read checks: wrapper/src/transport_http.c:227 and :1059–1064 still perform blocking writes without the deadline. The broad target title's whole-call claim is stronger than the verified read acceptance.
4. Isolation limitation: older daemon-based shell tests, for example e2e_child_death_inflight_test.sh:78, supply a temporary socket but omit MCPBRIDGE_CONFIG_DIR. Task 2766 was already running those tests when this was noticed. Thus full configuration isolation cannot be attested for that run. No installed daemon socket or LaunchAgent was operated. Follow-up suite runs must inherit an empty temporary configuration directory.

## Retargeted tests

d658c11 changes process selection from the wrapper's direct child (now the monitor) to that child's server. It retains the response, session-survival, exit and status assertions; it adds existence checks rather than weakening assertions. Both child-death tests passed in 2766. The two absent temporary socket overrides prevent dialing the installed daemon. The inflight test already used a private daemon socket.

## Commands and results

All queued jobs used `pueue add --group default --label "mcpbridge fix review" -- <command>` from this worktree. Waited with `pueue wait <id>`; inspected `pueue log <id>`. No group settings changed. Make runs serially; Go uses two workers.

| Pueue id | Command / experiment | Result |
| --- | --- | --- |
| 2765 | `env GOMAXPROCS=2 GOFLAGS=-p=2 make daemon-test` | Exit 0; all four Go packages passed with race detector. |
| 2766 | `env GOMAXPROCS=2 GOFLAGS=-p=2 make wrapper-test` | Exit 0; all C tests and shell integration tests, including both retargeted child-death tests and sigkill reap, passed. |
| 2771 | Restore baseline transport_http.c; serial make HTTP test and wrapper; run HTTP test; restore HEAD and rebuild | HTTP exit 1; discarded as independent evidence because 2772 overlapped. Job exit 0 was its final echo, not the test result. |
| 2772 | Restore baseline daemon_client.c and transport_stdio.c; build; run daemon client and sigkill reap tests; restore HEAD and rebuild | FD test exit 1, reap exit 0; discarded overlap evidence. Nested `sh -c` quoting failed to enforce the intended wait. |
| 2774 | After both prior jobs finished, rebuild with baseline daemon_client.c and transport_stdio.c; `cd wrapper && ./tests/daemon_client_test; ./tests/e2e_sigkill_reap_test.sh` | Two FD assertions failed; reap printed ok; final job exit 0 reflects the reap test only. |
| 2775 | After restoring other files, build with baseline transport_http.c; `cd wrapper && ./tests/transport_http_test` | Exit 1, precisely three expected failures. |
| 2777 | Restore all sources to HEAD and rebuild; `cd wrapper && ./tests/transport_http_test && ./tests/daemon_client_test && ./tests/e2e_sigkill_reap_test.sh` | See final verification below. |

Build commands for each experiment were `make -C wrapper tests/transport_http_test mcpbridge` or `make -C wrapper tests/daemon_client_test mcpbridge`; final restoration built both tests and mcpbridge. These short serial builds ran inline except in 2771/2772. No test source was changed. Used git show to undo implementation and git restore --source=HEAD to restore it; never reset.

The supplied historical Pueue provenance cannot be corroborated: `pueue log 2764` names a currently running Sawmill Go test in another worktree, not a failed mcpbridge wrapper run. Therefore the precise historical failure cause is unknown. The old child-death tests killed the monitor after T49, explaining a plausible failure, but that is inference rather than recovered evidence. Their current replacements passed; this does not recover the missing log.

Continuation is held for the T49 correctness and oracle findings. No unrelated frontier work was attempted; no production backend journey was claimed. The tests use local helper processes, not an external live MCP provider.

Final focused verification: 2777 exited 0 and printed `transport_http_test: ok`, `daemon_client_test: ok`, and `e2e_sigkill_reap_test: ok`. All implementation sources were restored exactly to HEAD.

An additional full wrapper run, 2778, uses `cfg=$(mktemp -d -t mcpbridge-review.XXXXXX); MCPBRIDGE_CONFIG_DIR="$cfg" GOMAXPROCS=2 GOFLAGS=-p=2 make wrapper-test; result=$?; rmdir "$cfg"; exit "$result"`. This corrects the inherited configuration isolation for all older shell tests without editing their sources.

2778 result: exit 2. All preceding unit and integration tests passed, including the retargeted child-death tests. The final SIGKILL test failed with `sigkill reap e2e: daemon serve did not return (no 'conn: wrapper closed')`; its captured daemon log reached hello and SIGHUP but not registration/closure. Under the shared machine load this bounded log wait is inconclusive about the root cause; it is a failed gate, not a pass, and was not retried. This independently prevents recommending merge. No implementation changes were made during 2778.

Only review documentation and the ledger reopening are committed. No code repair was attempted: the descriptor enumeration needs a portable implementation and a discriminating high-fd test, and the reap oracle needs a stronger child contract. These are beyond a clearly correct small review fix. Own Pueue tasks 2765, 2766, 2771, 2772, 2774, 2775, 2777 and 2778 were removed after recording their results; unrelated tasks were left alone.

## Re-review

Reviewed c7ea97f..a6e4acd on 2026-12-02 against the earlier findings. Initial status was clean. Read the review brief, project instructions and Go, C/C++ and shell rules. No installed daemon, socket, configuration or state was operated; no thread was organised. Scope was this requested re-review, with no unrelated frontier continuation.

Verdicts:

1. **Resolved:** the 256 descriptor ceiling is removed. The snapshot excludes its own directory descriptor, closes the directory before closing the snapshot, and respects the keep-list at transport_stdio.c:332–337 (death/status pipes, server I/O pipes and stderr). The high-fd regression fails with the old implementation and passes after exact restoration.
2. **Resolved:** the SIGKILL oracle now uses a child that survives EOF and ignores SIGPIPE. Removing both monitor kill calls fails with the child still alive; restoration passes. The 20-second daemon-log wait at e2e_sigkill_reap_test.sh:183–193 remains bounded and requires the closure marker. It does not bypass the independent three-second child-death assertion. This run provides no evidence that the longer bound hides a hang.
3. **Partly resolved:** the HTTP blocking-write residue remains in transport_http.c; it is explicitly tracked by active 🎯T57 and is outside T47's read acceptance. Filing it does not fix the write deadline.
4. **Resolved:** daemon-starting shell tests now supply an empty temporary MCPBRIDGE_CONFIG_DIR; the full wrapper gate passed with those changes.

The earlier secondary oracle concern at daemon_client_test.c:238–244 is **not resolved**: exec failure exits 127 and the assertion accepts any nonzero status. This is unchanged, not introduced by this fix. No new defect was found in the reviewed changes. T49's two requested mechanisms have discriminating green/red evidence; T47's read gate remains green. Recommendation is further fix work for the explicitly remaining findings rather than treating all earlier concerns as closed.

Commands below ran serially, never overlapping. Each was submitted with pueue add --group default --label "mcpbridge T49 re-review" (experiment labels add cap undo, kill undo or restored), followed by pueue wait <id> and pueue log <id>. No group configuration changed.

| Pueue id | Command | Result |
| --- | --- | --- |
| 2765 | env GOMAXPROCS=2 GOFLAGS=-p=2 make daemon-test | Exit 0; all four packages passed with race detector (three cached). |
| 2766 | env GOMAXPROCS=2 GOFLAGS=-p=2 make wrapper-test | Exit 0; full wrapper gate including HTTP, stdio and SIGKILL integration checks passed. |
| 2767 | sh -c make -C wrapper tests/transport_stdio_test && cd wrapper && ./tests/transport_stdio_test | Exit 2; invalid preliminary experiment: restoring the old close function left new unused helpers, rejected by -Werror. Pueue also flattened the sh -c arguments. No behavioral evidence claimed. |
| 2768 | make -C wrapper tests/transport_stdio_test && cd wrapper && ./tests/transport_stdio_test | Exit 1 after restoring the old capped function and removing its unused replacement helpers. Exactly the high-fd assertions at lines 357 and 363 failed. |
| 2769 | make -C wrapper mcpbridge && cd wrapper && ./tests/e2e_sigkill_reap_test.sh | Exit 1 after restoring HEAD then removing only monitor SIGTERM/SIGKILL calls: stdio child still alive after wrapper SIGKILL. |
| 2770 | make -C wrapper tests/transport_stdio_test mcpbridge && cd wrapper && ./tests/transport_stdio_test && ./tests/e2e_sigkill_reap_test.sh | Exit 0 after exact HEAD restoration; both tests printed ok. |

Temporary edits used Ruby string replacement and git show c7ea97f:wrapper/src/transport_stdio.c for the old close implementation. Each experiment ended before the next mutation. git restore --source=HEAD -- wrapper/src/transport_stdio.c restored the implementation between experiments and before 2770. No tests were modified. git diff confirmed no implementation residue. Only this review section is committed. Own Pueue tasks 2765–2770 were removed after recording results; unrelated tasks were untouched. These are local helper-process integrations, not a production-provider journey. The installed service was deliberately outside verification scope.
