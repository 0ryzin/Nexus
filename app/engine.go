package main

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

// Emulator is NEXUS's game-session manager. It prepares the session configuration, starts the
// game inside the NEXUS engine (a library loaded into this process, see enginehost.go), tracks
// play time from the engine's own state and returns to the home screen when the game ends.
// It never starts an emulator program.

type RunState struct {
	Running   bool   `json:"running"`
	Phase     string `json:"phase"` // starting | playing | stopping | ""
	GameKey   string `json:"gameKey,omitempty"`
	Title     string `json:"title,omitempty"`
	ProfileID string `json:"profileId,omitempty"`
	Started   int64  `json:"started,omitempty"`
	Mode      string `json:"mode,omitempty"` // game
	Emulator  string `json:"emulator,omitempty"`
	EmuName   string `json:"emuName,omitempty"`
	Volume    int    `json:"volume"`
	// EngineName: the engine the game runs on, in full; Independent: it is the independent one
	EngineName  string `json:"engineName,omitempty"`
	Independent bool   `json:"independent,omitempty"`
	// System: the console the game is made for: switch1 | switch2 (by its title number); empty for homebrew
	System string `json:"system,omitempty"`
	// Suspended: the game is paused and hidden while NEXUS Home is shown (session kept).
	Suspended bool `json:"suspended,omitempty"`
	// Background: while suspended, the game keeps running (muted, no input) behind NEXUS
	Background bool `json:"background,omitempty"`
	// Fullscreen: the game window is fullscreen (F11 switches)
	Fullscreen bool `json:"fullscreen,omitempty"`
	// Stage, while starting: preparing (NEXUS writes the session) | loading (the engine reads the
	// game) | starting (the game runs, first frame not shown yet). Shown on the loading screen.
	Stage string `json:"stage,omitempty"`
	// LoadDone/LoadTotal: measured progress of the current stage (shaders), when the engine has it
	LoadDone  uint64 `json:"loadDone,omitempty"`
	LoadTotal uint64 `json:"loadTotal,omitempty"`
	// Prep: while Stage is "prepare", the shader preparation's own stage and counts
	Prep *PrepStatus `json:"prep,omitempty"`
	// Shaders: while starting, the engine's shader status (cleared when the game plays; the
	// performance bar samples it from then on, so state events do not follow every build)
	Shaders *ShaderStatus `json:"shaders,omitempty"`
	// HomeKeyConflict: the Home key is one of the game's controls, so it goes to the game
	HomeKeyConflict bool `json:"homeKeyConflict,omitempty"`
	// Embedded: the game is drawn inside the NEXUS window (engine 0.6)
	Embedded bool `json:"embedded,omitempty"`
	// Dialog: the console's keyboard or an error message the game waits for; NEXUS shows it over the game
	Dialog *GameDialog `json:"dialog,omitempty"`
	// Amiibo: the game is "scanning" for an amiibo, or one is "placed" (engine 0.6)
	Amiibo string `json:"amiibo,omitempty"`
	// KeyboardMoves: game buttons moved off NEXUS shortcut keys in the default keyboard layout
	KeyboardMoves string `json:"keyboardMoves,omitempty"`
	// FrameGen: the engine's real frame generation state while frame generation is on
	// (running, or why it is not); empty when it is off or the engine does not report it
	FrameGen string `json:"frameGen,omitempty"`
}

const engineID = "nexus"

type Emulator struct {
	app *App
	mu  sync.Mutex
	// closeAsked: the user closed the game (Close game, the quit combination, quitting NEXUS):
	// an error the engine reports while shutting down is then not a crash (0.9.8)
	closeAsked atomic.Bool
	// saveSnap: the running game's save folders as they were at its start (saves.go AfterPlay)
	saveSnapMu sync.Mutex
	saveSnap   saveSnapshot
	// monitors: running session monitors, which keep writing play time and compatibility for a
	// moment after the state says stopped (WaitMonitors)
	monitors sync.WaitGroup
	// shaderJobs: the shader import or export running in the background (shaderio.go)
	shaderJobs shaderJobs
	// crash: the session record that lets NEXUS report a session it did not see end (crashreport.go)
	crash *crashTracker
	prep  shaderPrep // shader preparation (shaderprep.go)

	state RunState
	// smoothMotion: the current session asked the NVIDIA driver for Smooth Motion
	smoothMotion bool
	host         EngineHost
	hostErr      error
	hostDir      string

	// restoreFullscreen: the NEXUS window's full-screen state before an embedded game started
	restoreFullscreen *bool

	Builds *EngineBuilds

	// startupCheck is set while the first engine check (verify + load) runs in the background
	// after NEXUS starts; the interface does not wait for it (Status reports "checking").
	startupCheck atomic.Bool
}

// CheckEngineInBackground verifies and loads the engine without holding up the interface.
func (e *Emulator) CheckEngineInBackground(done func(ok bool, msg string)) {
	e.startupCheck.Store(true)
	go func() {
		ok, msg := e.EngineAvailable()
		e.startupCheck.Store(false)
		if done != nil {
			done(ok, msg)
		}
	}()
}

func NewEmulator(a *App) *Emulator {
	e := &Emulator{app: a, crash: newCrashTracker(a.Paths.Logs)}
	e.Builds = NewEngineBuilds(e)
	return e
}

// ---------- paths

// DataDir is the engine's own data folder: keys, firmware, emulated NAND (saves), caches,
// configuration and logs. It belongs to NEXUS (%APPDATA%\NEXUS\Engine), separate from the
// engine program files.
func (e *Emulator) DataDir() string { return filepath.Join(e.app.Paths.System, "Engine") }

// UserDir is kept as the name the rest of NEXUS uses for the engine data folder.
func (e *Emulator) UserDir() string { return e.DataDir() }

func (e *Emulator) ConfigDir() string   { return filepath.Join(e.DataDir(), "config") }
func (e *Emulator) ConfigPath() string  { return filepath.Join(e.ConfigDir(), "nexus-engine.ini") }
func (e *Emulator) SessionPath() string { return filepath.Join(e.ConfigDir(), "session.ini") }
func (e *Emulator) KeysDir() string     { return filepath.Join(e.DataDir(), "keys") }
func (e *Emulator) FirmwareDir() string {
	return filepath.Join(e.DataDir(), "nand", "system", "Contents", "registered")
}
func (e *Emulator) KeysPresent() bool     { return fileExists(filepath.Join(e.KeysDir(), "prod.keys")) }
func (e *Emulator) FirmwarePresent() bool { return dirHasFiles(e.FirmwareDir()) }

// InputProfiles lists controller profiles saved in the engine configuration.
func (e *Emulator) InputProfiles() []string {
	entries, _ := os.ReadDir(filepath.Join(e.ConfigDir(), "input"))
	out := []string{}
	for _, en := range entries {
		if strings.HasSuffix(strings.ToLower(en.Name()), ".ini") {
			out = append(out, strings.TrimSuffix(en.Name(), filepath.Ext(en.Name())))
		}
	}
	return out
}

// CurrentEmuValues reads the global engine configuration NEXUS last wrote.
func (e *Emulator) CurrentEmuValues() map[string]string {
	out := map[string]string{}
	ini, err := LoadIni(e.ConfigPath())
	if err != nil {
		return out
	}
	for _, o := range EmuOptions {
		sec, key := splitOpt(o.ID)
		if v, ok := ini.GetSetting(sec, key); ok {
			out[o.ID] = v
		}
	}
	return out
}

// ---------- state

func (e *Emulator) State() RunState {
	e.mu.Lock()
	st := e.state
	e.mu.Unlock()
	if !st.Running {
		st.Volume = e.Volume()
	}
	return st
}

func (e *Emulator) setState(s RunState) {
	e.mu.Lock()
	e.state = s
	e.mu.Unlock()
	e.noteSession(s)
	e.app.Events.Emit("emulator.state", s)
}

// noteSession keeps the crash tracker's session record in step with the session state.
func (e *Emulator) noteSession(s RunState) {
	if !s.Running {
		e.crash.end()
		return
	}
	e.crash.update(func(r *sessionRecord) bool {
		important := r.Phase != s.Phase || r.Stage != s.Stage
		r.Phase, r.Stage = s.Phase, s.Stage
		if s.Prep != nil {
			p := *s.Prep
			r.Prep = &p
		}
		if s.Shaders != nil {
			r.Shaders = s.Shaders
		}
		return important
	})
}

// Host loads the active engine build once (in-process).
func (e *Emulator) Host() (EngineHost, error) {
	e.mu.Lock()
	defer e.mu.Unlock()
	dir := e.Builds.ActiveDir()
	if e.host != nil && e.hostDir == dir {
		return e.host, nil
	}
	if e.host != nil && e.hostDir != dir {
		// A different build was activated: Windows can't unload a DLL safely while its threads
		// may exist, so the new build is used after NEXUS restarts.
		return e.host, nil
	}
	h, err := loadEngineHost(dir)
	if err != nil {
		e.hostErr = err
		return nil, err
	}
	e.host, e.hostDir, e.hostErr = h, dir, nil
	return h, nil
}

