// Xbox GPU textures, sprite/icon/Greek font atlases, cubemaps, and combiner decoding.
#include "render/xbox_graphics.h"
#include "render/xbox_shaders.h"
#include "render/controller_icons.h"
#include "render/font_rasterizer.h"
#include "render/inferred_materials.h"
#include "render/ui_text.h"
#include "qol/greek_localization.h"
#include "qol/xbox_qol.h"
#include "xbox/memory.h"
#include "xbox/runtime.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>

using sgt::render::load_shader;
using sgt::render::texture_filter_supported;

namespace
{
template<unsigned texel_bytes>
void unpack_texture_level(uint8_t* output, unsigned pitch, const uint8_t* source,
                          unsigned width, unsigned height, unsigned depth)
{
    unsigned mask_x = 0, mask_y = 0, mask_z = 0, next = 1;
    for (unsigned bit = 1; bit < width || bit < height || bit < depth; bit <<= 1)
    {
        if (bit < width) { mask_x |= next; next <<= 1; }
        if (bit < height) { mask_y |= next; next <<= 1; }
        if (bit < depth) { mask_z |= next; next <<= 1; }
    }
    for (unsigned z = 0, sz = 0; z < depth; ++z, sz = (sz - mask_z) & mask_z)
    {
        for (unsigned y = 0, sy = 0; y < height; ++y, sy = (sy - mask_y) & mask_y, output += pitch)
        {
            const auto* row = source + (sz | sy) * texel_bytes;
            if (width == 1) std::memcpy(output, row, texel_bytes);
            else
            {
                // X supplies bit zero, so each pair is contiguous even in a volume texture.
                for (unsigned x = 0, sx = 0; x < width; x += 2, sx = (sx - (mask_x & ~1u)) & mask_x)
                    std::memcpy(output + x * texel_bytes, row + sx * texel_bytes, 2 * texel_bytes);
            }
        }
    }
}

}

bool XboxGraphics::screen_vertex_program(Cpu& cpu) const
{
    // These two SDK programs differ only in instruction 2, which writes oFog.
    // Both accepted fragment combiners ignore oFog. Other combiners stop at draw.
    return !program_start && transform_mode == 6 && !context_write &&
        (!std::memcmp(vertex_program.data(), cpu.host(0x212e68), 12 * 16) ||
         !std::memcmp(vertex_program.data(), cpu.host(0x212cf8), 12 * 16));
}

int XboxGraphics::point_program_light_count(Cpu& cpu) const
{
    if (program_start || transform_mode != 6 || context_write) return -1;
    if (!std::memcmp(vertex_program.data(), cpu.host(0x49d03c), 10 * 16)) return 0;
    if (!std::memcmp(vertex_program.data(), cpu.host(0x49d964), 30 * 16)) return 1;
    if (!std::memcmp(vertex_program.data(), cpu.host(0x49e3a4), 44 * 16)) return 2;
    return -1;
}

