package main

import (
	"encoding/binary"
	"net"
	"strings"
	"testing"
	"time"
)

func mpApp(t *testing.T) (*App, string) {
	app, _ := newTestApp(t, "")
	if err := app.Library.Scan(); err != nil {
		t.Fatal(err)
	}
	var key string
	for _, g := range app.Library.Games() {
		if strings.EqualFold(g.TitleID, "0100AAAA00010000") {
			key = g.Key
		}
	}
	if key == "" {
		t.Fatal("test game not in library")
	}
	return app, key
}

func mpWait(t *testing.T, what string, f func() bool) {
	t.Helper()
	for i := 0; i < 60; i++ {
		if f() {
			return
		}
		time.Sleep(100 * time.Millisecond)
	}
	t.Fatalf("timed out: %s", what)
}

func TestMultiplayerHostJoinLeave(t *testing.T) {
	host, key := mpApp(t)
	guest, _ := mpApp(t)
	st, err := host.MP.Host(MPHostOptions{Name: "Friday", GameKey: key, Password: "pw", Max: 3, Nickname: "Ann"})
	if err != nil {
		t.Fatal(err)
	}
	if st.Role != "host" || !st.Session.Locked {
		t.Fatalf("bad host status %+v", st)
	}
	if _, err := host.MP.Host(MPHostOptions{Name: "again", GameKey: key}); err == nil {
		t.Fatal("second session must be refused")
	}
	defer host.MP.Leave()
	defer guest.MP.Leave()
	if _, err := guest.MP.Join(MPJoinOptions{Address: "127.0.0.1", Nickname: "Bo", Password: "wrong"}); err != nil {
		t.Fatal(err)
	}
	mpWait(t, "wrong password reported", func() bool { return guest.MP.Status().State == "error" })
	if e := guest.MP.Status().Error; !strings.Contains(strings.ToLower(e), "password") {
		t.Fatalf("error text %q", e)
	}
	if _, err := guest.MP.Join(MPJoinOptions{Address: "127.0.0.1", Nickname: "Bo", Password: "pw"}); err != nil {
		t.Fatal(err)
	}
	mpWait(t, "connected", func() bool { return guest.MP.Status().State == "connected" })
	gs := guest.MP.Status()
	if len(gs.Members) != 2 || gs.Session.Compat != "unknown" {
		t.Fatalf("guest status %+v", gs)
	}
	guest.MP.Leave()
	if guest.MP.Status().Role != "none" {
		t.Fatal("guest still in a session")
	}
	host.MP.Leave()
	if host.MP.Status().Role != "none" {
		t.Fatal("host still in a session")
	}
}

func TestMultiplayerCompatibility(t *testing.T) {
	app, _ := mpApp(t)
	s := MPSession{TitleID: "0100BBBB00990000", Title: "Other"}
	app.MP.compat(&s)
	if s.Compat != "missing" {
		t.Fatalf("got %s", s.Compat)
	}
	s = MPSession{TitleID: "0100AAAA00010000", Version: "9.9.9"}
	app.MP.compat(&s)
	if s.Compat != "version" {
		t.Fatalf("got %s", s.Compat)
	}
	s = MPSession{}
	app.MP.compat(&s)
	if s.Compat != "unknown" {
		t.Fatalf("got %s", s.Compat)
	}
}

func TestMultiplayerInvite(t *testing.T) {
	s := MPSession{Name: "Night", Address: "203.0.113.5", Port: 24872, Title: "Alpha Quest", TitleID: "0100AAAA00010000", Version: "1.0", Locked: true}
	code := EncodeInvite(s, time.Now().Add(time.Hour))
	got, err := ParseInvite(" "+code[:10]+"\n"+code[10:]+" ", time.Now())
	if err != nil || got.Address != "203.0.113.5" || got.Port != 24872 || !got.Locked || got.TitleID != "0100AAAA00010000" {
		t.Fatalf("%+v %v", got, err)
	}
	if _, err := ParseInvite(code, time.Now().Add(2*time.Hour)); err == nil {
		t.Fatal("expired invite accepted")
	}
	for _, bad := range []string{"", "hello", mpInvitePrefix + "!!!", mpInvitePrefix + strings.Repeat("A", 800), mpInvitePrefix + b32.EncodeToString([]byte(`{"v":1,"a":"bad host!","p":1}`)), mpInvitePrefix + b32.EncodeToString([]byte(`{"v":1,"a":"1.2.3.4","p":0}`))} {
		if _, err := ParseInvite(bad, time.Now()); err == nil {
			t.Fatalf("accepted %q", bad)
		}
	}
}

