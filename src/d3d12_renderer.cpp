// CameraFilters - D3D12 renderer.
//
// The filter passes are recorded into our own command list and submitted on
// the game's command queue (captured by the ExecuteCommandLists hook) right
// before the original Present, so ordering with the game's work is guaranteed
// by the queue itself. A fence serializes allocator reuse.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>
#include <dxgi1_4.h> // IDXGISwapChain3::GetCurrentBackBufferIndex
#include <d3d12.h>
#include <d3dx12.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "imgui.h"
#include "backends/imgui_impl_dx12.h"

#include "filter.h"
#include "hooks.h"
#include "settings.h"
#include "shaders_hlsl.h"
#include "logg.h"

namespace cfx {
namespace render {

namespace {

std::recursive_mutex g_mutex;

// Crash-loop guard state (see menu.cpp LoadSettingsFromIni). Armed before the
// first filtered frame, cleared once the filter has survived a few hundred
// frames. If the process dies in between, the next launch starts with the
// filter off instead of repeating the crash.
bool g_guardArmed = false;
bool g_guardStable = false;
unsigned g_guardFrames = 0;

typedef HRESULT(WINAPI* PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR,
                                        UINT, UINT, ID3DBlob**, ID3DBlob**);
PFN_D3DCompile GetD3DCompile()
{
    static PFN_D3DCompile p = nullptr;
    if (p)
        return p;
    HMODULE mod = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!mod)
        mod = LoadLibraryW(L"d3dcompiler_43.dll");
    if (!mod)
        return nullptr;
    p = reinterpret_cast<PFN_D3DCompile>(GetProcAddress(mod, "D3DCompile"));
    return p;
}

bool CompileShader(const char* src, const char* entry, const char* profile, ID3DBlob** out)
{
    PFN_D3DCompile pCompile = GetD3DCompile();
    if (!pCompile)
        return false;
    ID3DBlob* err = nullptr;
    HRESULT hr = pCompile(src, strlen(src), "CameraFilters", nullptr, nullptr, entry, profile, 0, 0, out, &err);
    if (FAILED(hr)) {
        if (err)
            err->Release();
        return false;
    }
    if (err)
        err->Release();
    return true;
}

template <typename T>
void ReleaseIf(T*& p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

ID3D12Resource* CreateRenderTarget(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt)
{
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {};
    cv.Format = fmt;
    cv.Color[3] = 1.0f;
    auto hp = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                            IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}

shaders::CBFormatFlags ResolveDxgiFormatFlags(IDXGISwapChain* sc, DXGI_FORMAT fmt)
{
    shaders::CBFormatFlags f;
    if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
        DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (hooks::QuerySwapChainColorSpace(sc, &cs)) {
            f.isPq = (cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                      cs == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020);
        } else {
            f.isPq = true;
        }
    } else if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        f.isScRgb = true;
    } else if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
        f.isSrgbUnorm = true;
    }
    f.allowMerged = true; // single-pass path is implemented on D3D12
    return f;
}

class D3D12Renderer final : public Renderer {
public:
    D3D12Renderer() { api = RenderApi::D3D12; }
    ~D3D12Renderer() override
    {
        WaitGpuIdle();
        DestroyAll();
    }

    void OnPresent(IDXGISwapChain* swapChain) override;
    void OnPreResize(IDXGISwapChain* swapChain) override;
    void OnResize(IDXGISwapChain* swapChain) override;

private:
    bool EnsurePipeline(ID3D12Device* dev, DXGI_FORMAT fmt, UINT w, UINT h);
    void MaybeRefreshLut(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, int slot);
    void RecordPasses(ID3D12GraphicsCommandList* cl, IDXGISwapChain* swapChain, ID3D12Resource* backbuffer,
                      UINT bbIndex, int slot, UINT w, UINT h);
    void EnsureImGui(ID3D12Device* dev);
    void WaitGpuIdle();
    void DestroyAll();

    // Descriptor heap layout:
    // SRV: 0..15 back buffers, 16 rt1, 17 bloom0, 18 bloom1, 19 LUT 3D,
    //      20..47 ImGui (recycled via free list).
    // RTV: 0..15 back buffers, 16 rt1, 17 bloom0, 18 bloom1.
    static constexpr int kMaxBuffers = 16;
    static constexpr UINT kSrvRt1 = 16;
    static constexpr UINT kSrvBloom0 = 17;
    static constexpr UINT kSrvBloom1 = 18;
    static constexpr UINT kSrvLut = 19;
    static constexpr UINT kSrvImGuiFirst = 20;
    static constexpr UINT kSrvHeapSize = 48;
    static constexpr UINT kRtvRt1 = 16;
    static constexpr UINT kRtvBloom0 = 17;
    static constexpr UINT kRtvBloom1 = 18;
    static constexpr UINT kRtvHeapSize = 20;

    ID3D12Device* dev_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    // Several frames in flight: kSlots lets the CPU run ahead and only waits
    // when a slot is reused. Each slot owns its own allocator, command list,
    // staging LUT upload buffer (if any), and 2x256B constant buffer slices
    // (full-res + half-res for bloom blur).
    static constexpr int kSlots = 4;
    static constexpr UINT kCbSliceBytes = 256;
    static constexpr UINT kCbSlicesPerSlot = 2; // 0 = full-res, 1 = half-res
    ID3D12CommandAllocator* allocs_[kSlots] = {};
    ID3D12GraphicsCommandList* lists_[kSlots] = {};
    ID3D12Resource* lutStaging_[kSlots] = {};
    UINT64 slotFence_[kSlots] = {};
    int slot_ = 0;
    ID3D12Fence* fence_ = nullptr;
    HANDLE fenceEvent_ = nullptr;
    UINT64 fenceValue_ = 0;

