// CameraFilters for OptiScaler - IAT hook + vtable swap implementation.
// Captures D3D11/D3D12/Vulkan devices and dispatches frame work to the
// matching renderer. All hooks chain through the previous value, so
// OptiScaler's own hooks keep working.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <dxgi.h>
#include <dxgi1_6.h> // IDXGIOutput6 / IDXGISwapChain4 (HDR luminance)
#include <d3d11.h>
#include <d3d12.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "hooks.h"
#include "render.h"
#include "filter.h"
#include "logg.h"
#include "opti_menu.h"
#include "MinHook.h"

#ifndef STDMETHODCALLTYPE
#define STDMETHODCALLTYPE __stdcall
#endif

namespace cfx {
namespace hooks {

namespace {

#ifndef IMAGE_ORDINAL_FLAG64
#define IMAGE_ORDINAL_FLAG64 0x8000000000000000ULL
#endif

std::mutex g_mutex; // guards maps, captured contexts, and hook registration
std::mutex g_hookInstallMutex; // serializes one-time vtable detour installers
bool g_installed = false;
std::atomic<long> g_hookedCount{ 0 };

// Chain targets. When OptiScaler (or another tool) was already hooked into a
// slot, we chain into its wrapper instead of the export.
void* g_origD3D11CreateDeviceAndSwapChain = nullptr;
void* g_origCreateDXGIFactory = nullptr;
void* g_origCreateDXGIFactory1 = nullptr;
void* g_origCreateDXGIFactory2 = nullptr;
void* g_origD3D12CreateDevice = nullptr;
void* g_origVkCreateInstance = nullptr;
void* g_origVkGetInstanceProcAddr = nullptr;
void* g_origVkGetDeviceProcAddr = nullptr;
void* g_origVkCreateDevice = nullptr;
void* g_origVkGetDeviceQueue = nullptr;
void* g_origVkGetDeviceQueue2 = nullptr;
void* g_origVkQueuePresentKHR = nullptr;
void* g_origVkCreateWin32SurfaceKHR = nullptr;
void* g_origVkCreateSwapchainKHR = nullptr;
// Device-level proc overrides captured from vkGetDeviceProcAddr for g_vk.device.
// Kept separate from the MinHook loader trampolines above so vkGetDeviceProcAddr
// cannot overwrite a trampoline with the patched export (infinite recursion) or
// break secondary VkDevices entering via the direct vulkan-1.dll export hook.
void* g_vkDeviceCreateSwapchainKHR = nullptr;
void* g_vkDeviceQueuePresentKHR = nullptr;

// Per-instance originals replaced by GLOBAL MinHook trampolines: instead of
// swapping object vfptrs (detected by anti-cheat), we inline-hook the code
// the vtable entries point to (same class of patch as the export hooks above).
void* g_origPresentFn = nullptr;
void* g_origPresent1Fn = nullptr; // IDXGISwapChain1::Present1 (vtable idx 22, flip-model)
void* g_origResizeFn = nullptr;
void* g_origResize1Fn = nullptr;     // IDXGISwapChain3::ResizeBuffers1 (used by UE5/XeFG)
void* g_origSetColorSpace1Fn = nullptr; // IDXGISwapChain3::SetColorSpace1 (vtable idx 38)
void* g_origFactoryCreateSC = nullptr;
void* g_origFactoryCreateSCHwnd = nullptr;
void* g_origD3D12CreateQueueFn = nullptr;
void* g_origD3D12ExecuteListsFn = nullptr;
std::atomic<bool> g_presentHooked{ false };
std::atomic<bool> g_factoryHooked{ false };
std::atomic<bool> g_d3d12QueueHooked{ false };
// True while the plugin creates a throw-away DIRECT queue on the game's
// device (to hook ExecuteCommandLists). That queue is released right away, so
// it must never be stored in g_d3d12.queue: a dangling queue pointer there
// crashes the first Present.
std::atomic<bool> g_probeActive{ false };
std::atomic<bool> g_d3d12QueueCaptured{ false };
std::atomic<float> g_cachedPeakNits{ 0.0f };

// Captured API contexts
D3D12Capture g_d3d12;
VulkanCapture g_vk;

// Cached renderers and explicit color spaces per swapchain
std::unordered_map<IDXGISwapChain*, render::Renderer*> g_renderers;
std::unordered_map<IDXGISwapChain*, DXGI_COLOR_SPACE_TYPE> g_swapChainColorSpaces;

// The first presenting swap chain is the game's main one. Frame-generation
// plugins (OptiScaler FG, XeFG, FSR FG) create a secondary swap chain with
// their own DIRECT queue and present the final image there. While a secondary
// swap chain is actively presenting (within kFgActiveWindowMs), we filter only
// it so the grade is not applied twice; if FG is turned off or recreated at a
// new address, filtering automatically falls back to primary or follows the new
// secondary swap chain.
constexpr ULONGLONG kFgActiveWindowMs = 500;
constexpr ULONGLONG kPrimaryStaleWindowMs = 1500;
IDXGISwapChain* g_primarySwapChain = nullptr;
IDXGISwapChain* g_filterSwapChain = nullptr;
std::unordered_map<IDXGISwapChain*, ULONGLONG> g_swapChainLastPresentMs;

// Queue captured for each swap chain. FG's queue must be used for FG's
// swap chain; mixing the two removes the device (WuWa 0x887A002B).
std::unordered_map<IDXGISwapChain*, ID3D12CommandQueue*> g_d3d12Queues;
struct VkQueueInfo {
    VkDevice device = VK_NULL_HANDLE;
    uint32_t family = UINT32_MAX;
};
std::unordered_map<VkQueue, VkQueueInfo> g_vkQueueInfo;

// NOTE: there is deliberately NO IAT patching layer here. When OptiScaler (or
// another hooking tool) runs alongside us, IAT patches and inline hooks on the
// same exports can form an infinite call cycle (observed as endless
// "hkCreateDXGIFactory2 Caller: CameraFilters.asi" in OptiScaler.log).
// MinHook inline hooks alone chain linearly and cover every call path.

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------
void HookSwapChainMethods(IDXGISwapChain* sc);
void AttachSwapChainSentinel(IDXGISwapChain* sc);
void HookFactoryMethods(IDXGIFactory* factory);
void EnsureInlineHooks(bool allowLoad);
bool TryManualDetour(void* target, void* detour, void** origOut);
void HookD3D12QueueMethods(ID3D12CommandQueue* queue);
void EnsureD3D12QueueHooks();
HRESULT STDMETHODCALLTYPE CreateCommandQueueHook(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
void STDMETHODCALLTYPE ExecuteCommandListsHook(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

VKAPI_ATTR VkResult VKAPI_CALL MyVkCreateDevice(VkPhysicalDevice, const VkDeviceCreateInfo*,
                                                const VkAllocationCallbacks*, VkDevice*);
VKAPI_ATTR VkResult VKAPI_CALL MyVkCreateWin32SurfaceKHR(VkInstance, const VkWin32SurfaceCreateInfoKHR*,
                                                         const VkAllocationCallbacks*, VkSurfaceKHR*);
VKAPI_ATTR VkResult VKAPI_CALL MyVkCreateSwapchainKHR(VkDevice, const VkSwapchainCreateInfoKHR*,
                                                      const VkAllocationCallbacks*, VkSwapchainKHR*);
VKAPI_ATTR void VKAPI_CALL MyVkGetDeviceQueue(VkDevice, uint32_t, uint32_t, VkQueue*);
VKAPI_ATTR void VKAPI_CALL MyVkGetDeviceQueue2(VkDevice, const VkDeviceQueueInfo2*, VkQueue*);
VKAPI_ATTR VkResult VKAPI_CALL MyVkQueuePresentKHR(VkQueue, const VkPresentInfoKHR*);

// ---------------------------------------------------------------------------
// Renderer dispatch
// ---------------------------------------------------------------------------
render::Renderer* FindRendererFor(IDXGISwapChain* sc)
{
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_renderers.find(sc);
    return it != g_renderers.end() ? it->second : nullptr;
}

render::Renderer* GetRendererFor(IDXGISwapChain* sc)
{
    bool skip = false;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        const ULONGLONG now = GetTickCount64();
        g_swapChainLastPresentMs[sc] = now;

        if (!g_primarySwapChain) {
            g_primarySwapChain = sc;
        } else if (sc != g_primarySwapChain) {
            auto pit = g_swapChainLastPresentMs.find(g_primarySwapChain);
            if (pit == g_swapChainLastPresentMs.end() || (now - pit->second) > kPrimaryStaleWindowMs) {
                // Primary swap chain stopped presenting (e.g., destroyed & recreated on mode change).
                g_primarySwapChain = sc;
                if (g_filterSwapChain == sc)
                    g_filterSwapChain = nullptr;
            } else {
                // Secondary (FG) swap chain is presenting alongside primary: follow the latest active one.
                g_filterSwapChain = sc;
            }
        }

        if (g_filterSwapChain) {
            auto fit = g_swapChainLastPresentMs.find(g_filterSwapChain);
            if (fit == g_swapChainLastPresentMs.end() || (now - fit->second) > kFgActiveWindowMs)
                g_filterSwapChain = nullptr;
        }

        const IDXGISwapChain* active = g_filterSwapChain ? g_filterSwapChain : g_primarySwapChain;
        skip = sc != active;
        if (!skip) {
            auto it = g_renderers.find(sc);
            if (it != g_renderers.end())
                return it->second;
        }
    }
    if (skip) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            logg::Write("skipping swapchain=%p (not the active output)", sc);
        }
        return nullptr;
    }
    render::Renderer* r = render::CreateForSwapChain(sc);
    if (r) {
        logg::Write("renderer created for swapchain=%p api=%d", sc, static_cast<int>(r->api));
        bool inserted = false;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            auto res = g_renderers.emplace(sc, r);
            inserted = res.second;
            if (!inserted) {
                delete r;
                return res.first->second;
            }
        }
        if (inserted)
            AttachSwapChainSentinel(sc);
    }
    return r;
}

// ---------------------------------------------------------------------------
// DXGI / D3D11 hook implementations
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE PresentHook(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
{
    if ((Flags & DXGI_PRESENT_TEST) == 0) {
        static std::atomic<bool> logged{ false };
        if (!logged.exchange(true))
            logg::Write("first Present intercepted (DXGI swapchain=%p)", This);
        render::Renderer* r = GetRendererFor(This);
        if (r) {
            menu::PollHotkey();
            opti_menu::Tick();
            r->OnPresent(This);
        }
    }

    auto fn = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT)>(g_origPresentFn);
    if (!fn)
        return S_OK;
    return fn(This, SyncInterval, Flags);
}

// Flip-model swapchains present through IDXGISwapChain1::Present1 (vtable
// index 22); MinGW's dxgi.h lacks those types, so the ABI is passed as void*.
HRESULT STDMETHODCALLTYPE Present1Hook(void* This, UINT SyncInterval, UINT PresentFlags,
                                       const void* pPresentParameters)
{
    IDXGISwapChain* sc = static_cast<IDXGISwapChain*>(This);
    if ((PresentFlags & DXGI_PRESENT_TEST) == 0) {
        static std::atomic<bool> logged{ false };
        if (!logged.exchange(true))
            logg::Write("first Present1 intercepted (DXGI swapchain=%p)", This);
        render::Renderer* r = GetRendererFor(sc);
        if (r) {
            menu::PollHotkey();
            opti_menu::Tick();
            r->OnPresent(sc);
        }
    }

    auto fn = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(void*, UINT, UINT, const void*)>(g_origPresent1Fn);
    if (!fn)
        return S_OK;
    return fn(This, SyncInterval, PresentFlags, pPresentParameters);
}

HRESULT STDMETHODCALLTYPE ResizeBuffersHook(IDXGISwapChain* This, UINT BufferCount, UINT Width, UINT Height,
                                            DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    // Release any held back-buffer views/references BEFORE DXGI resizes, or
    // D3D11/D3D12 ResizeBuffers fails with DXGI_ERROR_INVALID_CALL.
    if (render::Renderer* r = FindRendererFor(This))
        r->OnPreResize(This);

    auto fn = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT)>(
        g_origResizeFn);
    HRESULT hr = fn ? fn(This, BufferCount, Width, Height, NewFormat, SwapChainFlags) : S_OK;
    if (SUCCEEDED(hr)) {
        InvalidateDisplayPeakNits();
        if (render::Renderer* r = FindRendererFor(This))
            r->OnResize(This);
    }
    return hr;
}

