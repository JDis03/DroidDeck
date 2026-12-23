#version 450
// cubefold_check: a quad at depth 0.25 on layer 0 only (a non-geometry pipeline in the same rendering)
layout(location = 0) in vec3 pos;
void main() { gl_Position = vec4(pos.xy * 0.5, 0.25, 1.0); }