    // GPU timestamps: two per command slot (filter start/end).
    ID3D12QueryHeap* timestampHeap_ = nullptr;
    ID3D12Resource* timestampReadback_ = nullptr;
    UINT64 timestampFreq_ = 0;
    bool timestampPending_[kSlots] = {};

    ID3D12RootSignature* rootSig_ = nullptr;
    ID3D12PipelineState* psoFinal_ = nullptr;
    ID3D12PipelineState* psoBright_ = nullptr;
    ID3D12PipelineState* psoBlurH_ = nullptr;
    ID3D12PipelineState* psoBlurV_ = nullptr;
    ID3D12PipelineState* psoComposite_ = nullptr;

    ID3D12DescriptorHeap* rtvHeap_ = nullptr;
    ID3D12DescriptorHeap* srvHeap_ = nullptr;
    UINT rtvInc_ = 0;
    UINT srvInc_ = 0;

    D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase_ = {};
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase_ = {};
    D3D12_CPU_DESCRIPTOR_HANDLE rtvCpuBase_ = {};

    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT i) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = srvCpuBase_;
        h.ptr += static_cast<UINT64>(i) * srvInc_;
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT i) const
    {
        D3D12_GPU_DESCRIPTOR_HANDLE h = srvGpuBase_;
        h.ptr += static_cast<UINT64>(i) * srvInc_;
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE RtvCpu(UINT i) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvCpuBase_;
        h.ptr += static_cast<UINT64>(i) * rtvInc_;
        return h;
    }

    ID3D12Resource* rt1_ = nullptr;
    ID3D12Resource* bloom0_ = nullptr;
    ID3D12Resource* bloom1_ = nullptr;
    ID3D12Resource* white3d_ = nullptr; // 1x1x1 3D dummy for tLut
    ID3D12Resource* lutTex_ = nullptr;
    ID3D12Resource* cbUpload_ = nullptr;
    shaders::CB* cbMap_ = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS cbGpuBase_ = 0;

    // Back buffer resources the per-index descriptors currently point at.
    ID3D12Resource* bbRes_[kMaxBuffers] = {};
    UINT w_ = 0;
    UINT h_ = 0;
    DXGI_FORMAT fmt_ = DXGI_FORMAT_UNKNOWN;
    int lutSize_ = 0;
    uint64_t lutGen_ = 0;
    float peakNits_ = 1000.0f;
    unsigned long long lastPresentTime_ = 0;
    UINT lastBbIndex_ = ~0u;
    unsigned frame_ = 0;
    bool imguiInited_ = false;
    bool ready_ = false;
    bool failed_ = false;
    UINT imguiSrvIndex_ = kSrvImGuiFirst;
    std::vector<UINT> imguiSrvFree_;

    static void SrvAlloc(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
    {
        D3D12Renderer* self = static_cast<D3D12Renderer*>(info->UserData);
        *cpu = {};
        *gpu = {};
        if (!self || !self->srvHeap_)
            return;
        UINT i = 0;
        if (!self->imguiSrvFree_.empty()) {
            i = self->imguiSrvFree_.back();
            self->imguiSrvFree_.pop_back();
        } else if (self->imguiSrvIndex_ < kSrvHeapSize) {
            i = self->imguiSrvIndex_++;
        } else {
            return;
        }
        *cpu = self->SrvCpu(i);
        *gpu = self->SrvGpu(i);
    }
    static void ShutdownImGuiCb(void* p)
    {
        if (p)
            static_cast<D3D12Renderer*>(p)->ShutdownImGui();
    }
    void ShutdownImGui();
    static void SrvFree(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE)
    {
        D3D12Renderer* self = static_cast<D3D12Renderer*>(info->UserData);
        if (!self || !self->srvHeap_ || !self->srvInc_ || cpu.ptr < self->srvCpuBase_.ptr)
            return;
        const UINT64 offset = cpu.ptr - self->srvCpuBase_.ptr;
        if (offset % self->srvInc_ != 0)
            return;
        const UINT idx = static_cast<UINT>(offset / self->srvInc_);
        if (idx >= kSrvImGuiFirst && idx < kSrvHeapSize)
            self->imguiSrvFree_.push_back(idx);
    }
};

void D3D12Renderer::WaitGpuIdle()
{
    if (fence_ && fenceValue_ && fence_->GetCompletedValue() < fenceValue_) {
        fence_->SetEventOnCompletion(fenceValue_, fenceEvent_);
        WaitForSingleObject(fenceEvent_, INFINITE);
    }
}

void D3D12Renderer::ShutdownImGui()
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (!imguiInited_)
        return;
    WaitGpuIdle();
    ImGuiContext* prevCtx = ImGui::GetCurrentContext();
    menu::MakeCurrent();
    ImGui_ImplDX12_Shutdown();
    ImGui::SetCurrentContext(prevCtx);
    imguiInited_ = false;
    imguiSrvIndex_ = kSrvImGuiFirst;
    imguiSrvFree_.clear();
    menu::ReleaseRendererBackend(this);
}

