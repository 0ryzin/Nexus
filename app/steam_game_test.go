package main

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
)

// TestAddGameToSteam (0.9.8): a game's own Steam entry starts NEXUS with --game <key>, has the
// game's name and artwork, is added once, and is never mistaken for NEXUS's own entry (whose
// artwork and icon NEXUS manages).
func TestAddGameToSteam(t *testing.T) {
	if runtime.GOOS != "linux" {
		t.Skip("Steam entries are managed on Linux and the Steam Deck only")
	}
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("XDG_DATA_HOME", filepath.Join(home, ".local", "share"))
	t.Setenv("APPIMAGE", filepath.Join(home, "Applications", "NEXUS-0.9.8-Linux-amd64.AppImage"))
	app, root := newTestApp(t, "")
	app.Library.Scan()
	art := filepath.Join(root, "Resources", "Steam")
	os.MkdirAll(art, 0o755)
	for f := range steamArtFiles {
		os.WriteFile(filepath.Join(art, f), []byte("nexus "+f), 0o644)
	}
	cfg := filepath.Join(home, ".local", "share", "Steam", "userdata", "777", "config")
	os.MkdirAll(cfg, 0o755)
	st := app.SteamStatus()
	var file bytes.Buffer
	file.WriteString("\x00shortcuts\x00")
	file.Write(shortcutEntry(0, 0x9000abcd, "NEXUS", `"`+st.Launcher+`"`, `"`+filepath.Dir(st.Launcher)+`"`, ""))
	file.WriteString("\x08\x08")
	vdf := filepath.Join(cfg, "shortcuts.vdf")
	os.WriteFile(vdf, file.Bytes(), 0o644)
	const key = "t-0100aaaa00010000"
	g, _ := app.Library.Get(key)
	res, err := app.AddGameToSteam(key)
	if err != nil {
		if err.Error()[:5] == "Close" {
			t.Skip("a Steam process is running on this machine")
		}
		t.Fatal(err)
	}
	if len(res.Added) != 1 {
		t.Fatalf("%+v", res)
	}
	scs := parseShortcuts(mustRead(t, vdf))
	if len(scs) != 2 || scs[1].name != g.Title || scs[1].launch != "--game "+key || !isGameShortcut(scs[1]) {
		t.Fatalf("%+v", scs)
	}
	if isNexusShortcut(scs[1], st.Launcher) || !isNexusShortcut(scs[0], st.Launcher) || !startsNexus(scs[1], st.Launcher) {
		t.Fatal("the game's entry is taken for NEXUS's own (or the other way round)")
	}
	if st2 := app.SteamStatus(); len(st2.Shortcuts) != 1 {
		t.Fatalf("NEXUS's entries: %+v", st2.Shortcuts)
	}
	// its artwork is the game's, and NEXUS's artwork never goes onto it
	if app.Library.ArtPath(key, "") != "" {
		icon := filepath.Join(cfg, "grid", fmt.Sprintf("%d_icon", res.AppID)) + filepath.Ext(app.Library.ArtPath(key, ""))
		if scs[1].icon != icon || !fileExists(icon) {
			t.Fatalf("icon %q", scs[1].icon)
		}
	}
	app.InstallSteamArtwork()
	if b, _ := os.ReadFile(filepath.Join(cfg, "grid", fmt.Sprintf("%d_hero.png", res.AppID))); len(b) > 0 {
		t.Fatal("NEXUS's artwork went onto the game's entry")
	}
	// once only
	if res, err := app.AddGameToSteam(key); err != nil || len(res.Already) != 1 || len(res.Added) != 0 {
		t.Fatalf("second add: %+v %v", res, err)
	}
	if len(parseShortcuts(mustRead(t, vdf))) != 2 {
		t.Fatal("added twice")
	}
}

func TestGameRequests(t *testing.T) {
	for args, want := range map[string]string{"nexus --game t-1": "t-1", "nexus --game=0100AAAA00010000": "0100AAAA00010000", "nexus": "", "nexus --game": ""} {
		if got := gameFromArgs(strings.Fields(args)); got != want {
			t.Errorf("%q: %q", args, got)
		}
	}
	app, _ := newTestApp(t, "")
	app.Library.Scan()
	ch := app.Events.Subscribe()
	defer app.Events.Unsubscribe(ch)
	app.RequestGame("0100AAAA00010000") // by Title ID
	if k := app.TakeGameRequest(); k != "t-0100aaaa00010000" {
		t.Fatalf("by Title ID: %q", k)
	}
	if k := app.TakeGameRequest(); k != "" {
		t.Fatal("taken twice")
	}
	app.RequestGame("not-a-game")
	if k := app.TakeGameRequest(); k != "" {
		t.Fatal("unknown game requested")
	}
}
