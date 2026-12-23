// Xbox GPU command buffer submission, draw stream upload buffers,
// strip/polygon index staging, fences, and GPU semaphores.
#include "render/xbox_graphics.h"
#include "render/xbox_graphics_internal.h"
#include "xbox/runtime.h"
#include "x86_ops.h"
#include <algorithm>
#include <cstring>
#include <ostream>
#include <stdexcept>

using namespace sgt::render::detail;

// Keep consecutive Xbox draw calls in submission order. Independent uploads,
// readbacks and other commands submit the preceding draws before acquiring their buffer.
void XboxGraphics::end_mesh_pass()
{
    if (profile_end_ms && (argument_count != group_start || cull_batch_active))
    {
        ++profile_group_pass_ends;
        ++profile_pass_end_reasons[next_pass_end_reason < profile_pass_end_reasons.size() ? next_pass_end_reason : 7];
    }
    next_pass_end_reason = 7;
    flush_mesh_group();
    if (mesh_pass) SDL_EndGPURenderPass(mesh_pass);
    mesh_pass = nullptr;
    if (active_query)
    {
        resolve_occlusion(pending_draws, active_query);
        visibility_queries.push_back(active_query);
        active_query = nullptr;
    }
    if (limit_hud) finish_hud();
    mesh_pipeline = nullptr;
    mesh_vertex_binding = nullptr;
    group_texture_count = 0;
    mesh_index_binding = nullptr;
    mesh_sampler_count = 0;
    mesh_blend_alpha = -1.0f;
    mesh_lighting_constants_current = false;
    mesh_vertex_constants_size = 0;
    mesh_fragment_constants_size = 0;
    mesh_draw_table_mode = 0;
    mesh_texture_slots_bound = false;
    mesh_color = mesh_depth = mesh_baseline = mesh_velocity = mesh_ssr_surface = nullptr;
}

void XboxGraphics::order_gpu_work()
{
    // NV097_WAIT_FOR_IDLE orders GPU state changes within the NV2A pipeline.
    // D3D12/SDL_GPU already orders draws and state within a render pass, and
    // target switches, clears, copies and readbacks end the active pass directly.
    if (profile_end_ms) ++profile_idle_methods;
}

void XboxGraphics::begin_mesh_copy()
{
    if (mesh_copy_pass) return;
    mesh_upload_commands = SDL_AcquireGPUCommandBuffer(device);
    if (!mesh_upload_commands) throw std::runtime_error(SDL_GetError());
    mesh_copy_pass = SDL_BeginGPUCopyPass(mesh_upload_commands);
    if (!mesh_copy_pass) throw std::runtime_error(SDL_GetError());
}

void XboxGraphics::create_draw_stream(SDL_GPUBuffer*& buffer, SDL_GPUTransferBuffer*& upload, SDL_GPUBufferUsageFlags usage, Uint32 size)
{
    upload = nullptr;
    if (create_mapped_draw && map_mapped_draw)
    {
        buffer = create_mapped_draw(device, usage, size);
        if (buffer) return;
    }
    SDL_GPUBufferCreateInfo gpu{usage, size};
    SDL_GPUTransferBufferCreateInfo staging{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size};
    buffer = SDL_CreateGPUBuffer(device, &gpu);
    upload = SDL_CreateGPUTransferBuffer(device, &staging);
    if (!buffer || !upload) throw std::runtime_error(SDL_GetError());
}

void* XboxGraphics::map_draw_stream(SDL_GPUBuffer* buffer, SDL_GPUTransferBuffer* upload, bool cycle)
{
    void* mapped = upload ? SDL_MapGPUTransferBuffer(device, upload, cycle) : map_mapped_draw(device, buffer, cycle);
    if (!mapped) throw std::runtime_error(SDL_GetError());
    return mapped;
}

void XboxGraphics::finish_draw_stream(SDL_GPUBuffer* buffer, SDL_GPUTransferBuffer* upload, Uint32 offset, Uint32 bytes, bool cycle)
{
    if (upload)
    {
        SDL_UnmapGPUTransferBuffer(device, upload);
        begin_mesh_copy();
        const SDL_GPUTransferBufferLocation source{upload, offset};
        const SDL_GPUBufferRegion destination{buffer, offset, bytes};
        SDL_UploadToGPUBuffer(mesh_copy_pass, &source, &destination, cycle);
    }
    else
    {
        mapped_draw_writes = true;
        if (profile_end_ms)
        {
            ++profile_direct_ranges;
            profile_direct_bytes += bytes;
        }
    }
}

void XboxGraphics::ensure_draw_table_buffers()
{
    if (!draw_table_buffer)
    {
        constexpr Uint32 table_bytes = draw_table_capacity * sizeof(DrawTableEntry);
        create_draw_stream(draw_table_buffer, draw_table_upload, SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, table_bytes);
        draw_table_cpu.resize(max_draws_per_submission * 2);
    }
    if (!draw_lights_buffer)
    {
        constexpr Uint32 lights_bytes = draw_lights_capacity * sizeof(ShaderLight);
        create_draw_stream(draw_lights_buffer, draw_lights_upload, SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, lights_bytes);
        draw_lights_cpu.resize(max_draws_per_submission * 8);
    }
}

