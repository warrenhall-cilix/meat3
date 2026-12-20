#version 450
// wdb_smoke: a rectangle (two triangles, no vertex buffer) from NDC corners rect = (x0, y0, x1, y1).
layout(push_constant) uniform PC { vec4 rect; vec4 colour; } pc;

void main() {
    const vec2 c[6] = vec2[6](vec2(0, 0), vec2(1, 0), vec2(0, 1), vec2(0, 1), vec2(1, 0), vec2(1, 1));
    vec2 u = c[gl_VertexIndex];
    gl_Position = vec4(mix(pc.rect.xy, pc.rect.zw, u), 0.0, 1.0);
}