// EngineAvailable says whether a game can be started (an engine build is installed and loads).
func (e *Emulator) EngineAvailable() (bool, string) {
	if !fakeEngineEnabled() {
		if !e.Builds.HasActive() {
			return false, fmt.Sprintf("The NEXUS engine is missing from the NEXUS folder (%s). Extract the complete NEXUS download again, keeping all folders together.", filepath.Join("Engine", engineLibName))
		}
		if err := e.Builds.VerifyActive(); err != nil {
			return false, "The NEXUS engine files are damaged or incomplete: " + err.Error() + " Extract the complete NEXUS ZIP again."
		}
	}
	if _, err := e.Host(); err != nil {
		return false, err.Error()
	}
	return true, ""
}

// ---------- session configuration

// writeSessionConfig builds the configuration the engine reads for this launch: the global
// NEXUS settings, the game's own settings on top, the user's save folder and controller profile.
func (e *Emulator) writeSessionConfig(g *Game, pr *Profile) (string, error) {
	s := e.app.Settings.Get()
	if err := os.MkdirAll(e.ConfigDir(), 0o755); err != nil {
		return "", err
	}
	// global file (kept so "current engine values" can be shown)
	gini, err := LoadIni(e.ConfigPath())
	if err != nil {
		return "", err
	}
	if !fileExists(e.ConfigPath()) {
		seedNewConfig(gini)
	}
	for id, v := range engineProject(s.Engine, false) {
		sec, key := splitOpt(id)
		gini.SetSetting(sec, key, v)
	}
	if err := gini.Save(e.ConfigPath()); err != nil {
		return "", err
	}
	// session file = global + game + user
	data, _ := os.ReadFile(e.ConfigPath())
	if err := os.WriteFile(e.SessionPath(), data, 0o644); err != nil {
		return "", err
	}
	ini, err := LoadIni(e.SessionPath())
	if err != nil {
		return "", err
	}
	if g != nil {
		p := e.app.Library.GP.Get(g.Key)
		for id, v := range engineProject(gameNexusSettings(p), true) {
			sec, key := splitOpt(id)
			ini.SetSetting(sec, key, v)
		}
		if input := e.inputProfileFor(g, pr); input != "" {
			ini.Set("Controls", "player_0_profile_name", input)
		} else {
			// keyboard and mouse for player 1 (kbm.go): the game's profile, else the global one
			kp, _ := e.app.KbmFor(g, pr)
			writeKbm(ini, kp)
		}
	}
	// NVIDIA Smooth Motion (smoothmotion.go) replaces the built-in frame generation for the session
	fg, fgType := s.Engine["enhance.framegen"], s.Engine["enhance.framegen_type"]
	if g != nil {
		gp := gameNexusSettings(e.app.Library.GP.Get(g.Key))
		if v, ok := gp["enhance.framegen"]; ok {
			fg = v
		}
		if v, ok := gp["enhance.framegen_type"]; ok {
			fgType = v
		}
	}
	// 0.9.11: the engine's own frame generation (type "fsr3", Lichii Optical Flow, and an old
	// setting with no method) is not used any more; only Lossless Scaling and Smooth Motion remain
	if fg == "true" && fgType != "lsfg" && fgType != "nvsm" {
		e.app.Log.Printf("engine: frame generation was set to the removed built-in method (%q): left off for this session", fgType)
		fg = "false"
		ini.SetSetting("Renderer", "frame_gen", "false")
	}
	smooth := fg == "true" && fgType == "nvsm"
	if smooth {
		if ok, _ := smoothMotionSupport(e.app.DetectHardware(false)); !ok {
			smooth = false
		}
		ini.SetSetting("Renderer", "frame_gen", "false")
	}
	e.mu.Lock()
	e.smoothMotion = smooth
	e.mu.Unlock()
	applySmoothMotion(smooth)
	// shader preparation (shaderprep.go): with it on, the engine builds the compute programs found
	// in the game's files before the game starts (precache_shaders: 0 Off, 2 Always)
	ini.SetSetting("Renderer", "precache_shaders", map[bool]string{true: "2", false: "0"}[s.Emulator.PrepareShaders])
	// "Match my display": the Switch 2 frame-rate limit follows the refresh rate of the display
	match := s.Engine["graphics.fps_match_display"]
	if g != nil {
		if v, ok := gameNexusSettings(e.app.Library.GP.Get(g.Key))["graphics.fps_match_display"]; ok {
			match = v
		}
	}
	if match == "true" {
		if hz := primaryRefresh(e.app.DetectHardware(false)); hz > 0 {
			ini.SetSetting("Renderer", "nx2_frame_rate_limit", strconv.Itoa(int(clampF(float64(hz), 30, 240))))
		}
	}
	// the game's own frame-rate choice (fpsunlock.go) wins over the limits above
	e.applyFPS(ini, g)
	// the graphics card (gpu_select.go): by default the fastest one, not whatever the Vulkan
	// loader happens to list first
	pref := firstNonEmpty(s.Engine["graphics.gpu"], gpuAuto)
	if g != nil {
		if v, ok := gameNexusSettings(e.app.Library.GP.Get(g.Key))["graphics.gpu"]; ok && v != "" {
			pref = v
		}
	}
	if err := e.checkMemoryLayout(g, s); err != nil {
		return "", err
	}
	if devs, err := vulkanDevices(); err == nil {
		if idx, why := ChooseVulkanDevice(devs, pref); idx >= 0 {
			ini.SetSetting("Renderer", "vulkan_device", strconv.Itoa(idx))
			e.app.Log.Printf("graphics: %s (Vulkan device %d of %d, %s)", devs[idx].Name, idx, len(devs), why)
		}
	}
	if g != nil && g.TitleID != "" {
		writeDisabledAddOns(ini, g.TitleID, e.app.Content.DisabledMods(g.TitleID)) // mods switched off for this game
	}
	if pr != nil { // every user has their own saves (saves.go)
		dir := e.app.Profiles.SaveDir(pr.ID)
		if err := os.MkdirAll(dir, 0o755); err != nil {
			return "", fmt.Errorf("cannot create the user's save folder: %w", err)
		}
		abs, _ := filepath.Abs(dir)
		ini.Set("Data%20Storage", "save_directory", iniPath(abs))
		// the user's Miis, default first, into the engine's Mii database (mii.go)
		if e.app.Miis != nil {
			if err := e.app.Miis.PrepareForGame(pr.ID); err != nil {
				e.app.Log.Printf("miis: not written for this game: %v", err)
			}
		}
	}
	return e.SessionPath(), ini.Save(e.SessionPath())
}

// shaderStatusChanged: whether the loading screen's shader numbers differ.
func shaderStatusChanged(a, b *ShaderStatus) bool {
	if (a == nil) != (b == nil) {
		return true
	}
	if a == nil {
		return false
	}
	an, _ := a.Building()
	bn, _ := b.Building()
	return a.FromCache != b.FromCache || a.FromPrebuild != b.FromPrebuild || (a.Saved == nil) != (b.Saved == nil) || a.Compiled != b.Compiled || an != bn
}

// switch2SessionSummary is one log line with what a Switch 2 session was started with: the
// renderer settings that most affect loading (docs/COMPATIBILITY.md, Ocarina of Time) and
// the update/DLC files passed to the engine. Nothing personal is logged: file names only.
func switch2SessionSummary(g *Game, cfg string, contents []string) string {
	ini, _ := LoadIni(cfg)
	get := func(k string) string {
		if ini == nil {
			return "?"
		}
		if v, ok := ini.GetSetting("Renderer", k); ok {
			return v
		}
		return "default"
	}
	names := make([]string, 0, len(contents))
	for _, c := range contents {
		names = append(names, filepath.Base(c))
	}
	return fmt.Sprintf("engine: Switch 2 session %s: gpu_accuracy=%s reactive_flushing=%s vram=%s resolution=%s async_shaders=%s; %d add-on file(s) %v",
		g.TitleID, get("gpu_accuracy"), get("use_reactive_flushing"), get("vram_usage_mode"),
		get("resolution_setup"), get("use_asynchronous_shaders"), len(names), names)
}

// extraContents lists update and DLC files in the library that belong to g.
func (e *Emulator) extraContents(g *Game) []string {
	base, err := strconv.ParseUint(g.TitleID, 16, 64)
	if err != nil || g.TitleID == "" {
		return nil
	}
	var out []string
	for _, o := range e.app.Library.Games() {
		if o.Kind != "update" && o.Kind != "dlc" || o.TitleID == "" {
			continue
		}
		id, err := strconv.ParseUint(o.FullID, 16, 64)
		if err != nil {
			id, err = strconv.ParseUint(o.TitleID, 16, 64)
		}
		if err != nil {
			continue
		}
		if b, _ := classifyID(id); b == base&^0x1FFF {
			out = append(out, o.Path)
		}
	}
	out = append(out, e.app.Content.EnabledUpdateFiles(g.TitleID)...) // Game Updates added in NEXUS
	return out
}

