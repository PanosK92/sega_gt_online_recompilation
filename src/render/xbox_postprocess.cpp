// Xbox GPU post-processing: exposure metering, bloom pyramid, depth of field,
// FidelityFX SSR, AO/SSGI/shafts compositing, tone mapping, photo grade, and frame generation.
#include "render/xbox_graphics.h"
#include "render/xbox_shaders.h"
#include "render/car_lights.h"
#include "render/inferred_materials.h"
#include "render/original_shadows.h"
#include "render/road_markings.h"
#include "qol/photo_mode.h"
#include "qol/xbox_qol.h"
#include "xbox/runtime.h"
#include "app/package_paths.h"

#include <DirectXMath.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>

using sgt::render::filter_pipeline_key;
using sgt::render::load_compute;
using sgt::render::load_shader;

void XboxGraphics::meter_scene(SDL_GPUTexture* source, unsigned width, unsigned height, bool extended_srgb)
{
    if (!histogram)
    {
        SDL_GPUComputePipelineCreateInfo info{};
        info.num_readwrite_storage_buffers = 1;
        info.threadcount_x = 128;
        info.threadcount_y = info.threadcount_z = 1;
        clear_histogram = take_prewarmed_compute("exposure_histogram_clear");
        if (!clear_histogram) clear_histogram = load_compute(device, "exposure_histogram_clear", info);
        info.num_samplers = info.num_uniform_buffers = 1;
        info.threadcount_x = info.threadcount_y = 16;
        build_histogram = take_prewarmed_compute("exposure_histogram");
        if (!build_histogram) build_histogram = load_compute(device, "exposure_histogram", info);
        SDL_GPUBufferCreateInfo buf{};
        buf.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
        buf.size = 128u * sizeof(uint32_t);
        histogram = SDL_CreateGPUBuffer(device, &buf);
        if (!histogram) throw std::runtime_error(SDL_GetError());
    }
    auto* cmd = draw_commands();
    SDL_GPUStorageBufferReadWriteBinding bins{histogram, false};
    for (auto* pipeline : {clear_histogram, build_histogram})
    {
        auto* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &bins, 1);
        if (!pass) throw std::runtime_error(SDL_GetError());
        SDL_BindGPUComputePipeline(pass, pipeline);
        if (pipeline == clear_histogram) SDL_DispatchGPUCompute(pass, 1, 1, 1);
        else
        {
            const SDL_GPUTextureSamplerBinding input{source, point_sampler()};
            SDL_BindGPUComputeSamplers(pass, 0, &input, 1);
            // 4x4 stride at >=1600px (576K samples at 3200x2880) gives identical 128-bin percentiles at 4x speed.
            const unsigned stride = (width >= 1600u || height >= 1600u) ? 4u : 2u;
            const float size[]{float(width), float(height), float(stride), float(extended_srgb)};
            SDL_PushGPUComputeUniformData(cmd, 0, size, sizeof(size));
            SDL_DispatchGPUCompute(pass, ((width + stride - 1u) / stride + 15u) / 16u,
                                   ((height + stride - 1u) / stride + 15u) / 16u, 1);
        }
        SDL_EndGPUComputePass(pass);
    }
}

SDL_GPUTexture* XboxGraphics::build_bloom_pyramid(SDL_GPUTexture* source, unsigned width, unsigned height, SDL_GPUTexture* exposure)
{
    const auto ensure_pipeline = [&](SceneFilter& filter, const char* name, unsigned samplers)
    {
        if (filter.pipeline) return;
        filter.pipeline = take_prewarmed_graphics(filter_pipeline_key(name, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1));
        if (filter.pipeline) return;
        auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
        auto fs = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1);
        SDL_GPUColorTargetDescription color{};
        color.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vs.get();
        info.fragment_shader = fs.get();
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.target_info.color_target_descriptions = &color;
        info.target_info.num_color_targets = 1;
        filter.pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (!filter.pipeline) throw std::runtime_error(SDL_GetError());
    };
    ensure_pipeline(bloom_extract, "bloom_extract", 2);
    ensure_pipeline(bloom_filter, "bloom_filter", 2);

    std::array<std::array<unsigned, 2>, 6> sizes{};
    // Cap bloom pyramid base at <= 960px on the long edge (matching DoF's working cap) so
    // 4K/5K outputs don't waste bandwidth running a 6-level Gaussian pyramid at 1600x1440+.
    unsigned w = (std::max)(1u, (width + 1u) / 2u);
    unsigned h = (std::max)(1u, (height + 1u) / 2u);
    const unsigned long_edge = (std::max)(w, h);
    if (long_edge > 960u)
    {
        const double scale = 960.0 / double(long_edge);
        w = (std::max)(1u, unsigned(std::lround(double(w) * scale)));
        h = (std::max)(1u, unsigned(std::lround(double(h) * scale)));
    }
    sizes[0] = {w, h};
    for (size_t i = 1; i < sizes.size(); ++i)
    {
        w = (std::max)(1u, (w + 1u) / 2u);
        h = (std::max)(1u, (h + 1u) / 2u);
        sizes[i] = {w, h};
    }
    if (!bloom_down[0] || bloom_width != width || bloom_height != height)
    {
        for (auto*& texture : bloom_down)
        {
            if (texture) SDL_ReleaseGPUTexture(device, texture);
            texture = nullptr;
        }
        for (auto*& texture : bloom_up)
        {
            if (texture) SDL_ReleaseGPUTexture(device, texture);
            texture = nullptr;
        }
        for (size_t i = 0; i < bloom_down.size(); ++i)
        {
            SDL_GPUTextureCreateInfo desc{};
            desc.type = SDL_GPU_TEXTURETYPE_2D;
            desc.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
            desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            desc.width = sizes[i][0];
            desc.height = sizes[i][1];
            desc.layer_count_or_depth = desc.num_levels = 1;
            bloom_down[i] = SDL_CreateGPUTexture(device, &desc);
            if (!bloom_down[i]) throw std::runtime_error(SDL_GetError());
            if (i < bloom_up.size())
            {
                bloom_up[i] = SDL_CreateGPUTexture(device, &desc);
                if (!bloom_up[i]) throw std::runtime_error(SDL_GetError());
            }
        }
        bloom_width = width;
        bloom_height = height;
    }

    auto* cmd = draw_commands();
    const auto draw = [&](SDL_GPUGraphicsPipeline* pipeline, SDL_GPUTexture* target,
                          SDL_GPUTexture* first, SDL_GPUTexture* second,
                          unsigned src_w, unsigned src_h, float mode, unsigned samplers)
    {
        SDL_GPUColorTargetInfo dst{};
        dst.texture = target;
        dst.load_op = SDL_GPU_LOADOP_DONT_CARE;
        dst.store_op = SDL_GPU_STOREOP_STORE;
        dst.cycle = false;
        auto* pass = SDL_BeginGPURenderPass(cmd, &dst, 1, nullptr);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        SDL_BindGPUGraphicsPipeline(pass, pipeline);
        const SDL_GPUTextureSamplerBinding inputs[]{
            {first, screen_sampler},
            {second, pipeline == bloom_extract.pipeline ? point_sampler() : screen_sampler}};
        SDL_BindGPUFragmentSamplers(pass, 0, inputs, samplers);
        const float params[]{1.f / float(src_w), 1.f / float(src_h), mode, 0.f};
        SDL_PushGPUFragmentUniformData(cmd, 0, params, sizeof(params));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
    };

    draw(bloom_extract.pipeline, bloom_down[0], source, exposure ? exposure : source,
         sizes[0][0] * 2u, sizes[0][1] * 2u, exposure ? 1.f : 0.f, 2);
    for (size_t i = 1; i < bloom_down.size(); ++i)
        draw(bloom_filter.pipeline, bloom_down[i], bloom_down[i - 1], bloom_down[i - 1],
             sizes[i - 1][0], sizes[i - 1][1], 0.f, 2);
    SDL_GPUTexture* blurred = bloom_down.back();
    for (int i = int(bloom_down.size()) - 2; i >= 0; --i)
    {
        draw(bloom_filter.pipeline, bloom_up[size_t(i)], blurred, bloom_down[size_t(i)],
             sizes[size_t(i + 1)][0], sizes[size_t(i + 1)][1], 1.f, 2);
        blurred = bloom_up[size_t(i)];
    }
    return blurred;
}

XboxGraphics::DofState XboxGraphics::resolve_scene_dof(SDL_GPUTexture* source, bool parked) const
{
    if (interp.photo_active && photo_mode)
    {
        const auto ps = photo_mode->render_state();
        if (ps.dof_mode == sgt::host::PhotoDofMode::off)
        {
            return {};
        }
        float focus_m = ps.focus_distance;
        if (ps.dof_mode == sgt::host::PhotoDofMode::auto_car)
        {
            float car_z = 0.f;
            if (curr_car_worlds[0].valid && current_camera.valid)
            {
                const auto& w = curr_car_worlds[0].world;
                const auto& v = current_camera.view;
                const float vz = std::abs(w[12] * v[2] + w[13] * v[6] + w[14] * v[10] + v[14]);
                if (std::isfinite(vz) && vz > 0.25f && vz < 500.f)
                {
                    car_z = vz;
                }
            }
            else if (player_car_dof_target == source && player_car_dof_z > 0.25f)
            {
                car_z = player_car_dof_z;
            }
            if (car_z > 0.4f)
            {
                focus_m = car_z;
            }
        }
        const float d = std::clamp(focus_m, 0.5f, 150.0f);
        const float fstop = std::clamp(ps.aperture_fstop, 1.4f, 16.0f);
        const float aperture_norm = 1.4f / fstop; // 1.0 at f/1.4, 0.5 at f/2.8, 0.0875 at f/16
        const float inv_focus = 1.0f / d;
        // Scale focal band width smoothly with f-stop: tight portrait slice at f/1.4, deep focus at f/16.
        const float base_half = (ps.dof_mode == sgt::host::PhotoDofMode::auto_car) ? 0.018f : 0.009f;
        const float inv_half = base_half / (std::max)(aperture_norm, 0.05f);
        const float near_m = 1.0f / (inv_focus + inv_half);
        const float far_m = (inv_focus > inv_half * 1.06f) ? (1.0f / (inv_focus - inv_half)) : (d * 8.0f);
        const float radius_scale = std::clamp(aperture_norm * 1.65f * ps.bokeh_intensity, 0.08f, 2.6f);
        const float near_scale = (ps.dof_mode == sgt::host::PhotoDofMode::auto_car) ? 0.45f : 0.85f;
        return {true, near_m, far_m, near_scale, radius_scale};
    }

    if (pending_dof.active)
    {
        // Widen the original Xbox replay DoF focal band by 3x so the focused car and nearby
        // track remain tack-sharp while distant scenery still resolves into smooth bokeh.
        const float near_m = (std::max)(pending_dof.near_focus, 0.1f);
        const float far_m = (std::max)(pending_dof.far_focus, near_m + 0.5f);
        const float inv_mid = 0.5f * (1.f / near_m + 1.f / far_m);
        const float inv_half = (std::max)(0.5f * (1.f / near_m - 1.f / far_m), 1e-5f);
        const float wide_half = inv_half * 3.0f;
        const float wide_near = 1.f / (inv_mid + wide_half);
        const float wide_far = (inv_mid > wide_half * 1.08f) ? (1.f / (inv_mid - wide_half)) : (far_m * 3.0f);
        return {true, wide_near, wide_far, pending_dof.near_scale * 0.60f, pending_dof.radius_scale * 0.80f};
    }

    float car_z = (player_car_dof_target == source && player_car_dof_z > 0.25f) ? player_car_dof_z : 0.f;
    if (interp.replaying && curr_car_worlds[0].valid && current_camera.valid)
    {
        const auto& w = curr_car_worlds[0].world;
        const auto& v = current_camera.view;
        const float vz = std::abs(w[12] * v[2] + w[13] * v[6] + w[14] * v[10] + v[14]);
        if (std::isfinite(vz) && vz > 0.25f && vz < 500.f)
        {
            car_z = vz;
        }
    }

    if (parked)
    {
        if (car_z <= 0.5f)
        {
            return {};
        }
        // Studio / garage depth of field: keep the entire car, floor, and immediate
        // surroundings tack-sharp (near_scale = 0) and softly defocus the studio backdrop.
        const float far_m = (std::max)(car_z * 3.3f, car_z + 10.f);
        const float near_m = far_m * 0.36f;
        return {true, near_m, far_m, 0.0f, 0.65f};
    }

    if (car_z >= 2.2f)
    {
        // Chase / exterior / orbit driving camera: keep the car, road, corners, and rival cars
        // completely sharp (0..180m+) so only distant horizon scenery gently softens.
        const float far_m = (std::max)(car_z * 28.0f, 180.f);
        const float near_m = far_m * 0.42f;
        return {true, near_m, far_m, 0.0f, 0.32f};
    }

    // Hood / bumper camera: keep the entire track ahead tack-sharp out to 220m (near_scale = 0)
    // and softly defocus only far background scenery and horizon.
    return {true, 92.f, 220.f, 0.0f, 0.30f};
}