void XboxGraphics::upload_draw_table()
{
    if (uploaded_draw_table == draw_table_count)
    {
        draw_table_mapped = nullptr;
        return;
    }
    const Uint32 bytes = (draw_table_count - uploaded_draw_table) * sizeof(DrawTableEntry);
    if (draw_table_mapped)
    {
        draw_table_mapped = nullptr;
        mapped_draw_writes = true;
        if (profile_end_ms)
        {
            ++profile_direct_ranges;
            profile_direct_bytes += bytes;
        }
        uploaded_draw_table = draw_table_count;
        return;
    }
    const bool cycle_transfer = draw_table_upload != nullptr && draw_table_base == 0 && uploaded_draw_table == 0;
    const Uint32 offset = (draw_table_base + uploaded_draw_table) * sizeof(DrawTableEntry);
    auto* mapped = static_cast<uint8_t*>(map_draw_stream(draw_table_buffer, draw_table_upload, cycle_transfer));
    std::memcpy(mapped + offset, draw_table_cpu.data() + uploaded_draw_table, bytes);
    // Keep GPU buffer handle stable across bindings by never cycling the GPU resource after binding.
    finish_draw_stream(draw_table_buffer, draw_table_upload, offset, bytes, false);
    uploaded_draw_table = draw_table_count;
}

void XboxGraphics::upload_draw_lights()
{
    if (uploaded_draw_lights == draw_lights_count)
    {
        draw_lights_mapped = nullptr;
        return;
    }
    const Uint32 bytes = (draw_lights_count - uploaded_draw_lights) * sizeof(ShaderLight);
    if (draw_lights_mapped)
    {
        draw_lights_mapped = nullptr;
        mapped_draw_writes = true;
        if (profile_end_ms)
        {
            ++profile_direct_ranges;
            profile_direct_bytes += bytes;
        }
        uploaded_draw_lights = draw_lights_count;
        return;
    }
    const bool cycle_transfer = draw_lights_upload != nullptr && draw_lights_base == 0 && uploaded_draw_lights == 0;
    const Uint32 offset = (draw_lights_base + uploaded_draw_lights) * sizeof(ShaderLight);
    auto* mapped = static_cast<uint8_t*>(map_draw_stream(draw_lights_buffer, draw_lights_upload, cycle_transfer));
    std::memcpy(mapped + offset, draw_lights_cpu.data() + uploaded_draw_lights, bytes);
    finish_draw_stream(draw_lights_buffer, draw_lights_upload, offset, bytes, false);
    uploaded_draw_lights = draw_lights_count;
}

void XboxGraphics::upload_draw_arguments(bool cycle)
{
    if (uploaded_arguments == group_start) return;
    if (!argument_buffer)
    {
        constexpr uint32_t capacity_bytes = argument_capacity * sizeof(draw_arguments[0]);
        create_draw_stream(argument_buffer, argument_upload, SDL_GPU_BUFFERUSAGE_INDIRECT, capacity_bytes);
    }
    auto* mapped = static_cast<uint8_t*>(map_draw_stream(argument_buffer, argument_upload, cycle));
    const auto offset = uint32_t((argument_base + uploaded_arguments) * sizeof(draw_arguments[0]));
    const auto bytes = uint32_t((group_start - uploaded_arguments) * sizeof(draw_arguments[0]));
    std::memcpy(mapped + offset, draw_arguments.data() + uploaded_arguments, bytes);
    finish_draw_stream(argument_buffer, argument_upload, offset, bytes, cycle);
    uploaded_arguments = group_start;
}

