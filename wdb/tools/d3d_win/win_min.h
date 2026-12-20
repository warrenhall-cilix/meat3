// win_min.h: the few Win32, DXGI, Direct3D 11 and Direct3D 12 declarations d3d11_tri.cpp, d3d12_clear.cpp, d3d12_tri.cpp and
// d3d12_tiled.cpp use, written
// by hand so the two programs build with clang + lld-link alone (no MinGW, no Windows SDK, no Wine headers: the real test
// machine has none of them). COM interfaces are C++ abstract classes in vtable order; slots the programs never call are
// placeholders (P<n>), so a method's slot is the number of virtual functions before it, as in the SDK headers. x86_64 only
// (MSVC ABI: clang --target=x86_64-pc-windows-msvc).
#pragma once

typedef unsigned char BYTE;
typedef unsigned short WORD;
typedef unsigned int UINT;
typedef int BOOL;
typedef long LONG;
typedef unsigned long DWORD;
typedef long HRESULT;
typedef unsigned long long UINT64;
typedef unsigned long long SIZE_T;
typedef long long LONG_PTR;
typedef unsigned long long UINT_PTR;
typedef void* HANDLE;
typedef void* HWND;
typedef void* HINSTANCE;
typedef void* HMENU;
typedef UINT_PTR WPARAM;
typedef LONG_PTR LPARAM;
typedef LONG_PTR LRESULT;

struct GUID {
    DWORD d1;
    WORD d2, d3;
    BYTE d4[8];
};
typedef const GUID& REFIID;

#define FAILED(hr) (((HRESULT)(hr)) < 0)
#define WINAPI __stdcall

typedef LRESULT(WINAPI* WNDPROC)(HWND, UINT, WPARAM, LPARAM);

struct WNDCLASSEXA {
    UINT cbSize, style;
    WNDPROC lpfnWndProc;
    int cbClsExtra, cbWndExtra;
    HINSTANCE hInstance;
    void* hIcon;
    void* hCursor;
    void* hbrBackground;
    const char* lpszMenuName;
    const char* lpszClassName;
    void* hIconSm;
};
struct POINT {
    LONG x, y;
};
struct MSG {
    HWND hwnd;
    UINT message;
    WPARAM wParam;
    LPARAM lParam;
    DWORD time;
    POINT pt;
    DWORD lPrivate;
};

extern "C" {
// kernel32
__declspec(dllimport) HANDLE WINAPI GetStdHandle(DWORD);
__declspec(dllimport) BOOL WINAPI WriteFile(HANDLE, const void*, DWORD, DWORD*, void*);
__declspec(dllimport) void WINAPI ExitProcess(UINT);
__declspec(dllimport) char* WINAPI GetCommandLineA(void);
__declspec(dllimport) HINSTANCE WINAPI GetModuleHandleA(const char*);
__declspec(dllimport) HANDLE WINAPI CreateEventA(void*, BOOL, BOOL, const char*);
__declspec(dllimport) DWORD WINAPI WaitForSingleObject(HANDLE, DWORD);
__declspec(dllimport) UINT64 WINAPI GetTickCount64(void);
__declspec(dllimport) HANDLE WINAPI GetCurrentProcess(void);
__declspec(dllimport) BOOL WINAPI TerminateProcess(HANDLE, UINT);
// user32
__declspec(dllimport) unsigned short WINAPI RegisterClassExA(const WNDCLASSEXA*);
__declspec(dllimport) HWND WINAPI CreateWindowExA(DWORD, const char*, const char*, DWORD, int, int, int, int, HWND, HMENU,
                                                  HINSTANCE, void*);
__declspec(dllimport) BOOL WINAPI ShowWindow(HWND, int);
__declspec(dllimport) LRESULT WINAPI DefWindowProcA(HWND, UINT, WPARAM, LPARAM);
__declspec(dllimport) BOOL WINAPI PeekMessageA(MSG*, HWND, UINT, UINT, UINT);
__declspec(dllimport) BOOL WINAPI TranslateMessage(const MSG*);
__declspec(dllimport) LRESULT WINAPI DispatchMessageA(const MSG*);
__declspec(dllimport) int WINAPI wvsprintfA(char*, const char*, __builtin_va_list);
}

