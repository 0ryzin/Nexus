package main

// Mod archives other than ZIP (0.9.8): many GameBanana mods are RAR or 7z files. They are
// unpacked in memory into a ZIP (stored, not compressed) and installed through AddMod, so every
// check a ZIP gets applies unchanged: the whole archive is checked before anything is written,
// no path may leave the mod, links and special files are refused, nothing for another game,
// nothing overwritten, nothing run. Encrypted archives and compression methods not supported
// here are refused with a message; nothing is half-installed.
//
// RAR: github.com/nwaples/rardecode/v2 (BSD-2-Clause, third_party/rardecode).
// 7z: NEXUS's own reader below for the usual methods (stored, LZMA, LZMA2, Deflate), with the
// LZMA decoders of github.com/ulikunitz/xz (BSD-3-Clause, third_party/xz).

import (
	"archive/zip"
	"bytes"
	"compress/flate"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"strings"
	"unicode/utf16"

	"github.com/nwaples/rardecode/v2"
	"github.com/ulikunitz/xz/lzma"
)

const maxArchiveUnpacked = 4 << 30 // mods unpacked in memory: 4 GB at most
const maxArchiveEntries = 100000

func archiveKind(data []byte) string {
	switch {
	case bytes.HasPrefix(data, []byte("PK\x03\x04")) || bytes.HasPrefix(data, []byte("PK\x05\x06")):
		return "zip"
	case bytes.HasPrefix(data, []byte("Rar!\x1a\x07")):
		return "rar"
	case bytes.HasPrefix(data, []byte{'7', 'z', 0xBC, 0xAF, 0x27, 0x1C}):
		return "7z"
	}
	return ""
}

type archiveEntry struct {
	name string
	dir  bool
	data []byte
}

// archiveToZip: a RAR or 7z archive as a stored ZIP (ZIP data is returned as it is).
func archiveToZip(data []byte) ([]byte, error) {
	var entries []archiveEntry
	var err error
	switch archiveKind(data) {
	case "zip":
		return data, nil
	case "rar":
		entries, err = readRAR(data)
	case "7z":
		entries, err = read7z(data)
	default:
		return nil, errors.New("That file is not a ZIP, RAR or 7z archive.")
	}
	if err != nil {
		return nil, err
	}
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)
	for _, e := range entries {
		name := strings.ReplaceAll(e.name, "\\", "/")
		if e.dir {
			if !strings.HasSuffix(name, "/") {
				name += "/"
			}
			if _, err := zw.CreateHeader(&zip.FileHeader{Name: name, Method: zip.Store}); err != nil {
				return nil, err
			}
			continue
		}
		w, err := zw.CreateHeader(&zip.FileHeader{Name: name, Method: zip.Store})
		if err != nil {
			return nil, err
		}
		if _, err := w.Write(e.data); err != nil {
			return nil, err
		}
	}
	if err := zw.Close(); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

func readRAR(data []byte) ([]archiveEntry, error) {
	r, err := rardecode.NewReader(bytes.NewReader(data))
	if err != nil {
		return nil, fmt.Errorf("That RAR archive cannot be read (%v).", err)
	}
	var out []archiveEntry
	var total int64
	for {
		h, err := r.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			if strings.Contains(strings.ToLower(err.Error()), "password") || strings.Contains(strings.ToLower(err.Error()), "encrypt") {
				return nil, errors.New("That RAR archive is password-protected; NEXUS does not install encrypted archives.")
			}
			if strings.Contains(strings.ToLower(err.Error()), "volume") {
				return nil, errors.New("That RAR archive is split into parts; NEXUS installs single-file archives only.")
			}
			return nil, fmt.Errorf("That RAR archive cannot be read (%v).", err)
		}
		if h.Encrypted {
			return nil, errors.New("That RAR archive is password-protected; NEXUS does not install encrypted archives.")
		}
		if len(out) >= maxArchiveEntries {
			return nil, errors.New("That archive has too many files.")
		}
		m := h.Mode()
		if m&os.ModeType&^os.ModeDir != 0 {
			return nil, fmt.Errorf("This archive contains a link or special file (%s) and is not installed.", h.Name)
		}
		if h.IsDir {
			out = append(out, archiveEntry{name: h.Name, dir: true})
			continue
		}
		b, err := io.ReadAll(io.LimitReader(r, maxArchiveUnpacked-total+1))
		if err != nil {
			return nil, fmt.Errorf("That RAR archive cannot be read (%v).", err)
		}
		total += int64(len(b))
		if total > maxArchiveUnpacked {
			return nil, errors.New("This archive would unpack to more than 4 GB and is not installed.")
		}
		out = append(out, archiveEntry{name: h.Name, data: b})
	}
	return out, nil
}

