// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

package watcher

import (
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/fsnotify/fsnotify"
)

type fakeBcast struct {
	mu         sync.Mutex
	count      atomic.Int64
	lastName   string
	lastReason string
}

func (f *fakeBcast) ReloadName(name, reason string) int {
	f.count.Add(1)
	f.mu.Lock()
	f.lastName = name
	f.lastReason = reason
	f.mu.Unlock()
	return 1
}

func shortTempDir(t *testing.T) string {
	t.Helper()
	dir, err := os.MkdirTemp("/tmp", "mcpb-wtch-*")
	if err != nil {
		t.Fatalf("MkdirTemp: %v", err)
	}
	t.Cleanup(func() { _ = os.RemoveAll(dir) })
	return dir
}

func startWatcher(t *testing.T, bc Broadcaster) (*Watcher, context.CancelFunc) {
	t.Helper()
	w, err := New(bc)
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	w.SetCoalesceWindow(50 * time.Millisecond) // fast tests
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		w.Run(ctx)
		close(done)
	}()
	t.Cleanup(func() {
		cancel()
		w.Close()
		<-done
	})
	return w, cancel
}

func TestWatcher_DetectsWriteAndFiresReload(t *testing.T) {
	dir := shortTempDir(t)
	binPath := filepath.Join(dir, "mnemo")
	if err := os.WriteFile(binPath, []byte("v1"), 0o755); err != nil {
		t.Fatal(err)
	}

	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)

	if err := w.Track(1, "mnemo", binPath); err != nil {
		t.Fatalf("Track: %v", err)
	}

	// Simulate an out-of-band upgrade: overwrite the file.
	if err := os.WriteFile(binPath, []byte("v2 (brew upgrade)"), 0o755); err != nil {
		t.Fatal(err)
	}

	// Wait up to 1s for the debounced reload to fire.
	deadline := time.Now().Add(1 * time.Second)
	for time.Now().Before(deadline) {
		if bc.count.Load() > 0 {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	if bc.count.Load() == 0 {
		t.Fatal("ReloadName never called")
	}
	bc.mu.Lock()
	defer bc.mu.Unlock()
	if bc.lastName != "mnemo" {
		t.Errorf("name: %q", bc.lastName)
	}
	if bc.lastReason != "binary_changed" {
		t.Errorf("reason: %q", bc.lastReason)
	}
}

func TestWatcher_IgnoresUnrelatedFiles(t *testing.T) {
	dir := shortTempDir(t)
	binPath := filepath.Join(dir, "mnemo")
	otherPath := filepath.Join(dir, "README")
	os.WriteFile(binPath, []byte("v1"), 0o755)
	os.WriteFile(otherPath, []byte("docs"), 0o644)

	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)
	if err := w.Track(1, "mnemo", binPath); err != nil {
		t.Fatal(err)
	}

	// Touch the unrelated file.
	os.WriteFile(otherPath, []byte("updated docs"), 0o644)

	// Wait a bit and confirm no broadcast fired.
	time.Sleep(300 * time.Millisecond)
	if bc.count.Load() != 0 {
		t.Errorf("unrelated file should not trigger reload (got %d)", bc.count.Load())
	}
}

func TestWatcher_CoalescesRapidEvents(t *testing.T) {
	dir := shortTempDir(t)
	binPath := filepath.Join(dir, "foo")
	os.WriteFile(binPath, []byte("v1"), 0o755)

	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)
	w.Track(1, "foo", binPath)

	// Three rapid writes should coalesce into one reload.
	os.WriteFile(binPath, []byte("v2"), 0o755)
	os.Chmod(binPath, 0o755)
	os.WriteFile(binPath, []byte("v3"), 0o755)

	deadline := time.Now().Add(1 * time.Second)
	for time.Now().Before(deadline) {
		if bc.count.Load() > 0 {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	// Give the coalescing window a chance to produce any extra
	// calls (there shouldn't be any — just confirming).
	time.Sleep(200 * time.Millisecond)
	if got := bc.count.Load(); got != 1 {
		t.Errorf("want 1 reload after coalescing, got %d", got)
	}
}

func TestWatcher_UntrackStopsFiring(t *testing.T) {
	dir := shortTempDir(t)
	binPath := filepath.Join(dir, "foo")
	os.WriteFile(binPath, []byte("v1"), 0o755)

	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)
	w.Track(1, "foo", binPath)
	w.Untrack(1)

	os.WriteFile(binPath, []byte("v2"), 0o755)
	time.Sleep(300 * time.Millisecond)
	if bc.count.Load() != 0 {
		t.Errorf("untracked name should not fire: got %d", bc.count.Load())
	}
}