SDL_GPUTexture* XboxGraphics::apply_depth_of_field(SDL_GPUTexture* input, SDL_GPUTexture* depth,
                                                   const std::array<float, 4>& depth_proj,
                                                   const std::array<float, 4>& jitter_uv,
                                                   const DofState& dof,
                                                   unsigned width, unsigned height,
                                                   SDL_GPUTexture* out_target)
{
    const auto ensure_pipeline = [&](SceneFilter& filter, const char* name, SDL_GPUTextureFormat fmt,
                                     unsigned samplers, unsigned num_targets)
    {
        if (filter.pipeline) return;
        filter.pipeline = take_prewarmed_graphics(filter_pipeline_key(name, fmt, num_targets));
        if (filter.pipeline) return;
        auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
        auto fs = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1);
        SDL_GPUColorTargetDescription colors[2]{};
        colors[0].format = fmt;
        colors[1].format = fmt;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vs.get();
        info.fragment_shader = fs.get();
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.target_info.color_target_descriptions = colors;
        info.target_info.num_color_targets = num_targets;
        filter.pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (!filter.pipeline) throw std::runtime_error(SDL_GetError());
    };
    const auto ensure_tex = [&](SDL_GPUTexture*& tex, unsigned& cur_w, unsigned& cur_h,
                                unsigned w, unsigned h, SDL_GPUTextureFormat fmt)
    {
        if (tex && cur_w == w && cur_h == h) return;
        if (tex) SDL_ReleaseGPUTexture(device, tex);
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = fmt;
        desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        desc.width = cur_w = w;
        desc.height = cur_h = h;
        desc.layer_count_or_depth = desc.num_levels = 1;
        tex = SDL_CreateGPUTexture(device, &desc);
        if (!tex) throw std::runtime_error(SDL_GetError());
    };

    // Cap DoF working resolution at half-1080p (<= 960x540 aspect-preserving) so 4x/5x
    // supersampling doesn't waste fill-rate on a low-frequency optical blur; sharp pixels
    // are always composited at 100% full native resolution from `input`.
    unsigned half_w = (std::max)(1u, (width + 1u) / 2u);
    unsigned half_h = (std::max)(1u, (height + 1u) / 2u);
    if (half_w > 960u || half_h > 540u)
    {
        const float down = (std::min)(960.f / float(half_w), 540.f / float(half_h));
        half_w = (std::max)(1u, unsigned(std::lround(float(half_w) * down)));
        half_h = (std::max)(1u, unsigned(std::lround(float(half_h) * down)));
    }
    const bool near_active = dof.near_scale > 0.001f;

    if (near_active)
    {
        ensure_pipeline(dof_prefilter, "dof_prefilter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 2);
        ensure_pipeline(dof_dilate_h, "dof_dilate", SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, 2, 1);
        ensure_pipeline(dof_bokeh, "dof_bokeh", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 3, 2);
        ensure_pipeline(dof_postfilter, "dof_postfilter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 2);
    }
    else
    {
        ensure_pipeline(dof_prefilter_far, "dof_prefilter_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 1);
        ensure_pipeline(dof_bokeh_far, "dof_bokeh_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, 1);
        ensure_pipeline(dof_postfilter_far, "dof_postfilter_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, 1);
    }
    ensure_pipeline(dof_composite, "dof_composite", rgba_target_format, 4, 1);

    unsigned dummy_w = dof_prefilter.width, dummy_h = dof_prefilter.height;
    ensure_tex(dof_prefilter.output, dof_prefilter.width, dof_prefilter.height, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    dummy_w = dof_bokeh.width; dummy_h = dof_bokeh.height;
    ensure_tex(dof_bokeh.output, dof_bokeh.width, dof_bokeh.height, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    dummy_w = dof_postfilter.width; dummy_h = dof_postfilter.height;
    ensure_tex(dof_postfilter.output, dof_postfilter.width, dof_postfilter.height, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);

    const unsigned quart_w = (std::max)(1u, (half_w + 1u) / 2u);
    const unsigned quart_h = (std::max)(1u, (half_h + 1u) / 2u);
    if (near_active)
    {
        unsigned nw = dof_near_width, nh = dof_near_height;
        ensure_tex(dof_near_pre, nw, nh, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
        ensure_tex(dof_dilate_h.output, dof_dilate_h.width, dof_dilate_h.height, quart_w, quart_h, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT);
        ensure_tex(dof_dilate_v.output, dof_dilate_v.width, dof_dilate_v.height, quart_w, quart_h, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT);
        nw = dof_near_width; nh = dof_near_height;
        ensure_tex(dof_near_bokeh, nw, nh, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
        nw = dof_near_width; nh = dof_near_height;
        ensure_tex(dof_near_smooth, nw, nh, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
        dof_near_width = half_w;
        dof_near_height = half_h;
    }

    const float near_m = (std::max)(dof.near_focus, 0.1f);
    const float far_m = (std::max)(dof.far_focus, near_m + 0.5f);
    const float inv_near = 1.f / near_m;
    const float inv_far = 1.f / far_m;
    const float inv_focus = 0.5f * (inv_near + inv_far);
    const float inv_range = (std::max)(0.5f * (inv_near - inv_far), 1e-5f);
    const float max_half_radius = std::clamp(float(half_h) * 0.015f, 4.f, 12.f) * dof.radius_scale;

    struct DofUniforms
    {
        std::array<float, 4> dimensions;
        std::array<float, 4> focus_params;
        std::array<float, 4> projection;
        std::array<float, 4> jitter_and_dir;
    };
    DofUniforms cb{};
    cb.dimensions = {float(width), float(height), float(half_w), float(half_h)};
    cb.focus_params = {inv_focus, inv_range, max_half_radius, float(half_h) / float(half_w)};
    cb.projection = depth_proj;
    cb.jitter_and_dir = {jitter_uv[0], jitter_uv[1], near_active ? dof.near_scale : 0.f, 0.f};

    auto* cmd = draw_commands();
    const auto run_pass = [&](SDL_GPUGraphicsPipeline* pipe, SDL_GPUTexture* t0, SDL_GPUTexture* t1,
                              const SDL_GPUTextureSamplerBinding* bindings, unsigned binding_count,
                              const DofUniforms& uniforms)
    {
        SDL_GPUColorTargetInfo targets[2]{};
        targets[0].texture = t0;
        targets[0].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[0].store_op = SDL_GPU_STOREOP_STORE;
        targets[1].texture = t1;
        targets[1].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[1].store_op = SDL_GPU_STOREOP_STORE;
        auto* pass = SDL_BeginGPURenderPass(cmd, targets, t1 ? 2u : 1u, nullptr);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        SDL_BindGPUGraphicsPipeline(pass, pipe);
        SDL_BindGPUFragmentSamplers(pass, 0, bindings, binding_count);
        SDL_PushGPUFragmentUniformData(cmd, 0, &uniforms, sizeof(uniforms));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
    };

    if (near_active)
    {
        // Full near + far optical bokeh path (replays with foreground + background blur).
        const SDL_GPUTextureSamplerBinding prefilter_inputs[]{{input, screen_sampler}, {depth, point_sampler()}};
        run_pass(dof_prefilter.pipeline, dof_prefilter.output, dof_near_pre, prefilter_inputs, 2, cb);

        DofUniforms dilate_h_cb = cb;
        dilate_h_cb.jitter_and_dir = {0.f, 0.f, 1.f / float(quart_w), 0.f};
        const SDL_GPUTextureSamplerBinding dilate_h_inputs[]{{dof_near_pre, screen_sampler}, {dof_prefilter.output, screen_sampler}};
        run_pass(dof_dilate_h.pipeline, dof_dilate_h.output, nullptr, dilate_h_inputs, 2, dilate_h_cb);

        DofUniforms dilate_v_cb = cb;
        dilate_v_cb.jitter_and_dir = {1.f, 0.f, 0.f, 1.f / float(quart_h)};
        const SDL_GPUTextureSamplerBinding dilate_v_inputs[]{{dof_dilate_h.output, screen_sampler}, {dof_dilate_h.output, screen_sampler}};
        run_pass(dof_dilate_h.pipeline, dof_dilate_v.output, nullptr, dilate_v_inputs, 2, dilate_v_cb);

        const SDL_GPUTextureSamplerBinding bokeh_inputs[]{{dof_prefilter.output, screen_sampler}, {dof_near_pre, screen_sampler}, {dof_dilate_v.output, screen_sampler}};
        run_pass(dof_bokeh.pipeline, dof_bokeh.output, dof_near_bokeh, bokeh_inputs, 3, cb);

        const SDL_GPUTextureSamplerBinding post_inputs[]{{dof_bokeh.output, screen_sampler}, {dof_near_bokeh, screen_sampler}};
        run_pass(dof_postfilter.pipeline, dof_postfilter.output, dof_near_smooth, post_inputs, 2, cb);

        const SDL_GPUTextureSamplerBinding comp_inputs[]{{input, point_sampler()}, {depth, point_sampler()}, {dof_postfilter.output, screen_sampler}, {dof_near_smooth, screen_sampler}};
        run_pass(dof_composite.pipeline, out_target, nullptr, comp_inputs, 4, cb);
    }
    else
    {
        // Far-only fast path (live racing, Showroom, My Garage): skips dilation passes
        // and all near-field MRT writes/reads.
        const SDL_GPUTextureSamplerBinding prefilter_inputs[]{{input, screen_sampler}, {depth, point_sampler()}};
        run_pass(dof_prefilter_far.pipeline, dof_prefilter.output, nullptr, prefilter_inputs, 2, cb);

        const SDL_GPUTextureSamplerBinding bokeh_inputs[]{{dof_prefilter.output, screen_sampler}};
        run_pass(dof_bokeh_far.pipeline, dof_bokeh.output, nullptr, bokeh_inputs, 1, cb);

        const SDL_GPUTextureSamplerBinding post_inputs[]{{dof_bokeh.output, screen_sampler}};
        run_pass(dof_postfilter_far.pipeline, dof_postfilter.output, nullptr, post_inputs, 1, cb);

        const SDL_GPUTextureSamplerBinding comp_inputs[]{{input, point_sampler()}, {depth, point_sampler()}, {dof_postfilter.output, screen_sampler}, {dof_postfilter.output, screen_sampler}};
        run_pass(dof_composite.pipeline, out_target, nullptr, comp_inputs, 4, cb);
    }

    return out_target;
}

SDL_GPUTexture* XboxGraphics::apply_fidelityfx_ssr(SDL_GPUTexture* input, SDL_GPUTexture* /*source*/,
                                                   SDL_GPUTexture* depth, const std::array<float, 4>& depth_proj,
                                                   unsigned ssr_w, unsigned ssr_h,
                                                   unsigned out_w, unsigned out_h,
                                                   SDL_GPUTexture* out_target,
                                                   bool parked,
                                                   bool ssr_pbr_ready, bool resolve_baseline,
                                                   bool has_scene_velocity, const std::array<float, 4>& mirror_rect,
                                                   std::ostream& log,
                                                   const sgt::host::ScreenSpaceReflections::PassCheckpoint& checkpoint)
{
    if (!xbox_ssr || xbox_ssr_width != ssr_w || xbox_ssr_height != ssr_h)
    {
        submit_draws();
        xbox_ssr.reset();
        for (auto** tex : {&ssr_prep_depth, &ssr_prep_normals[0], &ssr_prep_normals[1], &ssr_prep_material[0], &ssr_prep_material[1], &ssr_prep_baseline, &ssr_zero_velocity})
        {
            if (*tex) SDL_ReleaseGPUTexture(device, *tex);
            *tex = nullptr;
        }
        auto make_storage = [&](SDL_GPUTextureFormat fmt, unsigned tw, unsigned th)
        {
            SDL_GPUTextureCreateInfo desc{};
            desc.type = SDL_GPU_TEXTURETYPE_2D;
            desc.format = fmt;
            desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                         SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            desc.width = tw;
            desc.height = th;
            desc.layer_count_or_depth = desc.num_levels = 1;
            auto* t = SDL_CreateGPUTexture(device, &desc);
            if (!t) throw std::runtime_error(SDL_GetError());
            return t;
        };
        ssr_prep_depth = make_storage(SDL_GPU_TEXTUREFORMAT_R32_FLOAT, ssr_w, ssr_h);
        for (unsigned i = 0; i < 2; ++i)
        {
            ssr_prep_normals[i] = make_storage(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, ssr_w, ssr_h);
            ssr_prep_material[i] = make_storage(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, ssr_w, ssr_h);
        }
        ssr_prep_index = 0;
        ssr_prep_baseline = make_storage(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, ssr_w, ssr_h);
        ssr_zero_velocity = make_storage(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, 1);
        auto* clear_cmd = SDL_AcquireGPUCommandBuffer(device);
        if (!clear_cmd) throw std::runtime_error(SDL_GetError());
        SDL_GPUColorTargetInfo clear_vel{};
        clear_vel.texture = ssr_zero_velocity;
        clear_vel.load_op = SDL_GPU_LOADOP_CLEAR;
        clear_vel.store_op = SDL_GPU_STOREOP_STORE;
        auto* clear_pass = SDL_BeginGPURenderPass(clear_cmd, &clear_vel, 1, nullptr);
        if (!clear_pass) throw std::runtime_error(SDL_GetError());
        SDL_EndGPURenderPass(clear_pass);
        if (!SDL_SubmitGPUCommandBuffer(clear_cmd)) throw std::runtime_error(SDL_GetError());
        xbox_ssr = std::make_unique<sgt::host::ScreenSpaceReflections>(device, ssr_w, ssr_h, false, rgba_target_format);
        xbox_ssr_width = ssr_w;
        xbox_ssr_height = ssr_h;
        ssr_history_frame = 0;
    }
    if (!ssr_prepare_pipeline)
    {
        ssr_prepare_pipeline = take_prewarmed_compute("xbox_ssr_prepare");
        if (!ssr_prepare_pipeline)
        {
            SDL_GPUComputePipelineCreateInfo info{};
            info.num_samplers = 6;
            info.num_readwrite_storage_textures = 4;
            info.num_uniform_buffers = 1;
            info.threadcount_x = info.threadcount_y = 8;
            info.threadcount_z = 1;
            ssr_prepare_pipeline = load_compute(device, "xbox_ssr_prepare", info);
        }
    }
    if (!camera_continuous || ssr_history_frame + 1 != guest_frame)
        xbox_ssr->reset();

    const bool verify_change = check_geometry && !parked && !ssr_apply.verified;
    std::vector<uint32_t> before_pixels;
    if (verify_change)
        before_pixels = read_target(input, out_w, out_h, true);

    const auto& m = current_camera.projection;
    const float sx = std::copysign(1.f, m[0]);
    const float sy = std::copysign(1.f, m[5]);
    const float sz = std::copysign(1.f, m[11]);
    const bool ssr_jittered = jitter_frame == guest_frame && temporal && temporal->active();
    const float vp_ndc_x = (current_size_scale[0] > 0.f && std::abs(current_viewport_offset[0]) < 4.f)
        ? (2.f * current_viewport_offset[0] / current_size_scale[0]) : 0.f;
    const float vp_ndc_y = (current_size_scale[1] > 0.f && std::abs(current_viewport_offset[1]) < 4.f)
        ? (-2.f * current_viewport_offset[1] / current_size_scale[1]) : 0.f;
    const std::array<float, 4> focal{
        std::abs(m[0] / m[11]), std::abs(m[5] / m[11]),
        m[8] / m[11] + (ssr_jittered ? current_jitter_ndc[0] : 0.f) + vp_ndc_x,
        m[9] / m[11] + (ssr_jittered ? current_jitter_ndc[1] : 0.f) + vp_ndc_y};
    const unsigned flags = (ssr_pbr_ready ? 1u : 0u) | (resolve_baseline ? 2u : 0u) |
                           (extended_scene_active() ? 4u : 0u) | (parked ? 8u : 0u);
    constexpr float kNearZ = 0.1f;
    const std::array<float, 4> prep_constants[]{
        depth_proj,
        focal,
        {sx, sy, sz, float(flags)},
        {float(ssr_w), float(ssr_h), 1.f / float(ssr_w), 1.f / float(ssr_h)},
        mirror_rect,
        {kNearZ, 0.f, 0.f, 0.f}};

    const unsigned cur_prep = ssr_prep_index ^ 1u;
    const unsigned prev_prep = ssr_prep_index;
    auto* cmd = draw_commands();
    const SDL_GPUStorageTextureReadWriteBinding prep_outputs[]{
        {ssr_prep_depth, 0, 0, false},
        {ssr_prep_normals[cur_prep], 0, 0, false},
        {ssr_prep_material[cur_prep], 0, 0, false},
        {ssr_prep_baseline, 0, 0, false}};
    auto* prep_pass = SDL_BeginGPUComputePass(cmd, prep_outputs, 4, nullptr, 0);
    if (!prep_pass) throw std::runtime_error(SDL_GetError());
    SDL_BindGPUComputePipeline(prep_pass, ssr_prepare_pipeline);
    const SDL_GPUTextureSamplerBinding prep_inputs[]{
        {depth, point_sampler()},
        {ssr_pbr_ready ? pbr_spec_target : input, point_sampler()},
        {ssr_pbr_ready ? ssr_surface_target : input, point_sampler()},
        {resolve_baseline && race_baseline ? race_baseline : input, point_sampler()},
        {ao_geometry.output ? ao_geometry.output : input, point_sampler()},
        {input, point_sampler()}};
    SDL_BindGPUComputeSamplers(prep_pass, 0, prep_inputs, 6);
    SDL_PushGPUComputeUniformData(cmd, 0, prep_constants, sizeof(prep_constants));
    SDL_DispatchGPUCompute(prep_pass, (ssr_w + 7) / 8, (ssr_h + 7) / 8, 1);
    SDL_EndGPUComputePass(prep_pass);
    if (checkpoint)
        cmd = checkpoint("ssr.prepare");

    const auto axis = [](const RaceCamera& cam, unsigned col) -> std::array<float, 4>
    {
        const float diag = cam.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
        const float sign = std::copysign(1.f, diag);
        return {cam.view[col] * sign, cam.view[col + 4] * sign, cam.view[col + 8] * sign, 0.f};
    };
    sgt::host::ReflectionCamera ssr_cam{};
    const bool night_course_ssr = stage_lighting.valid && stage_lighting.from_course_table && stage_lighting.is_night;
    // Mode 2 = extended sRGB HDR (or night SDR without highlight boost); Mode 3 = extended sRGB SDR (matches expandSdrEnv highlight energy).
    ssr_cam.projection = {focal[0], focal[1], kNearZ, (hdr_output || night_course_ssr) ? 2.f : 3.f};
    ssr_cam.eye = {current_inv_view[12], current_inv_view[13], current_inv_view[14], 1.f};
    ssr_cam.right = axis(current_camera, 0);
    ssr_cam.up = axis(current_camera, 1);
    ssr_cam.forward = axis(current_camera, 2);
    const float proj_off_x = (m[8] / m[11]) * 0.5f;
    const float proj_off_y = -(m[9] / m[11]) * 0.5f;
    const float jit_x = (jitter_frame == guest_frame && temporal && temporal->active())
        ? (current_jitter[0] / float(temporal->render_width())) : 0.f;
    const float jit_y = (jitter_frame == guest_frame && temporal && temporal->active())
        ? (current_jitter[1] / float(temporal->render_height())) : 0.f;
    ssr_cam.jitter_uv = {jit_x + proj_off_x, jit_y + proj_off_y};
    const float prev_m11 = (previous_camera.valid && previous_camera.projection[11])
        ? std::abs(previous_camera.projection[11]) : std::abs(current_camera.projection[11]);
    ssr_cam.motion_z_scale = has_scene_velocity ? 1.f : (1.f / std::max(prev_m11, 1e-6f));
    ssr_cam.camera_static = camera_continuous && !camera_moved;

    auto* vel_tex = has_scene_velocity ? scene_velocity : ssr_zero_velocity;
    auto* result = xbox_ssr->render(cmd, input, ssr_prep_depth, ssr_prep_normals[cur_prep], vel_tex,
                                    ssr_prep_material[cur_prep], ssr_prep_baseline, ssr_cam, checkpoint,
                                    out_w, out_h, out_target, rgba_target_format,
                                    ssr_prep_normals[prev_prep], ssr_prep_material[prev_prep]);
    ssr_prep_index = cur_prep;
    ssr_history_frame = guest_frame;

    if (verify_change)
    {
        const auto after_pixels = read_target(result, out_w, out_h, true);
        size_t changed = 0;
        for (size_t i = 0; i < before_pixels.size(); ++i)
        {
            for (unsigned shift : {0, 8, 16})
            {
                if (std::abs(int((before_pixels[i] >> shift) & 255) - int((after_pixels[i] >> shift) & 255)) <= 2) continue;
                ++changed;
                break;
            }
        }
        if (changed >= 16)
        {
            log << "Race screen-space reflections changed " << changed << " RGB pixels before HUD composition.\n" << std::flush;
            ssr_apply.verified = true;
        }
    }
    return result;
}

SDL_GPUTexture* XboxGraphics::filter_scene(SDL_GPUTexture* source, unsigned width, unsigned height, std::ostream& log)
{
    if (!interp.replaying && scene_images.find(source) == scene_images.end()) return source;
    const uint64_t source_rev = texture_revisions[source];
    if (interp_recording_active())
    {
        if (interp.current->recorded_filter_source == source &&
            interp.current->recorded_filter_rev == source_rev)
        {
            if (pending_dof.active && !interp.current->filters.empty() &&
                interp.current->filters.back().source == source)
            {
                auto& prev = interp.current->filters.back();
                prev.dof_active = true;
                prev.dof_near_focus = pending_dof.near_focus;
                prev.dof_far_focus = pending_dof.far_focus;
                prev.dof_near_scale = pending_dof.near_scale;
                prev.dof_radius_scale = pending_dof.radius_scale;
            }
            return source;
        }
        XboxInterpFilterOp fop{};
        fop.source = source;
        fop.width = width;
        fop.height = height;
        const auto depth_it = scene_depths.find(source);
        if (depth_it != scene_depths.end())
        {
            fop.has_depth = true;
            fop.depth_texture = depth_it->second.texture;
            fop.depth_projection = depth_it->second.projection;
            fop.parked = depth_it->second.parked;
            fop.sun_radiance = depth_it->second.sun_radiance;
            fop.key_light = depth_it->second.key_light;
        }
        fop.frame_mirror_view = frame_mirror_view;
        fop.exposure_cut = exposure_cut_pending;
        exposure_cut_pending = false;
        fop.dof_active = pending_dof.active;
        fop.dof_near_focus = pending_dof.near_focus;
        fop.dof_far_focus = pending_dof.far_focus;
        fop.dof_near_scale = pending_dof.near_scale;
        fop.dof_radius_scale = pending_dof.radius_scale;
        fop.dof_car_z = (player_car_dof_target == source) ? player_car_dof_z : 0.f;
        fop.shadow_caster_count = uint32_t(interp.current->shadow_casters.size());
        fop.shadow_casters_target = shadow_casters_target;
        record_interp_filter(fop);
        return source;
    }
    const auto depth_image_probe = scene_depths.find(source);
    const bool photo_dof_enabled = interp.photo_active && photo_mode &&
        photo_mode->render_state().dof_mode != sgt::host::PhotoDofMode::off;
    const DofState active_dof = ((use_dof || photo_dof_enabled) && depth_image_probe != scene_depths.end() && depth_image_probe->second.texture)
        ? resolve_scene_dof(source, depth_image_probe->second.parked) : DofState{};
    const bool do_dof = active_dof.active;
    const bool same_dof = filtered_scene_dof == do_dof &&
        (!do_dof || (filtered_scene_dof_near == active_dof.near_focus &&
                     filtered_scene_dof_far == active_dof.far_focus &&
                     filtered_scene_dof_near_scale == active_dof.near_scale &&
                     filtered_scene_dof_radius_scale == active_dof.radius_scale));
    if (!interp.photo_active && filtered_scene_output && filtered_scene_source == source &&
        filtered_scene_revision == source_rev && filtered_scene_frame == guest_frame &&
        filtered_scene_width == width && filtered_scene_height == height &&
        same_dof)
    {
        modern_dof_applied = filtered_scene_dof;
        return filtered_scene_output;
    }
    modern_dof_applied = false;
    const unsigned orig_w = width, orig_h = height;
    const int selection = int(use_fxaa) | (int(use_cas) << 1) | (int(use_tonemap) << 2) | (int(use_bloom) << 3) | (int(use_exposure) << 4);
    if (selection != last_verified_filters && check_geometry)
    {
        log << "Xbox scene filter selection " << selection << ".\n" << std::flush;
        last_verified_filters = selection;
    }
    if (!use_exposure) exposure_update = 0;
    const auto depth_image = scene_depths.find(source);
    const bool parked = depth_image != scene_depths.end() && depth_image->second.parked;
    const bool race_depth = depth_image != scene_depths.end() && !parked;
    const unsigned full_w = width * target_scale(source), full_h = height * target_scale(source);
    const unsigned src_w = (source == active_dlss_scene_color && active_dlss_scene_w) ? active_dlss_scene_w : full_w;
    const unsigned src_h = (source == active_dlss_scene_color && active_dlss_scene_h) ? active_dlss_scene_h : full_h;
    const bool raw_indirect = (use_ssgi || use_rtgi) && depth_image != scene_depths.end() && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    if (raw_indirect && use_rtgi && !rtgi)
    {
        rtgi = std::make_unique<sgt::host::RtgiSystem>(device);
        if (!rtgi_logged_status)
        {
            log << rtgi->status_message() << "\n" << std::flush;
            rtgi_logged_status = true;
        }
    }
    const bool rtgi_active = raw_indirect && use_rtgi && rtgi && rtgi->supported();
    // The launcher disables SSGI when RTGI is selected. Use it on devices without DXR.
    const bool indirect = raw_indirect;

    const bool pbr_refl_targets_ready = use_pbr && depth_image != scene_depths.end() &&
        pbr_spec_target && pbr_spec_source == source && pbr_spec_depth == depth_image->second.texture &&
        pbr_spec_width == src_w && pbr_spec_height == src_h &&
        ssr_surface_target && ssr_surface_source == source && ssr_surface_depth == depth_image->second.texture &&
        ssr_surface_width == src_w && ssr_surface_height == src_h &&
        current_camera.valid && current_camera.projection[0] && current_camera.projection[5] &&
        current_camera.projection[11];
    // Path-Traced GI and SSR are mutually exclusive: RTGI disables SSR and uses DXR 1.1 RT reflections instead.
    const bool resolve_baseline = use_ssr && !rtgi_active && depth_image != scene_depths.end() && source == baseline_source &&
        depth_image->second.texture == baseline_depth && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    const bool ssr_pbr_ready = use_ssr && !rtgi_active && pbr_refl_targets_ready;
    const bool rt_refl_pbr_ready = rtgi_active && pbr_refl_targets_ready;
    const bool refl_pbr_ready = ssr_pbr_ready || rt_refl_pbr_ready;
    const bool resolve_ssr = ssr_pbr_ready || resolve_baseline || rt_refl_pbr_ready;
    if (resolve_ssr) ssr_frame = guest_frame;
    if ((!use_ssr || rtgi_active) && race_depth && check_geometry && ssr_apply.verified)
    {
        ssr_apply.verified = false;
        log << "Race bypassed screen-space reflections.\n" << std::flush;
    }
    const bool check_parked = parked && (showroom_ao_probe || (garage_capture && !awaiting_garage_probe));
    const bool check_velocity = check_geometry && !camera_velocity.verified && camera_moved && race_depth;
    const bool check_depth = check_geometry && race_depth && (!scene_depth.verified || check_velocity);
    const bool has_scene_velocity = depth_image != scene_depths.end() && scene_velocity &&
        velocity_source == source && velocity_depth == depth_image->second.texture &&
        velocity_width == src_w && velocity_height == src_h;
    const bool blur = !interp.photo_active && use_motion_blur && race_depth && (has_scene_velocity ? camera_continuous : camera_moved);
    if (check_geometry && !use_motion_blur && camera_moved && race_depth && !camera_blur.verified)
    {
        camera_blur.verified = true;
        log << "Moving race camera bypassed motion blur.\n" << std::flush;
    }
    const bool ao = use_gtao && ao_intensity > 0 && depth_image != scene_depths.end() && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5];
    if (!use_ssgi && !use_rtgi && race_depth && check_geometry && ssgi_apply.verified)
    {
        ssgi_apply.verified = false;
        log << "Race bypassed indirect lighting.\n" << std::flush;
    }
    if (check_parked && !use_gtao && !verified_parked_bypass && ao_apply.pipeline)
    {
        log << "Parked car depth bypassed ambient occlusion.\n" << std::flush;
        verified_parked_bypass = true;
    }
    if (check_geometry && !use_gtao && ao_apply.pipeline && race_depth && !verified_ao_bypass)
    {
        log << "Race depth bypassed ambient occlusion.\n" << std::flush;
        verified_ao_bypass = true;
    }
    const bool reconstruct = !interp.snapshot_replaying && !interp.photo_active && use_mirror && temporal_provider != "off" && depth_image != scene_depths.end() && current_camera.valid;
    if (reconstruct) ensure_temporal(full_w, full_h, log);
    const bool pre_dlss_scaled = reconstruct && temporal && temporal->active() && !check_geometry &&
        (unsigned(temporal->render_width()) < full_w || unsigned(temporal->render_height()) < full_h);
    const unsigned pre_w = pre_dlss_scaled ? unsigned(temporal->render_width()) : full_w;
    const unsigned pre_h = pre_dlss_scaled ? unsigned(temporal->render_height()) : full_h;
    const unsigned ao_w = (std::min)(pre_w, width * 2u), ao_h = (std::min)(pre_h, height * 2u);
    if ((ao || indirect) && (geom_frame != guest_frame || ao_geometry.width != ao_w || ao_geometry.height != ao_h))
    {
        const bool geom_cont = geom_frame && geom_frame + 1 == guest_frame && camera_continuous &&
            ao_geometry.width == ao_w && ao_geometry.height == ao_h;
        std::swap(ao_geometry, old_ao_geometry);
        geom_frame = guest_frame;
        if (ao)
        {
            ao_history_valid = geom_cont && ao_frame && ao_frame + 1 == guest_frame &&
                previous_ao_radius == ao_radius &&
                cortao && cortao->width() == ao_w && cortao->height() == ao_h;
            previous_ao_radius = ao_radius;
            ao_frame = guest_frame;
        }
        else ao_history_valid = false;
        if (indirect)
        {
            if (rtgi_active)
            {
                rtgi_history_valid = geom_cont && rtgi_frame && rtgi_frame + 1 == guest_frame &&
                    rtgi->width() == ao_w && rtgi->height() == ao_h;
                rtgi_frame = guest_frame;
                ssgi_history_valid = false;
            }
            else
            {
                ssgi_history_valid = geom_cont && ssgi_frame && ssgi_frame + 1 == guest_frame &&
                    ssgi_temporal.width == ao_w && ssgi_temporal.height == ao_h;
                std::swap(ssgi_temporal, old_ssgi_temporal);
                ssgi_frame = guest_frame;
                rtgi_history_valid = false;
            }
        }
        else
        {
            ssgi_history_valid = false;
            rtgi_history_valid = false;
        }
    }
    const bool shadows_ready = use_shadows && depth_image != scene_depths.end() &&
        (depth_image->second.key_light[3] > 0 || (stage_lighting.valid && stage_lighting.local_light_count > 0)) &&
        current_camera.valid && current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    const bool headlights_ready = use_modern_headlights() && race_depth && sampled_headlights.active &&
        sampled_headlights.count > 0u && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    const bool sss_active = !parked && shadows_ready && depth_image->second.key_light[3] > 0 && shadow_settings.screen_space_shadows_intensity > 0;
    if (!use_shadows && contact_apply.verified && ((check_geometry && race_depth) || check_parked) && !verified_contact_bypass)
    {
        verified_contact_bypass = true;
        contact_apply.verified = false;
        log << "Scene bypassed directional contact shadows.\n" << std::flush;
    }
    const bool shafts = use_shafts && race_depth && current_camera.valid && depth_image->second.key_light[3] > 0 &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    if (!use_shafts && race_depth && check_geometry && shafts_apply.verified)
    {
        shafts_apply.verified = false;
        log << "Race bypassed volumetric sun shafts.\n" << std::flush;
    }
    static const bool profile_gpu_passes = SDL_getenv("SGT_GPU_PASS_PROFILE") != nullptr;
    static const bool sync_gpu_passes = SDL_getenv("SGT_D3D12_SYNC_PASSES") != nullptr;
    static uint64_t gpu_prof_frames = 0;
    static std::map<std::string, uint64_t> gpu_prof_ns;
    static uint64_t gpu_prof_last_ns = 0;
    const SDL_PropertiesID gpu_props = profile_gpu_passes ? SDL_GetGPUDeviceProperties(device) : 0;
    const bool do_gpu_prof = profile_gpu_passes && race_depth;
    const bool do_pass_sync = do_gpu_prof || sync_gpu_passes;
    auto mark_pass = [&](const char* label)
    {
        last_gpu_pass = label;
        if (!do_pass_sync) return;
        submit_draws();
        if (!SDL_WaitForGPUIdle(device))
            throw std::runtime_error(std::string(SDL_GetError()) + " [after_gpu_pass=" + label + "]");
        if (do_gpu_prof)
        {
            const uint64_t now_gpu = uint64_t(SDL_GetNumberProperty(gpu_props, "sgt.gpu.elapsed_ns", 0));
            if (gpu_prof_frames >= 10 && gpu_prof_frames < 40 && now_gpu >= gpu_prof_last_ns)
                gpu_prof_ns[label] += (now_gpu - gpu_prof_last_ns);
            gpu_prof_last_ns = now_gpu;
        }
    };
    auto prof_mark = [&](const char* label) -> SDL_GPUCommandBuffer*
    {
        mark_pass(label);
        return draw_commands();
    };
    if (do_gpu_prof && gpu_prof_frames == 0)
    {
        submit_draws();
        SDL_WaitForGPUIdle(device);
        gpu_prof_last_ns = uint64_t(SDL_GetNumberProperty(gpu_props, "sgt.gpu.elapsed_ns", 0));
    }
    mark_pass("00_3d_scene_and_prior");
    if ((use_pbr || ao || indirect || shafts || headlights_ready) && depth_image != scene_depths.end() && current_camera.valid && current_camera.projection[11])
    {
        update_stage_sky_ibl(source, depth_image->second.texture, race_depth, depth_image->second.projection, width, height);
        mark_pass("01_sky_ibl");
    }
    bool has_split_shadows = false;
    if (use_shadows && !shadows_ready)
    {
        for (const auto& vp : split_shadow_viewports)
        {
            if (vp.color_target == source && vp.depth_target && vp.camera.valid &&
                vp.camera.projection[0] && vp.camera.projection[5] && vp.camera.projection[11] &&
                (vp.key_light[3] > 0.f || (stage_lighting.valid && stage_lighting.local_light_count > 0)))
            {
                has_split_shadows = true;
                break;
            }
        }
    }
    const bool do_fg = sgt::host::frame_generation::active() && orig_w >= 640 && orig_h >= 480 && !fg_prepared_frame &&
        depth_image != scene_depths.end() && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    if (!reconstruct && !do_fg && !selection && !shafts && !check_depth && !blur && !do_dof && !ao && !shadows_ready && !has_split_shadows && !headlights_ready && !indirect && !resolve_ssr) return source;
    const bool render_csm_for_shafts = !shadows_ready && shafts && depth_image != scene_depths.end();
    frame_shadows = {};
    if (shadows_ready || render_csm_for_shafts)
    {
        render_shadow_maps(source, depth_image->second, parked, render_csm_for_shafts);
        mark_pass("02_shadow_maps");
    }
    frame_headlights = {};
    if (headlights_ready)
    {
        render_headlight_shadow_maps(source);
        mark_pass("03_headlight_shadows");
    }
    const bool contact = shadows_ready && (frame_shadows.has_csm || frame_shadows.has_player || frame_shadows.has_point || sss_active);
    const unsigned motion_w = width, motion_h = height;
    width *= target_scale(source);
    height *= target_scale(source);
    const unsigned blur_vel_w = has_scene_velocity ? src_w : ao_w;
    const unsigned blur_vel_h = has_scene_velocity ? src_h : ao_h;
    const unsigned tiles_w = (blur_vel_w + 15) / 16, tiles_h = (blur_vel_h + 15) / 16;
    auto* input = source;
    if (!screen_pipeline) create_screen_pipeline();
    auto* pre_ao_scene = source;
    const auto now = SDL_GetTicksNS();
    const float dt = exposure_update ? float(double(now - exposure_update) / 1e9) : 0;
    const bool camera_cut = exposure_cut_pending && race_depth;
    const bool history = !camera_cut && exposure_update && dt < 0.5f && exposure_output.width == width && exposure_output.height == height;
    if (camera_cut) exposure_cut_pending = false;
    if (use_exposure)
    {
        // Swap the one-pixel targets so adaptation can sample the preceding exposure.
        std::swap(previous_exposure, adapt.output);
        exposure_update = now;
    }
    const bool extended_pre_tonemap = hdr_output || use_tonemap;
    std::array<float, 4> frame_mirror_rect{0, 0, 0, 0};
    if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0 && motion_w > 0 && motion_h > 0)
    {
        frame_mirror_rect = {float(frame_mirror_view.x) / float(motion_w), float(frame_mirror_view.y) / float(motion_h),
                             float(frame_mirror_view.x + frame_mirror_view.w) / float(motion_w), float(frame_mirror_view.y + frame_mirror_view.h) / float(motion_h)};
    }
    const unsigned ssr_w = (std::min)(pre_w, ao_w);
    const unsigned ssr_h = (std::min)(pre_h, ao_h);
    if (sss_active)
    {
        if (!contact_pipeline)
        {
            contact_pipeline = take_prewarmed_compute("screen_space_shadows");
            if (!contact_pipeline)
            {
                SDL_GPUComputePipelineCreateInfo info{};
                info.num_samplers = info.num_readwrite_storage_textures = info.num_uniform_buffers = 1;
                info.threadcount_x = 64;
                info.threadcount_y = info.threadcount_z = 1;
                contact_pipeline = load_compute(device, "screen_space_shadows", info);
            }
        }
        const unsigned sss_w = ssr_w;
        const unsigned sss_h = ssr_h;
        if (!contact_mask || contact_width != sss_w || contact_height != sss_h)
        {
            if (contact_mask) SDL_ReleaseGPUTexture(device, contact_mask);
            SDL_GPUTextureCreateInfo desc{};
            desc.type = SDL_GPU_TEXTURETYPE_2D;
            desc.format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
            desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            desc.width = sss_w;
            desc.height = sss_h;
            desc.layer_count_or_depth = desc.num_levels = 1;
            contact_mask = SDL_CreateGPUTexture(device, &desc);
            if (!contact_mask) throw std::runtime_error(SDL_GetError());
            contact_width = sss_w;
            contact_height = sss_h;
        }
        const auto& m = current_camera.projection;
        const auto& l = depth_image->second.key_light;
        float clip[4]{};
        for (unsigned col = 0; col < 4; ++col)
            clip[col] = l[0] * m[col] + l[1] * m[4 + col] + l[2] * m[8 + col];
        if (display_reversed_depth())
        {
            clip[2] = clip[3] - clip[2];
        }
        if (jitter_frame == guest_frame && temporal && temporal->active())
        {
            clip[0] += current_jitter_ndc[0] * clip[3];
            clip[1] += current_jitter_ndc[1] * clip[3];
        }
        sgt::host::render_contact_shadows(draw_commands(), contact_pipeline, depth_image->second.texture,
            point_sampler(), contact_mask, clip, sss_w, sss_h, shadow_settings, display_reversed_depth());
        mark_pass("04_bend_sss");
    }
    const auto pick_color_pool = [&](unsigned pw, unsigned ph, SDL_GPUTexture* a0,
                                     SDL_GPUTexture* a1, SDL_GPUTexture* a2,
                                     SDL_GPUTexture* a3) -> SDL_GPUTexture*
    {
        const bool full_pool = (pw == width && ph == height);
        auto& pool = full_pool ? filter_color_pool : pre_dlss_color_pool;
        auto& pool_w = full_pool ? filter_color_pool_w : pre_dlss_color_pool_w;
        auto& pool_h = full_pool ? filter_color_pool_h : pre_dlss_color_pool_h;
        if (pool_w != pw || pool_h != ph)
        {
            for (auto*& tex : pool)
            {
                if (tex) SDL_ReleaseGPUTexture(device, tex);
                tex = nullptr;
            }
            pool_w = pw;
            pool_h = ph;
        }
        for (auto*& tex : pool)
        {
            if (tex && tex != a0 && tex != a1 && tex != a2 && tex != a3)
                return tex;
        }
        for (auto*& tex : pool)
        {
            if (!tex)
            {
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = rgba_target_format;
                desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                             (rgba_target_format == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT ? SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE : 0u);
                desc.width = pw;
                desc.height = ph;
                desc.layer_count_or_depth = desc.num_levels = 1;
                tex = SDL_CreateGPUTexture(device, &desc);
                if (!tex) throw std::runtime_error(SDL_GetError());
                return tex;
            }
        }
        return pool[0];
    };
    if (has_split_shadows)
    {
        auto ensure_split_filter_pipeline = [&](SceneFilter& filter, const char* name, SDL_GPUTextureFormat fmt, unsigned samplers, unsigned storage)
        {
            if (filter.pipeline) return;
            filter.pipeline = take_prewarmed_graphics(filter_pipeline_key(name, fmt, 1u));
            if (filter.pipeline) return;
            auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
            auto fs = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1, storage);
            SDL_GPUColorTargetDescription color_desc{};
            color_desc.format = fmt;
            SDL_GPUGraphicsPipelineCreateInfo pipeline{};
            pipeline.vertex_shader = vs.get();
            pipeline.fragment_shader = fs.get();
            pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            pipeline.target_info.color_target_descriptions = &color_desc;
            pipeline.target_info.num_color_targets = 1u;
            filter.pipeline = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
            if (!filter.pipeline) throw std::runtime_error(SDL_GetError());
        };
        ensure_split_filter_pipeline(ao_geometry, "xbox_ao_geometry", SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, 2u, 0u);
        ensure_split_filter_pipeline(contact_apply, "xbox_contact_apply", rgba_target_format, 11u, 1u);
        if (!ao_geometry.output || ao_geometry.width != ao_w || ao_geometry.height != ao_h)
        {
            if (ao_geometry.output) SDL_ReleaseGPUTexture(device, ao_geometry.output);
            SDL_GPUTextureCreateInfo desc{};
            desc.type = SDL_GPU_TEXTURETYPE_2D;
            desc.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
            desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            desc.width = ao_geometry.width = ao_w;
            desc.height = ao_geometry.height = ao_h;
            desc.layer_count_or_depth = desc.num_levels = 1;
            ao_geometry.output = SDL_CreateGPUTexture(device, &desc);
            if (!ao_geometry.output) throw std::runtime_error(SDL_GetError());
        }
        auto* split_out = pick_color_pool(width, height, input, pre_ao_scene, source, nullptr);
        {
            auto* cmd = draw_commands();
            auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
            if (!copy_pass) throw std::runtime_error(SDL_GetError());
            SDL_GPUTextureLocation src_loc{};
            src_loc.texture = input;
            SDL_GPUTextureLocation dst_loc{};
            dst_loc.texture = split_out;
            SDL_CopyGPUTextureToTexture(copy_pass, &src_loc, &dst_loc, width, height, 1, false);
            SDL_EndGPUCopyPass(copy_pass);
        }
        const RaceCamera saved_camera = current_camera;
        const std::array<float, 16> saved_inv_view = current_inv_view;
        std::vector<ShadowCasterDraw> saved_casters = std::move(shadow_casters);
        SDL_GPUTexture* const saved_casters_target = shadow_casters_target;
        const auto saved_cascade_radius = stable_cascade_radius;
        const float saved_player_radius = stable_player_radius;
        const FrameShadows saved_frame_shadows = frame_shadows;
        bool any_split_applied = false;
        ensure_stage_ibl_resources();
        auto* const cmp_smp = ensure_shadow_compare_sampler();
        for (auto& vp : split_shadow_viewports)
        {
            if (vp.color_target != source || !vp.depth_target || !vp.camera.valid ||
                !vp.camera.projection[0] || !vp.camera.projection[5] || !vp.camera.projection[11])
                continue;
            if (vp.key_light[3] <= 0.f && !(stage_lighting.valid && stage_lighting.local_light_count > 0))
                continue;
            const unsigned slot_idx = (vp.slot >= 1u && vp.slot <= 6u) ? (vp.slot - 1u) : 0u;
            current_camera = vp.camera;
            current_inv_view = vp.inv_view;
            shadow_casters = std::move(vp.shadow_casters);
            shadow_casters_target = source;
            stable_cascade_radius = split_stable_cascade_radius[slot_idx];
            stable_player_radius = split_stable_player_radius[slot_idx];
            const SceneDepth vp_depth{vp.depth_target, vp.depth_projection, false, vp.sun_radiance, vp.key_light};
            render_shadow_maps(source, vp_depth, false, false);
            split_stable_cascade_radius[slot_idx] = stable_cascade_radius;
            split_stable_player_radius[slot_idx] = stable_player_radius;
            vp.shadow_casters = std::move(shadow_casters);
            if (!frame_shadows.has_csm && !frame_shadows.has_player && !frame_shadows.has_point)
                continue;
            const auto& m = vp.camera.projection;
            const auto& inv = vp.inv_view;
            const float vp_ndc_x = (vp.size_scale[0] > 0.f && std::abs(vp.viewport_offset[0]) < 4.f)
                ? (2.f * vp.viewport_offset[0] / vp.size_scale[0]) : 0.f;
            const float vp_ndc_y = (vp.size_scale[1] > 0.f && std::abs(vp.viewport_offset[1]) < 4.f)
                ? (-2.f * vp.viewport_offset[1] / vp.size_scale[1]) : 0.f;
            const float u0 = float(vp.clip.x) / float(orig_w);
            const float su = float(vp.clip.w) / float(orig_w);
            const float u1 = u0 + su;
            const float v0 = float(vp.clip.y) / float(orig_h);
            const float sv = float(vp.clip.h) / float(orig_h);
            const float v1 = v0 + sv;
            const std::array<float, 4> focal{
                su * std::abs(m[0] / m[11]),
                sv * std::abs(m[5] / m[11]),
                (u0 + u1 - 1.f) + su * (m[8] / m[11] + vp_ndc_x),
                (1.f - v0 - v1) + sv * (m[9] / m[11] + vp_ndc_y)};
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            const auto scale_scissor = [&](unsigned tw, unsigned th) -> SDL_Rect
            {
                const int x0 = std::clamp(int(std::floor(u0 * float(tw))), 0, int(tw));
                const int y0 = std::clamp(int(std::floor(v0 * float(th))), 0, int(th));
                const int x1 = std::clamp(int(std::ceil(u1 * float(tw))), x0, int(tw));
                const int y1 = std::clamp(int(std::ceil(v1 * float(th))), y0, int(th));
                return {x0, y0, (std::max)(1, x1 - x0), (std::max)(1, y1 - y0)};
            };
            // 1) Reconstruct view-space normals and linear depth for this split viewport.
            {
                auto* cmd = draw_commands();
                SDL_GPUColorTargetInfo target{};
                target.texture = ao_geometry.output;
                target.load_op = any_split_applied ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_DONT_CARE;
                target.store_op = SDL_GPU_STOREOP_STORE;
                auto* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
                if (!pass) throw std::runtime_error(SDL_GetError());
                const SDL_Rect sc = scale_scissor(ao_w, ao_h);
                SDL_SetGPUScissor(pass, &sc);
                SDL_BindGPUGraphicsPipeline(pass, ao_geometry.pipeline);
                const SDL_GPUTextureSamplerBinding geom_inputs[]{
                    {vp.depth_target, point_sampler()},
                    {vp.depth_target, point_sampler()}};
                SDL_BindGPUFragmentSamplers(pass, 0, geom_inputs, 2);
                const std::array<std::array<float, 4>, 4> geom_constants{
                    vp.depth_projection, focal, {1.f / float(ao_w), 1.f / float(ao_h), 0.f, 0.f}, {sx, sy, sz, 0.f}};
                SDL_PushGPUFragmentUniformData(cmd, 0, geom_constants.data(), sizeof(geom_constants));
                SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
                SDL_EndGPURenderPass(pass);
            }
            // 2) Apply cascaded sun shadows + focal car shadow map scissored to this split viewport.
            {
                auto* cmd = draw_commands();
                SDL_GPUColorTargetInfo target{};
                target.texture = split_out;
                target.load_op = SDL_GPU_LOADOP_LOAD;
                target.store_op = SDL_GPU_STOREOP_STORE;
                auto* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
                if (!pass) throw std::runtime_error(SDL_GetError());
                const SDL_Rect sc = scale_scissor(width, height);
                SDL_SetGPUScissor(pass, &sc);
                SDL_BindGPUGraphicsPipeline(pass, contact_apply.pipeline);
                auto* const csm_tex = sun_shadow_atlas ? sun_shadow_atlas : vp.depth_target;
                auto* const player_tex = player_shadow_map ? player_shadow_map : vp.depth_target;
                auto* const point_tex = point_shadow_atlas ? point_shadow_atlas : vp.depth_target;
                const SDL_GPUTextureSamplerBinding composite[]{
                    {input, point_sampler()},
                    {vp.depth_target, point_sampler()},
                    {vp.depth_target, point_sampler()},
                    {ao_geometry.output, screen_sampler},
                    {csm_tex, cmp_smp},
                    {player_tex, cmp_smp},
                    {ao_geometry.output, point_sampler()},
                    {point_tex, cmp_smp},
                    {ao_geometry.output, screen_sampler},
                    {ao_geometry.output, screen_sampler},
                    {ao_geometry.output, point_sampler()}};
                SDL_BindGPUFragmentSamplers(pass, 0, composite, 11);
                SDL_BindGPUFragmentStorageBuffers(pass, 0, &stage_ibl_buffer, 1);
                const unsigned flags = (frame_shadows.has_csm ? 1u : 0u) |
                                       (frame_shadows.has_player ? 2u : 0u) |
                                       (frame_shadows.has_point ? 32u : 0u);
                const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 3> {
                    const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                    const float sign = std::copysign(1.f, diagonal);
                    return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign};
                };
                const auto r_axis = axis(vp.camera, 0), u_axis = axis(vp.camera, 1), f_axis = axis(vp.camera, 2);
                const auto& sun = vp.key_light;
                const float sun_share = sun[3];
                const std::array<float, 4> constants[]{
                    {sun_share, float(ao_w), float(ao_h), float(width) / float(ao_w)},
                    vp.depth_projection,
                    focal,
                    {sx, sy, sz, float(flags)},
                    {sun[0] * sx, sun[1] * sy, sun[2] * sz, 0.f},
                    {0.f, 0.f, 0.f, 0.f},
                    {inv[0], inv[4], inv[8],  inv[12]},
                    {inv[1], inv[5], inv[9],  inv[13]},
                    {inv[2], inv[6], inv[10], inv[14]},
                    frame_shadows.sun_right,
                    frame_shadows.sun_up,
                    frame_shadows.sun_forward,
                    frame_shadows.sun_origins[0],
                    frame_shadows.sun_origins[1],
                    frame_shadows.sun_origins[2],
                    frame_shadows.sun_origins[3],
                    frame_shadows.sun_depth_ranges[0],
                    frame_shadows.sun_depth_ranges[1],
                    frame_shadows.sun_depth_ranges[2],
                    frame_shadows.sun_depth_ranges[3],
                    frame_shadows.player_origin,
                    frame_shadows.player_depth_range,
                    frame_shadows.point_pos,
                    frame_shadows.point_color,
                    frame_shadows.point_atten,
                    frame_shadows.point_proj,
                    {0.f, 0.f, 0.f, sun_share},
                    {r_axis[1], u_axis[1], f_axis[1], sun_share},
                    {sun[0] * sx, sun[1] * sy, sun[2] * sz, 0.f}};
                SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
                SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
                SDL_EndGPURenderPass(pass);
                any_split_applied = true;
            }
        }
        current_camera = saved_camera;
        current_inv_view = saved_inv_view;
        shadow_casters = std::move(saved_casters);
        shadow_casters_target = saved_casters_target;
        stable_cascade_radius = saved_cascade_radius;
        stable_player_radius = saved_player_radius;
        frame_shadows = saved_frame_shadows;
        if (any_split_applied)
        {
            input = split_out;
            mark_pass("02_split_shadows");
        }
    }
    struct Pass { SceneFilter* filter; bool enabled; const char* name; std::array<float, 4> params; unsigned w, h; unsigned samplers = 1; unsigned storage = 0; };
    // Calibrate auto-exposure bounds per stage: allow pulling down overly bright daytime
    // tracks to eliminate the washed-out Xbox look while preserving night/dusk mood and studio depth.
    const bool is_dark_stage = stage_lighting.valid && (stage_lighting.is_night || stage_lighting.has_headlights);
    // Continuous 0..1 shadow-protection weight: 0.0 on bright daytime/sunset courses,
    // up to 0.70 on shadowed dusk/overcast courses (low Bank 0 scenery daylight),
    // 1.0 on night/headlight stages, and 0.35 for studio/showroom interiors.
    const float dark_stage_weight = !stage_lighting.valid ? 0.25f
        : is_dark_stage ? 1.0f
        : stage_lighting.from_course_table
            ? std::clamp((0.55f - stage_lighting.scenery_strength) / 0.45f, 0.0f, 0.70f)
            : 0.35f;
    const float exposure_target_key = !stage_lighting.valid ? 0.120f
        : is_dark_stage ? 0.112f
        : stage_lighting.from_course_table
            ? (0.118f - 0.016f * std::clamp(stage_lighting.sun_strength, 0.0f, 1.0f))
            : 0.112f;
    const float exposure_min = stage_lighting.valid
        ? (is_dark_stage
            ? 0.65f
            : (stage_lighting.from_course_table ? 0.65f : 0.72f))
        : 0.65f;
    const float exposure_max = stage_lighting.valid
        ? (is_dark_stage
            ? 1.65f
            : (stage_lighting.from_course_table ? 1.06f : 1.00f))
        : 1.08f;
    const bool fuse_contact_ao = contact && ao && !check_geometry;
    const bool fuse_contact_ssgi = contact && indirect && !check_geometry;
    const bool fuse_ao_ssgi = !fuse_contact_ao && ao && indirect && !check_geometry;
    const bool fuse_tonemap_cas_linear = use_tonemap && use_cas && !check_geometry &&
        rgba_target_format == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    // The guest composites code values; light-dependent passes decode to linear
    // and re-encode their result. The UI is drawn after the display tone curve.
    const Pass passes[]{
        {&visible_reflection, resolve_baseline && race_depth && check_geometry && !visible_reflection.verified, "xbox_visible_reflection", {}, motion_w, motion_h, 2},
        {&ao_geometry, ao || contact || indirect || resolve_baseline || headlights_ready, "xbox_ao_geometry", {}, ao_w, ao_h, 2},
        {&scene_depth, check_depth, "xbox_scene_depth", check_depth ? depth_image->second.projection : std::array<float, 4>{}, 128, 96},
        {&camera_velocity, check_velocity, "xbox_camera_velocity", {}, 128, 96},
        {&race_velocity, (blur || (ao && ao_history_valid) || (indirect && (ssgi_history_valid || (rtgi_active && rtgi_history_valid)))) && !has_scene_velocity, "xbox_camera_velocity", {}, ao_w, ao_h},
        {&ssgi_trace, indirect && !rtgi_active, "xbox_ssgi_trace", {}, (ao_w + 1) / 2, (ao_h + 1) / 2, 3},
        {&ssgi_resolve, indirect && !rtgi_active, "xbox_ssgi_resolve", {}, ao_w, ao_h, 2},
        {&ssgi_temporal, indirect && !rtgi_active, "xbox_ssgi_temporal", {}, ao_w, ao_h, 5},
        {&contact_apply, contact, "xbox_contact_apply", {}, pre_w, pre_h, 11, 1},
        {&ao_apply, ao && !fuse_contact_ao, "xbox_ao_apply", {}, pre_w, pre_h, 6, 1},
        {&ssgi_apply, indirect && !fuse_contact_ssgi && !fuse_ao_ssgi, "xbox_ssgi_apply", {}, pre_w, pre_h, 6},
        {&headlights_apply, headlights_ready, "xbox_headlights_apply", {}, pre_w, pre_h, 5, 1},
        {&ssr_apply, resolve_ssr, "xbox_ssr_apply", {}, pre_w, pre_h, 7},
        {&shafts_trace, shafts, "xbox_shafts_trace", {}, (ao_w + 1) / 2, (ao_h + 1) / 2, 3},
        {&shafts_apply, shafts, "xbox_shafts_apply", {}, pre_w, pre_h, 3, 1},
        {&temporal_output, reconstruct, "xbox_temporal_output", frame_mirror_rect, width, height, 2},
        {&fxaa, use_fxaa, "fxaa", {1.f / width, 1.f / height, float(extended_scene_active()), 0}, width, height},
        {&motion_tiles, blur, "motion_tile", {}, tiles_w, tiles_h},
        {&motion_neighbors, blur, "motion_neighbor", {}, tiles_w, tiles_h},
        {&camera_blur, blur, "xbox_camera_blur", {}, width, height, 5},
        {&dof_composite, do_dof, "dof_composite", {}, width, height, 4},
        {&percentile, use_exposure, "exposure_percentile", {}, 1, 1, 0, 1},
        {&adapt, use_exposure, "exposure_adapt", {dt, float(history), exposure_min, exposure_max}, 1, 1, 2},
        // When GT7 tonemapping is active, fuse exposure + bloom composite directly into gt7_output
        // to eliminate two full-resolution RGBA16F passes and redundant sRGB round-trips.
        {&exposure_output, use_exposure && !use_tonemap, "exposure_output", {0, 0, 0, float(extended_pre_tonemap)}, width, height, 2},
        {&bloom_composite, use_bloom && !use_tonemap, "bloom_composite", {0, 0, float(extended_pre_tonemap), 0}, width, height, 2},
        {&tonemap, use_tonemap, "gt7_output", {float(hdr_output), paper_white_nits * display_headroom, paper_white_nits, 1.f}, width, height, 3},
        {&cas, use_cas && !fuse_tonemap_cas_linear, "cas", {float(width), float(height), fuse_tonemap_cas_linear ? 2.f : 0.f, display_headroom}, width, height},
    };
    bool reconstructed = false;
    bool temporal_fused_into_blur = false;
    SDL_GPUTexture* temporal_orig_source = nullptr;
    SDL_GPUTexture* cortao_output = nullptr;
    SDL_GPUTexture* rtgi_output = nullptr;
    SDL_GPUTexture* rtgi_refl_output = nullptr;
    bool rtgi_ran = false;
    std::vector<uint32_t> reference_depth;
    for (const auto& [filter, enabled, name, params, w, h, samplers, storage] : passes)
    {
        if (!enabled || (filter == &fxaa && reconstructed)) continue;
        auto* alpha_source = input;
        if (rtgi_active && !rtgi_ran && (filter == &contact_apply || filter == &ao_apply || filter == &ssgi_apply))
        {
            rtgi_ran = true;
            if (course_shadow_cache.valid && course_shadow_cache.rt_revision != rtgi_uploaded_course_revision)
            {
                rtgi->set_static_course(&course_shadow_cache.rt_mesh);
                rtgi_uploaded_course_revision = course_shadow_cache.rt_revision;
            }
            else if (!course_shadow_cache.valid && rtgi_uploaded_course_revision != 0)
            {
                rtgi->set_static_course(nullptr);
                rtgi_uploaded_course_revision = 0;
            }

            const auto& m = current_camera.projection;
            const auto& inv = current_inv_view;
            const bool scene_jittered = jitter_frame == guest_frame && temporal && temporal->active();
            const float jx_ndc = scene_jittered ? current_jitter_ndc[0] : 0.f;
            const float jy_ndc = scene_jittered ? current_jitter_ndc[1] : 0.f;
            const float old_jx_ndc = scene_jittered ? previous_jitter_ndc[0] : 0.f;
            const float old_jy_ndc = scene_jittered ? previous_jitter_ndc[1] : 0.f;
            const float vp_ndc_x = (current_size_scale[0] > 0.f && std::abs(current_viewport_offset[0]) < 4.f)
                ? (2.f * current_viewport_offset[0] / current_size_scale[0]) : 0.f;
            const float vp_ndc_y = (current_size_scale[1] > 0.f && std::abs(current_viewport_offset[1]) < 4.f)
                ? (-2.f * current_viewport_offset[1] / current_size_scale[1]) : 0.f;
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 3>
            {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign};
            };
            const auto& prev_cam = previous_camera.valid ? previous_camera : current_camera;

            sgt::host::RtgiFrameParams rp{};
            rp.projection = {std::abs(m[0] / m[11]), std::abs(m[5] / m[11]),
                             m[8] / m[11] + jx_ndc + vp_ndc_x, m[9] / m[11] + jy_ndc + vp_ndc_y};
            rp.view_sign = {std::copysign(1.f, m[0]), std::copysign(1.f, m[5]), std::copysign(1.f, m[11]),
                            parked ? 45.0f : 140.0f};
            rp.inv_view_row0 = {inv[0], inv[4], inv[8],  inv[12]};
            rp.inv_view_row1 = {inv[1], inv[5], inv[9],  inv[13]};
            rp.inv_view_row2 = {inv[2], inv[6], inv[10], inv[14]};
            {
                using namespace DirectX;
                const XMMATRIX cur_v = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(current_camera.view.data()));
                const XMMATRIX cur_p = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(current_camera.projection.data()));
                XMFLOAT4X4 vp_m{};
                XMStoreFloat4x4(&vp_m, cur_v * cur_p);
                const float* vp = &vp_m._11;
                rp.view_proj_row0 = {vp[0], vp[4], vp[8],  vp[12]};
                rp.view_proj_row1 = {vp[1], vp[5], vp[9],  vp[13]};
                rp.view_proj_row2 = {vp[2], vp[6], vp[10], vp[14]};
                rp.view_proj_row3 = {vp[3], vp[7], vp[11], vp[15]};
                // Match the viewport and jitter used to reconstruct the world position.
                // Both the reflection hit and next frame's reprojection use this matrix.
                for (unsigned i = 0; i < 4; ++i)
                {
                    rp.view_proj_row0[i] += (vp_ndc_x + jx_ndc) * rp.view_proj_row3[i];
                    rp.view_proj_row1[i] += (vp_ndc_y + jy_ndc) * rp.view_proj_row3[i];
                }
            }
            const auto cr = axis(current_camera, 0), cu = axis(current_camera, 1), cf = axis(current_camera, 2);
            const auto pr = axis(prev_cam, 0), pu = axis(prev_cam, 1), pf = axis(prev_cam, 2);
            const float vel_z_scale = has_scene_velocity ? 1.f : std::abs(prev_cam.projection[11]);
            const bool cam_static = camera_continuous && !camera_moved;
            rp.cam_right = {cr[0], cr[1], cr[2], jx_ndc};
            rp.cam_up = {cu[0], cu[1], cu[2], jy_ndc};
            rp.cam_forward = {cf[0], cf[1], cf[2], vel_z_scale};
            rp.old_cam_right = {pr[0], pr[1], pr[2], old_jx_ndc};
            rp.old_cam_up = {pu[0], pu[1], pu[2], old_jy_ndc};
            rp.old_cam_forward = {pf[0], pf[1], pf[2], cam_static ? 1.f : 0.f};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                rp.mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                                  float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            if (stage_lighting.valid)
            {
                // Physically balanced daylight sun irradiance so off-screen sunlit asphalt, cars,
                // and walls radiate rich warm bounce light cleanly without 1-spp fireflies.
                const float sun_scale = stage_lighting.is_night ? 0.72f : (5.40f * (std::max)(stage_lighting.sun_strength, 0.55f));
                rp.sun_dir_strength = {stage_lighting.sun_world_dir[0], stage_lighting.sun_world_dir[1], stage_lighting.sun_world_dir[2],
                                       stage_lighting.sun_strength};
                rp.sun_color_shadow = {stage_lighting.sun_diffuse_linear[0] * sun_scale,
                                       stage_lighting.sun_diffuse_linear[1] * sun_scale,
                                       stage_lighting.sun_diffuse_linear[2] * sun_scale,
                                       stage_lighting.direct_share};
                const auto& sky = stage_lighting.fallback_sky_linear;
                const auto& gnd = stage_lighting.fallback_ground_linear;
                const float sky_gain = stage_lighting.is_night ? 0.50f : (parked ? 0.95f : 1.25f);
                rp.sky_zenith = {sky[0] * sky_gain, sky[1] * sky_gain, sky[2] * sky_gain, 1.0f};
                rp.sky_horizon = {(sky[0] * 0.72f + stage_lighting.sun_diffuse_linear[0] * 0.28f) * sky_gain,
                                  (sky[1] * 0.72f + stage_lighting.sun_diffuse_linear[1] * 0.28f) * sky_gain,
                                  (sky[2] * 0.72f + stage_lighting.sun_diffuse_linear[2] * 0.28f) * sky_gain,
                                  stage_lighting.is_night ? 1.0f : 0.0f};
                rp.sky_sun_side = {(sky[0] * 0.45f + stage_lighting.sun_diffuse_linear[0] * 0.55f) * sky_gain,
                                   (sky[1] * 0.45f + stage_lighting.sun_diffuse_linear[1] * 0.55f) * sky_gain,
                                   (sky[2] * 0.45f + stage_lighting.sun_diffuse_linear[2] * 0.55f) * sky_gain,
                                   parked ? 1.0f : 0.0f};
                rp.sky_ground = {gnd[0] * 0.95f, gnd[1] * 0.95f, gnd[2] * 0.95f, 1.0f};
                rp.local_light_count = (std::min)(stage_lighting.local_light_count, 4u);
                for (uint32_t li = 0; li < rp.local_light_count; ++li)
                {
                    const auto& sl = stage_lighting.local_lights[li];
                    rp.local_lights[li].pos_range = {sl.world_pos[0], sl.world_pos[1], sl.world_pos[2], sl.range};
                    rp.local_lights[li].color_type = {sl.diffuse_linear[0] * (parked ? 1.65f : 2.60f), sl.diffuse_linear[1] * (parked ? 1.65f : 2.60f), sl.diffuse_linear[2] * (parked ? 1.65f : 2.60f), float(sl.type)};
                    rp.local_lights[li].dir_atten = {sl.world_dir[0], sl.world_dir[1], sl.world_dir[2], sl.attenuation[0]};
                    rp.local_lights[li].atten_extra = {sl.attenuation[1], sl.attenuation[2], sl.weight, 0.0f};
                }
            }
            else
            {
                auto kl = depth_image->second.key_light;
                if (kl[3] <= 0.f && last_course_key_light[3] > 0.f) kl = last_course_key_light;
                float wx = kl[0] * inv[0] + kl[1] * inv[4] + kl[2] * inv[8];
                float wy = kl[0] * inv[1] + kl[1] * inv[5] + kl[2] * inv[9];
                float wz = kl[0] * inv[2] + kl[1] * inv[6] + kl[2] * inv[10];
                const float wlen = std::sqrt(wx * wx + wy * wy + wz * wz);
                if (wlen > 1e-5f) { wx /= wlen; wy /= wlen; wz /= wlen; }
                else { wx = 0.25f; wy = 0.90f; wz = 0.35f; }
                const auto& sr = depth_image->second.sun_radiance;
                rp.sun_dir_strength = {wx, wy, wz, kl[3] > 0.f ? kl[3] : 0.75f};
                rp.sun_color_shadow = {sr[0] * 1.65f, sr[1] * 1.65f, sr[2] * 1.65f, kl[3]};
                rp.sky_zenith = {0.20f, 0.28f, 0.42f, 1.0f};
                rp.sky_horizon = {0.32f, 0.36f, 0.42f, 0.0f};
                rp.sky_sun_side = {0.42f, 0.38f, 0.34f, parked ? 1.0f : 0.0f};
                rp.sky_ground = {0.08f, 0.08f, 0.09f, 1.0f};
            }
            if (headlights_ready && frame_headlights.active && frame_headlights.count > 0u)
            {
                rp.headlight_count = (std::min)(frame_headlights.count, 6u);
                for (uint32_t hi = 0; hi < rp.headlight_count; ++hi)
                {
                    const auto& l = frame_headlights.lamps[hi];
                    const float px = l.eye[0] * inv[0] + l.eye[1] * inv[4] + l.eye[2] * inv[8] + inv[12];
                    const float py = l.eye[0] * inv[1] + l.eye[1] * inv[5] + l.eye[2] * inv[9] + inv[13];
                    const float pz = l.eye[0] * inv[2] + l.eye[1] * inv[6] + l.eye[2] * inv[10] + inv[14];
                    float fx = l.forward[0] * inv[0] + l.forward[1] * inv[4] + l.forward[2] * inv[8];
                    float fy = l.forward[0] * inv[1] + l.forward[1] * inv[5] + l.forward[2] * inv[9];
                    float fz = l.forward[0] * inv[2] + l.forward[1] * inv[6] + l.forward[2] * inv[10];
                    const float fl = std::sqrt(fx * fx + fy * fy + fz * fz);
                    if (fl > 1e-5f) { fx /= fl; fy /= fl; fz /= fl; }
                    float rx = l.right[0] * inv[0] + l.right[1] * inv[4] + l.right[2] * inv[8];
                    float ry = l.right[0] * inv[1] + l.right[1] * inv[5] + l.right[2] * inv[9];
                    float rz = l.right[0] * inv[2] + l.right[1] * inv[6] + l.right[2] * inv[10];
                    const float rl = std::sqrt(rx * rx + ry * ry + rz * rz);
                    if (rl > 1e-5f) { rx /= rl; ry /= rl; rz /= rl; }
                    rp.headlights[hi].pos_half_sep = {px, py, pz, l.half_sep};
                    rp.headlights[hi].fwd_intensity = {fx, fy, fz, l.intensity * frame_headlights.beam_scale};
                    rp.headlights[hi].right_pad = {rx, ry, rz, 0.0f};
                }
            }
            const bool pbr_spec_valid_rt = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const uint32_t cur_scene = stage_lighting.valid ? stage_lighting.scene_id : 0u;
            const uint32_t cur_course = stage_lighting.valid ? stage_lighting.course_id : 0u;
            const bool cache_reset = (cur_scene != rtgi_last_scene_id || cur_course != rtgi_last_course_id || camera_cut);
            rtgi_last_scene_id = cur_scene;
            rtgi_last_course_id = cur_course;
            rp.frame_index = uint32_t(guest_frame);
            rp.history_valid = rtgi_history_valid;
            rp.pbr_spec_valid = pbr_spec_valid_rt;
            rp.reset_radiance_cache = cache_reset;

            const bool ssr_surface_valid_rt = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            auto* const vel_tex = has_scene_velocity ? scene_velocity : race_velocity.output;
            const sgt::host::RtDynamicMesh* dyn_mesh =
                (rt_dynamic_target == source && !rt_dynamic_mesh.indices.empty()) ? &rt_dynamic_mesh : nullptr;
            rtgi_output = rtgi->render(draw_commands(),
                                       input,
                                       ao_geometry.output,
                                       rtgi_history_valid ? old_ao_geometry.output : nullptr,
                                       vel_tex,
                                       pbr_spec_valid_rt ? pbr_spec_target : nullptr,
                                       ssr_surface_valid_rt ? ssr_surface_target : nullptr,
                                       ao_w, ao_h,
                                       rp,
                                       dyn_mesh);
            rtgi_refl_output = rtgi->reflection_output();
            mark_pass("03b_rtgi_probes");
        }
        if (ao && !cortao_output && (filter == &contact_apply || filter == &ao_apply))
        {
            if (!cortao || cortao->width() != ao_w || cortao->height() != ao_h)
            {
                cortao = std::make_unique<sgt::host::Cortao>(device, ao_w, ao_h);
                ao_history_valid = false;
            }
            const auto& m = current_camera.projection;
            const bool scene_jittered = jitter_frame == guest_frame && temporal && temporal->active();
            const float jx_ndc = scene_jittered ? current_jitter_ndc[0] : 0.f;
            const float jy_ndc = scene_jittered ? current_jitter_ndc[1] : 0.f;
            const float old_jx_ndc = scene_jittered ? previous_jitter_ndc[0] : 0.f;
            const float old_jy_ndc = scene_jittered ? previous_jitter_ndc[1] : 0.f;
            const float vp_ndc_x = (current_size_scale[0] > 0.f && std::abs(current_viewport_offset[0]) < 4.f)
                ? (2.f * current_viewport_offset[0] / current_size_scale[0]) : 0.f;
            const float vp_ndc_y = (current_size_scale[1] > 0.f && std::abs(current_viewport_offset[1]) < 4.f)
                ? (-2.f * current_viewport_offset[1] / current_size_scale[1]) : 0.f;
            const float prev_vp_ndc_x = (previous_size_scale[0] > 0.f && std::abs(previous_viewport_offset[0]) < 4.f)
                ? (2.f * previous_viewport_offset[0] / previous_size_scale[0]) : vp_ndc_x;
            const float prev_vp_ndc_y = (previous_size_scale[1] > 0.f && std::abs(previous_viewport_offset[1]) < 4.f)
                ? (-2.f * previous_viewport_offset[1] / previous_size_scale[1]) : vp_ndc_y;
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 4>
            {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign, 0.f};
            };
            const auto& prev_cam = previous_camera.valid ? previous_camera : current_camera;
            sgt::host::CortaoParams cp{};
            cp.projection = {std::abs(m[0] / m[11]), std::abs(m[5] / m[11]),
                             m[8] / m[11] + jx_ndc + vp_ndc_x, m[9] / m[11] + jy_ndc + vp_ndc_y};
            cp.cam_right = axis(current_camera, 0);
            cp.cam_up = axis(current_camera, 1);
            cp.cam_forward = axis(current_camera, 2);
            cp.old_right = axis(prev_cam, 0);
            cp.old_up = axis(prev_cam, 1);
            cp.old_forward = axis(prev_cam, 2);
            {
                using namespace DirectX;
                const float sx = std::copysign(1.f, m[0]);
                const float sy = std::copysign(1.f, m[5]);
                const float sz = std::copysign(1.f, m[11]);
                const XMMATRIX scale_pos_z = XMMatrixScaling(sx, sy, sz);
                const XMMATRIX inv_v = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(current_inv_view.data()));
                const XMMATRIX old_v = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(prev_cam.view.data()));
                const XMMATRIX old_p = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(prev_cam.projection.data()));
                XMFLOAT4X4 vp_mat{};
                XMStoreFloat4x4(&vp_mat, scale_pos_z * inv_v * old_v * old_p);
                std::memcpy(cp.view_to_prev_clip.data(), &vp_mat, sizeof(vp_mat));
            }
            cp.jitter = {jx_ndc, jy_ndc, old_jx_ndc, old_jy_ndc};
            cp.radius = ao_radius;
            cp.vel_z_scale = has_scene_velocity ? 1.f : std::abs(prev_cam.projection[11]);
            cp.prev_proj_m11 = std::abs(prev_cam.projection[11]);
            cp.prev_vp_ndc_x = prev_vp_ndc_x;
            cp.prev_vp_ndc_y = prev_vp_ndc_y;
            cp.frame_index = uint32_t(guest_frame);
            cp.bent_normals = ao_bent_normals;
            cp.reset_history = !ao_history_valid;
            cp.camera_static = camera_continuous && !camera_moved;
            cp.has_scene_velocity = has_scene_velocity;
            auto* const vel_tex = has_scene_velocity ? scene_velocity : race_velocity.output;
            sgt::host::Cortao::PassCheckpoint cortao_cp = prof_mark;
            cortao_output = cortao->render(draw_commands(), ao_geometry.output,
                                           ao_history_valid ? old_ao_geometry.output : nullptr,
                                           vel_tex, cp, cortao_cp);
            if (race_depth && check_geometry && !verified_ao_history)
            {
                const auto combined = read_target(cortao_output, ao_w, ao_h, false, 2);
                const auto half_to_float = [](uint16_t hv) -> float
                {
                    const uint32_t sign = (uint32_t(hv) & 0x8000u) << 16;
                    uint32_t exp = (hv >> 10) & 0x1fu, mant = hv & 0x3ffu;
                    uint32_t bits = 0;
                    if (exp == 0)
                    {
                        if (mant)
                        {
                            exp = 113;
                            while (!(mant & 0x400u)) { mant <<= 1; --exp; }
                            bits = sign | (exp << 23) | ((mant & 0x3ffu) << 13);
                        }
                        else bits = sign;
                    }
                    else if (exp == 31) bits = sign | 0x7f800000u | (mant << 13);
                    else bits = sign | ((exp + 112u) << 23) | (mant << 13);
                    float f;
                    std::memcpy(&f, &bits, sizeof(f));
                    return f;
                };
                unsigned occluded = 0;
                for (size_t i = 0; i < combined.size(); i += 2)
                {
                    const float sample = half_to_float(uint16_t(combined[i] & 0xffffu));
                    if (!std::isfinite(sample) || sample < 0.f || sample > 1.f)
                        throw std::runtime_error("Invalid race ambient visibility");
                    if (sample < 0.95f) ++occluded;
                }
                if (occluded >= 16)
                {
                    verified_ao_history = true;
                    log << "Spartan CORTAO occluded " << occluded << " race samples cleanly.\n" << std::flush;
                }
            }
        }
        if (filter == &ssr_apply)
        {
            if (rtgi_active)
            {
                if (!rtgi_refl_output || !rt_refl_pbr_ready) continue;
            }
            else
            {
                sgt::host::ScreenSpaceReflections::PassCheckpoint ssr_cp = prof_mark;
                auto* ssr_out = pick_color_pool(w, h, input, pre_ao_scene, source, nullptr);
                input = apply_fidelityfx_ssr(input, source, depth_image->second.texture, depth_image->second.projection,
                                             ssr_w, ssr_h, w, h, ssr_out, parked, ssr_pbr_ready, resolve_baseline,
                                             has_scene_velocity, frame_mirror_rect, log, ssr_cp);
                continue;
            }
        }
        if (filter == &dof_composite)
        {
            const std::array<float, 4> dof_jitter = (reconstructed && temporal && temporal->active())
                ? std::array<float, 4>{current_jitter[0] / float(temporal->render_width()),
                                       current_jitter[1] / float(temporal->render_height()), 0.f, 0.f}
                : std::array<float, 4>{};
            auto* dof_out = pick_color_pool(w, h, input, pre_ao_scene, source, nullptr);
            input = apply_depth_of_field(input, depth_image->second.texture, depth_image->second.projection,
                                         dof_jitter, active_dof, w, h, dof_out);
            modern_dof_applied = true;
            mark_pass("dof");
            continue;
        }
        if (filter == &motion_tiles)
        {
            if (!motion_tile_compute)
            {
                motion_tile_compute = take_prewarmed_compute("motion_tile");
                if (!motion_tile_compute)
                {
                    SDL_GPUComputePipelineCreateInfo info{};
                    info.num_samplers = 1;
                    info.num_readwrite_storage_textures = 1;
                    info.num_uniform_buffers = 1;
                    info.threadcount_x = info.threadcount_y = 8;
                    info.threadcount_z = 1;
                    motion_tile_compute = load_compute(device, "motion_tile", info);
                }
            }
            if (!filter->output || w != filter->width || h != filter->height)
            {
                if (filter->output) SDL_ReleaseGPUTexture(device, filter->output);
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
                desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
                desc.width = w;
                desc.height = h;
                desc.layer_count_or_depth = desc.num_levels = 1;
                filter->output = SDL_CreateGPUTexture(device, &desc);
                if (!filter->output) throw std::runtime_error(SDL_GetError());
                filter->width = w;
                filter->height = h;
            }
            auto* const active_velocity = has_scene_velocity ? scene_velocity : race_velocity.output;
            const std::array<float, 4> jitter_uv = (reconstructed && temporal && temporal->active())
                ? std::array<float, 4>{current_jitter[0] / float(temporal->render_width()),
                                       current_jitter[1] / float(temporal->render_height()), 0, 0}
                : std::array<float, 4>{};
            const float tick_rate = current_camera.tick_rate ? float(current_camera.tick_rate) : 60.f;
            const std::array<float, 4> settings[]{
                {float(blur_vel_w), float(blur_vel_h), float(width), float(height)},
                {(tick_rate / 240.f) * interp_blur_scale, 32.f, 0, float(hdr_output)}, jitter_uv, depth_image->second.projection};
            auto* cmd = draw_commands();
            const SDL_GPUStorageTextureReadWriteBinding out_binding{filter->output, 0, 0, false};
            auto* cpass = SDL_BeginGPUComputePass(cmd, &out_binding, 1, nullptr, 0);
            if (!cpass)
            {
                const std::string error = SDL_GetError();
                cancel_draws();
                throw std::runtime_error(error);
            }
            SDL_BindGPUComputePipeline(cpass, motion_tile_compute);
            const SDL_GPUTextureSamplerBinding in_binding{active_velocity, point_sampler()};
            SDL_BindGPUComputeSamplers(cpass, 0, &in_binding, 1);
            SDL_PushGPUComputeUniformData(cmd, 0, settings, sizeof(settings));
            SDL_DispatchGPUCompute(cpass, w, h, 1);
            SDL_EndGPUComputePass(cpass);
            mark_pass(name);
            continue;
        }
        if (filter == &tonemap && fuse_tonemap_cas_linear)
        {
            SDL_GPUTexture* bloom_pyramid = nullptr;
            if (use_bloom)
            {
                SDL_GPUTexture* bloom_exp = use_exposure ? adapt.output : nullptr;
                bloom_pyramid = build_bloom_pyramid(input, width, height, bloom_exp);
                mark_pass("bloom_pyramid");
            }
            if (use_exposure)
            {
                exposure_output.width = width;
                exposure_output.height = height;
            }
            if (!gt7_cas_fused_compute)
            {
                gt7_cas_fused_compute = take_prewarmed_compute("gt7_cas_fused");
                if (!gt7_cas_fused_compute)
                {
                    SDL_GPUComputePipelineCreateInfo info{};
                    info.num_samplers = 3;
                    info.num_readwrite_storage_textures = 1;
                    info.num_uniform_buffers = 1;
                    info.threadcount_x = info.threadcount_y = 16;
                    info.threadcount_z = 1;
                    gt7_cas_fused_compute = load_compute(device, "gt7_cas_fused", info);
                }
            }
            auto* pass_output = pick_color_pool(w, h, input, pre_ao_scene, alpha_source, source);
            filter->width = w;
            filter->height = h;
            const std::array<float, 4> fused_constants[]{
                params,
                {use_exposure ? 1.f : 0.f, use_bloom ? 1.f : 0.f, dark_stage_weight, display_headroom},
                {float(w), float(h), 1.f / float(w), 1.f / float(h)}};
            auto* cmd = draw_commands();
            const SDL_GPUStorageTextureReadWriteBinding out_binding{pass_output, 0, 0, false};
            auto* cpass = SDL_BeginGPUComputePass(cmd, &out_binding, 1, nullptr, 0);
            if (!cpass)
            {
                const std::string error = SDL_GetError();
                cancel_draws();
                throw std::runtime_error(error);
            }
            SDL_BindGPUComputePipeline(cpass, gt7_cas_fused_compute);
            const SDL_GPUTextureSamplerBinding fused_inputs[]{
                {input, point_sampler()},
                {use_exposure ? adapt.output : input, point_sampler()},
                {use_bloom && bloom_pyramid ? bloom_pyramid : input, screen_sampler}};
            SDL_BindGPUComputeSamplers(cpass, 0, fused_inputs, 3);
            SDL_PushGPUComputeUniformData(cmd, 0, fused_constants, sizeof(fused_constants));
            SDL_DispatchGPUCompute(cpass, (w + 15u) / 16u, (h + 15u) / 16u, 1u);
            SDL_EndGPUComputePass(cpass);
            input = pass_output;
            mark_pass("gt7_cas_fused");
            continue;
        }
        if (filter == &temporal_output)
        {
            sgt::host::ScreenSpaceReflections::PassCheckpoint t_cp = prof_mark;
            auto* result = reconstruct_scene(input, depth_image->second.texture, w, h, frame_mirror_rect, log, t_cp);
            mark_pass("temporal.dlss");
            if (!result) continue;
            input = result;
            reconstructed = true;
            // Fuse temporal sRGB output, alpha restore, and mirror preservation directly into
            // xbox_camera_blur to eliminate a full-resolution RGBA16F pass and per-tap sRGB decodes.
            if (blur && !check_geometry)
            {
                temporal_fused_into_blur = true;
                temporal_orig_source = pre_dlss_scaled ? source : alpha_source;
                continue;
            }
        }
        const bool first_camera_blur = filter == &camera_blur && !filter->pipeline;
        const bool velocity = filter == &camera_velocity || filter == &race_velocity;
        const bool tiles = filter == &motion_tiles || filter == &motion_neighbors;
        const bool baseline_pass = filter == &visible_reflection;
        const bool ao_surface = filter == &ao_geometry;
        const bool ssgi_pass = filter == &ssgi_trace || filter == &ssgi_resolve || filter == &ssgi_temporal;
        const bool float_color_pass = filter == &bloom_composite || filter == &exposure_output;
        const bool intermediate = baseline_pass || filter == &shafts_trace || ssgi_pass || ao_surface || tiles || velocity || filter == &scene_depth || filter == &percentile || filter == &adapt;
        const auto format = (filter == &shafts_trace || ssgi_pass || float_color_pass) ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT : (ao_surface || baseline_pass) ? SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT : tiles ? SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT : velocity ? SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT : intermediate ? SDL_GPU_TEXTUREFORMAT_R32_FLOAT : rgba_target_format;
        if (!filter->pipeline)
        {
            const unsigned num_targets = 1u;
            filter->pipeline = take_prewarmed_graphics(filter_pipeline_key(name, format, num_targets));
            if (!filter->pipeline)
            {
                auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
                auto fs = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1, storage);
                SDL_GPUColorTargetDescription colors[1]{};
                colors[0].format = format;
                SDL_GPUGraphicsPipelineCreateInfo pipeline{};
                pipeline.vertex_shader = vs.get();
                pipeline.fragment_shader = fs.get();
                pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
                pipeline.target_info.color_target_descriptions = colors;
                pipeline.target_info.num_color_targets = num_targets;
                filter->pipeline = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
                if (!filter->pipeline) throw std::runtime_error(SDL_GetError());
            }
        }
        const bool use_color_pool = !intermediate && format == rgba_target_format;
        SDL_GPUTexture* pass_output = nullptr;
        if (use_color_pool)
        {
            auto* const keep_tex = (filter == &camera_blur && temporal_fused_into_blur && temporal_orig_source)
                ? temporal_orig_source : alpha_source;
            pass_output = pick_color_pool(w, h, input, pre_ao_scene, keep_tex, source);
            filter->width = w;
            filter->height = h;
        }
        else
        {
            if (!filter->output || w != filter->width || h != filter->height)
            {
                if (filter->output) SDL_ReleaseGPUTexture(device, filter->output);
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = format;
                desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
                desc.width = w;
                desc.height = h;
                desc.layer_count_or_depth = desc.num_levels = 1;
                filter->output = SDL_CreateGPUTexture(device, &desc);
                if (!filter->output) throw std::runtime_error(SDL_GetError());
                filter->width = w;
                filter->height = h;
            }
            pass_output = filter->output;
        }
        if (filter == &percentile)
        {
            meter_scene(input, width, height, extended_pre_tonemap);
            mark_pass("meter_scene");
        }
        SDL_GPUTexture* bloom_pyramid = nullptr;
        if (filter == &bloom_composite || (filter == &tonemap && use_bloom))
        {
            SDL_GPUTexture* bloom_exp = (filter == &tonemap && use_exposure) ? adapt.output : nullptr;
            bloom_pyramid = build_bloom_pyramid(input, width, height, bloom_exp);
            mark_pass("bloom_pyramid");
        }
        if (filter == &tonemap && use_exposure)
        {
            exposure_output.width = width;
            exposure_output.height = height;
        }
        auto* cmd = draw_commands();
        SDL_GPUColorTargetInfo targets[1]{};
        targets[0].texture = pass_output;
        targets[0].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[0].store_op = SDL_GPU_STOREOP_STORE;
        targets[0].cycle = false;
        auto* pass = SDL_BeginGPURenderPass(cmd, targets, 1u, nullptr);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        if (filter == &ao_apply && indirect && !fuse_ao_ssgi && !fuse_contact_ssgi) pre_ao_scene = input;
        auto* scene = input;
        auto* secondary = filter == &temporal_output ? (pre_dlss_scaled ? source : alpha_source)
                        : filter == &bloom_composite ? bloom_pyramid : input;
        if (filter == &ssgi_trace) secondary = ao_geometry.output;
        auto* const active_velocity = has_scene_velocity ? scene_velocity : race_velocity.output;
        if (filter == &ao_geometry || filter == &scene_depth || velocity) scene = depth_image->second.texture;
        if (filter == &motion_tiles) scene = active_velocity;
        if (filter == &motion_neighbors) scene = motion_tiles.output;
        if (filter == &camera_blur) secondary = active_velocity;
        if (filter == &adapt)
        {
            scene = percentile.output;
            secondary = history ? previous_exposure : scene;
        }
        if (filter == &exposure_output) secondary = adapt.output;
        const SDL_GPUTextureSamplerBinding bindings[]{
            {scene, (ao_surface || filter == &scene_depth || velocity || tiles || filter == &percentile || filter == &adapt) ? point_sampler() : screen_sampler},
            {secondary, (filter == &camera_blur || filter == &ssgi_trace || filter == &adapt || filter == &exposure_output) ? point_sampler() : screen_sampler},
            {blur ? depth_image->second.texture : nullptr, blur ? point_sampler() : nullptr},
            {motion_neighbors.output, blur ? point_sampler() : nullptr},
            {temporal_fused_into_blur && temporal_orig_source ? temporal_orig_source : scene, temporal_fused_into_blur && temporal_orig_source ? screen_sampler : point_sampler()}};
        SDL_BindGPUGraphicsPipeline(pass, filter->pipeline);
        if (baseline_pass)
        {
            const SDL_GPUTextureSamplerBinding inputs[]{{race_baseline, point_sampler()}, {baseline_depth, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, inputs, 2);
        }
        else if (filter == &ssr_apply)
        {
            const SDL_GPUTextureSamplerBinding inputs[]{
                {scene, screen_sampler},
                {depth_image->second.texture, point_sampler()},
                {refl_pbr_ready ? pbr_spec_target : scene, point_sampler()},
                {refl_pbr_ready ? ssr_surface_target : scene, point_sampler()},
                {resolve_baseline && race_baseline ? race_baseline : scene, point_sampler()},
                {ao_geometry.output ? ao_geometry.output : scene, point_sampler()},
                {rtgi_refl_output ? rtgi_refl_output : scene, screen_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, inputs, samplers);
        }
        else if (filter == &shafts_trace)
        {
            if (!shadow_compare_sampler)
            {
                SDL_GPUSamplerCreateInfo smp{};
                smp.min_filter = smp.mag_filter = SDL_GPU_FILTER_LINEAR;
                smp.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
                smp.address_mode_u = smp.address_mode_v = smp.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
                smp.enable_compare = true;
                smp.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
                shadow_compare_sampler = SDL_CreateGPUSampler(device, &smp);
                if (!shadow_compare_sampler) throw std::runtime_error(SDL_GetError());
            }
            auto* const csm_tex = sun_shadow_atlas ? sun_shadow_atlas : depth_image->second.texture;
            auto* const player_tex = player_shadow_map ? player_shadow_map : depth_image->second.texture;
            const SDL_GPUTextureSamplerBinding shaft_inputs[]{
                {depth_image->second.texture, point_sampler()},
                {csm_tex, shadow_compare_sampler},
                {player_tex, shadow_compare_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, shaft_inputs, samplers);
        }
        else if (filter == &tonemap)
        {
            const SDL_GPUTextureSamplerBinding grade_inputs[]{
                {scene, point_sampler()},
                {use_exposure ? adapt.output : scene, point_sampler()},
                {use_bloom && bloom_pyramid ? bloom_pyramid : scene, screen_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, grade_inputs, 3);
        }
        else if (filter == &shafts_apply)
        {
            const SDL_GPUTextureSamplerBinding shaft_inputs[]{
                {scene, point_sampler()},
                {shafts_trace.output, screen_sampler},
                {depth_image->second.texture, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, shaft_inputs, samplers);
        }
        else if (filter == &ao_apply)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            auto* const gi_tex = rtgi_output ? rtgi_output : ssgi_temporal.output;
            const SDL_GPUTextureSamplerBinding composite[]{
                {scene, point_sampler()}, {cortao_output ? cortao_output : ao_geometry.output, screen_sampler},
                {depth_image->second.texture, point_sampler()}, {ao_geometry.output, screen_sampler},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, point_sampler()},
                {(fuse_ao_ssgi && gi_tex) ? gi_tex : ao_geometry.output, screen_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &ssgi_trace)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const SDL_GPUTextureSamplerBinding trace_inputs[]{
                {scene, screen_sampler}, {ao_geometry.output, point_sampler()},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, screen_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, trace_inputs, samplers);
        }
        else if (filter == &ssgi_resolve)
        {
            const SDL_GPUTextureSamplerBinding resolve_inputs[]{
                {ao_geometry.output, point_sampler()}, {ssgi_trace.output, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, resolve_inputs, samplers);
        }
        else if (filter == &ssgi_temporal)
        {
            const SDL_GPUTextureSamplerBinding temporal_inputs[]{
                {ssgi_resolve.output, point_sampler()}, {ssgi_history_valid ? old_ssgi_temporal.output : ssgi_resolve.output, point_sampler()},
                {ssgi_history_valid && active_velocity ? active_velocity : ao_geometry.output, point_sampler()},
                {ao_geometry.output, point_sampler()}, {ssgi_history_valid ? old_ao_geometry.output : ao_geometry.output, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, temporal_inputs, samplers);
        }
        else if (filter == &ssgi_apply)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            auto* const gi_tex = rtgi_output ? rtgi_output : ssgi_temporal.output;
            const SDL_GPUTextureSamplerBinding composite[]{
                {scene, point_sampler()}, {gi_tex ? gi_tex : ao_geometry.output, point_sampler()},
                {depth_image->second.texture, point_sampler()}, {ao_geometry.output, point_sampler()},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, point_sampler()},
                {pre_ao_scene, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &headlights_apply)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            auto* const hl_tex = headlight_shadow_atlas ? headlight_shadow_atlas : depth_image->second.texture;
            auto* const cmp_smp = ensure_shadow_compare_sampler();
            const SDL_GPUTextureSamplerBinding composite[]{
                {scene, point_sampler()},
                {depth_image->second.texture, point_sampler()},
                {ao_geometry.output, screen_sampler},
                {hl_tex, cmp_smp},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &ao_geometry)
        {
            const bool ssr_surface_valid = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            const SDL_GPUTextureSamplerBinding composite[]{
                {depth_image->second.texture, point_sampler()},
                {ssr_surface_valid ? ssr_surface_target : depth_image->second.texture, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &contact_apply)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const bool ssr_surface_valid = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            auto* const sss_tex = contact_mask ? contact_mask : depth_image->second.texture;
            auto* const csm_tex = sun_shadow_atlas ? sun_shadow_atlas : depth_image->second.texture;
            auto* const player_tex = player_shadow_map ? player_shadow_map : depth_image->second.texture;
            auto* const point_tex = point_shadow_atlas ? point_shadow_atlas : depth_image->second.texture;
            auto* const cmp_smp = ensure_shadow_compare_sampler();
            const SDL_GPUTextureSamplerBinding composite[]{
                {scene, point_sampler()},
                {sss_tex, point_sampler()},
                {depth_image->second.texture, point_sampler()},
                {ao_geometry.output, screen_sampler},
                {csm_tex, cmp_smp},
                {player_tex, cmp_smp},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, point_sampler()},
                {point_tex, cmp_smp},
                {fuse_contact_ao && cortao_output ? cortao_output : ao_geometry.output, screen_sampler},
                {(fuse_contact_ssgi && (rtgi_output || (!rtgi_active && ssgi_temporal.output)))
                    ? (rtgi_output ? rtgi_output : ssgi_temporal.output)
                    : ao_geometry.output, screen_sampler},
                {ssr_surface_valid ? ssr_surface_target : ao_geometry.output, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &percentile)
        {
            SDL_BindGPUFragmentStorageBuffers(pass, 0, &histogram, 1);
        }
        else SDL_BindGPUFragmentSamplers(pass, 0, bindings, samplers);
        if (storage > 0 && filter != &percentile)
        {
            ensure_stage_ibl_resources();
            SDL_BindGPUFragmentStorageBuffers(pass, 0, &stage_ibl_buffer, 1);
        }
        const bool scene_jittered = jitter_frame == guest_frame && temporal && temporal->active();
        const float jx_ndc = scene_jittered ? current_jitter_ndc[0] : 0.f;
        const float jy_ndc = scene_jittered ? current_jitter_ndc[1] : 0.f;
        const float old_jx_ndc = scene_jittered ? previous_jitter_ndc[0] : 0.f;
        const float old_jy_ndc = scene_jittered ? previous_jitter_ndc[1] : 0.f;
        // Account for Xbox NV2A viewport pixel-center offset (e.g. +0.53125 in 640x576)
        // applied in the vertex shader so depth-reconstructed eye/world positions align
        // exactly with world-space shadow maps and reflections.
        const float vp_ndc_x = (current_size_scale[0] > 0.f && std::abs(current_viewport_offset[0]) < 4.f)
            ? (2.f * current_viewport_offset[0] / current_size_scale[0]) : 0.f;
        const float vp_ndc_y = (current_size_scale[1] > 0.f && std::abs(current_viewport_offset[1]) < 4.f)
            ? (-2.f * current_viewport_offset[1] / current_size_scale[1]) : 0.f;
        const float focal_jx = jx_ndc + vp_ndc_x;
        const float focal_jy = jy_ndc + vp_ndc_y;
        const bool camera_static = camera_continuous && !camera_moved;
        if (filter == &ssgi_temporal)
        {
            // View matrix columns give the camera basis in world space. The
            // reconstructed positive-Z frame follows clip W on both Xbox projections.
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 4> {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign, 0};
            };
            const bool valid_hist = ssgi_history_valid;
            const float vel_z_scale = has_scene_velocity ? 1.f : std::abs(previous_camera.projection[11]);
            const std::array<float, 4> constants[]{
                {0, 0, 1, vel_z_scale}, {1.f / ao_w, 1.f / ao_h, float(valid_hist), .92f},
                {jx_ndc, jy_ndc, float(camera_static), 0},
                axis(current_camera,0), axis(current_camera,1), axis(current_camera,2),
                axis(previous_camera,0), axis(previous_camera,1), axis(previous_camera,2),
                {old_jx_ndc, old_jy_ndc, 0, 0}};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
        }
        else if (filter == &ao_apply || filter == &ssgi_apply)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 3> {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign};
            };
            const auto r_axis = axis(current_camera, 0), u_axis = axis(current_camera, 1), f_axis = axis(current_camera, 2);
            auto sun = depth_image->second.key_light;
            if (sun[3] <= 0 && last_course_key_light[3] > 0) sun = last_course_key_light;
            const float sun_share = sun[3];
            sun[0] *= std::copysign(1.f, m[0]);
            sun[1] *= std::copysign(1.f, m[5]);
            sun[2] *= std::copysign(1.f, m[11]);
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            std::array<float, 4> mirror_rect{0, 0, 0, 0};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                               float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            if (filter == &ao_apply)
            {
                const bool gi_ready = (rtgi_output != nullptr) || (!rtgi_active && ssgi_temporal.output != nullptr);
                sun[3] = float((ao_bent_normals ? 1 : 0) | (pbr_spec_valid ? 2 : 0));
                const std::array<float, 4> constants[]{
                    {ao_intensity, float(ao_w), float(ao_h), float(w) / float(ao_w)},
                    depth_image->second.projection,
                    focal,
                    {r_axis[1], u_axis[1], f_axis[1], sun_share},
                    sun,
                    mirror_rect,
                    {(fuse_ao_ssgi && gi_ready) ? (rtgi_output ? 1.0f : 1.20f) : 0.f, rtgi_output ? 1.f : 0.f, 0.f, 0.f}};
                SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
            }
            else
            {
                const bool gi_ready = (rtgi_output != nullptr) || (!rtgi_active && ssgi_temporal.output != nullptr);
                sun[3] = float((pbr_spec_valid ? 1 : 0) | (rtgi_output ? 2 : 0));
                const std::array<float, 4> constants[]{
                    depth_image->second.projection,
                    focal,
                    {float(ao_w), float(ao_h), float(w) / float(ao_w), gi_ready ? (rtgi_output ? 1.0f : 1.20f) : 0.f},
                    {r_axis[1], u_axis[1], f_axis[1], sun_share},
                    sun,
                    mirror_rect};
                SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
            }
        }
        else if (filter == &ssgi_trace)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            std::array<float, 4> mirror_rect{0, 0, 0, 0};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                               float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            const std::array<float, 4> constants[]{
                {focal[0], focal[1], 1.f, 5.5f},
                {1.f / ao_w, 1.f / ao_h, pbr_spec_valid ? 1.f : 0.f, float(guest_frame % 65536)},
                {focal[2], focal[3], 0.f, 0.f},
                mirror_rect};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
        }
        else if (filter == &headlights_apply)
        {
            const auto& m = current_camera.projection;
            const auto& inv = current_inv_view;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const unsigned lamp_count = (std::min)(frame_headlights.count, max_headlight_cars);
            const unsigned flags = (frame_headlights.has_shadows ? 1u : 0u) |
                                   (pbr_spec_valid ? 2u : 0u) |
                                   ((lamp_count & 15u) << 4u);
            std::array<float, 4> mirror_rect{0, 0, 0, 0};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                               float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            struct HeadlightsUniforms
            {
                std::array<float, 4> options;
                std::array<float, 4> clip_zw;
                std::array<float, 4> focal_offset;
                std::array<float, 4> view_sign;
                std::array<float, 4> mirror_rect;
                std::array<float, 4> inv_view_row0;
                std::array<float, 4> inv_view_row1;
                std::array<float, 4> inv_view_row2;
                std::array<float, 4> shadow_proj;
                std::array<std::array<float, 4>, 6> lamp_pos;
                std::array<std::array<float, 4>, 6> lamp_fwd;
                std::array<std::array<float, 4>, 6> lamp_right;
                std::array<std::array<float, 4>, 6> lamp_up;
            } constants{};
            constants.options = {frame_headlights.beam_scale, float(ao_w), float(ao_h), float(w) / float(ao_w)};
            constants.clip_zw = depth_image->second.projection;
            constants.focal_offset = focal;
            constants.view_sign = {sx, sy, sz, float(flags)};
            constants.mirror_rect = mirror_rect;
            constants.inv_view_row0 = {inv[0], inv[4], inv[8],  inv[12]};
            constants.inv_view_row1 = {inv[1], inv[5], inv[9],  inv[13]};
            constants.inv_view_row2 = {inv[2], inv[6], inv[10], inv[14]};
            constants.shadow_proj = {1.0f, 1.5f, 0.25f, 95.0f};
            for (unsigned i = 0; i < lamp_count; ++i)
            {
                const auto& l = frame_headlights.lamps[i];
                constants.lamp_pos[i] = {l.eye[0], l.eye[1], l.eye[2], l.half_sep};
                constants.lamp_fwd[i] = {l.forward[0], l.forward[1], l.forward[2], l.intensity};
                constants.lamp_right[i] = {l.right[0], l.right[1], l.right[2], float(i)};
                constants.lamp_up[i] = {l.up[0], l.up[1], l.up[2], 0.0f};
            }
            SDL_PushGPUFragmentUniformData(cmd, 0, &constants, sizeof(constants));
        }
        else if (filter == &contact_apply)
        {
            const auto& m = current_camera.projection;
            const auto& inv = current_inv_view;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const bool ssr_surface_valid = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            const unsigned flags = (frame_shadows.has_csm ? 1u : 0u) |
                                   (frame_shadows.has_player ? 2u : 0u) |
                                   (sss_active ? 4u : 0u) |
                                   (pbr_spec_valid ? 8u : 0u) |
                                   (parked ? 16u : 0u) |
                                   (frame_shadows.has_point ? 32u : 0u) |
                                   (ssr_surface_valid ? 64u : 0u);
            auto sun = depth_image->second.key_light;
            if (sun[3] <= 0 && last_course_key_light[3] > 0 && !frame_shadows.has_point) sun = last_course_key_light;
            const float sun_share = sun[3];
            std::array<float, 4> mirror_rect{0, 0, 0, 0};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                               float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 3> {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign};
            };
            const auto r_axis = axis(current_camera, 0), u_axis = axis(current_camera, 1), f_axis = axis(current_camera, 2);
            auto ao_sun = depth_image->second.key_light;
            if (ao_sun[3] <= 0 && last_course_key_light[3] > 0) ao_sun = last_course_key_light;
            const float ao_sun_share = ao_sun[3];
            const std::array<float, 4> constants[]{
                {sun_share, float(ao_w), float(ao_h), float(w) / float(ao_w)},
                depth_image->second.projection,
                focal,
                {sx, sy, sz, float(flags)},
                {sun[0] * sx, sun[1] * sy, sun[2] * sz, shadow_settings.screen_space_shadows_intensity},
                mirror_rect,
                {inv[0], inv[4], inv[8],  inv[12]},
                {inv[1], inv[5], inv[9],  inv[13]},
                {inv[2], inv[6], inv[10], inv[14]},
                frame_shadows.sun_right,
                frame_shadows.sun_up,
                frame_shadows.sun_forward,
                frame_shadows.sun_origins[0],
                frame_shadows.sun_origins[1],
                frame_shadows.sun_origins[2],
                frame_shadows.sun_origins[3],
                frame_shadows.sun_depth_ranges[0],
                frame_shadows.sun_depth_ranges[1],
                frame_shadows.sun_depth_ranges[2],
                frame_shadows.sun_depth_ranges[3],
                frame_shadows.player_origin,
                frame_shadows.player_depth_range,
                frame_shadows.point_pos,
                frame_shadows.point_color,
                frame_shadows.point_atten,
                frame_shadows.point_proj,
                {fuse_contact_ao ? ao_intensity : 0.f,
                 (fuse_contact_ssgi && (rtgi_output || (!rtgi_active && ssgi_temporal.output))) ? (rtgi_output ? 1.0f : 1.20f) : 0.f,
                 ao_bent_normals ? 1.f : 0.f, ao_sun_share},
                {r_axis[1], u_axis[1], f_axis[1], ao_sun_share},
                {ao_sun[0] * sx, ao_sun[1] * sy, ao_sun[2] * sz, rtgi_output ? 1.f : 0.f}};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
        }
        else if (filter == &ssr_apply)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + vp_ndc_x, m[9] / m[11] + vp_ndc_y};
            const unsigned ssr_flags = (refl_pbr_ready ? 1u : 0u) | (resolve_baseline ? 2u : 0u) |
                                       (extended_scene_active() ? 4u : 0u) | (parked ? 8u : 0u) |
                                       (rtgi_refl_output ? 16u : 0u);
            const std::array<float, 4> constants[]{
                depth_image->second.projection,
                focal,
                {std::copysign(1.f, m[0]), std::copysign(1.f, m[5]), std::copysign(1.f, m[11]), float(ssr_flags)},
                {float(w), float(h), 1.f / float(w), 1.f / float(h)},
                frame_mirror_rect,
                {float(guest_frame % 65536), 1.f / float((std::max)(ao_w, 1u)), 1.f / float((std::max)(ao_h, 1u)), 0.f}};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
        }
        else if (filter == &ao_geometry)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const std::array<float, 4> texel{1.f / ao_w, 1.f / ao_h, 0, 0};
            const bool ssr_surface_valid = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            const std::array<float, 4> view_sign{
                std::copysign(1.f, m[0]), std::copysign(1.f, m[5]), std::copysign(1.f, m[11]),
                ssr_surface_valid ? 1.f : 0.f};
            const std::array<std::array<float, 4>, 4> constants{
                depth_image->second.projection, focal, texel, view_sign};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants.data(), sizeof(constants));
        }
        else if (ao_surface || filter == &ssgi_resolve)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const std::array<float, 4> texel{1.f / ao_w, 1.f / ao_h, 0, 0};
            std::array<std::array<float, 4>, 3> constants;
            if (filter == &ssgi_resolve)
                constants = {{{focal[0], focal[1], 1.f, 5.5f}, texel, {focal[2], focal[3], 0, 0}}};
            else
                constants = {{{focal[0], focal[1], 1, ao_radius}, {texel[0], texel[1], ao_bent_normals ? 1.f : 0.f, 0}, {focal[2], focal[3], 0, 0}}};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants.data(), sizeof(constants));
        }
        else if (filter == &shafts_trace || filter == &shafts_apply)
        {
            const auto& m = current_camera.projection;
            const auto& inv = current_inv_view;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            const unsigned shaft_flags = (frame_shadows.has_csm ? 1u : 0u) |
                                         (frame_shadows.has_player ? 2u : 0u) |
                                         (extended_scene_active() ? 4u : 0u) |
                                         ((stage_lighting.valid && stage_lighting.is_night) ? 8u : 0u);
            std::array<float, 4> sun_world{};
            std::array<float, 4> sun_view{};
            std::array<float, 4> radiance{};
            if (stage_lighting.valid)
            {
                sun_world = {stage_lighting.sun_world_dir[0], stage_lighting.sun_world_dir[1], stage_lighting.sun_world_dir[2], stage_lighting.sun_strength};
                sun_view = {stage_lighting.sun_eye_dir[0] * sx, stage_lighting.sun_eye_dir[1] * sy, stage_lighting.sun_eye_dir[2] * sz, stage_lighting.sun_elevation};
                radiance = {stage_lighting.sun_diffuse_linear[0], stage_lighting.sun_diffuse_linear[1], stage_lighting.sun_diffuse_linear[2], stage_lighting.direct_share};
            }
            else
            {
                const auto& kl = depth_image->second.key_light;
                float wx = kl[0] * inv[0] + kl[1] * inv[4] + kl[2] * inv[8];
                float wy = kl[0] * inv[1] + kl[1] * inv[5] + kl[2] * inv[9];
                float wz = kl[0] * inv[2] + kl[1] * inv[6] + kl[2] * inv[10];
                const float wlen = std::sqrt(wx * wx + wy * wy + wz * wz);
                if (wlen > 1e-5f) { wx /= wlen; wy /= wlen; wz /= wlen; }
                sun_world = {wx, wy, wz, kl[3]};
                sun_view = {kl[0] * sx, kl[1] * sy, kl[2] * sz, std::clamp(wy, 0.f, 1.f)};
                const auto& sr = depth_image->second.sun_radiance;
                radiance = {sr[0], sr[1], sr[2], kl[3]};
            }
            const float near_z = std::abs(m[10]) > 1e-6f ? std::abs(m[14] / m[10]) : 0.1f;
            float far_z = std::abs(m[10] - m[11]) > 1e-6f ? std::abs(m[14] / (m[10] - m[11])) : 1600.f;
            if (!(near_z > 0.f) || !(far_z > near_z) || !std::isfinite(near_z) || !std::isfinite(far_z))
                far_z = 1600.f;
            float sky_far_depth = far_z;
            if (stage_lighting.valid && stage_lighting.fog_valid && std::isfinite(stage_lighting.fog_end) && stage_lighting.fog_end > 400.f)
                sky_far_depth = (std::min)(far_z, (std::max)(stage_lighting.fog_end * 1.15f, 1600.f));
            else
                sky_far_depth = (std::min)(far_z, 3000.f);
            radiance[3] = sky_far_depth;
            std::array<float, 4> sun_up_range = frame_shadows.sun_up;
            sun_up_range[3] = 320.f;
            const std::array<float, 4> uniforms[]{
                depth_image->second.projection,
                focal,
                {sx, sy, sz, float(shaft_flags)},
                sun_world,
                sun_view,
                radiance,
                frame_mirror_rect,
                {inv[0], inv[4], inv[8],  inv[12]},
                {inv[1], inv[5], inv[9],  inv[13]},
                {inv[2], inv[6], inv[10], inv[14]},
                frame_shadows.sun_right,
                sun_up_range,
                frame_shadows.sun_forward,
                frame_shadows.sun_origins[0],
                frame_shadows.sun_origins[1],
                frame_shadows.sun_origins[2],
                frame_shadows.sun_origins[3],
                frame_shadows.sun_depth_ranges[0],
                frame_shadows.sun_depth_ranges[1],
                frame_shadows.sun_depth_ranges[2],
                frame_shadows.sun_depth_ranges[3],
                frame_shadows.player_origin,
                frame_shadows.player_depth_range};
            SDL_PushGPUFragmentUniformData(cmd, 0, uniforms, sizeof(uniforms));
        }
        else if (velocity)
        {
            struct { std::array<float, 16> transform; std::array<float, 4> clip; } constants{
                previous_clip, depth_image->second.projection};
            SDL_PushGPUFragmentUniformData(cmd, 0, &constants, sizeof(constants));
        }
        else if (tiles || filter == &camera_blur)
        {
            const std::array<float, 4> jitter_uv = (reconstructed && temporal && temporal->active())
                ? std::array<float, 4>{current_jitter[0] / float(temporal->render_width()),
                                       current_jitter[1] / float(temporal->render_height()), 0, 0}
                : std::array<float, 4>{};
            const float tick_rate = current_camera.tick_rate ? float(current_camera.tick_rate) : 60.f;
            const float blur_exposure = (tick_rate / 240.f) * interp_blur_scale;
            if (filter == &camera_blur)
            {
                struct CameraBlurSettings
                {
                    std::array<float, 4> dimensions;
                    std::array<float, 4> exposure;
                    std::array<float, 4> jitter_uv;
                    std::array<float, 4> xbox_projection;
                    std::array<float, 4> mirror_rect;
                    std::array<float, 4> camera_focal;
                    std::array<float, 4> radial_bounds;
                    std::array<std::array<float, 4>, 8> radial_hubs;
                    std::array<std::array<float, 4>, 8> radial_axes;
                    std::array<std::array<float, 4>, 8> radial_extents;
                    std::array<std::array<float, 4>, 8> radial_wheel_bounds;
                } cb{};
                const float subframe_dt = 1.0f / (std::max)(tick_rate * interp_blur_scale, 1.0f);
                cb.dimensions = {float(blur_vel_w), float(blur_vel_h), float(width), float(height)};
                cb.exposure = {blur_exposure, 32.f, temporal_fused_into_blur ? 1.f : 0.f, float(hdr_output)};
                cb.jitter_uv = {jitter_uv[0], jitter_uv[1], subframe_dt, 0.f};
                cb.xbox_projection = depth_image->second.projection;
                cb.mirror_rect = frame_mirror_rect;
                cb.radial_bounds = {1.f, 1.f, 0.f, 0.f};

                if (has_scene_velocity && current_camera.valid &&
                    current_camera.projection[0] != 0.f && current_camera.projection[5] != 0.f && current_camera.projection[11] != 0.f)
                {
                    const auto& m = current_camera.projection;
                    const float sx = std::copysign(1.f, m[0]);
                    const float sy = std::copysign(1.f, m[5]);
                    const float sz = std::copysign(1.f, m[11]);
                    const float focal_x = std::abs(m[0] / m[11]);
                    const float focal_y = std::abs(m[5] / m[11]);
                    const float focal_ox = m[8] / m[11] + vp_ndc_x;
                    const float focal_oy = m[9] / m[11] + vp_ndc_y;
                    cb.camera_focal = {focal_x, focal_y, focal_ox, focal_oy};

                    const float near_z = (std::abs(m[10]) > 1e-6f)
                        ? std::clamp(std::abs(m[14] / m[10]), 0.05f, 2.0f)
                        : 0.1f;
                    const float margin_x = 8.0f / (std::max)(float(width), 1.0f);
                    const float margin_y = 8.0f / (std::max)(float(height), 1.0f);
                    const float max_travel_uv_x = (32.f * (float(width) / (std::max)(float(blur_vel_w), 1.f))) / (std::max)(float(width), 1.f);
                    const float max_travel_uv_y = (32.f * (float(height) / (std::max)(float(blur_vel_h), 1.f))) / (std::max)(float(height), 1.f);

                    struct WheelCandidate
                    {
                        std::array<float, 3> pivot;
                        std::array<float, 3> axis;
                        float angle;
                        float radius;
                        float half_width;
                        uint32_t motion_layer;
                        std::array<float, 2> travel_uv;
                        std::array<float, 4> bounds;
                        float coverage;
                    };
                    std::vector<WheelCandidate> candidates;
                    candidates.reserve(24);

                    for (const auto& wh : frame_wheel_hubs)
                    {
                        if (!wh.active || wh.motion_layer < 32u)
                            continue;
                        float angle = wh.delta_spin / (std::max)(interp_blur_scale, 0.25f);
                        if (!std::isfinite(angle) || std::fabs(angle) < 0.0001f)
                            continue;

                        const auto& mv = wh.model_view;
                        const std::array<float, 3> c0{mv[0] * sx, mv[4] * sy, mv[8] * sz};
                        const std::array<float, 3> c1{mv[1] * sx, mv[5] * sy, mv[9] * sz};
                        const std::array<float, 3> c2{mv[2] * sx, mv[6] * sy, mv[10] * sz};
                        const std::array<float, 3> origin{mv[3] * sx, mv[7] * sy, mv[11] * sz};

                        const float c0_len = std::sqrt(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]);
                        if (!(c0_len > 1e-5f) || !std::isfinite(c0_len))
                            continue;

                        // Handedness of local->canonical-camera transform determines the Rodrigues cross-product sign.
                        const float crx = c0[1] * c1[2] - c0[2] * c1[1];
                        const float cry = c0[2] * c1[0] - c0[0] * c1[2];
                        const float crz = c0[0] * c1[1] - c0[1] * c1[0];
                        const float det = crx * c2[0] + cry * c2[1] + crz * c2[2];
                        const float det_sign = det >= 0.f ? 1.f : -1.f;
                        std::array<float, 3> axis{
                            (c0[0] / c0_len) * det_sign,
                            (c0[1] / c0_len) * det_sign,
                            (c0[2] / c0_len) * det_sign};

                        if (angle < 0.f)
                        {
                            axis = {-axis[0], -axis[1], -axis[2]};
                            angle = -angle;
                        }

                        const float cx = wh.has_bounds ? 0.5f * (wh.local_min[0] + wh.local_max[0]) : 0.f;
                        const std::array<float, 3> pivot{
                            origin[0] + c0[0] * cx,
                            origin[1] + c0[1] * cx,
                            origin[2] + c0[2] * cx};

                        float radius = 0.f;
                        float half_width = 0.f;
                        if (wh.has_bounds)
                        {
                            const float cy = 0.5f * (wh.local_min[1] + wh.local_max[1]);
                            const float cz = 0.5f * (wh.local_min[2] + wh.local_max[2]);
                            const float ex = 0.5f * (wh.local_max[0] - wh.local_min[0]);
                            const float ey = 0.5f * (wh.local_max[1] - wh.local_min[1]);
                            const float ez = 0.5f * (wh.local_max[2] - wh.local_min[2]);
                            for (int face = 0; face < 6; ++face)
                            {
                                const float lx = cx + (face == 0 ? ex : face == 1 ? -ex : 0.f);
                                const float ly = cy + (face == 2 ? ey : face == 3 ? -ey : 0.f);
                                const float lz = cz + (face == 4 ? ez : face == 5 ? -ez : 0.f);
                                const float tx = (origin[0] + c0[0] * lx + c1[0] * ly + c2[0] * lz) - pivot[0];
                                const float ty = (origin[1] + c0[1] * lx + c1[1] * ly + c2[1] * lz) - pivot[1];
                                const float tz = (origin[2] + c0[2] * lx + c1[2] * ly + c2[2] * lz) - pivot[2];
                                const float along = tx * axis[0] + ty * axis[1] + tz * axis[2];
                                const float rx = tx - axis[0] * along;
                                const float ry = ty - axis[1] * along;
                                const float rz = tz - axis[2] * along;
                                radius = (std::max)(radius, std::sqrt(rx * rx + ry * ry + rz * rz));
                                half_width = (std::max)(half_width, std::fabs(along));
                            }
                        }
                        if (!(radius > 1e-3f) || !std::isfinite(radius))
                        {
                            radius = 0.32f;
                            half_width = 0.12f;
                        }

                        const float reach_world = radius * 1.10f + half_width;
                        if (pivot[2] + reach_world < near_z || pivot[2] > 35.0f)
                            continue;

                        std::array<float, 2> travel{0.f, 0.f};
                        if (wh.has_prev_uv)
                        {
                            const float cw = wh.curr_w_row[0] * cx + wh.curr_w_row[3];
                            const float pw = wh.prev_w_row[0] * cx + wh.prev_w_row[3];
                            if (cw > 1e-4f && pw > 1e-4f)
                            {
                                const float cu = (wh.curr_uv_row0[0] * cx + wh.curr_uv_row0[3]) / cw;
                                const float cv = (wh.curr_uv_row1[0] * cx + wh.curr_uv_row1[3]) / cw;
                                const float pu = (wh.prev_uv_row0[0] * cx + wh.prev_uv_row0[3]) / pw;
                                const float pv = (wh.prev_uv_row1[0] * cx + wh.prev_uv_row1[3]) / pw;
                                if (std::isfinite(pu - cu) && std::isfinite(pv - cv))
                                {
                                    travel = {pu - cu, pv - cv};
                                }
                            }
                        }

                        std::array<float, 4> wb{0.f, 0.f, 1.f, 1.f};
                        float coverage = FLT_MAX;
                        if (pivot[2] - reach_world > near_z)
                        {
                            const float ndc_x = pivot[0] * focal_x / pivot[2] + focal_ox;
                            const float ndc_y = pivot[1] * focal_y / pivot[2] + focal_oy;
                            const float reach = reach_world / (pivot[2] - reach_world);
                            const float pad_x = (std::min)(std::fabs(travel[0]) * blur_exposure, max_travel_uv_x);
                            const float pad_y = (std::min)(std::fabs(travel[1]) * blur_exposure, max_travel_uv_y);
                            const float extent_x = reach * (focal_x + std::fabs(ndc_x)) * 0.5f + margin_x + pad_x;
                            const float extent_y = reach * (focal_y + std::fabs(ndc_y)) * 0.5f + margin_y + pad_y;
                            const float uv_x = ndc_x * 0.5f + 0.5f;
                            const float uv_y = ndc_y * -0.5f + 0.5f;
                            wb = {uv_x - extent_x, uv_y - extent_y, uv_x + extent_x, uv_y + extent_y};
                            if (wb[0] > 1.f || wb[1] > 1.f || wb[2] < 0.f || wb[3] < 0.f)
                                continue;
                            coverage = reach;
                        }

                        candidates.push_back({pivot, axis, angle, radius, half_width, wh.motion_layer, travel, wb, coverage});
                    }

                    constexpr size_t k_max_hubs = 8;
                    if (candidates.size() > k_max_hubs)
                    {
                        std::partial_sort(candidates.begin(), candidates.begin() + k_max_hubs, candidates.end(),
                            [](const WheelCandidate& a, const WheelCandidate& b) { return a.coverage > b.coverage; });
                        candidates.resize(k_max_hubs);
                    }

                    std::array<float, 4> bounds{1.f, 1.f, 0.f, 0.f};
                    for (size_t i = 0; i < candidates.size(); ++i)
                    {
                        const auto& c = candidates[i];
                        cb.radial_hubs[i] = {c.pivot[0], c.pivot[1], c.pivot[2], c.angle};
                        cb.radial_axes[i] = {c.axis[0], c.axis[1], c.axis[2], float(c.motion_layer)};
                        cb.radial_extents[i] = {-c.radius, c.half_width, c.travel_uv[0], c.travel_uv[1]};
                        cb.radial_wheel_bounds[i] = c.bounds;
                        bounds[0] = (std::min)(bounds[0], c.bounds[0]);
                        bounds[1] = (std::min)(bounds[1], c.bounds[1]);
                        bounds[2] = (std::max)(bounds[2], c.bounds[2]);
                        bounds[3] = (std::max)(bounds[3], c.bounds[3]);
                    }
                    cb.radial_bounds = bounds;
                    cb.jitter_uv[3] = float(candidates.size());
                }
                SDL_PushGPUFragmentUniformData(cmd, 0, &cb, sizeof(cb));
            }
            else
            {
                const std::array<float, 4> settings[]{
                    {float(blur_vel_w), float(blur_vel_h), float(width), float(height)},
                    {blur_exposure, 32.f, 0.f, float(hdr_output)}, jitter_uv, depth_image->second.projection};
                SDL_PushGPUFragmentUniformData(cmd, 0, settings, sizeof(settings));
            }
        }
        else if (filter == &adapt)
        {
            const std::array<float, 4> adapt_constants[]{
                params,
                {exposure_target_key, 0.f, 0.f, 0.f}};
            SDL_PushGPUFragmentUniformData(cmd, 0, adapt_constants, sizeof(adapt_constants));
        }
        else if (filter == &tonemap)
        {
            const std::array<float, 4> grade_constants[]{
                params,
                {use_exposure ? 1.f : 0.f, use_bloom ? 1.f : 0.f, dark_stage_weight, fuse_tonemap_cas_linear ? 1.f : 0.f}};
            SDL_PushGPUFragmentUniformData(cmd, 0, grade_constants, sizeof(grade_constants));
        }
        else SDL_PushGPUFragmentUniformData(cmd, 0, params.data(), sizeof(params));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
        mark_pass(name);
        if (baseline_pass)
        {
            const auto pixels = read_target(filter->output, w, h, false, 4);
            unsigned visible = 0;
            for (size_t i = 0; i < pixels.size(); i += 4)
            {
                std::array<float, 4> sample;
                std::memcpy(sample.data(), pixels.data() + i, sizeof(sample));
                if (sample[3] == 1 && (std::max)({sample[0], sample[1], sample[2]}) > .01f) ++visible;
            }
            if (visible >= 16)
            {
                visible_reflection.verified = true;
                log << "Visible race cubemap baseline survived scene depth at " << visible << " pixels before the HUD.\n" << std::flush;
            }
        }
        if (filter == &shafts_trace && check_geometry && !shafts_trace.verified)
        {
            const auto samples = read_target(filter->output, w, h, false, 2);
            unsigned blocked = 0, open = 0;
            // RGBA16F: G records the fraction of samples occluded on each view ray.
            for (size_t i = 0; i < samples.size(); i += 2)
            {
                const unsigned fraction = samples[i] >> 16;
                if (fraction > 0x3c00) throw std::runtime_error("Invalid sun shaft occlusion fraction");
                if (fraction) ++blocked;
                else if (samples[i] & 0xffff) ++open;
            }
            if (blocked >= 16 && open >= 16)
            {
                shafts_trace.verified = true;
                log << "Course depth occluded sun shafts on " << blocked << " rays and left "
                    << open << " illuminated rays open.\n" << std::flush;
            }
        }
        if (first_camera_blur)
            log << "Applied race camera motion blur before HUD composition.\n" << std::flush;
        if (filter == &adapt && check_mirror && camera_cut && previous_camera.valid &&
            previous_camera.mode != current_camera.mode)
        {
            const auto read_scalar = [&](SDL_GPUTexture* texture) {
                const auto words = read_target(texture, 1, 1);
                float value;
                std::memcpy(&value, words.data(), sizeof(value));
                return value;
            };
            const float luminance = read_scalar(percentile.output);
            const float exposure = read_scalar(adapt.output);
            const float target_exposure = std::clamp(exposure_target_key / std::exp2(luminance), exposure_min, exposure_max);
            if (!std::isfinite(exposure) || !std::isfinite(luminance) || std::abs(exposure - target_exposure) > .0001f)
                throw std::runtime_error("Race camera cut retained the previous shot's exposure");
            log << "Exposure reset on camera switch " << previous_camera.mode << " -> " << current_camera.mode
                << ": measured " << exposure << ", target " << target_exposure << ".\n" << std::flush;
        }
        if (filter == &camera_velocity)
        {
            const auto words = read_target(filter->output, w, h, false, 4);
            using namespace DirectX;
            const XMFLOAT4X4 view(current_camera.view.data()), proj(current_camera.projection.data());
            const XMFLOAT4X4 old_view(previous_camera.view.data()), old_proj(previous_camera.projection.data());
            const auto eye_to_world = XMMatrixInverse(nullptr, XMLoadFloat4x4(&view));
            const auto& projection = depth_image->second.projection;
            unsigned moving = 0;
            float peak = 0, max_error = 0;
            for (size_t i = 0; i < words.size(); i += 4)
            {
                float v[4];
                std::memcpy(v, &words[i], sizeof(v));
                if (!v[3]) continue;
                if (v[3] != 1 || !std::isfinite(v[0]) || !std::isfinite(v[1]) || !(v[2] > 0))
                    throw std::runtime_error("Invalid Xbox camera motion vector");
                // Unproject the sampled point, then project it through the preceding
                // view and projection separately to check the GPU transform convention.
                const auto pixel = i/4;
                float distance;
                std::memcpy(&distance, &reference_depth.at(pixel), sizeof(distance));
                const float eye_z = std::copysign(distance, projection[1]);
                const float current_w = eye_z * projection[1] + projection[3];
                const float u = (float(pixel % w) + .5f) / w, t = (float(pixel / w) + .5f) / h;
                const auto eye = XMVectorSet(((2*u-1)*current_w - eye_z*proj._31 - proj._41)/proj._11,
                                             ((1-2*t)*current_w - eye_z*proj._32 - proj._42)/proj._22, eye_z, 1);
                auto point = XMVector4Transform(eye, eye_to_world);
                point = XMVector4Transform(point, XMLoadFloat4x4(&old_view));
                point = XMVector4Transform(point, XMLoadFloat4x4(&old_proj));
                const float old_w = XMVectorGetW(point);
                if (!(old_w > 0) || std::abs(v[2] - old_w) > .002f * old_w)
                    throw std::runtime_error("Camera motion previous W disagrees with world projection");
                const float previous_u = .5f + .5f*XMVectorGetX(point)/old_w;
                const float previous_v = .5f - .5f*XMVectorGetY(point)/old_w;
                const float error = std::hypot((u - previous_u - v[0])*current_camera.width,
                                               (t - previous_v - v[1])*current_camera.height);
                if (!std::isfinite(error) || error > .1f)
                    throw std::runtime_error("Camera motion GPU vector differs from original camera projection");
                max_error = (std::max)(max_error, error);
                const float pixels = std::hypot(v[0] * current_camera.width, v[1] * current_camera.height);
                if (pixels >= .1f) ++moving;
                peak = (std::max)(peak, pixels);
            }
            if (moving >= 32)
            {
                filter->verified = true;
                log << "Original race camera motion: " << moving << '/' << w*h << " samples moved at least 0.1 pixel, peak "
                    << peak << " pixels, maximum reprojection error " << max_error << " pixels.\n" << std::flush;
            }
        }
        if (filter == &scene_depth)
        {
            // Exclude both possible clear values. A sloped or curved visible surface
            // produces varying depths even when the race is stationary.
            float nearest = INFINITY, farthest = 0;
            unsigned covered = 0;
            reference_depth = read_target(filter->output, w, h);
            for (uint32_t bits : reference_depth)
            {
                float z;
                std::memcpy(&z, &bits, sizeof(z));
                if (!std::isfinite(z) || z < 0) throw std::runtime_error("Invalid sampled Xbox scene depth");
                if (z == 0) continue;
                nearest = (std::min)(nearest, z);
                farthest = (std::max)(farthest, z);
                ++covered;
            }
            if (!filter->verified && covered >= 16 && nearest < farthest)
            {
                filter->verified = true;
                log << "Sampled original race scene depth before composition: " << covered << '/' << w * h
                    << " interior samples, eye-space distance " << nearest << " to " << farthest << ".\n" << std::flush;
            }
        }
        const bool check_output = filter == &ao_apply && parked ? check_parked && !verified_parked_ao :
            !filter->verified && (check_geometry || (filter == &contact_apply && check_parked));
        if (!intermediate && filter != &bloom_extract && filter != &bloom_filter && check_output &&
            (filter != &ssgi_apply || race_depth))
        {
            const auto before = read_target(filter == &temporal_output ? (pre_dlss_scaled ? source : alpha_source) : scene, width, height, true);
            const auto after = read_target(pass_output, width, height, format == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
            if (filter == &temporal_output)
            {
                size_t changed = 0, colored = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    if ((before[i] ^ after[i]) & 0xff000000)
                        throw std::runtime_error("Temporal reconstruction changed Xbox composition alpha");
                    changed += before[i] != after[i];
                    colored += (after[i] & 0xffffff) != (after.front() & 0xffffff);
                }
                if (changed >= 16 && colored >= 16)
                {
                    log << "Temporal reconstruction changed " << changed << " scene pixels before HUD composition.\n" << std::flush;
                    filter->verified = true;
                }
            }
            else if (filter == &ssgi_apply || filter == &headlights_apply)
            {
                size_t brighter = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    int largest = 0;
                    for (unsigned shift : {0, 8, 16})
                    {
                        const int gain = int((after[i] >> shift) & 255) - int((before[i] >> shift) & 255);
                        if (gain < -1) throw std::runtime_error("Additive lighting darkened the scene");
                        largest = (std::max)(largest, gain);
                    }
                    brighter += largest > 2;
                }
                if (brighter >= 16)
                {
                    filter->verified = true;
                    log << (filter == &headlights_apply ? "Race multi-car headlights brightened "
                          : "Race indirect lighting brightened ") << brighter << " RGB pixels.\n" << std::flush;
                }
            }
            else if (filter == &shafts_apply)
            {
                size_t changed = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    for (unsigned shift : {0, 8, 16})
                    {
                        if (std::abs(int((after[i] >> shift) & 255) - int((before[i] >> shift) & 255)) > 2)
                        {
                            ++changed;
                            break;
                        }
                    }
                }
                if (changed >= 16)
                {
                    filter->verified = true;
                    log << "Race volumetric atmosphere updated " << changed << " RGB pixels.\n" << std::flush;
                }
            }
            else if (filter == &camera_blur || filter == &ssr_apply)
            {
                size_t changed = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    for (unsigned shift : {0, 8, 16})
                    {
                        if (std::abs(int((before[i] >> shift) & 255) - int((after[i] >> shift) & 255)) <= 2) continue;
                        ++changed;
                        break;
                    }
                }
                if (changed >= 16)
                {
                    log << (filter == &ssr_apply ? "Race screen-space reflections changed " : "Race camera blur changed ") << changed << " RGB pixels before HUD composition.\n" << std::flush;
                    filter->verified = true;
                }
            }
            else if (filter == &ao_apply || filter == &contact_apply)
            {
                size_t darkened = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    int difference = 0;
                    for (unsigned shift : {0, 8, 16})
                    {
                        const int delta = int((before[i] >> shift) & 255) - int((after[i] >> shift) & 255);
                        if (delta < -1) throw std::runtime_error("Scene visibility pass increased luminance");
                        difference = (std::max)(difference, delta);
                    }
                    darkened += difference > 2;
                }
                if (darkened >= 16)
                {
                    const char* scene_name = !parked ? "Race" : showroom_ao_probe ? "Showroom" : "My Garage";
                    if (filter == &contact_apply)
                    {
                        log << scene_name << " directional contact shadows darkened " << darkened << " RGB pixels.\n" << std::flush;
                        filter->verified = true;
                    }
                    else
                    {
                        log << scene_name << " ambient occlusion darkened " << darkened << " RGB pixels before HUD composition.\n" << std::flush;
                        if (parked) verified_parked_ao = true;
                        else filter->verified = true;
                    }
                }
            }
            else if (before != after)
            {
                log << "Xbox scene " << name << " changed the GPU readback.\n" << std::flush;
                filter->verified = true;
            }
        }
        if (filter == &ssgi_apply) pre_ao_scene = nullptr;
        if (!intermediate) input = pass_output;
    }
    if (do_gpu_prof)
    {
        ++gpu_prof_frames;
        if (gpu_prof_frames == 40)
        {
            double total_ms = 0.0;
            std::vector<std::pair<std::string, double>> rows;
            for (const auto& [k, ns] : gpu_prof_ns)
            {
                const double ms = double(ns) / (30.0 * 1e6);
                total_ms += ms;
                rows.emplace_back(k, ms);
            }
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            log << "=== GPU PASS PROFILE (" << width << "x" << height << ", avg over 30 race frames, total "
                << total_ms << " ms) ===\n";
            for (const auto& [k, ms] : rows)
                log << "  GPU_PASS " << k << ": " << ms << " ms\n";
            if (course_shadow_cache.valid)
            {
                log << "  COURSE_SHADOW_CACHE course=" << course_shadow_cache.course_id
                    << " opaque_chunks=" << course_shadow_cache.opaque_chunks.size()
                    << " alpha_chunks=" << course_shadow_cache.alpha_chunks.size()
                    << " baked_mats=" << course_shadow_cache.baked_materials.size()
                    << " dynamic_casters=" << shadow_casters.size() << "\n";
            }
            log << "=== END GPU PASS PROFILE ===\n" << std::flush;
        }
    }
    if (do_fg && !interp.photo_active)
    {
        prepare_frame_generation(input, depth_image->second.texture, width, height,
                                 has_scene_velocity, frame_mirror_rect, reconstructed, camera_cut);
    }
    if (interp.photo_active && photo_mode)
    {
        const auto ps = photo_mode->render_state();
        if (ps.needs_grade())
        {
            input = apply_photo_grade(input, width, height);
            interp.photo_grade_applied = true;
        }
    }
    filtered_scene_source = source;
    filtered_scene_output = input;
    filtered_scene_revision = source_rev;
    filtered_scene_frame = guest_frame;
    filtered_scene_width = orig_w;
    filtered_scene_height = orig_h;
    filtered_scene_dof = modern_dof_applied;
    filtered_scene_dof_near = active_dof.near_focus;
    filtered_scene_dof_far = active_dof.far_focus;
    filtered_scene_dof_near_scale = active_dof.near_scale;
    filtered_scene_dof_radius_scale = active_dof.radius_scale;
    return input;
}

