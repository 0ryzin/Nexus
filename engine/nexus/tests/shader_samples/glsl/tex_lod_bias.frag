#version 460
// explicit LOD, LOD bias, LOD zero
layout (binding = 0) uniform sampler2D tex0;
layout (binding = 1) uniform sampler2D tex1;
layout (location = 0) in vec4 uv;
layout (location = 0) out vec4 color;
void main() { color = textureLod(tex0, uv.xy, uv.z) + texture(tex1, uv.xy, uv.w) + textureLod(tex1, uv.zw, 0.0); }
