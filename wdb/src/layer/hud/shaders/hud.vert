// WDB HUD-2 overlay, vertex stage (docs/HUD.md). One instance per glyph cell; six vertices (two triangles) each.
//   location 0: the glyph (binding 0, per instance): bits 0-7 column, 8-13 row, 14-20 character, 21-24 colour index
//   location 1: the panel header (binding 1, per instance with stride 0, so every instance reads the same one):
//               x = origin x, y = origin y (pixels), z = scale
// Built by build_hud.sh into hud.vert.spv.h (committed).
#version 450

layout(push_constant) uniform PC {
    vec4 pal[7];  // palette, pre-encoded for the swapchain (color.h); read by the fragment stage
    vec2 inv2;    // 2 / image extent
} pc;

layout(location = 0) in uint g;
layout(location = 1) in uvec4 hdr;

layout(location = 0) out vec2 cell;  // position inside the 8x10 cell, in unscaled pixels
layout(location = 1) flat out uint chr;
layout(location = 2) flat out uint fg;

const vec2 kCorner[6] = vec2[](vec2(0, 0), vec2(1, 0), vec2(0, 1), vec2(0, 1), vec2(1, 0), vec2(1, 1));

void main() {
    const vec2 c = kCorner[gl_VertexIndex % 6];
    const uint col = g & 0xFFu;
    const uint row = (g >> 8) & 0x3Fu;
    chr = (g >> 14) & 0x7Fu;
    fg = (g >> 21) & 0xFu;
    cell = c * vec2(8.0, 10.0);
    const vec2 px = vec2(hdr.xy) + (vec2(float(col * 8u), float(row * 10u)) + cell) * float(hdr.z);
    gl_Position = vec4(px * pc.inv2 - 1.0, 0.0, 1.0);
}
