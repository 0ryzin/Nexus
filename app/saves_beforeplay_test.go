package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

// NEXUS 0.9.9: a copy of a game's save is made before each session in which it changed, and
// only the newest automatic copies are kept; the save itself is never touched.
func TestBackupBeforePlay(t *testing.T) {
	app, _ := newTestApp(t, "")
	app.Library.Scan()
	tom, _ := app.Profiles.Create("Tom", Avatar{Kind: "glyph"})
	dir := app.Profiles.SaveDir(tom.ID)
	save := filepath.Join(dir, "0100AAAA00010000-AQ")
	writeOOTSave(t, save, "first")
	count := func() int {
		n := 0
		for _, b := range app.Saves.Backups(tom.ID, "") {
			if b.Reason == "before-play" {
				n++
			}
		}
		return n
	}
	app.Saves.BackupBeforePlay(tom.ID, "0100AAAA00010000")
	if count() != 1 {
		t.Fatalf("first backup: %d", count())
	}
	app.Saves.BackupBeforePlay(tom.ID, "0100AAAA00010000") // unchanged: no second copy
	if count() != 1 {
		t.Fatalf("unchanged save backed up again: %d", count())
	}
	for i := 0; i < 7; i++ {
		time.Sleep(1100 * time.Millisecond) // backup names have a one-second stamp
		later := time.Now().Add(time.Second)
		writeOOTSave(t, save, "play")
		_ = filepath.Walk(save, func(p string, _ os.FileInfo, _ error) error { return os.Chtimes(p, later, later) })
		app.Saves.BackupBeforePlay(tom.ID, "0100AAAA00010000")
	}
	if n := count(); n != beforePlayKeep {
		t.Fatalf("kept %d automatic backups, want %d", n, beforePlayKeep)
	}
	if readFile(t, filepath.Join(save, "account.sav")) != "play account" {
		t.Fatal("the save itself changed")
	}
}
