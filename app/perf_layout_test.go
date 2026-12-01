package main

import (
	"os"
	"path/filepath"
	"slices"
	"testing"
)

// The performance monitor's layouts (0.9.8): where the strip, the compact box and the floating
// box go, and that the floating box keeps its place when the picture changes size (F11).
func TestHUDPlacement(t *testing.T) {
	win := pxRect{100, 50, 100 + 1280, 50 + 720}
	full := pxRect{0, 0, 2560, 1440}
	cfg := PerfMonitorSettings{Position: "top", Scale: 100, Density: "standard"}
	if b := hudPlace(win, cfg); b.Fit || b.X != 100 || b.Y != 50 || b.W != 1280 {
		t.Fatalf("top strip %+v", b)
	}
	cfg.Position = "bottom"
	if b := hudPlace(win, cfg); b.Y+b.H != 770 {
		t.Fatalf("bottom strip %+v", b)
	}
	cfg.Density = "compact"
	if b := hudPlace(win, cfg); !b.Fit || b.Anchor != 0 || b.Y+b.H >= 770 || b.X <= 100 {
		t.Fatalf("compact box %+v", b)
	}
	// floating at the right edge, 3% down: the same place relative to the picture after F11
	cfg = PerfMonitorSettings{Position: "float", Scale: 100, Density: "standard", FloatX: 1, FloatY: 0.5}
	a, b := hudPlace(win, cfg), hudPlace(full, cfg)
	if !a.Fit || a.Anchor != 1 || !b.Fit || b.Anchor != 1 {
		t.Fatalf("float %+v %+v", a, b)
	}
	midA := float64(a.Y-win.T) / float64(win.H()-a.H)
	midB := float64(b.Y-full.T) / float64(full.H()-b.H)
	if midA < 0.49 || midA > 0.51 || midB < 0.49 || midB > 0.51 {
		t.Fatalf("float not kept at the middle: %.2f %.2f", midA, midB)
	}
	// out-of-range positions stay on the picture
	cfg.FloatY = 7
	if c := hudPlace(win, cfg); c.Y+c.H > win.B {
		t.Fatalf("outside the picture: %+v", c)
	}
	// dropping the box: fractions back, clamped
	if fx, fy := hudFloatAt(win, 100+1280-300, 50, 300, 30); fx != 1 || fy != 0 {
		t.Fatalf("drop at the top right: %.2f %.2f", fx, fy)
	}
	if fx, fy := hudFloatAt(win, -500, 9999, 300, 30); fx != 0 || fy != 1 {
		t.Fatalf("drop outside: %.2f %.2f", fx, fy)
	}
}

func TestHUDDensityAndNewReadings(t *testing.T) {
	fps, avg := 58.0, 55.4
	s := PerfSample{FPS: &fps, AvgFPS: &avg, FrameTimes: []float64{16.6, 16.7, 50.1, 16.6}, Mode: "Docked", Resolution: "2× · 3840×2160", Upscaling: "FSR 1", Enhance: []string{"Frame generation"}, Version: "0.9.8"}
	kinds := func(segs []PerfSeg) []string {
		var k []string
		for _, x := range segs {
			k = append(k, x.Label)
		}
		return k
	}
	cfg := PerfMonitorSettings{Metrics: []string{"fps", "cpu"}, Density: "compact"}
	if k := kinds(hudSegments(s, cfg)); !slices.Equal(k, []string{"FPS", "FRAME"}) {
		t.Fatalf("compact %v", k)
	}
	cfg.Density = "standard"
	if k := kinds(hudSegments(s, cfg)); !slices.Equal(k, []string{"FPS", "CPU"}) {
		t.Fatalf("standard %v", k)
	}
	cfg.Density = "detailed"
	segs := hudSegments(s, cfg)
	if k := kinds(segs); !slices.Equal(k, []string{"FPS", "CPU", "AVG", "1% LOW", "FRAME"}) {
		t.Fatalf("detailed %v", k)
	}
	if g := segs[4]; g.Kind != "graph" || len(g.Graph) != 4 || g.Unit != "max 50 ms" {
		t.Fatalf("graph %+v", g)
	}
	if segs[3].Value != "N/A" { // 1% low not measured: never invented
		t.Fatalf("1%% low %+v", segs[3])
	}
	cfg.Minimised = true
	if k := kinds(hudSegments(s, cfg)); !slices.Equal(k, []string{"FPS", "FRAME"}) {
		t.Fatalf("minimised %v", k)
	}
	info := perfSegments(s, []string{"mode", "resolution", "upscaling", "version"})
	if info[0].Value != "Docked" || info[1].Value != "2× · 3840×2160" || info[2].Value != "FSR 1 + Frame generation" || info[3].Value != "0.9.8" {
		t.Fatalf("info %+v", info)
	}
}

func TestGraphPoints(t *testing.T) {
	pts := graphPoints([]float64{16.7, 16.7, 100, 16.7}, 40, 21)
	if len(pts) != 40 || slices.Min(pts) != 0 || pts[0] < 15 {
		t.Fatalf("points %v", pts)
	}
	px := make([]uint32, 50*30)
	plotGraph(px, 50, 5, 5, 40, 21, []float64{16.7, 100, 16.7}, 0xFF00FF)
	n := 0
	for _, v := range px {
		if v == 0xFF00FF {
			n++
		}
	}
	if n < 40 {
		t.Fatalf("only %d pixels drawn", n)
	}
	if graphPoints([]float64{1}, 40, 20) != nil {
		t.Fatal("one value is not a graph")
	}
}

// The resolution and upscaling the monitor shows come from the session configuration the
// engine was started with.
func TestPerfSessionFromConfig(t *testing.T) {
	app, _ := newTestApp(t, "")
	app.Library.Scan()
	os.MkdirAll(filepath.Dir(app.Emu.SessionPath()), 0o755)
	os.WriteFile(app.Emu.SessionPath(), []byte("[System]\nuse_docked_mode=0\n[Renderer]\nresolution_setup=6\nscaling_filter=6\nframe_gen=true\n"), 0o644)
	ps := readPerfSession(app.Emu, RunState{Title: "Alpha Quest", GameKey: "t-0100aaaa00010000"})
	if ps.mode != "Handheld" || ps.resolution != "2× · 2560×1440" || ps.upscaling != "FSR 1" || !slices.Equal(ps.enhance, []string{"Frame generation"}) {
		t.Fatalf("%+v", ps)
	}
}