SDL_GPUTexture* XboxGraphics::apply_photo_grade(SDL_GPUTexture* input, unsigned width, unsigned height)
{
    if (!input || !width || !height || !photo_mode)
    {
        return input;
    }
    const auto ps = photo_mode->render_state();
    if (!screen_sampler)
    {
        SDL_GPUSamplerCreateInfo s{};
        s.min_filter = SDL_GPU_FILTER_LINEAR;
        s.mag_filter = SDL_GPU_FILTER_LINEAR;
        s.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        s.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        s.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        s.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        screen_sampler = SDL_CreateGPUSampler(device, &s);
    }
    if (!photo_grade.pipeline)
    {
        auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
        auto fs = load_shader(device, "photo_grade", SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
        SDL_GPUColorTargetDescription color{};
        color.format = rgba_target_format;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vs.get();
        info.fragment_shader = fs.get();
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.target_info.color_target_descriptions = &color;
        info.target_info.num_color_targets = 1;
        photo_grade.pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (!photo_grade.pipeline)
        {
            throw std::runtime_error(SDL_GetError());
        }
    }
    if (!photo_grade.output || photo_grade.width != width || photo_grade.height != height)
    {
        if (photo_grade.output)
        {
            SDL_ReleaseGPUTexture(device, photo_grade.output);
            photo_grade.output = nullptr;
        }
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = rgba_target_format;
        desc.width = width;
        desc.height = height;
        desc.layer_count_or_depth = 1;
        desc.num_levels = 1;
        desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        photo_grade.output = SDL_CreateGPUTexture(device, &desc);
        if (!photo_grade.output)
        {
            throw std::runtime_error(SDL_GetError());
        }
        photo_grade.width = width;
        photo_grade.height = height;
    }

    struct PhotoGradeUniforms
    {
        std::array<float, 4> params0;
        std::array<float, 4> params1;
        std::array<float, 4> params2;
    };
    const float cam_asp = camera_aspect();
    const float scene_aspect = (cam_asp > 0.1f) ? cam_asp : (float(width) / float((std::max)(height, 1u)));
    PhotoGradeUniforms uniforms{};
    uniforms.params0 = {std::pow(2.0f, ps.exposure_ev), ps.contrast, ps.saturation, ps.temperature};
    uniforms.params1 = {ps.vignette, ps.grain, float(int(ps.preset)), 1.37f};
    uniforms.params2 = {ps.letterbox_aspect(), scene_aspect, hdr_output ? 1.0f : 0.0f,
                        hdr_output ? (std::max)(paper_white_nits / 80.0f, 1.0f) : 1.0f};

    auto* cmd = draw_commands();
    SDL_GPUColorTargetInfo target{};
    target.texture = photo_grade.output;
    target.load_op = SDL_GPU_LOADOP_DONT_CARE;
    target.store_op = SDL_GPU_STOREOP_STORE;
    auto* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
    if (!pass)
    {
        throw std::runtime_error(SDL_GetError());
    }
    SDL_GPUViewport viewport{0.f, 0.f, float(width), float(height), 0.f, 1.f};
    SDL_Rect scissor{0, 0, int(width), int(height)};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_SetGPUScissor(pass, &scissor);
    SDL_BindGPUGraphicsPipeline(pass, photo_grade.pipeline);
    SDL_GPUTextureSamplerBinding binding{input, screen_sampler};
    SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, &uniforms, sizeof(uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    return photo_grade.output;
}

void XboxGraphics::prepare_frame_generation(SDL_GPUTexture* hudless_input, SDL_GPUTexture* depth_tex,
    unsigned width, unsigned height, bool has_scene_velocity,
    const std::array<float, 4>& mirror_rect, bool reused_temporal, bool camera_cut)
{
    if (!sgt::host::frame_generation::active() || !hudless_input || !depth_tex || !width || !height)
    {
        return;
    }

    // 1. Snapshot HUD-less 3D scene before any HUD or 2D passes overwrite/compose onto it.
    if (!fg_hudless_scene || fg_hudless_w != width || fg_hudless_h != height)
    {
        if (fg_hudless_scene)
        {
            fg_retired_scenes.push_back(fg_hudless_scene);
            fg_hudless_scene = nullptr;
        }
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = rgba_target_format;
        desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        desc.width = fg_hudless_w = width;
        desc.height = fg_hudless_h = height;
        desc.layer_count_or_depth = desc.num_levels = 1;
        fg_hudless_scene = SDL_CreateGPUTexture(device, &desc);
        if (!fg_hudless_scene) throw std::runtime_error(SDL_GetError());
    }
    auto* cmd = draw_commands();
    auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
    if (!copy_pass) throw std::runtime_error(SDL_GetError());
    SDL_GPUTextureLocation src_loc{};
    src_loc.texture = hudless_input;
    SDL_GPUTextureLocation dst_loc{};
    dst_loc.texture = fg_hudless_scene;
    SDL_CopyGPUTextureToTexture(copy_pass, &src_loc, &dst_loc, width, height, 1, false);
    SDL_EndGPUCopyPass(copy_pass);

    // 2. Obtain R32_FLOAT depth and R16G16_FLOAT motion (FFX pixel units: prev - curr, +Y down).
    SDL_GPUTexture* fg_depth_tex = nullptr;
    SDL_GPUTexture* fg_motion_tex = nullptr;
    int prep_w = int(width);
    int prep_h = int(height);
    float jit_x = 0.f;
    float jit_y = 0.f;

    if (reused_temporal && temporal && temporal->active() && temporal_textures[1] && temporal_textures[2])
    {
        fg_depth_tex = temporal_textures[1];
        fg_motion_tex = temporal_textures[2];
        prep_w = temporal->render_width();
        prep_h = temporal->render_height();
        if (jitter_frame == guest_frame)
        {
            jit_x = current_jitter[0];
            jit_y = current_jitter[1];
        }
    }
    else
    {
        if (!fg_prepare_pipeline)
        {
            const auto vertex = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
            const auto fragment = load_shader(device, "xbox_fg_prepare", SDL_GPU_SHADERSTAGE_FRAGMENT, 2, 1);
            SDL_GPUColorTargetDescription targets[2]{};
            targets[0].format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
            targets[1].format = SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
            SDL_GPUGraphicsPipelineCreateInfo info{};
            info.vertex_shader = vertex.get();
            info.fragment_shader = fragment.get();
            info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
            info.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
            info.target_info.color_target_descriptions = targets;
            info.target_info.num_color_targets = 2;
            fg_prepare_pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
            if (!fg_prepare_pipeline) throw std::runtime_error(SDL_GetError());
        }
        if (!fg_depth || !fg_motion || fg_prepare_w != width || fg_prepare_h != height)
        {
            if (fg_depth) SDL_ReleaseGPUTexture(device, fg_depth);
            if (fg_motion) SDL_ReleaseGPUTexture(device, fg_motion);
            fg_depth = nullptr;
            fg_motion = nullptr;
            SDL_GPUTextureCreateInfo ddesc{};
            ddesc.type = SDL_GPU_TEXTURETYPE_2D;
            ddesc.format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
            ddesc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
            ddesc.width = width;
            ddesc.height = height;
            ddesc.layer_count_or_depth = ddesc.num_levels = 1;
            fg_depth = SDL_CreateGPUTexture(device, &ddesc);
            if (!fg_depth) throw std::runtime_error(SDL_GetError());

            SDL_GPUTextureCreateInfo mdesc = ddesc;
            mdesc.format = SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
            fg_motion = SDL_CreateGPUTexture(device, &mdesc);
            if (!fg_motion) throw std::runtime_error(SDL_GetError());
            fg_prepare_w = width;
            fg_prepare_h = height;
        }
        static constexpr std::array<float, 16> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        struct FgPrepareUniforms
        {
            std::array<float, 16> previous_clip;
            std::array<float, 4> dimensions;
            std::array<float, 4> mirror_rect;
        } constants{
            camera_continuous ? previous_clip : identity,
            {float(width), float(height), 0.f, has_scene_velocity ? 1.f : 0.f},
            mirror_rect};
        SDL_GPUColorTargetInfo targets[2]{};
        targets[0].texture = fg_depth;
        targets[0].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[0].store_op = SDL_GPU_STOREOP_STORE;
        targets[1].texture = fg_motion;
        targets[1].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[1].store_op = SDL_GPU_STOREOP_STORE;
        auto* pass = SDL_BeginGPURenderPass(cmd, targets, 2, nullptr);
        if (!pass) throw std::runtime_error(SDL_GetError());
        const SDL_GPUTextureSamplerBinding bindings[]{
            {depth_tex, point_sampler()},
            {has_scene_velocity ? scene_velocity : depth_tex, point_sampler()}};
        SDL_BindGPUGraphicsPipeline(pass, fg_prepare_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0, bindings, 2);
        SDL_PushGPUFragmentUniformData(cmd, 0, &constants, sizeof(constants));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
        fg_depth_tex = fg_depth;
        fg_motion_tex = fg_motion;
    }

    // 3. Populate camera basis, near/far, FOV and timing, then dispatch FFX Prepare.
    const auto& m = current_camera.projection;
    const float fov = 2.f * std::atan(std::abs(m[11] / m[5]));
    float near_z = std::abs(m[10]) > 1e-6f ? std::abs(m[14] / m[10]) : 0.1f;
    float far_z = std::abs(m[10] - m[11]) > 1e-6f ? std::abs(m[14] / (m[10] - m[11])) : 1000.f;
    if (!(near_z > 0.f) || !(far_z > near_z) || !std::isfinite(near_z) || !std::isfinite(far_z))
    {
        near_z = 0.1f;
        far_z = 1000.f;
    }

    const auto axis = [](const RaceCamera& cam, unsigned col) -> std::array<float, 3>
    {
        const float diag = cam.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
        const float sign = std::copysign(1.f, diag);
        return {cam.view[col] * sign, cam.view[col + 4] * sign, cam.view[col + 8] * sign};
    };
    const auto right = axis(current_camera, 0);
    const auto up = axis(current_camera, 1);
    const auto forward = axis(current_camera, 2);

    const Uint64 now_ns = SDL_GetTicksNS();
    const float delta_ms = fg_last_prepare_ns ? float(double(now_ns - fg_last_prepare_ns) / 1e6) : 16.6667f;
    const bool reset = camera_cut || !camera_continuous || !fg_last_prepare_ns || delta_ms > 250.f;
    fg_last_prepare_ns = now_ns;

    sgt::host::FrameGenPrepareParams fg_params{};
    fg_params.render_width = prep_w;
    fg_params.render_height = prep_h;
    fg_params.jitter_x = jit_x;
    fg_params.jitter_y = jit_y;
    fg_params.delta_ms = delta_ms;
    fg_params.near_plane = near_z;
    fg_params.far_plane = far_z;
    fg_params.fov_vertical = fov;
    fg_params.camera_position[0] = current_inv_view[12];
    fg_params.camera_position[1] = current_inv_view[13];
    fg_params.camera_position[2] = current_inv_view[14];
    fg_params.camera_right[0] = right[0];
    fg_params.camera_right[1] = right[1];
    fg_params.camera_right[2] = right[2];
    fg_params.camera_up[0] = up[0];
    fg_params.camera_up[1] = up[1];
    fg_params.camera_up[2] = up[2];
    fg_params.camera_forward[0] = forward[0];
    fg_params.camera_forward[1] = forward[1];
    fg_params.camera_forward[2] = forward[2];
    fg_params.reversed_depth = display_reversed_depth();
    fg_params.reset = reset;

    fg_prepared_frame = sgt::host::frame_generation::prepare(cmd, fg_depth_tex, fg_motion_tex, fg_params);
}

