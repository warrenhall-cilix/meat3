#version 450
// wdb_smoke afr_gamelike: the full-screen passes (lighting, temporal accumulation, post). Vertex shader smoke_rect.vert (pc.rect).
// out = t0 * p.x + t1 * p.y + add, texel for texel (texelFetch: no filtering), so stored UNORM bytes add exactly; p.z loop
// iterations per pixel add a cost whose result is scaled to far below one unorm step (as smoke_load.frag).
layout(set = 0, binding = 0) uniform sampler2D t0;
layout(set = 0, binding = 1) uniform sampler2D t1;
layout(push_constant) uniform PC { vec4 rect; vec4 add; vec4 p; } pc;
layout(location = 0) out vec4 o;

void main() {
    const ivec2 q = ivec2(gl_FragCoord.xy);
    const vec4 v = texelFetch(t0, q, 0) * pc.p.x + texelFetch(t1, q, 0) * pc.p.y + pc.add;
    const int n = int(pc.p.z);
    vec2 s = gl_FragCoord.xy * 0.001;
    float acc = 0.0;
    for (int i = 0; i < n; ++i) {
        s = vec2(sin(s.x * 1.7 + s.y), cos(s.y * 1.3 - s.x)) + 0.01;
        acc += s.x * s.y;
    }
    o = vec4(v.rgb + vec3(clamp(acc, -1.0, 1.0) * 1e-30), 1.0);
}