void XboxGraphics::draw_quad_strip(Cpu& cpu, std::ostream& log)
{
    if (primitive == 1)
    {
        const bool fixed_points = transform_mode == 4 && !context_write && !point_attenuation &&
                                  depth_clip[1] > 0 && point_size > 0;
        if (fixed_points || point_program_light_count(cpu) >= 0)
        {
            if (!vertices.empty()) draw_textured_vertices(cpu, log);
            return;
        }
        log << "Xbox point draw with " << vertices.size() << " vertices, size " << point_size
            << ", attenuation " << point_attenuation << ", smoothing " << point_smoothing
            << ", parameters";
        for (float parameter : point_parameters) log << ' ' << parameter;
        log << ", transform " << transform_mode << ", texture 0x" << std::hex << texture_units[0].format
            << ", stages 0x" << shader_stages << std::dec << '\n' << std::flush;
        log << "Point program start " << program_start << ", attributes" << std::hex;
        for (unsigned i = 0; i < vertex_formats.size(); ++i)
            if (vertex_formats[i] & 0xf0) log << ' ' << i << '=' << vertex_formats[i];
        log << ", combiners " << combiner_control << ", final " << final_abcd << '/' << final_efg;
        for (unsigned i = 0; i < (combiner_control & 255); ++i)
            log << ' ' << combiners[i].rgb_inputs << '/' << combiners[i].rgb_outputs
                << '/' << combiners[i].alpha_inputs << '/' << combiners[i].alpha_outputs;
        log << std::dec << '\n';
        for (size_t i = program_start; transform_mode == 6 && i < vertex_program.size(); ++i)
        {
            log << "Point vertex instruction " << i << ':' << std::hex;
            for (auto word : vertex_program[i]) log << ' ' << word;
            log << std::dec << '\n';
            if (vertex_program[i][3] & 1) break;
        }
        log << std::flush;
        cpu.stop(cpu.eip, "Xbox point rasterization");
    }
    if (primitive != 9 || vertices.size() < 4 || (vertices.size() & 1))
    {
        log << "Xbox primitive " << primitive << ", " << vertices.size() << " vertices, transform "
            << transform_mode << ", texture 0x" << std::hex << texture_units[0].format
            << ", stages 0x" << shader_stages << ", combiner 0x" << combiner_control
            << ", RGB 0x" << combiners[0].rgb_inputs << ", alpha 0x" << combiners[0].alpha_inputs << std::dec << '\n';
        cpu.stop(cpu.eip, "Xbox incomplete quad strip");
    }
    // 0x208700 uploads this retail screen-space vertex program to instruction RAM.
    if (!screen_vertex_program(cpu))
    {
        log << "Quad-strip transform " << transform_mode << ", program start " << program_start
            << ", context write " << context_write << ", vertices " << vertices.size()
            << ", first instruction";
        for (auto word : vertex_program[program_start]) log << ' ' << std::hex << word;
        log << ", combiner " << final_abcd << '/' << final_efg << '/' << combiners[0].rgb_inputs
            << '/' << combiners[0].alpha_inputs << ", texture " << texture_units[0].format
            << ", caller " << cpu.rd32(cpu.r[4]) << ", stages " << shader_stages
            << std::dec << ", first position";
        for (auto component : vertices.front()[0]) log << ' ' << component;
        log << '\n' << std::flush;
        cpu.stop(cpu.eip, "Xbox quad-strip vertex program");
    }
    const auto& stage = combiners[0];
    if ((stage.rgb_inputs == 0x08200000 && (stage.alpha_inputs == 0x14200000 ||
         (stage.alpha_inputs == 0x11200000 && combiner_control == 2 && shader_stages == 0x21))) ||
        (((combiner_control >= 0x11103 && combiner_control <= 0x11105) || combiner_control == 0x11107) && shader_stages == 1 && stage.rgb_inputs == 0xc8c10000) ||
        ((combiner_control == 0x11105 || combiner_control == 0x11106) && shader_stages == 0x21 && stage.rgb_inputs == 0xc820c940))
    {
        // Preview opacity and the ending's four-stage color ramp use the
        // textured shader, which checks the complete combiner program.
        // Vertex pairs form the same alternating triangles as a triangle strip.
        draw_textured_vertices(cpu, log);
        return;
    }
    if (count_visibility) cpu.stop(cpu.eip, "Xbox visibility query during screen copy");
    // Retail focus programs 0x49ff90, 0x4a0080 and 0x4a0170 differ only in stage-three scale.
    constexpr uint32_t focus_stages[][4]{
        {0xc8204140,0xc00,0xd8305150,0xc00}, {0xc1cc0000,0x200d0,0xd1dc1010,0x200d0},
        {0xc1cc20cd,0x20d00,0xd1dc30dd,0x20d00}, {0xc1cc20cd,0xd00,0xd1dc30dd,0xd00},
        {0,0,0xdd30d150,0xc00}, {0,0,0xcd30d030,0x4c00}, {0,0,0xdd30dc30,0xd00}, {0,0,0x5d5d1010,0xd0}
    };
    bool focus = combiner_control == 0x11108 && shader_stages == 0x421 && final_abcd == 0x1d090a00 && final_efg == 0x80;
    for (unsigned i = 0; focus && i < 8; ++i)
    {
        const auto& c = combiners[i];
        const auto& f = focus_stages[i];
        const uint32_t scale = i == 3 ? c.rgb_outputs & 0x30000 : 0;
        focus = scale <= 0x20000 && c.rgb_inputs == f[0] && c.rgb_outputs == (f[1] | scale) &&
                c.alpha_inputs == f[2] && c.alpha_outputs == (f[3] | scale);
    }
    if (!focus && (combiner_control != 1 || shader_stages != 1 || final_abcd != 0xe || final_efg != 0x1c80 ||
        stage.rgb_inputs != 0x08200000 || stage.alpha_inputs != 0x11200000 ||
        stage.rgb_outputs != 0xc00 || stage.alpha_outputs != 0xc00))
    {
        log << "Quad-strip combiner " << std::hex << combiner_control << '/' << shader_stages
            << '/' << final_abcd << '/' << final_efg << ", RGB " << stage.rgb_inputs << '/'
            << stage.rgb_outputs << ", alpha " << stage.alpha_inputs << '/' << stage.alpha_outputs
            << ", texture " << texture_units[0].format << ", filter " << texture_units[0].filter
            << std::dec << '\n' << std::flush;
        for (unsigned i = 0; i < (combiner_control & 15) && i < combiners.size(); ++i)
        {
            const auto& s = combiners[i];
            log << "Quad stage " << i << " inputs/outputs/factors " << std::hex << s.rgb_inputs << '/'
                << s.rgb_outputs << '/' << s.alpha_inputs << '/' << s.alpha_outputs << '/'
                << s.factor0 << '/' << s.factor1 << std::dec << '\n';
        }
        for (unsigned i = 0; i < texture_units.size(); ++i)
            if ((shader_stages >> (5*i)) & 31)
            {
                const auto& t = texture_units[i];
                log << "Quad texture " << i << ": " << std::hex << t.format << '/' << t.offset << '/' << t.filter
                    << '/' << t.control << '/' << t.address_mode << std::dec << ' ' << t.width << 'x' << t.height
                    << ", pitch " << t.pitch << ", bound " << bool(t.texture) << '\n';
            }
        cpu.stop(cpu.eip, "Xbox quad-strip fragment program");
    }
    const auto& unit = texture_units[0];
    if (focus)
    {
        constexpr uint32_t formats[]{0x13f29, 0x11e29, 0x11229};
        for (unsigned i = 0; i < 3; ++i)
        {
            const auto& t = texture_units[i];
            if (t.format != formats[i] || !t.texture || t.texture == color_target ||
                (t.filter & ~0x1fffu) != 0x02022000 || t.control != 0x4003ffc0 || (t.address_mode & 0xffff) != 0x0303)
            {
                log << "Replay focus unit " << i << " format/filter/control/address " << std::hex << t.format << '/'
                    << t.filter << '/' << t.control << '/' << t.address_mode << std::dec
                    << ", bound " << bool(t.texture) << ", feedback " << (t.texture == color_target) << '\n' << std::flush;
                cpu.stop(cpu.eip, "Xbox replay focus texture view");
            }
        }
    }
    else if (!unit.texture || unit.texture == color_target || unit.format != 0x11229 ||
        // Linear render-target views have one mip; signed LOD bias cannot select another.
        (unit.filter & ~0x1fffu) != 0x04074000 || unit.control != 0x4003ffc0 || (unit.address_mode & 0xffff) != 0x303)
    {
        log << "Xbox screen source " << std::hex << unit.offset << ", format/filter/control/address "
            << unit.format << '/' << unit.filter << '/' << unit.control << '/' << unit.address_mode
            << std::dec << ", size " << unit.width << 'x' << unit.height << ", pitch " << unit.pitch
            << ", bound " << bool(unit.texture) << ", feedback " << (unit.texture == color_target) << '\n' << std::flush;
        cpu.stop(cpu.eip, "Xbox quad-strip texture or sampler");
    }
    if (!color_target || blend.enable_blend || (blend.enable_color_write_mask && blend.color_write_mask != 15) ||
        alpha_test || cull_enabled || depth_stencil.enable_depth_test ||
        depth_stencil.enable_stencil_test || surface_clip.x || surface_clip.y || !surface_clip.w || !surface_clip.h)
    {
        log << "Xbox copy blend/alpha/cull " << blend.enable_blend << '/' << alpha_test << '/' << cull_enabled
            << ", mask " << blend.enable_color_write_mask << '/' << int(blend.color_write_mask)
            << ", depth test/write/stencil " << depth_stencil.enable_depth_test << '/' << depth_stencil.enable_depth_write
            << '/' << depth_stencil.enable_stencil_test << ", clip " << surface_clip.x << ',' << surface_clip.y
            << ' ' << surface_clip.w << 'x' << surface_clip.h << '\n';
        cpu.stop(cpu.eip, "Xbox quad-strip raster state");
    }
    for (const auto& v : vertices)
        if (v[0][3] != 1 || v[9][3] != 1) cpu.stop(cpu.eip, "Xbox projected quad-strip coordinates");
    if (color_format != rgba_target_format || zero_target_alpha)
        cpu.stop(cpu.eip, "Xbox screen copy to non-ARGB target");
    auto& pipeline = focus ? replay_depth_pipeline : screen_pipeline;
    if (!pipeline) create_screen_pipeline(focus);
    struct Quad
    {
        std::array<std::array<float, 4>, 4> positions, texcoords, secondary;
        std::array<float, 4> target, scale_bias;
    } quad{};
    quad.target = {float(surface_clip.w), float(surface_clip.h), 1.f / unit.width, 1.f / unit.height};
    std::memcpy(quad.scale_bias.data(), vertex_constants[0].data(), 8);
    std::memcpy(quad.scale_bias.data() + 2, vertex_constants[1].data(), 8);
    const bool live_quad_during_interp = interp_recording_active() && !is_guest_surface_recordable(color_target);
    auto* scene = live_quad_during_interp
        ? materialize_interp_surface(unit.texture, !focus, unit.width, unit.height, log)
        : (focus ? unit.texture : filter_scene(unit.texture, unit.width, unit.height, log));
    if (focus)
    {
        pending_dof = {};
        if (const uint32_t pe = cpu.rd32(0x2bfcf0); pe)
        {
            const float near_m = cpu.rdf32(pe + 0x40);
            const float far_m = cpu.rdf32(pe + 0x44);
            if (std::isfinite(near_m) && std::isfinite(far_m) && near_m > 0.f && far_m > near_m)
            {
                pending_dof = {true, near_m, far_m};
            }
        }
    }
    auto* sharp_scene = live_quad_during_interp
        ? materialize_interp_surface(texture_units[2].texture, focus, texture_units[2].width, texture_units[2].height, log)
        : (focus ? filter_scene(texture_units[2].texture, texture_units[2].width, texture_units[2].height, log)
                 : texture_units[2].texture);
    if (focus) pending_dof = {};
    // UV normalization uses Xbox coordinates, but the PAL display filter operates on the rendered image.
    const auto source_scale = target_scale(unit.texture);
    // Frame generation needs to know what the HUD covers, so its draws add up in this alpha.
    const bool tracks_hud = fg_prepared_frame && !focus && scene == filtered_scene_output && !interp_recording_active();
    if (tracks_hud) fg_hud_frame = color_target;
    else if (fg_hud_frame == color_target) fg_hud_frame = nullptr;
    const float settings[] = {quad.target[2] / source_scale, quad.target[3] / source_scale, tracks_hud ? 0.f : (stage.factor0 >> 24) / 255.f, specular ? 1.f : 0.f};
    if (interp_recording_active() && is_guest_surface_recordable(color_target))
    {
        XboxInterpQuadStripOp qop{};
        qop.color_target = color_target;
        qop.pipeline = pipeline;
        qop.focus = focus;
        qop.scene_is_filtered = !focus && interp.current->recorded_filter_source == unit.texture &&
                                interp.current->recorded_filter_rev == texture_revisions[unit.texture];
        qop.sharp_is_filtered = focus && interp.current->recorded_filter_source == texture_units[2].texture &&
                                interp.current->recorded_filter_rev == texture_revisions[texture_units[2].texture];
        qop.samplers = {
            SDL_GPUTextureSamplerBinding{scene, focus ? point_sampler() : screen_sampler},
            SDL_GPUTextureSamplerBinding{texture_units[1].texture, screen_sampler},
            SDL_GPUTextureSamplerBinding{sharp_scene, screen_sampler}};
        if (focus)
        {
            std::array<std::array<float, 4>, 5> factors{};
            for (unsigned i = 0; i < factors.size(); ++i)
            {
                const auto c = combiners[i].factor0;
                factors[i] = {(c & 255) / 255.f, (c >> 24) / 255.f, 0, 0};
            }
            factors[0][2] = modern_dof_applied ? 1.f : 0.f;
            factors[3][2] = float(1u << (combiners[3].rgb_outputs >> 16));
            factors[4][2] = display_reversed_depth() ? 1.f : 0.f;
            float w_buffer_k = 0.f;
            if (cpu.rd32(0x49871c) == 2u)
            {
                const auto dev = cpu.rd32(0x214f88);
                const auto proj = dev ? dev + 0xca0 : 0u;
                const float m10 = proj ? cpu.rdf32(proj + 40) : 0.f;
                const float m11 = proj ? cpu.rdf32(proj + 44) : 0.f;
                const float m15 = proj ? cpu.rdf32(proj + 60) : 1.f;
                if (m11 != 0.f && m15 == 0.f && std::isfinite(m10) && std::isfinite(m11))
                {
                    const float k = m10 / m11 - 1.f;
                    if (k > 0.f && std::isfinite(k)) w_buffer_k = k;
                }
                else if (current_camera.valid && current_camera.projection[11] != 0.f && current_camera.projection[15] == 0.f)
                {
                    const float k = current_camera.projection[10] / current_camera.projection[11] - 1.f;
                    if (k > 0.f && std::isfinite(k)) w_buffer_k = k;
                }
            }
            factors[4][3] = w_buffer_k;
            std::memcpy(qop.fragment_data.data(), factors.data(), sizeof(factors));
            qop.fragment_bytes = sizeof(factors);
        }
        else
        {
            std::memcpy(qop.fragment_data.data(), settings, sizeof(settings));
            qop.fragment_bytes = sizeof(settings);
        }
        qop.bounds = raster_rect(surface_clip, color_target);
        SDL_Rect sc{};
        if (SDL_GetRectIntersection(&surface_clip, &window_clip, &sc))
        {
            qop.scissor = raster_rect(sc, color_target);
            std::vector<XboxInterpQuad> quads;
            for (size_t first = 0; first + 3 < vertices.size(); first += 2)
            {
                XboxInterpQuad q{};
                q.target = quad.target;
                q.scale_bias = quad.scale_bias;
                for (size_t i = 0; i < 4; ++i)
                {
                    q.positions[i] = vertices[first + i][0];
                    q.texcoords[i] = vertices[first + i][9];
                    if (focus)
                    {
                        const auto& blur = vertices[first + i][10];
                        const auto& sharp = vertices[first + i][11];
                        q.secondary[i] = {blur[0] / texture_units[1].width, blur[1] / texture_units[1].height,
                                          sharp[0] / texture_units[2].width, sharp[1] / texture_units[2].height};
                    }
                    else q.secondary[i] = vertices[first + i][4];
                }
                quads.push_back(q);
            }
            if (!quads.empty())
                record_interp_quad_strip(qop, quads.data(), uint32_t(quads.size()));
        }
        scene_images.erase(color_target);
        if (color_target == cached_color_target) cached_color_target_scene = false;
        ++texture_revisions[color_target];
        return;
    }
    std::vector<uint32_t> before_focus;
    if (focus && check_purchase && !verified_replay_focus)
        before_focus = read_target(color_target, surface_clip.w, surface_clip.h);
    auto* command = draw_commands();
    SDL_GPUColorTargetInfo target{};
    target.texture = color_target;
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    const bool check_pixels = !focus && !logged_screen_draw && check_gpu_clear;
    if (check_pixels)
    {
        // A contrasting destination makes incomplete quad coverage observable
        // even when the original source is black. This runs in release QA only.
        target.load_op = SDL_GPU_LOADOP_CLEAR;
        target.clear_color = {1, 0, 1, 1};
    }
    auto* pass = SDL_BeginGPURenderPass(command, &target, 1, nullptr);
    if (!pass)
    {
        const std::string error = SDL_GetError();
        cancel_draws();
        throw std::runtime_error(error);
    }
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    const SDL_GPUTextureSamplerBinding bindings[]{{scene, focus ? point_sampler() : screen_sampler},
        {texture_units[1].texture, screen_sampler}, {sharp_scene, screen_sampler}};
    SDL_BindGPUFragmentSamplers(pass, 0, bindings, focus ? 3 : 1);
    if (focus)
    {
        std::array<std::array<float, 4>, 5> factors{};
        for (unsigned i = 0; i < factors.size(); ++i)
        {
            const auto c = combiners[i].factor0;
            factors[i] = {(c & 255) / 255.f, (c >> 24) / 255.f, 0, 0};
        }
        factors[0][2] = modern_dof_applied ? 1.f : 0.f;
        factors[3][2] = float(1u << (combiners[3].rgb_outputs >> 16));
        factors[4][2] = display_reversed_depth() ? 1.f : 0.f;
        // 0x17e510 computes DoF focus depths in linear W-buffer space (dist - near) / (far - near)
        // when D3DZB_USEW (rd32(0x49871c) == 2) is active, whereas our PC depth target stores
        // hyperbolic Z (reversed on D32_FLOAT_S8_UINT). Pass k = near / (far - near) = m10 / m11 - 1
        // so xbox_replay_depth converts hyperbolic Z back to the exact Xbox W-buffer value.
        float w_buffer_k = 0.f;
        if (cpu.rd32(0x49871c) == 2u)
        {
            const auto dev = cpu.rd32(0x214f88);
            const auto proj = dev ? dev + 0xca0 : 0u;
            const float m10 = proj ? cpu.rdf32(proj + 40) : 0.f;
            const float m11 = proj ? cpu.rdf32(proj + 44) : 0.f;
            const float m15 = proj ? cpu.rdf32(proj + 60) : 1.f;
            if (m11 != 0.f && m15 == 0.f && std::isfinite(m10) && std::isfinite(m11))
            {
                const float k = m10 / m11 - 1.f;
                if (k > 0.f && std::isfinite(k)) w_buffer_k = k;
            }
            else if (current_camera.valid && current_camera.projection[11] != 0.f && current_camera.projection[15] == 0.f)
            {
                const float k = current_camera.projection[10] / current_camera.projection[11] - 1.f;
                if (k > 0.f && std::isfinite(k)) w_buffer_k = k;
            }
        }
        factors[4][3] = w_buffer_k;
        SDL_PushGPUFragmentUniformData(command, 0, factors.data(), sizeof(factors));
    }
    else SDL_PushGPUFragmentUniformData(command, 0, settings, sizeof(settings));
    const auto bounds = raster_rect(surface_clip, color_target);
    const SDL_GPUViewport viewport{0.f, 0.f, float(bounds.w), float(bounds.h), 0.f, 1.f};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_Rect scissor{};
    if (SDL_GetRectIntersection(&surface_clip, &window_clip, &scissor))
    {
        scissor = raster_rect(scissor, color_target);
        SDL_SetGPUScissor(pass, &scissor);
        for (size_t first = 0; first + 3 < vertices.size(); first += 2)
        {
            for (size_t i = 0; i < 4; ++i)
            {
                quad.positions[i] = vertices[first + i][0];
                quad.texcoords[i] = vertices[first + i][9];
                if (focus)
                {
                    const auto& blur = vertices[first + i][10];
                    const auto& sharp = vertices[first + i][11];
                    quad.secondary[i] = {blur[0] / texture_units[1].width, blur[1] / texture_units[1].height,
                                         sharp[0] / texture_units[2].width, sharp[1] / texture_units[2].height};
                }
                else quad.secondary[i] = vertices[first + i][4];
            }
            SDL_PushGPUVertexUniformData(command, 0, &quad, sizeof(quad));
            SDL_DrawGPUPrimitives(pass, 6, 1, 0, 0);
        }
    }
    SDL_EndGPURenderPass(pass);
    if (++pending_draw_count >= max_draws_per_submission) submit_draws();
    scene_images.erase(color_target);
    if (color_target == cached_color_target) cached_color_target_scene = false;
    ++texture_revisions[color_target];
    if (!before_focus.empty())
    {
        const auto after = read_target(color_target, surface_clip.w, surface_clip.h);
        size_t changed = 0;
        for (size_t i = 0; i < after.size(); ++i)
            changed += ((after[i] ^ before_focus[i]) & 0xffffff) != 0;
        if (changed)
        {
            verified_replay_focus = true;
            log << "Replay depth composite changed " << changed << " RGB pixels.\n" << std::flush;
        }
    }
    if (check_pixels)
    {
        if (last_cleared_color != unit.texture)
            throw std::runtime_error("Unexpected source for first Xbox screen copy");
        verify_target_color(color_target, surface_clip.w, surface_clip.h,
                            (last_color_value & 0xffffff) | (stage.factor0 & 0xff000000));
        log << "Xbox screen copy readback matched " << surface_clip.w * surface_clip.h << " pixels.\n";
    }
    if (!logged_screen_draw)
    {
        log << "Xbox GPU drew the original " << vertices.size() << "-vertex screen strip.\n"
            << "Display copy samples " << unit.width * source_scale << 'x' << unit.height * source_scale
            << " into " << bounds.w << 'x' << bounds.h << ".\n" << std::flush;
        logged_screen_draw = true;
    }
}

