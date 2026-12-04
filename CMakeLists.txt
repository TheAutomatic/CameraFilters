cmake_minimum_required(VERSION 3.16)
project(CameraFiltersOptiScaler LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CFX_SOURCES
    src/main.cpp
    src/hooks.cpp
    src/shaders_hlsl.cpp
    src/d3d11_renderer.cpp
    src/d3d12_renderer.cpp
    src/vulkan_renderer.cpp
    src/render.cpp
    src/lut.cpp
    src/menu.cpp
    src/opti_menu.cpp
    src/i18n.cpp
    src/settings.cpp
    src/logg.cpp
    3rdparty/minhook/src/buffer.c
    3rdparty/minhook/src/hook.c
    3rdparty/minhook/src/trampoline.c
    3rdparty/minhook/src/hde/hde32.c
    3rdparty/minhook/src/hde/hde64.c
    3rdparty/imgui/imgui.cpp
    3rdparty/imgui/imgui_draw.cpp
    3rdparty/imgui/imgui_tables.cpp
    3rdparty/imgui/imgui_widgets.cpp
    3rdparty/imgui/backends/imgui_impl_win32.cpp
    3rdparty/imgui/backends/imgui_impl_dx11.cpp
    3rdparty/imgui/backends/imgui_impl_dx12.cpp
    3rdparty/imgui/backends/imgui_impl_vulkan.cpp
)

# Embedded SPIR-V shaders (regenerate with tools/build_vk_shaders.bat)
set(CFX_SPV_OBJECTS
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/vk/vs.vert.o
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/vk/final.frag.o
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/vk/bright.frag.o
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/vk/blurh.frag.o
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/vk/blurv.frag.o
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/vk/composite.frag.o
)

add_library(CameraFilters SHARED ${CFX_SOURCES})

target_include_directories(CameraFilters PRIVATE
    include
    3rdparty
    3rdparty/imgui
    3rdparty/directx
    3rdparty/minhook/include
)

target_compile_definitions(CameraFilters PRIVATE
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    VK_USE_PLATFORM_WIN32_KHR
    CFX_HAVE_DX12_BACKEND
    CFX_HAVE_VULKAN_BACKEND
    IMGUI_IMPL_VULKAN_NO_PROTOTYPES
)

if(MSVC)
    target_compile_options(CameraFilters PRIVATE /O2 /W3 /EHsc /utf-8)
    target_link_libraries(CameraFilters PRIVATE d3d11 dxgi user32 imm32 d3dcompiler d3d12 gdi32 dwmapi ${CFX_SPV_OBJECTS})
else()
    target_compile_definitions(CameraFilters PRIVATE _M_X64)
    target_compile_options(CameraFilters PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/directx/d3d12_mingw_uuid.h)
    target_link_options(CameraFilters PRIVATE -static -static-libgcc -static-libstdc++)
    target_link_libraries(CameraFilters PRIVATE d3d11 dxgi user32 imm32 d3dcompiler_47 d3d12 gdi32 dwmapi ${CFX_SPV_OBJECTS})
endif()

# OptiScaler loads *.asi files from the plugins folder
set_target_properties(CameraFilters PROPERTIES
    PREFIX ""
    OUTPUT_NAME "CameraFilters"
    SUFFIX ".asi"
)
