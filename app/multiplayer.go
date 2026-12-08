package main

// NEXUS Multiplayer (0.9.10, docs/MULTIPLAYER.md).
//
// Every player runs the game on their own PC through their own NEXUS; only the game's
// local-wireless and socket traffic travels, through a network room of the NEXUS Engine (engine
// patch 0068: Lichii's room protocol). This file is NEXUS's own layer on top of that room:
//
//   - sessions: a host opens one (name, game, players, optional password) and the others find
//     or are invited to it;
//   - local discovery: while a host is visible, a small UDP "beacon" tells the local network
//     the session exists (never the password); another NEXUS finds it only while its
//     Multiplayer screen is open;
//   - remote joining: an invite code (the host's address, port and game), or a manual address;
//     the host's public address can be looked up with STUN, only when the user allows it;
//   - checks before joining: the game is installed here and has the same version;
//   - connection state, latency, and a few automatic reconnect attempts.
//
// Nothing here trusts the network: beacons and invite codes are size-limited, validated and
// sanitised, a source is rate limited, and the address a session is joined at is the packet's
// source address, never one written inside it. The password only ever goes to the engine's room.

import (
	"crypto/rand"
	"encoding/base32"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode"
)

const (
	mpMagic         = "NXMP"
	mpProtocol      = 1
	mpDefaultPort   = 24872 // the engine room's default UDP port
	mpBeaconPort    = 24881 // discovery beacons and latency echo (UDP)
	mpBeaconMax     = 1024
	mpBeaconEvery   = 2 * time.Second
	mpBeaconTTL     = 8 * time.Second
	mpMaxSessions   = 64
	mpInvitePrefix  = "NXMP1-"
	mpInviteMax     = 600
	mpJoinTimeout   = 15 * time.Second
	mpReconnectMax  = 3
	mpReconnectWait = 3 * time.Second
)

// MPSettings: what the person chose for multiplayer (never a password).
type MPSettings struct {
	Nickname    string    `json:"nickname,omitempty"` // "" = the current user's name
	Port        int       `json:"port"`               // the session's UDP port (hosting)
	STUN        bool      `json:"stun"`               // allow the public-address lookup (a third-party server sees this PC's address)
	STUNServer  string    `json:"stunServer"`
	Relays      []MPRelay `json:"relays,omitempty"` // servers of the person's own (or a friend's) that host a room all join
	AutoRecover bool      `json:"autoReconnect"`
}

// MPRelay is a room server the person runs or was given; NEXUS neither ships nor pays for any.
type MPRelay struct {
	Name    string `json:"name"`
	Address string `json:"address"`
	Port    int    `json:"port"`
}

// MPSession is a session as found on the network or in an invite.
type MPSession struct {
	ID      string `json:"id"`
	Name    string `json:"name"`
	Host    string `json:"host"`
	Title   string `json:"title"`
	TitleID string `json:"titleId"`
	Version string `json:"version"`
	Players int    `json:"players"`
	Max     int    `json:"max"`
	Locked  bool   `json:"locked"`
	Address string `json:"address"` // the beacon's source address / the invite's host
	Port    int    `json:"port"`
	Nexus   string `json:"nexus"`
	Seen    int64  `json:"seen,omitempty"`
	// filled in for this PC
	Compat    string `json:"compat"` // ok | missing | version | unknown
	CompatMsg string `json:"compatMsg,omitempty"`
	GameKey   string `json:"gameKey,omitempty"`
	LatencyMs int    `json:"latencyMs"` // -1 = not measured
	Quality   string `json:"quality,omitempty"`
}

type mpBeacon struct {
	M       string `json:"m"`
	V       int    `json:"v"`
	ID      string `json:"id"`
	Name    string `json:"name"`
	Host    string `json:"host"`
	Title   string `json:"title"`
	TitleID string `json:"tid"`
	Version string `json:"gv"`
	Players int    `json:"n"`
	Max     int    `json:"max"`
	Locked  bool   `json:"lock"`
	Port    int    `json:"port"`
	Nexus   string `json:"nexus"`
}