// The original sprite registry and texture binding routine (0x173650) identify
// the authored image. Retain the game's quad, UVs, animation, tint and blending.
void XboxGraphics::refresh_sprite_offsets(Cpu& cpu)
{
    static const auto glyph_ids = [] {
        std::vector<unsigned> ids;
        for (unsigned id = 14549; id <= 17559; ++id)
            if (sgt::host::original_font_asset(id)) ids.push_back(id);
        return ids;
    }();
    glyph_offsets.clear();
    prompt_offsets.clear();
    hd_sprite_offsets.clear();
    ++hd_sprite_offsets_gen;
    sprite_offsets_refreshed = true;
    const auto record = [&](auto& offsets, unsigned id) {
        const auto slot = 0x5c3518 + 8 * id;
        if ((cpu.rd32(slot + 4) & 7) != 2) return;
        const auto sprite = cpu.rd32(slot);
        if (!sprite) return;
        const auto header = cpu.rd32(sprite + ((cpu.rd32(sprite + 12) & 3) == 1 ? 0x114 : 0x38));
        if (header) offsets.emplace(cpu.rd32(header + 4), id);
    };
    // Snapshot once per frame. The input thread can change styles while the
    // renderer is creating a texture, so both the cache key and draw use this copy.
    sprite_prompt_style = sgt::host::active_prompt_style.load();
    if (automatic_controller_prompts && sprite_prompt_style != sgt::host::PromptStyle::keyboard)
        for (unsigned id = 14532; id <= 14605; ++id)
            if (sgt::host::controller_art_bit(id)) record(prompt_offsets, id);
    if (greek_language)
        for (unsigned id : sgt::greek::sprite_ids()) record(hd_sprite_offsets, id);
    if (high_quality_fonts)
    {
        for (unsigned id : sgt::greek::hd_sprite_ids())
            if (!greek_language || !sgt::greek::sprite_text(id)) record(hd_sprite_offsets, id);
        for (unsigned id : glyph_ids)
        {
            const bool replaced = (greek_language && sgt::greek::sprite_text(id)) || sgt::greek::hd_sprite_text(id);
            if (!replaced) record(glyph_offsets, id);
        }
        // Also include dynamic fontpack.afs bitmap font atlases ([0x631e4c .. 0x631e50), D3DTexture* at font+0x38).
        const uint32_t begin = cpu.rd32(0x631e4c);
        const uint32_t end = cpu.rd32(0x631e50);
        if (begin && end > begin && (end - begin) <= 64u * 4u)
        {
            for (uint32_t p = begin; p < end; p += 4)
            {
                const uint32_t font = cpu.rd32(p);
                if (!font) continue;
                const uint32_t header = cpu.rd32(font + 0x38);
                if (!header) continue;
                const uint32_t offset = cpu.rd32(header + 4);
                if (greek_language && greek_font_atlases.count(offset)) continue;
                glyph_offsets.emplace(offset, 0x10000u + (p - begin) / 4u);
            }
        }
    }
}

SDL_GPUTexture* XboxGraphics::prompt_texture(unsigned id)
{
    const unsigned bit = sgt::host::controller_art_bit(id);
    const bool inset = id <= 14537;
    const bool wide = id == 14600 || id == 14601;
    auto& cached = prompt_images[{sprite_prompt_style, bit, inset, wide}];
    if (!cached.owner)
    {
        struct Request
        {
            SDL_Renderer* renderer;
            PromptImage& image;
            sgt::host::PromptStyle style;
            unsigned bit;
            bool inset, wide;
        };
        Request request{renderer, cached, sprite_prompt_style, bit, inset, wide};
        SDL_RunOnMainThread([](void* arg) {
            auto& r = *static_cast<Request*>(arg);
            const int width = r.wide ? 512 : 256;
            std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(
                SDL_CreateSurface(width, 256, SDL_PIXELFORMAT_RGBA32), SDL_DestroySurface);
            if (!surface) return;
            std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> canvas(
                SDL_CreateSoftwareRenderer(surface.get()), SDL_DestroyRenderer);
            if (!canvas) return;
            SDL_SetRenderDrawColor(canvas.get(), 0, 0, 0, 0);
            SDL_RenderClear(canvas.get());
            const SDL_FRect box = r.inset ? SDL_FRect{40, 40, 176, 176}
                                : r.wide  ? SDL_FRect{128, 0, 256, 256}
                                          : SDL_FRect{0, 0, 256, 256};
            sgt::host::draw_controller_icon(canvas.get(), box, r.bit, 1, width * .5f, r.style);
            SDL_RenderPresent(canvas.get());
            // Original Sega GT Online UI DDS sprites are stored bottom-up and drawn
            // with inverted V coordinates, so flip the rendered icon to match.
            if (!SDL_FlipSurface(surface.get(), SDL_FLIP_VERTICAL)) return;
            r.image.owner = SDL_CreateTextureFromSurface(r.renderer, surface.get());
            if (r.image.owner)
                r.image.gpu = static_cast<SDL_GPUTexture*>(SDL_GetPointerProperty(
                    SDL_GetTextureProperties(r.image.owner), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
            SDL_FlushRenderer(r.renderer);
        }, &request, true);
    }
    if (cached.gpu && !prompt_reported)
    {
        prompt_reported = true;
        prompt_asset_id = id;
    }
    return cached.gpu;
}

void XboxGraphics::register_greek_font_atlas(uint32_t dma_offset, uint32_t width, uint32_t height, std::vector<uint8_t> bgra)
{
    auto& entry = greek_font_atlases[dma_offset];
    if (entry.gpu)
    {
        SDL_ReleaseGPUTexture(device, entry.gpu);
        entry.gpu = nullptr;
    }
    entry.width = width;
    entry.height = height;
    entry.bgra = std::move(bgra);
}

void XboxGraphics::register_custom_sprite_texture(uint32_t dma_offset, uint32_t width, uint32_t height, std::vector<uint8_t> bgra)
{
    auto& entry = custom_sprite_textures[dma_offset];
    if (entry.gpu)
    {
        SDL_ReleaseGPUTexture(device, entry.gpu);
        entry.gpu = nullptr;
    }
    entry.width = width;
    entry.height = height;
    entry.bgra = std::move(bgra);
}

SDL_GPUTexture* XboxGraphics::upload_bgra_texture(const uint8_t* bgra, unsigned width, unsigned height)
{
    SDL_GPUTextureCreateInfo desc{};
    desc.type = SDL_GPU_TEXTURETYPE_2D;
    desc.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    desc.width = width;
    desc.height = height;
    desc.layer_count_or_depth = desc.num_levels = 1;
    auto* tex = SDL_CreateGPUTexture(device, &desc);
    if (!tex) throw std::runtime_error(SDL_GetError());
    const unsigned stride = (width * 4 + 255u) & ~255u;
    SDL_GPUTransferBufferCreateInfo transfer{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, stride * height};
    const auto release = [this](SDL_GPUTransferBuffer* t) { SDL_ReleaseGPUTransferBuffer(device, t); };
    std::unique_ptr<SDL_GPUTransferBuffer, decltype(release)> buffer(SDL_CreateGPUTransferBuffer(device, &transfer), release);
    if (!buffer)
    {
        SDL_ReleaseGPUTexture(device, tex);
        throw std::runtime_error(SDL_GetError());
    }
    auto* dst = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, buffer.get(), false));
    if (!dst)
    {
        SDL_ReleaseGPUTexture(device, tex);
        throw std::runtime_error(SDL_GetError());
    }
    for (unsigned row = 0; row < height; ++row)
        std::memcpy(dst + row * stride, bgra + size_t(row) * width * 4, width * 4);
    SDL_UnmapGPUTransferBuffer(device, buffer.get());
    auto* pass = SDL_BeginGPUCopyPass(draw_commands());
    if (!pass)
    {
        SDL_ReleaseGPUTexture(device, tex);
        throw std::runtime_error(SDL_GetError());
    }
    SDL_GPUTextureTransferInfo from{buffer.get(), 0, stride / 4, height};
    SDL_GPUTextureRegion to{tex, 0, 0, 0, 0, 0, width, height, 1};
    SDL_UploadToGPUTexture(pass, &from, &to, false);
    SDL_EndGPUCopyPass(pass);
    return tex;
}

std::vector<uint32_t> XboxGraphics::ui_pixels(const SampledTexture& image, unsigned width, unsigned height, unsigned format)
{
    // Most BC2 glyphs use only the two RGB565 endpoints. Read them from
    // the CPU copy instead of synchronizing with the GPU on first use.
    // Let the GPU resolve interpolated colors, whose rounding varies.
    const unsigned blocks = (width + 3) / 4;
    if (format != 0x0e || image.pixels.size() < size_t(blocks) * ((height + 3) / 4) * 16)
        return read_target(image.texture, width, height, true);

    std::vector<uint32_t> pixels(size_t(width) * height);
    for (unsigned y = 0; y < height; y += 4)
        for (unsigned x = 0; x < width; x += 4)
        {
            const auto* block = image.pixels.data() + ((y / 4) * blocks + x / 4) * 16;
            uint16_t endpoints[2];
            std::memcpy(endpoints, block + 8, sizeof(endpoints));
            uint32_t colors[2];
            for (unsigned i = 0; i < 2; ++i)
            {
                const unsigned r = endpoints[i] >> 11;
                const unsigned g = (endpoints[i] >> 5) & 63;
                const unsigned b = endpoints[i] & 31;
                colors[i] = ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
            }
            for (unsigned j = 0; j < 4 && y + j < height; ++j)
                for (unsigned i = 0; i < 4 && x + i < width; ++i)
                {
                    const unsigned alpha = (block[2 * j + i / 2] >> (4 * (i & 1))) & 15u;
                    const unsigned index = (block[12 + j] >> (2 * i)) & 3u;
                    if (index >= 2) return read_target(image.texture, width, height, true);
                    pixels[size_t(y + j) * width + x + i] = colors[index] | ((alpha * 17u) << 24);
                }
        }
    return pixels;
}

SDL_GPUTexture* XboxGraphics::hd_sprite_texture(SampledTexture& image, unsigned id, unsigned width, unsigned height, unsigned format)
{
    const char16_t* greek_text = greek_language ? sgt::greek::sprite_text(id) : nullptr;
    const bool use_greek = greek_text != nullptr;
    const char16_t* text = use_greek ? greek_text : (high_quality_fonts ? sgt::greek::hd_sprite_text(id) : nullptr);
    if (!text) return image.texture;
    if (image.hd_sprite && image.hd_sprite_id == id && image.hd_sprite_greek == use_greek) return image.hd_sprite;
    if (image.hd_sprite)
    {
        defer_or_release_texture(image.hd_sprite);
        image.hd_sprite = nullptr;
        image.hd_sprite_id = 0;
        image.hd_sprite_greek = false;
    }
    const auto pixels = ui_pixels(image, width, height, format);
    std::vector<uint8_t> out_bgra;
    unsigned out_w = 0, out_h = 0;
    if (!sgt::greek::rasterize_sprite(text, width, height, pixels.data(), out_bgra, out_w, out_h))
        return image.texture;
    image.hd_sprite = upload_bgra_texture(out_bgra.data(), out_w, out_h);
    image.hd_sprite_id = id;
    image.hd_sprite_greek = use_greek;
    return image.hd_sprite;
}

SDL_GPUTexture* XboxGraphics::rasterized_glyph(SampledTexture& image, unsigned width, unsigned height, unsigned format)
{
    if (image.glyph) return image.glyph;
    const unsigned scale = (std::min)({4u, 4096u / (std::max)(1u, width), 4096u / (std::max)(1u, height)});
    if (scale < 2) return image.texture;
    const auto pixels = ui_pixels(image, width, height, format);
    const auto outline = sgt::host::rasterize_font_outline(width, height,
        reinterpret_cast<const unsigned char*>(pixels.data()), scale);
    width *= scale;
    height *= scale;
    SDL_GPUTextureCreateInfo desc{};
    desc.type = SDL_GPU_TEXTURETYPE_2D;
    desc.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    desc.width = width;
    desc.height = height;
    desc.layer_count_or_depth = desc.num_levels = 1;
    image.glyph = SDL_CreateGPUTexture(device, &desc);
    if (!image.glyph) throw std::runtime_error(SDL_GetError());
    const unsigned stride = (width * 4 + 255u) & ~255u;
    SDL_GPUTransferBufferCreateInfo transfer{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, stride * height};
    const auto release = [this](SDL_GPUTransferBuffer* t) { SDL_ReleaseGPUTransferBuffer(device, t); };
    std::unique_ptr<SDL_GPUTransferBuffer, decltype(release)> buffer(SDL_CreateGPUTransferBuffer(device, &transfer), release);
    if (!buffer) throw std::runtime_error(SDL_GetError());
    auto* dst = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, buffer.get(), false));
    if (!dst) throw std::runtime_error(SDL_GetError());
    for (unsigned row = 0; row < height; ++row)
        std::memcpy(dst + row * stride, outline.data() + size_t(row) * width * 4, width * 4);
    SDL_UnmapGPUTransferBuffer(device, buffer.get());
    auto* pass = SDL_BeginGPUCopyPass(draw_commands());
    if (!pass) throw std::runtime_error(SDL_GetError());
    SDL_GPUTextureTransferInfo from{buffer.get(), 0, stride / 4, height};
    SDL_GPUTextureRegion to{image.glyph, 0, 0, 0, 0, 0, width, height, 1};
    SDL_UploadToGPUTexture(pass, &from, &to, false);
    SDL_EndGPUCopyPass(pass);
    return image.glyph;
}