#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define WS_OVERLAPPEDWINDOW 0x00CF0000ul
#define WS_VISIBLE 0x10000000ul
#define WS_EX_NOACTIVATE 0x08000000ul
#define WS_DISABLED 0x08000000ul
#define SW_SHOWNOACTIVATE 4
#define PM_REMOVE 1u
#define INFINITE 0xFFFFFFFFul

// ---- COM / DXGI ----
#define P(n) virtual void p##n() = 0;

struct IUnknown {
    virtual HRESULT WINAPI QueryInterface(REFIID, void**) = 0;
    virtual UINT WINAPI AddRef() = 0;
    virtual UINT WINAPI Release() = 0;
};

enum DXGI_FORMAT { DXGI_FORMAT_R8G8B8A8_UNORM = 28 };
struct DXGI_RATIONAL {
    UINT Numerator, Denominator;
};
struct DXGI_MODE_DESC {
    UINT Width, Height;
    DXGI_RATIONAL RefreshRate;
    DXGI_FORMAT Format;
    UINT ScanlineOrdering, Scaling;
};
struct DXGI_SAMPLE_DESC {
    UINT Count, Quality;
};
struct DXGI_SWAP_CHAIN_DESC {
    DXGI_MODE_DESC BufferDesc;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT BufferUsage;
    UINT BufferCount;
    HWND OutputWindow;
    BOOL Windowed;
    UINT SwapEffect;
    UINT Flags;
};
#define DXGI_USAGE_RENDER_TARGET_OUTPUT 0x20u
#define DXGI_SWAP_EFFECT_FLIP_DISCARD 4u

// IDXGIObject 3-6, IDXGIDeviceSubObject 7, IDXGISwapChain 8-17, ...1 18-28, ...2 29-35, ...3 36.
struct IDXGISwapChain : IUnknown {
    P(3) P(4) P(5) P(6) P(7)
    virtual HRESULT WINAPI Present(UINT sync, UINT flags) = 0;               // 8
    virtual HRESULT WINAPI GetBuffer(UINT idx, REFIID, void**) = 0;          // 9
};
struct IDXGISwapChain3 : IDXGISwapChain {
    P(10) P(11) P(12) P(13) P(14) P(15) P(16) P(17) P(18) P(19) P(20) P(21) P(22) P(23) P(24) P(25) P(26) P(27) P(28)
    P(29) P(30) P(31) P(32) P(33) P(34) P(35)
    virtual UINT WINAPI GetCurrentBackBufferIndex() = 0;  // 36
};
// IDXGIObject 3-6, IDXGIFactory: EnumAdapters 7, MakeWindowAssociation 8, GetWindowAssociation 9, CreateSwapChain 10.
struct IDXGIFactory : IUnknown {
    P(3) P(4) P(5) P(6) P(7) P(8) P(9)
    virtual HRESULT WINAPI CreateSwapChain(IUnknown* device, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**) = 0;  // 10
};

// ---- Direct3D 11 ----
struct D3D11_BUFFER_DESC {
    UINT ByteWidth, Usage, BindFlags, CPUAccessFlags, MiscFlags, StructureByteStride;
};
struct D3D11_TEXTURE2D_DESC {
    UINT Width, Height, MipLevels, ArraySize;
    DXGI_FORMAT Format;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT Usage, BindFlags, CPUAccessFlags, MiscFlags;
};
struct D3D11_SUBRESOURCE_DATA {
    const void* pSysMem;
    UINT SysMemPitch, SysMemSlicePitch;
};
struct D3D11_MAPPED_SUBRESOURCE {
    void* pData;
    UINT RowPitch, DepthPitch;
};
struct D3D11_VIEWPORT {
    float TopLeftX, TopLeftY, Width, Height, MinDepth, MaxDepth;
};
#define D3D11_USAGE_DEFAULT 0u
#define D3D11_USAGE_DYNAMIC 2u
#define D3D11_BIND_CONSTANT_BUFFER 0x4u
#define D3D11_BIND_SHADER_RESOURCE 0x8u
#define D3D11_CPU_ACCESS_WRITE 0x10000u
#define D3D11_MAP_WRITE_DISCARD 4u
#define D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST 4u
#define D3D11_SDK_VERSION 7u
#define D3D_DRIVER_TYPE_HARDWARE 1u
#define D3D_FEATURE_LEVEL_11_0 0xb000u
#define D3D_FEATURE_LEVEL_12_0 0xc000u

