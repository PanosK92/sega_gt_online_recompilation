// Xbox GPU visibility queries, stage/sky IBL lighting, camera sampling,
// temporal upscaler lifecycle, and background pipeline warmup.
#include "render/xbox_graphics.h"
#include "render/xbox_shaders.h"
#include "qol/photo_mode.h"
#include "qol/xbox_qol.h"
#include "xbox/runtime.h"
#include "app/package_paths.h"

#include <DirectXMath.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <string>

using sgt::render::filter_pipeline_key;
using sgt::render::load_compute;
using sgt::render::load_shader;

// Keep the guest counter on the GPU across draws. Only GET_REPORT (or a change
// of physical resolution) needs a CPU-visible total. Repeated reports reuse it.
void XboxGraphics::finish_visibility(Cpu& cpu, std::ostream& log, std::optional<uint32_t> address)
{
    retire_visibility(cpu, log, false);
    if (!visibility_bounds.w)
    {
        if (address)
        {
            // A repeated GET_REPORT inherits all preceding draws in this
            // counter, including reductions still executing on the GPU.
            const bool synchronous = cpu.rd32(*address + 12) != UINT32_MAX;
            VisibilityReadback report{nullptr, nullptr, address, visibility_epoch, 1, visibility_draws, 0};
            if (!pending_visibility_reports.empty())
            {
                pending_visibility_reports.push_back(std::move(report));
                if (synchronous)
                {
                    submit_draws(true, SubmitPurpose::visibility);
                    retire_visibility(cpu, log, true);
                }
            }
            else
            {
                visibility_reports.push_back(std::move(report));
                retire_visibility(cpu, log, synchronous);
            }
        }
        return;
    }
    const bool follows_draws = pending_draws != nullptr;
    const uint32_t pixels = check_geometry && (!reported_visibility || !reported_visible_samples) ?
                            visibility_width * visibility_height : 0;
    next_pass_end_reason = 6;
    end_mesh_pass();
    auto* reference = (!begin_occlusion || check_geometry) ? reduce_visibility(pixels) : nullptr;
    if (begin_occlusion && visibility_queries.empty())
        throw std::runtime_error("Xbox visibility counter has no hardware query");
    pending_visibility_reports.push_back({nullptr, reference, address, visibility_epoch, visibility_scale, visibility_draws,
                                          pixels, std::move(visibility_queries)});
    if (begin_occlusion && profile_end_ms) ++profile_hardware_reports;
    visibility_queries.clear();
    visibility_bounds = {};
    if (address && cpu.rd32(*address + 12) != UINT32_MAX)
    {
        submit_draws(true, SubmitPurpose::visibility);
        retire_visibility(cpu, log, true);
    }
    else if (profile_end_ms)
    {
        ++profile_async_reports;
        if (follows_draws) ++profile_visibility_shared_submissions;
        profile_visibility_depth = (std::max)(profile_visibility_depth, visibility_reports.size() + pending_visibility_reports.size());
    }
}

SDL_GPUTransferBuffer* XboxGraphics::reduce_visibility(uint32_t pixels)
{
    if (!visibility_reduce)
    {
        const auto pipeline = [&](const char* name, bool final) {
            SDL_GPUComputePipelineCreateInfo info{};
            info.num_samplers = info.num_uniform_buffers = final ? 0 : 1;
            info.num_readonly_storage_buffers = final ? 1 : 0;
            info.num_readwrite_storage_buffers = 1;
            info.threadcount_x = final ? 64 : 8;
            info.threadcount_y = final ? 1 : 8;
            info.threadcount_z = 1;
            return load_compute(device, name, info);
        };
        visibility_reduce = pipeline("xbox_visibility", false);
        visibility_total = pipeline("xbox_visibility_total", true);
        SDL_GPUBufferCreateInfo buffer{};
        buffer.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
        buffer.size = 64 * sizeof(uint64_t);
        visibility_groups = SDL_CreateGPUBuffer(device, &buffer);
        buffer.size = sizeof(uint64_t);
        visibility_count = SDL_CreateGPUBuffer(device, &buffer);
        if (!visibility_groups || !visibility_count) throw std::runtime_error(SDL_GetError());
        if (!screen_pipeline) create_screen_pipeline();
    }
    // The reduction reads the mask produced by the preceding draw. Record
    // both on one SDL command buffer and fence the copy that follows them.
    auto* cmd = draw_commands();
    const auto begin = [&](SDL_GPUBuffer* output) {
        SDL_GPUStorageBufferReadWriteBinding write{output, false};
        auto* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &write, 1);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        return pass;
    };
    auto* pass = begin(visibility_groups);
    SDL_BindGPUComputePipeline(pass, visibility_reduce);
    const SDL_GPUTextureSamplerBinding mask{visibility_target, screen_sampler};
    SDL_BindGPUComputeSamplers(pass, 0, &mask, 1);
    SDL_Rect region{};
    const SDL_Rect target{0, 0, int(visibility_width), int(visibility_height)};
    SDL_GetRectIntersection(&target, &visibility_bounds, &region);
    const uint32_t bounds[]{uint32_t(region.x), uint32_t(region.y), uint32_t(region.w), uint32_t(region.h)};
    SDL_PushGPUComputeUniformData(cmd, 0, bounds, sizeof(bounds));
    SDL_DispatchGPUCompute(pass, 8, 8, 1);
    SDL_EndGPUComputePass(pass);
    pass = begin(visibility_count);
    SDL_BindGPUComputePipeline(pass, visibility_total);
    SDL_BindGPUComputeStorageBuffers(pass, 0, &visibility_groups, 1);
    SDL_DispatchGPUCompute(pass, 1, 1, 1);
    SDL_EndGPUComputePass(pass);
    auto* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy)
    {
        const std::string error = SDL_GetError();
        cancel_draws();
        throw std::runtime_error(error);
    }
    // Verification downloads the same draw's full R32 mask alongside the
    // reduction, so it also exercises overlapping reports and deferred reads.
    const auto release = [this](SDL_GPUTransferBuffer* p) { SDL_ReleaseGPUTransferBuffer(device, p); };
    std::unique_ptr<SDL_GPUTransferBuffer, decltype(release)> allocated(nullptr, release);
    if (pixels || available_visibility_buffers.empty())
    {
        SDL_GPUTransferBufferCreateInfo transfer{};
        transfer.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        transfer.size = pixels ? visibility_mask_offset + 4 * pixels : sizeof(uint64_t);
        allocated.reset(SDL_CreateGPUTransferBuffer(device, &transfer));
        if (!allocated)
        {
            const std::string error = SDL_GetError();
            SDL_EndGPUCopyPass(copy);
            cancel_draws();
            throw std::runtime_error(error);
        }
    }
    const SDL_GPUBufferRegion from{visibility_count, 0, sizeof(uint64_t)};
    const SDL_GPUTransferBufferLocation to{allocated ? allocated.get() : available_visibility_buffers.back(), 0};
    SDL_DownloadFromGPUBuffer(copy, &from, &to);
    if (pixels)
    {
        const SDL_GPUTextureRegion mask_region{visibility_target, 0, 0, 0, 0, 0, visibility_width, visibility_height, 1};
        const SDL_GPUTextureTransferInfo mask_output{to.transfer_buffer, visibility_mask_offset, 0, 0};
        SDL_DownloadFromGPUTexture(copy, &mask_region, &mask_output);
    }
    SDL_EndGPUCopyPass(copy);
    if (allocated) allocated.release();
    else available_visibility_buffers.pop_back();
    return to.transfer_buffer;
}

void XboxGraphics::retire_visibility(Cpu& cpu, std::ostream& log, bool wait)
{
    if (wait && !pending_visibility_reports.empty())
        submit_draws(true, SubmitPurpose::visibility);
    while (!visibility_reports.empty())
    {
        const auto& report = visibility_reports.front();
        uint64_t hits = 0;
        if (report.fence)
        {
            if (wait)
            {
                if (!SDL_WaitForGPUFences(device, true, &report.fence->fence, 1)) throw std::runtime_error(SDL_GetError());
            }
            else if (!SDL_QueryGPUFence(device, report.fence->fence)) break;
            for (auto* query : report.queries)
            {
                const auto* data = SDL_MapGPUTransferBuffer(device, query, false);
                if (!data) throw std::runtime_error(SDL_GetError());
                uint64_t samples;
                std::memcpy(&samples, data, sizeof(samples));
                SDL_UnmapGPUTransferBuffer(device, query);
                hits += samples;
            }
            if (report.buffer)
            {
                const auto* data = SDL_MapGPUTransferBuffer(device, report.buffer, false);
                if (!data) throw std::runtime_error(SDL_GetError());
                uint64_t reduced;
                std::memcpy(&reduced, data, sizeof(reduced));
                uint64_t reference = 0;
                if (report.reference_pixels)
                {
                    const auto* mask = reinterpret_cast<const float*>(static_cast<const uint8_t*>(data) + visibility_mask_offset);
                    for (uint32_t i = 0; i < report.reference_pixels; ++i)
                        reference += uint64_t(mask[i]);
                }
                SDL_UnmapGPUTransferBuffer(device, report.buffer);
                if (!report.queries.empty() && hits != reduced)
                    throw std::runtime_error("DirectX occlusion count differs from the GPU mask reduction");
                hits = reduced;
                if (report.reference_pixels)
                {
                    if (!report.queries.empty() && (!reported_visibility || (hits && !reported_visible_samples)))
                        log << "DirectX occlusion query matched " << hits << " physical samples.\n" << std::flush;
                    if (reference != hits)
                        throw std::runtime_error("GPU visibility total differs from full mask readback");
                    if (!reported_visibility || (hits && !reported_visible_samples))
                        log << "GPU visibility reduction matched " << hits << " physical samples.\n" << std::flush;
                    SDL_ReleaseGPUTransferBuffer(device, report.buffer);
                }
                else available_visibility_buffers.push_back(report.buffer);
            }
            available_visibility_buffers.insert(available_visibility_buffers.end(), report.queries.begin(), report.queries.end());
        }
        // CLEAR starts a new count. Reports and partial sums arrive in GPU
        // order even if the game has already submitted several newer tests.
        if (completed_visibility_epoch != report.epoch)
        {
            completed_visibility_epoch = report.epoch;
            visibility_samples = 0;
        }
        visibility_samples += double(hits) / (report.scale * report.scale);
        const auto address = report.address;
        const unsigned draws = report.draws;
        visibility_reports.pop_front();
        if (address) publish_visibility(cpu, log, *address, visibility_samples, draws);
    }
}

