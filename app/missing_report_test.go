package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestLastMissingReport(t *testing.T) {
	data := t.TempDir()
	if r := lastMissingReport(data); r != nil {
		t.Fatalf("no reports yet: %+v", r)
	}
	dir := filepath.Join(data, "independent", "reports")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	for i, f := range []struct{ name, text string }{{"0100000000010000.txt", "hid command 9999\n\nSVC 0x23\n"}, {"old.txt", "x\n"}, {"other.dat", "y\n"}} {
		p := filepath.Join(dir, f.name)
		if err := os.WriteFile(p, []byte(f.text), 0o644); err != nil {
			t.Fatal(err)
		}
		at := time.Unix(int64(2000-i*100), 0)
		if f.name == "other.dat" {
			at = time.Unix(9000, 0)
		}
		if err := os.Chtimes(p, at, at); err != nil {
			t.Fatal(err)
		}
	}
	r := lastMissingReport(data)
	if r == nil || r.Name != "0100000000010000" || r.Time != 2000 || len(r.Lines) != 2 || r.Lines[1] != "SVC 0x23" {
		t.Fatalf("the newest report: %+v", r)
	}
}
