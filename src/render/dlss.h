#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <memory>
#include <string>

namespace sgt::host
{
// Material buffers for DLSS Ray Reconstruction, at render resolution.
struct RayReconstructionGuides
{
    SDL_GPUTexture* diffuse_albedo = nullptr;
    SDL_GPUTexture* specular_albedo = nullptr;
    SDL_GPUTexture* normal_roughness = nullptr; // world normal, roughness in alpha
    SDL_GPUTexture* hit_distance = nullptr;     // reflection ray length in world units
    // Row-major matrices for row vectors, without jitter.
    std::array<float, 16> world_to_view{}, view_to_clip{};
};

// NGX Super Resolution and Ray Reconstruction adapter. All calls/resource lifetimes stay on the render thread.
class Dlss
{
    struct Impl;
    std::unique_ptr<Impl> impl_;

public:
    Dlss(SDL_GPUDevice*, int output_width, int output_height, bool hdr, const std::string& mode, bool reversed_depth = false,
         bool ray_reconstruction = false);
    ~Dlss();
    bool active() const;
    bool ray_reconstruction() const; // Ray Reconstruction replaced Super Resolution.
    int render_width() const;
    int render_height() const;
    std::array<float, 2> jitter(); // Render-pixel offsets; positive x=right, y=down.
    void reset();
    bool evaluate(SDL_GPUCommandBuffer*, SDL_GPUTexture* color, SDL_GPUTexture* depth,
                  SDL_GPUTexture* motion, SDL_GPUTexture* bias, SDL_GPUTexture* output,
                  const std::array<float, 2>& jitter, const RayReconstructionGuides* guides = nullptr);
    static void shutdown_device(SDL_GPUDevice*);
};
} // namespace sgt::host