void D3D12Renderer::DestroyAll()
{
    ShutdownImGui();
    if (cbMap_) {
        cbUpload_->Unmap(0, nullptr);
        cbMap_ = nullptr;
    }
    cbGpuBase_ = 0;
    ReleaseIf(cbUpload_);
    ReleaseIf(lutTex_);
    lutSize_ = 0;
    lutGen_ = 0;
    ReleaseIf(white3d_);
    ReleaseIf(bloom1_);
    ReleaseIf(bloom0_);
    ReleaseIf(rt1_);
    ReleaseIf(srvHeap_);
    ReleaseIf(rtvHeap_);
    ReleaseIf(psoComposite_);
    ReleaseIf(psoBlurV_);
    ReleaseIf(psoBlurH_);
    ReleaseIf(psoBright_);
    ReleaseIf(psoFinal_);
    ReleaseIf(rootSig_);
    for (int i = 0; i < kSlots; ++i) {
        ReleaseIf(lutStaging_[i]);
        ReleaseIf(lists_[i]);
        ReleaseIf(allocs_[i]);
        slotFence_[i] = 0;
    }
    slot_ = 0;
    ReleaseIf(timestampReadback_);
    ReleaseIf(timestampHeap_);
    timestampFreq_ = 0;
    for (int i = 0; i < kSlots; ++i)
        timestampPending_[i] = false;
    ReleaseIf(fence_);
    if (fenceEvent_) {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
    ReleaseIf(dev_);
    for (int i = 0; i < kMaxBuffers; ++i)
        bbRes_[i] = nullptr;
    ready_ = false;
}

void D3D12Renderer::MaybeRefreshLut(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, int slot)
{
    if (filter::detail::LutGeneration() == lutGen_)
        return;

    std::vector<float> data;
    int size = 0;
    uint64_t gen = 0;
    filter::detail::GetLutSnapshot(data, size, gen);

    // Wait for earlier in-flight frames before replacing kSrvLut and freeing old lutTex_.
    WaitGpuIdle();
    ReleaseIf(lutTex_);
    ReleaseIf(lutStaging_[slot]);
    lutSize_ = 0;

    if (size >= 2 && !data.empty()) {
        // Upload to a DEFAULT-heap 3D texture via an upload staging buffer
        // (D3D12 does not allow Texture3D resources directly on UPLOAD heaps).
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        d.Width = static_cast<UINT64>(size);
        d.Height = static_cast<UINT>(size);
        d.DepthOrArraySize = static_cast<UINT16>(size);
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.SampleDesc.Count = 1;

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
        UINT numRows = 0;
        UINT64 rowBytes = 0;
        UINT64 totalBytes = 0;
        dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);

        auto dhp = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
        auto uhp = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
        auto sbd = CD3DX12_RESOURCE_DESC::Buffer(totalBytes);

        ID3D12Resource* tex = nullptr;
        ID3D12Resource* staging = nullptr;
        if (SUCCEEDED(dev->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &d,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex))) &&
            SUCCEEDED(dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &sbd,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&staging)))) {
            BYTE* mapped = nullptr;
            if (SUCCEEDED(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) && mapped) {
                const UINT64 slicePitch = static_cast<UINT64>(fp.Footprint.RowPitch) * fp.Footprint.Height;
                for (int z = 0; z < size; ++z) {
                    for (int y = 0; y < size; ++y) {
                        float* dstRow = reinterpret_cast<float*>(
                            mapped + fp.Offset + static_cast<UINT64>(z) * slicePitch +
                            static_cast<UINT64>(y) * fp.Footprint.RowPitch);
                        const size_t srcBase =
                            (static_cast<size_t>(z) * size * size + static_cast<size_t>(y) * size) * 3;
                        for (int x = 0; x < size; ++x) {
                            dstRow[x * 4 + 0] = data[srcBase + x * 3 + 0];
                            dstRow[x * 4 + 1] = data[srcBase + x * 3 + 1];
                            dstRow[x * 4 + 2] = data[srcBase + x * 3 + 2];
                            dstRow[x * 4 + 3] = 1.0f;
                        }
                    }
                }
                staging->Unmap(0, nullptr);

                D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
                dstLoc.pResource = tex;
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = 0;

                D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
                srcLoc.pResource = staging;
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcLoc.PlacedFootprint = fp;

                cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
                auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(tex, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                cl->ResourceBarrier(1, &barrier);

                dev->CreateShaderResourceView(tex, nullptr, SrvCpu(kSrvLut));
                lutTex_ = tex;
                lutStaging_[slot] = staging;
                lutSize_ = size;
                tex = nullptr;
                staging = nullptr;
            }
        }
        ReleaseIf(tex);
        ReleaseIf(staging);
    }

    if (lutSize_ == 0 && white3d_) {
        dev->CreateShaderResourceView(white3d_, nullptr, SrvCpu(kSrvLut));
    }
    lutGen_ = gen;
}

