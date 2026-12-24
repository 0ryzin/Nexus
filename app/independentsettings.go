package main

// What the independent NEXUS engine (engine/nexus, a testing option) does with NEXUS's settings. The settings
// pages say so while that engine is chosen, so that nobody looks for the effect of a setting that has none there.
// The settings themselves stay: the NEXUS Engine uses them.

// independentUses: the settings it carries out; "" in full, otherwise what differs.
var independentUses = map[string]string{
	"graphics.backend":         "always uses Vulkan.",
	"graphics.resolution":      "renders at the console mode's own resolution, without scaling.",
	"graphics.aspect":          "",
	"graphics.vsync":           "",
	"graphics.gpu":             "",
	"graphics.aa":              "uses the same edge smoothing for FXAA and SMAA.",
	"graphics.anisotropy":      "",
	"adv.filter":               "shows Lanczos for FSR and ScaleForce.",
	"adv.speed_limit_on":       "",
	"adv.speed_limit":          "",
	"adv.shader_cache":         "always keeps compiled shaders.",
	"adv.async_shaders":        "",
	"audio.backend":            "chooses the sound output itself; only \"No audio\" has an effect.",
	"audio.channels":           "plays surround sound as stereo.",
	"audio.quality":            "",
	"audio.volume":             "",
	"audio.mute":               "",
	"controls.profile":         "",
	"controls.mapping":         "",
	"controls.sensitivity":     "",
	"controls.joycon_compat":   "",
	"system.firmware":          "",
	"system.docked":            "",
	"system.language":          "",
	"system.region":            "",
	"graphics.texture_quality": "always uses the best quality.",
}

// settingsForView is NexusSettings, with a word on each setting that the engine in use treats differently.
func (e *Emulator) settingsForView() []NSetting {
	if !e.Builds.independentSelected() {
		return NexusSettings
	}
	out := make([]NSetting, len(NexusSettings))
	copy(out, NexusSettings)
	for i := range out {
		s := &out[i]
		note, used := independentUses[s.ID]
		switch {
		case !used:
			note = "does not use this setting yet."
		case note == "":
			continue
		}
		if s.Help != "" {
			s.Help += " "
		}
		s.Help += "NEXUS’s own engine, which you have chosen for testing, " + note
	}
	return out
}
