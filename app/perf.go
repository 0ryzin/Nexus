package main

// NEXUS Performance Monitor: the metrics shown in the in-game overlay (overlay_windows.go) and
// in the preview in Settings. Every value is measured; what this PC cannot measure is reported as
// unavailable, never estimated:
//   - FPS: frames the engine presented in the last second (from its frame counter);
//     frame time: the average time per presented frame over that second.
//   - CPU utilisation: whole-system, from the OS's CPU times.
//   - GPU utilisation and GPU memory in use: Windows' GPU performance counters (all vendors).
//   - GPU temperature: NVIDIA cards through the driver's NVML library; others: unavailable.
//   - CPU temperature: unavailable (Windows offers no reliable sensor API to applications).
//   - RAM in use / total, and the configured memory speed (SMBIOS), which is a speed, not usage.
// Sampling happens only while the overlay or the preview is shown, at most twice a second.

import (
	"fmt"
	"slices"
	"strings"
	"sync"
	"time"
)

type PerfSample struct {
	At         int64         `json:"at"`
	Engine     string        `json:"engine,omitempty"`   // INDEPENDENT or PRODUCTION while a game runs: a reading belongs to one of the two
	FPS        *float64      `json:"fps"`                // presented frames per second (nil: no game)
	FrameMs    *float64      `json:"frameMs"`            // average frame time over the last second
	CPU        *float64      `json:"cpu"`                // % of all cores
	CPUTemp    *float64      `json:"cpuTemp"`            // °C
	GPU        *float64      `json:"gpu"`                // % (3D engine, busiest adapter)
	GPUTemp    *float64      `json:"gpuTemp"`            // °C
	VRAMUsedMB *float64      `json:"vramUsedMb"`         // dedicated GPU memory in use
	VRAMMB     *float64      `json:"vramMb"`             // dedicated GPU memory size
	RAMUsedMB  *float64      `json:"ramUsedMb"`          // system memory in use
	RAMMB      *float64      `json:"ramMb"`              // installed system memory
	RAMOwnMB   *float64      `json:"ramOwnMb,omitempty"` // of the memory in use: NEXUS's own, the running game included
	RAMSpeed   *float64      `json:"ramSpeedMts"`        // configured memory speed, MT/s
	CPUMHz     *float64      `json:"cpuMhz,omitempty"`   // current processor clock (average of the cores)
	GPUMHz     *float64      `json:"gpuMhz,omitempty"`   // current graphics clock
	PowerW     *float64      `json:"powerW,omitempty"`   // processor package / APU power (Steam Deck: the whole APU)
	BatteryPct *float64      `json:"batteryPct,omitempty"`
	BatteryW   *float64      `json:"batteryW,omitempty"` // battery draw (discharging) or charge rate
	Charging   bool          `json:"charging,omitempty"`
	Shaders    *ShaderStatus `json:"shaders,omitempty"` // this session's shaders (engine 0.8)
	Notes      []string      `json:"notes,omitempty"`
	// 0.9.8
	AvgFPS *float64 `json:"avgFps,omitempty"` // average of the last 30 s of play
	// ShownFPS (0.9.10): frames shown per second INCLUDING the ones frame generation adds; set
	// only while frame generation is running. FPS stays the frames the game itself rendered.
	ShownFPS   *float64  `json:"shownFps,omitempty"`
	Low1FPS    *float64  `json:"low1Fps,omitempty"`    // 1% low over the last 1000 frames (engine)
	FrameTimes []float64 `json:"frameTimes,omitempty"` // the last frame times, ms (engine)
	Title      string    `json:"title,omitempty"`
	Version    string    `json:"version,omitempty"`
	Mode       string    `json:"mode,omitempty"`       // Docked | Handheld (the session's setting)
	Resolution string    `json:"resolution,omitempty"` // e.g. "2× · 3840×2160" (Switch 1) or "2×"
	Upscaling  string    `json:"upscaling,omitempty"`  // the upscaling filter, e.g. "FSR 1"
	Enhance    []string  `json:"enhance,omitempty"`    // other enhancements in use, e.g. frame generation
}

