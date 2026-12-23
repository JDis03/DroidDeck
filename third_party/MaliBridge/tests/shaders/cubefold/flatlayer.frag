#version 450
// cubefold_check: the face read back from gl_Layer (a fragment shader that reads Layer: the fold makes it read the view)
layout(location = 0) out uint col;
void main() { col = uint(gl_Layer) * 16u + 5u; }