SDL_GPUTexture* XboxGraphics::upload_guest_texture(Cpu& cpu, const TextureUnit& unit, bool glyph, sgt::host::HdPbrMaps* out_hd_pbr)
{
    if (out_hd_pbr) *out_hd_pbr = {};
    const auto format = (unit.format >> 8) & 255;
    const bool rgb565 = format == 5 || format == 0x11;
    const unsigned texel_bytes = format == 0 ? 1 : rgb565 ? 2 : 4;
    const bool volume = ((unit.format >> 4) & 15) == 3;
    const unsigned depth = volume ? 1u << (unit.format >> 28) : 1;
    const bool pitched = format == 0x11 || format == 0x12 || format == 0x1e;
    const uint32_t width = pitched ? unit.width : 1u << ((unit.format >> 20) & 15);
    const uint32_t height = pitched ? unit.height : 1u << ((unit.format >> 24) & 15);
    glyph = glyph && !volume && width <= 1024 && height <= 1024;
    if (!custom_sprite_textures.empty())
    {
        if (const auto it = custom_sprite_textures.find(unit.offset); it != custom_sprite_textures.end())
        {
            if (!it->second.gpu && !it->second.bgra.empty())
                it->second.gpu = upload_bgra_texture(it->second.bgra.data(), it->second.width, it->second.height);
            if (it->second.gpu) return it->second.gpu;
        }
    }
    if (!prompt_offsets.empty() && width <= 128 && height <= 128)
    {
        const auto it = prompt_offsets.find(unit.offset);
        if (it != prompt_offsets.end())
            if (auto* prompt = prompt_texture(it->second)) return prompt;
    }
    if (greek_language && high_quality_fonts && !greek_font_atlases.empty())
    {
        if (const auto it = greek_font_atlases.find(unit.offset); it != greek_font_atlases.end())
        {
            if (!it->second.gpu && !it->second.bgra.empty())
                it->second.gpu = upload_bgra_texture(it->second.bgra.data(), it->second.width, it->second.height);
            if (it->second.gpu) return it->second.gpu;
        }
    }
    const bool check_hd_sprite = (greek_language || high_quality_fonts) && !volume && width <= 1024 && height <= 1024;
    if (check_hd_sprite && !sprite_offsets_refreshed) refresh_sprite_offsets(cpu);
    if (pitched && (!width || !height || unit.pitch < width * texel_bytes || unit.pitch % texel_bytes))
        cpu.stop(cpu.eip, "Xbox linear texture pitch or extent");
    const bool compressed = format == 0xc || format == 0xe || format == 0xf;
    const unsigned block_bytes = format == 0xc ? 8 : 16;
    // Some UI uploads expose only level zero of a descriptor that advertises
    // more levels. A non-mipmapped sampler never reads those guest pages.
    const unsigned minify = (unit.filter >> 16) & 255;
    const unsigned levels = minify >= 3 && minify <= 6 ? (unit.format >> 16) & 15 : 1;
    if (volume && (format != 0 || levels != 1)) cpu.stop(cpu.eip, "Xbox volume format or mip chain");
    if (!levels || (pitched && levels != 1) ||
        (!pitched && levels > 1 + (std::max)((unit.format >> 20) & 15, (unit.format >> 24) & 15)))
        cpu.stop(cpu.eip, "Xbox texture mip count");
    if (!glyph && !pitched && !volume && format == 5)
    {
        if (auto* direct = find_pending_swizzled_texture(unit.offset, unit.format, levels))
            return direct;
    }
    const auto resident_format = (unit.format & ~0xf0000u) | (levels << 16);
    const std::array<uint32_t, 5> key{unit.offset, resident_format, width, height, pitched ? unit.pitch : 0};
    auto& node = recent_textures[((unit.offset >> 6) * 2654435761u) >> 21];
    if (!node || node->first != key) node = &*sampled_textures.try_emplace(key).first;
    else if (profile_end_ms) ++profile_texture_lookup_hits;
    auto& image = node->second;
    unsigned hd_sprite_id = 0;
    if (check_hd_sprite && !hd_sprite_offsets.empty())
    {
        if (image.hd_sprite_gen != hd_sprite_offsets_gen)
        {
            const auto it = hd_sprite_offsets.find(unit.offset);
            image.hd_sprite_lookup = it != hd_sprite_offsets.end() ? it->second : 0u;
            image.hd_sprite_gen = hd_sprite_offsets_gen;
        }
        hd_sprite_id = image.hd_sprite_lookup;
    }
    const auto resolve_output = [&]() -> SDL_GPUTexture*
    {
        if (hd_sprite_id) return hd_sprite_texture(image, hd_sprite_id, width, height, format);
        if (glyph) return rasterized_glyph(image, width, height, format);
        if (use_hd_textures && !volume && hd_texture_pack.has_entries())
        {
            if (image.hd_pbr_resolved)
            {
                if (image.hd_pbr_cached.albedo)
                {
                    if (out_hd_pbr) *out_hd_pbr = image.hd_pbr_cached;
                    return image.hd_pbr_cached.albedo;
                }
                return image.texture;
            }
            if (!image.mip0_hash_valid && !image.pixels.empty())
            {
                const size_t mip0_bytes = compressed
                    ? size_t((width + 3u) / 4u) * size_t((height + 3u) / 4u) * size_t(block_bytes)
                    : pitched ? size_t(unit.pitch) * size_t(height) : size_t(width) * size_t(height) * size_t(texel_bytes);
                if (mip0_bytes > 0 && mip0_bytes <= image.pixels.size())
                {
                    image.mip0_hash = sgt::host::HdTexturePack::fnv64(image.pixels.data(), mip0_bytes);
                    image.mip0_hash_valid = true;
                    static const bool debug_hd = SDL_getenv("SGT_DEBUG_HD_TEXTURES") != nullptr;
                    if (debug_hd && compressed && width >= 64)
                    {
                        static std::set<uint64_t> seen_hashes;
                        if (seen_hashes.size() < 200 && seen_hashes.insert(image.mip0_hash).second)
                        {
                            std::fprintf(stderr, "[HD_DEBUG] tex %ux%u fmt=0x%x levels=%u mip0=%zu hash=%016llx matched=%d\n",
                                         width, height, format, levels, mip0_bytes,
                                         static_cast<unsigned long long>(image.mip0_hash),
                                         hd_texture_pack.contains(image.mip0_hash) ? 1 : 0);
                        }
                    }
                }
            }
            if (image.mip0_hash_valid)
            {
                image.hd_pbr_cached = hd_texture_pack.contains(image.mip0_hash)
                    ? hd_texture_pack.resolve(device, image.mip0_hash)
                    : sgt::host::HdPbrMaps{};
                image.hd_pbr_resolved = true;
                if (image.hd_pbr_cached.albedo)
                {
                    if (out_hd_pbr) *out_hd_pbr = image.hd_pbr_cached;
                    return image.hd_pbr_cached.albedo;
                }
            }
        }
        return image.texture;
    };
    const auto revision = guest_memory->dma_mapping_revision();
    if (!image.pixels.empty())
    {
        // The descriptor key fixes the entire mip chain and its byte length.
        // Guest writes can still change the pixels between any two draws.
        if (image.mapping_revision != revision)
        {
            image.source = cpu.host(guest_memory->dma_address(cpu, unit.offset, uint32_t(image.pixels.size())));
            image.mapping_revision = revision;
            image.validated_write = 0;
            image.write_protected = false;
        }
        const auto guest_addr = uint32_t(image.source - cpu.mem);
        if (!pending_swizzled_downloads.empty())
            prepare_guest_memory(cpu, guest_addr, uint32_t(image.pixels.size()), false, nullptr);
        const bool unchanged = image.write_protected && range_pages_clean(image.first_page, image.last_page, image.validated_write);
        if (unchanged && check_geometry && std::memcmp(image.source, image.pixels.data(), image.pixels.size()))
            cpu.stop(cpu.eip, "Native texture write tracking missed changed guest pixels");
        if (unchanged)
        {
            if (profile_end_ms)
            {
                ++profile_watched_images;
                profile_watched_bytes += image.pixels.size();
            }
            return resolve_output();
        }
        const auto start = profile_end_ms ? SDL_GetTicksNS() : 0;
        const bool armed = arm_write_barrier(cpu, guest_addr, uint32_t(image.pixels.size()), image.first_page, image.last_page);
        const bool equal = !std::memcmp(image.source, image.pixels.data(), image.pixels.size());
        if (equal)
        {
            image.write_protected = armed;
            image.validated_write = armed ? texture_write_epoch : 0;
        }
        else
        {
            image.write_protected = false;
            image.validated_write = 0;
        }
        if (start)
        {
            profile_compare_ns += SDL_GetTicksNS() - start;
            ++profile_comparisons;
            if (equal) profile_equal_bytes += image.pixels.size();
        }
        if (equal)
        {
            return resolve_output();
        }
    }
    struct Level { unsigned width, height; uint32_t offset; };
    std::array<Level, 15> layout{};
    uint64_t bytes = 0;
    for (unsigned level = 0; level < levels; ++level)
    {
        const auto w = (std::max)(1u, width >> level), h = (std::max)(1u, height >> level);
        layout[level] = {w, h, uint32_t(bytes)};
        bytes += compressed ? uint64_t((w + 3) / 4) * ((h + 3) / 4) * block_bytes :
                 pitched ? uint64_t(unit.pitch) * h : uint64_t(w) * h * depth * texel_bytes;
    }
    if (unit.offset + bytes > (64u << 20)) cpu.stop(cpu.eip, "Xbox texture outside physical RAM");
    if (image.pixels.empty())
    {
        image.source = cpu.host(guest_memory->dma_address(cpu, unit.offset, uint32_t(bytes)));
        image.mapping_revision = revision;
    }
    const auto guest_addr = uint32_t(image.source - cpu.mem);
    if (!pending_swizzled_downloads.empty())
        prepare_guest_memory(cpu, guest_addr, uint32_t(bytes), false, nullptr);
    const bool armed = arm_write_barrier(cpu, guest_addr, uint32_t(bytes), image.first_page, image.last_page);
    const auto* source = image.source;
    if (!image.texture)
    {
        SDL_GPUTextureCreateInfo desc{};
        desc.type = volume ? SDL_GPU_TEXTURETYPE_3D : SDL_GPU_TEXTURETYPE_2D;
        desc.format = format == 0xc ? SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM :
                      format == 0xe ? SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM :
                      format == 0xf ? SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM :
                      rgb565 ? SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM :
                      format == 0 ? SDL_GPU_TEXTUREFORMAT_R8_UNORM : SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
        desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = width;
        desc.height = height;
        desc.num_levels = levels;
        desc.layer_count_or_depth = depth;
        image.texture = SDL_CreateGPUTexture(device, &desc);
        if (!image.texture) throw std::runtime_error(std::string(SDL_GetError()) + " [last_gpu_pass=" + last_gpu_pass + "]");
    }
    const bool direct3d = SDL_strcmp(SDL_GetGPUDeviceDriver(device), "direct3d12") == 0;
    const bool align_rows = direct3d && (!volume || compressed || pitched);
    const unsigned block_width = compressed ? 4 : 1;
    const unsigned element_bytes = compressed ? block_bytes : texel_bytes;
    std::array<SDL_GPUTextureTransferInfo, 15> footprints{};
    uint32_t upload_bytes = uint32_t(bytes);
    if (align_rows)
    {
        // Give D3D12 a directly copyable footprint for each mip.
        upload_bytes = 0;
        for (unsigned i = 0; i < levels; ++i)
        {
            const auto [w, h, offset] = layout[i];
            const auto row = (w + block_width - 1) / block_width * element_bytes;
            const auto pitch = (row + 255) & ~255u;
            footprints[i].offset = (upload_bytes + 511) & ~511u;
            footprints[i].pixels_per_row = pitch / element_bytes * block_width;
            upload_bytes = footprints[i].offset + pitch * ((h + block_width - 1) / block_width) * depth;
        }
    }
    if (upload_bytes > texture_upload_capacity)
    {
        SDL_GPUTransferBufferCreateInfo desc{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, upload_bytes};
        auto* larger = SDL_CreateGPUTransferBuffer(device, &desc);
        if (!larger) throw std::runtime_error(SDL_GetError());
        if (texture_upload) SDL_ReleaseGPUTransferBuffer(device, texture_upload);
        texture_upload = larger;
        texture_upload_capacity = desc.size;
        if (profile_end_ms) ++profile_texture_buffer_creates;
    }
    // SDL cycles the upload backing if a prior copy still references it.
    auto* pixels = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, texture_upload, true));
    if (!pixels) throw std::runtime_error(SDL_GetError());
    if (align_rows && (compressed || pitched))
    {
        for (unsigned i = 0; i < levels; ++i)
        {
            const auto [w, h, offset] = layout[i];
            const auto row = (w + block_width - 1) / block_width * element_bytes;
            const auto rows = (h + block_width - 1) / block_width;
            const auto pitch = footprints[i].pixels_per_row / block_width * element_bytes;
            const auto source_pitch = pitched ? unit.pitch : row;
            auto* output = pixels + footprints[i].offset;
            if (source_pitch == pitch)
                std::memcpy(output, source + offset, rows * pitch);
            else for (unsigned y = 0; y < rows; ++y)
                std::memcpy(output + y * pitch, source + offset + y * source_pitch, row);
        }
    }
    else if (compressed || pitched) std::memcpy(pixels, source, bytes);
    else for (unsigned level = 0; level < levels; ++level)
    {
        const auto [w, h, offset] = layout[level];
        auto* output = pixels + (align_rows ? footprints[level].offset : offset);
        const auto pitch = (align_rows ? footprints[level].pixels_per_row : w) * texel_bytes;
        if (texel_bytes == 1) unpack_texture_level<1>(output, pitch, source + offset, w, h, depth);
        else if (texel_bytes == 2) unpack_texture_level<2>(output, pitch, source + offset, w, h, depth);
        else unpack_texture_level<4>(output, pitch, source + offset, w, h, depth);
    }
    // Cache average linear RGB albedo once per texture upload for Path-Traced GI bounce.
    {
        auto srgb_to_lin = [](float c) -> float {
            c = std::clamp(c, 0.0f, 1.0f);
            return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        };
        auto rgb565_lin = [&](uint16_t c) -> std::array<float, 3> {
            return {
                srgb_to_lin(float((c >> 11) & 31u) * (1.0f / 31.0f)),
                srgb_to_lin(float((c >> 5) & 63u) * (1.0f / 63.0f)),
                srgb_to_lin(float(c & 31u) * (1.0f / 31.0f))
            };
        };
        double sr = 0.0, sg = 0.0, sb = 0.0;
        unsigned samples = 0;
        const auto [w0, h0, off0] = layout[0];
        if (compressed && (block_bytes == 8 || block_bytes == 16))
        {
            const unsigned bx_n = (std::max)(1u, (w0 + 3u) / 4u);
            const unsigned by_n = (std::max)(1u, (h0 + 3u) / 4u);
            const unsigned step_x = (std::max)(1u, bx_n / 8u);
            const unsigned step_y = (std::max)(1u, by_n / 8u);
            const size_t c_off = (block_bytes == 16) ? 8u : 0u;
            for (unsigned by = 0; by < by_n; by += step_y)
            {
                for (unsigned bx = 0; bx < bx_n; bx += step_x)
                {
                    const size_t boff = size_t(off0) + (size_t(by) * bx_n + bx) * block_bytes;
                    if (boff + block_bytes > bytes) continue;
                    uint16_t c0 = 0, c1 = 0;
                    std::memcpy(&c0, source + boff + c_off, 2);
                    std::memcpy(&c1, source + boff + c_off + 2, 2);
                    const auto a0 = rgb565_lin(c0);
                    const auto a1 = rgb565_lin(c1);
                    sr += 0.5 * (a0[0] + a1[0]);
                    sg += 0.5 * (a0[1] + a1[1]);
                    sb += 0.5 * (a0[2] + a1[2]);
                    ++samples;
                }
            }
        }
        else if (!compressed && (texel_bytes == 4 || texel_bytes == 2))
        {
            const unsigned step_x = (std::max)(1u, w0 / 8u);
            const unsigned step_y = (std::max)(1u, h0 / 8u);
            const auto* mip0 = pixels + (align_rows ? footprints[0].offset : off0);
            const unsigned row_pitch = align_rows
                ? footprints[0].pixels_per_row * texel_bytes
                : (pitched ? unit.pitch : w0 * texel_bytes);
            for (unsigned py = 0; py < h0; py += step_y)
            {
                for (unsigned px = 0; px < w0; px += step_x)
                {
                    const size_t toff = size_t(py) * row_pitch + size_t(px) * texel_bytes;
                    if (toff + texel_bytes > upload_bytes) continue;
                    if (texel_bytes == 4)
                    {
                        const uint8_t* p = mip0 + toff;
                        sr += srgb_to_lin(float(p[2]) * (1.0f / 255.0f));
                        sg += srgb_to_lin(float(p[1]) * (1.0f / 255.0f));
                        sb += srgb_to_lin(float(p[0]) * (1.0f / 255.0f));
                        ++samples;
                    }
                    else
                    {
                        uint16_t v16 = 0;
                        std::memcpy(&v16, mip0 + toff, 2);
                        const auto a = rgb565_lin(v16);
                        sr += a[0];
                        sg += a[1];
                        sb += a[2];
                        ++samples;
                    }
                }
            }
        }
        if (samples > 0)
        {
            const float inv_n = 1.0f / float(samples);
            image.avg_linear_rgb = {
                std::clamp(float(sr) * inv_n, 0.02f, 0.95f),
                std::clamp(float(sg) * inv_n, 0.02f, 0.95f),
                std::clamp(float(sb) * inv_n, 0.02f, 0.95f)
            };
            image.avg_linear_valid = true;
            if (image.texture) texture_avg_albedo[image.texture] = image.avg_linear_rgb;
        }
    }
    SDL_UnmapGPUTransferBuffer(device, texture_upload);
    // Record the update between the preceding and following draws on the same queue.
    auto* commands = draw_commands();
    // The preceding group has now recorded any draws sampling the old glyph.
    if (image.glyph)
    {
        defer_or_release_texture(image.glyph);
        image.glyph = nullptr;
    }
    if (image.hd_sprite)
    {
        defer_or_release_texture(image.hd_sprite);
        image.hd_sprite = nullptr;
        image.hd_sprite_id = 0;
        image.hd_sprite_greek = false;
    }
    auto* pass = SDL_BeginGPUCopyPass(commands);
    if (!pass)
    {
        const std::string error = SDL_GetError();
        cancel_draws();
        throw std::runtime_error(error);
    }
    // SDL 3.4 passes this extent to D3D12's placed subresource footprint.
    // A sub-block mip occupies a full BC block there; Vulkan uses the logical extent.
    const bool block_footprint = compressed && direct3d;
    const auto transfer_extent = [block_footprint](unsigned size) {
        return block_footprint ? (size + 3u) & ~3u : size;
    };
    for (unsigned level = 0; level < levels; ++level)
    {
        const auto [w, h, offset] = layout[level];
        auto from = footprints[level];
        from.transfer_buffer = texture_upload;
        if (!align_rows)
        {
            from.offset = offset;
            if (pitched) from.pixels_per_row = unit.pitch / texel_bytes;
        }
        SDL_GPUTextureRegion to{};
        to.texture = image.texture;
        to.mip_level = level;
        to.w = transfer_extent(w);
        to.h = transfer_extent(h);
        to.d = depth;
        SDL_UploadToGPUTexture(pass, &from, &to, level == 0);
    }
    SDL_EndGPUCopyPass(pass);
    if (++pending_draw_count >= max_draws_per_submission) submit_draws();
    if (!verified_mip_chain && compressed && levels > 1 && check_geometry)
    {
        // Copy the actual subresources back with D3D12-compatible row and placement alignment.
        std::array<SDL_GPUTextureTransferInfo, 15> destinations{};
        uint32_t total = 0;
        for (unsigned i = 0; i < levels; ++i)
        {
            const auto [w, h, offset] = layout[i];
            const unsigned pitch = ((((w + 3) / 4 * block_bytes) + 255) / 256) * 256;
            destinations[i].pixels_per_row = pitch / block_bytes * 4;
            destinations[i].offset = (total + 511) & ~511u;
            total = destinations[i].offset + pitch * ((h + 3) / 4);
        }
        SDL_GPUTransferBufferCreateInfo desc{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, total};
        const auto release = [this](SDL_GPUTransferBuffer* b) { SDL_ReleaseGPUTransferBuffer(device, b); };
        std::unique_ptr<SDL_GPUTransferBuffer, decltype(release)> readback(SDL_CreateGPUTransferBuffer(device, &desc), release);
        if (!readback) throw std::runtime_error(SDL_GetError());
        auto* cmd = acquire_commands();
        if (!cmd) throw std::runtime_error(SDL_GetError());
        auto* copy = SDL_BeginGPUCopyPass(cmd);
        if (!copy)
        {
            const std::string error = SDL_GetError();
            SDL_CancelGPUCommandBuffer(cmd);
            throw std::runtime_error(error);
        }
        for (unsigned i = 0; i < levels; ++i)
        {
            SDL_GPUTextureRegion region{};
            region.texture = image.texture;
            region.mip_level = i;
            region.w = transfer_extent(layout[i].width);
            region.h = transfer_extent(layout[i].height);
            region.d = 1;
            destinations[i].transfer_buffer = readback.get();
            SDL_DownloadFromGPUTexture(copy, &region, &destinations[i]);
        }
        SDL_EndGPUCopyPass(copy);
        auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (!fence) throw std::runtime_error(SDL_GetError());
        const bool ready = SDL_WaitForGPUFences(device, true, &fence, 1);
        SDL_ReleaseGPUFence(device, fence);
        if (!ready) throw std::runtime_error(SDL_GetError());
        const auto* data = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(device, readback.get(), false));
        if (!data) throw std::runtime_error(SDL_GetError());
        bool matched = true;
        for (unsigned i = 0; i < levels; ++i)
        {
            const auto [w, h, offset] = layout[i];
            const unsigned row = (w + 3) / 4 * block_bytes;
            const unsigned pitch = destinations[i].pixels_per_row / 4 * block_bytes;
            for (unsigned y = 0; y < (h + 3) / 4; ++y)
                matched &= !std::memcmp(data + destinations[i].offset + y * pitch, source + offset + y * row, row);
        }
        SDL_UnmapGPUTransferBuffer(device, readback.get());
        if (!matched) throw std::runtime_error("Xbox compressed mip chain differs from guest memory");
        verified_mip_chain = levels;
    }
    if (profile_end_ms) ++profile_texture_uploads;
    image.pixels.resize(bytes);
    ++texture_revisions[image.texture];
    std::memcpy(image.pixels.data(), source, bytes);
    image.mip0_hash_valid = false;
    image.hd_pbr_resolved = false;
    image.hd_pbr_cached = {};
    image.write_protected = armed;
    image.validated_write = armed ? texture_write_epoch : 0;
    return resolve_output();
}