// UE5 calls ResizeBuffers1 (IDXGISwapChain3, vtable index 39), not
// ResizeBuffers. Without this the renderer kept descriptors/resources for the
// old buffers across a resize, which is a classic device-removal source.
HRESULT STDMETHODCALLTYPE ResizeBuffers1Hook(IDXGISwapChain* This, UINT BufferCount, UINT Width, UINT Height,
                                             DXGI_FORMAT NewFormat, UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                             IUnknown* const* ppPresentQueue)
{
    if (render::Renderer* r = FindRendererFor(This))
        r->OnPreResize(This);

    auto fn = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT,
                                                           const UINT*, IUnknown* const*)>(g_origResize1Fn);
    HRESULT hr = fn ? fn(This, BufferCount, Width, Height, NewFormat, SwapChainFlags, pCreationNodeMask, ppPresentQueue)
                    : S_OK;
    if (SUCCEEDED(hr)) {
        InvalidateDisplayPeakNits();
        if (render::Renderer* r = FindRendererFor(This))
            r->OnResize(This);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE SetColorSpace1Hook(IDXGISwapChain* This, DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    auto fn = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, DXGI_COLOR_SPACE_TYPE)>(
        g_origSetColorSpace1Fn);
    HRESULT hr = fn ? fn(This, ColorSpace) : S_OK;
    if (SUCCEEDED(hr) && This) {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_swapChainColorSpaces[This] = ColorSpace;
    }
    return hr;
}

// Clear any stale per-swapchain maps when DXGI allocates a new swap chain at a
// recycled address (after a previous swap chain was destroyed).
void ResetSwapChainState(IDXGISwapChain* sc);

// Attached to each tracked IDXGISwapChain via SetPrivateDataInterface so that
// when the game destroys the swap chain, DXGI releases the sentinel and we
// immediately free its renderer and captured queue reference.
const GUID kSwapChainSentinelGuid = {
    0x7c8e5b41, 0x3a2d, 0x4f91, { 0x9b, 0x12, 0x6e, 0x4a, 0x8f, 0x2c, 0x51, 0x09 }
};

class SwapChainSentinel final : public IUnknown {
public:
    explicit SwapChainSentinel(IDXGISwapChain* sc) : sc_(sc) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv)
            return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *ppv = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    void Detach() { sc_ = nullptr; }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(ref_.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = static_cast<ULONG>(ref_.fetch_sub(1) - 1);
        if (n == 0) {
            IDXGISwapChain* sc = sc_;
            delete this;
            if (sc)
                ResetSwapChainState(sc);
        }
        return n;
    }

private:
    std::atomic<LONG> ref_{ 1 };
    IDXGISwapChain* sc_ = nullptr;
};

void AttachSwapChainSentinel(IDXGISwapChain* sc)
{
    if (!sc)
        return;
    auto* s = new SwapChainSentinel(sc);
    if (FAILED(sc->SetPrivateDataInterface(kSwapChainSentinelGuid, s)))
        s->Detach(); // do not tear down the live renderer we just registered
    s->Release(); // swapchain now owns the sole reference (or deletes detached sentinel)
}
// Clear any stale per-swapchain maps when a swap chain is destroyed or when
// DXGI allocates a new swap chain at a recycled address.
void ResetSwapChainState(IDXGISwapChain* sc)
{
    if (!sc)
        return;
    render::Renderer* staleRenderer = nullptr;
    ID3D12CommandQueue* staleQueue = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto rit = g_renderers.find(sc);
        if (rit != g_renderers.end()) {
            staleRenderer = rit->second;
            g_renderers.erase(rit);
        }
        auto qit = g_d3d12Queues.find(sc);
        if (qit != g_d3d12Queues.end()) {
            staleQueue = qit->second;
            g_d3d12Queues.erase(qit);
        }
        g_swapChainColorSpaces.erase(sc);
        g_swapChainLastPresentMs.erase(sc);
        if (g_filterSwapChain == sc)
            g_filterSwapChain = nullptr;
        if (g_primarySwapChain == sc)
            g_primarySwapChain = nullptr;
    }
    delete staleRenderer;
    if (staleQueue)
        staleQueue->Release();
}