// MPHostOptions / MPJoinOptions are what the interface sends.
type MPHostOptions struct {
	Name     string `json:"name"`
	GameKey  string `json:"gameKey"`
	Password string `json:"password"`
	Max      int    `json:"max"`
	Visible  bool   `json:"visible"` // announce it on the local network
	Nickname string `json:"nickname"`
}

type MPJoinOptions struct {
	SessionID string `json:"sessionId"` // a discovered session, or
	Invite    string `json:"invite"`    // an invite code, or
	Address   string `json:"address"`   // an address typed in
	Port      int    `json:"port"`
	Password  string `json:"password"`
	Nickname  string `json:"nickname"`
}

// MPStatus is what the interface shows.
type MPStatus struct {
	Role       string      `json:"role"`  // none | host | guest
	State      string      `json:"state"` // idle | joining | connected | reconnecting | error
	Error      string      `json:"error,omitempty"`
	Session    *MPSession  `json:"session,omitempty"`
	Members    []MPMember  `json:"members"`
	Engine     bool        `json:"engine"` // this engine build has rooms
	Invite     string      `json:"invite,omitempty"`
	Public     string      `json:"public,omitempty"` // the public address found with STUN
	Scanning   bool        `json:"scanning"`
	Discovered []MPSession `json:"discovered"`
	Settings   MPSettings  `json:"settings"`
}

type MPMember struct {
	Nickname string `json:"nickname"`
	Player   int    `json:"player"` // 1 = the host
	Game     string `json:"game,omitempty"`
	Playing  bool   `json:"playing"`
	You      bool   `json:"you"`
}

// Multiplayer is the session manager.
type Multiplayer struct {
	app *App
	mu  sync.Mutex

	settings MPSettings
	// ports (tests use others)
	beaconPort int      // echo uses beaconPort+1
	targets    []string // beacon destinations ("" = every interface's broadcast address)

	role      string
	state     string
	errText   string
	session   *MPSession // the one hosted or joined
	selfID    string
	lastJoin  *joinRequest // kept in memory only, for reconnecting
	reconns   int
	scanUntil time.Time
	found     map[string]*foundSession
	public    string

	listener *net.UDPConn
	stopBeac chan struct{}
	stopMon  chan struct{}
	rate     map[string]*rateWindow
}

type joinRequest struct {
	nick, addr, password string
	port                 int
	sessionID, title     string
	nameTry              int // how many times the nickname was changed because the room said it was taken
}

type foundSession struct {
	s    MPSession
	seen time.Time
}

type rateWindow struct {
	start time.Time
	n     int
}

func newMultiplayer(a *App) *Multiplayer {
	m := &Multiplayer{app: a, beaconPort: mpBeaconPort, found: map[string]*foundSession{}, rate: map[string]*rateWindow{}, state: "idle", role: "none"}
	m.settings = MPSettings{Port: mpDefaultPort, STUNServer: "stun.l.google.com:19302", AutoRecover: true}
	var b [8]byte
	_, _ = rand.Read(b[:])
	m.selfID = hex.EncodeToString(b[:])
	m.load()
	return m
}

func (m *Multiplayer) path() string { return filepath.Join(m.app.Paths.Settings, "multiplayer.json") }

func (m *Multiplayer) load() {
	b, err := os.ReadFile(m.path())
	if err != nil {
		return
	}
	var s MPSettings
	if json.Unmarshal(b, &s) == nil {
		m.settings = m.cleanSettings(s)
	}
}

func (m *Multiplayer) cleanSettings(s MPSettings) MPSettings {
	if s.Port < 1024 || s.Port > 65535 {
		s.Port = mpDefaultPort
	}
	s.Nickname = cleanLabel(s.Nickname, 32)
	s.STUNServer = strings.TrimSpace(s.STUNServer)
	if s.STUNServer == "" || validHostPort(s.STUNServer) != nil {
		s.STUNServer = "stun.l.google.com:19302"
	}
	var rel []MPRelay
	for _, r := range s.Relays {
		r.Name = cleanLabel(r.Name, 40)
		if r.Name == "" || validHost(r.Address) != nil || r.Port < 1 || r.Port > 65535 || len(rel) >= 10 {
			continue
		}
		rel = append(rel, r)
	}
	s.Relays = rel
	return s
}

