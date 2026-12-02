package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// 0.9.10: a session that wrote nothing, one that wrote and one that lost files are told apart.
func TestSaveAfterPlay(t *testing.T) {
	app, _ := newTestApp(t, "")
	app.Library.Scan()
	tom, _ := app.Profiles.Create("Tom", Avatar{Kind: "glyph"})
	save := filepath.Join(app.Profiles.SaveDir(tom.ID), "0100AAAA00010000-AQ")
	writeOOTSave(t, save, "first")
	old := time.Now().Add(-time.Hour)
	_ = filepath.Walk(save, func(p string, _ os.FileInfo, _ error) error { return os.Chtimes(p, old, old) })
	o := app.Saves
	sn := o.Snapshot(tom.ID, "0100AAAA00010000")
	if len(sn.Folders) == 0 {
		t.Skip("no save folder known for the test game in this layout")
	}
	join := func(l []string) string { return strings.Join(l, "\n") }
	if got := join(o.AfterPlay(sn, 300)); !strings.Contains(got, "wrote no save data") {
		t.Fatalf("unchanged after a long session: %q", got)
	}
	if got := join(o.AfterPlay(sn, 20)); !strings.Contains(got, "unchanged") || strings.Contains(got, "wrote no save data") {
		t.Fatalf("unchanged after a short session: %q", got)
	}
	writeOOTSave(t, save, "second, longer data")
	if got := join(o.AfterPlay(sn, 300)); !strings.Contains(got, "written") {
		t.Fatalf("written: %q", got)
	}
	_ = os.Remove(filepath.Join(save, "account.sav"))
	if got := join(o.AfterPlay(sn, 300)); !strings.Contains(got, "fewer files") {
		t.Fatalf("lost files: %q", got)
	}
}
