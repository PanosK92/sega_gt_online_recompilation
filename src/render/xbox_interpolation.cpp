#include "render/xbox_graphics.h"
#include "audio/xbox_audio.h"
#include "qol/photo_mode.h"
#include "qol/factory_paints.h"
#include "qol/xbox_qol.h"
#include "xbox/runtime.h"
#include "render/controller_icons.h"
#include "app/frame_capture.h"
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <immintrin.h>
#include <ostream>
#include <stdexcept>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace
{
using namespace DirectX;

constexpr uint64_t k_default_period_ns = 16666667ull;
constexpr uint64_t k_spin_margin_ns = 500000ull;

XMMATRIX load_row_matrix(const std::array<float, 16>& src)
{
    XMFLOAT4X4 m(src.data());
    return XMLoadFloat4x4(&m);
}

std::array<float, 16> store_row_matrix(FXMMATRIX m)
{
    XMFLOAT4X4 tmp;
    XMStoreFloat4x4(&tmp, m);
    std::array<float, 16> out{};
    std::memcpy(out.data(), &tmp, sizeof(tmp));
    return out;
}

XMMATRIX nv2a_to_row(const std::array<float, 16>& src)
{
    XMFLOAT4X4 m(src.data());
    return XMMatrixTranspose(XMLoadFloat4x4(&m));
}

std::array<float, 16> row_to_nv2a(FXMMATRIX m)
{
    return store_row_matrix(XMMatrixTranspose(m));
}

bool matrix_finite(FXMMATRIX m)
{
    return !XMMatrixIsNaN(m) && !XMMatrixIsInfinite(m);
}

bool array_nearly_equal(const std::array<float, 16>& a, const std::array<float, 16>& b, float eps = 1e-6f)
{
    for (size_t i = 0; i < 16; ++i)
    {
        if (std::fabs(a[i] - b[i]) > eps)
            return false;
    }
    return true;
}

XMMATRIX interpolate_rigid_row(FXMMATRIX prev_m, FXMMATRIX curr_m, float t, bool* interpolated = nullptr)
{
    if (interpolated)
        *interpolated = false;
    if (t >= 0.9999f)
    {
        if (interpolated)
            *interpolated = true;
        return curr_m;
    }
    if (t <= 0.0001f)
    {
        if (interpolated)
            *interpolated = true;
        return prev_m;
    }
    const auto det3_row = [](FXMMATRIX m) -> float {
        XMFLOAT4X4 f;
        XMStoreFloat4x4(&f, m);
        return f._11 * (f._22 * f._33 - f._23 * f._32) -
               f._12 * (f._21 * f._33 - f._23 * f._31) +
               f._13 * (f._21 * f._32 - f._22 * f._31);
    };
    const float d0 = det3_row(prev_m);
    const float d1 = det3_row(curr_m);
    const bool mirrored = (d0 < 0.0f && d1 < 0.0f);
    if ((d0 < 0.0f) != (d1 < 0.0f))
        return curr_m;
    const XMMATRIX flip_x = XMMatrixScaling(-1.0f, 1.0f, 1.0f);
    const XMMATRIX m0 = mirrored ? (flip_x * prev_m) : prev_m;
    const XMMATRIX m1 = mirrored ? (flip_x * curr_m) : curr_m;
    XMVECTOR s0, q0, t0, s1, q1, t1;
    if (!XMMatrixDecompose(&s0, &q0, &t0, m0) || !XMMatrixDecompose(&s1, &q1, &t1, m1))
        return curr_m;
    const float dist_sq = XMVectorGetX(XMVector3LengthSq(XMVectorSubtract(t1, t0)));
    if (!std::isfinite(dist_sq) || dist_sq > 625.0f)
        return curr_m;
    // Reject sudden large scale jumps (e.g., object respawn or LOD pop).
    const float ds = XMVectorGetX(XMVector3LengthSq(XMVectorSubtract(s1, s0)));
    if (!std::isfinite(ds) || ds > 4.0f)
        return curr_m;
    if (XMVectorGetX(XMQuaternionDot(q0, q1)) < 0.0f)
        q1 = XMVectorNegate(q1);
    const XMVECTOR s = XMVectorLerp(s0, s1, t);
    const XMVECTOR q = XMQuaternionNormalize(XMQuaternionSlerp(q0, q1, t));
    const XMVECTOR p = XMVectorLerp(t0, t1, t);
    XMMATRIX out = XMMatrixAffineTransformation(s, g_XMZero, q, p);
    if (mirrored)
        out = flip_x * out;
    if (!matrix_finite(out))
        return curr_m;
    if (interpolated)
        *interpolated = true;
    return out;
}

std::array<float, 16> inverse_transpose_3x3_nv2a(const std::array<float, 16>& mv_nv2a)
{
    // mv_nv2a is row-transposed: column c of row-vector matrix is at [c*4 + 0..2].
    // Compute M^-1 in row-vector form; its transpose in NV2A layout is inverse_model_view.
    const double m00 = mv_nv2a[0], m10 = mv_nv2a[1], m20 = mv_nv2a[2];
    const double m01 = mv_nv2a[4], m11 = mv_nv2a[5], m21 = mv_nv2a[6];
    const double m02 = mv_nv2a[8], m12 = mv_nv2a[9], m22 = mv_nv2a[10];
    const double c00 = m11 * m22 - m12 * m21;
    const double c01 = m12 * m20 - m10 * m22;
    const double c02 = m10 * m21 - m11 * m20;
    const double det = m00 * c00 + m01 * c01 + m02 * c02;
    std::array<float, 16> out{};
    out[15] = 1.0f;
    if (std::fabs(det) < 1e-12)
    {
        out[0] = out[5] = out[10] = 1.0f;
        return out;
    }
    const double inv_det = 1.0 / det;
    const double c10 = m02 * m21 - m01 * m22;
    const double c11 = m00 * m22 - m02 * m20;
    const double c12 = m01 * m20 - m00 * m21;
    const double c20 = m01 * m12 - m02 * m11;
    const double c21 = m02 * m10 - m00 * m12;
    const double c22 = m00 * m11 - m01 * m10;
    // NV2A inverse_model_view stores M^-1 in standard row-major (which is (M^-1)^T in NV2A's transposed slot):
    // vertex shader computes n_eye = float3(dot(n, inv[0].xyz), dot(n, inv[1].xyz), dot(n, inv[2].xyz))
    // where inv[r] = cofactor row r / det.
    out[0] = float(c00 * inv_det);
    out[1] = float(c10 * inv_det);
    out[2] = float(c20 * inv_det);
    out[4] = float(c01 * inv_det);
    out[5] = float(c11 * inv_det);
    out[6] = float(c21 * inv_det);
    out[8] = float(c02 * inv_det);
    out[9] = float(c12 * inv_det);
    out[10] = float(c22 * inv_det);
    return out;
}

// The game's normal matrix keeps its own scale (1/1000 of the true inverse in
// the garage). Shaders test the normal's length, so a replayed pose may only
// rotate the recorded matrix, never resize it.
std::array<float, 16> match_normal_scale(std::array<float, 16> inverse, const std::array<float, 16>& recorded)
{
    double recorded_sq = 0.0, inverse_sq = 0.0;
    for (size_t row = 0; row < 3; ++row)
    {
        for (size_t col = 0; col < 3; ++col)
        {
            const size_t i = row * 4 + col;
            recorded_sq += double(recorded[i]) * recorded[i];
            inverse_sq += double(inverse[i]) * inverse[i];
        }
    }
    const float scale = inverse_sq > 0.0 ? float(std::sqrt(recorded_sq / inverse_sq)) : 0.0f;
    for (size_t row = 0; row < 3; ++row)
        for (size_t col = 0; col < 3; ++col)
            inverse[row * 4 + col] *= scale;
    return inverse;
}

void uv_rows_from_comp(const std::array<float, 16>& comp_t,
                       const std::array<float, 4>& vp_off,
                       const std::array<float, 2>& sz,
                       const std::array<float, 2>& orig,
                       std::array<float, 4>& r0,
                       std::array<float, 4>& r1,
                       std::array<float, 4>& rw)
{
    const float inv_sx = sz[0] > 0.0f ? 1.0f / sz[0] : 0.0f;
    const float inv_sy = sz[1] > 0.0f ? 1.0f / sz[1] : 0.0f;
    const float bx = vp_off[0] * inv_sx - orig[0] * 0.5f;
    const float by = vp_off[1] * inv_sy + orig[1] * 0.5f;
    for (unsigned k = 0; k < 4; ++k)
    {
        r0[k] = comp_t[k] * inv_sx + comp_t[12 + k] * bx;
        r1[k] = comp_t[4 + k] * inv_sy + comp_t[12 + k] * by;
        rw[k] = comp_t[12 + k];
    }
}

std::array<float, 3> transform_dir_row(const std::array<float, 3>& v, const std::array<float, 16>& m)
{
    const float x = v[0] * m[0] + v[1] * m[4] + v[2] * m[8];
    const float y = v[0] * m[1] + v[1] * m[5] + v[2] * m[9];
    const float z = v[0] * m[2] + v[1] * m[6] + v[2] * m[10];
    const float len = std::sqrt(x * x + y * y + z * z);
    if (len > 1e-6f)
        return {x / len, y / len, z / len};
    return v;
}

std::array<float, 3> transform_point_row(const std::array<float, 3>& v, const std::array<float, 16>& m)
{
    return {
        v[0] * m[0] + v[1] * m[4] + v[2] * m[8] + m[12],
        v[0] * m[1] + v[1] * m[5] + v[2] * m[9] + m[13],
        v[0] * m[2] + v[1] * m[6] + v[2] * m[10] + m[14]};
}

void transform_shader_light(XboxInterpShaderLight& light, const std::array<float, 16>& cam_delta)
{
    const int type = int(std::lround(light.direction[3]));
    if (type == 1)
    {
        const auto d = transform_dir_row({light.direction[0], light.direction[1], light.direction[2]}, cam_delta);
        light.direction[0] = d[0];
        light.direction[1] = d[1];
        light.direction[2] = d[2];
        const auto h = transform_dir_row({light.half_vector[0], light.half_vector[1], light.half_vector[2]}, cam_delta);
        light.half_vector[0] = h[0];
        light.half_vector[1] = h[1];
        light.half_vector[2] = h[2];
    }
    else if (type == 2)
    {
        const auto p = transform_point_row({light.position[0], light.position[1], light.position[2]}, cam_delta);
        light.position[0] = p[0];
        light.position[1] = p[1];
        light.position[2] = p[2];
    }
    else if (type == 3)
    {
        const auto p = transform_point_row({light.position[0], light.position[1], light.position[2]}, cam_delta);
        light.position[0] = p[0];
        light.position[1] = p[1];
        light.position[2] = p[2];
        const auto d = transform_dir_row({light.direction[0], light.direction[1], light.direction[2]}, cam_delta);
        light.direction[0] = d[0];
        light.direction[1] = d[1];
        light.direction[2] = d[2];
    }
}

bool interpolation_env_disabled()
{
    if (SDL_getenv("SGT_FORCE_INTERPOLATION"))
        return false;
    if (SDL_getenv("SGT_DISABLE_INTERPOLATION"))
        return true;
    static const char* const k_blocking_vars[] = {
        "SGT_CAPTURE_RACE_PNG",
        "SGT_CAPTURE_RACE_PPM",
        "SGT_CAPTURE_RACE_HDR_PFM",
        "SGT_CAPTURE_HDR_EXR",
        "SGT_CAPTURE_PREVIEW_PPM",
        "SGT_CAPTURE_GARAGE",
        "SGT_CAPTURE_GARAGE_PREFIX",
        "SGT_CAPTURE_CAREER_HUB",
        "SGT_VERIFY_PBR",
        "SGT_VERIFY_GEOMETRY",
        "SGT_VERIFY_MIRROR",
        "SGT_VERIFY_DISPLAY",
        "SGT_VERIFY_GAMEPLAY_CAMERA",
        "SGT_VERIFY_CAR_REFLECTIONS",
        "SGT_VERIFY_CAREER_PURCHASE",
        "SGT_VERIFY_GPU_CLEAR",
        "SGT_PROFILE_SECONDS",
    };
    for (const char* name : k_blocking_vars)
    {
        if (SDL_getenv(name))
            return true;
    }
    return false;
}
}

bool XboxGraphics::is_guest_surface_recordable(SDL_GPUTexture* target) const
{
    if (!target)
        return false;
    if (swizzled_color_descriptor != 0 || color_shape != 0)
        return false;
    if (color_format == SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM)
        return false;
    return true;
}

void XboxGraphics::update_interpolation_policy(bool from_main_thread, std::ostream* log)
{
    static const bool env_disabled = interpolation_env_disabled();
    if (env_disabled || local_grid_players != 0)
    {
        if (interp.enabled)
            invalidate_interpolation();
        interp.enabled = false;
        return;
    }

    const unsigned limit = sgt::host::renderer_race_frame_limit(renderer);
    int vsync = interp.last_vsync >= 0 ? interp.last_vsync : 0;
    float refresh = interp.display_refresh;
    if (from_main_thread)
    {
        int interval = 0;
        if (SDL_GetRenderVSync(renderer, &interval))
            vsync = interval;
        if (SDL_Window* win = SDL_GetRenderWindow(renderer))
        {
            const SDL_DisplayID display_id = SDL_GetDisplayForWindow(win);
            if (display_id)
            {
                if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(display_id))
                {
                    if (mode->refresh_rate > 0.0f)
                        refresh = mode->refresh_rate;
                }
            }
        }
    }

    const bool forced = SDL_getenv("SGT_FORCE_INTERPOLATION") != nullptr;
    const bool limit_wants_interp = (limit == 0 || limit > 60);
    const bool vsync_blocks = (vsync > 0 && refresh > 0.0f && refresh <= 61.5f);
    const bool want = forced || (limit_wants_interp && !vsync_blocks);

    uint64_t interval_ns = 0;
    if (want)
    {
        if (vsync <= 0)
        {
            interval_ns = limit == 0 ? 0ull : uint64_t(1000000000.0 / double(limit));
        }
        else
        {
            const double effective_refresh = refresh > 61.5f ? double(refresh) : 240.0;
            if (limit == 0 || double(limit) >= effective_refresh - 0.5)
                interval_ns = 0ull;
            else
                interval_ns = uint64_t(1000000000.0 / double(limit));
        }
    }

    const bool changed = (want != interp.enabled) || (limit != interp.last_limit) || (vsync != interp.last_vsync);
    interp.last_limit = limit;
    interp.last_vsync = vsync;
    interp.display_refresh = refresh;
    interp.present_interval_ns = interval_ns;

    if (!want && interp.enabled)
    {
        invalidate_interpolation();
        interp.enabled = false;
        interp.scene_active = false;
        interp.next_present_ns = 0;
    }
    else if (want && !interp.enabled)
    {
        interp.enabled = true;
        interp.next_present_ns = 0;
    }

    if (changed && log && want && !interp.logged_mode)
    {
        interp.logged_mode = true;
        *log << "Frame-rate interpolation enabled (limit=" << limit
             << ", vsync=" << vsync << ", display_hz=" << refresh << ").\n" << std::flush;
    }
}

void XboxGraphics::begin_interp_recording()
{
    if (!interp.scene_active || ((!interp.enabled || interp.direct_race) && !interp.photo_recording_frame))
        return;
    if (!interp.current)
    {
        if (!interp.pool.empty())
        {
            interp.current = std::move(interp.pool.back());
            interp.pool.pop_back();
        }
        else
        {
            interp.current = std::make_unique<XboxFrameRecording>();
        }
    }
    interp.current->reset();
    interp.current->static_cache_generation = static_cache_generation;
    interp.current->guest_frame = guest_frame;
    interp.guest_frame_start_ns = SDL_GetTicksNS();
    interp.guest_frame_replay_ns = 0;
    interp.guest_frame_waiting = false;
    // Direct frames leave their last test here, so a flare survives the switch to recording.
    interp.draw_guest_depth = interp.need_guest_depth || interp.seen_visibility_this_frame;
}

void XboxGraphics::populate_interp_frame_metadata(XboxFrameRecording& rec, SDL_GPUTexture* present_surface)
{
    rec.present_surface = present_surface;
    rec.scanout_blanked = scanout_blanked;
    rec.guest_frame = guest_frame;
    rec.stage_lighting = stage_lighting;
    rec.camera_continuous = camera_continuous;
    rec.camera_moved = camera_moved;

    const auto copy_cam = [](const RaceCamera& src) {
        XboxInterpCamera dst{};
        dst.view = src.view;
        dst.projection = src.projection;
        dst.proj980 = src.proj980;
        dst.actor = src.actor;
        dst.mode = src.mode;
        dst.slot = src.slot;
        dst.width = src.width;
        dst.height = src.height;
        dst.tick_rate = src.tick_rate;
        dst.valid = src.valid;
        return dst;
    };
    rec.curr_camera = copy_cam(current_camera);
    rec.prev_camera = copy_cam(previous_camera);

    const auto copy_hl = [](const FrameHeadlights& src) {
        XboxInterpHeadlights dst{};
        dst.active = src.active;
        dst.has_shadows = src.has_shadows;
        dst.beam_scale = src.beam_scale;
        dst.count = src.count;
        for (unsigned i = 0; i < src.count && i < dst.lamps.size(); ++i)
        {
            dst.lamps[i].car_slot = src.lamps[i].car_slot;
            dst.lamps[i].eye = src.lamps[i].eye;
            dst.lamps[i].forward = src.lamps[i].forward;
            dst.lamps[i].right = src.lamps[i].right;
            dst.lamps[i].up = src.lamps[i].up;
            dst.lamps[i].half_sep = src.lamps[i].half_sep;
            dst.lamps[i].intensity = src.lamps[i].intensity;
        }
        return dst;
    };
    rec.curr_headlights = copy_hl(sampled_headlights);
    rec.prev_headlights = copy_hl(previous_headlights);

    for (size_t i = 0; i < 16; ++i)
    {
        rec.curr_car_worlds[i].world = curr_car_worlds[i].world;
        rec.curr_car_worlds[i].valid = curr_car_worlds[i].valid;
        rec.prev_car_worlds[i].world = prev_car_worlds[i].world;
        rec.prev_car_worlds[i].valid = prev_car_worlds[i].valid;
    }
}

bool XboxGraphics::interp_recording_writes_target(const XboxFrameRecording& rec, SDL_GPUTexture* target) const
{
    if (!target || rec.ops.empty())
        return false;
    for (const auto& op : rec.draws)
    {
        if (op.color_target == target)
            return true;
    }
    for (const auto& op : rec.quad_strips)
    {
        if (op.color_target == target)
            return true;
    }
    for (const auto& op : rec.mirror_begins)
    {
        if (op.dest_color == target)
            return true;
    }
    for (const auto& op : rec.clears)
    {
        if (op.color_target == target && (op.mask & 0xf0u))
            return true;
    }
    return false;
}

SDL_GPUTexture* XboxGraphics::materialize_interp_surface(SDL_GPUTexture* guest_target, bool prefer_filtered,
                                                         unsigned width, unsigned height, std::ostream& log)
{
    if (!guest_target || !interp_recording_active())
        return guest_target;

    XboxFrameRecording* rec = nullptr;
    bool from_current = false;
    if (interp.current && interp_recording_writes_target(*interp.current, guest_target))
    {
        rec = interp.current.get();
        from_current = true;
    }
    else if (!interp.ready.empty() && interp_recording_writes_target(*interp.ready.back(), guest_target))
    {
        rec = interp.ready.back().get();
    }
    if (!rec)
        return guest_target;

    SDL_GPUTexture* saved_present_surface = rec->present_surface;
    bool saved_scanout_blanked = rec->scanout_blanked;
    uint64_t saved_guest_frame = rec->guest_frame;
    bool added_temp_filter = false;
    size_t saved_ops = 0;
    size_t saved_filters = 0;
    SDL_GPUTexture* saved_filter_src = nullptr;
    uint64_t saved_filter_rev = 0;
    bool saved_exposure_cut = exposure_cut_pending;

    if (from_current)
    {
        SDL_GPUTexture* swap_surface = nullptr;
        for (size_t i = 0; i < 3; ++i)
        {
            if (surfaces[i] == guest_target)
            {
                swap_surface = guest_target;
                break;
            }
        }
        populate_interp_frame_metadata(*rec, swap_surface);
        if (prefer_filtered && width && height && scene_images.find(guest_target) != scene_images.end() &&
            (rec->recorded_filter_source != guest_target || rec->recorded_filter_rev != texture_revisions[guest_target]))
        {
            saved_ops = rec->ops.size();
            saved_filters = rec->filters.size();
            saved_filter_src = rec->recorded_filter_source;
            saved_filter_rev = rec->recorded_filter_rev;
            filter_scene(guest_target, width, height, log);
            added_temp_filter = true;
        }
    }
    rec->uploaded = false;

    XboxInterpSnapshotRequest snapshot{};
    snapshot.guest_target = guest_target;
    snapshot.prefer_filtered = prefer_filtered;
    replay_recording(*rec, 1.0f, log, &snapshot);

    if (from_current)
    {
        if (added_temp_filter)
        {
            rec->ops.resize(saved_ops);
            rec->filters.resize(saved_filters);
            rec->recorded_filter_source = saved_filter_src;
            rec->recorded_filter_rev = saved_filter_rev;
            exposure_cut_pending = saved_exposure_cut;
        }
        rec->present_surface = saved_present_surface;
        rec->scanout_blanked = saved_scanout_blanked;
        rec->guest_frame = saved_guest_frame;
        rec->uploaded = false;
    }
    else
    {
        rec->uploaded = false;
    }

    return snapshot.out_texture ? snapshot.out_texture : guest_target;
}

