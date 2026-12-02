package main

import (
	"strings"
	"testing"
	"time"
)

func TestKbmParams(t *testing.T) {
	if got := kbmParam("key:W"); got != "code:26,engine:keyboard,toggle:0" {
		t.Fatalf("key: %s", got)
	}
	if got := kbmParam("key:Left Ctrl"); got != "code:224,engine:keyboard,toggle:0" {
		t.Fatalf("named key: %s", got)
	}
	if got := kbmParam("mouse:left"); got != "button:0,engine:mouse,port:0" {
		t.Fatalf("mouse: %s", got)
	}
	if got := kbmParam("wheel:down"); got != "button:6,engine:mouse,port:0" {
		t.Fatalf("wheel: %s", got)
	}
	for _, bad := range []string{"key:Nope", "mouse:up", "wheel:left", "W", ""} {
		if kbmParam(bad) != "" {
			t.Fatalf("%q accepted", bad)
		}
	}
	// nested parameters are escaped as ParamPackage::Serialize does (":"→$0 ","→$1)
	st := stickFromKeys("key:W", "key:S", "key:A", "key:D", "key:Left Ctrl")
	want := "engine:analog_from_button,down:code$022$1engine$0keyboard$1toggle$00,left:code$04$1engine$0keyboard$1toggle$00," +
		"right:code$07$1engine$0keyboard$1toggle$00,up:code$026$1engine$0keyboard$1toggle$00," +
		"modifier:code$0224$1engine$0keyboard$1toggle$00,modifier_scale:0.500000"
	if st != want {
		t.Fatalf("stick\n got %s\nwant %s", st, want)
	}
}

func TestKbmSessionConfig(t *testing.T) {
	ini := &IniFile{}
	p := defaultKbm()
	writeKbm(ini, p)
	get := func(k string) string { v, _ := ini.GetSetting("Controls", k); return v }
	if get("player_0_button_zr") != "button:0,engine:mouse,port:0" || get("player_0_button_a") != "code:8,engine:keyboard,toggle:0" {
		t.Fatalf("buttons: %s %s", get("player_0_button_zr"), get("player_0_button_a"))
	}
	if get("player_0_rstick") != kbmMouseStick || get("mouse_panning") != "true" || get("mouse_enabled") != "false" {
		t.Fatalf("mouse camera: %s %s", get("player_0_rstick"), get("mouse_panning"))
	}
	p.MouseCamera, p.SensX = false, 80
	p.Bindings["button_x"] = ""
	writeKbm(ini, p)
	if !strings.Contains(get("player_0_rstick"), "analog_from_button") || get("mouse_panning") != "false" || get("player_0_button_x") != "[empty]" {
		t.Fatalf("keys camera: %s %s %s", get("player_0_rstick"), get("mouse_panning"), get("player_0_button_x"))
	}
}

func TestKbmConflicts(t *testing.T) {
	s := DefaultSettings()
	p := defaultKbm()
	if c := p.Conflicts(s); len(c) != 0 {
		t.Fatalf("defaults conflict: %+v", c)
	}
	p.Bindings["button_x"] = "key:E" // A is E
	p.Bindings["button_y"] = "key:" + s.Emulator.FullscreenKey
	c := p.Conflicts(s)
	if len(c) != 2 {
		t.Fatalf("%+v", c)
	}
	for _, x := range c {
		if x.Input == "key:E" && len(x.Actions) != 2 {
			t.Fatalf("double use: %+v", x)
		}
		if x.Input == "key:"+s.Emulator.FullscreenKey && x.Nexus != "full screen" {
			t.Fatalf("NEXUS key: %+v", x)
		}
	}
	if validateKbm(KbmProfile{Bindings: map[string]string{"button_a": "key:Nope"}}) == nil || validateKbm(KbmProfile{Bindings: map[string]string{"nope": "key:A"}}) == nil {
		t.Fatal("bad bindings accepted")
	}
}

// A game uses its named profile; others the global one; the engine gets the mouse settings.
func TestKbmPerGameProfile(t *testing.T) {
	app, _ := newTestApp(t, "")
	t.Setenv("NEXUS_FAKE_PLAY", "60s")
	app.Library.Scan()
	racing := defaultKbm()
	racing.MouseCamera, racing.Player1 = false, true
	app.Settings.Update(func(g *GlobalSettings) { g.Kbm.Profiles = map[string]KbmProfile{"Racing": racing} })
	app.Library.GP.Update("t-0100aaaa00010000", func(p *GameProfile) { p.KbmProfile = "Racing" })
	g, _ := app.Library.Get("t-0100aaaa00010000")
	if p, name := app.KbmFor(&g, nil); name != "Racing" || p.MouseCamera {
		t.Fatalf("game profile: %s %+v", name, p)
	}
	other, _ := app.Library.Get("t-0100bbbb00010000")
	if p, name := app.KbmFor(&other, nil); name != "" || !p.MouseCamera {
		t.Fatalf("global for another game: %s", name)
	}
	pr, _ := app.Profiles.Create("Kai", Avatar{Kind: "glyph"})
	if err := app.Emu.Launch(&g, pr.ID); err != nil {
		t.Fatal(err)
	}
	defer app.Emu.Stop(true)
	time.Sleep(200 * time.Millisecond)
	ini, _ := LoadIni(app.Emu.SessionPath())
	if v, _ := ini.GetSetting("Controls", "mouse_panning"); v != "false" {
		t.Fatalf("session: mouse_panning=%s", v)
	}
	f := fakeLast
	f.mu.Lock()
	k := f.req.Kbm
	f.mu.Unlock()
	if k == nil || k.MouseCamera || !k.Player1 {
		t.Fatalf("engine request: %+v", k)
	}
}