// Settings / SetSettings: the person's multiplayer choices (saved).
func (m *Multiplayer) Settings() MPSettings {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.settings
}

func (m *Multiplayer) SetSettings(s MPSettings) (MPSettings, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.role != "none" {
		return m.settings, errors.New("Leave the session first: the settings change its port and name.")
	}
	m.settings = m.cleanSettings(s)
	b, _ := json.MarshalIndent(m.settings, "", " ")
	_ = os.MkdirAll(filepath.Dir(m.path()), 0o755)
	return m.settings, os.WriteFile(m.path(), b, 0o644)
}

// ---------- validation helpers

// cleanLabel keeps plain, bounded text: no control characters, collapsed spaces.
func cleanLabel(s string, max int) string {
	var b strings.Builder
	for _, r := range s {
		if unicode.IsControl(r) || r == ' ' || r == ' ' {
			continue
		}
		b.WriteRune(r)
	}
	out := strings.Join(strings.Fields(b.String()), " ")
	if r := []rune(out); len(r) > max {
		out = string(r[:max])
	}
	return out
}

func validHost(h string) error {
	if h == "" || len(h) > 253 {
		return errors.New("The address is empty or too long.")
	}
	if ip := net.ParseIP(h); ip != nil {
		return nil
	}
	for _, c := range h {
		if !(c == '-' || c == '.' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
			return errors.New("The address has characters an address cannot have.")
		}
	}
	if strings.HasPrefix(h, ".") || strings.HasSuffix(h, "..") {
		return errors.New("The address is not valid.")
	}
	return nil
}

func validHostPort(hp string) error {
	h, p, err := net.SplitHostPort(hp)
	if err != nil {
		return err
	}
	if n, err := strconv.Atoi(p); err != nil || n < 1 || n > 65535 {
		return errors.New("The port is not valid.")
	}
	return validHost(h)
}

// ---------- compatibility

// compat says whether this PC can play a session's game: installed, and the same version.
func (m *Multiplayer) compat(s *MPSession) {
	s.Compat, s.CompatMsg, s.GameKey = "unknown", "", ""
	if s.TitleID == "" {
		s.CompatMsg = "The host did not say which game."
		return
	}
	g := m.app.Library.ByTitleID(baseTitleOf(s.TitleID))
	if g == nil {
		s.Compat, s.CompatMsg = "missing", "You do not have "+firstNonEmpty(s.Title, "this game")+" in your library. Everyone needs their own copy."
		return
	}
	s.GameKey = g.Key
	if s.Version != "" && g.Version != "" && s.Version != g.Version {
		s.Compat = "version"
		s.CompatMsg = fmt.Sprintf("Your copy is version %s and the host's is %s. Everyone needs the same version.", g.Version, s.Version)
		return
	}
	s.Compat = "ok"
	if !g.LocalWireless {
		s.CompatMsg = "This game does not say it supports local wireless play: it may not use the session."
	}
}

func qualityFor(ms int) string {
	switch {
	case ms < 0:
		return ""
	case ms < 30:
		return "Excellent"
	case ms < 80:
		return "Good"
	case ms < 150:
		return "Fair"
	}
	return "Poor"
}

// ---------- invite codes

type mpInvite struct {
	V       int    `json:"v"`
	Name    string `json:"n"`
	Address string `json:"a"`
	Port    int    `json:"p"`
	Title   string `json:"t,omitempty"`
	TitleID string `json:"i,omitempty"`
	Version string `json:"g,omitempty"`
	Locked  bool   `json:"l,omitempty"`
	Expires int64  `json:"x,omitempty"`
}

var b32 = base32.StdEncoding.WithPadding(base32.NoPadding)

