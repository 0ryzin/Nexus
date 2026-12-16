#version 460
// geometry shader: triangles in, triangle strip out, gl_Layer
layout (triangles) in;
layout (triangle_strip, max_vertices = 3) out;
layout (location = 0) in vec4 v[];
layout (location = 0) out vec4 o;
void main() {
    for (int k = 0; k < 3; ++k) { gl_Position = gl_in[k].gl_Position; o = v[k]; gl_Layer = 1; EmitVertex(); }
    EndPrimitive();
}
