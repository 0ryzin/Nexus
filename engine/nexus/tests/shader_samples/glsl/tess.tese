#version 460
// tessellation evaluation
layout (triangles, equal_spacing, ccw) in;
layout (location = 0) in vec4 v[];
layout (location = 0) out vec4 o;
void main() {
    o = v[0] * gl_TessCoord.x + v[1] * gl_TessCoord.y + v[2] * gl_TessCoord.z;
    gl_Position = gl_in[0].gl_Position * gl_TessCoord.x + gl_in[1].gl_Position * gl_TessCoord.y + gl_in[2].gl_Position * gl_TessCoord.z;
}