// ---------- 7z

var err7zUnsupported = errors.New("That 7z archive uses a compression method NEXUS cannot unpack. Extract it with 7-Zip and use Import a mod folder.")

type szReader struct {
	b   []byte
	pos int
	err error
}

func (r *szReader) byte() byte {
	if r.pos >= len(r.b) {
		r.err = errors.New("7z header ends early")
		return 0
	}
	c := r.b[r.pos]
	r.pos++
	return c
}

func (r *szReader) bytes(n int) []byte {
	if n < 0 || r.pos+n > len(r.b) {
		r.err = errors.New("7z header ends early")
		return nil
	}
	s := r.b[r.pos : r.pos+n]
	r.pos += n
	return s
}

// number: 7z's variable-length integer
func (r *szReader) number() uint64 {
	first := r.byte()
	mask := byte(0x80)
	var v uint64
	for i := 0; i < 8; i++ {
		if first&mask == 0 {
			hi := uint64(first) & (uint64(mask) - 1)
			return v | hi<<(8*uint(i))
		}
		v |= uint64(r.byte()) << (8 * uint(i))
		mask >>= 1
	}
	return v
}

func (r *szReader) num(limit uint64) int {
	n := r.number()
	if n > limit {
		r.err = errors.New("implausible 7z header")
		return 0
	}
	return int(n)
}

func (r *szReader) bits(n int) []bool {
	out := make([]bool, n)
	var b byte
	var mask byte
	for i := 0; i < n; i++ {
		if mask == 0 {
			b, mask = r.byte(), 0x80
		}
		out[i] = b&mask != 0
		mask >>= 1
	}
	return out
}

func (r *szReader) allOrBits(n int) []bool {
	if r.byte() != 0 {
		out := make([]bool, n)
		for i := range out {
			out[i] = true
		}
		return out
	}
	return r.bits(n)
}

type szCoder struct {
	id    []byte
	nIn   int
	nOut  int
	props []byte
}

type szFolder struct {
	coders   []szCoder
	bindIn   []int // bind pairs: in index -> out index
	bindOut  []int
	packed   []int // in indices fed by pack streams
	unpacked []uint64
	nSub     int
	subSizes []uint64
}

type szStreams struct {
	packPos   uint64
	packSizes []uint64
	folders   []szFolder
}

const (
	k7zEnd             = 0x00
	k7zHeader          = 0x01
	k7zArchiveProps    = 0x02
	k7zAddStreams      = 0x03
	k7zMainStreams     = 0x04
	k7zFilesInfo       = 0x05
	k7zPackInfo        = 0x06
	k7zUnpackInfo      = 0x07
	k7zSubStreams      = 0x08
	k7zSize            = 0x09
	k7zCRC             = 0x0A
	k7zFolder          = 0x0B
	k7zCodersUnpack    = 0x0C
	k7zNumUnpackStream = 0x0D
	k7zEmptyStream     = 0x0E
	k7zEmptyFile       = 0x0F
	k7zName            = 0x11
	k7zEncodedHeader   = 0x17
	k7zDummy           = 0x19
)

func (r *szReader) skipCRCs(n int) {
	defined := r.allOrBits(n)
	for _, d := range defined {
		if d {
			r.bytes(4)
		}
	}
}

