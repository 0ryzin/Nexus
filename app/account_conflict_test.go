package main

import (
	"strings"
	"testing"
)

// 0.9.12: choosing a controller on each device (the Steam Deck's built-in controller there, a
// gamepad on the PC) must not be a synchronisation conflict; a real change on both devices still is.
func TestAccountDeviceLocalControlsNoConflict(t *testing.T) {
	_, url := startAccountService(t)
	t.Setenv("NEXUS_ACCOUNT_SERVER", url)
	pc, _ := newTestApp(t, "")
	deck, _ := newTestApp(t, "")
	tom, _ := pc.Profiles.Create("Tom", Avatar{Kind: "preset", Preset: "star", Color: "#ff0000"})
	if _, err := pc.Account.Register("tom@example.org", "correct horse battery", "Tom", "PC"); err != nil {
		t.Fatal(err)
	}
	mustSync(t, pc)
	code, _, _ := pc.Account.LinkCode()
	if _, err := deck.Account.ClaimCode(code, "Steam Deck"); err != nil {
		t.Fatal(err)
	}
	reqs, _ := pc.Account.LinkRequests()
	pc.Account.DecideLink(reqs[0].ID, true)
	deck.Account.LinkStatus()
	mustSync(t, deck)
	if cs := deck.Account.Status().Conflicts; len(cs) != 0 {
		t.Fatalf("first link of a new device: %+v", cs)
	}
	dtom := deck.Profiles.List()[0]

	// each device picks its own controller, and the PC also changes the colour
	pc.Profiles.Update(tom.ID, []byte(`{"controls":{"preferredPad":"xinput-0","preferredPadName":"Xbox Controller"},"theme":{"accent":"#00aa55"}}`))
	deck.Profiles.Update(dtom.ID, []byte(`{"controls":{"preferredPad":"steamdeck-0","preferredPadName":"Steam Deck","emuUserIndex":1}}`))
	for i := 0; i < 3; i++ { // several rounds, in both orders
		mustSync(t, pc)
		mustSync(t, deck)
	}
	for _, a := range []*App{pc, deck} {
		if st := a.Account.Status(); len(st.Conflicts) != 0 || st.State == "conflict" {
			t.Fatalf("false conflict: %+v", st.Conflicts)
		}
	}
	d, _ := deck.Profiles.Get(dtom.ID)
	p, _ := pc.Profiles.Get(tom.ID)
	if d.Theme.Accent != "#00aa55" || d.Controls.PreferredPad != "steamdeck-0" || d.Controls.EmuUser != 1 || p.Controls.PreferredPad != "xinput-0" {
		t.Fatalf("deck %+v / pc %+v", d.Controls, p.Controls)
	}

	// a genuine conflict is still detected: both change the colour differently
	pc.Profiles.Update(tom.ID, []byte(`{"theme":{"accent":"#123456"}}`))
	deck.Profiles.Update(dtom.ID, []byte(`{"theme":{"accent":"#654321"}}`))
	mustSync(t, pc)
	mustSync(t, deck)
	cs := deck.Account.Status().Conflicts
	if len(cs) != 1 || !strings.Contains(cs[0].Title, "Tom") {
		t.Fatalf("real conflict not reported: %+v", cs)
	}
	// it survives a restart (re-read from disk) and the local version is untouched
	deck.Account = NewAccount(deck) // as at the next start: state read back from disk
	if n := len(deck.Account.Status().Conflicts); n != 1 {
		t.Fatalf("after restart: %d conflicts", n)
	}
	if d, _ := deck.Profiles.Get(dtom.ID); d.Theme.Accent != "#654321" {
		t.Fatal("local version changed while in conflict")
	}
	// the same change made on both devices clears the waiting conflict by itself
	deck.Profiles.Update(dtom.ID, []byte(`{"theme":{"accent":"#123456"}}`))
	mustSync(t, deck)
	if cs := deck.Account.Status().Conflicts; len(cs) != 0 {
		t.Fatalf("stale conflict kept: %+v", cs)
	}
}
