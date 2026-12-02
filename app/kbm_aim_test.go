package main

import "testing"

func TestKbmAimLayerAndSmoothing(t *testing.T) {
	p := defaultKbm()
	p.normalise()
	if r := p.request(); r.AimFireKey != -1 || r.AimFireMouse != -1 || r.LookButton != 3 || r.ToggleKey != sdlScancodes["f8"] {
		t.Fatalf("defaults: aim layer must be off, look button right, toggle F8: %+v", r)
	}
	// melee on left (ZR), aim on right, left while aiming fires: B's key (Space) is pressed
	p.AimFire = "button_b"
	r := p.request()
	if r.AimFireKey != sdlScancodes["space"] || r.AimButton != 3 {
		t.Fatalf("aim layer: %+v", r)
	}
	// a control on a mouse side button works too, one on the left button itself does not
	p.Bindings["button_b"] = "mouse:back"
	if r := p.request(); r.AimFireMouse != 3 || r.AimFireKey != -1 {
		t.Fatalf("mouse target: %+v", r)
	}
	p.Bindings["button_b"] = "mouse:left"
	if r := p.request(); r.AimButton != -1 {
		t.Fatalf("left as its own aim target must stay off: %+v", r)
	}
	// unknown control or button names fall back to safe defaults
	q := KbmProfile{LookButton: "bogus", ToggleKey: "nope", AimFire: "move_up"}
	q.normalise()
	if q.LookButton != "right" || q.ToggleKey != "F8" || q.AimFire != "" {
		t.Fatalf("normalise: %+v", q)
	}
	// smoothing off clears the stick at every update; on keeps the user's value
	ini := &IniFile{}
	p2 := defaultKbm()
	p2.Smoothing = 0
	writeKbm(ini, p2)
	if v, _ := ini.GetSetting("Controls", "mouse_panning_min_decay"); v != "100" {
		t.Fatalf("smoothing off: min_decay %q", v)
	}
	p2.Smoothing = 30
	writeKbm(ini, p2)
	if v, _ := ini.GetSetting("Controls", "mouse_panning_decay_strength"); v != "30" {
		t.Fatalf("smoothing 30: decay %q", v)
	}
}

// Each user has their own keyboard and mouse profile; a game's own choice wins, the global one is last.
func TestKbmPerUserProfile(t *testing.T) {
	app, _ := newTestApp(t, "")
	app.Library.Scan()
	fps := defaultKbm()
	fps.SensX, fps.Smoothing = 80, 0
	app.Settings.Update(func(g *GlobalSettings) { g.Kbm.Profiles = map[string]KbmProfile{"FPS": fps} })
	ann, _ := app.Profiles.Create("Ann", Avatar{Kind: "glyph"})
	ben, _ := app.Profiles.Create("Ben", Avatar{Kind: "glyph"})
	ann, _ = app.Profiles.Update(ann.ID, []byte(`{"kbmProfile":"FPS"}`))
	g, _ := app.Library.Get("t-0100aaaa00010000")
	if p, name := app.KbmFor(&g, &ann); name != "FPS" || p.SensX != 80 {
		t.Fatalf("Ann: %s %+v", name, p)
	}
	benNow, _ := app.Profiles.Get(ben.ID)
	if p, name := app.KbmFor(&g, &benNow); name != "" || p.SensX == 80 {
		t.Fatalf("Ben must keep the global profile: %s %+v", name, p)
	}
	// deleting the profile sends its users back to the global one
	app.renameKbmProfile("FPS", "")
	annNow, _ := app.Profiles.Get(ann.ID)
	if annNow.KbmProfile != "" {
		t.Fatalf("Ann still uses a deleted profile: %q", annNow.KbmProfile)
	}
}
