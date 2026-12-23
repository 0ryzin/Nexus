package main

// How a controller feels (0.9.14): dead zones, calibration, the triggers' point and the vibration's strength, kept per
// remembered controller and carried out by the engine (NEXUS's own engine; the production engine keeps its fixed values, so
// NEXUS does not offer them with it). The engine also says what a controller does at this moment, which the calibration page
// shows: it is the same reading that a game gets, also where the interface cannot see controllers (WebKitGTK).

import (
	"encoding/json"
	"errors"
	"math"
	"time"
)

// StickFeel: shares of a stick's full way. Centre, Low and High come from a calibration: where the stick rests and how far
// it goes (x, y; up is positive).
type StickFeel struct {
	Inner  float64   `json:"inner"`
	Outer  float64   `json:"outer"`
	Centre []float64 `json:"centre,omitempty"`
	Low    []float64 `json:"low,omitempty"`
	High   []float64 `json:"high,omitempty"`
}

type PadFeel struct {
	Sticks  [2]StickFeel `json:"sticks"` // left, right
	Trigger float64      `json:"trigger"`
	Rumble  float64      `json:"rumble"`
}

// PadFeelFor is a controller's settings as nexus_engine_set_pad_feel reads them.
type PadFeelFor struct {
	EnginePad
	PadFeel
}

// PadLive is what a controller does now: sticks as they are and as a game gets them (left x, y, right x, y).
type PadLive struct {
	Connected bool      `json:"connected"`
	Raw       []float64 `json:"raw"`
	Sticks    []float64 `json:"sticks"`
	Triggers  []float64 `json:"triggers"`
	Buttons   uint64    `json:"buttons"`
}

// PadFeelHost: an engine that has these settings.
type PadFeelHost interface {
	CanPadFeel() bool
	SetPadFeel(list []PadFeelFor) int
	// PadLive opens the controller when no game runs; an empty GUID closes it.
	PadLive(pad EnginePad, buzz bool) (PadLive, bool)
}

func padFeelJSON(list []PadFeelFor) string {
	if list == nil {
		list = []PadFeelFor{}
	}
	b, _ := json.Marshal(list)
	return string(b)
}

func padLiveRequest(pad EnginePad, buzz bool) string {
	b, _ := json.Marshal(struct {
		EnginePad
		Buzz bool `json:"buzz"`
	}{pad, buzz})
	return string(b)
}

var defaultPadFeel = PadFeel{Sticks: [2]StickFeel{{Inner: 0.10, Outer: 0.95}, {Inner: 0.10, Outer: 0.95}}, Trigger: 0.30, Rumble: 1}

// checkPadFeel refuses what could leave a controller useless.
func checkPadFeel(f PadFeel) error {
	in := func(v, least, most float64) bool { return !math.IsNaN(v) && v >= least && v <= most }
	if !in(f.Trigger, 0.05, 0.95) || !in(f.Rumble, 0, 1) {
		return errors.New("The trigger point has to be 5 to 95% and the vibration 0 to 100%.")
	}
	for _, s := range f.Sticks {
		if !in(s.Inner, 0, 0.6) || !in(s.Outer, 0.5, 1) || s.Outer < s.Inner+0.1 {
			return errors.New("The dead zone has to be 0 to 60%, and full tilt 50 to 100% and beyond the dead zone.")
		}
		if s.Centre == nil && s.Low == nil && s.High == nil {
			continue
		}
		if len(s.Centre) != 2 || len(s.Low) != 2 || len(s.High) != 2 {
			return errors.New("That calibration is not complete.")
		}
		for k := 0; k < 2; k++ {
			if !in(s.Centre[k], -0.5, 0.5) || !in(s.Low[k], -1, 1) || !in(s.High[k], -1, 1) || s.High[k]-s.Centre[k] < 0.3 || s.Centre[k]-s.Low[k] < 0.3 {
				return errors.New("The stick did not move far enough in every direction. Calibrate it again.")
			}
		}
	}
	return nil
}

// SetFeel keeps a controller's settings (nil: the defaults again) and gives them to the engine.
func (c *ControllerStore) SetFeel(key string, f *PadFeel) (KnownPad, error) {
	if f != nil {
		if err := checkPadFeel(*f); err != nil {
			return KnownPad{}, err
		}
	}
	c.mu.Lock()
	kp := c.doc.Known[key]
	if kp == nil {
		c.mu.Unlock()
		return KnownPad{}, errors.New("That controller is not remembered.")
	}
	kp.Feel = f
	out := *kp
	c.saveLocked()
	c.mu.Unlock()
	c.ApplyFeel()
	return out, nil
}

// ApplyFeel gives the engine every changed controller's settings, before a game starts and when one changes.
func (c *ControllerStore) ApplyFeel() {
	host, err := c.app.Emu.Host()
	if err != nil {
		return
	}
	h, ok := host.(PadFeelHost)
	if !ok || !h.CanPadFeel() {
		return
	}
	c.mu.Lock()
	var list []PadFeelFor
	for _, kp := range c.doc.Known {
		if kp.Feel != nil {
			list = append(list, PadFeelFor{EnginePad{GUID: kp.GUID, Port: kp.Port}, *kp.Feel})
		}
	}
	c.mu.Unlock()
	if r := h.SetPadFeel(list); r != 0 {
		c.app.Log.Printf("controllers: the engine refused the controller settings (%d)", r)
	}
}

// CanFeel: the chosen engine has these settings.
func (c *ControllerStore) CanFeel() bool {
	host, err := c.app.Emu.Host()
	if err != nil {
		return false
	}
	h, ok := host.(PadFeelHost)
	return ok && h.CanPadFeel()
}

// Live is what a remembered controller does now. Without a game the engine keeps it open for this; it is closed when
// nobody has asked for a few seconds.
func (c *ControllerStore) Live(key string, buzz bool) (PadLive, error) {
	c.mu.Lock()
	kp := c.doc.Known[key]
	if kp == nil {
		c.mu.Unlock()
		return PadLive{}, errors.New("That controller is not remembered.")
	}
	pad := EnginePad{GUID: kp.GUID, Port: kp.Port}
	c.mu.Unlock()
	host, err := c.app.Emu.Host()
	if err != nil {
		return PadLive{}, err
	}
	h, ok := host.(PadFeelHost)
	if !ok || !h.CanPadFeel() {
		return PadLive{}, errors.New("This engine has no controller settings.")
	}
	v, ok := h.PadLive(pad, buzz)
	if !ok {
		return PadLive{}, errors.New("The engine could not read the controller.")
	}
	c.mu.Lock()
	if c.liveEnd != nil {
		c.liveEnd.Stop()
	}
	c.liveEnd = time.AfterFunc(4*time.Second, func() { h.PadLive(EnginePad{}, false) })
	c.mu.Unlock()
	return v, nil
}
