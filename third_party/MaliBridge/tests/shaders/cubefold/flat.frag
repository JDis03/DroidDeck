#version 450
layout(location = 1) flat in uint face;
layout(location = 0) out uint col;
void main() { col = face * 16u + 3u; }
