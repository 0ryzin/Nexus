package main

import "testing"

// Every route registers without a clash (a duplicate pattern panics at start: 0.9.8 caught
// "GET /api/storage" twice only when NEXUS was started).
func TestServerRoutesRegister(t *testing.T) {
	a, _ := newTestApp(t, "")
	defer func() {
		if r := recover(); r != nil {
			t.Fatalf("routes: %v", r)
		}
	}()
	NewServer(a)
}
