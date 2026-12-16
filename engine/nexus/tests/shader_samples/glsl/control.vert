#version 460
// loops with break/continue, nested branches, a dynamic loop count
layout (std140, binding = 0) uniform Block { ivec4 n; vec4 s; };
layout (location = 0) in vec4 pos;
layout (location = 0) out vec4 o;
void main() {
    vec4 acc = vec4(0.0);
    for (int i = 0; i < n.x; ++i) {
        if (i == n.y) continue;
        if (acc.x > s.x) break;
        acc += pos * float(i);
        if ((i & 1) != 0) acc.y -= s.y; else acc.z += s.z;
    }
    o = acc;
    gl_Position = pos;
    gl_PointSize = s.w;
}