func (e *Emulator) inputProfileFor(g *Game, pr *Profile) string {
	if g != nil {
		if p := e.app.Library.GP.Get(g.Key).InputProfile; p != "" {
			return p
		}
	}
	if pr != nil {
		return pr.Controls.EmuInput
	}
	return ""
}

// ---------- launching

// Preflight returns blocking errors and warnings for launching g.
func (e *Emulator) Preflight(g *Game) (*LaunchError, []LaunchError) {
	if ok, why := e.EngineAvailable(); !ok {
		return &LaunchError{Code: "no-engine", Message: "The NEXUS engine is not installed.", Detail: why}, nil
	}
	if g != nil && !fileExists(g.Path) {
		return &LaunchError{Code: "missing-file", Message: "This game file is no longer available.",
			Detail: g.Path + " could not be found. Was the drive disconnected or the file moved?"}, nil
	}
	if _, ok := SupportedFormats[strings.TrimPrefix(strings.ToLower(filepath.Ext(g.Path)), ".")]; g != nil && !ok {
		return &LaunchError{Code: "format", Message: "NEXUS cannot open this file type.", Detail: g.Path}, nil
	}
	var warns []LaunchError
	if !vcRuntimeAvailable(e.Builds.ActiveDir()) {
		warns = append(warns, LaunchError{Code: "vc-runtime", Message: "Microsoft Visual C++ Runtime not found.",
			Detail: "The NEXUS engine needs the Visual C++ 2015-2022 x64 runtime. It normally ships in NEXUS\\Engine\\Libraries; if that folder is incomplete, install it from Microsoft: https://aka.ms/vs/17/release/vc_redist.x64.exe"})
	}
	if !vulkanLoaderPresent() {
		warns = append(warns, LaunchError{Code: "no-vulkan", Message: "No Vulkan graphics driver found.",
			Detail: "Install the latest driver for your graphics card. Without Vulkan, set Graphics backend to OpenGL in Emulation settings."})
	}
	if g != nil && g.Kind != "homebrew" {
		if !e.KeysPresent() {
			warns = append(warns, LaunchError{Code: "no-keys", Message: "No prod.keys installed.",
				Detail: "Commercial games need the keys from your own console. Install them in Settings › System files."})
		}
		if !e.FirmwarePresent() {
			warns = append(warns, LaunchError{Code: "no-firmware", Message: "No firmware installed.",
				Detail: "Many games need firmware from your own console. Install it in Settings › System files."})
		}
	}
	if g != nil && (g.Kind == "update" || g.Kind == "dlc") {
		warns = append(warns, LaunchError{Code: "not-base", Message: "This file is an update or DLC, not a game.",
			Detail: "Launch the base game; updates and DLC in your game folders are applied automatically."})
	}
	return nil, warns
}

func (e *Emulator) Launch(g *Game, profileID string) error {
	if g == nil {
		return &LaunchError{Code: "no-game", Message: "Choose a game to play."}
	}
	if st := e.State(); st.Running {
		return &LaunchError{Code: "busy", Message: "A game is already running.", Detail: st.Title}
	}
	if fatal, _ := e.Preflight(g); fatal != nil {
		return fatal
	}
	host, err := e.Host()
	if err != nil {
		return &LaunchError{Code: "no-engine", Message: "The NEXUS engine could not be loaded.", Detail: err.Error()}
	}
	if err := e.engineMismatch(); err != nil {
		return err
	}
	if err := engineFree(host); err != nil {
		return err
	}
	var pr *Profile
	if p, ok := e.app.Profiles.Get(profileID); ok {
		pr = &p
	}
	e.steamDeckFirstLaunch(g)
	cfg, err := e.writeSessionConfig(g, pr)
	if err != nil {
		return &LaunchError{Code: "config", Message: "Could not prepare the game's settings.", Detail: err.Error()}
	}
	s := e.app.Settings.Get()
	vol := e.Volume()
	if v, ok := gameNexusSettings(e.app.Library.GP.Get(g.Key))["audio.volume"]; ok {
		fmt.Sscanf(v, "%d", &vol)
	}
	req := EngineRequest{Game: g.Path, DataDir: e.DataDir(), ShaderDir: e.sharedForEngine(), TitleID: g.TitleID, ConfigFile: cfg, Title: "NEXUS — " + g.Title,
		Fullscreen: s.Emulator.Fullscreen, Volume: vol, OwnerWindow: e.app.UI.WindowHandle(),
		Contents: e.extraContents(g), AutoMapController: e.inputProfileFor(g, pr) == "",
		HomeKey: s.Emulator.HomeKey, HomeButton: s.Emulator.HomeButton, HomePaddles: s.Emulator.HomePaddles, AV1Movies: e.av1MoviesFor(g),
		FullscreenKey: s.Emulator.FullscreenKey, ScreenshotKey: s.Emulator.ScreenshotKey, CaptureButton: s.Emulator.CaptureButton,
		RecordKey:     recordKey(s),
		ScreenshotDir: e.app.Media.ScreenshotsDir(), ScreenshotName: captureName(g),
		RevealOnRequest: true, RevealTimeoutMs: 1500, Controllers: e.app.Controllers.ForSession(pr), KeepGoing: s.Emulator.IndependentKeepGoing, DescribePictures: s.Emulator.IndependentDescribe}
	if pr != nil {
		req.UserID, req.UserName = pr.PlayerID, pr.Name
		if s.Emulator.IndependentEngine {
			req.UserImage = e.consoleAvatar(pr)
		}
	}
	if isSwitch2Title(g.TitleID) {
		e.app.Log.Print(switch2SessionSummary(g, cfg, req.Contents))
	}
	if req.AutoMapController {
		kp, _ := e.app.KbmFor(g, pr)
		req.Kbm = kp.request()
	}
	// Linux: with recording on, the game window uses X11 (XWayland on a Wayland desktop) so NEXUS
	// can record it (capture_linux.go); gamescope is X11 already
	req.PreferX11 = runtime.GOOS == "linux" && s.Recording.Enabled && os.Getenv("WAYLAND_DISPLAY") != "" && !gamingMode()
	for _, p := range s.Emulator.CapturePaddles { // a back button for Home stays Home's
		if !slices.Contains(s.Emulator.HomePaddles, p) {
			req.CapturePaddles = append(req.CapturePaddles, p)
		}
	}
	// one NEXUS window: the game is drawn inside it (Settings › Game sessions › Game window)
	req.Embed = s.Emulator.GameWindow != "separate" && e.app.UI.Native() && req.OwnerWindow != 0
	if req.Embed {
		req.Fullscreen = false
		wasFull := e.app.UI.IsFullscreen()
		e.mu.Lock()
		e.restoreFullscreen = &wasFull
		e.mu.Unlock()
		if s.Emulator.Fullscreen && !wasFull {
			e.app.UI.SetFullscreen(true) // games start full screen: the NEXUS window does
		}
	}
	if s.Emulator.FadeIn {
		req.FadeInMs = 300
	}
	if req.AutoMapController {
		layout, _, _ := e.EffectiveLayout(g, pr)
		req.ButtonMap, req.ControllerType = layout.Resolve(), layout.ControllerType
	}
	_ = os.MkdirAll(e.DataDir(), 0o755)
	who := e.Identity()
	e.app.Log.Printf("engine: start %s (%s) on the %s", g.Title, g.Path, who.Name())
	// diagnostics (0.9.9): which release, which renderer and which input devices this session has
	{
		cfgVals, _ := LoadIni(cfg)
		backend := ""
		if cfgVals != nil {
			backend, _ = cfgVals.GetSetting("Renderer", "backend")
		}
		pads := []string{}
		if e.app.Controllers != nil {
			e.app.Controllers.mu.Lock()
			for _, p := range e.app.Controllers.last {
				pads = append(pads, p.Name)
			}
			e.app.Controllers.mu.Unlock()
		}
		e.app.Log.Printf("engine: session %s %s, renderer %s, %d chosen controller(s) for players, connected: %s; keyboard and mouse %s",
			firstNonEmpty(g.TitleID, "-"), firstNonEmpty(g.Version, "version unknown"), map[string]string{"0": "OpenGL", "1": "Vulkan", "3": "OpenGL (GLASM)", "4": "OpenGL (SPIR-V)"}[backend],
			len(req.Controllers), firstNonEmpty(strings.Join(pads, ", "), "none"), map[bool]string{true: "on (player 1 follows the last device used)", false: "set by an input profile"}[req.AutoMapController])
	}
	if who.Independent && g.TitleID != "" {
		if p := filepath.Join(e.ShaderDir(), strings.ToLower(g.TitleID), v2LogName); fileExists(p) {
			req.ShaderCache = p
		}
	}
	if pr != nil {
		// the engine reads and writes each game's save directly in the user's game folders
		e.app.Saves.Tidy(profileID)
		// a copy of the save as it is before this session (0.9.9): progress a game loses or
		// overwrites can be restored from Saves › Backups
		e.app.Saves.BackupBeforePlay(profileID, g.TitleID)
		e.saveSnapMu.Lock()
		e.saveSnap = e.app.Saves.Snapshot(profileID, g.TitleID)
		e.saveSnapMu.Unlock()
		req.SaveFolders = e.app.Saves.SaveFolders(profileID)
		if who.Independent {
			req.ImportSaves = e.app.Saves.ForImport(profileID, g.TitleID)
			if len(req.ImportSaves) > 0 {
				e.app.Log.Printf("saves: NEXUS's own engine copies this game's save the first time it starts there (the save itself is not changed)")
			}
		}
	}
	st := RunState{Running: true, Phase: "starting", Stage: "preparing", Started: nowUnix(), ProfileID: profileID, Mode: "game",
		GameKey: g.Key, Title: g.Title, Emulator: engineID, EmuName: "NEXUS", EngineName: who.Name(), Independent: who.Independent, System: titleSystem(g.TitleID), Volume: vol}
	e.crash.begin(sessionRecord{Game: g.Title, GameKey: g.Key, TitleID: g.TitleID, Phase: st.Phase, Stage: st.Stage,
		Engine: who.Label(), EngineDir: e.Builds.ActiveDir(), EngineSHA: engineDLLHash(e.Builds.ActiveDir()),
		Commit: engineCommit(e.Builds.ActiveDir()), Settings: sessionSettings(cfg)})
	if g.TitleID != "" && !who.Independent { // (NEXUS's own engine has files of its own, and tells: ShaderStatus.Saved)
		go func() { // what the shader cache really holds for this game, for the loading screen (0.9.9)
			if t, ok := e.GameShaderCache(g.TitleID); ok {
				e.app.Log.Printf("shaders: %s: %d graphics and %d compute pipelines, %d programs in the cache (%d KiB) in %s%s",
					g.TitleID, t.Graphics, t.Compute, t.Programs, t.Bytes/1024, t.Dir, map[bool]string{true: "; the last start stopped while loading them, so this start builds none", false: ""}[t.StoppedLoading])
				e.app.Events.Emit("launch.cache", map[string]any{"gameKey": g.Key, "pipelines": t.Graphics + t.Compute,
					"programs": t.Programs, "bytes": t.Bytes, "stoppedLoading": t.StoppedLoading, "dir": t.Dir, "location": t.Location})
			} else {
				e.app.Events.Emit("launch.cache", map[string]any{"gameKey": g.Key, "pipelines": 0, "bytes": 0})
			}
		}()
	}
	go func() { // hardware detection can take a moment when not cached: never on the launch path
		hw := e.app.DetectHardware(false)
		if p := hw.PrimaryGPU(); p != nil {
			gpu := strings.TrimSpace(p.Vendor + " " + p.Model + " (driver " + p.Driver + ")")
			e.crash.update(func(r *sessionRecord) bool { r.GPU = gpu; return true })
		}
	}()
	// shader preparation first (shaderprep.go), when on and the engine build can
	if sp, ok := host.(ShaderPreparer); ok && !who.Independent && s.Emulator.PrepareShaders && g.TitleID != "" && e.PreparingKey() == "" {
		st.Stage = "prepare"
		e.setState(st)
		go e.prepareThenStart(host, sp, g, req, st)
		return nil
	}
	if err := e.startEngine(host, req, st); err != nil {
		e.crash.end()
		return &LaunchError{Code: "start-failed", Message: "The NEXUS engine could not start the game.", Detail: err.Error()}
	}
	return nil
}

