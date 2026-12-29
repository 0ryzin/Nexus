package main

import (
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"slices"
	"sync"
	"time"
)

// GlobalSettings are machine-wide (startup happens before a profile is chosen).
// Per-profile preferences (theme, wallpaper, controls) live on the Profile.
type GlobalSettings struct {
	Version       int    `json:"version"`
	LastProfileID string `json:"lastProfileId"`
	AskProfile    bool   `json:"askProfileOnStart"` // show the profile picker at every launch

	Display struct {
		Fullscreen bool `json:"fullscreen"`
		Width      int  `json:"width"`
		Height     int  `json:"height"`
	} `json:"display"`

	// PerfMonitor: the in-game performance overlay (perf.go, overlay_windows.go)
	PerfMonitor PerfMonitorSettings `json:"perfMonitor"`
	// Kbm: keyboard and mouse controls (kbm.go, 0.9.8)
	Kbm KbmSettings `json:"kbm"`
	// Recording: screen recording (recorder.go)
	Recording RecordingSettings `json:"recording"`
	// KeysVersion: 2 = F12 records and Alt+F12 takes screenshots (NEXUS 0.4.0); 3 = Home is Shift+H (0.6.0)
	KeysVersion int `json:"keysVersion"`

	// Input: typing without a physical keyboard (web/osk.js)
	Input struct {
		// Keyboard: when the on-screen keyboard opens. "auto": whenever a text field is chosen on a
		// Steam Deck or in Steam's Gaming Mode, and with a controller elsewhere; "always": whenever
		// a text field is chosen without a physical keyboard; "controller": only with a controller;
		// "steam": ask Steam for its keyboard (Linux, Steam running), NEXUS's own as the fallback
		Keyboard string `json:"keyboard"`
	} `json:"input"`

	Startup struct {
		Enabled bool   `json:"enabled"`
		Color   string `json:"color"`
		Style   string `json:"style"` // standard | short (the NEXUS animation)
		Sound   bool   `json:"sound"`
	} `json:"startup"`

	Sound struct {
		Enabled bool    `json:"enabled"`
		Volume  float64 `json:"volume"`
	} `json:"sound"`

	Library struct {
		Dirs []string `json:"dirs"` // extra directories (the Games folder is always scanned)
		// Main: the games folder (0.9.8: outside the install folder, kept across updates);
		// empty = the default (Windows %USERPROFILE%\Games\NEXUS, Linux ~/Games/NEXUS)
		Main string `json:"main,omitempty"`
		// Installs: the Games folders of NEXUS installs seen on this computer (storage.go)
		Installs []string `json:"installs,omitempty"`
		// MigrationDismissed: older Games folders the user chose to leave alone
		MigrationDismissed []string `json:"migrationDismissed,omitempty"`
		Recursive          bool     `json:"recursive"`
		ScanOnStart        bool     `json:"scanOnStart"`
		ShowFormats        []string `json:"formats"`
		ReadKeysForIDs     bool     `json:"readKeysForIds"` // decrypt NCA headers with prod.keys to identify titles
		OnlineArtwork      bool     `json:"onlineArtwork"`  // download missing icons by Title ID
		NlibURL            string   `json:"nlibUrl"`        // Nlib API base URL
		ArtProviders       []string `json:"artProviders"`   // extra icon URL templates containing {tid}
	} `json:"library"`

	Emulator EmulatorSettings `json:"emulator"` // game session behaviour (NEXUS engine)

	ThemeVersion int `json:"themeVersion"` // 2 = 1.6 home screen (red accent)

	// Engine holds global emulation settings as NEXUS values (see enginesettings.go).
	Engine  map[string]string `json:"engine"`
	Updates UpdateSettings    `json:"updates"`
	Discord DiscordSettings   `json:"discord"`
}

// DiscordSettings: Discord Rich Presence (discord.go). Off unless the user turns it on.
type DiscordSettings struct {
	// Off: Discord Rich Presence turned off by the user (0.9.8: on by default; the 0.9.3
	// "enabled" switch was never turned on by anyone, it was only the default)
	Off bool `json:"off"`
	// HideIdle: while no game runs, show nothing (default: "In NEXUS")
	HideIdle bool `json:"hideIdle"`
	// HideCover: never send the game's cover picture address to Discord
	HideCover bool `json:"hideCover,omitempty"`
	Enabled   bool `json:"enabled,omitempty"`  // 0.9.3, no longer read
	ShowIdle  bool `json:"showIdle,omitempty"` // 0.9.3, no longer read
	// AppID: the Discord application whose name Discord shows ("NEXUS"); empty uses the one
	// this build carries, if any
	AppID string `json:"appId,omitempty"`
}

