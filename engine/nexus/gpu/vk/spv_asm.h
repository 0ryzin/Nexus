// SPDX-License-Identifier: GPL-3.0-or-later
// A small SPIR-V assembler for the renderer's own helper shaders (sample copies, masked clears):
// sections in the order the specification asks for. Original NEXUS code.
#pragma once

#include <initializer_list>
#include <vector>

#include "common/types.h"

namespace nexus::gpu::vk {

class Spv {
public:
    u32 Id() { return next_++; }
    static void Put(std::vector<u32>& s, u32 op, std::initializer_list<u32> w) {
        s.push_back(static_cast<u32>(w.size() + 1) << 16 | op);
        s.insert(s.end(), w);
    }
    u32 T(u32 op, std::initializer_list<u32> w) { const u32 id = Id(); types.push_back(static_cast<u32>(w.size() + 2) << 16 | op); types.push_back(id); types.insert(types.end(), w); return id; }
    u32 Const(u32 type, u32 v) { const u32 id = Id(); Put(types, 43, {type, id, v}); return id; }
    u32 Var(u32 ptr, u32 sc) { const u32 id = Id(); Put(types, 59, {ptr, id, sc}); return id; }
    u32 Op(u32 op, u32 type, std::initializer_list<u32> w) { const u32 id = Id(); body.push_back(static_cast<u32>(w.size() + 3) << 16 | op); body.push_back(type); body.push_back(id); body.insert(body.end(), w); return id; }
    std::vector<u32> head, deco, types, body;
    std::vector<u32> Done() {
        std::vector<u32> out{0x07230203, 0x00010300, 0, next_, 0};
        for (auto* s : {&head, &deco, &types, &body}) out.insert(out.end(), s->begin(), s->end());
        return out;
    }

private:
    u32 next_ = 1;
};
inline constexpr u32 kMainName[2] = {0x6E69616D, 0}; // "main"

// A triangle over the whole target, from the vertex index.
inline std::vector<u32> FullTargetVertexShader() {
    Spv s;
    const u32 main = s.Id(), vidx = s.Id(), pos = s.Id();
    Spv::Put(s.head, 17, {1});                  // Capability Shader
    Spv::Put(s.head, 14, {0, 1});               // Logical, GLSL450
    Spv::Put(s.head, 15, {0, main, kMainName[0], kMainName[1], vidx, pos}); // EntryPoint Vertex
    Spv::Put(s.deco, 71, {vidx, 11, 42});       // BuiltIn VertexIndex
    Spv::Put(s.deco, 71, {pos, 11, 0});         // BuiltIn Position
    const u32 v = s.T(19, {}), fn = s.T(33, {v}), i32t = s.T(21, {32, 1}), f = s.T(22, {32}), v4 = s.T(23, {f, 4});
    const u32 pi = s.T(32, {1, i32t}), po = s.T(32, {3, v4});
    Spv::Put(s.types, 59, {pi, vidx, 1});
    Spv::Put(s.types, 59, {po, pos, 3});
    const u32 c1 = s.Const(i32t, 1), c2 = s.Const(i32t, 2), f0 = s.Const(f, 0), f1 = s.Const(f, 0x3F800000), f2 = s.Const(f, 0x40000000);
    Spv::Put(s.body, 54, {v, main, 0, fn});
    Spv::Put(s.body, 248, {s.Id()});
    const u32 i = s.Op(61, i32t, {vidx});
    const u32 x = s.Op(199, i32t, {s.Op(196, i32t, {i, c1}), c2}), y = s.Op(199, i32t, {i, c2}); // (i << 1) & 2, i & 2
    const u32 fx = s.Op(131, f, {s.Op(133, f, {s.Op(111, f, {x}), f2}), f1}), fy = s.Op(131, f, {s.Op(133, f, {s.Op(111, f, {y}), f2}), f1});
    Spv::Put(s.body, 62, {pos, s.Op(80, v4, {fx, fy, f0, f1})});
    Spv::Put(s.body, 253, {});
    Spv::Put(s.body, 56, {});
    return s.Done();
}

} // namespace nexus::gpu::vk
