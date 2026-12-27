#ifdef _WIN32
#include "render/frame_generation_backend.h"
#include "app/package_paths.h"
#include <ffx_api_loader.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_framegeneration_dx12.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <tuple>
#include <utility>

namespace sgt::host::frame_generation
{
namespace
{

struct ContextParams
{
    SwapchainInfo output;
    uint32_t render_width = 0;
    uint32_t render_height = 0;
    bool reversed_depth = false;

    bool operator==(const ContextParams& other) const
    {
        return std::tie(output.width, output.height, output.format, render_width, render_height, reversed_depth) ==
               std::tie(other.output.width, other.output.height, other.output.format, other.render_width, other.render_height, other.reversed_depth);
    }
};

uint32_t transfer_function(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_R16G16B16A16_FLOAT ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB
           : format == DXGI_FORMAT_R10G10B10A2_UNORM ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
                                                     : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
}

class FsrBackend final : public Backend
{
    HMODULE module = nullptr;
    ffxFunctions ffx{};
    ID3D12Device* device = nullptr;
    IDXGISwapChain4* swapchain = nullptr;
    ffxContext swapchain_context = nullptr;
    ffxContext context = nullptr;
    ContextParams created;
    uint64_t frame_id = 0;
    bool enabled = false;
    bool prepared = false;
    bool logged_create_error = false;

    // AMD's callbacks run on its pacing thread, so they only read these.
    std::atomic<bool> logged_dispatch_error{false};
    std::atomic<uint32_t> transfer{FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB};
    std::atomic<float> max_nits{300.f};
    std::atomic<bool> reset_history{true};

    // The frame-generation swapchain waits for composition of the previous
    // real image inside Present. Signal at the end of that work so the game
    // can sleep while the presentation thread is still preparing it.
    std::mutex composition_mutex;
    std::condition_variable composed;
    uint64_t composed_id = 0;
    uint64_t pending_id = 0;

    struct PrepareData
    {
        FsrBackend* self;
        const FrameGenPrepareParams* params;
    };

    static ffxReturnCode_t generate(ffxDispatchDescFrameGeneration* params, void* user)
    {
        if (!params || !user)
        {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        auto& self = *static_cast<FsrBackend*>(user);
        params->backbufferTransferFunction = self.transfer.load(std::memory_order_relaxed);
        params->minMaxLuminance[0] = 0.0f;
        params->minMaxLuminance[1] = self.max_nits.load(std::memory_order_relaxed);
        params->reset = self.reset_history.exchange(false, std::memory_order_relaxed);
        const ffxReturnCode_t result = self.ffx.Dispatch(&self.context, &params->header);
        if (result == FFX_API_RETURN_OK)
        {
            generated_frame_count.fetch_add(params->numGeneratedFrames, std::memory_order_relaxed);
        }
        else if (!self.logged_dispatch_error.exchange(true))
        {
            std::printf("FSR frame generation dispatch failed: %u (rect=%d,%d %dx%d).\n", static_cast<unsigned>(result),
                        params->generationRect.left, params->generationRect.top, params->generationRect.width, params->generationRect.height);
        }
        return result;
    }

    static ffxReturnCode_t compose(ffxCallbackDescFrameGenerationPresent* frame, void* user)
    {
        if (!user || !frame || !frame->commandList || !frame->currentBackBuffer.resource || !frame->outputSwapChainBuffer.resource ||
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
            auto& self = *static_cast<FsrBackend*>(user);
            {
                std::lock_guard<std::mutex> lock(self.composition_mutex);
                self.composed_id = frame->frameID;
            }
            self.composed.notify_one();
        }
        return FFX_API_RETURN_OK;
    }

    static bool SDLCALL record_prepare(void*, void* command_list, void** resources, Uint32 count, void* user)
    {
        if (!command_list || !resources || count < 2 || !user)
        {
            return false;
        }
        const auto& data = *static_cast<const PrepareData*>(user);
        auto& self = *data.self;
        const auto& p = *data.params;

        ffxDispatchDescFrameGenerationPrepareV2 desc = {};
        desc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        std::memcpy(desc.cameraPosition, p.camera_position, sizeof(float) * 3);
        std::memcpy(desc.cameraUp, p.camera_up, sizeof(float) * 3);
        std::memcpy(desc.cameraRight, p.camera_right, sizeof(float) * 3);
        std::memcpy(desc.cameraForward, p.camera_forward, sizeof(float) * 3);
        desc.reset = self.reset_history.load(std::memory_order_relaxed);
        desc.frameID = self.frame_id;
        desc.commandList = command_list;
        desc.renderSize = {static_cast<uint32_t>(p.render_width), static_cast<uint32_t>(p.render_height)};
        desc.jitterOffset = {p.jitter_x, p.jitter_y};
        desc.motionVectorScale = {1.0f, 1.0f};
        desc.frameTimeDelta = std::clamp(p.delta_ms, 0.5f, 250.0f);
        desc.cameraNear = p.reversed_depth ? p.far_plane : p.near_plane;
        desc.cameraFar = p.reversed_depth ? p.near_plane : p.far_plane;
        desc.cameraFovAngleVertical = std::clamp(p.fov_vertical, 0.1f, 3.0f);
        desc.viewSpaceToMetersFactor = 1.0f;
        desc.depth = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(resources[0]), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        desc.motionVectors = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(resources[1]), FFX_API_RESOURCE_STATE_COMPUTE_READ);

        const ffxReturnCode_t result = self.ffx.Dispatch(&self.context, &desc.header);
        if (result != FFX_API_RETURN_OK && !self.logged_dispatch_error.exchange(true))
        {
            std::printf("FSR frame generation prepare failed: %u.\n", static_cast<unsigned>(result));
        }
        return result == FFX_API_RETURN_OK;
    }

