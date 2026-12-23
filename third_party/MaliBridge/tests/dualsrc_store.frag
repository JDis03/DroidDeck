#version 450
/* dual-source outputs plus a storage write: drawn twice it would count twice */
layout(push_constant) uniform PC { vec4 s0; vec4 s1; } pc;
layout(std430, set = 0, binding = 0) buffer B { uint n; } b;
layout(location = 0, index = 0) out vec4 c0;
layout(location = 0, index = 1) out vec4 c1;
void main() { atomicAdd(b.n, 1u); c0 = pc.s0; c1 = pc.s1; }
