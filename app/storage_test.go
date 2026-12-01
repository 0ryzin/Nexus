package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

// 0.9.8: games live outside the install folder; games left in an older NEXUS's folder are found
// and copied on request (verified, originals untouched, nothing overwritten).
func TestGameStorageAndMigration(t *testing.T) {
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("USERPROFILE", home)
	downloads := filepath.Join(home, "Downloads")
	oldRoot := filepath.Join(downloads, "NEXUS-0.9.3-Windows-x64", "NEXUS")
	newRoot := filepath.Join(downloads, "NEXUS-0.9.8-Windows-x64", "NEXUS")
	os.MkdirAll(filepath.Join(oldRoot, "Games", "Zelda"), 0o755)
	os.WriteFile(filepath.Join(oldRoot, "Games", "Zelda", "oot.nup"), []byte("game data"), 0o644)
	os.WriteFile(filepath.Join(oldRoot, "Games", "ffr.nsp"), []byte("other game"), 0o644)
	os.WriteFile(filepath.Join(oldRoot, "Games", "notes.txt"), []byte("not a game"), 0o644)
	os.MkdirAll(newRoot, 0o755)

	p := NewPathsSplit(newRoot, filepath.Join(home, "AppData", "NEXUS"), false)
	if p.Games != filepath.Join(home, "Games", "NEXUS") || p.InstallGames != filepath.Join(newRoot, "Games") {
		t.Fatalf("paths: games %s install %s", p.Games, p.InstallGames)
	}
	a, err := testNewAppWithPaths(t, p)
	if err != nil {
		t.Fatal(err)
	}
	dirs := a.Library.ScanDirs()
	if len(dirs) < 2 || dirs[0] != p.Games || dirs[1] != p.InstallGames {
		t.Fatalf("scan dirs %v", dirs)
	}
	older := a.OlderGameFolders()
	if len(older) != 1 || older[0].Path != filepath.Join(oldRoot, "Games") || older[0].Files != 2 {
		t.Fatalf("older %+v", older)
	}
	// one file is already in the games folder: skipped, not overwritten
	os.WriteFile(filepath.Join(p.Games, "ffr.nsp"), []byte("other game"), 0o644)
	if err := a.MigrateGames(older[0].Path, ""); err != nil {
		t.Fatal(err)
	}
	var st *GameMigration
	for i := 0; i < 200; i++ {
		if st = MigrationStatus(); st != nil && st.State != "copying" {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if st == nil || st.State != "done" || st.Copied != 1 || st.Skipped != 1 {
		t.Fatalf("migration %+v", st)
	}
	if b, _ := os.ReadFile(filepath.Join(p.Games, "Zelda", "oot.nup")); string(b) != "game data" {
		t.Fatal("copy missing")
	}
	if b, _ := os.ReadFile(filepath.Join(oldRoot, "Games", "Zelda", "oot.nup")); string(b) != "game data" {
		t.Fatal("original changed")
	}
	if len(a.OlderGameFolders()) != 0 {
		t.Fatal("offered again after copying")
	}
	// a different file of the same name is never overwritten
	os.WriteFile(filepath.Join(oldRoot, "Games", "ffr.nsp"), []byte("a different, longer game"), 0o644)
	a.Settings.Update(func(g *GlobalSettings) { g.Library.MigrationDismissed = nil })
	a.MigrateGames(filepath.Join(oldRoot, "Games"), "")
	for i := 0; i < 200; i++ {
		if st = MigrationStatus(); st != nil && st.State != "copying" {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if st.State != "error" {
		t.Fatalf("overwrote a different file: %+v", st)
	}
	if b, _ := os.ReadFile(filepath.Join(p.Games, "ffr.nsp")); string(b) != "other game" {
		t.Fatal("overwritten")
	}
}