void XboxGraphics::flush_mesh_group()
{
    if (cull_batch_active)
    {
        const uint32_t cmd_words = cull_batch_indexed ? indexed_words : plain_words;
        const uint32_t total_draws = uint32_t(
            (cull_batch_cmds[0].size() + cull_batch_cmds[1].size() + cull_batch_cmds[2].size() + cull_batch_cmds[3].size()) / cmd_words);
        cull_batch_active = false;
        if (!total_draws)
        {
            cull_batch_pipelines = {};
            group_texture_count = 0;
            return;
        }
        if (group_texture_count)
        {
            std::fill(group_textures.begin() + group_texture_count, group_textures.end(), group_textures[0]);
            if (profile_end_ms && group_texture_count > 1)
            {
                ++profile_multitexture_groups;
                profile_multitexture_draws += total_draws;
            }
            std::array<SDL_GPUTextureSamplerBinding, 16> all_samplers{};
            std::copy_n(group_textures.begin(), group_textures.size(), all_samplers.begin());
            all_samplers[15] = stage_env_cube_binding(mesh_color);
            const auto same_pair = [](const auto& a, const auto& b) { return a.texture == b.texture && a.sampler == b.sampler; };
            if (mesh_sampler_count != all_samplers.size() ||
                !std::equal(all_samplers.begin(), all_samplers.end(), mesh_samplers.begin(), same_pair))
            {
                SDL_BindGPUFragmentSamplers(mesh_pass, 0, all_samplers.data(), Uint32(all_samplers.size()));
                mesh_samplers = all_samplers;
                mesh_sampler_count = Uint32(all_samplers.size());
            }
            group_texture_count = 0;
        }
        // Flush opaque Early-Z buckets (0..2) before alpha-tested opaque bucket (3) so Hi-Z
        // rejects occluded alpha-tested fragments, starting with the currently bound pipeline.
        std::array<unsigned, 4> order{0u, 1u, 2u, 3u};
        for (unsigned i = 0; i < 3u; ++i)
        {
            if (!cull_batch_cmds[i].empty() && cull_batch_pipelines[i] == mesh_pipeline)
            {
                std::swap(order[0], order[i]);
                break;
            }
        }
        for (const unsigned b : order)
        {
            auto& words_vec = cull_batch_cmds[b];
            if (words_vec.empty()) continue;
            auto* const pipe = cull_batch_pipelines[b];
            if (mesh_pipeline != pipe)
            {
                SDL_BindGPUGraphicsPipeline(mesh_pass, pipe);
                mesh_pipeline = pipe;
                mesh_pipeline_key = cull_batch_key;
                if (b < 3u) mesh_pipeline_key[4] |= (4u | b);
            }
            const uint32_t bucket_count = uint32_t(words_vec.size() / cmd_words);
            if (bucket_count == 1u)
            {
                const auto* w = words_vec.data();
                if (cull_batch_indexed)
                {
                    SDL_GPUIndexedIndirectDrawCommand d;
                    std::memcpy(&d, w, sizeof(d));
                    SDL_DrawGPUIndexedPrimitives(mesh_pass, d.num_indices, 1, d.first_index, d.vertex_offset, d.first_instance);
                }
                else
                {
                    SDL_GPUIndirectDrawCommand d;
                    std::memcpy(&d, w, sizeof(d));
                    SDL_DrawGPUPrimitives(mesh_pass, d.num_vertices, 1, d.first_vertex, d.first_instance);
                }
            }
            else
            {
                const uint32_t words = uint32_t(words_vec.size());
                std::memcpy(&draw_arguments[argument_count], words_vec.data(), size_t(words) * sizeof(uint32_t));
                argument_count += words;
                const bool cycle = !argument_buffer || (!group_start && argument_base > argument_capacity - draw_arguments.size());
                if (cycle) argument_base = 0;
                const auto offset = uint32_t((argument_base + group_start) * sizeof(draw_arguments[0]));
                group_start = argument_count;
                if (cycle) upload_draw_arguments(true);
                if (cull_batch_indexed) SDL_DrawGPUIndexedPrimitivesIndirect(mesh_pass, argument_buffer, offset, bucket_count);
                else SDL_DrawGPUPrimitivesIndirect(mesh_pass, argument_buffer, offset, bucket_count);
                if (profile_end_ms)
                {
                    ++profile_indirect_groups;
                    profile_indirect_draws += bucket_count;
                }
            }
            words_vec.clear();
        }
        cull_batch_pipelines = {};
        return;
    }
    const auto count = (argument_count - group_start) / (group_indexed ? indexed_words : plain_words);
    if (!count) return;
    if (group_texture_count)
    {
        std::fill(group_textures.begin() + group_texture_count, group_textures.end(), group_textures[0]);
        if (profile_end_ms && group_texture_count > 1)
        {
            ++profile_multitexture_groups;
            profile_multitexture_draws += count;
        }
        std::array<SDL_GPUTextureSamplerBinding, 16> all_samplers{};
        std::copy_n(group_textures.begin(), group_textures.size(), all_samplers.begin());
        all_samplers[15] = stage_env_cube_binding(mesh_color);
        const auto same_pair = [](const auto& a, const auto& b) { return a.texture == b.texture && a.sampler == b.sampler; };
        if (mesh_sampler_count != all_samplers.size() ||
            !std::equal(all_samplers.begin(), all_samplers.end(), mesh_samplers.begin(), same_pair))
        {
            SDL_BindGPUFragmentSamplers(mesh_pass, 0, all_samplers.data(), Uint32(all_samplers.size()));
            mesh_samplers = all_samplers;
            mesh_sampler_count = Uint32(all_samplers.size());
        }
        group_texture_count = 0;
    }
    if (count == 1)
    {
        const auto* words = draw_arguments.data() + group_start;
        if (group_indexed)
        {
            SDL_GPUIndexedIndirectDrawCommand draw;
            std::memcpy(&draw, words, sizeof(draw));
            SDL_DrawGPUIndexedPrimitives(mesh_pass, draw.num_indices, 1, draw.first_index, draw.vertex_offset, draw.first_instance);
        }
        else
        {
            SDL_GPUIndirectDrawCommand draw;
            std::memcpy(&draw, words, sizeof(draw));
            SDL_DrawGPUPrimitives(mesh_pass, draw.num_vertices, 1, draw.first_vertex, draw.first_instance);
        }
        argument_count = group_start;
        return;
    }
    const bool cycle = !argument_buffer || (!group_start && argument_base > argument_capacity - draw_arguments.size());
    if (cycle) argument_base = 0;
    const auto offset = uint32_t((argument_base + group_start) * sizeof(draw_arguments[0]));
    group_start = argument_count;
    // Select the GPU backing before its first indirect draw is recorded.
    // Reuse disjoint ranges across submissions and upload them together.
    if (cycle) upload_draw_arguments(true);
    if (group_indexed) SDL_DrawGPUIndexedPrimitivesIndirect(mesh_pass, argument_buffer, offset, count);
    else SDL_DrawGPUPrimitivesIndirect(mesh_pass, argument_buffer, offset, count);
    if (profile_end_ms)
    {
        ++profile_indirect_groups;
        profile_indirect_draws += count;
    }
}

