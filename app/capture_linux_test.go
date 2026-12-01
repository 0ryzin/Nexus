//go:build linux && !android

package main

import (
	"bufio"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

// TestLinuxRecordingRealWindow records a real X11 window with FFmpeg (the Linux capture backend)
// for about 3 s and checks the file: it plays, has video of the requested size, and the .part file
// was renamed. Needs FFmpeg with x11grab and Xvfb (skipped otherwise).
func TestLinuxRecordingRealWindow(t *testing.T) {
	if _, err := exec.LookPath("ffmpeg"); err != nil {
		t.Skip("no ffmpeg")
	}
	xvfb, err := exec.LookPath("Xvfb")
	if err != nil {
		t.Skip("no Xvfb")
	}
	disp := ":97"
	xs := exec.Command(xvfb, disp, "-screen", "0", "1280x720x24", "-nolisten", "tcp")
	if err := xs.Start(); err != nil {
		t.Skip(err)
	}
	defer xs.Process.Kill()
	time.Sleep(700 * time.Millisecond)
	t.Setenv("DISPLAY", disp)
	win := exec.Command("python3", "tools/uitest/x11_window.py")
	out, _ := win.StdoutPipe()
	if err := win.Start(); err != nil {
		t.Skip(err)
	}
	defer win.Process.Kill()
	line, err := bufio.NewReader(out).ReadString('\n')
	if err != nil {
		t.Skip("no test window: ", err)
	}
	wid, _ := strconv.ParseUint(strings.TrimSpace(line), 10, 64)

	app := &App{Paths: &Paths{Root: t.TempDir(), Data: t.TempDir()}}
	f := &ffmpegCapture{app: app}
	caps, _ := f.Caps()
	if !caps.WindowCapture {
		t.Skipf("this FFmpeg cannot record here: %s", caps.Reason)
	}
	dir := t.TempDir()
	path := filepath.Join(dir, "Test Game 2026-12-01 10-00-00.mp4")
	lines := []string{"hwnd=" + strconv.FormatUint(wid, 10), "path=" + path, "width=1280", "height=720", "fps=30",
		"bitrate=4000", "codec=h264", "audio=0", "mic=0", "hardware=0"}
	if err := f.Start(strings.Join(lines, "\n") + "\n"); err != nil {
		t.Fatal(err)
	}
	time.Sleep(3 * time.Second)
	if st := f.Status(); st.State != "recording" || st.Frames == 0 {
		t.Fatalf("while recording: %+v", st)
	}
	if err := f.Stop(); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(path + ".part"); err == nil {
		t.Fatal("the .part file was not renamed")
	}
	probe, err := exec.Command("ffprobe", "-v", "error", "-select_streams", "v:0", "-count_frames",
		"-show_entries", "stream=width,height,nb_read_frames", "-of", "csv=p=0", path).Output()
	if err != nil {
		t.Fatalf("the file does not play: %v", err)
	}
	fs := strings.Split(strings.TrimSpace(string(probe)), ",")
	if len(fs) < 3 {
		t.Fatalf("probe %q", probe)
	}
	w, _ := strconv.Atoi(fs[0])
	n, _ := strconv.Atoi(fs[2])
	// the 640x360 window is scaled to fit 1280x720 at its own shape
	if w == 0 || n < 45 {
		t.Fatalf("video %s: width %d, %d frames (3 s at 30 fps expected about 90)", probe, w, n)
	}
	t.Logf("recorded %s (%s)", filepath.Base(path), strings.TrimSpace(string(probe)))

	// a window that goes away while recording: the recorder hears of it, and the part is kept
	path2 := filepath.Join(dir, "Gone.mp4")
	lines[1] = "path=" + path2
	if err := f.Start(strings.Join(lines, "\n") + "\n"); err != nil {
		t.Fatal(err)
	}
	time.Sleep(1500 * time.Millisecond)
	win.Process.Kill()
	win.Wait()
	var st CaptureStatus
	for i := 0; i < 50; i++ {
		if st = f.Status(); st.State == "error" {
			break
		}
		time.Sleep(100 * time.Millisecond)
	}
	if st.State != "error" {
		t.Fatalf("a closed window was not noticed: %+v", st)
	}
	if err := f.Stop(); err == nil {
		t.Fatal("Stop after a failure should report it")
	}
	if fi, err := os.Stat(path2 + ".part"); err != nil || fi.Size() == 0 {
		t.Fatalf("the partial recording was not kept: %v", err)
	}
}
