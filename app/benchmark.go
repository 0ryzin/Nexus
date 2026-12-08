package main

// Benchmark recording (0.9.12): measures a stretch of real play with the numbers a performance
// change has to be judged by, and keeps the result as a file, so a setting can be compared with
// itself switched on and off on the same PC.
//
// Method (taken from the TotK Recomp and Savage Wind performance guides, see
// docs/RESEARCH-0.9.12.md): every presented frame's time from the engine's present log, not a
// per-second average; average FPS; the 1% low as 1000 / p99 frame time and the 0.1% low; frame-time
// percentiles and spread; hitches (frames over 2x the median and over 34 ms) and how often they
// happen; CPU, GPU and memory once a second. A warm-up comes first (shaders, loading) and is not
// counted. Runs are sustained (60 s at least); a short run is refused, not reported. Comparisons
// should be made as A B B A with the same scene: one order alone is biased by the route.
//
// Nothing is invented: with no game running, no frames, or the game paused, the run stops with
// the reason instead of a result.

import (
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

type BenchResult struct {
	Label     string            `json:"label"`
	Game      string            `json:"game"`
	Started   int64             `json:"started"`
	Seconds   float64           `json:"seconds"` // measured (after the warm-up)
	Frames    int               `json:"frames"`
	AvgFPS    float64           `json:"avgFps"`
	Low1FPS   float64           `json:"low1Fps"`  // 1000 / p99 frame time
	Low01FPS  float64           `json:"low01Fps"` // 1000 / p99.9 frame time
	MedianMs  float64           `json:"medianMs"`
	P95Ms     float64           `json:"p95Ms"`
	P99Ms     float64           `json:"p99Ms"`
	P999Ms    float64           `json:"p999Ms"`
	MaxMs     float64           `json:"maxMs"`
	StdDevMs  float64           `json:"stdDevMs"`
	Hitches   int               `json:"hitches"`       // frames over 2x the median and over 34 ms
	HitchPerM float64           `json:"hitchesPerMin"` // stutter frequency
	Histogram []BenchBin        `json:"histogram"`     // frame-time distribution
	CPUAvg    *float64          `json:"cpuAvg,omitempty"`
	CPUMax    *float64          `json:"cpuMax,omitempty"`
	GPUAvg    *float64          `json:"gpuAvg,omitempty"`
	GPUMax    *float64          `json:"gpuMax,omitempty"`
	RAMMaxMB  *float64          `json:"ramMaxMb,omitempty"`
	VRAMMaxMB *float64          `json:"vramMaxMb,omitempty"`
	Settings  map[string]string `json:"settings"` // the engine settings in use
	Machine   string            `json:"machine"`
	Notes     []string          `json:"notes,omitempty"`
	File      string            `json:"file,omitempty"`
}

type BenchBin struct {
	UpToMs float64 `json:"upToMs"` // 0 = and over
	Frames int     `json:"frames"`
}

type BenchStatus struct {
	State   string       `json:"state"` // idle | warmup | measuring | done | error
	Label   string       `json:"label,omitempty"`
	Elapsed float64      `json:"elapsed"`
	Total   float64      `json:"total"`
	Frames  int          `json:"frames"`
	Error   string       `json:"error,omitempty"`
	Result  *BenchResult `json:"result,omitempty"`
}

const benchMaxSeconds = 1800

var (
	benchMinSeconds = 60               // sustained runs only (tests shorten it)
	benchWarmup     = 10 * time.Second // shaders and loading settle first
)

var benchBins = []float64{8.4, 11.2, 16.9, 20, 25, 33.5, 50, 100, 0}

// benchStats computes the result from frame times (ms). Pure, for tests.
func benchStats(ms []float64, seconds float64) (BenchResult, error) {
	var r BenchResult
	if len(ms) < 100 {
		return r, fmt.Errorf("only %d frames were measured (at least 100 are needed)", len(ms))
	}
	s := append([]float64(nil), ms...)
	sort.Float64s(s)
	pct := func(p float64) float64 { // nearest-rank percentile
		i := int(math.Ceil(p/100*float64(len(s)))) - 1
		return s[max(0, min(i, len(s)-1))]
	}
	sum, sq := 0.0, 0.0
	for _, v := range ms {
		sum += v
	}
	mean := sum / float64(len(ms))
	for _, v := range ms {
		sq += (v - mean) * (v - mean)
	}
	r.Frames, r.Seconds = len(ms), seconds
	r.AvgFPS = 1000 / mean
	r.MedianMs, r.P95Ms, r.P99Ms, r.P999Ms, r.MaxMs = pct(50), pct(95), pct(99), pct(99.9), s[len(s)-1]
	r.Low1FPS, r.Low01FPS = 1000/r.P99Ms, 1000/r.P999Ms
	r.StdDevMs = math.Sqrt(sq / float64(len(ms)))
	lim := math.Max(2*r.MedianMs, 34)
	for _, v := range ms {
		if v > lim {
			r.Hitches++
		}
	}
	if seconds > 0 {
		r.HitchPerM = float64(r.Hitches) / (seconds / 60)
	}
	for _, up := range benchBins {
		r.Histogram = append(r.Histogram, BenchBin{UpToMs: up})
	}
	for _, v := range ms {
		for i, up := range benchBins {
			if up == 0 || v <= up {
				r.Histogram[i].Frames++
				break
			}
		}
	}
	round := func(p *float64) { *p = math.Round(*p*100) / 100 }
	for _, p := range []*float64{&r.AvgFPS, &r.Low1FPS, &r.Low01FPS, &r.MedianMs, &r.P95Ms, &r.P99Ms, &r.P999Ms, &r.MaxMs, &r.StdDevMs, &r.HitchPerM} {
		round(p)
	}
	return r, nil
}

type Benchmark struct {
	app  *App
	mu   sync.Mutex
	st   BenchStatus
	stop chan struct{}
}

func NewBenchmark(a *App) *Benchmark { return &Benchmark{app: a, st: BenchStatus{State: "idle"}} }

func (b *Benchmark) dir() string { return filepath.Join(b.app.Paths.Logs, "Benchmarks") }

func (b *Benchmark) Status() BenchStatus {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.st
}

// Start measures the running game for the given seconds (after a warm-up).
func (b *Benchmark) Start(label string, seconds int) (BenchStatus, error) {
	if seconds < benchMinSeconds || seconds > benchMaxSeconds {
		return BenchStatus{}, fmt.Errorf("A benchmark runs %d to %d seconds: short runs are not reliable.", benchMinSeconds, benchMaxSeconds)
	}
	label = cleanLabel(label, 40)
	if label == "" {
		label = "run"
	}
	if st := b.app.Emu.State(); !st.Running || st.Phase != "playing" {
		return BenchStatus{}, errors.New("Start a game first: the benchmark measures the game that is running.")
	}
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.st.State == "warmup" || b.st.State == "measuring" {
		return b.st, errors.New("A benchmark is already running.")
	}
	b.st = BenchStatus{State: "warmup", Label: label, Total: float64(seconds)}
	b.stop = make(chan struct{})
	go b.run(label, time.Duration(seconds)*time.Second, b.stop)
	return b.st, nil
}

func (b *Benchmark) Cancel() {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.stop != nil {
		close(b.stop)
		b.stop = nil
	}
}

func (b *Benchmark) fail(msg string) {
	b.mu.Lock()
	b.st.State, b.st.Error = "error", msg
	b.stop = nil
	b.mu.Unlock()
	b.app.Log.Printf("benchmark: %s", msg)
}

func (b *Benchmark) run(label string, dur time.Duration, stop chan struct{}) {
	e := b.app.Emu
	host := e.hostIfLoaded()
	if host == nil {
		b.fail("The engine is not running.")
		return
	}
	title := e.State().Title
	t := time.NewTicker(200 * time.Millisecond)
	defer t.Stop()
	var ms []float64
	var cpu, gpu, ram, vram []float64
	var lastFrames uint64
	var lastSample time.Time
	start := time.Now()
	var measureStart time.Time
	missed := 0
	for {
		select {
		case <-stop:
			b.fail("Cancelled.")
			return
		case <-t.C:
		}
		st := e.State()
		if !st.Running || st.Phase != "playing" {
			b.fail("The game stopped during the benchmark; no result.")
			return
		}
		if st.Suspended {
			if measureStart.IsZero() { // started from NEXUS Home: the warm-up begins when the game goes on
				start = time.Now()
				continue
			}
			b.fail("The game was paused during the benchmark; no result (start again and keep playing).")
			return
		}
		es := host.Status()
		now := time.Now()
		if measureStart.IsZero() {
			if now.Sub(start) >= benchWarmup {
				measureStart, lastFrames = now, es.Frames
				b.mu.Lock()
				b.st.State = "measuring"
				b.mu.Unlock()
			}
			continue
		}
		// the new frames since the last poll, from the end of the engine's frame-time window
		if es.Frames > lastFrames {
			n := int(es.Frames - lastFrames)
			ft := es.FrameTimes
			if n > len(ft) {
				missed += n - len(ft) // more frames than the window holds: counted as missed, not guessed
				n = len(ft)
			}
			ms = append(ms, ft[len(ft)-n:]...)
			lastFrames = es.Frames
		}
		if now.Sub(lastSample) >= time.Second {
			lastSample = now
			s := perf.Sample(e)
			for _, p := range []struct {
				v  *float64
				to *[]float64
			}{{s.CPU, &cpu}, {s.GPU, &gpu}, {s.RAMUsedMB, &ram}, {s.VRAMUsedMB, &vram}} {
				if p.v != nil {
					*p.to = append(*p.to, *p.v)
				}
			}
		}
		el := now.Sub(measureStart)
		b.mu.Lock()
		b.st.Elapsed, b.st.Frames = el.Seconds(), len(ms)
		b.mu.Unlock()
		if el >= dur {
			break
		}
	}
	r, err := benchStats(ms, dur.Seconds())
	if err != nil {
		b.fail(err.Error())
		return
	}
	r.Label, r.Game, r.Started = label, title, measureStart.Unix()
	avgMax := func(v []float64) (*float64, *float64) {
		if len(v) == 0 {
			return nil, nil
		}
		s, m := 0.0, v[0]
		for _, x := range v {
			s += x
			m = math.Max(m, x)
		}
		a := math.Round(s/float64(len(v))*10) / 10
		return &a, &m
	}
	r.CPUAvg, r.CPUMax = avgMax(cpu)
	r.GPUAvg, r.GPUMax = avgMax(gpu)
	_, r.RAMMaxMB = avgMax(ram)
	_, r.VRAMMaxMB = avgMax(vram)
	if missed > 0 {
		r.Notes = append(r.Notes, fmt.Sprintf("%d frames came faster than NEXUS read them and are not in the numbers.", missed))
	}
	if len(cpu) == 0 {
		r.Notes = append(r.Notes, "CPU use could not be read on this system.")
	}
	if len(gpu) == 0 {
		r.Notes = append(r.Notes, "GPU use could not be read on this system.")
	}
	r.Notes = append(r.Notes, "Input latency is not measured: it needs a camera or a latency tester (the frame times above do not show it).")
	r.Settings = map[string]string{}
	for k, v := range b.app.Settings.Get().Engine {
		if strings.HasPrefix(k, "graphics.") || strings.HasPrefix(k, "adv.") || strings.HasPrefix(k, "enhance.") {
			r.Settings[k] = v
		}
	}
	r.Machine = benchMachine(b.app.DetectHardware(false))
	if err := os.MkdirAll(b.dir(), 0o755); err == nil {
		name := fmt.Sprintf("%s %s %s.json", time.Now().Format("2006-01-02 15-04-05"), safeFolderName(firstNonEmpty(title, "game")), safeFolderName(label))
		p := filepath.Join(b.dir(), name)
		if data, err := json.MarshalIndent(r, "", "  "); err == nil && writeFileAtomic(p, data) == nil {
			r.File = p
			_ = os.WriteFile(strings.TrimSuffix(p, ".json")+" frames.csv", benchCSV(ms), 0o644)
		}
	}
	b.app.Log.Printf("benchmark %q: %.1f fps average, 1%% low %.1f, %d hitches in %.0f s (%d frames)", label, r.AvgFPS, r.Low1FPS, r.Hitches, r.Seconds, r.Frames)
	b.mu.Lock()
	b.st.State, b.st.Result, b.stop = "done", &r, nil
	b.mu.Unlock()
}

func benchCSV(ms []float64) []byte {
	var sb strings.Builder
	sb.WriteString("frame,ms\n")
	for i, v := range ms {
		fmt.Fprintf(&sb, "%d,%.2f\n", i+1, v)
	}
	return []byte(sb.String())
}

// Results lists the saved benchmark results, newest first.
func (b *Benchmark) Results() []BenchResult {
	out := []BenchResult{}
	ents, _ := os.ReadDir(b.dir())
	for _, e := range ents {
		if !strings.HasSuffix(e.Name(), ".json") {
			continue
		}
		var r BenchResult
		p := filepath.Join(b.dir(), e.Name())
		if readJSON(p, &r) == nil {
			r.File = p
			out = append(out, r)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Started > out[j].Started })
	return out
}

// benchMachine: CPU, GPU and driver, memory and OS of this PC, as detected.
func benchMachine(h Hardware) string {
	parts := []string{strings.TrimSpace(h.OS.Name + " " + h.OS.Version)}
	if h.CPU.Model != "" {
		parts = append(parts, fmt.Sprintf("%s (%d cores / %d threads)", h.CPU.Model, h.CPU.Cores, h.CPU.Threads))
	}
	if g := h.PrimaryGPU(); g != nil {
		parts = append(parts, strings.TrimSpace(g.Model+" "+g.Driver))
	}
	if h.Memory.TotalMB > 0 {
		parts = append(parts, fmt.Sprintf("%d MB RAM", h.Memory.TotalMB))
	}
	return strings.Join(parts, " · ")
}