// UpdateSettings: automatic NEXUS updates (updater.go).
type UpdateSettings struct {
	AutoCheck   bool   `json:"autoCheck"`             // check the release page when NEXUS starts
	Repo        string `json:"repo,omitempty"`        // owner/name of the release repository
	SkipVersion string `json:"skipVersion,omitempty"` // "Later" for this version: not announced again
	LastCheck   int64  `json:"lastCheck,omitempty"`
}

type EmulatorSettings struct {
	Fullscreen  bool `json:"fullscreen"`  // start games fullscreen
	QuitCombo   bool `json:"quitCombo"`   // hold Back+Start (View+Menu) to quit the game
	ManageSaves bool `json:"manageSaves"` // separate saves for every NEXUS user
	// WhoPlays: when to ask "Who's playing?" before a game starts: "several" (when there is more
	// than one user; default), "always" or "never" (the current user plays)
	WhoPlays string `json:"whoPlays"`
	// NEXUS Home while playing: keyboard key (SDL key name, "" = off) and the controller's
	// Guide/Home button. A key that is one of the game's controls stays with the game.
	HomeKey    string `json:"homeKey"`
	HomeButton bool   `json:"homeButton"`
	// IndependentEngine: games run on the independent NEXUS engine (Engine/independent), a testing
	// build implemented by NEXUS itself, instead of the production engine. Off by default; takes
	// effect when NEXUS starts. The production engine stays installed and is the fallback.
	IndependentEngine bool `json:"independentEngine"`
	// IndependentKeepGoing: a game on the independent engine goes on past something the engine does not
	// have (a system service's command, a graphics feature); each is listed (independent/reports in the
	// data folder). Off by default: the game stops there and the message names it.
	IndependentKeepGoing bool `json:"independentKeepGoing"`
	// IndependentDescribe: its report describes single pictures, for one that is wrong; each stops the game for a moment
	IndependentDescribe bool `json:"independentDescribe"`
	// HomePaddles: back buttons that open NEXUS Home ("l4" "r4" "l5" "r5": a Steam Deck's back
	// buttons, an Elite or Edge controller's paddles), where the controller reports them
	HomePaddles []string `json:"homePaddles"`
	// CapturePaddles: back buttons that act as the capture button: tap = screenshot, hold =
	// start or stop recording (0.9.8; R4 by default, for the Steam Deck)
	CapturePaddles []string `json:"capturePaddles"`
	// While playing: fullscreen/window toggle and screenshot keys ("" = off), the controller's
	// capture/share button for screenshots, and the fade from the loading screen into the game.
	FullscreenKey string `json:"fullscreenKey"`
	ScreenshotKey string `json:"screenshotKey"` // default Alt+F12 (F12 records, Settings › Recording)
	CaptureButton bool   `json:"captureButton"`
	FadeIn        bool   `json:"fadeIn"`
	// PrepareShaders: before a game starts, find its shaders in its files and compile them
	// (shaderprep.go). On by default.
	PrepareShaders bool `json:"prepareShaders"`
	// PrivateShaderCache: keep this user's shader cache to themselves instead of the cache shared
	// by every NEXUS user of the PC (sharedcache.go). Off by default: shared.
	PrivateShaderCache bool `json:"privateShaderCache"`
	// HomeAction: what NEXUS Home does to the game: "pause" (default since 0.9.8) pauses the
	// emulation, "background" keeps it running (muted, no input) behind NEXUS.
	HomeAction string `json:"homeAction"`
	// BackgroundMinutes: a game left running in the background is paused after this many
	// minutes (0 = never), so a forgotten game does not keep using the PC.
	BackgroundMinutes *int `json:"backgroundMinutes,omitempty"`
	// GameWindow: "inside" (default: the game is drawn inside the NEXUS window) or "separate"
	// (a window of its own, as before 0.5)
	GameWindow string `json:"gameWindow,omitempty"`
	// AmiiboPrompt: "" (ask: NEXUS shows the amiibo library when a game scans) or "off"
	AmiiboPrompt string `json:"amiiboPrompt,omitempty"`
	// Overrides holds engine keys saved by NEXUS 1.2-1.5; migrated into Engine on load.
	Overrides map[string]string `json:"overrides"`
}