void XboxGraphics::publish_visibility(Cpu& cpu, std::ostream& log, uint32_t address, double total, unsigned draws)
{
    const auto samples = uint32_t(uint64_t(total + 0.5));
    cpu.wr64(address, xbox_elapsed_ns());
    cpu.wr32(address + 8, samples);
    cpu.wr32(address + 12, 0);
    if (!reported_visibility || (samples && !reported_visible_samples))
    {
        log << "Xbox GPU completed visibility report with " << samples << " samples from " << draws << " draws.\n" << std::flush;
        reported_visibility = true;
        if (samples) reported_visible_samples = true;
    }
}

void XboxGraphics::create_screen_pipeline(bool replay_depth)
{
    const auto* name = replay_depth ? "xbox_replay_depth" : "xbox_screen";
    auto vertex = load_shader(device, name, SDL_GPU_SHADERSTAGE_VERTEX, 0);
    auto fragment = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, replay_depth ? 3 : 1);
    SDL_GPUSamplerCreateInfo sampler{};
    sampler.min_filter = sampler.mag_filter = SDL_GPU_FILTER_LINEAR;
    sampler.address_mode_u = sampler.address_mode_v = sampler.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    if (!screen_sampler) screen_sampler = SDL_CreateGPUSampler(device, &sampler);
    if (!screen_sampler) throw std::runtime_error(SDL_GetError());
    SDL_GPUColorTargetDescription color{};
    color.format = rgba_target_format;
    SDL_GPUGraphicsPipelineCreateInfo pipeline{};
    pipeline.vertex_shader = vertex.get();
    pipeline.fragment_shader = fragment.get();
    pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pipeline.target_info.color_target_descriptions = &color;
    pipeline.target_info.num_color_targets = 1;
    auto& handle = replay_depth ? replay_depth_pipeline : screen_pipeline;
    handle = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
    if (!handle) throw std::runtime_error(SDL_GetError());
}

// Ensure persistent GPU resources exist for the Stage Lighting + Live Sky IBL + L2 SH buffer
// and the 6-mip FP16 GGX prefiltered specular environment cubemap.
// Layout matches `shaders/xbox_stage_ibl.hlsli` (18 x float4 = 288 bytes).
void XboxGraphics::ensure_stage_ibl_resources()
{
    static constexpr uint32_t kStageIblBytes = 18u * 4u * sizeof(float);
    bool created_buffer = false;
    if (!stage_ibl_buffer)
    {
        SDL_GPUBufferCreateInfo info{};
        info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                     SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE |
                     SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        info.size = kStageIblBytes;
        stage_ibl_buffer = SDL_CreateGPUBuffer(device, &info);
        if (!stage_ibl_buffer) throw std::runtime_error(SDL_GetError());
        created_buffer = true;
    }
    if (!stage_ibl_zero_buffer)
    {
        SDL_GPUBufferCreateInfo info{};
        info.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        info.size = kStageIblBytes;
        stage_ibl_zero_buffer = SDL_CreateGPUBuffer(device, &info);
        if (!stage_ibl_zero_buffer) throw std::runtime_error(SDL_GetError());
        created_buffer = true;
    }
    if (!stage_ibl_upload)
    {
        SDL_GPUTransferBufferCreateInfo info{};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        info.size = 512;
        stage_ibl_upload = SDL_CreateGPUTransferBuffer(device, &info);
        if (!stage_ibl_upload) throw std::runtime_error(SDL_GetError());
    }
    bool created_dummy_cube = false;
    if (!dummy_ibl_cube)
    {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_CUBE;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        info.width = info.height = 1;
        info.layer_count_or_depth = 6;
        info.num_levels = 1;
        dummy_ibl_cube = SDL_CreateGPUTexture(device, &info);
        if (!dummy_ibl_cube) throw std::runtime_error(SDL_GetError());
        created_dummy_cube = true;
    }
    if (!prefilter_src_cube)
    {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_CUBE;
        info.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        info.width = info.height = prefilter_cube_size;
        info.layer_count_or_depth = 6;
        info.num_levels = 1;
        prefilter_src_cube = SDL_CreateGPUTexture(device, &info);
        if (!prefilter_src_cube) throw std::runtime_error(SDL_GetError());
    }
    if (!prefiltered_env_cube)
    {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_CUBE;
        info.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        info.width = info.height = prefilter_cube_size;
        info.layer_count_or_depth = 6;
        info.num_levels = prefilter_mip_count;
        prefiltered_env_cube = SDL_CreateGPUTexture(device, &info);
        if (!prefiltered_env_cube) throw std::runtime_error(SDL_GetError());
    }
    if (!stage_env_sampler)
    {
        SDL_GPUSamplerCreateInfo sinfo{};
        sinfo.min_filter = sinfo.mag_filter = SDL_GPU_FILTER_LINEAR;
        sinfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        sinfo.address_mode_u = sinfo.address_mode_v = sinfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        stage_env_sampler = SDL_CreateGPUSampler(device, &sinfo);
        if (!stage_env_sampler) throw std::runtime_error(SDL_GetError());
    }
    if (created_buffer || created_dummy_cube)
    {
        last_gpu_pass = "stage_ibl_init";
        end_mesh_pass();
        void* mapped = SDL_MapGPUTransferBuffer(device, stage_ibl_upload, true);
        if (!mapped) throw std::runtime_error(SDL_GetError());
        std::memset(mapped, 0, 512);
        SDL_UnmapGPUTransferBuffer(device, stage_ibl_upload);
        auto* cmd = draw_commands();
        auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
        if (!copy_pass)
        {
            cancel_draws();
            throw std::runtime_error(SDL_GetError());
        }
        if (created_buffer)
        {
            const SDL_GPUTransferBufferLocation src{stage_ibl_upload, 0};
            const SDL_GPUBufferRegion dst{stage_ibl_buffer, 0, kStageIblBytes};
            const SDL_GPUBufferRegion dst_zero{stage_ibl_zero_buffer, 0, kStageIblBytes};
            SDL_UploadToGPUBuffer(copy_pass, &src, &dst, false);
            SDL_UploadToGPUBuffer(copy_pass, &src, &dst_zero, false);
        }
        if (created_dummy_cube)
        {
            SDL_GPUTextureTransferInfo from{};
            from.transfer_buffer = stage_ibl_upload;
            from.pixels_per_row = 64; // 64 * 4B = 256B D3D12 row pitch alignment.
            from.rows_per_layer = 1;
            for (Uint32 face = 0; face < 6; ++face)
            {
                SDL_GPUTextureRegion to{};
                to.texture = dummy_ibl_cube;
                to.layer = face;
                to.w = to.h = to.d = 1;
                SDL_UploadToGPUTexture(copy_pass, &from, &to, false);
            }
        }
        SDL_EndGPUCopyPass(copy_pass);
    }
}