// EncodeInvite makes the text a host sends to a friend. It holds no password.
func EncodeInvite(s MPSession, expires time.Time) string {
	iv := mpInvite{V: mpProtocol, Name: s.Name, Address: s.Address, Port: s.Port, Title: s.Title, TitleID: s.TitleID, Version: s.Version, Locked: s.Locked}
	if !expires.IsZero() {
		iv.Expires = expires.Unix()
	}
	b, _ := json.Marshal(iv)
	return mpInvitePrefix + b32.EncodeToString(b)
}

// ParseInvite checks an invite code and returns the session in it.
func ParseInvite(code string, now time.Time) (MPSession, error) {
	code = strings.Map(func(r rune) rune {
		if unicode.IsSpace(r) {
			return -1
		}
		return r
	}, code)
	if len(code) > mpInviteMax || !strings.HasPrefix(code, mpInvitePrefix) {
		return MPSession{}, errors.New("This is not a NEXUS invite code.")
	}
	raw, err := b32.DecodeString(strings.ToUpper(strings.TrimPrefix(code, mpInvitePrefix)))
	if err != nil || len(raw) > 450 {
		return MPSession{}, errors.New("This invite code is damaged. Ask for it again.")
	}
	var iv mpInvite
	if err := json.Unmarshal(raw, &iv); err != nil || iv.V != mpProtocol {
		return MPSession{}, errors.New("This invite code is from a different NEXUS version or is damaged.")
	}
	if iv.Expires != 0 && now.Unix() > iv.Expires {
		return MPSession{}, errors.New("This invite has expired. Ask for a new one.")
	}
	if err := validHost(iv.Address); err != nil || iv.Port < 1 || iv.Port > 65535 {
		return MPSession{}, errors.New("This invite code has no usable address.")
	}
	if len(iv.TitleID) > 16 || (iv.TitleID != "" && strings.Trim(strings.ToUpper(iv.TitleID), "0123456789ABCDEF") != "") {
		return MPSession{}, errors.New("This invite code names a game that is not valid.")
	}
	return MPSession{ID: "invite", Name: cleanLabel(iv.Name, 60), Address: iv.Address, Port: iv.Port, Title: cleanLabel(iv.Title, 100),
		TitleID: strings.ToUpper(iv.TitleID), Version: cleanLabel(iv.Version, 32), Locked: iv.Locked, LatencyMs: -1}, nil
}

// ---------- the engine's room

func (m *Multiplayer) roomHost() (RoomHost, error) {
	h, err := m.app.Emu.Host()
	if err != nil {
		return nil, err
	}
	rh, ok := h.(RoomHost)
	if !ok {
		return nil, errors.New("This engine build has no multiplayer. Update the NEXUS Engine.")
	}
	return rh, nil
}

func roomResultError(r int) error {
	switch r {
	case 0:
		return nil
	case -1:
		return errors.New("A session is already open. Leave it first.")
	case -2:
		return errors.New("The session details are not valid.")
	case -3:
		return errors.New("The session could not be opened. Its port may be in use by another program.")
	case -4:
		return errors.New("This engine build has no multiplayer. Update the NEXUS Engine.")
	}
	return errors.New("The engine refused the session.")
}

// roomNickname makes a name the engine's room accepts. The room allows only 4-20 characters of
// letters, digits, space, dot, underscore and hyphen, and answers anything else (a short name like
// "Tom", an accent, an emoji) with its "name already used" error: that is what 0.9.10 showed as
// "Someone ... already uses that name" although nobody did.
func roomNickname(s string) string {
	var b strings.Builder
	for _, r := range s {
		switch {
		case r >= 'a' && r <= 'z', r >= 'A' && r <= 'Z', r >= '0' && r <= '9', r == '.', r == '_', r == '-', r == ' ':
			b.WriteRune(r)
		default:
			if rs := []rune(strings.TrimSpace(foldASCII(r))); len(rs) > 0 {
				b.WriteString(string(rs))
			}
		}
	}
	out := strings.TrimSpace(strings.Join(strings.Fields(b.String()), " "))
	if len(out) > 20 {
		out = strings.TrimSpace(out[:20])
	}
	if out == "" {
		out = "Player"
	}
	for len(out) < 4 {
		out += "_"
	}
	return out
}

