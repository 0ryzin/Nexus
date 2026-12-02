package main

// Keyboard and mouse (NEXUS 0.9.8): PC-style controls for any game, through the engine's general
// input layer (no game-specific code).
//
//   - Keyboard keys and mouse buttons are bound to the emulated controller's buttons and sticks:
//     player 1's bindings in the session configuration ([Controls] player_0_*), in the engine's
//     own parameter format (input_common: "engine:keyboard,code:<SDL scancode>",
//     "engine:mouse,button:<n>", "engine:analog_from_button,up:…").
//   - Mouse camera: the mouse turns the camera through the engine's mouse panning stick (the right
//     stick), fed relative mouse motion while the cursor is captured (engine patch 0055). This is
//     mouse-to-stick: games read a stick, so the camera turns as fast as the game turns it for a
//     stick. A game-specific "native" camera (as Longshot does for Ocarina of Time by writing the
//     camera's angles) is not possible in a general emulator.
//   - While the cursor is free (Esc or Alt, or toggle/hold modes), the mouse is a touch pointer
//     for games and menus that take touch.
//   - The wheel is two bindable buttons.
// Profiles: one global profile and named profiles; a game can use a named profile. Keyboard and
// mouse are player 1 when no controller plays player 1, or always with "player1".

import (
	"errors"
	"fmt"
	"slices"
	"sort"
	"strings"
)

// KbmProfile is one set of keyboard and mouse controls.
type KbmProfile struct {
	// Bindings: action (kbmActions) → input: "key:<SDL scancode name>", "mouse:left|right|middle|
	// back|forward", "wheel:up|down", or "" (none)
	Bindings    map[string]string `json:"bindings"`
	MouseCamera bool              `json:"mouseCamera"`
	Look        string            `json:"look"`  // always | toggle | hold
	SensX       int               `json:"sensX"` // 1-100 (the engine's mouse panning sensitivity)
	SensY       int               `json:"sensY"` // 1-100
	InvertX     bool              `json:"invertX"`
	InvertY     bool              `json:"invertY"`
	Smoothing   int               `json:"smoothing"` // 0-100: how quickly the camera stops (decay)
	Pointer     bool              `json:"pointer"`   // the free cursor touches the screen
	Player1     bool              `json:"player1"`   // keyboard and mouse stay player 1 with controllers
	// 0.9.10: the mouse button that holds the look in "hold" mode (right|middle|back|forward),
	// the key that toggles it in "toggle" mode (an SDL key name, F8 by default), and the aim
	// layer: while AimButton is held the left button presses the input of the control AimFire
	// (a kbmActions ID such as button_zr; "" = off), so melee on left, aim on right and fire on left
	// while aiming works where a game needs it. It is a per-profile choice, never forced.
	LookButton string `json:"lookButton,omitempty"`
	ToggleKey  string `json:"toggleKey,omitempty"`
	AimButton  string `json:"aimButton,omitempty"`
	AimFire    string `json:"aimFire,omitempty"`
}

// KbmSettings: the global profile and named ones.
type KbmSettings struct {
	Global   KbmProfile            `json:"global"`
	Profiles map[string]KbmProfile `json:"profiles,omitempty"`
}

// kbmAction: one control of the emulated controller.
type kbmAction struct {
	ID, Label, Group string
	Engine           string // the engine's control name (player_0_<Engine>), "" for stick directions
}

var kbmActions = []kbmAction{
	{"move_up", "Move forward", "Movement (left stick)", ""}, {"move_down", "Move back", "Movement (left stick)", ""},
	{"move_left", "Move left", "Movement (left stick)", ""}, {"move_right", "Move right", "Movement (left stick)", ""},
	{"walk", "Walk (hold: half speed)", "Movement (left stick)", ""},
	{"button_lstick", "Left stick click", "Movement (left stick)", "button_lstick"},
	{"cam_up", "Camera up", "Camera (right stick)", ""}, {"cam_down", "Camera down", "Camera (right stick)", ""},
	{"cam_left", "Camera left", "Camera (right stick)", ""}, {"cam_right", "Camera right", "Camera (right stick)", ""},
	{"button_rstick", "Right stick click", "Camera (right stick)", "button_rstick"},
	{"button_a", "A", "Buttons", "button_a"}, {"button_b", "B", "Buttons", "button_b"},
	{"button_x", "X", "Buttons", "button_x"}, {"button_y", "Y", "Buttons", "button_y"},
	{"button_l", "L", "Shoulders and triggers", "button_l"}, {"button_r", "R", "Shoulders and triggers", "button_r"},
	{"button_zl", "ZL", "Shoulders and triggers", "button_zl"}, {"button_zr", "ZR", "Shoulders and triggers", "button_zr"},
	{"button_plus", "+ (Plus)", "Menu", "button_plus"}, {"button_minus", "− (Minus)", "Menu", "button_minus"},
	{"button_dup", "D-pad up", "D-pad", "button_dup"}, {"button_ddown", "D-pad down", "D-pad", "button_ddown"},
	{"button_dleft", "D-pad left", "D-pad", "button_dleft"}, {"button_dright", "D-pad right", "D-pad", "button_dright"},
}