// Only IUnknown is called on these (Release at the end); their own methods are never used.
struct ID3D11Resource : IUnknown {};
struct ID3D11Buffer : IUnknown {};
struct ID3D11Texture2D : IUnknown {};
struct ID3D11RenderTargetView : IUnknown {};
struct ID3D11ShaderResourceView : IUnknown {};
struct ID3D11VertexShader : IUnknown {};
struct ID3D11PixelShader : IUnknown {};

struct ID3D11Device : IUnknown {
    virtual HRESULT WINAPI CreateBuffer(const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**) = 0;  // 3
    P(4)
    virtual HRESULT WINAPI CreateTexture2D(const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*,
                                           ID3D11Texture2D**) = 0;  // 5
    P(6)
    virtual HRESULT WINAPI CreateShaderResourceView(ID3D11Resource*, const void* desc, ID3D11ShaderResourceView**) = 0;  // 7
    P(8)
    virtual HRESULT WINAPI CreateRenderTargetView(ID3D11Resource*, const void* desc, ID3D11RenderTargetView**) = 0;  // 9
    P(10) P(11)
    virtual HRESULT WINAPI CreateVertexShader(const void*, SIZE_T, void* linkage, ID3D11VertexShader**) = 0;  // 12
    P(13) P(14)
    virtual HRESULT WINAPI CreatePixelShader(const void*, SIZE_T, void* linkage, ID3D11PixelShader**) = 0;  // 15
};

// ID3D11DeviceChild 3-6, then ID3D11DeviceContext from 7.
struct ID3D11DeviceContext : IUnknown {
    P(3) P(4) P(5) P(6)
    virtual void WINAPI VSSetConstantBuffers(UINT, UINT, ID3D11Buffer* const*) = 0;                 // 7
    virtual void WINAPI PSSetShaderResources(UINT, UINT, ID3D11ShaderResourceView* const*) = 0;     // 8
    virtual void WINAPI PSSetShader(ID3D11PixelShader*, void* const*, UINT) = 0;                    // 9
    P(10)
    virtual void WINAPI VSSetShader(ID3D11VertexShader*, void* const*, UINT) = 0;                   // 11
    P(12)
    virtual void WINAPI Draw(UINT count, UINT start) = 0;                                           // 13
    virtual HRESULT WINAPI Map(ID3D11Resource*, UINT, UINT, UINT, D3D11_MAPPED_SUBRESOURCE*) = 0;   // 14
    virtual void WINAPI Unmap(ID3D11Resource*, UINT) = 0;                                           // 15
    virtual void WINAPI PSSetConstantBuffers(UINT, UINT, ID3D11Buffer* const*) = 0;                 // 16
    virtual void WINAPI IASetInputLayout(void*) = 0;                                                // 17
    P(18) P(19) P(20) P(21) P(22) P(23)
    virtual void WINAPI IASetPrimitiveTopology(UINT) = 0;                                           // 24
    P(25) P(26) P(27) P(28) P(29) P(30) P(31) P(32)
    virtual void WINAPI OMSetRenderTargets(UINT, ID3D11RenderTargetView* const*, void* dsv) = 0;    // 33
    P(34) P(35) P(36) P(37) P(38) P(39) P(40) P(41) P(42) P(43)
    virtual void WINAPI RSSetViewports(UINT, const D3D11_VIEWPORT*) = 0;                            // 44
    P(45) P(46) P(47) P(48) P(49)
    virtual void WINAPI ClearRenderTargetView(ID3D11RenderTargetView*, const float[4]) = 0;         // 50
};

