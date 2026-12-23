#version 450
// vpindex_check: pass-through vertex shader for the geometry-stage cases (no ViewportIndex here)
layout(location = 0) flat out uint tag;
void main()
{
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    tag = uint(gl_InstanceIndex) + 1u;
}
