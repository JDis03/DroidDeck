#version 450
// cubefold_check: depth only; reads its input and drops nothing (uv stays inside [0, 1])
layout(location = 0) in vec2 ouv;
void main() { if (ouv.x < -1.0) discard; }
