// dxvk_tri: a tiny Direct3D 11 program for DXVK native (Linux, SDL2 window) that the DXVK bench
// (scripts/test-dxvk-lavapipe.sh) runs under the WDB layer. It is what a D3D11 game looks like to the layer, reduced to
// what can be checked: per frame a clear with a frame-dependent colour, a rotating quad over the centre whose colour comes
// from a constant buffer written every frame, optionally many small draws each with its own constant-buffer write, an
// optional texture update in the middle of a frame (an upload recorded between draws), an optional occlusion query and an
// optional readback of the backbuffer (CPU self-check), and optionally a per-frame texture upload through a STAGING texture
// (Map(WRITE) + CopySubresourceRegion, the usual D3D11 streaming path; DXVK puts every STAGING resource in HOST_CACHED memory). Built against dxvk-native's headers and libdxvk_{d3d11,dxgi}.so.
//
//   dxvk_tri [--frames N] [--size PX] [--draws N] [--cb map|update] [--late-upload F] [--staging] [--query] [--readback]
//            [--interval 0|1]
//
// Output (stdout):
//   DXVK_TRI config ...                                 once
//   AFR_EXPECT scenario=dxvk_tri frame=<f> px0=<8 hex> pxc=<8 hex>   per frame, before its Present: the texel at (0,0) and at
//       the centre in R8G8B8A8 memory order (the bench also accepts the B8G8R8A8 order of the Vulkan swapchain image)
//   DXVK_TRI readback frame=<f> result=ok|mismatch ...  per frame with --readback
//   DXVK_TRI result=pass|fail frames=<n> ms=<n> fps=<n> reason=...
// Exit status 0 pass, 1 fail, 2 usage / setup error.
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>

#include <d3d11.h>
#include <dxgi.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "shaders.h"

namespace {

struct Options {
    int frames = 60;
    int size = 256;
    int draws = 0;
    bool cb_update = false;  // --cb update: D3D11_USAGE_DEFAULT + UpdateSubresource; default: DYNAMIC + Map(WRITE_DISCARD)
    int late_upload = -1;    // frame in which the texture is updated with UpdateSubresource between draws
    bool staging = false;    // every frame: the texture's texel comes from a STAGING texture (Map WRITE + CopySubresourceRegion)
    bool query = false;
    bool readback = false;
    int interval = 0;
};

struct Cb {
    float color[4];
    float xform[4];  // angle, scale, offset x, offset y
};

// Texture contents before and after the late upload (R8G8B8A8).
const uint8_t kTex0[4] = {255, 255, 255, 255};
const uint8_t kTex1[4] = {64, 160, 224, 255};

void clear_rgba(int f, uint8_t out[4]) {
    out[0] = static_cast<uint8_t>((f * 37 + 11) & 255);
    out[1] = static_cast<uint8_t>((f * 91 + 3) & 255);
    out[2] = static_cast<uint8_t>((f * 53 + 200) & 255);
    out[3] = 255;
}

// The quad's constant-buffer colour: every channel 0 or 1, so colour * texel is exact in UNORM8.
void quad_color(int f, float out[4]) {
    out[0] = (f % 2) ? 1.0f : 0.0f;
    out[1] = (f % 3) ? 1.0f : 0.0f;
    out[2] = 1.0f;
    out[3] = 1.0f;
}

// --staging: the texel written through the staging texture in frame f.
void staging_texel(int f, uint8_t out[4]) {
    out[0] = static_cast<uint8_t>((f * 29 + 7) & 255);
    out[1] = static_cast<uint8_t>((f * 61 + 90) & 255);
    out[2] = static_cast<uint8_t>((f * 17 + 33) & 255);
    out[3] = 255;
}

void expect_center(int f, const Options& o, uint8_t out[4]) {
    float c[4];
    quad_color(f, c);
    uint8_t st[4];
    staging_texel(f, st);
    const uint8_t* t = o.staging ? st : (o.late_upload >= 0 && f >= o.late_upload) ? kTex1 : kTex0;
    for (int i = 0; i < 4; ++i) out[i] = c[i] != 0.0f ? t[i] : 0;
}

std::string hex4(const uint8_t b[4]) {
    char s[16];
    std::snprintf(s, sizeof s, "%02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
    return s;
}

int usage() {
    std::fprintf(stderr, "usage: dxvk_tri [--frames N] [--size PX] [--draws N] [--cb map|update] [--late-upload F] [--staging] [--query] [--readback] [--interval 0|1]\n");
    return 2;
}

bool parse(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](int& v) {
            if (i + 1 >= argc) return false;
            v = std::atoi(argv[++i]);
            return true;
        };
        if (a == "--frames") { if (!next(o.frames) || o.frames < 1) return false; }
        else if (a == "--size") { if (!next(o.size) || o.size < 64) return false; }
        else if (a == "--draws") { if (!next(o.draws) || o.draws < 0) return false; }
        else if (a == "--late-upload") { if (!next(o.late_upload)) return false; }
        else if (a == "--interval") { if (!next(o.interval)) return false; }
        else if (a == "--cb") {
            if (i + 1 >= argc) return false;
            std::string m = argv[++i];
            if (m == "update") o.cb_update = true;
            else if (m == "map") o.cb_update = false;
            else return false;
        }
        else if (a == "--query") o.query = true;
        else if (a == "--staging") o.staging = true;
        else if (a == "--readback") o.readback = true;
        else return false;
    }
    return true;
}

