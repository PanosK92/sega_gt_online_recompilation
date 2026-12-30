// Xbox GPU shadow map pipelines, course static shadow cache, directional CSM,
// and dynamic race headlight sampling and shadow rendering.
#include "render/xbox_graphics.h"
#include "render/xbox_shaders.h"
#include "render/car_lights.h"
#include "render/inferred_materials.h"
#include "render/original_shadows.h"
#include "render/road_markings.h"
#include "qol/photo_mode.h"
#include "qol/xbox_qol.h"
#include "xbox/runtime.h"
#include "xbox/memory.h"

#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>
#include <stdexcept>
#include <string>

using sgt::render::load_shader;

static SDL_GPUTexture* create_shadow_depth_texture(SDL_GPUDevice* device, Uint32 width, Uint32 height)
{
    SDL_GPUTextureCreateInfo desc{};
    desc.type = SDL_GPU_TEXTURETYPE_2D;
    desc.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    desc.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    desc.width = width;
    desc.height = height;
    desc.layer_count_or_depth = desc.num_levels = 1;
    // All shadow passes clear to far depth. D3D12 needs that value at creation for fast clears.
    desc.props = SDL_CreateProperties();
    if (desc.props) SDL_SetFloatProperty(desc.props, SDL_PROP_GPU_TEXTURE_CREATE_D3D12_CLEAR_DEPTH_FLOAT, 1.f);
    auto* texture = SDL_CreateGPUTexture(device, &desc);
    if (desc.props) SDL_DestroyProperties(desc.props);
    if (!texture) throw std::runtime_error(SDL_GetError());
    return texture;
}

SDL_GPUGraphicsPipeline* XboxGraphics::shadow_depth_pipeline(uint32_t stride, uint32_t uv_offset, bool strip, bool alpha_tested)
{
    const uint32_t key = (stride & 0xfffu) | ((uv_offset & 0xfffu) << 12) | (uint32_t(strip) << 24) | (uint32_t(alpha_tested) << 25);
    if (shadow_depth_last_key == key && shadow_depth_last_pipeline)
        return shadow_depth_last_pipeline;
    if (const auto it = shadow_depth_pipelines.find(key); it != shadow_depth_pipelines.end())
    {
        shadow_depth_last_key = key;
        shadow_depth_last_pipeline = it->second;
        return it->second;
    }
    auto* pipeline = create_shadow_depth_pipeline(device, stride, uv_offset, strip, alpha_tested);
    shadow_depth_pipelines.emplace(key, pipeline);
    shadow_depth_last_key = key;
    shadow_depth_last_pipeline = pipeline;
    return pipeline;
}

