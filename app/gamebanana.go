package main

// GameBanana mods (0.9.3): search a game's mods on gamebanana.com, show a mod's files, and
// install one through the same installer as Import a mod (gamecontent.go AddMod): the archive is
// checked whole before anything is written (no paths outside the mod, no links, size limit, a
// mod for another game refused), the game's own files are never changed, nothing is overwritten,
// and nothing downloaded is ever run.
//
// API: GameBanana's public API v11, no account or key (Util/Game/NameMatch, Game/<id>/Subfeed,
// Mod/<id>/ProfilePage). Idea and reference: SimpleModDownloader by PoloNX (GPL-3.0,
// github.com/PoloNX/SimpleModDownloader), a Switch homebrew that downloads GameBanana mods; this
// is NEXUS's own code, none of it is copied.
//
// Downloads are untrusted: only https from gamebanana.com hosts (redirects included), a size
// limit, the MD5 GameBanana lists checked, ZIP archives only (7z / RAR: the user extracts them and
// uses Import), and the downloaded data is kept in memory, never written as it came.

import (
	"crypto/md5"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"
)

var gbAPI = "https://gamebanana.com/apiv11"

// gbTestHost: a stand-in GameBanana in tests (host:port); empty in NEXUS
var gbTestHost = ""

const gbMaxDownload = 2 << 30 // 2 GB

type GBMod struct {
	ID       int64  `json:"id"`
	Name     string `json:"name"`
	Author   string `json:"author,omitempty"`
	Category string `json:"category,omitempty"`
	Thumb    string `json:"thumb,omitempty"`
	Likes    int64  `json:"likes,omitempty"`
	Views    int64  `json:"views,omitempty"`
	Updated  int64  `json:"updated,omitempty"`
	URL      string `json:"url,omitempty"`
	// Installed: the mod folder, when this mod was installed for the game from GameBanana
	Installed string `json:"installed,omitempty"`
}

type GBFile struct {
	ID          int64  `json:"id"`
	Name        string `json:"name"`
	Size        int64  `json:"size"`
	MD5         string `json:"md5,omitempty"`
	Description string `json:"description,omitempty"`
	Added       int64  `json:"added,omitempty"`
	Zip         bool   `json:"zip"`                // NEXUS can install it (a .zip)
	Analysis    string `json:"analysis,omitempty"` // GameBanana's own file scan result, as given
	download    string
}

type GBModPage struct {
	GBMod
	Description string    `json:"description,omitempty"`
	Summary     string    `json:"summary,omitempty"`
	Files       []GBFile  `json:"files"`
	Game        string    `json:"game,omitempty"`
	Images      []GBImage `json:"images,omitempty"` // preview images and screenshots
	Version     string    `json:"version,omitempty"`
	Downloads   int64     `json:"downloads,omitempty"`
	SubCategory string    `json:"subCategory,omitempty"`
	// Requirements: other mods or tools the author says this one needs (name, link)
	Requirements [][2]string `json:"requirements,omitempty"`
	// Installed: the folder of this mod in the game's mods, when installed from GameBanana
	Installed string `json:"installed,omitempty"`
}

type GBImage struct {
	Thumb   string `json:"thumb"`
	Full    string `json:"full"`
	Caption string `json:"caption,omitempty"`
}

type GBSearch struct {
	GameID   int64   `json:"gameId"`
	GameName string  `json:"gameName"`
	Mods     []GBMod `json:"mods"`
	Complete bool    `json:"complete"`
}

type gameBanana struct {
	app    *App
	client *http.Client
	mu     sync.Mutex
	games  map[string]gbGame // title -> GameBanana game
}

type gbGame struct {
	ID   int64  `json:"id"`
	Name string `json:"name"`
}

func newGameBanana(a *App) *gameBanana {
	gb := &gameBanana{app: a, games: map[string]gbGame{}}
	gb.client = &http.Client{Timeout: 60 * time.Second, CheckRedirect: func(r *http.Request, via []*http.Request) error {
		if len(via) > 5 {
			return errors.New("too many redirects")
		}
		if !gbAllowedURL(r.URL) {
			return fmt.Errorf("the download went to %s, which is not GameBanana; stopped", r.URL.Host)
		}
		return nil
	}}
	return gb
}

// gbAllowedURL: https to gamebanana.com or one of its subdomains (files.gamebanana.com, …)
func gbAllowedURL(u *url.URL) bool {
	if u == nil || u.Scheme != "https" || u.User != nil {
		return false
	}
	h := strings.ToLower(u.Hostname())
	if gbTestHost != "" && u.Host == gbTestHost {
		return true
	}
	return h == "gamebanana.com" || strings.HasSuffix(h, ".gamebanana.com")
}