bool D3D12Renderer::EnsurePipeline(ID3D12Device* dev, DXGI_FORMAT fmt, UINT w, UINT h)
{
    if (ready_ && dev_ == dev && fmt_ == fmt && w_ == w && h_ == h)
        return true;
    if (failed_ && dev_ == dev && fmt_ == fmt && w_ == w && h_ == h)
        return false;
    WaitGpuIdle();
    DestroyAll();
    failed_ = false;
    dev_ = dev;
    dev_->AddRef();
    fmt_ = fmt;
    w_ = w;
    h_ = h;

    auto fail = [this](const char* what, long hr) {
        failed_ = true;
        logg::Write("D3D12 pipeline FAILED at %s (hr=0x%08lX fmt=%d %ux%u); camera filters stay off",
                    what, static_cast<unsigned long>(static_cast<unsigned>(hr)), static_cast<int>(fmt_), w_, h_);
        return false;
    };

    ID3DBlob* vsBlob = nullptr;
    if (!CompileShader(shaders::kVsSrc, "VSMain", "vs_5_0", &vsBlob))
        return fail("vertex shader compile", 0);

    D3D12_DESCRIPTOR_RANGE srvRanges[3] = {};
    for (int i = 0; i < 3; ++i) {
        srvRanges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRanges[i].NumDescriptors = 1;
        srvRanges[i].BaseShaderRegister = 10 + i;
        srvRanges[i].RegisterSpace = 0;
        srvRanges[i].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    }

    D3D12_ROOT_PARAMETER params[4] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[0].Descriptor.RegisterSpace = 0;
    params[0].Descriptor.ShaderRegister = 10;
    for (int i = 0; i < 3; ++i) {
        params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[1 + i].DescriptorTable.pDescriptorRanges = &srvRanges[i];
    }

    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ShaderRegister = 10;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
    rsDesc.NumParameters = 4;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 1;
    rsDesc.pStaticSamplers = &sampler;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob* rsBlob = nullptr;
    ID3DBlob* rsErr = nullptr;
    HRESULT rsHr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr);
    if (SUCCEEDED(rsHr))
        rsHr = dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rootSig_));
    if (FAILED(rsHr)) {
        if (rsErr)
            rsErr->Release();
        if (rsBlob)
            rsBlob->Release();
        vsBlob->Release();
        return fail("root signature", rsHr);
    }
    if (rsErr)
        rsErr->Release();
    rsBlob->Release();

    struct PsEntry {
        ID3D12PipelineState** out;
        const char* src;
    };
    PsEntry entries[] = {
        { &psoFinal_, shaders::kPsFinal },     { &psoBright_, shaders::kPsBright },
        { &psoBlurH_, shaders::kPsBlurH },     { &psoBlurV_, shaders::kPsBlurV },
        { &psoComposite_, shaders::kPsComposite },
    };
    for (auto& e : entries) {
        ID3DBlob* psBlob = nullptr;
        if (!CompileShader(e.src, "PSMain", "ps_5_0", &psBlob)) {
            vsBlob->Release();
            return fail("pixel shader compile", 0);
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = rootSig_;
        d.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
        d.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
        d.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
        d.SampleMask = UINT_MAX;
        d.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.DepthStencilState.DepthEnable = FALSE;
        d.DepthStencilState.StencilEnable = FALSE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = fmt;
        d.SampleDesc.Count = 1;
        HRESULT psoHr = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(e.out));
        if (FAILED(psoHr)) {
            psBlob->Release();
            vsBlob->Release();
            return fail("pipeline state object", psoHr);
        }
        psBlob->Release();
    }
    vsBlob->Release();

    for (int i = 0; i < kSlots; ++i) {
        HRESULT sh = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs_[i]));
        if (SUCCEEDED(sh))
            sh = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs_[i], nullptr,
                                        IID_PPV_ARGS(&lists_[i]));
        if (FAILED(sh))
            return fail("command list", sh);
        lists_[i]->Close();
        slotFence_[i] = 0;
    }
    slot_ = 0;
    HRESULT fh = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(fh))
        return fail("fence", fh);
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fenceValue_ = 0;

    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc = {};
    rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = kRtvHeapSize;
    rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    HRESULT hh = dev->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap_));
    if (FAILED(hh))
        return fail("RTV heap", hh);
    D3D12_DESCRIPTOR_HEAP_DESC srvDesc = {};
    srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvDesc.NumDescriptors = kSrvHeapSize;
    srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hh = dev->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&srvHeap_));
    if (FAILED(hh))
        return fail("SRV heap", hh);
    rtvInc_ = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    srvInc_ = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    srvHeap_->GetCPUDescriptorHandleForHeapStart(&srvCpuBase_);
    srvHeap_->GetGPUDescriptorHandleForHeapStart(&srvGpuBase_);
    rtvHeap_->GetCPUDescriptorHandleForHeapStart(&rtvCpuBase_);
    imguiSrvIndex_ = kSrvImGuiFirst;
    imguiSrvFree_.clear();

    rt1_ = CreateRenderTarget(dev, w, h, fmt);
    bloom0_ = CreateRenderTarget(dev, w > 1 ? w / 2 : 1, h > 1 ? h / 2 : 1, fmt);
    bloom1_ = CreateRenderTarget(dev, w > 1 ? w / 2 : 1, h > 1 ? h / 2 : 1, fmt);
    if (!rt1_ || !bloom0_ || !bloom1_)
        return fail("intermediate textures", 0);
    dev->CreateShaderResourceView(rt1_, nullptr, SrvCpu(kSrvRt1));
    dev->CreateShaderResourceView(bloom0_, nullptr, SrvCpu(kSrvBloom0));
    dev->CreateShaderResourceView(bloom1_, nullptr, SrvCpu(kSrvBloom1));
    dev->CreateRenderTargetView(rt1_, nullptr, RtvCpu(kRtvRt1));
    dev->CreateRenderTargetView(bloom0_, nullptr, RtvCpu(kRtvBloom0));
    dev->CreateRenderTargetView(bloom1_, nullptr, RtvCpu(kRtvBloom1));

    // 1x1x1 3D dummy for tLut (declared Texture3D in the shader).
    D3D12_RESOURCE_DESC w3 = {};
    w3.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    w3.Width = w3.Height = w3.DepthOrArraySize = 1;
    w3.MipLevels = 1;
    w3.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    w3.SampleDesc.Count = 1;
    auto dhp = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    HRESULT wh = dev->CreateCommittedResource(&dhp, D3D12_HEAP_FLAG_NONE, &w3, D3D12_RESOURCE_STATE_COMMON,
                                              nullptr, IID_PPV_ARGS(&white3d_));
    if (FAILED(wh))
        return fail("white 3D dummy", wh);
    dev->CreateShaderResourceView(white3d_, nullptr, SrvCpu(kSrvLut));

    // Ring-buffered constant buffer (kSlots * 2 * 256 bytes): avoids overwriting
    // CB data still read by in-flight frames AND gives half-res blur passes their
    // own half-res texelSize slice.
    static constexpr UINT kCbTotalBytes = kSlots * kCbSlicesPerSlot * kCbSliceBytes;
    auto uhp = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
    auto ubd = CD3DX12_RESOURCE_DESC::Buffer(kCbTotalBytes);
    HRESULT ch = dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &ubd,
                                              D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                              IID_PPV_ARGS(&cbUpload_));
    if (FAILED(ch))
        return fail("constant buffer", ch);
    if (FAILED(cbUpload_->Map(0, nullptr, reinterpret_cast<void**>(&cbMap_))))
        return fail("constant buffer map", 0);
    cbGpuBase_ = cbUpload_->GetGPUVirtualAddress();

    // Optional GPU timing. Failure is non-fatal: the menu simply shows N/A.
    D3D12_QUERY_HEAP_DESC qh = {};
    qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qh.Count = kSlots * 2;
    if (SUCCEEDED(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&timestampHeap_)))) {
        auto rhp = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
        auto rbd = CD3DX12_RESOURCE_DESC::Buffer(kSlots * 2 * sizeof(UINT64));
        if (FAILED(dev->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rbd,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&timestampReadback_)))) {
            ReleaseIf(timestampHeap_);
        }
    } else {
        timestampHeap_ = nullptr;
    }
    if (!timestampHeap_ || !timestampReadback_)
        filter::SetGpuTimingSupported(false);

    ready_ = true;
    failed_ = false;
    logg::Write("D3D12 pipeline ready (fmt=%d %ux%u, %d command slots)", static_cast<int>(fmt_), w_, h_, kSlots);
    return true;
}

