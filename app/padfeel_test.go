package main

import (
	"bytes"
	"encoding/json"
	"image"
	"image/color"
	"image/png"
	"math"
	"strings"
	"testing"
)

func TestPadFeel(t *testing.T) {
	good := defaultPadFeel
	good.Sticks[0] = StickFeel{Inner: 0.2, Outer: 0.9, Centre: []float64{0.05, 0}, Low: []float64{-0.8, -1}, High: []float64{0.9, 1}}
	if err := checkPadFeel(good); err != nil {
		t.Fatal(err)
	}
	for name, change := range map[string]func(*PadFeel){
		"a dead zone over the whole way": func(f *PadFeel) { f.Sticks[1].Inner = 0.9 },
		"full tilt inside the dead zone": func(f *PadFeel) { f.Sticks[1].Inner, f.Sticks[1].Outer = 0.6, 0.6 },
		"not a number":                   func(f *PadFeel) { f.Trigger = math.NaN() },
		"a stick that hardly moved":      func(f *PadFeel) { f.Sticks[0].High = []float64{0.1, 1} },
		"half a calibration":             func(f *PadFeel) { f.Sticks[0].Low = nil },
	} {
		f := good
		f.Sticks = good.Sticks
		change(&f)
		if checkPadFeel(f) == nil {
			t.Errorf("%s was accepted", name)
		}
	}
	// what the engine reads (abi/session.h ParseFeel)
	s := padFeelJSON([]PadFeelFor{{EnginePad{GUID: "ab", Port: 1}, good}})
	var back []map[string]any
	if json.Unmarshal([]byte(s), &back) != nil || back[0]["guid"] != "ab" || back[0]["port"] != 1.0 || back[0]["trigger"] != 0.3 || !strings.Contains(s, `"centre":[0.05,0]`) {
		t.Fatal(s)
	}
	if padFeelJSON(nil) != "[]" || padLiveRequest(EnginePad{GUID: "ab"}, true) != `{"guid":"ab","port":0,"buzz":true}` {
		t.Fatal("requests")
	}
}

func TestConsoleAvatar(t *testing.T) {
	src := image.NewNRGBA(image.Rect(0, 0, 600, 300)) // the middle square is red on the left, clear on the right
	for y := 0; y < 300; y++ {
		for x := 0; x < 300; x++ {
			src.Set(x, y, color.NRGBA{255, 0, 0, 255})
		}
	}
	var b bytes.Buffer
	_ = png.Encode(&b, src)
	out, err := consoleAvatarJPEG(b.Bytes())
	if err != nil || len(out) > 0x20000 {
		t.Fatal(err, len(out))
	}
	im, kind, err := image.Decode(bytes.NewReader(out))
	if err != nil || kind != "jpeg" || im.Bounds().Dx() != 256 || im.Bounds().Dy() != 256 {
		t.Fatal(err, kind)
	}
	r, g, _, _ := im.At(40, 128).RGBA()
	r2, g2, _, _ := im.At(220, 128).RGBA()
	if r>>8 < 240 || g>>8 > 20 || r2>>8 < 240 || g2>>8 < 240 {
		t.Fatal(r>>8, g>>8, r2>>8, g2>>8)
	}
	if _, err := consoleAvatarJPEG([]byte("not a picture")); err == nil {
		t.Fatal("accepted")
	}
}