// foldASCII maps the common accented letters to plain ones; anything else is dropped.
func foldASCII(r rune) string {
	const from = "àáâãäåèéêëìíîïòóôõöùúûüýÿñçÀÁÂÃÄÅÈÉÊËÌÍÎÏÒÓÔÕÖÙÚÛÜÝÑÇ"
	const to = "aaaaaaeeeeiiiiooooouuuuyyncAAAAAAEEEEIIIIOOOOOUUUUYNC"
	fr, tr := []rune(from), []rune(to)
	for i, c := range fr {
		if c == r {
			return string(tr[i])
		}
	}
	return ""
}

// suffixedNick returns the nickname with " 2", " 3"... added, still within the room's 20 characters.
func suffixedNick(nick string, n int) string {
	suf := " " + itoa(n)
	if len(nick)+len(suf) > 20 {
		nick = strings.TrimSpace(nick[:20-len(suf)])
	}
	return nick + suf
}

func (m *Multiplayer) nickname(opt string) string {
	return roomNickname(m.rawNickname(opt))
}

func (m *Multiplayer) rawNickname(opt string) string {
	if n := cleanLabel(opt, 32); n != "" {
		return n
	}
	if n := cleanLabel(m.settings.Nickname, 32); n != "" {
		return n
	}
	return "Player"
}

// Host opens a session.
func (m *Multiplayer) Host(o MPHostOptions) (MPStatus, error) {
	m.mu.Lock()
	if m.role != "none" {
		m.mu.Unlock()
		return MPStatus{}, errors.New("A session is already open. Leave it first.")
	}
	name := cleanLabel(o.Name, 60)
	if name == "" {
		m.mu.Unlock()
		return MPStatus{}, errors.New("Give the session a name.")
	}
	if len(o.Password) > 64 {
		m.mu.Unlock()
		return MPStatus{}, errors.New("The password is too long (64 characters at most).")
	}
	g, ok := m.app.Library.Get(o.GameKey)
	if !ok || g.TitleID == "" {
		m.mu.Unlock()
		return MPStatus{}, errors.New("Choose a game from your library.")
	}
	max := o.Max
	if max < 2 || max > 8 {
		max = 4
	}
	rh, err := m.roomHost()
	if err != nil {
		m.mu.Unlock()
		return MPStatus{}, err
	}
	nick := m.nickname(o.Nickname)
	port := m.settings.Port
	req := RoomRequest{Action: "host", Name: name, Nickname: nick, Port: port, Password: o.Password, MaxMembers: max,
		Game: &RoomGameInfo{Name: g.Title, ID: strings.ToLower(g.TitleID), Version: g.Version}}
	if err := roomResultError(rh.Room(req)); err != nil {
		m.mu.Unlock()
		return MPStatus{}, err
	}
	m.role, m.state, m.errText, m.reconns = "host", "connected", "", 0
	m.session = &MPSession{ID: m.selfID, Name: name, Host: nick, Title: g.Title, TitleID: g.TitleID, Version: g.Version, Players: 1, Max: max,
		Locked: o.Password != "", Port: port, Nexus: AppVersion, LatencyMs: 0, Compat: "ok", GameKey: g.Key}
	m.startMonitorLocked()
	if o.Visible {
		m.startBeaconLocked()
	}
	m.mu.Unlock()
	m.app.Log.Printf("multiplayer: hosting %q (%s) for up to %d players on port %d%s", name, g.Title, max, port, map[bool]string{true: ", visible on the local network", false: ", not announced"}[o.Visible])
	return m.Status(), nil
}