extern "C" __declspec(dllimport) HRESULT WINAPI D3D11CreateDeviceAndSwapChain(
    void* adapter, UINT driver_type, HINSTANCE software, UINT flags, const UINT* levels, UINT n_levels, UINT sdk,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, UINT* level, ID3D11DeviceContext**);

// ---- Direct3D 12 ----
typedef unsigned short UINT16;
struct D3D12_COMMAND_QUEUE_DESC {
    UINT Type;
    int Priority;
    UINT Flags, NodeMask;
};
struct D3D12_DESCRIPTOR_HEAP_DESC {
    UINT Type, NumDescriptors, Flags, NodeMask;
};
struct D3D12_CPU_DESCRIPTOR_HANDLE {
    SIZE_T ptr;
};
struct D3D12_GPU_DESCRIPTOR_HANDLE {
    UINT64 ptr;
};
struct D3D12_RANGE {
    SIZE_T Begin, End;
};
struct D3D12_RECT {
    LONG left, top, right, bottom;
};
struct D3D12_HEAP_PROPERTIES {
    UINT Type, CPUPageProperty, MemoryPoolPreference, CreationNodeMask, VisibleNodeMask;
};
struct D3D12_RESOURCE_DESC {
    UINT Dimension;
    UINT64 Alignment, Width;
    UINT Height;
    UINT16 DepthOrArraySize, MipLevels;
    DXGI_FORMAT Format;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT Layout, Flags;
};
struct D3D12_CLEAR_VALUE {
    DXGI_FORMAT Format;
    float Color[4];
};
struct D3D12_VERTEX_BUFFER_VIEW {
    UINT64 BufferLocation;
    UINT SizeInBytes, StrideInBytes;
};
struct D3D12_SUBRESOURCE_FOOTPRINT {
    DXGI_FORMAT Format;
    UINT Width, Height, Depth, RowPitch;
};
struct D3D12_PLACED_SUBRESOURCE_FOOTPRINT {
    UINT64 Offset;
    D3D12_SUBRESOURCE_FOOTPRINT Footprint;
};
struct ID3D12Resource;
struct D3D12_TEXTURE_COPY_LOCATION {
    ID3D12Resource* pResource;
    UINT Type;  // 0 subresource index, 1 placed footprint
    union {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT PlacedFootprint;
        UINT SubresourceIndex;
    };
};
struct D3D12_DESCRIPTOR_RANGE {
    UINT RangeType, NumDescriptors, BaseShaderRegister, RegisterSpace, OffsetInDescriptorsFromTableStart;
};
struct D3D12_ROOT_PARAMETER {
    UINT ParameterType;
    union {
        struct {
            UINT NumDescriptorRanges;
            const D3D12_DESCRIPTOR_RANGE* pDescriptorRanges;
        } DescriptorTable;
        struct {
            UINT ShaderRegister, RegisterSpace;
        } Descriptor;
    };
    UINT ShaderVisibility;
};
struct D3D12_ROOT_SIGNATURE_DESC {
    UINT NumParameters;
    const D3D12_ROOT_PARAMETER* pParameters;
    UINT NumStaticSamplers;
    const void* pStaticSamplers;
    UINT Flags;
};
struct D3D12_SHADER_BYTECODE {
    const void* pShaderBytecode;
    SIZE_T BytecodeLength;
};
struct D3D12_STREAM_OUTPUT_DESC {
    const void* pSODeclaration;
    UINT NumEntries;
    const UINT* pBufferStrides;
    UINT NumStrides, RasterizedStream;
};
struct D3D12_RENDER_TARGET_BLEND_DESC {
    BOOL BlendEnable, LogicOpEnable;
    UINT SrcBlend, DestBlend, BlendOp, SrcBlendAlpha, DestBlendAlpha, BlendOpAlpha, LogicOp;
    BYTE RenderTargetWriteMask;
};
struct D3D12_BLEND_DESC {
    BOOL AlphaToCoverageEnable, IndependentBlendEnable;
    D3D12_RENDER_TARGET_BLEND_DESC RenderTarget[8];
};
struct D3D12_RASTERIZER_DESC {
    UINT FillMode, CullMode;
    BOOL FrontCounterClockwise;
    int DepthBias;
    float DepthBiasClamp, SlopeScaledDepthBias;
    BOOL DepthClipEnable, MultisampleEnable, AntialiasedLineEnable;
    UINT ForcedSampleCount, ConservativeRaster;
};
struct D3D12_DEPTH_STENCILOP_DESC {
    UINT StencilFailOp, StencilDepthFailOp, StencilPassOp, StencilFunc;
};
struct D3D12_DEPTH_STENCIL_DESC {
    BOOL DepthEnable;
    UINT DepthWriteMask, DepthFunc;
    BOOL StencilEnable;
    BYTE StencilReadMask, StencilWriteMask;
    D3D12_DEPTH_STENCILOP_DESC FrontFace, BackFace;
};
struct D3D12_INPUT_LAYOUT_DESC {
    const void* pInputElementDescs;
    UINT NumElements;
};
struct D3D12_CACHED_PIPELINE_STATE {
    const void* pCachedBlob;
    SIZE_T CachedBlobSizeInBytes;
};
struct ID3D12RootSignature;
struct D3D12_GRAPHICS_PIPELINE_STATE_DESC {
    ID3D12RootSignature* pRootSignature;
    D3D12_SHADER_BYTECODE VS, PS, DS, HS, GS;
    D3D12_STREAM_OUTPUT_DESC StreamOutput;
    D3D12_BLEND_DESC BlendState;
    UINT SampleMask;
    D3D12_RASTERIZER_DESC RasterizerState;
    D3D12_DEPTH_STENCIL_DESC DepthStencilState;
    D3D12_INPUT_LAYOUT_DESC InputLayout;
    UINT IBStripCutValue, PrimitiveTopologyType, NumRenderTargets;
    DXGI_FORMAT RTVFormats[8];
    DXGI_FORMAT DSVFormat;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT NodeMask;
    D3D12_CACHED_PIPELINE_STATE CachedPSO;
    UINT Flags;
};
// ID3D12Object 3-6, ID3D12DeviceChild 7, ID3D12Resource: Map 8, Unmap 9, GetDesc 10, GetGPUVirtualAddress 11.
struct ID3D12Resource : IUnknown {
    P(3) P(4) P(5) P(6) P(7)
    virtual HRESULT WINAPI Map(UINT sub, const D3D12_RANGE*, void**) = 0;  // 8
    virtual void WINAPI Unmap(UINT sub, const D3D12_RANGE*) = 0;           // 9
    P(10)
    virtual UINT64 WINAPI GetGPUVirtualAddress() = 0;                      // 11
};
struct ID3D12RootSignature : IUnknown {};
struct ID3D12PipelineState : IUnknown {};
// ID3DBlob (ID3D10Blob): GetBufferPointer 3, GetBufferSize 4.
struct ID3DBlob : IUnknown {
    virtual void* WINAPI GetBufferPointer() = 0;  // 3
    virtual SIZE_T WINAPI GetBufferSize() = 0;    // 4
};
struct D3D12_RESOURCE_TRANSITION_BARRIER {
    ID3D12Resource* pResource;
    UINT Subresource, StateBefore, StateAfter;
};
struct D3D12_RESOURCE_BARRIER {
    UINT Type, Flags;
    union {
        D3D12_RESOURCE_TRANSITION_BARRIER Transition;
        void* pad[3];
    };
};
#define D3D12_COMMAND_LIST_TYPE_DIRECT 0u
#define D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV 0u
#define D3D12_DESCRIPTOR_HEAP_TYPE_RTV 2u
#define D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE 1u
#define D3D12_RESOURCE_STATE_PRESENT 0u
#define D3D12_RESOURCE_STATE_RENDER_TARGET 4u
#define D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE 0x80u
#define D3D12_RESOURCE_STATE_COPY_DEST 0x400u
#define D3D12_RESOURCE_STATE_COPY_SOURCE 0x800u
#define D3D12_RESOURCE_STATE_GENERIC_READ 0xac3u
#define D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES 0xffffffffu
#define D3D12_HEAP_TYPE_DEFAULT 1u
#define D3D12_HEAP_TYPE_UPLOAD 2u
#define D3D12_HEAP_TYPE_READBACK 3u
#define D3D12_RESOURCE_DIMENSION_BUFFER 1u
#define D3D12_RESOURCE_DIMENSION_TEXTURE2D 3u
#define D3D12_TEXTURE_LAYOUT_ROW_MAJOR 1u
#define D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET 1u
#define D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE 0u
#define D3D12_ROOT_PARAMETER_TYPE_CBV 2u
#define D3D12_DESCRIPTOR_RANGE_TYPE_SRV 0u
#define D3D_ROOT_SIGNATURE_VERSION_1 1u
#define D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE 3u
#define D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST 4u

