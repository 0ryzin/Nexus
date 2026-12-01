package main

import (
	"testing"
	"time"
)

// Local multiplayer (0.9.8): players chosen before a game reach the engine in order, one
// controller plays one player, changes during the game reach it at once, and the slots offered
// follow what the game asked for.
func TestLocalMultiplayerPlayers(t *testing.T) {
	app, _ := newTestApp(t, "")
	t.Setenv("NEXUS_FAKE_PLAY", "60s")
	t.Setenv("NEXUS_FAKE_ASK_PLAYERS", "1-4")
	app.Library.Scan()
	g, _ := app.Library.Get("t-0100aaaa00010000")
	p, _ := app.Profiles.Create("Tom", Avatar{Kind: "glyph"})
	pads, _ := app.Controllers.Detect()
	if len(pads) != 2 {
		t.Fatalf("fake pads: %+v", pads)
	}
	xbox, ds := padKey(pads[0]), padKey(pads[1])
	// the same controller twice is one player
	if err := app.Controllers.SetPlayers(p.ID, []string{ds, xbox, ds}); err != nil {
		t.Fatal(err)
	}
	if got := app.Controllers.ForSession(&p); len(got) != 2 || got[0].GUID != pads[1].GUID {
		t.Fatalf("session pads %+v", got)
	}
	if ps := app.PlayerSession(); ps.Running || ps.MaxPlayers != 8 {
		t.Fatalf("no game: %+v", ps)
	}
	if err := app.Emu.Launch(&g, p.ID); err != nil {
		t.Fatal(err)
	}
	defer app.Emu.Stop(true)
	var ps PlayerSession
	for i := 0; i < 100; i++ {
		ps = app.PlayerSession()
		if ps.Players != nil && len(ps.Players.Mapped) > 0 {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	if !ps.Running || !ps.Live || ps.Players == nil || len(ps.Players.Mapped) != 2 || ps.Players.Mapped[0].GUID != pads[1].GUID {
		t.Fatalf("at start: %+v %+v", ps, ps.Players)
	}
	if ps.MaxPlayers != 4 {
		t.Fatalf("the game asked for 1-4 players, slots offered %d", ps.MaxPlayers)
	}
	// during the game: the DualSense leaves, the Xbox controller becomes player 1
	if err := app.Controllers.SetPlayers(p.ID, []string{xbox}); err != nil {
		t.Fatal(err)
	}
	if live, err := app.ApplyPlayersLive(p.ID); !live || err != nil {
		t.Fatalf("live change: %v %v", live, err)
	}
	ps = app.PlayerSession()
	if len(ps.Players.Mapped) != 1 || ps.Players.Mapped[0].GUID != pads[0].GUID || ps.Players.Mapped[0].Player != 1 {
		t.Fatalf("after the change: %+v", ps.Players)
	}
	// another user's change does not touch this game
	q, _ := app.Profiles.Create("Ann", Avatar{Kind: "glyph"})
	if live, _ := app.ApplyPlayersLive(q.ID); live {
		t.Fatal("another user's players must not reach this game")
	}
	// controllers are still listed during a game (a pad connected mid-game can be assigned)
	if list, _ := app.Controllers.List(p.ID); len(list) != 2 || !list[0].Connected {
		t.Fatalf("list during the game: %+v", list)
	}
}

// A controller first seen during a game (no serial number then) becomes one entry with its
// serial afterwards, keeping its player place and name.
func TestControllerSeenDuringGameMerges(t *testing.T) {
	app, _ := newTestApp(t, "")
	p, _ := app.Profiles.Create("Tom", Avatar{Kind: "glyph"})
	pad := PadInfo{GUID: "030000005e040000e002000000007801", Port: 0, Name: "Xbox Wireless Controller", Vendor: 0x045e, Product: 0x02e0}
	c := app.Controllers
	c.mu.Lock()
	gk := padKey(pad) // no serial: guid key
	c.doc.Known[gk] = &KnownPad{Key: gk, GUID: pad.GUID, Port: 0, Name: pad.Name, Nickname: "Lounge pad", Vendor: pad.Vendor, Product: pad.Product}
	c.doc.Profiles[p.ID] = []string{gk}
	pad.Serial = "XB-0042"
	c.mergeLocked([]PadInfo{pad})
	sk := padKey(pad)
	kp := c.doc.Known[sk]
	order := c.doc.Profiles[p.ID]
	_, stillOld := c.doc.Known[gk]
	c.mu.Unlock()
	if kp == nil || stillOld || kp.Nickname != "Lounge pad" || len(order) != 1 || order[0] != sk {
		t.Fatalf("merge: %+v old=%v order=%v", kp, stillOld, order)
	}
}
