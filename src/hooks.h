// CameraFilters - hook layer public API + API capture structs.
#pragma once

#include <windows.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

namespace cfx {
namespace hooks {

// Installs all hooks (DXGI/D3D11/D3D12/Vulkan capture + swapchain present).
// Call once at startup. allowLoadModules=false keeps the install passive: DLLs
// that are not loaded yet are hooked later through LdrRegisterDllNotification
// or on the first DXGI factory call. Keep it false so the plugin never forces
// d3d11/d3d12/vulkan into a process that does not use them.
bool Install(bool allowLoadModules);

// Unregisters loader notifications on dynamic DLL unload.
void Shutdown();

// Number of IDXGISwapChain present hooks currently installed.
long HookedSwapChainCount();

// Display peak luminance in nits (IDXGIOutput6), cached. Returns 1000 when the
// output cannot be queried (flip-model/hidden windows). Used as the HDR tone
// mapping target when the user leaves "Peak nits" on Auto.
float QueryDisplayPeakNits(IDXGISwapChain* swapChain);

// Invalidates the cached display peak luminance (called on resize / display change).
void InvalidateDisplayPeakNits();

// Cached display peak without touching a swap chain (0 = not queried yet).
// Used by the menu to show what "0 = auto" resolves to.
float CachedDisplayPeakNits();

// Returns true if IDXGISwapChain3::SetColorSpace1 was explicitly called on
// `swapChain`, writing the recorded color space to `outColorSpace`.
bool QuerySwapChainColorSpace(IDXGISwapChain* swapChain, DXGI_COLOR_SPACE_TYPE* outColorSpace);

// D3D12 context. The device is captured from the factory's CreateSwapChain
// pDevice parameter; the command queue via the CreateCommandQueue code hook
// (installed with a WARP probe device at the first factory hit - never inside
// the game's RHI init chain). Pointers are borrowed.
struct D3D12Capture {
    ID3D12Device* device = nullptr;          // AddRef'd, valid for process lifetime
    ID3D12CommandQueue* queue = nullptr;     // game's queue (used by the renderer)
};
const D3D12Capture* D3D12();

// Queue associated with a specific swap chain. Frame generation creates a
// secondary swap chain with its own DIRECT queue; submitting on the primary
// queue for that swap chain hangs the device (WuWa 0x887A002B). Returns the
// captured queue for `swapChain`, falling back to the global game queue.
ID3D12CommandQueue* D3D12QueueForSwapChain(IDXGISwapChain* swapChain);

// Vulkan context captured from vkCreateDevice / vkGetDeviceQueue /
// vkCreateWin32SurfaceKHR / vkCreateSwapchainKHR.
struct VulkanCapture {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t graphicsQueueFamily = UINT32_MAX;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    HWND window = nullptr;
    // Swapchain (created with SAMPLED|TRANSFER_SRC usage added by our hook so
    // the renderer can read the presented frame).
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchainFormat = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR swapchainColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D swapchainExtent = {};
};
const VulkanCapture* Vulkan();

// Returns true if the queue family of `queue` was recorded from vkGetDeviceQueue(2).
bool QueryVulkanQueueFamily(VkQueue queue, uint32_t* outFamily);

} // namespace hooks
} // namespace cfx