struct ID3D12CommandAllocator : IUnknown {
    P(3) P(4) P(5) P(6) P(7)
    virtual HRESULT WINAPI Reset() = 0;  // 8
};
struct ID3D12Fence : IUnknown {
    P(3) P(4) P(5) P(6) P(7)
    virtual UINT64 WINAPI GetCompletedValue() = 0;                     // 8
    virtual HRESULT WINAPI SetEventOnCompletion(UINT64, HANDLE) = 0;   // 9
};
struct ID3D12DescriptorHeap : IUnknown {
    P(3) P(4) P(5) P(6) P(7) P(8)
    virtual D3D12_CPU_DESCRIPTOR_HANDLE WINAPI GetCPUDescriptorHandleForHeapStart() = 0;  // 9
    virtual D3D12_GPU_DESCRIPTOR_HANDLE WINAPI GetGPUDescriptorHandleForHeapStart() = 0;  // 10
};
// ID3D12Object 3-6, ID3D12DeviceChild 7, ID3D12CommandList::GetType 8, ID3D12GraphicsCommandList from 9.
struct ID3D12GraphicsCommandList : IUnknown {
    P(3) P(4) P(5) P(6) P(7) P(8)
    virtual HRESULT WINAPI Close() = 0;                                              // 9
    virtual HRESULT WINAPI Reset(ID3D12CommandAllocator*, ID3D12PipelineState*) = 0; // 10
    P(11)
    virtual void WINAPI DrawInstanced(UINT vertices, UINT instances, UINT first_vertex, UINT first_instance) = 0;  // 12
    P(13) P(14) P(15)
    virtual void WINAPI CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                          const D3D12_TEXTURE_COPY_LOCATION* src, const void* box) = 0;  // 16
    virtual void WINAPI CopyResource(ID3D12Resource* dst, ID3D12Resource* src) = 0;                       // 17
    P(18) P(19)
    virtual void WINAPI IASetPrimitiveTopology(UINT) = 0;                                                // 20
    virtual void WINAPI RSSetViewports(UINT, const D3D11_VIEWPORT*) = 0;                                 // 21
    virtual void WINAPI RSSetScissorRects(UINT, const D3D12_RECT*) = 0;                                  // 22
    P(23) P(24)
    virtual void WINAPI SetPipelineState(ID3D12PipelineState*) = 0;                                     // 25
    virtual void WINAPI ResourceBarrier(UINT, const D3D12_RESOURCE_BARRIER*) = 0;                        // 26
    P(27)
    virtual void WINAPI SetDescriptorHeaps(UINT, ID3D12DescriptorHeap* const*) = 0;                      // 28
    P(29)
    virtual void WINAPI SetGraphicsRootSignature(ID3D12RootSignature*) = 0;                              // 30
    P(31)
    virtual void WINAPI SetGraphicsRootDescriptorTable(UINT, D3D12_GPU_DESCRIPTOR_HANDLE) = 0;           // 32
    P(33) P(34) P(35) P(36) P(37)
    virtual void WINAPI SetGraphicsRootConstantBufferView(UINT, UINT64 gpu_va) = 0;                      // 38
    P(39) P(40) P(41) P(42) P(43)
    virtual void WINAPI IASetVertexBuffers(UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW*) = 0;     // 44
    P(45)
    virtual void WINAPI OMSetRenderTargets(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL single,
                                           const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) = 0;                  // 46
    P(47)
    virtual void WINAPI ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE, const float[4], UINT, const void*) = 0;  // 48
};
// Tiled resources (d3d12_tiled.cpp).
struct D3D12_TILED_RESOURCE_COORDINATE {
    UINT X, Y, Z, Subresource;
};
struct D3D12_TILE_REGION_SIZE {
    UINT NumTiles;
    BOOL UseBox;
    UINT Width;
    UINT16 Height, Depth;
};
struct D3D12_HEAP_DESC {
    UINT64 SizeInBytes;
    D3D12_HEAP_PROPERTIES Properties;
    UINT64 Alignment;
    UINT Flags;
};
struct D3D12_BOX {
    UINT left, top, front, right, bottom, back;
};
struct D3D12_FEATURE_DATA_D3D12_OPTIONS {  // D3D12_FEATURE_D3D12_OPTIONS (0)
    BOOL DoublePrecisionFloatShaderOps, OutputMergerLogicOp;
    UINT MinPrecisionSupport, TiledResourcesTier, ResourceBindingTier;
    BOOL PSSpecifiedStencilRefSupported, TypedUAVLoadAdditionalFormats, ROVsSupported;
    UINT ConservativeRasterizationTier, MaxGPUVirtualAddressBitsPerResource;
    BOOL StandardSwizzle64KBSupported;
    UINT CrossNodeSharingTier;
    BOOL CrossAdapterRowMajorTextureSupported, VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation;
    UINT ResourceHeapTier;
};
struct D3D12_FEATURE_DATA_FEATURE_LEVELS {  // D3D12_FEATURE_FEATURE_LEVELS (2)
    UINT NumFeatureLevels;
    const UINT* pFeatureLevelsRequested;
    UINT MaxSupportedFeatureLevel;
};
#define D3D12_FEATURE_D3D12_OPTIONS 0u
#define D3D12_FEATURE_FEATURE_LEVELS 2u
#define D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE 2u
#define D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES 0x44u
#define D3D12_TILE_RANGE_FLAG_NONE 0u
#define D3D12_TILE_RANGE_FLAG_NULL 1u
struct ID3D12Heap : IUnknown {};  // only Release is called