// engineFree: the engine has no session (a game that was closed may still be shutting down
// inside the engine after NEXUS showed the library again; starting another then failed with a
// generic error). Waits up to 15 s for a session that is stopping.
func engineFree(host EngineHost) *LaunchError {
	for i := 0; ; i++ {
		switch host.Status().State {
		case "starting", "running":
			return &LaunchError{Code: "busy", Message: "A game is already running."}
		case "stopping":
			if i < 300 {
				time.Sleep(50 * time.Millisecond)
				continue
			}
			return &LaunchError{Code: "busy", Message: "The last game is still closing.", Detail: "Try again in a moment."}
		}
		return nil
	}
}

// miiMakerTitleID: the firmware's Mii Maker (the MiiEdit library applet).
const miiMakerTitleID = "0100000000001009"

// LaunchMiiMaker starts the Switch's own Mii Maker from the firmware the user installed (engine
// patch 0054): the real editor with its 3D Miis. The user's Miis are put in the engine's Mii
// database first, and what the Mii Maker leaves there becomes the user's Miis afterwards
// (SyncFromMiiMaker). No play time is counted.
func (e *Emulator) LaunchMiiMaker(profileID string) error {
	if st := e.State(); st.Running {
		return &LaunchError{Code: "busy", Message: "Close the game first.", Detail: st.Title}
	}
	pr, ok := e.app.Profiles.Get(profileID)
	if !ok {
		return &LaunchError{Code: "no-user", Message: "Choose a user first."}
	}
	host, err := e.Host()
	if err != nil {
		return &LaunchError{Code: "no-engine", Message: "The NEXUS engine could not be loaded.", Detail: err.Error()}
	}
	if err := engineFree(host); err != nil {
		return err
	}
	if !e.FirmwarePresent() {
		return &LaunchError{Code: "firmware", Message: "The Mii Maker is part of the Switch firmware.", Detail: "Add your firmware in Settings › System files, then try again."}
	}
	if err := e.app.Miis.PrepareForMiiMaker(profileID); err != nil {
		return &LaunchError{Code: "miis", Message: "Your Miis could not be prepared for the Mii Maker.", Detail: err.Error()}
	}
	g := &Game{Title: "Mii Maker", TitleID: miiMakerTitleID}
	cfg, err := e.writeSessionConfig(g, &pr)
	if err != nil {
		return &LaunchError{Code: "config", Message: "Could not prepare the settings.", Detail: err.Error()}
	}
	s := e.app.Settings.Get()
	req := EngineRequest{Applet: "miiEdit", DataDir: e.DataDir(), ShaderDir: e.sharedForEngine(), TitleID: miiMakerTitleID, ConfigFile: cfg,
		Title: "NEXUS — Mii Maker", Fullscreen: s.Emulator.Fullscreen, Volume: e.Volume(), OwnerWindow: e.app.UI.WindowHandle(),
		AutoMapController: true, HomeKey: s.Emulator.HomeKey, HomeButton: s.Emulator.HomeButton, HomePaddles: s.Emulator.HomePaddles,
		FullscreenKey: s.Emulator.FullscreenKey, RevealOnRequest: true, RevealTimeoutMs: 1500, Controllers: e.app.Controllers.ForSession(&pr)}
	req.Embed = s.Emulator.GameWindow != "separate" && e.app.UI.Native() && req.OwnerWindow != 0
	if req.Embed {
		req.Fullscreen = false
	}
	layout, _, _ := e.EffectiveLayout(g, &pr)
	req.ButtonMap, req.ControllerType = layout.Resolve(), layout.ControllerType
	_ = os.MkdirAll(e.DataDir(), 0o755)
	e.app.Log.Printf("engine: start the Mii Maker for %s", pr.Name)
	st := RunState{Running: true, Phase: "starting", Stage: "preparing", Started: nowUnix(), ProfileID: profileID, Mode: "applet",
		Title: "Mii Maker", Emulator: engineID, EmuName: "NEXUS", Volume: req.Volume}
	if err := e.startEngine(host, req, st); err != nil {
		return &LaunchError{Code: "start-failed", Message: "The NEXUS engine could not start the Mii Maker.", Detail: err.Error()}
	}
	return nil
}

// startEngine starts the session in the engine and follows it.
func (e *Emulator) startEngine(host EngineHost, req EngineRequest, st RunState) error {
	e.app.applyJoyConCompat()
	e.closeAsked.Store(false)
	if dh, ok := host.(DialogHost); ok {
		req.Dialogs = dh.CanDialog()
	}
	e.app.Controllers.ApplyFeel()
	if err := host.Start(req); err != nil {
		return err
	}
	if st.Mode != "applet" { // the Mii Maker is not a game: no play time, no recent game
		e.app.Profiles.RecordLaunch(st.ProfileID, st.GameKey, st.Title)
	}
	e.setState(st)
	e.monitors.Add(1)
	go func() { defer e.monitors.Done(); e.monitor(host, st, sessionFrameGenOn(req.ConfigFile)) }()
	return nil
}