void XboxGraphics::record_strip_indices(bool cycle)
{
    if (!strip_index_mapped) return;
    strip_index_mapped = nullptr;
    finish_draw_stream(strip_index_buffer, strip_index_upload, strip_index_start * 2, (strip_index_cursor - strip_index_start) * 2, cycle);
}

void XboxGraphics::stage_strip_indices()
{
    constexpr uint32_t capacity = 512 * 1024;
    const auto count = uint32_t(strip_indices.size());
    const Uint32 bytes = count * sizeof(uint16_t);
    // Repeated meshes share index patterns even when their vertex data changes.
    // The hash selects a candidate. Compare every index before reusing GPU data.
    uint32_t first, middle, last;
    std::memcpy(&first, strip_indices.data(), 4);
    std::memcpy(&middle, strip_indices.data() + count / 2, 4);
    std::memcpy(&last, strip_indices.data() + count - 2, 4);
    const uint32_t hash = ((first * 31u + middle) * 31u + last + count) * 2654435761u;
    auto& entry = resident_indices[(uint64_t(hash) * resident_indices.size()) >> 32];
    if (entry.generation == strip_index_generation && entry.size == count &&
        !std::memcmp(strip_index_shadow.get() + entry.offset, strip_indices.data(), bytes))
    {
        strip_first_index = entry.offset;
        if (profile_end_ms) ++profile_index_reuses;
        return;
    }
    if (!strip_index_buffer)
    {
        strip_index_shadow.reset(new uint16_t[capacity]);
        create_draw_stream(strip_index_buffer, strip_index_upload, SDL_GPU_BUFFERUSAGE_INDEX, capacity * 2);
    }
    if (count > capacity - strip_index_cursor)
    {
        submit_draws();
        strip_index_cursor = 0;
        ++strip_index_generation;
    }
    if (!strip_index_mapped)
    {
        strip_index_mapped = static_cast<uint16_t*>(map_draw_stream(strip_index_buffer, strip_index_upload, !strip_index_cursor));
        strip_index_start = strip_index_cursor;
    }
    strip_first_index = strip_index_cursor;
    std::memcpy(strip_index_mapped + strip_index_cursor, strip_indices.data(), bytes);
    std::memcpy(strip_index_shadow.get() + strip_index_cursor, strip_indices.data(), bytes);
    entry = {strip_first_index, count, strip_index_generation};
    strip_index_cursor += count;
    if (count & 1) strip_index_mapped[strip_index_cursor++] = 0;
    // Select the new GPU backing before recording draws that bind it.
    if (!strip_first_index) record_strip_indices(true);
}

void XboxGraphics::prepare_polygon_indices()
{
    if (polygon_indices) return;
    constexpr Uint32 bytes = (fan_index_offset + 3 * (polygon_vertices - 2)) * sizeof(uint16_t);
    SDL_GPUBufferCreateInfo gpu{SDL_GPU_BUFFERUSAGE_INDEX, bytes};
    polygon_indices = SDL_CreateGPUBuffer(device, &gpu);
    if (!polygon_indices) throw std::runtime_error(SDL_GetError());
    SDL_GPUTransferBufferCreateInfo transfer{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, bytes};
    auto* upload = SDL_CreateGPUTransferBuffer(device, &transfer);
    if (!upload) throw std::runtime_error(SDL_GetError());
    auto* indices = static_cast<uint16_t*>(SDL_MapGPUTransferBuffer(device, upload, false));
    if (!indices)
    {
        SDL_ReleaseGPUTransferBuffer(device, upload);
        throw std::runtime_error(SDL_GetError());
    }
    for (unsigned v = 0; v < polygon_vertices; v += 4)
    {
        for (unsigned corner : {0u, 1u, 2u, 0u, 2u, 3u}) *indices++ = uint16_t(v + corner);
    }
    for (unsigned v = 1; v + 1 < polygon_vertices; ++v)
    {
        *indices++ = 0;
        *indices++ = uint16_t(v);
        *indices++ = uint16_t(v + 1);
    }
    SDL_UnmapGPUTransferBuffer(device, upload);
    begin_mesh_copy();
    const SDL_GPUTransferBufferLocation from{upload, 0};
    const SDL_GPUBufferRegion to{polygon_indices, 0, bytes};
    SDL_UploadToGPUBuffer(mesh_copy_pass, &from, &to, false);
    SDL_ReleaseGPUTransferBuffer(device, upload);
}