func DefaultSettings() GlobalSettings {
	var s GlobalSettings
	s.Version = 1
	s.Display.Fullscreen = true
	s.Display.Width, s.Display.Height = 1280, 760
	s.Kbm = KbmSettings{Global: defaultKbm()}
	s.PerfMonitor = PerfMonitorSettings{Mode: "off", Position: "top", Opacity: 80, Scale: 100, Density: "standard", FloatX: 0.98, FloatY: 0.03,
		Metrics: []string{"fps", "frametime", "cpu", "gpu", "vram", "ram", "shaders"}, ShadersOffered: true}
	s.Recording = DefaultRecordingSettings()
	s.KeysVersion = 3
	s.Startup.Enabled = true
	s.Startup.Color = "#e60012"
	s.Startup.Style = "standard"
	s.Input.Keyboard = "auto"
	s.Startup.Sound = true
	s.Sound.Enabled = true
	s.Sound.Volume = 0.7
	s.Library.Recursive = true
	s.Library.ScanOnStart = true
	s.Library.ShowFormats = []string{"nsp", "xci", "nro", "nsz", "xcz", "nup", "nca", "nso"}
	s.Library.ReadKeysForIDs = true
	s.Library.OnlineArtwork = true
	s.Library.NlibURL = "https://api.nlib.cc"
	s.Library.ArtProviders = []string{}
	s.Engine = map[string]string{"graphics.gpu": gpuAuto, "adv.av1_movies": "true", "graphics.texture_quality": "high"}
	s.Updates = UpdateSettings{AutoCheck: true, Repo: defaultReleaseRepo}
	s.Emulator = EmulatorSettings{Fullscreen: true, QuitCombo: true, ManageSaves: true, WhoPlays: "several", HomeKey: "Shift+H", HomeButton: true, HomePaddles: []string{"l4"}, CapturePaddles: []string{"r4"},
		FullscreenKey: "F11", ScreenshotKey: "Alt+F12", CaptureButton: true, FadeIn: true, PrepareShaders: true, HomeAction: "pause", Overrides: map[string]string{}}
	return s
}

// BackgroundLimit is how long a game may run in the background before NEXUS pauses it.
func (e EmulatorSettings) BackgroundLimit() time.Duration {
	if e.BackgroundMinutes == nil {
		return 15 * time.Minute
	}
	return time.Duration(max(0, *e.BackgroundMinutes)) * time.Minute
}

// SupportedFormats are the file types the NEXUS engine's loader opens
// (engine src/core/loader/loader.cpp GuessFromFilename).
var SupportedFormats = map[string]string{
	"nsp": "Nintendo Submission Package",
	"xci": "Game card image",
	"nro": "Homebrew executable",
	"nsz": "Compressed NSP",
	"xcz": "Compressed XCI",
	"nup": "NUP package",
	"nca": "Content archive (a game's program)",
	"nso": "Executable",
}

type SettingsStore struct {
	mu   sync.Mutex
	path string
	s    GlobalSettings
}

