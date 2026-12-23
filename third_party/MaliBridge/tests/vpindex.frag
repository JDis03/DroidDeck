#version 450
layout(location = 0) flat in uint tag;
layout(location = 0) out uint c;
void main() { c = tag; }
