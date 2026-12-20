// d3d11_tri: dxvk_tri's default scene as a Windows program, for Wine / Proton's own DXVK on a real driver
// (scripts/run_translate_hw.sh). Per frame: a clear with a frame-dependent colour, and a rotating quad over the centre whose
// colour is a constant buffer (DYNAMIC, Map WRITE_DISCARD every frame) times the one texel of a 1x1 texture. Same shaders
// (../dxvk_tri/shaders.h) and the same AFR_EXPECT lines as dxvk_tri, so the layer's AFR_FRAME px0 / pxc can be checked the
// same way. No CRT, no SDK: see win_min.h.
//
//   d3d11_tri.exe [--frames N] [--size PX] [--interval 0|1] [--leak 1]
//
// --leak 1: after the result line, end the process without releasing anything, so DXVK's threads are still running (and
// may be inside layer calls) when Wine ends them with pthread_exit: the forced-unwind repro of ruling 33.
//
// Output: D3D11_TRI config ..., AFR_EXPECT scenario=dxvk_tri frame=<f> px0=<rgba hex> pxc=<rgba hex> per frame,
//         D3D11_TRI result=pass|fail frames=<n> ms=<n> reason=<r>. Exit 0 pass, 2 setup error.
#include "win_min.h"
#include "../dxvk_tri/shaders.h"

namespace {

struct Cb {
    float color[4];
    float xform[4];  // angle, scale, offset x, offset y
};

const BYTE kTex0[4] = {255, 255, 255, 255};

void clear_rgba(int f, BYTE out[4]) {
    out[0] = static_cast<BYTE>((f * 37 + 11) & 255);
    out[1] = static_cast<BYTE>((f * 91 + 3) & 255);
    out[2] = static_cast<BYTE>((f * 53 + 200) & 255);
    out[3] = 255;
}

void quad_color(int f, float out[4]) {
    out[0] = (f % 2) ? 1.0f : 0.0f;
    out[1] = (f % 3) ? 1.0f : 0.0f;
    out[2] = 1.0f;
    out[3] = 1.0f;
}

int fail(const char* what, HRESULT hr) {
    wm::out("D3D11_TRI result=fail frames=0 reason=%s_hr_0x%08x", what, static_cast<unsigned>(hr));
    return 2;
}

int run() {
    const int frames = wm::arg_int("frames", 120);
    const int size = wm::arg_int("size", 256);
    const int interval = wm::arg_int("interval", 0);
    HWND win = wm::make_window("d3d11_tri", size + 16, size + 39);
    if (!win) return fail("window", 0);

    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferDesc.Width = size;
    scd.BufferDesc.Height = size;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferDesc.RefreshRate = {0, 1};
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.OutputWindow = win;
    scd.Windowed = 1;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const UINT want = D3D_FEATURE_LEVEL_11_0;
    UINT got = 0;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &want, 1, D3D11_SDK_VERSION,
                                               &scd, &sc, &dev, &got, &ctx);
    if (FAILED(hr)) return fail("create_device", hr);
    ID3D11Texture2D* back = nullptr;
    if (FAILED(hr = sc->GetBuffer(0, kIID_ID3D11Texture2D, reinterpret_cast<void**>(&back)))) return fail("get_buffer", hr);
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(hr = dev->CreateRenderTargetView(reinterpret_cast<ID3D11Resource*>(back), nullptr, &rtv))) return fail("rtv", hr);
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    if (FAILED(hr = dev->CreateVertexShader(kVsDxbc, sizeof kVsDxbc, nullptr, &vs))) return fail("vs", hr);
    if (FAILED(hr = dev->CreatePixelShader(kPsDxbc, sizeof kPsDxbc, nullptr, &ps))) return fail("ps", hr);
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(Cb);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* cb = nullptr;
    if (FAILED(hr = dev->CreateBuffer(&bd, nullptr, &cb))) return fail("cb", hr);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 1;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = {kTex0, 4, 4};
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(hr = dev->CreateTexture2D(&td, &init, &tex))) return fail("tex", hr);
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(hr = dev->CreateShaderResourceView(reinterpret_cast<ID3D11Resource*>(tex), nullptr, &srv))) return fail("srv", hr);

    wm::out("D3D11_TRI config frames=%d size=%d interval=%d feature_level=0x%x", frames, size, interval, got);
    D3D11_VIEWPORT vp = {0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1};
    const UINT64 t0 = GetTickCount64();
    int f = 0;
    for (; f < frames && wm::pump(); ++f) {
        BYTE clr[4];
        clear_rgba(f, clr);
        float qc[4];
        quad_color(f, qc);
        BYTE ctr[4];
        for (int i = 0; i < 4; ++i) ctr[i] = qc[i] != 0.0f ? kTex0[i] : 0;
        wm::out("AFR_EXPECT scenario=dxvk_tri frame=%d px0=%02x%02x%02x%02x pxc=%02x%02x%02x%02x", f, clr[0], clr[1], clr[2],
                clr[3], ctr[0], ctr[1], ctr[2], ctr[3]);
        const float cf[4] = {clr[0] / 255.0f, clr[1] / 255.0f, clr[2] / 255.0f, 1.0f};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->ClearRenderTargetView(rtv, cf);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &cb);
        ctx->PSSetConstantBuffers(0, 1, &cb);
        ctx->PSSetShaderResources(0, 1, &srv);
        // The centre quad: scale 0.5, rotating 0.05 rad per frame, at the origin (dxvk_tri's values).
        Cb v = {{qc[0], qc[1], qc[2], qc[3]}, {0.05f * static_cast<float>(f), 0.5f, 0.0f, 0.0f}};
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (!FAILED(ctx->Map(reinterpret_cast<ID3D11Resource*>(cb), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, &v, sizeof v);
            ctx->Unmap(reinterpret_cast<ID3D11Resource*>(cb), 0);
        }
        ctx->Draw(6, 0);
        if (FAILED(hr = sc->Present(static_cast<UINT>(interval), 0))) {
            wm::out("D3D11_TRI result=fail frames=%d reason=present_hr_0x%08x", f, static_cast<unsigned>(hr));
            return 1;
        }
    }
    const UINT64 ms = GetTickCount64() - t0;
    wm::out("D3D11_TRI result=pass frames=%d ms=%u reason=none", f, static_cast<unsigned>(ms));
    if (wm::arg_int("leak", 0)) return 0;  // ruling 33 repro: exit with the device and DXVK's threads alive
    // Release everything, so DXVK destroys its Vulkan device and the layer writes its destroy-time totals.
    IUnknown* const objs[] = {srv, tex, cb, ps, vs, rtv, back, sc, ctx};
    for (IUnknown* u : objs) u->Release();
    dev->Release();
    return 0;
}

}  // namespace

// TerminateProcess, not ExitProcess: under Proton 9.0 the process hung in DLL detach after a clean run (seen with DXVK
// 2.5.1 on the RTX 5080); every device has been released by then, so the layer's destroy-time lines are already written.
extern "C" void wdb_entry() { TerminateProcess(GetCurrentProcess(), static_cast<UINT>(run())); }
