#include "render/frame_generation.h"
#include "app/graphics_settings.h"
#ifdef _WIN32
#include "render/frame_generation_backend.h"
#include "render/xbox_shaders.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#endif

namespace sgt::host::frame_generation
{
#ifdef _WIN32
std::atomic<std::uint64_t> generated_frame_count{0};

unsigned Tuning::automatic_multiplier() const
{
    const double rendered = frame_limit ? double(frame_limit) : 60.0;
    return unsigned(std::clamp(std::ceil(refresh_hz / rendered - 0.1), 2.0, 6.0));
}

namespace
{

using sgt::render::load_shader;
using SwapchainCreateHook = void*(SDLCALL*)(void*, void*, void*, void*, void*, void*);
using SwapchainResizeHook = void(SDLCALL*)(void*);
using SwapchainDestroyHook = bool(SDLCALL*)(void*);
using BeforePresentHook = void(SDLCALL*)(void*);
using AfterPresentHook = void(SDLCALL*)(void*, long);
using PresentConversion = bool(SDLCALL*)(SDL_GPUCommandBuffer*, SDL_GPUTexture*, SDL_GPUTexture*, Uint32, Uint32);

struct SdlHooks
{
    void(SDLCALL* swapchain)(SwapchainCreateHook, SwapchainResizeHook, SwapchainResizeHook, SwapchainDestroyHook) = nullptr;
    void(SDLCALL* before_present)(BeforePresentHook) = nullptr;
    void(SDLCALL* after_present)(AfterPresentHook) = nullptr;
    void(SDLCALL* conversion)(PresentConversion) = nullptr;
};

std::mutex g_mutex;
SdlHooks g_hooks;
std::unique_ptr<Backend> g_backend;
IDXGISwapChain3* g_swapchain = nullptr; // Owned by SDL.
SwapchainInfo g_output;
Tuning g_tuning;
bool g_closing = false;
bool g_frame_begun = false;

// HDR10 output. SDL draws linear scRGB and this pass encodes it for the swapchain.
bool g_hdr10 = false;
bool g_skip_sdr_swapchain = false;
SDL_GPUDevice* g_device = nullptr;
SDL_GPUGraphicsPipeline* g_hdr10_pipeline = nullptr;
SDL_GPUSampler* g_hdr10_sampler = nullptr;
SDL_GPUTexture* g_hdr10_hudless = nullptr;
uint32_t g_hdr10_width = 0;
uint32_t g_hdr10_height = 0;
SDL_GPUTexture* g_hudless_source = nullptr; // Converted alongside the coming present.

bool resolve_sdl_locked(SdlBridge& bridge)
{
    HMODULE sdl = GetModuleHandleW(L"SDL3.dll");
    if (!sdl)
    {
        return false;
    }
    const auto resolve = [sdl](auto& function, const char* name)
    {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(sdl, name));
        return function != nullptr;
    };
    return resolve(g_hooks.swapchain, "SDL_SGT_SetD3D12SwapchainHooks_v1") &&
           resolve(g_hooks.before_present, "SDL_SGT_SetD3D12BeforePresent_v1") &&
           resolve(g_hooks.after_present, "SDL_SGT_SetD3D12AfterPresent_v1") &&
           resolve(g_hooks.conversion, "SDL_SGT_SetGPUPresentConversion_v1") &&
           resolve(bridge.run_prepare, "SDL_SGT_RunD3D12FrameGenPrepare_v1") &&
           resolve(bridge.texture_resource, "SDL_SGT_GetD3D12TextureResource_v1");
}

// SDL also picks the first high-performance adapter.
bool find_adapter(DXGI_ADAPTER_DESC1& desc)
{
    HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = dxgi ? reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory6* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    const bool found = create && SUCCEEDED(create(IID_PPV_ARGS(&factory))) &&
                       SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))) &&
                       SUCCEEDED(adapter->GetDesc1(&desc));
    if (adapter)
    {
        adapter->Release();
    }
    if (factory)
    {
        factory->Release();
    }
    return found;
}

double monitor_refresh(HWND window)
{
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) &&
        EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
    {
        return double(mode.dmDisplayFrequency);
    }
    return 60.0;
}

void update_output_locked(IDXGISwapChain3* swapchain)
{
    DXGI_SWAP_CHAIN_DESC1 desc{};
    if (swapchain && SUCCEEDED(swapchain->GetDesc1(&desc)))
    {
        g_output = {desc.Width, desc.Height, desc.Format};
    }
}

