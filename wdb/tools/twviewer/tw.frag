#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 outColour;
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(push_constant) uniform PC {
    vec4 r0, r1, r2;  // rows of the homography H (output pixel -> source pixel), xyz used
    vec2 size;        // source size in pixels
    vec2 mark;        // x: corner marker (0 none, 1 red = frame generation off, 2 green = on)
                      // y: 1 = the texture's alpha is a HUD mask (0 = screen-fixed pixel, from fg_warp.comp)
} pc;
void main() {
    vec3 p = vec3(uv * pc.size, 1.0);
    vec3 q = vec3(dot(pc.r0.xyz, p), dot(pc.r1.xyz, p), dot(pc.r2.xyz, p));
    vec2 s = q.xy / (abs(q.z) < 1e-4 ? 1e-4 : q.z);
    // edge clamp: the sampler clamps too, this keeps the coordinate sane for huge turns
    outColour = texture(tex, clamp(s / pc.size, vec2(0.0), vec2(1.0)));
    if (pc.mark.y > 0.5) {
        // The HUD does not turn with the camera: a screen-fixed pixel is shown where it is, and a scene pixel whose warped sample
        // would be a HUD pixel keeps its own unwarped colour instead of pulling the HUD across.
        vec4 own = texture(tex, uv);
        if (own.a < 0.5 || outColour.a < 0.5) outColour = own;
    }
    outColour.a = 1.0;
    // the marker: proof that what is on screen is the overlay and not the game's own window behind it
    if (pc.mark.x > 0.5 && all(greaterThanEqual(gl_FragCoord.xy, vec2(24.0))) && all(lessThan(gl_FragCoord.xy, vec2(72.0))))
        outColour = pc.mark.x > 1.5 ? vec4(0.0, 1.0, 0.0, 1.0) : vec4(1.0, 0.0, 0.0, 1.0);
}
