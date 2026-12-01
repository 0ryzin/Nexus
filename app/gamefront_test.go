package main

import (
	"slices"
	"sync"
	"testing"
	"time"
)

// frontUI records GameInFront calls (the Linux Gaming Mode window, app_linux.go).
type frontUI struct {
	noopUI
	mu    sync.Mutex
	calls []bool
}

func (u *frontUI) GameInFront(on bool) {
	u.mu.Lock()
	u.calls = append(u.calls, on)
	u.mu.Unlock()
}
func (u *frontUI) got() []bool { u.mu.Lock(); defer u.mu.Unlock(); return slices.Clone(u.calls) }

func waitCalls(u *frontUI, n int) []bool {
	for i := 0; i < 100 && len(u.got()) < n; i++ {
		time.Sleep(20 * time.Millisecond)
	}
	return u.got()
}

// TestGameInFrontHandOver (0.9.8, Steam Deck Gaming Mode): NEXUS steps aside once the game is
// shown, comes back for Home, steps aside again on Resume and comes back when the game ends, so
// one window is shown at a time and the next game starts from a normal NEXUS.
func TestGameInFrontHandOver(t *testing.T) {
	app, _ := newTestApp(t, "")
	u := &frontUI{}
	app.UI = u
	_, f := playing(t, app)
	if c := waitCalls(u, 1); !slices.Equal(c, []bool{true}) {
		t.Fatalf("game shown: %v", c)
	}
	app.Emu.Suspend(true)
	if c := waitCalls(u, 2); !slices.Equal(c, []bool{true, false}) {
		t.Fatalf("Home: %v", c)
	}
	app.Emu.Suspend(false)
	if c := waitCalls(u, 3); !slices.Equal(c, []bool{true, false, true}) {
		t.Fatalf("Resume: %v", c)
	}
	app.Emu.Stop(false)
	for i := 0; i < 200 && app.Emu.State().Running; i++ {
		time.Sleep(20 * time.Millisecond)
	}
	if c := waitCalls(u, 4); !slices.Equal(c, []bool{true, false, true, false}) {
		t.Fatalf("game closed: %v", c)
	}
	_ = f
	// the next game starts without restarting NEXUS and hands over again
	_, _ = playing(t, app)
	if c := waitCalls(u, 5); len(c) != 5 || !c[4] {
		t.Fatalf("second game: %v", c)
	}
	app.Emu.Stop(true)
}
