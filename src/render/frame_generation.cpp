#include "render/frame_generation.h"
#include "app/package_paths.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <ffx_api/ffx_api.h>
#include <ffx_api/ffx_api_loader.h>
#include <ffx_api/ffx_framegeneration.h>
#include <ffx_api/dx12/ffx_api_dx12.h>
#endif

namespace sgt::host::frame_generation
{
#ifdef _WIN32
namespace
{

using SwapchainCreateHook = void*(SDLCALL*)(void*, void*, void*, void*, void*, void*);
using SwapchainResizeHook = void(SDLCALL*)(void*);
using SwapchainDestroyHook = bool(SDLCALL*)(void*);
using SetSwapchainHooksFn = void(SDLCALL*)(SwapchainCreateHook, SwapchainResizeHook, SwapchainResizeHook, SwapchainDestroyHook);
using BeforePresentHook = void(SDLCALL*)(void*);
using SetBeforePresentFn = void(SDLCALL*)(BeforePresentHook);
using NativeComputeCallback = bool(SDLCALL*)(void*, void*, void**, Uint32, void*);
using RunFrameGenPrepareFn = bool(SDLCALL*)(SDL_GPUCommandBuffer*, SDL_GPUTexture**, Uint32, NativeComputeCallback, void*);
using GetTextureResourceFn = void*(SDLCALL*)(SDL_GPUTexture*);

struct ContextParams
{
    uint32_t display_width = 0;
    uint32_t display_height = 0;
    uint32_t max_render_width = 0;
    uint32_t max_render_height = 0;
    uint32_t format = 0;
    bool hdr = false;
    bool reversed_depth = false;