func TestWatcher_OnRegisterSkipsURLBackend(t *testing.T) {
	// HTTP-backend wrappers (schema-v2 `url`, no `command`) report
	// their upstream URL as child_binary. The watcher must skip the
	// filesystem-watch step rather than lstat'ing the URL string.
	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)

	for _, url := range []string{
		"http://localhost:3030/mcp",
		"https://example.com/mcp",
	} {
		w.OnRegister(1, "urlbackend", url)
		w.mu.Lock()
		_, tracked := w.byConn[1]
		w.mu.Unlock()
		if tracked {
			t.Errorf("OnRegister(%q) should not have tracked a URL", url)
		}
	}
}

func TestWatcher_OnRegisterAndOnDeregisterBridge(t *testing.T) {
	// Verifies the RegistrationHandler surface: OnRegister starts
	// tracking, OnDeregister stops it.
	dir := shortTempDir(t)
	binPath := filepath.Join(dir, "foo")
	os.WriteFile(binPath, []byte("v1"), 0o755)

	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)

	w.OnRegister(1, "foo", binPath)
	os.WriteFile(binPath, []byte("v2"), 0o755)

	deadline := time.Now().Add(1 * time.Second)
	for time.Now().Before(deadline) {
		if bc.count.Load() > 0 {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	if bc.count.Load() == 0 {
		t.Fatal("OnRegister should have enabled tracking")
	}

	w.OnDeregister(1, "foo")
	prev := bc.count.Load()

	os.WriteFile(binPath, []byte("v3"), 0o755)
	time.Sleep(300 * time.Millisecond)
	if bc.count.Load() != prev {
		t.Errorf("OnDeregister should have stopped tracking: %d -> %d",
			prev, bc.count.Load())
	}
}

// TestWatcher_SharedNameDeregisterKeepsLiveWatch pins Fable-5 F4 /
// T16: two wrappers register the SAME name+binary (a common
// multi-client case — two Claude sessions each wrapping mnemo). When
// one deregisters, the still-connected peer's binary MUST stay
// watched, so an out-of-band upgrade still fires a reload. With the
// pre-fix name-keyed bookkeeping the first deregister wiped the shared
// watch and the live wrapper went silent.
func TestWatcher_SharedNameDeregisterKeepsLiveWatch(t *testing.T) {
	dir := shortTempDir(t)
	binPath := filepath.Join(dir, "mnemo")
	if err := os.WriteFile(binPath, []byte("v1"), 0o755); err != nil {
		t.Fatal(err)
	}

	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)

	// Two distinct connections, same name + same binary.
	w.OnRegister(1, "mnemo", binPath) // wrapper A
	w.OnRegister(2, "mnemo", binPath) // wrapper B

	// Wrapper A deregisters; wrapper B is still connected.
	w.OnDeregister(1, "mnemo")

	// Out-of-band upgrade of the still-watched binary.
	if err := os.WriteFile(binPath, []byte("v2 (brew upgrade)"), 0o755); err != nil {
		t.Fatal(err)
	}

	deadline := time.Now().Add(1 * time.Second)
	for time.Now().Before(deadline) {
		if bc.count.Load() > 0 {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	if bc.count.Load() == 0 {
		t.Fatal("live wrapper (conn 2) got 0 reloads after the binary " +
			"changed; conn 1's deregister wiped the shared watch")
	}

	// And once the last registration for the name is gone, the watch
	// is torn down (no further reloads).
	w.OnDeregister(2, "mnemo")
	prev := bc.count.Load()
	if err := os.WriteFile(binPath, []byte("v3"), 0o755); err != nil {
		t.Fatal(err)
	}
	time.Sleep(300 * time.Millisecond)
	if bc.count.Load() != prev {
		t.Errorf("after the last deregister the watch should be gone: %d -> %d",
			prev, bc.count.Load())
	}
}

// buildHelperBinary compiles a do-nothing executable into dir and
// returns its path. It must be a real compiled binary: the event under
// test is the one the kernel emits when a binary is exec'd, and a copy
// of a system binary (/bin/echo) is refused by macOS code signing
// while a shell script may not produce the event at all — either would
// make the regression pass vacuously.
func buildHelperBinary(t *testing.T, dir string) string {
	t.Helper()
	src := filepath.Join(t.TempDir(), "main.go")
	const prog = "package main\n\nfunc main() {}\n"
	if err := os.WriteFile(src, []byte(prog), 0o644); err != nil {
		t.Fatal(err)
	}
	out := filepath.Join(dir, "runme")
	cmd := exec.Command("go", "build", "-o", out, src)
	if b, err := cmd.CombinedOutput(); err != nil {
		t.Skipf("cannot build helper binary (%v): %s", err, b)
	}
	return out
}

// Regression for the self-feeding reload loop (🎯T20).
//
// On macOS, kqueue reports NOTE_ATTRIB when a binary is *executed*,
// and fsnotify surfaces that as Chmod. While Chmod counted as a
// change, every reload fed the next one: the reload re-exec'd the
// binary in each of N wrappers, each exec fired Chmod, and the next
// reload was scheduled one coalesce window later — observed in the
// field at ~3 reloads/second, indefinitely, for a binary that had not
// been touched in a day.
func TestWatcher_ExecutingBinaryDoesNotFireReload(t *testing.T) {
	dir := shortTempDir(t)
	binPath := buildHelperBinary(t, dir)

	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)
	if err := w.Track(1, "runme", binPath); err != nil {
		t.Fatalf("Track: %v", err)
	}

	for i := 0; i < 5; i++ {
		if err := exec.Command(binPath, "hello").Run(); err != nil {
			t.Fatalf("exec %d: %v", i, err)
		}
		time.Sleep(20 * time.Millisecond)
	}
	// Well past the (shortened) coalesce window.
	time.Sleep(300 * time.Millisecond)

	if got := bc.count.Load(); got != 0 {
		t.Fatalf("executing a watched binary fired %d reload(s); want 0", got)
	}
}

// The other half of 🎯T20: a reload requires evidence of change,
// whatever the event source. Exercised directly so the assertion does
// not depend on which events a platform happens to deliver.
func TestWatcher_ChangeDetectionRequiresRealChange(t *testing.T) {
	dir := shortTempDir(t)
	binPath := filepath.Join(dir, "foo")
	if err := os.WriteFile(binPath, []byte("v1"), 0o755); err != nil {
		t.Fatal(err)
	}

	w, _ := startWatcher(t, &fakeBcast{})
	if err := w.Track(1, "foo", binPath); err != nil {
		t.Fatalf("Track: %v", err)
	}

	w.mu.Lock()
	defer w.mu.Unlock()

	if w.changedLocked(binPath) {
		t.Error("untouched file reported as changed")
	}
	if err := os.Chmod(binPath, 0o700); err != nil {
		t.Fatal(err)
	}
	if w.changedLocked(binPath) {
		t.Error("permission change reported as a content change")
	}
	if err := os.WriteFile(binPath, []byte("v2 (brew upgrade)"), 0o755); err != nil {
		t.Fatal(err)
	}
	if !w.changedLocked(binPath) {
		t.Error("rewritten file reported as unchanged")
	}
	if w.changedLocked(binPath) {
		t.Error("second look at the same revision reported as changed")
	}
}

// 🎯T54. An overflow carries no Event. Retargeting a watched symlink
// and then delivering only ErrEventOverflow must still reload that
// path, and must not reload a path whose signature did not change.
func TestOverflowRescans(t *testing.T) {
	dir := shortTempDir(t)
	oldTarget := filepath.Join(dir, "old")
	newTarget := filepath.Join(dir, "new")
	link := filepath.Join(dir, "current")
	untouched := filepath.Join(dir, "untouched")
	if err := os.WriteFile(oldTarget, []byte("v1"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(newTarget, []byte("v2-different"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(untouched, []byte("same"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(oldTarget, link); err != nil {
		t.Fatal(err)
	}

	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)
	if err := w.Track(1, "linked", link); err != nil {
		t.Fatalf("Track link: %v", err)
	}
	if err := w.Track(2, "plain", untouched); err != nil {
		t.Fatalf("Track plain: %v", err)
	}
	if err := os.Remove(link); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(newTarget, link); err != nil {
		t.Fatal(err)
	}

	// No Event is delivered. The overflow branch is the only signal.
	w.rescanOverflow()
	time.Sleep(200 * time.Millisecond)

	if got := bc.count.Load(); got != 1 {
		t.Fatalf("overflow dropped a real binary change: reloads=%d, want 1", got)
	}
	bc.mu.Lock()
	name := bc.lastName
	bc.mu.Unlock()
	if name != "linked" {
		t.Fatalf("reloaded %q, want linked", name)
	}

	// A second overflow, with nothing changed, is not itself a change.
	w.rescanOverflow()
	time.Sleep(200 * time.Millisecond)
	if got := bc.count.Load(); got != 1 {
		t.Fatalf("unchanged path reloaded on overflow: reloads=%d, want 1", got)
	}
}

func TestOverflowStatFailureSchedules(t *testing.T) {
	dir := shortTempDir(t)
	binPath := filepath.Join(dir, "gone")
	if err := os.WriteFile(binPath, []byte("v1"), 0o755); err != nil {
		t.Fatal(err)
	}
	bc := &fakeBcast{}
	w, _ := startWatcher(t, bc)
	if err := w.Track(1, "gone", binPath); err != nil {
		t.Fatalf("Track: %v", err)
	}
	if err := os.Remove(binPath); err != nil {
		t.Fatal(err)
	}
	w.rescanOverflow()
	time.Sleep(200 * time.Millisecond)
	if got := bc.count.Load(); got != 1 {
		t.Fatalf("stat failure on overflow did not schedule: reloads=%d", got)
	}
}

// 🎯T54. The two tests above call rescanOverflow directly, so they pass
// with the overflow branch of Run still only logging. This one
// delivers fsnotify.ErrEventOverflow to Run on the error channel, with
// no Event, which is the only way production reaches the rescan. The
// channel is the test's own: sending on fsnotify's channel from
// outside races with the library closing it.
func TestOverflowErrorReachesRescanThroughRun(t *testing.T) {
	dir := shortTempDir(t)
	oldTarget := filepath.Join(dir, "old")
	newTarget := filepath.Join(dir, "new")
	link := filepath.Join(dir, "current")
	if err := os.WriteFile(oldTarget, []byte("v1"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(newTarget, []byte("v2-different"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(oldTarget, link); err != nil {
		t.Fatal(err)
	}

	bc := &fakeBcast{}
	w, err := New(bc)
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	w.SetCoalesceWindow(50 * time.Millisecond)
	errs := make(chan error)
	w.errs = errs
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		w.Run(ctx)
		close(done)
	}()
	t.Cleanup(func() {
		cancel()
		w.Close()
		<-done
	})

	if err := w.Track(1, "linked", link); err != nil {
		t.Fatalf("Track link: %v", err)
	}
	if err := os.Remove(link); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(newTarget, link); err != nil {
		t.Fatal(err)
	}

	const deliverWait = 5 * time.Second
	select {
	case errs <- fsnotify.ErrEventOverflow:
	case <-time.After(deliverWait):
		t.Fatal("Run did not take the overflow error")
	}

	const reloadWait = 5 * time.Second
	deadline := time.Now().Add(reloadWait)
	for bc.count.Load() == 0 && time.Now().Before(deadline) {
		time.Sleep(10 * time.Millisecond)
	}
	// Let a second, wrong reload land before counting.
	time.Sleep(200 * time.Millisecond)
	if got := bc.count.Load(); got != 1 {
		t.Fatalf("overflow error delivered to Run: reloads=%d, want 1", got)
	}
	bc.mu.Lock()
	name := bc.lastName
	bc.mu.Unlock()
	if name != "linked" {
		t.Fatalf("reloaded %q, want linked", name)
	}
}