var PerfMetrics = []EmuChoice{{"fps", "FPS"}, {"frametime", "Frame time"}, {"cpu", "CPU usage"}, {"cputemp", "CPU temperature"},
	{"gpu", "GPU usage"}, {"gputemp", "GPU temperature"}, {"vram", "GPU memory"}, {"ram", "RAM usage"}, {"ramspeed", "RAM speed"},
	{"shaders", "Shader compilation"}, {"clocks", "CPU and GPU clocks"}, {"power", "Power draw"}, {"battery", "Battery"},
	{"avgfps", "Average FPS"}, {"shownfps", "FPS shown (with generated frames)"}, {"low1", "1% low FPS"}, {"framegraph", "Frame-time graph"}, {"mode", "Docked or handheld"},
	{"resolution", "Resolution"}, {"upscaling", "Upscaling and enhancements"}, {"title", "Game title"}, {"version", "NEXUS version"}}

type perfSampler struct {
	mu         sync.Mutex
	lastFrames uint64
	lastGen    uint64
	lastAt     time.Time
	genFPS     float64
	fps        float64
	haveFPS    bool
	sys        sysSampler // platform part (perf_windows.go / perf_other.go)
	last       PerfSample
	lastTaken  time.Time
	// 0.9.8: frame rates of the last 30 s (average FPS) and what the session runs with
	hist      []float64
	sessionAt int64
	session   perfSession
}

// perfSession: the settings the engine was started with (its session configuration), read once
// per game: what the engine really runs with, not what Settings shows now.
type perfSession struct {
	title, mode, resolution, upscaling string
	enhance                            []string
}

var scalingFilters = map[string]string{"0": "Nearest", "1": "Bilinear", "2": "Bicubic", "3": "Gaussian", "4": "Lanczos",
	"5": "ScaleForce", "6": "FSR 1", "7": "Area", "15": "FSR 3"}
var resolutionScales = map[string]float64{"1": 0.5, "2": 0.75, "3": 1, "4": 1.25, "5": 1.5, "6": 2, "7": 3, "8": 4}

func readPerfSession(e *Emulator, st RunState) perfSession {
	ps := perfSession{title: st.Title}
	ini, err := LoadIni(e.SessionPath())
	if err != nil {
		return ps
	}
	docked := true
	if v, ok := ini.GetSetting("System", "use_docked_mode"); ok {
		docked = v != "0" && v != "false"
	}
	ps.mode = map[bool]string{true: "Docked", false: "Handheld"}[docked]
	if v, ok := ini.GetSetting("Renderer", "resolution_setup"); ok {
		if k, ok := resolutionScales[v]; ok {
			ps.resolution = strings.TrimSuffix(fmt.Sprintf("%.2f", k), "0")
			ps.resolution = strings.TrimSuffix(strings.TrimSuffix(ps.resolution, "0"), ".") + "×"
			// Switch 1 games render at 1280×720 handheld and 1920×1080 docked before scaling;
			// Switch 2 games choose their own resolution, so only the scale is shown
			if g, ok := e.app.Library.Get(st.GameKey); ok && !isSwitch2Title(g.TitleID) {
				w, h := 1280.0, 720.0
				if docked {
					w, h = 1920, 1080
				}
				ps.resolution += fmt.Sprintf(" · %.0f×%.0f", w*k, h*k)
			}
		}
	}
	if v, ok := ini.GetSetting("Renderer", "scaling_filter"); ok {
		ps.upscaling = scalingFilters[v]
	}
	if v, ok := ini.GetSetting("Renderer", "frame_gen"); ok && (v == "true" || v == "1") {
		ps.enhance = append(ps.enhance, "Frame generation")
	}
	if v, ok := ini.GetSetting("Renderer", "nvidia_dlss"); ok && (v == "true" || v == "1") {
		ps.enhance = append(ps.enhance, "DLSS")
	}
	return ps
}

