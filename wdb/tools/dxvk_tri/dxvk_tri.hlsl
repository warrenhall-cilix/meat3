// dxvk_tri shaders (Direct3D 11, shader model 4.0). Compiled to DXBC by scripts/gen-dxvk-tri-shaders.sh into
// shaders.h (vkd3d-compiler 1.19, HLSL -> dxbc-tpf); the bench does not need an HLSL compiler.
//
// One constant buffer for both stages: color (RGBA, 0..1) and xform = (angle, scale, offset x, offset y).
// The vertex shader makes a quad (two triangles, six vertices, no vertex buffer) from SV_VertexID; the pixel shader
// writes color * the one texel of t0 (Load, no sampler), so a texture update shows in the quad's colour.

cbuffer cb0 : register(b0)
{
    float4 color;
    float4 xform;
};

Texture2D<float4> t0 : register(t0);

float4 vs_main(uint vid : SV_VertexID) : SV_Position
{
    // 0:(-1,-1) 1:(-1,1) 2:(1,-1) 3:(1,-1) 4:(-1,1) 5:(1,1)
    float x = (vid == 2 || vid == 3 || vid == 5) ? 1.0 : -1.0;
    float y = (vid == 1 || vid == 4 || vid == 5) ? 1.0 : -1.0;
    float2 p = float2(x, y) * xform.y;
    float s = sin(xform.x);
    float c = cos(xform.x);
    float2 r = float2(p.x * c - p.y * s, p.x * s + p.y * c) + xform.zw;
    return float4(r, 0.0, 1.0);
}

float4 ps_main(float4 pos : SV_Position) : SV_Target
{
    return color * t0.Load(int3(0, 0, 0));
}
