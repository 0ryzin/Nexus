//go:build linux && !android

package main

// Screen recording on Linux and the Steam Deck (NEXUS 0.9.8).
//
// The game window is recorded with FFmpeg: x11grab of the engine's X11 window (engine patch 0051
// gives its number; Steam Deck Gaming Mode is X11 through gamescope, and on a Wayland desktop the
// engine is asked for X11/XWayland while recording is on), the desktop's sound from PulseAudio or
// PipeWire's Pulse server (the default output's monitor: everything that plays, not only the
// game), and hardware encoding through VA-API where it works (AMD including the Steam Deck,
// Intel), NVENC on NVIDIA, else x264. Files are fragmented MP4 written as "<name>.mp4.part" and
// renamed when the recording stops, like on Windows, so a crash still leaves a playable file.
//
// FFmpeg is not bundled: NEXUS uses <NEXUS>/Tools/ffmpeg/ffmpeg if present, else the system's.

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

func newCaptureBackend(a *App) captureBackend {
	if fakeEngineEnabled() && os.Getenv("NEXUS_REAL_CAPTURE") == "" {
		return &fakeCapture{}
	}
	return &ffmpegCapture{app: a}
}

type ffmpegCapture struct {
	app *App
	mu  sync.Mutex
	bin string
	// what this computer offers (Caps)
	vaapi, vaapiHEVC, nvenc, x264, pulse bool
	device                               string // VA-API render node

	cmd     *exec.Cmd
	stdin   io.WriteCloser
	done    chan struct{}
	exitErr error
	st      CaptureStatus
	path    string
	started time.Time
	stderr  []string // the last lines FFmpeg wrote (for errors)
}

// ffmpegPath: NEXUS's own copy first, then the system's.
func ffmpegPath(a *App) string {
	for _, d := range []string{a.Paths.Root, a.Paths.Data} {
		if d == "" {
			continue
		}
		p := filepath.Join(d, "Tools", "ffmpeg", "ffmpeg")
		if fi, err := os.Stat(p); err == nil && !fi.IsDir() && fi.Mode()&0o111 != 0 {
			return p
		}
	}
	if p, err := exec.LookPath("ffmpeg"); err == nil {
		return p
	}
	return ""
}

func runQuiet(timeout time.Duration, bin string, args ...string) (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()
	out, err := exec.CommandContext(ctx, bin, args...).CombinedOutput()
	return string(out), err
}

func (f *ffmpegCapture) Caps() (CaptureCaps, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	c := CaptureCaps{}
	f.bin = ffmpegPath(f.app)
	if f.bin == "" {
		c.Reason = "Recording on Linux needs FFmpeg. Install it with your distribution's package manager (on a Steam Deck in Desktop Mode, or put a static FFmpeg build in NEXUS's Tools/ffmpeg folder), then restart NEXUS."
		return c, nil
	}
	devs, _ := runQuiet(5*time.Second, f.bin, "-hide_banner", "-devices")
	encs, _ := runQuiet(5*time.Second, f.bin, "-hide_banner", "-encoders")
	has := func(list, name string) bool {
		for _, l := range strings.Split(list, "\n") {
			fs := strings.Fields(l)
			if len(fs) >= 2 && fs[1] == name {
				return true
			}
		}
		return false
	}
	if !has(devs, "x11grab") {
		c.Reason = "This FFmpeg cannot capture windows (it was built without x11grab). Install your distribution's full FFmpeg package."
		return c, nil
	}
	if os.Getenv("DISPLAY") == "" {
		c.Reason = "Recording needs an X11 or XWayland display (DISPLAY is not set)."
		return c, nil
	}
	f.pulse = has(devs, "pulse")
	f.x264 = has(encs, "libx264")
	// hardware encoders: only those that really encode here (a short test encode)
	f.device = ""
	for _, n := range []string{"/dev/dri/renderD128", "/dev/dri/renderD129"} {
		if _, err := os.Stat(n); err == nil {
			f.device = n
			break
		}
	}
	try := func(enc string, vaapi bool) bool {
		args := []string{"-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i", "color=c=black:s=256x144:d=0.2:r=30"}
		if vaapi {
			args = append(args, "-vaapi_device", f.device, "-vf", "format=nv12,hwupload")
		}
		args = append(args, "-c:v", enc, "-frames:v", "3", "-f", "null", "-")
		_, err := runQuiet(8*time.Second, f.bin, args...)
		return err == nil
	}
	if f.device != "" && has(encs, "h264_vaapi") {
		f.vaapi = try("h264_vaapi", true)
		f.vaapiHEVC = f.vaapi && has(encs, "hevc_vaapi") && try("hevc_vaapi", true)
	}
	if !f.vaapi && has(encs, "h264_nvenc") {
		f.nvenc = try("h264_nvenc", false)
	}
	vendor := ""
	if f.vaapi {
		vendor = "vaapi"
		c.Encoders = append(c.Encoders, EncoderCap{Name: "VA-API H.264", Vendor: vendor, Hardware: true, Codec: "h264"})
		if f.vaapiHEVC {
			c.Encoders = append(c.Encoders, EncoderCap{Name: "VA-API HEVC", Vendor: vendor, Hardware: true, Codec: "hevc"})
		}
	}
	if f.nvenc {
		c.Encoders = append(c.Encoders, EncoderCap{Name: "NVIDIA NVENC H.264", Vendor: "nvidia", Hardware: true, Codec: "h264"})
	}
	if f.x264 {
		c.Encoders = append(c.Encoders, EncoderCap{Name: "x264 (software)", Vendor: "cpu", Codec: "h264"})
	}
	if len(c.Encoders) == 0 {
		c.Reason = "This FFmpeg has no usable H.264 encoder (VA-API, NVENC or x264)."
		return c, nil
	}
	c.WindowCapture, c.ProcessAudio = true, false // the desktop's sound, not only the game's
	return c, nil
}

