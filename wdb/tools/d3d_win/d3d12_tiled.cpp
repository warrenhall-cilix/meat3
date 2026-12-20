// d3d12_tiled: the regression test for ruling 61 (a Direct3D 12 game cannot start when the layer hides sparse resources).
// It creates its device the way a game does, D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, ...); vkd3d-proton grants
// feature level 12_0 only with tiled resources tier 2, which it builds on Vulkan sparse binding and residency. Then:
//   1. CheckFeatureSupport: the device's highest feature level and its TiledResourcesTier (D3D12_TILED config line);
//   2. a reserved (tiled) 256x256 R8G8B8A8_UNORM texture (64KB_UNDEFINED_SWIZZLE: 2 x 2 tiles of 128 x 128 texels) and a
//      four-tile heap; UpdateTileMappings maps tile (0,0) to heap tile 0 and tile (1,1) to heap tile 1 (tiles (1,0) and (0,1)
//      stay unmapped); both are uploaded from an upload heap with CopyTextureRegion, and a texel of tile (1,1) is copied back
//      to a readback heap and checked (D3D12_TILED tile line);
//   3. per frame: an offscreen scene S cleared to the frame colour with a centred quad whose colour is the reserved texture's
//      texel (0,0) (dxvk_tri's DXBC: pixel = cb.color * t0.Load(0,0), cb.color = 1), copied to the back buffer and presented;
//      every --readback N frames S goes to a readback heap and px0 / the centre are checked;
//   4. at frame frames / 2 (after the GPU went idle): tile (0,0) is unmapped (D3D12_TILE_RANGE_FLAG_NULL), then mapped to heap
//      tile 2 and given a new colour, so the frames from there on show it.
// Output: D3D12_TILED config ..., D3D12_TILED tile ..., AFR_EXPECT scenario=d3d12_tiled frame=<f> px0=<rgba> pxc=<rgba> per
// frame, D3D12_TILED readback ..., D3D12_TILED remap frame=<f>, D3D12_TILED result=pass|fail frames=<n> ms=<n> readbacks=<n>
// reason=<r>. Exit 0 pass, 1 mismatch, 2 setup error, 3 the device could not be created at the requested feature level (with
// WDB_SPARSE=hide that is the expected result: reason=create_device_fl_c000_hr_0x80070057), 4 no tiled resources.
//
//   d3d12_tiled.exe [--frames N] [--size PX] [--interval 0|1] [--readback N] [--fl 12|11]
//
// --fl 11 creates the device at feature level 11_0 (the program then needs only tiled resources tier 1).
// No CRT, no SDK: see win_min.h.
#include "win_min.h"
#include "../dxvk_tri/shaders.h"

namespace {

const int kBuffers = 3;
const UINT kCbSlot = 256;
const UINT kTile = 65536;      // a 64 KiB tile: 128 x 128 texels of R8G8B8A8
const UINT kTileTexels = 128;
const UINT kTexSize = 256;     // 2 x 2 tiles

struct Cb {
    float color[4];
    float xform[4];  // angle, scale, offset x, offset y
};

void clear_rgba(int f, BYTE out[4]) {
    out[0] = static_cast<BYTE>((f * 29 + 7) & 255);
    out[1] = static_cast<BYTE>((f * 83 + 41) & 255);
    out[2] = static_cast<BYTE>((f * 47 + 150) & 255);
    out[3] = 255;
}

// Tile colours: generation 0 before the remap, 1 after; tile 0 = (0,0), tile 1 = (1,1).
void tile_rgba(int gen, int tile, BYTE out[4]) {
    out[0] = static_cast<BYTE>(0x30 + 0x50 * tile + 0x21 * gen);
    out[1] = static_cast<BYTE>(0x90 - 0x30 * tile + 0x17 * gen);
    out[2] = static_cast<BYTE>(0x20 + 0x40 * gen);
    out[3] = 255;
}

unsigned rgba(const BYTE c[4]) {
    return (static_cast<unsigned>(c[0]) << 24) | (static_cast<unsigned>(c[1]) << 16) | (static_cast<unsigned>(c[2]) << 8) | c[3];
}

int fail(const char* what, HRESULT hr, int code = 2) {
    wm::out("D3D12_TILED result=fail frames=0 readbacks=0 reason=%s_hr_0x%08x", what, static_cast<unsigned>(hr));
    return code;
}

void transition(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, UINT from, UINT to) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = 0;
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

HRESULT make_pso(ID3D12Device* dev, ID3D12RootSignature* rs, ID3D12PipelineState** pso) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = rs;
    d.VS = {kVsDxbc, sizeof kVsDxbc};
    d.PS = {kPsDxbc, sizeof kPsDxbc};
    for (auto& rt : d.BlendState.RenderTarget) {
        rt.SrcBlend = rt.SrcBlendAlpha = 2;
        rt.DestBlend = rt.DestBlendAlpha = 1;
        rt.BlendOp = rt.BlendOpAlpha = 1;
        rt.LogicOp = 4;
        rt.RenderTargetWriteMask = 0xf;
    }
    d.SampleMask = 0xffffffffu;
    d.RasterizerState.FillMode = 3;
    d.RasterizerState.CullMode = 1;
    d.RasterizerState.DepthClipEnable = 1;
    d.DepthStencilState.DepthFunc = 8;
    d.DepthStencilState.FrontFace = {1, 1, 1, 8};
    d.DepthStencilState.BackFace = {1, 1, 1, 8};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    return dev->CreateGraphicsPipelineState(&d, kIID_ID3D12PipelineState, reinterpret_cast<void**>(pso));
}