    bool operator==(const ContextParams& other) const
    {
        return display_width == other.display_width && display_height == other.display_height &&
               max_render_width == other.max_render_width && max_render_height == other.max_render_height &&
               format == other.format && hdr == other.hdr && reversed_depth == other.reversed_depth;
    }
};

std::mutex g_mutex;
HMODULE g_module = nullptr;
bool g_load_attempted = false;
ffxFunctions g_ffx = {};

SetSwapchainHooksFn g_set_hooks = nullptr;
SetBeforePresentFn g_set_before_present = nullptr;
RunFrameGenPrepareFn g_run_prepare = nullptr;
GetTextureResourceFn g_get_texture_resource = nullptr;

ID3D12Device* g_device = nullptr;
ffxContext g_context_swapchain = nullptr;
ffxContext g_context_fg = nullptr;
IDXGISwapChain4* g_swapchain_fg = nullptr;

uint32_t g_display_width = 0;
uint32_t g_display_height = 0;
DXGI_FORMAT g_dxgi_format = DXGI_FORMAT_UNKNOWN;
ContextParams g_created = {};

uint64_t g_frame_id = 0;
bool g_generation_enabled = false;
bool g_prepared_this_frame = false;
bool g_logged_create_error = false;
bool g_logged_dispatch_error = false;

// Lock-free state read by AMD's frame_generation_callback (may execute on FFX pacing thread).
std::atomic<uint32_t> g_transfer_function{FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB};
std::atomic<float> g_max_luminance_nits{300.f};
std::atomic<bool> g_reset_this_frame{true};
std::atomic<uint64_t> g_generated_frames{0};

uint32_t to_transfer_function(DXGI_FORMAT format)
{
    if (format == DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
    }
    if (format == DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ;
    }
    return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
}

bool load_runtime_locked()
{
    if (g_load_attempted)
    {
        return g_module != nullptr;
    }
    g_load_attempted = true;

    const auto path = cache_directory() / L"amd_fidelityfx_dx12.dll";
    g_module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (g_module)
    {
        ffxLoadFunctions(&g_ffx, g_module);
    }
    if (!g_module || !g_ffx.CreateContext || !g_ffx.DestroyContext || !g_ffx.Configure || !g_ffx.Query || !g_ffx.Dispatch)
    {
        std::printf("FSR 3.1 frame generation unavailable: cannot load amd_fidelityfx_dx12.dll (Windows %lu).\n",
                    static_cast<unsigned long>(GetLastError()));
        if (g_module)
        {
            FreeLibrary(g_module);
            g_module = nullptr;
        }
        g_ffx = {};
        return false;
    }
    std::printf("FSR 3.1 frame generation runtime loaded (amd_fidelityfx_dx12.dll).\n");
    return true;
}

bool resolve_sdl_exports_locked()
{
    if (g_set_hooks && g_run_prepare && g_get_texture_resource)
    {
        return true;
    }
    HMODULE sdl = GetModuleHandleW(L"SDL3.dll");
    if (!sdl)
    {
        return false;
    }
    g_set_hooks = reinterpret_cast<SetSwapchainHooksFn>(GetProcAddress(sdl, "SDL_SGT_SetD3D12SwapchainHooks_v1"));
    g_set_before_present = reinterpret_cast<SetBeforePresentFn>(GetProcAddress(sdl, "SDL_SGT_SetD3D12BeforePresent_v1"));
    g_run_prepare = reinterpret_cast<RunFrameGenPrepareFn>(GetProcAddress(sdl, "SDL_SGT_RunD3D12FrameGenPrepare_v1"));
    g_get_texture_resource = reinterpret_cast<GetTextureResourceFn>(GetProcAddress(sdl, "SDL_SGT_GetD3D12TextureResource_v1"));
    return g_set_hooks && g_run_prepare && g_get_texture_resource;
}

ffxReturnCode_t frame_generation_callback(ffxDispatchDescFrameGeneration* params, void* user_context)
{
    if (!params || !user_context)
    {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    params->backbufferTransferFunction = g_transfer_function.load(std::memory_order_relaxed);
    params->minMaxLuminance[0] = 0.0f;
    params->minMaxLuminance[1] = g_max_luminance_nits.load(std::memory_order_relaxed);
    params->reset = g_reset_this_frame.exchange(false, std::memory_order_relaxed);

    ffxReturnCode_t result = g_ffx.Dispatch(static_cast<ffxContext*>(user_context), &params->header);
    if (result == FFX_API_RETURN_OK && params->numGeneratedFrames > 0)
    {
        g_generated_frames.fetch_add(params->numGeneratedFrames, std::memory_order_relaxed);
    }
    else if (result != FFX_API_RETURN_OK && !g_logged_dispatch_error)
    {
        std::printf("FSR 3.1 frame generation dispatch failed: %u (rect=%d,%d %dx%d).\n",
                    static_cast<unsigned>(result),
                    params->generationRect.left, params->generationRect.top,
                    params->generationRect.width, params->generationRect.height);
        g_logged_dispatch_error = true;
    }
    return result;
}

// The frame-generation swapchain waits for composition of the previous
// real image inside Present. Signal at the end of that work so the game
// can sleep while the presentation thread is still preparing it.
std::mutex g_composition_mutex;
std::condition_variable g_composed;
uint64_t g_composed_id = 0;
uint64_t g_pending_id = 0;

ffxReturnCode_t compose_frame(ffxCallbackDescFrameGenerationPresent* frame, void*)
{
    if (!frame || !frame->commandList || !frame->currentBackBuffer.resource || !frame->outputSwapChainBuffer.resource ||
        frame->currentUI.resource || frame->outputSwapChainBuffer.state != FFX_API_RESOURCE_STATE_PRESENT ||
        (frame->currentBackBuffer.state != FFX_API_RESOURCE_STATE_PRESENT &&
         frame->currentBackBuffer.state != FFX_API_RESOURCE_STATE_UNORDERED_ACCESS))
    {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    // We supply a HUD-less color input for interpolation. The final HUD is
    // already in the back buffer, with no separate UI plane to composite.
    auto* commands = static_cast<ID3D12GraphicsCommandList*>(frame->commandList);
    auto* source = static_cast<ID3D12Resource*>(frame->currentBackBuffer.resource);
    auto* target = static_cast<ID3D12Resource*>(frame->outputSwapChainBuffer.resource);
    const auto state = frame->currentBackBuffer.state == FFX_API_RESOURCE_STATE_UNORDERED_ACCESS
        ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_PRESENT;
    D3D12_RESOURCE_BARRIER copy[2]{};
    copy[0].Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    copy[1].Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST};
    commands->ResourceBarrier(2, copy);
    commands->CopyResource(target, source);
    for (auto& barrier : copy)
    {
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    }
    commands->ResourceBarrier(2, copy);
    if (!frame->isGeneratedFrame)
    {
        {
            std::lock_guard<std::mutex> lock(g_composition_mutex);
            g_composed_id = frame->frameID;
        }
        g_composed.notify_one();
    }
    return FFX_API_RETURN_OK;
}

void SDLCALL on_before_present(void* swapchain)
{
    uint64_t previous;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_generation_enabled || static_cast<IDXGISwapChain3*>(g_swapchain_fg) != swapchain)
        {
            return;
        }
        previous = g_pending_id;
        g_pending_id = g_frame_id;
    }
    if (!previous)
    {
        return;
    }