// Shared D3D12 device + per-swapchain queue capture used by both
// IDXGIFactory::CreateSwapChain and IDXGIFactory2::CreateSwapChainForHwnd.
// Per DXGI spec, D3D12 passes an ID3D12CommandQueue* as pDevice to BOTH APIs.
void CaptureD3D12SwapChain(IUnknown* pDevice, IDXGISwapChain* sc, const char* tag)
{
    if (!pDevice)
        return;
    ID3D12Device* d12 = nullptr;
    ID3D12CommandQueue* q12 = nullptr;
    bool fromQueue = false;
    if (FAILED(pDevice->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&d12)))) {
        if (SUCCEEDED(pDevice->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q12)))) {
            q12->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&d12));
            fromQueue = true;
        }
    }
    if (fromQueue && q12 && sc) {
        // Remember which queue this swap chain presents on. FG's secondary swap
        // chain gets its own queue; the renderer must submit there, not on the
        // game's primary queue.
        D3D12_COMMAND_QUEUE_DESC qd = {};
        q12->GetDesc(&qd);
        if (qd.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            ID3D12CommandQueue* oldQ = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                auto it = g_d3d12Queues.find(sc);
                if (it != g_d3d12Queues.end())
                    oldQ = it->second;
                q12->AddRef();
                g_d3d12Queues[sc] = q12;
            }
            if (oldQ)
                oldQ->Release();
        } else {
            logg::Write("swap chain queue is not DIRECT (type=%d); the filter will not use it",
                        static_cast<int>(qd.Type));
        }
    }
    if (d12) {
        bool stored = false;
        ID3D12Device* oldDev = nullptr;
        ID3D12CommandQueue* oldFallbackQ = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            const bool prevRemoved =
                g_d3d12.device && FAILED(g_d3d12.device->GetDeviceRemovedReason());
            if (!g_d3d12.device || prevRemoved) {
                oldDev = g_d3d12.device;
                oldFallbackQ = g_d3d12.queue;
                g_d3d12.device = d12; // keep the reference
                g_d3d12.queue = nullptr;
                g_d3d12QueueCaptured.store(false, std::memory_order_release);
                stored = true;
                if (fromQueue && q12) {
                    // Only a DIRECT queue can take our graphics command list.
                    D3D12_COMMAND_QUEUE_DESC qd = {};
                    q12->GetDesc(&qd);
                    if (qd.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                        q12->AddRef();
                        g_d3d12.queue = q12;
                        g_d3d12QueueCaptured.store(true, std::memory_order_release);
                    } else {
                        logg::Write("D3D12 swap chain queue is not DIRECT (type=%d); not used for the filter",
                                    static_cast<int>(qd.Type));
                    }
                }
            }
        }
        if (oldFallbackQ)
            oldFallbackQ->Release();
        if (oldDev)
            oldDev->Release();
        if (stored) {
            logg::Write("D3D12 device captured from %s (%p)%s", tag, d12,
                        fromQueue ? ", swap chain queue captured too" : "");
            if (fromQueue && q12)
                HookD3D12QueueMethods(q12);
            EnsureD3D12QueueHooks();
        } else {
            // Frame-generation / helper swap chains must never replace the
            // game's primary device/queue reference.
            d12->Release();
            logg::Write("D3D12 secondary swap chain ignored for device/queue capture (first one kept)");
        }
        if (fromQueue && q12)
            q12->Release(); // release our QueryInterface reference
    } else if (q12) {
        q12->Release();
    }
}

HRESULT STDMETHODCALLTYPE FactoryCreateSwapChainHook(IDXGIFactory* This, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                                     IDXGISwapChain** ppSwapChain)
{
    auto fn = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*,
                                                           IDXGISwapChain**)>(g_origFactoryCreateSC);
    HRESULT hr = fn ? fn(This, pDevice, pDesc, ppSwapChain) : E_FAIL;
    if (SUCCEEDED(hr)) {
        if (pDesc && pDesc->OutputWindow)
            menu::Init(pDesc->OutputWindow);
        IDXGISwapChain* sc = (ppSwapChain && *ppSwapChain) ? *ppSwapChain : nullptr;
        ResetSwapChainState(sc);
        CaptureD3D12SwapChain(pDevice, sc, "CreateSwapChain");
        if (sc)
            HookSwapChainMethods(sc);
    }
    return hr;
}

// DXGI 1.2 types are missing from some MinGW dxgi.h headers; the ABI here is
// all pointers, so pass them as void*.
HRESULT STDMETHODCALLTYPE FactoryCreateSwapChainForHwndHook(IDXGIFactory* This, IUnknown* pDevice, HWND hWnd,
                                                            const void* pDesc, const void* pFullscreenDesc,
                                                            IDXGIOutput* pRestrictToOutput, void** ppSwapChain)
{
    auto fn = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, HWND, const void*, const void*,
                                                           IDXGIOutput*, void**)>(g_origFactoryCreateSCHwnd);
    HRESULT hr = fn ? fn(This, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain) : E_FAIL;
    if (SUCCEEDED(hr)) {
        if (hWnd)
            menu::Init(hWnd);
        IDXGISwapChain* sc = (ppSwapChain && *ppSwapChain) ? static_cast<IDXGISwapChain*>(*ppSwapChain) : nullptr;
        ResetSwapChainState(sc);
        CaptureD3D12SwapChain(pDevice, sc, "CreateSwapChainForHwnd");
        if (sc)
            HookSwapChainMethods(sc);
    }
    return hr;
}

HRESULT WINAPI MyD3D11CreateDeviceAndSwapChain(IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
                                               UINT Flags, const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels,
                                               UINT SDKVersion, const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
                                               IDXGISwapChain** ppSwapChain, ID3D11Device** ppDevice,
                                               D3D_FEATURE_LEVEL* pFeatureLevel,
                                               ID3D11DeviceContext** ppImmediateContext)
{
    typedef HRESULT(WINAPI* Fn)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*,
                                ID3D11DeviceContext**);
    Fn fn = reinterpret_cast<Fn>(g_origD3D11CreateDeviceAndSwapChain);
    if (!fn)
        return E_FAIL;
    HRESULT hr = fn(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, pSwapChainDesc,
                    ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
    if (SUCCEEDED(hr)) {
        if (pSwapChainDesc && pSwapChainDesc->OutputWindow)
            menu::Init(pSwapChainDesc->OutputWindow);
        if (ppSwapChain && *ppSwapChain) {
            ResetSwapChainState(*ppSwapChain);
            HookSwapChainMethods(*ppSwapChain);
        }
    }
    return hr;
}

HRESULT WINAPI MyCreateDXGIFactory(REFIID riid, void** ppFactory)
{
    static bool once = false;
    if (!once) {
        once = true;
        logg::Write("CreateDXGIFactory hit");
    }
    typedef HRESULT(WINAPI* Fn)(REFIID, void**);
    Fn fn = reinterpret_cast<Fn>(g_origCreateDXGIFactory);
    if (!fn)
        return E_FAIL;
    HRESULT hr = fn(riid, ppFactory);
    logg::Write("CreateDXGIFactory returned hr=0x%X factory=%p", (unsigned)hr,
                (ppFactory ? *ppFactory : nullptr));
    if (SUCCEEDED(hr) && ppFactory && *ppFactory)
        HookFactoryMethods(reinterpret_cast<IDXGIFactory*>(*ppFactory));
    return hr;
}

HRESULT WINAPI MyCreateDXGIFactory1(REFIID riid, void** ppFactory)
{
    static bool once = false;
    if (!once) {
        once = true;
        logg::Write("CreateDXGIFactory1 hit");
    }
    typedef HRESULT(WINAPI* Fn)(REFIID, void**);
    Fn fn = reinterpret_cast<Fn>(g_origCreateDXGIFactory1);
    if (!fn)
        return E_FAIL;
    HRESULT hr = fn(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory)
        HookFactoryMethods(reinterpret_cast<IDXGIFactory*>(*ppFactory));
    return hr;
}

HRESULT WINAPI MyCreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory)
{
    static bool once = false;
    if (!once) {
        once = true;
        logg::Write("CreateDXGIFactory2 hit");
    }
    typedef HRESULT(WINAPI* Fn)(UINT, REFIID, void**);
    Fn fn = reinterpret_cast<Fn>(g_origCreateDXGIFactory2);
    if (!fn)
        return E_FAIL;
    HRESULT hr = fn(Flags, riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory)
        HookFactoryMethods(reinterpret_cast<IDXGIFactory*>(*ppFactory));
    return hr;
}

// ---------------------------------------------------------------------------
// D3D12: pass-through only. Inline-hooking D3D12CreateDevice hangs protected
// games (NTE), so the device is captured from the factory's CreateSwapChain
// pDevice parameter instead (see the factory hooks below).
// ---------------------------------------------------------------------------
HRESULT WINAPI MyD3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid,
                                   void** ppDevice)
{
    typedef HRESULT(WINAPI* Fn)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    Fn fn = reinterpret_cast<Fn>(g_origD3D12CreateDevice);
    if (!fn)
        return E_FAIL;
    return fn(pAdapter, MinimumFeatureLevel, riid, ppDevice);
}

// ---------------------------------------------------------------------------
// D3D12 command queue capture. The CreateCommandQueue/ExecuteCommandLists
// vtable code hooks are installed on the game's real device, captured from the
// factory's CreateSwapChain pDevice parameter. (The previous version created a
// throw-away WARP device for this, which forced D3D12 into D3D11-only games and
// could hang during device creation.)
// ---------------------------------------------------------------------------
// A command list created on one ID3D12Device can only be submitted to a queue
// of the SAME device. Other ASI plugins (dlssnr-amd, frame-generation
// wrappers) create their own DIRECT queues on their own devices; storing one
// of those as "the game queue" makes the filter submit a game-device command
// list to a foreign queue and removes the device on the first frame.
bool QueueMatchesCapturedDevice(ID3D12CommandQueue* q)
{
    if (!q)
        return false;
    if (!g_d3d12.device)
        return true; // nothing to compare against yet
    ID3D12Device* d = nullptr;
    if (FAILED(q->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&d))) || !d)
        return false;
    const bool same = (d == g_d3d12.device);
    d->Release();
    return same;
}

