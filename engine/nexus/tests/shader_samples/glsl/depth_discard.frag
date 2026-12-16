#version 460
// gl_FragDepth, discard, gl_FrontFacing, gl_FragCoord, two render targets
layout (location = 0) in vec4 v;
layout (location = 0) out vec4 c0;
layout (location = 1) out vec4 c1;
void main() {
    if (v.w < 0.0) discard;
    c0 = v * (gl_FrontFacing ? 1.0 : -1.0);
    c1 = gl_FragCoord;
    gl_FragDepth = v.z * 0.5;
}