func (r *szReader) streamsInfo() szStreams {
	var s szStreams
	for r.err == nil {
		switch id := r.byte(); id {
		case k7zEnd:
			return s
		case k7zPackInfo:
			s.packPos = r.number()
			n := r.num(1 << 20)
			for r.err == nil {
				t := r.byte()
				if t == k7zEnd {
					break
				}
				switch t {
				case k7zSize:
					s.packSizes = make([]uint64, n)
					for i := range s.packSizes {
						s.packSizes[i] = r.number()
					}
				case k7zCRC:
					r.skipCRCs(n)
				default:
					r.err = errors.New("unexpected 7z pack info")
				}
			}
		case k7zUnpackInfo:
			if r.byte() != k7zFolder {
				r.err = errors.New("unexpected 7z unpack info")
				return s
			}
			n := r.num(1 << 20)
			if r.byte() != 0 {
				r.err = err7zUnsupported // folders stored elsewhere
				return s
			}
			s.folders = make([]szFolder, n)
			for i := range s.folders {
				s.folders[i] = r.folder()
			}
			if r.byte() != k7zCodersUnpack {
				r.err = errors.New("unexpected 7z unpack info")
				return s
			}
			for i := range s.folders {
				f := &s.folders[i]
				outs := 0
				for _, c := range f.coders {
					outs += c.nOut
				}
				f.unpacked = make([]uint64, outs)
				for j := range f.unpacked {
					f.unpacked[j] = r.number()
				}
				f.nSub = 1
			}
			for r.err == nil {
				t := r.byte()
				if t == k7zEnd {
					break
				}
				if t == k7zCRC {
					r.skipCRCs(n)
				} else {
					r.err = errors.New("unexpected 7z unpack info")
				}
			}
		case k7zSubStreams:
			for i := range s.folders {
				s.folders[i].nSub = 1
			}
			t := r.byte()
			if t == k7zNumUnpackStream {
				for i := range s.folders {
					s.folders[i].nSub = r.num(1 << 20)
				}
				t = r.byte()
			}
			for i := range s.folders {
				f := &s.folders[i]
				if f.nSub == 0 {
					continue
				}
				total := f.size()
				var sum uint64
				f.subSizes = nil
				for j := 0; j < f.nSub-1 && t == k7zSize; j++ {
					v := r.number()
					f.subSizes = append(f.subSizes, v)
					sum += v
				}
				if sum > total {
					r.err = errors.New("implausible 7z sizes")
				}
				f.subSizes = append(f.subSizes, total-sum)
			}
			if t == k7zSize {
				t = r.byte()
			}
			for r.err == nil && t != k7zEnd {
				if t == k7zCRC {
					digests := 0
					for _, f := range s.folders {
						digests += f.nSub
					}
					r.skipCRCs(digests)
				} else {
					r.err = errors.New("unexpected 7z substreams")
				}
				t = r.byte()
			}
		default:
			r.err = fmt.Errorf("unexpected 7z property %d", id)
		}
	}
	return s
}

func (r *szReader) folder() szFolder {
	var f szFolder
	n := r.num(32)
	totalIn, totalOut := 0, 0
	for i := 0; i < n && r.err == nil; i++ {
		flags := r.byte()
		c := szCoder{id: append([]byte(nil), r.bytes(int(flags&0x0F))...), nIn: 1, nOut: 1}
		if flags&0x10 != 0 {
			c.nIn, c.nOut = r.num(32), r.num(32)
		}
		if flags&0x20 != 0 {
			c.props = append([]byte(nil), r.bytes(r.num(1<<16))...)
		}
		if flags&0x80 != 0 {
			r.err = err7zUnsupported
		}
		totalIn += c.nIn
		totalOut += c.nOut
		f.coders = append(f.coders, c)
	}
	for i := 0; i < totalOut-1 && r.err == nil; i++ {
		f.bindIn = append(f.bindIn, r.num(64))
		f.bindOut = append(f.bindOut, r.num(64))
	}
	nPacked := totalIn - (totalOut - 1)
	if nPacked == 1 {
		for i := 0; i < totalIn; i++ {
			bound := false
			for _, b := range f.bindIn {
				if b == i {
					bound = true
				}
			}
			if !bound {
				f.packed = []int{i}
				break
			}
		}
	} else {
		for i := 0; i < nPacked && r.err == nil; i++ {
			f.packed = append(f.packed, r.num(64))
		}
	}
	return f
}

