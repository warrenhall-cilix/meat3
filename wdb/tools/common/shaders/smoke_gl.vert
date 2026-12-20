#version 450
// wdb_smoke afr_gamelike: one small draw of the depth pre-pass / G-buffer pass. Its rectangle (NDC x0, y0, x1, y1) and colour
// come from the frame's slice of the per-frame data ring (a host-written storage buffer), indexed by gl_InstanceIndex
// (vkCmdDraw firstInstance = the draw's number).
struct Draw {
    vec4 rect;
    vec4 colour;
};
layout(std430, set = 0, binding = 0) readonly buffer D { Draw d[]; } draws;
layout(location = 0) flat out vec4 col;

void main() {
    const vec2 c[6] = vec2[6](vec2(0, 0), vec2(1, 0), vec2(0, 1), vec2(0, 1), vec2(1, 0), vec2(1, 1));
    Draw dr = draws.d[gl_InstanceIndex];
    gl_Position = vec4(mix(dr.rect.xy, dr.rect.zw, c[gl_VertexIndex]), 0.5, 1.0);
    col = dr.colour;
}
