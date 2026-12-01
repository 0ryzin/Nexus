//go:build !windows && (!linux || android)

package main

// Recording: Windows (capture_windows.go) and Linux (capture_linux.go); other platforms have none
// yet (docs/ARCHITECTURE.md). The fake backend below is only used by tests and the browser preview.
func newCaptureBackend(a *App) captureBackend {
	if fakeEngineEnabled() {
		return &fakeCapture{}
	}
	return nil
}
