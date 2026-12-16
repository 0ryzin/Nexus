#version 460
// texture() on a 2D sampler: implicit LOD
layout (binding = 0) uniform sampler2D tex0;
layout (location = 0) in vec2 uv;
layout (location = 0) out vec4 color;
void main() { color = texture(tex0, uv); }
