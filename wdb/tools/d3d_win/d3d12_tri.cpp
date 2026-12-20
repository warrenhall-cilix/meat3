// d3d12_tri: a small Direct3D 12 "game" for Wine / Proton's own vkd3d-proton on a real driver (scripts/run_translate_hw.sh),
// with a real inter-frame dependency. One root signature (root CBV b0 + a one-SRV descriptor table t0) and two pipeline
// states from dxvk_tri's DXBC (../dxvk_tri/shaders.h: a quad from SV_VertexID; pixel = cb.color * t0.Load(0,0)).
// Per frame, after waiting at the top of the frame on the fence of the frame that last used this allocator:
//   1. the per-frame constants go into a persistently mapped upload heap (a ring, one 256-byte slot per pass and frame
//      in flight); an upload-heap vertex buffer is bound too (the shaders build the quad from SV_VertexID: bound, not read);
//   2. scene pass into an offscreen target S: clear to the frame colour, draw the rotating centre quad whose colour is
//      quad_color(f) * HISTORY(0,0), HISTORY being what the previous frame left in the history target H;
//   3. history pass (--history on): H += (1, 2, 3, 0) / 255 by an additive-blend draw (a 1x1 white texture as t0),
//      after clearing H to (0, 0, 0, 1) every 64th frame: H after frame f = (m, 2m, 3m, 255) / 255 with m = f % 64 + 1;
//   4. S is copied to the swap chain back buffer, Present, Signal;
//   5. every --readback N frames: S is copied to a readback heap, the program waits for it and checks px0 and the centre
//      against its own expectation (D3D12_TRI readback lines; a mismatch fails the run).
// --history off: t0 is the white texture, H is never drawn (the scene is then dxvk_tri's, frame by frame independent).
// No CRT, no SDK: see win_min.h.
//
//   d3d12_tri.exe [--frames N] [--size PX] [--interval 0|1] [--history on|off (1|0)] [--readback N] [--leak 1]
//
// --leak 1: after the result line, end the process without releasing anything (as d3d11_tri --leak 1).
// Output: D3D12_TRI config ..., AFR_EXPECT scenario=d3d12_tri frame=<f> px0=<rgba> pxc=<rgba> per frame,
//         D3D12_TRI result=pass|fail frames=<n> ms=<n> readbacks=<n> reason=<r>. Exit 0 pass, 1 mismatch, 2 setup error.
#include "win_min.h"
#include "../dxvk_tri/shaders.h"

namespace {

const int kBuffers = 3;       // swap chain images = frames in flight + 1
const int kHist = 16;         // history target size
const UINT kCbSlot = 256;     // constant buffer alignment
const int kResetPeriod = 64;  // history cleared every 64th frame (3 * 64 < 256: no saturation)

struct Cb {
    float color[4];
    float xform[4];  // angle, scale, offset x, offset y
};

void clear_rgba(int f, BYTE out[4]) {
    out[0] = static_cast<BYTE>((f * 37 + 11) & 255);
    out[1] = static_cast<BYTE>((f * 91 + 3) & 255);
    out[2] = static_cast<BYTE>((f * 53 + 200) & 255);
    out[3] = 255;
}

void quad_color(int f, BYTE out[4]) {
    out[0] = (f % 2) ? 1 : 0;
    out[1] = (f % 3) ? 1 : 0;
    out[2] = 1;
    out[3] = 1;
}

// The history target's content once frame f has run (f = -1: the initial clear).
void history_after(int f, BYTE out[4]) {
    const int m = f < 0 ? 0 : f % kResetPeriod + 1;
    out[0] = static_cast<BYTE>(m);
    out[1] = static_cast<BYTE>(2 * m);
    out[2] = static_cast<BYTE>(3 * m);
    out[3] = 255;
}

// The centre pixel of frame f: quad_color(f) * (history after f - 1, or white).
void centre_rgba(int f, bool history, BYTE out[4]) {
    BYTE q[4], h[4] = {255, 255, 255, 255};
    quad_color(f, q);
    if (history) history_after(f - 1, h);
    for (int i = 0; i < 4; ++i) out[i] = q[i] ? h[i] : 0;
}

int fail(const char* what, HRESULT hr) {
    wm::out("D3D12_TRI result=fail frames=0 readbacks=0 reason=%s_hr_0x%08x", what, static_cast<unsigned>(hr));
    return 2;
}

void transition(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, UINT from, UINT to) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = 0;  // D3D12_RESOURCE_BARRIER_TYPE_TRANSITION
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    cl->ResourceBarrier(1, &b);
}