    // SDL already queued the current frame. Sleep until the presenter has
    // recorded the previous real copy. FSR still enforces its own fences.
    std::unique_lock<std::mutex> lock(g_composition_mutex);
    if (g_composed_id && !g_composed.wait_for(lock, std::chrono::milliseconds(32),
                                             [previous] { return g_composed_id == previous; }))
    {
        // Resume waiting only after the next callback if a frame was dropped.
        g_composed_id = 0;
    }
}

void configure_locked(bool enabled, ID3D12Resource* hudless, const SDL_Rect& rect)
{
    if (!g_context_fg || !g_swapchain_fg)
    {
        return;
    }
    // Disabling an already disabled context can still synchronize with the present queue.
    if (!enabled && !g_generation_enabled)
    {
        return;
    }

    ffxConfigureDescFrameGeneration config = {};
    config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    config.swapChain = g_swapchain_fg;
    config.presentCallback = enabled && g_set_before_present ? compose_frame : nullptr;
    config.frameGenerationCallback = enabled ? frame_generation_callback : nullptr;
    config.frameGenerationCallbackUserContext = enabled ? &g_context_fg : nullptr;
    config.frameGenerationEnabled = enabled;
    config.allowAsyncWorkloads = false;
    config.HUDLessColor = (enabled && hudless) ? ffxApiGetResourceDX12(hudless, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ) : FfxApiResource{};
    config.generationRect.left = rect.x;
    config.generationRect.top = rect.y;
    config.generationRect.width = rect.w;
    config.generationRect.height = rect.h;
    config.frameID = g_frame_id;

    ffxReturnCode_t result = g_ffx.Configure(&g_context_fg, &config.header);
    if (result == FFX_API_RETURN_OK)
    {
        g_generation_enabled = enabled;
    }
    if (!enabled || result != FFX_API_RETURN_OK)
    {
        g_pending_id = 0;
    }
    if (result != FFX_API_RETURN_OK && !g_logged_dispatch_error)
    {
        std::printf("FSR 3.1 frame generation configure failed: %u.\n", static_cast<unsigned>(result));
        g_logged_dispatch_error = true;
    }
}

void destroy_fg_context_locked()
{
    if (!g_context_fg)
    {
        return;
    }
    configure_locked(false, nullptr, SDL_Rect{0, 0, 0, 0});
    g_ffx.DestroyContext(&g_context_fg, nullptr);
    g_context_fg = nullptr;
    g_generation_enabled = false;
    g_prepared_this_frame = false;
    g_reset_this_frame.store(true, std::memory_order_relaxed);
}

bool create_fg_context_locked(const ContextParams& params)
{
    if (!g_device || !g_swapchain_fg)
    {
        return false;
    }

    ffxCreateBackendDX12Desc backend_desc = {};
    backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend_desc.device = g_device;

    ffxCreateContextDescFrameGeneration desc = {};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    desc.header.pNext = &backend_desc.header;
    desc.flags = (params.reversed_depth ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0u) |
                 (params.hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u);
    desc.displaySize = {params.display_width, params.display_height};
    desc.maxRenderSize = {params.max_render_width, params.max_render_height};
    desc.backBufferFormat = params.format;

    ffxReturnCode_t result = g_ffx.CreateContext(&g_context_fg, &desc.header, nullptr);
    if (result != FFX_API_RETURN_OK)
    {
        g_context_fg = nullptr;
        if (!g_logged_create_error)
        {
            std::printf("FSR 3.1 frame generation context creation failed: %u.\n", static_cast<unsigned>(result));
            g_logged_create_error = true;
        }
        return false;
    }

    g_created = params;
    g_logged_create_error = false;
    g_logged_dispatch_error = false;
    g_reset_this_frame.store(true, std::memory_order_relaxed);
    std::printf("FSR 3.1 frame generation ready: display %ux%u, render %ux%u, %s.\n",
                params.display_width, params.display_height,
                params.max_render_width, params.max_render_height,
                params.hdr ? "HDR scRGB" : "SDR");
    return true;
}

void update_swapchain_desc_locked(IDXGISwapChain3* swapchain)
{
    if (!swapchain)
    {
        return;
    }
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    if (SUCCEEDED(swapchain->GetDesc1(&desc)))
    {
        g_display_width = desc.Width;
        g_display_height = desc.Height;
        g_dxgi_format = desc.Format;
        g_transfer_function.store(to_transfer_function(desc.Format), std::memory_order_relaxed);
    }
}

void* SDLCALL on_swapchain_create(void* device, void* command_queue, void* factory, void* hwnd, void* desc1, void* fullscreen_desc)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!load_runtime_locked())
    {
        return nullptr;
    }
    // If a previous swapchain somehow survived, tear down cleanly first.
    if (g_context_fg)
    {
        destroy_fg_context_locked();
    }
    if (g_context_swapchain)
    {
        if (g_swapchain_fg)
        {
            g_swapchain_fg->Release();
            g_swapchain_fg = nullptr;
        }
        g_ffx.DestroyContext(&g_context_swapchain, nullptr);
        g_context_swapchain = nullptr;
    }

    IDXGISwapChain4* swapchain = nullptr;
    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create_desc = {};
    create_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    create_desc.swapchain = &swapchain;
    create_desc.hwnd = static_cast<HWND>(hwnd);
    create_desc.desc = static_cast<DXGI_SWAP_CHAIN_DESC1*>(desc1);
    create_desc.fullscreenDesc = static_cast<DXGI_SWAP_CHAIN_FULLSCREEN_DESC*>(fullscreen_desc);
    create_desc.dxgiFactory = static_cast<IDXGIFactory*>(factory);
    create_desc.gameQueue = static_cast<ID3D12CommandQueue*>(command_queue);

    ffxReturnCode_t result = g_ffx.CreateContext(&g_context_swapchain, &create_desc.header, nullptr);
    if (result != FFX_API_RETURN_OK || !swapchain)
    {
        std::printf("FSR 3.1 frame generation swapchain creation failed: %u (falling back to standard swapchain).\n",
                    static_cast<unsigned>(result));
        g_context_swapchain = nullptr;
        return nullptr;
    }

    g_device = static_cast<ID3D12Device*>(device);
    g_swapchain_fg = swapchain;
    g_frame_id = 0;
    g_pending_id = 0;
    {
        std::lock_guard<std::mutex> composition_lock(g_composition_mutex);
        g_composed_id = 0;
    }
    g_prepared_this_frame = false;
    g_generation_enabled = false;
    update_swapchain_desc_locked(swapchain);
    return static_cast<IDXGISwapChain3*>(swapchain);
}