var perf = &perfSampler{}

func fptr(v float64) *float64 { return &v }

// Sample returns current metrics (cached for 400 ms so several viewers cost one measurement).
func (p *perfSampler) Sample(e *Emulator) PerfSample {
	p.mu.Lock()
	defer p.mu.Unlock()
	if time.Since(p.lastTaken) < 400*time.Millisecond {
		return p.last
	}
	s := PerfSample{At: time.Now().UnixMilli()}
	// FPS from the engine's presented-frame counter
	if st := e.State(); st.Running && st.Phase == "playing" && !st.Suspended {
		if h := e.hostIfLoaded(); h != nil {
			es := h.Status()
			now := time.Now()
			if !p.lastAt.IsZero() && es.Frames >= p.lastFrames {
				dt := now.Sub(p.lastAt).Seconds()
				if dt > 0.2 {
					p.fps, p.haveFPS = float64(es.Frames-p.lastFrames)/dt, true
					var gen uint64
					if es.FrameGen != nil && es.FrameGen.State == "running" {
						gen = es.FrameGen.Generated
					}
					if gen >= p.lastGen && gen > 0 {
						p.genFPS = float64(gen-p.lastGen) / dt
					} else {
						p.genFPS = 0
					}
					p.lastGen = gen
					p.lastFrames, p.lastAt = es.Frames, now
				}
			} else {
				p.lastFrames, p.lastAt = es.Frames, now
			}
			s.Shaders = es.Shaders
			s.Engine = "PRODUCTION"
			if e.Identity().Independent {
				s.Engine = "INDEPENDENT"
			}
			if p.haveFPS {
				s.FPS = fptr(p.fps)
				if p.genFPS > 0 {
					s.ShownFPS = fptr(p.fps + p.genFPS)
				}
				if p.fps > 0 {
					s.FrameMs = fptr(1000 / p.fps)
				}
				p.hist = append(p.hist, p.fps)
				if len(p.hist) > 60 { // about 30 s at two samples a second
					p.hist = p.hist[len(p.hist)-60:]
				}
			}
			if len(es.FrameTimes) > 0 {
				s.FrameTimes = es.FrameTimes
			}
			if es.Low1FPS > 0 {
				s.Low1FPS = fptr(es.Low1FPS)
			}
			if es.FrameGen != nil && es.FrameGen.State != "running" && slices.Contains(p.session.enhance, "Frame generation") {
				s.Notes = append(s.Notes, "Frame generation is switched on but not running ("+es.FrameGen.State+").")
			}
		}
		if p.sessionAt != st.Started {
			p.sessionAt, p.session, p.hist = st.Started, readPerfSession(e, st), nil
		}
		if len(p.hist) >= 4 {
			sum := 0.0
			for _, v := range p.hist {
				sum += v
			}
			s.AvgFPS = fptr(sum / float64(len(p.hist)))
		}
		s.Title, s.Mode, s.Resolution, s.Upscaling = p.session.title, p.session.mode, p.session.resolution, p.session.upscaling
		s.Enhance = p.session.enhance
	} else {
		p.lastAt, p.haveFPS = time.Time{}, false
	}
	s.Version = AppVersion
	p.sys.fill(&s)
	p.last, p.lastTaken = s, time.Now()
	return s
}

// hostIfLoaded returns the engine host without loading it.
func (e *Emulator) hostIfLoaded() EngineHost {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.host
}