    void configure(ID3D12Resource* hudless, const SDL_Rect& rect)
    {
        const bool enable = hudless != nullptr;
        // Disabling an already disabled context can still synchronize with the present queue.
        if (!context || !swapchain || (!enable && !enabled))
        {
            return;
        }
        ffxConfigureDescFrameGeneration config = {};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.swapChain = swapchain;
        config.presentCallback = enable ? compose : nullptr;
        config.presentCallbackUserContext = enable ? this : nullptr;
        config.frameGenerationCallback = enable ? generate : nullptr;
        config.frameGenerationCallbackUserContext = enable ? this : nullptr;
        config.frameGenerationEnabled = enable;
        config.allowAsyncWorkloads = false;
        config.HUDLessColor = enable ? ffxApiGetResourceDX12(hudless, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ) : FfxApiResource{};
        config.generationRect.left = rect.x;
        config.generationRect.top = rect.y;
        config.generationRect.width = rect.w;
        config.generationRect.height = rect.h;
        config.frameID = frame_id;

        const ffxReturnCode_t result = ffx.Configure(&context, &config.header);
        if (result == FFX_API_RETURN_OK)
        {
            enabled = enable;
        }
        else if (!logged_dispatch_error.exchange(true))
        {
            std::printf("FSR frame generation configure failed: %u.\n", static_cast<unsigned>(result));
        }
        if (!enable || result != FFX_API_RETURN_OK)
        {
            pending_id = 0;
        }
    }

    void destroy_context()
    {
        if (!context)
        {
            return;
        }
        configure(nullptr, SDL_Rect{});
        ffx.DestroyContext(&context, nullptr);
        context = nullptr;
        enabled = prepared = false;
        reset_history = true;
    }

    bool create_context(const ContextParams& params)
    {
        ffxCreateBackendDX12Desc backend_desc = {};
        backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend_desc.device = device;

        ffxCreateContextDescFrameGenerationVersion version_desc = {};
        version_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
        version_desc.header.pNext = &backend_desc.header;
        version_desc.version = FFX_FRAMEGENERATION_VERSION;

        const bool hdr = params.output.format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        ffxCreateContextDescFrameGeneration desc = {};
        desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        desc.header.pNext = &version_desc.header;
        desc.flags = (params.reversed_depth ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0u) |
                     (hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u);
        desc.displaySize = {params.output.width, params.output.height};
        desc.maxRenderSize = {params.render_width, params.render_height};
        desc.backBufferFormat = ffxApiGetSurfaceFormatDX12(params.output.format);

        const ffxReturnCode_t result = ffx.CreateContext(&context, &desc.header, nullptr);
        if (result != FFX_API_RETURN_OK)
        {
            context = nullptr;
            if (!logged_create_error)
            {
                std::printf("FSR frame generation context creation failed: %u.\n", static_cast<unsigned>(result));
                logged_create_error = true;
            }
            return false;
        }
        created = params;
        logged_create_error = false;
        logged_dispatch_error = false;
        reset_history = true;
        transfer = transfer_function(params.output.format);
        // AMD picks the best implementation the GPU supports.
        ffxQueryGetProviderVersion selected = {};
        selected.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        const bool named = ffx.Query(&context, &selected.header) == FFX_API_RETURN_OK && selected.versionName;
        std::printf("FSR frame generation ready: provider %s, x2, render %ux%u.\n", named ? selected.versionName : "unknown",
                    params.render_width, params.render_height);
        return true;
    }

public:
    ~FsrBackend() override
    {
        if (module && !swapchain_context)
        {
            FreeLibrary(module);
        }
    }

