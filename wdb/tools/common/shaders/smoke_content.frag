#version 450
// wdb_smoke --content (ruling 58, docs/GAMELIKE.md "Content modes"): a full-screen pass that draws test content for packed
// transfers, in integer arithmetic only so that every device writes the same bytes (the CPU twin is smoke_logic.h
// content_texel). Same push constants as smoke_rect: colour = (mode, frame, 0, 0); mode 1 noise, 2 gradient, 3 scene.
// Output: bytes / 255 into a UNORM target (each byte exact); alpha 255.
layout(push_constant) uniform PC { vec4 rect; vec4 colour; } pc;
layout(location = 0) out vec4 o;

uint hash(uint x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
uint hash3(uint a, uint b, uint c) { return hash(a * 0x9E3779B1u ^ hash(b * 0x85EBCA77u ^ hash(c + 0x165667B1u))); }

// Value noise in 0..255: a lattice of `cell` pixels, bilinear in 8-bit fixed point.
uint vnoise(uint x, uint y, uint cell, uint seed) {
    const uint cx = x / cell, cy = y / cell;
    const uint fx = (x % cell) * 256u / cell, fy = (y % cell) * 256u / cell;
    const uint a = hash3(cx, cy, seed) >> 24, b = hash3(cx + 1u, cy, seed) >> 24;
    const uint c = hash3(cx, cy + 1u, seed) >> 24, d = hash3(cx + 1u, cy + 1u, seed) >> 24;
    const uint top = a * (256u - fx) + b * fx, bot = c * (256u - fx) + d * fx;  // 0..65280
    return (top * (256u - fy) + bot * fy) >> 16;
}

uint scene(uint x, uint y, uint ch, uint frame) {
    const uint sx = x + frame * 2u, sy = y + frame;  // the camera moves
    uint v = (vnoise(sx, sy, 160u, ch * 7u + 1u) * 8u + vnoise(sx, sy, 80u, ch * 7u + 2u) * 4u + vnoise(sx, sy, 40u, ch * 7u + 3u) * 2u +
              vnoise(sx, sy, 20u, ch * 7u + 4u) + vnoise(sx, sy, 10u, ch * 7u + 5u)) / 16u;
    const uint bx = sx / 96u, by = sy / 72u, lx = sx % 96u, ly = sy % 72u;
    if ((hash3(bx, by, 11u) & 3u) == 0u && lx > 8u && lx < 88u && ly > 6u && ly < 66u)  // flat-shaded blocks with hard edges
        v = 40u + (hash3(bx, by, 12u + ch) >> 24) * 180u / 255u + (vnoise(sx, sy, 3u, 13u + ch) >> 4);
    v = v + (hash3(sx, sy, 20u + ch) >> 29);  // grain: 0..7
    return min(v, 255u);
}

uint content(uint mode, uint x, uint y, uint ch, uint frame, uint w, uint h) {
    if (mode == 1u) return (hash3(x, y, frame * 4u + ch) >> 24);
    if (mode == 2u) {
        const uint d = hash3(x, y, frame * 4u + ch) >> 28;  // 0..15: the dither
        const uint xs = (x + frame * 3u) % w;
        const uint num = ch == 0u ? xs * 255u * 16u / max(w - 1u, 1u) : ch == 1u ? y * 255u * 16u / max(h - 1u, 1u)
                                                                       : (xs + y) * 255u * 16u / max(w + h - 2u, 1u);
        return min((num + d) >> 4, 255u);
    }
    return scene(x, y, ch, frame);
}

void main() {
    const uint mode = uint(pc.colour.x), frame = uint(pc.colour.y), w = uint(pc.colour.z), h = uint(pc.colour.w);
    const uint x = uint(gl_FragCoord.x), y = uint(gl_FragCoord.y);
    o = vec4(float(content(mode, x, y, 0u, frame, w, h)), float(content(mode, x, y, 1u, frame, w, h)),
             float(content(mode, x, y, 2u, frame, w, h)), 255.0) / 255.0;
}
