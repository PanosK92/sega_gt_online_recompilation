#include "app/package_paths.h"
#include "render/temporal_upscaler.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <xess/xess_d3d12.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_upscale.h>
#endif

namespace sgt::host
{
namespace
{
float halton(unsigned n, unsigned base)
{
    float fraction = 1, value = 0;
    while (n)
    {
        fraction /= base;
        value += fraction * (n % base);
        n /= base;
    }
    return value;
}
#ifdef _WIN32
using Callback = bool(SDLCALL*)(void*, void*, void**, Uint32, void*);
using NativeDevice = void*(SDLCALL*)(SDL_GPUDevice*);
using NativeCompute = bool(SDLCALL*)(SDL_GPUCommandBuffer*, SDL_GPUTexture**, Uint32, Callback,
                                     void*);

void check(int result, const char* operation)
{
    if (result != 0)
        throw std::runtime_error(std::string(operation) + " (SDK status " + std::to_string(result) +
                                 ")");
}

void check_xess(xess_result_t result, const char* operation)
{
    if (result < XESS_RESULT_SUCCESS)
        check(int(result), operation);
    if (result > XESS_RESULT_SUCCESS)
        std::printf("%s: SDK warning %d.\n", operation, int(result));
}

template <class T> T symbol(HMODULE module, const char* name)
{
    auto f = reinterpret_cast<T>(GetProcAddress(module, name));
    if (!f)
        throw std::runtime_error(std::string("Missing runtime entry point: ") + name);
    return f;
}

HMODULE load_runtime(const wchar_t* name)
{
    auto path = cache_directory() / name;
    auto module = LoadLibraryExW(
        path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module)
        throw std::runtime_error("Cannot load upscaler runtime (Windows " +
                                 std::to_string(GetLastError()) + ")");
    return module;
}
#endif
} // namespace

struct TemporalUpscaler::Impl
{
    SDL_GPUDevice* gpu = nullptr;
    std::string provider;
    std::unique_ptr<Dlss> dlss;
    int width = 0, height = 0, output_width = 0, output_height = 0;
    bool enabled = false, reset_history = true, reversed_depth = false;
    unsigned frame = 0, phases = 8;
    Uint64 last_time = 0;
#ifdef _WIN32
    HMODULE module = nullptr;
    NativeCompute compute = nullptr;
    xess_context_handle_t xess = nullptr;
    decltype(&xessD3D12Execute) xess_execute = nullptr;
    decltype(&xessDestroyContext) xess_destroy = nullptr;
    ffxContext fsr = nullptr;
    PfnFfxCreateContext fsr_create = nullptr;
    PfnFfxDestroyContext fsr_destroy = nullptr;
    PfnFfxDispatch fsr_dispatch = nullptr;
    PfnFfxQuery fsr_query = nullptr;
    // AMD requires creation descriptors to outlive the context.
    ffxCreateContextDescUpscale fsr_options{};
    ffxCreateBackendDX12Desc fsr_backend{};
    ffxCreateContextDescUpscaleVersion fsr_api_version{};

    ~Impl()
    {
        if (xess || fsr)
            SDL_WaitForGPUIdle(gpu);
        if (xess && xess_destroy)
            xess_destroy(xess);
        if (fsr && fsr_destroy)
            fsr_destroy(&fsr, nullptr);
        if (module)
            FreeLibrary(module);
    }

    struct Evaluation
    {
        Impl* impl;
        std::array<float, 2> jitter;
        float delta_ms, fov, near_plane, far_plane;
    };

    static bool SDLCALL dispatch(void*, void* command, void** textures, Uint32, void* userdata)
    {
        auto& f = *static_cast<Evaluation*>(userdata);
        auto& p = *f.impl;
        try
        {
            if (p.provider == "xess")
            {
                xess_d3d12_execute_params_t options{};
                options.pColorTexture = static_cast<ID3D12Resource*>(textures[0]);
                options.pDepthTexture = static_cast<ID3D12Resource*>(textures[1]);
                options.pVelocityTexture = static_cast<ID3D12Resource*>(textures[2]);
                options.pResponsivePixelMaskTexture = static_cast<ID3D12Resource*>(textures[3]);
                options.pOutputTexture = static_cast<ID3D12Resource*>(textures[4]);
                options.jitterOffsetX = f.jitter[0];
                options.jitterOffsetY = f.jitter[1];
                options.exposureScale = 1;
                options.resetHistory = p.reset_history;
                options.inputWidth = p.width;
                options.inputHeight = p.height;
                check_xess(p.xess_execute(p.xess, static_cast<ID3D12GraphicsCommandList*>(command),
                                          &options),
                           "XeSS execute");
            }
            else
            {
                ffxDispatchDescUpscale options{};
                options.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
                options.commandList = command;
                options.color = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(textures[0]));
                options.depth = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(textures[1]));
                options.motionVectors =
                    ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(textures[2]));
                options.reactive = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(textures[3]));
                options.output = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(textures[4]),
                                                       FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
                options.jitterOffset = {f.jitter[0], f.jitter[1]};
                options.motionVectorScale = {1, 1};
                options.renderSize = {uint32_t(p.width), uint32_t(p.height)};
                options.upscaleSize = {uint32_t(p.output_width), uint32_t(p.output_height)};
                options.frameTimeDelta = f.delta_ms;
                options.preExposure = 1;
                options.reset = p.reset_history;
                options.cameraNear = p.reversed_depth ? f.far_plane : f.near_plane;
                options.cameraFar = p.reversed_depth ? f.near_plane : f.far_plane;
                options.cameraFovAngleVertical = f.fov;
                options.viewSpaceToMetersFactor = 1;
                // CAS is controlled independently, avoiding a second sharpening pass.
                check(p.fsr_dispatch(&p.fsr, &options.header), "FSR dispatch");
            }
            return true;
        }
        catch (const std::exception& error)
        {
            std::printf("%s evaluation failed: %s; using spatial fallback.\n", p.provider.c_str(),
                        error.what());
            return false;
        }
    }
