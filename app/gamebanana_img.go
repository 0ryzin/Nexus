package main

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
)

// GameBanana pictures (mod thumbnails, screenshots) are fetched by NEXUS and served from
// localhost instead of being loaded by the web view from images.gamebanana.com (0.9.12).
//
// Why: on Linux the interface is WebKitGTK, whose HTTPS goes through GLib's TLS module
// (glib-networking). The AppImage bundles GLib, and the bundled GLib looks for that module where
// the build machine (Ubuntu) keeps it; on SteamOS / Arch it is elsewhere, so the web view could
// not open any https:// picture and the mod menu showed no thumbnails, while Windows (WebView2)
// did. Go's own TLS does not depend on any of that. Only GameBanana URLs are fetched; pictures
// are cached on disk.

const gbImgMax = 8 << 20

func (gb *gameBanana) imageDir() string {
	return filepath.Join(gb.app.Paths.System, "Cache", "gamebanana-img")
}

// Image returns the cached file for a GameBanana picture URL, downloading it once.
func (gb *gameBanana) Image(raw string) (string, error) {
	u, err := url.Parse(raw)
	if err != nil || !gbAllowedURL(u) {
		return "", errors.New("not a GameBanana picture")
	}
	sum := sha256.Sum256([]byte(u.String()))
	ext := strings.ToLower(filepath.Ext(u.Path))
	switch ext {
	case ".jpg", ".jpeg", ".png", ".webp", ".gif":
	default:
		ext = ".img"
	}
	p := filepath.Join(gb.imageDir(), hex.EncodeToString(sum[:16])+ext)
	if fi, err := os.Stat(p); err == nil && fi.Size() > 0 {
		return p, nil
	}
	resp, err := gb.client.Get(u.String())
	if err != nil {
		return "", err
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		return "", fmt.Errorf("GameBanana answered %s", resp.Status)
	}
	if ct := resp.Header.Get("Content-Type"); ct != "" && !strings.HasPrefix(ct, "image/") {
		return "", errors.New("not a picture")
	}
	data, err := io.ReadAll(io.LimitReader(resp.Body, gbImgMax+1))
	if err != nil {
		return "", err
	}
	if len(data) > gbImgMax || len(data) == 0 {
		return "", errors.New("picture too large or empty")
	}
	if ct := http.DetectContentType(data); !strings.HasPrefix(ct, "image/") {
		return "", errors.New("not a picture")
	}
	if err := os.MkdirAll(gb.imageDir(), 0o755); err != nil {
		return "", err
	}
	if err := writeFileAtomic(p, data); err != nil {
		return "", err
	}
	return p, nil
}
