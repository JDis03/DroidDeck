#version 450
// no attachments: each fragment counts itself in the slot the push constant names (UAV-only draw)
layout(set = 0, binding = 0, std430) buffer Counts { uint n[16]; } c;
layout(push_constant) uniform P { uint slot; } p;
void main() { atomicAdd(c.n[p.slot], 1u); }
