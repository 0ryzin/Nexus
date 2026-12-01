package main

// Discord Rich Presence (0.9.3; reworked 0.9.8). While a game runs in NEXUS, Discord shows "Playing NEXUS" with
// the game's real title and the time played; optionally "In NEXUS" while no game runs. Off by
// default; one switch turns it off entirely (the presence is cleared at once).
//
// It talks to the Discord app on this computer only (its local IPC: a named pipe on Windows, a
// socket on Linux, including Flatpak and Snap Discord on a Steam Deck), sends nothing else and
// reads nothing. It sets the presence of NEXUS's own Discord application only: Discord keeps
// detecting games started outside NEXUS by itself, and NEXUS clears its presence when the game
// ends, so nothing of it is left over another game.
//
// Discord limits (docs.discord.com, Rich Presence): the top line is the application's registered
// name (not settable); images are either one of up to 300 assets uploaded to the application or a
// public https URL, so the game's local artwork cannot be shown. NEXUS uses the asset "nexus" if
// the application has one, and text only otherwise. Updates are limited (one per 15 s here).

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"strings"
	"sync"
	"time"
)

// discordAppID: the NEXUS Discord application, set at build time (-ldflags -X) or in settings.
// An application ID is public (it is in every client that uses it); it is not a secret.
var discordAppID = "1577206099382378506" // the "NEXUS" Discord application (Tom, 1 Dec 2026)

type discordPresence struct {
	Details, State   string
	Start            int64
	Image, ImageText string // large image: an asset key or a public https URL
}

type Discord struct {
	app     *App
	mu      sync.Mutex
	conn    io.ReadWriteCloser
	connID  string
	shown   *discordPresence
	last    time.Time
	nonce   int
	failing time.Time // the last failed connection: tried again after a while
	stop    chan struct{}
	endMu   sync.Mutex // separate from mu: mu is held while talking to Discord
	ended   struct {
		title   string
		crashed bool
		at      time.Time
	}
}

// Ended: a game session ended (engine.go); a crash or failed start is shown for a short while.
func (d *Discord) Ended(title string, crashed bool) {
	d.endMu.Lock()
	d.ended.title, d.ended.crashed, d.ended.at = title, crashed, time.Now()
	d.endMu.Unlock()
	go d.Update()
}

func NewDiscord(a *App) *Discord { return &Discord{app: a, stop: make(chan struct{})} }

func (d *Discord) appID() string {
	if id := strings.TrimSpace(d.app.Settings.Get().Discord.AppID); id != "" {
		return id
	}
	if id := os.Getenv("NEXUS_DISCORD_APP_ID"); id != "" {
		return id
	}
	return discordAppID
}

// want is what should be shown now (nil: nothing).
func (d *Discord) want() *discordPresence {
	set := d.app.Settings.Get().Discord
	if set.Off || d.appID() == "" {
		return nil
	}
	if d.app.Emu != nil {
		if st := d.app.Emu.State(); st.Running && st.Title != "" {
			p := &discordPresence{Details: discordText(st.Title), State: "Playing", Start: st.Started, Image: "nexus", ImageText: "NEXUS"}
			switch {
			case st.Phase == "starting":
				p.State, p.Start = "Starting the game", 0
			case st.Suspended:
				p.State = "Paused (NEXUS Home)"
			}
			if !set.HideCover {
				if u := d.coverURL(st.GameKey); u != "" {
					p.Image, p.ImageText = u, discordText(st.Title)
				}
			}
			return p
		}
	}
	d.endMu.Lock()
	ended := d.ended
	d.endMu.Unlock()
	if ended.crashed && time.Since(ended.at) < 20*time.Second {
		return &discordPresence{Details: "In NEXUS", State: discordText(ended.title + " stopped unexpectedly"), Image: "nexus", ImageText: "NEXUS"}
	}
	if !set.HideIdle {
		return &discordPresence{Details: "In NEXUS", State: "Choosing a game", Image: "nexus", ImageText: "NEXUS"}
	}
	return nil
}

// coverURL: a public address of the game's cover Discord can load, when NEXUS knows one (the
// Nlib title database, where NEXUS's online artwork comes from); local pictures cannot be shown.
func (d *Discord) coverURL(key string) string {
	if d.app.Library == nil {
		return ""
	}
	g, ok := d.app.Library.Get(key)
	if !ok || g.TitleID == "" {
		return ""
	}
	rec, _, ok := d.app.Library.artCache().Get(g.TitleID)
	if !ok || !strings.Contains(rec.Source, "nlib") {
		return ""
	}
	base := strings.TrimRight(d.app.Settings.Get().Library.NlibURL, "/")
	if !strings.HasPrefix(base, "https://") {
		return ""
	}
	return fmt.Sprintf("%s/nx/%s/icon/512", base, strings.ToUpper(g.TitleID))
}

// discordText keeps a field within Discord's 2-128 characters.
func discordText(s string) string {
	s = strings.TrimSpace(s)
	if r := []rune(s); len(r) > 128 {
		s = string(r[:127]) + "…"
	}
	for len([]rune(s)) < 2 {
		s += " "
	}
	return s
}

