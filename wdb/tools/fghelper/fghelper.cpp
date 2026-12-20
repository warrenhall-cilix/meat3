// fghelper: probes whether AMD FSR frame generation (FidelityFX API, DX12) works standalone.
// Loads AMD's DLL at run time; prints one OK/FAIL line per step.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <vector>
#include <algorithm>
#include <string>
#include "hudmask.h"
#include "fgb_proto.h"
#include "ffx_api.h"
#include "ffx_api_types.h"
#include "dx12/ffx_api_dx12.h"
#include "ffx_framegeneration.h"
#include "dx12/ffx_api_framegeneration_dx12.h"

// Every line also goes to fghelper.log beside the working directory: under Proton the console output is not passed on.
static FILE* g_log = nullptr;
// The API version passed at context creation: it must be one the loaded library knows (the 4.1.2 package reports 4.0.1).
static uint32_t g_apiVersion = FFX_FRAMEGENERATION_MAKE_VERSION(4, 0, 1);
static void P(const char* fmt, ...) {
    if (!g_log) g_log = fopen("fghelper.log", "w");
    va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); printf("\n"); fflush(stdout);
    if (g_log) { va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a); fputc('\n', g_log); fflush(g_log); }
}
#define STEP_FAIL(...) do { P("FAIL (next line)"); P(__VA_ARGS__); return finish(1); } while (0)
static int finish(int c) { P("EXIT %d", c); return c; }

static void FfxMsg(uint32_t type, const wchar_t* msg) {
    P("FFXMSG[%u] %ls", type, msg ? msg : L"(null)");
}

static uint16_t f2h(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000; int e = ((x >> 23) & 0xff) - 127 + 15; uint32_t m = (x >> 13) & 0x3ff;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7c00);
    return (uint16_t)(s | (e << 10) | m);
}

struct Gpu {
    ID3D12Device* dev = nullptr; ID3D12CommandQueue* q = nullptr; ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr; ID3D12Fence* fence = nullptr; HANDLE ev = nullptr; UINT64 fv = 0;
    void flush() { q->Signal(fence, ++fv); if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, ev); WaitForSingleObject(ev, INFINITE); } }
    void submit() { cl->Close(); ID3D12CommandList* l[] = { cl }; q->ExecuteCommandLists(1, l); flush(); al->Reset(); cl->Reset(al, nullptr); }
};

static ID3D12Resource* makeTex(Gpu& g, UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st, HRESULT* hr) {
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w; d.Height = h; d.DepthOrArraySize = 1;
    d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; d.Flags = fl;
    ID3D12Resource* r = nullptr; *hr = g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
    return r;
}
static ID3D12Resource* makeBuf(Gpu& g, UINT64 size, D3D12_HEAP_TYPE t, D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = t;
    D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = size; d.Height = 1; d.DepthOrArraySize = 1;
    d.MipLevels = 1; d.Format = DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr; g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
    return r;
}
static void barrier(Gpu& g, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER br{}; br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r; br.Transition.StateBefore = a; br.Transition.StateAfter = b; br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    g.cl->ResourceBarrier(1, &br);
}
// Upload `data` (tightly packed rows of rowBytes) into tex (COPY_DEST -> finalState).
static std::vector<ID3D12Resource*> g_keep;
static void upload(Gpu& g, ID3D12Resource* tex, const std::vector<uint8_t>& data, UINT rowBytes, D3D12_RESOURCE_STATES finalState) {
    D3D12_RESOURCE_DESC d = tex->GetDesc(); D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT rows; UINT64 rb, total;
    g.dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rb, &total);
    ID3D12Resource* up = makeBuf(g, total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ); g_keep.push_back(up);
    uint8_t* p; D3D12_RANGE nr{0, 0}; up->Map(0, &nr, (void**)&p);
    for (UINT y = 0; y < rows; y++) memcpy(p + (size_t)y * fp.Footprint.RowPitch, data.data() + (size_t)y * rowBytes, rowBytes);
    up->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{}; dst.pResource = tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
    src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
    g.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    barrier(g, tex, D3D12_RESOURCE_STATE_COPY_DEST, finalState);
}

// ---------------------------------------------------------------- --swapchain mode
struct Opt {
    bool swap = false, noFg = false, async = false, vsync = false, mvPixels = false;
    int buffers = 3, speed = 8, fps = 60, holdMs = 0, mvSign = -1, wx = 0, wy = 0; UINT ww = 1280, wh = 720;
    bool live = false, winSet = false, posSet = false, allowAnalytic = false, depthInv = false, depthInf = false, hdr = false, mvJit = false, dispResMv = false, hudMask = false; std::string hudDump;
    double waitS = 60; std::string shm = FGB_SHM_PATH_WINE; std::string osdFile; float nearZ = 0.1f, farZ = 1000.f, fov = 1.0f;
    uint32_t fgFlags = 0, scVer = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION; bool pace = false; float paceSafety = 0.1f, paceVar = 0.1f;
};
static std::atomic<long> g_cb{0}, g_cbOk{0};
static std::atomic<long> g_cbLogged{0};
static PfnFfxDispatch g_pDispatch = nullptr;
// AMD's documented default callback: just forwards the dispatch to the frame-generation context.
static ffxReturnCode_t FgCallback(ffxDispatchDescFrameGeneration* desc, void* user) {
    long n = g_cb++;
    ffxReturnCode_t rc = g_pDispatch((ffxContext*)user, &desc->header);
    if (rc == 0) g_cbOk++;
    if (n < 3) P("CALLBACK %ld numGeneratedFrames=%u frameID=%llu dispatch rc=%u", n, desc->numGeneratedFrames, (unsigned long long)desc->frameID, rc);
    return rc;
}
static std::atomic<bool> g_closed{false};
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) g_closed = true;
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_SETFOCUS || (m == WM_ACTIVATE && LOWORD(w) != WA_INACTIVE)) P("WARN window got the focus (message 0x%x): the game has lost it", m);
    return DefWindowProcA(h, m, w, l);
}

// ---- pieces shared by --swapchain and --live
static PfnFfxQuery g_pQuery = nullptr;
struct FfxFns { PfnFfxCreateContext create; PfnFfxDestroyContext destroy; PfnFfxConfigure configure; PfnFfxDispatch dispatch; };
struct SwapState { HWND hwnd = nullptr; IDXGISwapChain4* sc = nullptr; ffxContext scCtx = nullptr, fgCtx = nullptr; };
#define STEP_ERR(...) do { P("FAIL (next line)"); P(__VA_ARGS__); return 1; } while (0)

