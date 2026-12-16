#version 460
// textureGather (component and depth compare), textureOffset, textureGrad
layout (binding = 0) uniform sampler2D tex0;
layout (binding = 1) uniform sampler2DShadow shadow0;
layout (location = 0) in vec4 uv;
layout (location = 0) out vec4 color;
void main() {
    color = textureGather(tex0, uv.xy, 1) + textureGather(shadow0, uv.xy, uv.z) + textureOffset(tex0, uv.xy, ivec2(1, -2))
          + textureGrad(tex0, uv.xy, uv.zw, uv.wz);
}
