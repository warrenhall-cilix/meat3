#version 450
// wdb_smoke afr_dep_bindless (DECISIONS ruling 41): smoke_tex.frag with the texture taken from a descriptor ARRAY indexed in the
// shader (set 0 binding 0, 1024 combined image samplers, partially bound, update-after-bind), the index a push constant: the
// way vkd3d-proton reaches every Direct3D 12 shader resource view. The layer's dependency recon cannot see which element is read.
layout(push_constant) uniform PC { vec4 rect; vec4 colour; uvec4 sel; } pc;
layout(set = 0, binding = 0) uniform sampler2D tex[1024];
layout(location = 0) out vec4 o;

void main() {
    uint i = pc.sel.x;
    ivec2 p = ivec2(gl_FragCoord.xy) % textureSize(tex[i], 0);
    vec4 t = texelFetch(tex[i], p, 0);
    o = vec4(t.rgb * pc.colour.w + pc.colour.rgb, t.a);
}