SDL_GPUTexture* XboxGraphics::preview_cube(Cpu& cpu, const TextureUnit& unit, bool periodic, bool* refreshed, bool* is_rendered_cube)
{
    if (is_rendered_cube) *is_rendered_cube = false;
    // Each single-level RGB565 face occupies its own aligned region, ordered
    // +X,-X,+Y,-Y,+Z,-Z. The career showroom uses larger faces than the grid.
    const unsigned side = 1u << ((unit.format >> 20) & 15);
    const unsigned height = 1u << ((unit.format >> 24) & 15);
    const uint64_t face_bytes = uint64_t(side) * side * 2;
    if ((unit.format & 0xf00fffff) != 0x1052d || height != side || face_bytes < 128 ||
        uint64_t(unit.offset) + face_bytes * 6 > (64u << 20))
    {
        std::ostringstream detail;
        detail << "Xbox preview cube descriptor 0x" << std::hex << unit.format << ", offset 0x" << unit.offset
               << ", filter 0x" << unit.filter;
        cpu.stop(cpu.eip, detail.str().c_str());
    }
    auto& cached = preview_cubes[{unit.offset, unit.format, uint32_t(periodic)}];
    auto& cube = cached.texture;
    if (!cube)
    {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_CUBE;
        info.format = SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        info.width = info.height = side;
        info.layer_count_or_depth = 6;
        info.num_levels = 1;
        cube = SDL_CreateGPUTexture(device, &info);
        if (!cube) throw std::runtime_error(SDL_GetError());
    }
    decltype(cached.faces) revisions{};
    if (cached.rendered_revisions[0])
    {
        if (is_rendered_cube) *is_rendered_cube = true;
        if (profile_end_ms) ++profile_rendered_cubes;
        // Once all six render targets exist, their textures and revision-map
        // nodes live until device teardown. Every GPU write advances the node.
        if (periodic && reflection_frame - cached.updated_at < 60) return cube;
        bool changed = false;
        for (unsigned i = 0; i < revisions.size(); ++i)
        {
            revisions[i] = {cached.faces[i].first, *cached.rendered_revisions[i]};
            changed |= revisions[i].second != cached.faces[i].second;
        }
        if (!changed) return cube;
        if (periodic && refreshed) *refreshed = true;
    }
    else
    {
        decltype(cached.rendered_revisions) counters{};
        bool rendered_cube = true;
        for (unsigned i = 0; i < revisions.size(); ++i)
        {
            auto face = unit;
            face.offset += uint32_t(face_bytes * i);
            auto found = offscreen_surfaces.find({face.offset, 5, unit.format});
            SDL_GPUTexture* source;
            if (found != offscreen_surfaces.end()) source = found->second;
            else
            {
                rendered_cube = false;
                face.format &= ~4u;
                source = upload_guest_texture(cpu, face);
            }
            counters[i] = &texture_revisions[source];
            revisions[i] = {source, *counters[i]};
        }
        if (rendered_cube)
        {
            cached.rendered_revisions = counters;
            if (is_rendered_cube) *is_rendered_cube = true;
        }
        if (cached.faces == revisions) return cube;
    }
    cached.updated_at = reflection_frame;
    last_gpu_pass = "preview_cube_copy";
    // Keep the face renders, their copies and the subsequent cube sample in GPU order.
    auto* command = draw_commands();
    auto* pass = SDL_BeginGPUCopyPass(command);
    if (!pass)
    {
        const std::string error = SDL_GetError();
        cancel_draws();
        throw std::runtime_error(error);
    }
    for (unsigned i = 0; i < revisions.size(); ++i)
    {
        if (cached.faces[i] == revisions[i]) continue;
        SDL_GPUTextureLocation from{}, to{};
        from.texture = revisions[i].first;
        to.texture = cube;
        to.layer = i;
        SDL_CopyGPUTextureToTexture(pass, &from, &to, side, side, 1, false);
    }
    SDL_EndGPUCopyPass(pass);
    if (++pending_draw_count >= max_draws_per_submission) submit_draws();
    cached.faces = revisions;
    return cube;
}

