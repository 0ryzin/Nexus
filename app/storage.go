package main

// Game storage (0.9.8). Games no longer need to live in the install folder, which an update
// replaces: the games folder is a durable folder of its own (Windows %USERPROFILE%\Games\NEXUS,
// Linux and the Steam Deck ~/Games/NEXUS; the user can choose another one). The install
// folder's Games is still scanned, so nothing earlier versions found disappears.
//
// Games left in the Games folder of an older NEXUS (an earlier version's folder, for example
// in Downloads) are found and offered: copy them to the games folder (verified; the originals
// are never moved or deleted), keep using them where they are (the folder is added to the
// library), or leave them. Nothing happens without the user's choice.

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

// defaultGamesDir: the durable games folder; fallback when no home folder is known.
func defaultGamesDir(fallback string) string {
	home, err := os.UserHomeDir()
	if err != nil || home == "" {
		return fallback
	}
	return filepath.Join(home, "Games", "NEXUS")
}

// applyGamesFolder: the user's chosen games folder, and remembering this install's own Games.
func (a *App) applyGamesFolder() {
	s := a.Settings.Get()
	if !a.Paths.IsPortable && strings.TrimSpace(s.Library.Main) != "" {
		a.Paths.Games = a.Paths.Resolve(s.Library.Main)
		_ = os.MkdirAll(a.Paths.Games, 0o755)
	}
	if a.Paths.IsPortable {
		return
	}
	cur := filepath.Clean(a.Paths.InstallGames)
	for _, d := range s.Library.Installs {
		if samePath(d, cur) {
			return
		}
	}
	_, _ = a.Settings.Update(func(g *GlobalSettings) { g.Library.Installs = append(g.Library.Installs, cur) })
}

func samePath(a, b string) bool {
	return strings.EqualFold(filepath.Clean(a), filepath.Clean(b))
}

var gameFileExts = map[string]bool{".nsp": true, ".xci": true, ".nsz": true, ".xcz": true, ".nup": true, ".nro": true, ".nca": true, ".nso": true}

type OlderGames struct {
	Path  string   `json:"path"`
	Files int      `json:"files"`
	Bytes int64    `json:"bytes"`
	Names []string `json:"names"` // a few file names, for the user to recognise
}

// gameFilesIn lists game files under dir (two levels: Games\Game Name\file.nsp).
func gameFilesIn(dir string) (files []string, total int64) {
	_ = filepath.WalkDir(dir, func(p string, d os.DirEntry, err error) error {
		if err != nil {
			return nil
		}
		if d.IsDir() {
			if rel, _ := filepath.Rel(dir, p); strings.Count(rel, string(filepath.Separator)) >= 2 {
				return filepath.SkipDir
			}
			return nil
		}
		if gameFileExts[strings.ToLower(filepath.Ext(p))] {
			if fi, err := d.Info(); err == nil && fi.Mode().IsRegular() {
				files = append(files, p)
				total += fi.Size()
			}
		}
		return nil
	})
	return
}

// OlderGameFolders: Games folders of other NEXUS installs that still hold game files and are
// not already scanned or dismissed. Candidates: installs NEXUS ran from before, and NEXUS
// folders next to this install's folder (NEXUS-0.9.3-Windows-x64\NEXUS beside this one).
func (a *App) OlderGameFolders() []OlderGames {
	s := a.Settings.Get()
	cands := append([]string{}, s.Library.Installs...)
	if parent := filepath.Dir(filepath.Dir(a.Paths.Root)); parent != "" {
		if ents, err := os.ReadDir(parent); err == nil {
			for _, e := range ents {
				if e.IsDir() && strings.HasPrefix(strings.ToUpper(e.Name()), "NEXUS") {
					cands = append(cands, filepath.Join(parent, e.Name(), "NEXUS", "Games"), filepath.Join(parent, e.Name(), "Games"))
				}
			}
		}
	}
	skip := append([]string{a.Paths.Games}, s.Library.MigrationDismissed...)
	for _, d := range a.Library.ScanDirs() {
		skip = append(skip, d)
	}
	var out []OlderGames
	seen := map[string]bool{}
	for _, c := range cands {
		c = filepath.Clean(c)
		k := strings.ToLower(c)
		if seen[k] || !dirExists(c) {
			continue
		}
		seen[k] = true
		skipped := false
		for _, sk := range skip {
			if samePath(sk, c) {
				skipped = true
			}
		}
		if skipped {
			continue
		}
		files, total := gameFilesIn(c)
		if len(files) == 0 {
			continue
		}
		og := OlderGames{Path: c, Files: len(files), Bytes: total}
		for i, f := range files {
			if i == 4 {
				break
			}
			og.Names = append(og.Names, filepath.Base(f))
		}
		out = append(out, og)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Path < out[j].Path })
	return out
}

// GameMigration: copying games from an older folder (one at a time, in the background).
type GameMigration struct {
	mu      sync.Mutex
	From    string `json:"from"`
	To      string `json:"to"`
	Total   int64  `json:"total"`
	Done    int64  `json:"done"`
	Copied  int    `json:"copied"`
	Skipped int    `json:"skipped"` // already in the games folder (same name and size)
	State   string `json:"state"`   // copying | done | error
	Error   string `json:"error,omitempty"`
}

var migration struct {
	sync.Mutex
	job *GameMigration
}

func (m *GameMigration) snapshot() GameMigration {
	m.mu.Lock()
	defer m.mu.Unlock()
	return GameMigration{From: m.From, To: m.To, Total: m.Total, Done: m.Done, Copied: m.Copied, Skipped: m.Skipped, State: m.State, Error: m.Error}
}