// ffmpegArgs builds the FFmpeg command line from the recorder's settings lines.
func (f *ffmpegCapture) ffmpegArgs(cfg map[string]string, part string) ([]string, string, error) {
	wid, _ := strconv.ParseUint(cfg["hwnd"], 10, 64)
	if wid == 0 {
		return nil, "", errors.New("the game window is not an X11 window (on a Wayland desktop, start the game again with recording turned on)")
	}
	fps := max(1, atoiDef(cfg["fps"], 60))
	w, h := atoiDef(cfg["width"], 0), atoiDef(cfg["height"], 0)
	kbps := max(1000, atoiDef(cfg["bitrate"], 12000))
	args := []string{"-hide_banner", "-loglevel", "error", "-nostats", "-progress", "pipe:1", "-y",
		"-thread_queue_size", "512", "-f", "x11grab", "-draw_mouse", "0", "-framerate", strconv.Itoa(fps),
		"-window_id", fmt.Sprintf("0x%x", wid), "-i", os.Getenv("DISPLAY")}
	audio := cfg["audio"] == "1" && f.pulse
	if audio {
		args = append(args, "-thread_queue_size", "1024", "-f", "pulse", "-i", "@DEFAULT_MONITOR@")
	}
	scale := ""
	if w > 0 && h > 0 {
		// fit inside w×h, keep the shape, even sizes for the encoders
		scale = fmt.Sprintf("scale=w=%d:h=%d:force_original_aspect_ratio=decrease:force_divisible_by=2", w, h)
	}
	codec := cfg["codec"]
	hw := cfg["hardware"] != "0"
	enc := ""
	switch {
	case hw && f.vaapi && (codec != "hevc" || f.vaapiHEVC):
		vf := "format=nv12,hwupload"
		if w > 0 && h > 0 {
			vf = fmt.Sprintf("format=nv12,hwupload,scale_vaapi=w=%d:h=%d:force_original_aspect_ratio=decrease:force_divisible_by=2", w, h)
		}
		args = append(args, "-vaapi_device", f.device, "-vf", vf)
		enc = "h264_vaapi"
		if codec == "hevc" {
			enc = "hevc_vaapi"
		}
		args = append(args, "-c:v", enc, "-b:v", fmt.Sprintf("%dk", kbps), "-maxrate", fmt.Sprintf("%dk", kbps*3/2), "-bufsize", fmt.Sprintf("%dk", kbps*2))
	case hw && f.nvenc:
		vf := "format=yuv420p"
		if scale != "" {
			vf = scale + "," + vf
		}
		enc = "h264_nvenc"
		args = append(args, "-vf", vf, "-c:v", enc, "-preset", "p4", "-b:v", fmt.Sprintf("%dk", kbps))
	case f.x264:
		vf := "format=yuv420p"
		if scale != "" {
			vf = scale + "," + vf
		}
		enc = "libx264"
		// veryfast keeps the CPU cost low enough for the game
		args = append(args, "-vf", vf, "-c:v", enc, "-preset", "veryfast", "-b:v", fmt.Sprintf("%dk", kbps), "-maxrate", fmt.Sprintf("%dk", kbps*3/2), "-bufsize", fmt.Sprintf("%dk", kbps*2))
	default:
		return nil, "", errors.New("no H.264 encoder is available")
	}
	args = append(args, "-g", strconv.Itoa(fps*2))
	if audio {
		args = append(args, "-c:a", "aac", "-b:a", "160k")
	}
	// fragmented MP4: playable up to the last fragment if NEXUS or the computer stops
	args = append(args, "-movflags", "+frag_keyframe+empty_moov+default_base_moof", "-f", "mp4", part)
	return args, enc, nil
}

func atoiDef(s string, def int) int {
	if v, err := strconv.Atoi(strings.TrimSpace(s)); err == nil {
		return v
	}
	return def
}