// defaultKbm: PC-style controls that suit most games: WASD to move, the mouse to look, left and
// right click on the triggers, E to act and Space for B, Shift on the left stick click (often
// run), the arrow keys on the D-pad. (The camera keys are used when the mouse camera is off.)
func defaultKbm() KbmProfile {
	return KbmProfile{
		Bindings: map[string]string{
			"move_up": "key:W", "move_down": "key:S", "move_left": "key:A", "move_right": "key:D", "walk": "key:Left Ctrl",
			"button_lstick": "key:Left Shift", "cam_up": "key:I", "cam_down": "key:K", "cam_left": "key:J", "cam_right": "key:L",
			"button_rstick": "mouse:middle", "button_a": "key:E", "button_b": "key:Space", "button_x": "key:F", "button_y": "key:R",
			"button_l": "key:Q", "button_r": "key:C", "button_zl": "mouse:right", "button_zr": "mouse:left",
			"button_plus": "key:Return", "button_minus": "key:Tab",
			"button_dup": "key:Up", "button_ddown": "key:Down", "button_dleft": "key:Left", "button_dright": "key:Right",
		},
		MouseCamera: true, Look: "always", SensX: 50, SensY: 50, Smoothing: 18, Pointer: true,
	}
}

// normalise fills what an older or partial profile lacks, and clamps values.
func (p *KbmProfile) normalise() {
	d := defaultKbm()
	if p.Bindings == nil {
		p.Bindings = map[string]string{}
	}
	for _, a := range kbmActions {
		if _, ok := p.Bindings[a.ID]; !ok {
			p.Bindings[a.ID] = d.Bindings[a.ID]
		}
	}
	if p.Look != "toggle" && p.Look != "hold" {
		p.Look = "always"
	}
	if _, ok := lookButtons[p.LookButton]; !ok {
		p.LookButton = "right"
	}
	if _, ok := sdlScancodes[strings.ToLower(p.ToggleKey)]; !ok || p.ToggleKey == "" {
		p.ToggleKey = "F8"
	}
	if _, ok := lookButtons[p.AimButton]; !ok {
		p.AimButton = "right"
	}
	if !slices.ContainsFunc(kbmActions, func(a kbmAction) bool { return a.ID == p.AimFire && a.Engine != "" }) {
		p.AimFire = ""
	}
	clamp := func(v, lo, hi, def int) int {
		if v == 0 {
			return def
		}
		return max(lo, min(hi, v))
	}
	p.SensX, p.SensY = clamp(p.SensX, 1, 100, 50), clamp(p.SensY, 1, 100, 50)
	p.Smoothing = max(0, min(100, p.Smoothing))
}

// nexusShortcutKeys: keys NEXUS uses while a game runs (they cannot be game controls).
func nexusShortcutKeys(s GlobalSettings) map[string]string {
	out := map[string]string{"F8": "mouse look on and off (toggle mode)", "Escape": "frees the mouse (mouse camera)"}
	add := func(k, what string) {
		if k = strings.TrimSpace(k); k != "" && !strings.Contains(k, "+") {
			out[k] = what
		}
	}
	add(s.Emulator.HomeKey, "NEXUS Home")
	add(s.Emulator.FullscreenKey, "full screen")
	add(recordKey(s), "recording")
	return out
}

// KbmConflict: an input used twice, or by a NEXUS shortcut.
type KbmConflict struct {
	Input   string   `json:"input"`
	Actions []string `json:"actions"` // labels
	Nexus   string   `json:"nexus,omitempty"`
}

