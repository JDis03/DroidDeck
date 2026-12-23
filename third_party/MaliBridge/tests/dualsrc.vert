#version 450
layout(push_constant) uniform PC { vec4 s0; vec4 s1; vec4 rect; } pc;
void main() {
    /* a quad (two triangles, 6 vertices) over rect = (x0, y0, x1, y1) in clip space; instance i moves it by rect.z - rect.x * 0 (none) */
    vec2 c[6] = vec2[](vec2(0, 0), vec2(1, 0), vec2(0, 1), vec2(1, 0), vec2(1, 1), vec2(0, 1));
    vec2 p = mix(pc.rect.xy, pc.rect.zw, c[gl_VertexIndex % 6]);
    gl_Position = vec4(p, 0.5, 1.0);
}