void XboxGraphics::record_mesh_upload(bool cycle)
{
    if (!mesh_mapped) return;
    mesh_mapped = nullptr;
    const auto bytes = mesh_cursor - mesh_upload_start;
    finish_draw_stream(mesh_buffer, mesh_upload, mesh_upload_start, bytes, cycle);
    if (profile_end_ms)
    {
        ++profile_uploads;
        profile_vertex_bytes += bytes;
    }
}

std::shared_ptr<XboxGraphics::SharedFence> XboxGraphics::submit_draws(bool acquire_fence, SubmitPurpose purpose)
{
    const bool has_deferred = !pending_semaphores.empty() || !pending_visibility_reports.empty();
    const bool need_fence = acquire_fence || has_deferred;
    const Uint64 start = need_fence && profile_end_ms ? SDL_GetTicksNS() : 0;
    next_pass_end_reason = 4;
    end_mesh_pass();
    const Uint64 pass_end = start ? SDL_GetTicksNS() : 0;
    record_mesh_upload(false);
    record_strip_indices(false);
    upload_draw_arguments(false);
    upload_draw_table();
    upload_draw_lights();
    if (mapped_draw_writes)
    {
        // Publish write-combined CPU stores before the queue reads these ranges.
        _mm_sfence();
        mapped_draw_writes = false;
    }
    argument_base += group_start;
    argument_count = group_start = uploaded_arguments = 0;
    draw_table_base += draw_table_count;
    if (draw_table_base + max_draws_per_submission * 2 > draw_table_capacity)
    {
        draw_table_base = 0;
        draw_table_cycle_pending = true;
    }
    draw_table_count = uploaded_draw_table = 0;
    draw_lights_base += draw_lights_count;
    if (draw_lights_base + max_draws_per_submission * 8 > draw_lights_capacity)
    {
        draw_lights_base = 0;
        draw_lights_cycle_pending = true;
    }
    draw_lights_count = uploaded_draw_lights = 0;
    draw_lights_last_revision = 0;
    feedback_snapshot_target = nullptr;
    feedback_dirty_rects.clear();
    // All mesh uploads in this batch target disjoint ranges (or cycled
    // buffers). Submit their copy pass before the draws that reference them.
    if (mesh_copy_pass) SDL_EndGPUCopyPass(mesh_copy_pass);
    mesh_copy_pass = nullptr;
    static_upload_cursor = 0;
    auto* uploads = mesh_upload_commands;
    mesh_upload_commands = nullptr;
    auto* commands = pending_draws;
    pending_draws = nullptr;
    if (profile_end_ms && (commands || uploads))
    {
        const unsigned bucket = pending_draw_count == 0 ? 0 : pending_draw_count <= 4 ? 1 :
            pending_draw_count <= 16 ? 2 : pending_draw_count < max_draws_per_submission ? 3 : 4;
        ++profile_submission_sizes[need_fence][bucket];
        if (commands && uploads) ++profile_split_uploads;
    }
    pending_draw_count = 0;
    pending_idle_polls = 0;
    last_pending_draw_count = 0;
    if (uploads && commands && !SDL_SubmitGPUCommandBuffer(uploads))
        throw std::runtime_error(std::string(SDL_GetError()) + " [last_gpu_pass=" + last_gpu_pass + "]");
    if (!commands) commands = uploads;
    const Uint64 submit_start = start ? SDL_GetTicksNS() : 0;
    if (start)
    {
        profile_fences.pass_ns += pass_end - start;
        profile_fences.upload_ns += submit_start - pass_end;
    }
    if (need_fence)
    {
        SDL_GPUFence* raw_fence = nullptr;
        // A release with no pending draws still follows earlier submissions.
        if (!commands && signal_queue)
        {
            raw_fence = signal_queue(device);
            if (!raw_fence) throw std::runtime_error(SDL_GetError());
            if (start)
            {
                ++profile_queue_signals;
                profile_fences.signal_ns += SDL_GetTicksNS() - submit_start;
            }
        }
        else
        {
            if (!commands) commands = SDL_AcquireGPUCommandBuffer(device);
            if (!commands) throw std::runtime_error(SDL_GetError());
            if (start && mark_submission)
            {
                const auto tag = purpose != SubmitPurpose::general ? purpose :
                    (!pending_visibility_reports.empty() ? SubmitPurpose::visibility : SubmitPurpose::semaphore);
                mark_submission(commands, Uint32(tag));
            }
            raw_fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
            if (start) profile_fences.submit_ns += SDL_GetTicksNS() - submit_start;
            if (!raw_fence) throw std::runtime_error(std::string(SDL_GetError()) + " [last_gpu_pass=" + last_gpu_pass + "]");
        }
        auto shared = std::make_shared<SharedFence>(device, raw_fence);
        if (!pending_semaphores.empty())
        {
            semaphore_releases.push_back({shared, std::move(pending_semaphores)});
            pending_semaphores.clear();
            if (profile_end_ms)
                profile_fences.max_pending = (std::max)(profile_fences.max_pending, uint64_t(semaphore_releases.size()));
        }
        if (!pending_visibility_reports.empty())
        {
            for (auto& report : pending_visibility_reports)
            {
                report.fence = shared;
                visibility_reports.push_back(std::move(report));
            }
            pending_visibility_reports.clear();
            if (profile_end_ms)
                profile_visibility_depth = (std::max)(profile_visibility_depth, visibility_reports.size());
        }
        return shared;
    }
    if (commands && !SDL_SubmitGPUCommandBuffer(commands))
        throw std::runtime_error(std::string(SDL_GetError()) + " [last_gpu_pass=" + last_gpu_pass + "]");
    return nullptr;
}

