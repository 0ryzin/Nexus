package main

import (
	"archive/zip"
	"bytes"
	"encoding/binary"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ulikunitz/xz/lzma"
)

// ---- test archive builders (by hand, from the formats' published layouts)

func vint(v uint64) []byte {
	var b []byte
	for {
		c := byte(v & 0x7F)
		v >>= 7
		if v != 0 {
			b = append(b, c|0x80)
		} else {
			return append(b, c)
		}
	}
}

func rar5Block(fields []byte, data []byte) []byte {
	body := append(vint(uint64(len(fields))), fields...)
	c := make([]byte, 4)
	binary.LittleEndian.PutUint32(c, crc32.ChecksumIEEE(body))
	return append(append(c, body...), data...)
}

type rarFile struct {
	name string
	data []byte
	dir  bool
	link bool
}

// buildRAR5: a RAR 5 archive with stored (uncompressed) files
func buildRAR5(files []rarFile) []byte {
	out := []byte("Rar!\x1a\x07\x01\x00")
	out = append(out, rar5Block(append(append(vint(1), vint(0)...), vint(0)...), nil)...) // main
	for _, f := range files {
		var h []byte
		h = append(h, vint(2)...)    // file header
		h = append(h, vint(0x02)...) // data area present
		h = append(h, vint(uint64(len(f.data)))...)
		flags := uint64(0x04)
		if f.dir {
			flags |= 0x01
		}
		h = append(h, vint(flags)...)
		h = append(h, vint(uint64(len(f.data)))...)
		attr := uint64(0o644)
		if f.link {
			attr = 0o120777 // Unix symlink mode
		}
		if f.dir {
			attr = 0o40755
		}
		h = append(h, vint(attr)...)
		c := make([]byte, 4)
		binary.LittleEndian.PutUint32(c, crc32.ChecksumIEEE(f.data))
		h = append(h, c...)
		h = append(h, vint(0)...) // stored
		h = append(h, vint(1)...) // Unix
		h = append(h, vint(uint64(len(f.name)))...)
		h = append(h, f.name...)
		out = append(out, rar5Block(h, f.data)...)
	}
	return append(out, rar5Block(append(append(vint(5), vint(0)...), vint(0)...), nil)...)
}

func szNum(v uint64) []byte {
	// simplest valid 7z number encoding: 0xFF then 8 bytes
	if v < 0x80 {
		return []byte{byte(v)}
	}
	b := make([]byte, 9)
	b[0] = 0xFF
	binary.LittleEndian.PutUint64(b[1:], v)
	return b
}

type szFile struct {
	name string
	data []byte
	dir  bool
}

// build7z: one solid LZMA2 folder holding every file, an uncompressed header
func build7z(t *testing.T, files []szFile) []byte {
	var raw bytes.Buffer
	for _, f := range files {
		raw.Write(f.data)
	}
	var packed bytes.Buffer
	w, err := lzma.Writer2Config{DictCap: 1 << 20}.NewWriter2(&packed)
	if err != nil {
		t.Fatal(err)
	}
	w.Write(raw.Bytes())
	w.Close()
	var nonEmpty []szFile
	for _, f := range files {
		if !f.dir {
			nonEmpty = append(nonEmpty, f)
		}
	}
	var h []byte
	h = append(h, 0x01, 0x04) // Header, MainStreamsInfo
	h = append(h, 0x06)       // PackInfo
	h = append(h, szNum(0)...)
	h = append(h, szNum(1)...)
	h = append(h, 0x09)
	h = append(h, szNum(uint64(packed.Len()))...)
	h = append(h, 0x00)
	h = append(h, 0x07, 0x0B) // UnpackInfo, Folder
	h = append(h, szNum(1)...)
	h = append(h, 0x00)             // not external
	h = append(h, szNum(1)...)      // one coder
	h = append(h, 0x21, 0x21, 0x01) // id size 1 + props, LZMA2, props size 1
	h = append(h, 16)               // dictionary props
	h = append(h, 0x0C)             // CodersUnpackSize
	h = append(h, szNum(uint64(raw.Len()))...)
	h = append(h, 0x00)       // end UnpackInfo
	h = append(h, 0x08, 0x0D) // SubStreamsInfo, NumUnpackStream
	h = append(h, szNum(uint64(len(nonEmpty)))...)
	h = append(h, 0x09)
	for i := 0; i < len(nonEmpty)-1; i++ {
		h = append(h, szNum(uint64(len(nonEmpty[i].data)))...)
	}
	h = append(h, 0x00) // end SubStreams
	h = append(h, 0x00) // end MainStreams
	h = append(h, 0x05) // FilesInfo
	h = append(h, szNum(uint64(len(files)))...)
	hasEmpty := len(nonEmpty) != len(files)
	if hasEmpty {
		bits := make([]byte, (len(files)+7)/8)
		for i, f := range files {
			if f.dir {
				bits[i/8] |= 0x80 >> (i % 8)
			}
		}
		h = append(h, 0x0E)
		h = append(h, szNum(uint64(len(bits)))...)
		h = append(h, bits...)
	}
	var names []byte
	names = append(names, 0)
	for _, f := range files {
		for _, r := range f.name {
			names = append(names, byte(r), byte(r>>8))
		}
		names = append(names, 0, 0)
	}
	h = append(h, 0x11)
	h = append(h, szNum(uint64(len(names)))...)
	h = append(h, names...)
	h = append(h, 0x00, 0x00) // end FilesInfo, end Header

	sig := make([]byte, 32)
	copy(sig, []byte{'7', 'z', 0xBC, 0xAF, 0x27, 0x1C, 0, 4})
	binary.LittleEndian.PutUint64(sig[12:], uint64(packed.Len()))
	binary.LittleEndian.PutUint64(sig[20:], uint64(len(h)))
	binary.LittleEndian.PutUint32(sig[28:], crc32.ChecksumIEEE(h))
	binary.LittleEndian.PutUint32(sig[8:], crc32.ChecksumIEEE(sig[12:32]))
	return append(append(sig, packed.Bytes()...), h...)
}