// Join joins a discovered session, an invite or an address.
func (m *Multiplayer) Join(o MPJoinOptions) (MPStatus, error) {
	m.mu.Lock()
	if m.role != "none" {
		m.mu.Unlock()
		return MPStatus{}, errors.New("A session is already open. Leave it first.")
	}
	var s MPSession
	switch {
	case o.SessionID != "":
		f := m.found[o.SessionID]
		if f == nil || time.Since(f.seen) > mpBeaconTTL*2 {
			m.mu.Unlock()
			return MPStatus{}, errors.New("That session is no longer there. Scan again.")
		}
		s = f.s
	case o.Invite != "":
		var err error
		if s, err = ParseInvite(o.Invite, time.Now()); err != nil {
			m.mu.Unlock()
			return MPStatus{}, err
		}
	default:
		addr := strings.TrimSpace(o.Address)
		if h, p, err := net.SplitHostPort(addr); err == nil { // "host:port" typed in one box
			addr = h
			if n, err := strconv.Atoi(p); err == nil && o.Port == 0 {
				o.Port = n
			}
		}
		if err := validHost(addr); err != nil {
			m.mu.Unlock()
			return MPStatus{}, err
		}
		if o.Port == 0 {
			o.Port = mpDefaultPort
		}
		if o.Port < 1 || o.Port > 65535 {
			m.mu.Unlock()
			return MPStatus{}, errors.New("The port is not valid.")
		}
		s = MPSession{ID: "manual", Name: addr, Address: addr, Port: o.Port, LatencyMs: -1}
	}
	if len(o.Password) > 64 {
		m.mu.Unlock()
		return MPStatus{}, errors.New("The password is too long (64 characters at most).")
	}
	m.compat(&s)
	if s.Compat == "missing" || s.Compat == "version" {
		m.mu.Unlock()
		return MPStatus{}, errors.New(s.CompatMsg)
	}
	if s.Locked && o.Password == "" {
		m.mu.Unlock()
		return MPStatus{}, errors.New("This session needs a password.")
	}
	rh, err := m.roomHost()
	if err != nil {
		m.mu.Unlock()
		return MPStatus{}, err
	}
	nick := m.nickname(o.Nickname)
	jr := &joinRequest{nick: nick, addr: s.Address, port: s.Port, password: o.Password, sessionID: s.ID, title: s.Title}
	if err := roomResultError(rh.Room(RoomRequest{Action: "join", Nickname: nick, Address: s.Address, Port: s.Port, Password: o.Password})); err != nil {
		m.mu.Unlock()
		return MPStatus{}, err
	}
	m.role, m.state, m.errText, m.reconns, m.lastJoin = "guest", "joining", "", 0, jr
	sc := s
	m.session = &sc
	m.startMonitorLocked()
	m.mu.Unlock()
	m.app.Log.Printf("multiplayer: joining %s:%d as %q", s.Address, s.Port, nick)
	return m.Status(), nil
}

// Leave leaves (a guest) or closes (a host) the session.
func (m *Multiplayer) Leave() MPStatus {
	m.mu.Lock()
	if rh, err := m.roomHost(); err == nil && m.role != "none" {
		rh.Room(RoomRequest{Action: "close"})
	}
	m.resetLocked("")
	m.mu.Unlock()
	return m.Status()
}

func (m *Multiplayer) resetLocked(errText string) {
	m.stopBeaconLocked()
	m.stopMonitorLocked()
	m.role, m.state, m.errText, m.session, m.lastJoin, m.reconns = "none", "idle", errText, nil, nil, 0
	if errText != "" {
		m.state = "error"
	}
}

// ---------- following the room (connection state, reconnecting)

func (m *Multiplayer) startMonitorLocked() {
	m.stopMonitorLocked()
	stop := make(chan struct{})
	m.stopMon = stop
	go m.monitor(stop)
}

func (m *Multiplayer) stopMonitorLocked() {
	if m.stopMon != nil {
		close(m.stopMon)
		m.stopMon = nil
	}
}

