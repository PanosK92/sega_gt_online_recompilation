#pragma once

#include <SDL3/SDL.h>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace sgt::host
{

struct RtTriangleAttr
{
    float nx = 0.0f;
    float ny = 1.0f;
    float nz = 0.0f;
    uint32_t packed_albedo = 0x00808080u; // R8G8B8A8_UNORM: linear RGB albedo in RGB, emissive in A
};
static_assert(sizeof(RtTriangleAttr) == 16, "RtTriangleAttr must match HLSL layout");

struct RtStaticCourseMesh
{
    uint64_t revision = 0;
    std::vector<std::array<float, 3>> positions;
    std::vector<uint32_t> indices;
    std::vector<RtTriangleAttr> tri_attrs;
};

struct RtDynamicMesh
{
    std::vector<std::array<float, 3>> positions;
    std::vector<uint32_t> indices;
    std::vector<RtTriangleAttr> tri_attrs;

    void clear()
    {
        positions.clear();
        indices.clear();
        tri_attrs.clear();
    }
};

struct RtgiLocalLight
{
    std::array<float, 4> pos_range{};    // xyz = world pos, w = range
    std::array<float, 4> color_type{};   // xyz = linear diffuse, w = type (1=point, 2=spot)
    std::array<float, 4> dir_atten{};    // xyz = spot ray dir, w = att0
    std::array<float, 4> atten_extra{};  // x = att1, y = att2, z = weight
};

struct RtgiHeadlight
{
    std::array<float, 4> pos_half_sep{};  // xyz = world pos, w = half separation
    std::array<float, 4> fwd_intensity{}; // xyz = world forward, w = intensity
    std::array<float, 4> right_pad{};     // xyz = world right
};

struct RtgiFrameParams
{
    std::array<float, 4> projection{};       // focalX, focalY, principalX + jitterX, principalY + jitterY
    std::array<float, 4> view_sign{};        // sign(m0, m5, m11), maxRayDist
    std::array<float, 4> inv_view_row0{};    // eye -> world row 0
    std::array<float, 4> inv_view_row1{};    // eye -> world row 1
    std::array<float, 4> inv_view_row2{};    // eye -> world row 2
    std::array<float, 4> view_proj_row0{};   // world -> clip row 0
    std::array<float, 4> view_proj_row1{};   // world -> clip row 1
    std::array<float, 4> view_proj_row2{};   // world -> clip row 2
    std::array<float, 4> view_proj_row3{};   // world -> clip row 3
    std::array<float, 4> cam_right{};        // xyz = curr right, w = oldFocalJitterX
    std::array<float, 4> cam_up{};           // xyz = curr up, w = oldFocalJitterY
    std::array<float, 4> cam_forward{};      // xyz = curr fwd, w = velZScale
    std::array<float, 4> old_cam_right{};    // xyz = prev right, w = jitterX
    std::array<float, 4> old_cam_up{};       // xyz = prev up, w = jitterY
    std::array<float, 4> old_cam_forward{};  // xyz = prev fwd, w = cameraStatic (0/1)
    std::array<float, 4> mirror_rect{};      // normalized UV rect (x0, y0, x1, y1)
    std::array<float, 4> sun_dir_strength{}; // xyz = world dir toward sun, w = sunStrength
    std::array<float, 4> sun_color_shadow{}; // xyz = linear sun radiance, w = directShare
    std::array<float, 4> sky_zenith{};       // xyz = linear zenith sky, w = iblValid
    std::array<float, 4> sky_horizon{};      // xyz = linear horizon sky, w = isNight
    std::array<float, 4> sky_sun_side{};     // xyz = linear sun-side sky, w = isParked
    std::array<float, 4> sky_ground{};       // xyz = linear ground bounce, w = bounceGain
    uint32_t frame_index = 0;
    bool history_valid = false;
    bool pbr_spec_valid = false;
    bool reset_radiance_cache = false;
    uint32_t local_light_count = 0;
    uint32_t headlight_count = 0;
    std::array<RtgiLocalLight, 4> local_lights{};
    std::array<RtgiHeadlight, 6> headlights{};
};

// Spartan screen-probe GI and world-space radiance cache on DXR 1.1.
class RtgiSystem
{
public:
    explicit RtgiSystem(SDL_GPUDevice* device);
    ~RtgiSystem();

    RtgiSystem(const RtgiSystem&) = delete;
    RtgiSystem& operator=(const RtgiSystem&) = delete;

    bool supported() const;
    const char* status_message() const;
    unsigned width() const;
    unsigned height() const;

    // Upload or update the static course triangle mesh (rebuilt only when revision changes).
    void set_static_course(const RtStaticCourseMesh* mesh);

    // Resolve diffuse irradiance / pi and sky visibility into an ao_w x ao_h RGBA16F texture,
    // and (when ssr_surface is provided) DXR 1.1 Hardware Ray-Traced Specular Reflections.
    // Returns nullptr if RTGI cannot run this frame (unsupported devices use SSGI).
    SDL_GPUTexture* render(SDL_GPUCommandBuffer* command,
                           SDL_GPUTexture* scene_color,
                           SDL_GPUTexture* ao_geometry,
                           SDL_GPUTexture* old_ao_geometry,
                           SDL_GPUTexture* velocity,
                           SDL_GPUTexture* pbr_spec,
                           SDL_GPUTexture* ssr_surface,
                           unsigned ao_w,
                           unsigned ao_h,
                           const RtgiFrameParams& params,
                           const RtDynamicMesh* dynamic_mesh);

    // Returns the latest DXR 1.1 Hardware Ray-Traced Specular Reflections texture (ao_w x ao_h RGBA16F)
    // produced by render(), or nullptr if reflections did not run this frame.
    SDL_GPUTexture* reflection_output() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace sgt::host