// Conflicts lists inputs bound to more than one control, or that NEXUS keeps for itself.
func (p KbmProfile) Conflicts(s GlobalSettings) []KbmConflict {
	by := map[string][]string{}
	for _, a := range kbmActions {
		in := p.Bindings[a.ID]
		if in == "" || (p.MouseCamera && strings.HasPrefix(a.ID, "cam_")) {
			continue
		}
		by[in] = append(by[in], a.Label)
	}
	sc := nexusShortcutKeys(s)
	var out []KbmConflict
	for in, labels := range by {
		c := KbmConflict{Input: in, Actions: labels}
		if k, ok := strings.CutPrefix(in, "key:"); ok {
			if what, taken := sc[k]; taken && (k != "Escape" || p.MouseCamera) && (k != "F8" || p.Look == "toggle") {
				c.Nexus = what
			}
		}
		if p.MouseCamera && p.Look == "hold" && in == "mouse:right" {
			c.Nexus = "mouse look (hold)"
		}
		if len(labels) > 1 || c.Nexus != "" {
			out = append(out, c)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Input < out[j].Input })
	return out
}

// ---- the engine's parameter strings (input_common ParamPackage)

// paramEscape escapes a parameter string nested inside another (ParamPackage::Serialize).
func paramEscape(s string) string {
	return strings.NewReplacer("$", "$2", ",", "$1", ":", "$0").Replace(s)
}

var kbmMouseButtons = map[string]int{"left": 0, "right": 1, "middle": 2, "back": 3, "forward": 4, "up": 5, "down": 6}

// kbmParam: an input as the engine's parameter, "" for none or unknown.
func kbmParam(in string) string {
	kind, v, ok := strings.Cut(in, ":")
	if !ok {
		return ""
	}
	switch kind {
	case "key":
		code, ok := sdlScancodes[strings.ToLower(v)]
		if !ok {
			return ""
		}
		return fmt.Sprintf("code:%d,engine:keyboard,toggle:0", code)
	case "mouse", "wheel":
		if n, ok := kbmMouseButtons[v]; ok && (kind == "mouse") == (n < 5) {
			return fmt.Sprintf("button:%d,engine:mouse,port:0", n)
		}
	}
	return ""
}

// stickFromKeys: an analog stick from four directions (and a half-speed modifier).
func stickFromKeys(up, down, left, right, mod string) string {
	parts := []string{"engine:analog_from_button"}
	for _, d := range [][2]string{{"down", down}, {"left", left}, {"right", right}, {"up", up}} {
		if p := kbmParam(d[1]); p != "" {
			parts = append(parts, d[0]+":"+paramEscape(p))
		}
	}
	if p := kbmParam(mod); p != "" {
		parts = append(parts, "modifier:"+paramEscape(p), "modifier_scale:0.500000")
	}
	return strings.Join(parts, ",")
}

// kbmMouseStick: the right stick from the engine's mouse panning (Mouse::GetAnalogMappingForDevice).
const kbmMouseStick = "axis_x:0,axis_y:1,deadzone:0.000000,engine:mouse,range:1.000000,threshold:0.500000"

// writeKbm puts a profile into the session configuration: player 1's keyboard and mouse controls
// and the mouse panning settings. (When a controller plays player 1, the engine replaces these
// with the controller's at the start; with Player1 it does not.)
func writeKbm(ini *IniFile, p KbmProfile) {
	p.normalise()
	b := p.Bindings
	for _, a := range kbmActions {
		if a.Engine == "" {
			continue
		}
		v := kbmParam(b[a.ID])
		if v == "" {
			v = "[empty]"
		}
		ini.SetSetting("Controls", "player_0_"+a.Engine, `"`+v+`"`)
	}
	ini.SetSetting("Controls", "player_0_lstick", `"`+stickFromKeys(b["move_up"], b["move_down"], b["move_left"], b["move_right"], b["walk"])+`"`)
	if p.MouseCamera {
		ini.SetSetting("Controls", "player_0_rstick", `"`+kbmMouseStick+`"`)
	} else {
		ini.SetSetting("Controls", "player_0_rstick", `"`+stickFromKeys(b["cam_up"], b["cam_down"], b["cam_left"], b["cam_right"], "")+`"`)
	}
	ini.SetSetting("Controls", "mouse_panning", fmt.Sprint(p.MouseCamera))
	ini.SetSetting("Controls", "mouse_enabled", "false") // panning needs the emulated USB mouse off
	ini.SetSetting("Controls", "mouse_panning_x_sensitivity", fmt.Sprint(p.SensX))
	ini.SetSetting("Controls", "mouse_panning_y_sensitivity", fmt.Sprint(p.SensY))
	// smoothing: 0 = off (the camera follows the mouse exactly and stops with it: the stick is cleared
	// at every update), 1-100 = how quickly it eases to a stop (higher stops sooner)
	if p.Smoothing == 0 {
		ini.SetSetting("Controls", "mouse_panning_decay_strength", "100")
		ini.SetSetting("Controls", "mouse_panning_min_decay", "100")
	} else {
		ini.SetSetting("Controls", "mouse_panning_decay_strength", fmt.Sprint(p.Smoothing))
		ini.SetSetting("Controls", "mouse_panning_min_decay", "6")
	}
	ini.SetSetting("Controls", "touchscreen_enabled", fmt.Sprint(p.Pointer || !p.MouseCamera))
}