func (m *Multiplayer) monitor(stop chan struct{}) {
	t := time.NewTicker(400 * time.Millisecond)
	defer t.Stop()
	joinStart := time.Now()
	for {
		select {
		case <-stop:
			return
		case <-t.C:
		}
		m.mu.Lock()
		rh, err := m.roomHost()
		if err != nil || m.role == "none" {
			m.mu.Unlock()
			continue
		}
		st := rh.RoomStatus()
		switch {
		case m.role == "guest" && m.state == "joining":
			switch {
			case st.State == "joined":
				m.state = "connected"
				m.app.Log.Printf("multiplayer: joined %q", m.session.Name)
			case st.Error == "name-taken" && m.lastJoin != nil && m.lastJoin.nameTry < 3:
				// the nickname is valid (roomNickname) so somebody really has it: try " 2", " 3"
				m.lastJoin.nameTry++
				m.lastJoin.nick = suffixedNick(roomNickname(m.lastJoin.nick), m.lastJoin.nameTry+1)
				m.app.Log.Printf("multiplayer: the nickname is taken in that session, trying %q", m.lastJoin.nick)
				rh.Room(RoomRequest{Action: "leave"})
				rh.Room(RoomRequest{Action: "join", Nickname: m.lastJoin.nick, Address: m.lastJoin.addr, Port: m.lastJoin.port, Password: m.lastJoin.password})
				joinStart = time.Now()
			case st.Error == "no-answer" || st.Error == "" && time.Since(joinStart) > mpJoinTimeout:
				// say which part did not answer (0.9.12): NEXUS on the host (the echo) or only
				// the game connection. The check runs without the lock.
				sess := m.session
				m.mu.Unlock()
				why := m.diagnoseNoAnswer(sess)
				m.mu.Lock()
				if m.role == "guest" && m.state == "joining" {
					m.failLocked(rh, "no-answer")
					if why != "" {
						m.errText = why
					}
				}
			case st.Error != "":
				m.failLocked(rh, st.Error)
			}
		case m.state == "connected" && st.State != "joined":
			code := firstNonEmpty(st.Error, "lost-connection")
			if m.role == "guest" && m.settings.AutoRecover && m.lastJoin != nil && m.reconns < mpReconnectMax && (code == "lost-connection") {
				m.state = "reconnecting"
				m.reconns++
				jr := *m.lastJoin
				m.mu.Unlock()
				m.app.Log.Printf("multiplayer: connection lost, reconnecting (%d of %d)", m.reconnectsNow(), mpReconnectMax)
				time.Sleep(mpReconnectWait)
				m.mu.Lock()
				if m.role != "none" && m.state == "reconnecting" {
					rh.Room(RoomRequest{Action: "leave"})
					if r := rh.Room(RoomRequest{Action: "join", Nickname: jr.nick, Address: jr.addr, Port: jr.port, Password: jr.password}); r != 0 {
						m.failLocked(rh, "lost-connection")
					} else {
						m.state = "joining"
						joinStart = time.Now()
					}
				}
			} else {
				m.failLocked(rh, code)
			}
		}
		m.mu.Unlock()
	}
}

func (m *Multiplayer) reconnectsNow() int {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.reconns
}

// diagnoseNoAnswer explains a join that got no answer. A session found on the local network
// came with its host's echo running: if NEXUS on the host answers the echo but the game
// connection did not, the session port is blocked or the session closed; if nothing answers, the
// host cannot be reached from here. Sessions joined by address or invite have no echo to ask.
func (m *Multiplayer) diagnoseNoAnswer(s *MPSession) string {
	if s == nil || s.ID == "manual" || s.ID == "" {
		return ""
	}
	m.mu.Lock()
	_, discovered := m.found[s.ID]
	port := m.beaconPort + 1
	m.mu.Unlock()
	if !discovered {
		return ""
	}
	if _, err := Ping(s.Address, port, 900*time.Millisecond); err == nil {
		return fmt.Sprintf("NEXUS on %s answered, but the game connection (UDP port %d) did not. Usually the host's firewall blocks the NEXUS Engine: on the host, allow it through the firewall for private networks (Windows asks the first time a session is opened), or check that the session is still open.", s.Address, s.Port)
	}
	return fmt.Sprintf("The host at %s could not be reached. Check that both devices are on the same network (guest Wi-Fi and some routers keep devices apart) and that the host's firewall allows NEXUS.", s.Address)
}