    const char* name() const override
    {
        return "FSR";
    }

    bool needs_hdr10() const override
    {
        return false;
    }

    bool load(const LUID&) override
    {
        const auto path = cache_directory() / L"amd_fidelityfx_framegeneration_dx12.dll";
        module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (module)
        {
            ffxLoadFunctions(&ffx, module);
        }
        if (!module || !ffx.CreateContext || !ffx.DestroyContext || !ffx.Configure || !ffx.Query || !ffx.Dispatch)
        {
            std::printf("FSR frame generation unavailable: cannot load amd_fidelityfx_framegeneration_dx12.dll (Windows %lu).\n",
                        static_cast<unsigned long>(GetLastError()));
            return false;
        }
        return true;
    }

    IDXGISwapChain3* create_swapchain(const SwapchainRequest& request) override
    {
        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version_desc = {};
        version_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
        version_desc.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 desc = {};
        desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        desc.header.pNext = &version_desc.header;
        desc.swapchain = &swapchain;
        desc.hwnd = request.window;
        desc.desc = request.desc;
        desc.fullscreenDesc = request.fullscreen;
        desc.dxgiFactory = request.factory;
        desc.gameQueue = request.queue;

        const ffxReturnCode_t result = ffx.CreateContext(&swapchain_context, &desc.header, nullptr);
        if (result != FFX_API_RETURN_OK || !swapchain)
        {
            std::printf("FSR frame generation swapchain creation failed: %u.\n", static_cast<unsigned>(result));
            swapchain_context = nullptr;
            swapchain = nullptr;
            return nullptr;
        }
        device = request.device;
        frame_id = pending_id = 0;
        {
            std::lock_guard<std::mutex> lock(composition_mutex);
            composed_id = 0;
        }
        prepared = enabled = false;
        return swapchain;
    }

    void destroy_swapchain(IDXGISwapChain3*) override
    {
        destroy_context();
        swapchain->Release();
        swapchain = nullptr;
        ffx.DestroyContext(&swapchain_context, nullptr);
        swapchain_context = nullptr;
        device = nullptr;
    }

    void before_resize() override
    {
        destroy_context();
    }

    bool prepare(SDL_GPUCommandBuffer* command, SDL_GPUTexture* depth, SDL_GPUTexture* motion,
                 const SwapchainInfo& output, const FrameGenPrepareParams& params) override
    {
        const ContextParams wanted{output, uint32_t(params.render_width), uint32_t(params.render_height), params.reversed_depth};
        if (context && !(wanted == created))
        {
            destroy_context();
        }
        if (!context && !create_context(wanted))
        {
            return false;
        }
        ++frame_id;
        if (params.reset)
        {
            reset_history = true;
        }
        PrepareData data{this, &params};
        SDL_GPUTexture* textures[2] = {depth, motion};
        prepared = bridge.run_prepare(command, textures, 2, record_prepare, &data);
        return prepared;
    }

    void end_frame(ID3D12Resource* hudless, ID3D12Resource*, const SDL_Rect& rect, const SwapchainInfo&, const Tuning&, float max_luminance_nits) override
    {
        max_nits = std::clamp(max_luminance_nits, 80.0f, 10000.0f);
        configure(prepared ? hudless : nullptr, rect);
        prepared = false;
    }

    void before_present(std::unique_lock<std::mutex>& lock) override
    {
        if (!enabled)
        {
            return;
        }
        const uint64_t previous = std::exchange(pending_id, frame_id);
        if (!previous)
        {
            return;
        }
        // SDL already queued the current frame. Sleep until the presenter has
        // recorded the previous real copy. FSR still enforces its own fences.
        lock.unlock();
        std::unique_lock<std::mutex> composition_lock(composition_mutex);
        if (composed_id && !composed.wait_for(composition_lock, std::chrono::milliseconds(32),
                                              [this, previous] { return composed_id == previous; }))
        {
            // Resume waiting only after the next callback if a frame was dropped.
            composed_id = 0;
        }
    }
};

} // namespace

std::unique_ptr<Backend> create_fsr_backend()
{
    return std::make_unique<FsrBackend>();
}

} // namespace sgt::host::frame_generation
#endif