// WaitMonitors waits until every session's monitor has finished its last writes.
func (e *Emulator) WaitMonitors() { e.monitors.Wait() }

// sleepGap: a pause of the 250 ms session ticker this long means the computer was asleep.
var sleepGap = 10 * time.Second

// checkpointEvery is how often an in-progress session is saved so that a crash of NEXUS or of
// the PC loses at most this much play time.
var checkpointEvery = 30 * time.Second

// monitor follows the engine's state. Play time counts only while the engine is running the game
// and presenting frames.
func (e *Emulator) monitor(host EngineHost, st RunState, frameGenOn bool) {
	s := e.app.Settings.Get()
	start := time.Now()
	var playStart, lastCheckpoint time.Time
	var played time.Duration
	var sessionStart int64
	sawGame := false
	gameSystem := ""
	comboHeld := time.Time{}
	guideWas := false
	homeSeen := uint64(0)
	lastHome := time.Time{}
	shotsSeen := uint64(0)
	recordSeen := uint64(0)
	fullscreenSeen := uint64(0)
	var bgSince time.Time // when the game started running in the background
	revealAsked := time.Time{}
	checkpoint := func() {
		if st.Phase != "playing" {
			return
		}
		lastCheckpoint = time.Now()
		cur := played
		if !st.Suspended {
			cur += time.Since(playStart)
		}
		if st.Mode != "applet" {
			e.app.Profiles.Checkpoint(&LiveSession{ProfileID: st.ProfileID, Key: st.GameKey, Title: st.Title,
				Emulator: engineID, Start: sessionStart, LastSeen: sessionStart + int64(cur.Seconds())})
		}
	}
	tick := time.NewTicker(250 * time.Millisecond)
	defer tick.Stop()
	var final EngineStatus
	inFront := false // the game window is in front (Linux Gaming Mode hands the screen over)
	defer func() {
		if inFront {
			gameInFront(e.app.UI, false)
		}
	}()
	lastMono, lastWall := time.Now(), time.Now().Round(0)
	for range tick.C {
		// the computer slept (Steam Deck suspend, a laptop lid): the ticker stops while asleep.
		// Linux's monotonic clock stops too, so only the wall clock shows the gap; Windows's
		// keeps running, so time asleep must be taken out of play time here.
		monoGap, wallGap := time.Since(lastMono), time.Now().Round(0).Sub(lastWall)
		lastMono, lastWall = time.Now(), time.Now().Round(0)
		if monoGap > sleepGap || wallGap > sleepGap {
			if monoGap > sleepGap && st.Phase == "playing" && !st.Suspended {
				playStart = playStart.Add(monoGap)
			}
			e.app.Log.Printf("engine: the computer was asleep for about %s; not counted as play time", max(monoGap, wallGap).Round(time.Second))
			if e.app.Account != nil {
				e.app.Account.Kick() // saves and play time catch up after waking
			}
		}
		es := host.Status()
		if es.System != "" {
			gameSystem = es.System
		}
		if front := es.State == "running" && es.Shown && !es.Suspended && !es.Embedded; front != inFront { // (a game inside NEXUS needs its window)
			inFront = front
			gameInFront(e.app.UI, front)
		}
		e.crash.update(func(r *sessionRecord) bool {
			important := r.EngineState != es.State || r.LoadStage != es.LoadStage || (r.Frames == 0) != (es.Frames == 0)
			r.EngineState, r.LoadStage, r.LoadDone, r.LoadTotal, r.Frames = es.State, es.LoadStage, es.LoadDone, es.LoadTotal, es.Frames
			r.Suspended = es.Suspended
			if es.Shaders != nil {
				r.Shaders = es.Shaders
			}
			return important
		})
		if st.Phase == "starting" {
			stage := map[string]string{"starting": "loading", "loading": "loading", "running": "starting"}[es.State]
			if es.LoadStage == "shaders" || es.LoadStage == "shaders-update" || es.LoadStage == "precache" || es.LoadStage == "unpacking" {
				stage = es.LoadStage
			}
			if stage != "" && (stage != st.Stage || es.LoadDone != st.LoadDone || es.LoadTotal != st.LoadTotal || shaderStatusChanged(st.Shaders, es.Shaders)) {
				st.Stage, st.LoadDone, st.LoadTotal, st.Shaders = stage, es.LoadDone, es.LoadTotal, es.Shaders
				e.setState(st)
			}
		}
		if es.HomeKeyConflict != st.HomeKeyConflict {
			st.HomeKeyConflict = es.HomeKeyConflict
			e.setState(st)
		}
		e.mu.Lock()
		smooth := e.smoothMotion
		e.mu.Unlock()
		fg := frameGenShown(es.FrameGen, frameGenOn)
		if smooth {
			fg = "smooth-motion"
		}
		if fg != st.FrameGen {
			e.app.Log.Printf("engine: frame generation %s", fg)
			st.FrameGen = fg
			e.setState(st)
		}
		switch es.State {
		case "running":
			if es.Frames > 0 && st.Phase != "playing" {
				if !sawGame {
					sessionStart = nowUnix()
				}
				sawGame = true
				playStart = time.Now()
				st.Phase, st.Stage, st.Shaders = "playing", "", nil
				e.setState(st)
				checkpoint()
			}
		case "stopping", "stopped", "error", "idle":
			final = es
		}
		// a game forgotten in the background is paused after a while (Settings › Game sessions)
		if es.State == "running" && es.Suspended && es.Background {
			if bgSince.IsZero() {
				bgSince = time.Now()
			} else if lim := backgroundLimit(e.app); lim > 0 && time.Since(bgSince) >= lim {
				host.Suspend(true) // engine: from running in the background to paused
				host.SetVolume(st.Volume)
				bgSince = time.Time{}
				st.Background = false
				e.setState(st)
				e.app.Log.Printf("emulator: %s paused after %s in the background", st.Title, lim)
				e.app.Events.Emit("emulator.autopaused", map[string]any{"title": st.Title, "minutes": int(lim.Minutes())})
			}
		} else {
			bgSince = time.Time{}
		}
		if es.State == "running" && es.Suspended != st.Suspended {
			// NEXUS Home while playing: time spent suspended is not play time
			if es.Suspended && st.Phase == "playing" {
				played += time.Since(playStart)
			} else if !es.Suspended {
				playStart = time.Now()
			}
			st.Suspended, st.Background = es.Suspended, es.Background
			e.setState(st)
			if st.Suspended {
				e.app.UI.Restore()
				e.app.Events.Emit("emulator.home", st)
				// Linux: the paused game's window is hidden and cannot be recorded; the recording
				// is finished and saved rather than failing (Windows keeps recording)
				if runtime.GOOS == "linux" && e.app.Recorder.Active() {
					go func() {
						if _, err := e.app.Recorder.Stop(); err != nil {
							e.app.Events.Emit("recording.failed", map[string]any{"error": err.Error()})
						}
					}()
				}
			}
		}
		// NEXUS Home: one press while playing suspends the game and shows NEXUS Home — it never
		// switches back (Resume Game does that), so presses seen twice (the engine's count and
		// the Xbox Guide button read here through XInput, or a held button) cannot flicker
		// between the game and NEXUS. While NEXUS is showing, a press just goes to the Home screen.
		g := guidePressed() && s.Emulator.HomeButton
		home := (g && !guideWas) || es.HomePresses > homeSeen
		homeSeen, guideWas = es.HomePresses, g
		if home && st.Phase == "playing" && time.Since(lastHome) > 500*time.Millisecond {
			lastHome = time.Now()
			if !st.Suspended && !es.Suspended {
				go func() { _ = e.Suspend(true) }()
			} else {
				e.app.Events.Emit("input.home", nil)
			}
		}
		// the first frame is ready: NEXUS fades its loading screen out, then the game appears
		// (the interface asks for the reveal; this is the safety net if it does not)
		if es.Ready && !es.Shown {
			if revealAsked.IsZero() {
				revealAsked = time.Now()
				e.app.Events.Emit("launch.reveal", map[string]any{"gameKey": st.GameKey})
			} else if time.Since(revealAsked) > 900*time.Millisecond {
				host.Reveal()
			}
		}
		// the console's keyboard or an error message: NEXUS shows it (web/app.js GameDialog); the engine
		// has hidden the game's picture meanwhile
		if open := dialogID(st.Dialog); es.Dialog != open {
			st.Dialog = nil
			if dh, ok := host.(DialogHost); ok && es.Dialog != 0 {
				if d, ok := dh.Dialog(); ok {
					st.Dialog = &d
				}
			}
			if dialogID(st.Dialog) != open {
				e.setState(st)
				if st.Dialog != nil {
					e.app.Log.Printf("engine: %s opened the console's %s screen", st.Title, st.Dialog.Kind)
					e.app.UI.Restore() // the keyboard and controllers go to NEXUS
				}
			}
		}
		if es.Fullscreen != st.Fullscreen {
			st.Fullscreen = es.Fullscreen
			e.setState(st)
		}
		// engine 0.6: drawn inside the NEXUS window; F11 makes the NEXUS window full screen
		if es.Embedded != st.Embedded || es.Amiibo != st.Amiibo || es.KeyboardMoves != st.KeyboardMoves {
			scanning := es.Amiibo == "scanning" && st.Amiibo != "scanning"
			st.Embedded, st.Amiibo, st.KeyboardMoves = es.Embedded, es.Amiibo, es.KeyboardMoves
			e.setState(st)
			if scanning {
				e.app.Events.Emit("amiibo.scanning", map[string]any{"title": st.Title})
			}
		}
		for fullscreenSeen < es.FullscreenPresses { // every press counts, also several between two checks
			fullscreenSeen++
			toggleUIFullscreen(e.app.UI)
		}
		// the recording key (F12) in the game window: NEXUS records
		if es.RecordPresses > recordSeen {
			recordSeen = es.RecordPresses
			go func() {
				if err := e.app.Recorder.Toggle(); err != nil {
					e.app.Events.Emit("recording.failed", map[string]any{"error": err.Error()})
				}
			}()
		}
		// screenshots saved by the engine (Alt+F12 / capture button)
		if es.Screenshots > shotsSeen {
			shotsSeen = es.Screenshots
			if es.LastScreenshot != "" {
				e.app.Media.Record(es.LastScreenshot, MediaInfo{GameKey: st.GameKey, TitleID: e.app.Library.TitleIDOf(st.GameKey), Title: st.Title, ProfileID: st.ProfileID})
				e.app.Events.Emit("media.added", map[string]any{"type": "screenshot", "title": st.Title, "id": e.app.Media.rel(es.LastScreenshot)})
			}
		}
		if final.State != "" {
			break
		}
		if st.Phase == "playing" && time.Since(lastCheckpoint) >= checkpointEvery {
			checkpoint()
		}
		if s.Emulator.QuitCombo && st.Phase == "playing" {
			if quitComboPressed() {
				if comboHeld.IsZero() {
					comboHeld = time.Now()
				} else if time.Since(comboHeld) > 1600*time.Millisecond {
					comboHeld = time.Time{}
					e.app.Log.Printf("quit combo held: closing game")
					e.closeAsked.Store(true)
					host.Stop(false)
				}
			} else {
				comboHeld = time.Time{}
			}
		}
	}
	if st.Phase == "playing" && !st.Suspended {
		played += time.Since(playStart)
	}
	if e.app.Recorder.Active() { // the game closed while recording: keep what was recorded
		if _, err := e.app.Recorder.Stop(); err != nil {
			e.app.Events.Emit("recording.failed", map[string]any{"error": err.Error()})
		}
	}
	// wait for the engine to finish shutting the game down (a big game can take a while to
	// flush its saves and shader cache); the next launch waits for the same (engineFree)
	stopWait := time.Now()
	for i := 0; i < 1200 && final.State == "stopping"; i++ {
		time.Sleep(50 * time.Millisecond)
		final = host.Status()
	}
	if final.State == "stopping" {
		e.app.Log.Printf("engine: still shutting %s down after %s", st.Title, time.Since(stopWait).Round(time.Second))
	} else if d := time.Since(stopWait); d > 2*time.Second {
		e.app.Log.Printf("engine: shutting %s down took %s", st.Title, d.Round(100*time.Millisecond))
	}
	// the NEXUS window goes back to how it was before the game (full screen or not)
	e.mu.Lock()
	restore := e.restoreFullscreen
	e.restoreFullscreen = nil
	e.mu.Unlock()
	if restore != nil && e.app.UI.IsFullscreen() != *restore {
		e.app.UI.SetFullscreen(*restore)
	}
	secs := int64(played.Seconds())
	crashed := final.State == "error"
	if crashed && e.closeAsked.Load() && sawGame {
		// closed by the user: an engine error while shutting down is logged, never shown as a
		// crash (a failed launch is still reported: sawGame is false then)
		e.app.Log.Printf("engine: error while closing at the user's request (not a crash): %s %s", final.Code, final.Message)
		crashed = false
	}
	if st.Mode == "applet" {
		secs = 0
		if e.app.Miis != nil && !crashed {
			if n, err := e.app.Miis.SyncFromMiiMaker(st.ProfileID); err != nil {
				e.app.Log.Printf("miis: not taken from the Mii Maker: %v", err)
			} else {
				e.app.Log.Printf("miis: %d Mii(s) after the Mii Maker", n)
			}
		}
	}
	if secs > 0 {
		e.app.Profiles.AddSession(st.ProfileID, st.GameKey, st.Title, SessionRec{Start: sessionStart,
			End: sessionStart + secs, Seconds: secs, Emulator: engineID, Crashed: crashed})
	}
	e.app.Profiles.Checkpoint(nil)
	e.setState(RunState{Volume: e.Volume()}) // session over: allows the save organiser to run
	e.app.Saves.Tidy(st.ProfileID)           // saves an older engine wrote in its own layout
	if e.app.Account != nil {
		e.app.Account.Kick() // the game closed: play time and changes go to the account now
	}
	if st.Mode != "applet" {
		e.app.Compat.Record(st.GameKey, st.Title, gameSystem, sawGame, crashed, secs, final.Code)
	}
	if g, ok := e.app.Library.Get(st.GameKey); ok && g.TitleID != "" {
		// the game's build and which mods applied, for Manage Mods (mods.go)
		e.app.Content.LearnFromEngineLog(g.TitleID, filepath.Join(e.DataDir(), "log", "eden_log.txt"))
	}
	how := "the game closed itself"
	switch {
	case crashed:
		how = "the engine stopped with an error"
	case e.closeAsked.Load() && !sawGame:
		how = "cancelled before the game started"
	case e.closeAsked.Load():
		how = "closed by the user"
	}
	e.app.Log.Printf("engine: session ended state=%s code=%s after %s (played %ds): %s", final.State, final.Code,
		time.Since(start).Round(time.Second), secs, how)
	if firstNonEmpty(st.Mode, "game") == "game" {
		e.saveSnapMu.Lock()
		sn := e.saveSnap
		e.saveSnap = saveSnapshot{}
		e.saveSnapMu.Unlock()
		for _, l := range e.app.Saves.AfterPlay(sn, int(secs)) {
			e.app.Log.Print(l)
		}
	}
	result := map[string]any{"gameKey": st.GameKey, "title": st.Title, "seconds": secs, "mode": firstNonEmpty(st.Mode, "game"), "emulator": engineID}
	if final.Missing > 0 {
		result["missing"] = final.Missing
		e.app.Log.Printf("engine: %s asked for %d thing(s) NEXUS's own engine does not have (last: %s)", st.Title, final.Missing, final.MissingLast)
	}
	if crashed {
		tail := tailFile(filepath.Join(e.DataDir(), "log", "eden_log.txt"), 12, func(l string) bool {
			return strings.Contains(l, "<Error>") || strings.Contains(l, "<Critical>")
		})
		le := nexusLaunchError(final.Code, final.Message, sawGame)
		le.Technical = strings.TrimSpace(fmt.Sprintf("Engine code: %s\nEngine message: %s\n\n%s", firstNonEmpty(final.Code, "none"), final.Message, tail))
		le.Log = e.writeDiagnostic(st, le, tail)
		result["error"] = le
	}
	e.setState(RunState{Volume: e.Volume()})
	if e.app.Discord != nil {
		e.app.Discord.Ended(st.Title, crashed)
	}
	e.app.UI.Restore()
	e.app.Events.Emit("emulator.exit", result)
	e.app.Events.Emit("stats.changed", map[string]any{"profileId": st.ProfileID, "gameKey": st.GameKey})
	go func() {
		e.app.Avatars.Ensure(false)
		e.app.Events.Emit("library.changed", nil)
	}()
}