// formatPerf renders the chosen metrics as one line; unavailable values read "N/A".
func formatPerf(s PerfSample, metrics []string, sep string) string {
	na := "N/A"
	f := func(v *float64, format string) string {
		if v == nil {
			return na
		}
		return fmt.Sprintf(format, *v)
	}
	var parts []string
	if s.Engine != "" {
		parts = append(parts, "Engine "+strings.ToLower(s.Engine))
	}
	for _, m := range metrics {
		switch m {
		case "fps":
			parts = append(parts, "FPS "+f(s.FPS, "%.0f"))
		case "frametime":
			parts = append(parts, "Frame "+f(s.FrameMs, "%.1f ms"))
		case "cpu":
			parts = append(parts, "CPU "+f(s.CPU, "%.0f%%"))
		case "cputemp":
			parts = append(parts, "CPU "+f(s.CPUTemp, "%.0f °C"))
		case "gpu":
			parts = append(parts, "GPU "+f(s.GPU, "%.0f%%"))
		case "gputemp":
			parts = append(parts, "GPU "+f(s.GPUTemp, "%.0f °C"))
		case "vram":
			v := na
			if s.VRAMUsedMB != nil {
				v = fmt.Sprintf("%.1f", *s.VRAMUsedMB/1024)
				if s.VRAMMB != nil {
					v += fmt.Sprintf(" / %.0f", *s.VRAMMB/1024)
				}
				v += " GB"
			}
			parts = append(parts, "VRAM "+v)
		case "ram":
			v := na
			if s.RAMUsedMB != nil && s.RAMMB != nil {
				v = fmt.Sprintf("%.1f / %.0f GB", *s.RAMUsedMB/1024, *s.RAMMB/1024)
				if s.RAMOwnMB != nil { // (what other programs use is not the game's)
					v = fmt.Sprintf("%.1f GB (PC %s)", *s.RAMOwnMB/1024, v)
				}
			}
			parts = append(parts, "RAM "+v)
		case "ramspeed":
			parts = append(parts, "RAM "+f(s.RAMSpeed, "%.0f MT/s"))
		case "shaders":
			seg := shaderSegment(s.Shaders)
			parts = append(parts, strings.TrimSpace("Shaders "+seg.Value+" "+seg.Unit))
		}
	}
	return strings.Join(parts, sep)
}

func clampF(v, lo, hi float64) float64 {
	if v < lo {
		return lo
	}
	if v > hi {
		return hi
	}
	return v
}

// ---------- the in-game HUD's content and geometry (drawn by overlay_windows.go; shared so it is
// tested on every platform and shown the same way in the Settings preview)

// PerfSeg is one reading in the HUD: a short coloured label, the value, its unit.
type PerfSeg struct {
	Kind  string `json:"kind"` // fps | frame | cpu | gpu | mem | temp | info | graph
	Label string `json:"label"`
	Value string `json:"value"`
	Unit  string `json:"unit,omitempty"`
	// Graph (kind "graph"): frame times in ms, oldest first, drawn as a line
	Graph []float64 `json:"graph,omitempty"`
}

