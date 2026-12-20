#version 450
// wdb_smoke: samples set 0 binding 0 at the fragment's own pixel (wrapping at the texture size, so a small texture tiles the
// target) and returns it scaled by colour.w plus colour.rgb; alpha is the texel's. colour = (0, 0, 0, 1) copies the texture.
layout(push_constant) uniform PC { vec4 rect; vec4 colour; } pc;
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 o;

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy) % textureSize(tex, 0);
    vec4 t = texelFetch(tex, p, 0);
    o = vec4(t.rgb * pc.colour.w + pc.colour.rgb, t.a);
}