func LoadSettings(p *Paths) (*SettingsStore, error) {
	st := &SettingsStore{path: filepath.Join(p.Settings, "settings.json"), s: DefaultSettings()}
	if _, err := os.Stat(st.path); errors.Is(err, os.ErrNotExist) {
		return st, st.saveLocked()
	}
	// Unmarshal over defaults so new fields keep their default values (but not version markers:
	// a file without one is from before that version).
	st.s.KeysVersion = 0
	st.s.PerfMonitor.ShadersOffered = false
	if err := readJSON(st.path, &st.s); err != nil {
		st.s = DefaultSettings()
		return st, err
	}
	removedAnim := dropRemovedStartupKeys(st.path)
	if st.s.Emulator.Overrides == nil {
		st.s.Emulator.Overrides = map[string]string{}
	}
	if st.s.Startup.Color == "" {
		st.s.Startup.Color = "#e60012"
	}
	if st.s.Input.Keyboard == "" { // settings from before 0.8.0
		st.s.Input.Keyboard = "auto"
	}
	if st.s.Engine == nil {
		st.s.Engine = map[string]string{}
	}
	changed := migrateGlobalSettings(&st.s) || removedAnim
	if st.s.KeysVersion < 2 {
		// 0.4.0: F12 starts and stops recording; screenshots move from F12 to Alt+F12
		if st.s.Emulator.ScreenshotKey == "F12" {
			st.s.Emulator.ScreenshotKey = "Alt+F12"
		}
		if st.s.Emulator.HomeAction == "" {
			st.s.Emulator.HomeAction = "pause"
		}
		st.s.KeysVersion, changed = 2, true
	}
	if st.s.KeysVersion < 3 {
		// 0.6.0: Home is Shift+H (H alone belongs to the game)
		if st.s.Emulator.HomeKey == "H" || st.s.Emulator.HomeKey == "h" {
			st.s.Emulator.HomeKey = "Shift+H"
		}
		st.s.KeysVersion, changed = 3, true
	}
	if st.s.KeysVersion < 4 {
		// 0.8.0: L4 (the Steam Deck's upper left back button) opens NEXUS Home
		if st.s.Emulator.HomePaddles == nil {
			st.s.Emulator.HomePaddles = []string{"l4"}
		}
		st.s.KeysVersion, changed = 4, true
	}
	if st.s.KeysVersion < 5 {
		// 0.9.8: Home pauses the game (the emulation stops where it is). Keeping it running in
		// the background stays available in Settings › Playing games.
		if st.s.Emulator.HomeAction == "background" || st.s.Emulator.HomeAction == "" {
			st.s.Emulator.HomeAction = "pause"
		}
		st.s.KeysVersion, changed = 5, true
	}
	if st.s.KeysVersion < 6 {
		// 0.9.14: programs in single NCA and NSO files are shown in the library too
		for _, f := range []string{"nca", "nso"} {
			if len(st.s.Library.ShowFormats) > 0 && !slices.Contains(st.s.Library.ShowFormats, f) {
				st.s.Library.ShowFormats = append(st.s.Library.ShowFormats, f)
			}
		}
		st.s.KeysVersion, changed = 6, true
	}
	if st.s.KeysVersion < 6 {
		// 0.9.8: R4 is the capture button (Steam Deck): tap for a screenshot, hold to record
		if st.s.Emulator.CapturePaddles == nil && !slices.Contains(st.s.Emulator.HomePaddles, "r4") {
			st.s.Emulator.CapturePaddles = []string{"r4"}
		}
		st.s.KeysVersion, changed = 6, true
	}
	if !st.s.PerfMonitor.ShadersOffered {
		// 0.8.0: the performance bar shows shader compilation (once; removing it is respected)
		if !slices.Contains(st.s.PerfMonitor.Metrics, "shaders") {
			st.s.PerfMonitor.Metrics = append(st.s.PerfMonitor.Metrics, "shaders")
		}
		st.s.PerfMonitor.ShadersOffered, changed = true, true
	}
	if st.s.Kbm.Global.Bindings == nil { // 0.9.8: keyboard and mouse controls
		st.s.Kbm.Global = defaultKbm()
		changed = true
	}
	if st.s.PerfMonitor.Density == "" { // 0.9.8: the layout becomes a density
		st.s.PerfMonitor.Density = map[string]string{"fps": "compact"}[st.s.PerfMonitor.Layout]
		if st.s.PerfMonitor.Density == "" {
			st.s.PerfMonitor.Density = "standard"
		}
		if st.s.PerfMonitor.FloatX == 0 && st.s.PerfMonitor.FloatY == 0 {
			st.s.PerfMonitor.FloatX, st.s.PerfMonitor.FloatY = 0.98, 0.03
		}
		changed = true
	}
	if _, ok := st.s.Engine["graphics.gpu"]; !ok { // 0.5.0: the fastest graphics card by default
		st.s.Engine["graphics.gpu"], changed = gpuAuto, true
	}
	if _, ok := st.s.Engine["graphics.texture_quality"]; !ok { // 0.9.2: High by default (texturequality.go)
		st.s.Engine["graphics.texture_quality"], changed = "high", true
	}
	if _, ok := st.s.Engine["adv.av1_movies"]; !ok { // 0.8.1: Switch 2 AV1 movies on by default
		st.s.Engine["adv.av1_movies"], changed = "true", true
	}
	if changed {
		_ = st.saveLocked()
	}
	return st, nil
}

func (st *SettingsStore) Get() GlobalSettings {
	st.mu.Lock()
	defer st.mu.Unlock()
	// deep copy via JSON so callers can't mutate shared maps/slices
	var out GlobalSettings
	b, _ := json.Marshal(st.s)
	_ = json.Unmarshal(b, &out)
	return out
}

func (st *SettingsStore) Update(fn func(s *GlobalSettings)) (GlobalSettings, error) {
	st.mu.Lock()
	fn(&st.s)
	err := st.saveLocked()
	st.mu.Unlock()
	return st.Get(), err
}