// Run keeps the presence in step every few seconds until Stop.
func (d *Discord) Run() {
	t := time.NewTicker(3 * time.Second)
	defer t.Stop()
	for {
		d.Update()
		select {
		case <-t.C:
		case <-d.stop:
			d.clear()
			return
		}
	}
}

func (d *Discord) Stop() {
	select {
	case <-d.stop:
	default:
		close(d.stop)
	}
}

// Update sends the presence when it changed (at most every 15 s, except clearing, at once).
func (d *Discord) Update() {
	w := d.want()
	d.mu.Lock()
	defer d.mu.Unlock()
	if samePresence(w, d.shown) {
		return
	}
	if w == nil {
		d.clearLocked()
		return
	}
	// Discord's rate limit (about 5 updates per 20 s): a changed state waits for the next tick,
	// but another game (a new title line) is shown at once so switching games never lags.
	if time.Since(d.last) < 15*time.Second && d.shown != nil && d.shown.Details == w.Details {
		return
	}
	if err := d.sendLocked(w); err != nil {
		d.closeLocked()
		return
	}
	d.shown, d.last = w, time.Now()
}

func samePresence(a, b *discordPresence) bool {
	if a == nil || b == nil {
		return a == b
	}
	return *a == *b
}

func (d *Discord) clear() {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.clearLocked()
}

// clearLocked removes NEXUS's presence and closes the connection: with no connection Discord
// shows nothing of NEXUS's application.
func (d *Discord) clearLocked() {
	if d.conn != nil && d.shown != nil {
		_ = d.frame(1, map[string]any{"cmd": "SET_ACTIVITY", "args": map[string]any{"pid": os.Getpid()}, "nonce": d.nextNonce()})
	}
	d.shown = nil
	d.closeLocked()
}

func (d *Discord) closeLocked() {
	if d.conn != nil {
		_ = d.conn.Close()
		d.conn = nil
	}
}

func (d *Discord) nextNonce() string { d.nonce++; return fmt.Sprintf("nexus-%d", d.nonce) }

func (d *Discord) sendLocked(p *discordPresence) error {
	id := d.appID()
	if d.conn != nil && d.connID != id {
		d.closeLocked()
	}
	if d.conn == nil {
		if time.Since(d.failing) < 30*time.Second {
			return errors.New("discord not reachable")
		}
		c, err := dialDiscord()
		if err != nil {
			d.failing = time.Now()
			return err
		}
		d.conn, d.connID = c, id
		if err := d.frame(0, map[string]any{"v": 1, "client_id": id}); err != nil {
			d.failing = time.Now()
			return err
		}
		if _, _, err := d.read(); err != nil { // READY (or an error for a wrong ID)
			d.failing = time.Now()
			return err
		}
		d.app.Log.Printf("discord: connected")
	}
	img, txt := p.Image, p.ImageText
	if img == "" {
		img, txt = "nexus", "NEXUS"
	}
	assets := map[string]any{"large_image": img, "large_text": txt}
	if img != "nexus" {
		assets["small_image"], assets["small_text"] = "nexus", "NEXUS"
	}
	act := map[string]any{"details": p.Details, "assets": assets}
	if p.State != "" {
		act["state"] = p.State
	}
	if p.Start > 0 {
		act["timestamps"] = map[string]any{"start": p.Start}
	}
	if err := d.frame(1, map[string]any{"cmd": "SET_ACTIVITY", "args": map[string]any{"pid": os.Getpid(), "activity": act}, "nonce": d.nextNonce()}); err != nil {
		return err
	}
	_, body, err := d.read()
	if err != nil {
		return err
	}
	var r struct {
		Evt  string `json:"evt"`
		Data struct {
			Message string `json:"message"`
		} `json:"data"`
	}
	if json.Unmarshal(body, &r) == nil && r.Evt == "ERROR" {
		d.app.Log.Printf("discord: presence not accepted: %s", r.Data.Message)
		return errors.New(r.Data.Message)
	}
	return nil
}

// frame: Discord IPC framing, opcode and length (little-endian uint32) then JSON.
func (d *Discord) frame(op uint32, v any) error {
	b, err := json.Marshal(v)
	if err != nil {
		return err
	}
	var buf bytes.Buffer
	_ = binary.Write(&buf, binary.LittleEndian, op)
	_ = binary.Write(&buf, binary.LittleEndian, uint32(len(b)))
	buf.Write(b)
	_, err = d.conn.Write(buf.Bytes())
	return err
}

func (d *Discord) read() (uint32, []byte, error) {
	if dl, ok := d.conn.(interface{ SetReadDeadline(time.Time) error }); ok {
		_ = dl.SetReadDeadline(time.Now().Add(5 * time.Second))
	}
	var h [8]byte
	if _, err := io.ReadFull(d.conn, h[:]); err != nil {
		return 0, nil, err
	}
	n := binary.LittleEndian.Uint32(h[4:])
	if n > 1<<20 {
		return 0, nil, errors.New("discord: oversized message")
	}
	body := make([]byte, n)
	if _, err := io.ReadFull(d.conn, body); err != nil {
		return 0, nil, err
	}
	op := binary.LittleEndian.Uint32(h[:4])
	if op == 2 { // CLOSE: a wrong application ID, for example
		return op, body, fmt.Errorf("discord closed the connection: %s", body)
	}
	return op, body, nil
}
