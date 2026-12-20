#version 450
// wdb_smoke afr_split (pair mode stage 0): a fragment shader that also writes a storage buffer (class BOTH): one atomic per fragment.
layout(push_constant) uniform PC { vec4 rect; vec4 colour; } pc;
layout(set = 0, binding = 0) buffer Count { uint n; } cnt;
layout(location = 0) out vec4 o;
void main() {
    atomicAdd(cnt.n, 1u);
    o = pc.colour;
}