// perfSegments: the chosen metrics, in order; temperatures are attached to their CPU/GPU reading
// when both are chosen (as one "CPU 42% 61°C" group). Unmeasurable values read "N/A".
func perfSegments(s PerfSample, metrics []string) []PerfSeg {
	num := func(v *float64, format string) string {
		if v == nil {
			return "N/A"
		}
		return fmt.Sprintf(format, *v)
	}
	unit := func(v *float64, u string) string {
		if v == nil {
			return ""
		}
		return u
	}
	has := map[string]bool{}
	for _, m := range metrics {
		has[m] = true
	}
	var out []PerfSeg
	if s.Engine != "" {
		out = append(out, PerfSeg{Kind: "info", Label: "ENGINE", Value: s.Engine})
	}
	for _, m := range metrics {
		switch m {
		case "fps":
			out = append(out, PerfSeg{Kind: "fps", Label: "FPS", Value: num(s.FPS, "%.0f"), Unit: ""})
		case "frametime":
			out = append(out, PerfSeg{Kind: "frame", Label: "FRAME", Value: num(s.FrameMs, "%.1f"), Unit: unit(s.FrameMs, "ms")})
		case "cpu":
			out = append(out, PerfSeg{Kind: "cpu", Label: "CPU", Value: num(s.CPU, "%.0f"), Unit: unit(s.CPU, "%")})
			if has["cputemp"] && s.CPUTemp != nil {
				out = append(out, PerfSeg{Kind: "temp", Label: "", Value: num(s.CPUTemp, "%.0f"), Unit: "°C"})
			}
		case "cputemp":
			if !has["cpu"] || s.CPUTemp == nil {
				out = append(out, PerfSeg{Kind: "temp", Label: "CPU", Value: num(s.CPUTemp, "%.0f"), Unit: unit(s.CPUTemp, "°C")})
			}
		case "gpu":
			out = append(out, PerfSeg{Kind: "gpu", Label: "GPU", Value: num(s.GPU, "%.0f"), Unit: unit(s.GPU, "%")})
			if has["gputemp"] && s.GPUTemp != nil {
				out = append(out, PerfSeg{Kind: "temp", Label: "", Value: num(s.GPUTemp, "%.0f"), Unit: "°C"})
			}
		case "gputemp":
			if !has["gpu"] || s.GPUTemp == nil {
				out = append(out, PerfSeg{Kind: "temp", Label: "GPU", Value: num(s.GPUTemp, "%.0f"), Unit: unit(s.GPUTemp, "°C")})
			}
		case "vram":
			v, u := "N/A", ""
			if s.VRAMUsedMB != nil {
				v, u = fmt.Sprintf("%.1f", *s.VRAMUsedMB/1024), "GB"
				if s.VRAMMB != nil {
					u = fmt.Sprintf("/ %.0f GB", *s.VRAMMB/1024)
				}
			}
			out = append(out, PerfSeg{Kind: "mem", Label: "VRAM", Value: v, Unit: u})
		case "ram":
			v, u := "N/A", ""
			if s.RAMUsedMB != nil && s.RAMMB != nil {
				v, u = fmt.Sprintf("%.1f", *s.RAMUsedMB/1024), fmt.Sprintf("/ %.0f GB", *s.RAMMB/1024)
				if s.RAMOwnMB != nil {
					v, u = fmt.Sprintf("%.1f", *s.RAMOwnMB/1024), fmt.Sprintf("GB (PC %.1f / %.0f)", *s.RAMUsedMB/1024, *s.RAMMB/1024)
				}
			}
			out = append(out, PerfSeg{Kind: "mem", Label: "RAM", Value: v, Unit: u})
		case "ramspeed":
			out = append(out, PerfSeg{Kind: "mem", Label: "RAM", Value: num(s.RAMSpeed, "%.0f"), Unit: unit(s.RAMSpeed, "MT/s")})
		case "shaders":
			out = append(out, shaderSegment(s.Shaders))
		case "clocks":
			if s.CPUMHz != nil {
				out = append(out, PerfSeg{Kind: "cpu", Label: "CPU", Value: fmt.Sprintf("%.1f", *s.CPUMHz/1000), Unit: "GHz"})
			} else {
				out = append(out, PerfSeg{Kind: "cpu", Label: "CPU CLK", Value: "N/A", Unit: ""})
			}
			out = append(out, PerfSeg{Kind: "gpu", Label: "GPU", Value: num(s.GPUMHz, "%.0f"), Unit: unit(s.GPUMHz, "MHz")})
		case "power":
			out = append(out, PerfSeg{Kind: "temp", Label: "POWER", Value: num(s.PowerW, "%.1f"), Unit: unit(s.PowerW, "W")})
		case "battery":
			v, u := "N/A", ""
			if s.BatteryPct != nil {
				v, u = fmt.Sprintf("%.0f", *s.BatteryPct), "%"
				if s.BatteryW != nil {
					sign := "−"
					if s.Charging {
						sign = "+"
					}
					u += fmt.Sprintf(" %s%.1f W", sign, *s.BatteryW)
				}
			}
			out = append(out, PerfSeg{Kind: "mem", Label: "BAT", Value: v, Unit: u})
		case "avgfps":
			out = append(out, PerfSeg{Kind: "fps", Label: "AVG", Value: num(s.AvgFPS, "%.0f"), Unit: unit(s.AvgFPS, "fps")})
		case "shownfps":
			if s.ShownFPS != nil { // only while frames are being generated: never a number for none
				out = append(out, PerfSeg{Kind: "fps", Label: "SHOWN", Value: num(s.ShownFPS, "%.0f"), Unit: unit(s.ShownFPS, "fps incl. generated")})
			}
		case "low1":
			out = append(out, PerfSeg{Kind: "fps", Label: "1% LOW", Value: num(s.Low1FPS, "%.0f"), Unit: unit(s.Low1FPS, "fps")})
		case "framegraph":
			if len(s.FrameTimes) >= 2 {
				mx := slices.Max(s.FrameTimes)
				out = append(out, PerfSeg{Kind: "graph", Label: "FRAME", Graph: s.FrameTimes, Unit: fmt.Sprintf("max %.0f ms", mx)})
			} else {
				out = append(out, PerfSeg{Kind: "frame", Label: "GRAPH", Value: "N/A"})
			}
		case "mode":
			out = append(out, PerfSeg{Kind: "info", Label: "MODE", Value: orNA(s.Mode)})
		case "resolution":
			out = append(out, PerfSeg{Kind: "info", Label: "RES", Value: orNA(s.Resolution)})
		case "upscaling":
			v := s.Upscaling
			if len(s.Enhance) > 0 {
				v = strings.TrimPrefix(v+" + "+strings.Join(s.Enhance, " + "), " + ")
			}
			out = append(out, PerfSeg{Kind: "info", Label: "UPSCALE", Value: orNA(v)})
		case "title":
			if s.Title != "" {
				out = append(out, PerfSeg{Kind: "info", Label: "", Value: s.Title})
			}
		case "version":
			out = append(out, PerfSeg{Kind: "info", Label: "NEXUS", Value: s.Version})
		}
	}
	return out
}

