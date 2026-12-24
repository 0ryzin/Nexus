package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// TestEngineIdentity: a session on the independent engine was reported as "Engine: 0.8.0", the production
// engine's version, and a game started after the choice was changed ran on the old one without a word.
func TestEngineIdentity(t *testing.T) {
	app, _ := newTestApp(t, "")
	b := app.Emu.Builds
	for dir, version := range map[string]string{b.Root(): "0.8.0", b.IndependentDir(): "0.1.0"} {
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		os.WriteFile(filepath.Join(dir, engineLibName), []byte("x"), 0o644)
		os.WriteFile(filepath.Join(dir, "engine.json"), []byte(`{"name":"x","version":"`+version+`","api":1}`), 0o644)
	}
	choose := func(on bool) {
		if _, err := app.Settings.Update(func(s *GlobalSettings) { s.Emulator.IndependentEngine = on }); err != nil {
			t.Fatal(err)
		}
	}
	choose(false)
	if got := app.Emu.Identity().Name(); got != "Production NEXUS Engine 0.8.0" {
		t.Error(got)
	}
	choose(true)
	if got := app.Emu.Identity(); got.Name() != "Independent NEXUS engine 0.1.0" || got.Label() != "independent 0.1.0" {
		t.Error(got)
	}
	// the choice is on the disk, for the next start
	if raw, _ := os.ReadFile(app.Settings.path); !strings.Contains(string(raw), `"independentEngine": true`) {
		t.Error("the choice is not saved")
	}
	// the production engine is loaded, the independent one chosen: told, and no game starts
	app.Emu.host, app.Emu.hostDir = &fakeEngine{}, b.Root()
	if app.Emu.Identity().Independent {
		t.Error("the loaded engine runs the games, not the chosen one")
	}
	if e := app.Emu.engineMismatch(); e == nil || e.Code != "engine-restart" || !strings.Contains(e.Detail, "Independent NEXUS engine 0.1.0") {
		t.Errorf("%+v", e)
	}
	app.Emu.hostDir = b.IndependentDir()
	if e := app.Emu.engineMismatch(); e != nil {
		t.Error(e)
	}
	if d, _ := os.ReadFile(app.Emu.writeDiagnostic(RunState{Title: "G"}, &LaunchError{}, "")); !strings.Contains(string(d), "Engine: Independent NEXUS engine 0.1.0") {
		t.Errorf("%s", d)
	}
}