SDL_GPUGraphicsPipeline* XboxGraphics::create_shadow_depth_pipeline(SDL_GPUDevice* gpu, uint32_t stride, uint32_t uv_offset, bool strip, bool alpha_tested)
{
    const char* name = alpha_tested ? "xbox_shadow_depth_alpha" : "xbox_shadow_depth";
    auto vs = load_shader(gpu, name, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    auto fs = load_shader(gpu, name, SDL_GPU_SHADERSTAGE_FRAGMENT, alpha_tested ? 1u : 0u, alpha_tested ? 1u : 0u);
    SDL_GPUVertexBufferDescription stream{0, stride, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
    SDL_GPUVertexAttribute attributes[2]{
        {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 0},
        {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, uv_offset}};
    SDL_GPUGraphicsPipelineCreateInfo p{};
    p.vertex_shader = vs.get();
    p.fragment_shader = fs.get();
    p.vertex_input_state = {&stream, 1, attributes, alpha_tested ? 2u : 1u};
    p.primitive_type = strip ? SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP : SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    p.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    p.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    p.rasterizer_state.enable_depth_bias = true;
    p.rasterizer_state.depth_bias_constant_factor = 1.5f;
    p.rasterizer_state.depth_bias_slope_factor = 2.0f;
    // SDL's Vulkan device enables depthClamp, but not the separate depthBiasClamp feature.
    if (SDL_strcmp(SDL_GetGPUDeviceDriver(gpu), "direct3d12") == 0)
        p.rasterizer_state.depth_bias_clamp = 0.0015f;
    p.rasterizer_state.enable_depth_clip = false;
    p.depth_stencil_state.enable_depth_test = true;
    p.depth_stencil_state.enable_depth_write = true;
    p.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
    p.target_info.num_color_targets = 0;
    p.target_info.has_depth_stencil_target = true;
    p.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    auto* pipeline = SDL_CreateGPUGraphicsPipeline(gpu, &p);
    if (!pipeline)
    {
        throw std::runtime_error(std::string(SDL_GetError()) +
            " [shadow_depth stride=" + std::to_string(stride) +
            " uv_off=" + std::to_string(uv_offset) +
            " strip=" + std::to_string(int(strip)) +
            " alpha=" + std::to_string(int(alpha_tested)) + "]");
    }
    return pipeline;
}

void XboxGraphics::release_course_shadow_cache()
{
    invalidate_interpolation();
    if (course_shadow_cache.opaque_vb) SDL_ReleaseGPUBuffer(device, course_shadow_cache.opaque_vb);
    if (course_shadow_cache.opaque_ib) SDL_ReleaseGPUBuffer(device, course_shadow_cache.opaque_ib);
    if (course_shadow_cache.alpha_vb) SDL_ReleaseGPUBuffer(device, course_shadow_cache.alpha_vb);
    if (course_shadow_cache.alpha_ib) SDL_ReleaseGPUBuffer(device, course_shadow_cache.alpha_ib);
    course_shadow_cache = {};
    rtgi_uploaded_course_revision = 0;
    if (rtgi) rtgi->set_static_course(nullptr);
}

void XboxGraphics::observe_course_draw(Cpu& cpu)
{
    course_renderer_entered = true;
    if ((!use_shadows && !use_shafts && !use_rtgi) || !guest_memory) return;
    if (cpu.rd32(0x5230d0u) != 3u) return;
    build_course_shadow_cache(cpu);
}

void XboxGraphics::build_course_shadow_cache(Cpu& cpu)
{
    const auto readable = [&](uint32_t addr, uint32_t bytes) -> bool
    {
        if (addr < 0x10000u || addr >= 0xf0000000u || uint64_t(addr) + bytes > 0xf0000000ull)
            return false;
        if (addr >= 0x80000000u && addr < 0x84000000u)
        {
            uint32_t checked = 0;
            return uint64_t(addr) + bytes <= 0x84000000ull &&
                   guest_memory->try_dma_address(addr - 0x80000000u, bytes, checked);
        }
        return true;
    };
    const uint32_t obj = cpu.r[1];
    if (!readable(obj + 0x34u, 4u)) return;
    const uint32_t course_id = cpu.rd32(obj + 0x34u);
    if (course_id >= 64u) return;
    const uint32_t course_desc = cpu.rd32(0x447ea8u + course_id * 0x1cu);
    const uint8_t night_flag = cpu.rd8(0x59cf18u);

    // Quick fingerprint of loaded course model slots so course reloads always rebuild cleanly.
    const uint32_t pvs_entry = 0x3e18d0u + course_id * 0x24u;
    const bool pvs_readable = readable(pvs_entry, 0x24u);
    const uint32_t range_array = pvs_readable ? cpu.rd32(pvs_entry) : 0u;
    const uint32_t pvs_grid = pvs_readable ? cpu.rd32(pvs_entry + 4u) : 0u;
    const uint32_t pvs_lists = pvs_readable ? cpu.rd32(pvs_entry + 8u) : 0u;

    // O(64) zero-allocation fast path: if the cached course, night flag, and PVS table pointers
    // match, verify only the 64 sampled guest model slots instead of rescanning the full PVS grid.
    if (course_shadow_cache.valid && course_shadow_cache.course_id == course_id &&
        course_shadow_cache.course_desc == course_desc && course_shadow_cache.night_flag == night_flag &&
        course_shadow_cache.pvs_range_array == range_array && course_shadow_cache.pvs_grid == pvs_grid &&
        course_shadow_cache.pvs_lists == pvs_lists)
    {
        bool unchanged = true;
        for (uint32_t i = 0; i < course_shadow_cache.sample_count; ++i)
        {
            const auto [idx, expected_ptr] = course_shadow_cache.sample_slots[i];
            if (cpu.rd32(0x55d8f8u + idx * 8u) != expected_ptr)
            {
                unchanged = false;
                break;
            }
        }
        if (unchanged) return;
    }

    std::vector<uint32_t> static_model_indices;
    std::unordered_set<uint32_t> seen_models;
    const auto collect_range = [&](uint32_t first, uint32_t last, uint32_t flags)
    {
        // Match 0x2cf90 flags: bit 1 (0x2) = fog-off distant backdrop,
        // bit 2 (0x4) = depth-ALWAYS overlay, bit 3 (0x8) = camera-follow skybox,
        // bit 5 (0x20) = hidden when night_flag != 0.
        // Bit 0 (0x1) marks normal kind-2 course models and must stay enabled.
        if (flags & 0x0eu) return;
        if ((flags & 0x20u) && night_flag != 0u) return;
        if (first > last || last >= 0x8000u) return;
        for (uint32_t idx = first; idx <= last; ++idx)
        {
            if (seen_models.insert(idx).second) static_model_indices.push_back(idx);
        }
    };

    if (pvs_grid && pvs_lists && range_array && readable(pvs_grid, 4u) && readable(pvs_lists, 4u))
    {
        const uint32_t gx = cpu.rd32(pvs_entry + 0x1cu);
        const uint32_t gz = cpu.rd32(pvs_entry + 0x20u);
        int max_sector = 0;
        std::unordered_set<int> sectors;
        if (gx > 0u && gz > 0u && gx <= 512u && gz <= 512u && readable(pvs_grid, gx * gz))
        {
            for (uint32_t i = 0; i < gx * gz; ++i)
            {
                const int8_t s = static_cast<int8_t>(cpu.rd8(pvs_grid + i));
                if (s >= 0)
                {
                    sectors.insert(int(s));
                    if (int(s) > max_sector) max_sector = int(s);
                }
            }
        }
        // Include diagonal/split sub-sectors returned by 0x2c100 for negative grid cells.
        int special_max = 0;
        switch (course_id)
        {
        case 4: case 0x15: special_max = 24; break;
        case 7: case 0x18: special_max = 16; break;
        case 9: case 0x1a: special_max = 17; break;
        case 10: case 0x1b: special_max = 5; break;
        case 0xc: case 0x1d: special_max = 16; break;
        case 0xf: case 0x20: special_max = 16; break;
        case 0x13: special_max = 13; break;
        case 0x14: case 0x22: special_max = 12; break;
        default: break;
        }
        if (special_max > max_sector) max_sector = special_max;
        for (int s = 0; s <= max_sector; ++s) sectors.insert(s);

        std::unordered_set<uint16_t> seen_ranges;
        for (int s : sectors)
        {
            if (!readable(pvs_lists + uint32_t(s) * 4u, 4u)) continue;
            const uint32_t list_ptr = cpu.rd32(pvs_lists + uint32_t(s) * 4u);
            if (!readable(list_ptr, 2u)) continue;
            for (uint32_t k = 0; k < 512u; ++k)
            {
                if (!readable(list_ptr + k * 2u, 2u)) break;
                const int16_t ridx = static_cast<int16_t>(cpu.rd16(list_ptr + k * 2u));
                if (ridx < 0) break;
                if (!seen_ranges.insert(uint16_t(ridx)).second) continue;
                const uint32_t rec = range_array + uint32_t(ridx) * 16u;
                if (!readable(rec, 16u)) continue;
                collect_range(cpu.rd16(rec), cpu.rd16(rec + 2u), cpu.rd32(rec + 12u));
            }
        }
    }
    else if (course_desc && readable(course_desc, 0x30u) && cpu.rd32(course_desc + 0x10u))
    {
        uint32_t group = course_desc + 0x24u;
        for (uint32_t g = 0; g < 64u; ++g)
        {
            if (!readable(group - 0x14u, 4u)) break;
            const uint32_t pu = cpu.rd32(group - 0x14u);
            if (!pu || !readable(pu, 16u)) break;
            for (uint32_t k = 0; k < 512u; ++k)
            {
                const uint32_t rec = pu + k * 16u;
                if (!readable(rec, 16u)) break;
                const uint16_t first = cpu.rd16(rec);
                if (first == 0xffffu) break;
                collect_range(first, cpu.rd16(rec + 2u), cpu.rd32(rec + 12u));
            }
            if (!readable(group + 0x1cu, 4u) || cpu.rd32(group + 0x1cu) == 0u) break;
            group += 0x30u;
        }
    }

    uint64_t fp = 14695981039346656037ull;
    const auto mix = [&](uint64_t v) { fp ^= v; fp *= 1099511628211ull; };
    mix(course_id);
    mix(course_desc);
    mix(night_flag);
    mix(static_model_indices.size());
    std::array<std::pair<uint32_t, uint32_t>, 64> sampled_slots{};
    uint32_t sampled_count = 0;
    const size_t sample_stride = (std::max<size_t>)(1, (static_model_indices.size() + 63u) / 64u);
    for (size_t i = 0; i < static_model_indices.size(); i += sample_stride)
    {
        const uint32_t idx = static_model_indices[i];
        const uint32_t ptr = cpu.rd32(0x55d8f8u + idx * 8u);
        mix(idx);
        mix(ptr);
        if (sampled_count < sampled_slots.size())
            sampled_slots[sampled_count++] = {idx, ptr};
    }
    if (course_shadow_cache.valid && course_shadow_cache.course_id == course_id &&
        course_shadow_cache.course_desc == course_desc && course_shadow_cache.night_flag == night_flag &&
        course_shadow_cache.fingerprint == fp)
    {
        course_shadow_cache.pvs_range_array = range_array;
        course_shadow_cache.pvs_grid = pvs_grid;
        course_shadow_cache.pvs_lists = pvs_lists;
        course_shadow_cache.sample_slots = sampled_slots;
        course_shadow_cache.sample_count = sampled_count;
        return;
    }

    release_course_shadow_cache();
    stable_cascade_radius = {};
    stable_player_radius = 0.f;

    struct OpaqueVert { float x, y, z; };
    struct AlphaVert { float x, y, z, u, v; };
    struct ShadowBucket
    {
        std::vector<uint32_t> indices;
        std::array<float, 3> wmin{FLT_MAX, FLT_MAX, FLT_MAX};
        std::array<float, 3> wmax{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    };
    struct AlphaBucketKey
    {
        SDL_GPUTexture* tex = nullptr;
        SDL_GPUSampler* smp = nullptr;
        int tile_x = 0;
        int tile_z = 0;
        bool operator<(const AlphaBucketKey& o) const
        {
            if (tex != o.tex) return tex < o.tex;
            if (smp != o.smp) return smp < o.smp;
            if (tile_x != o.tile_x) return tile_x < o.tile_x;
            return tile_z < o.tile_z;
        }
    };
    constexpr float shadow_tile_size = 64.f;
    constexpr float inv_shadow_tile = 1.f / shadow_tile_size;
    std::vector<OpaqueVert> opaque_verts;
    std::vector<uint32_t> opaque_indices;
    std::vector<AlphaVert> alpha_verts;
    std::vector<uint32_t> alpha_indices;
    std::map<std::pair<int, int>, ShadowBucket> opaque_buckets;
    std::map<AlphaBucketKey, ShadowBucket> alpha_buckets;
    opaque_verts.reserve(131072);
    opaque_indices.reserve(262144);

    const float yaw_scale = cpu.rdf32(0x29ac8cu);
    std::unordered_map<uint64_t, std::pair<SDL_GPUTexture*, SDL_GPUSampler*>> resolved_alpha_tex;
    std::unordered_map<uint32_t, std::array<float, 3>> resolved_tex_avg_rgb;
    std::unordered_map<uint32_t, uint32_t> resolved_mat_rt_albedo;
    sgt::host::RtStaticCourseMesh rt_mesh;
    rt_mesh.positions.reserve(131072);
    rt_mesh.indices.reserve(262144);
    rt_mesh.tri_attrs.reserve(98304);

    const auto resolve_mat_rt_albedo = [&](uint32_t mat) -> uint32_t
    {
        if (const auto it = resolved_mat_rt_albedo.find(mat); it != resolved_mat_rt_albedo.end())
            return it->second;
        auto srgb_lin = [](float c) -> float {
            c = std::clamp(c, 0.0f, 1.0f);
            return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        };
        auto rgb565_lin = [&](uint16_t c) -> std::array<float, 3> {
            return {
                srgb_lin(float((c >> 11) & 31u) * (1.0f / 31.0f)),
                srgb_lin(float((c >> 5) & 63u) * (1.0f / 63.0f)),
                srgb_lin(float(c & 31u) * (1.0f / 31.0f))
            };
        };
        float mr = 1.0f, mg = 1.0f, mb = 1.0f, em = 0.0f;
        if (readable(mat + 0x34u, 0x40u))
        {
            const float dr = cpu.rdf32(mat + 0x34u);
            const float dg = cpu.rdf32(mat + 0x38u);
            const float db = cpu.rdf32(mat + 0x3cu);
            if (std::isfinite(dr) && std::isfinite(dg) && std::isfinite(db) &&
                (dr > 0.02f || dg > 0.02f || db > 0.02f))
            {
                mr = srgb_lin(dr);
                mg = srgb_lin(dg);
                mb = srgb_lin(db);
            }
            // D3DMATERIAL8 layout at +0x34: Diffuse(+0x34), Ambient(+0x44), Specular(+0x54), Emissive(+0x64).
            const float er = cpu.rdf32(mat + 0x64u);
            const float eg = cpu.rdf32(mat + 0x68u);
            const float eb = cpu.rdf32(mat + 0x6cu);
            const auto* material = reinterpret_cast<const float*>(cpu.host(mat + 0x34u));
            if (!sgt::host::baked_course_texture(material) && std::isfinite(er) && std::isfinite(eg) && std::isfinite(eb))
                em = std::clamp((std::max)({er, eg, eb}) * 0.5f, 0.0f, 1.0f);
        }
        std::array<float, 3> tex_rgb{0.38f, 0.38f, 0.38f};
        bool got_tex = false;
        if (readable(mat + 0xa0u, 4u))
        {
            const uint32_t tex_wrapper = cpu.rd32(mat + 0xa0u);
            if (tex_wrapper && readable(tex_wrapper, 0x3cu))
            {
                const bool mipmapped = (cpu.rd8(tex_wrapper + 12u) & 3u) == 1u;
                const uint32_t handle_off = mipmapped ? 0x114u : 0x38u;
                if (readable(tex_wrapper, handle_off + 4u))
                {
                    const uint32_t tex_obj = cpu.rd32(tex_wrapper + handle_off);
                    if (tex_obj && readable(tex_obj, 20u))
                    {
                        if (const auto tit = resolved_tex_avg_rgb.find(tex_obj); tit != resolved_tex_avg_rgb.end())
                        {
                            tex_rgb = tit->second;
                            got_tex = true;
                        }
                        else
                        {
                            const uint32_t offset = cpu.rd32(tex_obj + 4u);
                            const uint32_t format = cpu.rd32(tex_obj + 12u);
                            const uint32_t extent = cpu.rd32(tex_obj + 16u);
                            const unsigned fmt_code = (format >> 8) & 255u;
                            const bool cube = ((format >> 2) & 1u) != 0u;
                            const bool volume = ((format >> 4) & 15u) == 3u;
                            const bool pitched = (fmt_code == 0x11u || fmt_code == 0x12u || fmt_code == 0x1eu);
                            const unsigned tw = pitched ? ((extent & 4095u) + 1u) : (1u << ((format >> 20) & 15u));
                            const unsigned th = pitched ? (((extent >> 12) & 4095u) + 1u) : (1u << ((format >> 24) & 15u));
                            if (offset && !cube && !volume && tw >= 4u && th >= 4u && tw <= 2048u && th <= 2048u)
                            {
                                double sr = 0.0, sg = 0.0, sb = 0.0;
                                unsigned samples = 0;
                                if (fmt_code == 0x0cu || fmt_code == 0x0eu || fmt_code == 0x0fu) // BC1 / BC2 / BC3
                                {
                                    const unsigned blk = (fmt_code == 0x0cu) ? 8u : 16u;
                                    const unsigned coff = (fmt_code == 0x0cu) ? 0u : 8u;
                                    const unsigned bx_n = (std::max)(1u, (tw + 3u) / 4u);
                                    const unsigned by_n = (std::max)(1u, (th + 3u) / 4u);
                                    const uint32_t mip0_bytes = bx_n * by_n * blk;
                                    uint32_t guest_addr = 0;
                                    if (guest_memory->try_dma_address(offset, mip0_bytes, guest_addr) && readable(guest_addr, mip0_bytes))
                                    {
                                        const uint8_t* src = cpu.host(guest_addr);
                                        const unsigned sx = (std::max)(1u, bx_n / 8u);
                                        const unsigned sy = (std::max)(1u, by_n / 8u);
                                        for (unsigned by = 0; by < by_n; by += sy)
                                        {
                                            for (unsigned bx = 0; bx < bx_n; bx += sx)
                                            {
                                                const size_t boff = (size_t(by) * bx_n + bx) * blk + coff;
                                                uint16_t c0 = 0, c1 = 0;
                                                std::memcpy(&c0, src + boff, 2);
                                                std::memcpy(&c1, src + boff + 2, 2);
                                                const auto a0 = rgb565_lin(c0);
                                                const auto a1 = rgb565_lin(c1);
                                                sr += 0.5 * (a0[0] + a1[0]);
                                                sg += 0.5 * (a0[1] + a1[1]);
                                                sb += 0.5 * (a0[2] + a1[2]);
                                                ++samples;
                                            }
                                        }
                                    }
                                }
                                else if (fmt_code == 0x06u || fmt_code == 0x07u || fmt_code == 0x12u || fmt_code == 0x1eu) // 32-bit BGRA
                                {
                                    const uint32_t mip0_bytes = tw * th * 4u;
                                    uint32_t guest_addr = 0;
                                    if (guest_memory->try_dma_address(offset, mip0_bytes, guest_addr) && readable(guest_addr, mip0_bytes))
                                    {
                                        const uint8_t* src = cpu.host(guest_addr);
                                        const unsigned total_px = tw * th;
                                        const unsigned step = (std::max)(1u, total_px / 64u);
                                        for (unsigned pi = 0; pi < total_px; pi += step)
                                        {
                                            const uint8_t* p = src + size_t(pi) * 4u;
                                            sr += srgb_lin(float(p[2]) * (1.0f / 255.0f));
                                            sg += srgb_lin(float(p[1]) * (1.0f / 255.0f));
                                            sb += srgb_lin(float(p[0]) * (1.0f / 255.0f));
                                            ++samples;
                                        }
                                    }
                                }
                                else if (fmt_code == 0x05u || fmt_code == 0x11u) // 16-bit RGB565
                                {
                                    const uint32_t mip0_bytes = tw * th * 2u;
                                    uint32_t guest_addr = 0;
                                    if (guest_memory->try_dma_address(offset, mip0_bytes, guest_addr) && readable(guest_addr, mip0_bytes))
                                    {
                                        const uint8_t* src = cpu.host(guest_addr);
                                        const unsigned total_px = tw * th;
                                        const unsigned step = (std::max)(1u, total_px / 64u);
                                        for (unsigned pi = 0; pi < total_px; pi += step)
                                        {
                                            uint16_t v16 = 0;
                                            std::memcpy(&v16, src + size_t(pi) * 2u, 2);
                                            const auto a = rgb565_lin(v16);
                                            sr += a[0]; sg += a[1]; sb += a[2];
                                            ++samples;
                                        }
                                    }
                                }
                                if (samples > 0)
                                {
                                    const float inv_n = 1.0f / float(samples);
                                    tex_rgb = {
                                        std::clamp(float(sr) * inv_n, 0.02f, 0.95f),
                                        std::clamp(float(sg) * inv_n, 0.02f, 0.95f),
                                        std::clamp(float(sb) * inv_n, 0.02f, 0.95f)
                                    };
                                    got_tex = true;
                                }
                            }
                            resolved_tex_avg_rgb.emplace(tex_obj, tex_rgb);
                        }
                    }
                }
            }
        }
        const float r = std::clamp(got_tex ? (tex_rgb[0] * mr) : (mr * 0.45f), 0.02f, 0.95f);
        const float g = std::clamp(got_tex ? (tex_rgb[1] * mg) : (mg * 0.45f), 0.02f, 0.95f);
        const float b = std::clamp(got_tex ? (tex_rgb[2] * mb) : (mb * 0.45f), 0.02f, 0.95f);
        const uint32_t packed =
            uint32_t(r * 255.0f + 0.5f) |
            (uint32_t(g * 255.0f + 0.5f) << 8u) |
            (uint32_t(b * 255.0f + 0.5f) << 16u) |
            (uint32_t(em * 255.0f + 0.5f) << 24u);
        resolved_mat_rt_albedo.emplace(mat, packed);
        return packed;
    };

    const auto resolve_alpha_texture = [&](uint32_t mat) -> std::pair<SDL_GPUTexture*, SDL_GPUSampler*>
    {
        if (!readable(mat + 0xa0u, 4u)) return {nullptr, nullptr};
        const uint32_t tex_wrapper = cpu.rd32(mat + 0xa0u);
        if (!tex_wrapper || !readable(tex_wrapper, 0x3cu)) return {nullptr, nullptr};
        const bool mipmapped = (cpu.rd8(tex_wrapper + 12u) & 3u) == 1u;
        const uint32_t handle_off = mipmapped ? 0x114u : 0x38u;
        if (!readable(tex_wrapper, handle_off + 4u)) return {nullptr, nullptr};
        const uint32_t tex_obj = cpu.rd32(tex_wrapper + handle_off);
        if (!tex_obj || !readable(tex_obj, 20u)) return {nullptr, nullptr};
        const uint32_t flags = cpu.rd32(mat + 0x94u);
        const uint32_t wrap_u = (flags & 4u) ? 2u : (flags & 1u) ? 3u : 1u;
        const uint32_t wrap_v = ((flags >> 1) & 4u) ? 2u : ((flags >> 1) & 1u) ? 3u : 1u;
        const uint64_t cache_key = (uint64_t(tex_obj) << 16) | (uint64_t(wrap_u) << 4) | uint64_t(wrap_v);
        if (const auto it = resolved_alpha_tex.find(cache_key); it != resolved_alpha_tex.end())
            return it->second;
        const uint32_t offset = cpu.rd32(tex_obj + 4u);
        const uint32_t format = cpu.rd32(tex_obj + 12u);
        const uint32_t extent = cpu.rd32(tex_obj + 16u);
        const unsigned fmt_code = (format >> 8) & 255u;
        const bool cube = ((format >> 2) & 1u) != 0u;
        const bool volume = ((format >> 4) & 15u) == 3u;
        const bool pitched = (fmt_code == 0x11u || fmt_code == 0x12u || fmt_code == 0x1eu);
        if (!offset || cube || volume || fmt_code == 0u || (pitched && !extent))
        {
            resolved_alpha_tex.emplace(cache_key, std::pair<SDL_GPUTexture*, SDL_GPUSampler*>{nullptr, nullptr});
            return {nullptr, nullptr};
        }
        uint32_t tex_probe = 0;
        if (!guest_memory->try_dma_address(offset, 16u, tex_probe))
        {
            resolved_alpha_tex.emplace(cache_key, std::pair<SDL_GPUTexture*, SDL_GPUSampler*>{nullptr, nullptr});
            return {nullptr, nullptr};
        }
        TextureUnit unit{};
        unit.offset = offset;
        unit.format = format;
        unit.filter = 0x01012000u; // linear, non-mipmapped (safe level 0)
        unit.address_mode = wrap_u | (wrap_v << 8) | (1u << 16);
        if (extent)
        {
            unit.width = (extent & 4095u) + 1u;
            unit.height = ((extent >> 12) & 4095u) + 1u;
            unit.pitch = ((extent >> 24) + 1u) << 6;
        }
        SDL_GPUTexture* gpu_tex = nullptr;
        SDL_GPUSampler* gpu_smp = nullptr;
        try
        {
            gpu_tex = upload_guest_texture(cpu, unit);
            if (gpu_tex)
            {
                const std::array<uint32_t, 3> key{unit.address_mode, unit.filter, 0u};
                auto& cached = texture_samplers.try_emplace(key, nullptr).first->second;
                if (!cached)
                {
                    constexpr SDL_GPUSamplerAddressMode addressing[]{
                        SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
                        SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT,
                        SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE};
                    SDL_GPUSamplerCreateInfo sdesc{};
                    sdesc.min_filter = SDL_GPU_FILTER_LINEAR;
                    sdesc.mag_filter = SDL_GPU_FILTER_LINEAR;
                    sdesc.address_mode_u = addressing[(wrap_u >= 1u && wrap_u <= 3u) ? (wrap_u - 1u) : 0u];
                    sdesc.address_mode_v = addressing[(wrap_v >= 1u && wrap_v <= 3u) ? (wrap_v - 1u) : 0u];
                    sdesc.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
                    cached = SDL_CreateGPUSampler(device, &sdesc);
                }
                gpu_smp = cached;
            }
        }
        catch (...)
        {
            gpu_tex = nullptr;
            gpu_smp = nullptr;
        }
        resolved_alpha_tex.emplace(cache_key, std::pair<SDL_GPUTexture*, SDL_GPUSampler*>{gpu_tex, gpu_smp});
        return {gpu_tex, gpu_smp};
    };

    const auto mark_model_baked = [&](uint32_t model_idx)
    {
        if (model_idx >= 0x8000u) return;
        const uint32_t slot_addr = 0x55d8f8u + model_idx * 8u;
        if (!readable(slot_addr, 8u)) return;
        if ((cpu.rd8(slot_addr + 4u) & 7u) != 2u) return;
        const uint32_t model_ptr = cpu.rd32(slot_addr);
        if (!model_ptr || !readable(model_ptr, 0x2cu)) return;
        const int32_t mat_count = static_cast<int32_t>(cpu.rd32(model_ptr + 0x24u));
        const uint32_t mat_array = cpu.rd32(model_ptr + 0x28u);
        if (mat_count <= 0 || mat_count > 512 || !mat_array || !readable(mat_array, uint32_t(mat_count) * 0xe8u)) return;
        for (int32_t mi = 0; mi < mat_count; ++mi)
            course_shadow_cache.baked_materials.insert(mat_array + uint32_t(mi) * 0xe8u);
    };

    const auto emit_model = [&](uint32_t model_idx, float tx, float ty, float tz, float cy, float sy, bool record_baked_mats, bool force_tree) -> bool
    {
        if (model_idx >= 0x8000u) return false;
        const uint32_t slot_addr = 0x55d8f8u + model_idx * 8u;
        if (!readable(slot_addr, 8u)) return false;
        if ((cpu.rd8(slot_addr + 4u) & 7u) != 2u) return false;
        const uint32_t model_ptr = cpu.rd32(slot_addr);
        if (!model_ptr || !readable(model_ptr, 0x2cu)) return false;
        const int32_t mat_count = static_cast<int32_t>(cpu.rd32(model_ptr + 0x24u));
        const uint32_t mat_array = cpu.rd32(model_ptr + 0x28u);
        if (mat_count <= 0 || mat_count > 512 || !mat_array || !readable(mat_array, uint32_t(mat_count) * 0xe8u)) return false;

        bool model_emitted_any = false;

        for (int32_t mi = 0; mi < mat_count; ++mi)
        {
            const uint32_t mat = mat_array + uint32_t(mi) * 0xe8u;
            const uint32_t mat_flags = cpu.rd32(mat + 4u);
            const uint32_t tex_key = (cpu.rd32(mat + 0x8cu) > 0u) ? cpu.rd32(mat + 0x90u) : 0u;
            // Skip additive pass (0x400000) and additive DSTBLEND (0x0800 -> D3DBLEND_ONE).
            if (mat_flags & 0x400000u) continue;
            if ((mat_flags & 0x7800u) == 0x0800u) continue;
            // Skip original baked ground shadow decals and effect.afs particles/flares.
            if (sgt::host::original_shadow_texture_key(tex_key))
            {
                if (record_baked_mats) course_shadow_cache.baked_materials.insert(mat);
                continue;
            }
            if (tex_key && (tex_key >> 20) == 0x2fu) continue;
            // Sorted-pass materials (0x40) carry translucent glass, decals, fences, and foliage.
            // On general course geometry, require both Z-write (0x8000) and explicit alpha-test (0x10000)
            // so translucent windows/overlays never cast solid shadows (matching the live caster filter);
            // on dedicated tree lists (force_tree), bake all textured non-additive foliage materials.
            const bool sorted_alpha = (mat_flags & 0x40u) != 0u;
            const bool zwrite_enabled = (mat_flags & 0x8000u) != 0u;
            const bool explicit_alpha_test = (mat_flags & 0x10000u) != 0u;
            if (sorted_alpha && (!zwrite_enabled || !explicit_alpha_test) && !force_tree) continue;
            const bool alpha_tested = explicit_alpha_test || sorted_alpha;
            SDL_GPUTexture* alpha_tex = nullptr;
            SDL_GPUSampler* alpha_smp = nullptr;
            if (alpha_tested)
            {
                auto pair = resolve_alpha_texture(mat);
                alpha_tex = pair.first;
                alpha_smp = pair.second;
                if (!alpha_tex || !alpha_smp) continue;
            }

            const int32_t mesh_count = static_cast<int32_t>(cpu.rd32(mat + 0x78u));
            const uint32_t mesh_array = cpu.rd32(mat + 0x7cu);
            if (mesh_count <= 0 || mesh_count > 256 || !mesh_array || !readable(mesh_array, uint32_t(mesh_count) * 0x48u)) continue;
            const uint32_t mat_rt_albedo = resolve_mat_rt_albedo(mat);
            const auto& inferred = unlit_material(tex_key, sorted_alpha).inferred;
            const auto& pbr = inferred.material;
            const uint32_t packed_material = inferred.confidence && pbr.surface != sgt::host::PbrSurface::Unknown
                ? sgt::host::pack_rt_material(pbr.roughness, pbr.metallic)
                : sgt::host::pack_rt_material();

            bool emitted_any = false;

            for (int32_t ji = 0; ji < mesh_count; ++ji)
            {
                const uint32_t m = mesh_array + uint32_t(ji) * 0x48u;
                if (cpu.rd32(m + 8u) == 0u) continue;
                const uint32_t mflags = cpu.rd32(m);
                const uint32_t topo_sel = mflags & 3u;
                const uint32_t prim_count = cpu.rd32(m + 0x34u);
                if (prim_count == 0u || prim_count > 65536u) continue;
                const uint32_t index_count = (topo_sel == 2u) ? (prim_count * 3u) : (prim_count + 2u);
                const bool alternate = (cpu.rd32(m + 0x14u) == UINT32_MAX);
                const uint32_t vb_obj = cpu.rd32(m + (alternate ? 0x38u : 0x20u));
                const uint32_t ib_obj = cpu.rd32(m + (alternate ? 0x3cu : 0x24u));
                const uint32_t stride = cpu.rd32(m + 0x2cu);
                if (!vb_obj || !ib_obj || stride < 12u || stride > 256u || !readable(vb_obj, 8u) || !readable(ib_obj, 8u)) continue;

                const uint32_t vb_off = cpu.rd32(vb_obj + 4u);
                const uint32_t ib_base = cpu.rd32(ib_obj + 4u);
                const uint32_t idx_start = alternate ? 0u : cpu.rd32(m + 0x18u);
                const uint64_t ib_addr64 = uint64_t(ib_base) + uint64_t(idx_start) * 2u;
                const uint32_t ib_bytes = index_count * 2u;
                if (ib_addr64 < 0x10000ull || ib_addr64 + ib_bytes > 0xf0000000ull) continue;
                const uint32_t ib_guest = uint32_t(ib_addr64);
                if (ib_guest >= 0x80000000u && ib_guest < 0x84000000u)
                {
                    uint32_t ib_checked = 0;
                    if (!guest_memory->try_dma_address(ib_guest - 0x80000000u, ib_bytes, ib_checked)) continue;
                }
                const auto* idx_src = reinterpret_cast<const uint16_t*>(cpu.host(ib_guest));

                uint32_t min_v = UINT32_MAX;
                uint32_t max_v = 0;
                for (uint32_t k = 0; k < index_count; ++k)
                {
                    if (idx_src[k] < min_v) min_v = idx_src[k];
                    if (idx_src[k] > max_v) max_v = idx_src[k];
                }
                if (min_v > max_v) continue;

                const uint8_t* vb_span_src = nullptr;
                const uint64_t span_off = uint64_t(min_v) * stride;
                const uint64_t span_bytes64 = uint64_t(max_v - min_v + 1u) * stride;
                if (span_bytes64 > (64u << 20)) continue;
                const uint32_t span_bytes = uint32_t(span_bytes64);
                const bool vb_is_virtual = vb_off >= 0x80000000u;
                if (vb_is_virtual)
                {
                    const uint64_t vb_addr64 = uint64_t(vb_off) + span_off;
                    if (vb_addr64 >= 0xf0000000ull || vb_addr64 + span_bytes > 0xf0000000ull) continue;
                    const uint32_t vb_guest = uint32_t(vb_addr64);
                    if (vb_guest < 0x84000000u)
                    {
                        uint32_t vb_checked = 0;
                        if (!guest_memory->try_dma_address(vb_guest - 0x80000000u, span_bytes, vb_checked)) continue;
                    }
                    vb_span_src = cpu.host(vb_guest);
                }
                else
                {
                    const uint64_t span_phys64 = uint64_t(vb_off) + span_off;
                    if (span_phys64 + span_bytes > (64u << 20)) continue;
                    uint32_t vb_guest = 0;
                    if (guest_memory->try_dma_address(uint32_t(span_phys64), span_bytes, vb_guest) &&
                        readable(vb_guest, span_bytes))
                    {
                        vb_span_src = cpu.host(vb_guest);
                    }
                }

                std::array<uint8_t, 256> paged_vert{};
                const auto fetch_vertex = [&](uint16_t vi) -> const uint8_t*
                {
                    if (vb_span_src) return vb_span_src + size_t(vi - min_v) * stride;
                    if (vb_is_virtual) return nullptr;
                    const uint64_t v_phys64 = uint64_t(vb_off) + uint64_t(vi) * stride;
                    if (v_phys64 + stride > (64u << 20)) return nullptr;
                    uint32_t v_guest = 0;
                    uint32_t rem = 0;
                    if (!guest_memory->try_dma_address(uint32_t(v_phys64), 1u, v_guest, &rem)) return nullptr;
                    if (rem >= stride) return readable(v_guest, stride) ? cpu.host(v_guest) : nullptr;
                    if (!readable(v_guest, rem)) return nullptr;
                    std::memcpy(paged_vert.data(), cpu.host(v_guest), rem);
                    uint32_t v_guest2 = 0;
                    const uint32_t tail = stride - rem;
                    if (!guest_memory->try_dma_address(uint32_t(v_phys64) + rem, tail, v_guest2) ||
                        !readable(v_guest2, tail)) return nullptr;
                    std::memcpy(paged_vert.data() + rem, cpu.host(v_guest2), tail);
                    return paged_vert.data();
                };

                uint32_t uv_off = 0;
                if (alpha_tested)
                {
                    const uint32_t fvf_sel = mflags & 0x380u;
                    if (fvf_sel == 0x080u) uv_off = 32u;
                    else if (fvf_sel == 0x100u) uv_off = 20u;
                    else if (fvf_sel == 0x180u || fvf_sel == 0x200u) uv_off = (stride >= 32u) ? 24u : (stride - 8u);
                    else uv_off = (stride >= 32u) ? 24u : (stride - 8u);
                    if (uv_off + 8u > stride) continue;
                }

                // Remap referenced vertices densely into the unified world-space VB and bin triangles into 64m XZ tiles.
                std::vector<uint32_t> remap(max_v + 1u, UINT32_MAX);
                std::vector<uint32_t> rt_remap(max_v + 1u, UINT32_MAX);
                const auto emit_tri = [&](uint16_t i0, uint16_t i1, uint16_t i2)
                {
                    if (i0 == i1 || i1 == i2 || i2 == i0) return;
                    const uint16_t tri[3]{i0, i1, i2};
                    uint32_t mapped_tri[3]{};
                    uint32_t rt_tri[3]{};
                    float tri_x[3]{}, tri_y[3]{}, tri_z[3]{};
                    for (int ti = 0; ti < 3; ++ti)
                    {
                        const uint16_t vi = tri[ti];
                        uint32_t& mapped = remap[vi];
                        if (mapped == UINT32_MAX)
                        {
                            const auto* vp = fetch_vertex(vi);
                            if (!vp) return;
                            float lx, ly, lz;
                            std::memcpy(&lx, vp + 0, 4);
                            std::memcpy(&ly, vp + 4, 4);
                            std::memcpy(&lz, vp + 8, 4);
                            const float wx = lx * cy + lz * sy + tx;
                            const float wy = ly + ty;
                            const float wz = -lx * sy + lz * cy + tz;
                            if (alpha_tested)
                            {
                                float u, v;
                                std::memcpy(&u, vp + uv_off, 4);
                                std::memcpy(&v, vp + uv_off + 4, 4);
                                mapped = uint32_t(alpha_verts.size());
                                alpha_verts.push_back({wx, wy, wz, u, v});
                            }
                            else
                            {
                                mapped = uint32_t(opaque_verts.size());
                                opaque_verts.push_back({wx, wy, wz});
                            }
                            rt_remap[vi] = uint32_t(rt_mesh.positions.size());
                            rt_mesh.positions.push_back({wx, wy, wz});
                        }
                        mapped_tri[ti] = mapped;
                        rt_tri[ti] = rt_remap[vi];
                        if (alpha_tested)
                        {
                            const auto& v = alpha_verts[mapped];
                            tri_x[ti] = v.x; tri_y[ti] = v.y; tri_z[ti] = v.z;
                        }
                        else
                        {
                            const auto& v = opaque_verts[mapped];
                            tri_x[ti] = v.x; tri_y[ti] = v.y; tri_z[ti] = v.z;
                        }
                    }
                    // Keep each static triangle's world normal and material with its DXR primitive.
                    {
                        const float e1x = tri_x[1] - tri_x[0], e1y = tri_y[1] - tri_y[0], e1z = tri_z[1] - tri_z[0];
                        const float e2x = tri_x[2] - tri_x[0], e2y = tri_y[2] - tri_y[0], e2z = tri_z[2] - tri_z[0];
                        float nx = e1y * e2z - e1z * e2y;
                        float ny = e1z * e2x - e1x * e2z;
                        float nz = e1x * e2y - e1y * e2x;
                        const float nlen = std::sqrt(nx * nx + ny * ny + nz * nz);
                        if (nlen > 1e-6f)
                        {
                            const float inv_n = 1.0f / nlen;
                            rt_mesh.indices.push_back(rt_tri[0]);
                            rt_mesh.indices.push_back(rt_tri[1]);
                            rt_mesh.indices.push_back(rt_tri[2]);
                            rt_mesh.tri_attrs.push_back({nx * inv_n, ny * inv_n, nz * inv_n, mat_rt_albedo, packed_material});
                        }
                    }
                    const int tile_x = int(std::floor(((tri_x[0] + tri_x[1] + tri_x[2]) * (1.f / 3.f)) * inv_shadow_tile));
                    const int tile_z = int(std::floor(((tri_z[0] + tri_z[1] + tri_z[2]) * (1.f / 3.f)) * inv_shadow_tile));
                    ShadowBucket& bucket = alpha_tested
                        ? alpha_buckets[AlphaBucketKey{alpha_tex, alpha_smp, tile_x, tile_z}]
                        : opaque_buckets[std::pair<int, int>{tile_x, tile_z}];
                    for (int ti = 0; ti < 3; ++ti)
                    {
                        bucket.indices.push_back(mapped_tri[ti]);
                        if (tri_x[ti] < bucket.wmin[0]) bucket.wmin[0] = tri_x[ti];
                        if (tri_x[ti] > bucket.wmax[0]) bucket.wmax[0] = tri_x[ti];
                        if (tri_y[ti] < bucket.wmin[1]) bucket.wmin[1] = tri_y[ti];
                        if (tri_y[ti] > bucket.wmax[1]) bucket.wmax[1] = tri_y[ti];
                        if (tri_z[ti] < bucket.wmin[2]) bucket.wmin[2] = tri_z[ti];
                        if (tri_z[ti] > bucket.wmax[2]) bucket.wmax[2] = tri_z[ti];
                    }
                    emitted_any = true;
                    model_emitted_any = true;
                };

                if (topo_sel == 2u) // D3DPT_TRIANGLELIST
                {
                    for (uint32_t t = 0; t < prim_count; ++t)
                        emit_tri(idx_src[t * 3u], idx_src[t * 3u + 1u], idx_src[t * 3u + 2u]);
                }
                else if (topo_sel == 0u) // D3DPT_TRIANGLESTRIP
                {
                    for (uint32_t t = 0; t < prim_count; ++t)
                    {
                        if (t & 1u) emit_tri(idx_src[t + 1u], idx_src[t], idx_src[t + 2u]);
                        else emit_tri(idx_src[t], idx_src[t + 1u], idx_src[t + 2u]);
                    }
                }
                else // D3DPT_TRIANGLEFAN
                {
                    for (uint32_t t = 0; t < prim_count; ++t)
                        emit_tri(idx_src[0], idx_src[t + 1u], idx_src[t + 2u]);
                }
            }

            if (emitted_any && record_baked_mats)
                course_shadow_cache.baked_materials.insert(mat);
        }

        return model_emitted_any;
    };

    // 1. All static world-space course models across every PVS sector / range list.
    for (uint32_t idx : static_model_indices)
        emit_model(idx, 0.f, 0.f, 0.f, 1.f, 0.f, true, false);

    // 2. Static course instances (Draw_course_static_instances at course_desc + 0x14).
    if (course_desc && readable(course_desc, 0x20u))
    {
        const uint32_t inst_ptr = cpu.rd32(course_desc + 0x14u);
        if (inst_ptr && readable(inst_ptr, 20u))
        {
            for (uint32_t k = 0; k < 4096u; ++k)
            {
                const uint32_t rec = inst_ptr + k * 20u;
                if (!readable(rec, 20u)) break;
                const uint16_t midx = cpu.rd16(rec);
                if (midx == 0xffffu) break;
                const uint16_t yaw = cpu.rd16(rec + 2u);
                const float angle = float(yaw) * yaw_scale;
                const float tx = cpu.rdf32(rec + 8u);
                const float ty = cpu.rdf32(rec + 12u);
                const float tz = cpu.rdf32(rec + 16u);
                emit_model(midx, tx, ty, tz, std::cos(angle), std::sin(angle), true, false);
            }
        }
        // 3. Static 3D trees / foliage (FUN_0002cca0 list 2 at course_desc + 0x1c).
        //    0x2cca0 draws both midx (3D tree) and midx + 1 (camera-facing billboard proxy);
        //    mark midx + 1 baked as well so the proxy never emits a second popping billboard shadow.
        const uint32_t tree3d_ptr = cpu.rd32(course_desc + 0x1cu);
        if (tree3d_ptr && readable(tree3d_ptr, 16u))
        {
            for (uint32_t k = 0; k < 4096u; ++k)
            {
                const uint32_t rec = tree3d_ptr + k * 16u;
                if (!readable(rec, 16u)) break;
                const uint16_t midx = cpu.rd16(rec + 12u);
                if (midx == 0xffffu) break;
                const uint16_t yaw = cpu.rd16(rec + 14u);
                const float angle = float(yaw) * yaw_scale;
                const float tx = cpu.rdf32(rec + 0u);
                const float ty = cpu.rdf32(rec + 4u);
                const float tz = cpu.rdf32(rec + 8u);
                if (emit_model(midx, tx, ty, tz, std::cos(angle), std::sin(angle), true, true))
                {
                    mark_model_baked(uint32_t(midx) + 1u);
                }
                else
                {
                    emit_model(uint32_t(midx) + 1u, tx, ty, tz, 1.f, 0.f, true, true);
                    emit_model(uint32_t(midx) + 1u, tx, ty, tz, 0.f, 1.f, false, true);
                }
            }
        }
        // 4. Billboard trees/props (FUN_0002cca0 list 1 at course_desc + 0x18):
        //    bake two perpendicular cross-planes (0 deg and 90 deg) so shadows never spin with camera yaw.
        const uint32_t bb_ptr = cpu.rd32(course_desc + 0x18u);
        if (bb_ptr && readable(bb_ptr, 16u))
        {
            for (uint32_t k = 0; k < 4096u; ++k)
            {
                const uint32_t rec = bb_ptr + k * 16u;
                if (!readable(rec, 16u)) break;
                const int32_t midx = static_cast<int32_t>(cpu.rd32(rec + 12u));
                if (midx < 0) break;
                const float tx = cpu.rdf32(rec + 0u);
                const float ty = cpu.rdf32(rec + 4u);
                const float tz = cpu.rdf32(rec + 8u);
                emit_model(uint32_t(midx), tx, ty, tz, 1.f, 0.f, true, true);
                emit_model(uint32_t(midx), tx, ty, tz, 0.f, 1.f, false, true);
            }
        }
    }

    for (auto& [tile, bucket] : opaque_buckets)
    {
        if (bucket.indices.empty()) continue;
        const uint32_t first = uint32_t(opaque_indices.size());
        opaque_indices.insert(opaque_indices.end(), bucket.indices.begin(), bucket.indices.end());
        course_shadow_cache.opaque_chunks.push_back({
            first, uint32_t(bucket.indices.size()), bucket.wmin, bucket.wmax, false, nullptr, nullptr});
    }
    for (auto& [key, bucket] : alpha_buckets)
    {
        if (bucket.indices.empty()) continue;
        const uint32_t first = uint32_t(alpha_indices.size());
        alpha_indices.insert(alpha_indices.end(), bucket.indices.begin(), bucket.indices.end());
        course_shadow_cache.alpha_chunks.push_back({
            first, uint32_t(bucket.indices.size()), bucket.wmin, bucket.wmax, true, key.tex, key.smp});
    }

    const auto upload_buf = [&](const void* data, uint32_t bytes, SDL_GPUBufferUsageFlags usage) -> SDL_GPUBuffer*
    {
        if (!bytes) return nullptr;
        SDL_GPUBufferCreateInfo bci{usage, bytes, 0};
        auto* buf = SDL_CreateGPUBuffer(device, &bci);
        if (!buf) throw std::runtime_error(SDL_GetError());
        SDL_GPUTransferBufferCreateInfo tci{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, bytes, 0};
        auto* xfer = SDL_CreateGPUTransferBuffer(device, &tci);
        if (!xfer) { SDL_ReleaseGPUBuffer(device, buf); throw std::runtime_error(SDL_GetError()); }
        void* mapped = SDL_MapGPUTransferBuffer(device, xfer, false);
        std::memcpy(mapped, data, bytes);
        SDL_UnmapGPUTransferBuffer(device, xfer);
        auto* cmd = draw_commands();
        auto* cp = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTransferBufferLocation src{xfer, 0};
        SDL_GPUBufferRegion dst{buf, 0, bytes};
        SDL_UploadToGPUBuffer(cp, &src, &dst, false);
        SDL_EndGPUCopyPass(cp);
        SDL_ReleaseGPUTransferBuffer(device, xfer);
        return buf;
    };

    if (!opaque_verts.empty() && !opaque_indices.empty())
    {
        course_shadow_cache.opaque_vb = upload_buf(opaque_verts.data(), uint32_t(opaque_verts.size() * sizeof(OpaqueVert)), SDL_GPU_BUFFERUSAGE_VERTEX);
        course_shadow_cache.opaque_ib = upload_buf(opaque_indices.data(), uint32_t(opaque_indices.size() * sizeof(uint32_t)), SDL_GPU_BUFFERUSAGE_INDEX);
    }
    if (!alpha_verts.empty() && !alpha_indices.empty())
    {
        course_shadow_cache.alpha_vb = upload_buf(alpha_verts.data(), uint32_t(alpha_verts.size() * sizeof(AlphaVert)), SDL_GPU_BUFFERUSAGE_VERTEX);
        course_shadow_cache.alpha_ib = upload_buf(alpha_indices.data(), uint32_t(alpha_indices.size() * sizeof(uint32_t)), SDL_GPU_BUFFERUSAGE_INDEX);
    }
    course_shadow_cache.course_id = course_id;
    course_shadow_cache.course_desc = course_desc;
    course_shadow_cache.night_flag = night_flag;
    course_shadow_cache.fingerprint = fp;
    course_shadow_cache.pvs_range_array = range_array;
    course_shadow_cache.pvs_grid = pvs_grid;
    course_shadow_cache.pvs_lists = pvs_lists;
    course_shadow_cache.sample_slots = sampled_slots;
    course_shadow_cache.sample_count = sampled_count;
    course_shadow_cache.rt_mesh = std::move(rt_mesh);
    course_shadow_cache.rt_revision = ++rtgi_course_revision_seq;
    course_shadow_cache.rt_mesh.revision = course_shadow_cache.rt_revision;
    course_shadow_cache.rebuild_baked_material_table();
    course_shadow_cache.valid = (course_shadow_cache.opaque_vb != nullptr || course_shadow_cache.alpha_vb != nullptr);
}

SDL_GPUSampler* XboxGraphics::ensure_shadow_compare_sampler()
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
    return shadow_compare_sampler;
}

void XboxGraphics::render_shadow_maps(SDL_GPUTexture* source, const SceneDepth& depth_info, bool parked, bool csm_only)
{
    frame_shadows = {};
    if (!use_shadows && !csm_only) return;

    // Lazy-create shadow depth textures and comparison sampler once so contact_apply
    // always binds valid comparison-enabled shadow samplers even when a pass is skipped.
    if (!sun_shadow_atlas)
        sun_shadow_atlas = create_shadow_depth_texture(device, sun_cascade_size * sun_atlas_cols, sun_cascade_size * sun_atlas_rows);
    if (!player_shadow_map)
        player_shadow_map = create_shadow_depth_texture(device, player_shadow_size, player_shadow_size);
    ensure_shadow_compare_sampler();
    const bool has_local_point = !csm_only && stage_lighting.valid && stage_lighting.local_light_count > 0;
    const bool has_dir_light = depth_info.key_light[3] > 0.f;
    const bool use_course_cache = !parked && course_shadow_cache.valid && course_renderer_entered;
    if (csm_only && !use_course_cache) return;
    if ((!use_course_cache && (shadow_casters_target != source || shadow_casters.empty())) ||
        !current_camera.valid || !current_camera.projection[0] || !current_camera.projection[5] ||
        !current_camera.projection[11] || (!has_dir_light && !has_local_point))
        return;

    const auto& inv = current_inv_view;
    const std::array<float, 16> eye_to_world_col{
        inv[0], inv[4], inv[8],  inv[12],
        inv[1], inv[5], inv[9],  inv[13],
        inv[2], inv[6], inv[10], inv[14],
        inv[3], inv[7], inv[11], inv[15]};
    const auto cross3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) -> std::array<float, 3>
    {
        return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    };
    const auto dot3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b)
    {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    const auto mul4x4 = [](const std::array<float, 16>& a, const std::array<float, 16>& b)
    {
        std::array<float, 16> out{};
        for (unsigned r = 0; r < 4; ++r)
            for (unsigned c = 0; c < 4; ++c)
                out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] +
                                 a[r * 4 + 2] * b[2 * 4 + c] + a[r * 4 + 3] * b[3 * 4 + c];
        return out;
    };
    const auto caster_valid = [&](const ShadowCasterDraw& d)
    {
        if (!d.vb || !d.count) return false;
        if (d.static_generation && d.static_generation != static_cache_generation) return false;
        if (d.vb_generation && d.vb_generation != mesh_generation) return false;
        if (d.indexed && !d.ib) return false;
        if (d.indexed && d.ib_generation && d.ib_generation != strip_index_generation) return false;
        return true;
    };
    const auto submit_caster = [&](SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, size_t first,
                                   const std::array<float, 16>& eye_to_clip, SDL_GPUGraphicsPipeline*& bound_pipe,
                                   SDL_GPUBuffer*& bound_vb, uint32_t& bound_vb_off, SDL_GPUBuffer*& bound_ib,
                                   uint32_t count = 1)
    {
        const auto& d = shadow_casters[first];
        const bool use_alpha = d.alpha_tested && d.alpha_texture && d.alpha_sampler;
        auto* pipe = shadow_depth_pipeline(d.vb_stride, d.uv_offset, d.strip, use_alpha);
        if (pipe != bound_pipe)
        {
            SDL_BindGPUGraphicsPipeline(pass, pipe);
            bound_pipe = pipe;
        }
        if (d.vb != bound_vb || d.vb_offset != bound_vb_off)
        {
            const SDL_GPUBufferBinding vb{d.vb, d.vb_offset};
            SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
            bound_vb = d.vb;
            bound_vb_off = d.vb_offset;
        }
        if (d.indexed && d.ib != bound_ib)
        {
            const SDL_GPUBufferBinding ib{d.ib, 0};
            SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_16BIT);
            bound_ib = d.ib;
        }
        const auto mvp = mul4x4(eye_to_clip, d.model_view);
        SDL_PushGPUVertexUniformData(cmd, 0, mvp.data(), sizeof(mvp));
        if (use_alpha)
        {
            const SDL_GPUTextureSamplerBinding smp{d.alpha_texture, d.alpha_sampler};
            SDL_BindGPUFragmentSamplers(pass, 0, &smp, 1);
            const std::array<float, 4> alpha_params{d.alpha_ref, float(d.alpha_compare), 0.f, 0.f};
            SDL_PushGPUFragmentUniformData(cmd, 0, alpha_params.data(), sizeof(alpha_params));
        }
        if (count > 1)
            SDL_DrawGPUIndexedPrimitivesIndirect(pass, shadow_arguments, uint32_t(first * sizeof(SDL_GPUIndexedIndirectDrawCommand)), count);
        else if (d.indexed) SDL_DrawGPUIndexedPrimitives(pass, d.count, 1, d.first_index, d.first_vertex, 0);
        else SDL_DrawGPUPrimitives(pass, d.count, 1, uint32_t(d.first_vertex), 0);
    };

    // Precompute world-space AABBs once per caster so directional cascades, parked prop
    // height filtering, and 6-face point-light frustum culling all share exact bounds.
    struct CasterWorldInfo
    {
        bool valid = false;
        bool bounded = false;
        std::array<float, 3> wmin{FLT_MAX, FLT_MAX, FLT_MAX};
        std::array<float, 3> wmax{-FLT_MAX, -FLT_MAX, -FLT_MAX};
        std::array<float, 3> center{0.f, 0.f, 0.f};
        float radius = 0.f;
        std::array<std::array<float, 3>, 8> corners{};
    };
    static thread_local std::vector<CasterWorldInfo> world_info;
    world_info.clear();
    world_info.resize(shadow_casters.size());
    std::array<float, 3> car_wmin{FLT_MAX, FLT_MAX, FLT_MAX}, car_wmax{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool has_car_bounds = false;
    for (size_t i = 0; i < shadow_casters.size(); ++i)
    {
        const auto& d = shadow_casters[i];
        if (!caster_valid(d)) continue;
        auto& wi = world_info[i];
        wi.valid = true;
        if (!d.has_bounds) continue;
        const auto obj_to_world = mul4x4(eye_to_world_col, d.model_view);
        for (unsigned c = 0; c < 8u; ++c)
        {
            const float lx = (c & 1u) ? d.local_max[0] : d.local_min[0];
            const float ly = (c & 2u) ? d.local_max[1] : d.local_min[1];
            const float lz = (c & 4u) ? d.local_max[2] : d.local_min[2];
            const std::array<float, 3> w{
                obj_to_world[0] * lx + obj_to_world[1] * ly + obj_to_world[2] * lz + obj_to_world[3],
                obj_to_world[4] * lx + obj_to_world[5] * ly + obj_to_world[6] * lz + obj_to_world[7],
                obj_to_world[8] * lx + obj_to_world[9] * ly + obj_to_world[10] * lz + obj_to_world[11]};
            wi.corners[c] = w;
            for (int k = 0; k < 3; ++k)
            {
                if (w[k] < wi.wmin[k]) wi.wmin[k] = w[k];
                if (w[k] > wi.wmax[k]) wi.wmax[k] = w[k];
                if (d.is_player_car)
                {
                    if (w[k] < car_wmin[k]) car_wmin[k] = w[k];
                    if (w[k] > car_wmax[k]) car_wmax[k] = w[k];
                    has_car_bounds = true;
                }
            }
        }
        wi.center = {(wi.wmin[0] + wi.wmax[0]) * 0.5f, (wi.wmin[1] + wi.wmax[1]) * 0.5f, (wi.wmin[2] + wi.wmax[2]) * 0.5f};
        const float hx = (wi.wmax[0] - wi.wmin[0]) * 0.5f;
        const float hy = (wi.wmax[1] - wi.wmin[1]) * 0.5f;
        const float hz = (wi.wmax[2] - wi.wmin[2]) * 0.5f;
        // Skip giant fogged sky/cloud dome meshes that escape the !fog_enabled sky filter.
        if (!d.is_player_car && !parked && (hx > 300.f || hz > 300.f))
        {
            wi.valid = false;
            continue;
        }
        wi.radius = std::sqrt(hx * hx + hy * hy + hz * hz);
        wi.bounded = true;
    }

    auto* cmd = draw_commands();
    frame_shadows.sun_forward = {0.f, -1.f, 0.f, parked ? 40.f : 460.f};

    // Build orthonormal directional light basis directly from world-space stage sun when available
    // so camera rotation never introduces world -> eye -> world round-trip basis drift.
    bool dir_basis_valid = false;
    std::array<float, 3> sun_r{1.f, 0.f, 0.f}, sun_u{0.f, 0.f, 1.f}, sun_fwd{0.f, -1.f, 0.f};
    if (has_dir_light)
    {
        float tx = 0.f, ty = 0.f, tz = 0.f;
        if (stage_lighting.valid && (stage_lighting.sun_world_dir[0] != 0.f || stage_lighting.sun_world_dir[1] != 0.f || stage_lighting.sun_world_dir[2] != 0.f))
        {
            tx = stage_lighting.sun_world_dir[0];
            ty = stage_lighting.sun_world_dir[1];
            tz = stage_lighting.sun_world_dir[2];
        }
        else
        {
            const auto& kl = depth_info.key_light;
            tx = kl[0] * inv[0] + kl[1] * inv[4] + kl[2] * inv[8];
            ty = kl[0] * inv[1] + kl[1] * inv[5] + kl[2] * inv[9];
            tz = kl[0] * inv[2] + kl[1] * inv[6] + kl[2] * inv[10];
        }
        float tlen = std::sqrt(tx * tx + ty * ty + tz * tz);
        if (tlen > 1e-5f && std::isfinite(tlen))
        {
            tx /= tlen; ty /= tlen; tz /= tlen;
            if (ty < 0.12f)
            {
                ty = 0.12f;
                tlen = std::sqrt(tx * tx + ty * ty + tz * tz);
                tx /= tlen; ty /= tlen; tz /= tlen;
            }
            sun_fwd = {-tx, -ty, -tz};
            const std::array<float, 3> up_ref = std::abs(sun_fwd[1]) > 0.96f ? std::array<float, 3>{0.f, 0.f, 1.f} : std::array<float, 3>{0.f, 1.f, 0.f};
            sun_r = cross3(up_ref, sun_fwd);
            const float rlen = std::sqrt(dot3(sun_r, sun_r));
            if (rlen > 1e-5f)
            {
                sun_r[0] /= rlen; sun_r[1] /= rlen; sun_r[2] /= rlen;
                sun_u = cross3(sun_fwd, sun_r);
                dir_basis_valid = true;
            }
        }
    }

    if (dir_basis_valid)
    {
        frame_shadows.sun_right = {sun_r[0], sun_r[1], sun_r[2], 1.f / float(sun_cascade_size)};
        frame_shadows.sun_up = {sun_u[0], sun_u[1], sun_u[2], 0.00465f};
        frame_shadows.sun_forward = {sun_fwd[0], sun_fwd[1], sun_fwd[2], parked ? 40.f : 460.f};

        const auto build_world_to_light_clip = [&](const std::array<float, 3>& origin, float inv_half, float z_near, float inv_z)
        {
            const double ox = origin[0], oy = origin[1], oz = origin[2];
            const double or_ = ox * sun_r[0] + oy * sun_r[1] + oz * sun_r[2];
            const double ou_ = ox * sun_u[0] + oy * sun_u[1] + oz * sun_u[2];
            const double of_ = ox * sun_fwd[0] + oy * sun_fwd[1] + oz * sun_fwd[2];
            return std::array<float, 16>{
                sun_r[0] * inv_half,   sun_r[1] * inv_half,   sun_r[2] * inv_half,   float(-or_ * double(inv_half)),
                sun_u[0] * inv_half,   sun_u[1] * inv_half,   sun_u[2] * inv_half,   float(-ou_ * double(inv_half)),
                sun_fwd[0] * inv_z,    sun_fwd[1] * inv_z,    sun_fwd[2] * inv_z,    float((-of_ - double(z_near)) * double(inv_z)),
                0.f,                   0.f,                   0.f,                   1.f};
        };
        const auto build_light_clip = [&](const std::array<float, 3>& origin, float inv_half, float z_near, float inv_z)
        {
            return mul4x4(build_world_to_light_clip(origin, inv_half, z_near, inv_z), eye_to_world_col);
        };

        // 1. Dedicated tightly-fitted 4096x4096 player car shadow map (race player car or parked showroom/garage car).
        float pmin[3]{FLT_MAX, FLT_MAX, FLT_MAX};
        float pmax[3]{-FLT_MAX, -FLT_MAX, -FLT_MAX};
        unsigned player_caster_count = 0;
        for (size_t i = 0; i < shadow_casters.size(); ++i)
        {
            const auto& d = shadow_casters[i];
            const auto& wi = world_info[i];
            if (!d.is_player_car || !wi.valid) continue;
            ++player_caster_count;
            if (!wi.bounded) continue;
            for (unsigned c = 0; c < 8u; ++c)
            {
                const float proj[3]{dot3(wi.corners[c], sun_r), dot3(wi.corners[c], sun_u), dot3(wi.corners[c], sun_fwd)};
                for (int k = 0; k < 3; ++k)
                {
                    if (proj[k] < pmin[k]) pmin[k] = proj[k];
                    if (proj[k] > pmax[k]) pmax[k] = proj[k];
                }
            }
        }

        if (!csm_only && player_caster_count > 0 && pmin[0] < pmax[0] && pmin[1] < pmax[1] && pmin[2] < pmax[2])
        {
            const float dx_car = has_car_bounds ? (car_wmax[0] - car_wmin[0]) : (pmax[0] - pmin[0]);
            const float dy_car = has_car_bounds ? (car_wmax[1] - car_wmin[1]) : (pmax[1] - pmin[1]);
            const float dz_car = has_car_bounds ? (car_wmax[2] - car_wmin[2]) : (pmax[2] - pmin[2]);
            const float r_exact = (std::max)(
                0.5f * std::sqrt(dx_car * dx_car + dy_car * dy_car + dz_car * dz_car),
                0.5f * (std::max)(pmax[0] - pmin[0], pmax[1] - pmin[1])) + 0.75f;
            if (r_exact > 0.2f && r_exact < 25.f && std::isfinite(r_exact))
            {
                if (stable_player_radius <= 0.f || r_exact > stable_player_radius || r_exact < stable_player_radius * 0.72f)
                    stable_player_radius = std::ceil((r_exact * 1.10f) * 4.f) * 0.25f;
                const float half_extent = stable_player_radius;
                const double d_texel = (2.0 * double(half_extent)) / double(player_shadow_size);
                const double d_cx = std::floor((0.5 * (double(pmin[0]) + double(pmax[0]))) / d_texel) * d_texel;
                const double d_cy = std::floor((0.5 * (double(pmin[1]) + double(pmax[1]))) / d_texel) * d_texel;
                const double d_cz = std::floor(0.5 * (double(pmin[2]) + double(pmax[2])));
                const std::array<float, 3> origin{
                    float(sun_r[0] * d_cx + sun_u[0] * d_cy + sun_fwd[0] * d_cz),
                    float(sun_r[1] * d_cx + sun_u[1] * d_cy + sun_fwd[1] * d_cz),
                    float(sun_r[2] * d_cx + sun_u[2] * d_cy + sun_fwd[2] * d_cz)};
                const float z_near = (pmin[2] - float(d_cz)) - 2.0f;
                const float z_far = (pmax[2] - float(d_cz)) + (parked ? 12.f : 40.f);
                const float inv_half = 1.f / half_extent;
                const float inv_z = 1.f / (std::max)(z_far - z_near, 1.f);
                const auto eye_to_clip = build_light_clip(origin, inv_half, z_near, inv_z);

                SDL_GPUDepthStencilTargetInfo depth_target_info{};
                depth_target_info.texture = player_shadow_map;
                depth_target_info.clear_depth = 1.f;
                depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
                depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
                depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                depth_target_info.cycle = false;
                auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
                if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }
                const SDL_GPUViewport vp{0, 0, float(player_shadow_size), float(player_shadow_size), 0, 1};
                const SDL_Rect sc{0, 0, int(player_shadow_size), int(player_shadow_size)};
                SDL_SetGPUViewport(pass, &vp);
                SDL_SetGPUScissor(pass, &sc);
                SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
                SDL_GPUBuffer* bound_vb = nullptr;
                SDL_GPUBuffer* bound_ib = nullptr;
                uint32_t bound_vb_off = UINT32_MAX;
                for (size_t i = 0; i < shadow_casters.size(); ++i)
                    if (shadow_casters[i].is_player_car && world_info[i].valid)
                        submit_caster(cmd, pass, i, eye_to_clip, bound_pipe, bound_vb, bound_vb_off, bound_ib);
                SDL_EndGPURenderPass(pass);

                frame_shadows.has_player = true;
                frame_shadows.player_origin = {origin[0], origin[1], origin[2], inv_half};
                frame_shadows.player_depth_range = {z_near, inv_z, 1.f / float(player_shadow_size), 1.f};
            }
        }

        // 2. World directional shadow atlas:
        //    - Outdoor races: 4-cascade 4096x4096 CSM (2x2 8192x8192 atlas) across all casters.
        //    - Indoor parked scenes (Garage / Showroom): tight 4096x4096 Cascade 0 for
        //      non-ceiling room props, railings, toolboxes, workbenches, and second cars.
        if (!parked)
        {
            const auto& m = current_camera.projection;
            const float focal_x = std::abs(m[0] / m[11]);
            const float focal_y = std::abs(m[5] / m[11]);
            const float off_x = m[8] / m[11];
            const float off_y = m[9] / m[11];
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            static constexpr float split_near[sun_cascade_count]{0.1f, 16.f, 52.f, 155.f};
            static constexpr float split_far[sun_cascade_count]{20.f, 62.f, 175.f, 460.f};
            static constexpr float radius_step[sun_cascade_count]{1.f, 2.f, 5.f, 10.f};
            const float k2 = (1.f / (focal_x * focal_x)) + (1.f / (focal_y * focal_y));

            struct CascadePlan
            {
                std::array<float, 3> origin{};
                float cx = 0, cy = 0, radius = 0;
                std::array<float, 16> eye_to_clip{};
                std::array<float, 16> world_to_clip{};
            } plans[sun_cascade_count]{};

            for (unsigned c = 0; c < sun_cascade_count; ++c)
            {
                // Compute rotation-invariant minimum enclosing sphere strictly in view space.
                const float zn = split_near[c];
                const float zf = split_far[c];
                const float zc = (std::min)(zf, 0.5f * (zf + zn) * (1.f + k2));
                const float ec_x = (-off_x * zc / focal_x) * sx;
                const float ec_y = (-off_y * zc / focal_y) * sy;
                const float ec_z = zc * sz;
                float max_r2 = 0.f;
                for (int zi = 0; zi < 2; ++zi)
                {
                    const float z = zi ? zf : zn;
                    for (int yi = 0; yi < 2; ++yi)
                    {
                        const float ny = yi ? 1.f : -1.f;
                        for (int xi = 0; xi < 2; ++xi)
                        {
                            const float nx = xi ? 1.f : -1.f;
                            const float ex = ((nx - off_x) * z / focal_x) * sx;
                            const float ey = ((ny - off_y) * z / focal_y) * sy;
                            const float ez = z * sz;
                            const float dx = ex - ec_x, dy = ey - ec_y, dz = ez - ec_z;
                            const float r2 = dx * dx + dy * dy + dz * dz;
                            if (r2 > max_r2) max_r2 = r2;
                        }
                    }
                }
                const float r_exact = std::sqrt(max_r2);
                const float step = radius_step[c];
                if (stable_cascade_radius[c] <= 0.f || r_exact > stable_cascade_radius[c] || r_exact < stable_cascade_radius[c] * 0.72f)
                    stable_cascade_radius[c] = std::ceil((r_exact * 1.08f) / step) * step;
                const float radius = stable_cascade_radius[c];

                const std::array<double, 3> center{
                    double(ec_x) * inv[0] + double(ec_y) * inv[4] + double(ec_z) * inv[8]  + double(inv[12]),
                    double(ec_x) * inv[1] + double(ec_y) * inv[5] + double(ec_z) * inv[9]  + double(inv[13]),
                    double(ec_x) * inv[2] + double(ec_y) * inv[6] + double(ec_z) * inv[10] + double(inv[14])};
                const double d_texel = (2.0 * double(radius)) / double(sun_cascade_size);
                const double dot_r = center[0] * sun_r[0] + center[1] * sun_r[1] + center[2] * sun_r[2];
                const double dot_u = center[0] * sun_u[0] + center[1] * sun_u[1] + center[2] * sun_u[2];
                const double dot_f = center[0] * sun_fwd[0] + center[1] * sun_fwd[1] + center[2] * sun_fwd[2];
                const double d_cx = std::floor(dot_r / d_texel) * d_texel;
                const double d_cy = std::floor(dot_u / d_texel) * d_texel;
                const double d_cz = std::floor(dot_f);
                const std::array<float, 3> origin{
                    float(sun_r[0] * d_cx + sun_u[0] * d_cy + sun_fwd[0] * d_cz),
                    float(sun_r[1] * d_cx + sun_u[1] * d_cy + sun_fwd[1] * d_cz),
                    float(sun_r[2] * d_cx + sun_u[2] * d_cy + sun_fwd[2] * d_cz)};
                const float z_near = -(std::max)(radius * 4.0f, 450.f);
                const float z_far = (std::max)(radius * 3.0f, 250.f);
                const float inv_half = 1.f / radius;
                const float inv_z = 1.f / (z_far - z_near);
                const auto w2c = build_world_to_light_clip(origin, inv_half, z_near, inv_z);
                plans[c] = {origin, float(d_cx), float(d_cy), radius, mul4x4(w2c, eye_to_world_col), w2c};
                frame_shadows.sun_origins[c] = {origin[0], origin[1], origin[2], inv_half};
                frame_shadows.sun_depth_ranges[c] = {z_near, inv_z, split_near[c], split_far[c]};
            }

            const auto can_batch = [](const ShadowCasterDraw& a, const ShadowCasterDraw& b)
            {
                if (!a.indexed || !b.indexed || a.vb != b.vb || a.vb_offset != b.vb_offset ||
                    a.vb_stride != b.vb_stride || a.uv_offset != b.uv_offset || a.ib != b.ib ||
                    a.strip != b.strip || a.alpha_tested != b.alpha_tested) return false;
                if (a.alpha_tested && (a.alpha_texture != b.alpha_texture || a.alpha_sampler != b.alpha_sampler ||
                    a.alpha_ref != b.alpha_ref || a.alpha_compare != b.alpha_compare)) return false;
                return std::memcmp(a.model_view.data(), b.model_view.data(), sizeof(a.model_view)) == 0;
            };
            struct CasterCull { float min_x, max_x, min_y, max_y; bool bounded, valid, joins_previous; };
            static thread_local std::vector<CasterCull> culls;
            culls.clear();
            culls.resize(shadow_casters.size());
            const bool allow_batches = !csm_only && shadow_casters.size() <= max_draws_per_submission;
            bool has_batches = false;
            for (size_t i = 0; i < shadow_casters.size(); ++i)
            {
                const auto& d = shadow_casters[i];
                const auto& wi = world_info[i];
                if (!wi.valid || (frame_shadows.has_player && d.is_player_car)) continue;
                auto& cu = culls[i];
                cu.valid = true;
                cu.joins_previous = allow_batches && i && culls[i - 1].valid && can_batch(shadow_casters[i - 1], d);
                has_batches |= cu.joins_previous;
                if (!wi.bounded) continue;
                float x0 = FLT_MAX, x1 = -FLT_MAX, y0 = FLT_MAX, y1 = -FLT_MAX;
                for (unsigned corner = 0; corner < 8u; ++corner)
                {
                    const float px = dot3(wi.corners[corner], sun_r), py = dot3(wi.corners[corner], sun_u);
                    if (px < x0) x0 = px; if (px > x1) x1 = px;
                    if (py < y0) y0 = py; if (py > y1) y1 = py;
                }
                cu.min_x = x0; cu.max_x = x1;
                cu.min_y = y0; cu.max_y = y1;
                cu.bounded = true;
            }

            // Each cascade uses the same index ranges. Split a batch whenever its
            // depth state changes or the cascade culls an intervening part.
            if (has_batches)
            {
                using Command = SDL_GPUIndexedIndirectDrawCommand;
                if (!shadow_arguments)
                    create_draw_stream(shadow_arguments, shadow_argument_upload, SDL_GPU_BUFFERUSAGE_INDIRECT,
                                       max_draws_per_submission * sizeof(Command));
                auto* commands = static_cast<Command*>(map_draw_stream(shadow_arguments, shadow_argument_upload, true));
                for (size_t i = 0; i < shadow_casters.size(); ++i)
                {
                    const auto& d = shadow_casters[i];
                    commands[i] = {d.count, 1, d.first_index, d.first_vertex, 0};
                }
                finish_draw_stream(shadow_arguments, shadow_argument_upload, 0, uint32_t(shadow_casters.size() * sizeof(Command)), true);
            }

            SDL_GPUDepthStencilTargetInfo depth_target_info{};
            depth_target_info.texture = sun_shadow_atlas;
            depth_target_info.clear_depth = 1.f;
            depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
            depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
            depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
            depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
            depth_target_info.cycle = false;
            auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
            if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }
            SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
            SDL_GPUBuffer* bound_vb = nullptr;
            SDL_GPUBuffer* bound_ib = nullptr;
            uint32_t bound_vb_off = UINT32_MAX;
            const auto chunk_overlaps = [&](const CourseShadowChunk& ch, const CascadePlan& plan) -> bool
            {
                const float cx_box = 0.5f * (ch.wmin[0] + ch.wmax[0]);
                const float cy_box = 0.5f * (ch.wmin[1] + ch.wmax[1]);
                const float cz_box = 0.5f * (ch.wmin[2] + ch.wmax[2]);
                const float ex = 0.5f * (ch.wmax[0] - ch.wmin[0]);
                const float ey = 0.5f * (ch.wmax[1] - ch.wmin[1]);
                const float ez = 0.5f * (ch.wmax[2] - ch.wmin[2]);
                const float pr = cx_box * sun_r[0] + cy_box * sun_r[1] + cz_box * sun_r[2];
                const float er = ex * std::abs(sun_r[0]) + ey * std::abs(sun_r[1]) + ez * std::abs(sun_r[2]);
                if (pr + er < plan.cx - plan.radius || pr - er > plan.cx + plan.radius) return false;
                const float pu = cx_box * sun_u[0] + cy_box * sun_u[1] + cz_box * sun_u[2];
                const float eu = ex * std::abs(sun_u[0]) + ey * std::abs(sun_u[1]) + ez * std::abs(sun_u[2]);
                if (pu + eu < plan.cy - plan.radius || pu - eu > plan.cy + plan.radius) return false;
                return true;
            };

            for (unsigned c = 0; c < sun_cascade_count; ++c)
            {
                const auto& plan = plans[c];
                const unsigned col = c & 1u;
                const unsigned row = c >> 1u;
                const SDL_GPUViewport vp{float(col * sun_cascade_size), float(row * sun_cascade_size), float(sun_cascade_size), float(sun_cascade_size), 0, 1};
                const SDL_Rect sc{int(col * sun_cascade_size), int(row * sun_cascade_size), int(sun_cascade_size), int(sun_cascade_size)};
                SDL_SetGPUViewport(pass, &vp);
                SDL_SetGPUScissor(pass, &sc);

                // Static camera-independent course shadow cache: immune to main-camera frustum and PVS culling.
                if (use_course_cache)
                {
                    if (course_shadow_cache.opaque_vb && course_shadow_cache.opaque_ib && !course_shadow_cache.opaque_chunks.empty())
                    {
                        auto* pipe = shadow_depth_pipeline(12u, 0u, false, false);
                        if (pipe != bound_pipe) { SDL_BindGPUGraphicsPipeline(pass, pipe); bound_pipe = pipe; }
                        const SDL_GPUBufferBinding vb{course_shadow_cache.opaque_vb, 0};
                        const SDL_GPUBufferBinding ib{course_shadow_cache.opaque_ib, 0};
                        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                        SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                        SDL_PushGPUVertexUniformData(cmd, 0, plan.world_to_clip.data(), sizeof(plan.world_to_clip));
                        // Coalesce consecutive overlapping opaque chunks with contiguous index ranges into fewer draw calls.
                        uint32_t run_first = 0, run_count = 0;
                        for (const auto& ch : course_shadow_cache.opaque_chunks)
                        {
                            if (!chunk_overlaps(ch, plan)) continue;
                            if (run_count && ch.first_index == run_first + run_count)
                            {
                                run_count += ch.index_count;
                            }
                            else
                            {
                                if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                                run_first = ch.first_index;
                                run_count = ch.index_count;
                            }
                        }
                        if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                        bound_vb = nullptr; bound_vb_off = UINT32_MAX; bound_ib = nullptr;
                    }
                    if (c < 3u && course_shadow_cache.alpha_vb && course_shadow_cache.alpha_ib && !course_shadow_cache.alpha_chunks.empty())
                    {
                        auto* pipe = shadow_depth_pipeline(20u, 12u, false, true);
                        if (pipe != bound_pipe) { SDL_BindGPUGraphicsPipeline(pass, pipe); bound_pipe = pipe; }
                        const SDL_GPUBufferBinding vb{course_shadow_cache.alpha_vb, 0};
                        const SDL_GPUBufferBinding ib{course_shadow_cache.alpha_ib, 0};
                        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                        SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                        SDL_PushGPUVertexUniformData(cmd, 0, plan.world_to_clip.data(), sizeof(plan.world_to_clip));
                        const std::array<float, 4> alpha_params{0.35f, float(SDL_GPU_COMPAREOP_GREATER_OR_EQUAL), 0.f, 0.f};
                        SDL_PushGPUFragmentUniformData(cmd, 0, alpha_params.data(), sizeof(alpha_params));
                        SDL_GPUTexture* bound_tex = nullptr;
                        SDL_GPUSampler* bound_smp = nullptr;
                        // Skip tiny sub-texel alpha foliage/sign fragments in distant cascades (52..175m)
                        // and coalesce consecutive same-texture contiguous index ranges.
                        const float min_alpha_extent = (c <= 1u) ? 0.f : 1.5f;
                        uint32_t run_first = 0, run_count = 0;
                        for (const auto& ch : course_shadow_cache.alpha_chunks)
                        {
                            if (!ch.alpha_texture || !ch.alpha_sampler) continue;
                            if (min_alpha_extent > 0.f)
                            {
                                const float max_ext = (std::max)({ch.wmax[0] - ch.wmin[0], ch.wmax[1] - ch.wmin[1], ch.wmax[2] - ch.wmin[2]});
                                if (max_ext < min_alpha_extent) continue;
                            }
                            if (!chunk_overlaps(ch, plan)) continue;
                            if (ch.alpha_texture != bound_tex || ch.alpha_sampler != bound_smp)
                            {
                                if (run_count)
                                {
                                    SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                                    run_count = 0;
                                }
                                const SDL_GPUTextureSamplerBinding smp{ch.alpha_texture, ch.alpha_sampler};
                                SDL_BindGPUFragmentSamplers(pass, 0, &smp, 1);
                                bound_tex = ch.alpha_texture;
                                bound_smp = ch.alpha_sampler;
                                run_first = ch.first_index;
                                run_count = ch.index_count;
                            }
                            else if (run_count && ch.first_index == run_first + run_count)
                            {
                                run_count += ch.index_count;
                            }
                            else
                            {
                                if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                                run_first = ch.first_index;
                                run_count = ch.index_count;
                            }
                        }
                        if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                        bound_vb = nullptr; bound_vb_off = UINT32_MAX; bound_ib = nullptr;
                    }
                }

                if (!csm_only)
                {
                    const auto visible = [&](const CasterCull& cu)
                    {
                        if (!cu.valid) return false;
                        return !cu.bounded || !(cu.max_x < plan.cx - plan.radius || cu.min_x > plan.cx + plan.radius ||
                                                cu.max_y < plan.cy - plan.radius || cu.min_y > plan.cy + plan.radius);
                    };
                    for (size_t i = 0; i < culls.size(); ++i)
                    {
                        if (!visible(culls[i])) continue;
                        const size_t first = i;
                        while (i + 1 < culls.size() && culls[i + 1].joins_previous && visible(culls[i + 1])) ++i;
                        submit_caster(cmd, pass, first, plan.eye_to_clip, bound_pipe, bound_vb, bound_vb_off, bound_ib,
                                      uint32_t(i - first + 1));
                    }
                }
            }
            SDL_EndGPURenderPass(pass);
            frame_shadows.has_csm = true;
        }
        else
        {
            // Parked / indoor scenes: cast directional shadows from low room props
            // (railings, signs, workbenches, tool cabinets, second cars) while skipping
            // ceiling/roof meshes above ceiling_cutoff so indoor rooms stay illuminated.
            const float ceiling_cutoff = has_car_bounds ? (car_wmax[1] + 0.85f) : 2.25f;
            const std::array<float, 3> center = has_car_bounds
                ? std::array<float, 3>{(car_wmin[0] + car_wmax[0]) * 0.5f, (car_wmin[1] + car_wmax[1]) * 0.5f, (car_wmin[2] + car_wmax[2]) * 0.5f}
                : std::array<float, 3>{0.f, 0.7f, 0.f};
            unsigned prop_casters = 0;
            for (size_t i = 0; i < shadow_casters.size(); ++i)
            {
                const auto& d = shadow_casters[i];
                const auto& wi = world_info[i];
                if (!wi.valid || (frame_shadows.has_player && d.is_player_car)) continue;
                if (wi.bounded && (wi.wmax[1] > ceiling_cutoff || (wi.wmax[1] - wi.wmin[1]) < 0.08f)) continue;
                if (!wi.bounded && !d.is_car) continue;
                ++prop_casters;
            }
            if (prop_casters > 0)
            {
                constexpr float radius = 9.0f;
                const float texel = (2.f * radius) / float(sun_cascade_size);
                const float cx = std::floor(dot3(center, sun_r) / texel) * texel;
                const float cy = std::floor(dot3(center, sun_u) / texel) * texel;
                const float cz = dot3(center, sun_fwd);
                const std::array<float, 3> origin{
                    sun_r[0] * cx + sun_u[0] * cy + sun_fwd[0] * cz,
                    sun_r[1] * cx + sun_u[1] * cy + sun_fwd[1] * cz,
                    sun_r[2] * cx + sun_u[2] * cy + sun_fwd[2] * cz};
                constexpr float z_near = -18.f;
                constexpr float z_far = 18.f;
                constexpr float inv_half = 1.f / radius;
                constexpr float inv_z = 1.f / (z_far - z_near);
                const auto eye_to_clip = build_light_clip(origin, inv_half, z_near, inv_z);

                SDL_GPUDepthStencilTargetInfo depth_target_info{};
                depth_target_info.texture = sun_shadow_atlas;
                depth_target_info.clear_depth = 1.f;
                depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
                depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
                depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                depth_target_info.cycle = false;
                auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
                if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }
                const SDL_GPUViewport vp{0, 0, float(sun_cascade_size), float(sun_cascade_size), 0, 1};
                const SDL_Rect sc{0, 0, int(sun_cascade_size), int(sun_cascade_size)};
                SDL_SetGPUViewport(pass, &vp);
                SDL_SetGPUScissor(pass, &sc);
                SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
                SDL_GPUBuffer* bound_vb = nullptr;
                SDL_GPUBuffer* bound_ib = nullptr;
                uint32_t bound_vb_off = UINT32_MAX;
                for (size_t i = 0; i < shadow_casters.size(); ++i)
                {
                    const auto& d = shadow_casters[i];
                    const auto& wi = world_info[i];
                    if (!wi.valid || (frame_shadows.has_player && d.is_player_car)) continue;
                    if (wi.bounded && (wi.wmax[1] > ceiling_cutoff || (wi.wmax[1] - wi.wmin[1]) < 0.08f)) continue;
                    if (!wi.bounded && !d.is_car) continue;
                    submit_caster(cmd, pass, i, eye_to_clip, bound_pipe, bound_vb, bound_vb_off, bound_ib);
                }
                SDL_EndGPURenderPass(pass);
                frame_shadows.has_csm = true;
                frame_shadows.sun_origins[0] = {origin[0], origin[1], origin[2], inv_half};
                frame_shadows.sun_depth_ranges[0] = {z_near, inv_z, 0.05f, 38.f};
                for (unsigned ci = 1; ci < sun_cascade_count; ++ci)
                {
                    frame_shadows.sun_origins[ci] = {0.f, 0.f, 0.f, 0.f};
                    frame_shadows.sun_depth_ranges[ci] = {0.f, 0.f, 1e6f, 0.f};
                }
            }
        }
    }

    // 3. 6-face omni-directional point-light shadow atlas (1536x1536 per face = 4608x3072)
    //    for local scene lights (e.g. Garage & Showroom overhead light at (0, 2.0, 0),
    //    Course 39 tunnel point light, etc.). Because the point light sits inside the room
    //    below the ceiling, ALL casters (car, wheels, railings, toolboxes, workbenches, walls)
    //    cast true 360-degree perspective shadows with zero ceiling self-occlusion.
    if (has_local_point)
    {
        const auto& pt = stage_lighting.local_lights[0];
        const auto& lp = pt.world_pos;
        const float z_near = 0.20f;
        const float z_far = parked ? std::clamp(pt.range, 6.f, 14.f) : std::clamp(pt.range, 8.f, 50.f);
        const float pt_ceiling_cutoff = has_car_bounds ? (car_wmax[1] + 0.95f) : 2.35f;
        const float a = z_far / (z_far - z_near);
        const float b = -(z_far * z_near) / (z_far - z_near);

        struct CubeFace
        {
            std::array<float, 3> right, up, fwd;
        };
        static constexpr CubeFace faces[6]{
            {{ 0.f, 0.f,-1.f}, {0.f, 1.f, 0.f}, { 1.f, 0.f, 0.f}}, // 0: +X
            {{ 0.f, 0.f, 1.f}, {0.f, 1.f, 0.f}, {-1.f, 0.f, 0.f}}, // 1: -X
            {{ 1.f, 0.f, 0.f}, {0.f, 0.f,-1.f}, { 0.f, 1.f, 0.f}}, // 2: +Y
            {{ 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}, { 0.f,-1.f, 0.f}}, // 3: -Y (downward onto car & floor)
            {{ 1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, { 0.f, 0.f, 1.f}}, // 4: +Z
            {{-1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, { 0.f, 0.f,-1.f}}, // 5: -Z
        };

        if (!point_shadow_atlas)
            point_shadow_atlas = create_shadow_depth_texture(device, point_shadow_size * point_atlas_cols, point_shadow_size * point_atlas_rows);

        SDL_GPUDepthStencilTargetInfo depth_target_info{};
        depth_target_info.texture = point_shadow_atlas;
        depth_target_info.clear_depth = 1.f;
        depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
        depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
        depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        depth_target_info.cycle = false;
        auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
        if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }

        SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
        SDL_GPUBuffer* bound_vb = nullptr;
        SDL_GPUBuffer* bound_ib = nullptr;
        uint32_t bound_vb_off = UINT32_MAX;

        for (unsigned f = 0; f < 6u; ++f)
        {
            const unsigned col = f % point_atlas_cols;
            const unsigned row = f / point_atlas_cols;
            const SDL_GPUViewport vp{float(col * point_shadow_size), float(row * point_shadow_size),
                                     float(point_shadow_size), float(point_shadow_size), 0.f, 1.f};
            const SDL_Rect sc{int(col * point_shadow_size), int(row * point_shadow_size),
                              int(point_shadow_size), int(point_shadow_size)};
            SDL_SetGPUViewport(pass, &vp);
            SDL_SetGPUScissor(pass, &sc);

            const auto& r = faces[f].right;
            const auto& u = faces[f].up;
            const auto& fwd = faces[f].fwd;
            const std::array<float, 16> world_to_clip{
                r[0],      r[1],      r[2],      -dot3(lp, r),
                u[0],      u[1],      u[2],      -dot3(lp, u),
                a * fwd[0], a * fwd[1], a * fwd[2], -a * dot3(lp, fwd) + b,
                fwd[0],    fwd[1],    fwd[2],    -dot3(lp, fwd)};
            const auto eye_to_clip = mul4x4(world_to_clip, eye_to_world_col);

            for (size_t i = 0; i < shadow_casters.size(); ++i)
            {
                const auto& d = shadow_casters[i];
                const auto& wi = world_info[i];
                if (!wi.valid) continue;
                if (parked && !d.is_car)
                {
                    if (!wi.bounded) continue;
                    if (wi.wmax[1] > pt_ceiling_cutoff || (wi.wmax[1] - wi.wmin[1]) < 0.08f) continue;
                }
                if (wi.bounded)
                {
                    const std::array<float, 3> delta{wi.center[0] - lp[0], wi.center[1] - lp[1], wi.center[2] - lp[2]};
                    const float dz = dot3(delta, fwd);
                    if (dz + wi.radius <= z_near || dz - wi.radius >= z_far) continue;
                    const float dx = std::abs(dot3(delta, r));
                    const float dy = std::abs(dot3(delta, u));
                    const float max_extent = (std::max)(dz, 0.f) + wi.radius * 1.45f;
                    if (dx - wi.radius > max_extent || dy - wi.radius > max_extent) continue;
                }
                submit_caster(cmd, pass, i, eye_to_clip, bound_pipe, bound_vb, bound_vb_off, bound_ib);
            }
        }
        SDL_EndGPURenderPass(pass);

        frame_shadows.has_point = true;
        frame_shadows.point_pos = {lp[0], lp[1], lp[2], z_far};
        // In indoor parked scenes (Garage/Showroom), give the overhead lamp a strong, realistic
        // direct-shadow share so it visibly casts a crisp grounded shadow beneath the car & props.
        const float pt_weight = parked ? std::clamp((std::max)(pt.weight * 1.35f, 0.38f), 0.38f, 0.92f)
                                       : std::clamp(pt.weight, 0.12f, 0.85f);
        frame_shadows.point_color = {pt.diffuse_linear[0], pt.diffuse_linear[1], pt.diffuse_linear[2], pt_weight};
        frame_shadows.point_atten = {pt.attenuation[0], pt.attenuation[1], pt.attenuation[2], 1.f / float(point_shadow_size)};
        // Physical light radius (0.14 m overhead fluorescent/fixture) drives PCSS penumbra softness:
        // razor-sharp where tires touch the floor, smoothly feathered further from occluders.
        const float dir_weight = dir_basis_valid ? std::clamp(depth_info.key_light[3], 0.f, 0.95f) : 0.f;
        frame_shadows.point_proj = {z_near, z_far, parked ? 0.14f : 0.20f, dir_weight};
    }
}

