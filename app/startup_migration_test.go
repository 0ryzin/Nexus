package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
)

// 0.9.13 removed the "OOT Launch" startup animation. A settings file that chose it keeps every
// other startup choice, loses the removed keys (after one backup), and later changes or an old
// client's patch cannot bring the keys back.
func TestStartupAnimationMigration(t *testing.T) {
	app, _ := newTestApp(t, "")
	path := filepath.Join(app.Paths.Settings, "settings.json")
	old := `{"version":1,"startup":{"enabled":true,"color":"#2860c8","style":"short","animation":"oot","ootHome":true,"sound":false},"sound":{"enabled":true,"volume":0.4}}`
	if err := os.WriteFile(path, []byte(old), 0o644); err != nil {
		t.Fatal(err)
	}
	st, err := LoadSettings(app.Paths)
	if err != nil {
		t.Fatal(err)
	}
	g := st.Get()
	if !g.Startup.Enabled || g.Startup.Color != "#2860c8" || g.Startup.Style != "short" || g.Startup.Sound || g.Sound.Volume != 0.4 {
		t.Fatalf("other settings must be kept: %+v %+v", g.Startup, g.Sound)
	}
	if k := startupKeys(t, path); k["animation"] || k["ootHome"] {
		t.Fatalf("the removed keys are still in the file: %v", k)
	}
	bak, err := os.ReadFile(path + ".before-oot-removal")
	if err != nil || string(bak) != old {
		t.Fatalf("the old file must be kept once, unchanged: %v %q", err, bak)
	}
	// a patch from an old client carrying the removed keys is ignored
	if _, err := st.Patch(json.RawMessage(`{"startup":{"animation":"oot","ootHome":true,"sound":true}}`)); err != nil {
		t.Fatal(err)
	}
	if k := startupKeys(t, path); k["animation"] || k["ootHome"] || !st.Get().Startup.Sound {
		t.Fatalf("an old client's keys must not come back: %v", k)
	}
	// a second start does not replace the backup, and a file without the keys is left alone
	st2, err := LoadSettings(app.Paths)
	if err != nil {
		t.Fatal(err)
	}
	if b2, _ := os.ReadFile(path + ".before-oot-removal"); string(b2) != old {
		t.Fatal("the backup must not be replaced")
	}
	if !st2.Get().Startup.Sound {
		t.Fatal("settings changed after the migration must survive a restart")
	}
}

// startupKeys: the keys of the settings file's "startup" block.
func startupKeys(t *testing.T, path string) map[string]bool {
	t.Helper()
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var f struct {
		Startup map[string]json.RawMessage `json:"startup"`
	}
	if err := json.Unmarshal(raw, &f); err != nil {
		t.Fatal(err)
	}
	out := map[string]bool{}
	for k := range f.Startup {
		out[k] = true
	}
	return out
}