void XboxGraphics::cancel_draws()
{
    if (strip_index_mapped)
    {
        if (strip_index_upload) SDL_UnmapGPUTransferBuffer(device, strip_index_upload);
        strip_index_mapped = nullptr;
    }
    argument_count = group_start = uploaded_arguments = 0;
    cull_batch_active = false;
    cull_batch_pipelines = {};
    for (auto& cmds : cull_batch_cmds) cmds.clear();
    draw_table_count = uploaded_draw_table = 0;
    draw_lights_count = uploaded_draw_lights = 0;
    draw_lights_last_revision = 0;
    feedback_snapshot_target = nullptr;
    feedback_dirty_rects.clear();
    draw_table_mapped = nullptr;
    draw_lights_mapped = nullptr;
    if (mesh_mapped)
    {
        if (mesh_upload) SDL_UnmapGPUTransferBuffer(device, mesh_upload);
        mesh_mapped = nullptr;
    }
    end_mesh_pass();
    if (mesh_copy_pass) SDL_EndGPUCopyPass(mesh_copy_pass);
    if (mesh_upload_commands) SDL_CancelGPUCommandBuffer(mesh_upload_commands);
    mesh_copy_pass = nullptr;
    mesh_upload_commands = nullptr;
    static_upload_cursor = 0;
    if (pending_draws) SDL_CancelGPUCommandBuffer(pending_draws);
    pending_draws = nullptr;
    pending_draw_count = 0;
    pending_semaphores.clear();
    for (const auto& report : pending_visibility_reports)
    {
        if (report.buffer) SDL_ReleaseGPUTransferBuffer(device, report.buffer);
        for (auto* query : report.queries) SDL_ReleaseGPUTransferBuffer(device, query);
    }
    pending_visibility_reports.clear();
}

SDL_GPUCommandBuffer* XboxGraphics::draw_commands()
{
    feedback_snapshot_target = nullptr;
    feedback_dirty_rects.clear();
    next_pass_end_reason = 5;
    end_mesh_pass();
    if (!pending_draws) pending_draws = SDL_AcquireGPUCommandBuffer(device);
    if (!pending_draws) throw std::runtime_error(SDL_GetError());
    return pending_draws;
}

SDL_GPUCommandBuffer* XboxGraphics::acquire_commands()
{
    submit_draws();
    return SDL_AcquireGPUCommandBuffer(device);
}