void XboxGraphics::begin_indexed_material(Cpu& cpu, bool car, const XboxCarMesh& mesh)
{
    car_submission_count += car;
    indexed_material = 0;
    if (live_reflections && !garage_capture && !use_shadows && !use_shafts && !use_rtgi && !use_gtao && !showroom_ao_probe && !use_track_lighting && !use_pbr && !check_pbr && !check_geometry && !use_road_paint && !check_road_paint && !use_motion_blur && temporal_provider == "off") return;
    const auto caller = cpu.rd32(cpu.r[4]);
    if (caller == 0x171ad9 || caller == 0x171c8d || caller == 0x171d91)
    {
        indexed_material = cpu.r[7]; // EDI at the three original material-mesh call sites.
        indexed_material_thread = cpu.fs_base;
        indexed_car = car;
        indexed_mesh = car ? mesh : XboxCarMesh{};
        if (car)
        {
            indexed_motion_car = true;
            indexed_motion_mesh = mesh;
        }
        else if (deferred_motion_stack && cpu.fs_base == deferred_motion_thread &&
                 cpu.r[4] < deferred_motion_stack && cpu.r[7] == deferred_motion_material)
        {
            indexed_car = true;
            indexed_mesh = deferred_motion_mesh;
            indexed_motion_car = true;
            indexed_motion_mesh = deferred_motion_mesh;
        }
        else
        {
            indexed_motion_car = false;
            indexed_motion_mesh = {};
        }
    }
}

void XboxGraphics::pack_shader_light(const std::array<float, 29>& source, unsigned type, ShaderLight& light)
{
    light = {};
    std::copy_n(&source[0], 3, light.ambient.begin());
    std::copy_n(&source[3], 3, light.diffuse.begin());
    std::copy_n(&source[6], 3, light.specular.begin());
    if (type == 3)
    {
        // Positional lights compute their halfway vector in the shader.
        // Carry the spot falloff, direction and offset in those slots.
        std::copy_n(&source[16], 3, light.half_vector.begin());
        std::copy_n(&source[19], 3, light.direction.begin());
        light.half_vector[3] = source[22];
    }
    else
    {
        std::copy_n(&source[10], 3, light.half_vector.begin());
        std::copy_n(&source[13], 3, light.direction.begin());
    }
    std::copy_n(&source[23], 3, light.position.begin());
    std::copy_n(&source[26], 3, light.attenuation.begin());
    light.position[3] = source[9];
    light.direction[3] = float(type);
}

void XboxGraphics::prepare_shader_lights(bool suppress_spots)
{
    if (!shader_lights_dirty && shader_lights_suppressed_spots == suppress_spots)
    {
        if (profile_end_ms) ++profile_light_reuses;
        return;
    }
    shader_light_count = 0;
    for (unsigned i = 0; i < light_parameters.size(); ++i)
    {
        const unsigned type = (light_mask >> (2 * i)) & 3;
        if (!type) continue;
        if (type == 3 && suppress_spots) continue;
        pack_shader_light(light_parameters[i], type, shader_lights[shader_light_count++]);
    }
    shader_lights_dirty = false;
    shader_lights_suppressed_spots = suppress_spots;
    ++shader_lights_revision;
    if (profile_end_ms) ++profile_light_rebuilds;
}

XboxGraphics::MaterialProgram XboxGraphics::material_program(bool fixed, bool points) const
{
    MaterialProgram program;
    program.control = combiner_control;
    program.texture_stages = shader_stages;
    program.flags = unsigned(fixed) | (unsigned(points) << 1);
    for (size_t i = 0; i < combiners.size(); ++i)
    {
        const auto& stage = combiners[i];
        program.stages[i] = {stage.rgb_inputs, stage.alpha_inputs, stage.rgb_outputs, stage.alpha_outputs};
    }
    // Three filter patterns specialize C0 == white. All other factor values
    // are live shader inputs and do not change the material program.
    for (unsigned i = 3; i <= 5; ++i)
        program.flags |= unsigned(combiners[i].factor0 == UINT32_MAX) << i;
    return program;
}

