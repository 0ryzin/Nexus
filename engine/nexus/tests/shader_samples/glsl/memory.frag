#version 460
// SSBO loads and stores, local arrays, shared-memory-free memory paths
layout (std430, binding = 0) buffer Data { uint words[]; };
layout (location = 0) flat in ivec4 idx;
layout (location = 0) out vec4 color;
void main() {
    float local[8];
    for (int k = 0; k < 8; ++k) local[k] = float(words[idx.x + k]);
    words[idx.y] = uint(idx.z) + words[idx.w];
    color = vec4(local[idx.x & 7], local[idx.y & 7], atomicAdd(words[0], 1u), 1.0);
}
