#version 450
// cubefold_check REFUSAL CASE (back-face cull inside the face condition). Single-pass cube shadow geometry stage in the shape of Unreal Engine's one-pass point light shadows as DXVK
// compiles them: one triangle in, the six faces unrolled, each face's position from its own matrix, a per-face frustum cull.
layout(triangles) in;
layout(triangle_strip, max_vertices = 18) out;
layout(set = 0, binding = 0) uniform Faces { mat4 face[6]; };
layout(location = 0) in vec4 wpos[];
layout(location = 1) in vec2 uv[];
layout(location = 0) out vec2 ouv;
float o(float v) { return clamp(v, 0.0, 1.0); }
#define FACE(F)                                                                                              \
    {                                                                                                        \
        vec4 p0 = face[F] * wpos[0], p1 = face[F] * wpos[1], p2 = face[F] * wpos[2];                         \
        float l = o(-(p0.x + p0.w)) * o(-(p1.x + p1.w)) * o(-(p2.x + p2.w));                                 \
        float r = o(p0.x - p0.w) * o(p1.x - p1.w) * o(p2.x - p2.w);                                          \
        float b = o(-(p0.y + p0.w)) * o(-(p1.y + p1.w)) * o(-(p2.y + p2.w));                                 \
        float t = o(p0.y - p0.w) * o(p1.y - p1.w) * o(p2.y - p2.w);                                          \
        float f = o(p0.z - p0.w) * o(p1.z - p1.w) * o(p2.z - p2.w);                                          \
        float area = (p1.x - p0.x) * (p2.y - p0.y) - (p1.y - p0.y) * (p2.x - p0.x); \
        bool keep = l == 0.0; \
        keep = keep && area > 0.0;                                                                                \
        keep = keep && r == 0.0;                                                                             \
        keep = keep && b == 0.0;                                                                             \
        keep = keep && t == 0.0;                                                                             \
        keep = keep && f == 0.0;                                                                             \
        if (keep) {                                                                                          \
            gl_Position = p0; gl_Layer = F; ouv = uv[0]; EmitVertex();                                       \
            gl_Position = p1; gl_Layer = F; ouv = uv[1]; EmitVertex();                                       \
            gl_Position = p2; gl_Layer = F; ouv = uv[2]; EmitVertex();                                       \
            EndPrimitive();                                                                                  \
        }                                                                                                    \
    }
void main() { FACE(0) FACE(1) FACE(2) FACE(3) FACE(4) FACE(5) }