void XboxGraphics::MaterialState::decode(const MaterialProgram& program)
{
    const auto& prog_stages = program.stages;
    const auto prog_control = program.control, prog_textures = program.texture_stages;
    const bool fixed = (program.flags & 1) != 0, points = (program.flags & 2) != 0;
    const auto& stage = prog_stages[0];
    // Single-stage and T0-only combiners never sample stages 1..3; draws like
    // skidmarks (0x154650) and sparks (0x159d40) leave prior stage bindings live
    // (e.g. stage 3 left bound by point-sprite particles 0x17bdd0).
    const bool stage0_2d = (prog_textures & 0x1fu) == 1u;
    squared_color = prog_control == 1 && stage0_2d && stage.rgb_inputs == 0x04040000 && stage.alpha_inputs == 0x14140000;
    diffuse = squared_color || ((!prog_textures || prog_control == 1) && stage.rgb_inputs == 0x04200000 && stage.alpha_inputs == 0x14200000);
    vertex_alpha = prog_control == 1 && stage0_2d && stage.rgb_inputs == 0x08040000 && stage.alpha_inputs == 0x2014;
    modulate = prog_control == 1 && stage0_2d &&
        stage.rgb_inputs == 0x08040000 && stage.alpha_inputs == 0x18140000;
    texture_rgb = prog_control == 1 && stage0_2d &&
        stage.rgb_inputs == 0x08200000 && stage.alpha_inputs == 0x14200000;
    texture_rgb_modulated_alpha = prog_control == 1 && stage0_2d &&
                                             stage.rgb_inputs == 0x08200000 &&
                                             stage.alpha_inputs == 0x18140000;
    const auto matches = [&](unsigned i, uint32_t rgb, uint32_t rgb_out, uint32_t alpha, uint32_t alpha_out) {
        const auto& s = prog_stages[i];
        return s.rgb_inputs == rgb && s.rgb_outputs == rgb_out && s.alpha_inputs == alpha && s.alpha_outputs == alpha_out;
    };
    four_tap = !fixed && prog_control == 0x11103 && prog_textures == 0x8421 &&
        matches(0, 0xc1c8c2c9, 0x10c00, 0xd1d8d2d9, 0x10c00) &&
        matches(1, 0xc1cac2cb, 0x10d00, 0xd1dad2db, 0x10d00) &&
        matches(2, 0xcc20cd20, 0x30c00, 0xdc30dd30, 0x30c00);
    preview_color = prog_control == 0x11104 && prog_textures == 1 &&
        matches(0, 0xc8c10000, 0x820c0, 0, 0) && matches(1, 0x0cc1c22c, 0xc00, 0x1cd1d23c, 0xc00) &&
        matches(2, 0x01ccc821, 0xc00, 0x11dcd831, 0xc00) && matches(3, 0, 0, 0xdcd41010, 0xc0);
    negative_filter = !fixed && prog_control == 0x11103 && prog_textures == 1 &&
        matches(0, 0xc8c10000, 0x820c0, 0, 0) && matches(1, 0xcc208120, 0xc00, 0xdc309130, 0xc00) &&
        matches(2, 0xc8202820, 0x4c00, 0xd8303830, 0x4c00);
    print_filter = !fixed && prog_control == 0x11105 && prog_textures == 1 &&
        matches(0, 0xc8c10000, 0x820c0, 0, 0) && matches(1, 0xcc208120, 0xc00, 0xdc309130, 0xc00) &&
        matches(2, 0xc220c120, 0x4c00, 0xd230d130, 0x4c00) &&
        matches(3, 0xca20c120, 0xa00, 0xda30d130, 0xa00) && (program.flags & (1u << 3)) &&
        matches(4, 0xccca0000, 0xc0, 0xdcda1010, 0xc0);
    const bool subtract_texels = !fixed && prog_textures == 0x21 && matches(0, 0xc820c940, 0x900, 0xd830d950, 0x900);
    const auto white_product = [&](unsigned i) {
        return matches(i, 0xca20c120, 0xa00, 0xda30d130, 0xa00) && (program.flags & (1u << i)) &&
               matches(i + 1, 0xccca0000, 0xc0, 0xdcda1010, 0xc0);
    };
    emboss_filter = subtract_texels && prog_control == 0x11105 &&
        matches(1, 0xc9c10000, 0x820c0, 0, 0) && matches(2, 0xccc120c2, 0xc00, 0xdcd130d2, 0xc00) && white_product(3);
    const bool clear_filter = subtract_texels && prog_control == 0x11106 &&
        matches(1, 0xc9c10000, 0xa20c0, 0, 0) && matches(2, 0xccc10000, 0x100c0, 0xdcd11010, 0x100c0) &&
        matches(3, 0xcccc0000, 0x820c0, 0, 0) && white_product(4);
    edge_filter = emboss_filter || clear_filter;
    glare_sum = !fixed && prog_control == 2 && prog_textures == 0x21 &&
        matches(0, 0x08200000, 0xc00, 0x11200000, 0xc00) && matches(1, 0x0920200c, 0xc00, 0x1c200000, 0xc00);
    glare_extract = !fixed && prog_control == 0x11107 && prog_textures == 1 &&
        matches(0, 0xc8c10000, 0x820c0, 0, 0) && matches(1, 0xc8200000, 0xc0, 0, 0) &&
        matches(2, 0xcc20c140, 0xc00, 0xdc30d150, 0xc00) &&
        matches(3, 0x0cc10000, 0x820d0, 0, 0) && (program.flags & (1u << 3)) &&
        matches(4, 0xcd20dc20, 0xc00, 0xdd30dc30, 0xc00) &&
        matches(5, 0xcc208120, 0xc00, 0xdc309130, 0xc00) && (program.flags & (1u << 5)) &&
        matches(6, 0xc120c820, 0x4c00, 0xd130d830, 0x4c00);
    // Point replacement supplies T3; previous stage settings survive the course draw.
    point_sprite = points && (prog_textures >> 15) == 1 &&
        matches(0, 0x040b0000, 0xc00, 0x141b0000, 0xc00);
    double_rgb = prog_control == 1 && modulate && stage.rgb_outputs == 0x10c00 && stage.alpha_outputs == 0xc00;
    constant_alpha = fixed && stage0_2d && prog_control == 2 &&
        matches(0, 0x08040000, 0xc00, 0x18140000, 0xc00) && matches(1, 0x200c, 0xc00, 0x111c0000, 0xc00);
    texture_rgba = fixed && stage0_2d && prog_control == 1 &&
        matches(0, 0x08200000, 0xc00, 0x18200000, 0xc00);
    add_primary_texture = matches(0, 0x08202004, 0xc00, 0x2014, 0xc00);
    single_add = fixed && stage0_2d && prog_control == 1 && add_primary_texture;
    interpolate_texture = fixed && stage0_2d && prog_control == 1 &&
        matches(0, 0x08113104, 0xc00, 0x2014, 0xc00);
    single = double_rgb || constant_alpha || texture_rgba || interpolate_texture || single_add || (prog_control == 1 && (diffuse || modulate || vertex_alpha || texture_rgb || texture_rgb_modulated_alpha || point_sprite) &&
                        stage.rgb_outputs == 0xc00 && stage.alpha_outputs == 0xc00);
    // The second stage multiplies R0 by V0, without reading T1.
    repeat_diffuse = fixed && prog_control == 2 && stage0_2d &&
        matches(0, 0x08040000, 0xc00, 0x18140000, 0xc00) && matches(1, 0x040c0000, 0xc00, 0x141c0000, 0xc00);
    texture_then_diffuse = fixed && prog_control == 2 && stage0_2d &&
        matches(0, 0x08200000, 0xc00, 0x18200000, 0xc00) && matches(1, 0x040c0000, 0xc00, 0x141c0000, 0xc00);
    // Each reflection stage either adds its sample or interpolates with the shared C0 alpha.
    blend_first = matches(1, 0x0911310c, 0xc00, 0x201c, 0xc00);
    const bool add_first = matches(1, 0x0920200c, 0xc00, 0x201c, 0xc00);
    blend_second = matches(2, 0x0a11310c, 0xc00, 0x201c, 0xc00);
    const bool add_second = matches(2, 0x0a20200c, 0xc00, 0x201c, 0xc00);
    add_secondary_alpha = matches(1, 0x0920200c, 0xc00, 0x151c0000, 0xc00);
    projector_detail = fixed && prog_control == 3 && prog_textures == 0x422 &&
        matches(2, 0x0a0c0000, 0xc00, 0x1a1c0000, 0xc00) && add_primary_texture &&
        matches(1, 0x090c0000, 0xc00, 0x191c0000, 0xc00);
    dual_projector_detail = prog_control == 4 && prog_textures == 0x8442 &&
        matches(3, 0x0b0c0000, 0xc00, 0x1b1c0000, 0xc00);
    dual_projector = fixed && ((prog_control == 3 && prog_textures == 0x442) || dual_projector_detail) &&
        add_primary_texture && add_first && matches(2, 0x0a0c0000, 0xc00, 0x1a1c0000, 0xc00);
    projector_only = fixed && prog_control == 1 && (prog_textures & 0x1fu) == 2u && add_primary_texture;
    projector = projector_only || dual_projector || projector_detail || (fixed && prog_control == 2 && prog_textures == 0x22 && add_primary_texture &&
        matches(1, 0x090c0000, 0xc00, 0x191c0000, 0xc00));
    pair_then_primary = fixed && prog_control == 3 && (prog_textures == 0x421 || prog_textures == 0x463) &&
        matches(0, 0x08113104, 0xc00, 0x2014, 0xc00) && add_first &&
        matches(2, 0x040c0000, 0xc00, 0x141c0000, 0xc00);
    reflection_pair = pair_then_primary || (fixed && prog_control == 2 && (prog_textures == 0x63 || prog_textures == 0x21) &&
        ((matches(0, 0x08113104, 0xc00, 0x2014, 0xc00) && (blend_first || add_first || add_secondary_alpha)) ||
         (add_primary_texture && blend_first)));
    // Stage zero combines primary with the UV base. Each reflection stage
    // feeds the previous RGB into its own addition or C0.a interpolation.
    mix_raw_base = matches(0, 0x08200000, 0xc00, 0x18200000, 0xc00);
    // This showroom material blends the primary with cube T0 before
    // multiplying by its UV base T1. T2 and T3 then blend and add.
    cube_before_base = fixed && prog_control == 4 && (prog_textures == 0x18c23 || prog_textures == 0x8421) &&
        matches(0, 0x08113104, 0xc00, 0x2014, 0xc00) &&
        matches(1, 0x090c0000, 0xc00, 0x191c0000, 0xc00) && blend_second &&
        matches(3, 0x0b20200c, 0xc00, 0x201c, 0xc00);
    textured_three_reflections = cube_before_base || (fixed && prog_control == 4 && (prog_textures == 0x18c61 || prog_textures == 0x8421) &&
        (mix_raw_base || add_primary_texture || matches(0, 0x08040000, 0xc00, 0x18140000, 0xc00)) &&
        (add_first || blend_first) && (add_second || blend_second) && matches(3, 0x0b20200c, 0xc00, 0x201c, 0xc00));
    textured_three_planar = textured_three_reflections && prog_textures == 0x8421;
    // Both UV textures modulate primary RGBA. The two reflections then
    // interpolate and add RGB, using cubes in Chronicle and 2D maps in Watch.
    detail_reflections = fixed && prog_control == 4 && (prog_textures == 0x18c21 || prog_textures == 0x8421) &&
        matches(0, 0x08040000, 0xc00, 0x18140000, 0xc00) && matches(1, 0x090c0000, 0xc00, 0x191c0000, 0xc00) &&
        blend_second && matches(3, 0x0b20200c, 0xc00, 0x201c, 0xc00);
    single_cube = fixed && prog_control == 1 && (prog_textures & 0x1fu) == 3u &&
        (add_primary_texture || matches(0, 0x08113104, 0xc00, 0x2014, 0xc00));
    triple_cube = fixed && prog_control == 3 && prog_textures == 0xc63 &&
        matches(0, 0x08113104, 0xc00, 0x2014, 0xc00) && (blend_first || add_first) && (blend_second || add_second);
    planar_pair = (pair_then_primary && prog_textures == 0x421) || (reflection_pair && prog_textures == 0x21);
    reflection_only = reflection_pair || single_cube || triple_cube;
    decal = fixed && prog_control == 2 && prog_textures == 0x21 &&
        (matches(0, 0x08040000, 0xc00, 0x18140000, 0xc00) || matches(0, 0x08040000, 0x10c00, 0x18140000, 0xc00)) &&
        matches(1, 0x0919390c, 0xc00, 0x201c, 0xc00);
    detail_then_primary = prog_control == 3 && prog_textures == 0x421 &&
        matches(2, 0x040c0000, 0xc00, 0x141c0000, 0xc00);
    detail_modulate = fixed && ((prog_control == 2 && prog_textures == 0x21) || detail_then_primary) &&
        (matches(0, 0x08040000, 0xc00, 0x18140000, 0xc00) || matches(0, 0x08040000, 0x10c00, 0x18140000, 0xc00)) &&
        matches(1, 0x090c0000, 0xc00, 0x191c0000, 0xc00);
    double_detail = detail_modulate && stage.rgb_outputs == 0x10c00;
    mix_modulated_base = matches(0, 0x08040000, 0xc00, 0x18140000, 0xc00);
    const bool mix_rgba = matches(1, 0x0911310c, 0xc00, 0x1911311c, 0xc00);
    blended_base_cube = fixed && prog_control == 4 && (prog_textures == 0x18421 || prog_textures == 0x8421) &&
        mix_raw_base && mix_rgba && matches(2, 0x040c0000, 0xc00, 0x141c0000, 0xc00) &&
        matches(3, 0x0b11310c, 0xc00, 0x201c, 0xc00);
    two_texture_blend = fixed && prog_control == 2 && prog_textures == 0x21 && mix_raw_base && mix_rgba;
    texture_mix = two_texture_blend || detail_modulate || decal || (fixed && prog_control == 3 && prog_textures == 0x421 &&
        (mix_modulated_base || mix_raw_base) && mix_rgba &&
        matches(2, 0x040c0000, 0xc00, 0x141c0000, 0xc00));
    pair_before_texture = fixed && prog_control == 3 && (prog_textures == 0x463 || prog_textures == 0x421) &&
        matches(0, 0x08113104, 0xc00, 0x2014, 0xc00) && matches(1, 0x0920200c, 0xc00, 0x201c, 0xc00) &&
        matches(2, 0x0a0c0000, 0xc00, 0x1a1c0000, 0xc00);
    planar_pair_before_texture = pair_before_texture && prog_textures == 0x421;
    // Watch previews can use projected 2D reflections on either side of a UV texture.
    const bool planar_texture_planar = fixed && prog_control == 3 && prog_textures == 0x421 &&
        matches(0, 0x08113104, 0xc00, 0x2014, 0xc00) && matches(1, 0x090c0000, 0xc00, 0x191c0000, 0xc00) &&
        (matches(2, 0x0a20200c, 0xc00, 0x201c, 0xc00) || matches(2, 0x0a20200c, 0xc00, 0x151c0000, 0xc00));
    reflected_base = fixed && !planar_texture_planar && !pair_before_texture && !pair_then_primary && (prog_textures == 0x61 || prog_textures == 0xc61 || prog_textures == 0x421) &&
        matches(0, 0x08113104, 0xc00, 0x2014, 0xc00);
    // T1 is enabled but unused. The Sports 800 samples two cubes in T2/T3;
    // the event 5 gift uses the same prog_stages with two projected 2D textures.
    repeated_primary = mix_modulated_base;
    late_reflection_pair = fixed && prog_control == 4 && (prog_textures == 0x18c21 || prog_textures == 0x8421) &&
        (mix_raw_base || repeated_primary) && matches(1, 0x040c0000, 0xc00, 0x141c0000, 0xc00) &&
        blend_second && matches(3, 0x0b20200c, 0xc00, 0x201c, 0xc00);
    // Champion grid material: T0 + V0 biased by -0.5, followed by
    // interpolation with cube T1 and addition of cube T2.
    biased_base = fixed && prog_control == 3 && (prog_textures == 0xc61 || prog_textures == 0x421) &&
        matches(0, 0x08202004, 0x8c00, 0x2014, 0xc00) && blend_first && add_second;
    added_base = fixed && prog_control == 3 && (prog_textures == 0xc61 || prog_textures == 0x421) &&
        add_primary_texture && blend_first && add_second;
    squared_reflection_base = fixed && prog_control == 3 && (prog_textures == 0xc61 || prog_textures == 0x421) &&
        matches(0, 0x04040000, 0xc00, 0x14140000, 0xc00) && blend_first && add_second;
    reflections_then_primary = fixed && prog_control == 4 && (prog_textures == 0x8421 || prog_textures == 0x8c61) &&
        (mix_raw_base || mix_modulated_base) && blend_first && add_second && matches(3, 0x040c0000, 0xc00, 0x141c0000, 0xc00);
    const bool planar_then_primary = reflections_then_primary && prog_textures == 0x8421;
    unlit_reflection_base = fixed && prog_control == 3 && (prog_textures == 0xc61 || prog_textures == 0x421) &&
        mix_raw_base && blend_first && add_second;
    // The unused Veyron samples cubes in T1 and T3. Stage two uses primary
    // color and the preceding sum, with no fetch from the enabled T2.
    cube_primary_cube = fixed && prog_control == 4 && (prog_textures == 0x18461 || prog_textures == 0x8421) &&
        mix_raw_base && add_first && matches(2, 0x040c0000, 0xc00, 0x141c0000, 0xc00) &&
        matches(3, 0x0b11310c, 0xc00, 0x201c, 0xc00);
    reflective_texture = cube_primary_cube || unlit_reflection_base || reflections_then_primary || squared_reflection_base || added_base || biased_base || late_reflection_pair || (fixed && prog_control == 3 && (prog_textures == 0xc61 || prog_textures == 0x421) &&
        (reflected_base || matches(0, 0x08040000, 0xc00, 0x18140000, 0xc00)) &&
        (blend_first || add_first) && (blend_second || add_second));
    masked_highlight_alpha = matches(4, 0, 0, 0xddd51010, 0xc0);
    masked_texture = fixed && prog_control == 0x11105 && (prog_textures == 0x18c21 || prog_textures == 0x8421) &&
        matches(0, 0, 0, 0xc9d130c1, 0xc00) && matches(1, 0xc520cb20, 0x500, 0xd530db30, 0x500) &&
        matches(2, 0xc8c40000, 0xd0, 0xd8d41010, 0xd0) && matches(3, 0x1ccacd3c, 0xc00, 0x1cdadd3c, 0xc00) &&
        (matches(4, 0, 0, 0xdd301010, 0xc0) || masked_highlight_alpha);
    const bool masked_plain = fixed && prog_control == 0x11104 && (prog_textures == 0xc61 || prog_textures == 0x421) &&
        matches(0, 0, 0, 0xc8d130c1, 0xc00) && matches(1, 0xc520ca20, 0x500, 0xd530da30, 0x500) &&
        matches(2, 0x1cc9c43c, 0xc00, 0x1cd9d43c, 0xc00) &&
        (matches(3, 0, 0, 0xd4301010, 0xc0) || matches(3, 0, 0, 0xd4d51010, 0xc0));
    additive_base = fixed && prog_control == 2 && (prog_textures == 0x61 || prog_textures == 0x21) && add_primary_texture && blend_first;
    // Some showroom bodies multiply the UV base by primary in stage one.
    // Only the cube in T2 contributes to the result of the third stage.
    const bool late_single_cube = fixed && prog_control == 3 && (prog_textures == 0xc21 || prog_textures == 0x421) &&
        mix_raw_base && matches(1, 0x040c0000, 0xc00, 0x141c0000, 0xc00) && add_second;
    skip_unused_t1 = late_reflection_pair || late_single_cube;
    single_reflection = late_single_cube || additive_base || (fixed && prog_control == 2 && (prog_textures == 0x61 || prog_textures == 0x21) &&
        matches(0, 0x08040000, 0xc00, 0x18140000, 0xc00) && (blend_first || add_first));
    const bool planar_then_cube = reflected_base && prog_control == 2 && prog_textures == 0x61 && (blend_first || add_first);
    planar_detail = single_reflection && (prog_textures == 0x21 || (late_single_cube && prog_textures == 0x421));
    reflection_before_texture = planar_texture_planar || (fixed && ((prog_control == 2 && (prog_textures == 0x23 || prog_textures == 0x21)) ||
                                              (prog_control == 3 && prog_textures == 0xc23)) &&
        matches(0, 0x08113104, 0xc00, 0x2014, 0xc00) && matches(1, 0x090c0000, 0xc00, 0x191c0000, 0xc00));
    reflection_then_texture = reflection_before_texture && prog_control == 2;
    const bool planar_before_texture = reflection_then_texture && prog_textures == 0x21;
    planar_detail_reflections = detail_reflections && prog_textures == 0x8421;
    planar_masked_plain = masked_plain && prog_textures == 0x421;
    planar_masked_texture = masked_texture && prog_textures == 0x8421;
    planar_blended_base = blended_base_cube && prog_textures == 0x8421;
    planar_reflections = planar_detail_reflections || planar_masked_plain || planar_masked_texture || planar_blended_base || planar_texture_planar || planar_then_primary || planar_before_texture || planar_pair_before_texture || textured_three_planar || planar_pair || planar_detail || (reflective_texture && prog_textures == 0x421) || (cube_primary_cube && prog_textures == 0x8421) || (late_reflection_pair && prog_textures == 0x8421);
    three_planar = reflected_base && planar_reflections;
    reflection_texture_reflection = reflection_before_texture && prog_control == 3 &&
        (matches(2, 0x0a20200c, 0xc00, 0x201c, 0xc00) ||
         matches(2, 0x0a20200c, 0xc00, 0x151c0000, 0xc00));
    reflections = blended_base_cube || detail_reflections || reflection_then_texture || textured_three_reflections || planar_then_cube || pair_before_texture || reflection_texture_reflection || single_reflection || masked_texture || reflection_only || reflective_texture || masked_plain;
    // Variants reflect the actual 2D/cube sampler types required by SDL.
    struct FragmentShader { bool selected; const char* name; unsigned samplers; };
    const FragmentShader shaders[]{
        {four_tap, "xbox_four_tap", 4},
        {planar_before_texture || planar_pair || planar_detail, "xbox_planar_pair", 2},
        {textured_three_planar || planar_detail_reflections || planar_masked_texture, "xbox_textured_three_planar", 4},
        {planar_reflections, "xbox_planar_reflections", 3},
        {textured_three_reflections, "xbox_textured_three_cubes", 4},
        {triple_cube, "xbox_triple_cube", 3},
        {texture_mix || edge_filter || glare_sum, "xbox_texture_mix", 2},
        {projector_only, "xbox_projector_only", 1},
        {dual_projector && dual_projector_detail, "xbox_dual_projector_detail", 4},
        {dual_projector, "xbox_dual_projector", 3},
        {projector_detail, "xbox_projector_detail", 3},
        {projector, "xbox_projector", 2},
        {single_cube, "xbox_single_cube", 1},
        {reflection_then_texture || single_reflection || planar_then_cube, "xbox_single_reflection", 2},
        {blended_base_cube, "xbox_blended_base_cube", 3},
        {detail_reflections, "xbox_detail_reflections", 4},
        {masked_texture, "xbox_masked_reflections", 4},
        {reflection_pair, "xbox_cube_pair", 2},
        {reflections, "xbox_reflections", 3},
        {diffuse, "xbox_diffuse", 0},
        {true, "xbox_textured", 1},
    };
    shader_index = 0;
    while (!shaders[shader_index].selected) ++shader_index;
    shader_name = shaders[shader_index].name;
    sampler_count = shaders[shader_index].samplers;
    is_textured = !std::strcmp(shader_name, "xbox_textured");
    is_reflections = !std::strcmp(shader_name, "xbox_reflections");
    // The HLSL mode depends on the combiner program and two live draw flags.
    // Resolve the final overrides first, in descending priority.
    const auto fragment_mode = [&](bool gaussian_ramp, bool point_smoothing) -> float {
        if (masked_texture && masked_highlight_alpha) return 4.f;
        if (decal && stage.rgb_outputs == 0x10c00) return 22.f;
        if (single_add) return 13.f;
        if (interpolate_texture) return 23.f;
        if (texture_rgba) return 21.f;
        if (constant_alpha) return 19.f;
        if (texture_mix && !detail_modulate && !decal && mix_modulated_base) return 20.f;
        if (two_texture_blend) return 24.f;
        if (pair_then_primary) return 25.f;
        if (double_detail) return 16.f;
        if (repeat_diffuse) return 26.f;
        if (reflections_then_primary) return mix_modulated_base ? 36.f : 25.f;
        if (glare_extract) return 33.f;
        if (print_filter) return gaussian_ramp ? 29.f : 30.f;
        if (edge_filter) return emboss_filter ? 31.f : 32.f;
        if (glare_sum) return 34.f;
        if (negative_filter) return gaussian_ramp ? 27.f : 28.f;
        if (reflection_then_texture) return 17.f;
        if (pair_before_texture) return 14.f;
        if (((single_cube || reflection_pair) && add_primary_texture) || additive_base) return 13.f;
        if (fixed && points && point_smoothing) return 12.f;
        if (detail_modulate) return 18.f;
        if (decal) return 8.f;
        if (four_tap) return 7.f;
        if (reflection_texture_reflection) return prog_stages[2].alpha_inputs == 0x151c0000 ? 10.f : 6.f;
        if (squared_color) return 5.f;
        if (planar_pair && prog_stages[1].alpha_inputs == 0x151c0000) return 4.f;
        if (reflections && prog_stages[3].alpha_inputs == 0xd4d51010 && !reflective_texture) return 4.f;
        if (reflective_texture || planar_detail) return 3.f;
        if (double_rgb) return 16.f;
        if (gaussian_ramp) return 15.f;
        if (preview_color) return 2.f;
        if (texture_rgb_modulated_alpha) return 11.f;
        return float(texture_rgb);
    };
    fragment_modes = {fragment_mode(false, false), fragment_mode(false, true),
                      fragment_mode(true, false), fragment_mode(true, true)};
    for (unsigned enabled = 0; enabled < fragment_blend.size(); ++enabled)
    {
        auto& options = fragment_blend[enabled];
        options = {float(late_reflection_pair || blend_first), float(!late_reflection_pair && blend_second), biased_base ? 2.f : float(reflected_base), float(reflection_pair && add_secondary_alpha)};
        if (planar_detail_reflections) options[3] = 1;
        if (planar_masked_texture) options[3] = 2;
        if (projector) options[2] = float(enabled);
        if (late_reflection_pair && repeated_primary) options[3] = 1;
        if (added_base || (additive_base && prog_textures == 0x21)) options[2] = 3;
        if (squared_reflection_base) options[2] = 4;
        if (unlit_reflection_base) options[2] = 5;
        if (cube_primary_cube) options[2] = 6;
        if (planar_blended_base) options[2] = 7;
        if (textured_three_reflections) options[2] = cube_before_base ? 3.f : mix_raw_base ? 2.f : float(add_primary_texture);
        if (projector_detail || (dual_projector && dual_projector_detail)) options[1] = 1;
        if (dual_projector) options[3] = 1;
        if (detail_modulate && detail_then_primary) options[3] = 1;
    }
    slots = {};
    slots.first_reflection = (masked_texture || detail_reflections || blended_base_cube) ? 2 : reflection_only ? 0 : 1;
    slots.base_unit = point_sprite ? 3 : (pair_before_texture || dual_projector) ? 2 : ((projector && !projector_only) || reflection_before_texture || cube_before_base) ? 1 : 0;
    slots.second_uv = blended_base_cube || texture_mix || edge_filter || glare_sum || projector_detail || (dual_projector && dual_projector_detail) || detail_reflections;
    slots.detail_unit = dual_projector ? 3 : projector_detail ? 2 : 1;
    const unsigned cube_start = skip_unused_t1 ? 2 : slots.first_reflection;
    slots.matrix_units = {slots.base_unit,
        (reflection_before_texture || pair_before_texture || cube_before_base) ? 0u : blended_base_cube ? 3u : cube_start,
        cube_primary_cube ? 3u : pair_before_texture ? 1u : cube_start + 1,
        textured_three_reflections ? 3u : triple_cube ? 2u : 1u};
    if (reflections)
    {
        for (unsigned i = 0; i < sampler_count; ++i)
        {
            slots.texgen_modes[i] = reflected_base ? 0x8512 : pair_before_texture ? (i == 2 ? 0 : 0x8512) : reflection_before_texture ? (i == 1 ? 0 : 0x8512) :
                                  i >= slots.first_reflection ? 0x8512 : (detail_reflections || blended_base_cube) ? 0 : !i && (textured_three_reflections || single_reflection || reflective_texture || masked_texture) ? 0 : 0x8511;
            slots.texgen_units[i] = cube_primary_cube && i == 2 ? 3 : cube_before_base && i < 2 ? 1 - i : blended_base_cube && i == 2 ? 3 : skip_unused_t1 && i ? i + 1 : i;
            if (i >= slots.first_reflection)
                slots.reflection_units[i] = (cube_primary_cube && i == 2) || blended_base_cube ? 3 : skip_unused_t1 ? i + 1 : pair_before_texture ? i - 1 : (reflection_before_texture || cube_before_base) && i == 1 ? 0 : i;
        }
    }
}

