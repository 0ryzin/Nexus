package main

// Controller management: NEXUS remembers every game controller that has been connected (by its
// serial number when the controller reports one, otherwise by its model GUID and position), with
// a name, its type and an optional button layout of its own. Each NEXUS user chooses which
// controllers they play with, in player order (player 1 first); with nothing chosen, the first
// connected controller is player 1, as before.
//
// Detection goes through the NEXUS engine (SDL, the same layer that drives controllers in games),
// so what NEXUS lists is exactly what a game can use.

import (
	"errors"
	"fmt"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"sync"
	"time"
)

// dedupePads removes second copies of one physical controller (NEXUS 0.9.9). On Windows every
// Xbox controller is an XInput device ("XInput#n"); an older engine also listed it through
// Windows.Gaming.Input or raw input as a Microsoft device with its own GUID ("Xbox Series X
// Controller" next to "Xbox 360 Controller"). Such a copy is dropped for each XInput device. Two
// real controllers of the same model stay two: each has its own XInput slot. Other platforms
// list each device once and are left as they are.
func dedupePads(pads []PadInfo, goos string) []PadInfo {
	if goos != "windows" {
		return pads
	}
	xinput := 0
	for _, p := range pads {
		if strings.HasPrefix(strings.ToLower(p.Path), "xinput") {
			xinput++
		}
	}
	if xinput == 0 {
		return pads
	}
	out := make([]PadInfo, 0, len(pads))
	for _, p := range pads {
		if xinput > 0 && p.Vendor == 0x045e && !strings.HasPrefix(strings.ToLower(p.Path), "xinput") {
			xinput--
			continue
		}
		out = append(out, p)
	}
	return out
}

type KnownPad struct {
	Key       string      `json:"key"`
	GUID      string      `json:"guid"`
	Port      int         `json:"port"`
	Serial    string      `json:"serial,omitempty"`
	Path      string      `json:"path,omitempty"`
	Name      string      `json:"name"`
	Nickname  string      `json:"nickname,omitempty"`
	Type      string      `json:"type"`
	Vendor    int         `json:"vendor"`
	Product   int         `json:"product"`
	FirstSeen int64       `json:"firstSeen"`
	LastSeen  int64       `json:"lastSeen"`
	Layout    *GameLayout `json:"layout,omitempty"` // this controller's own layout (player 1)
	Feel      *PadFeel    `json:"feel,omitempty"`   // dead zones, calibration, triggers, vibration (padfeel.go)
}

type PadView struct {
	KnownPad
	Label     string `json:"label"` // the model in words (padmodels.go)
	Model     string `json:"model"`
	Family    string `json:"family"`    // button prompts: xbox | playstation | nintendo | steam | generic
	Connected bool   `json:"connected"` // connected now
	Player    int    `json:"player"`    // 1… in the user's order, 0 = not chosen
}

type controllerDoc struct {
	Known    map[string]*KnownPad `json:"known"`
	Profiles map[string][]string  `json:"profiles"` // user ID -> controller keys in player order
}

type ControllerStore struct {
	app  *App
	path string
	mu   sync.Mutex
	doc  controllerDoc
	last []PadInfo // last detection
	at   time.Time
	err  string

	liveEnd *time.Timer // closes the controller that the calibration page had open
}

func NewControllerStore(a *App) *ControllerStore {
	c := &ControllerStore{app: a, path: filepath.Join(a.Paths.Settings, "controllers.json")}
	_ = readJSON(c.path, &c.doc)
	if c.doc.Known == nil {
		c.doc.Known = map[string]*KnownPad{}
	}
	if c.doc.Profiles == nil {
		c.doc.Profiles = map[string][]string{}
	}
	return c
}

func (c *ControllerStore) saveLocked() { _ = writeJSONAtomic(c.path, c.doc) }

// padKey: the serial number identifies one controller; without one, model and position do.
func padKey(p PadInfo) string {
	if s := strings.TrimSpace(p.Serial); s != "" && s != "000000000000" {
		return "sn:" + strings.ToLower(s) + ":" + fmt.Sprintf("%04x%04x", p.Vendor, p.Product)
	}
	return fmt.Sprintf("guid:%s:%d", strings.ToLower(p.GUID), p.Port)
}

// serialForLocked: the serial number of the known controller at this GUID and position (the one
// seen most recently), "" if none.
func (c *ControllerStore) serialForLocked(p PadInfo) string {
	best, at := "", int64(-1)
	for _, kp := range c.doc.Known {
		if kp.Serial != "" && strings.EqualFold(kp.GUID, p.GUID) && kp.Port == p.Port && kp.LastSeen > at {
			best, at = kp.Serial, kp.LastSeen
		}
	}
	return best
}