void* SDLCALL on_swapchain_create(void* device, void* queue, void* factory, void* window, void* desc, void* fullscreen)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_backend || g_closing || g_swapchain)
    {
        return nullptr;
    }
    SwapchainRequest request;
    request.device = static_cast<ID3D12Device*>(device);
    request.queue = static_cast<ID3D12CommandQueue*>(queue);
    request.factory = static_cast<IDXGIFactory4*>(factory);
    request.window = static_cast<HWND>(window);
    request.desc = static_cast<DXGI_SWAP_CHAIN_DESC1*>(desc);
    request.fullscreen = static_cast<DXGI_SWAP_CHAIN_FULLSCREEN_DESC*>(fullscreen);

    // SDL claims the window in SDR and replaces that swapchain at once. Leave the throwaway one plain.
    const bool throwaway = g_skip_sdr_swapchain && request.desc->Format != DXGI_FORMAT_R10G10B10A2_UNORM;
    g_skip_sdr_swapchain = false;
    if (throwaway)
    {
        return nullptr;
    }

    g_swapchain = g_backend->create_swapchain(request);
    if (!g_swapchain)
    {
        return nullptr;
    }
    g_tuning.refresh_hz = monitor_refresh(request.window);
    g_frame_begun = false;
    update_output_locked(g_swapchain);
    std::printf("%s frame generation swapchain: %ux%u, %s, %.0f Hz display.\n", g_backend->name(), g_output.width, g_output.height,
                g_output.format == DXGI_FORMAT_R10G10B10A2_UNORM ? "HDR10" : g_output.format == DXGI_FORMAT_R16G16B16A16_FLOAT ? "HDR scRGB" : "SDR",
                g_tuning.refresh_hz);
    return g_swapchain;
}

void SDLCALL on_before_resize(void* swapchain)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_swapchain && g_swapchain == swapchain)
    {
        g_backend->before_resize();
    }
}

void SDLCALL on_after_resize(void* swapchain)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_swapchain && g_swapchain == swapchain)
    {
        update_output_locked(g_swapchain);
    }
}

bool SDLCALL on_swapchain_destroy(void* swapchain)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const bool owned = g_swapchain && g_swapchain == swapchain;
    if (owned)
    {
        g_backend->destroy_swapchain(g_swapchain);
        g_swapchain = nullptr;
        g_output = {};
        g_hudless_source = nullptr;
        g_frame_begun = false;
    }
    if (g_closing && g_backend)
    {
        // The vendor runtime has to go before SDL destroys the device.
        if (!owned)
        {
            static_cast<IDXGISwapChain3*>(swapchain)->Release();
        }
        g_backend->shutdown();
        g_backend.reset();
        return true;
    }
    return owned;
}

void begin_frame_locked()
{
    if (g_swapchain && !g_frame_begun)
    {
        g_frame_begun = true;
        g_backend->begin_frame(g_tuning);
    }
}

void SDLCALL on_before_present(void* swapchain)
{
    std::unique_lock<std::mutex> lock(g_mutex);
    if (g_swapchain && g_swapchain == swapchain)
    {
        begin_frame_locked();
        g_backend->before_present(lock);
    }
}

void SDLCALL on_after_present(void* swapchain, long result)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_swapchain && g_swapchain == swapchain)
    {
        g_backend->after_present(result);
        g_frame_begun = false;
    }
}

bool draw_hdr10(SDL_GPUCommandBuffer* command, SDL_GPUTexture* source, SDL_GPUTexture* target, uint32_t width, uint32_t height)
{
    SDL_GPUColorTargetInfo color{};
    color.texture = target;
    color.load_op = SDL_GPU_LOADOP_DONT_CARE;
    color.store_op = SDL_GPU_STOREOP_STORE;
    auto* pass = SDL_BeginGPURenderPass(command, &color, 1, nullptr);
    if (!pass)
    {
        return false;
    }
    const SDL_GPUViewport viewport{0.f, 0.f, float(width), float(height), 0.f, 1.f};
    const SDL_Rect scissor{0, 0, int(width), int(height)};
    const SDL_GPUTextureSamplerBinding binding{source, g_hdr10_sampler};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_SetGPUScissor(pass, &scissor);
    SDL_BindGPUGraphicsPipeline(pass, g_hdr10_pipeline);
    SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    return true;
}

