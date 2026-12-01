package main

import (
	"os"
	"testing"
)

// mustRead: a file's content, or the test stops (all platforms).
func mustRead(t *testing.T, p string) []byte {
	b, err := os.ReadFile(p)
	if err != nil {
		t.Fatal(err)
	}
	return b
}
