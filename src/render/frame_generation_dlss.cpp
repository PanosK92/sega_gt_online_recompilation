#ifdef _WIN32
#include "render/frame_generation_backend.h"
#include "app/package_paths.h"
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>
#include <sl_pcl.h>
#include <sl_security.h>
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace sgt::host::frame_generation
{
namespace
{

const sl::ViewportHandle viewport(0u);

const char* describe(sl::Result result)
{
    switch (result)
    {
    case sl::Result::eErrorOSDisabledHWS:
        return "turn on Hardware-accelerated GPU scheduling in Windows graphics settings";
    case sl::Result::eErrorDriverOutOfDate:
        return "update the NVIDIA driver";
    case sl::Result::eErrorOSOutOfDate:
        return "update Windows";
    case sl::Result::eErrorAdapterNotSupported:
    case sl::Result::eErrorNoSupportedAdapterFound:
    case sl::Result::eErrorFeatureNotSupported:
        return "needs a GeForce RTX 40 or 50 series GPU";
    default:
        return "Streamline error";
    }
}

void log_message(sl::LogType type, const char* message)
{
    static const bool verbose = SDL_getenv("SGT_FRAMEGEN_LOG") != nullptr;
    if (message && (verbose || type == sl::LogType::eError))
    {
        std::printf("Streamline: %s", message);
        if (!*message || message[std::strlen(message) - 1] != '\n')
        {
            std::printf("\n");
        }
    }
}

sl::float4x4 to_streamline(const DirectX::XMMATRIX& matrix)
{
    static_assert(sizeof(sl::float4x4) == sizeof(DirectX::XMFLOAT4X4));
    DirectX::XMFLOAT4X4 stored;
    DirectX::XMStoreFloat4x4(&stored, matrix);
    sl::float4x4 result;
    std::memcpy(&result, &stored, sizeof(result));
    return result;
}

class DlssBackend final : public Backend
{
    PFun_slInit* init = nullptr;
    PFun_slShutdown* close = nullptr;
    PFun_slIsFeatureSupported* is_supported = nullptr;
    PFun_slSetD3DDevice* set_device = nullptr;
    PFun_slUpgradeInterface* upgrade = nullptr;
    PFun_slGetFeatureFunction* feature_function = nullptr;
    PFun_slGetNewFrameToken* new_token = nullptr;
    PFun_slSetConstants* set_constants = nullptr;
    PFun_slSetTagForFrame* set_tags = nullptr;
    PFun_slFreeResources* free_resources = nullptr;
    PFun_slDLSSGSetOptions* set_options = nullptr;
    PFun_slDLSSGGetState* get_state = nullptr;
    PFun_slReflexSetOptions* reflex_options = nullptr;
    PFun_slReflexSleep* reflex_sleep = nullptr;
    PFun_slPCLSetMarker* set_marker = nullptr;

    bool initialized = false;
    ID3D12Device* device = nullptr;
    sl::FrameToken* token = nullptr;
    uint32_t frame_index = 0;
    bool prepared = false;
    bool submitting = false;
    sl::DLSSGOptions options;
    unsigned max_generated = 1;
    sl::DLSSGStatus last_status = sl::DLSSGStatus::eOk;
    sl::DLSSGMode last_mode = sl::DLSSGMode::eOff;
    unsigned last_generated = 0; // Zero until generation has run on this swapchain.
    bool logged_error = false;

    bool check(sl::Result result, const char* step)
    {
        if (result == sl::Result::eOk)
        {
            return true;
        }
        if (!logged_error)
        {
            std::printf("DLSS frame generation: %s failed (%d, %s).\n", step, int(result), describe(result));
            logged_error = true;
        }
        return false;
    }

    template <typename Function>
    bool feature(sl::Feature id, const char* function_name, Function*& function)
    {
        void* address = nullptr;
        const bool found = check(feature_function(id, function_name, address), function_name);
        function = reinterpret_cast<Function*>(address);
        return found && function;
    }

    void mark(sl::PCLMarker marker)
    {
        if (token)
        {
            set_marker(marker, *token);
        }
    }

    void begin_submission()
    {
        if (!submitting)
        {
            submitting = true;
            mark(sl::PCLMarker::eSimulationEnd);
            mark(sl::PCLMarker::eRenderSubmitStart);
        }
    }

    void apply(sl::DLSSGMode mode, unsigned generated)
    {
        if (options.mode == mode && options.numFramesToGenerate == generated)
        {
            return;
        }
        const bool changed = mode != sl::DLSSGMode::eOff && (last_mode != mode || last_generated != generated);
        options.mode = mode;
        options.numFramesToGenerate = generated;
        // Menus and films pause generation often, so keep its memory between races.
        options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
        if (!check(set_options(viewport, options), "slDLSSGSetOptions"))
        {
            options.mode = sl::DLSSGMode::eOff;
            return;
        }
        if (changed)
        {
            last_mode = mode;
            last_generated = generated;
            std::printf("DLSS frame generation ready: x%u of up to x%u.\n", generated + 1, max_generated + 1);
        }
    }

    void turn_off(bool release)
    {
        apply(sl::DLSSGMode::eOff, options.numFramesToGenerate);
        prepared = false;
        if (release && last_generated)
        {
            free_resources(sl::kFeatureDLSS_G, viewport);
            last_mode = sl::DLSSGMode::eOff;
            last_generated = 0;
            if (token)
            {
                // Null tags drop the references Streamline holds on our textures.
                const sl::ResourceTag tags[]{
                    {nullptr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent},
                    {nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent},
                    {nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent},
                    {nullptr, sl::kBufferTypeUIAlpha, sl::ResourceLifecycle::eValidUntilPresent}};
                set_tags(*token, viewport, tags, 4, nullptr);
            }
        }
    }

    void read_state(bool presented)
    {
        sl::DLSSGState state;
        if (get_state(viewport, state, nullptr) != sl::Result::eOk)
        {
            return;
        }
        max_generated = (std::max)(1u, state.numFramesToGenerateMax);
        if (!presented || options.mode == sl::DLSSGMode::eOff)
        {
            return;
        }
        if (state.numFramesActuallyPresented > 1)
        {
            generated_frame_count.fetch_add(state.numFramesActuallyPresented - 1, std::memory_order_relaxed);
        }
        if (state.status != last_status)
        {
            last_status = state.status;
            if (state.status != sl::DLSSGStatus::eOk)
            {
                std::printf("DLSS frame generation paused by the driver: status 0x%x.\n", unsigned(state.status));
            }
        }
    }

public:
    const char* name() const override
    {
        return "DLSS";
    }

    bool needs_hdr10() const override
    {
        return true;
    }

    bool load(const LUID& adapter) override
    {
        const auto directory = cache_directory();
        const auto path = directory / L"sl.interposer.dll";
        if (!sl::security::verifyEmbeddedSignature(path.c_str()))
        {
            std::printf("DLSS frame generation unavailable: sl.interposer.dll is missing or not signed by NVIDIA.\n");
            return false;
        }
        HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        const auto resolve = [module](auto& function, const char* function_name)
        {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(module, function_name));
            return function != nullptr;
        };
        if (!module || !resolve(init, "slInit") || !resolve(close, "slShutdown") || !resolve(is_supported, "slIsFeatureSupported") ||
            !resolve(set_device, "slSetD3DDevice") || !resolve(upgrade, "slUpgradeInterface") ||
            !resolve(feature_function, "slGetFeatureFunction") || !resolve(new_token, "slGetNewFrameToken") ||
            !resolve(set_constants, "slSetConstants") || !resolve(set_tags, "slSetTagForFrame") || !resolve(free_resources, "slFreeResources"))
        {
            std::printf("DLSS frame generation unavailable: cannot load Streamline (Windows %lu).\n", static_cast<unsigned long>(GetLastError()));
            return false;
        }

        const auto data = directory / L"NGX";
        std::error_code ignored;
        std::filesystem::create_directories(data, ignored);
        const wchar_t* plugins = directory.c_str();
        const sl::Feature features[]{sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
        sl::Preferences preferences;
        preferences.pathsToPlugins = &plugins;
        preferences.numPathsToPlugins = 1;
        preferences.pathToLogsAndData = data.c_str();
        preferences.logMessageCallback = log_message;
        // SDL owns the device, so hook only the swapchain. Use the shipped plugins, never downloaded ones.
        preferences.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking |
                            sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        preferences.featuresToLoad = features;
        preferences.numFeaturesToLoad = uint32_t(std::size(features));
        preferences.engine = sl::EngineType::eCustom;
        preferences.engineVersion = "1.0";
        preferences.projectId = "174365cb-2984-4be9-9cba-26cafb77e4b7";
        preferences.renderAPI = sl::RenderAPI::eD3D12;
        if (!check(init(preferences, sl::kSDKVersion), "slInit"))
        {
            return false;
        }
        initialized = true;

        LUID luid = adapter;
        sl::AdapterInfo info;
        info.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
        info.deviceLUIDSizeInBytes = sizeof(luid);
        const auto supported = is_supported(sl::kFeatureDLSS_G, info);
        if (supported != sl::Result::eOk)
        {
            std::printf("DLSS frame generation unavailable: %s (%d).\n", describe(supported), int(supported));
            shutdown();
            return false;
        }
        return true;
    }

    IDXGISwapChain3* create_swapchain(const SwapchainRequest& request) override
    {
        if (!device)
        {
            if (!check(set_device(request.device), "slSetD3DDevice") ||
                !feature(sl::kFeatureDLSS_G, "slDLSSGSetOptions", set_options) || !feature(sl::kFeatureDLSS_G, "slDLSSGGetState", get_state) ||
                !feature(sl::kFeatureReflex, "slReflexSetOptions", reflex_options) || !feature(sl::kFeatureReflex, "slReflexSleep", reflex_sleep) ||
                !feature(sl::kFeaturePCL, "slPCLSetMarker", set_marker))
            {
                return nullptr;
            }
            device = request.device;
            sl::ReflexOptions reflex;
            reflex.mode = sl::ReflexMode::eLowLatency;
            check(reflex_options(reflex), "slReflexSetOptions");
        }
        else if (device != request.device)
        {
            return nullptr; // Streamline accepts one device per process.
        }

        IDXGIFactory4* factory = request.factory;
        factory->AddRef();
        IDXGISwapChain1* base = nullptr;
        IDXGISwapChain3* swapchain = nullptr;
        if (check(upgrade(reinterpret_cast<void**>(&factory)), "slUpgradeInterface"))
        {
            const HRESULT result = factory->CreateSwapChainForHwnd(request.queue, request.window, request.desc, request.fullscreen, nullptr, &base);
            if (FAILED(result) || FAILED(base->QueryInterface(IID_PPV_ARGS(&swapchain))))
            {
                std::printf("DLSS frame generation swapchain creation failed: 0x%08lx.\n", static_cast<unsigned long>(result));
                swapchain = nullptr;
            }
        }
        if (base)
        {
            base->Release();
        }
        factory->Release();
        if (swapchain)
        {
            read_state(false);
        }
        return swapchain;
    }

    void destroy_swapchain(IDXGISwapChain3* swapchain) override
    {
        turn_off(true);
        token = nullptr;
        swapchain->Release();
    }

    void before_resize() override
    {
        turn_off(true);
    }

    void begin_frame(const Tuning&) override
    {
        ++frame_index;
        submitting = prepared = false;
        if (!check(new_token(token, &frame_index), "slGetNewFrameToken"))
        {
            token = nullptr;
            return;
        }
        reflex_sleep(*token);
        mark(sl::PCLMarker::eSimulationStart);
    }

    bool prepare(SDL_GPUCommandBuffer*, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const SwapchainInfo&,
                 const FrameGenPrepareParams& p) override
    {
        if (!token || prepared)
        {
            return prepared;
        }
        begin_submission();

        using namespace DirectX;
        const float scale_y = 1.f / std::tan(p.fov_vertical * 0.5f);
        const float range = p.far_plane - p.near_plane;
        const float depth_scale = p.reversed_depth ? -p.near_plane / range : p.far_plane / range;
        const float depth_offset = p.near_plane * p.far_plane / range * (p.reversed_depth ? 1.f : -1.f);
        const XMMATRIX view_to_clip(scale_y / p.aspect, 0, 0, 0, 0, scale_y, 0, 0, 0, 0, depth_scale, 1, 0, 0, depth_offset, 0);
        const XMMATRIX to_previous = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(p.clip_to_previous_clip.data()));

        sl::Constants constants;
        constants.cameraViewToClip = to_streamline(view_to_clip);
        constants.clipToCameraView = to_streamline(XMMatrixInverse(nullptr, view_to_clip));
        constants.clipToLensClip = to_streamline(XMMatrixIdentity());
        constants.clipToPrevClip = to_streamline(to_previous);
        constants.prevClipToClip = to_streamline(XMMatrixInverse(nullptr, to_previous));
        constants.jitterOffset = {p.jitter_x, p.jitter_y};
        constants.mvecScale = {1.f / float(p.render_width), 1.f / float(p.render_height)};
        constants.cameraPinholeOffset = {0.f, 0.f};
        constants.cameraPos = {p.camera_position[0], p.camera_position[1], p.camera_position[2]};
        constants.cameraUp = {p.camera_up[0], p.camera_up[1], p.camera_up[2]};
        constants.cameraRight = {p.camera_right[0], p.camera_right[1], p.camera_right[2]};
        constants.cameraFwd = {p.camera_forward[0], p.camera_forward[1], p.camera_forward[2]};
        constants.cameraNear = p.near_plane;
        constants.cameraFar = p.far_plane;
        constants.cameraFOV = p.fov_vertical;
        constants.cameraAspectRatio = p.aspect;
        constants.depthInverted = p.reversed_depth ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        constants.cameraMotionIncluded = sl::Boolean::eTrue;
        constants.motionVectors3D = sl::Boolean::eFalse;
        constants.reset = p.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        if (!check(set_constants(constants, *token, viewport), "slSetConstants"))
        {
            return false;
        }

        sl::Resource depth_resource(sl::ResourceType::eTex2d, bridge.resource(depth), uint32_t(sampled_state));
        sl::Resource motion_resource(sl::ResourceType::eTex2d, bridge.resource(motion), uint32_t(sampled_state));
        const sl::Extent extent{0, 0, uint32_t(p.render_width), uint32_t(p.render_height)};
        const sl::ResourceTag tags[]{
            {&depth_resource, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent},
            {&motion_resource, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent}};
        prepared = check(set_tags(*token, viewport, tags, 2, nullptr), "slSetTagForFrame");
        return prepared;
    }

    void end_frame(ID3D12Resource* hudless, ID3D12Resource* hud_mask, const SDL_Rect& rect, const SwapchainInfo&, const Tuning& tuning, float) override
    {
        if (!token || !prepared || !hudless)
        {
            apply(sl::DLSSGMode::eOff, options.numFramesToGenerate);
            return;
        }
        sl::Resource image(sl::ResourceType::eTex2d, hudless, uint32_t(sampled_state));
        sl::Resource mask(sl::ResourceType::eTex2d, hud_mask, uint32_t(sampled_state));
        const sl::Extent extent{uint32_t(rect.y), uint32_t(rect.x), uint32_t(rect.w), uint32_t(rect.h)};
        const sl::ResourceTag tags[]{
            {&image, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &extent},
            {nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent, &extent},
            {hud_mask ? &mask : nullptr, sl::kBufferTypeUIAlpha, sl::ResourceLifecycle::eValidUntilPresent, &extent}};
        if (!check(set_tags(*token, viewport, tags, 3, nullptr), "slSetTagForFrame"))
        {
            apply(sl::DLSSGMode::eOff, options.numFramesToGenerate);
            return;
        }
        // Not NVIDIA's dynamic mode, which expects Reflex to be the only frame limiter. The game has its own.
        const unsigned multiplier = tuning.multiplier ? tuning.multiplier : tuning.automatic_multiplier();
        apply(sl::DLSSGMode::eOn, std::clamp(multiplier - 1, 1u, max_generated));
    }

    void before_present(std::unique_lock<std::mutex>&) override
    {
        begin_submission();
        mark(sl::PCLMarker::eRenderSubmitEnd);
        mark(sl::PCLMarker::ePresentStart);
    }

    void after_present(HRESULT) override
    {
        mark(sl::PCLMarker::ePresentEnd);
        read_state(true);
    }

    void shutdown() override
    {
        if (initialized)
        {
            close();
            initialized = false;
        }
    }
};

} // namespace

std::unique_ptr<Backend> create_dlss_backend()
{
    return std::make_unique<DlssBackend>();
}

} // namespace sgt::host::frame_generation
#endif
