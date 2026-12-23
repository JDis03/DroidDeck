#version 450
#extension GL_ARB_shader_viewport_layer_array : require
// vpindex_check: geometry stage, triangles in, one triangle out (max_vertices 3), writes gl_ViewportIndex = 0; per vertex
// (index/layer 0 is legal with maxViewports 1). bit 1 of the push constant moves the triangle off
// screen: a deliberate miss, so the pixel check can be seen failing.
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(push_constant) uniform PC { uint force0; } pc;
layout(location = 0) flat in uint tagIn[];
layout(location = 0) flat out uint tag;
void main()
{
    for (int i = 0; i < 3; i++) {
        gl_Position = gl_in[i].gl_Position + vec4((pc.force0 & 2u) != 0u ? 8.0 : 0.0, 0.0, 0.0, 0.0);
        tag = tagIn[i];
        gl_ViewportIndex = 0;
        EmitVertex();
    }
    EndPrimitive();
}