// MigrationStatus: the running or last copy, if any.
func MigrationStatus() *GameMigration {
	migration.Lock()
	defer migration.Unlock()
	if migration.job == nil {
		return nil
	}
	s := migration.job.snapshot()
	return &s
}

// MigrateGames copies every game file from an older Games folder into dest (the games folder
// unless the user chose another), keeping the sub-folders. Originals are never changed.
func (a *App) MigrateGames(from, dest string) error {
	from = filepath.Clean(from)
	if dest == "" {
		dest = a.Paths.Games
	}
	dest = filepath.Clean(dest)
	if !dirExists(from) {
		return errors.New("That folder no longer exists.")
	}
	if samePath(from, dest) || strings.HasPrefix(strings.ToLower(dest)+string(filepath.Separator), strings.ToLower(from)+string(filepath.Separator)) {
		return errors.New("Choose a destination outside the folder being copied.")
	}
	files, total := gameFilesIn(from)
	if len(files) == 0 {
		return errors.New("That folder has no games.")
	}
	if free, ok := freeSpace(dest); ok && free < uint64(total)+512<<20 {
		return fmt.Errorf("The destination has %s free; the games need %s.", fmtGB(int64(free)), fmtGB(total))
	}
	migration.Lock()
	if migration.job != nil && migration.job.snapshot().State == "copying" {
		migration.Unlock()
		return errors.New("Games are already being copied.")
	}
	job := &GameMigration{From: from, To: dest, Total: total, State: "copying"}
	migration.job = job
	migration.Unlock()
	go func() {
		err := a.copyGames(job, files)
		job.mu.Lock()
		if err != nil {
			job.State, job.Error = "error", err.Error()
		} else {
			job.State = "done"
		}
		job.mu.Unlock()
		a.Log.Printf("storage: copied %d game file(s) from %s to %s (%d already there)%s", job.Copied, from, dest, job.Skipped, map[bool]string{true: ": " + job.Error, false: ""}[err != nil])
		if err == nil {
			// the copies are what NEXUS uses now: the older folder is not offered again
			_, _ = a.Settings.Update(func(g *GlobalSettings) {
				g.Library.MigrationDismissed = append(g.Library.MigrationDismissed, from)
				if !samePath(dest, a.Paths.Games) {
					g.Library.Dirs = append(g.Library.Dirs, dest)
				}
			})
			go a.Library.Scan()
		}
		a.Events.Emit("storage.migration", job.snapshot())
	}()
	return nil
}

func (a *App) copyGames(job *GameMigration, files []string) error {
	for _, src := range files {
		rel, err := filepath.Rel(job.From, src)
		if err != nil || strings.HasPrefix(rel, "..") {
			continue
		}
		dst := filepath.Join(job.To, rel)
		fi, err := os.Stat(src)
		if err != nil {
			return err
		}
		if di, err := os.Stat(dst); err == nil {
			if di.Size() == fi.Size() {
				job.mu.Lock()
				job.Skipped++
				job.Done += fi.Size()
				job.mu.Unlock()
				continue
			}
			return fmt.Errorf("%s already exists in the destination with a different size; nothing was overwritten", rel)
		}
		if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
			return err
		}
		if err := copyFileProgress(src, dst, func(n int64) {
			job.mu.Lock()
			job.Done += n
			job.mu.Unlock()
		}); err != nil {
			return fmt.Errorf("%s could not be copied: %w", rel, err)
		}
		job.mu.Lock()
		job.Copied++
		job.mu.Unlock()
		a.Events.Emit("storage.migration", job.snapshot())
	}
	return nil
}

// copyFileProgress copies to a temporary name, checks the size and renames.
func copyFileProgress(src, dst string, progress func(int64)) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	fi, err := in.Stat()
	if err != nil {
		return err
	}
	tmp := dst + ".nexus-copy"
	out, err := os.Create(tmp)
	if err != nil {
		return err
	}
	buf := make([]byte, 4<<20)
	last := time.Now()
	var pending int64
	for {
		n, rerr := in.Read(buf)
		if n > 0 {
			if _, werr := out.Write(buf[:n]); werr != nil {
				out.Close()
				os.Remove(tmp)
				return werr
			}
			pending += int64(n)
			if time.Since(last) > 200*time.Millisecond {
				progress(pending)
				pending, last = 0, time.Now()
			}
		}
		if rerr == io.EOF {
			break
		}
		if rerr != nil {
			out.Close()
			os.Remove(tmp)
			return rerr
		}
	}
	progress(pending)
	if err := out.Sync(); err != nil {
		out.Close()
		os.Remove(tmp)
		return err
	}
	if err := out.Close(); err != nil {
		os.Remove(tmp)
		return err
	}
	if st, err := os.Stat(tmp); err != nil || st.Size() != fi.Size() {
		os.Remove(tmp)
		return errors.New("the copy is incomplete")
	}
	_ = os.Chtimes(tmp, fi.ModTime(), fi.ModTime())
	return os.Rename(tmp, dst)
}

func fmtGB(n int64) string { return fmt.Sprintf("%.1f GB", float64(n)/(1<<30)) }

// freeSpace: free bytes on the drive holding dir (or its nearest existing parent).
func freeSpace(dir string) (uint64, bool) {
	for d := dir; d != ""; d = filepath.Dir(d) {
		if dirExists(d) {
			free, total := diskSpace(d)
			return free, total > 0
		}
		if filepath.Dir(d) == d {
			break
		}
	}
	return 0, false
}