func TestMultiplayerBeaconDiscovery(t *testing.T) {
	host, key := mpApp(t)
	scanner, _ := mpApp(t)
	for _, a := range []*App{host, scanner} {
		a.MP.beaconPort = 24990
	}
	host.MP.targets = []string{"127.0.0.1"}
	if err := scanner.MP.Scan(10 * time.Second); err != nil {
		t.Fatal(err)
	}
	if _, err := host.MP.Host(MPHostOptions{Name: "Beacon", GameKey: key, Visible: true, Nickname: "Ann"}); err != nil {
		t.Fatal(err)
	}
	defer host.MP.Leave()
	mpWait(t, "session discovered", func() bool { return len(scanner.MP.Status().Discovered) == 1 })
	d := scanner.MP.Status().Discovered[0]
	if d.Name != "Beacon" || d.Address != "127.0.0.1" || d.Compat != "ok" {
		t.Fatalf("%+v", d)
	}
	ms, err := scanner.MP.MeasureLatency(d.ID)
	if err != nil || ms < 0 {
		t.Fatalf("latency %d %v", ms, err)
	}
}

func TestMultiplayerBeaconHardening(t *testing.T) {
	app, _ := mpApp(t)
	from := &net.UDPAddr{IP: net.ParseIP("10.0.0.7"), Port: 1}
	good := `{"m":"NXMP","v":1,"id":"abc","name":"x\u0007y","host":"h","tid":"0100AAAA00010000","port":24872,"max":4,"n":1}`
	for _, bad := range []string{`{`, `{"m":"XXXX","v":1,"id":"a","port":1}`, `{"m":"NXMP","v":2,"id":"a","port":1}`, `{"m":"NXMP","v":1,"id":"a","port":0}`,
		`{"m":"NXMP","v":1,"id":"a","port":5,"tid":"zz"}`, `{"m":"NXMP","v":1,"id":"a","port":5,"max":99}`} {
		app.MP.acceptBeacon([]byte(bad), from)
	}
	if len(app.MP.found) != 0 {
		t.Fatal("invalid beacon accepted")
	}
	app.MP.acceptBeacon([]byte(good), from)
	if len(app.MP.found) != 1 {
		t.Fatal("valid beacon refused")
	}
	for _, f := range app.MP.found {
		if f.s.Name != "xy" || f.s.Address != "10.0.0.7" {
			t.Fatalf("not sanitised: %+v", f.s)
		}
	}
	for i := 0; i < 100; i++ { // one source cannot flood the table
		app.MP.acceptBeacon([]byte(strings.Replace(good, `"abc"`, `"id`+itoa(i)+`"`, 1)), from)
	}
	if len(app.MP.found) > 21 {
		t.Fatalf("rate limit missed: %d", len(app.MP.found))
	}
}

func TestSTUNLookup(t *testing.T) {
	c, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.ParseIP("127.0.0.1")})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	go func() {
		buf := make([]byte, 64)
		n, from, _ := c.ReadFromUDP(buf)
		if n < 20 {
			return
		}
		r := make([]byte, 32)
		binary.BigEndian.PutUint16(r[0:], 0x0101)
		binary.BigEndian.PutUint16(r[2:], 12)
		binary.BigEndian.PutUint32(r[4:], 0x2112A442)
		copy(r[8:20], buf[8:20])
		binary.BigEndian.PutUint16(r[20:], 0x0020)
		binary.BigEndian.PutUint16(r[22:], 8)
		r[25] = 1
		binary.BigEndian.PutUint16(r[26:], 4000^0x2112)
		ip := []byte{198, 51, 100, 9}
		for i, b := range []byte{0x21, 0x12, 0xA4, 0x42} {
			r[28+i] = ip[i] ^ b
		}
		c.WriteToUDP(r, from)
	}()
	got, err := STUNLookup(c.LocalAddr().String(), 2*time.Second)
	if err != nil || got != "198.51.100.9:4000" {
		t.Fatalf("%q %v", got, err)
	}
	app, _ := mpApp(t)
	if _, err := app.MP.LookupPublic(); err == nil {
		t.Fatal("STUN must be off by default")
	}
}

func TestMultiplayerValidation(t *testing.T) {
	for _, h := range []string{"", "a b", "x;y", strings.Repeat("a", 300)} {
		if validHost(h) == nil {
			t.Fatalf("accepted %q", h)
		}
	}
	for _, h := range []string{"192.168.1.5", "play.example.com", "::1"} {
		if validHost(h) != nil {
			t.Fatalf("refused %q", h)
		}
	}
}