HRESULT make_buffer(ID3D12Device* dev, UINT heap, UINT64 bytes, UINT state, ID3D12Resource** r) {
    D3D12_HEAP_PROPERTIES hp = {heap, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return dev->CreateCommittedResource(&hp, 0, &rd, state, nullptr, kIID_ID3D12Resource, reinterpret_cast<void**>(r));
}

HRESULT make_target(ID3D12Device* dev, int w, int h, UINT state, ID3D12Resource** r) {
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = static_cast<UINT64>(w);
    rd.Height = static_cast<UINT>(h);
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    return dev->CreateCommittedResource(&hp, 0, &rd, state, nullptr, kIID_ID3D12Resource, reinterpret_cast<void**>(r));
}

HRESULT make_pso(ID3D12Device* dev, ID3D12RootSignature* rs, bool additive, ID3D12PipelineState** pso) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = rs;
    d.VS = {kVsDxbc, sizeof kVsDxbc};
    d.PS = {kPsDxbc, sizeof kPsDxbc};
    for (auto& rt : d.BlendState.RenderTarget) {
        rt.BlendEnable = additive ? 1 : 0;
        rt.SrcBlend = rt.SrcBlendAlpha = 2;   // ONE
        rt.DestBlend = rt.DestBlendAlpha = additive ? 2 : 1;  // ONE : ZERO
        rt.BlendOp = rt.BlendOpAlpha = 1;     // ADD
        rt.LogicOp = 4;                       // NOOP (logic op disabled)
        rt.RenderTargetWriteMask = 0xf;
    }
    d.SampleMask = 0xffffffffu;
    d.RasterizerState.FillMode = 3;  // SOLID
    d.RasterizerState.CullMode = 1;  // NONE
    d.RasterizerState.DepthClipEnable = 1;
    d.DepthStencilState.DepthFunc = 8;  // ALWAYS (depth disabled)
    d.DepthStencilState.FrontFace = {1, 1, 1, 8};
    d.DepthStencilState.BackFace = {1, 1, 1, 8};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    return dev->CreateGraphicsPipelineState(&d, kIID_ID3D12PipelineState, reinterpret_cast<void**>(pso));
}

unsigned rgba(const BYTE c[4]) {
    return (static_cast<unsigned>(c[0]) << 24) | (static_cast<unsigned>(c[1]) << 16) | (static_cast<unsigned>(c[2]) << 8) | c[3];
}