#define CHECK_HR(expr, what)                                                              \
    do {                                                                                  \
        HRESULT hr_ = (expr);                                                             \
        if (FAILED(hr_)) {                                                                \
            std::printf("DXVK_TRI result=fail frames=0 reason=%s_hr_0x%08x\n", what,      \
                        static_cast<unsigned>(hr_));                                      \
            return 2;                                                                     \
        }                                                                                 \
    } while (0)

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!parse(argc, argv, o)) return usage();
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (!std::getenv("DXVK_WSI_DRIVER")) setenv("DXVK_WSI_DRIVER", "SDL2", 1);

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::printf("DXVK_TRI result=fail frames=0 reason=sdl_init:%s\n", SDL_GetError());
        return 2;
    }
    SDL_Window* win = SDL_CreateWindow("dxvk_tri", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, o.size, o.size, SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN);
    if (!win) {
        std::printf("DXVK_TRI result=fail frames=0 reason=sdl_window:%s\n", SDL_GetError());
        return 2;
    }

    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferDesc.Width = o.size;
    scd.BufferDesc.Height = o.size;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferDesc.RefreshRate = {0, 1};
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.OutputWindow = reinterpret_cast<HWND>(win);
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    const D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got = {};
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    CHECK_HR(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, want, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, &got, &ctx),
             "create_device");

    ID3D11Texture2D* back = nullptr;
    CHECK_HR(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)), "get_buffer");
    ID3D11RenderTargetView* rtv = nullptr;
    CHECK_HR(dev->CreateRenderTargetView(back, nullptr, &rtv), "rtv");

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    CHECK_HR(dev->CreateVertexShader(kVsDxbc, sizeof kVsDxbc, nullptr, &vs), "vs");
    CHECK_HR(dev->CreatePixelShader(kPsDxbc, sizeof kPsDxbc, nullptr, &ps), "ps");

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(Cb);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (o.cb_update) {
        bd.Usage = D3D11_USAGE_DEFAULT;
    } else {
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    }
    ID3D11Buffer* cb = nullptr;
    CHECK_HR(dev->CreateBuffer(&bd, nullptr, &cb), "cb");

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 1;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = {kTex0, 4, 4};
    ID3D11Texture2D* tex = nullptr;
    CHECK_HR(dev->CreateTexture2D(&td, &init, &tex), "tex");
    ID3D11ShaderResourceView* srv = nullptr;
    CHECK_HR(dev->CreateShaderResourceView(tex, nullptr, &srv), "srv");

    // --staging: a ring of three 1x1 STAGING textures (CPU write), so a Map(WRITE) rarely waits for the GPU.
    ID3D11Texture2D* up[3] = {};
    if (o.staging) {
        D3D11_TEXTURE2D_DESC ud = td;
        ud.Usage = D3D11_USAGE_STAGING;
        ud.BindFlags = 0;
        ud.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        for (auto& u : up) CHECK_HR(dev->CreateTexture2D(&ud, nullptr, &u), "staging_upload");
    }

    ID3D11Query* occ = nullptr;
    if (o.query) {
        D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION, 0};
        CHECK_HR(dev->CreateQuery(&qd, &occ), "query");
    }

    ID3D11Texture2D* staging = nullptr;
    if (o.readback) {
        D3D11_TEXTURE2D_DESC sd;
        back->GetDesc(&sd);
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        CHECK_HR(dev->CreateTexture2D(&sd, nullptr, &staging), "staging");
    }

    std::printf("DXVK_TRI config frames=%d size=%d draws=%d cb=%s late_upload=%d staging=%d query=%d readback=%d interval=%d feature_level=0x%x\n", o.frames,
                o.size, o.draws, o.cb_update ? "update" : "map", o.late_upload, o.staging ? 1 : 0, o.query ? 1 : 0, o.readback ? 1 : 0, o.interval, static_cast<unsigned>(got));

    auto write_cb = [&](const Cb& v) {
        if (o.cb_update) {
            ctx->UpdateSubresource(cb, 0, nullptr, &v, 0, 0);
        } else {
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (SUCCEEDED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, &v, sizeof v);
                ctx->Unmap(cb, 0);
            }
        }
    };

    D3D11_VIEWPORT vp = {0, 0, static_cast<float>(o.size), static_cast<float>(o.size), 0, 1};
    const auto t0 = std::chrono::steady_clock::now();
    int mismatches = 0, occ_results = 0;
    uint64_t occ_samples = 0;
    bool quit = false;
    int f = 0;
    for (; f < o.frames && !quit; ++f) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev))
            if (ev.type == SDL_QUIT) quit = true;

        uint8_t clr[4], ctr[4];
        clear_rgba(f, clr);
        expect_center(f, o, ctr);
        std::printf("AFR_EXPECT scenario=dxvk_tri frame=%d px0=%s pxc=%s\n", f, hex4(clr).c_str(), hex4(ctr).c_str());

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

        // Small quads on a ring (radius 0.85 NDC): they never touch the centre or the corners.
        for (int i = 0; i < o.draws; ++i) {
            const float a = 6.2831853f * static_cast<float>(i) / static_cast<float>(o.draws);
            Cb v = {{static_cast<float>((i * 7 + f) % 5) / 4.0f, 0.5f, static_cast<float>(i % 3) / 2.0f, 1.0f},
                    {0.0f, 0.012f, 0.85f * std::cos(a), 0.85f * std::sin(a)}};
            write_cb(v);
            ctx->Draw(6, 0);
        }

        // The mid-frame upload: after the ring's draws, before the quad that shows it.
        if (f == o.late_upload) ctx->UpdateSubresource(tex, 0, nullptr, kTex1, 4, 4);
        if (o.staging) {
            ID3D11Texture2D* u = up[f % 3];
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (SUCCEEDED(ctx->Map(u, 0, D3D11_MAP_WRITE, 0, &m))) {
                staging_texel(f, static_cast<uint8_t*>(m.pData));
                ctx->Unmap(u, 0);
            }
            ctx->CopySubresourceRegion(tex, 0, 0, 0, 0, u, 0, nullptr);
        }

        // The centre quad: half extent 0.5 rotated (reaches at most 0.71 NDC), so it covers the centre and never a corner.
        Cb q = {};
        quad_color(f, q.color);
        q.xform[0] = 0.05f * static_cast<float>(f);
        q.xform[1] = 0.5f;
        write_cb(q);
        if (occ) ctx->Begin(occ);
        ctx->Draw(6, 0);
        if (occ) ctx->End(occ);

        if (staging) {
            ctx->CopyResource(staging, back);
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
                const uint8_t* p0 = static_cast<const uint8_t*>(m.pData);
                const uint8_t* pc = p0 + (o.size / 2) * m.RowPitch + (o.size / 2) * 4;
                const bool ok = std::memcmp(p0, clr, 4) == 0 && std::memcmp(pc, ctr, 4) == 0;
                if (!ok) ++mismatches;
                std::printf("DXVK_TRI readback frame=%d result=%s px0=%s pxc=%s\n", f, ok ? "ok" : "mismatch", hex4(p0).c_str(), hex4(pc).c_str());
                ctx->Unmap(staging, 0);
            } else {
                ++mismatches;
                std::printf("DXVK_TRI readback frame=%d result=map_failed\n", f);
            }
        }

        HRESULT hr = sc->Present(o.interval, 0);
        if (FAILED(hr)) {
            std::printf("DXVK_TRI result=fail frames=%d reason=present_hr_0x%08x\n", f, static_cast<unsigned>(hr));
            return 1;
        }
        if (occ) {
            UINT64 n = 0;
            if (ctx->GetData(occ, &n, sizeof n, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
                ++occ_results;
                occ_samples = n;
            }
        }
    }
    ctx->Flush();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    if (staging) staging->Release();
    for (auto* u : up)
        if (u) u->Release();
    if (occ) occ->Release();
    srv->Release();
    tex->Release();
    cb->Release();
    ps->Release();
    vs->Release();
    rtv->Release();
    back->Release();
    ctx->ClearState();
    ctx->Release();
    sc->Release();
    dev->Release();
    SDL_DestroyWindow(win);
    SDL_Quit();

    const bool pass = mismatches == 0 && f == o.frames;
    std::printf("DXVK_TRI result=%s frames=%d ms=%.0f fps=%.1f readback_mismatches=%d occlusion_results=%d occlusion_last=%llu reason=%s\n",
                pass ? "pass" : "fail", f, ms, ms > 0 ? 1000.0 * f / ms : 0.0, mismatches, occ_results, static_cast<unsigned long long>(occ_samples),
                pass ? "-" : (f != o.frames ? "quit_early" : "readback_mismatch"));
    return pass ? 0 : 1;
}
