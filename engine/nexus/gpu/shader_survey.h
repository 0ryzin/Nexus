// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: a look through the shaders the user's NEXUS Engine has collected of a game, on the user's own computer: which of them
// this engine can translate and what the others need. So a gap is known before the scene that has it is reached.
#pragma once

#include <atomic>
#include <map>
#include <string>

#include "common/types.h"
#include "gpu/shader/cache.h"

namespace nexus::gpu {

struct ShaderSurvey {
    u32 programs = 0, translated = 0, of_draw = 0; // of_draw: they need values of the draw (jump tables), so nothing is known
    u32 damaged = 0;
    bool finished = false;
    std::string error;                 // the file cannot be used
    std::map<std::string, u32> reasons; // why the others are refused, places left out
    std::string Text() const;
};

// Reads the log at `path` (lichii-cache.v2.bin; only read) piece by piece and translates each program of the Switch 2's GPU once.
// Ends early when `stop`.
ShaderSurvey SurveyShaders(const std::string& path, const shader::CacheConfig& config, const std::atomic<bool>& stop);

// The calling thread from now on only runs when nothing else wants the processor.
void OnlyWhenIdle();

} // namespace nexus::gpu
