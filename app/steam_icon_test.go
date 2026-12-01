package main

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"testing"
)

// TestSteamSmallIcon (0.9.8): NEXUS's own Steam entry without an icon gets the NEXUS icon in its
// shortcut (where Steam takes the small square icon from); another program's entry and an icon
// the user chose are left alone; the list is backed up.
func TestSteamSmallIcon(t *testing.T) {
	if runtime.GOOS != "linux" {
		t.Skip("Steam entries are managed on Linux and the Steam Deck only")
	}
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("XDG_DATA_HOME", filepath.Join(home, ".local", "share"))
	img := filepath.Join(home, "Applications", "NEXUS-0.9.8-Linux-amd64.AppImage")
	t.Setenv("APPIMAGE", img)
	app, root := newTestApp(t, "")
	art := filepath.Join(root, "Resources", "Steam")
	os.MkdirAll(art, 0o755)
	for f := range steamArtFiles {
		os.WriteFile(filepath.Join(art, f), []byte("new "+f), 0o644)
	}
	cfg := filepath.Join(home, ".local", "share", "Steam", "userdata", "12345", "config")
	os.MkdirAll(filepath.Join(cfg, "grid"), 0o755)
	const nexusID, esID, nexus2 = 0x9000abcd, 0x8badf00d, 0x9000abce
	var file bytes.Buffer
	file.WriteString("\x00shortcuts\x00")
	file.Write(shortcutEntry(0, esID, "EmulationStation-DE", `"/home/deck/ES-DE.AppImage"`, `"/home/deck"`, ""))
	file.Write(shortcutEntry(1, nexusID, "NEXUS", `"`+img+`"`, `"`+filepath.Dir(img)+`"`, ""))
	file.Write(shortcutEntry(2, nexus2, "NEXUS", `"`+img+`"`, `"`+filepath.Dir(img)+`"`, "/home/deck/my-icon.png"))
	file.WriteString("\x08\x08")
	vdf := filepath.Join(cfg, "shortcuts.vdf")
	os.WriteFile(vdf, file.Bytes(), 0o644)
	if _, err := app.InstallSteamArtwork(); err != nil {
		t.Fatal(err)
	}
	n, err := app.SetSteamIcons()
	if err != nil && n == 0 && err.Error()[:5] == "Close" {
		t.Skip("a Steam process is running on this machine")
	}
	if err != nil || n != 1 {
		t.Fatalf("%d %v", n, err)
	}
	now, _ := os.ReadFile(vdf)
	scs := parseShortcuts(now)
	want := filepath.Join(cfg, "grid", fmt.Sprintf("%d_icon.png", uint32(nexusID)))
	if len(scs) != 3 || scs[0].icon != "" || scs[1].icon != want || scs[2].icon != "/home/deck/my-icon.png" {
		t.Fatalf("%+v", scs)
	}
	backups, _ := filepath.Glob(vdf + ".nexus-backup-*")
	if len(backups) != 1 {
		t.Fatal("no backup of shortcuts.vdf")
	}
	if n, _ := app.SetSteamIcons(); n != 0 {
		t.Fatal("set twice")
	}
}