int run() {
    const int frames = wm::arg_int("frames", 120);
    const int size = wm::arg_int("size", 256);
    const int interval = wm::arg_int("interval", 0);
    const bool history = wm::arg_on("history", true);
    const int readback_every = wm::arg_int("readback", 10);
    HWND win = wm::make_window("d3d12_tri", size + 16, size + 39);
    if (!win) return fail("window", 0);

    HRESULT hr;
    ID3D12Device* dev = nullptr;
    if (FAILED(hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, kIID_ID3D12Device, reinterpret_cast<void**>(&dev))))
        return fail("create_device", hr);
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    ID3D12CommandQueue* q = nullptr;
    if (FAILED(hr = dev->CreateCommandQueue(&qd, kIID_ID3D12CommandQueue, reinterpret_cast<void**>(&q)))) return fail("queue", hr);

    IDXGIFactory* fac = nullptr;
    if (FAILED(hr = CreateDXGIFactory1(kIID_IDXGIFactory1, reinterpret_cast<void**>(&fac)))) return fail("factory", hr);
    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferDesc.Width = size;
    scd.BufferDesc.Height = size;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = kBuffers;
    scd.OutputWindow = win;
    scd.Windowed = 1;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain* sc0 = nullptr;
    if (FAILED(hr = fac->CreateSwapChain(q, &scd, &sc0))) return fail("swapchain", hr);
    IDXGISwapChain3* sc = nullptr;
    if (FAILED(hr = sc0->QueryInterface(kIID_IDXGISwapChain3, reinterpret_cast<void**>(&sc)))) return fail("swapchain3", hr);
    ID3D12Resource* bufs[kBuffers] = {};
    ID3D12CommandAllocator* alloc[kBuffers] = {};
    for (int i = 0; i < kBuffers; ++i) {
        if (FAILED(hr = sc->GetBuffer(static_cast<UINT>(i), kIID_ID3D12Resource, reinterpret_cast<void**>(&bufs[i]))))
            return fail("get_buffer", hr);
        if (FAILED(hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, kIID_ID3D12CommandAllocator,
                                                    reinterpret_cast<void**>(&alloc[i]))))
            return fail("allocator", hr);
    }

    // Root signature: [0] root CBV b0 (both stages), [1] table of one SRV t0.
    D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range;
    D3D12_ROOT_SIGNATURE_DESC rsd = {2, params, 0, nullptr, 0};
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    if (FAILED(hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return fail("serialize_rs", hr);
    ID3D12RootSignature* rs = nullptr;
    if (FAILED(hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), kIID_ID3D12RootSignature,
                                             reinterpret_cast<void**>(&rs))))
        return fail("root_signature", hr);
    blob->Release();
    ID3D12PipelineState* pso_scene = nullptr;
    ID3D12PipelineState* pso_hist = nullptr;
    if (FAILED(hr = make_pso(dev, rs, false, &pso_scene))) return fail("pso_scene", hr);
    if (FAILED(hr = make_pso(dev, rs, true, &pso_hist))) return fail("pso_history", hr);

    // Targets: S (scene), H (history), W (1x1 white). RTV heap [S, H, W]; shader-visible SRV heap [H, W].
    ID3D12Resource* tgt_s = nullptr;
    ID3D12Resource* tgt_h = nullptr;
    ID3D12Resource* tgt_w = nullptr;
    if (FAILED(hr = make_target(dev, size, size, D3D12_RESOURCE_STATE_COPY_SOURCE, &tgt_s))) return fail("scene", hr);
    if (FAILED(hr = make_target(dev, kHist, kHist, D3D12_RESOURCE_STATE_RENDER_TARGET, &tgt_h))) return fail("history", hr);
    if (FAILED(hr = make_target(dev, 1, 1, D3D12_RESOURCE_STATE_RENDER_TARGET, &tgt_w))) return fail("white", hr);
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, 0, 0};
    ID3D12DescriptorHeap* rtv_heap = nullptr;
    if (FAILED(hr = dev->CreateDescriptorHeap(&hd, kIID_ID3D12DescriptorHeap, reinterpret_cast<void**>(&rtv_heap))))
        return fail("rtv_heap", hr);
    D3D12_DESCRIPTOR_HEAP_DESC sd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* srv_heap = nullptr;
    if (FAILED(hr = dev->CreateDescriptorHeap(&sd, kIID_ID3D12DescriptorHeap, reinterpret_cast<void**>(&srv_heap))))
        return fail("srv_heap", hr);
    const UINT rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT srv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv_s = rtv0, rtv_h = {rtv0.ptr + rtv_inc}, rtv_w = {rtv0.ptr + 2 * rtv_inc};
    dev->CreateRenderTargetView(tgt_s, nullptr, rtv_s);
    dev->CreateRenderTargetView(tgt_h, nullptr, rtv_h);
    dev->CreateRenderTargetView(tgt_w, nullptr, rtv_w);
    const D3D12_CPU_DESCRIPTOR_HANDLE srv0 = srv_heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateShaderResourceView(tgt_h, nullptr, srv0);
    dev->CreateShaderResourceView(tgt_w, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{srv0.ptr + srv_inc});
    const D3D12_GPU_DESCRIPTOR_HANDLE gsrv_h = srv_heap->GetGPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE gsrv_w = {gsrv_h.ptr + srv_inc};

    // Upload heaps: constants (persistently mapped ring), vertex buffer; readback heap for one copy of S.
    ID3D12Resource* cbuf = nullptr;
    ID3D12Resource* vbuf = nullptr;
    ID3D12Resource* rbuf = nullptr;
    const UINT row_pitch = (static_cast<UINT>(size) * 4 + 255) & ~255u;
    if (FAILED(hr = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kCbSlot * 2 * kBuffers, D3D12_RESOURCE_STATE_GENERIC_READ, &cbuf)))
        return fail("cbuf", hr);
    if (FAILED(hr = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, 6 * 16, D3D12_RESOURCE_STATE_GENERIC_READ, &vbuf)))
        return fail("vbuf", hr);
    if (FAILED(hr = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, static_cast<UINT64>(row_pitch) * size,
                                D3D12_RESOURCE_STATE_COPY_DEST, &rbuf)))
        return fail("rbuf", hr);
    BYTE* cb_map = nullptr;
    const D3D12_RANGE none = {0, 0};
    if (FAILED(hr = cbuf->Map(0, &none, reinterpret_cast<void**>(&cb_map)))) return fail("cb_map", hr);
    void* vb_map = nullptr;
    if (FAILED(hr = vbuf->Map(0, &none, &vb_map))) return fail("vb_map", hr);
    const float verts[6][4] = {{-1, -1, 0, 1}, {-1, 1, 0, 1}, {1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1}};
    memcpy(vb_map, verts, sizeof verts);
    vbuf->Unmap(0, nullptr);
    const D3D12_VERTEX_BUFFER_VIEW vbv = {vbuf->GetGPUVirtualAddress(), sizeof verts, 16};
    const UINT64 cb_va = cbuf->GetGPUVirtualAddress();

    ID3D12GraphicsCommandList* cl = nullptr;
    if (FAILED(hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0], nullptr,
                                           kIID_ID3D12GraphicsCommandList, reinterpret_cast<void**>(&cl))))
        return fail("command_list", hr);
    ID3D12Fence* fence = nullptr;
    if (FAILED(hr = dev->CreateFence(0, 0, kIID_ID3D12Fence, reinterpret_cast<void**>(&fence)))) return fail("fence", hr);
    HANDLE ev = CreateEventA(nullptr, 0, 0, nullptr);
    UINT64 next = 1;
    auto wait = [&](UINT64 v) {
        if (fence->GetCompletedValue() < v) {
            fence->SetEventOnCompletion(v, ev);
            WaitForSingleObject(ev, INFINITE);
        }
    };

    // Setup: W white, H (0, 0, 0, 1), both readable by the pixel shader.
    {
        const float white[4] = {1, 1, 1, 1}, black[4] = {0, 0, 0, 1};
        cl->ClearRenderTargetView(rtv_w, white, 0, nullptr);
        cl->ClearRenderTargetView(rtv_h, black, 0, nullptr);
        transition(cl, tgt_w, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        transition(cl, tgt_h, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->Close();
        q->ExecuteCommandLists(1, &cl);
        q->Signal(fence, next);
        wait(next++);
    }

    wm::out("D3D12_TRI config frames=%d size=%d interval=%d buffers=%d history=%s readback=%d", frames, size, interval, kBuffers,
            history ? "on" : "off", readback_every);
    UINT64 slot_value[kBuffers] = {};  // fence value that retires the last frame recorded with each allocator
    const D3D11_VIEWPORT vp_s = {0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1};
    const D3D11_VIEWPORT vp_h = {0, 0, static_cast<float>(kHist), static_cast<float>(kHist), 0, 1};
    const D3D12_RECT sr_s = {0, 0, size, size}, sr_h = {0, 0, kHist, kHist};
    const UINT64 t0 = GetTickCount64();
    int f = 0, readbacks = 0;
    for (; f < frames && wm::pump(); ++f) {
        const int slot = f % kBuffers;
        wait(slot_value[slot]);  // the top-of-frame fence wait: at most kBuffers - 1 frames ahead of the GPU
        const UINT bi = sc->GetCurrentBackBufferIndex();
        BYTE clr[4], ctr[4], qc[4];
        clear_rgba(f, clr);
        centre_rgba(f, history, ctr);
        quad_color(f, qc);
        wm::out("AFR_EXPECT scenario=d3d12_tri frame=%d px0=%02x%02x%02x%02x pxc=%02x%02x%02x%02x", f, clr[0], clr[1], clr[2],
                clr[3], ctr[0], ctr[1], ctr[2], ctr[3]);
        // Constants: scene (quad colour, rotating quad) and history (the increment, a quad covering H).
        Cb scene = {{static_cast<float>(qc[0]), static_cast<float>(qc[1]), static_cast<float>(qc[2]), static_cast<float>(qc[3])},
                    {0.05f * static_cast<float>(f), 0.5f, 0.0f, 0.0f}};
        Cb inc = {{1.0f / 255.0f, 2.0f / 255.0f, 3.0f / 255.0f, 0.0f}, {0.0f, 2.0f, 0.0f, 0.0f}};
        const UINT off_scene = kCbSlot * 2 * slot, off_hist = off_scene + kCbSlot;
        memcpy(cb_map + off_scene, &scene, sizeof scene);
        memcpy(cb_map + off_hist, &inc, sizeof inc);
        const bool readback = readback_every > 0 && f % readback_every == readback_every - 1;

        alloc[slot]->Reset();
        cl->Reset(alloc[slot], pso_scene);
        cl->SetGraphicsRootSignature(rs);
        cl->SetDescriptorHeaps(1, &srv_heap);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->IASetVertexBuffers(0, 1, &vbv);
        // Scene pass: reads H as the previous frame left it.
        transition(cl, tgt_s, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl->OMSetRenderTargets(1, &rtv_s, 1, nullptr);
        cl->RSSetViewports(1, &vp_s);
        cl->RSSetScissorRects(1, &sr_s);
        const float cf[4] = {clr[0] / 255.0f, clr[1] / 255.0f, clr[2] / 255.0f, 1.0f};
        cl->ClearRenderTargetView(rtv_s, cf, 0, nullptr);
        cl->SetGraphicsRootConstantBufferView(0, cb_va + off_scene);
        cl->SetGraphicsRootDescriptorTable(1, history ? gsrv_h : gsrv_w);
        cl->DrawInstanced(6, 1, 0, 0);
        // History pass: H = H + increment (cleared first every kResetPeriod frames).
        if (history) {
            transition(cl, tgt_h, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (f % kResetPeriod == 0) {
                const float black[4] = {0, 0, 0, 1};
                cl->ClearRenderTargetView(rtv_h, black, 0, nullptr);
            }
            cl->OMSetRenderTargets(1, &rtv_h, 1, nullptr);
            cl->RSSetViewports(1, &vp_h);
            cl->RSSetScissorRects(1, &sr_h);
            cl->SetPipelineState(pso_hist);
            cl->SetGraphicsRootConstantBufferView(0, cb_va + off_hist);
            cl->SetGraphicsRootDescriptorTable(1, gsrv_w);
            cl->DrawInstanced(6, 1, 0, 0);
            transition(cl, tgt_h, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        // S to the back buffer (and to the readback heap).
        transition(cl, tgt_s, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(cl, bufs[bi], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(bufs[bi], tgt_s);
        transition(cl, bufs[bi], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        if (readback) {
            D3D12_TEXTURE_COPY_LOCATION dst = {};
            dst.pResource = rbuf;
            dst.Type = 1;
            dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, static_cast<UINT>(size), static_cast<UINT>(size), 1,
                                             row_pitch};
            D3D12_TEXTURE_COPY_LOCATION src = {};
            src.pResource = tgt_s;
            src.Type = 0;
            src.SubresourceIndex = 0;
            cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        cl->Close();
        q->ExecuteCommandLists(1, &cl);
        if (FAILED(hr = sc->Present(static_cast<UINT>(interval), 0))) {
            wm::out("D3D12_TRI result=fail frames=%d readbacks=%d reason=present_hr_0x%08x", f, readbacks,
                    static_cast<unsigned>(hr));
            return 1;
        }
        slot_value[slot] = next;
        q->Signal(fence, next++);
        if (readback) {
            wait(next - 1);
            void* m = nullptr;
            const D3D12_RANGE all = {0, static_cast<SIZE_T>(row_pitch) * size};
            if (FAILED(hr = rbuf->Map(0, &all, &m))) return fail("rb_map", hr);
            const BYTE* px = static_cast<const BYTE*>(m);
            const int c = size / 2;
            const BYTE* p0 = px;
            const BYTE* pc = px + static_cast<SIZE_T>(c) * row_pitch + static_cast<SIZE_T>(c) * 4;
            const unsigned got0 = rgba(p0), gotc = rgba(pc), want0 = rgba(clr), wantc = rgba(ctr);
            rbuf->Unmap(0, &none);
            ++readbacks;
            wm::out("D3D12_TRI readback frame=%d px0=%08x want=%08x pxc=%08x want=%08x %s", f, got0, want0, gotc, wantc,
                    got0 == want0 && gotc == wantc ? "ok" : "MISMATCH");
            if (got0 != want0 || gotc != wantc) {
                wm::out("D3D12_TRI result=fail frames=%d readbacks=%d reason=readback_mismatch_frame_%d", f + 1, readbacks, f);
                return 1;
            }
        }
    }
    wait(next - 1);
    const UINT64 ms = GetTickCount64() - t0;
    wm::out("D3D12_TRI result=pass frames=%d ms=%u readbacks=%d reason=none", f, static_cast<unsigned>(ms), readbacks);
    if (wm::arg_int("leak", 0)) return 0;  // as d3d11_tri --leak 1: exit with the device and vkd3d-proton's threads alive
    cbuf->Unmap(0, nullptr);
    // Release everything, so vkd3d-proton destroys its Vulkan device and the layer writes its destroy-time totals.
    IUnknown* const objs[] = {cl, fence, cbuf, vbuf, rbuf, srv_heap, rtv_heap, tgt_s, tgt_h, tgt_w, pso_scene, pso_hist, rs};
    for (IUnknown* u : objs) u->Release();
    for (int i = 0; i < kBuffers; ++i) {
        bufs[i]->Release();
        alloc[i]->Release();
    }
    sc->Release();
    sc0->Release();
    fac->Release();
    q->Release();
    dev->Release();
    return 0;
}

}  // namespace

// TerminateProcess, not ExitProcess: see d3d12_clear.cpp.
extern "C" void wdb_entry() { TerminateProcess(GetCurrentProcess(), static_cast<UINT>(run())); }
