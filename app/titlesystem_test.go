package main

import "testing"

func TestTitleSystem(t *testing.T) {
	for id, want := range map[string]string{"0100606026F12000": "switch1", "0400486024DEC000": "switch2", "": "", "0100": "", "0500000000000000": ""} {
		if got := titleSystem(id); got != want {
			t.Errorf("%q: %q, not %q", id, got, want)
		}
	}
}