void XboxGraphics::upload_stage_lighting(bool seed_sky)
{
    last_gpu_pass = "stage_lighting";
    ensure_stage_ibl_resources();
    end_mesh_pass();
    const bool ibl_active = use_pbr && use_ibl;
    const uint32_t flags = (stage_lighting.valid ? 1u : 0u) |
                           ((use_mirror && stage_lighting.from_course_table) ? 2u : 0u) |
                           (stage_lighting.is_night ? 4u : 0u) |
                           (stage_lighting.from_course_table ? 8u : 0u) |
                           (ibl_active ? 16u : 0u);
    std::array<std::array<float, 4>, 10> payload{};
    if (seed_sky)
    {
        const auto& sky = stage_lighting.fallback_sky_linear;
        const auto& gnd = stage_lighting.fallback_ground_linear;
        const float sky_luma = xbox_stage_lighting_detail::luma_rgb(sky);
        payload[0] = {sky[0], sky[1], sky[2], sky_luma};
        payload[1] = {sky[0], sky[1], sky[2], sky_luma};
        payload[2] = {sky[0], sky[1], sky[2], 0.0f};
        payload[3] = {gnd[0], gnd[1], gnd[2], 0.0f};
        stage_ibl_seeded = true;
    }
    const bool env_cube_usable = ibl_active && (prefiltered_env_ready || has_live_stage_env_cube());
    const float max_mip = (ibl_active && prefiltered_env_ready) ? float(prefilter_mip_count - 1u) : 0.0f;
    payload[4] = {stage_lighting.sun_eye_dir[0], stage_lighting.sun_eye_dir[1], stage_lighting.sun_eye_dir[2], stage_lighting.sun_strength};
    payload[5] = {stage_lighting.sun_diffuse_linear[0], stage_lighting.sun_diffuse_linear[1], stage_lighting.sun_diffuse_linear[2], stage_lighting.direct_share};
    payload[6] = {stage_lighting.sun_specular_linear[0], stage_lighting.sun_specular_linear[1], stage_lighting.sun_specular_linear[2], stage_lighting.shadow_strength};
    payload[7] = {stage_lighting.view_up_eye[0], stage_lighting.view_up_eye[1], stage_lighting.view_up_eye[2], float(flags)};
    payload[8] = {stage_lighting.view_right_eye[0], stage_lighting.view_right_eye[1], stage_lighting.view_right_eye[2], env_cube_usable ? 1.0f : 0.0f};
    payload[9] = {stage_lighting.view_fwd_eye[0], stage_lighting.view_fwd_eye[1], stage_lighting.view_fwd_eye[2], max_mip};

    const uint32_t byte_offset = seed_sky ? 0u : uint32_t(4 * 4 * sizeof(float));
    const uint32_t byte_size = seed_sky ? uint32_t(10 * 4 * sizeof(float)) : uint32_t(6 * 4 * sizeof(float));
    void* mapped = SDL_MapGPUTransferBuffer(device, stage_ibl_upload, true);
    if (!mapped) throw std::runtime_error(SDL_GetError());
    std::memcpy(mapped, reinterpret_cast<const uint8_t*>(payload.data()) + byte_offset, byte_size);
    SDL_UnmapGPUTransferBuffer(device, stage_ibl_upload);

    auto* cmd = draw_commands();
    auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
    if (!copy_pass)
    {
        cancel_draws();
        throw std::runtime_error(SDL_GetError());
    }
    const SDL_GPUTransferBufferLocation src{stage_ibl_upload, 0};
    const SDL_GPUBufferRegion dst{stage_ibl_buffer, byte_offset, byte_size};
    SDL_UploadToGPUBuffer(copy_pass, &src, &dst, false);
    SDL_EndGPUCopyPass(copy_pass);
}

void XboxGraphics::update_stage_sky_ibl(SDL_GPUTexture* scene_color, SDL_GPUTexture* depth_tex, bool race_depth,
                                        const std::array<float, 4>& clip_zw, unsigned motion_w, unsigned motion_h)
{
    ensure_stage_ibl_resources();
    if (!sky_ibl_pipeline)
    {
        sky_ibl_pipeline = take_prewarmed_compute("xbox_sky_ibl");
        if (!sky_ibl_pipeline)
        {
            SDL_GPUComputePipelineCreateInfo info{};
            info.num_samplers = 3;
            info.num_readwrite_storage_buffers = 1;
            info.num_uniform_buffers = 1;
            info.threadcount_x = 64;
            info.threadcount_y = info.threadcount_z = 1;
            sky_ibl_pipeline = load_compute(device, "xbox_sky_ibl", info);
        }
    }
    if (!ibl_prefilter_pipeline)
    {
        ibl_prefilter_pipeline = take_prewarmed_compute("xbox_ibl_prefilter");
        if (!ibl_prefilter_pipeline)
        {
            SDL_GPUComputePipelineCreateInfo info{};
            info.num_samplers = 1;
            info.num_readonly_storage_buffers = 1;
            info.num_readwrite_storage_textures = 6;
            info.num_uniform_buffers = 1;
            info.threadcount_x = 8;
            info.threadcount_y = 8;
            info.threadcount_z = 1;
            ibl_prefilter_pipeline = load_compute(device, "xbox_ibl_prefilter", info);
        }
    }
    if (!screen_pipeline) create_screen_pipeline();
    const uint64_t effective_guest_frame = interp.replaying ? interp.replay_guest_frame : guest_frame;
    const uint64_t env_cube_age = effective_guest_frame >= active_stage_env_cube_frame
        ? (effective_guest_frame - active_stage_env_cube_frame)
        : (active_stage_env_cube_frame - effective_guest_frame);
    const bool has_env_cube = active_stage_env_cube != nullptr && env_cube_age <= 30;
    const auto& m = current_camera.projection;
    const float sx = std::copysign(1.f, m[0]);
    const float sy = std::copysign(1.f, m[5]);
    const float sz = std::copysign(1.f, m[11]);
    const uint64_t now_ns = SDL_GetTicksNS();
    const float ibl_dt = stage_ibl_last_update_ns && now_ns > stage_ibl_last_update_ns
        ? std::clamp(float(double(now_ns - stage_ibl_last_update_ns) / 1e9), 0.002f, 0.1f)
        : (1.0f / 60.0f);
    stage_ibl_last_update_ns = now_ns;
    const bool hard_reset = !stage_ibl_seeded || stage_ibl_reset_pending || (has_env_cube && !stage_ibl_cube_seeded);
    const float blend_alpha = hard_reset ? 1.0f : (1.0f - std::exp(-1.5f * ibl_dt));
    stage_ibl_reset_pending = false;
    if (has_env_cube) stage_ibl_cube_seeded = true;
    std::array<float, 4> mirror_rect{0, 0, 0, 0};
    if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0 && motion_w > 0 && motion_h > 0)
    {
        mirror_rect = {float(frame_mirror_view.x) / float(motion_w), float(frame_mirror_view.y) / float(motion_h),
                       float(frame_mirror_view.x + frame_mirror_view.w) / float(motion_w), float(frame_mirror_view.y + frame_mirror_view.h) / float(motion_h)};
    }
    const std::array<float, 4> params[]{
        {stage_lighting.sun_world_dir[0], stage_lighting.sun_world_dir[1], stage_lighting.sun_world_dir[2], has_env_cube ? 1.0f : 0.0f},
        {stage_lighting.sun_eye_dir[0] * sx, stage_lighting.sun_eye_dir[1] * sy, stage_lighting.sun_eye_dir[2] * sz, blend_alpha},
        {stage_lighting.fallback_sky_linear[0], stage_lighting.fallback_sky_linear[1], stage_lighting.fallback_sky_linear[2], stage_lighting.sun_strength},
        {stage_lighting.fallback_ground_linear[0], stage_lighting.fallback_ground_linear[1], stage_lighting.fallback_ground_linear[2], float(extended_scene_active())},
        mirror_rect,
        {std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), (scene_color && depth_tex && race_depth) ? (display_reversed_depth() ? 2.0f : 1.0f) : 0.0f, stage_lighting.is_night ? 1.0f : 0.0f},
        clip_zw,
        {stage_lighting.view_up_eye[0] * sx, stage_lighting.view_up_eye[1] * sy, stage_lighting.view_up_eye[2] * sz, stage_lighting.from_course_table ? 1.0f : 0.0f}};

    auto* cmd = draw_commands();
    {
        const SDL_GPUStorageBufferReadWriteBinding output{stage_ibl_buffer, false};
        auto* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &output, 1);
        if (!pass)
        {
            cancel_draws();
            throw std::runtime_error(SDL_GetError());
        }
        SDL_BindGPUComputePipeline(pass, sky_ibl_pipeline);
        const SDL_GPUTextureSamplerBinding inputs[]{
            {has_env_cube ? active_stage_env_cube : dummy_ibl_cube, screen_sampler},
            {scene_color, screen_sampler},
            {depth_tex, point_sampler()}};
        SDL_BindGPUComputeSamplers(pass, 0, inputs, 3);
        SDL_PushGPUComputeUniformData(cmd, 0, params, sizeof(params));
        SDL_DispatchGPUCompute(pass, 1, 1, 1);
        SDL_EndGPUComputePass(pass);
    }

    // Skip GGX cubemap prefiltering when PBR or IBL is disabled (live toggle / Ctrl+G).
    if (!(use_pbr && use_ibl))
        return;

    // Build linear FP16 HDR mip 0 source cubemap + 6-mip GGX prefiltered specular cubemap.
    const bool is_course = stage_lighting.from_course_table;
    // On track the Xbox cube uses each car's texture matrix. Only the
    // world-space dome reconstructed from live sky samples is stable for all meshes.
    const bool room_cube = has_env_cube && !is_course;
    {
        SDL_GPUStorageTextureReadWriteBinding src_faces[6]{};
        for (Uint32 f = 0; f < 6u; ++f)
            src_faces[f] = {prefilter_src_cube, 0u, f, false};
        auto* pass = SDL_BeginGPUComputePass(cmd, src_faces, 6u, nullptr, 0u);
        if (!pass)
        {
            cancel_draws();
            throw std::runtime_error(SDL_GetError());
        }
        SDL_BindGPUComputePipeline(pass, ibl_prefilter_pipeline);
        const SDL_GPUTextureSamplerBinding src_in{room_cube ? active_stage_env_cube : dummy_ibl_cube, stage_env_sampler};
        SDL_BindGPUComputeSamplers(pass, 0, &src_in, 1);
        SDL_BindGPUComputeStorageBuffers(pass, 0, &stage_ibl_buffer, 1);
        const std::array<float, 4> pf_params[]{
            {float(prefilter_cube_size), 0.0f, 0.0f, room_cube ? 1.0f : 0.0f}};
        SDL_PushGPUComputeUniformData(cmd, 0, pf_params, sizeof(pf_params));
        const Uint32 groups = (prefilter_cube_size + 7u) / 8u;
        SDL_DispatchGPUCompute(pass, groups, groups, 6u);
        SDL_EndGPUComputePass(pass);
    }
    for (Uint32 mip = 0; mip < prefilter_mip_count; ++mip)
    {
        const Uint32 mip_size = (std::max)(1u, prefilter_cube_size >> mip);
        const float rough = float(mip) / float(prefilter_mip_count - 1u);
        SDL_GPUStorageTextureReadWriteBinding dst_faces[6]{};
        for (Uint32 f = 0; f < 6u; ++f)
            dst_faces[f] = {prefiltered_env_cube, mip, f, false};
        auto* pass = SDL_BeginGPUComputePass(cmd, dst_faces, 6u, nullptr, 0u);
        if (!pass)
        {
            cancel_draws();
            throw std::runtime_error(SDL_GetError());
        }
        SDL_BindGPUComputePipeline(pass, ibl_prefilter_pipeline);
        const SDL_GPUTextureSamplerBinding src_in{prefilter_src_cube, stage_env_sampler};
        SDL_BindGPUComputeSamplers(pass, 0, &src_in, 1);
        SDL_BindGPUComputeStorageBuffers(pass, 0, &stage_ibl_buffer, 1);
        const std::array<float, 4> pf_params[]{
            {float(mip_size), rough, 1.0f, 1.0f}};
        SDL_PushGPUComputeUniformData(cmd, 0, pf_params, sizeof(pf_params));
        const Uint32 groups = (mip_size + 7u) / 8u;
        SDL_DispatchGPUCompute(pass, groups, groups, 6u);
        SDL_EndGPUComputePass(pass);
    }
    prefiltered_env_ready = true;
}