struct ID3D12CommandQueue : IUnknown {
    P(3) P(4) P(5) P(6) P(7)
    virtual void WINAPI UpdateTileMappings(ID3D12Resource*, UINT n_regions, const D3D12_TILED_RESOURCE_COORDINATE*,
                                           const D3D12_TILE_REGION_SIZE*, ID3D12Heap*, UINT n_ranges, const UINT* range_flags,
                                           const UINT* heap_starts, const UINT* range_counts, UINT flags) = 0;  // 8
    P(9)
    virtual void WINAPI ExecuteCommandLists(UINT, ID3D12GraphicsCommandList* const*) = 0;  // 10
    P(11) P(12) P(13)
    virtual HRESULT WINAPI Signal(ID3D12Fence*, UINT64) = 0;  // 14
};
struct ID3D12Device : IUnknown {
    P(3) P(4) P(5) P(6) P(7)
    virtual HRESULT WINAPI CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**) = 0;   // 8
    virtual HRESULT WINAPI CreateCommandAllocator(UINT type, REFIID, void**) = 0;                     // 9
    virtual HRESULT WINAPI CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**) = 0;  // 10
    P(11)
    virtual HRESULT WINAPI CreateCommandList(UINT node, UINT type, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID,
                                             void**) = 0;                                             // 12
    virtual HRESULT WINAPI CheckFeatureSupport(UINT feature, void* data, UINT size) = 0;              // 13
    virtual HRESULT WINAPI CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**) = 0;  // 14
    virtual UINT WINAPI GetDescriptorHandleIncrementSize(UINT type) = 0;                                 // 15
    virtual HRESULT WINAPI CreateRootSignature(UINT node, const void* blob, SIZE_T len, REFIID, void**) = 0;  // 16
    P(17)
    virtual void WINAPI CreateShaderResourceView(ID3D12Resource*, const void* desc, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;  // 18
    P(19)
    virtual void WINAPI CreateRenderTargetView(ID3D12Resource*, const void* desc, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;  // 20
    P(21) P(22) P(23) P(24) P(25) P(26)
    virtual HRESULT WINAPI CreateCommittedResource(const D3D12_HEAP_PROPERTIES*, UINT heap_flags, const D3D12_RESOURCE_DESC*,
                                                   UINT state, const D3D12_CLEAR_VALUE*, REFIID, void**) = 0;  // 27
    virtual HRESULT WINAPI CreateHeap(const D3D12_HEAP_DESC*, REFIID, void**) = 0;  // 28
    P(29)
    virtual HRESULT WINAPI CreateReservedResource(const D3D12_RESOURCE_DESC*, UINT state, const D3D12_CLEAR_VALUE*, REFIID,
                                                  void**) = 0;  // 30
    P(31) P(32) P(33) P(34) P(35)
    virtual HRESULT WINAPI CreateFence(UINT64, UINT flags, REFIID, void**) = 0;  // 36
};

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC*, UINT version,
                                                                           ID3DBlob** blob, ID3DBlob** error);