func (e *Emulator) Stop(force bool) error {
	if !e.State().Running {
		return errors.New("Nothing is running.")
	}
	if st := e.State(); st.Stage == "prepare" && e.cancelPrep() {
		return nil // the launch ends when the preparation has stopped (prepareThenStart)
	}
	h, err := e.Host()
	if err != nil {
		return err
	}
	e.closeAsked.Store(true)
	h.Stop(force)
	return nil
}

// StopAndWait closes the running game and waits until its session has ended (the engine has
// shut the game down, its saves are flushed and its shader cache closed). NEXUS 0.9.9: used when
// NEXUS itself closes, which before exited with the game still running inside it, cutting off
// save writes and leaving the shader cache's boot marker behind (the next start then built
// nothing from the cache). After timeout a forced stop is asked for; false: still running.
func (e *Emulator) StopAndWait(timeout time.Duration) bool {
	if !e.State().Running {
		return true
	}
	wait := func(d time.Duration) bool {
		deadline := time.Now().Add(d)
		for time.Now().Before(deadline) {
			if !e.State().Running {
				e.WaitMonitors()
				return true
			}
			time.Sleep(50 * time.Millisecond)
		}
		return false
	}
	_ = e.Stop(false)
	if wait(timeout) {
		return true
	}
	e.app.Log.Printf("engine: the game did not close within %s; forcing it", timeout)
	_ = e.Stop(true)
	return wait(5 * time.Second)
}