void XboxGraphics::finish_interp_recording(SDL_GPUTexture* present_surface, std::ostream& log, bool keep_active)
{
    if (!interp.current)
        return;
    if (!keep_active)
    {
        interp.visibility_depth_frames = 0;
        interp.need_guest_depth = false;
    }
    else
    {
        // Xbox visibility tests (0x175770: sun flare 0x45f00, car flares 0x4538b, track lamps 0x2de80)
        // ping-pong across frames: Frame 2k draws the occlusion hull and Frame 2k+1 only polls
        // GetVisibilityTestResult. Hold guest depth across a multi-frame window so query frames
        // never lock out of phase against an empty depth buffer.
        if (interp.seen_visibility_this_frame)
            interp.visibility_depth_frames = 60;
        else if (interp.visibility_depth_frames > 0)
            --interp.visibility_depth_frames;
        interp.need_guest_depth = interp.visibility_depth_frames > 0;
    }
    interp.seen_visibility_this_frame = false;
    const uint64_t now_ns = SDL_GetTicksNS();
    if (interp.guest_frame_start_ns > 0 && now_ns > interp.guest_frame_start_ns)
    {
        const uint64_t total_ns = now_ns - interp.guest_frame_start_ns;
        const uint64_t work_ns = total_ns > interp.guest_frame_replay_ns ? (total_ns - interp.guest_frame_replay_ns) : 0ull;
        interp.guest_frame_work_ns = interp.guest_frame_work_ns * 0.85 + double(work_ns) * 0.15;
    }

    auto rec = std::move(interp.current);
    populate_interp_frame_metadata(*rec, present_surface);

    const uint64_t default_period = interp.guest_period_ns ? interp.guest_period_ns : k_default_period_ns;
    const bool continuous_prev_time = interp.last_guest_frame_ns > 0 && now_ns > interp.last_guest_frame_ns &&
                                      (now_ns - interp.last_guest_frame_ns) < 100000000ull;
    if (continuous_prev_time)
    {
        const double measured = std::clamp(double(now_ns - interp.last_guest_frame_ns),
                                           double(default_period) * 0.75, double(default_period) * 3.0);
        interp.smooth_period_ns = interp.smooth_period_ns * 0.8 + measured * 0.2;
        rec->t_start_ns = interp.last_guest_frame_ns;
    }
    else
    {
        interp.smooth_period_ns = double(default_period);
        rec->t_start_ns = now_ns > default_period ? (now_ns - default_period) : 0ull;
        interp.last_render_clock_ns = 0;
    }
    rec->time_ns = now_ns;
    rec->length_ns = rec->time_ns > rec->t_start_ns ? (rec->time_ns - rec->t_start_ns) : default_period;
    interp.last_guest_frame_ns = now_ns;

    if (rec->camera_moved)
        rec->has_moving_3d = true;

    if (!keep_active)
    {
        // Leaving a 3D scene (menu/loading/FMV/blank transition): flush this frame once and return to native 60 Hz.
        if (!rec->scanout_blanked && !rec->ops.empty())
            replay_recording(*rec, 1.0f, log);
        present_interp_display(rec->scanout_blanked, log);
        interp.pool.push_back(std::move(rec));
        while (!interp.ready.empty())
        {
            interp.pool.push_back(std::move(interp.ready.front()));
            interp.ready.pop_front();
        }
        interp.scene_active = false;
        interp.has_last_rendered_cam = false;
        interp.last_rendered_jitter_ndc = {};
        interp.last_subframe_recording_frame = 0;
        interp.last_subframe_valid.clear();
        interp.last_guest_frame_ns = 0;
        interp.last_render_clock_ns = 0;
        interp.next_present_ns = 0;
        interp.guest_frame_waiting = false;
        flush_deferred_textures(true);
        return;
    }

    // Keep latency bounded to 1 game step while giving room so an active frame is not evicted early.
    while (interp.ready.size() >= 3)
    {
        interp.pool.push_back(std::move(interp.ready.front()));
        interp.ready.pop_front();
    }
    // The normal replay pump runs during guest waits. A busy grid can miss
    // every wait for seconds while the game keeps recording new frames.
    // Service a missed presentation at the next flip, when the previous
    // recording is due on the one-step-delayed display clock.
    const bool missed_present = !interp.ready.empty() && !interp.ready.back()->presented_once;
    interp.ready.push_back(std::move(rec));
    interp.guest_frame_waiting = true;
    if (missed_present)
        poll_interpolation(log);

    // A live settings change during presentation can disable interpolation.
    if (interp.enabled && interp.scene_active && !interp.current)
        begin_interp_recording();
}

void XboxGraphics::defer_or_release_texture(SDL_GPUTexture* texture)
{
    if (!texture)
        return;
    if (!interp.enabled || (!interp.current && interp.ready.empty()))
    {
        SDL_ReleaseGPUTexture(device, texture);
        return;
    }
    interp.deferred_texture_releases.emplace_back(texture, guest_frame);
}

void XboxGraphics::flush_deferred_textures(bool force)
{
    if (interp.deferred_texture_releases.empty())
        return;
    const bool safe_all = force || (!interp.current && interp.ready.empty() && !interp.photo_rec);
    size_t write = 0;
    for (size_t i = 0; i < interp.deferred_texture_releases.size(); ++i)
    {
        const auto& entry = interp.deferred_texture_releases[i];
        if (safe_all || guest_frame > entry.second + 3ull)
        {
            if (entry.first && device)
                SDL_ReleaseGPUTexture(device, entry.first);
        }
        else
        {
            interp.deferred_texture_releases[write++] = entry;
        }
    }
    interp.deferred_texture_releases.resize(write);
}

void XboxGraphics::invalidate_interpolation()
{
    const bool had_mid_frame_ops = interp.current && !interp.current->ops.empty();
    if (interp.current)
    {
        interp.pool.push_back(std::move(interp.current));
    }
    while (!interp.ready.empty())
    {
        interp.pool.push_back(std::move(interp.ready.front()));
        interp.ready.pop_front();
    }
    interp.has_last_rendered_cam = false;
    interp.last_rendered_jitter_ndc = {};
    interp.last_subframe_recording_frame = 0;
    interp.last_subframe_valid.clear();
    interp.last_guest_frame_ns = 0;
    interp.last_render_clock_ns = 0;
    flush_deferred_textures(true);
    if (interp.enabled && interp.scene_active && !interp.replaying)
    {
        if (had_mid_frame_ops)
            interp.skip_until_present = true;
        else
            begin_interp_recording();
    }
}

void XboxGraphics::release_interpolation_resources()
{
    if (interp.photo_active)
    {
        end_photo_mode_session(nullptr);
    }
    interp.photo_rec.reset();
    interp.current.reset();
    interp.ready.clear();
    interp.pool.clear();
    flush_deferred_textures(true);
    if (interp.replay_vb)
    {
        SDL_ReleaseGPUBuffer(device, interp.replay_vb);
        interp.replay_vb = nullptr;
    }
    if (interp.replay_vb_upload)
    {
        SDL_ReleaseGPUTransferBuffer(device, interp.replay_vb_upload);
        interp.replay_vb_upload = nullptr;
    }
    if (interp.replay_ib)
    {
        SDL_ReleaseGPUBuffer(device, interp.replay_ib);
        interp.replay_ib = nullptr;
    }
    if (interp.replay_ib_upload)
    {
        SDL_ReleaseGPUTransferBuffer(device, interp.replay_ib_upload);
        interp.replay_ib_upload = nullptr;
    }
    if (interp.display_texture)
    {
        SDL_DestroyTexture(interp.display_texture);
        interp.display_texture = nullptr;
    }
    if (interp.display_surface)
    {
        target_scales.erase(interp.display_surface);
        hdr_surfaces.erase(interp.display_surface);
        SDL_ReleaseGPUTexture(device, interp.display_surface);
        interp.display_surface = nullptr;
    }
    if (interp.depth_surface)
    {
        target_scales.erase(interp.depth_surface);
        SDL_ReleaseGPUTexture(device, interp.depth_surface);
        interp.depth_surface = nullptr;
    }
    if (interp.dlss_scene_color)
    {
        target_scales.erase(interp.dlss_scene_color);
        hdr_surfaces.erase(interp.dlss_scene_color);
        SDL_ReleaseGPUTexture(device, interp.dlss_scene_color);
        interp.dlss_scene_color = nullptr;
    }
    if (interp.dlss_scene_depth)
    {
        target_scales.erase(interp.dlss_scene_depth);
        SDL_ReleaseGPUTexture(device, interp.dlss_scene_depth);
        interp.dlss_scene_depth = nullptr;
    }
    interp.dlss_scene_w = interp.dlss_scene_h = 0;
    for (auto& kv : interp.mirror_targets)
    {
        if (kv.second.texture)
        {
            target_scales.erase(kv.second.texture);
            hdr_surfaces.erase(kv.second.texture);
            SDL_ReleaseGPUTexture(device, kv.second.texture);
        }
    }
    interp.mirror_targets.clear();
    if (interp.wait_timer)
    {
#ifdef _WIN32
        CloseHandle(static_cast<HANDLE>(interp.wait_timer));
#endif
        interp.wait_timer = nullptr;
    }
    interp.enabled = false;
    interp.scene_active = false;
}

void XboxGraphics::note_guest_vblank(uint64_t now_ns, uint64_t period_ns)
{
    if (period_ns > 0)
        interp.guest_period_ns = period_ns;
    interp.guest_vblank_ns = now_ns + interp.guest_period_ns;
    interp.guest_frame_waiting = false;
}

uint64_t XboxGraphics::next_interp_present_ns() const
{
    if (!interp.enabled || !interp.scene_active || interp.ready.empty())
        return UINT64_MAX;
    const uint64_t now = SDL_GetTicksNS();
    const uint64_t target = interp.next_present_ns == 0 ? now : interp.next_present_ns;
    const auto& rec = *interp.ready.front();
    if (rec.presented_once && interp.guest_vblank_ns > 0)
    {
        const bool dynamic = rec.has_moving_3d || rec.camera_moved;
        const uint64_t est_cost = dynamic ? uint64_t(interp.replay_cost_ns) : 250000ull;
        const uint64_t wake_at = target > now ? target : now;
        if (wake_at + est_cost + 500000ull >= interp.guest_vblank_ns)
            return UINT64_MAX;
    }
    return target;
}

void XboxGraphics::sleep_until_ns(uint64_t target_ns)
{
    const uint64_t now = SDL_GetTicksNS();
    if (now >= target_ns)
        return;
    const uint64_t remaining = target_ns - now;
    if (remaining > k_spin_margin_ns)
    {
        const uint64_t sleep_ns = remaining - k_spin_margin_ns;
#ifdef _WIN32
        if (!interp.wait_timer)
        {
            interp.wait_timer = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        }
        if (interp.wait_timer)
        {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(sleep_ns / 100ull);
            if (due.QuadPart < 0 &&
                SetWaitableTimerEx(static_cast<HANDLE>(interp.wait_timer), &due, 0, nullptr, nullptr, nullptr, 0))
            {
                WaitForSingleObject(static_cast<HANDLE>(interp.wait_timer), INFINITE);
            }
            else
            {
                SDL_DelayNS(sleep_ns);
            }
        }
        else
        {
            SDL_DelayNS(sleep_ns);
        }
#else
        SDL_DelayPrecise(sleep_ns);
#endif
    }
    while (SDL_GetTicksNS() < target_ns)
        _mm_pause();
}

void XboxGraphics::record_interp_clear(const XboxInterpClearOp& op)
{
    if (!interp_recording_active())
        return;
    auto& rec = *interp.current;
    const uint32_t idx = uint32_t(rec.clears.size());
    rec.clears.push_back(op);
    rec.ops.push_back({XboxInterpOpKind::Clear, idx});
}

void XboxGraphics::record_interp_mirror_begin(const XboxInterpMirrorBeginOp& op)
{
    if (!interp_recording_active())
        return;
    auto& rec = *interp.current;
    const uint32_t idx = uint32_t(rec.mirror_begins.size());
    rec.mirror_begins.push_back(op);
    rec.ops.push_back({XboxInterpOpKind::MirrorBegin, idx});
    rec.mirror_drawn = true;
}

void XboxGraphics::record_interp_mirror_end(const XboxInterpMirrorEndOp& op)
{
    if (!interp_recording_active())
        return;
    auto& rec = *interp.current;
    const uint32_t idx = uint32_t(rec.mirror_ends.size());
    rec.mirror_ends.push_back(op);
    rec.ops.push_back({XboxInterpOpKind::MirrorEnd, idx});
}

void XboxGraphics::record_interp_filter(const XboxInterpFilterOp& op)
{
    if (!interp_recording_active())
        return;
    auto& rec = *interp.current;
    const uint32_t idx = uint32_t(rec.filters.size());
    rec.filters.push_back(op);
    rec.ops.push_back({XboxInterpOpKind::FilterScene, idx});
    rec.recorded_filter_source = op.source;
    rec.recorded_filter_rev = texture_revisions[op.source];
}

void XboxGraphics::record_interp_quad_strip(const XboxInterpQuadStripOp& op, const void* quads_data, uint32_t quad_count)
{
    if (!interp_recording_active())
        return;
    auto& rec = *interp.current;
    XboxInterpQuadStripOp copy = op;
    copy.quad_first = uint32_t(rec.quads.size());
    copy.quad_count = quad_count;
    const size_t old_size = rec.quads.size();
    rec.quads.resize(old_size + quad_count);
    std::memcpy(rec.quads.data() + old_size, quads_data, quad_count * sizeof(XboxInterpQuad));
    const uint32_t idx = uint32_t(rec.quad_strips.size());
    rec.quad_strips.push_back(copy);
    rec.ops.push_back({XboxInterpOpKind::QuadStrip, idx});
}

void XboxGraphics::ensure_interp_display_surface(SDL_GPUTexture* guest_present)
{
    unsigned w = 640 * render_scale, h = 480 * render_scale;
    unsigned scale = render_scale;
    for (size_t i = 0; i < 3; ++i)
    {
        if (surfaces[i] && (surfaces[i] == guest_present || !guest_present))
        {
            scale = target_scale(surfaces[i]);
            const auto ext = surface_extents[i];
            w = ((ext & 4095u) + 1u) * scale;
            h = (((ext >> 12) & 4095u) + 1u) * scale;
            break;
        }
    }
    const SDL_GPUTextureFormat fmt = rgba_target_format;
    if (interp.display_surface && interp.display_width == w && interp.display_height == h && interp.display_format == fmt)
        return;

    struct SurfaceSetup
    {
        XboxGraphics& g;
        unsigned w, h, scale;
        SDL_GPUTextureFormat fmt;
        std::string error;
    } setup{*this, w, h, scale, fmt, {}};

    const auto create_on_main = [](void* data)
    {
        auto& s = *static_cast<SurfaceSetup*>(data);
        auto& g = s.g;
        if (g.interp.display_texture)
        {
            SDL_DestroyTexture(g.interp.display_texture);
            g.interp.display_texture = nullptr;
        }
        if (g.interp.display_surface)
        {
            g.target_scales.erase(g.interp.display_surface);
            g.hdr_surfaces.erase(g.interp.display_surface);
            SDL_ReleaseGPUTexture(g.device, g.interp.display_surface);
            g.interp.display_surface = nullptr;
        }
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = s.fmt;
        desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = s.w;
        desc.height = s.h;
        desc.layer_count_or_depth = 1;
        desc.num_levels = 1;
        desc.sample_count = SDL_GPU_SAMPLECOUNT_1;
        g.interp.display_surface = SDL_CreateGPUTexture(g.device, &desc);
        if (!g.interp.display_surface)
        {
            s.error = SDL_GetError();
            return;
        }
        g.target_scales[g.interp.display_surface] = s.scale;
        if (g.float_scene)
            g.hdr_surfaces.insert(g.interp.display_surface);

        const SDL_PropertiesID props = SDL_CreateProperties();
        if (props &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB) &&
            SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_GPU_TEXTURE_POINTER, g.interp.display_surface) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
                                  g.float_scene ? SDL_PIXELFORMAT_RGBA64_FLOAT : SDL_PIXELFORMAT_BGRA32) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, s.w) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, s.h))
        {
            g.interp.display_texture = SDL_CreateTextureWithProperties(g.renderer, props);
        }
        if (props)
            SDL_DestroyProperties(props);
        if (!g.interp.display_texture || !SDL_SetTextureBlendMode(g.interp.display_texture, SDL_BLENDMODE_NONE))
        {
            s.error = SDL_GetError();
            return;
        }
        g.interp.display_width = s.w;
        g.interp.display_height = s.h;
        g.interp.display_format = s.fmt;
    };

    if (!SDL_RunOnMainThread(create_on_main, &setup, true))
        throw std::runtime_error(SDL_GetError());
    if (!setup.error.empty())
        throw std::runtime_error(setup.error);
}

void XboxGraphics::ensure_interp_depth_surface(SDL_GPUTexture* guest_depth)
{
    unsigned scale = guest_depth ? target_scale(guest_depth) : render_scale;
    const auto ext = surface_extents[3] ? surface_extents[3] : surface_extents[0];
    const unsigned w = ((ext & 4095u) + 1u) * scale;
    const unsigned h = (((ext >> 12) & 4095u) + 1u) * scale;
    const SDL_GPUTextureFormat fmt = display_depth_format;
    if (interp.depth_surface && interp.depth_width == w && interp.depth_height == h && interp.depth_format == fmt)
        return;
    if (interp.depth_surface)
    {
        target_scales.erase(interp.depth_surface);
        SDL_ReleaseGPUTexture(device, interp.depth_surface);
        interp.depth_surface = nullptr;
    }
    SDL_GPUTextureCreateInfo desc{};
    desc.type = SDL_GPU_TEXTURETYPE_2D;
    desc.format = fmt;
    desc.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    desc.width = w;
    desc.height = h;
    desc.layer_count_or_depth = 1;
    desc.num_levels = 1;
    desc.sample_count = SDL_GPU_SAMPLECOUNT_1;
    interp.depth_surface = SDL_CreateGPUTexture(device, &desc);
    if (!interp.depth_surface)
        throw std::runtime_error(SDL_GetError());
    target_scales[interp.depth_surface] = scale;
    interp.depth_width = w;
    interp.depth_height = h;
    interp.depth_format = fmt;
}