// Fills one tile's worth (kTile bytes, 128 rows of 512 bytes) of the upload buffer with a colour.
void fill_tile(BYTE* p, const BYTE c[4]) {
    for (UINT i = 0; i < kTile; i += 4) {
        p[i] = c[0];
        p[i + 1] = c[1];
        p[i + 2] = c[2];
        p[i + 3] = c[3];
    }
}

// Records the copy of upload-buffer tile `src_tile` into texture tile (tx, ty).
void copy_tile(ID3D12GraphicsCommandList* cl, ID3D12Resource* tex, ID3D12Resource* up, UINT src_tile, UINT tx, UINT ty) {
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = tex;
    dst.Type = 0;
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = up;
    src.Type = 1;
    src.PlacedFootprint.Offset = static_cast<UINT64>(src_tile) * kTile;
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kTileTexels, kTileTexels, 1, kTileTexels * 4};
    cl->CopyTextureRegion(&dst, tx * kTileTexels, ty * kTileTexels, 0, &src, nullptr);
}

int run() {
    const int frames = wm::arg_int("frames", 120);
    const int size = wm::arg_int("size", 256);
    const int interval = wm::arg_int("interval", 0);
    const int readback_every = wm::arg_int("readback", 10);
    const UINT fl = wm::arg_int("fl", 12) == 11 ? D3D_FEATURE_LEVEL_11_0 : D3D_FEATURE_LEVEL_12_0;
    HWND win = wm::make_window("d3d12_tiled", size + 16, size + 39);
    if (!win) return fail("window", 0);

    HRESULT hr;
    ID3D12Device* dev = nullptr;
    if (FAILED(hr = D3D12CreateDevice(nullptr, fl, kIID_ID3D12Device, reinterpret_cast<void**>(&dev)))) {
        wm::out("D3D12_TILED result=fail frames=0 readbacks=0 reason=create_device_fl_%x_hr_0x%08x", fl, static_cast<unsigned>(hr));
        return 3;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS opt = {};
    if (FAILED(hr = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opt, sizeof opt))) return fail("options", hr);
    const UINT levels[5] = {0xb000u, 0xb100u, 0xc000u, 0xc100u, 0xc200u};
    D3D12_FEATURE_DATA_FEATURE_LEVELS fls = {5, levels, 0};
    if (FAILED(hr = dev->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &fls, sizeof fls))) return fail("feature_levels", hr);
    wm::out("D3D12_TILED config frames=%d size=%d interval=%d readback=%d requested_fl=0x%x max_fl=0x%x tiled_tier=%u heap_tier=%u",
            frames, size, interval, readback_every, fl, fls.MaxSupportedFeatureLevel, opt.TiledResourcesTier, opt.ResourceHeapTier);
    if (!opt.TiledResourcesTier) {
        wm::out("D3D12_TILED result=fail frames=0 readbacks=0 reason=no_tiled_resources");
        return 4;
    }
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

    // Root signature: [0] root CBV b0, [1] table of one SRV t0 (the reserved texture).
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
    ID3D12PipelineState* pso = nullptr;
    if (FAILED(hr = make_pso(dev, rs, &pso))) return fail("pso", hr);

    // The reserved texture and its heap.
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = kTexSize;
    td.Height = kTexSize;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    ID3D12Resource* tex = nullptr;
    if (FAILED(hr = dev->CreateReservedResource(&td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, kIID_ID3D12Resource,
                                                reinterpret_cast<void**>(&tex))))
        return fail("reserved_resource", hr);
    D3D12_HEAP_DESC hd = {4ull * kTile, {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1}, kTile, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
    ID3D12Heap* heap = nullptr;
    if (FAILED(hr = dev->CreateHeap(&hd, kIID_ID3D12Heap, reinterpret_cast<void**>(&heap)))) return fail("heap", hr);

    // Scene target S, its RTV; the texture's SRV.
    ID3D12Resource* tgt_s = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = static_cast<UINT64>(size);
        rd.Height = static_cast<UINT>(size);
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(hr = dev->CreateCommittedResource(&hp, 0, &rd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, kIID_ID3D12Resource,
                                                     reinterpret_cast<void**>(&tgt_s))))
            return fail("scene", hr);
    }
    D3D12_DESCRIPTOR_HEAP_DESC rhd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0, 0};
    ID3D12DescriptorHeap* rtv_heap = nullptr;
    if (FAILED(hr = dev->CreateDescriptorHeap(&rhd, kIID_ID3D12DescriptorHeap, reinterpret_cast<void**>(&rtv_heap))))
        return fail("rtv_heap", hr);
    D3D12_DESCRIPTOR_HEAP_DESC shd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* srv_heap = nullptr;
    if (FAILED(hr = dev->CreateDescriptorHeap(&shd, kIID_ID3D12DescriptorHeap, reinterpret_cast<void**>(&srv_heap))))
        return fail("srv_heap", hr);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv_s = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(tgt_s, nullptr, rtv_s);
    dev->CreateShaderResourceView(tex, nullptr, srv_heap->GetCPUDescriptorHandleForHeapStart());
    const D3D12_GPU_DESCRIPTOR_HANDLE gsrv = srv_heap->GetGPUDescriptorHandleForHeapStart();

    // Upload heaps: constants, vertex buffer, two tiles of texels; readback heaps for S and for one texel.
    ID3D12Resource* cbuf = nullptr;
    ID3D12Resource* vbuf = nullptr;
    ID3D12Resource* up = nullptr;
    ID3D12Resource* rbuf = nullptr;
    ID3D12Resource* tbuf = nullptr;
    const UINT row_pitch = (static_cast<UINT>(size) * 4 + 255) & ~255u;
    if (FAILED(hr = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kCbSlot * kBuffers, D3D12_RESOURCE_STATE_GENERIC_READ, &cbuf)))
        return fail("cbuf", hr);
    if (FAILED(hr = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, 6 * 16, D3D12_RESOURCE_STATE_GENERIC_READ, &vbuf))) return fail("vbuf", hr);
    if (FAILED(hr = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, 2ull * kTile, D3D12_RESOURCE_STATE_GENERIC_READ, &up))) return fail("upload", hr);
    if (FAILED(hr = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, static_cast<UINT64>(row_pitch) * size, D3D12_RESOURCE_STATE_COPY_DEST, &rbuf)))
        return fail("rbuf", hr);
    if (FAILED(hr = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST, &tbuf))) return fail("tbuf", hr);
    BYTE* cb_map = nullptr;
    const D3D12_RANGE none = {0, 0};
    if (FAILED(hr = cbuf->Map(0, &none, reinterpret_cast<void**>(&cb_map)))) return fail("cb_map", hr);
    void* vb_map = nullptr;
    if (FAILED(hr = vbuf->Map(0, &none, &vb_map))) return fail("vb_map", hr);
    const float verts[6][4] = {{-1, -1, 0, 1}, {-1, 1, 0, 1}, {1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1}};
    memcpy(vb_map, verts, sizeof verts);
    vbuf->Unmap(0, nullptr);
    BYTE* up_map = nullptr;
    if (FAILED(hr = up->Map(0, &none, reinterpret_cast<void**>(&up_map)))) return fail("up_map", hr);
    const D3D12_VERTEX_BUFFER_VIEW vbv = {vbuf->GetGPUVirtualAddress(), sizeof verts, 16};
    const UINT64 cb_va = cbuf->GetGPUVirtualAddress();

    ID3D12GraphicsCommandList* cl = nullptr;
    if (FAILED(hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0], nullptr, kIID_ID3D12GraphicsCommandList,
                                           reinterpret_cast<void**>(&cl))))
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
    auto submit_wait = [&]() {
        cl->Close();
        q->ExecuteCommandLists(1, &cl);
        q->Signal(fence, next);
        wait(next++);
    };

    // Map tile (0,0) -> heap tile 0 and tile (1,1) -> heap tile 1 (one range of two tiles), upload both.
    {
        const D3D12_TILED_RESOURCE_COORDINATE co[2] = {{0, 0, 0, 0}, {1, 1, 0, 0}};
        const D3D12_TILE_REGION_SIZE sz[2] = {{1, 0, 0, 0, 0}, {1, 0, 0, 0, 0}};
        const UINT flags = D3D12_TILE_RANGE_FLAG_NONE, start = 0, count = 2;
        q->UpdateTileMappings(tex, 2, co, sz, heap, 1, &flags, &start, &count, 0);
        BYTE c0[4], c1[4];
        tile_rgba(0, 0, c0);
        tile_rgba(0, 1, c1);
        fill_tile(up_map, c0);
        fill_tile(up_map + kTile, c1);
        copy_tile(cl, tex, up, 0, 0, 0);
        copy_tile(cl, tex, up, 1, 1, 1);
        transition(cl, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        // A texel of tile (1,1) back to the host.
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = tbuf;
        dst.Type = 1;
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256};
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = tex;
        src.Type = 0;
        const D3D12_BOX box = {kTileTexels + 5, kTileTexels + 9, 0, kTileTexels + 6, kTileTexels + 10, 1};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        transition(cl, tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        submit_wait();
        void* m = nullptr;
        const D3D12_RANGE all = {0, 4};
        if (FAILED(hr = tbuf->Map(0, &all, &m))) return fail("tbuf_map", hr);
        const unsigned got = rgba(static_cast<const BYTE*>(m)), want = rgba(c1);
        tbuf->Unmap(0, &none);
        wm::out("D3D12_TILED tile=1,1 texel=%08x want=%08x %s", got, want, got == want ? "ok" : "MISMATCH");
        if (got != want) {
            wm::out("D3D12_TILED result=fail frames=0 readbacks=0 reason=tile_mismatch");
            return 1;
        }
    }

    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1};
    const D3D12_RECT sr = {0, 0, size, size};
    UINT64 slot_value[kBuffers] = {};
    const int remap_at = frames / 2;
    int gen = 0, f = 0, readbacks = 0;
    const UINT64 t0 = GetTickCount64();
    for (; f < frames && wm::pump(); ++f) {
        const int slot = f % kBuffers;
        wait(slot_value[slot]);
        if (f == remap_at && f > 0) {
            // Remap: tile (0,0) unmapped, then mapped to heap tile 2 with a new colour. Every earlier frame is done first.
            wait(next - 1);
            const D3D12_TILED_RESOURCE_COORDINATE co = {0, 0, 0, 0};
            const D3D12_TILE_REGION_SIZE sz = {1, 0, 0, 0, 0};
            const UINT null_flag = D3D12_TILE_RANGE_FLAG_NULL, none_flag = D3D12_TILE_RANGE_FLAG_NONE, zero = 0, two = 2, one = 1;
            q->UpdateTileMappings(tex, 1, &co, &sz, nullptr, 1, &null_flag, &zero, &one, 0);
            q->UpdateTileMappings(tex, 1, &co, &sz, heap, 1, &none_flag, &two, &one, 0);
            gen = 1;
            BYTE c0[4];
            tile_rgba(gen, 0, c0);
            fill_tile(up_map, c0);
            alloc[slot]->Reset();
            cl->Reset(alloc[slot], nullptr);
            transition(cl, tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            copy_tile(cl, tex, up, 0, 0, 0);
            transition(cl, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            submit_wait();
            wm::out("D3D12_TILED remap frame=%d tile=0,0 heap_tile=2", f);
        }
        const UINT bi = sc->GetCurrentBackBufferIndex();
        BYTE clr[4], ctr[4];
        clear_rgba(f, clr);
        tile_rgba(gen, 0, ctr);
        wm::out("AFR_EXPECT scenario=d3d12_tiled frame=%d px0=%02x%02x%02x%02x pxc=%02x%02x%02x%02x", f, clr[0], clr[1], clr[2], clr[3],
                ctr[0], ctr[1], ctr[2], ctr[3]);
        Cb scene = {{1.0f, 1.0f, 1.0f, 1.0f}, {0.0f, 0.5f, 0.0f, 0.0f}};
        memcpy(cb_map + kCbSlot * slot, &scene, sizeof scene);
        const bool readback = readback_every > 0 && f % readback_every == readback_every - 1;

        alloc[slot]->Reset();
        cl->Reset(alloc[slot], pso);
        cl->SetGraphicsRootSignature(rs);
        cl->SetDescriptorHeaps(1, &srv_heap);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->IASetVertexBuffers(0, 1, &vbv);
        transition(cl, tgt_s, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl->OMSetRenderTargets(1, &rtv_s, 1, nullptr);
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sr);
        const float cf[4] = {clr[0] / 255.0f, clr[1] / 255.0f, clr[2] / 255.0f, 1.0f};
        cl->ClearRenderTargetView(rtv_s, cf, 0, nullptr);
        cl->SetGraphicsRootConstantBufferView(0, cb_va + kCbSlot * slot);
        cl->SetGraphicsRootDescriptorTable(1, gsrv);
        cl->DrawInstanced(6, 1, 0, 0);
        transition(cl, tgt_s, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(cl, bufs[bi], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(bufs[bi], tgt_s);
        transition(cl, bufs[bi], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        if (readback) {
            D3D12_TEXTURE_COPY_LOCATION dst = {};
            dst.pResource = rbuf;
            dst.Type = 1;
            dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, static_cast<UINT>(size), static_cast<UINT>(size), 1, row_pitch};
            D3D12_TEXTURE_COPY_LOCATION src = {};
            src.pResource = tgt_s;
            src.Type = 0;
            cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        cl->Close();
        q->ExecuteCommandLists(1, &cl);
        if (FAILED(hr = sc->Present(static_cast<UINT>(interval), 0))) {
            wm::out("D3D12_TILED result=fail frames=%d readbacks=%d reason=present_hr_0x%08x", f, readbacks, static_cast<unsigned>(hr));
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
            const unsigned got0 = rgba(px), gotc = rgba(px + static_cast<SIZE_T>(c) * row_pitch + static_cast<SIZE_T>(c) * 4);
            const unsigned want0 = rgba(clr), wantc = rgba(ctr);
            rbuf->Unmap(0, &none);
            ++readbacks;
            wm::out("D3D12_TILED readback frame=%d px0=%08x want=%08x pxc=%08x want=%08x %s", f, got0, want0, gotc, wantc,
                    got0 == want0 && gotc == wantc ? "ok" : "MISMATCH");
            if (got0 != want0 || gotc != wantc) {
                wm::out("D3D12_TILED result=fail frames=%d readbacks=%d reason=readback_mismatch_frame_%d", f + 1, readbacks, f);
                return 1;
            }
        }
    }
    wait(next - 1);
    const UINT64 ms = GetTickCount64() - t0;
    wm::out("D3D12_TILED result=pass frames=%d ms=%u readbacks=%d reason=none", f, static_cast<unsigned>(ms), readbacks);
    cbuf->Unmap(0, nullptr);
    up->Unmap(0, nullptr);
    IUnknown* const objs[] = {cl, fence, cbuf, vbuf, up, rbuf, tbuf, srv_heap, rtv_heap, tgt_s, tex, heap, pso, rs};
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
