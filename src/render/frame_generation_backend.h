#pragma once
#ifdef _WIN32
#include "render/frame_generation.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <memory>
#include <mutex>

namespace sgt::host::frame_generation
{

using NativeComputeCallback = bool(SDLCALL*)(void*, void*, void**, Uint32, void*);

// Patched SDL entry points shared by every vendor.
struct SdlBridge
{
    bool(SDLCALL* run_prepare)(SDL_GPUCommandBuffer*, SDL_GPUTexture**, Uint32, NativeComputeCallback, void*) = nullptr;
    void*(SDLCALL* texture_resource)(SDL_GPUTexture*) = nullptr;

    ID3D12Resource* resource(SDL_GPUTexture* texture) const
    {
        return texture ? static_cast<ID3D12Resource*>(texture_resource(texture)) : nullptr;
    }
};

struct SwapchainRequest
{
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGIFactory4* factory = nullptr;
    HWND window = nullptr;
    DXGI_SWAP_CHAIN_DESC1* desc = nullptr;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen = nullptr;
};

struct SwapchainInfo
{
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

struct Tuning
{
    unsigned multiplier = 0; // Displayed frames per rendered frame; zero is automatic.
    unsigned frame_limit = 0; // Rendered frames per second; zero is uncapped.
    double refresh_hz = 60.0;

    // Fill the display from the rendered rate when the vendor cannot pick a multiplier itself.
    unsigned automatic_multiplier() const;
};

// SDL keeps sampled textures in this state between passes and at Present.
constexpr D3D12_RESOURCE_STATES sampled_state =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

// One vendor's frame generator. The shared layer serialises every call with its mutex.
class Backend
{
public:
    virtual ~Backend() = default;
    virtual const char* name() const = 0;
    // These vendors reject scRGB swapchains, so HDR has to reach them as HDR10.
    virtual bool needs_hdr10() const = 0;
    // Load the runtime before the renderer exists. False leaves presentation untouched.
    virtual bool load(const LUID& adapter) = 0;
    // Returns a swapchain owned by the caller, or null to fall back to a plain one.
    virtual IDXGISwapChain3* create_swapchain(const SwapchainRequest& request) = 0;
    // Releases the caller's swapchain reference and everything built on it.
    virtual void destroy_swapchain(IDXGISwapChain3* swapchain) = 0;
    virtual void before_resize() = 0;
    virtual void begin_frame(const Tuning&) {}
    virtual bool prepare(SDL_GPUCommandBuffer* command, SDL_GPUTexture* depth, SDL_GPUTexture* motion,
                         const SwapchainInfo& output, const FrameGenPrepareParams& params) = 0;
    // Null hudless disables generation for the coming present. hud_mask is optional.
    virtual void end_frame(ID3D12Resource* hudless, ID3D12Resource* hud_mask, const SDL_Rect& rect, const SwapchainInfo& output,
                           const Tuning& tuning, float max_luminance_nits) = 0;
    // May release the lock while waiting.
    virtual void before_present(std::unique_lock<std::mutex>& lock) = 0;
    virtual void after_present(HRESULT) {}
    // Runs once, after the last swapchain is gone and before the device is destroyed.
    virtual void shutdown() {}

    SdlBridge bridge;
};

std::unique_ptr<Backend> create_fsr_backend();
std::unique_ptr<Backend> create_dlss_backend();
std::unique_ptr<Backend> create_xess_backend();

// Interpolated frames that reached the display (safe from any thread).
extern std::atomic<std::uint64_t> generated_frame_count;

} // namespace sgt::host::frame_generation
#endif
