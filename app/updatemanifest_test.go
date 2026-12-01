package main

import (
	"fmt"
	"net/http"
	"net/http/httptest"
	"testing"
)

// LATEST.json announces private test builds (0.9.8): a newer one is announced without a
// download, the same or an older one is not, and the release page's 404 (no releases) is not
// shown as an error.
func TestUpdateManifestPrivateBuild(t *testing.T) {
	manifest := ""
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/LATEST.json" {
			if manifest == "" {
				http.NotFound(w, r)
				return
			}
			fmt.Fprint(w, manifest)
			return
		}
		http.NotFound(w, r) // no GitHub releases
	}))
	defer srv.Close()
	old := latestManifestURL
	latestManifestURL = srv.URL + "/LATEST.json?repo=%s"
	defer func() { latestManifestURL = old }()
	oldV := AppVersion
	defer func() { AppVersion = oldV }()
	a, _ := newTestApp(t, "")
	a.Updater.api = srv.URL

	AppVersion = "0.9.3"
	manifest = `{"version":"0.9.8","private":true,"notes":"New things"}`
	info := a.Updater.Check()
	if !info.Available || !info.Private || info.Latest != "0.9.8" || info.Error != "" || info.assetURL != "" || info.Message == "" {
		t.Fatalf("0.9.3 with 0.9.8 private: %+v", info)
	}
	AppVersion = "0.9.8"
	info = a.Updater.Check()
	if info.Available || info.Error != "" {
		t.Fatalf("0.9.8 told about 0.9.8: %+v", info)
	}
	manifest = `{"version":"1.0.0","private":false}`
	if info = a.Updater.Check(); !info.Available || info.Private || info.Latest != "1.0.0" {
		t.Fatalf("0.9.8 with 1.0.0: %+v", info)
	}
	manifest = ""
	if info = a.Updater.Check(); info.Available {
		t.Fatalf("no manifest, no release: %+v", info)
	}
}

// Tests never read the real LATEST.json (CI has network access; the live file would change
// results): an address that refuses connections unless a test sets its own server.
func init() { latestManifestURL = "http://127.0.0.1:1/LATEST.json?repo=%s" }
