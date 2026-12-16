#version 460
// tessellation control
layout (vertices = 3) out;
layout (location = 0) in vec4 v[];
layout (location = 0) out vec4 o[];
void main() {
    o[gl_InvocationID] = v[gl_InvocationID];
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
    gl_TessLevelOuter[0] = 2.0; gl_TessLevelOuter[1] = 3.0; gl_TessLevelOuter[2] = 4.0; gl_TessLevelInner[0] = 5.0;
}