// size: the folder's final output (the output not bound to another coder's input)
func (f *szFolder) size() uint64 {
	for i := len(f.unpacked) - 1; i >= 0; i-- {
		bound := false
		for _, b := range f.bindOut {
			if b == i {
				bound = true
			}
		}
		if !bound {
			return f.unpacked[i]
		}
	}
	return 0
}

// decode: a folder of one coder (stored, LZMA, LZMA2, Deflate); chains (BCJ filters, BCJ2) and
// encryption are not supported.
func (f *szFolder) decode(packed []byte) ([]byte, error) {
	if len(f.coders) != 1 || f.coders[0].nIn != 1 || f.coders[0].nOut != 1 {
		return nil, err7zUnsupported
	}
	c := f.coders[0]
	size := f.size()
	if size > maxArchiveUnpacked {
		return nil, errors.New("This archive would unpack to more than 4 GB and is not installed.")
	}
	var rd io.Reader
	switch {
	case bytes.Equal(c.id, []byte{0x00}):
		rd = bytes.NewReader(packed)
	case bytes.Equal(c.id, []byte{0x03, 0x01, 0x01}): // LZMA
		if len(c.props) < 5 {
			return nil, errors.New("bad 7z LZMA properties")
		}
		hdr := make([]byte, 13)
		copy(hdr, c.props[:5])
		binary.LittleEndian.PutUint64(hdr[5:], size)
		lr, err := lzma.NewReader(io.MultiReader(bytes.NewReader(hdr), bytes.NewReader(packed)))
		if err != nil {
			return nil, err
		}
		rd = lr
	case bytes.Equal(c.id, []byte{0x21}): // LZMA2
		if len(c.props) < 1 || c.props[0] > 40 {
			return nil, errors.New("bad 7z LZMA2 properties")
		}
		p := uint32(c.props[0])
		dict := uint32(0xFFFFFFFF)
		if p < 40 {
			dict = (2 | (p & 1)) << (p/2 + 11)
		}
		cfg := lzma.Reader2Config{DictCap: int(dict)}
		if cfg.DictCap < lzma.MinDictCap {
			cfg.DictCap = lzma.MinDictCap
		}
		lr, err := cfg.NewReader2(bytes.NewReader(packed))
		if err != nil {
			return nil, err
		}
		rd = lr
	case bytes.Equal(c.id, []byte{0x04, 0x01, 0x08}): // Deflate
		rd = flate.NewReader(bytes.NewReader(packed))
	case bytes.Equal(c.id, []byte{0x06, 0xF1, 0x07, 0x01}):
		return nil, errors.New("That 7z archive is password-protected; NEXUS does not install encrypted archives.")
	default:
		return nil, err7zUnsupported
	}
	out := make([]byte, 0, size)
	buf := bytes.NewBuffer(out)
	if _, err := io.CopyN(buf, rd, int64(size)); err != nil {
		return nil, fmt.Errorf("That 7z archive cannot be unpacked (%v).", err)
	}
	return buf.Bytes(), nil
}

func read7z(data []byte) ([]archiveEntry, error) {
	if len(data) < 32 {
		return nil, errors.New("That 7z archive is too short.")
	}
	next := binary.LittleEndian.Uint64(data[12:])
	nextSize := binary.LittleEndian.Uint64(data[20:])
	if next > uint64(len(data)) || nextSize > uint64(len(data)) || 32+next+nextSize > uint64(len(data)) {
		return nil, errors.New("That 7z archive is incomplete.")
	}
	hdr := data[32+next : 32+next+nextSize]
	for round := 0; round < 4; round++ {
		r := &szReader{b: hdr}
		switch r.byte() {
		case k7zHeader:
			return read7zHeader(data, r)
		case k7zEncodedHeader:
			s := r.streamsInfo()
			if r.err != nil {
				return nil, fmt.Errorf("That 7z archive cannot be read (%v).", r.err)
			}
			unpacked, err := unpackStreams(data, s)
			if err != nil {
				return nil, err
			}
			if len(unpacked) != 1 {
				return nil, errors.New("That 7z archive cannot be read.")
			}
			hdr = unpacked[0]
		default:
			return nil, errors.New("That 7z archive cannot be read.")
		}
	}
	return nil, errors.New("That 7z archive cannot be read.")
}