// Runs inside SDL_RenderPresent, after every draw of the frame has been recorded.
bool SDLCALL on_convert_present(SDL_GPUCommandBuffer* command, SDL_GPUTexture* source, SDL_GPUTexture* target, Uint32 width, Uint32 height)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_hdr10_pipeline)
    {
        return false;
    }
    if (g_hudless_source && g_hdr10_hudless)
    {
        draw_hdr10(command, g_hudless_source, g_hdr10_hudless, g_hdr10_width, g_hdr10_height);
    }
    g_hudless_source = nullptr;
    return draw_hdr10(command, source, target, width, height);
}

SDL_GPUTexture* hdr10_hudless_locked()
{
    if (g_hdr10_hudless && g_hdr10_width == g_output.width && g_hdr10_height == g_output.height)
    {
        return g_hdr10_hudless;
    }
    if (g_hdr10_hudless)
    {
        SDL_ReleaseGPUTexture(g_device, g_hdr10_hudless);
    }
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    info.width = g_hdr10_width = g_output.width;
    info.height = g_hdr10_height = g_output.height;
    info.layer_count_or_depth = info.num_levels = 1;
    g_hdr10_hudless = SDL_CreateGPUTexture(g_device, &info);
    return g_hdr10_hudless;
}

} // namespace
#endif

unsigned maximum_multiplier(const std::string& upscaler, uint32_t vendor, const std::wstring& adapter)
{
    const std::string active = upscaler == "auto" ? GraphicsSettings::automatic_upscaler(vendor) : upscaler;
    if (active == "fsr")
    {
        return 2;
    }
    if (active == "xess")
    {
        return vendor == 0x8086 ? 4 : 2;
    }
    if (active != "dlss" || vendor != 0x10de)
    {
        return 1;
    }
    const auto named = [&adapter](const wchar_t* text)
    {
        return adapter.find(text) != std::wstring::npos;
    };
    // Workstation cards reuse the older numbers, so check their architecture first.
    if (named(L"RTX 40") || named(L"Ada Generation"))
    {
        return 2;
    }
    if (named(L"RTX 20") || named(L"RTX 30") || named(L"RTX A") || named(L"GTX") || named(L"Quadro"))
    {
        return 1;
    }
    return 6;
}

unsigned maximum_multiplier(const std::string& upscaler)
{
#ifdef _WIN32
    static const DXGI_ADAPTER_DESC1 adapter = []
    {
        DXGI_ADAPTER_DESC1 desc{};
        find_adapter(desc);
        return desc;
    }();
    return maximum_multiplier(upscaler, adapter.VendorId, adapter.Description);
#else
    (void)upscaler;
    return 1;
#endif
}

bool install_hooks(const Request& request)
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (request.upscaler == "off")
    {
        std::printf("Frame generation needs an upscaler: choose DLSS, XeSS or FSR.\n");
        return false;
    }
    DXGI_ADAPTER_DESC1 adapter{};
    if (!find_adapter(adapter))
    {
        std::printf("Frame generation unavailable: no Direct3D 12 adapter found.\n");
        return false;
    }
    const std::string vendor = request.upscaler == "auto" ? GraphicsSettings::automatic_upscaler(adapter.VendorId) : request.upscaler;
    auto backend = vendor == "dlss" ? create_dlss_backend() : vendor == "xess" ? create_xess_backend() : create_fsr_backend();
    if (!resolve_sdl_locked(backend->bridge))
    {
        std::printf("Frame generation unavailable: rebuild SDL with tools/build-sdl.ps1.\n");
        return false;
    }
    if (!backend->load(adapter.AdapterLuid))
    {
        return false;
    }
    g_backend = std::move(backend);
    g_tuning.multiplier = request.multiplier;
    g_tuning.frame_limit = request.frame_limit;
    g_closing = false;
    g_hdr10 = g_skip_sdr_swapchain = request.hdr && g_backend->needs_hdr10();
    g_hooks.conversion(g_hdr10 ? on_convert_present : nullptr);
    g_hooks.before_present(on_before_present);
    g_hooks.after_present(on_after_present);
    g_hooks.swapchain(on_swapchain_create, on_before_resize, on_after_resize, on_swapchain_destroy);
    return true;
#else
    (void)request;
    return false;
#endif
}

void disable_hdr10_output()
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_hdr10)
    {
        g_hooks.conversion(nullptr);
    }
    g_hdr10 = g_skip_sdr_swapchain = false;
#endif
}