void D3D12Renderer::EnsureImGui(ID3D12Device* dev)
{
    if (imguiInited_)
        return;
    menu::MakeCurrent();
    menu::ClaimRendererBackend(this, &D3D12Renderer::ShutdownImGuiCb);
    ImGui_ImplDX12_InitInfo info;
    info.Device = dev;
    info.CommandQueue = queue_;
    info.NumFramesInFlight = kSlots;
    info.RTVFormat = fmt_;
    info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    info.UserData = this;
    info.SrvDescriptorHeap = srvHeap_;
    info.SrvDescriptorAllocFn = &D3D12Renderer::SrvAlloc;
    info.SrvDescriptorFreeFn = &D3D12Renderer::SrvFree;
    if (ImGui_ImplDX12_Init(&info)) {
        imguiInited_ = true;
        menu::SetActiveBackend(RenderApi::D3D12);
        logg::Write("ImGui backend initialized (D3D12)");
    } else {
        menu::ReleaseRendererBackend(this);
        logg::Write("ImGui_ImplDX12_Init FAILED");
    }
}

void D3D12Renderer::RecordPasses(ID3D12GraphicsCommandList* cl, IDXGISwapChain* swapChain, ID3D12Resource* backbuffer,
                                 UINT bbIndex, int slot, UINT w, UINT h)
{
    const UINT hw = w > 1 ? w / 2 : 1;
    const UINT hh = h > 1 ? h / 2 : 1;

    shaders::CB cbFull = {};
    const auto fmtFlags = ResolveDxgiFormatFlags(swapChain, fmt_);
    static bool loggedFlags = false;
    if (!loggedFlags) {
        loggedFlags = true;
        logg::Write("D3D12 HDR: pq=%d scrgb=%d srgbUnorm=%d peak=%.0f nits", fmtFlags.isPq ? 1 : 0,
                    fmtFlags.isScRgb ? 1 : 0, fmtFlags.isSrgbUnorm ? 1 : 0, peakNits_);
    }
    shaders::FillCB(cbFull, g_settings, frame_++, w, h, lutSize_, peakNits_, fmtFlags);
    static bool loggedPath = false;
    if (!loggedPath) {
        loggedPath = true;
        logg::Write("D3D12 path: %s", (cbFull.flags & shaders::FLAG_MERGED) ? "single-pass (merged)"
                                                                          : "two-pass");
    }
    const bool bloomOn = (cbFull.flags & shaders::FLAG_BLOOM) != 0;

    const UINT fullSlice = static_cast<UINT>(slot) * kCbSlicesPerSlot;
    const UINT halfSlice = fullSlice + 1;
    memcpy(cbMap_ + fullSlice, &cbFull, sizeof(cbFull));

    if (bloomOn) {
        shaders::CB cbHalf = cbFull;
        cbHalf.tsX = 1.0f / static_cast<float>(hw);
        cbHalf.tsY = 1.0f / static_cast<float>(hh);
        memcpy(cbMap_ + halfSlice, &cbHalf, sizeof(cbHalf));
    }

    const D3D12_GPU_VIRTUAL_ADDRESS cbFullGpu = cbGpuBase_ + static_cast<UINT64>(fullSlice) * kCbSliceBytes;
    const D3D12_GPU_VIRTUAL_ADDRESS cbHalfGpu = cbGpuBase_ + static_cast<UINT64>(halfSlice) * kCbSliceBytes;

    D3D12_VIEWPORT fullVp = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f };
    D3D12_VIEWPORT halfVp = { 0.0f, 0.0f, static_cast<float>(hw), static_cast<float>(hh), 0.0f, 1.0f };
    D3D12_RECT fullSc = { 0, 0, static_cast<LONG>(w), static_cast<LONG>(h) };
    D3D12_RECT halfSc = { 0, 0, static_cast<LONG>(hw), static_cast<LONG>(hh) };

    // Back buffer: PRESENT -> SRV
    auto b0 = CD3DX12_RESOURCE_BARRIER::Transition(backbuffer, D3D12_RESOURCE_STATE_PRESENT,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cl->ResourceBarrier(1, &b0);

    ID3D12DescriptorHeap* heaps[] = { srvHeap_ };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(rootSig_);
    cl->SetGraphicsRootConstantBufferView(0, cbFullGpu);
    cl->SetGraphicsRootDescriptorTable(2, SrvGpu(kSrvLut));
    cl->SetGraphicsRootDescriptorTable(3, SrvGpu(kSrvBloom0));
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // Pass 1: grade -> rt1 (reads the current back buffer)
    cl->SetGraphicsRootDescriptorTable(1, SrvGpu(bbIndex));
    D3D12_CPU_DESCRIPTOR_HANDLE hRt1 = RtvCpu(kRtvRt1);
    cl->OMSetRenderTargets(1, &hRt1, FALSE, nullptr);
    cl->RSSetViewports(1, &fullVp);
    cl->RSSetScissorRects(1, &fullSc);
    cl->SetPipelineState(psoFinal_);
    cl->DrawInstanced(3, 1, 0, 0);

    if (cbFull.flags & shaders::FLAG_MERGED) {
        // The final pass already tone mapped/encoded. Copy rt1 to the back
        // buffer and skip bright/blur/composite (bloom is off in this path).
        auto m0 = CD3DX12_RESOURCE_BARRIER::Transition(rt1_, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                       D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto m1 = CD3DX12_RESOURCE_BARRIER::Transition(backbuffer, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                       D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_RESOURCE_BARRIER m01[] = { m0, m1 };
        cl->ResourceBarrier(2, m01);
        cl->CopyResource(backbuffer, rt1_);
        auto m2 = CD3DX12_RESOURCE_BARRIER::Transition(backbuffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto m3 = CD3DX12_RESOURCE_BARRIER::Transition(rt1_, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_RESOURCE_BARRIER m23[] = { m2, m3 };
        cl->ResourceBarrier(2, m23);
        return;
    }

    // rt1: RT -> SRV
    auto b1 = CD3DX12_RESOURCE_BARRIER::Transition(rt1_, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cl->ResourceBarrier(1, &b1);

    if (bloomOn) {
        // Pass 2: brightpass rt1 -> bloom0
        cl->SetGraphicsRootDescriptorTable(1, SrvGpu(kSrvRt1));
        D3D12_CPU_DESCRIPTOR_HANDLE hBloom0 = RtvCpu(kRtvBloom0);
        cl->OMSetRenderTargets(1, &hBloom0, FALSE, nullptr);
        cl->RSSetViewports(1, &halfVp);
        cl->RSSetScissorRects(1, &halfSc);
        cl->SetPipelineState(psoBright_);
        cl->DrawInstanced(3, 1, 0, 0);

        // Pass 3/4: separable blur with half-res texel size
        cl->SetGraphicsRootConstantBufferView(0, cbHalfGpu);

        auto b2 = CD3DX12_RESOURCE_BARRIER::Transition(bloom0_, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b2);
        cl->SetGraphicsRootDescriptorTable(1, SrvGpu(kSrvBloom0));
        D3D12_CPU_DESCRIPTOR_HANDLE hBloom1 = RtvCpu(kRtvBloom1);
        cl->OMSetRenderTargets(1, &hBloom1, FALSE, nullptr);
        cl->SetPipelineState(psoBlurH_);
        cl->DrawInstanced(3, 1, 0, 0);

        auto b3 = CD3DX12_RESOURCE_BARRIER::Transition(bloom1_, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        auto b4 = CD3DX12_RESOURCE_BARRIER::Transition(bloom0_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_RESOURCE_BARRIER barriers34[] = { b3, b4 };
        cl->ResourceBarrier(2, barriers34);
        cl->SetGraphicsRootDescriptorTable(1, SrvGpu(kSrvBloom1));
        D3D12_CPU_DESCRIPTOR_HANDLE hBloom0b = RtvCpu(kRtvBloom0);
        cl->OMSetRenderTargets(1, &hBloom0b, FALSE, nullptr);
        cl->SetPipelineState(psoBlurV_);
        cl->DrawInstanced(3, 1, 0, 0);

        auto b5 = CD3DX12_RESOURCE_BARRIER::Transition(bloom0_, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b5);

        // Restore full-res CB for composite
        cl->SetGraphicsRootConstantBufferView(0, cbFullGpu);
    }

    // Pass 5: composite rt1 (+bloom) -> back buffer
    auto b6 = CD3DX12_RESOURCE_BARRIER::Transition(backbuffer, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                   D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->ResourceBarrier(1, &b6);
    cl->SetGraphicsRootDescriptorTable(1, SrvGpu(kSrvRt1));
    D3D12_CPU_DESCRIPTOR_HANDLE hBb = RtvCpu(bbIndex);
    cl->OMSetRenderTargets(1, &hBb, FALSE, nullptr);
    cl->RSSetViewports(1, &fullVp);
    cl->RSSetScissorRects(1, &fullSc);
    cl->SetPipelineState(psoComposite_);
    cl->DrawInstanced(3, 1, 0, 0);

    // Normalize intermediate states for the next frame.
    auto b7 = CD3DX12_RESOURCE_BARRIER::Transition(rt1_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                   D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->ResourceBarrier(1, &b7);
    if (bloomOn) {
        auto b8 = CD3DX12_RESOURCE_BARRIER::Transition(bloom0_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto b9 = CD3DX12_RESOURCE_BARRIER::Transition(bloom1_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_RESOURCE_BARRIER barriers89[] = { b8, b9 };
        cl->ResourceBarrier(2, barriers89);
    }
}

void D3D12Renderer::OnPreResize(IDXGISwapChain*)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    WaitGpuIdle();
    DestroyAll();
    failed_ = false;
}

void D3D12Renderer::OnResize(IDXGISwapChain*)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    failed_ = false;
}

void D3D12Renderer::OnPresent(IDXGISwapChain* swapChain)
{
    std::lock_guard<std::recursive_mutex> lk(g_mutex);
    if (!swapChain)
        return;

    const bool wantFilter = g_settings.enabled && !filter::CompareActive();
    const bool wantMenu = menu::IsOpen();
    // Turning the filter off is not a crash: clear the guard so the next launch
    // does not start disabled.
    if (!wantFilter && g_guardArmed) {
        g_guardArmed = false;
        g_guardStable = false;
        g_guardFrames = 0;
        settings::SetInt("FilterGuard", 0);
    }
    if (!wantFilter && !wantMenu)
        return; // zero-overhead passthrough

    // Each swap chain may present on its own queue (OptiScaler FG creates a
    // secondary swap chain with a dedicated DIRECT queue). Submit there, not on
    // the primary queue, or the device is removed on the first FG frame.
    ID3D12CommandQueue* queue = hooks::D3D12QueueForSwapChain(swapChain);
    if (!queue) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            logg::Write("D3D12 renderer: no game command queue captured yet, skipping");
        }
        return;
    }

    ID3D12Device* dev = nullptr;
    if (FAILED(swapChain->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dev))) || !dev) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            logg::Write("D3D12 renderer: could not get the swap chain's device, skipping");
        }
        return;
    }
    ID3D12Device* qdev = nullptr;
    const bool sameDevice =
        SUCCEEDED(queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&qdev))) && qdev == dev;
    if (qdev)
        qdev->Release();
    if (!sameDevice) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            logg::Write("D3D12 renderer: captured queue (%p) is on a different device than the swap chain; "
                        "skipping the filter instead of removing the device",
                        queue);
        }
        dev->Release();
        return;
    }
    queue_ = queue;
    if (!timestampFreq_)
        queue_->GetTimestampFrequency(&timestampFreq_);
    peakNits_ = g_settings.hdrPeakNits > 0.0f ? g_settings.hdrPeakNits : hooks::QueryDisplayPeakNits(swapChain);

    UINT bbIndex = 0;
    {
        IDXGISwapChain3* sc3 = nullptr;
        if (SUCCEEDED(swapChain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&sc3))) && sc3) {
            bbIndex = sc3->GetCurrentBackBufferIndex();
            sc3->Release();
        }
    }
    if (bbIndex >= static_cast<UINT>(kMaxBuffers)) {
        dev->Release();
        return;
    }

    ID3D12Resource* bb = nullptr;
    if (FAILED(swapChain->GetBuffer(bbIndex, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&bb))) || !bb) {
        dev->Release();
        return;
    }
    D3D12_RESOURCE_DESC bd = {};
    bb->GetDesc(&bd);

    if (g_settings.fgDedup) {
        FILETIME ft = {};
        GetSystemTimePreciseAsFileTime(&ft);
        const unsigned long long now =
            (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        if (bbIndex == lastBbIndex_ && now - lastPresentTime_ < 10000ULL) {
            bb->Release();
            dev->Release();
            return;
        }
        lastPresentTime_ = now;
        lastBbIndex_ = bbIndex;
    }

    if (!EnsurePipeline(dev, bd.Format, static_cast<UINT>(bd.Width), bd.Height)) {
        if (wantFilter)
            filter::NotifyPipelineFailed();
        dev->Release();
        bb->Release();
        return;
    }
    if (wantFilter)
        filter::ClearPipelineFailed();
    dev->Release();
    dev = nullptr;

    if (bbRes_[bbIndex] != bb) {
        dev_->CreateRenderTargetView(bb, nullptr, RtvCpu(bbIndex));
        dev_->CreateShaderResourceView(bb, nullptr, SrvCpu(bbIndex));
        bbRes_[bbIndex] = bb;
    }

    const int slot = slot_++ % kSlots;
    ID3D12CommandAllocator* alloc = allocs_[slot];
    ID3D12GraphicsCommandList* list = lists_[slot];
    if (slotFence_[slot] && fence_->GetCompletedValue() < slotFence_[slot]) {
        fence_->SetEventOnCompletion(slotFence_[slot], fenceEvent_);
        WaitForSingleObject(fenceEvent_, INFINITE);
    }
    // The previous use of this slot is complete; read its GPU timestamps.
    if (timestampPending_[slot] && timestampReadback_ && timestampFreq_) {
        const SIZE_T off = static_cast<SIZE_T>(slot) * 2 * sizeof(UINT64);
        D3D12_RANGE range = { off, off + 2 * sizeof(UINT64) };
        void* p = nullptr;
        if (SUCCEEDED(timestampReadback_->Map(0, &range, &p)) && p) {
            const char* base = static_cast<const char*>(p);
            UINT64 t0 = 0, t1 = 0;
            memcpy(&t0, base + off, sizeof(t0));
            memcpy(&t1, base + off + sizeof(UINT64), sizeof(t1));
            if (t1 > t0)
                filter::SetGpuTimingMs(static_cast<float>((t1 - t0) * 1000.0 / static_cast<double>(timestampFreq_)));
            D3D12_RANGE empty = { 0, 0 };
            timestampReadback_->Unmap(0, &empty);
        }
        timestampPending_[slot] = false;
    }
    // Safe to release any LUT staging buffer uploaded in this slot earlier.
    ReleaseIf(lutStaging_[slot]);

    if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc, nullptr))) {
        bb->Release();
        return;
    }

    bool drew = false;
    if (wantFilter) {
        if (!g_guardArmed) {
            settings::SetInt("FilterGuard", 1);
            g_guardArmed = true;
        }
        const bool timing = g_settings.gpuTiming && timestampHeap_ && timestampReadback_ && timestampFreq_;
        if (timing)
            list->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);

        MaybeRefreshLut(dev_, list, slot);
        RecordPasses(list, swapChain, bb, bbIndex, slot, static_cast<UINT>(bd.Width), bd.Height);
        filter::NotifyFilteredFrame();
        drew = true;

        if (timing) {
            list->EndQuery(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
            list->ResolveQueryData(timestampHeap_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2,
                                   timestampReadback_,
                                   static_cast<UINT64>(slot) * 2 * sizeof(UINT64));
            timestampPending_[slot] = true;
        }
    }

    if (wantMenu) {
        ImGuiContext* prevCtx = ImGui::GetCurrentContext();
        menu::MakeCurrent();
        EnsureImGui(dev_);
        if (imguiInited_) {
            if (!drew) {
                auto b0 = CD3DX12_RESOURCE_BARRIER::Transition(bb, D3D12_RESOURCE_STATE_PRESENT,
                                                               D3D12_RESOURCE_STATE_RENDER_TARGET);
                list->ResourceBarrier(1, &b0);
                drew = true;
            }
            // Always bind the back buffer RTV, viewport, scissor, and SRV heap:
            // the merged filter path copies rt1 -> bb and leaves rt1 bound as OM RT.
            D3D12_CPU_DESCRIPTOR_HANDLE hBb = RtvCpu(bbIndex);
            list->OMSetRenderTargets(1, &hBb, FALSE, nullptr);
            D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(bd.Width), static_cast<float>(bd.Height),
                                  0.0f, 1.0f };
            D3D12_RECT sc = { 0, 0, static_cast<LONG>(bd.Width), static_cast<LONG>(bd.Height) };
            list->RSSetViewports(1, &vp);
            list->RSSetScissorRects(1, &sc);
            ID3D12DescriptorHeap* heaps[] = { srvHeap_ };
            list->SetDescriptorHeaps(1, heaps);
            menu::NewFrame();
            ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list);
        }
        ImGui::SetCurrentContext(prevCtx);
    }

    if (drew) {
        auto bf = CD3DX12_RESOURCE_BARRIER::Transition(bb, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                       D3D12_RESOURCE_STATE_PRESENT);
        list->ResourceBarrier(1, &bf);
    }

    list->Close();
    ID3D12CommandList* lists[] = { list };
    queue_->ExecuteCommandLists(1, lists);
    queue_->Signal(fence_, ++fenceValue_);
    slotFence_[slot] = fenceValue_;
    bb->Release();

    if (wantFilter && drew && !g_guardStable && ++g_guardFrames >= 60) {
        g_guardStable = true;
        settings::SetInt("FilterGuard", 0);
        logg::Write("D3D12 filter stable after %u frames; crash guard cleared", g_guardFrames);
    }
}

} // namespace

Renderer* CreateD3D12Renderer(IDXGISwapChain* swapChain, ID3D12Device*)
{
    filter::SetGpuTimingSupported(true);
    return new D3D12Renderer();
}

} // namespace render
} // namespace cfx
