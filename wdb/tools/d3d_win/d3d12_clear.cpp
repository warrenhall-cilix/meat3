// d3d12_clear: the smallest presenting Direct3D 12 program, for Wine / Proton's own vkd3d-proton on a real driver
// (scripts/run_translate_hw.sh): a DXGI flip swapchain on a direct queue, per frame one command list (barrier
// PRESENT -> RENDER_TARGET, a clear with a frame-dependent colour, barrier back), ExecuteCommandLists, Present, and a
// fence that keeps at most two frames in flight. No shaders (nothing to compile without an SDK). The clear colour is
// dxvk_tri's, printed as AFR_EXPECT px0 (and pxc: the whole frame is the clear). No CRT, no SDK: see win_min.h.
//
//   d3d12_clear.exe [--frames N] [--size PX] [--interval 0|1]
//
// Output: D3D12_CLEAR config ..., AFR_EXPECT per frame, D3D12_CLEAR result=pass|fail frames=<n> ms=<n> reason=<r>.
#include "win_min.h"

namespace {

const int kBuffers = 3;

int fail(const char* what, HRESULT hr) {
    wm::out("D3D12_CLEAR result=fail frames=0 reason=%s_hr_0x%08x", what, static_cast<unsigned>(hr));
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

int run() {
    const int frames = wm::arg_int("frames", 120);
    const int size = wm::arg_int("size", 256);
    const int interval = wm::arg_int("interval", 0);
    HWND win = wm::make_window("d3d12_clear", size + 16, size + 39);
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

    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kBuffers, 0, 0};
    ID3D12DescriptorHeap* heap = nullptr;
    if (FAILED(hr = dev->CreateDescriptorHeap(&hd, kIID_ID3D12DescriptorHeap, reinterpret_cast<void**>(&heap))))
        return fail("rtv_heap", hr);
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = heap->GetCPUDescriptorHandleForHeapStart();
    ID3D12Resource* bufs[kBuffers] = {};
    ID3D12CommandAllocator* alloc[kBuffers] = {};
    for (int i = 0; i < kBuffers; ++i) {
        if (FAILED(hr = sc->GetBuffer(static_cast<UINT>(i), kIID_ID3D12Resource, reinterpret_cast<void**>(&bufs[i]))))
            return fail("get_buffer", hr);
        dev->CreateRenderTargetView(bufs[i], nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{base.ptr + i * inc});
        if (FAILED(hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, kIID_ID3D12CommandAllocator,
                                                    reinterpret_cast<void**>(&alloc[i]))))
            return fail("allocator", hr);
    }
    ID3D12GraphicsCommandList* cl = nullptr;
    if (FAILED(hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0], nullptr,
                                           kIID_ID3D12GraphicsCommandList, reinterpret_cast<void**>(&cl))))
        return fail("command_list", hr);
    cl->Close();
    ID3D12Fence* fence = nullptr;
    if (FAILED(hr = dev->CreateFence(0, 0, kIID_ID3D12Fence, reinterpret_cast<void**>(&fence)))) return fail("fence", hr);
    HANDLE ev = CreateEventA(nullptr, 0, 0, nullptr);
    UINT64 slot_value[kBuffers] = {};  // fence value that retires the last frame recorded with each allocator

    wm::out("D3D12_CLEAR config frames=%d size=%d interval=%d buffers=%d", frames, size, interval, kBuffers);
    const UINT64 t0 = GetTickCount64();
    UINT64 next = 1;
    int f = 0;
    for (; f < frames && wm::pump(); ++f) {
        const UINT bi = sc->GetCurrentBackBufferIndex();
        const int slot = f % kBuffers;
        if (fence->GetCompletedValue() < slot_value[slot]) {  // at most kBuffers - 1 frames ahead of the GPU
            fence->SetEventOnCompletion(slot_value[slot], ev);
            WaitForSingleObject(ev, INFINITE);
        }
        BYTE c[4] = {static_cast<BYTE>((f * 37 + 11) & 255), static_cast<BYTE>((f * 91 + 3) & 255),
                     static_cast<BYTE>((f * 53 + 200) & 255), 255};
        wm::out("AFR_EXPECT scenario=d3d12_clear frame=%d px0=%02x%02x%02x%02x pxc=%02x%02x%02x%02x", f, c[0], c[1], c[2],
                c[3], c[0], c[1], c[2], c[3]);
        const float cf[4] = {c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, 1.0f};
        alloc[slot]->Reset();
        cl->Reset(alloc[slot], nullptr);
        transition(cl, bufs[bi], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl->ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE{base.ptr + bi * inc}, cf, 0, nullptr);
        transition(cl, bufs[bi], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        cl->Close();
        q->ExecuteCommandLists(1, &cl);
        if (FAILED(hr = sc->Present(static_cast<UINT>(interval), 0))) {
            wm::out("D3D12_CLEAR result=fail frames=%d reason=present_hr_0x%08x", f, static_cast<unsigned>(hr));
            return 1;
        }
        slot_value[slot] = next;
        q->Signal(fence, next++);
    }
    fence->SetEventOnCompletion(next - 1, ev);
    WaitForSingleObject(ev, INFINITE);
    const UINT64 ms = GetTickCount64() - t0;
    wm::out("D3D12_CLEAR result=pass frames=%d ms=%u reason=none", f, static_cast<unsigned>(ms));
    // Release everything, so vkd3d-proton destroys its Vulkan device and the layer writes its destroy-time totals.
    cl->Release();
    fence->Release();
    for (int i = 0; i < kBuffers; ++i) {
        bufs[i]->Release();
        alloc[i]->Release();
    }
    heap->Release();
    sc->Release();
    sc0->Release();
    fac->Release();
    q->Release();
    dev->Release();
    return 0;
}

}  // namespace

// TerminateProcess, not ExitProcess: under Proton 9.0 the process hung in DLL detach after a clean run (seen with DXVK
// 2.5.1 on the RTX 5080); every device has been released by then, so the layer's destroy-time lines are already written.
extern "C" void wdb_entry() { TerminateProcess(GetCurrentProcess(), static_cast<UINT>(run())); }