func TestMultiplayerNicknames(t *testing.T) {
	for in, want := range map[string]string{"Tom": "Tom_", "": "Player", "José": "Jose", "Ann Marie": "Ann Marie", "Zoë 🎮": "Zoe_", "ab": "ab__", "a very long profile name here": "a very long profile"} {
		if got := roomNickname(in); got != want || !fakeNickRE.MatchString(got) {
			t.Errorf("roomNickname(%q) = %q, want %q", in, got, want)
		}
	}
	if n := suffixedNick("a very long profile", 2); len(n) > 20 || !fakeNickRE.MatchString(n) {
		t.Errorf("suffix %q", n)
	}
}

// The 0.9.10 bug: a short or accented profile name was refused by the room as "name already used";
// and two players with the same name now both get in.
func TestMultiplayerSameAndShortNames(t *testing.T) {
	host, key := mpApp(t)
	guest, _ := mpApp(t)
	if _, err := host.MP.Host(MPHostOptions{Name: "Names", GameKey: key, Nickname: "Tom"}); err != nil {
		t.Fatal(err)
	}
	defer host.MP.Leave()
	defer guest.MP.Leave()
	if _, err := guest.MP.Join(MPJoinOptions{Address: "127.0.0.1", Nickname: "Tom"}); err != nil {
		t.Fatal(err)
	}
	mpWait(t, "connected despite the same name", func() bool { return guest.MP.Status().State == "connected" })
	names := map[string]bool{}
	for _, m := range guest.MP.Status().Members {
		names[m.Nickname] = true
	}
	if len(names) != 2 || !names["Tom_"] || !names["Tom_ 2"] {
		t.Fatalf("members %v", names)
	}
}

// 0.9.12: "Could not connect" says which part did not answer: NEXUS on the host answered but the
// game connection did not (a firewall on the session port), or the host could not be reached.
func TestMultiplayerNoAnswerExplained(t *testing.T) {
	host, key := mpApp(t)
	guest, _ := mpApp(t)
	for _, a := range []*App{host, guest} {
		a.MP.beaconPort = 24994
	}
	host.MP.targets = []string{"127.0.0.1"}
	if err := guest.MP.Scan(10 * time.Second); err != nil {
		t.Fatal(err)
	}
	if _, err := host.MP.Host(MPHostOptions{Name: "Blocked", GameKey: key, Visible: true, Nickname: "Ann1"}); err != nil {
		t.Fatal(err)
	}
	mpWait(t, "session discovered", func() bool { return len(guest.MP.Status().Discovered) == 1 })
	d := guest.MP.Status().Discovered[0]
	if ms, err := guest.MP.MeasureLatency(d.ID); err != nil {
		t.Fatalf("echo before: %d %v", ms, err)
	}
	// the game connection is blocked: the session port does not answer (here: the guest is
	// pointed at a port nobody serves), while NEXUS on the host still answers the echo
	guest.MP.mu.Lock()
	guest.MP.found[d.ID].s.Port = 25998
	guest.MP.mu.Unlock()
	if _, err := guest.MP.Join(MPJoinOptions{SessionID: d.ID, Nickname: "Bob1"}); err != nil {
		t.Fatal(err)
	}
	mpWait(t, "join failed", func() bool { return guest.MP.Status().State == "error" })
	if e := guest.MP.Status().Error; !strings.Contains(e, "answered, but the game connection") || !strings.Contains(e, "firewall") {
		t.Fatalf("blocked port: %q (host %+v)", e, host.MP.Status())
	}
	// the host is gone altogether (its NEXUS no longer answers): not reachable
	host.MP.Leave()
	if _, err := guest.MP.Join(MPJoinOptions{SessionID: d.ID, Nickname: "Bob1"}); err != nil {
		t.Fatal(err)
	}
	mpWait(t, "join failed again", func() bool {
		s := guest.MP.Status()
		return s.State == "error" && strings.Contains(s.Error, "could not be reached")
	})
	// a session typed in by address keeps the general explanation
	if _, err := guest.MP.Join(MPJoinOptions{Address: "127.0.0.1", Port: 25999, Nickname: "Bob1"}); err != nil {
		t.Fatal(err)
	}
	mpWait(t, "manual join failed", func() bool {
		s := guest.MP.Status()
		return s.State == "error" && strings.Contains(s.Error, "did not answer")
	})
}
