package main

// A game's own entry in Steam (NEXUS 0.9.8): Steam (and Steam Deck Gaming Mode) shows the game
// with its own name and icon, and starting it starts NEXUS with --game <key>, which goes straight
// into the game (or hands the game to a NEXUS that is already open).

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

// SteamGameResult: which Steam users got the game's entry, and which had it already.
type SteamGameResult struct {
	AppID   uint32   `json:"appId"`
	Added   []string `json:"added"`
	Already []string `json:"already"`
}

// singleInstanceGame: this start's --game request, handed to a NEXUS that is already open.
var singleInstanceGame string

// gameLaunchOption is what a game's Steam entry passes to NEXUS.
func gameLaunchOption(key string) string { return "--game " + key }

// AddGameToSteam adds a game's own entry to each Steam user's shortcut list that does not have
// one for it yet, with the game's artwork as its icon and capsule. Steam must be closed; the list
// is backed up and checked after writing.
func (a *App) AddGameToSteam(key string) (SteamGameResult, error) {
	var res SteamGameResult
	g, ok := a.Library.Get(key)
	if !ok {
		return res, errors.New("game not found")
	}
	st := a.SteamStatus()
	if !st.Supported {
		return res, errors.New("Adding games to Steam is for Linux and the Steam Deck; on Windows add NEXUS in Steam › Games › Add a Non-Steam Game and start the game from NEXUS.")
	}
	users := steamUserdata()
	if len(users) == 0 {
		return res, errors.New("Steam was not found on this device (no Steam user folders). Install Steam and sign in once, then try again.")
	}
	if steamRunning() {
		return res, errors.New("Close Steam first: Steam keeps its shortcut list in memory and writes it back when it exits. In Desktop Mode: Steam › Exit. Then choose Add to Steam again and start Steam afterwards.")
	}
	name := strings.TrimSpace(g.Title)
	if name == "" {
		name = key
	}
	exe, dir := `"`+st.Launcher+`"`, `"`+filepath.Dir(st.Launcher)+`"`
	launch := gameLaunchOption(key)
	res.AppID = shortcutAppID(exe+" "+launch, name)
	art := a.Library.ArtPath(key, "")
	for _, u := range users {
		id := filepath.Base(u)
		path := filepath.Join(u, "config", "shortcuts.vdf")
		old, err := os.ReadFile(path)
		if err != nil && !os.IsNotExist(err) {
			return res, err
		}
		have := false
		for _, sc := range parseShortcuts(old) {
			if strings.Contains(sc.launch, launch) && startsNexus(sc, st.Launcher) {
				have = true
			}
		}
		if have {
			res.Already = append(res.Already, id)
			continue
		}
		grid := filepath.Join(u, "config", "grid")
		icon := ""
		if art != "" {
			// the game's artwork: its small icon and its square capsule, never over the user's own
			if err := os.MkdirAll(grid, 0o755); err == nil {
				if b, err := os.ReadFile(art); err == nil {
					ext := strings.ToLower(filepath.Ext(art))
					if ext != ".png" && ext != ".jpg" && ext != ".jpeg" {
						ext = ".png"
					}
					for _, pat := range []string{"%d_icon", "%dp"} {
						dst := filepath.Join(grid, fmt.Sprintf(pat, res.AppID)+ext)
						if !fileExists(dst) {
							_ = writeFileAtomic(dst, b)
						}
						if pat == "%d_icon" {
							icon = dst
						}
					}
				}
			}
		}
		data, err := appendShortcutWith(old, res.AppID, name, exe, dir, icon, launch)
		if err != nil {
			return res, err
		}
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			return res, err
		}
		backup := ""
		if len(old) > 0 {
			backup = path + ".nexus-backup-" + time.Now().Format("20060102-150405")
			if err := os.WriteFile(backup, old, 0o644); err != nil {
				return res, err
			}
		}
		if err := writeFileAtomic(path, data); err != nil {
			return res, err
		}
		check, _ := os.ReadFile(path)
		found := false
		for _, sc := range parseShortcuts(check) {
			found = found || sc.appID == res.AppID && sc.launch == launch
		}
		if !found || len(parseShortcuts(check)) != len(parseShortcuts(old))+1 {
			if backup != "" {
				_ = os.WriteFile(path, old, 0o644)
			} else {
				_ = os.Remove(path)
			}
			return res, errors.New("Steam's shortcut list did not read back as expected; the original was restored")
		}
		res.Added = append(res.Added, id)
		a.Log.Printf("steam: %q added to Steam user %s (app ID %d, %s); backup %s", name, id, res.AppID, launch, firstNonEmpty(backup, "none (new list)"))
	}
	return res, nil
}