HRESULT STDMETHODCALLTYPE CreateCommandQueueHook(ID3D12Device* This, const D3D12_COMMAND_QUEUE_DESC* pDesc, REFIID riid,
                                                 void** ppCommandQueue)
{
    auto fn = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID,
                                                           void**)>(g_origD3D12CreateQueueFn);
    HRESULT hr = fn ? fn(This, pDesc, riid, ppCommandQueue) : E_FAIL;
    if (SUCCEEDED(hr) && ppCommandQueue && *ppCommandQueue) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            logg::Write("D3D12 CreateCommandQueue hit");
        }
        ID3D12CommandQueue* q = static_cast<ID3D12CommandQueue*>(*ppCommandQueue);
        // Only a DIRECT queue can take our graphics command list, and only the
        // FIRST one that belongs to the swap chain's device is kept. Never
        // overwrite it: later DIRECT queues belong to other plugins/tools.
        if (!g_probeActive && pDesc && pDesc->Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            std::lock_guard<std::mutex> lk(g_mutex);
            if (!g_d3d12.queue) {
                if (QueueMatchesCapturedDevice(q)) {
                    q->AddRef();
                    g_d3d12.queue = q;
                    g_d3d12QueueCaptured.store(true, std::memory_order_release);
                    logg::Write("D3D12 command queue captured (%p, same device)", q);
                } else {
                    logg::Write("D3D12 CreateCommandQueue ignored (%p: different device)", q);
                }
            }
        }
        HookD3D12QueueMethods(q);
    }
    return hr;
}

void HookD3D12QueueMethods(ID3D12CommandQueue* queue)
{
    if (!queue || g_d3d12QueueHooked.load())
        return;
    std::lock_guard<std::mutex> lk(g_hookInstallMutex);
    if (g_d3d12QueueHooked.load())
        return;
    void** vt = *reinterpret_cast<void***>(queue);
    void* execute = vt[10]; // ID3D12CommandQueue::ExecuteCommandLists
    if (!execute)
        return;
    if (TryManualDetour(execute, reinterpret_cast<void*>(&ExecuteCommandListsHook), &g_origD3D12ExecuteListsFn)) {
        logg::Write("detour: ID3D12CommandQueue::ExecuteCommandLists (manual, no freeze)");
    } else {
        logg::Write("manual detour mismatch: ID3D12CommandQueue::ExecuteCommandLists, falling back to MinHook");
        LPVOID tramp = nullptr;
        if (MH_CreateHook(execute, reinterpret_cast<void*>(&ExecuteCommandListsHook), &tramp) == MH_OK) {
            g_origD3D12ExecuteListsFn = tramp;
            MH_EnableHook(execute);
            logg::Write("inline hook: ID3D12CommandQueue::ExecuteCommandLists (MinHook)");
        } else {
            logg::Write("inline hook FAILED: ID3D12CommandQueue::ExecuteCommandLists");
        }
    }
    g_d3d12QueueHooked.store(g_origD3D12ExecuteListsFn != nullptr);
}

void STDMETHODCALLTYPE ExecuteCommandListsHook(ID3D12CommandQueue* This, UINT NumCommandLists,
                                               ID3D12CommandList* const* ppCommandLists)
{
    auto fn = reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)>(
        g_origD3D12ExecuteListsFn);
    if (fn)
        fn(This, NumCommandLists, ppCommandLists);

    // Lock-free fast path once a DIRECT queue has been captured.
    if (g_d3d12QueueCaptured.load(std::memory_order_acquire) || !This)
        return;

    D3D12_COMMAND_QUEUE_DESC desc = {};
    This->GetDesc(&desc); // returns void, fills desc
    if (desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (!g_d3d12.queue && QueueMatchesCapturedDevice(This)) {
            This->AddRef();
            g_d3d12.queue = This; // game's graphics queue
            g_d3d12QueueCaptured.store(true, std::memory_order_release);
        }
    }
}

void EnsureD3D12QueueHooks()
{
    static std::atomic<bool> busy{ false };
    if (g_d3d12QueueHooked.load() || busy.exchange(true))
        return;

    // Use the game's real device (captured from CreateSwapChain's pDevice).
    // The old code created a throw-away WARP device here, inside the
    // CreateDXGIFactory detour: that forced the D3D12 runtime into D3D11-only
    // games and could hang for a long time on machines without a usable
    // D3D12/WARP adapter.
    ID3D12Device* dev = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        dev = g_d3d12.device; // borrowed, AddRef'd for the process lifetime
    }
    if (!dev) {
        busy.store(false);
        return; // retried once the swapchain hands us the device
    }

    void** vt = *reinterpret_cast<void***>(dev);
    void* createQueue = vt[8]; // ID3D12Device::CreateCommandQueue (class-wide code)
    if (createQueue && !g_origD3D12CreateQueueFn) {
        if (TryManualDetour(createQueue, reinterpret_cast<void*>(&CreateCommandQueueHook),
                            &g_origD3D12CreateQueueFn)) {
            logg::Write("detour: ID3D12Device::CreateCommandQueue (manual, no freeze)");
        } else {
            logg::Write("manual detour mismatch: ID3D12Device::CreateCommandQueue, falling back to MinHook");
            LPVOID tramp = nullptr;
            if (MH_CreateHook(createQueue, reinterpret_cast<void*>(&CreateCommandQueueHook), &tramp) == MH_OK) {
                g_origD3D12CreateQueueFn = tramp;
                MH_EnableHook(createQueue);
                logg::Write("inline hook: ID3D12Device::CreateCommandQueue (MinHook)");
            } else {
                logg::Write("inline hook FAILED: ID3D12Device::CreateCommandQueue");
            }
        }
    }

    // The game usually created its queue before the swapchain, so the
    // CreateCommandQueue hook above never saw it. Create one temporary DIRECT
    // queue on the real device to get the ExecuteCommandLists vtable entry
    // hooked; the game's own queue is then captured on its first submit.
    if (!g_d3d12QueueHooked.load()) {
        ID3D12CommandQueue* q = nullptr;
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        g_probeActive.store(true); // never store this queue in g_d3d12.queue
        HRESULT hr = dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q));
        g_probeActive.store(false);
        if (SUCCEEDED(hr) && q) {
            HookD3D12QueueMethods(q);
            q->Release();
        } else {
            logg::Write("D3D12: temporary queue creation failed (hr=0x%X)", (unsigned)hr);
        }
    }

    busy.store(false);
}

// ---------------------------------------------------------------------------
// Vulkan hook implementations
// ---------------------------------------------------------------------------
// Resolves a Vulkan entry point through the ORIGINAL dispatch chain (the
// MinHook trampolines), falling back to the loader DLL export.
void* ResolveVkFunction(const char* name)
{
    auto gi = reinterpret_cast<PFN_vkGetInstanceProcAddr>(g_origVkGetInstanceProcAddr);
    auto gd = reinterpret_cast<PFN_vkGetDeviceProcAddr>(g_origVkGetDeviceProcAddr);
    void* fn = nullptr;
    if (gi && g_vk.instance != VK_NULL_HANDLE)
        fn = reinterpret_cast<void*>(gi(g_vk.instance, name));
    if (!fn && gd && g_vk.device != VK_NULL_HANDLE)
        fn = reinterpret_cast<void*>(gd(g_vk.device, name));
    if (!fn) {
        HMODULE l = GetModuleHandleW(L"vulkan-1.dll");
        if (l)
            fn = reinterpret_cast<void*>(GetProcAddress(l, name));
    }
    return fn;
}

uint32_t PickGraphicsQueueFamily(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo)
{
    if (!pCreateInfo || pCreateInfo->queueCreateInfoCount == 0)
        return UINT32_MAX;

    auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        ResolveVkFunction("vkGetPhysicalDeviceQueueFamilyProperties"));
    if (getProps && physicalDevice != VK_NULL_HANDLE) {
        uint32_t count = 0;
        getProps(physicalDevice, &count, nullptr);
        if (count > 0) {
            std::vector<VkQueueFamilyProperties> props(count);
            getProps(physicalDevice, &count, props.data());
            for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; ++i) {
                const uint32_t fam = pCreateInfo->pQueueCreateInfos[i].queueFamilyIndex;
                if (fam < count && (props[fam].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0)
                    return fam;
            }
        }
    }
    return pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex;
}