void XboxGraphics::begin_race_profile()
{
    if (!query_thread_cycles(&profile_start_cycles))
        throw std::runtime_error("Cannot measure Xbox game thread cycles");
    profile_command_cycles = profile_comparisons = profile_equal_bytes = profile_compare_ns = 0;
    profile_async_reports = profile_busy_reports = profile_visibility_depth = profile_visibility_shared_submissions = 0;
    profile_rendered_cubes = profile_dense_strip_vertices = profile_contiguous_vertices = profile_mapped_vertices = profile_indexed_polygons = profile_gpu_strips = profile_index_reuses = 0;
    profile_light_rebuilds = profile_light_reuses = profile_light_bank_scans = profile_light_color_calls = 0;
    profile_light_control_entries = profile_color_material_requests = profile_front_material_packets = 0;
    profile_specular_packets = {};
    profile_texture_uploads = profile_texture_buffer_creates = 0;
    profile_direct_ranges = profile_direct_bytes = 0;
    profile_frames = profile_completed_draws = 0;
    profile_draws = profile_vertices = profile_color_vertices = profile_normal_vertices = profile_uploads = profile_vertex_bytes = 0;
    profile_texgen_packets = profile_material_stages = profile_material_copies = profile_factor_packets = 0;
    profile_mesh_selections = profile_cull_packets = profile_material_draws = profile_reused_materials = profile_fixed_declarations = 0;
    profile_mesh_pass_requests = {};
    profile_transform_products = profile_transform_packets = profile_inverse_transforms = profile_matrix_uploads = profile_transform_upload_rows = 0;
    profile_sampler_packets = profile_texture_stages = profile_texture_matrices = 0;
    profile_sdk_streams = profile_sdk_states = 0;
    profile_state_callers.clear();
    profile_sdk_arrays = profile_sdk_user = profile_sdk_immediate = 0;
    profile_sdk_long = profile_sdk_expanded = profile_sdk_draws = profile_vertex_uniform_reuses = profile_vertex_binding_reuses = profile_pipeline_reuses = 0;
    profile_sampler_reuses = profile_indirect_groups = profile_indirect_draws = 0;
    profile_interleaved_vertices = profile_direct_vertex_bytes = 0;
    profile_packed_cost = {};
    profile_snapshot_next = {};
    profile_sampler_binding_reuses = profile_lighting_uniform_reuses = profile_shared_lighting_bytes = profile_queue_signals = profile_uniform_group_breaks = 0;
    profile_group_state_changes.fill(0);
    profile_sampler_group_changes.fill(0);
    profile_pipeline_break_bits.fill(0);
    profile_pass_end_reasons.fill(0);
    profile_feedback_copies = profile_feedback_reuses = 0;
    profile_nontable_shaders.clear();
    profile_multitexture_groups = profile_multitexture_draws = 0;
    profile_group_pass_ends = 0;
    profile_material_blends = profile_material_blend_writes = 0;
    profile_sdk_fences = 0;
    profile_sdk_texture_binds = 0;
    profile_clean_draws = profile_direct_reservations = 0;
    profile_root_reuses_start = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.root_signature_reuses", 0);
    profile_shared_signals_start = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.shared_list_signals", 0);
    profile_skipped_fence_polls_start = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.skipped_fence_polls", 0);
    profile_submission_sizes = {};
    profile_split_uploads = 0;
    profile_lit_material_hits = profile_lit_material_misses = 0;
    profile_material_decodes = profile_material_reuses = profile_material_rebinds = 0;
    profile_texture_lookup_hits = profile_watched_images = profile_watched_bytes = 0;
    profile_surface_resources = profile_surface_depth = profile_surface_publications = 0;
    profile_multisample_targets = profile_target_viewports = 0;
    profile_surface_bindings = profile_surface_readbacks = profile_surface_readback_ns = 0;
    profile_surface_open_passes = profile_surface_same_targets = 0;
    profile_submission(device, nullptr);
    profile_fences = {};
    profile_hardware_reports = 0;
    profile_fence_kicks = 0;
    profile_idle_methods = profile_semaphores = profile_host_idle = profile_kicks = 0;
    profile_idle_ns = profile_semaphore_ns = profile_fence_reads = profile_fence_wait_ns = 0;
    profile_indexed_layouts.clear();
    profile_nv2a_methods.clear();
    profile_static_expanded_hits = profile_static_expanded_misses = 0;
    profile_expanded_states.clear();
    profile_draw_producers.clear();
    profile_fence_callers.clear();
    profile_kick_callers.clear();
    profile_combined_indexed_kicks = 0;
    profile_end_ms = SDL_GetTicks() + 10000;
}

void XboxGraphics::release_gpu_semaphore(Cpu& cpu, uint32_t value)
{
    const Uint64 start = profile_end_ms ? SDL_GetTicksNS() : 0;
    if ((semaphore_offset & 3) || semaphore_offset > 0x1c)
        cpu.stop(cpu.eip, "Xbox GPU semaphore offset");
    // Defer the GPU signal until the current command list is submitted (at
    // present, readback, buffer wrap, or when guest code blocks on this tag).
    pending_semaphores.push_back({cpu.rd32(0x214f90 + 0x30) + semaphore_offset, value});
    if (start)
    {
        ++profile_semaphores;
        profile_semaphore_ns += SDL_GetTicksNS() - start;
    }
}

uint32_t XboxGraphics::begin_fence(Cpu& cpu, std::ostream& log)
{
    cpu.push32(cpu.r[6]);
    cpu.r[6] = cpu.rd32(0x214f88);
    cpu.r[0] = cpu.rd32(cpu.r[6]);
    const auto limit = cpu.rd32(cpu.r[6] + 4);
    x86_compare_flags<4>(cpu, cpu.r[0], limit);
    cpu.push32(cpu.r[7]);
    if (cpu.r[0] >= limit)
    {
        cpu.push32(0x20b694);
        return 0x20b9f0;
    }
    cpu.eip = 0x20b694;
    return write_fence(cpu, log);
}