func (gb *gameBanana) getJSON(u string, v any) error {
	req, _ := http.NewRequest("GET", u, nil)
	req.Header.Set("User-Agent", "NEXUS/"+AppVersion)
	req.Header.Set("Accept", "application/json")
	resp, err := gb.client.Do(req)
	if err != nil {
		return fmt.Errorf("GameBanana could not be reached (%v).", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		return fmt.Errorf("GameBanana answered %s.", resp.Status)
	}
	return json.NewDecoder(io.LimitReader(resp.Body, 16<<20)).Decode(v)
}

var reNonWord = regexp.MustCompile(`[^a-z0-9]+`)

func gbNorm(s string) string {
	return strings.Trim(reNonWord.ReplaceAllString(strings.ToLower(s), " "), " ")
}

// gbKnownGames: GameBanana games for title IDs whose name is shared with another release (NEXUS
// 0.9.9). The Switch 2 remake of Ocarina of Time is called "The Legend of Zelda: Ocarina of
// Time", the name of the 1998 original, so a name search found the original's mods. On
// GameBanana the remake is "The Legend of Zelda: Ocarina of Time (Switch 2)", game 26242.
var gbKnownGames = map[string]gbGame{
	"0400486024DEC000": {26242, "The Legend of Zelda: Ocarina of Time (Switch 2)"},
}

// GameFor finds the GameBanana game for a library game (remembered for the session). The title
// ID decides first; for a Switch 2 game the "(Switch 2)" page GameBanana keeps for such games is
// tried before the plain name, and the plain name is used only when GameBanana has exactly that
// name, so a game shared by name with another release is never silently given its mods.
func (gb *gameBanana) GameFor(title, titleID string) (gbGame, error) {
	titleID = strings.ToUpper(baseTitleOf(titleID))
	if g, ok := gbKnownGames[titleID]; ok {
		return g, nil
	}
	key := titleID + "|" + title
	gb.mu.Lock()
	if g, ok := gb.games[key]; ok {
		gb.mu.Unlock()
		return g, nil
	}
	gb.mu.Unlock()
	q := strings.TrimSpace(regexp.MustCompile(`\s*[\[(].*$`).ReplaceAllString(title, ""))
	names := []string{q}
	if isSwitch2Title(titleID) {
		names = []string{q + " (Switch 2)", q}
	}
	var g gbGame
	found := false
	for i, name := range names {
		var r struct {
			Records []struct {
				ID   int64  `json:"_idRow"`
				Name string `json:"_sName"`
			} `json:"_aRecords"`
		}
		if err := gb.getJSON(gbAPI+"/Util/Game/NameMatch?_sName="+url.QueryEscape(name), &r); err != nil {
			return gbGame{}, err
		}
		want := gbNorm(name)
		for _, x := range r.Records {
			if gbNorm(x.Name) == want {
				g, found = gbGame{x.ID, x.Name}, true
				break
			}
		}
		if found {
			break
		}
		// no exact name: the closest match only for the last name tried and only for a game
		// that is not a Switch 2 release (its plain name is often the original's)
		if i == len(names)-1 && len(r.Records) > 0 && !isSwitch2Title(titleID) {
			g, found = gbGame{r.Records[0].ID, r.Records[0].Name}, true
		}
	}
	if !found {
		return gbGame{}, fmt.Errorf("GameBanana has no page NEXUS can tell is %q. Use Browse on gamebanana.com to find its mods.", q)
	}
	gb.mu.Lock()
	gb.games[key] = g
	gb.mu.Unlock()
	return g, nil
}

type gbRecord struct {
	ID        int64  `json:"_idRow"`
	Name      string `json:"_sName"`
	Model     string `json:"_sModelName"`
	Profile   string `json:"_sProfileUrl"`
	Updated   int64  `json:"_tsDateUpdated"`
	Modified  int64  `json:"_tsDateModified"`
	Likes     int64  `json:"_nLikeCount"`
	Views     int64  `json:"_nViewCount"`
	Submitter struct {
		Name string `json:"_sName"`
	} `json:"_aSubmitter"`
	RootCategory struct {
		Name string `json:"_sName"`
	} `json:"_aRootCategory"`
	Preview struct {
		Images []struct {
			Base    string `json:"_sBaseUrl"`
			F220    string `json:"_sFile220"`
			F530    string `json:"_sFile530"`
			F       string `json:"_sFile"`
			Caption string `json:"_sCaption"`
		} `json:"_aImages"`
	} `json:"_aPreviewMedia"`
}

func (r gbRecord) mod() GBMod {
	m := GBMod{ID: r.ID, Name: r.Name, Author: r.Submitter.Name, Category: r.RootCategory.Name, Likes: r.Likes, Views: r.Views, URL: r.Profile}
	m.Updated = r.Updated
	if m.Updated == 0 {
		m.Updated = r.Modified
	}
	if len(r.Preview.Images) > 0 {
		im := r.Preview.Images[0]
		f := im.F220
		if f == "" {
			f = im.F
		}
		if u, err := url.Parse(im.Base + "/" + f); err == nil && gbAllowedURL(u) {
			m.Thumb = u.String()
		}
	}
	return m
}

// Search lists a game's mods on GameBanana (query optional), 15 a page.
func (gb *gameBanana) Search(title, titleID, query string, page int) (GBSearch, error) {
	g, err := gb.GameFor(title, titleID)
	if err != nil {
		return GBSearch{}, err
	}
	if page < 1 {
		page = 1
	}
	u := fmt.Sprintf("%s/Game/%d/Subfeed?_nPage=%d&_sSort=default&_csvModelInclusions=Mod", gbAPI, g.ID, page)
	if q := strings.TrimSpace(query); len(q) >= 2 {
		u += "&_sName=" + url.QueryEscape(q)
	}
	var r struct {
		Meta struct {
			Complete bool `json:"_bIsComplete"`
		} `json:"_aMetadata"`
		Records []gbRecord `json:"_aRecords"`
	}
	if err := gb.getJSON(u, &r); err != nil {
		return GBSearch{}, err
	}
	out := GBSearch{GameID: g.ID, GameName: g.Name, Mods: []GBMod{}, Complete: r.Meta.Complete}
	for _, x := range r.Records {
		if x.Model == "" || x.Model == "Mod" {
			out.Mods = append(out.Mods, x.mod())
		}
	}
	return out, nil
}

// Mod returns a mod's page with its files.
func (gb *gameBanana) Mod(id int64) (GBModPage, error) {
	var r struct {
		gbRecord
		Text      string          `json:"_sText"`
		Desc      string          `json:"_sDescription"`
		Version   string          `json:"_sVersion"`
		Downloads int64           `json:"_nDownloadCount"`
		Reqs      json.RawMessage `json:"_aRequirements"`
		Category  struct {
			Name string `json:"_sName"`
		} `json:"_aCategory"`
		Game struct {
			Name string `json:"_sName"`
		} `json:"_aGame"`
		Files []struct {
			ID       int64  `json:"_idRow"`
			File     string `json:"_sFile"`
			Size     int64  `json:"_nFilesize"`
			MD5      string `json:"_sMd5Checksum"`
			URL      string `json:"_sDownloadUrl"`
			Desc     string `json:"_sDescription"`
			Added    int64  `json:"_tsDateAdded"`
			Analysis string `json:"_sAnalysisResult"`
		} `json:"_aFiles"`
	}
	if err := gb.getJSON(fmt.Sprintf("%s/Mod/%d/ProfilePage", gbAPI, id), &r); err != nil {
		return GBModPage{}, err
	}
	p := GBModPage{GBMod: r.gbRecord.mod(), Game: r.Game.Name, Files: []GBFile{}, Description: gbPlainText(r.Text, 6000),
		Summary: gbPlainText(r.Desc, 300), Version: r.Version, Downloads: r.Downloads, SubCategory: r.Category.Name}
	for _, im := range r.gbRecord.Preview.Images {
		th, full := im.F220, im.F
		if im.F530 != "" {
			th = im.F530
		}
		if th == "" {
			th = full
		}
		tu, terr := url.Parse(im.Base + "/" + th)
		fu, ferr := url.Parse(im.Base + "/" + full)
		if terr == nil && ferr == nil && gbAllowedURL(tu) && gbAllowedURL(fu) {
			p.Images = append(p.Images, GBImage{Thumb: tu.String(), Full: fu.String(), Caption: gbPlainText(im.Caption, 200)})
		}
	}
	// requirements: [[name, url], ...] (sometimes an object or empty)
	var reqs [][]string
	if json.Unmarshal(r.Reqs, &reqs) == nil {
		for _, q := range reqs {
			if len(q) == 0 {
				continue
			}
			link := ""
			if len(q) >= 2 {
				if u, err := url.Parse(q[1]); err == nil && u.Scheme == "https" {
					link = u.String()
				}
			}
			p.Requirements = append(p.Requirements, [2]string{gbPlainText(q[0], 200), link})
		}
	}
	if p.ID == 0 {
		p.ID = id
	}
	for _, f := range r.Files {
		p.Files = append(p.Files, GBFile{ID: f.ID, Name: f.File, Size: f.Size, MD5: strings.ToLower(f.MD5), Description: f.Desc, Added: f.Added,
			Zip: gbInstallableExt(f.File), Analysis: f.Analysis, download: f.URL})
	}
	return p, nil
}

var reTags = regexp.MustCompile(`<[^>]*>`)

// gbPlainText: a mod's description without HTML (shown as text, never as markup)
func gbPlainText(s string, max int) string {
	s = strings.NewReplacer("<br>", "\n", "<br/>", "\n", "<br />", "\n", "</p>", "\n").Replace(s)
	s = reTags.ReplaceAllString(s, "")
	s = strings.NewReplacer("&amp;", "&", "&lt;", "<", "&gt;", ">", "&quot;", `"`, "&#39;", "'", "&nbsp;", " ").Replace(s)
	s = strings.TrimSpace(s)
	if r := []rune(s); len(r) > max {
		s = string(r[:max]) + "…"
	}
	return s
}

// Install downloads one file of a mod and installs it for the game (key).
func (gb *gameBanana) Install(key string, modID, fileID int64) ([]string, error) {
	page, err := gb.Mod(modID)
	if err != nil {
		return nil, err
	}
	var f *GBFile
	for i := range page.Files {
		if page.Files[i].ID == fileID {
			f = &page.Files[i]
		}
	}
	if f == nil {
		return nil, errors.New("That file is no longer on the mod's GameBanana page.")
	}
	if !f.Zip {
		return nil, fmt.Errorf("%s is not a ZIP, RAR or 7z archive, so NEXUS cannot install it. Download it from GameBanana, extract it, and use Import a mod folder.", f.Name)
	}
	if f.Size > gbMaxDownload {
		return nil, errors.New("This file is larger than NEXUS downloads (2 GB).")
	}
	u, err := url.Parse(f.download)
	if err != nil || !gbAllowedURL(u) {
		return nil, errors.New("The file's download address is not on GameBanana; it was not downloaded.")
	}
	req, _ := http.NewRequest("GET", u.String(), nil)
	req.Header.Set("User-Agent", "NEXUS/"+AppVersion)
	dl := *gb.client
	dl.Timeout = 30 * time.Minute
	resp, err := dl.Do(req)
	if err != nil {
		return nil, fmt.Errorf("The download failed (%v).", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		return nil, fmt.Errorf("The download failed: GameBanana answered %s.", resp.Status)
	}
	limit := int64(gbMaxDownload)
	if f.Size > 0 {
		limit = f.Size + 1<<20
	}
	data, err := io.ReadAll(io.LimitReader(resp.Body, limit+1))
	if err != nil {
		return nil, fmt.Errorf("The download failed (%v).", err)
	}
	if int64(len(data)) > limit {
		return nil, errors.New("The download is larger than GameBanana says the file is; it was not installed.")
	}
	if f.MD5 != "" {
		sum := md5.Sum(data)
		if hex.EncodeToString(sum[:]) != f.MD5 {
			return nil, errors.New("The downloaded file does not match GameBanana's checksum; it was not installed.")
		}
	}
	if archiveKind(data) == "" {
		return nil, errors.New("The downloaded file is not a ZIP, RAR or 7z archive; it was not installed.")
	}
	if data, err = archiveToZip(data); err != nil {
		return nil, err
	}
	name := modName(page.Name)
	if name == "" {
		name = strings.TrimSuffix(f.Name, filepath.Ext(f.Name))
	}
	added, err := gb.app.Content.AddMod(key, "", data, name+".zip")
	if err != nil {
		return added, err
	}
	g, _ := gb.app.Content.game(key)
	for _, n := range added {
		src := map[string]any{"source": "gamebanana", "modId": modID, "fileId": fileID, "file": f.Name, "name": page.Name, "author": page.Author, "url": page.URL, "installed": time.Now().Unix()}
		b, _ := json.MarshalIndent(src, "", "  ")
		_ = os.WriteFile(filepath.Join(gb.app.Content.modsDir(g.TitleID), n, ".nexus-source.json"), b, 0o644)
	}
	gb.app.Log.Printf("mods: GameBanana mod %d file %d installed for %s as %s", modID, fileID, g.TitleID, strings.Join(added, ", "))
	return added, nil
}

func atoi64(s string) int64 { n, _ := strconv.ParseInt(s, 10, 64); return n }

func gbInstallableExt(name string) bool {
	switch strings.ToLower(filepath.Ext(name)) {
	case ".zip", ".rar", ".7z":
		return true
	}
	return false
}

// installedFromGameBanana: GameBanana mod ID -> mod folder, for the game's installed mods
// (switched-off mods stay in the same folder, so they count too)
func (gb *gameBanana) installedFromGameBanana(key string) map[int64]string {
	out := map[int64]string{}
	g, err := gb.app.Content.game(key)
	if err != nil {
		return out
	}
	dir := gb.app.Content.modsDir(g.TitleID)
	ents, _ := os.ReadDir(dir)
	for _, e := range ents {
		if !e.IsDir() {
			continue
		}
		var src struct {
			ModID int64 `json:"modId"`
		}
		if readJSON(filepath.Join(dir, e.Name(), ".nexus-source.json"), &src) == nil && src.ModID > 0 {
			out[src.ModID] = e.Name()
		}
	}
	return out
}
