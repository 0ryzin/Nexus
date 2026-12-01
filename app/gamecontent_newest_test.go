package main

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// an update NSP as published: its Program NCA carries the base game's ID; its content record
// says patch 0x...800 and the version
func testUpdateNSP(t *testing.T, path string, base uint64, meta uint32, display string) {
	k := testKeys{header: bytes.Repeat([]byte{0x11, 0x22}, 16), kak: bytes.Repeat([]byte{0x33}, 16), kek: bytes.Repeat([]byte{0x44}, 16)}
	rom := buildRomFS(map[string][]byte{"control.nacp": makeNACP("Alpha Quest", display)})
	cn := buildPFSNCA(t, k, 1, base|0x800, buildPFS0([]nspFile{{"Patch.cnmt", cnmtFile(base|0x800, meta, 0x81)}}))
	os.WriteFile(path, buildPFS0([]nspFile{{"p.nca", buildNCA(t, k, 0, base, nil, nil, nil)}, {"c.nca", buildNCA(t, k, 2, base, rom, nil, nil)}, {"m.cnmt.nca", cn}}), 0o644)
}

func waitUpdates(t *testing.T, app *App, key string, n int) []GameUpdate {
	var list []GameUpdate
	for i := 0; i < 300; i++ {
		if list, _ = app.Content.Updates(key); len(list) == n && app.Content.Busy(key) == "" {
			return list
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Fatalf("updates: %+v", list)
	return nil
}

// 0.9.8: an update NSP (the base game's ID in its Program NCA) is accepted as an update; the
// newest added update applies, older ones are switched off but kept; the same update under
// another file name is refused; only the newest reaches the engine.
func TestUpdatesNewestApplies(t *testing.T) {
	app, _ := newTestApp(t, "")
	app.Library.Scan()
	key := "t-0100aaaa00010000"
	const base = 0x0100AAAA00010000
	src := t.TempDir()
	v1 := filepath.Join(src, "Alpha Quest Update 1.0.1.nsp")
	testUpdateNSP(t, v1, base, 65536, "1.0.1")
	if _, err := app.Content.AddUpdate(key, v1); err != nil {
		t.Fatalf("an update NSP was refused (taken for a base game?): %v", err)
	}
	waitUpdates(t, app, key, 1)
	v2 := filepath.Join(src, "Alpha Quest Update 1.0.2.nsp")
	testUpdateNSP(t, v2, base, 131072, "1.0.2")
	if _, err := app.Content.AddUpdate(key, v2); err != nil {
		t.Fatal(err)
	}
	list := waitUpdates(t, app, key, 2)
	if list[0].Enabled || !list[1].Enabled || list[1].Meta != 131072 || !strings.Contains(list[0].Note, "newer") {
		t.Fatalf("newest does not apply: %+v", list)
	}
	files := app.Content.EnabledUpdateFiles("0100AAAA00010000")
	if len(files) != 1 || filepath.Base(files[0]) != list[1].File {
		t.Fatalf("engine gets %v", files)
	}
	again := filepath.Join(src, "renamed copy.nsp")
	b, _ := os.ReadFile(v2)
	os.WriteFile(again, append(b, 0), 0o644) // another name and size, same update
	if _, err := app.Content.AddUpdate(key, again); err == nil || !strings.Contains(err.Error(), "already been added") {
		t.Fatalf("duplicate accepted: %v", err)
	}
	// an older update added after a newer one: added switched off
	v0 := filepath.Join(src, "Alpha Quest Update 1.0.0a.nsp")
	testUpdateNSP(t, v0, base, 1, "1.0.0a")
	app.Content.AddUpdate(key, v0)
	list = waitUpdates(t, app, key, 3)
	if list[2].Enabled || !list[1].Enabled {
		t.Fatalf("older update switched on: %+v", list)
	}
	// switching the older one on switches the newer off: one update applies
	if err := app.Content.SetUpdateEnabled(key, list[0].File, true); err != nil {
		t.Fatal(err)
	}
	list, _ = app.Content.Updates(key)
	if !list[0].Enabled || list[1].Enabled {
		t.Fatalf("two updates on: %+v", list)
	}
}
