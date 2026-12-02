package main

import "testing"

func TestDedupePads(t *testing.T) {
	one := []PadInfo{
		{GUID: "a", Name: "Xbox 360 Controller", Type: "xbox360", Vendor: 0x045e, Product: 0x028e, Path: "XInput#0"},
		{GUID: "b", Name: "Xbox Series X Controller", Type: "xboxone", Vendor: 0x045e, Product: 0x0b13, Path: `\\?\HID#VID_045E&PID_0B13`},
	}
	if got := dedupePads(one, "windows"); len(got) != 1 || got[0].GUID != "a" {
		t.Fatalf("one physical Xbox controller: got %+v", got)
	}
	two := []PadInfo{
		{GUID: "a", Vendor: 0x045e, Path: "XInput#0"},
		{GUID: "a", Port: 1, Vendor: 0x045e, Path: "XInput#1"},
		{GUID: "p", Vendor: 0x054c, Path: "hid-ps5"},
	}
	if got := dedupePads(two, "windows"); len(got) != 3 {
		t.Fatalf("two Xbox controllers and a DualSense must stay: got %d", len(got))
	}
	if got := dedupePads(one, "linux"); len(got) != 2 {
		t.Fatalf("Linux is left as it is")
	}
}