func zipNames(t *testing.T, z []byte) map[string]string {
	zr, err := zip.NewReader(bytes.NewReader(z), int64(len(z)))
	if err != nil {
		t.Fatal(err)
	}
	out := map[string]string{}
	for _, f := range zr.File {
		rc, _ := f.Open()
		b, _ := io.ReadAll(rc)
		rc.Close()
		out[f.Name] = string(b)
	}
	return out
}

// ---- tests

func TestModArchivesRARAnd7z(t *testing.T) {
	big := bytes.Repeat([]byte("Link's tunic is green. "), 2000)
	sz := build7z(t, []szFile{{name: "Female Link", dir: true}, {name: "Female Link/romfs/Actor/Link.bfres", data: big}, {name: "Female Link/romfs/readme.txt", data: []byte("hello")}})
	z, err := archiveToZip(sz)
	if err != nil {
		t.Fatalf("7z: %v", err)
	}
	got := zipNames(t, z)
	if got["Female Link/romfs/Actor/Link.bfres"] != string(big) || got["Female Link/romfs/readme.txt"] != "hello" {
		t.Fatalf("7z contents: %v", len(got))
	}
	rar := buildRAR5([]rarFile{{name: "Stamina Bar/romfs/UI/bar.bflyt", data: []byte("layout")}})
	z, err = archiveToZip(rar)
	if err != nil {
		t.Fatalf("rar: %v", err)
	}
	if zipNames(t, z)["Stamina Bar/romfs/UI/bar.bflyt"] != "layout" {
		t.Fatal("rar contents")
	}
	// links are refused, as in ZIP archives
	if _, err := archiveToZip(buildRAR5([]rarFile{{name: "m/romfs/x", data: []byte("/etc/passwd"), link: true}})); err == nil || !strings.Contains(err.Error(), "link") {
		t.Fatalf("rar link: %v", err)
	}
	if _, err := archiveToZip([]byte("not an archive at all")); err == nil {
		t.Fatal("junk accepted")
	}
	// a damaged 7z is refused, not half-read
	bad := append([]byte(nil), sz...)
	bad = bad[:len(bad)-10]
	if _, err := archiveToZip(bad); err == nil {
		t.Fatal("damaged 7z accepted")
	}
}

// through the mod installer: a RAR whose path leaves the mod folder is refused whole
func TestModArchivePathEscapeRefused(t *testing.T) {
	app, _ := newTestApp(t, "")
	app.Library.Scan()
	key := "t-0100aaaa00010000"
	z, err := archiveToZip(buildRAR5([]rarFile{{name: "../../escape/romfs/x.bin", data: []byte("x")}}))
	if err == nil {
		if _, err = app.Content.AddMod(key, "", z, "evil.zip"); err == nil {
			t.Fatal("path escape installed")
		}
	}
	if _, err := os.Stat(filepath.Join(app.Paths.Data, "escape")); err == nil {
		t.Fatal("written outside")
	}
	z, _ = archiveToZip(build7z(t, []szFile{{name: "Good Mod/romfs/a.bin", data: []byte("abc")}}))
	added, err := app.Content.AddMod(key, "", z, "Good Mod.zip")
	if err != nil || len(added) != 1 {
		t.Fatalf("7z mod: %v %v", added, err)
	}
}
