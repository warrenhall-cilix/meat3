#version 450
// present_probe: the graphics backlog. `iters` rounds of dependent ALU work per pixel, so one draw costs a known amount of
// fragment time; the result depends on every round so the compiler cannot drop the loop.
layout(push_constant) uniform PC { uint iters; uint seed; } pc;
layout(location = 0) out vec4 o;

void main() {
    uint h = uint(gl_FragCoord.x) * 1973u + uint(gl_FragCoord.y) * 9277u + pc.seed * 26699u;
    vec2 v = gl_FragCoord.xy * 0.001;
    for (uint i = 0u; i < pc.iters; ++i) {
        h = h * 747796405u + 2891336453u;
        v = vec2(sin(v.x * 1.7 + float(h & 255u) * 0.01), cos(v.y * 1.3 + v.x));
    }
    o = vec4(fract(v), float(h & 255u) / 255.0, 1.0);
}
