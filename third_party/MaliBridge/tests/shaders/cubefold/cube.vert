#version 450
// cubefold_check: a mesh vertex with a per-instance offset, its world position for the geometry stage (as UE4's shadow depth VS)
layout(location = 0) in vec3 pos;
layout(location = 1) in vec3 offs;   // instance rate
layout(location = 0) out vec4 wpos;
layout(location = 1) out vec2 uv;
void main()
{
    wpos = vec4(pos + offs, 1.0);
    uv = pos.xy * 0.5 + 0.5;
}