static int createWindow(const Opt& o, UINT W, UINT H, SwapState& S) {
    WNDCLASSA wc{}; wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "fghelper_wnd";
    RegisterClassA(&wc);
    S.hwnd = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOPMOST, wc.lpszClassName, "fghelper", WS_POPUP | WS_DISABLED /* never takes the keyboard focus from the game */, o.wx, o.wy, (int)W, (int)H, nullptr, nullptr, wc.hInstance, nullptr);
    if (!S.hwnd) STEP_ERR("S1 CreateWindowEx failed err=%lu", GetLastError());
    ShowWindow(S.hwnd, SW_SHOWNOACTIVATE);
    P("OK S1 window %p at %d,%d %ux%u", (void*)S.hwnd, o.wx, o.wy, W, H);
    return 0;
}
// Swapchain context (S3) and frame-generation context (S4). Returns 0 or an exit code (failure already printed).
static int createSwapFg(const Opt& o, Gpu& g, const FfxFns& fx, SwapState& S, UINT W, UINT H, DXGI_FORMAT scFmt, FfxApiSurfaceFormat bbFmt,
                        FfxApiDimensions2D maxRender, FfxApiDimensions2D display, uint32_t fgFlags, uint64_t verId, bool haveVer) {
    IDXGIFactory4* fac = nullptr; HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&fac));
    if (FAILED(hr)) STEP_ERR("S2 CreateDXGIFactory2 hr=0x%08lx", hr);
    DXGI_SWAP_CHAIN_DESC1 sd{}; sd.Width = W; sd.Height = H; sd.Format = scFmt; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = o.buffers; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    {
        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 sc1{}; sc1.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        sc1.swapchain = &S.sc; sc1.hwnd = S.hwnd; sc1.desc = &sd; sc1.fullscreenDesc = nullptr; sc1.dxgiFactory = fac; sc1.gameQueue = g.q;
        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 sv{}; sv.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12; sv.version = o.scVer;
        if (o.scVer) { sc1.header.pNext = &sv.header; P("S3 chained SwapChainVersionDX12 version=0x%x", o.scVer); } else P("S3 no swapchain version desc chained");
        ffxReturnCode_t rc = fx.create(&S.scCtx, &sc1.header, nullptr);
        P("%s S3 ffxCreateContext SwapChainForHwndDX12 rc=%u swapchain=%p ctx=%p", rc ? "FAIL" : "OK", rc, (void*)S.sc, (void*)S.scCtx);
        if (rc || !S.sc) return 1;
    }
    {
        ffxCreateContextDescFrameGeneration cd{}; cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        cd.flags = fgFlags; cd.displaySize = display; cd.maxRenderSize = maxRender; cd.backBufferFormat = bbFmt;
        ffxCreateContextDescFrameGenerationVersion vd{}; vd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION; vd.version = g_apiVersion;
        ffxCreateBackendDX12Desc bd{}; bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12; bd.device = g.dev;
        ffxOverrideVersion ov{}; ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION; ov.versionId = verId;
        cd.header.pNext = &vd.header; vd.header.pNext = &bd.header; bd.header.pNext = haveVer ? &ov.header : nullptr;
        ffxReturnCode_t rc = fx.create(&S.fgCtx, &cd.header, nullptr);
        P("%s S4 ffxCreateContext FrameGeneration rc=%u flags=0x%x version=0x%x", rc ? "FAIL" : "OK", rc, fgFlags, (unsigned)g_apiVersion);
        if (rc) return 1;
        // Which generator did AMD's loader really give us? Without AMD's model file (amdxcffx64.dll) the same call succeeds
        // on the analytic 3.1.x generator (seen 2026-12-14 in a fresh prefix). That must never pass silently as "FSR 4".
        if (g_pQuery) {
            ffxQueryGetProviderVersion pv{}; pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            ffxReturnCode_t qr = g_pQuery(&S.fgCtx, &pv.header);
            const bool trained = qr == 0 && pv.versionName && pv.versionName[0] >= '4';
            P("%s S4c generator in use rc=%u id=0x%llx name=%s -> %s", trained || o.allowAnalytic ? "OK" : "FAIL", qr, (unsigned long long)pv.versionId,
              pv.versionName ? pv.versionName : "(null)", trained ? "AMD trained model (FSR 4)" : "NOT the trained model (analytic FSR 3 generator)");
            if (!trained && !o.allowAnalytic) { P("RESULT refused: AMD's trained model is not available (amdxcffx64.dll missing?). Exit code 4. --allow-analytic runs the analytic generator instead."); return 4; }
        }
    }
    return 0;
}
static void applyPacing(const Opt& o, const FfxFns& fx, SwapState& S) {
    if (!o.pace) return;
    FfxApiSwapchainFramePacingTuning t{}; t.safetyMarginInMs = o.paceSafety; t.varianceFactor = o.paceVar; t.allowHybridSpin = false; t.hybridSpinTime = 2; t.allowWaitForSingleObjectOnFence = false;
    ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 kv{}; kv.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12;
    kv.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING; kv.ptr = &t;
    P("S4b frame pacing tuning safety=%.3f variance=%.3f rc=%u", t.safetyMarginInMs, t.varianceFactor, fx.configure(&S.scCtx, &kv.header));
}
static ffxReturnCode_t configureFg(const FfxFns& fx, SwapState& S, bool enabled, bool async, FfxApiRect2D full, uint64_t frameId, const FfxApiResource* hudless = nullptr) {
    ffxConfigureDescFrameGeneration cf{}; cf.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cf.swapChain = S.sc; cf.frameGenerationEnabled = enabled; cf.frameGenerationCallback = FgCallback; cf.frameGenerationCallbackUserContext = &S.fgCtx;
    cf.presentCallback = nullptr; cf.allowAsyncWorkloads = async; cf.onlyPresentGenerated = false; cf.generationRect = full; cf.frameID = frameId; cf.flags = 0;
    if (hudless) cf.HUDLessColor = *hudless;
    return fx.configure(&S.fgCtx, &cf.header);  // to the frame-generation context: the swapchain context answers rc=6
}
struct PrepIn { uint64_t f; ID3D12GraphicsCommandList* cl; UINT rw, rh; float jx, jy; FfxApiFloatCoords2D mvScale; float dt; bool reset; float nearZ, farZ, fov; FfxApiResource depth, mv; };
static ffxReturnCode_t prepareDispatch(ffxContext* fg, PfnFfxDispatch disp, const PrepIn& p, bool old) {
    if (!old) {
        ffxDispatchDescFrameGenerationPrepareV2 pd{}; pd.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        pd.frameID = p.f; pd.flags = 0; pd.commandList = p.cl; pd.renderSize = { p.rw, p.rh }; pd.jitterOffset = { p.jx, p.jy };
        pd.motionVectorScale = p.mvScale; pd.frameTimeDelta = p.dt; pd.reset = p.reset;
        pd.cameraNear = p.nearZ; pd.cameraFar = p.farZ; pd.cameraFovAngleVertical = p.fov; pd.viewSpaceToMetersFactor = 1.f;
        pd.depth = p.depth; pd.motionVectors = p.mv; pd.cameraUp[1] = 1; pd.cameraRight[0] = 1; pd.cameraForward[2] = 1;
        return disp(fg, &pd.header);
    }
    ffxDispatchDescFrameGenerationPrepare pd{}; pd.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
    pd.frameID = p.f; pd.flags = 0; pd.commandList = p.cl; pd.renderSize = { p.rw, p.rh }; pd.jitterOffset = { p.jx, p.jy };
    pd.motionVectorScale = p.mvScale; pd.frameTimeDelta = p.dt; pd.unused_reset = p.reset;
    pd.cameraNear = p.nearZ; pd.cameraFar = p.farZ; pd.cameraFovAngleVertical = p.fov; pd.viewSpaceToMetersFactor = 1.f;
    pd.depth = p.depth; pd.motionVectors = p.mv;
    ffxDispatchDescFrameGenerationPrepareCameraInfo ci{}; ci.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
    ci.cameraUp[1] = 1; ci.cameraRight[0] = 1; ci.cameraForward[2] = 1; pd.header.pNext = &ci.header;
    return disp(fg, &pd.header);
}
static void shutdownSwap(Gpu& g, const FfxFns& fx, SwapState& S) {
    if (g.fence->GetCompletedValue() < g.fv) { g.fence->SetEventOnCompletion(g.fv, g.ev); WaitForSingleObject(g.ev, INFINITE); }
    {
        ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 w{}; w.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
        P("S9 WaitForPresents rc=%u", fx.dispatch(&S.scCtx, &w.header));
    }
    P("S9 destroy FrameGeneration ctx rc=%u", fx.destroy(&S.fgCtx, nullptr));
    ULONG refs = S.sc->Release(); P("S9 swapchain released refs=%lu", refs);
    P("S9 destroy SwapChain ctx rc=%u", fx.destroy(&S.scCtx, nullptr));
    DestroyWindow(S.hwnd);
}

