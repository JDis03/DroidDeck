#version 450
// vkd3d-proton's min16 path: 32-bit math decorated RelaxedPrecision (mediump)
precision mediump float;
layout(location = 0) in mediump vec4 c;
layout(location = 0) out vec4 o;
layout(set = 0, binding = 0) uniform U { mediump vec4 k; } u;
void main() { mediump vec4 t = c * u.k + vec4(0.5); o = t * t; }