uint32_t XboxGraphics::write_fence(Cpu& cpu, std::ostream& log)
{
    // D3D_SetFence has reserved space. Preserve the guest packet and both
    // history tables used when the SDK wraps its command ring.
    const auto device_address = cpu.r[6], ring = cpu.r[0], sp = cpu.r[4];
    const auto tag = cpu.rd32(device_address + 0x2c);
    cpu.r[7] = tag;
    if (device_address != 0x214f90 || !push_bytes || fragmented_strip || ring != get ||
        ring != cpu.rd32(device_address) || ring < push_base || (ring & 3) ||
        uint64_t(ring) + 32 > uint64_t(push_base) + push_bytes)
        return 0x20b697;

    pattern_color = (((ring << 3) | (tag & 31)) << 2) | (cpu.rd32(device_address + 0x40) & 3);
    const auto options = cpu.rd8(sp + 12);
    const uint32_t words[]{0x4a310, pattern_color, 0x41d70, tag, 0x41d90, 0, 0x41d90, 0};
    std::memcpy(cpu.host(ring), words, sizeof(words));
    get = ring + sizeof(words);
    cpu.wr32(device_address, get);
    const auto draws = pending_draw_count;
    const uint64_t start_cycles = profile_end_ms ? thread_cycles() : 0;
    release_gpu_semaphore(cpu, tag);
    if (start_cycles)
    {
        ++profile_sdk_fences;
        const auto cycles = thread_cycles() - start_cycles;
        profile_command_cycles += cycles;
        auto& cost = profile_fence_callers[cpu.rd32(sp + 8)];
        ++cost.releases;
        cost.draws += draws;
        cost.cycles += cycles;
    }
    clear_color = 0;
    consume_commands(cpu, log);

    auto slot = (tag >> 1) & 63;
    cpu.wr32(device_address + 0x64 + slot * 8, tag);
    cpu.wr32(device_address + 0x68 + slot * 8, ring);
    if (options & 1)
    {
        cpu.wr32(sp - 4, cpu.r[5]);
        slot = (cpu.rd32(device_address + 0x34) + 1) & cpu.rd32(device_address + 0x38);
        cpu.wr32(device_address + 0x34, slot);
        cpu.wr32(cpu.rd32(device_address + 0x48) + slot * 8, tag);
        cpu.wr32(cpu.rd32(device_address + 0x48) + slot * 8 + 4, ring);
    }
    cpu.r[1] = slot;
    cpu.r[2] = options;
    x86_compare_flags<4>(cpu, (options & 1) ? slot : 0u, 0);
    // Keep the translated tail for unusual rings and debug kick-offs.
    if (translated_fence_tail || get != ring + sizeof(words) || get != cpu.rd32(device_address) ||
        (!(options & 2) && ((cpu.rd32(device_address + 8) & 0x2004) || cpu.rd32(0x214ae0))))
        return 0x20b715;

    cpu.r[1] = cpu.rd32(device_address + 0x2c) + 2;
    cpu.wr32(device_address + 0x3c, 0);
    cpu.wr32(device_address + 0x2c, cpu.r[1]);
    x86_compare_flags<1>(cpu, options & 2, 0);
    if (!(options & 2))
    {
        // SetFence immediately calls KickOff. Its release already submitted
        // the complete stream, so only polling and publishing PUT/GET remain.
        cpu.push32(0x20b731);
        consume_commands(cpu, log);
        publish_dma_cursor(cpu, device_address);
        cpu.r[4] += 4;
        if (profile_end_ms)
        {
            ++profile_kicks;
            ++profile_fence_kicks;
        }
    }
    cpu.r[0] = cpu.r[7];
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

void XboxGraphics::retire_semaphores(Cpu& cpu, std::ostream& log, bool wait)
{
    if (wait && (!pending_semaphores.empty() || !pending_visibility_reports.empty()))
        submit_draws(true, SubmitPurpose::semaphore);
    if (profile_end_ms && !semaphore_releases.empty()) ++profile_fences.polls;
    while (!semaphore_releases.empty())
    {
        const auto& batch = semaphore_releases.front();
        if (wait)
        {
            if (!SDL_WaitForGPUFences(device, true, &batch.fence->fence, 1))
                throw std::runtime_error(SDL_GetError());
        }
        else if (!SDL_QueryGPUFence(device, batch.fence->fence))
        {
            if (profile_end_ms) ++profile_fences.not_ready;
            break;
        }
        if (profile_end_ms) profile_fences.retired += batch.writes.size();
        // A later completed semaphore must also expose the preceding report.
        if (!visibility_reports.empty()) retire_visibility(cpu, log, false);
        for (const auto& release : batch.writes)
            cpu.wr32(release.address, release.value);
        semaphore_releases.pop_front();
    }
    if (!visibility_reports.empty()) retire_visibility(cpu, log, wait);
}

uint32_t XboxGraphics::read_completion(Cpu& cpu, std::ostream& log)
{
    // Both loads are MOV ECX,[reg] in D3D_BlockOnTime. By the final poll
    // EAX contains the age of the requested tag and ESI the current tag.
    if (profile_end_ms) ++profile_fences.reads;
    const bool polling = cpu.eip == 0x20b877;
    const auto address = cpu.r[polling ? 2 : 0];
    const auto current = polling ? cpu.r[6] : cpu.rd32(cpu.r[6] + 0x2c);
    const auto distance = polling ? cpu.r[0] : current - cpu.rd32(cpu.r[4] + 8);
    if (current - cpu.rd32(address) > distance)
    {
        for (const auto& pending : pending_semaphores)
        {
            if (pending.address == address && current - pending.value <= distance)
            {
                submit_draws(true, SubmitPurpose::semaphore);
                break;
            }
        }
        for (const auto& batch : semaphore_releases)
        {
            bool matched = false;
            for (const auto& release : batch.writes)
            {
                if (release.address == address && current - release.value <= distance)
                {
                    matched = true;
                    break;
                }
            }
            if (!matched) continue;
            const Uint64 start = profile_end_ms ? SDL_GetTicksNS() : 0;
            if (!SDL_WaitForGPUFences(device, true, &batch.fence->fence, 1))
                throw std::runtime_error(SDL_GetError());
            if (start)
            {
                ++profile_fence_reads;
                profile_fence_wait_ns += SDL_GetTicksNS() - start;
            }
            break;
        }
        retire_semaphores(cpu, log, false);
    }
    cpu.r[1] = cpu.rd32(address);
    return cpu.eip + 2;
}