// mergeLocked: a controller first seen during a game was remembered by GUID and position; now
// that its serial number is known, its entry (name, layout, player places) moves to the serial.
func (c *ControllerStore) mergeLocked(pads []PadInfo) {
	for _, p := range pads {
		sk := padKey(p)
		if !strings.HasPrefix(sk, "sn:") {
			continue
		}
		gk := fmt.Sprintf("guid:%s:%d", strings.ToLower(p.GUID), p.Port)
		old := c.doc.Known[gk]
		if old == nil || old.Serial != "" {
			continue
		}
		if c.doc.Known[sk] == nil {
			moved := *old
			moved.Key = sk
			c.doc.Known[sk] = &moved
		} else {
			if kp := c.doc.Known[sk]; kp.Layout == nil && old.Layout != nil {
				kp.Layout = old.Layout
			}
			if kp := c.doc.Known[sk]; kp.Nickname == "" {
				kp.Nickname = old.Nickname
			}
		}
		delete(c.doc.Known, gk)
		for pid, keys := range c.doc.Profiles {
			out := []string{}
			seen := map[string]bool{}
			for _, k := range keys {
				if k == gk {
					k = sk
				}
				if !seen[k] {
					seen[k] = true
					out = append(out, k)
				}
			}
			c.doc.Profiles[pid] = out
		}
		c.saveLocked()
	}
}

func padLabel(typ string, vendor, product int) string {
	return identifyPad(vendor, product, typ, "", "").Name
}

// Detect asks the engine for the connected controllers and remembers new ones. During a game the
// engine lists them without opening them, so serial numbers are missing: a controller already
// known is recognised by its GUID and position, and a new one is remembered by those until its
// serial number can be read after the game (then the two entries become one; 0.9.8).
func (c *ControllerStore) Detect() ([]PadInfo, error) {
	running := c.app.Emu.State().Running
	host, err := c.app.Emu.Host()
	var pads []PadInfo
	if err == nil {
		pads, err = host.Controllers()
	}
	pads = dedupePads(pads, runtime.GOOS)
	c.mu.Lock()
	defer c.mu.Unlock()
	if err != nil {
		c.err = err.Error()
		return c.last, err
	}
	if running {
		for i := range pads {
			if pads[i].Serial == "" {
				pads[i].Serial = c.serialForLocked(pads[i])
			}
		}
	} else {
		c.mergeLocked(pads)
	}
	c.err, c.last, c.at = "", pads, time.Now()
	now := time.Now().Unix()
	changed := false
	for _, p := range pads {
		k := padKey(p)
		kp := c.doc.Known[k]
		if kp == nil {
			kp = &KnownPad{Key: k, FirstSeen: now}
			c.doc.Known[k] = kp
			c.app.Log.Printf("controllers: new controller %q (%s)", p.Name, p.Type)
		}
		kp.GUID, kp.Port, kp.Serial, kp.Name, kp.Type, kp.Vendor, kp.Product, kp.LastSeen = p.GUID, p.Port, p.Serial, p.Name, p.Type, p.Vendor, p.Product, now
		kp.Path = p.Path
		changed = true
	}
	if changed {
		c.saveLocked()
	}
	return pads, nil
}

// List: connected and remembered controllers, from the point of view of a user.
func (c *ControllerStore) List(profileID string) ([]PadView, string) {
	pads, _ := c.Detect()
	c.mu.Lock()
	defer c.mu.Unlock()
	connected := map[string]bool{}
	for _, p := range pads {
		connected[padKey(p)] = true
	}
	order := c.doc.Profiles[profileID]
	out := []PadView{}
	for k, kp := range c.doc.Known {
		pm := identifyPad(kp.Vendor, kp.Product, kp.Type, kp.Path, kp.Name)
		v := PadView{KnownPad: *kp, Label: pm.Name, Model: pm.Model, Family: pm.Family, Connected: connected[k]}
		for i, ok := range order {
			if ok == k {
				v.Player = i + 1
			}
		}
		out = append(out, v)
	}
	sort.SliceStable(out, func(i, j int) bool {
		a, b := out[i], out[j]
		if (a.Player > 0) != (b.Player > 0) {
			return a.Player > 0
		}
		if a.Player != b.Player {
			return a.Player < b.Player
		}
		if a.Connected != b.Connected {
			return a.Connected
		}
		return a.LastSeen > b.LastSeen
	})
	return out, c.err
}

// SetPlayers sets a user's controllers in player order (only remembered controllers).
func (c *ControllerStore) SetPlayers(profileID string, keys []string) error {
	if _, ok := c.app.Profiles.Get(profileID); !ok {
		return errors.New("User not found.")
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	seen := map[string]bool{}
	var out []string
	for _, k := range keys {
		if c.doc.Known[k] == nil || seen[k] {
			continue
		}
		seen[k] = true
		out = append(out, k)
	}
	if len(out) > 8 {
		out = out[:8]
	}
	c.doc.Profiles[profileID] = out
	c.saveLocked()
	return nil
}

// Forget removes a remembered controller (and its layout) everywhere.
func (c *ControllerStore) Forget(key string) error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.doc.Known[key] == nil {
		return errors.New("That controller is not remembered.")
	}
	delete(c.doc.Known, key)
	for id, keys := range c.doc.Profiles {
		var keep []string
		for _, k := range keys {
			if k != key {
				keep = append(keep, k)
			}
		}
		c.doc.Profiles[id] = keep
	}
	c.saveLocked()
	return nil
}