// Patch merges a partial JSON document into the settings.
func (st *SettingsStore) Patch(raw json.RawMessage) (GlobalSettings, error) {
	st.mu.Lock()
	next := st.s
	b, _ := json.Marshal(st.s)
	_ = json.Unmarshal(b, &next) // copy
	if err := mergeJSON(&next, raw); err != nil {
		st.mu.Unlock()
		return st.Get(), err
	}
	switch next.Input.Keyboard {
	case "auto", "always", "controller", "steam":
	default:
		next.Input.Keyboard = "auto"
	}
	st.s = next
	err := st.saveLocked()
	st.mu.Unlock()
	return st.Get(), err
}

func (st *SettingsStore) saveLocked() error { return writeJSONAtomic(st.path, st.s) }

// mergeJSON applies a partial JSON object onto v (deep merge for objects).
func mergeJSON(v any, patch json.RawMessage) error {
	cur, err := json.Marshal(v)
	if err != nil {
		return err
	}
	var base, p map[string]any
	if err := json.Unmarshal(cur, &base); err != nil {
		return err
	}
	if err := json.Unmarshal(patch, &p); err != nil {
		return err
	}
	deepMerge(base, p)
	merged, _ := json.Marshal(base)
	return json.Unmarshal(merged, v)
}

func deepMerge(dst, src map[string]any) {
	for k, sv := range src {
		if sm, ok := sv.(map[string]any); ok {
			if dm, ok := dst[k].(map[string]any); ok && k != "overrides" && k != "mapping" {
				deepMerge(dm, sm)
				continue
			}
		}
		dst[k] = sv
	}
}

type PerfMonitorSettings struct {
	Mode     string   `json:"mode"`             // off | all (every game) | selected (the games in Games)
	Games    []string `json:"games"`            // game keys for "selected"
	Position string   `json:"position"`         // top | bottom | float (a box anywhere on the picture)
	Metrics  []string `json:"metrics"`          // ids from PerfMetrics, in display order
	Opacity  int      `json:"opacity"`          // 30-100 %
	Scale    int      `json:"scale"`            // 75-200 %
	Layout   string   `json:"layout,omitempty"` // before 0.9.8: bar | fps (now Density)
	// Density (0.9.8): compact (frame rate only) | standard (the chosen readings) | detailed
	// (also average and 1% low frame rate and a frame-time graph)
	Density string `json:"density,omitempty"`
	// FloatX, FloatY: where the floating box is, 0-1 across the free space of the game's picture
	// (so it stays in the same place when the window changes size or goes full screen)
	FloatX float64 `json:"floatX"`
	FloatY float64 `json:"floatY"`
	// Minimised: only the frame rate, whatever the density (double-click the floating box on
	// Windows, or Settings)
	Minimised bool `json:"minimised,omitempty"`
	// ShadersOffered: the shader reading (0.8.0) was added to these metrics once; removing it
	// afterwards is respected
	ShadersOffered bool `json:"shadersOffered,omitempty"`
	// Shape (0.9.9): "" or "strip" (one row of readings), "square" (one reading per line in a
	// box in the corner)
	Shape string `json:"shape,omitempty"`
}

// PerfMonitorFor: whether the overlay shows for this game.
func (p PerfMonitorSettings) For(gameKey string) bool {
	switch p.Mode {
	case "all":
		return true
	case "selected":
		for _, g := range p.Games {
			if g == gameKey {
				return true
			}
		}
	}
	return false
}

// dropRemovedStartupKeys: 0.9.13 removed the "OOT Launch" startup animation, so the settings keys
// that belonged to it ("startup.animation" and "startup.ootHome") are no longer read. A file that
// still has them is kept once as settings.json.before-oot-removal (the startup block's other
// values, such as the colour and length, are untouched) and then rewritten without them: the
// remaining animation is the NEXUS one, whatever was chosen before. It reports whether the file
// had those keys.
func dropRemovedStartupKeys(path string) bool {
	raw, err := os.ReadFile(path)
	if err != nil {
		return false
	}
	var probe struct {
		Startup map[string]json.RawMessage `json:"startup"`
	}
	if json.Unmarshal(raw, &probe) != nil {
		return false
	}
	_, a := probe.Startup["animation"]
	_, o := probe.Startup["ootHome"]
	if !a && !o {
		return false
	}
	bak := path + ".before-oot-removal"
	if _, err := os.Stat(bak); errors.Is(err, os.ErrNotExist) {
		_ = os.WriteFile(bak, raw, 0o644)
	}
	return true
}