// unpackStreams: every folder's output (pack streams follow each other from packPos)
func unpackStreams(data []byte, s szStreams) ([][]byte, error) {
	pos := 32 + s.packPos
	pi := 0
	var out [][]byte
	var total uint64
	for i := range s.folders {
		f := &s.folders[i]
		if len(f.packed) != 1 || pi >= len(s.packSizes) {
			return nil, err7zUnsupported
		}
		sz := s.packSizes[pi]
		pi++
		if pos+sz > uint64(len(data)) {
			return nil, errors.New("That 7z archive is incomplete.")
		}
		total += f.size()
		if total > maxArchiveUnpacked {
			return nil, errors.New("This archive would unpack to more than 4 GB and is not installed.")
		}
		b, err := f.decode(data[pos : pos+sz])
		if err != nil {
			return nil, err
		}
		pos += sz
		out = append(out, b)
	}
	return out, nil
}

func read7zHeader(data []byte, r *szReader) ([]archiveEntry, error) {
	var s szStreams
	var names []string
	var emptyStream, emptyFile []bool
	nFiles := 0
	for r.err == nil {
		t := r.byte()
		if t == k7zEnd {
			break
		}
		switch t {
		case k7zArchiveProps:
			for r.err == nil {
				if r.byte() == 0 {
					break
				}
				r.bytes(r.num(1 << 20))
			}
		case k7zAddStreams:
			r.streamsInfo()
		case k7zMainStreams:
			s = r.streamsInfo()
		case k7zFilesInfo:
			nFiles = r.num(maxArchiveEntries)
			for r.err == nil {
				p := r.byte()
				if p == k7zEnd {
					break
				}
				size := r.num(1 << 26)
				body := &szReader{b: r.bytes(size)}
				switch p {
				case k7zEmptyStream:
					emptyStream = body.bits(nFiles)
				case k7zEmptyFile:
					n := 0
					for _, e := range emptyStream {
						if e {
							n++
						}
					}
					emptyFile = body.bits(n)
				case k7zName:
					if body.byte() != 0 {
						return nil, err7zUnsupported
					}
					raw := body.b[body.pos:]
					var u []uint16
					for i := 0; i+1 < len(raw); i += 2 {
						c := binary.LittleEndian.Uint16(raw[i:])
						if c == 0 {
							names = append(names, string(utf16.Decode(u)))
							u = u[:0]
							continue
						}
						u = append(u, c)
					}
				}
			}
		default:
			r.err = fmt.Errorf("unexpected 7z header property %d", t)
		}
	}
	if r.err != nil {
		if r.err == err7zUnsupported {
			return nil, r.err
		}
		return nil, fmt.Errorf("That 7z archive cannot be read (%v).", r.err)
	}
	if len(names) != nFiles {
		return nil, errors.New("That 7z archive cannot be read (file names).")
	}
	folders, err := unpackStreams(data, s)
	if err != nil {
		return nil, err
	}
	var out []archiveEntry
	fi, sub := 0, 0
	var off uint64
	ei := 0
	for i := 0; i < nFiles; i++ {
		if emptyStream != nil && emptyStream[i] {
			dir := emptyFile == nil || ei >= len(emptyFile) || !emptyFile[ei]
			ei++
			out = append(out, archiveEntry{name: names[i], dir: dir})
			continue
		}
		for fi < len(s.folders) && sub >= s.folders[fi].nSub {
			fi, sub, off = fi+1, 0, 0
		}
		if fi >= len(s.folders) {
			return nil, errors.New("That 7z archive cannot be read (streams).")
		}
		f := s.folders[fi]
		if len(f.subSizes) == 0 && f.nSub == 1 {
			f.subSizes = []uint64{f.size()}
		}
		if sub >= len(f.subSizes) {
			return nil, errors.New("That 7z archive cannot be read (sizes).")
		}
		size := f.subSizes[sub]
		if off+size > uint64(len(folders[fi])) {
			return nil, errors.New("That 7z archive cannot be read (sizes).")
		}
		out = append(out, archiveEntry{name: names[i], data: folders[fi][off : off+size]})
		off += size
		sub++
	}
	return out, nil
}