SDL_GPUTexture* XboxGraphics::replay_target_for(SDL_GPUTexture* guest_tex, bool is_depth,
                                                SDL_GPUTextureFormat fmt, unsigned w, unsigned h, unsigned scale)
{
    if (!guest_tex)
        return nullptr;
    if (!is_depth)
    {
        for (size_t i = 0; i < 3; ++i)
        {
            if (surfaces[i] == guest_tex)
            {
                ensure_interp_display_surface(guest_tex);
                return interp.display_surface;
            }
        }
    }
    else if (surfaces[3] == guest_tex)
    {
        ensure_interp_depth_surface(guest_tex);
        return interp.depth_surface;
    }

    auto& entry = interp.mirror_targets[guest_tex];
    const unsigned actual_scale = scale ? scale : target_scale(guest_tex);
    unsigned actual_w = w ? (w * actual_scale) : 0u;
    unsigned actual_h = h ? (h * actual_scale) : 0u;
    if (!actual_w || !actual_h)
    {
        // Recover dimensions from offscreen_surfaces key if caller didn't supply them.
        for (const auto& kv : offscreen_surfaces)
        {
            if (kv.second == guest_tex)
            {
                const uint32_t fmt_tag = kv.first[1];
                const uint32_t ext = kv.first[2];
                if (fmt_tag == 5u)
                {
                    actual_w = 1u << ((ext >> 20) & 15u);
                    actual_h = 1u << ((ext >> 24) & 15u);
                }
                else
                {
                    actual_w = ((ext & 0xfffu) + 1u) * actual_scale;
                    actual_h = (((ext >> 12) & 0xfffu) + 1u) * actual_scale;
                }
                break;
            }
        }
        if (!actual_w || !actual_h)
        {
            const auto ext = surface_extents[0];
            actual_w = ((ext & 4095u) + 1u) * actual_scale;
            actual_h = (((ext >> 12) & 4095u) + 1u) * actual_scale;
        }
    }
    const SDL_GPUTextureFormat actual_fmt = fmt != SDL_GPU_TEXTUREFORMAT_INVALID ? fmt
        : (is_depth ? display_depth_format : rgba_target_format);
    if (entry.texture && entry.width == actual_w && entry.height == actual_h &&
        entry.format == actual_fmt && entry.depth == is_depth)
    {
        return entry.texture;
    }
    if (entry.texture)
    {
        target_scales.erase(entry.texture);
        hdr_surfaces.erase(entry.texture);
        SDL_ReleaseGPUTexture(device, entry.texture);
        entry.texture = nullptr;
    }
    SDL_GPUTextureCreateInfo desc{};
    desc.type = SDL_GPU_TEXTURETYPE_2D;
    desc.format = actual_fmt;
    desc.usage = is_depth
        ? (SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)
        : (SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    desc.width = actual_w;
    desc.height = actual_h;
    desc.layer_count_or_depth = 1;
    desc.num_levels = 1;
    desc.sample_count = SDL_GPU_SAMPLECOUNT_1;
    entry.texture = SDL_CreateGPUTexture(device, &desc);
    if (!entry.texture)
        throw std::runtime_error(SDL_GetError());
    entry.format = actual_fmt;
    entry.width = actual_w;
    entry.height = actual_h;
    entry.scale = actual_scale;
    entry.depth = is_depth;
    target_scales[entry.texture] = actual_scale;
    if (!is_depth && float_scene && actual_fmt == rgba_target_format)
        hdr_surfaces.insert(entry.texture);
    return entry.texture;
}

void XboxGraphics::present_interp_display(bool blank, std::ostream& log)
{
    struct Frame
    {
        XboxGraphics& graphics;
        SDL_Texture* texture;
        Uint64 guest_cpu;
        std::ostream& log;
        std::string error;
    } frame{*this, blank ? nullptr : interp.display_texture, sgt::host::FrameStats::cpu_time(), log};

    const auto display = [](void* data)
    {
        auto& f = *static_cast<Frame*>(data);
        auto& g = f.graphics;
        const auto settings_time = SDL_GetTicksNS();
        if (g.interp.next_settings_poll == 0 || settings_time >= g.interp.next_settings_poll)
        {
            g.interp.next_settings_poll = settings_time + 100000000ull;
            g.update_hdr_display();
            sgt::host::poll_graphics_settings(g.renderer);
            g.active_camera_aspect.store(sgt::host::renderer_camera_aspect(g.renderer), std::memory_order_relaxed);
            g.active_speedometer_mph.store(sgt::host::renderer_speedometer_mph(g.renderer), std::memory_order_relaxed);
            g.use_mirror = sgt::host::renderer_graphics_upgrades(g.renderer);
            g.high_quality_fonts = SDL_GetBooleanProperty(SDL_GetRendererProperties(g.renderer), "sgt.high_quality_fonts", true);
            g.anisotropic_filtering = sgt::host::renderer_anisotropic_filtering(g.renderer);
            g.automatic_controller_prompts = sgt::host::renderer_qol(g.renderer, "automatic_controller_prompts");
            g.use_road_paint = sgt::host::renderer_qol(g.renderer, "grounded_road_markings");
            g.use_pbr = sgt::host::renderer_pbr(g.renderer);
            g.use_ibl = sgt::host::renderer_ibl(g.renderer);
            g.use_per_pixel_lighting = sgt::host::renderer_per_pixel_lighting(g.renderer);
            g.use_factory_paints = sgt::host::renderer_factory_paints(g.renderer);
            {
                bool hd_on = sgt::host::renderer_hd_textures(g.renderer);
                if (const char* env_hd = SDL_getenv("SGT_HD_TEXTURES"); env_hd && *env_hd)
                    hd_on = env_hd[0] != '0';
                g.use_hd_textures = hd_on;
            }
            g.use_ssr = sgt::host::renderer_ssr(g.renderer);
            {
                bool rtgi_on = sgt::host::renderer_path_traced_gi(g.renderer);
                if (const char* env_rtgi = SDL_getenv("SGT_PATH_TRACED_GI"); env_rtgi && *env_rtgi)
                    rtgi_on = env_rtgi[0] != '0';
                g.use_rtgi = rtgi_on;
                if (rtgi_on) g.use_ssr = false;
            }
            g.use_shafts = sgt::host::renderer_volumetric_lighting(g.renderer);
            g.use_gtao = sgt::host::renderer_gtao(g.renderer);
            g.use_shadows = sgt::host::renderer_shadows(g.renderer);
            if (g.use_shadows)
                g.shadow_settings = sgt::host::renderer_occlusion_settings(g.renderer);
            if (g.use_gtao)
            {
                const auto props = SDL_GetRendererProperties(g.renderer);
                const sgt::host::OcclusionSettings defaults;
                g.ao_bent_normals = SDL_GetBooleanProperty(props, "sgt.gtao_bent_normals", defaults.gtao_bent_normals);
                g.ao_radius = SDL_GetFloatProperty(props, "sgt.gtao_radius", defaults.gtao_radius);
                g.ao_intensity = SDL_GetFloatProperty(props, "sgt.gtao_intensity", defaults.gtao_intensity);
            }
            g.live_reflections = !g.use_mirror || sgt::host::renderer_dynamic_reflections(g.renderer);
            g.use_projector = !g.use_mirror || sgt::host::renderer_headlight_illumination(g.renderer);
            g.use_track_lighting = sgt::host::renderer_track_lighting(g.renderer);
            g.use_fxaa = sgt::host::renderer_fxaa(g.renderer);
            g.use_tonemap = sgt::host::renderer_gt7_tonemapping(g.renderer);
            g.use_cas = sgt::host::renderer_cas(g.renderer);
            g.use_motion_blur = sgt::host::renderer_motion_blur(g.renderer);
            g.use_dof = sgt::host::renderer_depth_of_field(g.renderer);
            g.use_bloom = sgt::host::renderer_bloom(g.renderer);
            g.use_exposure = sgt::host::renderer_auto_exposure(g.renderer);
            g.update_interpolation_policy(true, &f.log);
        }

        if (f.texture)
        {
            if (!SDL_RenderTexture(g.renderer, f.texture, nullptr, nullptr))
            {
                f.error = SDL_GetError();
                return;
            }
        }
        else if (!SDL_SetRenderDrawColor(g.renderer, 0, 0, 0, 255) || !SDL_RenderClear(g.renderer))
        {
            f.error = SDL_GetError();
            return;
        }
        const XboxQolOverlay qol_ov = g.qol ? g.qol->overlay_snapshot() : XboxQolOverlay{};
        const uint8_t ov_alpha = static_cast<uint8_t>(std::clamp(std::lround(qol_ov.ui_alpha * 255.f), 0l, 255l));
        const std::string_view caption = g.draw_unused_catalog_name ? "Unreleased & unfinished" :
                                         !g.backup_hint.empty() ? std::string_view(g.backup_hint) :
                                         std::string_view(qol_ov.hint);
        if (ov_alpha > 2 && (!caption.empty() || !qol_ov.garage_bar.empty() || qol_ov.comparison.visible || qol_ov.parts_preview.visible || qol_ov.shop_paint.visible))
        {
            SDL_Rect safe{};
            SDL_GetRenderSafeArea(g.renderer, &safe);
            SDL_SetRenderDrawBlendMode(g.renderer, SDL_BLENDMODE_BLEND);
            const auto fill_alpha = [&](uint8_t a) -> uint8_t {
                return static_cast<uint8_t>((unsigned(a) * ov_alpha) / 255u);
            };
            float qol_hint_left = 1e9f;
            if (!caption.empty())
            {
                const bool is_qol_hint = !g.draw_unused_catalog_name && g.backup_hint.empty();
                const float w = float(caption.size() * 8 + 14);
                const float x = is_qol_hint ? (std::max)(float(safe.x) + 12.f, float(safe.x + safe.w) - w - 12.f)
                                            : float(safe.x) + 12.f;
                const float y = is_qol_hint ? float(safe.y) + 15.f : float(safe.y + safe.h) - 28.f;
                if (is_qol_hint) qol_hint_left = x;
                SDL_FRect backing{x, y - 5.f, w, 20.f};
                SDL_SetRenderDrawColor(g.renderer, 12, 16, 24, fill_alpha(215));
                SDL_RenderFillRect(g.renderer, &backing);
                SDL_SetRenderDrawColor(g.renderer, 72, 92, 124, fill_alpha(180));
                SDL_RenderRect(g.renderer, &backing);
                SDL_SetRenderDrawColor(g.renderer, 255, 255, 255, ov_alpha);
                SDL_RenderDebugText(g.renderer, x + 7.f, y, caption.data());
            }
            if (!qol_ov.garage_bar.empty())
            {
                const float x = float(safe.x) + 12.f;
                const float bar_w = float(qol_ov.garage_bar.size() * 8 + 16);
                const float y = (x + bar_w + 8.f > qol_hint_left) ? (float(safe.y) + 36.f) : (float(safe.y) + 12.f);
                SDL_FRect bar{x, y, bar_w, 22.f};
                SDL_SetRenderDrawColor(g.renderer, 12, 16, 24, fill_alpha(220));
                SDL_RenderFillRect(g.renderer, &bar);
                if (qol_ov.garage_favourite)
                    SDL_SetRenderDrawColor(g.renderer, 245, 200, 70, fill_alpha(220));
                else
                    SDL_SetRenderDrawColor(g.renderer, 80, 115, 165, fill_alpha(190));
                SDL_RenderRect(g.renderer, &bar);
                SDL_SetRenderDrawColor(g.renderer, 255, 255, 255, ov_alpha);
                SDL_RenderDebugText(g.renderer, x + 8.f, y + 7.f, qol_ov.garage_bar.c_str());
            }
            if (qol_ov.comparison.visible)
            {
                const auto& cmp = qol_ov.comparison;
                const auto drive_str = [](uint8_t d) -> const char* {
                    switch (d)
                    {
                    case 0: return "FF";
                    case 1: return "FR";
                    case 2: return "MR";
                    case 3: return "4WD";
                    case 4: return "RR";
                    default: return "---";
                    }
                };
                const float w = 276.f, h = 98.f;
                const float x = float(safe.x + safe.w) - w - 14.f;
                const float y = float(safe.y) + 102.f;
                SDL_FRect card{x, y, w, h};
                SDL_SetRenderDrawColor(g.renderer, 12, 16, 24, fill_alpha(220));
                SDL_RenderFillRect(g.renderer, &card);
                SDL_SetRenderDrawColor(g.renderer, 86, 124, 178, fill_alpha(200));
                SDL_RenderRect(g.renderer, &card);
                SDL_SetRenderDrawColor(g.renderer, 160, 198, 255, ov_alpha);
                SDL_RenderDebugText(g.renderer, x + 10.f, y + 8.f, "VS ACTIVE CAR");

                const auto draw_row = [&](float ry, const char* label, const std::string& val, const std::string& delta, int sign) {
                    SDL_SetRenderDrawColor(g.renderer, 190, 200, 215, ov_alpha);
                    SDL_RenderDebugText(g.renderer, x + 10.f, ry, label);
                    SDL_SetRenderDrawColor(g.renderer, 255, 255, 255, ov_alpha);
                    SDL_RenderDebugText(g.renderer, x + 76.f, ry, val.c_str());
                    if (sign > 0) SDL_SetRenderDrawColor(g.renderer, 110, 235, 130, ov_alpha);
                    else if (sign < 0) SDL_SetRenderDrawColor(g.renderer, 245, 110, 110, ov_alpha);
                    else SDL_SetRenderDrawColor(g.renderer, 175, 185, 200, ov_alpha);
                    SDL_RenderDebugText(g.renderer, x + 180.f, ry, delta.c_str());
                };

                const int dp = cmp.shop_power - cmp.active_power;
                const int dt = cmp.shop_torque_tenths - cmp.active_torque_tenths;
                const int dw = cmp.shop_weight - cmp.active_weight;
                const auto fmt_signed = [](int v) -> std::string {
                    if (v > 0) return "+" + std::to_string(v);
                    if (v < 0) return std::to_string(v);
                    return "0";
                };
                const auto fmt_tenths = [](int t, bool force_plus) -> std::string {
                    const int a = std::abs(t);
                    std::string s = std::to_string(a / 10) + "." + std::to_string(a % 10);
                    if (t < 0) return "-" + s;
                    if (force_plus && t > 0) return "+" + s;
                    return s;
                };
                draw_row(y + 26.f, "POWER", std::to_string(cmp.shop_power) + (cmp.is_ps_unit ? " PS" : " HP"),
                         "(" + fmt_signed(dp) + ")", dp > 0 ? 1 : dp < 0 ? -1 : 0);
                draw_row(y + 44.f, "TORQUE", fmt_tenths(cmp.shop_torque_tenths, false) + (cmp.is_lbft_unit ? " lb-ft" : " kgm"),
                         "(" + fmt_tenths(dt, true) + ")", dt > 0 ? 1 : dt < 0 ? -1 : 0);
                draw_row(y + 62.f, "WEIGHT", std::to_string(cmp.shop_weight) + " kg",
                         "(" + fmt_signed(dw) + ")", dw < 0 ? 1 : dw > 0 ? -1 : 0);
                draw_row(y + 80.f, "DRIVE", drive_str(cmp.shop_drive),
                         std::string("vs ") + drive_str(cmp.active_drive), 0);
            }
            if (qol_ov.parts_preview.visible)
            {
                draw_parts_shop_overlay(g.renderer, qol_ov, ov_alpha);
            }
            if (qol_ov.shop_paint.visible)
            {
                sgt::host::draw_shop_paint_overlay(g.renderer, qol_ov, ov_alpha);
            }
        }
        if (g.qol && !g.is_photo_active())
            g.qol->draw_exit();
        if (g.paint_studio)
        {
            g.paint_studio->draw_overlay(g.renderer, g.is_photo_active());
        }
        sgt::host::capture_requested_photo(g.renderer);
        g.configure_frame_generation_for_present(f.texture);
        if (!SDL_RenderPresent(g.renderer))
        {
            f.error = SDL_GetError();
            return;
        }
        g.frame_stats.presented(f.guest_cpu, g.completed_draw_count, g.car_submission_count);
    };

    if (!SDL_RunOnMainThread(display, &frame, true))
        throw std::runtime_error(SDL_GetError());
    if (!frame.error.empty())
        throw std::runtime_error(frame.error);
}

void XboxGraphics::replay_recording(XboxFrameRecording& rec, float t, std::ostream& log,
                                    XboxInterpSnapshotRequest* snapshot)
{
    if (rec.static_cache_generation != static_cache_generation)
        return;

    // Finish any pending guest draw pass before switching into replay mode.
    finish_mirror();
    submit_draws();

    ensure_interp_display_surface(rec.present_surface);

    // Upload dynamic vertex/index buffers once per recording into replay-owned buffers.
    if (!rec.uploaded && (!rec.dynamic_vb.empty() || !rec.dynamic_ib.empty()))
    {
        if (!rec.dynamic_vb.empty())
        {
            const uint32_t need = uint32_t(rec.dynamic_vb.size());
            if (need > interp.replay_vb_capacity)
            {
                if (interp.replay_vb)
                    SDL_ReleaseGPUBuffer(device, interp.replay_vb);
                if (interp.replay_vb_upload)
                    SDL_ReleaseGPUTransferBuffer(device, interp.replay_vb_upload);
                uint32_t cap = 4u * 1024u * 1024u;
                while (cap < need)
                    cap *= 2u;
                SDL_GPUBufferCreateInfo binfo{SDL_GPU_BUFFERUSAGE_VERTEX, cap, 0};
                interp.replay_vb = SDL_CreateGPUBuffer(device, &binfo);
                SDL_GPUTransferBufferCreateInfo tinfo{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, cap, 0};
                interp.replay_vb_upload = SDL_CreateGPUTransferBuffer(device, &tinfo);
                if (!interp.replay_vb || !interp.replay_vb_upload)
                    throw std::runtime_error(SDL_GetError());
                interp.replay_vb_capacity = cap;
            }
            void* dst = SDL_MapGPUTransferBuffer(device, interp.replay_vb_upload, true);
            if (!dst)
                throw std::runtime_error(SDL_GetError());
            std::memcpy(dst, rec.dynamic_vb.data(), need);
            SDL_UnmapGPUTransferBuffer(device, interp.replay_vb_upload);
        }
        if (!rec.dynamic_ib.empty())
        {
            const uint32_t need = uint32_t(rec.dynamic_ib.size() * sizeof(uint16_t));
            if (need > interp.replay_ib_capacity)
            {
                if (interp.replay_ib)
                    SDL_ReleaseGPUBuffer(device, interp.replay_ib);
                if (interp.replay_ib_upload)
                    SDL_ReleaseGPUTransferBuffer(device, interp.replay_ib_upload);
                uint32_t cap = 1u * 1024u * 1024u;
                while (cap < need)
                    cap *= 2u;
                SDL_GPUBufferCreateInfo binfo{SDL_GPU_BUFFERUSAGE_INDEX, cap, 0};
                interp.replay_ib = SDL_CreateGPUBuffer(device, &binfo);
                SDL_GPUTransferBufferCreateInfo tinfo{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, cap, 0};
                interp.replay_ib_upload = SDL_CreateGPUTransferBuffer(device, &tinfo);
                if (!interp.replay_ib || !interp.replay_ib_upload)
                    throw std::runtime_error(SDL_GetError());
                interp.replay_ib_capacity = cap;
            }
            void* dst = SDL_MapGPUTransferBuffer(device, interp.replay_ib_upload, true);
            if (!dst)
                throw std::runtime_error(SDL_GetError());
            std::memcpy(dst, rec.dynamic_ib.data(), need);
            SDL_UnmapGPUTransferBuffer(device, interp.replay_ib_upload);
        }

        auto* cmd = draw_commands();
        auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
        if (!copy_pass)
            throw std::runtime_error(SDL_GetError());
        if (!rec.dynamic_vb.empty())
        {
            SDL_GPUTransferBufferLocation src{interp.replay_vb_upload, 0};
            SDL_GPUBufferRegion dst{interp.replay_vb, 0, uint32_t(rec.dynamic_vb.size())};
            SDL_UploadToGPUBuffer(copy_pass, &src, &dst, true);
        }
        if (!rec.dynamic_ib.empty())
        {
            SDL_GPUTransferBufferLocation src{interp.replay_ib_upload, 0};
            SDL_GPUBufferRegion dst{interp.replay_ib, 0, uint32_t(rec.dynamic_ib.size() * sizeof(uint16_t))};
            SDL_UploadToGPUBuffer(copy_pass, &src, &dst, true);
        }
        SDL_EndGPUCopyPass(copy_pass);
        rec.uploaded = true;
    }

    // RAII save/restore of live Guest Frame N+1 state so replay is 100% isolated.
    struct ReplayStateGuard
    {
        XboxGraphics& g;
        uint64_t saved_guest_frame;
        RaceCamera saved_curr_cam, saved_prev_cam;
        std::array<float, 16> saved_inv_view, saved_curr_vp980, saved_prev_vp980, saved_prev_clip;
        bool saved_cam_cont, saved_cam_moved, saved_curr_vp980_valid, saved_prev_vp980_valid;
        XboxStageLighting saved_stage_lighting;
        FrameHeadlights saved_headlights, saved_frame_headlights;
        std::vector<ShadowCasterDraw> saved_shadow_casters;
        SDL_GPUTexture* saved_shadow_casters_target;
        std::array<RadialBlurWheel, 64> saved_wheel_hubs;
        std::map<SDL_GPUTexture*, SceneDepth> saved_scene_depths;
        SDL_GPUTexture* saved_filtered_source;
        SDL_GPUTexture* saved_filtered_output;
        uint64_t saved_filtered_rev, saved_filtered_frame;
        unsigned saved_filtered_w, saved_filtered_h;
        SDL_Rect saved_frame_mirror_view, saved_mirror_view, saved_clear_rect;
        SDL_GPUTexture* saved_color_target;
        SDL_GPUTexture* saved_depth_target;
        SDL_GPUTexture* saved_cached_color_target;
        unsigned saved_cached_color_scale;
        bool saved_cached_color_scene, saved_cached_color_depth_ready;
        SDL_GPUTextureFormat saved_color_format, saved_depth_format;
        uint32_t saved_clear_color, saved_clear_zstencil;
        SDL_GPUTexture* saved_baseline_source;
        SDL_GPUTexture* saved_baseline_depth;
        SDL_GPUTexture* saved_pbr_spec_source;
        SDL_GPUTexture* saved_pbr_spec_depth;
        SDL_GPUTexture* saved_ssr_surface_source;
        SDL_GPUTexture* saved_ssr_surface_depth;
        SDL_GPUTexture* saved_velocity_source;
        SDL_GPUTexture* saved_velocity_depth;
        std::array<float, 2> saved_curr_jitter, saved_curr_jitter_ndc, saved_prev_jitter_ndc;
        uint64_t saved_jitter_frame;
        float saved_blur_scale;
        bool saved_exposure_cut_pending;
        bool saved_mirror_active;
        SDL_GPUTexture* saved_mirror_dest;
        SDL_GPUTexture* saved_mirror_dest_depth;
        SDL_GPUTexture* saved_dlss_scene_color;
        SDL_GPUTexture* saved_dlss_scene_depth;
        unsigned saved_dlss_guest_w, saved_dlss_guest_h, saved_dlss_scene_w, saved_dlss_scene_h;

        explicit ReplayStateGuard(XboxGraphics& graphics)
            : g(graphics),
              saved_guest_frame(graphics.guest_frame),
              saved_curr_cam(graphics.current_camera),
              saved_prev_cam(graphics.previous_camera),
              saved_inv_view(graphics.current_inv_view),
              saved_curr_vp980(graphics.current_vp980),
              saved_prev_vp980(graphics.previous_vp980),
              saved_prev_clip(graphics.previous_clip),
              saved_cam_cont(graphics.camera_continuous),
              saved_cam_moved(graphics.camera_moved),
              saved_curr_vp980_valid(graphics.current_vp980_valid),
              saved_prev_vp980_valid(graphics.previous_vp980_valid),
              saved_stage_lighting(graphics.stage_lighting),
              saved_headlights(graphics.sampled_headlights),
              saved_frame_headlights(graphics.frame_headlights),
              saved_shadow_casters(std::move(graphics.shadow_casters)),
              saved_shadow_casters_target(graphics.shadow_casters_target),
              saved_wheel_hubs(graphics.frame_wheel_hubs),
              saved_scene_depths(std::move(graphics.scene_depths)),
              saved_filtered_source(graphics.filtered_scene_source),
              saved_filtered_output(graphics.filtered_scene_output),
              saved_filtered_rev(graphics.filtered_scene_revision),
              saved_filtered_frame(graphics.filtered_scene_frame),
              saved_filtered_w(graphics.filtered_scene_width),
              saved_filtered_h(graphics.filtered_scene_height),
              saved_frame_mirror_view(graphics.frame_mirror_view),
              saved_mirror_view(graphics.mirror_view),
              saved_clear_rect(graphics.clear_rect),
              saved_color_target(graphics.color_target),
              saved_depth_target(graphics.depth_target),
              saved_cached_color_target(graphics.cached_color_target),
              saved_cached_color_scale(graphics.cached_color_target_scale),
              saved_cached_color_scene(graphics.cached_color_target_scene),
              saved_cached_color_depth_ready(graphics.cached_color_target_depth_ready),
              saved_color_format(graphics.color_format),
              saved_depth_format(graphics.depth_format),
              saved_clear_color(graphics.clear_color),
              saved_clear_zstencil(graphics.clear_zstencil),
              saved_baseline_source(graphics.baseline_source),
              saved_baseline_depth(graphics.baseline_depth),
              saved_pbr_spec_source(graphics.pbr_spec_source),
              saved_pbr_spec_depth(graphics.pbr_spec_depth),
              saved_ssr_surface_source(graphics.ssr_surface_source),
              saved_ssr_surface_depth(graphics.ssr_surface_depth),
              saved_velocity_source(graphics.velocity_source),
              saved_velocity_depth(graphics.velocity_depth),
              saved_curr_jitter(graphics.current_jitter),
              saved_curr_jitter_ndc(graphics.current_jitter_ndc),
              saved_prev_jitter_ndc(graphics.previous_jitter_ndc),
              saved_jitter_frame(graphics.jitter_frame),
              saved_blur_scale(graphics.interp_blur_scale),
              saved_exposure_cut_pending(graphics.exposure_cut_pending),
              saved_mirror_active(graphics.mirror_active),
              saved_mirror_dest(graphics.mirror_destination),
              saved_mirror_dest_depth(graphics.mirror_destination_depth),
              saved_dlss_scene_color(graphics.active_dlss_scene_color),
              saved_dlss_scene_depth(graphics.active_dlss_scene_depth),
              saved_dlss_guest_w(graphics.active_dlss_guest_w),
              saved_dlss_guest_h(graphics.active_dlss_guest_h),
              saved_dlss_scene_w(graphics.active_dlss_scene_w),
              saved_dlss_scene_h(graphics.active_dlss_scene_h)
        {
            g.interp.replaying = true;
            g.active_dlss_scene_color = nullptr;
            g.active_dlss_scene_depth = nullptr;
            g.active_dlss_guest_w = g.active_dlss_guest_h = 0;
            g.active_dlss_scene_w = g.active_dlss_scene_h = 0;
            g.shadow_casters.clear();
            g.frame_wheel_hubs = {};
            g.scene_depths.clear();
            g.filtered_scene_source = nullptr;
            g.filtered_scene_output = nullptr;
            g.baseline_source = g.baseline_depth = nullptr;
            g.pbr_spec_source = g.pbr_spec_depth = nullptr;
            g.ssr_surface_source = g.ssr_surface_depth = nullptr;
            g.velocity_source = g.velocity_depth = nullptr;
            g.cached_color_target = nullptr;
            g.cached_color_target_depth_ready = false;
            g.mirror_active = false;
        }

        ~ReplayStateGuard()
        {
            g.finish_mirror();
            g.submit_draws();
            g.guest_frame = saved_guest_frame;
            g.current_camera = saved_curr_cam;
            g.previous_camera = saved_prev_cam;
            g.current_inv_view = saved_inv_view;
            g.current_vp980 = saved_curr_vp980;
            g.previous_vp980 = saved_prev_vp980;
            g.previous_clip = saved_prev_clip;
            g.camera_continuous = saved_cam_cont;
            g.camera_moved = saved_cam_moved;
            g.current_vp980_valid = saved_curr_vp980_valid;
            g.previous_vp980_valid = saved_prev_vp980_valid;
            g.stage_lighting = saved_stage_lighting;
            g.sampled_headlights = saved_headlights;
            g.frame_headlights = saved_frame_headlights;
            g.shadow_casters = std::move(saved_shadow_casters);
            g.shadow_casters_target = saved_shadow_casters_target;
            g.frame_wheel_hubs = saved_wheel_hubs;
            g.scene_depths = std::move(saved_scene_depths);
            g.filtered_scene_source = saved_filtered_source;
            g.filtered_scene_output = saved_filtered_output;
            g.filtered_scene_revision = saved_filtered_rev;
            g.filtered_scene_frame = saved_filtered_frame;
            g.filtered_scene_width = saved_filtered_w;
            g.filtered_scene_height = saved_filtered_h;
            g.frame_mirror_view = saved_frame_mirror_view;
            g.mirror_view = saved_mirror_view;
            g.clear_rect = saved_clear_rect;
            g.color_target = saved_color_target;
            g.depth_target = saved_depth_target;
            g.cached_color_target = saved_cached_color_target;
            g.cached_color_target_scale = saved_cached_color_scale;
            g.cached_color_target_scene = saved_cached_color_scene;
            g.cached_color_target_depth_ready = saved_cached_color_depth_ready;
            g.color_format = saved_color_format;
            g.depth_format = saved_depth_format;
            g.clear_color = saved_clear_color;
            g.clear_zstencil = saved_clear_zstencil;
            g.baseline_source = saved_baseline_source;
            g.baseline_depth = saved_baseline_depth;
            g.pbr_spec_source = saved_pbr_spec_source;
            g.pbr_spec_depth = saved_pbr_spec_depth;
            g.ssr_surface_source = saved_ssr_surface_source;
            g.ssr_surface_depth = saved_ssr_surface_depth;
            g.velocity_source = saved_velocity_source;
            g.velocity_depth = saved_velocity_depth;
            g.current_jitter = saved_curr_jitter;
            g.current_jitter_ndc = saved_curr_jitter_ndc;
            g.previous_jitter_ndc = saved_prev_jitter_ndc;
            g.jitter_frame = saved_jitter_frame;
            g.interp_blur_scale = saved_blur_scale;
            g.exposure_cut_pending = saved_exposure_cut_pending;
            g.mirror_active = saved_mirror_active;
            g.mirror_destination = saved_mirror_dest;
            g.mirror_destination_depth = saved_mirror_dest_depth;
            g.active_dlss_scene_color = saved_dlss_scene_color;
            g.active_dlss_scene_depth = saved_dlss_scene_depth;
            g.active_dlss_guest_w = saved_dlss_guest_w;
            g.active_dlss_guest_h = saved_dlss_guest_h;
            g.active_dlss_scene_w = saved_dlss_scene_w;
            g.active_dlss_scene_h = saved_dlss_scene_h;
            g.interp.replaying = false;
            g.interp.snapshot_replaying = false;
            g.interp.replay_guest_frame = 0;
        }
    } guard(*this);

    interp.snapshot_replaying = (snapshot != nullptr);
    interp.replay_guest_frame = rec.guest_frame;
    const uint64_t render_frame = snapshot
        ? ((1ull << 62) | (++interp.snapshot_counter))
        : (++interp.render_frame_counter);
    guest_frame = render_frame;

    // 1. Compute rigidly interpolated camera V(t), inv(V(t)), P(t), P980(t).
    const bool photo_active = interp.photo_active && photo_mode != nullptr;
    const sgt::host::PhotoRenderState photo_state = photo_active ? photo_mode->render_state() : sgt::host::PhotoRenderState{};
    const bool photo_cam = photo_active && photo_state.camera_modified && !rec.photo_guest_cam_applied;
    const bool photo_hide_hud = photo_active && photo_state.hide_game_hud;
    interp.photo_grade_applied = false;
    const auto saved_car_worlds = curr_car_worlds;
    if (photo_active)
    {
        for (size_t i = 0; i < curr_car_worlds.size(); ++i)
        {
            if (rec.curr_car_worlds[i].valid)
            {
                curr_car_worlds[i].valid = true;
                curr_car_worlds[i].world = rec.curr_car_worlds[i].world;
            }
            else if (interp.photo_saved_car_worlds[i].valid)
            {
                curr_car_worlds[i].valid = true;
                curr_car_worlds[i].world = interp.photo_saved_car_worlds[i].world;
            }
            else
            {
                curr_car_worlds[i].valid = false;
            }
        }
    }

    const bool have_cam = rec.curr_camera.valid;
    const bool can_interp_cam = have_cam && rec.prev_camera.valid && rec.camera_continuous;
    XMMATRIX curr_view_m = XMMatrixIdentity();
    XMMATRIX curr_inv_view_m = XMMatrixIdentity();
    XMMATRIX prev_view_m = XMMatrixIdentity();
    XMMATRIX prev_inv_view_m = XMMatrixIdentity();
    XMMATRIX interp_view_m = XMMatrixIdentity();
    XMMATRIX interp_inv_view_m = XMMatrixIdentity();
    XMMATRIX interp_proj_m = XMMatrixIdentity();
    XMMATRIX interp_proj980_m = XMMatrixIdentity();
    XMMATRIX cam_delta_m = XMMatrixIdentity();
    std::array<float, 16> interp_view_arr{};
    std::array<float, 16> interp_inv_view_arr{};
    std::array<float, 16> interp_proj_arr{};
    std::array<float, 16> interp_proj980_arr{};
    std::array<float, 16> cam_delta_arr{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};

    if (have_cam)
    {
        curr_view_m = load_row_matrix(rec.curr_camera.view);
        curr_inv_view_m = XMMatrixInverse(nullptr, curr_view_m);
        if (!matrix_finite(curr_inv_view_m))
            curr_inv_view_m = XMMatrixIdentity();
        interp_view_m = curr_view_m;
        interp_inv_view_m = curr_inv_view_m;
        interp_proj_arr = rec.curr_camera.projection;
        interp_proj980_arr = rec.curr_camera.proj980;

        if (photo_cam)
        {
            interp_view_m = load_row_matrix(photo_state.view);
            interp_inv_view_m = load_row_matrix(photo_state.inv_view);
            interp_proj_arr = photo_state.projection;
            interp_proj980_arr = photo_state.proj980;
        }
        else if (can_interp_cam && t < 0.9999f)
        {
            prev_view_m = load_row_matrix(rec.prev_camera.view);
            prev_inv_view_m = XMMatrixInverse(nullptr, prev_view_m);
            if (matrix_finite(prev_inv_view_m))
            {
                bool ok = false;
                const XMMATRIX cam_world_t = interpolate_rigid_row(prev_inv_view_m, curr_inv_view_m, t, &ok);
                if (ok)
                {
                    const XMMATRIX inv_cw = XMMatrixInverse(nullptr, cam_world_t);
                    if (matrix_finite(inv_cw))
                    {
                        interp_inv_view_m = cam_world_t;
                        interp_view_m = inv_cw;
                    }
                }
            }
            for (size_t i = 0; i < 16; ++i)
            {
                interp_proj_arr[i] = rec.prev_camera.projection[i] + (rec.curr_camera.projection[i] - rec.prev_camera.projection[i]) * t;
                interp_proj980_arr[i] = rec.prev_camera.proj980[i] + (rec.curr_camera.proj980[i] - rec.prev_camera.proj980[i]) * t;
            }
        }
        else if (can_interp_cam)
        {
            prev_view_m = load_row_matrix(rec.prev_camera.view);
            prev_inv_view_m = XMMatrixInverse(nullptr, prev_view_m);
            if (!matrix_finite(prev_inv_view_m))
                prev_inv_view_m = curr_inv_view_m;
        }

        interp_view_arr = store_row_matrix(interp_view_m);
        interp_inv_view_arr = store_row_matrix(interp_inv_view_m);
        interp_proj_m = load_row_matrix(interp_proj_arr);
        interp_proj980_m = load_row_matrix(interp_proj980_arr);
        cam_delta_m = curr_inv_view_m * interp_view_m;
        if (matrix_finite(cam_delta_m))
            cam_delta_arr = store_row_matrix(cam_delta_m);

        current_camera.view = interp_view_arr;
        current_camera.view_det = matrix_det3(current_camera.view);
        current_camera.projection = interp_proj_arr;
        current_camera.proj980 = interp_proj980_arr;
        current_camera.actor = rec.curr_camera.actor;
        current_camera.mode = rec.curr_camera.mode;
        current_camera.slot = rec.curr_camera.slot;
        current_camera.width = rec.curr_camera.width;
        current_camera.height = rec.curr_camera.height;
        current_camera.tick_rate = rec.curr_camera.tick_rate;
        current_camera.valid = true;
        current_inv_view = interp_inv_view_arr;

        const XMMATRIX curr_vp980_m = interp_view_m * interp_proj980_m;
        if (matrix_finite(curr_vp980_m))
        {
            current_vp980 = store_row_matrix(curr_vp980_m);
            current_vp980_valid = true;
        }

        // Compute exact sub-frame previous_clip from the previous PRESENTED sub-frame camera to V(t)/P(t).
        const auto proj_for_depth = [&](const std::array<float, 16>& p) {
            auto out = p;
            if (display_reversed_depth())
            {
                out[2]  = float(double(p[3])  - double(p[2]));
                out[6]  = float(double(p[7])  - double(p[6]));
                out[10] = float(double(p[11]) - double(p[10]));
                out[14] = float(double(p[15]) - double(p[14]));
            }
            return load_row_matrix(out);
        };

        bool sub_cont = interp.has_last_rendered_cam &&
            ((rec.guest_frame == interp.last_rendered_guest_frame) ||
             (rec.guest_frame == interp.last_rendered_guest_frame + 1 && rec.camera_continuous));
        if (!sub_cont && interp.has_last_rendered_cam && rec.guest_frame > interp.last_rendered_guest_frame)
        {
            const auto& a = interp.last_rendered_proj;
            const auto& b = interp_proj_arr;
            const bool proj_ok = a[11] == b[11] && a[15] == b[15] && a[0] * b[0] > 0.f && a[5] * b[5] > 0.f &&
                std::fabs(a[0] - b[0]) / (std::max)(std::fabs(a[0]), std::fabs(b[0])) <= 0.25f &&
                std::fabs(a[5] - b[5]) / (std::max)(std::fabs(a[5]), std::fabs(b[5])) <= 0.25f &&
                std::fabs(a[10] - b[10]) <= 0.05f && std::fabs(a[14] - b[14]) <= 0.1f &&
                std::fabs(a[8] - b[8]) <= 0.1f && std::fabs(a[9] - b[9]) <= 0.1f;
            if (proj_ok)
            {
                const XMMATRIX v_check = interp_inv_view_m * load_row_matrix(interp.last_rendered_view);
                if (matrix_finite(v_check) &&
                    XMVectorGetX(XMVector3Length(v_check.r[3])) <= 10.f &&
                    XMVectorGetZ(v_check.r[2]) >= 0.9f)
                {
                    sub_cont = true;
                }
            }
        }
        if (photo_active)
        {
            previous_clip = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            previous_jitter_ndc = {};
            camera_continuous = false;
            camera_moved = false;
        }
        else if (sub_cont)
        {
            const XMMATRIX last_view_m = load_row_matrix(interp.last_rendered_view);
            const XMMATRIX v_to_old = interp_inv_view_m * last_view_m;
            const XMMATRIX p_curr = proj_for_depth(interp_proj_arr);
            const XMMATRIX p_old = proj_for_depth(interp.last_rendered_proj);
            const XMMATRIX xform = XMMatrixInverse(nullptr, p_curr) * v_to_old * p_old;
            if (matrix_finite(xform))
            {
                previous_clip = store_row_matrix(xform);
                previous_camera = current_camera;
                previous_camera.view = interp.last_rendered_view;
                previous_camera.view_det = matrix_det3(previous_camera.view);
                previous_camera.projection = interp.last_rendered_proj;
                previous_camera.proj980 = interp.last_rendered_proj980;
                previous_camera.valid = true;
                previous_jitter_ndc = interp.last_rendered_jitter_ndc;
                camera_continuous = true;
                camera_moved = !array_nearly_equal(interp.last_rendered_view, interp_view_arr, 1e-6f) ||
                               !array_nearly_equal(interp.last_rendered_proj, interp_proj_arr, 1e-6f);
            }
            else
            {
                previous_clip = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
                previous_jitter_ndc = {};
                camera_continuous = false;
                camera_moved = false;
            }
        }
        else
        {
            previous_clip = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            previous_jitter_ndc = {};
            camera_continuous = false;
            camera_moved = false;
        }
    }
    else
    {
        current_camera.valid = false;
        previous_jitter_ndc = {};
        camera_continuous = false;
        camera_moved = false;
    }

    // 2. Compute physical motion-blur shutter scaling for sub-frame velocity delta.
    const uint64_t game_time_ns = rec.time_ns > rec.length_ns
        ? (rec.time_ns - rec.length_ns + uint64_t(double(rec.length_ns) * double(t)))
        : rec.time_ns;
    interp_blur_scale = 1.0f;
    if (interp.last_rendered_game_time_ns > 0 && game_time_ns > interp.last_rendered_game_time_ns)
    {
        const uint64_t sub_dt = game_time_ns - interp.last_rendered_game_time_ns;
        if (sub_dt > 0 && sub_dt < rec.length_ns * 2ull)
        {
            interp_blur_scale = std::clamp(float(double(rec.length_ns) / double(sub_dt)), 0.5f, 8.0f);
        }
    }

    // 3. Advance temporal upscaler Halton jitter once per presented sub-frame.
    bool apply_jitter = false;
    bool dlss_scene_active = false;
    bool dlss_depth_rendered = false;
    SDL_GPUTexture* dlss_guest_color = nullptr;
    SDL_GPUTexture* dlss_guest_depth = nullptr;
    unsigned dlss_guest_w = 0, dlss_guest_h = 0;
    unsigned dlss_full_w = 0, dlss_full_h = 0;
    unsigned dlss_rw = 0, dlss_rh = 0;
    if (!snapshot && !photo_active && have_cam && use_mirror && temporal_provider != "off")
    {
        const unsigned target_w = unsigned(rec.curr_camera.width) * render_scale;
        const unsigned target_h = unsigned(rec.curr_camera.height) * render_scale;
        if (target_w && target_h && ensure_temporal(target_w, target_h, log))
        {
            if (temporal_frame + 1 != render_frame || !camera_continuous)
                temporal->reset();
            current_jitter = temporal->jitter();
            current_jitter_ndc = {
                2.f * current_jitter[0] / float(temporal->render_width()),
                -2.f * current_jitter[1] / float(temporal->render_height())};
            jitter_frame = render_frame;
            apply_jitter = temporal->active();
        }
    }
    // Render the 3D scene and its auxiliary MRTs directly at the temporal upscaler's
    // render resolution (e.g. 1067x960 for DLSS Ultra Performance) instead of 5x native.
    // The HUD still composites afterward at full native display resolution.
    if (apply_jitter && !check_geometry && rec.filters.size() == 1 &&
        rec.filters[0].has_depth && !rec.filters[0].parked &&
        rec.filters[0].source && rec.filters[0].depth_texture &&
        rec.filters[0].source != rec.present_surface)
    {
        const unsigned gw = rec.filters[0].width;
        const unsigned gh = rec.filters[0].height;
        const unsigned fw = gw * render_scale;
        const unsigned fh = gh * render_scale;
        const unsigned rw = unsigned(temporal->render_width());
        const unsigned rh = unsigned(temporal->render_height());
        if (gw && gh && rw && rh && (rw < fw || rh < fh))
        {
            if (!interp.dlss_scene_color || !interp.dlss_scene_depth ||
                interp.dlss_scene_w != rw || interp.dlss_scene_h != rh ||
                interp.dlss_color_format != rgba_target_format ||
                interp.dlss_depth_format != display_depth_format)
            {
                if (interp.dlss_scene_color)
                {
                    target_scales.erase(interp.dlss_scene_color);
                    hdr_surfaces.erase(interp.dlss_scene_color);
                    SDL_ReleaseGPUTexture(device, interp.dlss_scene_color);
                    interp.dlss_scene_color = nullptr;
                }
                if (interp.dlss_scene_depth)
                {
                    target_scales.erase(interp.dlss_scene_depth);
                    SDL_ReleaseGPUTexture(device, interp.dlss_scene_depth);
                    interp.dlss_scene_depth = nullptr;
                }
                SDL_GPUTextureCreateInfo cdesc{};
                cdesc.type = SDL_GPU_TEXTURETYPE_2D;
                cdesc.format = rgba_target_format;
                cdesc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                cdesc.width = rw;
                cdesc.height = rh;
                cdesc.layer_count_or_depth = cdesc.num_levels = 1;
                interp.dlss_scene_color = SDL_CreateGPUTexture(device, &cdesc);
                if (!interp.dlss_scene_color)
                    throw std::runtime_error(SDL_GetError());
                SDL_GPUTextureCreateInfo ddesc{};
                ddesc.type = SDL_GPU_TEXTURETYPE_2D;
                ddesc.format = display_depth_format;
                ddesc.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                ddesc.width = rw;
                ddesc.height = rh;
                ddesc.layer_count_or_depth = ddesc.num_levels = 1;
                interp.dlss_scene_depth = SDL_CreateGPUTexture(device, &ddesc);
                if (!interp.dlss_scene_depth)
                    throw std::runtime_error(SDL_GetError());
                interp.dlss_scene_w = rw;
                interp.dlss_scene_h = rh;
                interp.dlss_color_format = rgba_target_format;
                interp.dlss_depth_format = display_depth_format;
            }
            target_scales[interp.dlss_scene_color] = render_scale;
            target_scales[interp.dlss_scene_depth] = render_scale;
            if (hdr_output)
                hdr_surfaces.insert(interp.dlss_scene_color);
            else
                hdr_surfaces.erase(interp.dlss_scene_color);
            dlss_scene_active = true;
            dlss_depth_rendered = true;
            dlss_guest_color = rec.filters[0].source;
            dlss_guest_depth = rec.filters[0].depth_texture;
            dlss_guest_w = gw;
            dlss_guest_h = gh;
            dlss_full_w = fw;
            dlss_full_h = fh;
            dlss_rw = rw;
            dlss_rh = rh;
            active_dlss_scene_color = interp.dlss_scene_color;
            active_dlss_scene_depth = interp.dlss_scene_depth;
            active_dlss_guest_w = gw;
            active_dlss_guest_h = gh;
            active_dlss_scene_w = rw;
            active_dlss_scene_h = rh;
        }
    }
    const auto scale_dlss_rect = [&](SDL_Rect r) -> SDL_Rect {
        if (!dlss_full_w || !dlss_full_h || !dlss_rw || !dlss_rh)
            return r;
        const double sx = double(dlss_rw) / double(dlss_full_w);
        const double sy = double(dlss_rh) / double(dlss_full_h);
        const int x0 = std::clamp(int(std::floor(double(r.x) * sx)), 0, int(dlss_rw));
        const int y0 = std::clamp(int(std::floor(double(r.y) * sy)), 0, int(dlss_rh));
        const int x1 = std::clamp(int(std::ceil(double(r.x + r.w) * sx)), x0, int(dlss_rw));
        const int y1 = std::clamp(int(std::ceil(double(r.y + r.h) * sy)), y0, int(dlss_rh));
        return {x0, y0, x1 - x0, y1 - y0};
    };

    // 4. Re-transform stage lighting and headlights for V(t).
    stage_lighting = rec.stage_lighting;
    if (have_cam && stage_lighting.valid)
    {
        stage_lighting.sun_eye_dir = transform_dir_row(stage_lighting.sun_world_dir, interp_view_arr);
        stage_lighting.view_right_eye = transform_dir_row({1.0f, 0.0f, 0.0f}, interp_view_arr);
        stage_lighting.view_up_eye = transform_dir_row({0.0f, 1.0f, 0.0f}, interp_view_arr);
        stage_lighting.view_fwd_eye = transform_dir_row({0.0f, 0.0f, 1.0f}, interp_view_arr);
        upload_stage_lighting(false);
    }

    sampled_headlights = {};
    if (rec.curr_headlights.active && have_cam)
    {
        sampled_headlights.active = true;
        sampled_headlights.has_shadows = rec.curr_headlights.has_shadows;
        sampled_headlights.beam_scale = rec.curr_headlights.beam_scale;
        sampled_headlights.count = rec.curr_headlights.count;
        for (unsigned i = 0; i < rec.curr_headlights.count && i < sampled_headlights.lamps.size(); ++i)
        {
            const auto& c = rec.curr_headlights.lamps[i];
            auto& out = sampled_headlights.lamps[i];
            out.car_slot = c.car_slot;
            out.half_sep = c.half_sep;
            out.intensity = c.intensity;

            // Convert curr eye-space headlight to world space.
            const auto c_w_pos = transform_point_row(c.eye, store_row_matrix(curr_inv_view_m));
            const auto c_w_fwd = transform_dir_row(c.forward, store_row_matrix(curr_inv_view_m));
            const auto c_w_rgt = transform_dir_row(c.right, store_row_matrix(curr_inv_view_m));
            const auto c_w_up  = transform_dir_row(c.up, store_row_matrix(curr_inv_view_m));

            std::array<float, 3> w_pos = c_w_pos;
            std::array<float, 3> w_fwd = c_w_fwd;
            std::array<float, 3> w_rgt = c_w_rgt;
            std::array<float, 3> w_up  = c_w_up;

            if (can_interp_cam && rec.prev_headlights.active && t < 0.9999f)
            {
                for (unsigned j = 0; j < rec.prev_headlights.count; ++j)
                {
                    if (rec.prev_headlights.lamps[j].car_slot == c.car_slot)
                    {
                        const auto& p = rec.prev_headlights.lamps[j];
                        const auto p_inv = store_row_matrix(prev_inv_view_m);
                        const auto p_w_pos = transform_point_row(p.eye, p_inv);
                        const auto p_w_fwd = transform_dir_row(p.forward, p_inv);
                        const auto p_w_rgt = transform_dir_row(p.right, p_inv);
                        const auto p_w_up  = transform_dir_row(p.up, p_inv);
                        for (int k = 0; k < 3; ++k)
                        {
                            w_pos[k] = p_w_pos[k] + (c_w_pos[k] - p_w_pos[k]) * t;
                            w_fwd[k] = p_w_fwd[k] + (c_w_fwd[k] - p_w_fwd[k]) * t;
                            w_rgt[k] = p_w_rgt[k] + (c_w_rgt[k] - p_w_rgt[k]) * t;
                            w_up[k]  = p_w_up[k]  + (c_w_up[k]  - p_w_up[k])  * t;
                        }
                        break;
                    }
                }
            }
            out.eye = transform_point_row(w_pos, interp_view_arr);
            out.forward = transform_dir_row(w_fwd, interp_view_arr);
            out.right = transform_dir_row(w_rgt, interp_view_arr);
            out.up = transform_dir_row(w_up, interp_view_arr);
        }
    }

    // 5. Pre-interpolate car rigid world transforms once for all car meshes + shadow casters.
    std::array<XMMATRIX, 16> car_world_t{};
    std::array<XMMATRIX, 16> car_world_curr_inv{};
    std::array<bool, 16> car_world_valid{};
    for (size_t i = 0; i < 16; ++i)
    {
        if (rec.curr_car_worlds[i].valid)
        {
            const XMMATRIX cw_curr = load_row_matrix(rec.curr_car_worlds[i].world);
            const XMMATRIX cw_inv = XMMatrixInverse(nullptr, cw_curr);
            if (matrix_finite(cw_inv))
            {
                car_world_curr_inv[i] = cw_inv;
                if (rec.prev_car_worlds[i].valid && t < 0.9999f)
                {
                    const XMMATRIX cw_prev = load_row_matrix(rec.prev_car_worlds[i].world);
                    car_world_t[i] = interpolate_rigid_row(cw_prev, cw_curr, t);
                }
                else
                {
                    car_world_t[i] = cw_curr;
                }
                car_world_valid[i] = true;
            }
        }
    }

    // 6. Prepare shadow casters with interpolated model_view matrices.
    shadow_casters.clear();
    shadow_casters.reserve(rec.shadow_casters.size());
    for (const auto& sc : rec.shadow_casters)
    {
        ShadowCasterDraw out{};
        out.vb = sc.dynamic_vb ? interp.replay_vb : sc.static_vb;
        out.vb_offset = sc.vb_offset;
        out.vb_stride = sc.vb_stride;
        out.uv_offset = sc.uv_offset;
        out.vb_generation = 0;
        out.static_generation = sc.static_generation;
        out.ib = sc.dynamic_ib ? interp.replay_ib : sc.static_ib;
        out.ib_generation = 0;
        out.count = sc.count;
        out.first_index = sc.first_index;
        out.first_vertex = sc.first_vertex;
        out.indexed = sc.indexed;
        out.strip = sc.strip;
        out.is_car = sc.is_car;
        out.is_player_car = sc.is_player_car;
        out.car_owner = sc.car_owner;
        out.has_bounds = sc.has_bounds;
        out.alpha_tested = sc.alpha_tested;
        out.alpha_ref = sc.alpha_ref;
        out.alpha_compare = sc.alpha_compare;
        out.alpha_texture = sc.alpha_texture;
        out.alpha_sampler = sc.alpha_sampler;
        out.local_min = sc.local_min;
        out.local_max = sc.local_max;
        out.model_view = sc.curr_mv;

        if (have_cam && (photo_cam || (can_interp_cam && t < 0.9999f)))
        {
            const XMMATRIX mv_curr_r = nv2a_to_row(sc.curr_mv);
            XMMATRIX mv_t = mv_curr_r;
            bool did_interp = false;
            if (photo_cam || sc.is_static_world)
            {
                mv_t = mv_curr_r * cam_delta_m;
                did_interp = matrix_finite(mv_t);
            }
            else if (sc.has_prev_mv)
            {
                const XMMATRIX w_curr = mv_curr_r * curr_inv_view_m;
                const XMMATRIX w_prev = nv2a_to_row(sc.prev_mv) * prev_inv_view_m;
                if (matrix_finite(w_curr) && matrix_finite(w_prev))
                {
                    const XMMATRIX w_t = interpolate_rigid_row(w_prev, w_curr, t, &did_interp);
                    if (did_interp)
                    {
                        mv_t = w_t * interp_view_m;
                        did_interp = matrix_finite(mv_t);
                    }
                }
            }
            if (!did_interp && sc.is_car && sc.car_owner < 16 && car_world_valid[sc.car_owner])
            {
                const XMMATRIX local_in_car = mv_curr_r * curr_inv_view_m * car_world_curr_inv[sc.car_owner];
                mv_t = local_in_car * car_world_t[sc.car_owner] * interp_view_m;
                did_interp = matrix_finite(mv_t);
            }
            if (!did_interp)
            {
                mv_t = mv_curr_r * cam_delta_m;
                did_interp = matrix_finite(mv_t);
            }
            if (did_interp)
                out.model_view = row_to_nv2a(mv_t);
        }
        shadow_casters.push_back(out);
    }

    // 6b. Prepare dynamic RTGI BLAS geometry (cars + showroom/garage meshes) with sub-frame rigid interpolation.
    // The upload consumes the mesh synchronously. Borrow the recording until a
    // moving chunk actually needs a different pose, leaving the live frame alone.
    const auto* replay_mesh = &rec.rt_dynamic_mesh;
    auto& posed = interp.replay_rt_mesh;
    // The GPU transforms whole ranges, so a new pose only replaces matrices.
    auto& ranges = rec.rt_dynamic_mesh.ranges;
    const bool pose_ranges = !ranges.empty() && ranges.size() == rec.rt_dynamic_chunks.size();
    if (pose_ranges)
        for (size_t i = 0; i < ranges.size(); ++i) ranges[i].world = rec.rt_dynamic_chunks[i].world;
    if (have_cam && can_interp_cam && t < 0.9999f && !photo_cam && !rec.rt_dynamic_chunks.empty() &&
        (pose_ranges || ranges.empty()))
    {
        for (size_t chunk_index = 0; chunk_index < rec.rt_dynamic_chunks.size(); ++chunk_index)
        {
            const auto& ch = rec.rt_dynamic_chunks[chunk_index];
            if (ch.is_static_world) continue;
            XMMATRIX delta_w = XMMatrixIdentity();
            bool has_delta = false;
            if (ch.has_prev_mv)
            {
                const XMMATRIX w_curr = nv2a_to_row(ch.curr_mv) * curr_inv_view_m;
                const XMMATRIX w_prev = nv2a_to_row(ch.prev_mv) * prev_inv_view_m;
                if (matrix_finite(w_curr) && matrix_finite(w_prev))
                {
                    bool ok = false;
                    const XMMATRIX w_t = interpolate_rigid_row(w_prev, w_curr, t, &ok);
                    if (ok)
                    {
                        const XMMATRIX w_curr_inv = XMMatrixInverse(nullptr, w_curr);
                        if (matrix_finite(w_curr_inv))
                        {
                            delta_w = w_curr_inv * w_t;
                            has_delta = matrix_finite(delta_w);
                        }
                    }
                }
            }
            if (!has_delta && ch.is_car && ch.car_owner < 16 && car_world_valid[ch.car_owner])
            {
                delta_w = car_world_curr_inv[ch.car_owner] * car_world_t[ch.car_owner];
                has_delta = matrix_finite(delta_w);
            }
            if (!has_delta) continue;
            if (pose_ranges)
            {
                XMFLOAT4X4 world(ch.world.data());
                XMStoreFloat4x4(&world, XMLoadFloat4x4(&world) * delta_w);
                std::memcpy(ranges[chunk_index].world.data(), &world, sizeof(world));
                continue;
            }
            if (replay_mesh != &posed)
            {
                posed = rec.rt_dynamic_mesh;
                replay_mesh = &posed;
            }
            XMFLOAT4X4 dm{};
            XMStoreFloat4x4(&dm, delta_w);
            const float* d = &dm._11;
            const uint32_t v_end = (std::min)(ch.first_vert + ch.vert_count, uint32_t(posed.positions.size()));
            for (uint32_t vi = ch.first_vert; vi < v_end; ++vi)
            {
                const auto p = posed.positions[vi];
                posed.positions[vi] = {
                    p[0] * d[0] + p[1] * d[4] + p[2] * d[8] + d[12],
                    p[0] * d[1] + p[1] * d[5] + p[2] * d[9] + d[13],
                    p[0] * d[2] + p[1] * d[6] + p[2] * d[10] + d[14]};
            }
            const uint32_t t_end = (std::min)(ch.first_tri + ch.tri_count, uint32_t(posed.tri_attrs.size()));
            for (uint32_t ti = ch.first_tri; ti < t_end; ++ti)
            {
                auto& attr = posed.tri_attrs[ti];
                const float nx = attr.nx * d[0] + attr.ny * d[4] + attr.nz * d[8];
                const float ny = attr.nx * d[1] + attr.ny * d[5] + attr.nz * d[9];
                const float nz = attr.nx * d[2] + attr.ny * d[6] + attr.nz * d[10];
                // Rigid poses rotate normals. The ray hit shader normalizes them.
                if (nx * nx + ny * ny + nz * nz > 1e-10f)
                {
                    attr.nx = nx;
                    attr.ny = ny;
                    attr.nz = nz;
                }
            }
        }
    }

    // Track per-draw previous sub-frame UV rows for exact sub-frame motion vectors.
    const bool same_rec = (interp.last_subframe_recording_frame == rec.guest_frame &&
                           interp.last_subframe_valid.size() == rec.draws.size());
    static thread_local std::vector<std::array<float, 4>> next_uv0;
    static thread_local std::vector<std::array<float, 4>> next_uv1;
    static thread_local std::vector<std::array<float, 4>> next_w;
    static thread_local std::vector<std::array<float, 16>> next_mv;
    static thread_local std::vector<uint8_t> next_valid;
    next_uv0.resize(rec.draws.size());
    next_uv1.resize(rec.draws.size());
    next_w.resize(rec.draws.size());
    next_mv.resize(rec.draws.size());
    next_valid.assign(rec.draws.size(), 0);

    // Track which guest offscreen textures have been written during this replay so samplers remap cleanly.
    // Typically only 2-6 textures are written per frame; a flat inline table avoids per-draw hash lookups.
    struct FlatTargetMap
    {
        std::array<std::pair<SDL_GPUTexture*, SDL_GPUTexture*>, 16> entries{};
        size_t count = 0;
        std::unordered_map<SDL_GPUTexture*, SDL_GPUTexture*> overflow;

        void set(SDL_GPUTexture* key, SDL_GPUTexture* val)
        {
            for (size_t i = 0; i < count; ++i)
            {
                if (entries[i].first == key)
                {
                    entries[i].second = val;
                    return;
                }
            }
            if (count < entries.size())
                entries[count++] = {key, val};
            else
                overflow[key] = val;
        }

        SDL_GPUTexture* find(SDL_GPUTexture* key) const
        {
            for (size_t i = 0; i < count; ++i)
            {
                if (entries[i].first == key)
                    return entries[i].second;
            }
            if (!overflow.empty())
            {
                const auto it = overflow.find(key);
                if (it != overflow.end())
                    return it->second;
            }
            return nullptr;
        }
    } written_target_map;
    SDL_GPUTexture* cached_op_color = nullptr;
    SDL_GPUTexture* cached_r_color = nullptr;
    SDL_GPUTextureFormat cached_op_color_fmt = SDL_GPU_TEXTUREFORMAT_INVALID;
    unsigned cached_op_color_scale = 0;
    SDL_GPUTexture* cached_op_depth = nullptr;
    SDL_GPUTexture* cached_r_depth = nullptr;
    unsigned cached_op_depth_scale = 0;
    bool aux_baseline_cleared = false;
    bool aux_pbr_spec_cleared = false;
    bool aux_velocity_cleared = false;
    bool aux_ssr_cleared = false;
    bool copied_ghost_depth = false;
    SDL_GPUTexture* active_filtered_source = nullptr;
    SDL_GPUViewport replay_viewport{};
    bool replay_has_viewport = false;
    bool replay_has_scissor = false;
    bool replay_has_blend = false;
    SDL_GPUBuffer* replay_bound_vb = nullptr;
    uint32_t replay_bound_vb_offset = UINT32_MAX;
    SDL_GPUBuffer* replay_bound_ib = nullptr;
    bool replay_table_bound = false;
    std::array<SDL_GPUTextureSamplerBinding, 16> replay_table_samplers{};
    bool replay_table_samplers_valid = false;
    // Per-subframe caches: consecutive car/track sub-meshes share identical MV/comp & light blocks.
    bool replay_xform_cache_valid = false;
    std::array<float, 16> cached_curr_mv{}, cached_curr_comp{}, cached_prev_mv{};
    bool cached_is_static = false, cached_has_prev_mv = false, cached_rev_z = false;
    uint32_t cached_car_owner = 0;
    std::array<float, 16> cached_interp_mv{}, cached_interp_comp{}, cached_interp_raw_comp{}, cached_inv_mv{};
    bool cached_mv_changed = false, cached_has_inv_mv = false;

    bool replay_light_cache_valid = false;
    uint32_t cached_light_offset = 0, cached_light_count = 0, cached_light_base = 0;
    bool cached_light_mv_changed = false;

    const auto reset_replay_pass_bindings = [&]() {
        mesh_pipeline = nullptr;
        mesh_sampler_count = 0;
        replay_has_viewport = false;
        replay_has_scissor = false;
        replay_has_blend = false;
        replay_bound_vb = nullptr;
        replay_bound_vb_offset = UINT32_MAX;
        replay_bound_ib = nullptr;
        replay_table_bound = false;
        replay_table_samplers_valid = false;
        mesh_texture_slots_bound = false;
        mesh_draw_table_mode = 0;
        replay_light_cache_valid = false;
    };

    // 7. Execute recorded ops in exact original order.
    const auto pack_clear_zstencil = [&](float clear_depth, uint8_t stencil) -> uint32_t {
        // Compute in double and clamp to the 24-bit/16-bit max so 1.0f * 16777215.f + 0.5f
        // never rounds to 16777216.0f (0x01000000) in float32 and overflows << 8 to 0.
        const double z_orig = double(std::clamp(reversed_depth() ? (1.0f - clear_depth) : clear_depth, 0.f, 1.f));
        if (depth_format == SDL_GPU_TEXTUREFORMAT_D16_UNORM)
            return (std::min)(0xFFFFu, uint32_t(z_orig * 65535.0 + 0.5));
        const uint32_t z24 = (std::min)(0x00FFFFFFu, uint32_t(z_orig * 16777215.0 + 0.5));
        return (z24 << 8) | stencil;
    };
    const XMMATRIX curr_proj980_m = have_cam ? load_row_matrix(rec.curr_camera.proj980) : XMMatrixIdentity();
    static thread_local std::vector<uint8_t> vc_scratch;
    if (vc_scratch.capacity() < 4096) vc_scratch.reserve(4096);
    for (const auto& op_ref : rec.ops)
    {
        switch (op_ref.kind)
        {
        case XboxInterpOpKind::Clear:
        {
            const auto& op = rec.clears[op_ref.index];
            if (photo_hide_hud && op.is_mirror)
            {
                break;
            }
            finish_mirror();
            submit_draws();
            const bool clear_dlss_color = dlss_scene_active && op.color_target == dlss_guest_color;
            const bool clear_dlss_depth = dlss_scene_active && op.depth_target == dlss_guest_depth &&
                (!op.color_target || op.color_target == dlss_guest_color);
            SDL_GPUTexture* r_color = clear_dlss_color ? interp.dlss_scene_color
                : replay_target_for(op.color_target, false, op.color_format, 0, 0, 0);
            SDL_GPUTexture* r_depth = clear_dlss_depth ? interp.dlss_scene_depth
                : replay_target_for(op.depth_target, true, op.depth_format, 0, 0, 0);
            if (op.color_target && r_color)
                written_target_map.set(op.color_target, r_color);
            if (op.depth_target && r_depth && !clear_dlss_depth)
                written_target_map.set(op.depth_target, r_depth);

            if (op.clears_scene)
            {
                aux_baseline_cleared = false;
                aux_pbr_spec_cleared = false;
                aux_velocity_cleared = false;
                aux_ssr_cleared = false;
                baseline_source = baseline_depth = nullptr;
                pbr_spec_source = pbr_spec_depth = nullptr;
                ssr_surface_source = ssr_surface_depth = nullptr;
                velocity_source = velocity_depth = nullptr;
            }

            if (op.partial)
            {
                color_target = r_color;
                depth_target = r_depth;
                color_format = op.color_format;
                depth_format = op.depth_format;
                clear_rect = op.clear_rect;
                const uint32_t r = uint32_t(std::clamp(op.clear_color.r, 0.f, 1.f) * 255.f + 0.5f);
                const uint32_t gr = uint32_t(std::clamp(op.clear_color.g, 0.f, 1.f) * 255.f + 0.5f);
                const uint32_t b = uint32_t(std::clamp(op.clear_color.b, 0.f, 1.f) * 255.f + 0.5f);
                const uint32_t a = uint32_t(std::clamp(op.clear_color.a, 0.f, 1.f) * 255.f + 0.5f);
                clear_color = (a << 24) | (r << 16) | (gr << 8) | b;
                clear_zstencil = pack_clear_zstencil(op.clear_depth, op.clear_stencil);
                clear_region(op.mask, 0);
            }
            else
            {
                const uint32_t channels = op.mask & 0xf0u;
                SDL_GPUColorTargetInfo color_info{};
                if (channels && r_color)
                {
                    color_info.texture = r_color;
                    color_info.load_op = SDL_GPU_LOADOP_CLEAR;
                    color_info.store_op = SDL_GPU_STOREOP_STORE;
                    color_info.clear_color = op.clear_color;
                }
                SDL_GPUDepthStencilTargetInfo depth_info{};
                if ((op.mask & 3u) && r_depth)
                {
                    depth_info.texture = r_depth;
                    depth_info.load_op = (op.mask & 1u) ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                    depth_info.stencil_load_op = (op.mask & 2u) ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                    depth_info.store_op = depth_info.stencil_store_op = SDL_GPU_STOREOP_STORE;
                    depth_info.clear_depth = op.clear_depth;
                    depth_info.clear_stencil = op.clear_stencil;
                }
                if (color_info.texture || depth_info.texture)
                {
                    auto* cmd = draw_commands();
                    auto* pass = SDL_BeginGPURenderPass(cmd, color_info.texture ? &color_info : nullptr,
                                                        color_info.texture ? 1u : 0u,
                                                        depth_info.texture ? &depth_info : nullptr);
                    if (!pass)
                        throw std::runtime_error(SDL_GetError());
                    SDL_EndGPURenderPass(pass);
                }
            }
            break;
        }

        case XboxInterpOpKind::MirrorBegin:
        {
            if (photo_hide_hud)
            {
                break;
            }
            const auto& op = rec.mirror_begins[op_ref.index];
            submit_draws();
            const bool mirror_dlss = dlss_scene_active && op.dest_color == dlss_guest_color;
            color_target = mirror_dlss ? interp.dlss_scene_color
                : replay_target_for(op.dest_color, false, op.color_format, 0, 0, 0);
            depth_target = (mirror_dlss && op.dest_depth == dlss_guest_depth) ? interp.dlss_scene_depth
                : replay_target_for(op.dest_depth, true, op.depth_format, 0, 0, 0);
            color_format = op.color_format;
            depth_format = op.depth_format;
            mirror_view = op.mirror_view;
            frame_mirror_view = op.mirror_view;
            const uint32_t r = uint32_t(std::clamp(op.clear_color.r, 0.f, 1.f) * 255.f + 0.5f);
            const uint32_t gr = uint32_t(std::clamp(op.clear_color.g, 0.f, 1.f) * 255.f + 0.5f);
            const uint32_t b = uint32_t(std::clamp(op.clear_color.b, 0.f, 1.f) * 255.f + 0.5f);
            const uint32_t a = uint32_t(std::clamp(op.clear_color.a, 0.f, 1.f) * 255.f + 0.5f);
            clear_color = (a << 24) | (r << 16) | (gr << 8) | b;
            clear_zstencil = pack_clear_zstencil(op.clear_depth, op.clear_stencil);
            begin_mirror(op.mask);
            break;
        }

        case XboxInterpOpKind::MirrorEnd:
        {
            if (photo_hide_hud)
            {
                break;
            }
            submit_draws();
            finish_mirror();
            break;
        }

        case XboxInterpOpKind::Draw:
        {
            const uint32_t draw_idx = op_ref.index;
            const auto& op = rec.draws[draw_idx];
            if (photo_hide_hud && (op.is_mirror || op.is_hud))
            {
                break;
            }

            SDL_GPUTexture* r_color = nullptr;
            const bool draw_dlss_scaled = dlss_scene_active && !op.is_mirror &&
                (op.color_target == dlss_guest_color || op.is_ghost_target);
            if (op.is_mirror)
            {
                r_color = mirror_color;
            }
            else if (draw_dlss_scaled)
            {
                // The ghost is composited before upscaling, at the scene's render resolution.
                r_color = op.is_ghost_target
                    ? replay_target_for(op.color_target, false, op.color_format, dlss_rw, dlss_rh, 1)
                    : interp.dlss_scene_color;
                written_target_map.set(op.color_target, r_color);
            }
            else if (op.color_target == cached_op_color && op.color_format == cached_op_color_fmt && op.target_scale == cached_op_color_scale)
            {
                r_color = cached_r_color;
            }
            else
            {
                r_color = replay_target_for(op.color_target, false, op.color_format, 0, 0, op.target_scale);
                cached_op_color = op.color_target;
                cached_op_color_fmt = op.color_format;
                cached_op_color_scale = op.target_scale;
                cached_r_color = r_color;
                if (op.color_target && r_color)
                    written_target_map.set(op.color_target, r_color);
            }
            SDL_GPUTexture* r_depth = nullptr;
            if (op.is_mirror)
            {
                r_depth = mirror_depth;
            }
            else if (draw_dlss_scaled && op.depth_target == dlss_guest_depth)
            {
                r_depth = interp.dlss_scene_depth;
            }
            else if (op.depth_target == cached_op_depth && op.target_scale == cached_op_depth_scale)
            {
                r_depth = cached_r_depth;
            }
            else
            {
                r_depth = replay_target_for(op.depth_target, true, display_depth_format, 0, 0, op.target_scale);
                cached_op_depth = op.depth_target;
                cached_op_depth_scale = op.target_scale;
                cached_r_depth = r_depth;
                if (op.depth_target && r_depth)
                    written_target_map.set(op.depth_target, r_depth);
            }
            if (op.is_mirror)
                mirror_drew = true;

            // Ensure auxiliary MRT targets exist if needed.
            const SDL_Rect draw_bounds = draw_dlss_scaled ? scale_dlss_rect(op.bounds) : op.bounds;
            const SDL_Rect draw_scissor = draw_dlss_scaled ? scale_dlss_rect(op.scissor) : op.scissor;
            const unsigned rt_w = draw_dlss_scaled ? dlss_rw : unsigned(op.bounds.w);
            const unsigned rt_h = draw_dlss_scaled ? dlss_rh : unsigned(op.bounds.h);
            if (op.is_ghost_target && op.is_3d && use_mirror && r_depth)
            {
                if (!copied_ghost_depth)
                {
                    copy_ghost_depth(r_depth, rt_w, rt_h);
                    copied_ghost_depth = true;
                }
                r_depth = ghost_depth.texture;
            }
            bool need_clear_baseline = false, need_clear_pbr_spec = false, need_clear_velocity = false, need_clear_ssr = false;
            SDL_GPUTexture* secondary_target = nullptr;
            SDL_GPUTexture* velocity_target = nullptr;
            SDL_GPUTexture* ssr_target = nullptr;

            if (op.capture_baseline)
            {
                if (!race_baseline || baseline_width != rt_w || baseline_height != rt_h)
                {
                    if (race_baseline)
                        SDL_ReleaseGPUTexture(device, race_baseline);
                    SDL_GPUTextureCreateInfo d{};
                    d.type = SDL_GPU_TEXTURETYPE_2D;
                    d.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
                    d.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                    d.width = rt_w;
                    d.height = rt_h;
                    d.layer_count_or_depth = d.num_levels = 1;
                    race_baseline = SDL_CreateGPUTexture(device, &d);
                    baseline_width = rt_w;
                    baseline_height = rt_h;
                }
                secondary_target = race_baseline;
                need_clear_baseline = !aux_baseline_cleared;
                aux_baseline_cleared = true;
                baseline_source = r_color;
                baseline_depth = r_depth;
            }
            else if (op.capture_pbr_spec)
            {
                if (!pbr_spec_target || pbr_spec_width != rt_w || pbr_spec_height != rt_h)
                {
                    if (pbr_spec_target)
                        SDL_ReleaseGPUTexture(device, pbr_spec_target);
                    SDL_GPUTextureCreateInfo d{};
                    d.type = SDL_GPU_TEXTURETYPE_2D;
                    d.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                    d.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                    d.width = rt_w;
                    d.height = rt_h;
                    d.layer_count_or_depth = d.num_levels = 1;
                    pbr_spec_target = SDL_CreateGPUTexture(device, &d);
                    pbr_spec_width = rt_w;
                    pbr_spec_height = rt_h;
                }
                secondary_target = pbr_spec_target;
                need_clear_pbr_spec = !aux_pbr_spec_cleared;
                aux_pbr_spec_cleared = true;
                pbr_spec_source = r_color;
                pbr_spec_depth = r_depth;
            }
            if (op.capture_velocity)
            {
                if (!scene_velocity || velocity_width != rt_w || velocity_height != rt_h)
                {
                    if (scene_velocity)
                        SDL_ReleaseGPUTexture(device, scene_velocity);
                    SDL_GPUTextureCreateInfo d{};
                    d.type = SDL_GPU_TEXTURETYPE_2D;
                    d.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                    d.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                    d.width = rt_w;
                    d.height = rt_h;
                    d.layer_count_or_depth = d.num_levels = 1;
                    scene_velocity = SDL_CreateGPUTexture(device, &d);
                    velocity_width = rt_w;
                    velocity_height = rt_h;
                }
                velocity_target = scene_velocity;
                need_clear_velocity = !aux_velocity_cleared;
                aux_velocity_cleared = true;
                velocity_source = r_color;
                velocity_depth = r_depth;
            }
            if (op.capture_ssr_surface)
            {
                if (!ssr_surface_target || ssr_surface_width != rt_w || ssr_surface_height != rt_h)
                {
                    if (ssr_surface_target)
                        SDL_ReleaseGPUTexture(device, ssr_surface_target);
                    SDL_GPUTextureCreateInfo d{};
                    d.type = SDL_GPU_TEXTURETYPE_2D;
                    d.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                    d.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                    d.width = rt_w;
                    d.height = rt_h;
                    d.layer_count_or_depth = d.num_levels = 1;
                    ssr_surface_target = SDL_CreateGPUTexture(device, &d);
                    ssr_surface_width = rt_w;
                    ssr_surface_height = rt_h;
                }
                ssr_target = ssr_surface_target;
                need_clear_ssr = !aux_ssr_cleared;
                aux_ssr_cleared = true;
                ssr_surface_source = r_color;
                ssr_surface_depth = r_depth;
            }

            // Remap samplers (filtered scene, feedback copy, or written offscreen targets).
            std::array<SDL_GPUTextureSamplerBinding, 4> samplers = op.samplers;
            bool need_fb_copy = op.feedback_copy;
            SDL_GPUTexture* fb_dst_tex = nullptr;
            SDL_GPUTexture* fb_src_tex = op.feedback_source
                ? ((dlss_scene_active && op.feedback_source == dlss_guest_color) ? interp.dlss_scene_color
                   : replay_target_for(op.feedback_source, false, op.color_format, 0, 0, op.target_scale))
                : r_color;
            const unsigned fb_w = (dlss_scene_active && fb_src_tex == interp.dlss_scene_color) ? dlss_rw : op.feedback_width;
            const unsigned fb_h = (dlss_scene_active && fb_src_tex == interp.dlss_scene_color) ? dlss_rh : op.feedback_height;
            for (unsigned s = 0; s < op.sampler_count; ++s)
            {
                if ((op.filtered_sampler_mask & (1u << s)) && filtered_scene_output &&
                    active_filtered_source == op.samplers[s].texture)
                {
                    samplers[s].texture = filtered_scene_output;
                    if (op.feedback_sampler_mask & (1u << s))
                        need_fb_copy = false;
                }
                else if (op.feedback_sampler_mask & (1u << s))
                {
                    auto& copy = feedback_copies[{fb_w, fb_h, uint32_t(op.color_format)}];
                    if (!copy)
                    {
                        SDL_GPUTextureCreateInfo d{};
                        d.type = SDL_GPU_TEXTURETYPE_2D;
                        d.format = op.color_format;
                        d.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
                        d.width = fb_w;
                        d.height = fb_h;
                        d.layer_count_or_depth = d.num_levels = 1;
                        copy = SDL_CreateGPUTexture(device, &d);
                        if (!copy)
                            throw std::runtime_error(SDL_GetError());
                    }
                    samplers[s].texture = copy;
                    fb_dst_tex = copy;
                }
                else
                {
                    if (SDL_GPUTexture* remapped = written_target_map.find(samplers[s].texture))
                        samplers[s].texture = remapped;
                }
            }

            const bool clear_sec = op.capture_baseline ? need_clear_baseline
                : (op.capture_pbr_spec ? need_clear_pbr_spec : false);
            if (limit_hud != op.additive_hud || (limit_hud && !SDL_RectsEqual(&hud_area, &op.hud_bounds)) ||
                mesh_color != r_color || mesh_depth != r_depth || clear_sec || need_clear_velocity || need_clear_ssr ||
                mesh_baseline != secondary_target || mesh_velocity != velocity_target || mesh_ssr_surface != ssr_target ||
                need_fb_copy)
            {
                end_mesh_pass();
            }

            auto* command = pending_draws ? pending_draws : draw_commands();
            if (need_fb_copy && fb_src_tex && fb_dst_tex)
            {
                auto* copy_pass = SDL_BeginGPUCopyPass(command);
                if (!copy_pass)
                    throw std::runtime_error(SDL_GetError());
                SDL_GPUTextureLocation from{}, to{};
                from.texture = fb_src_tex;
                to.texture = fb_dst_tex;
                SDL_CopyGPUTextureToTexture(copy_pass, &from, &to, fb_w, fb_h, 1, false);
                SDL_EndGPUCopyPass(copy_pass);
            }

            if (!mesh_pass)
            {
                if (op.additive_hud)
                    remember_hud_background(command, r_color, op.hud_bounds);
                SDL_GPUColorTargetInfo targets[4]{};
                targets[0].texture = r_color;
                targets[0].load_op = SDL_GPU_LOADOP_LOAD;
                targets[0].store_op = SDL_GPU_STOREOP_STORE;
                unsigned num_targets = 1;
                if (op.capture_baseline)
                {
                    if (secondary_target)
                    {
                        targets[num_targets].texture = secondary_target;
                        targets[num_targets].load_op = clear_sec ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                        targets[num_targets].clear_color.a = -1.f;
                        targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                        ++num_targets;
                    }
                    if (velocity_target)
                    {
                        targets[num_targets].texture = velocity_target;
                        targets[num_targets].load_op = need_clear_velocity ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                        targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                        ++num_targets;
                    }
                }
                else
                {
                    if (velocity_target)
                    {
                        targets[num_targets].texture = velocity_target;
                        targets[num_targets].load_op = need_clear_velocity ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                        targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                        ++num_targets;
                    }
                    if (secondary_target)
                    {
                        targets[num_targets].texture = secondary_target;
                        targets[num_targets].load_op = clear_sec ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                        targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                        ++num_targets;
                    }
                    if (ssr_target)
                    {
                        targets[num_targets].texture = ssr_target;
                        targets[num_targets].load_op = need_clear_ssr ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                        targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                        ++num_targets;
                    }
                }
                SDL_GPUDepthStencilTargetInfo depth_info{};
                if (r_depth)
                {
                    depth_info.texture = r_depth;
                    depth_info.load_op = depth_info.stencil_load_op = SDL_GPU_LOADOP_LOAD;
                    depth_info.store_op = depth_info.stencil_store_op = SDL_GPU_STOREOP_STORE;
                }
                mesh_pass = SDL_BeginGPURenderPass(command, targets, num_targets, r_depth ? &depth_info : nullptr);
                if (!mesh_pass)
                    throw std::runtime_error(SDL_GetError());
                mesh_color = r_color;
                mesh_depth = r_depth;
                mesh_baseline = secondary_target;
                mesh_velocity = velocity_target;
                mesh_ssr_surface = ssr_target;
                limit_hud = op.additive_hud;
                hud_area = op.hud_bounds;
                reset_replay_pass_bindings();
            }

            // Compute interpolated MV(t), comp(t), invMV(t), and sub-frame velocity rows for 3D draws.
            std::array<float, 16> interp_mv = op.curr_mv;
            std::array<float, 16> interp_comp = op.curr_comp;
            std::array<float, 16> interp_raw_comp = op.curr_comp;
            bool mv_changed = false;
            bool have_cached_inv_mv = false;

            if (op.is_3d && have_cam)
            {
                if (photo_cam || (can_interp_cam && t < 0.9999f))
                {
                    if (replay_xform_cache_valid &&
                        cached_is_static == op.is_static_world &&
                        cached_has_prev_mv == op.has_prev_mv &&
                        cached_rev_z == op.rev_z &&
                        cached_car_owner == op.car_owner &&
                        cached_curr_mv == op.curr_mv &&
                        cached_curr_comp == op.curr_comp &&
                        (!op.has_prev_mv || cached_prev_mv == op.prev_mv))
                    {
                        interp_mv = cached_interp_mv;
                        interp_comp = cached_interp_comp;
                        interp_raw_comp = cached_interp_raw_comp;
                        mv_changed = cached_mv_changed;
                        have_cached_inv_mv = cached_has_inv_mv;
                    }
                    else
                    {
                    const XMMATRIX mv_curr_r = nv2a_to_row(op.curr_mv);
                    XMMATRIX mv_t = mv_curr_r;
                    bool did_interp = false;
                    if (photo_cam || op.is_static_world)
                    {
                        mv_t = mv_curr_r * cam_delta_m;
                        did_interp = matrix_finite(mv_t);
                    }
                    else if (op.has_prev_mv)
                    {
                        const XMMATRIX w_curr = mv_curr_r * curr_inv_view_m;
                        const XMMATRIX w_prev = nv2a_to_row(op.prev_mv) * prev_inv_view_m;
                        if (matrix_finite(w_curr) && matrix_finite(w_prev))
                        {
                            const XMMATRIX w_t = interpolate_rigid_row(w_prev, w_curr, t, &did_interp);
                            if (did_interp)
                            {
                                mv_t = w_t * interp_view_m;
                                did_interp = matrix_finite(mv_t);
                            }
                        }
                    }
                    if (!did_interp && op.is_car && op.car_owner < 16 && car_world_valid[op.car_owner])
                    {
                        const XMMATRIX local_in_car = mv_curr_r * curr_inv_view_m * car_world_curr_inv[op.car_owner];
                        mv_t = local_in_car * car_world_t[op.car_owner] * interp_view_m;
                        did_interp = matrix_finite(mv_t);
                    }
                    if (!did_interp)
                    {
                        mv_t = mv_curr_r * cam_delta_m;
                        did_interp = matrix_finite(mv_t);
                    }

                    if (did_interp)
                    {
                        // Verify whether this draw uses the standard camera proj980 or a custom projection
                        // (e.g. skybox / custom near-far / showroom overlay) so t < 1 and t = 1 are seamless.
                        // Cached once per recording since mv_curr, curr_comp, and curr_proj980 are invariant across sub-frames.
                        bool matches_proj980;
                        if (op.proj980_match >= 0)
                        {
                            matches_proj980 = op.proj980_match != 0;
                        }
                        else
                        {
                            const auto expected_curr_comp = row_to_nv2a(mv_curr_r * curr_proj980_m);
                            matches_proj980 = true;
                            for (unsigned row : {0u, 1u, 3u})
                            {
                                for (unsigned k = 0; k < 4u; ++k)
                                {
                                    const float a = expected_curr_comp[row * 4u + k];
                                    const float b = op.curr_comp[row * 4u + k];
                                    const float tol = 0.005f * (std::max)(1.0f, (std::max)(std::fabs(a), std::fabs(b)));
                                    if (std::fabs(a - b) > tol)
                                    {
                                        matches_proj980 = false;
                                        break;
                                    }
                                }
                                if (!matches_proj980) break;
                            }
                            op.proj980_match = matches_proj980 ? 1 : 0;
                        }

                        if (matches_proj980)
                        {
                            interp_mv = row_to_nv2a(mv_t);
                            const XMMATRIX comp_m = mv_t * interp_proj980_m;
                            if (matrix_finite(comp_m))
                            {
                                interp_raw_comp = row_to_nv2a(comp_m);
                                interp_comp = interp_raw_comp;
                                if (op.rev_z)
                                {
                                    const double dscale = double(op.depth_scale);
                                    if (op.has_proj_z)
                                    {
                                        const double a_rev = double(op.proj_m11) - double(op.proj_m10);
                                        const double b_rev = -double(op.proj_m14);
                                        double w_num = 0.0, w_den = 0.0;
                                        for (unsigned k = 0; k < 4; ++k)
                                        {
                                            const double base_w = double(op.proj_m11) * double(interp_mv[8 + k]);
                                            w_num += double(interp_raw_comp[12 + k]) * base_w;
                                            w_den += base_w * base_w;
                                        }
                                        const double w_est = (w_den > 1e-12) ? (w_num / w_den) : 0.0;
                                        const double w_scale = (w_est > 1e-6 && std::isfinite(w_est)) ? w_est : double(op.proj_w_scale);
                                        for (unsigned k = 0; k < 4; ++k)
                                        {
                                            interp_comp[8 + k] = float(w_scale * (a_rev * double(interp_mv[8 + k]) +
                                                                                  b_rev * double(interp_mv[12 + k])) * dscale);
                                        }
                                    }
                                    else
                                    {
                                        for (unsigned k = 0; k < 4; ++k)
                                        {
                                            interp_comp[8 + k] = float(double(interp_raw_comp[12 + k]) * dscale -
                                                                       double(interp_raw_comp[8 + k]));
                                        }
                                    }
                                }
                                mv_changed = true;
                            }
                        }
                        else
                        {
                            const XMMATRIX mv_curr_inv = XMMatrixInverse(nullptr, mv_curr_r);
                            if (matrix_finite(mv_curr_inv))
                            {
                                const XMMATRIX fov_m = photo_cam
                                    ? XMMatrixScaling(photo_state.fov_scale, photo_state.fov_scale, 1.0f)
                                    : XMMatrixIdentity();
                                const XMMATRIX delta_mv = mv_t * fov_m * mv_curr_inv;
                                const XMMATRIX comp_m = delta_mv * nv2a_to_row(op.curr_comp);
                                if (matrix_finite(comp_m))
                                {
                                    interp_mv = row_to_nv2a(mv_t);
                                    interp_comp = row_to_nv2a(comp_m);
                                    interp_raw_comp = interp_comp;
                                    mv_changed = true;
                                }
                            }
                        }
                    }
                    replay_xform_cache_valid = true;
                    cached_is_static = op.is_static_world;
                    cached_has_prev_mv = op.has_prev_mv;
                    cached_rev_z = op.rev_z;
                    cached_car_owner = op.car_owner;
                    cached_curr_mv = op.curr_mv;
                    cached_curr_comp = op.curr_comp;
                    cached_prev_mv = op.prev_mv;
                    cached_interp_mv = interp_mv;
                    cached_interp_comp = interp_comp;
                    cached_interp_raw_comp = interp_raw_comp;
                    cached_mv_changed = mv_changed;
                    cached_has_inv_mv = false;
                    }
                }
                else if (op.is_3d && !op.rev_z)
                {
                    interp_raw_comp = op.curr_comp;
                }
            }

            // Compute exact sub-frame velocity UV rows (from previous sub-frame -> current sub-frame).
            std::array<float, 4> p_uv0{}, p_uv1{}, p_w{};
            float motion_layer = 0.0f;
            if (op.is_3d)
            {
                std::array<float, 4> c_uv0{}, c_uv1{}, c_w{};
                uv_rows_from_comp(interp_raw_comp, op.viewport_offset, op.size_scale, op.raster_origin, c_uv0, c_uv1, c_w);
                next_uv0[draw_idx] = c_uv0;
                next_uv1[draw_idx] = c_uv1;
                next_w[draw_idx] = c_w;
                next_mv[draw_idx] = interp_mv;
                next_valid[draw_idx] = 1;

                if (op.want_velocity)
                {
                    bool has_prev_sub_uv = false;
                    const std::array<float, 16>* prev_wheel_mv = nullptr;
                    const std::array<float, 16>* prev_wheel_view = nullptr;
                    if (same_rec && interp.last_subframe_valid[draw_idx])
                    {
                        p_uv0 = interp.last_subframe_uv0[draw_idx];
                        p_uv1 = interp.last_subframe_uv1[draw_idx];
                        p_w = interp.last_subframe_w[draw_idx];
                        motion_layer = op.motion_layer;
                        has_prev_sub_uv = true;
                        if (draw_idx < interp.last_subframe_mv.size() && interp.has_last_rendered_cam)
                        {
                            prev_wheel_mv = &interp.last_subframe_mv[draw_idx];
                            prev_wheel_view = &interp.last_rendered_view;
                        }
                    }
                    else if (op.has_prev_mv && can_interp_cam)
                    {
                        uv_rows_from_comp(op.prev_comp, op.viewport_offset, op.size_scale, op.raster_origin, p_uv0, p_uv1, p_w);
                        motion_layer = op.motion_layer;
                        has_prev_sub_uv = true;
                        prev_wheel_mv = &op.prev_mv;
                        prev_wheel_view = &rec.prev_camera.view;
                    }
                    else if (op.motion_layer != 0.0f)
                    {
                        p_uv0 = c_uv0;
                        p_uv1 = c_uv1;
                        p_w = c_w;
                        motion_layer = op.motion_layer;
                    }
                    if (op.is_wheel && has_prev_sub_uv && prev_wheel_mv && prev_wheel_view && have_cam)
                    {
                        const auto mul_dir = [](const std::array<float, 3>& d, const std::array<float, 16>& m) -> std::array<float, 3>
                        {
                            return {
                                d[0] * m[0] + d[1] * m[4] + d[2] * m[8],
                                d[0] * m[1] + d[1] * m[5] + d[2] * m[9],
                                d[0] * m[2] + d[1] * m[6] + d[2] * m[10]
                            };
                        };
                        const auto& pmv = *prev_wheel_mv;
                        const std::array<float, 3> c1_curr{interp_mv[1], interp_mv[5], interp_mv[9]};
                        const std::array<float, 3> c1_prev{pmv[1], pmv[5], pmv[9]};
                        const std::array<float, 3> c2_prev{pmv[2], pmv[6], pmv[10]};
                        const float len1 = std::sqrt(c1_prev[0] * c1_prev[0] + c1_prev[1] * c1_prev[1] + c1_prev[2] * c1_prev[2]);
                        const float len2 = std::sqrt(c2_prev[0] * c2_prev[0] + c2_prev[1] * c2_prev[1] + c2_prev[2] * c2_prev[2]);
                        if (len1 > 1e-5f && len2 > 1e-5f)
                        {
                            const auto y_prev = mul_dir(mul_dir(c1_curr, interp_inv_view_arr), *prev_wheel_view);
                            const float a = (y_prev[0] * c1_prev[0] + y_prev[1] * c1_prev[1] + y_prev[2] * c1_prev[2]) / len1;
                            const float b = (y_prev[0] * c2_prev[0] + y_prev[1] * c2_prev[1] + y_prev[2] * c2_prev[2]) / len2;
                            const float ab = std::hypot(a, b);
                            if (ab > 1e-4f)
                            {
                                const float cs = a / ab;
                                const float sn = b / ab;
                                auto rot_cols = [cs, sn](std::array<float, 4>& r)
                                {
                                    const float r1 = r[1], r2 = r[2];
                                    r[1] = cs * r1 + sn * r2;
                                    r[2] = -sn * r1 + cs * r2;
                                };
                                rot_cols(p_uv0);
                                rot_cols(p_uv1);
                                rot_cols(p_w);
                            }
                        }
                    }
                    if (use_motion_blur && op.is_wheel && op.wheel_slot < 64 && motion_layer >= 32.0f &&
                        std::fabs(op.wheel_delta_spin) > 1e-5f)
                    {
                        record_radial_wheel_hub(op.wheel_slot, uint32_t(motion_layer + 0.5f), op.wheel_delta_spin,
                                                interp_mv, c_uv0, c_uv1, c_w,
                                                has_prev_sub_uv, p_uv0, p_uv1, p_w,
                                                op.has_wheel_bounds, op.wheel_local_min, op.wheel_local_max);
                    }
                }
            }

            // Flush before exhausting draw_table / draw_lights / draw_arguments capacity so we can safely write entries.
            if (op.uses_draw_table)
            {
                ensure_draw_table_buffers();
                ensure_stage_ibl_resources();
                const uint32_t entry_count = op.refl_table ? 2u : 1u;
                const uint32_t cmd_words = op.indexed ? indexed_words : plain_words;
                if (draw_table_base + draw_table_count + entry_count > draw_table_capacity ||
                    draw_lights_base + draw_lights_count + op.light_count > draw_lights_capacity ||
                    argument_count + cmd_words > draw_arguments.size())
                {
                    submit_draws();
                    command = draw_commands();
                    SDL_GPUColorTargetInfo targets[4]{};
                    targets[0].texture = r_color;
                    targets[0].load_op = SDL_GPU_LOADOP_LOAD;
                    targets[0].store_op = SDL_GPU_STOREOP_STORE;
                    unsigned num_targets = 1;
                    if (op.capture_baseline)
                    {
                        if (secondary_target)
                        {
                            targets[num_targets].texture = secondary_target;
                            targets[num_targets].load_op = SDL_GPU_LOADOP_LOAD;
                            targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                            ++num_targets;
                        }
                        if (velocity_target)
                        {
                            targets[num_targets].texture = velocity_target;
                            targets[num_targets].load_op = SDL_GPU_LOADOP_LOAD;
                            targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                            ++num_targets;
                        }
                    }
                    else
                    {
                        if (velocity_target)
                        {
                            targets[num_targets].texture = velocity_target;
                            targets[num_targets].load_op = SDL_GPU_LOADOP_LOAD;
                            targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                            ++num_targets;
                        }
                        if (secondary_target)
                        {
                            targets[num_targets].texture = secondary_target;
                            targets[num_targets].load_op = SDL_GPU_LOADOP_LOAD;
                            targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                            ++num_targets;
                        }
                        if (ssr_target)
                        {
                            targets[num_targets].texture = ssr_target;
                            targets[num_targets].load_op = SDL_GPU_LOADOP_LOAD;
                            targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                            ++num_targets;
                        }
                    }
                    SDL_GPUDepthStencilTargetInfo depth_info{};
                    if (r_depth)
                    {
                        depth_info.texture = r_depth;
                        depth_info.load_op = depth_info.stencil_load_op = SDL_GPU_LOADOP_LOAD;
                        depth_info.store_op = depth_info.stencil_store_op = SDL_GPU_STOREOP_STORE;
                    }
                    mesh_pass = SDL_BeginGPURenderPass(command, targets, num_targets, r_depth ? &depth_info : nullptr);
                    if (!mesh_pass)
                        throw std::runtime_error(SDL_GetError());
                    mesh_color = r_color;
                    mesh_depth = r_depth;
                    mesh_baseline = secondary_target;
                    mesh_velocity = velocity_target;
                    mesh_ssr_surface = ssr_target;
                    limit_hud = op.additive_hud;
                    hud_area = op.hud_bounds;
                    reset_replay_pass_bindings();
                }
            }

            // Detect state changes that require flushing the current batched indirect draw group.
            const SDL_GPUViewport viewport{float(draw_bounds.x), float(draw_bounds.y), float(draw_bounds.w), float(draw_bounds.h), 0.f, 1.f};
            SDL_GPUBuffer* vb = op.dynamic_vb ? interp.replay_vb : op.static_vb;
            SDL_GPUBuffer* ib = op.indexed ? (op.dynamic_ib ? interp.replay_ib : op.static_ib) : nullptr;
            const bool pipe_changed = (mesh_pipeline != op.pipeline);
            const bool vp_changed = (!replay_has_viewport || replay_viewport.x != viewport.x || replay_viewport.y != viewport.y ||
                replay_viewport.w != viewport.w || replay_viewport.h != viewport.h);
            const bool sc_changed = (!replay_has_scissor || !SDL_RectsEqual(&mesh_scissor, &draw_scissor));
            const bool blend_changed = (op.blend_constants && (!replay_has_blend || mesh_blend_alpha != op.blend_alpha));
            const bool vb_changed = (replay_bound_vb != vb || replay_bound_vb_offset != op.vb_offset);
            const bool ib_changed = (op.indexed && replay_bound_ib != ib);

            // Check whether texture_table packing can append to the current 16-slot group or needs a flush.
            const auto match_pair = [](const SDL_GPUTextureSamplerBinding& a, const SDL_GPUTextureSamplerBinding& b) {
                return a.texture == b.texture && a.sampler == b.sampler;
            };
            bool table_full = false;
            bool refl_sampler_changed = false;
            const bool has_hd_normal = op.uses_draw_table && !op.material_diffuse && op.hd_normal != nullptr;
            const bool has_hd_orm = op.uses_draw_table && !op.material_diffuse && op.hd_orm != nullptr;
            const SDL_GPUTextureSamplerBinding hd_normal_binding{op.hd_normal, samplers[0].sampler};
            const SDL_GPUTextureSamplerBinding hd_orm_binding{op.hd_orm, samplers[0].sampler};
            std::array<SDL_GPUTextureSamplerBinding, masked_reflection_table_samplers> refl_samplers{};
            unsigned refl_total_samplers = 0;
            if (op.uses_draw_table && !op.refl_table)
            {
                if (!op.material_diffuse)
                {
                    unsigned need = 0;
                    SDL_GPUTextureSamplerBinding pending[4]{};
                    const auto check_slot = [&](const SDL_GPUTextureSamplerBinding& b) {
                        for (unsigned i = 0; i < group_texture_count; ++i)
                            if (match_pair(group_textures[i], b)) return;
                        for (unsigned i = 0; i < need; ++i)
                            if (match_pair(pending[i], b)) return;
                        pending[need++] = b;
                    };
                    check_slot(samplers[0]);
                    if (op.table_mix && op.sampler_count >= 2) check_slot(samplers[1]);
                    if (has_hd_normal) check_slot(hd_normal_binding);
                    if (has_hd_orm) check_slot(hd_orm_binding);
                    table_full = (group_texture_count + need > group_textures.size());
                }
            }
            else if (op.uses_draw_table && op.refl_table && op.sampler_count)
            {
                const unsigned base_count = (std::min)(unsigned(op.sampler_count), 4u);
                for (unsigned i = 0; i < base_count; ++i)
                    refl_samplers[i] = samplers[i];
                const SDL_GPUTextureSamplerBinding dummy_2d{dummy_table_texture, dummy_table_sampler};
                refl_samplers[base_count + 0u] = has_hd_normal ? hd_normal_binding : dummy_2d;
                refl_samplers[base_count + 1u] = has_hd_orm ? hd_orm_binding : dummy_2d;
                refl_samplers[base_count + 2u] = stage_env_cube_binding(mesh_color);
                refl_total_samplers = base_count + reflection_extra_samplers;
                bool same_s = (mesh_sampler_count == refl_total_samplers && group_texture_count == 0);
                for (unsigned i = 0; same_s && i < refl_total_samplers; ++i)
                    same_s = match_pair(mesh_samplers[i], refl_samplers[i]);
                refl_sampler_changed = !same_s;
            }

            if (argument_count > group_start &&
                (!op.uses_draw_table || pipe_changed || vp_changed || sc_changed || blend_changed ||
                 vb_changed || ib_changed || group_indexed != op.indexed || table_full || refl_sampler_changed ||
                 (op.refl_table && group_texture_count != 0)))
            {
                flush_mesh_group();
            }

            // Bind pipeline, viewport, scissor, blend constants.
            if (pipe_changed)
            {
                SDL_BindGPUGraphicsPipeline(mesh_pass, op.pipeline);
                mesh_pipeline = op.pipeline;
                mesh_sampler_count = 0;
                replay_table_samplers_valid = false;
            }
            if (vp_changed)
            {
                SDL_SetGPUViewport(mesh_pass, &viewport);
                replay_viewport = viewport;
                replay_has_viewport = true;
            }
            if (sc_changed)
            {
                SDL_SetGPUScissor(mesh_pass, &draw_scissor);
                mesh_scissor = draw_scissor;
                replay_has_scissor = true;
            }
            if (blend_changed)
            {
                SDL_SetGPUBlendConstants(mesh_pass, SDL_FColor{op.blend_alpha, op.blend_alpha, op.blend_alpha, op.blend_alpha});
                mesh_blend_alpha = op.blend_alpha;
                replay_has_blend = true;
            }

            // Bind vertex & index buffers.
            const SDL_GPUBufferBinding vbind{vb, op.vb_offset};
            if (vb_changed)
            {
                SDL_BindGPUVertexBuffers(mesh_pass, 0, &vbind, 1);
                replay_bound_vb = vb;
                replay_bound_vb_offset = op.vb_offset;
            }
            if (ib_changed)
            {
                const SDL_GPUBufferBinding ibind{ib, 0};
                SDL_BindGPUIndexBuffer(mesh_pass, &ibind, SDL_GPU_INDEXELEMENTSIZE_16BIT);
                replay_bound_ib = ib;
            }

            if (op.uses_draw_table)
            {
                if (!mesh_texture_slots_bound)
                {
                    const SDL_GPUBufferBinding selector{texture_slots, 0};
                    SDL_BindGPUVertexBuffers(mesh_pass, 1, &selector, 1);
                    mesh_texture_slots_bound = true;
                }
                if (draw_table_cycle_pending)
                {
                    if (!draw_table_upload)
                        draw_table_mapped = static_cast<DrawTableEntry*>(map_mapped_draw(device, draw_table_buffer, true));
                    draw_table_cycle_pending = false;
                    replay_table_bound = false;
                }
                else if (!draw_table_upload && !draw_table_mapped)
                {
                    draw_table_mapped = static_cast<DrawTableEntry*>(map_mapped_draw(device, draw_table_buffer, false));
                }
                if (draw_lights_cycle_pending)
                {
                    if (!draw_lights_upload)
                        draw_lights_mapped = map_mapped_draw(device, draw_lights_buffer, true);
                    draw_lights_cycle_pending = false;
                    replay_table_bound = false;
                }
                else if (!draw_lights_upload && !draw_lights_mapped)
                {
                    draw_lights_mapped = map_mapped_draw(device, draw_lights_buffer, false);
                }
                if (!replay_table_bound)
                {
                    SDL_GPUBuffer* storage_buffers[3]{draw_table_buffer, draw_lights_buffer, stage_ibl_buffer};
                    SDL_BindGPUVertexStorageBuffers(mesh_pass, 0, storage_buffers, 2);
                    SDL_BindGPUFragmentStorageBuffers(mesh_pass, 0, storage_buffers, 3);
                    replay_table_bound = true;
                }

                // Pack up to 16 unique textures per indirect draw group (matching xbox_draw.cpp).
                uint32_t slot0 = 0, slot1 = 0, slot_normal = 0, slot_orm = 0;
                if (!op.refl_table)
                {
                    if (op.material_diffuse)
                    {
                        if (!group_texture_count)
                            group_textures[group_texture_count++] = {dummy_table_texture, dummy_table_sampler};
                    }
                    else
                    {
                        const auto alloc_slot = [&](const SDL_GPUTextureSamplerBinding& b) -> uint32_t {
                            unsigned idx = 0;
                            while (idx < group_texture_count && !match_pair(group_textures[idx], b)) ++idx;
                            if (idx == group_texture_count) group_textures[group_texture_count++] = b;
                            return idx;
                        };
                        slot0 = alloc_slot(samplers[0]);
                        if (op.table_mix && op.sampler_count >= 2)
                            slot1 = alloc_slot(samplers[1]);
                        if (has_hd_normal)
                            slot_normal = alloc_slot(hd_normal_binding);
                        if (has_hd_orm)
                            slot_orm = alloc_slot(hd_orm_binding);
                    }
                }
                else if (refl_total_samplers && refl_sampler_changed)
                {
                    SDL_BindGPUFragmentSamplers(mesh_pass, 0, refl_samplers.data(), refl_total_samplers);
                    std::copy_n(refl_samplers.begin(), refl_total_samplers, mesh_samplers.begin());
                    mesh_sampler_count = refl_total_samplers;
                    replay_table_samplers_valid = false;
                }

                uint32_t light_base = 0;
                if (op.light_count)
                {
                    if (replay_light_cache_valid &&
                        cached_light_offset == op.light_offset &&
                        cached_light_count == op.light_count &&
                        cached_light_mv_changed == mv_changed)
                    {
                        light_base = cached_light_base;
                    }
                    else
                    {
                        light_base = uint32_t(draw_lights_base + draw_lights_count);
                        ShaderLight* dst_lights = draw_lights_mapped
                            ? (static_cast<ShaderLight*>(draw_lights_mapped) + light_base)
                            : (draw_lights_cpu.data() + draw_lights_count);
                        for (unsigned l = 0; l < op.light_count; ++l)
                        {
                            XboxInterpShaderLight isl = rec.lights[op.light_offset + l];
                            if (mv_changed)
                                transform_shader_light(isl, cam_delta_arr);
                            std::memcpy(&dst_lights[l], &isl, sizeof(ShaderLight));
                        }
                        if (draw_lights_mapped)
                            mapped_draw_writes = true;
                        draw_lights_count += op.light_count;
                        replay_light_cache_valid = true;
                        cached_light_offset = op.light_offset;
                        cached_light_count = op.light_count;
                        cached_light_mv_changed = mv_changed;
                        cached_light_base = light_base;
                    }
                }

                const uint32_t draw_id = uint32_t(draw_table_base + draw_table_count);
                DrawTableEntry entry{};
                std::memcpy(&entry, &rec.draw_entries[op.draw_entry_index], sizeof(entry));
                if (!op.refl_table)
                    entry.draw_meta[0] = slot0 | (slot1 << 4) |
                        (has_hd_normal ? ((slot_normal << 8) | (1u << 16)) : 0u) |
                        (has_hd_orm ? ((slot_orm << 12) | (1u << 17)) : 0u);
                else
                    entry.draw_meta[0] =
                        (has_hd_normal ? (1u << 16) : 0u) |
                        (has_hd_orm ? (1u << 17) : 0u);
                entry.draw_meta[1] = light_base;
                if (mv_changed)
                {
                    entry.composite = interp_comp;
                    if (op.has_mv_lighting)
                    {
                        entry.model = interp_mv;
                        if (!have_cached_inv_mv)
                        {
                            cached_inv_mv = inverse_transpose_3x3_nv2a(interp_mv);
                            cached_has_inv_mv = true;
                            have_cached_inv_mv = true;
                        }
                        entry.inverse_model = match_normal_scale(cached_inv_mv, entry.inverse_model);
                    }
                    if (op.has_unlit_pbr)
                    {
                        const auto sun_d = transform_dir_row(
                            {entry.eye_position[0], entry.eye_position[1], entry.eye_position[2]}, cam_delta_arr);
                        entry.eye_position[0] = sun_d[0];
                        entry.eye_position[1] = sun_d[1];
                        entry.eye_position[2] = sun_d[2];
                    }
                }
                if (op.is_3d)
                {
                    entry.motion_jitter = {
                        apply_jitter ? current_jitter_ndc[0] : 0.f,
                        apply_jitter ? current_jitter_ndc[1] : 0.f,
                        1.f,
                        motion_layer};
                    entry.prev_uv_row0 = p_uv0;
                    entry.prev_uv_row1 = p_uv1;
                    entry.prev_w_row = p_w;
                }
                if (draw_table_mapped)
                {
                    std::memcpy(&draw_table_mapped[draw_id], &entry, sizeof(entry));
                    mapped_draw_writes = true;
                }
                else
                    draw_table_cpu[draw_table_count] = entry;
                ++draw_table_count;

                if (op.refl_table)
                {
                    DrawTableEntry refl_entry{};
                    std::memcpy(&refl_entry, &rec.draw_entries[op.draw_entry_index + 1], sizeof(refl_entry));
                    if (draw_table_mapped)
                    {
                        std::memcpy(&draw_table_mapped[draw_table_base + draw_table_count], &refl_entry, sizeof(refl_entry));
                        mapped_draw_writes = true;
                    }
                    else
                        draw_table_cpu[draw_table_count] = refl_entry;
                    ++draw_table_count;
                }

                group_indexed = op.indexed;
                if (op.indexed)
                {
                    const SDL_GPUIndexedIndirectDrawCommand args{op.count, 1, op.ib_offset, Sint32(op.first_vertex), draw_id};
                    std::memcpy(&draw_arguments[argument_count], &args, sizeof(args));
                    argument_count += indexed_words;
                }
                else
                {
                    const SDL_GPUIndirectDrawCommand args{op.count, 1, op.first_vertex, draw_id};
                    std::memcpy(&draw_arguments[argument_count], &args, sizeof(args));
                    argument_count += plain_words;
                }
            }
            else
            {
                if (op.sampler_count)
                {
                    bool same_s = (mesh_sampler_count == op.sampler_count);
                    for (unsigned i = 0; same_s && i < op.sampler_count; ++i)
                        same_s = (mesh_samplers[i].texture == samplers[i].texture && mesh_samplers[i].sampler == samplers[i].sampler);
                    if (!same_s)
                    {
                        SDL_BindGPUFragmentSamplers(mesh_pass, 0, samplers.data(), op.sampler_count);
                        std::copy_n(samplers.begin(), op.sampler_count, mesh_samplers.begin());
                        mesh_sampler_count = op.sampler_count;
                        replay_table_samplers_valid = false;
                    }
                }
                auto* cmd = pending_draws ? pending_draws : draw_commands();
                if (op.fc_index != UINT32_MAX)
                {
                    const auto& fc = rec.fragment_uniforms[op.fc_index];
                    SDL_PushGPUFragmentUniformData(cmd, 0, fc.data(), sizeof(fc));
                }
                if (op.vc_bytes)
                {
                    vc_scratch.assign(
                        rec.vertex_uniforms.begin() + op.vc_offset,
                        rec.vertex_uniforms.begin() + op.vc_offset + op.vc_bytes);
                    if (mv_changed && vc_scratch.size() >= 32 + 64)
                    {
                        std::memcpy(vc_scratch.data() + 32, interp_comp.data(), 64);
                        if (op.has_mv_lighting && vc_scratch.size() >= 192 + 64)
                        {
                            std::memcpy(vc_scratch.data() + 128, interp_mv.data(), 64);
                            std::array<float, 16> recorded_inverse{};
                            std::memcpy(recorded_inverse.data(), vc_scratch.data() + 192, 64);
                            const auto inv_mv = match_normal_scale(inverse_transpose_3x3_nv2a(interp_mv), recorded_inverse);
                            std::memcpy(vc_scratch.data() + 192, inv_mv.data(), 64);
                        }
                    }
                    // Patch prev_uv_row0/1/w and motion_jitter (at offset 752..816 before lights[0] at 816).
                    if (op.is_3d && vc_scratch.size() >= 816)
                    {
                        const std::array<float, 4> mj{
                            apply_jitter ? current_jitter_ndc[0] : 0.f,
                            apply_jitter ? current_jitter_ndc[1] : 0.f,
                            1.f,
                            motion_layer};
                        std::memcpy(vc_scratch.data() + 752, p_uv0.data(), 16);
                        std::memcpy(vc_scratch.data() + 768, p_uv1.data(), 16);
                        std::memcpy(vc_scratch.data() + 784, p_w.data(), 16);
                        std::memcpy(vc_scratch.data() + 800, mj.data(), 16);
                    }
                    if (mv_changed && op.light_count > 0 && vc_scratch.size() >= 816 + op.light_count * sizeof(XboxInterpShaderLight))
                    {
                        for (unsigned l = 0; l < op.light_count; ++l)
                        {
                            XboxInterpShaderLight isl{};
                            std::memcpy(&isl, vc_scratch.data() + 816 + l * sizeof(XboxInterpShaderLight), sizeof(isl));
                            transform_shader_light(isl, cam_delta_arr);
                            std::memcpy(vc_scratch.data() + 816 + l * sizeof(XboxInterpShaderLight), &isl, sizeof(isl));
                        }
                    }
                    SDL_PushGPUVertexUniformData(cmd, 0, vc_scratch.data(), uint32_t(vc_scratch.size()));
                    if (op.track_lighting)
                        SDL_PushGPUFragmentUniformData(cmd, 1, vc_scratch.data(), uint32_t(vc_scratch.size()));
                }
                if (op.indexed)
                    SDL_DrawGPUIndexedPrimitives(mesh_pass, op.count, 1, op.ib_offset, Sint32(op.first_vertex), 0);
                else
                    SDL_DrawGPUPrimitives(mesh_pass, op.count, 1, op.first_vertex, 0);
            }
            if (++pending_draw_count >= max_draws_per_submission)
                submit_draws();
            break;
        }

        case XboxInterpOpKind::FilterScene:
        {
            const auto& op = rec.filters[op_ref.index];
            finish_mirror();
            submit_draws();
            const bool filter_dlss = dlss_scene_active && op.source == dlss_guest_color;
            SDL_GPUTexture* r_src = filter_dlss ? interp.dlss_scene_color : written_target_map.find(op.source);
            if (!r_src)
                r_src = replay_target_for(op.source, false, rgba_target_format, 0, 0, 0);
            SDL_GPUTexture* r_depth = nullptr;
            if (op.has_depth)
            {
                r_depth = (filter_dlss && op.depth_texture == dlss_guest_depth) ? interp.dlss_scene_depth
                    : written_target_map.find(op.depth_texture);
                if (!r_depth)
                    r_depth = replay_target_for(op.depth_texture, true, display_depth_format, 0, 0, 0);
            }
            if (op.has_depth && r_depth)
            {
                SceneDepth sd{};
                sd.texture = r_depth;
                sd.projection = op.depth_projection;
                if (have_cam && (photo_cam || (can_interp_cam && t < 0.9999f)) && interp_proj_arr[11] != 0.f && interp_proj_arr[15] == 0.f)
                {
                    const float m10 = interp_proj_arr[10], m11 = interp_proj_arr[11];
                    const float m14 = interp_proj_arr[14], m15 = interp_proj_arr[15];
                    sd.projection = display_reversed_depth()
                        ? std::array<float, 4>{float(double(m11) - double(m10)), m11, float(double(m15) - double(m14)), m15}
                        : std::array<float, 4>{m10, m11, m14, m15};
                }
                sd.parked = op.parked;
                sd.sun_radiance = op.sun_radiance;
                sd.key_light = op.key_light;
                if (have_cam && stage_lighting.valid)
                {
                    sd.key_light[0] = stage_lighting.sun_eye_dir[0];
                    sd.key_light[1] = stage_lighting.sun_eye_dir[1];
                    sd.key_light[2] = stage_lighting.sun_eye_dir[2];
                }
                scene_depths[r_src] = sd;
            }
            frame_mirror_view = photo_hide_hud ? SDL_Rect{} : op.frame_mirror_view;
            shadow_casters_target = r_src;
            if (op.exposure_cut)
                exposure_cut_pending = true;
            pending_dof = {op.dof_active, op.dof_near_focus, op.dof_far_focus, op.dof_near_scale, op.dof_radius_scale};
            player_car_dof_target = op.dof_car_z > 0.f ? r_src : nullptr;
            player_car_dof_z = op.dof_car_z;
            filter_scene(r_src, op.width, op.height, log, replay_mesh);
            pending_dof = {};
            player_car_dof_target = nullptr;
            player_car_dof_z = 0.f;
            active_filtered_source = op.source;
            if (filter_dlss)
            {
                dlss_scene_active = false;
                active_dlss_scene_color = nullptr;
                active_dlss_scene_depth = nullptr;
                active_dlss_guest_w = active_dlss_guest_h = 0;
                active_dlss_scene_w = active_dlss_scene_h = 0;
                cached_op_color = cached_op_depth = nullptr;
            }
            break;
        }

        case XboxInterpOpKind::QuadStrip:
        {
            const auto& op = rec.quad_strips[op_ref.index];
            finish_mirror();
            submit_draws();
            SDL_GPUTexture* r_color = replay_target_for(op.color_target, false, rgba_target_format, 0, 0, 0);
            if (op.color_target && r_color)
                written_target_map.set(op.color_target, r_color);

            auto* cmd = draw_commands();
            SDL_GPUColorTargetInfo color_info{};
            color_info.texture = r_color;
            color_info.load_op = SDL_GPU_LOADOP_LOAD;
            color_info.store_op = SDL_GPU_STOREOP_STORE;
            auto* pass = SDL_BeginGPURenderPass(cmd, &color_info, 1, nullptr);
            if (!pass)
                throw std::runtime_error(SDL_GetError());
            SDL_BindGPUGraphicsPipeline(pass, op.pipeline);
            const SDL_GPUViewport viewport{0.f, 0.f, float(op.bounds.w), float(op.bounds.h), 0.f, 1.f};
            SDL_SetGPUViewport(pass, &viewport);
            SDL_SetGPUScissor(pass, &op.scissor);

            std::array<SDL_GPUTextureSamplerBinding, 3> qs = op.samplers;
            const unsigned scount = op.focus ? 3u : 1u;
            bool remapped_dlss_depth = false;
            for (unsigned s = 0; s < scount; ++s)
            {
                if (s == 0 && op.scene_is_filtered && filtered_scene_output)
                {
                    qs[s].texture = filtered_scene_output;
                }
                else if (s == 2 && op.sharp_is_filtered && filtered_scene_output)
                {
                    qs[s].texture = filtered_scene_output;
                }
                else if (op.focus && s == 0 && dlss_depth_rendered && interp.dlss_scene_depth &&
                         qs[s].texture == dlss_guest_depth)
                {
                    qs[s].texture = interp.dlss_scene_depth;
                    remapped_dlss_depth = true;
                }
                else
                {
                    if (SDL_GPUTexture* remapped = written_target_map.find(qs[s].texture))
                        qs[s].texture = remapped;
                }
            }
            SDL_BindGPUFragmentSamplers(pass, 0, qs.data(), scount);
            if (op.fragment_bytes)
            {
                if (op.focus && op.fragment_bytes >= 3 * sizeof(float))
                {
                    auto frag_data = op.fragment_data;
                    frag_data[2] = (op.sharp_is_filtered && modern_dof_applied) ? 1.f : 0.f;
                    SDL_PushGPUFragmentUniformData(cmd, 0, frag_data.data(), op.fragment_bytes);
                }
                else
                {
                    SDL_PushGPUFragmentUniformData(cmd, 0, op.fragment_data.data(), op.fragment_bytes);
                }
            }
            for (uint32_t q = 0; q < op.quad_count; ++q)
            {
                auto qdata = rec.quads[op.quad_first + q];
                if (remapped_dlss_depth && dlss_guest_w && dlss_guest_h)
                {
                    qdata.target[2] = 1.f / float(dlss_guest_w);
                    qdata.target[3] = 1.f / float(dlss_guest_h);
                }
                SDL_PushGPUVertexUniformData(cmd, 0, &qdata, sizeof(qdata));
                SDL_DrawGPUPrimitives(pass, 6, 1, 0, 0);
            }
            SDL_EndGPURenderPass(pass);
            break;
        }
        }
    }

    finish_mirror();
    if (photo_active && !interp.photo_grade_applied && photo_state.needs_grade() &&
        interp.display_surface && interp.display_width > 0 && interp.display_height > 0)
    {
        SDL_GPUTexture* graded = apply_photo_grade(interp.display_surface, interp.display_width, interp.display_height);
        if (graded && graded != interp.display_surface)
        {
            auto* cmd = draw_commands();
            auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
            if (copy_pass)
            {
                SDL_GPUTextureLocation src{graded, 0, 0, 0, 0, 0};
                SDL_GPUTextureLocation dst{interp.display_surface, 0, 0, 0, 0, 0};
                SDL_CopyGPUTextureToTexture(copy_pass, &src, &dst, interp.display_width, interp.display_height, 1, false);
                SDL_EndGPUCopyPass(copy_pass);
            }
            interp.photo_grade_applied = true;
        }
    }
    submit_draws();
    if (photo_active)
    {
        curr_car_worlds = saved_car_worlds;
    }

    if (snapshot)
    {
        if (snapshot->prefer_filtered && filtered_scene_output &&
            active_filtered_source == snapshot->guest_target)
        {
            snapshot->out_texture = filtered_scene_output;
        }
        else
        {
            snapshot->out_texture = written_target_map.find(snapshot->guest_target);
        }
        for (auto& ready_rec : interp.ready)
        {
            ready_rec->presented_once = false;
            ready_rec->uploaded = false;
        }
        return;
    }

    // Update sub-frame history for the next presented sub-frame.
    if (have_cam)
    {
        interp.has_last_rendered_cam = true;
        interp.last_rendered_view = interp_view_arr;
        interp.last_rendered_proj = interp_proj_arr;
        interp.last_rendered_proj980 = interp_proj980_arr;
        interp.last_rendered_jitter_ndc = apply_jitter ? current_jitter_ndc : std::array<float, 2>{0.f, 0.f};
    }
    else
    {
        interp.has_last_rendered_cam = false;
        interp.last_rendered_jitter_ndc = {};
    }
    interp.last_rendered_game_time_ns = game_time_ns;
    interp.last_rendered_guest_frame = rec.guest_frame;
    interp.last_rendered_t = t;
    interp.last_subframe_uv0.swap(next_uv0);
    interp.last_subframe_uv1.swap(next_uv1);
    interp.last_subframe_w.swap(next_w);
    interp.last_subframe_mv.swap(next_mv);
    interp.last_subframe_valid.swap(next_valid);
    interp.last_subframe_recording_frame = rec.guest_frame;
    rec.presented_once = true;
    rec.last_shown_t = t;
}

void XboxGraphics::poll_interpolation(std::ostream& log, bool idle_wait)
{
    if (!interp.enabled || !interp.scene_active || interp.replaying || interp.ready.empty())
        return;

    const uint64_t now = SDL_GetTicksNS();
    if (interp.next_present_ns > 0 && now + 150000ull < interp.next_present_ns)
        return;

    // A busy flip must not force another full replay less than one guest
    // tick after the previous one. Leave room for simulation while overloaded.
    if (!idle_wait && interp.last_rendered_guest_frame && interp.ready.size() > 1 &&
        interp.ready[interp.ready.size() - 2]->guest_frame == interp.last_rendered_guest_frame + 1 &&
        now < interp.guest_frame_start_ns + interp.guest_period_ns &&
        interp.guest_frame_work_ns + interp.replay_cost_ns > double(interp.guest_period_ns))
        return;

    // Monotonic display clock held smoothly 1 guest step behind real time.
    const uint64_t lag_ns = uint64_t(interp.smooth_period_ns > 1000000.0 ? interp.smooth_period_ns : double(k_default_period_ns));
    const uint64_t raw_render_ns = now > lag_ns ? (now - lag_ns) : 0ull;
    uint64_t render_ns = (std::max)(raw_render_ns, interp.last_render_clock_ns);
    if (!idle_wait && interp.ready.size() > 1)
        render_ns = (std::max)(render_ns, interp.ready[interp.ready.size() - 2]->time_ns);
    interp.last_render_clock_ns = render_ns;

    // A recording with invalidated static buffers cannot be replayed. Retire
    // it even if it never reached the screen, so it cannot stall the queue.
    while (!interp.ready.empty())
    {
        const auto& front = *interp.ready.front();
        const bool superseded = interp.ready.size() > 1 && render_ns >= interp.ready[1]->time_ns;
        const bool finished = interp.ready.size() > 1 && front.presented_once && render_ns >= front.time_ns;
        if (front.static_cache_generation == static_cache_generation && !superseded && !finished)
            break;
        interp.pool.push_back(std::move(interp.ready.front()));
        interp.ready.pop_front();
    }
    if (interp.ready.empty())
        return;

    auto& rec = *interp.ready.front();
    // Only idle time may be spent on extra views of a frame already shown.
    if (!idle_wait && rec.presented_once)
        return;
    const uint64_t len = rec.length_ns ? rec.length_ns : k_default_period_ns;
    const uint64_t t_end = rec.time_ns;
    const uint64_t t_start = rec.t_start_ns ? rec.t_start_ns : (t_end > len ? (t_end - len) : 0ull);

    float t = 1.0f;
    if (rec.camera_continuous && (rec.has_moving_3d || rec.camera_moved))
    {
        if (render_ns <= t_start)
            t = 0.0f;
        else if (render_ns >= t_end)
            t = 1.0f;
        else
            t = float(double(render_ns - t_start) / double(t_end - t_start));
    }

    const bool need_replay = !rec.presented_once ||
                             ((rec.has_moving_3d || rec.camera_moved) && std::fabs(t - rec.last_shown_t) > 0.002f);

    // Budget guard: never delay the upcoming 60 Hz guest vblank for an extra interpolated picture.
    if (rec.presented_once && interp.guest_vblank_ns > 0)
    {
        const uint64_t est_cost = need_replay ? uint64_t(interp.replay_cost_ns) : 250000ull;
        if (now + est_cost + 500000ull >= interp.guest_vblank_ns)
            return;
    }

    sgt::host::frame_generation::begin_frame();
    const uint64_t t0 = SDL_GetTicksNS();
    if (need_replay && !rec.scanout_blanked)
    {
        replay_recording(rec, t, log);
    }
    present_interp_display(rec.scanout_blanked, log);
    const uint64_t t1 = SDL_GetTicksNS();
    const uint64_t elapsed = t1 > t0 ? (t1 - t0) : 0ull;
    if (need_replay)
        interp.replay_cost_ns = interp.replay_cost_ns * 0.8 + double(elapsed) * 0.2;
    if (!interp.guest_frame_waiting)
        interp.guest_frame_replay_ns += elapsed;

    if (interp.present_interval_ns > 0)
    {
        if (interp.next_present_ns == 0 || t1 > interp.next_present_ns + interp.present_interval_ns * 2ull)
            interp.next_present_ns = t0 + interp.present_interval_ns;
        else
            interp.next_present_ns += interp.present_interval_ns;
    }
    else
    {
        interp.next_present_ns = 0;
    }
}