VKAPI_ATTR VkResult VKAPI_CALL MyVkCreateInstance(const VkInstanceCreateInfo* pCreateInfo,
                                                  const VkAllocationCallbacks* pAllocator, VkInstance* pInstance)
{
    auto fn = reinterpret_cast<PFN_vkCreateInstance>(g_origVkCreateInstance);
    if (!fn)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = fn(pCreateInfo, pAllocator, pInstance);
    if (r == VK_SUCCESS && pInstance && *pInstance) {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (g_vk.instance == VK_NULL_HANDLE)
            g_vk.instance = *pInstance;
    }
    return r;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL MyVkGetInstanceProcAddr(VkInstance instance, const char* pName)
{
    auto fn = reinterpret_cast<PFN_vkGetInstanceProcAddr>(g_origVkGetInstanceProcAddr);
    PFN_vkVoidFunction result = fn ? fn(instance, pName) : nullptr;
    if (pName) {
        VkInstance ours;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            ours = g_vk.instance;
        }
        if (ours != VK_NULL_HANDLE && instance == ours) {
            if (strcmp(pName, "vkCreateDevice") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(&MyVkCreateDevice);
            if (strcmp(pName, "vkCreateWin32SurfaceKHR") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(&MyVkCreateWin32SurfaceKHR);
        }
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL MyVkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
                                                const VkAllocationCallbacks* pAllocator, VkDevice* pDevice)
{
    auto fn = reinterpret_cast<PFN_vkCreateDevice>(g_origVkCreateDevice);
    if (!fn)
        fn = reinterpret_cast<PFN_vkCreateDevice>(ResolveVkFunction("vkCreateDevice"));
    if (!fn)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = fn(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (r == VK_SUCCESS && pDevice && *pDevice) {
        const uint32_t gfxFam = PickGraphicsQueueFamily(physicalDevice, pCreateInfo);
        std::lock_guard<std::mutex> lk(g_mutex);
        if (g_vk.device == VK_NULL_HANDLE) {
            g_vk.physicalDevice = physicalDevice;
            g_vk.device = *pDevice;
            g_vk.graphicsQueueFamily = gfxFam;
        }
    }
    return r;
}

bool IsHookedVkExport(const char* name, void* fn)
{
    if (!fn || !name)
        return false;
    HMODULE mod = GetModuleHandleW(L"vulkan-1.dll");
    if (!mod)
        return false;
    return reinterpret_cast<void*>(GetProcAddress(mod, name)) == fn;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL MyVkGetDeviceProcAddr(VkDevice device, const char* pName)
{
    auto fn = reinterpret_cast<PFN_vkGetDeviceProcAddr>(g_origVkGetDeviceProcAddr);
    PFN_vkVoidFunction result = fn ? fn(device, pName) : nullptr;
    if (pName) {
        VkDevice ours;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            ours = g_vk.device;
        }
        if (ours != VK_NULL_HANDLE && device == ours) {
            if (strcmp(pName, "vkGetDeviceQueue") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(&MyVkGetDeviceQueue);
            if (strcmp(pName, "vkGetDeviceQueue2") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(&MyVkGetDeviceQueue2);
            if (strcmp(pName, "vkCreateSwapchainKHR") == 0) {
                void* realPtr = nullptr;
                memcpy(&realPtr, &result, sizeof(realPtr));
                if (realPtr && realPtr != reinterpret_cast<void*>(&MyVkCreateSwapchainKHR) &&
                    !IsHookedVkExport("vkCreateSwapchainKHR", realPtr)) {
                    std::lock_guard<std::mutex> lk(g_mutex);
                    g_vkDeviceCreateSwapchainKHR = realPtr;
                }
                return reinterpret_cast<PFN_vkVoidFunction>(&MyVkCreateSwapchainKHR);
            }
            if (strcmp(pName, "vkQueuePresentKHR") == 0) {
                // Keep the device-level entry (e.g. ICD or OptiScaler wrapper)
                // separate from the inline loader trampoline.
                void* realPtr = nullptr;
                memcpy(&realPtr, &result, sizeof(realPtr));
                if (realPtr && realPtr != reinterpret_cast<void*>(&MyVkQueuePresentKHR) &&
                    !IsHookedVkExport("vkQueuePresentKHR", realPtr)) {
                    std::lock_guard<std::mutex> lk(g_mutex);
                    g_vkDeviceQueuePresentKHR = realPtr;
                }
                return reinterpret_cast<PFN_vkVoidFunction>(&MyVkQueuePresentKHR);
            }
        }
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL MyVkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex,
                                              VkQueue* pQueue)
{
    auto fn = reinterpret_cast<PFN_vkGetDeviceQueue>(g_origVkGetDeviceQueue);
    if (!fn)
        fn = reinterpret_cast<PFN_vkGetDeviceQueue>(ResolveVkFunction("vkGetDeviceQueue"));
    if (fn)
        fn(device, queueFamilyIndex, queueIndex, pQueue);
    if (pQueue && *pQueue) {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_vkQueueInfo[*pQueue] = { device, queueFamilyIndex };
        if (device == g_vk.device && queueFamilyIndex == g_vk.graphicsQueueFamily &&
            g_vk.graphicsQueue == VK_NULL_HANDLE)
            g_vk.graphicsQueue = *pQueue;
    }
}

VKAPI_ATTR void VKAPI_CALL MyVkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pQueueInfo, VkQueue* pQueue)
{
    auto fn = reinterpret_cast<PFN_vkGetDeviceQueue2>(g_origVkGetDeviceQueue2);
    if (!fn)
        fn = reinterpret_cast<PFN_vkGetDeviceQueue2>(ResolveVkFunction("vkGetDeviceQueue2"));
    if (fn)
        fn(device, pQueueInfo, pQueue);
    if (pQueueInfo && pQueue && *pQueue) {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_vkQueueInfo[*pQueue] = { device, pQueueInfo->queueFamilyIndex };
        if (device == g_vk.device && pQueueInfo->queueFamilyIndex == g_vk.graphicsQueueFamily &&
            g_vk.graphicsQueue == VK_NULL_HANDLE)
            g_vk.graphicsQueue = *pQueue;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL MyVkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    PFN_vkQueuePresentKHR original = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t family = UINT32_MAX;
    VkQueue gq = VK_NULL_HANDLE;
    HWND window = nullptr;
    bool qFound = false;
    VkQueueInfo qi = {};
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_vkQueueInfo.find(queue);
        if (it != g_vkQueueInfo.end()) {
            qFound = true;
            qi = it->second;
        }
        instance = g_vk.instance;
        phys = g_vk.physicalDevice;
        device = g_vk.device;
        family = g_vk.graphicsQueueFamily;
        gq = g_vk.graphicsQueue;
        window = g_vk.window;
        const bool sameTrackedDevice = (device != VK_NULL_HANDLE && (!qFound || qi.device == device));
        void* origPtr = (sameTrackedDevice && g_vkDeviceQueuePresentKHR) ? g_vkDeviceQueuePresentKHR
                                                                         : g_origVkQueuePresentKHR;
        memcpy(&original, &origPtr, sizeof(original));
    }
    if (!original)
        original = reinterpret_cast<PFN_vkQueuePresentKHR>(ResolveVkFunction("vkQueuePresentKHR"));
    const bool foreignDevice = (qFound && qi.device != VK_NULL_HANDLE && device != VK_NULL_HANDLE && qi.device != device);
    if (!original || !pPresentInfo || foreignDevice)
        return original ? original(queue, pPresentInfo) : VK_ERROR_INITIALIZATION_FAILED;

    // Vulkan presents never go through the DXGI Present hook, so the hotkey
    // and the preset crossfade must be ticked here too.
    menu::PollHotkey();
    opti_menu::Tick();

    // Initialize the Vulkan renderer once the device + queue are known (idempotent).
    // Prefer the present queue when it belongs to the graphics family so initial
    // uploads remain externally synchronized with this presenting thread.
    if (device != VK_NULL_HANDLE) {
        if (qFound && qi.family == family)
            render::InitVulkan(instance, phys, device, family, queue, window);
        else if (!qFound && gq != VK_NULL_HANDLE)
            render::InitVulkan(instance, phys, device, family, gq, window);
    }

    return render::PresentVulkan(queue, pPresentInfo, original);
}

VKAPI_ATTR VkResult VKAPI_CALL MyVkCreateWin32SurfaceKHR(VkInstance instance,
                                                         const VkWin32SurfaceCreateInfoKHR* pCreateInfo,
                                                         const VkAllocationCallbacks* pAllocator,
                                                         VkSurfaceKHR* pSurface)
{
    auto fn = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(g_origVkCreateWin32SurfaceKHR);
    if (!fn)
        fn = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(ResolveVkFunction("vkCreateWin32SurfaceKHR"));
    if (!fn)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = fn(instance, pCreateInfo, pAllocator, pSurface);
    if (r == VK_SUCCESS && pCreateInfo && pCreateInfo->hwnd) {
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            g_vk.window = pCreateInfo->hwnd;
        }
        menu::Init(pCreateInfo->hwnd);
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL MyVkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                                      const VkAllocationCallbacks* pAllocator,
                                                      VkSwapchainKHR* pSwapchain)
{
    PFN_vkCreateSwapchainKHR fn = nullptr;
    bool trackedDevice = false;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        trackedDevice = (g_vk.device != VK_NULL_HANDLE && device == g_vk.device);
        void* origPtr = (trackedDevice && g_vkDeviceCreateSwapchainKHR) ? g_vkDeviceCreateSwapchainKHR
                                                                        : g_origVkCreateSwapchainKHR;
        memcpy(&fn, &origPtr, sizeof(fn));
        phys = g_vk.physicalDevice;
    }
    if (!fn)
        fn = reinterpret_cast<PFN_vkCreateSwapchainKHR>(ResolveVkFunction("vkCreateSwapchainKHR"));
    if (!fn)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!trackedDevice || !pCreateInfo)
        return fn(device, pCreateInfo, pAllocator, pSwapchain);

    // Add SAMPLED/TRANSFER_SRC only when supported by the surface so we never
    // break swapchain creation on drivers/surfaces with restricted usage flags.
    VkSwapchainCreateInfoKHR info = *pCreateInfo;
    VkImageUsageFlags extra = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    auto getCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
        ResolveVkFunction("vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    if (getCaps && phys != VK_NULL_HANDLE && pCreateInfo->surface != VK_NULL_HANDLE) {
        VkSurfaceCapabilitiesKHR caps = {};
        if (getCaps(phys, pCreateInfo->surface, &caps) == VK_SUCCESS)
            extra &= caps.supportedUsageFlags;
    }
    info.imageUsage |= extra;

    VkResult r = fn(device, &info, pAllocator, pSwapchain);
    if (r != VK_SUCCESS && info.imageUsage != pCreateInfo->imageUsage) {
        // The failed call may have retired oldSwapchain; clear it on retry.
        VkSwapchainCreateInfoKHR retryInfo = *pCreateInfo;
        retryInfo.oldSwapchain = VK_NULL_HANDLE;
        r = fn(device, &retryInfo, pAllocator, pSwapchain);
    }

    if (r == VK_SUCCESS && pSwapchain && *pSwapchain) {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (device == g_vk.device) {
            g_vk.swapchain = *pSwapchain;
            g_vk.swapchainFormat = pCreateInfo->imageFormat;
            g_vk.swapchainColorSpace = pCreateInfo->imageColorSpace;
            g_vk.swapchainExtent = pCreateInfo->imageExtent;
        }
    }
    return r;
}

// ---------------------------------------------------------------------------
// Vtable code hooks. We prefer a tiny hand-written detour that patches only a
// standard 5-byte MSVC prologue and NEVER suspends other threads - MinHook's
// Freeze/Thaw can deadlock when called from inside a game's RHI init chain.
// ---------------------------------------------------------------------------
bool TryManualDetour(void* target, void* detour, void** origOut)
{
    const BYTE* t = static_cast<const BYTE*>(target);
    // Two safe 5-byte prologue patterns:
    //   A: mov [rsp+imm8], r64  (48 89 ?? 24 xx)  - e.g. Present
    //   B: push rbp; push rbx; push rsi; push rdi (40 55 53 56 57) - e.g. factory methods
    const bool patternA = t[0] == 0x48 && t[1] == 0x89 && t[3] == 0x24 &&
                          (t[2] == 0x5C || t[2] == 0x4C || t[2] == 0x54 || t[2] == 0x74 || t[2] == 0x7C ||
                           t[2] == 0x6C);
    const bool patternB = t[0] == 0x40 && t[1] == 0x55 && t[2] == 0x53 && t[3] == 0x56 && t[4] == 0x57;
    if (!patternA && !patternB)
        return false;
    const intptr_t rel = reinterpret_cast<intptr_t>(detour) - (reinterpret_cast<intptr_t>(t) + 5);
    if (rel < INT32_MIN || rel > INT32_MAX)
        return false;

    BYTE* tramp = static_cast<BYTE*>(
        VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp)
        return false;
    memcpy(tramp, t, 5);
    // Jump back to target+5 with an ABSOLUTE indirect jump. A 32-bit relative
    // jump only works if VirtualAlloc happened to place the trampoline within
    // +-2 GB of the target, which is not guaranteed (and silently jumped into
    // garbage when it did not).
    //   FF 25 00 00 00 00   jmp qword ptr [rip+0]
    //   <8-byte absolute address>
    tramp[5] = 0xFF;
    tramp[6] = 0x25;
    *reinterpret_cast<int32_t*>(tramp + 7) = 0;
    *reinterpret_cast<void**>(tramp + 11) = const_cast<BYTE*>(t + 5);

    DWORD trampOld = 0;
    VirtualProtect(tramp, 32, PAGE_EXECUTE_READ, &trampOld);
    FlushInstructionCache(GetCurrentProcess(), tramp, 32);

    // Publish origOut before patching target so any thread entering the detour
    // immediately sees a valid trampoline pointer.
    *origOut = tramp;

    DWORD old = 0;
    if (!VirtualProtect(target, 8, PAGE_EXECUTE_READWRITE, &old)) {
        *origOut = nullptr;
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    // Write all 5 bytes of the JMP atomically via a single 8-byte CAS so
    // concurrent callers never execute a half-written E9 instruction.
    LONG64 orig8 = 0;
    memcpy(&orig8, t, 8);
    BYTE patchBuf[8];
    memcpy(patchBuf, &orig8, 8);
    patchBuf[0] = 0xE9;
    const int32_t rel32 = static_cast<int32_t>(rel);
    memcpy(patchBuf + 1, &rel32, 4);
    LONG64 patch8 = 0;
    memcpy(&patch8, patchBuf, 8);
    InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(target), patch8, orig8);

    DWORD unused = 0;
    VirtualProtect(target, 8, old, &unused);
    FlushInstructionCache(GetCurrentProcess(), target, 8);
    return true;
}

// The D3D12 queue hooks are installed on demand, once the game's real device
// is known (captured from the factory's CreateSwapChain pDevice).

void HookSwapChainMethods(IDXGISwapChain* sc)
{
    if (!sc || g_presentHooked.load())
        return;
    std::lock_guard<std::mutex> lk(g_hookInstallMutex);
    if (g_presentHooked.load())
        return;

    void** vt = *reinterpret_cast<void***>(sc);
    void* present = vt[8];
    void* resize = vt[13];
    if (!present || !resize)
        return;

    // Query higher DXGI interfaces explicitly before reading extended vtable
    // slots so older DXGI 1.0 swap chains never read past the end of the vtable.
    void* present1 = nullptr;
    {
        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) && sc1) {
            void** vt1 = *reinterpret_cast<void***>(sc1);
            present1 = vt1[22]; // IDXGISwapChain1::Present1
            sc1->Release();
        }
    }
    void* setColorSpace1 = nullptr;
    void* resize1 = nullptr;
    {
        IDXGISwapChain3* sc3 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&sc3))) && sc3) {
            void** vt3 = *reinterpret_cast<void***>(sc3);
            setColorSpace1 = vt3[38]; // IDXGISwapChain3::SetColorSpace1
            resize1 = vt3[39];        // IDXGISwapChain3::ResizeBuffers1
            sc3->Release();
        }
    }

    if (TryManualDetour(present, reinterpret_cast<void*>(&PresentHook), &g_origPresentFn)) {
        ++g_hookedCount;
        logg::Write("detour: IDXGISwapChain::Present (manual, no freeze)");
    } else {
        logg::Write("manual detour mismatch: IDXGISwapChain::Present, falling back to MinHook");
        LPVOID tramp = nullptr;
        if (MH_CreateHook(present, reinterpret_cast<void*>(&PresentHook), &tramp) == MH_OK) {
            g_origPresentFn = tramp;
            MH_EnableHook(present);
            ++g_hookedCount;
            logg::Write("inline hook: IDXGISwapChain::Present (MinHook)");
        } else {
            logg::Write("inline hook FAILED: IDXGISwapChain::Present");
        }
    }
    if (present1 && present1 != present) {
        if (TryManualDetour(present1, reinterpret_cast<void*>(&Present1Hook), &g_origPresent1Fn)) {
            logg::Write("detour: IDXGISwapChain1::Present1 (manual, no freeze)");
        } else {
            logg::Write("manual detour mismatch: IDXGISwapChain1::Present1, falling back to MinHook");
            LPVOID tramp = nullptr;
            if (MH_CreateHook(present1, reinterpret_cast<void*>(&Present1Hook), &tramp) == MH_OK) {
                g_origPresent1Fn = tramp;
                MH_EnableHook(present1);
                logg::Write("inline hook: IDXGISwapChain1::Present1 (MinHook)");
            } else {
                logg::Write("inline hook FAILED: IDXGISwapChain1::Present1");
            }
        }
    } else if (present1) {
        logg::Write("Present1 == Present (no separate hook needed)");
    }
    if (!g_origResizeFn) {
        LPVOID tramp = nullptr;
        if (MH_CreateHook(resize, reinterpret_cast<void*>(&ResizeBuffersHook), &tramp) == MH_OK) {
            g_origResizeFn = tramp;
            MH_EnableHook(resize);
        }
    }
    if (resize1 && resize1 != resize && !g_origResize1Fn) {
        LPVOID tramp = nullptr;
        if (MH_CreateHook(resize1, reinterpret_cast<void*>(&ResizeBuffers1Hook), &tramp) == MH_OK) {
            g_origResize1Fn = tramp;
            MH_EnableHook(resize1);
            logg::Write("inline hook: IDXGISwapChain3::ResizeBuffers1");
        }
    }
    if (setColorSpace1 && !g_origSetColorSpace1Fn) {
        LPVOID tramp = nullptr;
        if (MH_CreateHook(setColorSpace1, reinterpret_cast<void*>(&SetColorSpace1Hook), &tramp) == MH_OK) {
            g_origSetColorSpace1Fn = tramp;
            MH_EnableHook(setColorSpace1);
            logg::Write("inline hook: IDXGISwapChain3::SetColorSpace1");
        }
    }
    g_presentHooked.store(g_origPresentFn != nullptr);
}

