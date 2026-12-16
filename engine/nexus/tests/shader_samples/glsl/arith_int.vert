#version 460
// integer multiplies (XMAD), shifts, bit operations, vertex/instance id
layout (std140, binding = 0) uniform Block { ivec4 a; uvec4 b; mat4 mvp; };
layout (location = 0) in vec4 pos;
layout (location = 0) flat out ivec4 o_i;
layout (location = 1) flat out uvec4 o_u;
void main() {
    int i = gl_VertexID * a.x + gl_InstanceID * a.y;
    uint u = uint(gl_VertexID) * b.x + (b.y >> 3) ^ bitfieldExtract(b.z, 4, 7);
    o_i = ivec4(i, i * a.z, i / 3, bitCount(a.w));
    o_u = uvec4(u, u * b.w, findMSB(u), bitfieldInsert(b.x, u, 3, 9));
    gl_Position = mvp * pos;
}
