#version 450
// wdb_smoke afr_gpuload: a full-screen pass whose cost is controllable. Same push constants as smoke_rect; colour.a carries the
// iteration count per pixel. The output is colour.rgb exactly (the loop's result is scaled to far below one unorm step), so the
// frame's expected bytes do not change; the loop cannot be removed because its result is written.
layout(push_constant) uniform PC { vec4 rect; vec4 colour; } pc;
layout(location = 0) out vec4 o;

void main() {
    const int n = int(pc.colour.a);
    vec2 p = gl_FragCoord.xy * 0.001;
    float acc = 0.0;
    for (int i = 0; i < n; ++i) {
        p = vec2(sin(p.x * 1.7 + p.y), cos(p.y * 1.3 - p.x)) + 0.01;
        acc += p.x * p.y;
    }
    o = vec4(pc.colour.rgb + vec3(clamp(acc, -1.0, 1.0) * 1e-30), 1.0);
}
