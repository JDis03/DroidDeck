#version 450
layout(push_constant) uniform PC { vec4 s0; vec4 s1; } pc;
layout(location = 0, index = 0) out vec4 c0;
layout(location = 0, index = 1) out vec4 c1;
void main() { c0 = pc.s0; c1 = pc.s1; }
