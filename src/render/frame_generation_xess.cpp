#ifdef _WIN32
#include "render/frame_generation_backend.h"
#include "app/package_paths.h"
#include <xess_fg/xefg_swapchain_d3d12.h>
#include <xell/xell_d3d12.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace sgt::host::frame_generation
{
namespace
{

void log_message(const char* message, xefg_swapchain_logging_level_t level, void*)
{
    static const bool verbose = SDL_getenv("SGT_FRAMEGEN_LOG") != nullptr;
    if (message && (verbose || level == XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR))
    {
        std::printf("XeSS frame generation: %s\n", message);
    }
}

class XessBackend final : public Backend
{
    struct Api
    {
        decltype(&xefgSwapChainD3D12CreateContext) create = nullptr;
        decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) init = nullptr;
        decltype(&xefgSwapChainD3D12GetSwapChainPtr) swapchain = nullptr;
        decltype(&xefgSwapChainD3D12TagFrameResource) tag = nullptr;
        decltype(&xefgSwapChainGetProperties) properties = nullptr;
        decltype(&xefgSwapChainTagFrameConstants) constants = nullptr;
        decltype(&xefgSwapChainSetEnabled) enable = nullptr;
        decltype(&xefgSwapChainSetPresentId) present_id = nullptr;
        decltype(&xefgSwapChainGetLastPresentStatus) status = nullptr;
        decltype(&xefgSwapChainSetLoggingCallback) logging = nullptr;
        decltype(&xefgSwapChainDestroy) destroy = nullptr;
        decltype(&xefgSwapChainSetLatencyReduction) latency = nullptr;
        decltype(&xefgSwapChainSetNumInterpolatedFrames) count = nullptr;
        decltype(&xefgSwapChainSetUiCompositionState) composition = nullptr;
        decltype(&xellD3D12CreateContext) xell_create = nullptr;
        decltype(&xellDestroyContext) xell_destroy = nullptr;
        decltype(&xellSetSleepMode) xell_mode = nullptr;
        decltype(&xellSleep) xell_sleep = nullptr;
        decltype(&xellAddMarkerData) xell_mark = nullptr;
    } api;

    xefg_swapchain_handle_t context = nullptr;
    xell_context_handle_t latency = nullptr;
    uint32_t frame_id = 0;
    unsigned max_generated = 1;
    unsigned generated = 0;
    bool enabled = false;
    bool prepared = false;
    bool submitting = false;
    bool logged_error = false;

    bool check(xefg_swapchain_result_t result, const char* step)
    {
        if (result >= XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            return true;
        }
        if (!logged_error)
        {
            std::printf("XeSS frame generation: %s failed (%d).\n", step, int(result));
            logged_error = true;
        }
        return false;
    }

    void mark(xell_latency_marker_type_t marker)
    {
        api.xell_mark(latency, frame_id, marker);
    }

    void begin_submission()
    {
        if (!submitting)
        {
            submitting = true;
            mark(XELL_SIMULATION_END);
            mark(XELL_RENDERSUBMIT_START);
        }
    }

    void set_enabled(bool value)
    {
        if (enabled != value && check(api.enable(context, value ? 1u : 0u), "enabling"))
        {
            enabled = value;
        }
    }

    bool tag(xefg_swapchain_resource_type_t type, ID3D12Resource* resource, const SDL_Rect& rect)
    {
        xefg_swapchain_d3d12_resource_data_t data{};
        data.type = type;
        data.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        data.resourceBase = {uint32_t(rect.x), uint32_t(rect.y)};
        data.resourceSize = {uint32_t(rect.w), uint32_t(rect.h)};
        data.pResource = resource;
        data.incomingState = sampled_state;
        return check(api.tag(context, nullptr, frame_id, &data), "resource tagging");
    }

    void destroy_contexts()
    {
        // XeSS uses XeLL, so XeLL goes last.
        if (context)
        {
            check(api.destroy(context), "destruction");
            context = nullptr;
        }
        if (latency)
        {
            api.xell_destroy(latency);
            latency = nullptr;
        }
        enabled = prepared = false;
        generated = 0;
    }

public:
    const char* name() const override
    {
        return "XeSS";
    }

    bool needs_hdr10() const override
    {
        return true;
    }

    bool load(const LUID&) override
    {
        const auto open = [](const wchar_t* file)
        {
            return LoadLibraryExW((cache_directory() / file).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        };
        HMODULE xell = open(L"libxell.dll");
        HMODULE xefg = xell ? open(L"libxess_fg.dll") : nullptr;
        const auto resolve = [](HMODULE module, auto& function, const char* function_name)
        {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(module, function_name));
            return function != nullptr;
        };
        if (!xefg || !resolve(xefg, api.create, "xefgSwapChainD3D12CreateContext") ||
            !resolve(xefg, api.init, "xefgSwapChainD3D12InitFromSwapChainDesc") ||
            !resolve(xefg, api.swapchain, "xefgSwapChainD3D12GetSwapChainPtr") ||
            !resolve(xefg, api.tag, "xefgSwapChainD3D12TagFrameResource") ||
            !resolve(xefg, api.properties, "xefgSwapChainGetProperties") ||
            !resolve(xefg, api.constants, "xefgSwapChainTagFrameConstants") ||
            !resolve(xefg, api.enable, "xefgSwapChainSetEnabled") ||
            !resolve(xefg, api.present_id, "xefgSwapChainSetPresentId") ||
            !resolve(xefg, api.status, "xefgSwapChainGetLastPresentStatus") ||
            !resolve(xefg, api.logging, "xefgSwapChainSetLoggingCallback") ||
            !resolve(xefg, api.destroy, "xefgSwapChainDestroy") ||
            !resolve(xefg, api.latency, "xefgSwapChainSetLatencyReduction") ||
            !resolve(xefg, api.count, "xefgSwapChainSetNumInterpolatedFrames") ||
            !resolve(xefg, api.composition, "xefgSwapChainSetUiCompositionState") ||
            !resolve(xell, api.xell_create, "xellD3D12CreateContext") ||
            !resolve(xell, api.xell_destroy, "xellDestroyContext") ||
            !resolve(xell, api.xell_mode, "xellSetSleepMode") ||
            !resolve(xell, api.xell_sleep, "xellSleep") ||
            !resolve(xell, api.xell_mark, "xellAddMarkerData"))
        {
            std::printf("XeSS frame generation unavailable: cannot load its runtime (Windows %lu).\n", static_cast<unsigned long>(GetLastError()));
            return false;
        }
        return true;
    }

    IDXGISwapChain3* create_swapchain(const SwapchainRequest& request) override
    {
        const auto created = api.create(request.device, &context);
        if (created < XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            std::printf("XeSS frame generation unavailable: %s (%d).\n",
                        created == XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DRIVER ? "update the graphics driver" : "this GPU cannot run it", int(created));
            context = nullptr;
            return nullptr;
        }
        api.logging(context, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, log_message, nullptr);

        xell_sleep_params_t sleep{};
        sleep.bLowLatencyMode = 1;
        const auto xell_result = api.xell_create(request.device, &latency);
        if (xell_result != XELL_RESULT_SUCCESS || api.xell_mode(latency, &sleep) != XELL_RESULT_SUCCESS)
        {
            std::printf("XeSS frame generation unavailable: Xe Low Latency failed (%d).\n", int(xell_result));
            destroy_contexts();
            return nullptr;
        }

        xefg_swapchain_properties_t properties{};
        if (api.properties(context, &properties) >= XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            max_generated = (std::max)(1u, properties.maxSupportedInterpolations);
        }
        xefg_swapchain_d3d12_init_params_t params{};
        params.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
        params.maxInterpolatedFrames = max_generated;
        params.uiMode = XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_HUDLESS;
        IDXGISwapChain3* swapchain = nullptr;
        if (!check(api.latency(context, latency), "latency setup") ||
            !check(api.init(context, request.window, request.desc, request.fullscreen, request.queue, request.factory, &params), "swapchain creation") ||
            !check(api.swapchain(context, IID_PPV_ARGS(&swapchain)), "swapchain access"))
        {
            destroy_contexts();
            return nullptr;
        }
        // Keep the HUD sharp by lifting it from the back buffer instead of interpolating it.
        check(api.composition(context, XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED), "UI composition");
        return swapchain;
    }

    void destroy_swapchain(IDXGISwapChain3* swapchain) override
    {
        set_enabled(false);
        swapchain->Release();
        destroy_contexts();
    }

    void before_resize() override
    {
        set_enabled(false);
        prepared = false;
    }

    void begin_frame(const Tuning&) override
    {
        ++frame_id;
        submitting = prepared = false;
        api.xell_sleep(latency, frame_id);
        mark(XELL_SIMULATION_START);
    }

    bool prepare(SDL_GPUCommandBuffer*, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const SwapchainInfo&,
                 const FrameGenPrepareParams& p) override
    {
        // The swapchain was created for the reversed depth every Direct3D 12 device here uses.
        if (prepared || !p.reversed_depth)
        {
            return prepared;
        }
        begin_submission();

        const float scale_y = 1.f / std::tan(p.fov_vertical * 0.5f);
        const float range = p.far_plane - p.near_plane;
        const auto offset = [&p](const float (&axis)[3])
        {
            return -(axis[0] * p.camera_position[0] + axis[1] * p.camera_position[1] + axis[2] * p.camera_position[2]);
        };
        const float view[16]{
            p.camera_right[0], p.camera_up[0], p.camera_forward[0], 0.f,
            p.camera_right[1], p.camera_up[1], p.camera_forward[1], 0.f,
            p.camera_right[2], p.camera_up[2], p.camera_forward[2], 0.f,
            offset(p.camera_right), offset(p.camera_up), offset(p.camera_forward), 1.f};
        const float projection[16]{
            scale_y / p.aspect, 0.f, 0.f, 0.f,
            0.f, scale_y, 0.f, 0.f,
            0.f, 0.f, -p.near_plane / range, 1.f,
            0.f, 0.f, p.near_plane * p.far_plane / range, 0.f};
        xefg_swapchain_frame_constant_data_t constants{};
        std::memcpy(constants.viewMatrix, view, sizeof(view));
        std::memcpy(constants.projectionMatrix, projection, sizeof(projection));
        constants.motionVectorScaleX = constants.motionVectorScaleY = 1.f;
        constants.resetHistory = p.reset ? 1u : 0u;
        constants.frameRenderTime = std::clamp(p.delta_ms, 0.5f, 250.f);
        const SDL_Rect area{0, 0, p.render_width, p.render_height};
        prepared = check(api.constants(context, frame_id, &constants), "frame constants") &&
                   tag(XEFG_SWAPCHAIN_RES_DEPTH, bridge.resource(depth), area) &&
                   tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, bridge.resource(motion), area);
        return prepared;
    }

    void end_frame(ID3D12Resource* hudless, ID3D12Resource*, const SDL_Rect& rect, const SwapchainInfo&, const Tuning& tuning, float) override
    {
        if (!prepared || !hudless || !tag(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, hudless, rect) || !tag(XEFG_SWAPCHAIN_RES_BACKBUFFER, nullptr, rect))
        {
            set_enabled(false);
            return;
        }
        const unsigned multiplier = tuning.multiplier ? tuning.multiplier : tuning.automatic_multiplier();
        const unsigned wanted = std::clamp(multiplier - 1, 1u, max_generated);
        if (wanted != generated && check(api.count(context, wanted), "multiplier change"))
        {
            generated = wanted;
            std::printf("XeSS frame generation ready: x%u of up to x%u.\n", generated + 1, max_generated + 1);
        }
        set_enabled(true);
    }

    void before_present(std::unique_lock<std::mutex>&) override
    {
        begin_submission();
        mark(XELL_RENDERSUBMIT_END);
        mark(XELL_PRESENT_START);
        check(api.present_id(context, frame_id), "present ID");
    }

    void after_present(HRESULT) override
    {
        mark(XELL_PRESENT_END);
        xefg_swapchain_present_status_t status{};
        if (!enabled || api.status(context, &status) < XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            return;
        }
        if (status.framesPresented > 1)
        {
            generated_frame_count.fetch_add(status.framesPresented - 1, std::memory_order_relaxed);
        }
        check(status.frameGenResult, "interpolation");
    }
};

} // namespace

std::unique_ptr<Backend> create_xess_backend()
{
    return std::make_unique<XessBackend>();
}

} // namespace sgt::host::frame_generation
#endif