void HookFactoryMethods(IDXGIFactory* factory)
{
    if (!factory || g_factoryHooked.load())
        return;
    std::lock_guard<std::mutex> lk(g_hookInstallMutex);
    if (g_factoryHooked.load())
        return;
    void** vt = *reinterpret_cast<void***>(factory);
    void* create = vt[10];
    if (!create)
        return;

    void* createHwnd = nullptr;
    {
        IDXGIFactory2* f2 = nullptr;
        if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f2))) && f2) {
            void** vt2 = *reinterpret_cast<void***>(f2);
            createHwnd = vt2[15]; // IDXGIFactory2::CreateSwapChainForHwnd
            f2->Release();
        }
    }

    if (TryManualDetour(create, reinterpret_cast<void*>(&FactoryCreateSwapChainHook), &g_origFactoryCreateSC)) {
        logg::Write("detour: IDXGIFactory::CreateSwapChain (manual, no freeze)");
    } else {
        logg::Write("manual detour mismatch: IDXGIFactory::CreateSwapChain, falling back to MinHook");
        LPVOID tramp = nullptr;
        if (MH_CreateHook(create, reinterpret_cast<void*>(&FactoryCreateSwapChainHook), &tramp) == MH_OK) {
            g_origFactoryCreateSC = tramp;
            MH_EnableHook(create);
            logg::Write("inline hook: IDXGIFactory::CreateSwapChain (MinHook)");
        } else {
            logg::Write("inline hook FAILED: IDXGIFactory::CreateSwapChain");
        }
    }
    if (createHwnd) {
        if (TryManualDetour(createHwnd, reinterpret_cast<void*>(&FactoryCreateSwapChainForHwndHook),
                            &g_origFactoryCreateSCHwnd)) {
            logg::Write("detour: IDXGIFactory::CreateSwapChainForHwnd (manual, no freeze)");
        } else {
            logg::Write("manual detour mismatch: IDXGIFactory::CreateSwapChainForHwnd, falling back to MinHook");
            LPVOID tramp = nullptr;
            if (MH_CreateHook(createHwnd, reinterpret_cast<void*>(&FactoryCreateSwapChainForHwndHook), &tramp) ==
                MH_OK) {
                g_origFactoryCreateSCHwnd = tramp;
                MH_EnableHook(createHwnd);
                logg::Write("inline hook: IDXGIFactory::CreateSwapChainForHwnd (MinHook)");
            } else {
                logg::Write("inline hook FAILED: IDXGIFactory::CreateSwapChainForHwnd");
            }
        }
    }
    g_factoryHooked.store(g_origFactoryCreateSC != nullptr || g_origFactoryCreateSCHwnd != nullptr);
}