// failLocked ends the session with the reason in words (the monitor holds m.mu).
func (m *Multiplayer) failLocked(rh RoomHost, code string) {
	rh.Room(RoomRequest{Action: "close"})
	text := roomErrorText(code)
	if text == "" {
		text = "The connection failed."
	}
	m.app.Log.Printf("multiplayer: session ended (%s)", code)
	m.stopBeaconLocked()
	m.role, m.state, m.errText, m.lastJoin = "none", "error", text, nil
	m.session = nil
	if m.stopMon != nil {
		// the monitor goroutine ends by itself: it is the caller
		close(m.stopMon)
		m.stopMon = nil
	}
}

// ---------- status

// Status is everything the interface needs.
func (m *Multiplayer) Status() MPStatus {
	m.mu.Lock()
	defer m.mu.Unlock()
	st := MPStatus{Role: m.role, State: m.state, Error: m.errText, Members: []MPMember{}, Settings: m.settings, Scanning: time.Now().Before(m.scanUntil), Public: m.public, Discovered: []MPSession{}}
	if rh, err := m.roomHost(); err == nil {
		st.Engine = true
		if m.role != "none" {
			rs := rh.RoomStatus()
			me := m.nickname("")
			if m.lastJoin != nil {
				me = m.lastJoin.nick
			} else if m.session != nil && m.role == "host" {
				me = m.session.Host
			}
			for i, mem := range rs.Members {
				st.Members = append(st.Members, MPMember{Nickname: mem.Nickname, Player: i + 1, Game: mem.Game.Name, Playing: mem.Game.Name != "", You: mem.Nickname == me})
			}
			if m.session != nil {
				s := *m.session
				if rs.Room != nil {
					s.Players, s.Max = len(rs.Members), rs.Room.Slots
					if rs.Room.Name != "" {
						s.Name = rs.Room.Name
					}
					// the room announces the game's name only; the title ID and version come from the
					// members who started the game, and what the beacon or invite said stays otherwise
					if s.Title == "" {
						s.Title = rs.Room.Game.Name
					}
					for _, mem := range rs.Members {
						if id := strings.ToUpper(strings.TrimLeft(mem.Game.ID, "0")); id != "" {
							s.TitleID, s.Version = strings.ToUpper(mem.Game.ID), firstNonEmpty(mem.Game.Version, s.Version)
							break
						}
					}
				}
				m.compat(&s)
				s.Quality = qualityFor(s.LatencyMs)
				st.Session = &s
			}
		}
	}
	if m.role == "host" && m.session != nil && m.session.Address == "" {
		st.Invite = ""
	}
	for _, f := range m.found {
		if time.Since(f.seen) <= mpBeaconTTL {
			s := f.s
			m.compat(&s)
			s.Quality = qualityFor(s.LatencyMs)
			st.Discovered = append(st.Discovered, s)
		}
	}
	sort.Slice(st.Discovered, func(i, j int) bool { return st.Discovered[i].Name < st.Discovered[j].Name })
	return st
}

// MakeInvite: the invite code for the open session. The address is the one the friend can reach:
// a typed public address, or the STUN result if the person allowed it.
func (m *Multiplayer) MakeInvite(address string, expires time.Duration) (string, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.role != "host" || m.session == nil {
		return "", errors.New("Open a session first.")
	}
	address = strings.TrimSpace(address)
	if address == "" {
		address = m.public
	}
	if h, _, err := net.SplitHostPort(address); err == nil {
		address = h
	}
	if err := validHost(address); err != nil {
		return "", errors.New("Enter the address your friend can reach you at (your public address), or look it up first.")
	}
	s := *m.session
	s.Address = address
	var exp time.Time
	if expires > 0 {
		exp = time.Now().Add(expires)
	}
	return EncodeInvite(s, exp), nil
}

// compatPublic is compat for callers that do not hold the lock.
func (m *Multiplayer) compatPublic(s *MPSession) {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.compat(s)
}
