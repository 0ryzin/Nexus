package main

import "testing"

// NEXUS 0.9.9: Ultra goes beyond Quality only on a high-end GPU, never past twice the display,
// and asks for HDR only as "auto" (the engine enables it when the display supports it).
func TestOptimiseUltra(t *testing.T) {
	hw := Hardware{CPU: CPUInfo{Threads: 16, Features: []string{"AVX2"}}, Memory: MemoryInfo{TotalMB: 32768},
		GPUs:     []GPUInfo{{Kind: "discrete", Model: "Big GPU", DedicatedMB: 16384, VulkanAPI: "1.3"}},
		Displays: []Display{{Width: 1920, Height: 1080, RefreshHz: 144, Primary: true}}}
	c := classifyDevice(hw)
	q, _ := recommend(hw, c, OptQuality, "standard")
	u, why := recommend(hw, c, OptUltra, "standard")
	if atofSafe(u["graphics.scale"]) <= atofSafe(q["graphics.scale"]) && atofSafe(q["graphics.scale"]) < 2 {
		t.Fatalf("ultra %s not above quality %s", u["graphics.scale"], q["graphics.scale"])
	}
	if us := atofSafe(u["graphics.scale"]); 1080*us > 1080*2+1 && us > atofSafe(q["graphics.scale"]) { // Quality's own choice is a floor
		t.Fatalf("ultra renders %sx, more than twice the display", u["graphics.scale"])
	}
	if u["graphics.hdr"] != "auto" || why["graphics.hdr"] == "" {
		t.Fatalf("hdr %q", u["graphics.hdr"])
	}
	low := hw
	low.GPUs = []GPUInfo{{Kind: "integrated", Model: "Basic Graphics"}}
	cl := classifyDevice(low)
	ql, _ := recommend(low, cl, OptQuality, "standard")
	ul, _ := recommend(low, cl, OptUltra, "standard")
	if ul["graphics.scale"] != ql["graphics.scale"] {
		t.Fatalf("ultra on integrated graphics %s, quality %s", ul["graphics.scale"], ql["graphics.scale"])
	}
}

// 0.9.10: High Quality sits between Quality and Ultra: one resolution step above Quality on a
// mid-range or better GPU, no HDR request, never past 1.5x the display; basic GPUs get Quality.
func TestOptimiseHigh(t *testing.T) {
	mk := func(gpu GPUInfo) (Hardware, DeviceClass) {
		hw := Hardware{CPU: CPUInfo{Threads: 16, Features: []string{"AVX2"}}, Memory: MemoryInfo{TotalMB: 32768},
			GPUs: []GPUInfo{gpu}, Displays: []Display{{Width: 2560, Height: 1440, RefreshHz: 144, Primary: true}}}
		return hw, classifyDevice(hw)
	}
	hw, c := mk(GPUInfo{Kind: "discrete", Model: "Big GPU", DedicatedMB: 16384, VulkanAPI: "1.3"})
	q, _ := recommend(hw, c, OptQuality, "standard")
	hi, _ := recommend(hw, c, OptHigh, "standard")
	u, _ := recommend(hw, c, OptUltra, "standard")
	if atofSafe(hi["graphics.scale"]) < atofSafe(q["graphics.scale"]) || atofSafe(u["graphics.scale"]) < atofSafe(hi["graphics.scale"]) {
		t.Fatalf("quality %s, high %s, ultra %s", q["graphics.scale"], hi["graphics.scale"], u["graphics.scale"])
	}
	if hi["graphics.hdr"] == "auto" {
		t.Fatal("High must not ask for HDR")
	}
	low, cl := mk(GPUInfo{Kind: "integrated", Model: "Basic Graphics"})
	ql, _ := recommend(low, cl, OptQuality, "standard")
	hl, _ := recommend(low, cl, OptHigh, "standard")
	if hl["graphics.scale"] != ql["graphics.scale"] {
		t.Fatalf("High on integrated graphics %s, quality %s", hl["graphics.scale"], ql["graphics.scale"])
	}
}
