#version 460
#extension GL_EXT_ray_tracing : require
// wdb_smoke afr_split: the closest-hit shader (payload only)
layout(location = 0) rayPayloadInEXT vec4 pay;
void main() { pay = vec4(1, 0.5, 0, 1); }
