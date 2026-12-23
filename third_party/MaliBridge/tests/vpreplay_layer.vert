#version 450
#extension GL_ARB_shader_viewport_layer_array : require
// vpreplay_unit: ViewportIndex and Layer both written (the Layer capability stays)
void main()
{
    gl_Position = vec4(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1), 0.0, 1.0);
    gl_ViewportIndex = gl_InstanceIndex;
    gl_Layer = 1;
}