void SDLCALL on_swapchain_before_resize(void* swapchain)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_swapchain_fg && static_cast<void*>(static_cast<IDXGISwapChain3*>(g_swapchain_fg)) == swapchain)
    {
        destroy_fg_context_locked();
    }
}

void SDLCALL on_swapchain_after_resize(void* swapchain)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_swapchain_fg && static_cast<void*>(static_cast<IDXGISwapChain3*>(g_swapchain_fg)) == swapchain)
    {
        update_swapchain_desc_locked(static_cast<IDXGISwapChain3*>(swapchain));
    }
}

bool SDLCALL on_swapchain_destroy(void* swapchain)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_swapchain_fg || static_cast<void*>(static_cast<IDXGISwapChain3*>(g_swapchain_fg)) != swapchain)
    {
        return false;
    }
    destroy_fg_context_locked();
    g_swapchain_fg->Release();
    g_swapchain_fg = nullptr;
    if (g_context_swapchain)
    {
        g_ffx.DestroyContext(&g_context_swapchain, nullptr);
        g_context_swapchain = nullptr;
    }
    g_device = nullptr;
    g_display_width = 0;
    g_display_height = 0;
    g_dxgi_format = DXGI_FORMAT_UNKNOWN;
    return true;
}

struct PrepareCallbackData
{
    const FrameGenPrepareParams* params = nullptr;
    uint64_t frame_id = 0;
};

