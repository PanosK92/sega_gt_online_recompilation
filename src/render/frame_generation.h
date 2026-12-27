#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <cstdint>
#include <string>

namespace sgt::host
{

struct FrameGenPrepareParams
{
    int render_width = 0;
    int render_height = 0;
    float jitter_x = 0.f;
    float jitter_y = 0.f;
    float delta_ms = 16.6667f;
    float near_plane = 0.25f;
    float far_plane = 1000.f;
    float fov_vertical = 0.8f;
    float aspect = 4.f / 3.f;
    float camera_position[3] = {0.f, 0.f, 0.f};
    float camera_up[3] = {0.f, 1.f, 0.f};
    float camera_right[3] = {1.f, 0.f, 0.f};
    float camera_forward[3] = {0.f, 0.f, 1.f};
    // Unjittered row-vector transform from this frame's clip space to the previous one.
    std::array<float, 16> clip_to_previous_clip{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    bool reversed_depth = false;
    bool reset = false;
};

namespace frame_generation
{

struct Request
{
    std::string upscaler = "auto"; // The active upscaler decides whose frame generation runs.
    unsigned multiplier = 0; // 2-6 displayed frames per rendered frame, or zero for automatic.
    unsigned frame_limit = 0;
    bool hdr = false;
};

// Most displayed frames per rendered frame the upscaler offers on an adapter, or one if it has no frame
// generation there. The driver has the final say once the game runs.
unsigned maximum_multiplier(const std::string& upscaler, uint32_t vendor, const std::wstring& adapter);

// The same for the adapter the game will use.
unsigned maximum_multiplier(const std::string& upscaler);

// Load the vendor runtime and install the SDL swapchain hooks before renderer creation.
bool install_hooks(const Request& request);

// The renderer fell back to SDR, so stop converting its output to HDR10.
void disable_hdr10_output();

// Give the HDR10 conversion pass its device once the renderer exists.
void attach_device(SDL_GPUDevice* device);

// Drop references to the game's textures before they are destroyed.
void release_textures();

// Call while the renderer still exists. Its swapchain then takes the vendor runtime down with it.
void begin_shutdown();

// Remove the hooks after renderer destruction.
void uninstall_hooks();

// Apply a new multiplier or frame limit without a restart.
void tune(unsigned multiplier, unsigned frame_limit);

// True when a vendor swapchain is active on the current renderer.
bool active();

// Name of the active technology, such as "DLSS".
const char* active_name();

// Query current swapchain dimensions and HDR state (returns false if inactive).
bool swapchain_info(int& width, int& height, bool& hdr);

// Start a frame's latency tracking, sleeping if the vendor wants to. Repeated calls do nothing until the next present.
void begin_frame();

// Hand over depth and motion. depth must be R32_FLOAT, motion R16G16_FLOAT in pixels (prev - curr, +Y down).
bool prepare(SDL_GPUCommandBuffer* command, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const FrameGenPrepareParams& params);

// Configure frame generation for the upcoming SDL_RenderPresent on the main thread.
// When enable is false or hudless is null, disables interpolation for this present (e.g. 2D menus/movies).
// hud_mask holds HUD coverage at the output size. Without it the vendor guesses the HUD by comparing hudless
// with the final frame, which misses HUD pixels that happen to match the scene behind them.
void end_frame(SDL_GPUTexture* hudless, SDL_GPUTexture* hud_mask, const SDL_Rect& generation_rect, bool enable, float max_luminance_nits);

// Total interpolated frames produced so far (atomic, safe from any thread).
std::uint64_t generated_frames();

} // namespace frame_generation

} // namespace sgt::host