// ---------------------------------------------------------------------------
// MinHook inline hooks: patch the exported function entry points themselves,
// so games that resolve functions dynamically (GetProcAddress / delay-load /
// late-loaded engine DLLs, e.g. UE5's D3D12RHI) are caught too.
// ---------------------------------------------------------------------------
struct InlineTarget {
    const wchar_t* dll;
    const char* name;
    void* hookFn;
    void** origSlot;
};

InlineTarget g_inlineTargets[] = {
    { L"dxgi.dll", "CreateDXGIFactory", reinterpret_cast<void*>(&MyCreateDXGIFactory), &g_origCreateDXGIFactory },
    { L"dxgi.dll", "CreateDXGIFactory1", reinterpret_cast<void*>(&MyCreateDXGIFactory1), &g_origCreateDXGIFactory1 },
    { L"dxgi.dll", "CreateDXGIFactory2", reinterpret_cast<void*>(&MyCreateDXGIFactory2), &g_origCreateDXGIFactory2 },
    { L"d3d11.dll", "D3D11CreateDeviceAndSwapChain", reinterpret_cast<void*>(&MyD3D11CreateDeviceAndSwapChain),
      &g_origD3D11CreateDeviceAndSwapChain },
    // NOTE: d3d12.dll exports are deliberately NOT inline-hooked - patching
    // D3D12CreateDevice hangs protected games (NTE). The D3D12 device is
    // captured from the factory's CreateSwapChain pDevice parameter instead,
    // and the renderer uses its own command queue.
    { L"vulkan-1.dll", "vkCreateInstance", reinterpret_cast<void*>(&MyVkCreateInstance), &g_origVkCreateInstance },
    { L"vulkan-1.dll", "vkGetInstanceProcAddr", reinterpret_cast<void*>(&MyVkGetInstanceProcAddr),
      &g_origVkGetInstanceProcAddr },
    { L"vulkan-1.dll", "vkGetDeviceProcAddr", reinterpret_cast<void*>(&MyVkGetDeviceProcAddr),
      &g_origVkGetDeviceProcAddr },
    { L"vulkan-1.dll", "vkCreateDevice", reinterpret_cast<void*>(&MyVkCreateDevice), &g_origVkCreateDevice },
    { L"vulkan-1.dll", "vkGetDeviceQueue", reinterpret_cast<void*>(&MyVkGetDeviceQueue), &g_origVkGetDeviceQueue },
    { L"vulkan-1.dll", "vkGetDeviceQueue2", reinterpret_cast<void*>(&MyVkGetDeviceQueue2), &g_origVkGetDeviceQueue2 },
    { L"vulkan-1.dll", "vkCreateWin32SurfaceKHR", reinterpret_cast<void*>(&MyVkCreateWin32SurfaceKHR),
      &g_origVkCreateWin32SurfaceKHR },
    { L"vulkan-1.dll", "vkCreateSwapchainKHR", reinterpret_cast<void*>(&MyVkCreateSwapchainKHR),
      &g_origVkCreateSwapchainKHR },
    { L"vulkan-1.dll", "vkQueuePresentKHR", reinterpret_cast<void*>(&MyVkQueuePresentKHR), &g_origVkQueuePresentKHR },
};

void InlineHookOne(InlineTarget& t, bool allowLoad)
{
    HMODULE mod = GetModuleHandleW(t.dll);
    if (!mod) {
        if (!allowLoad)
            return;
        mod = LoadLibraryW(t.dll);
        if (!mod)
            return;
    }
    void* target = reinterpret_cast<void*>(GetProcAddress(mod, t.name));
    if (!target)
        return;
    LPVOID tramp = nullptr;
    MH_STATUS st = MH_CreateHook(target, t.hookFn, &tramp);
    if (st == MH_OK) {
        // Pin the hooked module so probing/FreeLibrary (e.g. vulkan-1.dll)
        // cannot unload it while MinHook still holds an entry at that base.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           reinterpret_cast<LPCWSTR>(target), &pinned);
        // ALWAYS take the MH trampoline: calling the raw export address after
        // MH patched it would recurse into our own hook and blow the stack.
        *t.origSlot = tramp;
        MH_EnableHook(target);
        logg::Write("inline hook: %ls!%s", t.dll, t.name);
    } else if (st != MH_ERROR_ALREADY_CREATED) {
        logg::Write("inline hook FAILED: %ls!%s (status=%d)", t.dll, t.name, (int)st);
    }
}

void EnsureInlineHooks(bool allowLoad)
{
    for (auto& t : g_inlineTargets)
        InlineHookOne(t, allowLoad);
}

// ---------------------------------------------------------------------------
// Late module loading (LdrRegisterDllNotification, Windows 8+)
// ---------------------------------------------------------------------------
typedef struct _CFX_UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
} CFX_UNICODE_STRING;