// Suspend shows NEXUS Home while the game stays loaded (on=true), or returns to the game.
// "Pause the game" (the default since 0.9.8) pauses the emulation; with "Keep the game running"
// the game goes on behind NEXUS, muted and without input (an engine that cannot: paused).
func (e *Emulator) Suspend(on bool) error {
	st := e.State()
	if !st.Running {
		return errors.New("Nothing is running.")
	}
	h, err := e.Host()
	if err != nil {
		return err
	}
	if on {
		if e.app.Settings.Get().Emulator.HomeAction != "pause" && h.Background(true) {
			h.SetVolume(0) // muted while NEXUS is showing
			st.Background = true
		} else {
			h.Suspend(true)
			st.Background = false
		}
		e.setState(st)
		return nil
	}
	if st.Background {
		h.Background(false)
		h.SetVolume(st.Volume)
		st.Background = false
		e.setState(st)
	} else {
		h.Suspend(false)
	}
	h.Focus()
	return nil
}

func dialogID(d *GameDialog) uint32 {
	if d == nil {
		return 0
	}
	return d.ID
}

// AnswerDialog gives the game the user's answer to the console screen it waits for (RunState.Dialog).
func (e *Emulator) AnswerDialog(id uint32, ok bool, text string) error {
	h, err := e.Host()
	if err != nil {
		return err
	}
	dh, can := h.(DialogHost)
	if !can {
		return errors.New("This engine build has no console screens.")
	}
	switch dh.AnswerDialog(id, ok, text) {
	case 0:
		if !e.State().Suspended {
			h.Focus()
		}
		return nil
	case -2:
		return errors.New("The text is too short or too long for this game.")
	case -1:
		return errors.New("The game is not waiting for this any more.")
	}
	return errors.New("The game could not take this answer.")
}

// testBackgroundLimit shortens the background limit in tests.
var testBackgroundLimit time.Duration

func backgroundLimit(a *App) time.Duration {
	if testBackgroundLimit > 0 {
		return testBackgroundLimit
	}
	return a.Settings.Get().Emulator.BackgroundLimit()
}

// GameWindow is the running game's window handle (0 if none).
func (e *Emulator) GameWindow() uintptr {
	if h, err := e.Host(); err == nil && e.State().Running {
		if e.State().Embedded {
			// the game fills the NEXUS window's client area; screen capture records top-level
			// windows, so the NEXUS window is recorded (its client area: the game)
			return e.app.UI.WindowHandle()
		}
		return h.Window()
	}
	return 0
}

// Screenshot of the running game (also while it runs behind NEXUS).
func (e *Emulator) Screenshot() error {
	st := e.State()
	if !st.Running || st.Phase != "playing" {
		return errNoGameWindow
	}
	h, err := e.Host()
	if err != nil {
		return err
	}
	if !h.Screenshot() {
		return errors.New("This engine build cannot take screenshots on request.")
	}
	return nil
}

func (e *Emulator) FocusRunning() {
	if h, err := e.Host(); err == nil && e.State().Running {
		h.Focus()
	}
}

// ---------- volume (0-200 %)

// Volume is the global NEXUS volume in percent (100 = reference level).
func (e *Emulator) Volume() int {
	v := 100
	if s, ok := e.app.Settings.Get().Engine["audio.volume"]; ok {
		fmt.Sscanf(s, "%d", &v)
	}
	return max(0, min(200, v))
}

// SetVolume stores the volume and, when a game is running, applies it to the engine at once.
func (e *Emulator) SetVolume(p int) error {
	p = max(0, min(200, p))
	val := fmt.Sprint(p)
	if err := e.SetGlobal(map[string]*string{"audio.volume": &val}); err != nil {
		return err
	}
	if st := e.State(); st.Running {
		if h, err := e.Host(); err == nil {
			h.SetVolume(p)
		}
		st.Volume = p
		e.setState(st)
	}
	return nil
}

// Status summarises the engine for the UI.
func (e *Emulator) Status() map[string]any {
	checking := e.startupCheck.Load()
	ok, why := false, ""
	if !checking {
		ok, why = e.EngineAvailable()
	}
	return map[string]any{
		"installed": ok, "problem": why, "checking": checking, "dataDir": e.DataDir(), "keys": e.KeysPresent(),
		"firmware": e.FirmwarePresent(), "vcRuntime": vcRuntimeAvailable(e.Builds.ActiveDir()), "vulkan": vulkanLoaderPresent(), "state": e.State(),
		"inputProfiles": e.InputProfiles(), "volume": e.Volume(), "independent": e.independentStatus(),
	}
}

// independentStatus describes the independent NEXUS engine for Settings › NEXUS Engine: whether
// this NEXUS has it, whether it is chosen, whether it is the one loaded now (a change takes effect
// when NEXUS starts again), its version and any problem with its files.
func (e *Emulator) independentStatus() map[string]any {
	b := e.Builds
	st := map[string]any{"present": b.IndependentPresent(), "selected": e.app.Settings.Get().Emulator.IndependentEngine,
		"keepGoing": e.app.Settings.Get().Emulator.IndependentKeepGoing, "describe": e.app.Settings.Get().Emulator.IndependentDescribe}
	if !b.IndependentPresent() {
		return st
	}
	if r := lastMissingReport(e.DataDir()); r != nil {
		for _, g := range e.app.Library.Games() {
			if g.TitleID != "" && strings.EqualFold(g.TitleID, r.Name) {
				r.Title = g.Title
				break
			}
		}
		st["report"] = r
	}
	m, err := verifyBuild(b.IndependentDir())
	st["version"] = m.Version
	if err != nil {
		st["problem"] = err.Error()
	}
	e.mu.Lock()
	st["inUse"] = e.host != nil && e.hostDir == b.IndependentDir()
	st["loaded"] = e.host != nil
	e.mu.Unlock()
	return st
}

// MissingReport is what a session of the independent engine asked for that the engine does not have, or
// could not show: written by the engine to independent/reports/<title id>.txt, one line each.
type MissingReport struct {
	Name  string   `json:"name"` // the title id, or a homebrew program's file name
	Title string   `json:"title,omitempty"`
	Time  int64    `json:"time"`
	Lines []string `json:"lines"`
}

// lastMissingReport reads the newest one (nil when there is none).
func lastMissingReport(dataDir string) *MissingReport {
	dir := filepath.Join(dataDir, "independent", "reports")
	entries, _ := os.ReadDir(dir)
	var r *MissingReport
	var newest time.Time
	for _, en := range entries {
		fi, err := en.Info()
		if err != nil || !fi.Mode().IsRegular() || filepath.Ext(en.Name()) != ".txt" || (r != nil && !fi.ModTime().After(newest)) {
			continue
		}
		newest = fi.ModTime()
		r = &MissingReport{Name: strings.TrimSuffix(en.Name(), ".txt"), Time: newest.Unix()}
	}
	if r == nil {
		return nil
	}
	b, err := os.ReadFile(filepath.Join(dir, r.Name+".txt"))
	if err != nil {
		return nil
	}
	for _, l := range strings.Split(string(b), "\n") {
		if l = strings.TrimSpace(l); l != "" {
			r.Lines = append(r.Lines, l)
		}
	}
	return r
}

// nexusLaunchError turns what the engine reports into a NEXUS message. The engine's own text
// (which may name upstream components) is kept for the technical details and the diagnostic log.
func nexusLaunchError(code, engineMsg string, started bool) *LaunchError {
	le := &LaunchError{Code: firstNonEmpty(code, "crash")}
	switch code {
	case "unsupported-file", "memory", "cpu", "gpu", "load":
		// these messages are written by the NEXUS engine itself
		le.Message = firstNonEmpty(engineMsg, "The game could not be started.")
	case "engine": // the independent engine: it names what it does not have, or the game's own fault
		le.Message = "NEXUS could not go on with this game."
		le.Detail = engineMsg + "\n\nThe production engine can be chosen again in Settings › NEXUS Engine."
	default:
		if started {
			le.Message = "The game stopped unexpectedly."
			le.Detail = "The NEXUS engine stopped while the game was running. Your play time up to this point was saved. Try again; if it keeps happening, check the game's settings (try Restore defaults) and the diagnostic log."
		} else {
			le.Message = "NEXUS could not start this game."
			le.Detail = "The NEXUS engine could not prepare the game. Check that your keys and firmware are installed (Settings › System files) and that the game file is complete. The diagnostic log has the technical details."
		}
	}
	return le
}

