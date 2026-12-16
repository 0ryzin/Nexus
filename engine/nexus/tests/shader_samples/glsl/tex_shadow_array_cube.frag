#version 460
// depth compare, 2D array, cube, 3D
layout (binding = 0) uniform sampler2DShadow shadow0;
layout (binding = 1) uniform sampler2DArray array0;
layout (binding = 2) uniform samplerCube cube0;
layout (binding = 3) uniform sampler3D vol0;
layout (location = 0) in vec4 uv;
layout (location = 0) out vec4 color;
void main() {
    float s = texture(shadow0, uv.xyz);
    color = texture(array0, uv.xyz) * s + texture(cube0, uv.xyz) + texture(vol0, uv.xyw);
}
