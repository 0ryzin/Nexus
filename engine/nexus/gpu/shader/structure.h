// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: control flow of a shader program as loops, selections and breaks. Original NEXUS code.
//
// The translator leaves a graph of blocks. A graphics card's compiler works best with the shapes a
// person would write, and those are what SPIR-V has words for. Structure() turns the graph into a
// list of events in the order they are written down. Selections meet again at the nearest block that
// every way goes through; loops are natural loops, with one place after them. What does not meet is
// written twice, within a limit. A graph that has no such shape (two entries into a loop, a jump out
// of two loops at once, too many copies) gives an empty list: the emitter then uses its table of blocks.
#pragma once

#include <vector>

#include "gpu/shader/ir.h"

namespace nexus::gpu::shader {

struct ShapeEvent {
    enum Kind : u8 {
        Code,      // the instructions of block `at`
        If,        // on the condition of block `at`: what follows, up to Else
        Else,
        EndIf,     // `at`: 1 when a way leads here
        Switch,    // on the register of block `at`
        Case,      // the ways of the switch: `values` lead here; the one with `other` takes all other values
        EndSwitch, // `at`: 1 when a way leads here
        Loop,
        EndLoop,   // `at`: 1 when the loop has a place after it
        Break,     // out of the innermost loop
        Continue,  // the innermost loop once more
        Exit,
        Kill,
    } kind;
    u32 at = 0;
    bool other = false;
    std::vector<u32> values;
};

std::vector<ShapeEvent> Structure(const ir::Program& p);
// Whether a block can be reached from itself.
bool HasLoop(const ir::Program& p);

} // namespace nexus::gpu::shader
