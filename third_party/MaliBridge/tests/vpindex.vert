#version 450
#extension GL_ARB_shader_viewport_layer_array : require
// vpindex_check: one oversized triangle per instance; the instance picks the viewport (ViewportIndex
// written by the vertex shader). force0 != 0 writes viewport 0 for every instance: the erratum imitated.
layout(push_constant) uniform PC { uint force0; } pc;
layout(location = 0) flat out uint tag;
void main()
{
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    gl_ViewportIndex = (pc.force0 & 1u) != 0u ? 0 : gl_InstanceIndex;
    tag = uint(gl_InstanceIndex) + 1u;
}