#endif
};

TemporalUpscaler::TemporalUpscaler(SDL_GPUDevice* device, int width, int height, bool linear,
                                   const std::string& provider, const std::string& mode,
                                   bool reversed_depth, bool infinite_depth, bool ray_reconstruction)
    : impl_(std::make_unique<Impl>())
{
    auto& p = *impl_;
    p.gpu = device;
    p.provider = provider;
    p.width = p.output_width = width;
    p.height = p.output_height = height;
    p.reversed_depth = reversed_depth;
    if (provider == "dlss")
    {
        p.dlss = std::make_unique<Dlss>(device, width, height, linear, mode, reversed_depth, ray_reconstruction);
        return;
    }
#ifdef _WIN32
    try
    {
        auto* sdl = GetModuleHandleW(L"SDL3.dll");
        auto get_device = symbol<NativeDevice>(sdl, "SDL_SGT_GetD3D12Device_v1");
        p.compute = symbol<NativeCompute>(sdl, "SDL_SGT_RunD3D12Compute_v1");
        auto* native = static_cast<ID3D12Device*>(get_device(device));
        if (!native)
            throw std::runtime_error("Temporal upscaling requires Direct3D12");
        if (provider == "xess")
        {
            p.module = load_runtime(L"libxess.dll");
            auto create =
                symbol<decltype(&xessD3D12CreateContext)>(p.module, "xessD3D12CreateContext");
            p.xess_destroy = symbol<decltype(&xessDestroyContext)>(p.module, "xessDestroyContext");
            auto init = symbol<decltype(&xessD3D12Init)>(p.module, "xessD3D12Init");
            auto resolution = symbol<decltype(&xessGetOptimalInputResolution)>(
                p.module, "xessGetOptimalInputResolution");
            p.xess_execute = symbol<decltype(&xessD3D12Execute)>(p.module, "xessD3D12Execute");
            check_xess(create(native, &p.xess), "XeSS create");
            xess_d3d12_init_params_t options{};
            options.outputResolution = {uint32_t(width), uint32_t(height)};
            options.qualitySetting = mode == "native"             ? XESS_QUALITY_SETTING_AA
                                     : mode == "balanced"         ? XESS_QUALITY_SETTING_BALANCED
                                     : mode == "performance"      ? XESS_QUALITY_SETTING_PERFORMANCE
                                     : mode == "ultra_performance" ? XESS_QUALITY_SETTING_ULTRA_PERFORMANCE
                                                                   : XESS_QUALITY_SETTING_QUALITY;
            options.initFlags =
                XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK | XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE |
                (reversed_depth ? XESS_INIT_FLAG_INVERTED_DEPTH : 0u);
            options.creationNodeMask = options.visibleNodeMask = 1;
            check_xess(init(p.xess, &options), "XeSS initialize");
            xess_2d_t optimal{}, minimum{}, maximum{};
            check_xess(resolution(p.xess, &options.outputResolution, options.qualitySetting,
                                  &optimal, &minimum, &maximum),
                       "XeSS render resolution");
            p.width = int(optimal.x);
            p.height = int(optimal.y);
        }
        else if (provider == "fsr")
        {
            p.module = load_runtime(L"amd_fidelityfx_upscaler_dx12.dll");
            p.fsr_create = symbol<PfnFfxCreateContext>(p.module, "ffxCreateContext");
            p.fsr_destroy = symbol<PfnFfxDestroyContext>(p.module, "ffxDestroyContext");
            p.fsr_dispatch = symbol<PfnFfxDispatch>(p.module, "ffxDispatch");
            p.fsr_query = symbol<PfnFfxQuery>(p.module, "ffxQuery");
            // No provider override: AMD selects the best supported implementation.
            const float ratio = mode == "native"             ? 1.f
                                : mode == "balanced"         ? 1.7f
                                : mode == "performance"      ? 2.f
                                : mode == "ultra_performance" ? 3.f
                                                              : 1.5f;
            p.width = std::max(1, int(width / ratio));
            p.height = std::max(1, int(height / ratio));
            p.fsr_backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            p.fsr_backend.device = native;
            // This describes our API contract, not a requested FSR implementation.
            p.fsr_api_version.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION,
                                        &p.fsr_backend.header};
            p.fsr_api_version.version = FFX_UPSCALER_VERSION;
            p.fsr_options.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE,
                                    &p.fsr_api_version.header};
            p.fsr_options.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE |
                                  (reversed_depth ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0u) |
                                  (infinite_depth ? FFX_UPSCALE_ENABLE_DEPTH_INFINITE : 0u) |
                                  FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
            p.fsr_options.maxRenderSize = {uint32_t(p.width), uint32_t(p.height)};
            p.fsr_options.maxUpscaleSize = {uint32_t(width), uint32_t(height)};
            check(p.fsr_create(&p.fsr, &p.fsr_options.header, nullptr), "FSR create");
            ffxQueryGetProviderVersion selected{};
            selected.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            check(p.fsr_query(&p.fsr, &selected.header), "FSR selected provider");
            std::printf("FSR automatic selection: %s (provider %llu).\n",
                        selected.versionName ? selected.versionName : "unknown",
                        static_cast<unsigned long long>(selected.versionId));
        }
        else
            throw std::runtime_error("Unknown temporal upscaler");
        if (p.width <= 0 || p.height <= 0 || p.width > width || p.height > height)
            throw std::runtime_error("Invalid upscaler render resolution");
        p.phases = unsigned(std::ceil(8.f * float(width) * width / (float(p.width) * p.width)));
        p.enabled = true;
        std::printf("%s %s: %dx%d -> %dx%d, %u jitter phases, auto exposure, UI excluded.\n",
                    provider.c_str(), mode.c_str(), p.width, p.height, width, height, p.phases);
    }
    catch (const std::exception& error)
    {
        p.width = width;
        p.height = height;
        std::printf("%s unavailable: %s. Using configured FXAA/native rendering.\n",
                    provider.c_str(), error.what());
    }
