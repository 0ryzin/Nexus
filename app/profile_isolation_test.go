package main

import (
	"encoding/json"
	"testing"
)

// Two users change their look; neither change touches the other, and both survive a restart
// (the store loaded again from the same folder). Saves live in a separate folder, named by the
// profile's PlayerID, and are not touched by customisation.
func TestProfileCustomisationIsolation(t *testing.T) {
	app, _ := newTestApp(t, "")
	me, err := app.Profiles.Create("Tom Test", Avatar{Kind: "preset", Preset: "star", Color: "#336"})
	if err != nil {
		t.Fatal(err)
	}
	bro, err := app.Profiles.Create("Brother", Avatar{Kind: "preset", Preset: "bolt", Color: "#a33"})
	if err != nil {
		t.Fatal(err)
	}
	patch := func(id, js string) {
		if _, err := app.Profiles.Update(id, json.RawMessage(js)); err != nil {
			t.Fatal(err)
		}
	}
	patch(me.ID, `{"theme":{"mode":"dark","accent":"#3377ff","animations":"full","glassNav":true},"home":{"layout":"cards","bgColor":"#101820","effects":"glass","favorites":["a"]}}`)
	patch(bro.ID, `{"theme":{"mode":"light","accent":"#ff7700","animations":"off"},"home":{"layout":"grid","bgColor":"#ffe0b0","effects":"flat","favorites":["b"]}}`)
	check := func(label string, st *ProfileStore) {
		a, _ := st.Get(me.ID)
		b, _ := st.Get(bro.ID)
		if a.Theme.Accent != "#3377ff" || a.Theme.Mode != "dark" || !a.Theme.GlassNav || a.Home.Layout != "cards" || a.Home.BgColor != "#101820" || len(a.Home.Favorites) != 1 || a.Home.Favorites[0] != "a" {
			t.Errorf("%s: my look changed: %+v %+v", label, a.Theme, a.Home)
		}
		if b.Theme.Accent != "#ff7700" || b.Theme.Mode != "light" || b.Theme.Animations != "off" || b.Home.Layout != "grid" || b.Home.BgColor != "#ffe0b0" || b.Home.Effects != "flat" || b.Home.Favorites[0] != "b" {
			t.Errorf("%s: brother's look changed: %+v %+v", label, b.Theme, b.Home)
		}
		if a.PlayerID == "" || a.PlayerID == b.PlayerID {
			t.Errorf("%s: player ids %q %q", label, a.PlayerID, b.PlayerID)
		}
	}
	check("after changes", app.Profiles)
	// one user changes again: the other is untouched
	patch(bro.ID, `{"theme":{"accent":"#00aa66"}}`)
	a, _ := app.Profiles.Get(me.ID)
	if a.Theme.Accent != "#3377ff" {
		t.Fatal("changing the brother's accent changed mine")
	}
	patch(bro.ID, `{"theme":{"accent":"#ff7700"}}`)
	reloaded, err := LoadProfiles(app.Paths) // a restart
	if err != nil {
		t.Fatal(err)
	}
	check("after restart", reloaded)
}