func (f *ffmpegCapture) Start(settings string) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.cmd != nil {
		return errors.New("already recording")
	}
	if f.bin == "" {
		return errors.New("FFmpeg was not found")
	}
	cfg := map[string]string{}
	for _, l := range strings.Split(settings, "\n") {
		if k, v, ok := strings.Cut(l, "="); ok {
			cfg[k] = v
		}
	}
	path := cfg["path"]
	if path == "" {
		return errors.New("no file name")
	}
	part := path + ".part"
	args, enc, err := f.ffmpegArgs(cfg, part)
	if err != nil {
		return err
	}
	cmd := exec.Command(f.bin, args...)
	stdin, err := cmd.StdinPipe()
	if err != nil {
		return err
	}
	stdout, _ := cmd.StdoutPipe()
	stderr, _ := cmd.StderrPipe()
	if err := cmd.Start(); err != nil {
		return err
	}
	f.cmd, f.stdin, f.path, f.started, f.exitErr, f.stderr = cmd, stdin, path, time.Now(), nil, nil
	f.done = make(chan struct{})
	f.st = CaptureStatus{State: "recording", Encoder: enc, GPU: enc != "libx264", GPUConvert: strings.HasSuffix(enc, "_vaapi"), Path: path}
	if cfg["audio"] == "1" && f.pulse {
		f.st.Audio = "desktop"
	} else {
		f.st.Audio = "none"
	}
	var readers sync.WaitGroup
	readers.Add(2)
	go func() { defer readers.Done(); f.readProgress(stdout) }()
	go func() { defer readers.Done(); f.readErrors(stderr) }()
	go func(cmd *exec.Cmd, done chan struct{}) {
		readers.Wait() // Wait only after FFmpeg's output is read (its last error line included)
		err := cmd.Wait()
		f.mu.Lock()
		f.exitErr = err
		if f.cmd == cmd && f.st.State == "recording" {
			// FFmpeg stopped by itself: the window went away or an encoder error
			f.st.State, f.st.Error = "error", f.lastErrorLocked(err)
		}
		f.mu.Unlock()
		close(done)
	}(cmd, f.done)
	return nil
}

// readProgress follows FFmpeg's -progress output (key=value blocks).
func (f *ffmpegCapture) readProgress(r io.Reader) {
	sc := bufio.NewScanner(r)
	for sc.Scan() {
		k, v, ok := strings.Cut(sc.Text(), "=")
		if !ok {
			continue
		}
		f.mu.Lock()
		switch k {
		case "frame":
			n, _ := strconv.ParseUint(v, 10, 64)
			f.st.Frames = n
		case "drop_frames":
			n, _ := strconv.ParseUint(v, 10, 64)
			f.st.Dropped = n
		case "out_time_us":
			n, _ := strconv.ParseInt(v, 10, 64)
			if n > 0 {
				f.st.Seconds = float64(n) / 1e6
			}
		}
		f.mu.Unlock()
	}
}

func (f *ffmpegCapture) readErrors(r io.Reader) {
	sc := bufio.NewScanner(r)
	for sc.Scan() {
		f.mu.Lock()
		f.stderr = append(f.stderr, sc.Text())
		if len(f.stderr) > 20 {
			f.stderr = f.stderr[len(f.stderr)-20:]
		}
		f.mu.Unlock()
	}
}

func (f *ffmpegCapture) lastErrorLocked(err error) string {
	for i := len(f.stderr) - 1; i >= 0; i-- {
		if l := strings.TrimSpace(f.stderr[i]); l != "" {
			return l
		}
	}
	if err != nil {
		return "FFmpeg stopped: " + err.Error()
	}
	return "FFmpeg stopped"
}

func (f *ffmpegCapture) Status() CaptureStatus {
	f.mu.Lock()
	defer f.mu.Unlock()
	st := f.st
	if st.State == "" {
		st.State = "idle"
	}
	if st.State == "recording" && st.Seconds == 0 {
		st.Seconds = time.Since(f.started).Seconds()
	}
	return st
}

// Stop asks FFmpeg to finish ("q"), waits for it, and renames the file. A file cut short is
// still kept (fragmented MP4).
func (f *ffmpegCapture) Stop() error {
	f.mu.Lock()
	cmd, stdin, done, path := f.cmd, f.stdin, f.done, f.path
	if cmd == nil {
		f.mu.Unlock()
		return nil
	}
	failed := f.st.State == "error"
	if !failed {
		f.st.State = "stopping" // FFmpeg's exit after "q" is the normal end, not a failure
	}
	f.mu.Unlock()
	if !failed {
		_, _ = io.WriteString(stdin, "q")
	}
	_ = stdin.Close()
	select {
	case <-done:
	case <-time.After(15 * time.Second):
		_ = cmd.Process.Kill()
		<-done
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	f.cmd, f.stdin = nil, nil
	errText := ""
	if f.st.State == "error" {
		errText = f.st.Error
	}
	f.st.State = "idle"
	part := path + ".part"
	fi, err := os.Stat(part)
	if err != nil || fi.Size() == 0 {
		_ = os.Remove(part)
		if errText == "" {
			errText = "nothing was recorded"
		}
		return errors.New(errText)
	}
	if errText != "" {
		return errors.New(errText) // the recorder keeps the partial file (recoverPartial)
	}
	return os.Rename(part, path)
}
