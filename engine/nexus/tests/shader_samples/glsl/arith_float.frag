#version 460
// sin, cos, exp2, log2, sqrt, pow, fract, derivatives, packing, half precision
layout (std140, binding = 0) uniform Block { vec4 k; };
layout (location = 0) in vec4 v;
layout (location = 0) out vec4 color;
void main() {
    float s = sin(v.x * k.x) + cos(v.y) + exp2(v.z) + log2(abs(v.w) + 1.0);
    vec2 h = unpackHalf2x16(packHalf2x16(v.xy * k.yz));
    color = vec4(s, pow(abs(v.y), k.w), fract(v.z) + sqrt(abs(v.x)), h.x + h.y) + vec4(dFdx(v.x), dFdy(v.y), fwidth(v.z), 0.0);
}
