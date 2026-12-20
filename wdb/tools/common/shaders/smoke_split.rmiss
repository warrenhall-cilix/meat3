#version 460
#extension GL_EXT_ray_tracing : require
// wdb_smoke afr_split: the miss shader (writes only its payload: invocation-private, not memory)
layout(location = 0) rayPayloadInEXT vec4 pay;
void main() { pay = vec4(0, 0, 0.2, 1); }
