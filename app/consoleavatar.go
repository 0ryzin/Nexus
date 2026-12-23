package main

// The user's picture as games get it from the console (acc IProfile LoadImage): a baseline JPEG of 256x256 pixels.

import (
	"bytes"
	"image"
	"image/color"
	_ "image/gif"
	"image/jpeg"
	_ "image/png"
	"os"
	"path/filepath"
)

const consoleAvatarSize = 256

// consoleAvatarJPEG crops a picture to its middle square, scales it (each pixel the mean of what it covers) and puts it on
// white where it is transparent.
func consoleAvatarJPEG(data []byte) ([]byte, error) {
	cfg, _, err := image.DecodeConfig(bytes.NewReader(data))
	if err != nil {
		return nil, err
	}
	if cfg.Width < 1 || cfg.Height < 1 || cfg.Width > 8192 || cfg.Height > 8192 {
		return nil, image.ErrFormat
	}
	src, _, err := image.Decode(bytes.NewReader(data))
	if err != nil {
		return nil, err
	}
	b := src.Bounds()
	side := min(b.Dx(), b.Dy())
	x0, y0 := b.Min.X+(b.Dx()-side)/2, b.Min.Y+(b.Dy()-side)/2
	out := image.NewRGBA(image.Rect(0, 0, consoleAvatarSize, consoleAvatarSize))
	for y := 0; y < consoleAvatarSize; y++ {
		for x := 0; x < consoleAvatarSize; x++ {
			sx, ex := x*side/consoleAvatarSize, max((x+1)*side/consoleAvatarSize, x*side/consoleAvatarSize+1)
			sy, ey := y*side/consoleAvatarSize, max((y+1)*side/consoleAvatarSize, y*side/consoleAvatarSize+1)
			var sum [4]uint64
			n := uint64((ex - sx) * (ey - sy))
			for v := sy; v < ey; v++ {
				for u := sx; u < ex; u++ {
					r, g, bl, a := src.At(x0+u, y0+v).RGBA() // multiplied by the opacity
					sum[0], sum[1], sum[2], sum[3] = sum[0]+uint64(r), sum[1]+uint64(g), sum[2]+uint64(bl), sum[3]+uint64(a)
				}
			}
			white := 0xffff - sum[3]/n
			out.SetRGBA(x, y, color.RGBA{uint8((sum[0]/n + white) >> 8), uint8((sum[1]/n + white) >> 8), uint8((sum[2]/n + white) >> 8), 255})
		}
	}
	var buf bytes.Buffer
	err = jpeg.Encode(&buf, out, &jpeg.Options{Quality: 90})
	return buf.Bytes(), err
}

// consoleAvatar writes the picture for the independent engine; "" when the user has none of their own.
func (e *Emulator) consoleAvatar(pr *Profile) string {
	from := e.app.Profiles.AvatarPath(pr.ID)
	if from == "" {
		return ""
	}
	data, err := os.ReadFile(from)
	if err == nil {
		data, err = consoleAvatarJPEG(data)
	}
	if err != nil { // (a format that Go cannot read: the engine's own picture)
		e.app.Log.Printf("engine: the user's picture is not given to the game: %v", err)
		return ""
	}
	to := filepath.Join(e.DataDir(), "independent", "user.jpg")
	if os.MkdirAll(filepath.Dir(to), 0o755) != nil || os.WriteFile(to, data, 0o644) != nil {
		return ""
	}
	return to
}
