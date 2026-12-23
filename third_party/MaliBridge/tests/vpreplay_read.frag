#version 450
// vpreplay_unit: a fragment shader that reads gl_ViewportIndex (pinned to K in the variant)
layout(location = 0) out uint c;
void main() { c = uint(gl_ViewportIndex) + 1u; }