// writeDiagnostic writes a diagnostic log for a failed or crashed session and returns its path.
func (e *Emulator) writeDiagnostic(st RunState, le *LaunchError, tail string) string {
	dir := filepath.Join(e.app.Paths.Logs, "diagnostics")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return ""
	}
	name := "session-" + time.Now().Format("20060102-150405") + ".txt"
	var b strings.Builder
	fmt.Fprintf(&b, "NEXUS %s diagnostic log\n%s\n\n", AppVersion, time.Now().Format(time.RFC1123))
	fmt.Fprintf(&b, "Game: %s (%s)\nUser: %s\nEngine: %s\n\n", st.Title, st.GameKey, st.ProfileID, e.Identity().Name())
	fmt.Fprintf(&b, "Shown to the user: %s\n%s\n\n%s\n", le.Message, le.Detail, le.Technical)
	if tail == "" {
		b.WriteString("\n(no error lines in the engine log)\n")
	}
	fmt.Fprintf(&b, "\nFull engine log: %s\n", filepath.Join(e.DataDir(), "log", "eden_log.txt"))
	p := filepath.Join(dir, name)
	if err := os.WriteFile(p, []byte(b.String()), 0o644); err != nil {
		return ""
	}
	return p
}

// primaryRefresh: the refresh rate of the main display (0 if unknown).
func primaryRefresh(h Hardware) int {
	if d := h.PrimaryDisplay(); d != nil {
		return d.RefreshHz
	}
	return 0
}

// recordKey is the recording shortcut the engine reports ("" when recording is off).
func recordKey(s GlobalSettings) string {
	if !s.Recording.Enabled {
		return ""
	}
	return s.Recording.Key
}

// checkMemoryLayout refuses a memory layout (memory.layout) the PC cannot back: the engine
// reserves the whole emulated DRAM in host memory, and the system, NEXUS and the graphics driver
// need about 4 GB besides. Switch 2 games always use 12 GB (the engine decides that itself).
func (e *Emulator) checkMemoryLayout(g *Game, s GlobalSettings) error {
	layout := s.Engine["memory.layout"]
	if g != nil {
		if v, ok := gameNexusSettings(e.app.Library.GP.Get(g.Key))["memory.layout"]; ok && v != "" {
			layout = v
		}
	}
	gb, _ := strconv.Atoi(layout)
	// Switch 2 programs always get the 12 GB layout from the engine: the console has 12 GB and the
	// games size their memory from it. The engine reserves those 12 GB as address space backed by
	// a sparse memory file (host_memory.cpp: memfd + ftruncate, MAP_NORESERVE), so only what the
	// game actually touches takes RAM. Warn only where that can really run out (docs/research/
	// OOT_STEAM_DECK.md, "DRAM"), and say why a 16 GB device shows less.
	if g != nil && isSwitch2Title(g.TitleID) {
		hw := e.app.DetectHardware(false)
		if msg := switch2MemoryNote(g.Title, hw); msg != "" {
			e.app.Log.Printf("engine: Switch 2 game with %d MB of RAM: %s", hw.Memory.TotalMB, msg)
			if hw.Memory.TotalMB < 12*1024 || e.firstMemoryNote(g.Key) {
				e.app.Events.Emit("launch.warning", map[string]any{"message": msg})
			}
		}
	}
	if gb <= 4 || g != nil && isSwitch2Title(g.TitleID) {
		return nil // Switch 2 programs get 12 GB from the engine whatever is set (warned above)
	}
	total := e.app.DetectHardware(false).Memory.TotalMB
	if total <= 0 {
		return nil // unknown: the engine reports a failed allocation itself
	}
	if need := int64(gb+4) * 1024; total < need-512 { // installed RAM shows a little under its size
		return fmt.Errorf("This game is set to %d GB of emulated memory, which needs a PC with at least %d GB of RAM; this PC has %.0f GB. Choose a smaller memory layout in the game's settings (Memory layout) or in Emulation settings.",
			gb, gb+4, float64(total)/1024)
	}
	if gb >= 10 {
		e.app.Log.Printf("engine: experimental %d GB memory layout", gb)
	}
	return nil
}

// toggleUIFullscreen flips the NEXUS window's full screen atomically where the window supports it.
func toggleUIFullscreen(ui UIHost) {
	if t, ok := ui.(interface{ ToggleFullscreen() bool }); ok {
		t.ToggleFullscreen()
		return
	}
	ui.SetFullscreen(!ui.IsFullscreen())
}

// sessionFrameGenOn: the session's config turns frame generation on.
func sessionFrameGenOn(cfg string) bool {
	ini, _ := LoadIni(cfg)
	if ini == nil {
		return false
	}
	v, _ := ini.GetSetting("Renderer", "frame_gen")
	return v == "true" || v == "1"
}

// frameGenShown is what NEXUS shows about frame generation: nothing while it is off or the
// engine does not report it, otherwise the engine's own state (never the setting alone).
func frameGenShown(fg *FrameGenStatus, on bool) string {
	if !on || fg == nil {
		return ""
	}
	return fg.State
}

// steamDeckFirstLaunch: the first time a Switch 2 game starts on a Steam Deck and the user has
// not set anything for it, NEXUS applies its Steam Deck settings for that game (optimize.go,
// steamDeckSwitch2) once, as a game-specific optimisation that Game settings › Optimise can
// restore. The global settings are not touched, and nothing is applied a second time.
func (e *Emulator) steamDeckFirstLaunch(g *Game) {
	if g == nil || !isSwitch2Title(g.TitleID) || !isSteamDeckHW(e.app.DetectHardware(false)) {
		return
	}
	if len(gameNexusSettings(e.app.Library.GP.Get(g.Key))) > 0 || e.OptBackupInfo(g.Key) != nil {
		return
	}
	if _, err := e.ApplyPlan(OptBalanced, g.Key, nil); err != nil {
		e.app.Log.Printf("optimiser: Steam Deck settings for %s: %v", g.Title, err)
		return
	}
	e.app.Log.Printf("optimiser: Steam Deck settings applied to %s (first start on this Deck)", g.Title)
	e.app.Events.Emit("launch.warning", map[string]any{"message": "Steam Deck settings were applied to " + g.Title + " (handheld mode, about 810p, steady 30 fps). Game settings › Optimise for my device changes or restores them."})
}

// av1MoviesFor: whether the engine decodes the game's AV1 movies (setting adv.av1_movies, on
// unless switched off for all games or this one).
func (e *Emulator) av1MoviesFor(g *Game) bool {
	v := e.app.Settings.Get().Engine["adv.av1_movies"]
	if g != nil && e.app.Library != nil {
		if gv, ok := gameNexusSettings(e.app.Library.GP.Get(g.Key))["adv.av1_movies"]; ok && gv != "" {
			v = gv
		}
	}
	on := v != "false"
	if !on && g != nil {
		e.app.Log.Printf("engine: AV1 movies switched off for %s (setting)", g.Title)
	}
	return on
}

// switch2MemoryNote: what to tell a user starting a Switch 2 game on a device with less than
// 16 GB of RAM visible (empty: nothing to say).
func switch2MemoryNote(title string, hw Hardware) string {
	total := hw.Memory.TotalMB
	if total <= 0 || total >= 16*1024-768 {
		return ""
	}
	gb := float64(total) / 1024
	if total < 12*1024 {
		return fmt.Sprintf("%s is a Switch 2 game. Switch 2 games are given the console's 12 GB of memory, and this device has %.1f GB of RAM: the game may close when it runs out. Close other programs first.", title, gb)
	}
	if isSteamDeckHW(hw) {
		return fmt.Sprintf("%s is a Switch 2 game and gets the console's 12 GB of memory (required; NEXUS sets it). Your Steam Deck has 16 GB, of which the system shows %.1f GB: the rest is reserved for graphics and firmware. Only memory the game actually uses takes RAM, so this usually fits; if the game closes during play, close other programs.", title, gb)
	}
	return fmt.Sprintf("%s is a Switch 2 game and gets the console's 12 GB of memory (required; NEXUS sets it). This PC shows %.1f GB of RAM. Only memory the game actually uses takes RAM, so this usually fits; if the game closes during play, close other programs.", title, gb)
}

// firstMemoryNote: true the first time a game's memory note is shown on this device.
func (e *Emulator) firstMemoryNote(key string) bool {
	p := filepath.Join(e.app.Paths.System, "memory-notes.json")
	seen := map[string]bool{}
	_ = readJSONFile(p, &seen)
	if seen[key] {
		return false
	}
	seen[key] = true
	_ = writeJSONAtomic(p, seen)
	return true
}