// ---- starting a game from outside (--game <key or Title ID>)

// gameFromArgs: the game asked for on the command line, "" if none.
func gameFromArgs(args []string) string {
	for i, s := range args {
		if s == "--game" && i+1 < len(args) {
			return strings.TrimSpace(args[i+1])
		}
		if v, ok := strings.CutPrefix(s, "--game="); ok {
			return strings.TrimSpace(v)
		}
	}
	return ""
}

// RequestGame asks NEXUS's interface to start a game (from --game, at start or handed over by a
// second start). A Title ID is accepted as well as a library key. The interface starts it once a
// user is chosen and no other game runs.
func (a *App) RequestGame(id string) {
	key := id
	if _, ok := a.Library.Get(key); !ok {
		for _, g := range a.Library.Games() {
			if strings.EqualFold(g.TitleID, id) {
				key = g.Key
				break
			}
		}
	}
	if _, ok := a.Library.Get(key); !ok {
		a.Log.Printf("launch request: %q is not in the library", id)
		a.Events.Emit("launch.request", map[string]any{"error": fmt.Sprintf("The game %q that Steam asked for is not in your NEXUS library.", id)})
		return
	}
	a.launchReqMu.Lock()
	a.launchReq = key
	a.launchReqMu.Unlock()
	a.Log.Printf("launch request: %s", key)
	a.Events.Emit("launch.request", map[string]any{"key": key})
	if a.UI != nil {
		a.UI.Restore()
	}
}

// TakeGameRequest: the game asked for and not started yet ("" if none); taking it clears it.
func (a *App) TakeGameRequest() string {
	a.launchReqMu.Lock()
	defer a.launchReqMu.Unlock()
	k := a.launchReq
	a.launchReq = ""
	return k
}

// gameRequestFile: where a second start leaves its --game request for the running NEXUS
// (Windows, where the running NEXUS is only brought to the front). system: Paths.System.
func gameRequestFile(system string) string { return filepath.Join(system, "game-request.txt") }

// systemDirFor: Paths.System for a data folder (as newPaths does), for a second start.
func systemDirFor(data string, portable bool) string {
	if portable {
		return filepath.Join(data, "System")
	}
	return data
}

// requests that arrive before NEXUS is ready (a second start during the first one's start)
var (
	gameReqMu      sync.Mutex
	gameReqApp     *App
	gameReqPending []string
)

// forwardGameRequest: a --game request handed over by a second start (Linux socket).
func forwardGameRequest(id string) {
	gameReqMu.Lock()
	a := gameReqApp
	if a == nil {
		gameReqPending = append(gameReqPending, id)
	}
	gameReqMu.Unlock()
	if a != nil {
		a.RequestGame(id)
	}
}

// gameRequestsReady: NEXUS is up; requests from the command line and from second starts go to
// the interface.
func (a *App) gameRequestsReady(args []string) {
	gameReqMu.Lock()
	gameReqApp = a
	pending := gameReqPending
	gameReqPending = nil
	gameReqMu.Unlock()
	if id := gameFromArgs(args); id != "" {
		pending = append(pending, id)
	}
	for _, id := range pending {
		a.RequestGame(id)
	}
	go a.watchGameRequests()
}

// watchGameRequests picks up requests left by a second start (every second; one stat call).
func (a *App) watchGameRequests() {
	p := gameRequestFile(a.Paths.System)
	for range time.Tick(time.Second) {
		b, err := os.ReadFile(p)
		if err != nil {
			continue
		}
		_ = os.Remove(p)
		if id := strings.TrimSpace(string(b)); id != "" {
			a.RequestGame(id)
		}
	}
}