// lookButtons: mouse buttons as SDL numbers (SDL_BUTTON_*).
var lookButtons = map[string]int{"left": 1, "middle": 2, "right": 3, "back": 4, "forward": 5}

// kbmRequest: what the engine's game window does with the mouse (engine patch 0055).
type kbmRequest struct {
	MouseCamera  bool   `json:"mouseCamera"`
	Look         string `json:"look"`
	InvertX      bool   `json:"invertX"`
	InvertY      bool   `json:"invertY"`
	Pointer      bool   `json:"pointer"`
	Player1      bool   `json:"player1"`
	LookButton   int    `json:"lookButton"`
	ToggleKey    int    `json:"toggleKey"`
	AimButton    int    `json:"aimButton"`
	AimFireKey   int    `json:"aimFireKey"`
	AimFireMouse int    `json:"aimFireMouse"`
}

func (p KbmProfile) request() *kbmRequest {
	p.normalise()
	r := &kbmRequest{MouseCamera: p.MouseCamera, Look: p.Look, InvertX: p.InvertX, InvertY: p.InvertY, Pointer: p.Pointer, Player1: p.Player1,
		LookButton: lookButtons[p.LookButton], ToggleKey: sdlScancodes[strings.ToLower(p.ToggleKey)], AimButton: -1, AimFireKey: -1, AimFireMouse: -1}
	if p.AimFire != "" {
		// the input of the control the left button presses while aiming (a key, or a mouse button)
		if kind, v, ok := strings.Cut(p.Bindings[p.AimFire], ":"); ok {
			switch kind {
			case "key":
				if code, ok := sdlScancodes[strings.ToLower(v)]; ok {
					r.AimFireKey, r.AimButton = code, lookButtons[p.AimButton]
				}
			case "mouse":
				if n, ok := kbmMouseButtons[v]; ok && n < 5 && v != "left" {
					r.AimFireMouse, r.AimButton = n, lookButtons[p.AimButton]
				}
			}
		}
	}
	return r
}

// KbmFor: the profile a game uses: its own named profile, else the user's, else the global one.
func (a *App) KbmFor(g *Game, pr *Profile) (KbmProfile, string) {
	s := a.Settings.Get()
	if g != nil {
		if name := a.Library.GP.Get(g.Key).KbmProfile; name != "" {
			if p, ok := s.Kbm.Profiles[name]; ok {
				p.normalise()
				return p, name
			}
		}
	}
	// the user's own choice (0.9.10), then the global profile
	if pr != nil && pr.KbmProfile != "" {
		if p, ok := s.Kbm.Profiles[pr.KbmProfile]; ok {
			p.normalise()
			return p, pr.KbmProfile
		}
	}
	p := s.Kbm.Global
	p.normalise()
	return p, ""
}

// validateKbm refuses bindings NEXUS cannot write.
func validateKbm(p KbmProfile) error {
	for id, in := range p.Bindings {
		if !slices.ContainsFunc(kbmActions, func(a kbmAction) bool { return a.ID == id }) {
			return fmt.Errorf("unknown control %q", id)
		}
		if in != "" && kbmParam(in) == "" {
			return fmt.Errorf("%q cannot be used for a control", in)
		}
	}
	if p.Look != "" && p.Look != "always" && p.Look != "toggle" && p.Look != "hold" {
		return errors.New("mouse look must be always, toggle or hold")
	}
	return nil
}

// renameKbmProfile points the games that use a keyboard and mouse profile at its new name ("":
// the profile was deleted, they use the global one again).
func (a *App) renameKbmProfile(from, to string) {
	for _, g := range a.Library.Games() {
		if a.Library.GP.Get(g.Key).KbmProfile == from {
			_, _ = a.Library.GP.Update(g.Key, func(p *GameProfile) { p.KbmProfile = to })
		}
	}
	// the users who play with it (0.9.10)
	for _, pr := range a.Profiles.List() {
		if pr.KbmProfile == from {
			_, _ = a.Profiles.Update(pr.ID, []byte(fmt.Sprintf(`{"kbmProfile":%q}`, to)))
		}
	}
}