func orNA(v string) string {
	if v == "" {
		return "N/A"
	}
	return v
}

// hudSegments: the readings for a density. compact (or minimised): the frame rate and frame time
// only; standard: the chosen readings; detailed: those, plus average and 1% low frame rate and the
// frame-time graph unless already chosen.
func hudSegments(s PerfSample, cfg PerfMonitorSettings) []PerfSeg {
	metrics := cfg.Metrics
	switch {
	case cfg.Minimised || cfg.Density == "compact" || cfg.Layout == "fps" && cfg.Density == "":
		metrics = []string{"fps", "frametime"}
	case cfg.Density == "detailed":
		metrics = slices.Clone(metrics)
		for _, m := range []string{"avgfps", "low1", "framegraph"} {
			if !slices.Contains(metrics, m) {
				metrics = append(metrics, m)
			}
		}
	}
	return perfSegments(s, metrics)
}

// hudBox is where the HUD goes on screen. A strip fills X..X+W; a fitted box (Fit) is as wide as
// its readings, and the platform's drawing puts it at X + Anchor×(W - its width), so a box at the
// right edge stays there whatever its width.
type hudBox struct {
	X, Y, W, H int32
	Fit        bool
	Anchor     float64
	// Rows (0.9.9, the square shape): the readings one per line, each line H high; the box is
	// Rows×H high and as wide as its widest line
	Rows   int32
	Bottom bool // at the bottom: fewer lines than Rows move down, so the box keeps its bottom edge
}

// hudSquare: the square shape (one reading per line), not for the compact density, which is
// two short readings.
func hudSquare(cfg PerfMonitorSettings) bool {
	return cfg.Shape == "square" && !(cfg.Minimised || cfg.Density == "compact" || cfg.Layout == "fps" && cfg.Density == "")
}

