#version 460
// texelFetch, with and without a level; textureSize
layout (binding = 2) uniform sampler2D tex0;
layout (binding = 3) uniform sampler2D tex1;
layout (location = 0) flat in ivec4 coord;
layout (location = 0) out vec4 color;
void main() {
    ivec2 size = textureSize(tex0, 0);
    color = texelFetch(tex0, coord.xy, 0) + texelFetch(tex1, coord.zw, coord.x & 3) + vec4(size, 0, 0);
}
