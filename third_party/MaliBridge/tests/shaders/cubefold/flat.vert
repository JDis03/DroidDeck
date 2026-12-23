#version 450
// cubefold_check: clip-space position straight through (the geometry stage copies gl_in[].gl_Position, as in a DXVK cube pass)
layout(location = 0) in vec3 pos;
void main() { gl_Position = vec4(pos.xy * 0.3, 0.5 + pos.z * 0.1, 1.0); }
