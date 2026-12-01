package main

import (
	"bytes"
	"crypto/aes"
	"crypto/cipher"
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"
)

// buildPFSNCA: an NCA whose section 0 is a PFS0 (Meta and Program NCAs), AES-CTR encrypted.
func buildPFSNCA(t *testing.T, k testKeys, contentType byte, programID uint64, pfs []byte) []byte {
	const sectionStart = 0xC00
	const pfsOff = 0x200 // after the (fake) hash table
	secKey := bytes.Repeat([]byte{0x6B}, 16)
	section := make([]byte, pfsOff)
	section = append(section, pfs...)
	for len(section)%0x200 != 0 {
		section = append(section, 0)
	}
	ctrHi := []byte{9, 8, 7, 6, 5, 4, 3, 2}
	block, _ := aes.NewCipher(secKey)
	iv := make([]byte, 16)
	copy(iv, ctrHi)
	binary.BigEndian.PutUint64(iv[8:], uint64(sectionStart>>4))
	cipher.NewCTR(block, iv).XORKeyStream(section, section)
	h := make([]byte, 0xC00)
	copy(h[0x200:], "NCA3")
	h[0x205] = contentType
	binary.LittleEndian.PutUint64(h[0x210:], programID)
	binary.LittleEndian.PutUint32(h[0x240:], sectionStart/0x200)
	binary.LittleEndian.PutUint32(h[0x244:], uint32((sectionStart+len(section))/0x200))
	keyArea := make([]byte, 0x40)
	copy(keyArea[0x20:], secKey)
	copy(h[0x300:], aesECBEncrypt(k.kak, keyArea))
	fs := h[0x400:0x600]
	fs[0x2], fs[0x3], fs[0x4] = 1, 2, 3 // PFS0, hierarchical SHA-256, AES-CTR
	binary.LittleEndian.PutUint64(fs[0x40:], pfsOff)
	for j := 0; j < 8; j++ {
		fs[0x140+7-j] = ctrHi[j]
	}
	if err := nintendoXTS(k.header, h, 0, false); err != nil {
		t.Fatal(err)
	}
	return append(h, section...)
}

func cnmtFile(titleID uint64, version uint32, typ byte) []byte {
	b := make([]byte, 0x40)
	binary.LittleEndian.PutUint64(b[0:], titleID)
	binary.LittleEndian.PutUint32(b[8:], version)
	b[0xC] = typ
	return b
}

type nspFile = struct {
	name string
	data []byte
}

// 0.9.8: an update NSP was identified as a base game: an update's Program NCA carries the base
// game's program ID. The package's content record (cnmt) decides.
func TestIdentifyPackageKindFromContentMeta(t *testing.T) {
	dir := t.TempDir()
	k := testKeys{header: bytes.Repeat([]byte{0x11, 0x22}, 16), kak: bytes.Repeat([]byte{0x33}, 16), kek: bytes.Repeat([]byte{0x44}, 16)}
	ks := LoadKeys(writeKeys(t, dir, k))
	const base = 0x0100ABCD12340000
	nacp := buildRomFS(map[string][]byte{"control.nacp": makeNACP("Super Test Adventure", "1.0.2")})
	mk := func(name string, files []nspFile) string {
		p := filepath.Join(dir, name)
		os.WriteFile(p, buildPFS0(files), 0o644)
		return p
	}
	meta := func(id uint64, v uint32, typ byte) []byte {
		return buildPFSNCA(t, k, 1, id, buildPFS0([]nspFile{{"Patch_0100abcd12340800.cnmt", cnmtFile(id, v, typ)}}))
	}
	cases := []struct {
		file            string
		files           []nspFile
		kind, tid, full string
		version         uint32
	}{
		// update: its Program NCA says the base ID; the cnmt says patch 0x...800 v131072
		{"Update.nsp", []nspFile{{"p.nca", buildNCA(t, k, 0, base, nil, nil, nil)}, {"c.nca", buildNCA(t, k, 2, base, nacp, nil, nil)}, {"m.cnmt.nca", meta(base|0x800, 131072, 0x81)}},
			"update", "0100ABCD12340000", "0100ABCD12340800", 131072},
		{"Base.nsp", []nspFile{{"p.nca", buildNCA(t, k, 0, base, nil, nil, nil)}, {"m.cnmt.nca", meta(base, 0, 0x80)}},
			"base", "0100ABCD12340000", "0100ABCD12340000", 0},
		{"DLC.nsp", []nspFile{{"d.nca", buildNCA(t, k, 5, base|0x1001, nil, nil, nil)}, {"m.cnmt.nca", meta(base|0x1001, 65536, 0x82)}},
			"dlc", "0100ABCD12340000", "0100ABCD12341001", 65536},
	}
	for _, c := range cases {
		info, err := IdentifyFile(mk(c.file, c.files), ks)
		if err != nil {
			t.Fatalf("%s: %v", c.file, err)
		}
		if info.Kind != c.kind || info.TitleID != c.tid || info.FullID != c.full || info.Source != "cnmt" || info.MetaVersion != c.version {
			t.Fatalf("%s: %+v", c.file, info)
		}
	}
	// no Meta NCA (an older dump): falls back to the NCAs as before
	info, _ := IdentifyFile(mk("NoMeta.nsp", []nspFile{{"p.nca", buildNCA(t, k, 0, base, nil, nil, nil)}}), ks)
	if info.Kind != "base" || info.Source != "nca" {
		t.Fatalf("no meta: %+v", info)
	}
	// Switch 2 title IDs in file names (04...)
	info, _ = IdentifyFile(mk("Zelda [0400486024DEC800][v131072].nsp", []nspFile{{"x.bin", []byte("x")}}), KeySet{})
	if info.Kind != "update" || info.TitleID != "0400486024DEC000" {
		t.Fatalf("Switch 2 file name: %+v", info)
	}
}
