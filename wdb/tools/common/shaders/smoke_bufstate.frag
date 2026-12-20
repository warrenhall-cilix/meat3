#version 450
// wdb_smoke afr_bufstate (ruling 60): shows the state buffer smoke_bufstate.comp advances. Every pixel gets
// (v[0] & 255, v[1] & 255, (v[1] >> 8) & 255, 255) as UNORM bytes. smoke_rect.vert's push constants (unused here).
layout(push_constant) uniform PC { vec4 rect; vec4 colour; } pc;
layout(set = 0, binding = 0, std430) readonly buffer State { uint v[4]; } s;
layout(location = 0) out vec4 o;

void main() {
    uint n = s.v[0], h = s.v[1];
    o = vec4(float(n & 255u) / 255.0, float(h & 255u) / 255.0, float((h >> 8) & 255u) / 255.0, 1.0);
}