bool SDLCALL prepare_compute_callback(void* /*device*/, void* command_list, void** resources, Uint32 count, void* userdata)
{
    if (!command_list || !resources || count < 2 || !userdata)
    {
        return false;
    }
    const auto& data = *static_cast<const PrepareCallbackData*>(userdata);
    const auto& p = *data.params;

    ffxDispatchDescFrameGenerationPrepareCameraInfo camera_info = {};
    camera_info.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
    std::memcpy(camera_info.cameraPosition, p.camera_position, sizeof(float) * 3);
    std::memcpy(camera_info.cameraUp, p.camera_up, sizeof(float) * 3);
    std::memcpy(camera_info.cameraRight, p.camera_right, sizeof(float) * 3);
    std::memcpy(camera_info.cameraForward, p.camera_forward, sizeof(float) * 3);

    ffxDispatchDescFrameGenerationPrepare prepare = {};
    prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
    prepare.header.pNext = &camera_info.header;
    prepare.frameID = data.frame_id;
    prepare.commandList = command_list;
    prepare.renderSize = {static_cast<uint32_t>(p.render_width), static_cast<uint32_t>(p.render_height)};
    prepare.jitterOffset = {p.jitter_x, p.jitter_y};
    prepare.motionVectorScale = {1.0f, 1.0f};
    prepare.frameTimeDelta = std::clamp(p.delta_ms, 0.5f, 250.0f);
    prepare.cameraNear = p.reversed_depth ? p.far_plane : p.near_plane;
    prepare.cameraFar = p.reversed_depth ? p.near_plane : p.far_plane;
    prepare.cameraFovAngleVertical = std::clamp(p.fov_vertical, 0.1f, 3.0f);
    prepare.viewSpaceToMetersFactor = 1.0f;
    prepare.depth = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(resources[0]), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    prepare.motionVectors = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(resources[1]), FFX_API_RESOURCE_STATE_COMPUTE_READ);

    ffxReturnCode_t result = g_ffx.Dispatch(&g_context_fg, &prepare.header);
    if (result != FFX_API_RETURN_OK)
    {
        if (!g_logged_dispatch_error)
        {
            std::printf("FSR 3.1 frame generation prepare failed: %u.\n", static_cast<unsigned>(result));
            g_logged_dispatch_error = true;
        }
        return false;
    }
    return true;
}

} // namespace
#endif

bool install_hooks()
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!resolve_sdl_exports_locked())
    {
        std::printf("FSR 3.1 frame generation unavailable: SDL3 D3D12 swapchain hook exports missing.\n");
        return false;
    }
    if (!load_runtime_locked())
    {
        return false;
    }
    g_set_hooks(on_swapchain_create, on_swapchain_before_resize, on_swapchain_after_resize, on_swapchain_destroy);
    if (g_set_before_present)
    {
        g_set_before_present(on_before_present);
    }
    return true;