static int runSwap(const Opt& o, Gpu& g, IDXGIAdapter1* ad, int frames, uint64_t verId, bool haveVer,
                   PfnFfxCreateContext pCreate, PfnFfxDestroyContext pDestroy, PfnFfxConfigure pConfigure, PfnFfxDispatch pDispatch) {
    (void)ad; g_pDispatch = pDispatch; FfxFns fx{ pCreate, pDestroy, pConfigure, pDispatch };
    const UINT W = o.ww, H = o.wh; HRESULT hr; SwapState S;
    if (int e = createWindow(o, W, H, S)) return finish(e);
    IDXGISwapChain4*& sc = S.sc; ffxContext& fgCtx = S.fgCtx;
    auto pump = [&]() { MSG msg; while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); } };
    pump();
    if (int e = createSwapFg(o, g, fx, S, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, { W, H }, { W, H }, o.fgFlags, verId, haveVer)) return finish(e);
    applyPacing(o, fx, S);
    // resources: depth + motion vectors (constant), upload buffer for the picture
    const D3D12_RESOURCE_STATES stRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* depth = makeTex(g, W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    if (!depth) STEP_FAIL("S5 depth hr=0x%08lx", hr);
    ID3D12Resource* mv = makeTex(g, W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    if (!mv) STEP_FAIL("S5 mv hr=0x%08lx", hr);
    { std::vector<uint8_t> d((size_t)W * H * 4); float* f = (float*)d.data(); for (size_t i = 0; i < (size_t)W * H; i++) f[i] = 0.5f; upload(g, depth, d, W * 4, stRead); }
    {   // MV: sign * speed, in UV (default, scale {W,H}) or in pixels (--mv-pixels, scale {1,1})
        float v = (float)o.mvSign * (float)o.speed; if (!o.mvPixels) v /= (float)W;
        std::vector<uint8_t> d((size_t)W * H * 4); uint16_t* h = (uint16_t*)d.data(); uint16_t mx = f2h(v);
        for (size_t i = 0; i < (size_t)W * H; i++) { h[2 * i] = mx; h[2 * i + 1] = 0; }
        upload(g, mv, d, W * 4, stRead);
    }
    g.submit();
    FfxApiResource rDepth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    FfxApiResource rMv = ffxApiGetResourceDX12(mv, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    FfxApiRect2D full{ 0, 0, (int32_t)W, (int32_t)H };
    D3D12_RESOURCE_DESC bdsc{}; { ID3D12Resource* b0 = nullptr; sc->GetBuffer(0, IID_PPV_ARGS(&b0)); if (b0) { bdsc = b0->GetDesc(); b0->Release(); } }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT rows; UINT64 rbytes, total;
    g.dev->GetCopyableFootprints(&bdsc, 0, 1, 0, &fp, &rows, &rbytes, &total);
    ID3D12Resource* up = makeBuf(g, total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* upP = nullptr; D3D12_RANGE nr{ 0, 0 }; if (up) up->Map(0, &nr, (void**)&upP);
    if (!upP) STEP_FAIL("S5 upload buffer (backbuffer desc %llux%u)", (unsigned long long)bdsc.Width, bdsc.Height);
    P("OK S5 resources, upload %llu bytes, mv %s sign %d", (unsigned long long)total, o.mvPixels ? "pixels" : "uv", o.mvSign);

    // loop
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    auto now = [&]() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart / (double)fq.QuadPart; };
    const double period = 1.0 / o.fps; double tStart = now(), tPrev = tStart, tNext = tStart, tStat = tStart, loopSum = 0;
    ffxReturnCode_t lastCfg = 0xffffffff; HRESULT lastPresent = (HRESULT)0xdeadbeef; bool oldPrepare = false; int presentsOk = 0, done = 0;
    long sReal = 0, sCb = 0, sOk = 0;
    UINT64 prevFence = 0;
    auto renderFrame = [&](uint64_t f, bool log) -> bool {
        double t0 = now();
        if (prevFence && g.fence->GetCompletedValue() < prevFence) { g.fence->SetEventOnCompletion(prevFence, g.ev); WaitForSingleObject(g.ev, INFINITE); }
        g.al->Reset(); g.cl->Reset(g.al, nullptr);
        bool first = (f == 0); bool verbose = f < 3;
        // a. configure
        ffxReturnCode_t rc = configureFg(fx, S, !o.noFg, o.async, full, f);
        if (verbose || rc != lastCfg) P("%s S6a frame %llu ffxConfigure(FrameGeneration) rc=%u", rc ? "FAIL" : "OK", (unsigned long long)f, rc);
        lastCfg = rc;
        // b. picture
        {
            int shift = (int)((f * (uint64_t)o.speed)); int barX = (int)((f * (uint64_t)o.speed) % W);
            for (UINT y = 0; y < H; y++) {
                uint8_t* row = upP + (size_t)y * fp.Footprint.RowPitch;
                for (UINT x = 0; x < W; x++) {
                    int sx = (int)x - shift; bool chk = (((sx >> 5) ^ (int)(y >> 5)) & 1) != 0; uint8_t* p = row + x * 4;
                    p[0] = (uint8_t)(sx & 255); p[1] = (uint8_t)(y & 255); p[2] = chk ? 220 : 40; p[3] = 255;
                    if ((int)x >= barX && (int)x < barX + 12) p[0] = p[1] = p[2] = 255;
                }
            }
            UINT bi = sc->GetCurrentBackBufferIndex(); ID3D12Resource* bb = nullptr; sc->GetBuffer(bi, IID_PPV_ARGS(&bb));
            barrier(g, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{}; dst.pResource = bb; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
            g.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            barrier(g, bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
            bb->Release();
        }
        // c. prepare
        double dtMs = (t0 - tPrev) * 1000.0; if (first) dtMs = 1000.0 / o.fps;
        float mvs = o.mvPixels ? 1.f : 0.f;
        auto doPrepare = [&](bool old) -> ffxReturnCode_t {
            PrepIn pi{}; pi.f = f; pi.cl = g.cl; pi.rw = W; pi.rh = H; pi.jx = pi.jy = 0;
            pi.mvScale = mvs ? FfxApiFloatCoords2D{ 1.f, 1.f } : FfxApiFloatCoords2D{ (float)W, (float)H };
            pi.dt = (float)dtMs; pi.reset = first; pi.nearZ = 0.1f; pi.farZ = 1000.f; pi.fov = 1.0f; pi.depth = rDepth; pi.mv = rMv;
            return prepareDispatch(&fgCtx, pDispatch, pi, old);
        };
        rc = doPrepare(oldPrepare);
        if (rc && first && !oldPrepare) { P("WARN S6c PrepareV2 rc=%u, retrying deprecated Prepare+CameraInfo", rc); oldPrepare = true; rc = doPrepare(true); }
        if (verbose) P("%s S6c frame %llu Prepare%s rc=%u dt=%.2fms", rc ? "FAIL" : "OK", (unsigned long long)f, oldPrepare ? "(deprecated)" : "V2", rc, dtMs);
        // d. execute + present
        g.cl->Close(); ID3D12CommandList* l[] = { g.cl }; g.q->ExecuteCommandLists(1, l);
        g.q->Signal(g.fence, ++g.fv); prevFence = g.fv;
        HRESULT phr = o.vsync ? sc->Present(1, 0) : sc->Present(0, DXGI_PRESENT_ALLOW_TEARING);
        if (verbose || phr != lastPresent) P("%s S6d frame %llu Present hr=0x%08lx", FAILED(phr) ? "FAIL" : "OK", (unsigned long long)f, (unsigned long)phr);
        lastPresent = phr; if (SUCCEEDED(phr)) presentsOk++;
        loopSum += (now() - t0) * 1000.0; tPrev = t0;
        return true;
    };
    for (int f = 0; f < frames; f++) {
        pump();
        renderFrame((uint64_t)f, true); done++; sReal++;
        double t = now();
        if (t - tStat >= 1.0) {
            long cb = g_cb, ok = g_cbOk;
            P("STAT t=%.0f real=%ld/s callbacks=%ld/s fg_dispatch_ok=%ld/s present_hr=0x%08lx cfg_rc=%u", t - tStart, sReal, cb - sCb, ok - sOk, (unsigned long)lastPresent, lastCfg);
            sReal = 0; sCb = cb; sOk = ok; tStat = t;
        }
        tNext += period; double rem = tNext - now();
        if (rem < -0.25) tNext = now();
        else { if (rem > 0.002) Sleep((DWORD)((rem - 0.002) * 1000)); while (now() < tNext) {} }
    }
    // hold: keep presenting last frame
    if (o.holdMs > 0) {
        double end = now() + o.holdMs / 1000.0; uint64_t f = (uint64_t)frames;
        while (now() < end) { pump(); renderFrame(f, false); f++; Sleep(1000 / (o.fps ? o.fps : 60)); }
    }
    long cb = g_cb, ok = g_cbOk;
    P("RESULT frames=%d presents_ok=%d callbacks=%ld fg_dispatch_ok=%ld mean_loop_ms=%.3f fg=%s", done, presentsOk, cb, ok, done ? loopSum / done : 0.0, o.noFg ? "off" : "on");
    shutdownSwap(g, fx, S);
    bool ok0 = o.noFg ? (presentsOk > 0) : (ok > 0);
    return finish(ok0 ? 0 : 1);
}

// ---------------------------------------------------------------- --live mode: frames from the fgbridge shared-memory file
static double medianOf(std::vector<double>& v) { if (v.empty()) return 0; std::sort(v.begin(), v.end()); return v[v.size() / 2]; }
// A consistent copy of the header under the seqlock.
static bool readHdr(const FgbHeader* src, FgbHeader& out) {
    for (int i = 0; i < 200000; i++) {
        uint32_t s1 = src->seq; if (s1 & 1) { Sleep(0); continue; }
        MemoryBarrier(); memcpy(&out, (const void*)src, sizeof out); MemoryBarrier();
        if (src->seq == s1) { out.seq = s1; return true; }
    }
    return false;
}
static int runLive(const Opt& o, Gpu& g, int frames, uint64_t verId, bool haveVer,
                   PfnFfxCreateContext pCreate, PfnFfxDestroyContext pDestroy, PfnFfxConfigure pConfigure, PfnFfxDispatch pDispatch) {
    g_pDispatch = pDispatch; FfxFns fx{ pCreate, pDestroy, pConfigure, pDispatch };
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    auto now = [&]() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart / (double)fq.QuadPart; };
    // 1. open + map + validate (retry until --wait-s)
    HANDLE hf = INVALID_HANDLE_VALUE, hm = nullptr; const uint8_t* base = nullptr; const FgbHeader* hdr = nullptr; uint64_t fsize = 0;
    {
        double t0 = now(); std::string lastWhy;
        for (;;) {
            std::string why;
            hf = CreateFileA(o.shm.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf == INVALID_HANDLE_VALUE) why = "file does not exist (err=" + std::to_string(GetLastError()) + ")";
            else {
                LARGE_INTEGER sz{}; GetFileSizeEx(hf, &sz); fsize = (uint64_t)sz.QuadPart;
                if (fsize < sizeof(FgbHeader)) why = "file too small (" + std::to_string(fsize) + " bytes)";
                else {
                    hm = CreateFileMappingA(hf, nullptr, PAGE_READONLY, 0, 0, nullptr);
                    if (!hm) why = "CreateFileMapping err=" + std::to_string(GetLastError());
                    else {
                        base = (const uint8_t*)MapViewOfFile(hm, FILE_MAP_READ, 0, 0, 0);
                        if (!base) why = "MapViewOfFile err=" + std::to_string(GetLastError());
                        else {
                            FgbHeader h; hdr = (const FgbHeader*)base;
                            if (!readHdr(hdr, h)) why = "header never consistent";
                            else if (h.magic != FGB_MAGIC) why = "bad magic 0x" + std::to_string(h.magic);
                            else if (h.file_bytes != fsize) why = "file_bytes " + std::to_string(h.file_bytes) + " != real size " + std::to_string(fsize);
                            else if (!h.color_w || !h.color_h) why = "header has no colour size yet";
                        }
                    }
                }
            }
            if (why.empty()) break;
            if (base) { UnmapViewOfFile(base); } base = nullptr; if (hm) CloseHandle(hm); hm = nullptr; if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf); hf = INVALID_HANDLE_VALUE;
            if (why != lastWhy) { P("LIVE waiting for %s: %s", o.shm.c_str(), why.c_str()); lastWhy = why; }
            if (now() - t0 > o.waitS) { P("FAIL (next line)"); P("LIVE gave up after %.0f s: %s", o.waitS, why.c_str()); return finish(1); }
            Sleep(200);
        }
    }
    FgbHeader h0; readHdr(hdr, h0);
    P("OK L1 mapped %s, %llu bytes, gen=%u colour %ux%u vkformat=%u mv %ux%u bpp=%u depth_bpp=%u render %ux%u pid=%u",
      o.shm.c_str(), (unsigned long long)fsize, h0.gen, h0.color_w, h0.color_h, h0.color_vkformat, h0.mv_w, h0.mv_h, h0.mv_bpp, h0.depth_bpp, h0.render_w, h0.render_h, h0.bridge_pid);
    for (int s = 0; s < 2; s++) {
        bool bad = h0.color_off[s] + h0.color_bytes > fsize || h0.color_bytes < (uint64_t)h0.color_w * h0.color_h * 4;
        if (h0.mv_bytes && h0.mv_off[s] + h0.mv_bytes > fsize) bad = true;
        if (h0.depth_bytes && h0.depth_off[s] + h0.depth_bytes > fsize) bad = true;
        if (bad) { P("FAIL (next line)"); P("L1 slot %d offsets/sizes do not fit the file", s); return finish(1); }
    }
    const uint32_t gen0 = h0.gen, CW = h0.color_w, CH = h0.color_h;
    // formats
    DXGI_FORMAT scFmt = DXGI_FORMAT_R8G8B8A8_UNORM; FfxApiSurfaceFormat bbFmt = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM; const char* fmtName = "R8G8B8A8_UNORM";
    if (h0.color_vkformat == 44 || h0.color_vkformat == 50) { scFmt = DXGI_FORMAT_B8G8R8A8_UNORM; bbFmt = FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM; fmtName = "B8G8R8A8_UNORM"; }
    else if (h0.color_vkformat == 64) { scFmt = DXGI_FORMAT_R10G10B10A2_UNORM; bbFmt = FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM; fmtName = "R10G10B10A2_UNORM"; }
    if (h0.color_vkformat == 44 || h0.color_vkformat == 50 || h0.color_vkformat == 64 || h0.color_vkformat == 37) P("L2 vkformat %u -> swapchain/backBufferFormat %s", h0.color_vkformat, fmtName);
    else P("L2 vkformat %u is not known: treating the bytes as R8G8B8A8_UNORM", h0.color_vkformat);
    const bool haveMvSize = h0.mv_w && h0.mv_h;
    const UINT MW = haveMvSize ? h0.mv_w : CW, MH = haveMvSize ? h0.mv_h : CH;
    const UINT mvBpp = (h0.mv_bpp == 8) ? 8 : 4; const DXGI_FORMAT mvFmt = mvBpp == 8 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R16G16_FLOAT;
    // Two rows shorter than the game, on purpose (the copy below crops; the game's own last two rows show underneath). Xwayland
    // hands a pointer lock on Wine's InputOnly clip window to the NEWEST window that covers the clip rectangle (the game's
    // rectangle inset by 1). A same-size helper covers it, so it got the game's mouse lock, and as it never has the focus the
    // lock did nothing: the mouse left the game (found 2026-12-19). At 2 rows less it no longer covers it.
    const UINT W = o.winSet ? o.ww : CW, H = o.winSet ? o.wh : (CH > 64 ? CH - 2 : CH);
    uint32_t flags = o.fgFlags;
    if (o.depthInv) flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
    if (o.depthInf) flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
    if (o.hdr) flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
    if (o.mvJit) flags |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
    if (o.dispResMv) flags |= FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;
    P("LIVE window %ux%u at %d,%d, display %ux%u, maxRender %ux%u, create flags=0x%x", W, H, o.wx, o.wy, CW, CH, MW, MH, flags);

    HRESULT hr; SwapState S;
    if (int e = createWindow(o, W, H, S)) return finish(e);
    auto pump = [&]() { MSG msg; while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); } };
    pump();
    if (int e = createSwapFg(o, g, fx, S, W, H, scFmt, bbFmt, { MW, MH }, { W, H }, flags, verId, haveVer)) return finish(e);
    applyPacing(o, fx, S);
    // resources
    const D3D12_RESOURCE_STATES stRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* depth = makeTex(g, MW, MH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    if (!depth) STEP_FAIL("S5 depth hr=0x%08lx", hr);
    ID3D12Resource* mv = makeTex(g, MW, MH, mvFmt, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    if (!mv) STEP_FAIL("S5 mv hr=0x%08lx", hr);
    struct Up { ID3D12Resource* r = nullptr; uint8_t* p = nullptr; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT rows = 0; };
    auto mkUp = [&](ID3D12Resource* tex, Up& u) -> bool {
        D3D12_RESOURCE_DESC d = tex->GetDesc(); UINT64 rb, total;
        g.dev->GetCopyableFootprints(&d, 0, 1, 0, &u.fp, &u.rows, &rb, &total);
        u.r = makeBuf(g, total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ); if (!u.r) return false;
        D3D12_RANGE nr{ 0, 0 }; u.r->Map(0, &nr, (void**)&u.p); if (!u.p) return false;
        memset(u.p, 0, (size_t)total); return true;
    };
    D3D12_RESOURCE_DESC bdsc{}; { ID3D12Resource* b0 = nullptr; S.sc->GetBuffer(0, IID_PPV_ARGS(&b0)); if (b0) { bdsc = b0->GetDesc(); b0->Release(); } }
    Up upC, upM, upD; ID3D12Resource* bbTmp = nullptr; S.sc->GetBuffer(0, IID_PPV_ARGS(&bbTmp));
    bool upOk = bbTmp && mkUp(bbTmp, upC) && mkUp(mv, upM) && mkUp(depth, upD);
    if (bbTmp) bbTmp->Release();
    if (!upOk) STEP_FAIL("S5 upload buffers (backbuffer %llux%u)", (unsigned long long)bdsc.Width, bdsc.Height);
    // --hud-mask: HUD-less copies of the picture. Three in turn: the generator still reads one while the next frame is recorded.
    HudMask hudm; ID3D12Resource* hlTex[3] = {}; FfxApiResource hlRes[3]{}; ID3D12Resource* hlUp = nullptr; uint8_t* hlPtr = nullptr;
    const UINT HA = 128, DA = 256; const bool hud = o.hudMask && W >= HA * 2 && H >= HA * 2; const UINT hx = (CW - std::min(CW, HA)) / 2, hy = (CH - std::min(CH, HA)) / 2;
    const UINT dx = (CW - std::min(CW, DA)) / 2, dy = (CH - std::min(CH, DA)) / 2;
    if (hud) {
        for (int i = 0; i < 3; i++) {
            hlTex[i] = makeTex(g, W, H, scFmt, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr); if (!hlTex[i]) STEP_FAIL("S5 hudless hr=0x%08lx", hr);
            barrier(g, hlTex[i], D3D12_RESOURCE_STATE_COPY_DEST, stRead); hlRes[i] = ffxApiGetResourceDX12(hlTex[i], FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        }
        hlUp = makeBuf(g, (UINT64)HA * 4 * HA, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ); D3D12_RANGE nr{ 0, 0 };
        if (!hlUp || FAILED(hlUp->Map(0, &nr, (void**)&hlPtr)) || !hlPtr) STEP_FAIL("S5 hudless upload buffer%s", "");
        hudm.init(HA, HA, scFmt == DXGI_FORMAT_R10G10B10A2_UNORM);
    }
    P("S5 hud mask %s (area %ux%u at %u,%u)", hud ? "on" : "off", HA, HA, hx, hy); bool hudFound = false; int hudShown = 0, hudSaid = 0; uint64_t hudUsed = 0;
    // --hud-dump FILE: 60 pictures in a row of the middle DA x DA, every 8 s, at most 12 times (190 MB). Each: u64 frame id, then the pixels.
    FILE* dump = (!o.hudDump.empty() && CW >= DA && CH >= DA) ? fopen(o.hudDump.c_str(), "wb") : nullptr; int dumpLeft = 0, dumpBursts = 0; double dumpNext = now() + 8.0;
    if (!o.hudDump.empty()) P("S5 hud dump %s: %s", dump ? "on" : "FAILED to open", o.hudDump.c_str());
    // define the contents of mv/depth once (zeros) so frames without vectors read defined data
    {
        auto cp = [&](ID3D12Resource* tex, Up& u) {
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{}; dst.pResource = tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = u.r; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = u.fp;
            g.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr); barrier(g, tex, D3D12_RESOURCE_STATE_COPY_DEST, stRead);
        };
        cp(mv, upM); cp(depth, upD); g.submit();
    }
    FfxApiResource rDepth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    FfxApiResource rMv = ffxApiGetResourceDX12(mv, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    FfxApiRect2D full{ 0, 0, (int32_t)W, (int32_t)H };
    P("OK S5 resources: colour upload %llu B (pitch %u), mv %s %ux%u, depth R32_FLOAT, fg=%s", (unsigned long long)(upC.fp.Footprint.RowPitch * (uint64_t)upC.rows), upC.fp.Footprint.RowPitch,
      mvBpp == 8 ? "R16G16B16A16_FLOAT" : "R16G16_FLOAT", MW, MH, o.noFg ? "off" : "on");
    // is the bridge's process visible (Wine maps the host /proc to Z:\proc)?
    char procPath[64]; snprintf(procPath, sizeof procPath, "Z:\\proc\\%u", h0.bridge_pid);
    const bool pidCheck = h0.bridge_pid && GetFileAttributesA("Z:\\proc\\self") != INVALID_FILE_ATTRIBUTES && GetFileAttributesA(procPath) != INVALID_FILE_ATTRIBUTES;
    P("L3 bridge liveness check via %s: %s", procPath, pidCheck ? "enabled" : "not available");

    // loop
    const double tStart = now(); double tStat = tStart, tChk = tStart, goneSince = 0; const char* gone = nullptr;
    long real = 0, torn = 0, noMv = 0, resets = 0, presentsOk = 0, sReal = 0, sCb = 0, sOk = 0; uint64_t fid = 0, lastId = 0, prevPresentNs = 0;
    bool haveLast = false, oldPrepare = false, genChanged = false; UINT64 prevFence = 0; HRESULT lastPresent = (HRESULT)0xdeadbeef; ffxReturnCode_t lastCfg = 0xffffffff;
    std::vector<double> vCopy, vLoop, vWait;
    auto stat = [&](double t) {
        if (t - tStat < 1.0) return;
        long cb = g_cb, ok = g_cbOk;
        P("LIVE t=%.0f real=%ld/s callbacks=%ld/s fg_ok=%ld/s torn=%ld no_mv=%ld copy_ms=%.3f loop_ms=%.3f wait_ms=%.3f", t - tStart, sReal, cb - sCb, ok - sOk, torn, noMv,
          medianOf(vCopy), medianOf(vLoop), medianOf(vWait));
        if (!o.osdFile.empty()) {   // two "label: value" lines for meat3's MangoHud rows; replaced whole so a reader never sees half
            const std::string tmp = o.osdFile + ".tmp";
            if (FILE* f = fopen(tmp.c_str(), "wb")) {
                fprintf(f, "Generated fps: %ld\nShown fps: %ld\n", ok - sOk, sReal + (ok - sOk));
                fclose(f);
                MoveFileExA(tmp.c_str(), o.osdFile.c_str(), MOVEFILE_REPLACE_EXISTING);
            }
        }
        sReal = 0; sCb = cb; sOk = ok; tStat = t; vCopy.clear(); vLoop.clear(); vWait.clear();
    };
    while (!g_closed) {
        if (frames >= 0 && real >= frames) break;
        if (prevFence && g.fence->GetCompletedValue() < prevFence) { g.fence->SetEventOnCompletion(prevFence, g.ev); WaitForSingleObject(g.ev, INFINITE); }
        // a. wait for a new frame_id
        const double tw0 = now(); FgbHeader h; bool stop = false;
        for (;;) {
            if (readHdr(hdr, h)) {
                if (h.gen != gen0) { P("LIVE gen changed %u -> %u: exiting with code 3 so that the wrapper restarts the helper", gen0, h.gen); genChanged = true; stop = true; break; }
                if (!haveLast || h.frame_id != lastId) break;
            }
            double t = now();
            if (t - tChk >= 0.25) {
                tChk = t; pump(); stat(t);
                if (g_closed) { gone = "window closed"; stop = true; break; }
                {   // The bridge replaces the file (rename) when the game's buffers change; this mapping then shows the old file
                    // for ever (seen 2026-12-14: attached to the first file, the one before motion vectors arrived). Read the
                    // header through the path again: another gen, size or bridge, or frames advancing there but not here,
                    // means this mapping is stale.
                    HANDLE fh = CreateFileA(o.shm.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
                    if (fh != INVALID_HANDLE_VALUE) {
                        FgbHeader fr{}; DWORD got = 0;
                        if (ReadFile(fh, &fr, sizeof fr, &got, nullptr) && got == sizeof fr && fr.magic == FGB_MAGIC && !(fr.seq & 1u)) {
                            const bool other = fr.gen != gen0 || fr.file_bytes != h0.file_bytes || fr.bridge_pid != h0.bridge_pid;
                            const bool ahead = haveLast && fr.frame_id > lastId + 8;
                            if (other || ahead) {
                                P("LIVE the file was replaced (gen %u -> %u, frame %llu here, %llu there): exiting with code 3 so that the wrapper restarts the helper",
                                  gen0, fr.gen, (unsigned long long)lastId, (unsigned long long)fr.frame_id);
                                CloseHandle(fh); genChanged = true; stop = true; break;
                            }
                        }
                        CloseHandle(fh);
                    }
                }
                const char* why = nullptr;
                if (GetFileAttributesA(o.shm.c_str()) == INVALID_FILE_ATTRIBUTES) why = "file disappeared";
                else if (pidCheck && GetFileAttributesA(procPath) == INVALID_FILE_ATTRIBUTES) why = "bridge process gone";
                if (!why) goneSince = 0;
                else { if (goneSince == 0) goneSince = t; if (t - goneSince >= 3.0) { gone = why; stop = true; break; } }
            }
            Sleep(0);
        }
        if (stop) break;
        const double tDet = now(); vWait.push_back((tDet - tw0) * 1000.0);
        goneSince = 0;
        if (h.color_w != CW || h.color_h != CH || h.mv_w != h0.mv_w || h.mv_h != h0.mv_h || h.mv_bpp != h0.mv_bpp) {
            P("LIVE sizes changed without a new gen (colour %ux%u mv %ux%u bpp %u): exiting with code 3", h.color_w, h.color_h, h.mv_w, h.mv_h, h.mv_bpp); genChanged = true; break;
        }
        const int slot = h.slot & 1;
        const bool hasMv = (h.flags & FGB_FLAG_MV) && h.mv_bytes && haveMvSize;
        const bool hasDepth = (h.flags & FGB_FLAG_DEPTH) && h.depth_bytes && haveMvSize;
        // b. copy the slot's bytes into the upload buffers
        {
            const uint32_t cp = upC.fp.Footprint.RowPitch; const UINT rows = std::min<UINT>(bdsc.Height, CH); const size_t rb = (size_t)std::min<UINT>((UINT)bdsc.Width, CW) * 4;
            const uint8_t* src = base + h.color_off[slot];
            if (rb == cp && CW * 4 == cp) memcpy(upC.p, src, (size_t)rows * cp);
            else for (UINT y = 0; y < rows; y++) memcpy(upC.p + (size_t)y * cp, src + (size_t)y * CW * 4, rb);
            if (dump) {
                if (!dumpLeft && dumpBursts < 12 && now() >= dumpNext) { dumpLeft = 60; dumpBursts++; dumpNext = now() + 8.0; }
                if (dumpLeft) {
                    const uint64_t id = h.frame_id; fwrite(&id, 8, 1, dump);
                    for (UINT y = 0; y < DA; y++) fwrite(src + ((size_t)(dy + y) * CW + dx) * 4, 4, DA, dump);
                    if (--dumpLeft == 0) fflush(dump);
                }
            }
            if (hud) {
                hudFound = hudm.update(src + ((size_t)hy * CW + hx) * 4, (size_t)CW * 4);
                if (hudFound) memcpy(hlPtr, hudm.out.data(), (size_t)HA * HA * 4);
                hudUsed += hudFound; if (hudFound != (hudShown > 0)) { hudShown = hudFound ? hudm.masked : 0; if (++hudSaid <= 40) P("LIVE hud mask %s: %d pixels, fit %d, presence %.2f", hudFound ? "in use" : "not in use", hudm.masked, hudm.fits, hudm.presence); }
            }
            if (hasMv) {
                const size_t srb = (size_t)MW * mvBpp; const uint32_t mp = upM.fp.Footprint.RowPitch; const uint8_t* ms = base + h.mv_off[slot];
                if (srb == mp) memcpy(upM.p, ms, srb * MH); else for (UINT y = 0; y < MH; y++) memcpy(upM.p + (size_t)y * mp, ms + y * srb, srb);
            }
            if (hasDepth) {
                const size_t srb = (size_t)MW * 4; const uint32_t dp = upD.fp.Footprint.RowPitch; const uint8_t* ds = base + h.depth_off[slot];
                if (srb == dp) memcpy(upD.p, ds, srb * MH); else for (UINT y = 0; y < MH; y++) memcpy(upD.p + (size_t)y * dp, ds + y * srb, srb);
            }
        }
        const double tCopied = now(); vCopy.push_back((tCopied - tDet) * 1000.0);
        FgbHeader h2;
        if (readHdr(hdr, h2) && h2.frame_id >= h.frame_id + 2) {
            torn++; lastId = h.frame_id; haveLast = true; continue;  // slot overwritten under the copy: drop this frame
        }
        lastId = h.frame_id; haveLast = true;
        // c. configure
        const bool first = (fid == 0);
        g.al->Reset(); g.cl->Reset(g.al, nullptr);
        ffxReturnCode_t rc = configureFg(fx, S, !o.noFg, o.async, full, fid, hud ? &hlRes[fid % 3] : nullptr);
        if (fid < 3 || rc != lastCfg) P("%s L4 frame %llu ffxConfigure(FrameGeneration) rc=%u", rc ? "FAIL" : "OK", (unsigned long long)fid, rc);
        lastCfg = rc;
        // d. copies + prepare
        {
            UINT bi = S.sc->GetCurrentBackBufferIndex(); ID3D12Resource* bb = nullptr; S.sc->GetBuffer(bi, IID_PPV_ARGS(&bb));
            barrier(g, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{}; dst.pResource = bb; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = upC.r; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = upC.fp;
            g.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            if (hud) {
                ID3D12Resource* t = hlTex[fid % 3]; barrier(g, t, stRead, D3D12_RESOURCE_STATE_COPY_DEST);
                dst.pResource = t; g.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                if (hudFound) {
                    D3D12_TEXTURE_COPY_LOCATION s3{}; s3.pResource = hlUp; s3.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    s3.PlacedFootprint.Footprint = { upC.fp.Footprint.Format, HA, HA, 1, HA * 4 }; g.cl->CopyTextureRegion(&dst, hx, hy, 0, &s3, nullptr);
                }
                barrier(g, t, D3D12_RESOURCE_STATE_COPY_DEST, stRead);
            }
            barrier(g, bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
            bb->Release();
            auto tex = [&](ID3D12Resource* t, Up& u) {
                barrier(g, t, stRead, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION d2{}, s2{}; d2.pResource = t; d2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                s2.pResource = u.r; s2.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; s2.PlacedFootprint = u.fp;
                g.cl->CopyTextureRegion(&d2, 0, 0, 0, &s2, nullptr); barrier(g, t, D3D12_RESOURCE_STATE_COPY_DEST, stRead);
            };
            if (hasMv) tex(mv, upM);
            if (hasDepth) tex(depth, upD);
        }
        double dt = 16.6; bool gap = false;
        if (prevPresentNs) {
            double d = h.present_ns > prevPresentNs ? (double)(h.present_ns - prevPresentNs) / 1e6 : 1.0;
            gap = d > 250.0; dt = std::min(100.0, std::max(1.0, d));
        }
        prevPresentNs = h.present_ns;
        if (!hasMv) noMv++;
        const bool reset = first || gap || !hasMv; if (reset && !first) resets++;
        PrepIn pi{}; pi.f = fid; pi.cl = g.cl;
        pi.rw = h.render_w ? h.render_w : MW; pi.rh = h.render_h ? h.render_h : MH; pi.jx = h.jitter_x; pi.jy = h.jitter_y;
        pi.mvScale = (h.mv_scale_x == 0.f && h.mv_scale_y == 0.f) ? FfxApiFloatCoords2D{ 1.f, 1.f } : FfxApiFloatCoords2D{ h.mv_scale_x, h.mv_scale_y };
        pi.dt = (float)dt; pi.reset = reset; pi.nearZ = o.nearZ; pi.farZ = o.farZ; pi.fov = o.fov; pi.depth = rDepth; pi.mv = rMv;
        rc = prepareDispatch(&S.fgCtx, pDispatch, pi, oldPrepare);
        if (rc && first && !oldPrepare) { P("WARN L5 PrepareV2 rc=%u, retrying deprecated Prepare+CameraInfo", rc); oldPrepare = true; rc = prepareDispatch(&S.fgCtx, pDispatch, pi, true); }
        if (fid < 3 || rc) P("%s L5 frame %llu Prepare%s rc=%u dt=%.2fms reset=%d mv=%d depth=%d render %ux%u", rc ? "FAIL" : "OK", (unsigned long long)fid, oldPrepare ? "(deprecated)" : "V2", rc, dt, (int)reset, (int)hasMv, (int)hasDepth, pi.rw, pi.rh);
        // e. execute + present
        g.cl->Close(); ID3D12CommandList* l[] = { g.cl }; g.q->ExecuteCommandLists(1, l);
        g.q->Signal(g.fence, ++g.fv); prevFence = g.fv;
        HRESULT phr = o.vsync ? S.sc->Present(1, 0) : S.sc->Present(0, DXGI_PRESENT_ALLOW_TEARING);
        if (fid < 3 || phr != lastPresent) P("%s L6 frame %llu Present hr=0x%08lx", FAILED(phr) ? "FAIL" : "OK", (unsigned long long)fid, (unsigned long)phr);
        lastPresent = phr; if (SUCCEEDED(phr)) presentsOk++;
        fid++; real++; sReal++;
        const double tEnd = now(); vLoop.push_back((tEnd - tDet) * 1000.0);
        pump(); stat(tEnd);
    }
    long cb = g_cb, ok = g_cbOk;
    if (!o.osdFile.empty()) DeleteFileA(o.osdFile.c_str());   // no stale numbers on the OSD after frame generation has stopped
    if (hud) P("RESULT hud mask used on %llu frames", (unsigned long long)hudUsed);
    P("RESULT real=%ld presents_ok=%ld callbacks=%ld fg_dispatch_ok=%ld torn=%ld no_mv=%ld resets=%ld fg=%s stop=%s flags=0x%x", real, presentsOk, cb, ok, torn, noMv, resets, o.noFg ? "off" : "on",
      genChanged ? "gen-change" : gone ? gone : (g_closed ? "window closed" : "frames reached"), flags);
    shutdownSwap(g, fx, S);
    UnmapViewOfFile(base); CloseHandle(hm); CloseHandle(hf);
    if (genChanged) return finish(3);
    return finish((o.noFg ? presentsOk > 0 : ok > 0) ? 0 : 1);
}

int main(int argc, char** argv) {
    Opt O; int adapterIdx = 0, frames = 60; UINT W = 2560, H = 1440; uint64_t verId = 0; bool haveVer = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--adapter" && i + 1 < argc) adapterIdx = atoi(argv[++i]);
        else if (a == "--frames" && i + 1 < argc) frames = atoi(argv[++i]);
        else if (a == "--size" && i + 1 < argc) { if (sscanf(argv[++i], "%ux%u", &W, &H) != 2) { P("bad --size"); return 1; } }
        else if (a == "--version-id" && i + 1 < argc) { verId = strtoull(argv[++i], nullptr, 16); haveVer = true; }
        else if (a == "--api-version" && i + 1 < argc) { unsigned x = 4, y = 0, z = 1; sscanf(argv[++i], "%u.%u.%u", &x, &y, &z); g_apiVersion = FFX_FRAMEGENERATION_MAKE_VERSION(x, y, z); }
        else if (a == "--swapchain") O.swap = true;
        else if (a == "--live") { O.live = O.swap = true; }
        else if (a == "--wait-s" && i + 1 < argc) O.waitS = atof(argv[++i]);
        else if (a == "--shm" && i + 1 < argc) O.shm = argv[++i];
        else if (a == "--osd-file" && i + 1 < argc) O.osdFile = argv[++i];
        else if (a == "--near" && i + 1 < argc) O.nearZ = (float)atof(argv[++i]);
        else if (a == "--far" && i + 1 < argc) O.farZ = (float)atof(argv[++i]);
        else if (a == "--fov" && i + 1 < argc) O.fov = (float)atof(argv[++i]);
        else if (a == "--depth-inverted") O.depthInv = true;
        else if (a == "--depth-infinite") O.depthInf = true;
        else if (a == "--hud-dump" && i + 1 < argc) O.hudDump = argv[++i];   // live: record the middle of the screen for work on hudmask.h
        else if (a == "--hud-mask") O.hudMask = true;   // live: keep a fixed crosshair out of the generated motion (hudmask.h)
        else if (a == "--hdr") O.hdr = true;
        else if (a == "--mv-jittered") O.mvJit = true;
        else if (a == "--display-res-mv") O.dispResMv = true;
        else if (a == "--no-fg") O.noFg = true;
        else if (a == "--allow-analytic") O.allowAnalytic = true;
        else if (a == "--async") O.async = true;
        else if (a == "--vsync") O.vsync = true;
        else if (a == "--mv-pixels") O.mvPixels = true;
        else if (a == "--mv-sign" && i + 1 < argc) O.mvSign = atoi(argv[++i]) < 0 ? -1 : 1;
        else if (a == "--buffers" && i + 1 < argc) O.buffers = atoi(argv[++i]);
        else if (a == "--speed" && i + 1 < argc) O.speed = atoi(argv[++i]);
        else if (a == "--fps" && i + 1 < argc) O.fps = std::max(1, atoi(argv[++i]));
        else if (a == "--hold-ms" && i + 1 < argc) O.holdMs = atoi(argv[++i]);
        else if (a == "--fg-flags" && i + 1 < argc) O.fgFlags = (uint32_t)strtoul(argv[++i], nullptr, 16);
        else if (a == "--window" && i + 1 < argc) { int n = sscanf(argv[++i], "%d,%d,%ux%u", &O.wx, &O.wy, &O.ww, &O.wh); if (n != 4 && n != 2) { P("bad --window X,Y[,WxH]"); return 1; } O.winSet = (n == 4); O.posSet = true; }
        else if (a == "--pace" && i + 1 < argc) { if (sscanf(argv[++i], "%f,%f", &O.paceSafety, &O.paceVar) != 2) { P("bad --pace safety,variance"); return 1; } O.pace = true; }
        else if (a == "--sc-api-version" && i + 1 < argc) { unsigned x = 4, y = 0, z = 0; sscanf(argv[++i], "%u.%u.%u", &x, &y, &z); O.scVer = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_MAKE_VERSION(x, y, z); }
        else { P("usage: fghelper [--adapter N] [--size WxH] [--frames N] [--version-id HEX] [--api-version a.b.c] | --swapchain|--live [--window X,Y,WxH] [--speed N] [--fps F] [--buffers N] [--no-fg] [--async] [--vsync] [--fg-flags HEX] [--mv-sign -1|1] [--mv-pixels] [--sc-api-version a.b.c] [--pace s,v] [--hold-ms N] | --live [--shm PATH] [--wait-s N] [--depth-inverted] [--depth-infinite] [--hdr] [--mv-jittered] [--display-res-mv] [--near F] [--far F] [--fov F]"); return 1; }
    }
    // 1. adapters + device
    IDXGIFactory1* fac = nullptr; HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    if (FAILED(hr)) STEP_FAIL("1 CreateDXGIFactory1 hr=0x%08lx", hr);
    IDXGIAdapter1* ad = nullptr;
    for (UINT i = 0;; i++) {
        IDXGIAdapter1* a = nullptr; if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d);
        P("ADAPTER %u: %ls vendor=0x%04x device=0x%04x vram=%llu MB flags=0x%x", i, d.Description, d.VendorId, d.DeviceId, (unsigned long long)(d.DedicatedVideoMemory >> 20), d.Flags);
        if ((int)i == adapterIdx) ad = a; else a->Release();
    }
    if (!ad) STEP_FAIL("1 adapter %d not found", adapterIdx);
    Gpu g;
    hr = D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.dev));
    if (FAILED(hr)) STEP_FAIL("1 D3D12CreateDevice hr=0x%08lx", hr);
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = g.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.q));
    if (SUCCEEDED(hr)) hr = g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.al));
    if (SUCCEEDED(hr)) hr = g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.al, nullptr, IID_PPV_ARGS(&g.cl));
    if (SUCCEEDED(hr)) hr = g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
    g.ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(hr)) STEP_FAIL("1 queue/allocator/list/fence hr=0x%08lx", hr);
    P("OK 1 D3D12 device on adapter %d (FL 12_0), queue, list, fence", adapterIdx);

    // 2. load AMD library
    const char* names[] = { "amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_dx12.dll" };
    HMODULE m = nullptr; const char* loaded = nullptr;
    for (auto n : names) { m = LoadLibraryA(n); if (m) { loaded = n; break; } P("  LoadLibrary %s failed, GetLastError=%lu", n, GetLastError()); }
    if (!m) STEP_FAIL("2 no AMD FidelityFX DLL could be loaded");
    auto pCreate = (PfnFfxCreateContext)GetProcAddress(m, "ffxCreateContext");
    auto pDestroy = (PfnFfxDestroyContext)GetProcAddress(m, "ffxDestroyContext");
    auto pConfigure = (PfnFfxConfigure)GetProcAddress(m, "ffxConfigure");
    auto pQuery = (PfnFfxQuery)GetProcAddress(m, "ffxQuery"); g_pQuery = pQuery;
    auto pDispatch = (PfnFfxDispatch)GetProcAddress(m, "ffxDispatch");
    if (!pCreate || !pDestroy || !pConfigure || !pQuery || !pDispatch)
        STEP_FAIL("2 loaded %s but missing exports (create=%p destroy=%p configure=%p query=%p dispatch=%p)", loaded, (void*)pCreate, (void*)pDestroy, (void*)pConfigure, (void*)pQuery, (void*)pDispatch);
    P("OK 2 loaded %s", loaded);

    // global debug message hook (effectId 0 = all; level verbose)
    {
        ffxConfigureDescGlobalDebug gd{}; gd.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
        gd.effectId = 0; gd.fpMessage = FfxMsg; gd.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE;
        ffxReturnCode_t rc = pConfigure(nullptr, &gd.header);
        P("%s 2b ffxConfigure GlobalDebug rc=%u", rc == 0 ? "OK" : "WARN", rc);
    }

    // 3. versions
    {
        uint64_t cnt = 0;
        ffxQueryDescGetVersions qv{}; qv.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION; qv.device = g.dev; qv.outputCount = &cnt;
        ffxReturnCode_t rc = pQuery(nullptr, &qv.header);
        if (rc != 0) P("FAIL 3 ffxQuery GetVersions(count) rc=%u", rc);
        else {
            P("OK 3a version count=%llu", (unsigned long long)cnt);
            if (cnt > 0 && cnt < 64) {
                std::vector<uint64_t> ids(cnt); std::vector<const char*> nm(cnt, nullptr); uint64_t c2 = cnt;
                qv.outputCount = &c2; qv.versionIds = ids.data(); qv.versionNames = nm.data();
                rc = pQuery(nullptr, &qv.header);
                if (rc != 0) P("FAIL 3 ffxQuery GetVersions(list) rc=%u", rc);
                else { for (uint64_t i = 0; i < c2; i++) P("VERSION %llu id=0x%llx name=%s", (unsigned long long)i, (unsigned long long)ids[i], nm[i] ? nm[i] : "(null)"); P("OK 3b listed %llu", (unsigned long long)c2); }
            }
        }
    }

    if (O.live) {
        int lf = -1; for (int i = 1; i + 1 < argc; i++) if (std::string(argv[i]) == "--frames") lf = atoi(argv[i + 1]);
        return runLive(O, g, lf, verId, haveVer, pCreate, pDestroy, pConfigure, pDispatch);
    }
    if (O.swap) {
        if (frames == 60) frames = 300;
        for (int i = 1; i < argc; i++) if (std::string(argv[i]) == "--frames") frames = atoi(argv[i + 1]);
        return runSwap(O, g, ad, frames, verId, haveVer, pCreate, pDestroy, pConfigure, pDispatch);
    }
    // 4. create context
    ffxContext ctx = nullptr;
    {
        ffxCreateContextDescFrameGeneration cd{}; cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        cd.flags = 0; cd.displaySize = { W, H }; cd.maxRenderSize = { W, H }; cd.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
        ffxCreateContextDescFrameGenerationVersion vd{}; vd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION; vd.version = g_apiVersion;
        ffxCreateBackendDX12Desc bd{}; bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12; bd.device = g.dev;
        ffxOverrideVersion ov{}; ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION; ov.versionId = verId;
        cd.header.pNext = &vd.header; vd.header.pNext = &bd.header; bd.header.pNext = haveVer ? &ov.header : nullptr;
        ffxReturnCode_t rc = pCreate(&ctx, &cd.header, nullptr);
        if (rc != 0) STEP_FAIL("4 ffxCreateContext FrameGeneration rc=%u (version-id %s)", rc, haveVer ? "forced" : "default");
        P("OK 4 ffxCreateContext rc=0 version=0x%x%s", (unsigned)g_apiVersion, haveVer ? " (override chained)" : "");
        ffxQueryGetProviderVersion pv{}; pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        rc = pQuery(&ctx, &pv.header);
        P("%s 4b provider in use rc=%u id=0x%llx name=%s", rc == 0 ? "OK" : "WARN", rc, (unsigned long long)pv.versionId, pv.versionName ? pv.versionName : "(null)");
    }

    // 5. resources
    const D3D12_RESOURCE_STATES stRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ID3D12Resource *col[2], *out, *depth, *mv;
    col[0] = makeTex(g, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    if (!col[0]) STEP_FAIL("5 colour0 hr=0x%08lx", hr);
    col[1] = makeTex(g, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    if (!col[1]) STEP_FAIL("5 colour1 hr=0x%08lx", hr);
    out = makeTex(g, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &hr);
    if (!out) STEP_FAIL("5 output hr=0x%08lx", hr);
    depth = makeTex(g, W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    if (!depth) STEP_FAIL("5 depth hr=0x%08lx", hr);
    mv = makeTex(g, W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &hr);
    if (!mv) STEP_FAIL("5 motion vectors hr=0x%08lx", hr);
    const int SHIFT = 16;
    for (int k = 0; k < 2; k++) {
        std::vector<uint8_t> px((size_t)W * H * 4);
        for (UINT y = 0; y < H; y++) for (UINT x = 0; x < W; x++) {
            int sx = (int)x - k * SHIFT; uint8_t* p = &px[((size_t)y * W + x) * 4];
            bool chk = (((sx >> 5) ^ (y >> 5)) & 1) != 0;
            p[0] = (uint8_t)(sx & 255); p[1] = (uint8_t)(y & 255); p[2] = chk ? 220 : 40; p[3] = 255;
        }
        upload(g, col[k], px, W * 4, stRead);
    }
    { std::vector<uint8_t> d((size_t)W * H * 4); float* f = (float*)d.data(); for (size_t i = 0; i < (size_t)W * H; i++) f[i] = 0.5f; upload(g, depth, d, W * 4, stRead); }
    {   // content moves +SHIFT px in x; MV (UV space) points back to previous position
        std::vector<uint8_t> d((size_t)W * H * 4); uint16_t* h = (uint16_t*)d.data(); uint16_t mx = f2h(-(float)SHIFT / (float)W);
        for (size_t i = 0; i < (size_t)W * H; i++) { h[2 * i] = mx; h[2 * i + 1] = 0; }
        upload(g, mv, d, W * 4, stRead);
    }
    g.submit();
    P("OK 5 resources created and filled (%ux%u, shift %d px)", W, H, SHIFT);

    FfxApiResource rCol[2] = { ffxApiGetResourceDX12(col[0], FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ), ffxApiGetResourceDX12(col[1], FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ) };
    FfxApiResource rOut = ffxApiGetResourceDX12(out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    FfxApiResource rDepth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    FfxApiResource rMv = ffxApiGetResourceDX12(mv, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    FfxApiRect2D full{ 0, 0, (int32_t)W, (int32_t)H };

    // 6. loop
    std::vector<double> ms; int okFrames = 0; bool oldPrepare = false; int exitCode = 0;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    for (int f = 0; f < frames; f++) {
        LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
        uint64_t fid = (uint64_t)f + 1; bool first = (f == 0); bool verbose = f < 3;
        ffxConfigureDescFrameGeneration cf{}; cf.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        cf.swapChain = nullptr; cf.frameGenerationEnabled = true; cf.allowAsyncWorkloads = false; cf.flags = 0;
        cf.generationRect = full; cf.frameID = fid;
        ffxReturnCode_t rc = pConfigure(&ctx, &cf.header);
        if (verbose) P("%s 6a frame %d ffxConfigure rc=%u", rc ? "FAIL" : "OK", f, rc);
        // Without AMD's own swapchain the library answers the configure call with a runtime error (rc=3). The dispatch
        // below carries everything it needs itself, so this is noted once and the loop goes on.
        if (rc && f == 0) P("WARN 6a ffxConfigure rc=%u without a swapchain: continuing to dispatch", rc);

        auto doPrepare = [&](bool old) -> ffxReturnCode_t {
            if (!old) {
                ffxDispatchDescFrameGenerationPrepareV2 pd{}; pd.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
                pd.frameID = fid; pd.flags = 0; pd.commandList = g.cl; pd.renderSize = { W, H }; pd.jitterOffset = { 0, 0 };
                pd.motionVectorScale = { (float)W, (float)H }; pd.frameTimeDelta = 16.6f; pd.reset = first;
                pd.cameraNear = 0.1f; pd.cameraFar = 1000.f; pd.cameraFovAngleVertical = 1.0f; pd.viewSpaceToMetersFactor = 1.f;
                pd.depth = rDepth; pd.motionVectors = rMv; pd.cameraUp[1] = 1; pd.cameraRight[0] = 1; pd.cameraForward[2] = 1;
                return pDispatch(&ctx, &pd.header);
            }
            ffxDispatchDescFrameGenerationPrepare pd{}; pd.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
            pd.frameID = fid; pd.flags = 0; pd.commandList = g.cl; pd.renderSize = { W, H }; pd.jitterOffset = { 0, 0 };
            pd.motionVectorScale = { (float)W, (float)H }; pd.frameTimeDelta = 16.6f; pd.unused_reset = first;
            pd.cameraNear = 0.1f; pd.cameraFar = 1000.f; pd.cameraFovAngleVertical = 1.0f; pd.viewSpaceToMetersFactor = 1.f;
            pd.depth = rDepth; pd.motionVectors = rMv;
            ffxDispatchDescFrameGenerationPrepareCameraInfo ci{}; ci.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
            ci.cameraUp[1] = 1; ci.cameraRight[0] = 1; ci.cameraForward[2] = 1; pd.header.pNext = &ci.header;
            return pDispatch(&ctx, &pd.header);
        };
        rc = doPrepare(oldPrepare);
        if (rc && first && !oldPrepare) {
            P("WARN 6b frame 0 PrepareV2 rc=%u, retrying with deprecated Prepare+CameraInfo", rc);
            oldPrepare = true; rc = doPrepare(true);
        }
        if (verbose) P("%s 6b frame %d ffxDispatch Prepare%s rc=%u", rc ? "FAIL" : "OK", f, oldPrepare ? "(deprecated)" : "V2", rc);
        if (rc) { P("FAIL 6b stop at frame %d rc=%u", f, rc); exitCode = 1; break; }

        ffxDispatchDescFrameGeneration dd{}; dd.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        dd.commandList = g.cl; dd.presentColor = rCol[f & 1]; dd.outputs[0] = rOut; dd.numGeneratedFrames = 1; dd.reset = first;
        dd.backbufferTransferFunction = 0; dd.minMaxLuminance[0] = 0; dd.minMaxLuminance[1] = 1000; dd.generationRect = full; dd.frameID = fid;
        rc = pDispatch(&ctx, &dd.header);
        if (verbose) P("%s 6c frame %d ffxDispatch FrameGeneration rc=%u", rc ? "FAIL" : "OK", f, rc);
        if (rc) { P("FAIL 6c stop at frame %d rc=%u", f, rc); exitCode = 1; break; }

        g.submit(); QueryPerformanceCounter(&t1);
        double t = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
        if (f >= 4) ms.push_back(t);
        okFrames++;
        if (verbose) P("OK 6d frame %d executed+waited %.3f ms", f, t);
    }

    // 7. summary
    std::sort(ms.begin(), ms.end());
    double med = ms.empty() ? 0 : ms[ms.size() / 2], p95 = ms.empty() ? 0 : ms[std::min(ms.size() - 1, (size_t)(ms.size() * 0.95))], mn = ms.empty() ? 0 : ms[0];
    P("RESULT frames=%d median_ms=%.3f p95_ms=%.3f min_ms=%.3f", okFrames, med, p95, mn);
    if (okFrames > 0) {
        D3D12_RESOURCE_DESC od = out->GetDesc(); D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT rows; UINT64 rb, total;
        g.dev->GetCopyableFootprints(&od, 0, 1, 0, &fp, &rows, &rb, &total);
        ID3D12Resource* rbk = makeBuf(g, total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        barrier(g, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{}; dst.pResource = rbk; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
        src.pResource = out; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        g.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        g.submit();
        uint8_t* p; D3D12_RANGE rr{ 0, (SIZE_T)total }; rbk->Map(0, &rr, (void**)&p);
        UINT cx = W / 2 - 2, cy = H / 2 - 2; bool nz = false;
        for (UINT y = 0; y < 4; y++) {
            std::string line;
            for (UINT x = 0; x < 4; x++) {
                const uint8_t* q = p + (size_t)(cy + y) * fp.Footprint.RowPitch + (size_t)(cx + x) * 4;
                char b[48]; snprintf(b, sizeof b, "(%3u,%3u,%3u,%3u) ", q[0], q[1], q[2], q[3]); line += b;
                if (q[0] | q[1] | q[2] | q[3]) nz = true;
            }
            P("PIXELS row %u: %s", y, line.c_str());
        }
        rbk->Unmap(0, nullptr);
        P("%s 7 output centre 4x4 %s", nz ? "OK" : "WARN", nz ? "non-zero" : "ALL ZERO");
        barrier(g, out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); g.submit();
    }
    ffxReturnCode_t rc = pDestroy(&ctx, nullptr);
    P("%s 7 ffxDestroyContext rc=%u", rc ? "FAIL" : "OK", rc);
    if (okFrames != frames) exitCode = 1;
    return finish(exitCode);
}