// Update sets a controller's nickname and/or its own layout (nil layout clears it).
func (c *ControllerStore) Update(key string, nickname *string, layout *GameLayout, clearLayout bool) (KnownPad, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	kp := c.doc.Known[key]
	if kp == nil {
		return KnownPad{}, errors.New("That controller is not remembered.")
	}
	if nickname != nil {
		n := strings.TrimSpace(*nickname)
		if len([]rune(n)) > 30 {
			return *kp, errors.New("Names can be up to 30 characters.")
		}
		kp.Nickname = n
	}
	if clearLayout {
		kp.Layout = nil
	} else if layout != nil {
		l, err := normalizeLayout(*layout)
		if err != nil {
			return *kp, err
		}
		kp.Layout = &l
	}
	c.saveLocked()
	return *kp, nil
}

// ForSession: the user's chosen controllers that are connected, in player order, for the engine.
func (c *ControllerStore) ForSession(pr *Profile) []EnginePad {
	if pr == nil {
		return nil
	}
	pads, _ := c.Detect()
	c.mu.Lock()
	defer c.mu.Unlock()
	now := map[string]PadInfo{}
	for _, p := range pads {
		now[padKey(p)] = p
	}
	var out []EnginePad
	for _, k := range c.doc.Profiles[pr.ID] {
		if p, ok := now[k]; ok {
			out = append(out, EnginePad{GUID: p.GUID, Port: p.Port})
		}
	}
	return out
}

// Player1Layout: the own layout of the user's player-1 controller, if it is connected and has one.
func (c *ControllerStore) Player1Layout(pr *Profile) *GameLayout {
	if pr == nil {
		return nil
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	keys := c.doc.Profiles[pr.ID]
	connected := map[string]bool{}
	for _, p := range c.last {
		connected[padKey(p)] = true
	}
	for _, k := range keys {
		if connected[k] {
			if kp := c.doc.Known[k]; kp != nil && kp.Layout != nil {
				l := *kp.Layout
				return &l
			}
			return nil
		}
	}
	return nil
}

// RemoveProfile forgets a deleted user's choice.
func (c *ControllerStore) RemoveProfile(id string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if _, ok := c.doc.Profiles[id]; ok {
		delete(c.doc.Profiles, id)
		c.saveLocked()
	}
}

// ---- local multiplayer during a game (engine patch 0050, NEXUS 0.9.8)

// PlayerSession is what the player assignment shows while a game runs.
type PlayerSession struct {
	Running bool `json:"running"`
	// Live: player changes reach the running game at once (false: this engine build applies them
	// at the next start)
	Live    bool           `json:"live"`
	Title   string         `json:"title,omitempty"`
	Players *PlayersStatus `json:"players,omitempty"`
	// MaxPlayers: the slots to offer: what the game asked for, else the Switch's eight
	MaxPlayers int `json:"maxPlayers"`
}

func (a *App) PlayerSession() PlayerSession {
	ps := PlayerSession{MaxPlayers: 8}
	st := a.Emu.State()
	if !st.Running {
		return ps
	}
	ps.Running, ps.Title = true, st.Title
	host, err := a.Emu.Host()
	if err != nil {
		return ps
	}
	_, ps.Live = host.(PlayerSetter)
	if es := host.Status(); es.Players != nil {
		ps.Players = es.Players
		if es.Players.AskedMax > 0 && es.Players.AskedMax <= 8 {
			ps.MaxPlayers = es.Players.AskedMax
		}
	}
	return ps
}

// ApplyPlayersLive gives the running game the user's players now. ok is false when no game of
// this user runs; err says why a running game could not take them.
func (a *App) ApplyPlayersLive(profileID string) (ok bool, err error) {
	st := a.Emu.State()
	if !st.Running || st.ProfileID != profileID {
		return false, nil
	}
	host, herr := a.Emu.Host()
	if herr != nil {
		return true, herr
	}
	ps, can := host.(PlayerSetter)
	if !can {
		return true, errors.New("This NEXUS engine build applies player changes when the game next starts.")
	}
	pr, found := a.Profiles.Get(profileID)
	if !found {
		return true, errors.New("User not found.")
	}
	switch ps.SetControllers(a.Controllers.ForSession(&pr)) {
	case 0:
		return true, nil
	case -3:
		return true, errors.New("This NEXUS engine build applies player changes when the game next starts.")
	case -1:
		return false, nil
	default:
		return true, errors.New("The engine refused the player change.")
	}
}
