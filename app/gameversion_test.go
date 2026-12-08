package main

import (
	"path/filepath"
	"testing"
)

// 0.9.12: the version shown for a game is the version that runs: the installed update's, also
// after a restart, and the game file's again when the update is switched off or removed.
// Update files placed in the games folder count too.
func TestGameVersionFollowsUpdates(t *testing.T) {
	app, root := newTestApp(t, "")
	app.Library.Scan()
	key := "t-0100aaaa00010000"
	ver := func(a *App) Game { g, _ := a.Library.Get(key); return g }
	if g := ver(app); g.Version != "1.0" || g.BaseVersion != "1.0" || g.UpdateVersion != "" {
		t.Fatalf("before the update: %q base %q update %q", g.Version, g.BaseVersion, g.UpdateVersion)
	}
	src := t.TempDir()
	up := filepath.Join(src, "Alpha Quest 1.0.1.nsp")
	testUpdateNSP(t, up, 0x0100AAAA00010000, 65536, "1.0.1")
	if _, err := app.Content.AddUpdate(key, up); err != nil {
		t.Fatal(err)
	}
	list := waitUpdates(t, app, key, 1)
	if g := ver(app); g.Version != "1.0.1" || g.BaseVersion != "1.0" || g.UpdateVersion != "1.0.1" {
		t.Fatalf("after the update: %+v", g)
	}
	// a restart: read back from disk, and a rescan
	app2, err := testNewApp(t, root)
	if err != nil {
		t.Fatal(err)
	}
	app2.Library.Scan()
	if g := ver(app2); g.Version != "1.0.1" {
		t.Fatalf("after a restart: %q", g.Version)
	}
	// switched off: the game file's version again; on again: the update's
	app2.Content.SetUpdateEnabled(key, list[0].File, false)
	if g := ver(app2); g.Version != "1.0" || g.UpdateVersion != "" {
		t.Fatalf("update off: %+v", g)
	}
	app2.Content.SetUpdateEnabled(key, list[0].File, true)
	if g := ver(app2); g.Version != "1.0.1" {
		t.Fatalf("update on: %q", g.Version)
	}
	// an update file in the games folder that is newer wins (the engine loads it too)
	testUpdateNSP(t, filepath.Join(root, "Games", "Alpha Quest 1.0.2 update.nsp"), 0x0100AAAA00010000, 131072, "1.0.2")
	app2.Library.Scan()
	if g := ver(app2); g.Version != "1.0.2" || g.BaseVersion != "1.0" {
		t.Fatalf("folder update: %+v", g)
	}
	// removing the managed update leaves the folder one
	app2.Content.RemoveUpdate(key, list[0].File)
	if g := ver(app2); g.Version != "1.0.2" {
		t.Fatalf("after removing: %q", g.Version)
	}
	// other games are not affected
	if g, _ := app2.Library.Get("t-0100aaaa00020000"); g.UpdateVersion != "" {
		t.Fatalf("another game got an update version: %+v", g)
	}
	for _, c := range []struct {
		a, b string
		less bool
	}{{"1.0.1", "1.0.10", true}, {"1.0.2", "1.0.10", true}, {"v65536", "v131072", true}, {"1.1", "1.0.9", false}} {
		if versionLess(c.a, c.b) != c.less {
			t.Fatalf("versionLess(%s,%s)", c.a, c.b)
		}
	}
}