void XboxGraphics::sample_race_headlights(Cpu& cpu)
{
    sampled_headlights = {};
    if (!use_modern_headlights()) return;

    const uint32_t scene_id = cpu.rd32(0x51fc60);
    if (scene_id != 3u && scene_id != 4u && scene_id != 5u) return;

    const uint32_t course_id = stage_lighting.valid ? stage_lighting.course_id : cpu.rd32(0x5235cc);
    if (course_id >= 48u) return;

    // Combine original Xbox headlight activation (DAT_004e42f0 set by 0x11f6d0 / 0x5a7e0),
    // course lighting table spotlight/night state, and evening/dusk stage list.
    const bool game_lamps_on = cpu.rd8(0x4e42f0) != 0;
    const bool evening = sgt::evening_course(course_id);
    const bool night = stage_lighting.valid && (stage_lighting.is_night || stage_lighting.has_headlights);
    if (!game_lamps_on && !evening && !night) return;

    float beam_scale = 1.00f;
    if (!night && stage_lighting.valid)
    {
        const float sun = std::clamp(stage_lighting.sun_strength, 0.0f, 1.0f);
        beam_scale = std::clamp(0.48f - 0.30f * sun, 0.16f, 0.48f);
    }

    const auto dot3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    const auto cross3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) -> std::array<float, 3> {
        return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    };
    const auto norm3 = [&](const std::array<float, 3>& v, std::array<float, 3>& out) -> bool {
        const float len2 = dot3(v, v);
        if (!std::isfinite(len2) || len2 < 1e-6f) return false;
        const float inv = 1.0f / std::sqrt(len2);
        out = {v[0] * inv, v[1] * inv, v[2] * inv};
        return true;
    };

    const std::array<float, 3> cam_pos{current_inv_view[12], current_inv_view[13], current_inv_view[14]};
    uint32_t car_count = cpu.rd32(0x523274);
    if (car_count == 0u || car_count > 16u) car_count = 6u;

    struct Candidate
    {
        HeadlightSource lamp;
        float dist_sq = 0.0f;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(car_count);

    constexpr float dip_cos = 0.99966202f; // cos(0.026 rad, ~1.5 deg low-beam downward aim)
    constexpr float dip_sin = 0.02599707f; // sin(0.026 rad)

    // Car structs and model descriptors live in Xbox VirtualAlloc (0x10000000..0x30000000),
    // static XBE memory (<0x04000000), or contiguous physical memory (0x80000000..0x84000000).
    const auto valid_race_ptr = [](uint32_t addr, uint32_t size) -> bool {
        if (addr < 0x10000u || addr + size <= addr) return false;
        const uint32_t end = addr + size;
        if (end <= 0x04000000u) return true;
        if (addr >= 0x10000000u && end <= 0x30000000u) return true;
        if (addr >= 0x80000000u && end <= 0x84000000u) return true;
        return false;
    };

    const bool time_attack = uses_time_attack_ghost(cpu);
    for (uint32_t slot = 0; slot < car_count; ++slot)
    {
        const uint32_t car_ptr = cpu.rd32(0x4e3f38u + slot * 4u);
        if (!valid_race_ptr(car_ptr, time_attack ? 0x894u : 0x440u)) continue;
        // 0x69ca0 identifies the ghost by this flag, independent of its slot.
        if (time_attack && cpu.rd32(car_ptr + 0x890) == 1) continue;

        std::array<float, 16> m{};
        bool finite_mat = true;
        for (unsigned k = 0; k < 16u; ++k)
        {
            m[k] = cpu.rdf32(car_ptr + 0x100u + k * 4u);
            if (!std::isfinite(m[k])) { finite_mat = false; break; }
        }
        if (!finite_mat) continue;

        std::array<float, 3> car_right{}, car_up{}, car_fwd{};
        if (!norm3({m[0], m[1], m[2]}, car_right) ||
            !norm3({m[4], m[5], m[6]}, car_up) ||
            !norm3({m[8], m[9], m[10]}, car_fwd))
            continue;

        const std::array<float, 3> car_pos{m[12], m[13], m[14]};
        const float dx = car_pos[0] - cam_pos[0];
        const float dy = car_pos[1] - cam_pos[1];
        const float dz = car_pos[2] - cam_pos[2];
        const float dist_sq = dx * dx + dy * dy + dz * dz;
        if (slot != 0u && dist_sq > 135.0f * 135.0f) continue;

        float local_y = 0.68f;
        float local_z = 2.05f;
        float half_sep = 0.58f;

        const uint32_t model_id = cpu.rd32(car_ptr + 0x60u);
        float model_height = 0.30f;
        const uint32_t model_info = cpu.rd32(car_ptr + 0x6cu);
        if (valid_race_ptr(model_info, 0x38u))
        {
            const float h = cpu.rdf32(model_info + 0x34u);
            if (std::isfinite(h) && h > -1.0f && h < 2.0f) model_height = h;
        }
        if (model_id < 175u)
        {
            const uint32_t lamp_ptr = cpu.rd32(0x405e48u + model_id * 4u);
            if (valid_race_ptr(lamp_ptr, 24u))
            {
                const float lx = cpu.rdf32(lamp_ptr + 0u);
                const float ly = cpu.rdf32(lamp_ptr + 4u);
                const float lz = cpu.rdf32(lamp_ptr + 8u);
                const float rx = cpu.rdf32(lamp_ptr + 12u);
                const float ry = cpu.rdf32(lamp_ptr + 16u);
                const float rz = cpu.rdf32(lamp_ptr + 20u);
                if (std::isfinite(lx) && std::isfinite(ly) && std::isfinite(lz) &&
                    std::isfinite(rx) && std::isfinite(ry) && std::isfinite(rz))
                {
                    local_y = std::clamp(0.5f * (ly + ry) * 0.1f + model_height, 0.42f, 1.15f);
                    local_z = std::clamp(0.5f * (lz + rz) * 0.1f + 0.14f, 1.20f, 2.80f);
                    half_sep = std::clamp(0.5f * std::abs(rx - lx) * 0.1f, 0.38f, 0.90f);
                }
            }
        }

        std::array<float, 3> beam_fwd{};
        if (!norm3({car_fwd[0] * dip_cos - car_up[0] * dip_sin,
                    car_fwd[1] * dip_cos - car_up[1] * dip_sin,
                    car_fwd[2] * dip_cos - car_up[2] * dip_sin}, beam_fwd))
            continue;

        std::array<float, 3> beam_right{};
        if (!norm3(cross3(car_up, beam_fwd), beam_right)) continue;
        if (dot3(beam_right, car_right) < 0.0f)
            beam_right = {-beam_right[0], -beam_right[1], -beam_right[2]};

        std::array<float, 3> beam_up{};
        if (!norm3(cross3(beam_fwd, beam_right), beam_up)) continue;
        if (dot3(beam_up, car_up) < 0.0f)
            beam_up = {-beam_up[0], -beam_up[1], -beam_up[2]};

        float intensity = 1.0f;
        const float tunnel_tint = cpu.rdf32(car_ptr + 0x42cu);
        if (std::isfinite(tunnel_tint) && tunnel_tint > 0.1f && tunnel_tint < 0.88f)
        {
            const float tunnel_factor = std::clamp((0.88f - tunnel_tint) / 0.38f, 0.0f, 1.0f);
            intensity = 1.0f + 0.28f * tunnel_factor;
        }

        HeadlightSource src{};
        src.car_slot = slot;
        src.eye = {
            car_pos[0] + car_up[0] * local_y + car_fwd[0] * local_z,
            car_pos[1] + car_up[1] * local_y + car_fwd[1] * local_z,
            car_pos[2] + car_up[2] * local_y + car_fwd[2] * local_z};
        src.forward = beam_fwd;
        src.right = beam_right;
        src.up = beam_up;
        src.half_sep = half_sep;
        src.intensity = intensity;
        candidates.push_back({src, dist_sq});
    }

    if (candidates.empty()) return;

    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if ((a.lamp.car_slot == 0u) != (b.lamp.car_slot == 0u)) return a.lamp.car_slot == 0u;
        return a.dist_sq < b.dist_sq;
    });

    const unsigned count = (std::min)(unsigned(candidates.size()), max_headlight_cars);
    sampled_headlights.active = true;
    sampled_headlights.beam_scale = beam_scale;
    sampled_headlights.count = count;
    for (unsigned i = 0; i < count; ++i)
        sampled_headlights.lamps[i] = candidates[i].lamp;
}

