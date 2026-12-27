#pragma once
#include "render/dlss.h"
#include <SDL3/SDL.h>
#include <array>
#include <memory>
#include <string>

namespace sgt::host
{
// One temporal reconstruction provider per scene; UI is composited afterwards.
class TemporalUpscaler
{
    struct Impl;
    std::unique_ptr<Impl> impl_;

public:
    TemporalUpscaler(SDL_GPUDevice*, int width, int height, bool linear,
                     const std::string& provider, const std::string& mode, bool reversed_depth = false,
                     bool infinite_depth = true, bool ray_reconstruction = false);
    ~TemporalUpscaler();
    bool active() const;
    bool ray_reconstruction() const;
    const std::string& provider() const;
    int render_width() const;
    int render_height() const;
    std::array<float, 2> jitter();
    void reset();
    bool evaluate(SDL_GPUCommandBuffer*, SDL_GPUTexture* color, SDL_GPUTexture* depth,
                  SDL_GPUTexture* motion, SDL_GPUTexture* reactive, SDL_GPUTexture* output,
                  const std::array<float, 2>& jitter, float vertical_fov,
                  float near_plane = .1f, float far_plane = 0.f,
                  const RayReconstructionGuides* guides = nullptr);
};
} // namespace sgt::host
