package main

import (
	"math"
	"os"
	"strings"
	"testing"
	"time"
)

func TestBenchStats(t *testing.T) {
	// 990 frames at 16.7 ms and 10 at 50 ms: p99 is a 16.7 ms frame? no: 1% = 10 frames are 50 ms
	ms := make([]float64, 0, 1000)
	for i := 0; i < 1000; i++ {
		if i%100 == 0 {
			ms = append(ms, 50)
		} else {
			ms = append(ms, 16.7)
		}
	}
	r, err := benchStats(ms, 17.0)
	if err != nil {
		t.Fatal(err)
	}
	mean := (990*16.7 + 10*50) / 1000
	if math.Abs(r.AvgFPS-math.Round(1000/mean*100)/100) > 0.01 || r.MedianMs != 16.7 || r.MaxMs != 50 || r.Hitches != 10 {
		t.Fatalf("%+v", r)
	}
	if r.P99Ms != 16.7 || r.P999Ms != 50 || r.Low01FPS != 20 { // nearest rank: the 990th of 1000 is 16.7
		t.Fatalf("percentiles %+v", r)
	}
	total := 0
	for _, b := range r.Histogram {
		total += b.Frames
	}
	if total != 1000 {
		t.Fatalf("histogram %d", total)
	}
	if _, err := benchStats(ms[:50], 1); err == nil {
		t.Fatal("too few frames accepted")
	}
}

// a run against the test engine: warm-up, frames from the present log, a saved result; a short
// run and a run with no game are refused; a paused game ends the run without a result
func TestBenchmarkRun(t *testing.T) {
	oldMin, oldWarm := benchMinSeconds, benchWarmup
	benchMinSeconds, benchWarmup = 2, 300*time.Millisecond
	defer func() { benchMinSeconds, benchWarmup = oldMin, oldWarm }()
	t.Setenv("NEXUS_FAKE_PLAY", "20s")
	app, _ := newTestApp(t, "")
	app.Library.Scan()
	if _, err := app.Bench.Start("x", 3); err == nil || !strings.Contains(err.Error(), "Start a game") {
		t.Fatalf("no game: %v", err)
	}
	g, _ := app.Library.Get("t-0100aaaa00010000")
	pr, _ := app.Profiles.Create("Bench", Avatar{Kind: "preset", Preset: "star", Color: "#ff0000"})
	if err := app.Emu.Launch(&g, pr.ID); err != nil {
		t.Fatal(err)
	}
	defer stopTestSession(app)
	benchWait(t, func() bool { return app.Emu.State().Phase == "playing" })
	if _, err := app.Bench.Start("x", 1); err == nil {
		t.Fatal("a 1 s run accepted")
	}
	if _, err := app.Bench.Start("present off", 3); err != nil {
		t.Fatal(err)
	}
	benchWait(t, func() bool { s := app.Bench.Status(); return s.State == "done" || s.State == "error" })
	st := app.Bench.Status()
	if st.State != "done" || st.Result == nil || st.Result.Frames < 100 || st.Result.Hitches == 0 || st.Result.AvgFPS <= 0 {
		t.Fatalf("%+v %+v", st, st.Result)
	}
	if _, err := os.Stat(st.Result.File); err != nil {
		t.Fatal("result not saved")
	}
	if rs := app.Bench.Results(); len(rs) != 1 || rs[0].Label != "present off" {
		t.Fatalf("results %+v", rs)
	}
}

func benchWait(t *testing.T, f func() bool) {
	t.Helper()
	for i := 0; i < 300; i++ {
		if f() {
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
	t.Fatal("timed out")
}