#else
    return false;
#endif
}

void uninstall_hooks()
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_set_before_present)
    {
        g_set_before_present(nullptr);
    }
    if (g_set_hooks)
    {
        g_set_hooks(nullptr, nullptr, nullptr, nullptr);
    }
    destroy_fg_context_locked();
    if (g_module && !g_context_swapchain)
    {
        FreeLibrary(g_module);
        g_module = nullptr;
        g_load_attempted = false;
        g_ffx = {};
    }
#endif
}

bool active()
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_context_swapchain != nullptr && g_swapchain_fg != nullptr;
#else
    return false;
#endif
}

bool swapchain_info(int& width, int& height, bool& hdr)
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_context_swapchain || !g_swapchain_fg || g_display_width == 0 || g_display_height == 0)
    {
        return false;
    }
    width = static_cast<int>(g_display_width);
    height = static_cast<int>(g_display_height);
    hdr = g_dxgi_format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    return true;
#else
    (void)width;
    (void)height;
    (void)hdr;
    return false;
#endif
}

bool prepare(SDL_GPUCommandBuffer* command, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const FrameGenPrepareParams& params)
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_context_swapchain || !g_swapchain_fg || !g_run_prepare || !command || !depth || !motion)
    {
        return false;
    }
    if (g_display_width == 0 || g_display_height == 0 || params.render_width <= 0 || params.render_height <= 0)
    {
        return false;
    }

    ContextParams wanted = {};
    wanted.display_width = g_display_width;
    wanted.display_height = g_display_height;
    wanted.max_render_width = static_cast<uint32_t>(params.render_width);
    wanted.max_render_height = static_cast<uint32_t>(params.render_height);
    wanted.format = ffxApiGetSurfaceFormatDX12(g_dxgi_format);
    wanted.hdr = g_dxgi_format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    wanted.reversed_depth = params.reversed_depth;

    if (g_context_fg && !(wanted == g_created))
    {
        // Note: only recreate if dimensions/format/depth mode changed.
        destroy_fg_context_locked();
    }
    if (!g_context_fg && !create_fg_context_locked(wanted))
    {
        return false;
    }

    ++g_frame_id;
    if (params.reset)
    {
        g_reset_this_frame.store(true, std::memory_order_relaxed);
    }

    PrepareCallbackData cb_data = {};
    cb_data.params = &params;
    cb_data.frame_id = g_frame_id;

    SDL_GPUTexture* textures[2] = {depth, motion};
    bool ok = g_run_prepare(command, textures, 2, prepare_compute_callback, &cb_data);
    g_prepared_this_frame = ok;
    return ok;
#else
    (void)command;
    (void)depth;
    (void)motion;
    (void)params;
    return false;
#endif
}

void end_frame(SDL_GPUTexture* hudless, const SDL_Rect& generation_rect, bool enable, float max_luminance_nits)
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_context_fg || !g_swapchain_fg)
    {
        g_prepared_this_frame = false;
        return;
    }

    ID3D12Resource* hudless_res = (enable && hudless && g_get_texture_resource)
                                      ? static_cast<ID3D12Resource*>(g_get_texture_resource(hudless))
                                      : nullptr;
    const bool can_generate = enable && g_prepared_this_frame && hudless_res != nullptr &&
                              generation_rect.w > 0 && generation_rect.h > 0;
    if (can_generate)
    {
        g_max_luminance_nits.store(std::clamp(max_luminance_nits, 80.0f, 10000.0f), std::memory_order_relaxed);
        configure_locked(true, hudless_res, generation_rect);
    }
    else
    {
        configure_locked(false, nullptr, SDL_Rect{0, 0, 0, 0});
    }
    g_prepared_this_frame = false;
#else
    (void)hudless;
    (void)generation_rect;
    (void)enable;
    (void)max_luminance_nits;
#endif
}

std::uint64_t generated_frames()
{
#ifdef _WIN32
    return g_generated_frames.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

} // namespace sgt::host::frame_generation
