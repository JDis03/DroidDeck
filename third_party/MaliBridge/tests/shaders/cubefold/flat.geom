#version 450
// cubefold_check: the same triangle into all six layers with the face as a flat output (no cull)
layout(triangles) in;
layout(triangle_strip, max_vertices = 18) out;
layout(location = 1) flat out uint face;
#define V(I, F) gl_Position = gl_in[I].gl_Position; gl_Layer = F; face = F; EmitVertex();
#define FACE(F) V(0, F) V(1, F) V(2, F) EndPrimitive();
void main() { FACE(0) FACE(1) FACE(2) FACE(3) FACE(4) FACE(5) }