extern "C" __declspec(dllimport) HRESULT WINAPI D3D12CreateDevice(IUnknown* adapter, UINT level, REFIID, void**);
extern "C" __declspec(dllimport) HRESULT WINAPI CreateDXGIFactory1(REFIID, void**);

#undef P

// Interface ids (SDK values).
static const GUID kIID_ID3D11Texture2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID kIID_IDXGIFactory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
static const GUID kIID_IDXGISwapChain3 = {0x94d99bdb, 0xf1f8, 0x4ab0, {0xb2, 0x36, 0x7d, 0xa0, 0x17, 0x0e, 0xda, 0xb1}};
static const GUID kIID_ID3D12Device = {0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};
static const GUID kIID_ID3D12CommandQueue = {0x0ec870a6, 0x5d7e, 0x4c22, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed}};
static const GUID kIID_ID3D12CommandAllocator = {0x6102dee4, 0xaf59, 0x4b09, {0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24}};
static const GUID kIID_ID3D12GraphicsCommandList = {0x5b160d0f, 0xac1b, 0x4185, {0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55}};
static const GUID kIID_ID3D12DescriptorHeap = {0x8efb471d, 0x616c, 0x4f49, {0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51}};
static const GUID kIID_ID3D12Resource = {0x696442be, 0xa72e, 0x4059, {0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad}};
static const GUID kIID_ID3D12RootSignature = {0xc54a6b66, 0x72df, 0x4ee8, {0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14}};
static const GUID kIID_ID3D12PipelineState = {0x765a30f3, 0xf624, 0x4c6f, {0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45}};
static const GUID kIID_ID3D12Fence = {0x0a753dcf, 0xc4d8, 0x4b91, {0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76}};
static const GUID kIID_ID3D12Heap = {0x6b3b2502, 0x6e51, 0x45b3, {0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3}};

// ---- the tiny runtime both programs share (no CRT) ----
extern "C" int _fltused;
extern "C" void* memset(void*, int, SIZE_T);
extern "C" void* memcpy(void*, const void*, SIZE_T);
namespace wm {
void out(const char* fmt, ...);  // wsprintfA-formatted line to stdout (no floats: wsprintf has no %f)
int arg_int(const char* name, int def);  // "--name N" from the command line
bool arg_on(const char* name, bool def);  // "--name on|off|1|0" from the command line
HWND make_window(const char* title, int w, int h);
bool pump();  // false once the window is closed
}  // namespace wm