#else
    (void)linear;
    (void)mode;
#endif
}

TemporalUpscaler::~TemporalUpscaler() = default;

bool TemporalUpscaler::active() const
{
    return impl_->dlss ? impl_->dlss->active() : impl_->enabled;
}

bool TemporalUpscaler::ray_reconstruction() const
{
    return impl_->dlss && impl_->dlss->ray_reconstruction();
}

const std::string& TemporalUpscaler::provider() const
{
    return impl_->provider;
}

int TemporalUpscaler::render_width() const
{
    return impl_->dlss ? impl_->dlss->render_width() : impl_->width;
}

int TemporalUpscaler::render_height() const
{
    return impl_->dlss ? impl_->dlss->render_height() : impl_->height;
}

std::array<float, 2> TemporalUpscaler::jitter()
{
    auto& p = *impl_;
    if (p.dlss)
        return p.dlss->jitter();
    if (!p.enabled)
        return {};
    unsigned index = p.frame++ % p.phases + 1;
    return {halton(index, 2) - .5f, halton(index, 3) - .5f};
}

void TemporalUpscaler::reset()
{
    auto& p = *impl_;
    if (p.dlss)
        p.dlss->reset();
    p.reset_history = true;
    p.frame = 0;
    p.last_time = 0;
}

bool TemporalUpscaler::evaluate(SDL_GPUCommandBuffer* command, SDL_GPUTexture* color,
                                SDL_GPUTexture* depth, SDL_GPUTexture* motion,
                                SDL_GPUTexture* reactive, SDL_GPUTexture* output,
                                const std::array<float, 2>& jitter, float fov,
                                float near_plane, float far_plane,
                                const RayReconstructionGuides* guides)
{
    auto& p = *impl_;
    if (p.dlss)
        return p.dlss->evaluate(command, color, depth, motion, reactive, output, jitter, guides);
#ifdef _WIN32
    if (!p.enabled)
        return false;
    const auto now = SDL_GetTicksNS();
    const float delta = p.last_time ? float(double(now - p.last_time) / 1000000) : 16.666667f;
    const float resolved_far = far_plane > near_plane ? far_plane : std::numeric_limits<float>::max();
    Impl::Evaluation evaluation{&p, jitter, std::clamp(delta, .1f, 1000.f), fov,
                                std::max(near_plane, 1e-4f), resolved_far};
    SDL_GPUTexture* textures[]{color, depth, motion, reactive, output};
    const bool ok = p.compute(command, textures, 5, Impl::dispatch, &evaluation);
    p.last_time = now;
    p.reset_history = !ok;
    if (!ok)
        p.enabled = false;
    return ok;
#else
    (void)command;
    (void)color;
    (void)depth;
    (void)motion;
    (void)reactive;
    (void)output;
    (void)jitter;
    (void)fov;
    return false;
#endif
}
} // namespace sgt::host
