package main

import "testing"

// NEXUS 0.9.9: the square shape puts the readings one per line in a corner box; the compact
// density stays one short line whatever the shape.
func TestHudSquarePlace(t *testing.T) {
	img := pxRect{0, 0, 1920, 1080}
	cfg := PerfMonitorSettings{Position: "top", Density: "standard", Shape: "square", Metrics: []string{"fps", "frametime", "cpu", "gpu"}, Scale: 100}
	b := hudPlace(img, cfg)
	if b.Rows < 2 || !b.Fit {
		t.Fatalf("square box %+v", b)
	}
	cfg.Position = "bottom"
	if bb := hudPlace(img, cfg); !bb.Bottom || bb.Y+bb.Rows*bb.H > img.B {
		t.Fatalf("bottom square box leaves the picture: %+v", bb)
	}
	cfg.Density = "compact"
	if c := hudPlace(img, cfg); c.Rows != 0 {
		t.Fatalf("compact density must stay one line: %+v", c)
	}
	cfg.Shape, cfg.Density = "", "standard"
	if s := hudPlace(img, cfg); s.Rows != 0 || s.Fit {
		t.Fatalf("strip: %+v", s)
	}
}