const XboxGraphics::LitMaterial& XboxGraphics::lit_material(Cpu& cpu)
{
    const auto role = cpu.rd8(indexed_material + 0xe0);
    const auto flags = uint32_t(role) | (uint32_t(indexed_car) << 8) | (uint32_t(indexed_mesh.rotating_wheel()) << 9);
    LitMaterialInputs inputs{0, indexed_mesh.model, flags, 0, {}};
    std::memcpy(&inputs.shininess, cpu.host(indexed_material + 0x74), sizeof(inputs.shininess));
    std::memcpy(inputs.specular.data(), cpu.host(indexed_material + 0x54), sizeof(inputs.specular));
    if (cpu.rd32(indexed_material + 0x8c) && (cpu.rd32(indexed_material + 0x94) & 0xc000) != 0x4000)
        inputs.texture = cpu.rd32(indexed_material + 0x90);

    // Different guest meshes can request the same lighting response. Compare
    // every live input after selecting a candidate by value.
    uint32_t hash = (inputs.model * 31u + inputs.texture) * 31u + inputs.flags;
    hash = ((hash * 31u + inputs.shininess) * 31u + inputs.specular[0]) * 31u + inputs.specular[1];
    hash = (hash * 31u + inputs.specular[2]) * 2654435761u;
    auto& entry = lit_materials[(uint64_t(hash) * lit_materials.size()) >> 32];
    static_assert(sizeof(inputs) == 7 * sizeof(uint32_t));
    const bool hit = entry.valid && !std::memcmp(&entry.inputs, &inputs, sizeof(inputs));
    if (profile_end_ms) ++(hit ? profile_lit_material_hits : profile_lit_material_misses);
    if (hit && !check_geometry) return entry;

    sgt::host::MaterialEvidence mesh{};
    mesh.lit = true;
    mesh.car = indexed_car;
    mesh.model = inputs.model;
    mesh.rotating_wheel = indexed_mesh.rotating_wheel();
    mesh.texture = inputs.texture;
    std::memcpy(&mesh.shininess, &inputs.shininess, sizeof(float));
    std::array<float, 3> specular_values;
    std::memcpy(specular_values.data(), inputs.specular.data(), sizeof(specular_values));
    mesh.specular_strength = (std::max)({specular_values[0], specular_values[1], specular_values[2]});
    const auto authored = sgt::host::classify_pbr_material(mesh.car, false, role, sgt::host::PbrSurface::Unknown,
                                                           mesh.lit, mesh.shininess, mesh.specular_strength);
    const auto inferred = sgt::host::infer_pbr_material(mesh, authored);
    if (hit)
    {
        static_assert(sizeof(inferred.material) == sizeof(uint32_t) * 5);
        if (entry.authored != authored.surface || entry.inferred.confidence != inferred.confidence ||
            std::memcmp(&entry.inferred.material, &inferred.material, sizeof(inferred.material)))
            cpu.stop(cpu.eip, "Native lighting material differs from current mesh");
    }
    else entry = {inputs, authored.surface, inferred, true};
    return entry;
}

const XboxGraphics::UnlitMaterial& XboxGraphics::unlit_material(uint32_t texture, bool blended)
{
    const uint32_t flags = blended ? 0x40u : 0u;
    const uint32_t hash = (texture * 31u + flags) * 2654435761u;
    auto& entry = unlit_materials[(uint64_t(hash) * unlit_materials.size()) >> 32];
    if (entry.valid && entry.texture == texture && entry.flags == flags) return entry;
    sgt::host::MaterialEvidence mesh{};
    mesh.lit = false;
    mesh.car = false;
    mesh.texture = texture;
    mesh.flags = flags;
    const auto inferred = sgt::host::infer_pbr_material(mesh, sgt::host::PbrMaterial{});
    entry = {texture, flags, inferred, true};
    return entry;
}