// hudPlace: the strip at the top or bottom of the game's picture, the compact box in its corner,
// or the floating box at its place (fractions of the picture's free space, so it follows the
// picture through moves, resizes and F11 and never ends up outside it).
func hudPlace(img pxRect, cfg PerfMonitorSettings) hudBox {
	h := hudBarHeight(img, cfg.Scale)
	compact := cfg.Minimised || cfg.Density == "compact" || cfg.Layout == "fps" && cfg.Density == ""
	if hudSquare(cfg) && cfg.Position != "float" {
		m := h / 3
		y := img.T + m
		if cfg.Position == "bottom" {
			y = img.B - rows(cfg)*h - m
		}
		return hudBox{X: img.L + m, Y: y, W: img.W() - 2*m, H: h, Fit: true, Rows: rows(cfg), Bottom: cfg.Position == "bottom"}
	}
	if hudSquare(cfg) {
		fy := clampF(cfg.FloatY, 0, 1)
		y := img.T + int32(fy*float64(max(0, img.H()-rows(cfg)*h)))
		return hudBox{X: img.L, Y: y, W: img.W(), H: h, Fit: true, Anchor: clampF(cfg.FloatX, 0, 1), Rows: rows(cfg)}
	}
	switch {
	case cfg.Position == "float":
		fy := clampF(cfg.FloatY, 0, 1)
		y := img.T + int32(fy*float64(max(0, img.H()-h)))
		return hudBox{X: img.L, Y: y, W: img.W(), H: h, Fit: true, Anchor: clampF(cfg.FloatX, 0, 1)}
	case compact:
		m := h / 3
		y := img.T + m
		if cfg.Position == "bottom" {
			y = img.B - h - m
		}
		return hudBox{X: img.L + m, Y: y, W: img.W() - 2*m, H: h, Fit: true}
	}
	y := img.T
	if cfg.Position == "bottom" {
		y = img.B - h
	}
	return hudBox{X: img.L, Y: y, W: img.W(), H: h}
}

// rows: how many lines the square shape has (one per reading of the density).
func rows(cfg PerfMonitorSettings) int32 {
	return int32(max(1, len(hudSegments(PerfSample{}, cfg))))
}

// hudFloatAt: the floating box's place as fractions, from where it was dropped (box x, y, w, h on
// screen) inside the game's picture.
func hudFloatAt(img pxRect, x, y, w, h int32) (fx, fy float64) {
	if free := img.W() - w; free > 0 {
		fx = clampF(float64(x-img.L)/float64(free), 0, 1)
	}
	if free := img.H() - h; free > 0 {
		fy = clampF(float64(y-img.T)/float64(free), 0, 1)
	}
	return fx, fy
}

// graphWidth: the width of a frame-time graph in a strip of height h.
func graphWidth(h int32) int32 { return h * 4 }

// graphPoints: the graph's line as y offsets (0 = top) in a box of height gh, one per column of
// width gw; the scale is at least 33.3 ms (30 fps) so a steady 60 fps sits low and a stutter
// stands out.
func graphPoints(vals []float64, gw, gh int32) []int32 {
	if len(vals) < 2 || gw < 2 || gh < 2 {
		return nil
	}
	top := max(slices.Max(vals), 33.3)
	out := make([]int32, gw)
	for x := int32(0); x < gw; x++ {
		v := vals[int(int64(x)*int64(len(vals)-1)/int64(gw-1))]
		out[x] = gh - 1 - int32(clampF(v/top, 0, 1)*float64(gh-1))
	}
	return out
}

// plotGraph draws the graph's line into a 32-bit pixel buffer of width stride at (x0, y0),
// joining the columns, in colour c (Windows HUD).
func plotGraph(px []uint32, stride int32, x0, y0, gw, gh int32, vals []float64, c uint32) {
	pts := graphPoints(vals, gw, gh)
	for x := int32(0); x < int32(len(pts)); x++ {
		a, b := pts[x], pts[x]
		if x > 0 {
			a = pts[x-1]
		}
		if a > b {
			a, b = b, a
		}
		for y := a; y <= b; y++ {
			i := (y0+y)*stride + x0 + x
			if i >= 0 && int(i) < len(px) {
				px[i] = c
			}
		}
	}
}

