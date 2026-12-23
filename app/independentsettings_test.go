package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// TestIndependentEngineSettingsNotes: every setting that is named exists, and the pages say what NEXUS's own engine does
// not carry out only while it is the engine in use.
func TestIndependentEngineSettingsNotes(t *testing.T) {
	for id := range independentUses {
		if nsetting(id) == nil {
			t.Errorf("%s is not a setting", id)
		}
	}
	app, _ := newTestApp(t, "")
	dir := app.Emu.Builds.IndependentDir()
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, engineLibName), []byte("x"), 0o644); err != nil {
		t.Fatal(err)
	}
	choose := func(on bool) {
		if _, err := app.Settings.Update(func(s *GlobalSettings) { s.Emulator.IndependentEngine = on }); err != nil {
			t.Fatal(err)
		}
	}
	help := func(id string) string {
		for _, s := range app.Emu.settingsForView() {
			if s.ID == id {
				return s.Help
			}
		}
		t.Fatalf("%s is not shown", id)
		return ""
	}
	choose(false)
	if strings.Contains(help("graphics.hdr"), "own engine") {
		t.Error("a note without the independent engine")
	}
	choose(true)
	if !strings.Contains(help("graphics.hdr"), "does not use this setting") || !strings.Contains(help("adv.filter"), "Lanczos") || strings.Contains(help("graphics.vsync"), "own engine, which") {
		t.Errorf("the notes: %q, %q", help("graphics.hdr"), help("adv.filter"))
	}
	if strings.Contains(nsetting("graphics.hdr").Help, "own engine") {
		t.Error("the note stayed in the setting itself")
	}
}