void XboxGraphics::record_radial_wheel_hub(unsigned slot, uint32_t motion_layer, float delta_spin,
                                           const std::array<float, 16>& mv,
                                           const std::array<float, 4>& curr_uv0, const std::array<float, 4>& curr_uv1,
                                           const std::array<float, 4>& curr_w,
                                           bool has_prev_uv,
                                           const std::array<float, 4>& prev_uv0, const std::array<float, 4>& prev_uv1,
                                           const std::array<float, 4>& prev_w,
                                           bool has_bounds,
                                           const std::array<float, 3>& local_min, const std::array<float, 3>& local_max)
{
    if (slot >= frame_wheel_hubs.size() || !std::isfinite(delta_spin))
        return;
    auto& hub = frame_wheel_hubs[slot];
    if (!hub.active)
    {
        hub.active = true;
        hub.motion_layer = motion_layer;
        hub.delta_spin = delta_spin;
        hub.model_view = mv;
        hub.curr_uv_row0 = curr_uv0;
        hub.curr_uv_row1 = curr_uv1;
        hub.curr_w_row = curr_w;
        hub.has_prev_uv = has_prev_uv;
        hub.prev_uv_row0 = prev_uv0;
        hub.prev_uv_row1 = prev_uv1;
        hub.prev_w_row = prev_w;
        hub.has_bounds = false;
        hub.local_min = {FLT_MAX, FLT_MAX, FLT_MAX};
        hub.local_max = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    }
    else if (has_prev_uv && !hub.has_prev_uv)
    {
        hub.has_prev_uv = true;
        hub.prev_uv_row0 = prev_uv0;
        hub.prev_uv_row1 = prev_uv1;
        hub.prev_w_row = prev_w;
    }
    if (has_bounds)
    {
        for (int k = 0; k < 3; ++k)
        {
            if (local_min[k] < hub.local_min[k]) hub.local_min[k] = local_min[k];
            if (local_max[k] > hub.local_max[k]) hub.local_max[k] = local_max[k];
        }
        hub.has_bounds = true;
    }
}

// Filter a rendered 3D source before the Xbox composites it with the interface.
// Keep the original surface intact for later draws and guest readback.
void XboxGraphics::sample_scene_camera(Cpu& cpu, bool race)
{
    if (current_camera.valid) return;
    const auto actor = race ? cpu.rd32(0x4aad78) : 0;
    if (race && !actor && cpu.rd32(0x51fc60) == 3u) return;
    // D3DDevice_GetTransform reads adjacent row-vector VIEW and PROJECTION slots.
    const auto dev = cpu.rd32(0x214f88);
    const auto view = dev + 0xc60;
    const auto proj980_addr = dev + 0x980;
    auto& camera = current_camera;
    std::array<float, 16> proj980{};
    for (unsigned i = 0; i < 16; ++i)
    {
        camera.view[i] = cpu.rdf32(view + 4*i);
        camera.projection[i] = cpu.rdf32(view + 64 + 4*i);
        proj980[i] = cpu.rdf32(proj980_addr + 4*i);
    }
    if (!camera.projection[11] || camera.projection[15]) return;
    camera.tick_rate = cpu.rd32(0x4e4320);
    camera.proj980 = proj980;
    camera.actor = actor;
    camera.mode = actor ? cpu.rd32(actor + 0x770) : 0;
    camera.slot = actor ? cpu.rd32(actor + 0x774) : 0;
    camera.width = surface_clip.w;
    camera.height = surface_clip.h;
    camera.view_det = matrix_det3(camera.view);
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned c = 0; c < 4; ++c)
            current_view_t[r * 4 + c] = camera.view[c * 4 + r];
    cached_static_motion_epoch = 0;
    camera.valid = true;
    // Sample authoritative per-stage lighting from guest RAM and push to GPU StageIbl buffer.
    stage_lighting = read_xbox_stage_lighting(cpu, &camera.view);
    const bool stage_changed = !stage_ibl_seeded || stage_lighting.scene_id != stage_ibl_last_scene ||
                               stage_lighting.course_id != stage_ibl_last_course;
    if (stage_changed)
    {
        active_stage_env_cube = nullptr;
        stage_ibl_last_scene = stage_lighting.scene_id;
        stage_ibl_last_course = stage_lighting.course_id;
        prefiltered_env_ready = false;
        stage_ibl_reset_pending = true;
        stage_ibl_cube_seeded = false;
        stage_ibl_last_update_ns = 0;
    }
    upload_stage_lighting(stage_changed);
    using namespace DirectX;
    const auto matrix = [](const std::array<float, 16>& source) {
        XMFLOAT4X4 m(source.data());
        return XMLoadFloat4x4(&m);
    };
    const auto curr_view_m = matrix(camera.view);
    const auto curr_inv_view_m = XMMatrixInverse(nullptr, curr_view_m);
    if (!XMMatrixIsNaN(curr_inv_view_m) && !XMMatrixIsInfinite(curr_inv_view_m))
    {
        XMFLOAT4X4 inv_v;
        XMStoreFloat4x4(&inv_v, curr_inv_view_m);
        std::memcpy(current_inv_view.data(), &inv_v, sizeof(inv_v));
    }
    else current_inv_view = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    if (race) sample_race_headlights(cpu);
    else sampled_headlights = {};
    const auto curr_vp980_m = curr_view_m * matrix(proj980);
    if (!XMMatrixIsNaN(curr_vp980_m) && !XMMatrixIsInfinite(curr_vp980_m))
    {
        XMFLOAT4X4 vp;
        XMStoreFloat4x4(&vp, curr_vp980_m);
        std::memcpy(current_vp980.data(), &vp, sizeof(vp));
        current_vp980_valid = true;
    }
    const auto& old = previous_camera;
    const auto projection_continuous = [](const std::array<float, 16>& a, const std::array<float, 16>& b)
    {
        if (a == b) return true;
        if (a[11] != b[11] || a[15] != b[15] || a[0] * b[0] <= 0.f || a[5] * b[5] <= 0.f) return false;
        const float dx = std::fabs(a[0] - b[0]) / (std::max)(std::fabs(a[0]), std::fabs(b[0]));
        const float dy = std::fabs(a[5] - b[5]) / (std::max)(std::fabs(a[5]), std::fabs(b[5]));
        if (dx > 0.25f || dy > 0.25f) return false;
        if (std::fabs(a[10] - b[10]) > 0.05f || std::fabs(a[14] - b[14]) > 0.1f) return false;
        if (std::fabs(a[8] - b[8]) > 0.1f || std::fabs(a[9] - b[9]) > 0.1f) return false;
        return true;
    };
    if (!old.valid || old.actor != actor || old.mode != camera.mode || old.slot != camera.slot ||
        old.width != camera.width || old.height != camera.height || !projection_continuous(old.projection, camera.projection))
    {
        if (race) exposure_cut_pending = true;
        return;
    }
    const auto nearly_equal_16 = [](const std::array<float, 16>& a, const std::array<float, 16>& b)
    {
        for (size_t i = 0; i < 16; ++i)
            if (std::fabs(a[i] - b[i]) > 1e-6f) return false;
        return true;
    };
    if (nearly_equal_16(old.view, camera.view) && nearly_equal_16(old.projection, camera.projection))
    {
        camera_continuous = true;
        previous_clip = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        if (current_vp980_valid && previous_vp980_valid)
        {
            const auto static_m = XMMatrixInverse(nullptr, curr_vp980_m) * matrix(previous_vp980);
            if (!XMMatrixIsNaN(static_m) && !XMMatrixIsInfinite(static_m))
            {
                XMFLOAT4X4 s;
                XMStoreFloat4x4(&s, static_m);
                std::memcpy(static_prev_clip.data(), &s, sizeof(s));
                static_prev_clip_valid = true;
            }
        }
        return;
    }
    const auto proj_for_depth = [&](const std::array<float, 16>& p) {
        auto out = p;
        if (display_reversed_depth())
        {
            out[2]  = float(double(p[3])  - double(p[2]));
            out[6]  = float(double(p[7])  - double(p[6]));
            out[10] = float(double(p[11]) - double(p[10]));
            out[14] = float(double(p[15]) - double(p[14]));
        }
        return matrix(out);
    };
    const auto projection = proj_for_depth(camera.projection);
    const auto view_to_old = curr_inv_view_m * matrix(old.view);
    // A discontinuous camera cut has no exposure connecting the two shots.
    if (XMVectorGetX(XMVector3Length(view_to_old.r[3])) > 10.f || XMVectorGetZ(view_to_old.r[2]) < .9f)
    {
        if (race) exposure_cut_pending = true;
        return;
    }
    if (!use_motion_blur && !use_gtao && !use_rtgi && !use_ssr && !check_geometry && temporal_provider == "off" && !sgt::host::frame_generation::active() && !interp_recording_active()) return;
    const auto transform = XMMatrixInverse(nullptr, projection) * view_to_old * proj_for_depth(old.projection);
    if (XMMatrixIsNaN(transform) || XMMatrixIsInfinite(transform)) return;
    XMFLOAT4X4 values;
    XMStoreFloat4x4(&values, transform);
    std::memcpy(previous_clip.data(), &values, sizeof(values));
    if (current_vp980_valid && previous_vp980_valid)
    {
        const auto static_m = XMMatrixInverse(nullptr, curr_vp980_m) * matrix(previous_vp980);
        if (!XMMatrixIsNaN(static_m) && !XMMatrixIsInfinite(static_m))
        {
            XMFLOAT4X4 s;
            XMStoreFloat4x4(&s, static_m);
            std::memcpy(static_prev_clip.data(), &s, sizeof(s));
            static_prev_clip_valid = true;
        }
    }
    camera_continuous = camera_moved = true;
}