// shaderSegment: what shader compilation is doing now. Compiling: builds the game waits for or
// will need (these are the ones that can stutter); preparing: cached pipelines the background
// prebuild has not built yet (no stutter); ready: nothing building, with the number compiled
// during this session. No percentage: how many shaders a game will still reveal is unknown.
func shaderSegment(sh *ShaderStatus) PerfSeg {
	building, known := sh.Building()
	switch {
	case sh == nil || !known:
		return PerfSeg{Kind: "shader", Label: "SHADERS", Value: "N/A", Unit: ""}
	case building > 0:
		return PerfSeg{Kind: "shaderbusy", Label: "SHADERS", Value: fmt.Sprint(building), Unit: "compiling"}
	case sh.BackgroundQueued != nil && *sh.BackgroundQueued > 0:
		return PerfSeg{Kind: "shader", Label: "SHADERS", Value: fmt.Sprint(*sh.BackgroundQueued), Unit: "preparing"}
	}
	unit := "ready"
	if sh.Compiled > 0 {
		unit = fmt.Sprintf("ready · %d new", sh.Compiled)
	}
	if sh.Failed != nil && *sh.Failed > 0 {
		unit += fmt.Sprintf(" · %d failed", *sh.Failed)
	}
	return PerfSeg{Kind: "shader", Label: "SHADERS", Value: "", Unit: unit}
}

// pxRect is a rectangle in screen pixels.
type pxRect struct{ L, T, R, B int32 }

func (r pxRect) W() int32 { return r.R - r.L }
func (r pxRect) H() int32 { return r.B - r.T }

// gameImageRect is where the game's picture is inside the area the game is drawn in: the engine
// keeps the aspect ratio (16:9 by default) and fills the rest with black bars, so the HUD sits
// on the picture, not on a bar. "stretch" fills the whole area.
func gameImageRect(area pxRect, aspect string) pxRect {
	ratios := map[string][2]int32{"16:9": {16, 9}, "4:3": {4, 3}, "21:9": {21, 9}, "16:10": {16, 10}}
	if aspect == "stretch" || area.W() <= 0 || area.H() <= 0 {
		return area
	}
	r, ok := ratios[aspect]
	if !ok {
		r = ratios["16:9"]
	}
	w, h := area.W(), area.H()
	if int64(w)*int64(r[1]) > int64(h)*int64(r[0]) { // wider than the picture: bars left and right
		iw := int32(int64(h) * int64(r[0]) / int64(r[1]))
		x := area.L + (w-iw)/2
		return pxRect{x, area.T, x + iw, area.B}
	}
	ih := int32(int64(w) * int64(r[1]) / int64(r[0])) // taller: bars top and bottom
	y := area.T + (h-ih)/2
	return pxRect{area.L, y, area.R, y + ih}
}

// hudBarHeight: the strip's height follows the picture's height (about 3.2 %, 22-48 px, like a
// handheld's overlay at 800p and a TV at 4K), times the user's size setting.
func hudBarHeight(img pxRect, scalePct int) int32 {
	base := clampF(float64(img.H())*0.032, 22, 48)
	return int32(base * clampF(float64(scalePct), 75, 200) / 100)
}

// hudAspect is the running game's aspect ratio setting (per game, else global, else 16:9).
func hudAspect(a *App, gameKey string) string {
	if v := a.Library.GP.Get(gameKey).Settings["graphics.aspect"]; v != "" {
		return v
	}
	if v := a.Settings.Get().Engine["graphics.aspect"]; v != "" {
		return v
	}
	return "16:9"
}