void XboxGraphics::render_headlight_shadow_maps(SDL_GPUTexture* source)
{
    frame_headlights = sampled_headlights;
    frame_headlights.has_shadows = false;

    ensure_shadow_compare_sampler();

    if (!use_shadows || !frame_headlights.active || frame_headlights.count == 0u ||
        shadow_casters_target != source || shadow_casters.empty() || !current_camera.valid)
        return;

    if (!headlight_shadow_atlas)
        headlight_shadow_atlas = create_shadow_depth_texture(device, headlight_shadow_size * headlight_atlas_cols, headlight_shadow_size * headlight_atlas_rows);

    const auto& inv = current_inv_view;
    const std::array<float, 16> eye_to_world_col{
        inv[0], inv[4], inv[8],  inv[12],
        inv[1], inv[5], inv[9],  inv[13],
        inv[2], inv[6], inv[10], inv[14],
        inv[3], inv[7], inv[11], inv[15]};

    const auto dot3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    const auto mul4x4 = [](const std::array<float, 16>& a, const std::array<float, 16>& b) {
        std::array<float, 16> out{};
        for (unsigned r = 0; r < 4; ++r)
            for (unsigned c = 0; c < 4; ++c)
                out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] +
                                 a[r * 4 + 2] * b[2 * 4 + c] + a[r * 4 + 3] * b[3 * 4 + c];
        return out;
    };
    const auto caster_valid = [&](const ShadowCasterDraw& d) {
        if (!d.vb || !d.count) return false;
        if (d.static_generation && d.static_generation != static_cache_generation) return false;
        if (d.vb_generation && d.vb_generation != mesh_generation) return false;
        if (d.indexed && !d.ib) return false;
        if (d.indexed && d.ib_generation && d.ib_generation != strip_index_generation) return false;
        return true;
    };

    struct CasterWorldBox
    {
        bool valid = false;
        bool bounded = false;
        std::array<std::array<float, 3>, 8> corners{};
    };
    std::vector<CasterWorldBox> boxes(shadow_casters.size());
    for (size_t i = 0; i < shadow_casters.size(); ++i)
    {
        const auto& d = shadow_casters[i];
        if (!caster_valid(d)) continue;
        boxes[i].valid = true;
        if (d.has_bounds)
        {
            const auto obj_to_world = mul4x4(eye_to_world_col, d.model_view);
            for (unsigned c = 0; c < 8u; ++c)
            {
                const float lx = (c & 1u) ? d.local_max[0] : d.local_min[0];
                const float ly = (c & 2u) ? d.local_max[1] : d.local_min[1];
                const float lz = (c & 4u) ? d.local_max[2] : d.local_min[2];
                boxes[i].corners[c] = {
                    obj_to_world[0] * lx + obj_to_world[1] * ly + obj_to_world[2] * lz + obj_to_world[3],
                    obj_to_world[4] * lx + obj_to_world[5] * ly + obj_to_world[6] * lz + obj_to_world[7],
                    obj_to_world[8] * lx + obj_to_world[9] * ly + obj_to_world[10] * lz + obj_to_world[11]};
            }
            boxes[i].bounded = true;
        }
    }

    constexpr float fx = 1.0f;
    constexpr float fy = 1.5f;
    constexpr float z_near = 0.25f;
    constexpr float z_far = 95.0f;
    constexpr float a = z_far / (z_far - z_near);
    constexpr float b = -(z_far * z_near) / (z_far - z_near);

    auto* cmd = draw_commands();
    SDL_GPUDepthStencilTargetInfo depth_target_info{};
    depth_target_info.texture = headlight_shadow_atlas;
    depth_target_info.clear_depth = 1.f;
    depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
    depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
    depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    depth_target_info.cycle = false;
    auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
    if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }

    SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
    SDL_GPUBuffer* bound_vb = nullptr;
    SDL_GPUBuffer* bound_ib = nullptr;
    uint32_t bound_vb_off = UINT32_MAX;

    for (unsigned l = 0; l < frame_headlights.count; ++l)
    {
        const auto& lamp = frame_headlights.lamps[l];
        const unsigned col = l % headlight_atlas_cols;
        const unsigned row = l / headlight_atlas_cols;
        const SDL_GPUViewport vp{
            float(col * headlight_shadow_size), float(row * headlight_shadow_size),
            float(headlight_shadow_size), float(headlight_shadow_size), 0.f, 1.f};
        const SDL_Rect sc{
            int(col * headlight_shadow_size), int(row * headlight_shadow_size),
            int(headlight_shadow_size), int(headlight_shadow_size)};
        SDL_SetGPUViewport(pass, &vp);
        SDL_SetGPUScissor(pass, &sc);

        const float er = dot3(lamp.eye, lamp.right);
        const float eu = dot3(lamp.eye, lamp.up);
        const float ef = dot3(lamp.eye, lamp.forward);
        const std::array<float, 16> world_to_clip{
            lamp.right[0] * fx,   lamp.right[1] * fx,   lamp.right[2] * fx,   -er * fx,
            lamp.up[0] * fy,      lamp.up[1] * fy,      lamp.up[2] * fy,      -eu * fy,
            lamp.forward[0] * a,  lamp.forward[1] * a,  lamp.forward[2] * a,  -ef * a + b,
            lamp.forward[0],      lamp.forward[1],      lamp.forward[2],      -ef};
        const auto eye_to_clip = mul4x4(world_to_clip, eye_to_world_col);

        if (course_shadow_cache.valid && course_renderer_entered)
        {
            const auto lamp_overlaps = [&](const CourseShadowChunk& ch) -> bool
            {
                const std::array<float, 3> c{
                    0.5f * (ch.wmin[0] + ch.wmax[0]) - lamp.eye[0],
                    0.5f * (ch.wmin[1] + ch.wmax[1]) - lamp.eye[1],
                    0.5f * (ch.wmin[2] + ch.wmax[2]) - lamp.eye[2]};
                const float ex = 0.5f * (ch.wmax[0] - ch.wmin[0]);
                const float ey = 0.5f * (ch.wmax[1] - ch.wmin[1]);
                const float ez = 0.5f * (ch.wmax[2] - ch.wmin[2]);
                const float lz = dot3(c, lamp.forward);
                const float rz = ex * std::abs(lamp.forward[0]) + ey * std::abs(lamp.forward[1]) + ez * std::abs(lamp.forward[2]);
                if (lz + rz < z_near || lz - rz > z_far) return false;
                const float max_z = (std::max)(lz + rz, z_near) + 0.5f;
                const float lx = dot3(c, lamp.right);
                const float rx = ex * std::abs(lamp.right[0]) + ey * std::abs(lamp.right[1]) + ez * std::abs(lamp.right[2]);
                if ((lx + rx) * fx < -max_z || (lx - rx) * fx > max_z) return false;
                const float ly = dot3(c, lamp.up);
                const float ry = ex * std::abs(lamp.up[0]) + ey * std::abs(lamp.up[1]) + ez * std::abs(lamp.up[2]);
                if ((ly + ry) * fy < -max_z || (ly - ry) * fy > max_z) return false;
                return true;
            };
            if (course_shadow_cache.opaque_vb && course_shadow_cache.opaque_ib && !course_shadow_cache.opaque_chunks.empty())
            {
                auto* pipe = shadow_depth_pipeline(12u, 0u, false, false);
                if (pipe != bound_pipe) { SDL_BindGPUGraphicsPipeline(pass, pipe); bound_pipe = pipe; }
                const SDL_GPUBufferBinding vb{course_shadow_cache.opaque_vb, 0};
                const SDL_GPUBufferBinding ib{course_shadow_cache.opaque_ib, 0};
                SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                SDL_PushGPUVertexUniformData(cmd, 0, world_to_clip.data(), sizeof(world_to_clip));
                uint32_t run_first = 0, run_count = 0;
                for (const auto& ch : course_shadow_cache.opaque_chunks)
                {
                    if (!lamp_overlaps(ch)) continue;
                    if (run_count && ch.first_index == run_first + run_count)
                    {
                        run_count += ch.index_count;
                    }
                    else
                    {
                        if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                        run_first = ch.first_index;
                        run_count = ch.index_count;
                    }
                }
                if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                bound_vb = nullptr; bound_vb_off = UINT32_MAX; bound_ib = nullptr;
            }
            if (course_shadow_cache.alpha_vb && course_shadow_cache.alpha_ib && !course_shadow_cache.alpha_chunks.empty())
            {
                auto* pipe = shadow_depth_pipeline(20u, 12u, false, true);
                if (pipe != bound_pipe) { SDL_BindGPUGraphicsPipeline(pass, pipe); bound_pipe = pipe; }
                const SDL_GPUBufferBinding vb{course_shadow_cache.alpha_vb, 0};
                const SDL_GPUBufferBinding ib{course_shadow_cache.alpha_ib, 0};
                SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                SDL_PushGPUVertexUniformData(cmd, 0, world_to_clip.data(), sizeof(world_to_clip));
                const std::array<float, 4> alpha_params{0.35f, float(SDL_GPU_COMPAREOP_GREATER_OR_EQUAL), 0.f, 0.f};
                SDL_PushGPUFragmentUniformData(cmd, 0, alpha_params.data(), sizeof(alpha_params));
                SDL_GPUTexture* bound_tex = nullptr;
                SDL_GPUSampler* bound_smp = nullptr;
                for (const auto& ch : course_shadow_cache.alpha_chunks)
                {
                    if (!ch.alpha_texture || !ch.alpha_sampler || !lamp_overlaps(ch)) continue;
                    if (ch.alpha_texture != bound_tex || ch.alpha_sampler != bound_smp)
                    {
                        const SDL_GPUTextureSamplerBinding smp{ch.alpha_texture, ch.alpha_sampler};
                        SDL_BindGPUFragmentSamplers(pass, 0, &smp, 1);
                        bound_tex = ch.alpha_texture;
                        bound_smp = ch.alpha_sampler;
                    }
                    SDL_DrawGPUIndexedPrimitives(pass, ch.index_count, 1, ch.first_index, 0, 0);
                }
                bound_vb = nullptr; bound_vb_off = UINT32_MAX; bound_ib = nullptr;
            }
        }

        for (size_t i = 0; i < shadow_casters.size(); ++i)
        {
            const auto& box = boxes[i];
            if (!box.valid) continue;
            const auto& d = shadow_casters[i];
            // Never let a car cast headlight shadows onto the road from its own body or wheels.
            if (d.is_car && d.car_owner == lamp.car_slot) continue;

            if (box.bounded)
            {
                float max_z = -FLT_MAX, min_z = FLT_MAX;
                bool all_left = true, all_right = true, all_bottom = true, all_top = true;
                for (unsigned c = 0; c < 8u; ++c)
                {
                    const auto& p = box.corners[c];
                    const std::array<float, 3> rel{p[0] - lamp.eye[0], p[1] - lamp.eye[1], p[2] - lamp.eye[2]};
                    const float lx = dot3(rel, lamp.right);
                    const float ly = dot3(rel, lamp.up);
                    const float lz = dot3(rel, lamp.forward);
                    if (lz > max_z) max_z = lz;
                    if (lz < min_z) min_z = lz;
                    const float bound_z = (std::max)(lz, z_near) + 0.5f;
                    if (lx * fx >= -bound_z) all_left = false;
                    if (lx * fx <=  bound_z) all_right = false;
                    if (ly * fy >= -bound_z) all_bottom = false;
                    if (ly * fy <=  bound_z) all_top = false;
                }
                if (max_z < z_near || min_z > z_far) continue;
                if (min_z > 0.0f && (all_left || all_right || all_bottom || all_top)) continue;
            }

            const bool use_alpha = d.alpha_tested && d.alpha_texture && d.alpha_sampler;
            auto* pipe = shadow_depth_pipeline(d.vb_stride, d.uv_offset, d.strip, use_alpha);
            if (pipe != bound_pipe)
            {
                SDL_BindGPUGraphicsPipeline(pass, pipe);
                bound_pipe = pipe;
            }
            if (d.vb != bound_vb || d.vb_offset != bound_vb_off)
            {
                const SDL_GPUBufferBinding vb{d.vb, d.vb_offset};
                SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                bound_vb = d.vb;
                bound_vb_off = d.vb_offset;
            }
            if (d.indexed && d.ib != bound_ib)
            {
                const SDL_GPUBufferBinding ib{d.ib, 0};
                SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_16BIT);
                bound_ib = d.ib;
            }
            const auto mvp = mul4x4(eye_to_clip, d.model_view);
            SDL_PushGPUVertexUniformData(cmd, 0, mvp.data(), sizeof(mvp));
            if (use_alpha)
            {
                const SDL_GPUTextureSamplerBinding smp{d.alpha_texture, d.alpha_sampler};
                SDL_BindGPUFragmentSamplers(pass, 0, &smp, 1);
                const std::array<float, 4> alpha_params{d.alpha_ref, float(d.alpha_compare), 0.f, 0.f};
                SDL_PushGPUFragmentUniformData(cmd, 0, alpha_params.data(), sizeof(alpha_params));
            }
            if (d.indexed) SDL_DrawGPUIndexedPrimitives(pass, d.count, 1, d.first_index, d.first_vertex, 0);
            else SDL_DrawGPUPrimitives(pass, d.count, 1, uint32_t(d.first_vertex), 0);
        }
    }

    SDL_EndGPURenderPass(pass);
    frame_headlights.has_shadows = true;
}