SDL_GPUComputePipeline* XboxGraphics::take_prewarmed_compute(const std::string& key)
{
    std::lock_guard<std::mutex> lock(warmup_mutex);
    const auto it = prewarmed_compute.find(key);
    if (it == prewarmed_compute.end()) return nullptr;
    auto* pipeline = it->second;
    prewarmed_compute.erase(it);
    return pipeline;
}

SDL_GPUGraphicsPipeline* XboxGraphics::take_prewarmed_graphics(const std::string& key)
{
    std::lock_guard<std::mutex> lock(warmup_mutex);
    const auto it = prewarmed_graphics.find(key);
    if (it == prewarmed_graphics.end()) return nullptr;
    auto* pipeline = it->second;
    prewarmed_graphics.erase(it);
    return pipeline;
}

void XboxGraphics::reap_retired_temporal()
{
    for (auto it = retired_temporal_tasks.begin(); it != retired_temporal_tasks.end();)
    {
        if (it->valid() && it->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            try
            {
                (void)it->get();
            }
            catch (...)
            {
            }
            it = retired_temporal_tasks.erase(it);
        }
        else if (!it->valid())
        {
            it = retired_temporal_tasks.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

bool XboxGraphics::wants_ray_reconstruction() const
{
    return !ray_reconstruction_failed && temporal_provider == "dlss" &&
        sgt::host::renderer_path_traced_gi(renderer) && sgt::host::renderer_ray_reconstruction(renderer) &&
        (!rtgi || rtgi->supported());
}

void XboxGraphics::start_temporal_async(unsigned width, unsigned height)
{
    if (!device || !width || !height || temporal_provider == "off") return;
    const bool rev_z = display_reversed_depth();
    const bool want_rr = wants_ray_reconstruction();
    if (pending_temporal &&
        pending_temporal->width == width && pending_temporal->height == height &&
        pending_temporal->provider == temporal_provider &&
        pending_temporal->mode == temporal_mode &&
        pending_temporal->reversed_depth == rev_z &&
        pending_temporal->ray_reconstruction == want_rr)
    {
        return;
    }
    if (pending_temporal && pending_temporal->future.valid())
    {
        retired_temporal_tasks.push_back(std::move(pending_temporal->future));
    }
    pending_temporal.reset();
    reap_retired_temporal();

    SDL_GPUDevice* const gpu = device;
    const std::string provider = temporal_provider;
    const std::string mode = temporal_mode;
    PendingTemporal task{};
    task.width = width;
    task.height = height;
    task.provider = provider;
    task.mode = mode;
    task.reversed_depth = rev_z;
    task.ray_reconstruction = want_rr;
    task.future = std::async(std::launch::async, [gpu, width, height, provider, mode, rev_z, want_rr]() -> AsyncTemporalResult
    {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        AsyncTemporalResult result{};
        result.width = width;
        result.height = height;
        result.provider = provider;
        result.mode = mode;
        result.reversed_depth = rev_z;
        try
        {
            result.upscaler = std::make_unique<sgt::host::TemporalUpscaler>(
                gpu, int(width), int(height), true, provider, mode, rev_z, false, want_rr);
        }
        catch (...)
        {
        }
        return result;
    });
    pending_temporal = std::move(task);
}

void XboxGraphics::start_pipeline_warmup()
{
    if (!device) return;
    stop_background_warmup();
    warmup_cancel.store(false, std::memory_order_release);

    SDL_GPUDevice* const gpu = device;
    const SDL_GPUTextureFormat color_fmt = rgba_target_format;
    const SDL_GPUTextureFormat depth_fmt = SDL_GPUTextureSupportsFormat(
        gpu, SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)
        ? SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT
        : SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    const bool enable_gtao = sgt::host::renderer_gtao(renderer);
    const bool enable_rtgi = sgt::host::renderer_path_traced_gi(renderer);
    const bool enable_ssr = sgt::host::renderer_ssr(renderer);
    const bool enable_shadows = sgt::host::renderer_shadows(renderer);
    const bool enable_shafts = sgt::host::renderer_volumetric_lighting(renderer);
    const bool enable_bloom = use_bloom;
    const bool enable_exposure = use_exposure;
    const bool enable_tonemap = use_tonemap;
    const bool enable_cas = use_cas;
    const bool enable_fxaa = use_fxaa;
    const bool enable_blur = use_motion_blur;
    const bool enable_dof = use_dof;
    const bool enable_temporal = use_mirror && temporal_provider != "off";

    auto jobs = std::make_shared<std::vector<std::function<void()>>>();
    const auto add_compute = [&](const char* name, SDL_GPUComputePipelineCreateInfo info)
    {
        std::string key(name);
        jobs->push_back([this, gpu, key, info]()
        {
            if (warmup_cancel.load(std::memory_order_acquire)) return;
            try
            {
                auto* p = load_compute(gpu, key.c_str(), info);
                std::lock_guard<std::mutex> lock(warmup_mutex);
                if (warmup_cancel.load(std::memory_order_acquire) || !prewarmed_compute.emplace(key, p).second)
                    SDL_ReleaseGPUComputePipeline(gpu, p);
            }
            catch (...)
            {
            }
        });
    };
    const auto add_filter = [&](const char* name, SDL_GPUTextureFormat format, unsigned samplers,
                                unsigned storage = 0, unsigned num_targets = 1)
    {
        std::string shader_name(name);
        std::string key = filter_pipeline_key(name, format, num_targets);
        jobs->push_back([this, gpu, shader_name, key, format, samplers, storage, num_targets]()
        {
            if (warmup_cancel.load(std::memory_order_acquire)) return;
            try
            {
                auto vs = load_shader(gpu, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
                auto fs = load_shader(gpu, shader_name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1, storage);
                SDL_GPUColorTargetDescription colors[2]{};
                colors[0].format = format;
                colors[1].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                SDL_GPUGraphicsPipelineCreateInfo pipeline{};
                pipeline.vertex_shader = vs.get();
                pipeline.fragment_shader = fs.get();
                pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
                pipeline.target_info.color_target_descriptions = colors;
                pipeline.target_info.num_color_targets = num_targets;
                auto* p = SDL_CreateGPUGraphicsPipeline(gpu, &pipeline);
                if (!p) return;
                std::lock_guard<std::mutex> lock(warmup_mutex);
                if (warmup_cancel.load(std::memory_order_acquire) || !prewarmed_graphics.emplace(key, p).second)
                    SDL_ReleaseGPUGraphicsPipeline(gpu, p);
            }
            catch (...)
            {
            }
        });
    };
    enum class DrawWarmLayout { unpacked_table, static_table, normal, textured };
    const auto add_draw_driver_warm = [&](DrawWarmLayout layout, const char* vs_name, const char* fs_name,
                                          unsigned fs_samplers, unsigned fs_uniforms, unsigned fs_storage,
                                          unsigned num_color_targets, bool spec_out)
    {
        std::string vs_str(vs_name), fs_str(fs_name);
        jobs->push_back([this, gpu, layout, vs_str, fs_str, fs_samplers, fs_uniforms, fs_storage,
                         num_color_targets, spec_out, color_fmt, depth_fmt]()
        {
            if (warmup_cancel.load(std::memory_order_acquire)) return;
            try
            {
                const bool draw_table_vs = layout == DrawWarmLayout::unpacked_table || layout == DrawWarmLayout::static_table;
                auto vs = load_shader(gpu, vs_str, SDL_GPU_SHADERSTAGE_VERTEX, 0,
                                      draw_table_vs ? 0u : 1u, draw_table_vs ? 2u : 0u);
                auto fs = load_shader(gpu, fs_str, SDL_GPU_SHADERSTAGE_FRAGMENT, fs_samplers, fs_uniforms, fs_storage);
                SDL_GPUVertexAttribute attributes[9]{};
                unsigned num_attributes = 8u;
                uint32_t stride = 8u * 16u;
                if (layout == DrawWarmLayout::static_table)
                {
                    stride = uint32_t(sizeof(StaticVertex));
                    attributes[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(StaticVertex, position)};
                    attributes[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UINT, offsetof(StaticVertex, normal)};
                    attributes[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(StaticVertex, color)};
                    attributes[3] = {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(StaticVertex, secondary)};
                    attributes[4] = {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(StaticVertex, uv)};
                    attributes[5] = {5, 1, SDL_GPU_VERTEXELEMENTFORMAT_UINT, 0};
                    num_attributes = 6u;
                }
                else if (layout == DrawWarmLayout::unpacked_table)
                {
                    for (unsigned i = 0; i < 8; ++i)
                        attributes[i] = {i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, i * 16u};
                    attributes[8] = {8, 1, SDL_GPU_VERTEXELEMENTFORMAT_UINT, 0};
                    num_attributes = 9u;
                }
                else if (layout == DrawWarmLayout::normal)
                {
                    stride = uint32_t(sizeof(NormalVertex));
                    attributes[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(NormalVertex, position)};
                    attributes[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UINT, offsetof(NormalVertex, normal)};
                    attributes[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(NormalVertex, uv)};
                    num_attributes = 3u;
                }
                else
                {
                    for (unsigned i = 0; i < 8; ++i)
                        attributes[i] = {i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, i * 16u};
                    num_attributes = 8u;
                }
                SDL_GPUVertexBufferDescription streams[]{
                    {0, stride, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0},
                    {1, sizeof(uint32_t), SDL_GPU_VERTEXINPUTRATE_INSTANCE, 0}};
                SDL_GPUColorTargetDescription targets[4]{};
                targets[0].format = color_fmt;
                for (unsigned i = 1; i < num_color_targets && i < 4; ++i)
                    targets[i].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                (void)spec_out;
                SDL_GPUGraphicsPipelineCreateInfo p{};
                p.vertex_shader = vs.get();
                p.fragment_shader = fs.get();
                p.vertex_input_state = {streams, draw_table_vs ? 2u : 1u, attributes, num_attributes};
                p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
                p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
                p.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
                p.depth_stencil_state.enable_depth_test = true;
                p.depth_stencil_state.enable_depth_write = true;
                p.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
                p.target_info.color_target_descriptions = targets;
                p.target_info.num_color_targets = num_color_targets;
                p.target_info.has_depth_stencil_target = depth_fmt != SDL_GPU_TEXTUREFORMAT_INVALID;
                p.target_info.depth_stencil_format = depth_fmt;
                auto* pipeline = SDL_CreateGPUGraphicsPipeline(gpu, &p);
                if (!pipeline) return;
                std::lock_guard<std::mutex> lock(warmup_mutex);
                if (warmup_cancel.load(std::memory_order_acquire))
                    SDL_ReleaseGPUGraphicsPipeline(gpu, pipeline);
                else
                    driver_warm_pipelines.push_back(pipeline);
            }
            catch (...)
            {
            }
        });
    };

    // Priority 1: heavy 3D draw shaders (heaviest first so parallel compilation finishes ASAP,
    // starting with xbox_unpacked_table + xbox_track_texture_table which is hit during boot).
    add_draw_driver_warm(DrawWarmLayout::unpacked_table, "xbox_unpacked_table", "xbox_track_texture_table", 16, 0, 3, 1, false);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_track_texture_table_ao", 16, 0, 3, 4, true);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_reflections_table_vel", reflection_table_samplers, 0, 3, 2, false);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_masked_reflections_table_vel", masked_reflection_table_samplers, 0, 3, 2, false);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_reflections_table_ao", reflection_table_samplers, 0, 3, 4, true);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_masked_reflections_table_ao", masked_reflection_table_samplers, 0, 3, 4, true);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_track_texture_table_vel", 16, 0, 3, 2, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_single_reflection", 2, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_triple_cube", 3, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_single_cube", 1, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_cube_pair", 2, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_textured_three_cubes", 4, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_blended_base_cube", 3, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_detail_reflections", 4, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_planar_reflections", 3, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_planar_pair", 2, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_textured_three_planar", 4, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::textured, "xbox_textured", "xbox_texture_mix", 2, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::textured, "xbox_textured", "xbox_four_tap", 4, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::textured, "xbox_textured", "xbox_track_textured", 1, 2, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::textured, "xbox_textured", "xbox_track_diffuse", 0, 2, 0, 1, false);

    // Priority 2: heaviest post-processing and SSR shaders.
    if (enable_gtao)
    {
        for (unsigned i = 0; i < sgt::host::Cortao::prewarm_pipeline_count; ++i)
        {
            jobs->push_back([this, gpu, i]()
            {
                if (warmup_cancel.load(std::memory_order_acquire)) return;
                try
                {
                    sgt::host::Cortao::prewarm_pipeline(gpu, i);
                }
                catch (...)
                {
                }
            });
        }
        add_filter("xbox_ao_apply", color_fmt, 6, 1);
    }
    if (enable_shadows)
    {
        add_filter("xbox_contact_apply", color_fmt, 11, 1);
        SDL_GPUComputePipelineCreateInfo sss{};
        sss.num_samplers = sss.num_readwrite_storage_textures = sss.num_uniform_buffers = 1;
        sss.threadcount_x = 64;
        sss.threadcount_y = sss.threadcount_z = 1;
        add_compute("screen_space_shadows", sss);
        for (const bool alpha_tested : {false, true})
        {
            jobs->push_back([this, gpu, alpha_tested]()
            {
                if (warmup_cancel.load(std::memory_order_acquire)) return;
                try
                {
                    auto* pipeline = create_shadow_depth_pipeline(gpu, sizeof(StaticVertex), offsetof(StaticVertex, uv), false, alpha_tested);
                    std::lock_guard<std::mutex> lock(warmup_mutex);
                    if (warmup_cancel.load(std::memory_order_acquire))
                        SDL_ReleaseGPUGraphicsPipeline(gpu, pipeline);
                    else
                        driver_warm_pipelines.push_back(pipeline);
                }
                catch (...)
                {
                }
            });
        }
    }
    if (enable_rtgi)
    {
        add_filter("xbox_rtgi_apply", color_fmt, 6);
    }
    if (enable_ssr)
    {
        for (unsigned i = 0; i < sgt::host::ScreenSpaceReflections::prewarm_pipeline_count; ++i)
        {
            jobs->push_back([this, gpu, i, color_fmt]()
            {
                if (warmup_cancel.load(std::memory_order_acquire)) return;
                try
                {
                    sgt::host::ScreenSpaceReflections::prewarm_pipeline(gpu, i, color_fmt);
                }
                catch (...)
                {
                }
            });
        }
        SDL_GPUComputePipelineCreateInfo ssr_prep{};
        ssr_prep.num_samplers = 6;
        ssr_prep.num_readwrite_storage_textures = 4;
        ssr_prep.num_uniform_buffers = 1;
        ssr_prep.threadcount_x = ssr_prep.threadcount_y = 8;
        ssr_prep.threadcount_z = 1;
        add_compute("xbox_ssr_prepare", ssr_prep);
    }
    if (enable_gtao || enable_shadows || enable_rtgi || enable_ssr)
        add_filter("xbox_ao_geometry", SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, 2);
    {
        SDL_GPUComputePipelineCreateInfo ibl{};
        ibl.num_samplers = 3;
        ibl.num_readwrite_storage_buffers = 1;
        ibl.num_uniform_buffers = 1;
        ibl.threadcount_x = 64;
        ibl.threadcount_y = ibl.threadcount_z = 1;
        add_compute("xbox_sky_ibl", ibl);

        SDL_GPUComputePipelineCreateInfo pf{};
        pf.num_samplers = 1;
        pf.num_readonly_storage_buffers = 1;
        pf.num_readwrite_storage_textures = 6;
        pf.num_uniform_buffers = 1;
        pf.threadcount_x = 8;
        pf.threadcount_y = 8;
        pf.threadcount_z = 1;
        add_compute("xbox_ibl_prefilter", pf);
    }
    if (enable_shafts)
    {
        add_filter("xbox_shafts_trace", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 3);
        add_filter("xbox_shafts_apply", color_fmt, 3, 1);
    }
    add_filter("xbox_headlights_apply", color_fmt, 5, 1);
    if (enable_temporal)
    {
        add_filter("xbox_temporal_output", color_fmt, 2);
        jobs->push_back([this, gpu]()
        {
            if (warmup_cancel.load(std::memory_order_acquire)) return;
            try
            {
                constexpr SDL_GPUTextureFormat formats[]{SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                    SDL_GPU_TEXTUREFORMAT_R32_FLOAT, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
                    SDL_GPU_TEXTUREFORMAT_R8_UNORM};
                auto vs = load_shader(gpu, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
                auto fs = load_shader(gpu, "xbox_temporal_prepare", SDL_GPU_SHADERSTAGE_FRAGMENT, 3);
                SDL_GPUColorTargetDescription targets[4]{};
                for (unsigned i = 0; i < 4; ++i) targets[i].format = formats[i];
                SDL_GPUGraphicsPipelineCreateInfo pipeline{};
                pipeline.vertex_shader = vs.get();
                pipeline.fragment_shader = fs.get();
                pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
                pipeline.target_info.color_target_descriptions = targets;
                pipeline.target_info.num_color_targets = 4;
                auto* p = SDL_CreateGPUGraphicsPipeline(gpu, &pipeline);
                if (!p) return;
                std::lock_guard<std::mutex> lock(warmup_mutex);
                if (warmup_cancel.load(std::memory_order_acquire) ||
                    !prewarmed_graphics.emplace("xbox_temporal_prepare", p).second)
                    SDL_ReleaseGPUGraphicsPipeline(gpu, p);
            }
            catch (...)
            {
            }
        });
    }
    if (enable_blur)
    {
        SDL_GPUComputePipelineCreateInfo mt{};
        mt.num_samplers = 1;
        mt.num_readwrite_storage_textures = 1;
        mt.num_uniform_buffers = 1;
        mt.threadcount_x = mt.threadcount_y = 8;
        mt.threadcount_z = 1;
        add_compute("motion_tile", mt);
        add_filter("motion_neighbor", SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, 1);
        add_filter("xbox_camera_blur", color_fmt, 5);
    }
    if (color_fmt == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT)
    {
        SDL_GPUComputePipelineCreateInfo gt7_cas{};
        gt7_cas.num_samplers = 3;
        gt7_cas.num_readwrite_storage_textures = 1;
        gt7_cas.num_uniform_buffers = 1;
        gt7_cas.threadcount_x = gt7_cas.threadcount_y = 16;
        gt7_cas.threadcount_z = 1;
        add_compute("gt7_cas_fused", gt7_cas);
    }
    if (enable_dof)
    {
        add_filter("dof_prefilter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 0, 2);
        add_filter("dof_prefilter_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
        add_filter("dof_dilate", SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, 2);
        add_filter("dof_bokeh", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 3, 0, 2);
        add_filter("dof_bokeh_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1);
        add_filter("dof_postfilter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 0, 2);
        add_filter("dof_postfilter_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1);
        add_filter("dof_composite", color_fmt, 4);
    }
    if (enable_blur || enable_gtao || enable_rtgi)
        add_filter("xbox_camera_velocity", SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, 1);
    if (enable_exposure)
    {
        SDL_GPUComputePipelineCreateInfo clear_h{};
        clear_h.num_readwrite_storage_buffers = 1;
        clear_h.threadcount_x = 128;
        clear_h.threadcount_y = clear_h.threadcount_z = 1;
        add_compute("exposure_histogram_clear", clear_h);
        SDL_GPUComputePipelineCreateInfo build_h{};
        build_h.num_readwrite_storage_buffers = 1;
        build_h.num_samplers = build_h.num_uniform_buffers = 1;
        build_h.threadcount_x = build_h.threadcount_y = 16;
        build_h.threadcount_z = 1;
        add_compute("exposure_histogram", build_h);
        add_filter("exposure_percentile", SDL_GPU_TEXTUREFORMAT_R32_FLOAT, 0, 1);
        add_filter("exposure_adapt", SDL_GPU_TEXTUREFORMAT_R32_FLOAT, 2);
        if (!enable_tonemap)
            add_filter("exposure_output", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
    }
    if (enable_bloom)
    {
        add_filter("bloom_extract", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
        add_filter("bloom_filter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
        if (!enable_tonemap)
            add_filter("bloom_composite", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
    }
    if (enable_tonemap)
        add_filter("gt7_output", color_fmt, 3);
    if (enable_cas)
        add_filter("cas", color_fmt, 1);
    if (enable_fxaa)
        add_filter("fxaa", color_fmt, 1);

    if (jobs->empty()) return;
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned workers = (std::min)(4u, (std::max)(2u, hw ? hw / 2u : 2u));
    auto next_index = std::make_shared<std::atomic<size_t>>(0);
    warmup_threads.reserve(workers);
    for (unsigned w = 0; w < workers; ++w)
    {
        warmup_threads.emplace_back([this, jobs, next_index]()
        {
#ifdef _WIN32
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
            while (!warmup_cancel.load(std::memory_order_acquire))
            {
                const size_t idx = next_index->fetch_add(1, std::memory_order_relaxed);
                if (idx >= jobs->size()) break;
                (*jobs)[idx]();
            }
        });
    }
}

void XboxGraphics::stop_background_warmup()
{
    warmup_cancel.store(true, std::memory_order_release);
    for (auto& worker : warmup_threads)
    {
        if (worker.joinable()) worker.join();
    }
    warmup_threads.clear();

    if (pending_temporal)
    {
        if (pending_temporal->future.valid())
        {
            try
            {
                (void)pending_temporal->future.get();
            }
            catch (...)
            {
            }
        }
        pending_temporal.reset();
    }
    for (auto& f : retired_temporal_tasks)
    {
        if (f.valid())
        {
            try
            {
                (void)f.get();
            }
            catch (...)
            {
            }
        }
    }
    retired_temporal_tasks.clear();

    if (device)
    {
        std::lock_guard<std::mutex> lock(warmup_mutex);
        for (const auto& entry : prewarmed_compute)
            if (entry.second) SDL_ReleaseGPUComputePipeline(device, entry.second);
        prewarmed_compute.clear();
        for (const auto& entry : prewarmed_graphics)
            if (entry.second) SDL_ReleaseGPUGraphicsPipeline(device, entry.second);
        prewarmed_graphics.clear();
        for (auto* p : driver_warm_pipelines)
            if (p) SDL_ReleaseGPUGraphicsPipeline(device, p);
        driver_warm_pipelines.clear();
        sgt::host::ScreenSpaceReflections::release_cached_pipelines(device);
        sgt::host::Cortao::release_cached_pipelines(device);
    }
}

// Diffuse albedo, specular albedo, world normal with roughness, reflection hit distance.
constexpr SDL_GPUTextureFormat ray_guide_formats[4]{SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
    SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTUREFORMAT_R32_FLOAT};

bool XboxGraphics::ensure_temporal(unsigned width, unsigned height, std::ostream& log)
{
    constexpr SDL_GPUTextureFormat formats[]{SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_R32_FLOAT, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_R8_UNORM, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        ray_guide_formats[0], ray_guide_formats[1], ray_guide_formats[2], ray_guide_formats[3]};
    reap_retired_temporal();
    const bool want_rr = wants_ray_reconstruction();
    if (width != temporal_width || height != temporal_height || !temporal || want_rr != temporal_wants_rr)
    {
        if (temporal_provider == "off") return false;
        const bool rev_z = display_reversed_depth();
        if (!pending_temporal ||
            pending_temporal->width != width || pending_temporal->height != height ||
            pending_temporal->provider != temporal_provider ||
            pending_temporal->mode != temporal_mode ||
            pending_temporal->reversed_depth != rev_z ||
            pending_temporal->ray_reconstruction != want_rr)
        {
            start_temporal_async(width, height);
        }
        if (!pending_temporal || !pending_temporal->future.valid() ||
            pending_temporal->future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        {
            // Keep the main loop and loading screen responsive while DLSS/FSR/XeSS initializes asynchronously.
            return false;
        }
        auto completed = pending_temporal->future.get();
        pending_temporal.reset();
        if (temporal)
        {
            submit_draws();
            SDL_WaitForGPUIdle(device);
        }
        temporal.reset();
        for (auto*& texture : temporal_textures)
        {
            if (texture) SDL_ReleaseGPUTexture(device, texture);
            texture = nullptr;
        }
        temporal_width = width;
        temporal_height = height;
        temporal_frame = 0;
        temporal_wants_rr = want_rr;
        last_gpu_pass = "ensure_temporal";
        temporal = std::move(completed.upscaler);
        if (!temporal || !temporal->active())
        {
            const auto settings = SDL_GetRendererProperties(renderer);
            if (temporal_provider != "fsr" && SDL_GetBooleanProperty(settings, "sgt.upscaler.auto", false))
            {
                log << temporal_provider << " unavailable. Trying FSR.\n" << std::flush;
                temporal.reset();
                temporal_provider = "fsr";
                temporal_mode = SDL_GetStringProperty(settings, "sgt.fsr.mode", "quality");
                start_temporal_async(width, height);
                return false;
            }
            log << temporal_provider << " unavailable. Using configured spatial filtering.\n" << std::flush;
            temporal_provider = "off";
            temporal.reset();
            return false;
        }
        for (unsigned i = 0; i < temporal_textures.size(); ++i)
        {
            if (i > 4 && !temporal->ray_reconstruction()) break;
            const bool output = i == 4;
            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = formats[i];
            info.width = output ? width : temporal->render_width();
            info.height = output ? height : temporal->render_height();
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | (output ? SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE : SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
            info.layer_count_or_depth = info.num_levels = 1;
            temporal_textures[i] = SDL_CreateGPUTexture(device, &info);
            if (!temporal_textures[i]) throw std::runtime_error(SDL_GetError());
        }
    }
    return temporal && temporal->active();
}

void XboxGraphics::write_ray_reconstruction_guides(SDL_GPUTexture* depth, const RayReconstructionInputs& inputs,
    sgt::host::RayReconstructionGuides& guides)
{
    if (!rr_guides_pipeline)
    {
        auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
        auto fs = load_shader(device, "xbox_rr_guides", SDL_GPU_SHADERSTAGE_FRAGMENT, 6);
        SDL_GPUColorTargetDescription targets[4]{};
        for (unsigned i = 0; i < 4; ++i) targets[i].format = ray_guide_formats[i];
        SDL_GPUGraphicsPipelineCreateInfo pipeline{};
        pipeline.vertex_shader = vs.get();
        pipeline.fragment_shader = fs.get();
        pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        pipeline.target_info.color_target_descriptions = targets;
        pipeline.target_info.num_color_targets = 4;
        rr_guides_pipeline = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
        if (!rr_guides_pipeline) throw std::runtime_error(SDL_GetError());
    }
    const auto& m = current_camera.projection;
    const auto& inv = current_inv_view;
    const float sx = std::copysign(1.f, m[0]), sy = std::copysign(1.f, m[5]), sz = std::copysign(1.f, m[11]);
    // Match the viewport offset the vertex shader applies. Only the depth reconstruction needs the jitter.
    const float offset_x = current_size_scale[0] > 0.f && std::abs(current_viewport_offset[0]) < 4.f
        ? 2.f * current_viewport_offset[0] / current_size_scale[0] : 0.f;
    const float offset_y = current_size_scale[1] > 0.f && std::abs(current_viewport_offset[1]) < 4.f
        ? -2.f * current_viewport_offset[1] / current_size_scale[1] : 0.f;
    const bool jittered = jitter_frame == guest_frame;
    const bool material = inputs.pbr_spec && inputs.surface;
    const std::array<float, 4> constants[]{
        inputs.clip_zw,
        {std::abs(m[0] / m[11]), std::abs(m[5] / m[11]),
         m[8] / m[11] + offset_x + (jittered ? current_jitter_ndc[0] : 0.f),
         m[9] / m[11] + offset_y + (jittered ? current_jitter_ndc[1] : 0.f)},
        {sx, sy, sz, float((material ? 1 : 0) | (inputs.reflections ? 2 : 0))},
        {current_camera.view[4] * sx, current_camera.view[5] * sy, current_camera.view[6] * sz, inputs.sun[3]},
        {inputs.sun[0] * sx, inputs.sun[1] * sy, inputs.sun[2] * sz, 0.f},
        {inv[0], inv[4], inv[8], inv[12]},
        {inv[1], inv[5], inv[9], inv[13]},
        {inv[2], inv[6], inv[10], inv[14]}};
    auto* command = draw_commands();
    SDL_GPUColorTargetInfo targets[4]{};
    for (unsigned i = 0; i < 4; ++i)
    {
        targets[i].texture = temporal_textures[5 + i];
        targets[i].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[i].store_op = SDL_GPU_STOREOP_STORE;
    }
    auto* pass = SDL_BeginGPURenderPass(command, targets, 4, nullptr);
    if (!pass) throw std::runtime_error(SDL_GetError());
    const SDL_GPUTextureSamplerBinding bindings[]{
        {inputs.scene, point_sampler()},
        {depth, point_sampler()},
        {inputs.geometry, point_sampler()},
        {material ? inputs.pbr_spec : inputs.scene, point_sampler()},
        {material ? inputs.surface : inputs.scene, point_sampler()},
        {inputs.reflections ? inputs.reflections : inputs.scene, point_sampler()}};
    SDL_BindGPUGraphicsPipeline(pass, rr_guides_pipeline);
    SDL_BindGPUFragmentSamplers(pass, 0, bindings, 6);
    SDL_PushGPUFragmentUniformData(command, 0, constants, sizeof(constants));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);

    guides.diffuse_albedo = temporal_textures[5];
    guides.specular_albedo = temporal_textures[6];
    guides.normal_roughness = temporal_textures[7];
    guides.hit_distance = temporal_textures[8];
    guides.world_to_view = current_camera.view;
    // Depth can be drawn reversed, so take its two rows from the depth buffer.
    // Divide out the Xbox clip scale to make clip w the view distance.
    guides.view_to_clip = m;
    guides.view_to_clip[8] += offset_x * m[11];
    guides.view_to_clip[9] += offset_y * m[11];
    guides.view_to_clip[10] = inputs.clip_zw[0];
    guides.view_to_clip[11] = inputs.clip_zw[1];
    guides.view_to_clip[14] = inputs.clip_zw[2];
    guides.view_to_clip[15] = inputs.clip_zw[3];
    const float clip_scale = 1.f / std::abs(inputs.clip_zw[1]);
    for (float& value : guides.view_to_clip) value *= clip_scale;
}

SDL_GPUTexture* XboxGraphics::reconstruct_scene(SDL_GPUTexture* color, SDL_GPUTexture* depth,
    unsigned width, unsigned height, const std::array<float, 4>& mirror_rect, std::ostream& log,
    const sgt::host::ScreenSpaceReflections::PassCheckpoint& checkpoint,
    const RayReconstructionInputs* ray_inputs)
{
    constexpr SDL_GPUTextureFormat formats[]{SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_R32_FLOAT, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_R8_UNORM, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT};
    if (!ensure_temporal(width, height, log)) return nullptr;
    if (!temporal_prepare)
    {
        temporal_prepare = take_prewarmed_graphics("xbox_temporal_prepare");
        if (!temporal_prepare)
        {
            auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
            auto fs = load_shader(device, "xbox_temporal_prepare", SDL_GPU_SHADERSTAGE_FRAGMENT, 3);
            SDL_GPUColorTargetDescription targets[4]{};
            for (unsigned i = 0; i < 4; ++i) targets[i].format = formats[i];
            SDL_GPUGraphicsPipelineCreateInfo pipeline{};
            pipeline.vertex_shader = vs.get();
            pipeline.fragment_shader = fs.get();
            pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            pipeline.target_info.color_target_descriptions = targets;
            pipeline.target_info.num_color_targets = 4;
            temporal_prepare = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
            if (!temporal_prepare) throw std::runtime_error(SDL_GetError());
        }
    }
    std::array<float, 2> jitter{};
    if (jitter_frame == guest_frame)
    {
        jitter = current_jitter;
    }
    else
    {
        if (temporal_frame + 1 != guest_frame || !camera_continuous) temporal->reset();
        jitter = temporal->jitter();
    }
    const bool has_velocity = scene_velocity && velocity_depth == depth &&
        ((velocity_width == width && velocity_height == height) ||
         (velocity_width == unsigned(temporal->render_width()) && velocity_height == unsigned(temporal->render_height())));
    const bool dilate_velocity = temporal->provider() == "dlss";
    const std::array<float, 16> identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    struct { std::array<float,16> transform; std::array<float,4> dimensions; std::array<float,4> mirror_rect; } constants{
        camera_continuous ? previous_clip : identity,
        {float(temporal->render_width()), float(temporal->render_height()),
         dilate_velocity ? (display_reversed_depth() ? -1.f : 1.f) : 0.f, has_velocity ? 1.f : 0.f},
        mirror_rect};
    auto* command = draw_commands();
    SDL_GPUColorTargetInfo targets[4]{};
    for (unsigned i = 0; i < 4; ++i)
    {
        targets[i].texture = temporal_textures[i];
        targets[i].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[i].store_op = SDL_GPU_STOREOP_STORE;
        targets[i].cycle = false;
    }
    auto* pass = SDL_BeginGPURenderPass(command, targets, 4, nullptr);
    if (!pass) throw std::runtime_error(SDL_GetError());
    const SDL_GPUTextureSamplerBinding bindings[]{
        {color, point_sampler()},
        {depth, point_sampler()},
        {has_velocity ? scene_velocity : color, point_sampler()}};
    SDL_BindGPUGraphicsPipeline(pass, temporal_prepare);
    SDL_BindGPUFragmentSamplers(pass, 0, bindings, 3);
    SDL_PushGPUFragmentUniformData(command, 0, &constants, sizeof(constants));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    if (checkpoint) command = checkpoint("temporal.prepare");
    const bool use_rays = temporal->ray_reconstruction() && ray_inputs;
    sgt::host::RayReconstructionGuides guides;
    if (use_rays)
    {
        write_ray_reconstruction_guides(depth, *ray_inputs, guides);
        if (checkpoint) command = checkpoint("temporal.rr_guides");
    }
    const auto& m = current_camera.projection;
    const float fov = 2.f * std::atan(std::abs(m[11] / m[5]));
    float near_z = std::abs(m[10]) > 1e-6f ? std::abs(m[14] / m[10]) : .1f;
    float far_z = std::abs(m[10] - m[11]) > 1e-6f ? std::abs(m[14] / (m[10] - m[11])) : 1000.f;
    if (!(near_z > 0.f) || !(far_z > near_z) || !std::isfinite(near_z) || !std::isfinite(far_z))
    {
        near_z = .1f;
        far_z = 1000.f;
    }
    if (!temporal->evaluate(command, temporal_textures[0], temporal_textures[1], temporal_textures[2],
                            temporal_textures[3], temporal_textures[4], jitter, fov, near_z, far_z,
                            use_rays ? &guides : nullptr))
    {
        if (temporal->ray_reconstruction())
        {
            // The next frame starts loading DLSS Super Resolution instead.
            ray_reconstruction_failed = true;
            log << "DLSS Ray Reconstruction failed. Using DLSS Super Resolution.\n" << std::flush;
            return nullptr;
        }
        log << temporal_provider << " evaluation failed. Using configured spatial filtering.\n" << std::flush;
        temporal_provider = "off";
        return nullptr;
    }
    if (!temporal_frame)
        log << "Xbox scene reconstructed with " << temporal_provider << " " << temporal_mode
            << (use_rays ? " and Ray Reconstruction: " : ": ")
            << temporal->render_width() << "x" << temporal->render_height() << " -> "
            << width << "x" << height << ".\n" << std::flush;
    temporal_frame = guest_frame;
    return temporal_textures[4];
}