typedef struct _CFX_LDR_DLL_LOADED_NOTIFICATION_DATA {
    ULONG Flags;
    CFX_UNICODE_STRING* FullDllName;
    CFX_UNICODE_STRING* BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
} CFX_LDR_DLL_LOADED_NOTIFICATION_DATA;

typedef struct _CFX_LDR_DLL_UNLOADED_NOTIFICATION_DATA {
    ULONG Flags;
    CFX_UNICODE_STRING* FullDllName;
    CFX_UNICODE_STRING* BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
} CFX_LDR_DLL_UNLOADED_NOTIFICATION_DATA;

typedef union _CFX_LDR_DLL_NOTIFICATION_DATA {
    CFX_LDR_DLL_LOADED_NOTIFICATION_DATA Loaded;
    CFX_LDR_DLL_UNLOADED_NOTIFICATION_DATA Unloaded;
} CFX_LDR_DLL_NOTIFICATION_DATA;

typedef VOID(NTAPI* CFX_PLDR_DLL_NOTIFICATION_FUNCTION)(ULONG, CFX_LDR_DLL_NOTIFICATION_DATA*, PVOID);

#define CFX_LDR_DLL_NOTIFICATION_REASON_LOADED 1

typedef LONG CFX_NTSTATUS; // NTSTATUS may be missing from MinGW's public headers

PVOID g_ldrCookie = nullptr;
HANDLE g_dllHookEvent = nullptr;
std::atomic<uint32_t> g_pendingDllMask{ 0 };
std::atomic<bool> g_dllWorkerStop{ false };

constexpr const wchar_t* kWatchedDlls[4] = { L"d3d11.dll", L"d3d12.dll", L"dxgi.dll", L"vulkan-1.dll" };

bool BaseNameEqualsCI(const CFX_UNICODE_STRING* us, const wchar_t* lit)
{
    if (!us || !us->Buffer || !lit)
        return false;
    const size_t n = us->Length / sizeof(wchar_t);
    size_t i = 0;
    for (; i < n && lit[i]; ++i) {
        wchar_t a = us->Buffer[i];
        wchar_t b = lit[i];
        if (a >= L'A' && a <= L'Z')
            a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z')
            b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b)
            return false;
    }
    return i == n && lit[i] == L'\0';
}

// Runs completely outside the Loader Lock: installs MinHook inline hooks when
// OnDllNotification signals that a watched graphics DLL was loaded.
DWORD WINAPI DllHookWorker(void*)
{
    while (!g_dllWorkerStop.load()) {
        if (WaitForSingleObject(g_dllHookEvent, INFINITE) != WAIT_OBJECT_0)
            break;
        if (g_dllWorkerStop.load())
            break;
        uint32_t mask = g_pendingDllMask.exchange(0);
        for (uint32_t bit = 0; bit < 4; ++bit) {
            if ((mask & (1u << bit)) == 0)
                continue;
            const wchar_t* dll = kWatchedDlls[bit];
            logg::Write("target dll loaded: %ls (deferred inline hooking)", dll);
            std::lock_guard<std::mutex> lk(g_mutex);
            for (auto& it : g_inlineTargets) {
                if (_wcsicmp(it.dll, dll) == 0)
                    InlineHookOne(it, false);
            }
        }
    }
    return 0;
}

// Executed by ntdll while holding the OS Loader Lock! Must NEVER acquire
// user-mode mutexes, perform file I/O, or invoke MinHook's thread-freeze API.
VOID NTAPI OnDllNotification(ULONG reason, CFX_LDR_DLL_NOTIFICATION_DATA* data, PVOID /*context*/)
{
    if (reason != CFX_LDR_DLL_NOTIFICATION_REASON_LOADED || !data || !data->Loaded.BaseDllName)
        return;

    for (uint32_t bit = 0; bit < 4; ++bit) {
        if (BaseNameEqualsCI(data->Loaded.BaseDllName, kWatchedDlls[bit])) {
            g_pendingDllMask.fetch_or(1u << bit);
            if (g_dllHookEvent)
                SetEvent(g_dllHookEvent);
            break;
        }
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
bool Install(bool allowLoadModules)
{
    MH_Initialize();

    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (g_installed)
            return true;
        g_installed = true;
    }

    // Register the loader notification BEFORE scanning already-loaded modules
    // so a DLL loaded concurrently during Install() cannot slip through.
    g_dllHookEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_dllHookEvent) {
        HANDLE worker = CreateThread(nullptr, 0, &DllHookWorker, nullptr, 0, nullptr);
        if (worker)
            CloseHandle(worker);
    }

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
        auto reg = reinterpret_cast<CFX_NTSTATUS(NTAPI*)(ULONG, CFX_PLDR_DLL_NOTIFICATION_FUNCTION, PVOID, PVOID*)>(
            GetProcAddress(ntdll, "LdrRegisterDllNotification"));
        if (reg) {
            CFX_NTSTATUS st = reg(0, &OnDllNotification, nullptr, &g_ldrCookie);
            logg::Write("LdrRegisterDllNotification -> %ld", (long)st);
        } else {
            logg::Write("LdrRegisterDllNotification NOT FOUND");
        }
    }

    // Inline hooks on everything already loaded (dxgi always is; the rest get
    // hooked here only outside DllMain, otherwise from DllHookWorker when
    // OnDllNotification signals they loaded).
    EnsureInlineHooks(allowLoadModules);
    logg::Write("hooks: inline hook layer installed");
    return true;
}

void Shutdown()
{
    if (g_ldrCookie) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) {
            auto unreg = reinterpret_cast<CFX_NTSTATUS(NTAPI*)(PVOID)>(
                GetProcAddress(ntdll, "LdrUnregisterDllNotification"));
            if (unreg)
                unreg(g_ldrCookie);
        }
        g_ldrCookie = nullptr;
    }
    g_dllWorkerStop.store(true);
    if (g_dllHookEvent)
        SetEvent(g_dllHookEvent);
    std::vector<ID3D12CommandQueue*> queuesToRelease;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        for (auto& kv : g_d3d12Queues) {
            if (kv.second)
                queuesToRelease.push_back(kv.second);
        }
        g_d3d12Queues.clear();
        if (g_d3d12.queue) {
            queuesToRelease.push_back(g_d3d12.queue);
            g_d3d12.queue = nullptr;
            g_d3d12QueueCaptured.store(false, std::memory_order_release);
        }
        g_swapChainColorSpaces.clear();
        g_swapChainLastPresentMs.clear();
        g_primarySwapChain = nullptr;
        g_filterSwapChain = nullptr;
    }
    for (auto* q : queuesToRelease)
        q->Release();
}

long HookedSwapChainCount()
{
    return g_hookedCount.load();
}

void InvalidateDisplayPeakNits()
{
    g_cachedPeakNits.store(0.0f);
}

float CachedDisplayPeakNits()
{
    return g_cachedPeakNits.load();
}

bool QuerySwapChainColorSpace(IDXGISwapChain* swapChain, DXGI_COLOR_SPACE_TYPE* outColorSpace)
{
    if (!swapChain || !outColorSpace)
        return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_swapChainColorSpaces.find(swapChain);
    if (it == g_swapChainColorSpaces.end())
        return false;
    *outColorSpace = it->second;
    return true;
}

float QueryDisplayPeakNits(IDXGISwapChain* sc)
{
    const float cached = g_cachedPeakNits.load();
    if (cached > 0.0f)
        return cached;

    float peak = 0.0f;
    if (sc) {
        // IDXGISwapChain4 only exposes SetHDRMetaData (no getter); the
        // display's MaxLuminance is the tone mapping target. Log the display
        // peak once for diagnostics.
        IDXGIOutput* out = nullptr;
        if (SUCCEEDED(sc->GetContainingOutput(&out)) && out) {
            IDXGIOutput6* out6 = nullptr;
            if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&out6))) && out6) {
                DXGI_OUTPUT_DESC1 d = {};
                if (SUCCEEDED(out6->GetDesc1(&d)))
                    peak = d.MaxLuminance;
                out6->Release();
            }
            out->Release();
        }
    }

    if (peak <= 0.0f)
        peak = 1000.0f;
    g_cachedPeakNits.store(peak);
    logg::Write("HDR display peak: %.0f nits (tone mapping target)", peak);
    return peak;
}

const D3D12Capture* D3D12()
{
    return &g_d3d12;
}

ID3D12CommandQueue* D3D12QueueForSwapChain(IDXGISwapChain* swapChain)
{
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_d3d12Queues.find(swapChain);
    if (it != g_d3d12Queues.end())
        return it->second;
    return g_d3d12.queue;
}

const VulkanCapture* Vulkan()
{
    return &g_vk;
}

bool QueryVulkanQueueFamily(VkQueue queue, uint32_t* outFamily)
{
    if (!queue || !outFamily)
        return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_vkQueueInfo.find(queue);
    if (it == g_vkQueueInfo.end())
        return false;
    *outFamily = it->second.family;
    return true;
}

} // namespace hooks
} // namespace cfx