void attach_device(SDL_GPUDevice* device)
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_hdr10 || g_device || !device)
    {
        return;
    }
    const auto vertex = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
    const auto fragment = load_shader(device, "xbox_hdr10_output", SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 0);
    SDL_GPUColorTargetDescription target{};
    target.format = SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = vertex.get();
    info.fragment_shader = fragment.get();
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.target_info.color_target_descriptions = &target;
    info.target_info.num_color_targets = 1;
    SDL_GPUSamplerCreateInfo sampler{};
    sampler.min_filter = sampler.mag_filter = SDL_GPU_FILTER_LINEAR;
    sampler.address_mode_u = sampler.address_mode_v = sampler.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    g_device = device;
    g_hdr10_sampler = SDL_CreateGPUSampler(device, &sampler);
    g_hdr10_pipeline = g_hdr10_sampler ? SDL_CreateGPUGraphicsPipeline(device, &info) : nullptr;
    if (!g_hdr10_pipeline)
    {
        std::printf("HDR10 output pass unavailable: %s.\n", SDL_GetError());
    }
#else
    (void)device;
#endif
}

void release_textures()
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    g_hudless_source = nullptr;
    if (g_swapchain)
    {
        g_backend->before_resize();
    }
#endif
}

void begin_shutdown()
{
#ifdef _WIN32
    SDL_GPUDevice* device;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_closing = true;
        device = g_device;
        if (device)
        {
            SDL_ReleaseGPUTexture(device, g_hdr10_hudless);
            SDL_ReleaseGPUGraphicsPipeline(device, g_hdr10_pipeline);
            SDL_ReleaseGPUSampler(device, g_hdr10_sampler);
        }
        g_hdr10_hudless = g_hudless_source = nullptr;
        g_hdr10_pipeline = nullptr;
        g_hdr10_sampler = nullptr;
        g_device = nullptr;
    }
#endif
}

void uninstall_hooks()
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_hooks.swapchain)
    {
        g_hooks.swapchain(nullptr, nullptr, nullptr, nullptr);
        g_hooks.before_present(nullptr);
        g_hooks.after_present(nullptr);
        g_hooks.conversion(nullptr);
    }
    g_backend.reset();
    g_swapchain = nullptr;
    g_output = {};
#endif
}

void tune(unsigned multiplier, unsigned frame_limit)
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    g_tuning.multiplier = multiplier;
    g_tuning.frame_limit = frame_limit;
#else
    (void)multiplier;
    (void)frame_limit;
#endif
}

bool active()
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_swapchain != nullptr;
#else
    return false;
#endif
}

const char* active_name()
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_swapchain ? g_backend->name() : "off";
#else
    return "off";
#endif
}

bool swapchain_info(int& width, int& height, bool& hdr)
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_swapchain || !g_output.width || !g_output.height)
    {
        return false;
    }
    width = int(g_output.width);
    height = int(g_output.height);
    // The renderer stays in linear scRGB either way; HDR10 is only the final encoding.
    hdr = g_output.format == DXGI_FORMAT_R16G16B16A16_FLOAT || g_output.format == DXGI_FORMAT_R10G10B10A2_UNORM;
    return true;
#else
    (void)width;
    (void)height;
    (void)hdr;
    return false;
#endif
}

void begin_frame()
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    begin_frame_locked();
#endif
}

bool prepare(SDL_GPUCommandBuffer* command, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const FrameGenPrepareParams& params)
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_swapchain || !command || !depth || !motion || !g_output.width || !g_output.height ||
        params.render_width <= 0 || params.render_height <= 0)
    {
        return false;
    }
    begin_frame_locked();
    return g_backend->prepare(command, depth, motion, g_output, params);
#else
    (void)command;
    (void)depth;
    (void)motion;
    (void)params;
    return false;
#endif
}

void end_frame(SDL_GPUTexture* hudless, SDL_GPUTexture* hud_mask, const SDL_Rect& generation_rect, bool enable, float max_luminance_nits)
{
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(g_mutex);
    g_hudless_source = nullptr;
    if (!g_swapchain)
    {
        return;
    }
    SDL_GPUTexture* image = enable && generation_rect.w > 0 && generation_rect.h > 0 ? hudless : nullptr;
    if (image && g_output.format == DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        g_hudless_source = image;
        image = g_hdr10_pipeline ? hdr10_hudless_locked() : nullptr;
    }
    g_backend->end_frame(g_backend->bridge.resource(image), g_backend->bridge.resource(hud_mask), generation_rect, g_output, g_tuning, max_luminance_nits);
#else
    (void)hudless;
    (void)hud_mask;
    (void)generation_rect;
    (void)enable;
    (void)max_luminance_nits;
#endif
}

std::uint64_t generated_frames()
{
#ifdef _WIN32
    return generated_frame_count.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

} // namespace sgt::host::frame_generation
