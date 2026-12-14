// Xbox GPU geometry submission, textured vertex draws, mirror resolve, HUD & clears.
#include "app/crash_report.h"
#include "render/xbox_graphics.h"
#include "render/xbox_shaders.h"
#include "render/car_lights.h"
#include "render/inferred_materials.h"
#include "render/original_shadows.h"
#include "render/road_markings.h"
#include "render/ui_text.h"
#include "qol/factory_paints.h"
#include "qol/xbox_qol.h"
#include "xbox/memory.h"
#include "xbox/runtime.h"
#include "x86_ops.h"
#include "app/package_paths.h"

#include <DirectXMath.h>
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
std::array<float, 16> inverse_transpose_3x3_nv2a_draw(const std::array<float, 16>& mv_nv2a)
{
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
} // namespace

void XboxGraphics::draw_textured_vertices(Cpu& cpu, std::ostream& log, const PackedSpan* direct)
{
    bool deferred_indexed = direct && direct->indexed_source != 0;
    bool deferred_array = direct && direct->deferred_array;
    const bool packed_color = direct && !deferred_indexed && !deferred_array ? !direct->normal : !color_vertices.empty();
    const bool packed_normal = direct && !deferred_indexed && !deferred_array ? direct->normal : !normal_vertices.empty();
    const bool indexed_strip = !strip_indices.empty();
    const size_t record_count = direct ? direct->count : packed_normal ? normal_vertices.size() : packed_color ? color_vertices.size() : vertices.size();
    const size_t input_count = indexed_strip ? strip_indices.size() : record_count;
    if (color_target != cached_color_target)
    {
        cached_color_target = color_target;
        cached_color_target_scale = target_scale(color_target);
        cached_color_target_scene = color_target && scene_images.find(color_target) != scene_images.end();
        cached_color_target_depth_ready = false;
    }
    if (primitive == 8 && input_count % 4) cpu.stop(cpu.eip, "Xbox incomplete textured quads");
    if (mirror_active && (count_visibility || !SDL_RectsEqual(&surface_clip, &mirror_view))) finish_mirror();
    const bool points = primitive == 1;
    const bool fixed = transform_mode == 4 && !context_write && depth_clip[1] > 0;
    const bool projected_texture = transform_mode == 6 && !context_write && !program_start &&
        !std::memcmp(vertex_program.data(), cpu.host(0x49cf24), 17 * 16);
    const bool preview = transform_mode == 6 && !context_write && !program_start &&
        !std::memcmp(vertex_program.data(), cpu.host(0x49fa4c), 9 * 16);
    const float ui_fade_alpha = qol ? qol->ui_alpha() : 1.f;
    const bool apply_ui_fade = ui_fade_alpha < 0.999f && cpu.rd32(0x5230d0) == 14 && !fixed && !preview &&
                               !projected_texture && !points && !direct && !packed_normal && !packed_color &&
                               !vertices.empty();
    if (apply_ui_fade && ui_fade_alpha <= 0.001f) return;
    struct UiFadeBlendGuard
    {
        SDL_GPUColorTargetBlendState& state;
        SDL_GPUColorTargetBlendState saved;
        bool active;
        ~UiFadeBlendGuard() { if (active) state = saved; }
    } ui_fade_blend_guard{blend, blend, false};
    if (apply_ui_fade)
    {
        for (auto& v : vertices) v[3][3] *= ui_fade_alpha;
        if (!blend.enable_blend)
        {
            ui_fade_blend_guard.active = true;
            blend.enable_blend = true;
            blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
            blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
            blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
            blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
            blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
            blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        }
    }
    if (fixed && lighting && (color_material & (color_material >> 1) & 0x55))
        cpu.stop(cpu.eip, "Xbox reserved material source");
    if (!points && (input_count < 3 || (!fixed && !preview && !projected_texture && !screen_vertex_program(cpu))))
    {
        log << "Xbox strip vertices " << input_count << ", transform " << transform_mode
            << ", start " << program_start << ", lighting " << lighting << ", lights 0x" << std::hex
            << light_mask << ", combiner " << combiner_control << '/' << shader_stages << '/'
            << final_abcd << '/' << final_efg << '/' << combiners[0].rgb_inputs << '/' << combiners[0].alpha_inputs
            << ", formats";
        for (unsigned i = 0; i < vertex_formats.size(); ++i)
            if (vertex_formats[i] & 0xf0) log << ' ' << i << '=' << vertex_formats[i];
        log << std::dec << '\n' << std::flush;
        if (transform_mode == 6)
        {
            for (size_t i = program_start; i < vertex_program.size(); ++i)
            {
                const auto& words = vertex_program[i];
                log << "Xbox vertex instruction " << i << ':' << std::hex;
                for (auto word : words) log << ' ' << word;
                log << std::dec << '\n';
                if (words[3] & 1) break;
            }
        }
        cpu.stop(cpu.eip, "Xbox textured strip vertex program");
    }
    if (material_dirty || fixed != material_fixed || points != material_points)
    {
        const auto program = material_program(fixed, points);
        // Hash common material differences for the slot. Compare the entire
        // program so collisions only cause another decode.
        uint32_t hash = program.control * 31 + program.texture_stages;
        for (const auto& stage : program.stages)
            hash = (hash * 31 + stage.rgb_inputs) ^ stage.alpha_inputs ^ stage.rgb_outputs;
        hash = (hash * 31 + program.flags) * 2654435761u;
        auto& entry = material_programs[(uint64_t(hash) * material_programs.size()) >> 32];
        static_assert(sizeof(MaterialProgram) == 35 * sizeof(uint32_t));
        if (entry.state.shader_name && !std::memcmp(&entry.program, &program, sizeof(program)))
        {
            if (profile_end_ms) ++profile_material_rebinds;
        }
        else
        {
            entry.program = program;
            entry.state.decode(program);
            if (profile_end_ms) ++profile_material_decodes;
        }
        current_material = &entry.state;
        material_fixed = fixed;
        material_points = points;
        material_dirty = false;
    }
    else
    {
        if (profile_end_ms) ++profile_material_reuses;
    }
    const auto& material = *current_material;
    if (check_geometry)
    {
        MaterialState reference{};
        reference.decode(material_program(fixed, points));
        // Compare the contiguous boolean fields, excluding alignment padding.
        const size_t flag_bytes = offsetof(MaterialState, reflections) + sizeof(reference.reflections);
        static_assert(sizeof(reference.slots) == 20 * sizeof(unsigned));
        if (std::memcmp(&reference, &material, flag_bytes) || reference.shader_index != material.shader_index ||
            reference.fragment_modes != material.fragment_modes || reference.fragment_blend != material.fragment_blend ||
            reference.sampler_count != material.sampler_count || reference.shader_name != material.shader_name ||
            std::memcmp(&reference.slots, &material.slots, sizeof(reference.slots)))
            cpu.stop(cpu.eip, "Native material differs from current Xbox combiner state");
    }
    const auto& stage = combiners[0];
    if (fixed && points && !material.single && !material.repeat_diffuse && !material.texture_then_diffuse)
        cpu.stop(cpu.eip, "Xbox textured fixed-function points");
    const unsigned first_reflection = material.slots.first_reflection;
    const bool radial_fog = fixed && fog_enabled &&
        (final_abcd == 0x130e0300u || (!specular && final_abcd == 0x130c0300u)) &&
        fog_mode == 0x2601 && fog_coordinate == 1;
    const bool valid_final_abcd = radial_fog ||
        (material.four_tap ? final_abcd == 0xcu : (final_abcd == 0xeu || ((material.point_sprite || !specular) && final_abcd == 0xcu)));
    if ((!material.single && !material.repeat_diffuse && !material.texture_then_diffuse && !material.preview_color && !material.negative_filter && !material.print_filter && !material.edge_filter && !material.glare_extract && !material.glare_sum && !material.reflections && !material.texture_mix && !material.four_tap && !material.projector) ||
        !valid_final_abcd || final_efg != 0x1c80)
    {
        log << "Xbox combiner " << std::hex << combiner_control << ", shader stages " << shader_stages
            << ", final " << final_abcd << '/' << final_efg << ", fog " << fog_enabled << '/' << fog_mode
            << '/' << fog_coordinate << '/' << fog_color << ", transform " << transform_mode << ", inputs/outputs";
        for (unsigned i = 0; i < (combiner_control & 255); ++i)
            log << ' ' << combiners[i].rgb_inputs << '/' << combiners[i].rgb_outputs << '/'
                << combiners[i].alpha_inputs << '/' << combiners[i].alpha_outputs;
        for (unsigned i = 0; i < texture_units.size(); ++i)
        {
            if (!((shader_stages >> (5 * i)) & 31)) continue;
            const auto& t = texture_units[i];
            log << ", t" << i << " format/offset/filter " << t.format << '/' << t.offset << '/' << t.filter
                << " texgen";
            for (auto mode : t.texgen) log << ' ' << mode;
        }
        log << std::dec << '\n' << std::flush;
        cpu.stop(cpu.eip, "Xbox textured strip combiner");
    }
    const unsigned base_unit = material.slots.base_unit;
    const auto& unit = texture_units[base_unit];
    if (material.four_tap)
        for (const auto& t : texture_units)
            if ((t.format != 0x11229 && t.format != 0x11e29) || !t.width || !t.height || t.pitch < t.width * 4 ||
                !texture_filter_supported(t.filter) || ((t.filter >> 16) & 255) > 2 || t.control != 0x4003ffc0)
            {
                for (const auto& view : texture_units)
                    log << "Xbox tap " << std::hex << view.offset << '/' << view.format << '/' << view.control
                        << '/' << view.address_mode << '/' << view.filter << std::dec << ", size "
                        << view.width << 'x' << view.height << ", pitch " << view.pitch << '\n';
                cpu.stop(cpu.eip, "Xbox four-tap source views");
            }
    const auto format = unit.format & 0xf000ffff;
    if (material.reflections)
        for (unsigned i = 0; i < material.sampler_count; ++i)
        {
            const uint32_t mode = material.slots.texgen_modes[i];
            const auto& t = texture_units[material.slots.texgen_units[i]];
            if (t.texgen != std::array<uint32_t, 4>{mode, mode, mode, 0} ||
                !texture_filter_supported(t.filter) || !(t.control & (1u << 30)))
            {
                log << "Xbox reflection stage " << i << ", filter/control " << std::hex << t.filter << '/'
                    << t.control << ", expected texgen " << mode << ", received";
                for (auto coordinate : t.texgen) log << ' ' << coordinate;
                log << std::dec << '\n' << std::flush;
                cpu.stop(cpu.eip, "Xbox reflective material sampler or coordinate mode");
            }
        }
    const bool planar_base = fixed && (material.modulate || material.interpolate_texture || material.single_add) && combiner_control == 1 &&
        unit.texgen == std::array<uint32_t, 4>{0x8512, 0x8512, 0x8512, 0};
    if (fixed && !material.reflections && !planar_base && !material.diffuse && !material.projector_only && std::any_of(unit.texgen.begin(), unit.texgen.end(), [](uint32_t mode) { return mode != 0; }))
    {
        log << "Xbox texture coordinate generators for " << material.shader_name << ", stages/control " << std::hex
            << shader_stages << '/' << combiner_control << ", RGB/alpha " << stage.rgb_inputs << '/'
            << stage.alpha_inputs << ", unit " << base_unit << ", format " << unit.format << ", modes";
        for (const auto mode : unit.texgen) log << ' ' << mode;
        log << std::dec << '\n' << std::flush;
        cpu.stop(cpu.eip, "Xbox generated texture coordinates");
    }
    const bool opaque_texture = unit.format == 0x11e29;
    const bool linear_argb = !material.diffuse && (unit.format == 0x11229 || opaque_texture);
    const bool pitched = linear_argb || (!material.diffuse && unit.format == 0x11129);
    const bool gaussian_ramp = (material.preview_color || material.negative_filter || material.print_filter || material.edge_filter || material.glare_sum) && unit.format == 0x11229 && unit.texture && unit.width && unit.height &&
        (unit.address_mode & 0xffff) == 0x303 && (unit.filter & ~0x1fffu) == 0x04074000;
    const unsigned wrap_u = unit.address_mode & 255, wrap_v = (unit.address_mode >> 8) & 255;
    const auto swizzled_target = (format == 0x0529 && !offscreen_surfaces.empty()) ?
        offscreen_surfaces.find({unit.offset, 5, unit.format}) : offscreen_surfaces.end();
    const bool sampled_target = swizzled_target != offscreen_surfaces.end();
    const auto black_border_reflection = [&](const TextureUnit& texture) {
        return material.reflections && ((texture.format & 4) || material.planar_reflections) &&
               texture.address_mode == 0x040404 && !texture.border_color &&
               (texture.filter >> 16) == 0x0202;
    };
    if (!material.diffuse && !material.projector_only && ((!material.reflection_only && (!material.reflections || format != 0x0029) && format != 0x0529 && format != 0x0629 && format != 0x0c29 && format != 0x0e29 && format != 0x0f29 && !pitched) ||
        (unit.control != 0x4003ffc0 && !(material.glare_extract && unit.control == 0x4003ffc4)) || (!black_border_reflection(unit) && (((unit.address_mode >> 16) != 1 &&
        !((unit.format & 0xf0) == 0x20 && (unit.address_mode >> 16) == 4)) ||
        wrap_u < 1 || wrap_u > 3 || wrap_v < 1 || wrap_v > 3)) ||
        (!gaussian_ramp && !texture_filter_supported(unit.filter))))
    {
        log << "Xbox strip texture format 0x" << std::hex << unit.format << ", offset 0x" << unit.offset
            << ", filter 0x" << unit.filter << ", address 0x" << unit.address_mode << ", control 0x" << unit.control
            << std::dec << ", extent " << unit.width << 'x' << unit.height << ", write mask "
            << int(blend.color_write_mask) << ", depth " << depth_stencil.enable_depth_test << '/'
            << depth_stencil.enable_depth_write << '\n';
        cpu.stop(cpu.eip, "Xbox textured strip texture");
    }
    if (!color_target || (depth_target && depth_stencil.enable_stencil_test))
    {
        log << "Strip color/depth targets " << bool(color_target) << '/' << bool(depth_target)
            << ", depth " << depth_stencil.compare_op << ", bias " << rasterizer.enable_depth_bias
            << " (" << rasterizer.depth_bias_slope_factor << ", " << rasterizer.depth_bias_constant_factor
            << "), write mask " << blend.enable_color_write_mask << '/' << int(blend.color_write_mask) << '\n';
        cpu.stop(cpu.eip, "Xbox textured strip raster state");
    }
    const uint32_t mask = blend.enable_color_write_mask ? blend.color_write_mask : 15;
    if (count_visibility && mask) cpu.stop(cpu.eip, "Xbox visibility draw with color writes");
    // NV097_SET_ZMIN_MAX_CONTROL selects culling or clamping at the depth limits.
    const auto zclamp = (zmin_max_control >> 4) & 15;
    if (zclamp > 1) cpu.stop(cpu.eip, "Xbox depth clamp mode");
    const bool depth_clip_enabled = zclamp == 0;
    struct DrawVertex
    {
        std::array<float, 4> position, color, texcoord, normal, secondary;
        std::array<std::array<float, 4>, 3> taps;
    };
    // The common vertex shader reads the extra UV sets only for the two-texture
    // and four-tap combiners. Each is a distinct shader_index in the pipeline key.
    const bool second_uv = material.slots.second_uv;
    const unsigned detail_unit = material.slots.detail_unit;
    const unsigned detail_slot = 9 + detail_unit;
    const unsigned attribute_count = material.four_tap ? 8 : second_uv ? 6 : 5;
    const unsigned vertex_stride = packed_normal ? sizeof(NormalVertex) : packed_color ? sizeof(ColorVertex) : attribute_count * 16;
    const bool original_material = indexed_material && cpu.fs_base == indexed_material_thread &&
                                   cpu.eip >= 0x2078f0 && cpu.eip <= 0x207b44;
    const uint32_t scene_id = cpu.rd32(0x51fc60);
    const bool course_scene = is_course_scene(scene_id);
    const bool original_textured_material = original_material && cpu.rd32(indexed_material + 0x8c) &&
        (cpu.rd32(indexed_material + 0x94) & 0xc000) != 0x4000;
    const uint32_t original_tex_key = original_textured_material ? cpu.rd32(indexed_material + 0x90) : 0u;
    // Suppress original blended shadow overlays (track/tree/prop/garage/showroom)
    // when real-time shadows are enabled; toggling off restores them live.
    if (use_shadows && original_textured_material && fixed && blend.enable_blend && !count_visibility &&
        sgt::host::original_shadow_texture_key(original_tex_key))
        return;
    const bool course_light_surface = (use_track_lighting || check_pbr) && original_material && fixed && lighting && light_mask &&
        !count_visibility && course_renderer_entered && (vertex_formats[0] & 255) == 0x32 &&
        (material.is_textured || material.diffuse) && course_scene;
    const bool track_lighting = course_light_surface && use_track_lighting;
    if (check_pbr && course_light_surface && !track_lighting && verified_track_lighting)
    {
        verified_track_lighting = false;
        log << "Indexed course mesh returned to original vertex lighting.\n" << std::flush;
    }
    const PaintStrip* paint = nullptr;
    if ((use_road_paint || check_road_paint) && primitive == 6 && fixed && !lighting && !count_visibility &&
        original_textured_material && !indexed_car && course_scene)
    {
        const auto key = original_tex_key;
        if (sgt::host::road_paint_texture(key))
        {
            if (deferred_indexed || deferred_array)
            {
                vertices.reserve(direct->count);
                if (deferred_indexed)
                {
                    const auto* idx = reinterpret_cast<const uint16_t*>(cpu.host(direct->indexed_source));
                    for (unsigned i = 0; i < direct->count; ++i) fetch_array_vertex(cpu, idx[i]);
                    deferred_indexed = false;
                }
                else
                {
                    for (unsigned i = 0; i < direct->count; ++i) fetch_array_vertex(cpu, direct->array_start + i);
                    deferred_array = false;
                }
            }
            if (use_road_paint) paint = ground_paint(cpu, key, log);
            if (check_road_paint && (paint || !use_road_paint) && previous_paint != int(use_road_paint))
            {
                previous_paint = int(use_road_paint);
                log << "Original road paint draw used " << (paint ? "grounded" : "authored") << " geometry.\n" << std::flush;
            }
        }
    }
    bool emissive_only_material = false;
    bool baked_scenery = false;
    std::array<float, 3> material_emissive_rgb{0.f, 0.f, 0.f};
    if (original_material && fixed && lighting && (color_material & 0x0fu) == 0u)
    {
        const auto* d3d_mat = reinterpret_cast<const float*>(cpu.host(indexed_material + 0x34));
        material_emissive_rgb = {(std::max)(0.f, d3d_mat[12]), (std::max)(0.f, d3d_mat[13]), (std::max)(0.f, d3d_mat[14])};
        if ((color_material & 0xfcu) == 0u)
        {
            const bool no_diff = d3d_mat[0] == 0.f && d3d_mat[1] == 0.f && d3d_mat[2] == 0.f;
            const bool no_amb = d3d_mat[4] == 0.f && d3d_mat[5] == 0.f && d3d_mat[6] == 0.f;
            const bool no_spec = d3d_mat[8] == 0.f && d3d_mat[9] == 0.f && d3d_mat[10] == 0.f;
            const bool has_emis = d3d_mat[12] != 0.f || d3d_mat[13] != 0.f || d3d_mat[14] != 0.f;
            emissive_only_material = no_diff && no_amb && no_spec && has_emis;
            baked_scenery = course_scene && !indexed_car && original_textured_material && fog_enabled &&
                !blend.enable_blend && sgt::host::baked_course_texture(d3d_mat);
        }
    }
    const bool effect_afs_material = original_textured_material && (original_tex_key >> 20) == 0x2fu;
    const bool translucent_particle = fixed && blend.enable_blend && !indexed_car && !count_visibility &&
        (emissive_only_material || effect_afs_material);
    auto draw_depth = depth_stencil;
    // Visibility tests (0x175770) clear ZWRITEENABLE before BeginVisibilityTest,
    // then 0x172b50 re-enables it for opaque materials; writing invisible marker
    // quads into depth_target pollutes post-process depth on alternate frames.
    // Likewise, effect.afs smoke/flame/glare/debris models author ZWRITE=1 (0x9940)
    // with alpha-test ref=1; when depth-based graphics upgrades are enabled, keep
    // translucent particles depth-tested without writing billboard quads into
    // depth_target so CORTAO, shadows, RTGI, and SSR never treat smoke as solid discs.
    const bool clean_particle_depth = use_shadows || use_gtao || use_rtgi || use_ssr ||
        use_pbr || use_motion_blur || use_shafts;
    if (paint || count_visibility || (clean_particle_depth && translucent_particle))
        draw_depth.enable_depth_write = false;
    // Showroom floor passes:
    // - Pass 0x13 (0x7a2c0 / 0x162330): circular floor reflection mask (0x2914) drawn with
    //   ZEnable=0 right after the upside-down mirrored car and before pass 0x14 draws the real
    //   car. Force ALWAYS + depth write to overwrite the below-floor mirrored car depth with Y=0.
    // - Pass 0x14 (0x6a094 -> 0x5d070): deferred tiled floor (0x572198) drawn with ZEnable=0.
    //   Force LESS_OR_EQUAL + depth write so outer floor tiles also populate exact Y=0 depth
    //   without overwriting the real car's depth.
    const uint32_t draw_mode = cpu.rd32(0x5230d0);
    // Post-scene HUD/overlay passes (0xe main HUD including the 3D course minimap 0xb5a10,
    // 0xf..0x12 4P split-screen HUDs, 0x15 post-scene overlay) render in screen/eye space
    // after filter_scene() and must never receive 3D world interpolation, temporal Halton
    // jitter, scene MRT capture, or shadow-caster registration.
    const bool hud_overlay_pass = (draw_mode >= 0xe && draw_mode <= 0x12) || draw_mode == 0x15;
    const bool showroom_scene = scene_id < 3u;
    const bool showroom_floor_mask_pass = fixed && depth_target && !mirror_active && !count_visibility &&
        (use_shadows || use_gtao || use_rtgi || use_ssr) && showroom_scene &&
        draw_mode == 0x13 && !cpu.rd8(0x4bba14) && !draw_depth.enable_depth_test;
    const bool showroom_floor_tile_pass = fixed && depth_target && !mirror_active && !count_visibility &&
        (use_shadows || use_gtao || use_rtgi || use_ssr) && showroom_scene &&
        draw_mode == 0x14 && !cpu.rd8(0x4bba14) && !draw_depth.enable_depth_test && !indexed_car && !points;
    const bool showroom_floor_pass = showroom_floor_mask_pass || showroom_floor_tile_pass;
    if (showroom_floor_mask_pass)
    {
        draw_depth.enable_depth_test = true;
        draw_depth.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
        draw_depth.enable_depth_write = true;
    }
    else if (showroom_floor_tile_pass)
    {
        draw_depth.enable_depth_test = true;
        draw_depth.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
        draw_depth.enable_depth_write = true;
    }
    const bool rev_z = depth_target && reversed_depth();
    if (rev_z)
    {
        switch (draw_depth.compare_op)
        {
        case SDL_GPU_COMPAREOP_LESS:             draw_depth.compare_op = SDL_GPU_COMPAREOP_GREATER; break;
        case SDL_GPU_COMPAREOP_LESS_OR_EQUAL:    draw_depth.compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL; break;
        case SDL_GPU_COMPAREOP_GREATER:          draw_depth.compare_op = SDL_GPU_COMPAREOP_LESS; break;
        case SDL_GPU_COMPAREOP_GREATER_OR_EQUAL: draw_depth.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL; break;
        default: break;
        }
    }
    auto draw_raster = rasterizer;
    const float guest_depth_bias_const = draw_raster.enable_depth_bias ? draw_raster.depth_bias_constant_factor : 0.f;
    const bool linear_w_course_bias = !check_geometry && !paint && !showroom_floor_tile_pass && depth_target &&
        fixed && perspective_depth && course_scene && !indexed_car && draw_raster.enable_depth_bias &&
        guest_depth_bias_const < 0.f;
    // Original Xbox races use linear W-buffering (D3DZB_USEW) with 0x181190 scaling polygon
    // offsets by 100x; 1 NV2A W-buffer LSB equals zFar / depth_clip[1] meters at all distances.
    float linear_w_bias_meters = 0.f;
    if (linear_w_course_bias)
    {
        float z_far = 2000.f;
        const uint32_t dev = cpu.rd32(0x214f88);
        if (dev && depth_clip[1] > 0.f)
        {
            const uint32_t proj = dev + 0xca0;
            const double m10 = std::abs(double(cpu.rdf32(proj + 40)));
            const double m11 = std::abs(double(cpu.rdf32(proj + 44)));
            const double m14 = std::abs(double(cpu.rdf32(proj + 56)));
            const double m15 = double(cpu.rdf32(proj + 60));
            if (m11 > 1e-6 && m15 == 0.0 && m10 > m11 + 1e-9 && std::isfinite(m10) && std::isfinite(m14))
            {
                const double derived_far = m14 / (m10 - m11);
                if (std::isfinite(derived_far) && derived_far >= 50.0 && derived_far <= 20000.0)
                    z_far = float(derived_far);
            }
        }
        const float w_lsb = z_far / (std::max)(depth_clip[1], 16777215.f);
        linear_w_bias_meters = (std::min)(-guest_depth_bias_const * w_lsb, 0.5f);
    }
    const uint32_t linear_w_bias_flag = linear_w_course_bias ? (rev_z ? 0x40000000u : 0x80000000u) : 0u;
    if (paint)
    {
        const bool reverse = draw_depth.compare_op == SDL_GPU_COMPAREOP_GREATER ||
                             draw_depth.compare_op == SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
        draw_raster.enable_depth_bias = true;
        draw_raster.depth_bias_constant_factor = reverse ? (rev_z ? 2000.f : 4.f) : -4.f;
        draw_raster.depth_bias_slope_factor = reverse ? (rev_z ? 1.5f : .5f) : -.5f;
    }
    else if (showroom_floor_tile_pass)
    {
        // When switching showroom cars, 0x7a2c0 skips pass 0x13 so 0x5d070 falls through to pass 0x14
        // and draws the rotated Y=0 floor tiles over 0x5721a8's coplanar Y=0 room floor. A small
        // forward depth bias eliminates coplanar ULP z-fighting (black triangles) while keeping the
        // live car (Y > 0) cleanly in front of the floor.
        draw_raster.enable_depth_bias = true;
        draw_raster.depth_bias_constant_factor = rev_z ? 64.f : -4.f;
        draw_raster.depth_bias_slope_factor = rev_z ? 1.0f : -1.0f;
    }
    else if (rev_z && draw_raster.enable_depth_bias)
    {
        // Reversed-Z flips depth bias sign so negative guest polygon offsets push toward
        // the camera (higher depth). On D32_FLOAT, the constant factor scales by the local
        // float32 ULP (~1.19e-7 * z), so Xbox W-buffer 100x offsets (e.g. -600) map directly
        // to ~0.07 mm/m without pulling decals through geometry, while non-W-buffer offsets
        // (-1..-6) scale up by 100x.
        if (draw_raster.depth_bias_constant_factor != 0.f)
            draw_raster.depth_bias_constant_factor *= perspective_depth ? -1.f : -100.f;
        draw_raster.depth_bias_slope_factor = -draw_raster.depth_bias_slope_factor;
    }
    else if (perspective_depth && draw_raster.enable_depth_bias && draw_raster.depth_bias_constant_factor != 0.f)
    {
        // NV097_SET_CONTROL0 bit 0x10000 selects Xbox W-buffering (D3DZB_USEW), where
        // 0x181190 scales polygon offset bias by 100x (e.g. -600 = ~3.6 cm in linear W).
        // Convert back to hyperbolic Z-buffer layer units (-n) so rear decals/plates do
        // not pull through car geometry when near is small (0.001 in garage/showroom).
        const float scaled = draw_raster.depth_bias_constant_factor * 0.01f;
        draw_raster.depth_bias_constant_factor =
            std::fabs(scaled) < 1.f ? std::copysign(1.f, draw_raster.depth_bias_constant_factor) : scaled;
    }
    if (draw_raster.enable_depth_bias && draw_raster.depth_bias_constant_factor == 0.f && draw_raster.depth_bias_slope_factor == 0.f)
        draw_raster.enable_depth_bias = false;
    const bool vs_const_depth_bias = !check_geometry && !paint && !showroom_floor_tile_pass && depth_target &&
        draw_raster.enable_depth_bias && draw_raster.depth_bias_slope_factor == 0.f && draw_raster.depth_bias_constant_factor != 0.f;
    const auto bias_bits = [&](float value) {
        uint32_t bits = 0;
        if (draw_raster.enable_depth_bias && value != 0.f) std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    };
    const bool strip = !paint && (primitive == 6 || primitive == 9);
    const std::array<uint32_t, 7> pipeline_key{mask | (uint32_t(strip) << 5) | (uint32_t(points) << 6) | (uint32_t(count_visibility) << 7) | (material.shader_index << 8) |
        (uint32_t(zero_target_alpha) << 15) | (uint32_t(color_format) << 16),
        uint32_t(blend.enable_blend) | (uint32_t(blend.src_color_blendfactor) << 8) |
            (uint32_t(blend.dst_color_blendfactor) << 16) | (uint32_t(blend.color_blend_op) << 24),
        uint32_t(draw_depth.enable_depth_test) | (uint32_t(draw_depth.enable_depth_write) << 1) |
            (uint32_t(draw_depth.compare_op) << 8), depth_target ? uint32_t(depth_format) : 0,
        uint32_t(draw_raster.front_face) | (uint32_t(draw_raster.cull_mode) << 8) |
            (uint32_t(draw_raster.enable_depth_bias) << 16) | (uint32_t(depth_clip_enabled) << 17) | (uint32_t(packed_color) << 18) | (uint32_t(packed_normal) << 19),
        bias_bits(draw_raster.depth_bias_constant_factor), bias_bits(draw_raster.depth_bias_slope_factor)};
    static const bool no_table_env = SDL_getenv("SGT_NO_TABLE") != nullptr;
    const bool texture_table = !no_table_env && ((material.sampler_count == 1 && material.is_textured) || material.diffuse ||
        (material.texture_mix && !material.edge_filter && !material.glare_sum && detail_unit == 1)) &&
        !planar_base && !points && (!projected_texture || (!packed_normal && !packed_color)) &&
        !material.preview_color && !material.negative_filter && !material.print_filter && !material.glare_extract && !gaussian_ramp;
    const uint32_t cube_refl_variant = (!material.is_reflections && !material.masked_texture && material.reflections && !material.planar_reflections)
        ? (!std::strcmp(material.shader_name, "xbox_single_cube") ? 1u
           : (!std::strcmp(material.shader_name, "xbox_cube_pair") || !std::strcmp(material.shader_name, "xbox_triple_cube")) ? 2u
           : !std::strcmp(material.shader_name, "xbox_single_reflection") ? 3u : 0u)
        : 0u;
    const bool reflection_table = !no_table_env && !texture_table &&
        (material.is_reflections || cube_refl_variant != 0u || (material.masked_texture && !material.detail_reflections && !material.blended_base_cube && !material.planar_reflections && !material.planar_pair && !material.textured_three_planar && !material.textured_three_reflections && !material.triple_cube)) &&
        !planar_base && !points && !projected_texture && !check_geometry;
    std::array<uint32_t, 7> resolved_pipeline_key{};
    const bool static_packed_vb_draw = direct && direct->static_vb;
    const uint32_t table_cull_op = (!points && draw_raster.cull_mode != SDL_GPU_CULLMODE_NONE)
        ? (((draw_raster.cull_mode == SDL_GPU_CULLMODE_BACK) == (draw_raster.front_face == SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE)) ? 1u : 2u)
        : 0u;
    const bool opaque_no_discard = (!alpha_test || alpha_compare == SDL_GPU_COMPAREOP_ALWAYS) && !points;
    const auto pipeline_for = [&](bool normal_input, bool wheel_mask = false, bool expanded = false, bool baseline = false, bool table = false, bool refl_table = false, bool spec_rt = false, bool velocity_out = false, bool ssr_rt = false, bool spec_write = false, bool ssr_write = false, bool guest_depth = false) -> SDL_GPUGraphicsPipeline*
    {
        auto key = pipeline_key;
        const bool color_input = packed_color && !expanded;
        const bool static_packed_input = static_packed_vb_draw && !expanded && (normal_input || color_input);
        const bool draw_table_vs = table || refl_table;
        if (linear_w_course_bias || (draw_table_vs && vs_const_depth_bias))
        {
            key[5] = 0;
            if ((draw_table_vs && vs_const_depth_bias) || draw_raster.depth_bias_slope_factor == 0.f)
            {
                key[4] &= ~(1u << 16);
                key[6] = 0;
            }
        }
        const bool hw_depth_bias = (key[4] & (1u << 16)) != 0u;
        const bool table_opaque_ez = opaque_no_discard && !blend.enable_blend &&
            draw_depth.enable_depth_test && draw_depth.enable_depth_write &&
            !hw_depth_bias && !linear_w_course_bias && !vs_const_depth_bias && !showroom_floor_pass &&
            (table || (refl_table && !material.masked_texture)) && !baseline && !wheel_mask;
        const bool depth_only = guest_depth && table_opaque_ez;
        if (depth_only) key[2] |= 1u << 2;
        const uint32_t hw_cull_op = table_opaque_ez ? table_cull_op : 0u;
        if (table)
        {
            key[0] &= ~(0x7fu << 8);
            key[4] &= ~0xffffu;
            key[4] |= hw_cull_op | (uint32_t(table_opaque_ez) << 2);
            key[4] |= 1u << 23;
            if (!normal_input && !color_input && second_uv) key[4] |= 1u << 24;
        }
        else if (refl_table)
        {
            key[0] = (key[0] & ~(0x7fu << 8)) | ((material.masked_texture ? 0x7eu : 0x7fu) << 8);
            key[4] &= ~0xffffu;
            key[4] |= hw_cull_op | (uint32_t(table_opaque_ez) << 2);
            key[4] |= 1u << 23;
            if (!normal_input && !color_input && second_uv) key[4] |= 1u << 24;
        }
        if (!color_input) key[4] &= ~(1u << 18);
        if (wheel_mask) key[4] |= 1u << 20;
        if (baseline) key[4] |= 1u << 22;
        if (spec_rt) key[4] |= 1u << 26;
        const bool velocity_write = velocity_out && fixed && (!blend.enable_blend || draw_depth.enable_depth_write || showroom_floor_pass) && (mask & 7) == 7;
        if (velocity_out) key[4] |= 1u << 27;
        if (velocity_write) key[4] |= 1u << 28;
        if (ssr_rt) key[4] |= 1u << 29;
        if (spec_write) key[4] |= 1u << 30;
        if (ssr_write) key[4] |= 1u << 31;
        const bool relight = track_lighting && !wheel_mask;
        if (relight && !table) key[4] |= 1u << 21;
        if (!normal_input) key[4] &= ~(1u << 19);
        if (static_packed_input)
        {
            key[4] |= 1u << 25;
            if (draw_table_vs) key[4] &= ~(3u << 18);
        }
        resolved_pipeline_key = key;
        // Consecutive material groups often reuse the same immutable SDL
        // pipeline. Map entries stay valid until the renderer is destroyed.
        if (last_textured_pipeline && last_textured_pipeline->first == key)
        {
            if (profile_end_ms) ++profile_pipeline_reuses;
            return last_textured_pipeline->second;
        }
        uint32_t hash = key[0];
        for (size_t i = 1; i < key.size(); ++i) hash = hash * 31u + key[i];
        auto& recent = recent_textured_pipelines[(uint64_t(hash * 2654435761u) * recent_textured_pipelines.size()) >> 32];
        if (recent && recent->first == key)
        {
            last_textured_pipeline = recent;
            if (profile_end_ms) ++profile_pipeline_reuses;
            return recent->second;
        }
        auto entry = textured_pipelines.try_emplace(key, nullptr).first;
        last_textured_pipeline = recent = &*entry;
        auto& textured_pipeline = entry->second;
        if (textured_pipeline) return textured_pipeline;
        const char* vertex_name = draw_table_vs ? (static_packed_input ? "xbox_static_table" : normal_input ? "xbox_normal_table" : color_input ? "xbox_texture_table" : "xbox_unpacked_table") : wheel_mask ? "xbox_wheel_mask" : normal_input ? "xbox_normal" : color_input ? "xbox_color" : "xbox_textured";
        auto vs = load_shader(device, vertex_name, SDL_GPU_SHADERSTAGE_VERTEX, 0, draw_table_vs ? 0 : 1, draw_table_vs ? 2 : 0);
        const char* fragment_name = wheel_mask ? "xbox_wheel_mask" : relight ? (material.diffuse ? "xbox_track_diffuse" : "xbox_track_textured") : material.shader_name;
        if (table) fragment_name = spec_write ? "xbox_track_texture_table_ao" : "xbox_track_texture_table";
        else if (refl_table) fragment_name = material.masked_texture
            ? (spec_write ? "xbox_masked_reflections_table_ao" : "xbox_masked_reflections_table")
            : (spec_write ? "xbox_reflections_table_ao" : "xbox_reflections_table");
        if (baseline) fragment_name = "xbox_reflections_baseline";
        std::string resolved_fragment = fragment_name;
        if (velocity_out && !wheel_mask && !baseline && !spec_write) resolved_fragment += "_vel";
        else if (!table && !refl_table && !wheel_mask && !baseline && spec_write) resolved_fragment += "_ao";
        if (depth_only) resolved_fragment = "xbox_shadow_depth";
        else if (table_opaque_ez) resolved_fragment += "_opaque";
        const unsigned fs_samplers = table ? 16 :
            refl_table ? (material.masked_texture ? masked_reflection_table_samplers : reflection_table_samplers) :
            wheel_mask ? 0 : material.sampler_count;
        const unsigned fs_uniforms = draw_table_vs ? 0 : (relight ? 2 : 1);
        const unsigned fs_storage = (table || refl_table) ? 3 : 0;
        auto fs = load_shader(device, resolved_fragment.c_str(), SDL_GPU_SHADERSTAGE_FRAGMENT, fs_samplers, fs_uniforms, fs_storage);
        SDL_GPUColorTargetDescription color{};
        color.format = color_format;
        color.blend_state = blend;
        if (depth_only)
        {
            color.blend_state.enable_color_write_mask = true;
            color.blend_state.color_write_mask = 0;
        }
        else if (count_visibility)
        {
            // Count every fragment that survives the guest alpha and depth tests, including overlaps.
            color.format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
            auto& b = color.blend_state;
            b.enable_color_write_mask = false;
            b.enable_blend = true;
            b.src_color_blendfactor = b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
            b.src_alpha_blendfactor = b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
            b.color_blend_op = b.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
            if (begin_occlusion && !check_geometry)
            {
                b.enable_blend = false;
                b.enable_color_write_mask = true;
                b.color_write_mask = 0;
            }
        }
        else if (zero_target_alpha)
        {
            // Z8R8G8B8 discards output alpha. RGB blending and alpha testing
            // still consume the original source alpha.
            auto& b = color.blend_state;
            if (!b.enable_blend)
            {
                b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
                b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
                b.color_blend_op = SDL_GPU_BLENDOP_ADD;
            }
            b.enable_blend = true;
            b.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
            b.src_alpha_blendfactor = b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        }
        SDL_GPUGraphicsPipelineCreateInfo p{};
        p.vertex_shader = vs.get();
        p.fragment_shader = fs.get();
        SDL_GPUVertexBufferDescription stream{0, static_packed_input ? uint32_t(sizeof(StaticVertex)) : normal_input || color_input ? vertex_stride : attribute_count * 16, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
        SDL_GPUVertexAttribute attributes[9];
        unsigned num_attributes = draw_table_vs ? 9u : 8u;
        if (static_packed_input && draw_table_vs)
        {
            attributes[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(StaticVertex, position)};
            attributes[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UINT, offsetof(StaticVertex, normal)};
            attributes[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(StaticVertex, color)};
            attributes[3] = {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(StaticVertex, secondary)};
            attributes[4] = {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(StaticVertex, uv)};
            attributes[5] = {5, 1, SDL_GPU_VERTEXELEMENTFORMAT_UINT, 0};
            num_attributes = 6u;
        }
        else
        {
            for (unsigned i = 0; i < 8; ++i)
                attributes[i] = {i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, i < attribute_count ? i * 16 : 0};
            if (color_input)
            {
                // Missing float lanes use the hardware defaults (z=0, w=1).
                // This unlit stream has no normal, and every submitted UV slot aliases UV0.
                const SDL_GPUVertexAttribute position{0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 0};
                for (unsigned i = 0; i < 8; ++i) { attributes[i] = position; attributes[i].location = i; }
                attributes[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, static_packed_input ? offsetof(StaticVertex, color) : offsetof(ColorVertex, color)};
                attributes[4] = {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, static_packed_input ? offsetof(StaticVertex, secondary) : offsetof(ColorVertex, secondary)};
                for (unsigned i : {2u, 5u, 6u, 7u})
                    attributes[i] = {i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, static_packed_input ? offsetof(StaticVertex, uv) : offsetof(ColorVertex, uv)};
            }
            if (normal_input)
            {
                attributes[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, static_packed_input ? offsetof(StaticVertex, position) : offsetof(NormalVertex, position)};
                attributes[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UINT, static_packed_input ? offsetof(StaticVertex, normal) : offsetof(NormalVertex, normal)};
                attributes[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, static_packed_input ? offsetof(StaticVertex, uv) : offsetof(NormalVertex, uv)};
                if (draw_table_vs) attributes[3] = {3, 1, SDL_GPU_VERTEXELEMENTFORMAT_UINT, 0};
                num_attributes = draw_table_vs ? 4u : 3u;
            }
            attributes[8] = {8, 1, SDL_GPU_VERTEXELEMENTFORMAT_UINT, 0};
        }
        static_assert(sizeof(DrawVertex) == 8 * 16);
        SDL_GPUVertexBufferDescription streams[]{stream, {1, sizeof(uint32_t), SDL_GPU_VERTEXINPUTRATE_INSTANCE, 0}};
        p.vertex_input_state = {streams, draw_table_vs ? 2u : 1u, attributes, num_attributes};
        p.primitive_type = strip ? SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP : SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        if (depth_target) p.depth_stencil_state = draw_depth;
        if (wheel_mask)
        {
            // The original depth-writing draw has already performed alpha testing.
            // Equal depth keeps wheel fragments behind bodywork out of the mask.
            color.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
            color.blend_state = {};
            p.vertex_input_state.num_vertex_attributes = 1;
            p.depth_stencil_state.enable_depth_test = true;
            p.depth_stencil_state.enable_depth_write = false;
            p.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_EQUAL;
            p.depth_stencil_state.enable_stencil_test = false;
        }
        p.rasterizer_state = draw_raster;
        p.rasterizer_state.enable_depth_clip = depth_clip_enabled;
        if (draw_table_vs)
        {
            p.rasterizer_state.cull_mode = hw_cull_op == 0u ? SDL_GPU_CULLMODE_NONE : SDL_GPU_CULLMODE_BACK;
            p.rasterizer_state.front_face = hw_cull_op == 2u ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
            if (vs_const_depth_bias)
            {
                p.rasterizer_state.enable_depth_bias = false;
                p.rasterizer_state.depth_bias_constant_factor = 0.f;
                p.rasterizer_state.depth_bias_slope_factor = 0.f;
            }
        }
        else if (points) p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        if (linear_w_course_bias)
        {
            p.rasterizer_state.depth_bias_constant_factor = 0.f;
            if (p.rasterizer_state.depth_bias_slope_factor == 0.f)
                p.rasterizer_state.enable_depth_bias = false;
        }
        SDL_GPUColorTargetDescription targets[4]{};
        targets[0] = color;
        unsigned num_targets = 1;
        const uint8_t all_rgba = SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A;
        if (baseline)
        {
            targets[num_targets].format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
            ++num_targets;
            if (velocity_out)
            {
                targets[num_targets].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                targets[num_targets].blend_state.enable_blend = false;
                targets[num_targets].blend_state.enable_color_write_mask = true;
                targets[num_targets].blend_state.color_write_mask = velocity_write ? all_rgba : 0;
                ++num_targets;
            }
        }
        else
        {
            if (velocity_out)
            {
                targets[num_targets].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                targets[num_targets].blend_state.enable_blend = false;
                targets[num_targets].blend_state.enable_color_write_mask = true;
                targets[num_targets].blend_state.color_write_mask = velocity_write ? all_rgba : 0;
                ++num_targets;
            }
            if (spec_rt)
            {
                targets[num_targets].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                targets[num_targets].blend_state.enable_blend = false;
                targets[num_targets].blend_state.enable_color_write_mask = true;
                targets[num_targets].blend_state.color_write_mask = spec_write ? all_rgba : 0;
                ++num_targets;
            }
            if (ssr_rt)
            {
                targets[num_targets].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                targets[num_targets].blend_state.enable_blend = false;
                targets[num_targets].blend_state.enable_color_write_mask = true;
                targets[num_targets].blend_state.color_write_mask = ssr_write ? all_rgba : 0;
                ++num_targets;
            }
        }
        p.target_info.color_target_descriptions = targets;
        p.target_info.num_color_targets = num_targets;
        p.target_info.has_depth_stencil_target = depth_target != nullptr;
        p.target_info.depth_stencil_format = depth_format;
        textured_pipeline = SDL_CreateGPUGraphicsPipeline(device, &p);
        if (!textured_pipeline)
            throw std::runtime_error(std::string(SDL_GetError()) + " [last_gpu_pass=" + last_gpu_pass + "]");
        return textured_pipeline;
    };
    SDL_GPUGraphicsPipeline* base_textured_pipeline = nullptr;
    const auto get_textured_pipeline = [&]() -> SDL_GPUGraphicsPipeline* {
        if (!base_textured_pipeline)
            base_textured_pipeline = pipeline_for(packed_normal, false, false, false, texture_table, reflection_table);
        return base_textured_pipeline;
    };
    for (const auto& v : vertices)
        if (!fixed && !preview && !projected_texture && !points && (v[0][3] <= 0 || (specular && (v[4][0] || v[4][1] || v[4][2]))))
            cpu.stop(cpu.eip, "Xbox textured strip reciprocal W or secondary color");
    struct StreamConstants
    {
        std::array<float, 4> color, secondary, uv, tap;
        std::array<uint32_t, 4> enabled;
    };
    struct DrawConstants
    {
        std::array<float, 4> size_scale, bias;
        std::array<float, 16> composite;
        std::array<float, 4> offset, fixed_transform;
        std::array<float, 16> model, inverse, texmat[4];
        std::array<float, 4> reflect_options;
        std::array<float, 4> fog;
        union
        {
            struct
            {
                std::array<std::array<float, 4>, 3> inputs;
                std::array<std::array<float, 4>, 2> uv;
            } projected;
            StreamConstants stream;
        };
        std::array<float, 4> uv_transform;
        std::array<uint32_t, 4> lighting_options;
        std::array<float, 4> material, ambient, eye, power, pbr, origin;
        std::array<float, 4> prev_uv_row0, prev_uv_row1, prev_w_row, motion_jitter;
        std::array<ShaderLight, 8> lights;
    } constants;
    static_assert(offsetof(DrawConstants, prev_uv_row0) == 752 && offsetof(DrawConstants, lights) == 816,
                  "DrawConstants layout must stay synchronized with xbox_interpolation.cpp");
    // The shader receives the header and one row per active light.
    if (!texture_table || mirror_active || check_geometry)
        std::memset(&constants, 0, offsetof(DrawConstants, lights));
    else
    {
        constants.fixed_transform = {};
        constants.fog = {};
        constants.lighting_options = {};
        constants.stream.enabled = {};
    }
    const bool transform_uv = fixed && !points && !material.diffuse && !material.reflections && !planar_base && !material.projector_only && unit.matrix_enabled;
    const StaticExpandedDrawEntry* static_expanded_entry = nullptr;
    if (deferred_indexed || deferred_array)
    {
        const auto expand_dynamic = [&]() {
            vertices.reserve(direct->count);
            if (deferred_indexed)
            {
                const auto* idx = reinterpret_cast<const uint16_t*>(cpu.host(direct->indexed_source));
                for (unsigned i = 0; i < direct->count; ++i) fetch_array_vertex(cpu, idx[i]);
                deferred_indexed = false;
            }
            else
            {
                for (unsigned i = 0; i < direct->count; ++i) fetch_array_vertex(cpu, direct->array_start + i);
                deferred_array = false;
            }
            for (const auto& v : vertices)
                if (!fixed && !preview && !projected_texture && !points && (v[0][3] <= 0 || (specular && (v[4][0] || v[4][1] || v[4][2]))))
                    cpu.stop(cpu.eip, "Xbox textured strip reciprocal W or secondary color");
        };
        if (deferred_indexed && !fixed && !preview && !projected_texture) expand_dynamic();
        else
        {
            const uint32_t src_addr = deferred_indexed ? direct->indexed_source : (0x80000000u | (direct->array_start & 0x7fffffffu));
            const uint32_t idx_count = direct->count;
            uint64_t pack_key = uint64_t(fixed) | (uint64_t(lighting) << 1) | (uint64_t(specular) << 2) |
                (uint64_t((light_control & 0x20000) != 0) << 3) | (uint64_t(preview) << 4) |
                (uint64_t(projected_texture) << 5) | (uint64_t(second_uv) << 6) |
                (uint64_t(detail_slot) << 7) | (uint64_t(base_unit) << 11) |
                (uint64_t(transform_uv) << 13) | (uint64_t(pitched) << 14) |
                (uint64_t(material.four_tap) << 15) | (uint64_t(material.edge_filter || material.glare_sum) << 16) |
                (uint64_t(deferred_array) << 17);
            if (material.edge_filter || material.glare_sum)
                pack_key ^= (uint64_t(texture_units[1].width) << 20) ^ (uint64_t(texture_units[1].height) << 36);
            if (pitched && material.four_tap)
            {
                for (unsigned u = 1; u <= 3; ++u)
                    pack_key = pack_key * 1315423911ull ^ (uint64_t(texture_units[u].width) << 16) ^ texture_units[u].height;
            }
            uint32_t used_mask = 1u << 0;
            if ((fixed && lighting) || material.reflections || planar_base || track_lighting) used_mask |= 1u << 2;
            if (!preview) used_mask |= 1u << (projected_texture ? 5u : 3u);
            if (!preview && (specular || (fixed && lighting))) used_mask |= 1u << 4;
            if (!material.diffuse) used_mask |= 1u << (preview ? 7u : transform_uv ? 9u : (9u + base_unit));
            if (second_uv) used_mask |= 1u << detail_slot;
            if (pitched && material.four_tap) used_mask |= (1u << 10) | (1u << 11) | (1u << 12);
            const uint32_t used_defaults_mask = used_mask & ~active_vertex_slots;

            if (static_expanded_draws.empty()) static_expanded_draws.resize(8192);
            const uint32_t key_hash = ((src_addr * 31u + idx_count) * 31u + vertex_offsets[0] + uint32_t(pack_key)) * 2654435761u;
            const uint32_t set_base = (key_hash >> 21) * 4u;
            const auto revision = guest_memory->dma_mapping_revision();
            const auto* index_bytes = deferred_indexed ? cpu.host(src_addr) : nullptr;

            bool hit = false;
            StaticExpandedDrawEntry* victim = nullptr;
            for (uint32_t way = 0; way < 4u; ++way)
            {
                auto& candidate = static_expanded_draws[set_base + way];
                bool match = candidate.generation == static_cache_generation && candidate.source == src_addr &&
                    candidate.count == idx_count && candidate.primitive == primitive && candidate.stride == vertex_stride &&
                    candidate.dma_revision == revision && candidate.pack_key == pack_key &&
                    candidate.used_defaults_mask == used_defaults_mask &&
                    candidate.vertex_formats == vertex_formats && candidate.vertex_offsets == vertex_offsets;
                if (match && preview)
                {
                    match = !std::memcmp(candidate.preview_color.data(), vertex_constants[108].data(), 16) &&
                            (!specular || !std::memcmp(candidate.preview_secondary.data(), vertex_constants[113].data(), 16));
                }
                if (match && used_defaults_mask)
                {
                    for (uint32_t m = used_defaults_mask; m && match; m &= m - 1)
                    {
                        unsigned long s;
                        _BitScanForward(&s, m);
                        if (candidate.used_defaults[s] != vertex_attributes[s]) match = false;
                    }
                }
                if (match)
                {
                    bool clean = true;
                    for (uint8_t r = 0; r < candidate.vb_range_count && clean; ++r)
                    {
                        auto& rng = candidate.vb_ranges[r];
                        if (!range_pages_clean(rng.first_page, rng.last_page, rng.validated_write))
                            clean = false;
                    }
                    if (clean && deferred_indexed)
                    {
                        if (candidate.ib_protected)
                        {
                            if (!range_pages_clean(candidate.ib_first_page, candidate.ib_last_page, candidate.ib_validated_write))
                                clean = false;
                        }
                        else if (candidate.ib_shadow.size() != idx_count ||
                                 std::memcmp(candidate.ib_shadow.data(), index_bytes, idx_count * 2) != 0)
                            clean = false;
                    }
                    if (clean)
                    {
                        static_expanded_entry = &candidate;
                        for (uint32_t m = active_vertex_slots; m; m &= m - 1)
                        {
                            unsigned long s;
                            _BitScanForward(&s, m);
                            vertex_attributes[s] = candidate.last_vertex[s];
                        }
                        if (profile_end_ms) ++profile_static_expanded_hits;
                        hit = true;
                        break;
                    }
                    victim = &candidate;
                    break;
                }
                if (!victim && candidate.generation != static_cache_generation)
                    victim = &candidate;
            }
            auto& entry = victim ? *victim : static_expanded_draws[set_base + ((static_expanded_victim++) & 3u)];
            if (!hit)
            {
                const auto* src_idx = deferred_indexed ? reinterpret_cast<const uint16_t*>(index_bytes) : nullptr;
                uint32_t lowest = deferred_indexed ? src_idx[0] : direct->array_start;
                uint32_t highest = deferred_indexed ? src_idx[0] : (direct->array_start + idx_count - 1);
                if (deferred_indexed)
                {
                    for (unsigned i = 1; i < idx_count; ++i)
                    {
                        if (src_idx[i] < lowest) lowest = src_idx[i];
                        if (src_idx[i] > highest) highest = src_idx[i];
                    }
                }
                bool can_cache = true;
                uint32_t ib_fp = 0, ib_lp = 0;
                bool ib_protected = true;
                if (deferred_indexed)
                {
                    const bool ib_in_phys = src_addr >= phys_base && uint64_t(src_addr) + idx_count * 2 <= uint64_t(phys_base) + (uint64_t(phys_pages) << 12);
                    ib_protected = ib_in_phys && arm_write_barrier(cpu, src_addr, idx_count * 2, ib_fp, ib_lp);
                    if (ib_in_phys && !ib_protected) can_cache = false;
                }

                std::array<StaticExpandedDrawEntry::PageRange, 8> vb_ranges{};
                uint8_t vb_range_count = 0;
                for (uint32_t m = active_vertex_slots; m && can_cache; m &= m - 1)
                {
                    unsigned long s;
                    _BitScanForward(&s, m);
                    const uint32_t fmt = vertex_formats[s], sz = vertex_sizes[s];
                    const uint32_t st = fmt >> 8;
                    if (!sz || !st) { can_cache = false; break; }
                    const uint64_t lo_phys = uint64_t(vertex_offsets[s]) + uint64_t(st) * lowest;
                    const uint64_t hi_phys = uint64_t(vertex_offsets[s]) + uint64_t(st) * highest + sz;
                    if (hi_phys > (64u << 20)) { can_cache = false; break; }
                    const uint32_t span_bytes = uint32_t(hi_phys - lo_phys);
                    uint32_t dma_remaining = 0;
                    uint32_t guest_addr = 0;
                    if (!guest_memory->try_dma_address(uint32_t(lo_phys), sz, guest_addr, &dma_remaining) ||
                        dma_remaining < span_bytes)
                    {
                        can_cache = false;
                        break;
                    }
                    uint32_t fp = 0, lp = 0;
                    if (!arm_write_barrier(cpu, guest_addr, span_bytes, fp, lp)) { can_cache = false; break; }
                    bool merged = false;
                    for (uint8_t r = 0; r < vb_range_count; ++r)
                    {
                        if (fp <= vb_ranges[r].last_page + 1 && lp + 1 >= vb_ranges[r].first_page)
                        {
                            vb_ranges[r].first_page = (std::min)(vb_ranges[r].first_page, fp);
                            vb_ranges[r].last_page = (std::max)(vb_ranges[r].last_page, lp);
                            merged = true;
                            break;
                        }
                    }
                    if (!merged)
                    {
                        if (vb_range_count >= vb_ranges.size()) { can_cache = false; break; }
                        vb_ranges[vb_range_count++] = {fp, lp, texture_write_epoch};
                    }
                }
                if (can_cache)
                {
                    const unsigned range = unsigned(highest) - lowest + 1;
                    const bool use_indexed = deferred_indexed && range <= 65535 && range <= idx_count * 2 + 64;
                    const uint32_t upload_verts = use_indexed ? range : idx_count;
                    const uint32_t vb_bytes = upload_verts * vertex_stride;
                    const uint32_t ib_words = use_indexed ? ((idx_count + 1u) & ~1u) : 0u;
                    ensure_static_buffers();
                    uint32_t aligned_cursor = ((static_expanded_cursor + vertex_stride - 1) / vertex_stride) * vertex_stride;
                    if (aligned_cursor + vb_bytes > static_expanded_capacity || static_ib_cursor + ib_words > static_ib_capacity)
                    {
                        reset_static_cache();
                        aligned_cursor = 0;
                    }
                    if (vb_bytes <= static_expanded_capacity && ib_words <= static_ib_capacity)
                    {
                        static_expanded_scratch.resize(vb_bytes);
                        auto& packed_buf = static_expanded_scratch;
                        uint8_t* dst = packed_buf.data();
                        const auto write_packed = [&](const Vertex& source_v) {
                            if (!fixed && !preview && !projected_texture && !points && (source_v[0][3] <= 0 || (specular && (source_v[4][0] || source_v[4][1] || source_v[4][2]))))
                                cpu.stop(cpu.eip, "Xbox textured strip reciprocal W or secondary color");
                            DrawVertex vertex{};
                            vertex.position = source_v[0];
                            vertex.color = source_v[projected_texture ? 5 : 3];
                            vertex.texcoord = source_v[9 + base_unit];
                            vertex.normal = source_v[2];
                            if (second_uv) vertex.taps[0] = source_v[detail_slot];
                            if (material.edge_filter || material.glare_sum)
                            {
                                vertex.taps[0][0] /= texture_units[1].width;
                                vertex.taps[0][1] /= texture_units[1].height;
                            }
                            if (specular || (fixed && lighting)) vertex.secondary = source_v[4];
                            if (!(fixed && lighting) && (!specular || !(light_control & 0x20000))) vertex.secondary[3] = 1;
                            if (preview)
                            {
                                std::memcpy(vertex.color.data(), vertex_constants[108].data(), 16);
                                if (specular) std::memcpy(vertex.secondary.data(), vertex_constants[113].data(), 16);
                                const auto& uv = source_v[7];
                                vertex.texcoord = {uv[0], uv[1], 0, 1};
                            }
                            if (transform_uv) vertex.texcoord = source_v[9];
                            if (pitched && material.four_tap)
                            {
                                auto uv = [&](unsigned slot) {
                                    auto coord = source_v[slot];
                                    coord[0] /= texture_units[slot - 9].width;
                                    coord[1] /= texture_units[slot - 9].height;
                                    return coord;
                                };
                                vertex.taps[0] = uv(10);
                                vertex.taps[1] = uv(11);
                                vertex.taps[2] = uv(12);
                            }
                            std::memcpy(dst, &vertex, offsetof(DrawVertex, taps));
                            if (material.four_tap) std::memcpy(dst + offsetof(DrawVertex, taps), vertex.taps.data(), sizeof(vertex.taps));
                            else if (second_uv) std::memcpy(dst + offsetof(DrawVertex, taps), vertex.taps.data(), sizeof(vertex.taps[0]));
                            dst += vertex_stride;
                        };
                        Vertex v = vertex_attributes;
                        std::array<float, 4> pos_first{}, pos_mid{}, pos_last{};
                        bool pos_varies = false;
                        float pos_min_x = 0, pos_max_x = 0, pos_min_y = 0, pos_max_y = 0, pos_min_z = 0, pos_max_z = 0;
                        bool pos_w_one = true;
                        float uv_min_x = 0, uv_max_x = 0, uv_min_y = 0, uv_max_y = 0;
                        bool bounds_init = false;
                        const auto update_bounds = [&](const Vertex& bv) {
                            const float px = bv[0][0], py = bv[0][1], pz = bv[0][2];
                            if (bv[0][3] != 1.f) pos_w_one = false;
                            const float ux = bv[9 + base_unit][0], uy = bv[9 + base_unit][1];
                            if (!bounds_init)
                            {
                                pos_min_x = pos_max_x = px; pos_min_y = pos_max_y = py; pos_min_z = pos_max_z = pz;
                                uv_min_x = uv_max_x = ux; uv_min_y = uv_max_y = uy;
                                bounds_init = true;
                            }
                            else
                            {
                                if (px < pos_min_x) pos_min_x = px;
                                if (px > pos_max_x) pos_max_x = px;
                                if (py < pos_min_y) pos_min_y = py;
                                if (py > pos_max_y) pos_max_y = py;
                                if (pz < pos_min_z) pos_min_z = pz;
                                if (pz > pos_max_z) pos_max_z = pz;
                                if (ux < uv_min_x) uv_min_x = ux;
                                if (ux > uv_max_x) uv_max_x = ux;
                                if (uy < uv_min_y) uv_min_y = uy;
                                if (uy > uv_max_y) uv_max_y = uy;
                            }
                        };
                        if (use_indexed)
                        {
                            const uint16_t i_first = src_idx[0], i_mid = src_idx[idx_count / 2], i_last = src_idx[idx_count - 1];
                            entry.rt_positions.clear();
                            if (use_rtgi) entry.rt_positions.reserve(highest - lowest + 1u);
                            for (unsigned vi = lowest; vi <= highest; ++vi)
                            {
                                fetch_array_vertex_into(cpu, vi, v);
                                if (vi == i_first) pos_first = v[0];
                                if (vi == i_mid) pos_mid = v[0];
                                if (vi == i_last) pos_last = v[0];
                                if (vi != lowest && v[0] != pos_first) pos_varies = true;
                                update_bounds(v);
                                if (use_rtgi) entry.rt_positions.push_back({v[0][0], v[0][1], v[0][2]});
                                write_packed(v);
                            }
                            fetch_array_vertex_into(cpu, i_last, v);
                        }
                        else
                        {
                            entry.rt_positions.clear();
                            if (use_rtgi) entry.rt_positions.reserve(idx_count);
                            for (unsigned i = 0; i < idx_count; ++i)
                            {
                                fetch_array_vertex_into(cpu, deferred_indexed ? src_idx[i] : (lowest + i), v);
                                if (i == 0) pos_first = v[0];
                                if (i == idx_count / 2) pos_mid = v[0];
                                if (i == idx_count - 1) pos_last = v[0];
                                if (i != 0 && v[0] != pos_first) pos_varies = true;
                                update_bounds(v);
                                if (use_rtgi) entry.rt_positions.push_back({v[0][0], v[0][1], v[0][2]});
                                write_packed(v);
                            }
                        }
                        upload_static_buffer(static_expanded_vb, aligned_cursor, packed_buf.data(), vb_bytes);
                        const uint32_t ib_first = static_ib_cursor;
                        if (use_indexed)
                        {
                            static_ib_scratch.assign(ib_words, 0);
                            auto& rebased = static_ib_scratch;
                            for (unsigned i = 0; i < idx_count; ++i) rebased[i] = uint16_t(src_idx[i] - lowest);
                            upload_static_buffer(static_ib, ib_first * 2, rebased.data(), ib_words * 2);
                            static_ib_cursor += ib_words;
                        }
                        // Build local-space triangle list once for dynamic RTGI BLAS.
                        entry.rt_indices.clear();
                        if (use_rtgi && pos_w_one && idx_count >= 3)
                        {
                            auto idx_at = [&](unsigned k) -> uint32_t {
                                return use_indexed ? uint32_t(src_idx[k] - lowest) : k;
                            };
                            if (primitive == 5) // TRIANGLELIST
                            {
                                const unsigned tris = idx_count / 3u;
                                entry.rt_indices.reserve(tris * 3u);
                                for (unsigned t = 0; t < tris; ++t)
                                {
                                    uint32_t i0 = idx_at(t * 3u), i1 = idx_at(t * 3u + 1u), i2 = idx_at(t * 3u + 2u);
                                    if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                                    entry.rt_indices.push_back(i0);
                                    entry.rt_indices.push_back(i1);
                                    entry.rt_indices.push_back(i2);
                                }
                            }
                            else if (primitive == 6) // TRIANGLESTRIP
                            {
                                entry.rt_indices.reserve((idx_count - 2u) * 3u);
                                for (unsigned t = 0; t + 2u < idx_count; ++t)
                                {
                                    uint32_t i0 = idx_at(t), i1 = idx_at(t + 1u), i2 = idx_at(t + 2u);
                                    if (t & 1u) std::swap(i0, i1);
                                    if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                                    entry.rt_indices.push_back(i0);
                                    entry.rt_indices.push_back(i1);
                                    entry.rt_indices.push_back(i2);
                                }
                            }
                            else if (primitive == 7) // TRIANGLEFAN
                            {
                                entry.rt_indices.reserve((idx_count - 2u) * 3u);
                                const uint32_t i0 = idx_at(0);
                                for (unsigned t = 0; t + 2u < idx_count; ++t)
                                {
                                    uint32_t i1 = idx_at(t + 1u), i2 = idx_at(t + 2u);
                                    if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                                    entry.rt_indices.push_back(i0);
                                    entry.rt_indices.push_back(i1);
                                    entry.rt_indices.push_back(i2);
                                }
                            }
                            else if (primitive == 8 && idx_count >= 4) // QUADS
                            {
                                const unsigned quads = idx_count / 4u;
                                entry.rt_indices.reserve(quads * 6u);
                                for (unsigned q = 0; q < quads; ++q)
                                {
                                    uint32_t i0 = idx_at(q * 4u), i1 = idx_at(q * 4u + 1u), i2 = idx_at(q * 4u + 2u), i3 = idx_at(q * 4u + 3u);
                                    entry.rt_indices.push_back(i0); entry.rt_indices.push_back(i1); entry.rt_indices.push_back(i2);
                                    entry.rt_indices.push_back(i0); entry.rt_indices.push_back(i2); entry.rt_indices.push_back(i3);
                                }
                            }
                        }
                        static_expanded_cursor = aligned_cursor + vb_bytes;

                        entry.generation = static_cache_generation;
                        entry.source = src_addr;
                        entry.count = idx_count;
                        entry.primitive = primitive;
                        entry.stride = vertex_stride;
                        entry.dma_revision = revision;
                        entry.pack_key = pack_key;
                        entry.used_defaults_mask = used_defaults_mask;
                        entry.vertex_formats = vertex_formats;
                        entry.vertex_offsets = vertex_offsets;
                        if (preview)
                        {
                            std::memcpy(entry.preview_color.data(), vertex_constants[108].data(), 16);
                            if (specular) std::memcpy(entry.preview_secondary.data(), vertex_constants[113].data(), 16);
                        }
                        if (used_defaults_mask)
                        {
                            for (uint32_t m = used_defaults_mask; m; m &= m - 1)
                            {
                                unsigned long s;
                                _BitScanForward(&s, m);
                                entry.used_defaults[s] = vertex_attributes[s];
                            }
                        }
                        entry.ib_first_page = ib_fp;
                        entry.ib_last_page = ib_lp;
                        entry.ib_validated_write = texture_write_epoch;
                        entry.ib_protected = ib_protected;
                        entry.indexed = use_indexed;
                        entry.vb_range_count = vb_range_count;
                        entry.vb_ranges = vb_ranges;
                        entry.vb_first_vertex = aligned_cursor / vertex_stride;
                        entry.ib_first_index = ib_first;
                        entry.pos_first = pos_first;
                        entry.pos_mid = pos_mid;
                        entry.pos_last = pos_last;
                        entry.pos_varies = pos_varies;
                        entry.pos_min_x = pos_min_x;
                        entry.pos_max_x = pos_max_x;
                        entry.pos_min_y = pos_min_y;
                        entry.pos_max_y = pos_max_y;
                        entry.pos_min_z = pos_min_z;
                        entry.pos_max_z = pos_max_z;
                        entry.pos_w_one = pos_w_one;
                        entry.uv_min_x = uv_min_x;
                        entry.uv_max_x = uv_max_x;
                        entry.uv_min_y = uv_min_y;
                        entry.uv_max_y = uv_max_y;
                        entry.last_vertex = v;
                        if (deferred_indexed && !ib_protected)
                        {
                            entry.ib_shadow.resize(idx_count);
                            std::memcpy(entry.ib_shadow.data(), index_bytes, idx_count * 2);
                        }
                        else entry.ib_shadow.clear();
                        for (uint32_t m = active_vertex_slots; m; m &= m - 1)
                        {
                            unsigned long s;
                            _BitScanForward(&s, m);
                            vertex_attributes[s] = v[s];
                        }
                        static_expanded_entry = &entry;
                        if (profile_end_ms) ++profile_static_expanded_misses;
                    }
                    else expand_dynamic();
                }
                else expand_dynamic();
            }
        }
    }
    if (packed_normal)
    {
        const unsigned uv_slot = transform_uv ? 9 : 9 + base_unit;
        StreamConstants stream{};
        stream.color = vertex_attributes[3];
        if (lighting || specular) stream.secondary = vertex_attributes[4];
        if (!lighting && (!specular || !(light_control & 0x20000))) stream.secondary[3] = 1;
        stream.enabled[0] = active_vertex_slots & (1u << uv_slot);
        stream.enabled[1] = active_vertex_slots & (1u << detail_slot);
        if (!stream.enabled[0]) stream.uv = vertex_attributes[uv_slot];
        if (second_uv && !stream.enabled[1]) stream.tap = vertex_attributes[detail_slot];
        constants.stream = stream;
    }
    constants.stream.enabled[2] = packed_color ? 1u : 0u;
    const bool direct_table = texture_table && !check_geometry && !mirror_active && !preview && !projected_texture;
    if (transform_uv && !direct_table) constants.texmat[0] = unit.matrix;
    constants.uv_transform = {float(transform_uv), pitched ? 1.f / unit.width : 1.f,
                              pitched ? 1.f / unit.height : 1.f, 0};
    if (packed_color) constants.lighting_options = {unsigned(specular != 0) << 2, light_control, 0, 0};
    unsigned active_lights = 0, reviewed_texture = 0;
    unsigned pbr_lit_flags = 0;
    bool unlit_pbr = false;
    unsigned unlit_pbr_flags = 0;
    std::array<float, 4> unlit_pbr_params{};
    std::array<float, 4> unlit_sun_dir{};
    std::array<float, 4> unlit_sun_radiance{};
    if (fixed && lighting)
    {
        if (!direct_table)
        {
            constants.model = model_view[0];
            constants.inverse = inverse_model_view[0];
            constants.material = material_emission_alpha;
            constants.eye = eye_position;
            std::copy_n(scene_ambient.begin(), 3, constants.ambient.begin());
            constants.ambient[3] = 0;
            std::copy_n(specular_parameters.begin(), 3, constants.power.begin());
            constants.power[3] = 0;
        }
        constants.pbr = {};
        const bool suppress_legacy_spots = use_modern_headlights() && !check_purchase && !mirror_active && cpu.rd32(0x51fc60) >= 3u;
        prepare_shader_lights(suppress_legacy_spots);
        active_lights = shader_light_count;
        if (!texture_table || check_geometry)
            std::copy_n(shader_lights.begin(), active_lights, constants.lights.begin());
        const bool additive_blend = blend.enable_blend &&
            blend.dst_color_blendfactor == SDL_GPU_BLENDFACTOR_ONE;
        const bool skip_sky_pbr = !indexed_car && is_course_scene(cpu.rd32(0x51fc60)) &&
                                  (!fog_enabled || !draw_depth.enable_depth_write);
        const bool skip_particle_pbr = emissive_only_material || additive_blend || translucent_particle;
        if (use_pbr && original_material && active_lights && !skip_sky_pbr && !skip_particle_pbr)
        {
            const auto& response = lit_material(cpu);
            const auto& inferred = response.inferred;
            const auto& p = inferred.material;
            const bool skip_blended_non_car_pbr = !indexed_car && blend.enable_blend && !showroom_floor_pass &&
                !draw_depth.enable_depth_test &&
                p.surface != sgt::host::PbrSurface::Glass && p.surface != sgt::host::PbrSurface::Water;
            if (!skip_blended_non_car_pbr)
            {
                if (!reported_car_role && indexed_car && indexed_mesh.model != UINT32_MAX && (response.inputs.flags & 7) &&
                    ((check_geometry && course_renderer_entered) || (check_purchase && !awaiting_garage_probe)))
                {
                    log << "Xbox indexed car material used authored " << sgt::host::pbr_surface_name(response.authored)
                        << " for model " << indexed_mesh.model << " at material 0x" << std::hex << indexed_material << std::dec << ".\n" << std::flush;
                    reported_car_role = true;
                }
                if (inferred.confidence) reviewed_texture = response.inputs.texture;
                constants.pbr = {p.roughness, p.metallic, p.clear_coat, p.clear_coat_roughness};
                if (indexed_car && !indexed_mesh.rotating_wheel() && indexed_mesh.corner == UINT32_MAX &&
                    p.surface == sgt::host::PbrSurface::Paint)
                {
                    bool applied_custom = false;
                    if (paint_studio)
                    {
                        const uint32_t race_model_id = (scene_id >= 3u && indexed_mesh.owner < 16u) ? cpu.rd32(0x523338u + indexed_mesh.owner * 4u) : 0xffffu;
                        const auto cp = paint_studio->resolve_paint_for_draw(scene_id, indexed_mesh.owner, race_model_id);
                        if (cp.active)
                        {
                            constants.pbr = {cp.roughness, cp.metallic, cp.clear_coat, cp.clear_coat_roughness};
                            applied_custom = true;
                        }
                    }
                    if (!applied_custom && use_factory_paints)
                    {
                        const auto fp = sgt::host::resolve_factory_paint_pbr(cpu, scene_id, indexed_mesh.owner, indexed_mesh.model);
                        if (fp.valid)
                        {
                            constants.pbr = {fp.roughness, fp.metallic, fp.clear_coat, fp.clear_coat_roughness};
                        }
                    }
                }
                // The Xbox showroom floor is alpha-blended over an already-rendered upside-down
                // planar mirror copy of the car. Keep calibrated satin tile PBR + clean per-pixel
                // normals for shadows/GTAO/RTGI diffuse bounce, and set flag 8192u so SSR/RTR do
                // not trace a second, bias-shifted copy of the car on top of the planar mirror.
                if (showroom_floor_pass)
                    constants.pbr = {0.32f, 0.0f, 0.0f, 0.30f};
                if (!mirror_active && !preview && !projected_texture)
                {
                    pbr_lit_flags = 32u;
                    if (indexed_car && p.surface == sgt::host::PbrSurface::Paint) pbr_lit_flags |= 32768u;
                    if (p.surface == sgt::host::PbrSurface::WheelAtlas) pbr_lit_flags |= 64u;
                    if (!showroom_floor_pass && p.surface == sgt::host::PbrSurface::Glass) pbr_lit_flags |= 256u;
                    if (!showroom_floor_pass && p.surface == sgt::host::PbrSurface::Water) pbr_lit_flags |= 512u;
                    if (!indexed_car && !showroom_floor_pass) pbr_lit_flags |= 2048u;
                    if (blend.enable_blend && blend.src_color_blendfactor == SDL_GPU_BLENDFACTOR_SRC_ALPHA) pbr_lit_flags |= 4096u;
                    if (showroom_floor_pass) pbr_lit_flags |= 8192u;
                }
                if (!reported_pbr || (inferred.confidence && !reported_inference))
                {
                    log << "Xbox GPU PBR material " << sgt::host::pbr_surface_name(p.surface)
                        << ", texture " << response.inputs.texture << ", reviewed confidence " << inferred.confidence
                        << ", roughness " << p.roughness << ".\n" << std::flush;
                    reported_pbr = true;
                    reported_inference |= inferred.confidence != 0;
                }
            }
        }
        constants.lighting_options = {1u | (unsigned(extended_scene_active() && color_format == rgba_target_format) << 4) | (unsigned(normalize_normals != 0) << 1) |
            (unsigned(specular != 0) << 2) | (unsigned(track_lighting) << 3), light_control, color_material, active_lights};
    }
    else if (use_pbr && showroom_floor_pass && !lighting && texture_table && !material.diffuse)
    {
        // Showroom floor tiles already alpha-blend over the Xbox's upside-down planar mirror car.
        // Keep clean floor normals in gSsrSurfaceOut for shadows/GTAO/RTGI diffuse GI with satin
        // IBL shading, and set flag 8192u to suppress duplicate SSR/RTR car reflections.
        unlit_pbr = true;
        unlit_pbr_flags = 128u | 8192u | ((blend.enable_blend && blend.src_color_blendfactor == SDL_GPU_BLENDFACTOR_SRC_ALPHA) ? 4096u : 0u);
        unlit_pbr_params = {0.32f, 0.0f, 0.0f, 0.30f};
        if (stage_lighting.valid)
        {
            unlit_sun_dir = {stage_lighting.sun_eye_dir[0], stage_lighting.sun_eye_dir[1], stage_lighting.sun_eye_dir[2], stage_lighting.direct_share};
            unlit_sun_radiance = {stage_lighting.scenery_diffuse[0], stage_lighting.scenery_diffuse[1], stage_lighting.scenery_diffuse[2], stage_lighting.scenery_strength};
        }
    }
    // The original white-emission path still supplies the combiner color and alpha.
    // Apply the same stage lighting as vertex-colored scenery after texture mixing.
    const bool opaque_room = showroom_scene && !showroom_floor_pass && depth_target && !blend.enable_blend &&
        draw_depth.enable_depth_write && !draw_raster.enable_depth_bias;
    if (use_pbr && fixed && (!lighting || baked_scenery) && original_textured_material && !indexed_car &&
        texture_table && !material.diffuse && !count_visibility && !mirror_active && !preview &&
        !projected_texture && !paint && !effect_afs_material && !hud_overlay_pass &&
        ((course_scene && fog_enabled) || opaque_room))
    {
        const uint32_t tex_key = cpu.rd32(indexed_material + 0x90);
        const auto& um = unlit_material(tex_key, blend.enable_blend);
        const auto s = um.inferred.material.surface;
        const bool is_glass = s == sgt::host::PbrSurface::Glass;
        const bool is_water = s == sgt::host::PbrSurface::Water;
        const bool is_asphalt = s == sgt::host::PbrSurface::Asphalt;
        const bool foliage = s == sgt::host::PbrSurface::Vegetation;
        const bool classified_surface = um.inferred.confidence > 0 && s != sgt::host::PbrSurface::Unknown;
        const bool opaque_world_fallback = !classified_surface && !blend.enable_blend && draw_depth.enable_depth_write;
        if ((classified_surface || opaque_world_fallback) &&
            (!blend.enable_blend || is_glass || is_water) &&
            draw_depth.enable_depth_test &&
            (draw_depth.enable_depth_write || is_glass || is_water))
        {
            const auto& p = um.inferred.material;
            unlit_pbr = true;
            unlit_pbr_flags = 128u | (is_glass ? 256u : 0u) | (is_water ? 512u : 0u) | (is_asphalt ? 1024u : 0u) |
                (foliage ? 16384u : 0u) |
                ((blend.enable_blend && blend.src_color_blendfactor == SDL_GPU_BLENDFACTOR_SRC_ALPHA) ? 4096u : 0u);
            unlit_pbr_params = classified_surface
                ? std::array<float, 4>{p.roughness, p.metallic, p.clear_coat, p.clear_coat_roughness}
                : std::array<float, 4>{0.78f, 0.0f, 0.0f, 0.0f};
            if (stage_lighting.valid)
            {
                unlit_sun_dir = {stage_lighting.sun_eye_dir[0], stage_lighting.sun_eye_dir[1], stage_lighting.sun_eye_dir[2], stage_lighting.direct_share};
                unlit_sun_radiance = {stage_lighting.scenery_diffuse[0], stage_lighting.scenery_diffuse[1], stage_lighting.scenery_diffuse[2], stage_lighting.scenery_strength};
            }
            else if (auto sd = scene_depths.find(color_target); sd != scene_depths.end() && sd->second.key_light[3] > 0)
            {
                unlit_sun_dir = sd->second.key_light;
                unlit_sun_radiance = sd->second.sun_radiance;
            }
            else if (last_course_key_light[3] > 0)
            {
                unlit_sun_dir = last_course_key_light;
                unlit_sun_radiance = last_course_sun_radiance;
            }
            else if (current_camera.valid)
            {
                const float wx = 0.35f, wy = 0.80f, wz = 0.45f;
                const auto& v = current_camera.view;
                unlit_sun_dir = {wx * v[0] + wy * v[4] + wz * v[8],
                                 wx * v[1] + wy * v[5] + wz * v[9],
                                 wx * v[2] + wy * v[6] + wz * v[10], 0.75f};
                unlit_sun_radiance = {0.82f, 0.79f, 0.74f, 0.f};
            }
            else
            {
                unlit_sun_dir = {0.25f, 0.82f, -0.50f, 0.70f};
                unlit_sun_radiance = {0.82f, 0.79f, 0.74f, 0.f};
            }
        }
    }
    if (linear_w_course_bias)
    {
        constants.uv_transform[3] = linear_w_bias_meters;
        constants.lighting_options[0] |= linear_w_bias_flag;
    }
    constants.origin = {2.f * surface_clip.x / surface_clip.w, -2.f * surface_clip.y / surface_clip.h};
    constants.size_scale = {float(surface_clip.w), float(surface_clip.h)};
    std::memcpy(&constants.size_scale[2], vertex_constants[0].data(), 8);
    std::memcpy(constants.bias.data(), vertex_constants[1].data(), 8);
    std::array<float, 16> draw_composite = composite_matrix;
    bool interp_rev_z_built_from_mv = false;
    float interp_rev_z_m10 = 0.f, interp_rev_z_m11 = 0.f, interp_rev_z_m14 = 0.f;
    float interp_rev_z_w_scale = 1.f;
    float interp_rev_z_dscale = 1.f;
    if (fixed)
    {
        if (rev_z)
        {
            const double dscale = double(depth_clip[1]);
            interp_rev_z_dscale = depth_clip[1];
            const uint32_t dev = cpu.rd32(0x214f88);
            const bool can_check_proj = dev && viewport_offset[2] == 0.f;
            float m10 = 0.f, m11 = 0.f, m14 = 0.f, m15 = 1.f;
            if (can_check_proj)
            {
                const uint32_t proj = dev + 0xca0;
                m10 = cpu.rdf32(proj + 40);
                m11 = cpu.rdf32(proj + 44);
                m14 = cpu.rdf32(proj + 56);
                m15 = cpu.rdf32(proj + 60);
            }
            const bool rev_z_hit = rev_z_cache.valid &&
                rev_z_cache.depth_scale == depth_clip[1] &&
                rev_z_cache.m10 == m10 && rev_z_cache.m11 == m11 &&
                rev_z_cache.m14 == m14 && rev_z_cache.m15 == m15 &&
                std::memcmp(rev_z_cache.comp_rows23.data(), &composite_matrix[8], 8 * sizeof(float)) == 0 &&
                (!can_check_proj || std::memcmp(rev_z_cache.mv_rows23.data(), &model_view[0][8], 8 * sizeof(float)) == 0);
            if (rev_z_hit)
            {
                std::memcpy(&draw_composite[8], rev_z_cache.row2.data(), 4 * sizeof(float));
                interp_rev_z_built_from_mv = rev_z_cache.built_from_mv;
                if (rev_z_cache.built_from_mv)
                {
                    interp_rev_z_m10 = m10;
                    interp_rev_z_m11 = m11;
                    interp_rev_z_m14 = m14;
                    interp_rev_z_w_scale = rev_z_cache.w_scale;
                }
            }
            else
            {
                bool built_from_mv = false;
                if (can_check_proj && m11 != 0.f && m15 == 0.f && std::isfinite(m10) && std::isfinite(m11) && std::isfinite(m14))
                {
                    // Reconstruct reversed-Z row directly from model_view and projection in double
                    // precision so small near planes (e.g. 0.001 in garage/showroom W-buffer scenes)
                    // avoid catastrophic float32 cancellation inside composite_matrix.
                    // Xbox D3D8 W-buffer scenes also premultiply composite_matrix by a homogeneous
                    // scale (e.g. 16.0 / zNear = 16000); recover that scale from row 3 so the
                    // reconstructed Z row matches clip.w without float32 ULP cancellation.
                    double w_num = 0.0, w_den = 0.0;
                    for (unsigned k = 0; k < 4; ++k)
                    {
                        const double base_w = double(m11) * double(model_view[0][8 + k]);
                        w_num += double(composite_matrix[12 + k]) * base_w;
                        w_den += base_w * base_w;
                    }
                    const double w_scale = (w_den > 1e-12) ? (w_num / w_den) : 0.0;
                    bool matches = w_scale > 1e-6 && std::isfinite(w_scale);
                    for (unsigned k = 0; matches && k < 4; ++k)
                    {
                        const double exp_w = w_scale * double(m11) * double(model_view[0][8 + k]);
                        const double exp_z = w_scale * (double(m10) * double(model_view[0][8 + k]) +
                                                        double(m14) * double(model_view[0][12 + k])) * dscale;
                        const double tol_w = 1e-3 * (std::max)(1.0, std::abs(exp_w));
                        const double tol_z = 1e-3 * (std::max)(dscale, std::abs(exp_z));
                        if (std::abs(double(composite_matrix[12 + k]) - exp_w) > tol_w ||
                            std::abs(double(composite_matrix[8 + k]) - exp_z) > tol_z)
                        {
                            matches = false;
                            break;
                        }
                    }
                    if (matches)
                    {
                        const double a_rev = double(m11) - double(m10);
                        const double b_rev = -double(m14);
                        for (unsigned k = 0; k < 4; ++k)
                            draw_composite[8 + k] = float(w_scale * (a_rev * double(model_view[0][8 + k]) +
                                                                     b_rev * double(model_view[0][12 + k])) * dscale);
                        built_from_mv = true;
                        interp_rev_z_built_from_mv = true;
                        interp_rev_z_m10 = m10;
                        interp_rev_z_m11 = m11;
                        interp_rev_z_m14 = m14;
                        interp_rev_z_w_scale = float(w_scale);
                    }
                }
                if (!built_from_mv)
                {
                    for (unsigned k = 0; k < 4; ++k)
                        draw_composite[8 + k] = float(double(composite_matrix[12 + k]) * dscale - double(composite_matrix[8 + k]));
                }
                rev_z_cache.valid = true;
                std::memcpy(rev_z_cache.comp_rows23.data(), &composite_matrix[8], 8 * sizeof(float));
                std::memcpy(rev_z_cache.mv_rows23.data(), &model_view[0][8], 8 * sizeof(float));
                rev_z_cache.depth_scale = depth_clip[1];
                rev_z_cache.m10 = m10;
                rev_z_cache.m11 = m11;
                rev_z_cache.m14 = m14;
                rev_z_cache.m15 = m15;
                rev_z_cache.built_from_mv = built_from_mv;
                rev_z_cache.w_scale = interp_rev_z_w_scale;
                std::memcpy(rev_z_cache.row2.data(), &draw_composite[8], 4 * sizeof(float));
            }
        }
        if (!direct_table)
        {
            constants.composite = draw_composite;
            constants.offset = viewport_offset;
        }
        constants.fixed_transform = {1, depth_clip[1], points ? point_size : 0.f, 0};
    }
    else if (rev_z)
    {
        constants.fixed_transform[1] = -1.f;
    }
    // Initialize scene camera and Halton projection jitter before the first 3D
    // draw of the frame so every 3D vertex shares the same subpixel offset and
    // per-pixel velocity history.
    const auto active_scene = cpu.rd32(0x51fc60);
    const uint32_t split_slot = cpu.rd32(0x4e42f4);
    const bool race_3d = is_course_scene(active_scene) && course_renderer_entered && !split_slot;
    const bool split_race_3d = is_course_scene(active_scene) && course_renderer_entered &&
        split_slot >= 1u && split_slot <= 6u && fixed && depth_target && !mirror_active &&
        !count_visibility && !hud_overlay_pass && color_format == rgba_target_format &&
        surface_clip.w >= 320 && surface_clip.h >= 200;
    SplitShadowViewport* active_split_vp = nullptr;
    if (use_shadows && split_race_3d)
    {
        for (auto& vp : split_shadow_viewports)
        {
            if (vp.slot == split_slot && vp.color_target == color_target && SDL_RectsEqual(&vp.clip, &surface_clip))
            {
                active_split_vp = &vp;
                break;
            }
        }
        if (!active_split_vp)
        {
            const uint32_t dev = cpu.rd32(0x214f88);
            if (dev)
            {
                std::array<float, 16> view{}, proj{};
                for (unsigned i = 0; i < 16; ++i)
                {
                    view[i] = cpu.rdf32(dev + 0xc60 + 4 * i);
                    proj[i] = cpu.rdf32(dev + 0xca0 + 4 * i);
                }
                const float m10 = proj[10], m11 = proj[11], m14 = proj[14], m15 = proj[15];
                const std::array<float, 4> clip_z_w = rev_z
                    ? std::array<float, 4>{float(double(m11) - double(m10)), m11, float(double(m15) - double(m14)), m15}
                    : std::array<float, 4>{m10, m11, m14, m15};
                if (proj[0] && proj[5] && m11 && !m15)
                {
                    SplitShadowViewport vp{};
                    vp.slot = split_slot;
                    vp.clip = surface_clip;
                    vp.color_target = color_target;
                    vp.depth_target = depth_target;
                    const uint32_t actor_idx = split_slot <= 2u ? (split_slot - 1u) : (split_slot - 3u);
                    const uint32_t actor = cpu.rd32(0x4aad78u + actor_idx * 4u);
                    vp.camera.view = view;
                    vp.camera.projection = proj;
                    vp.camera.tick_rate = cpu.rd32(0x4e4320);
                    vp.camera.actor = actor;
                    vp.camera.mode = actor ? cpu.rd32(actor + 0x770) : 0;
                    vp.camera.slot = actor ? cpu.rd32(actor + 0x774) : 0;
                    vp.camera.width = surface_clip.w;
                    vp.camera.height = surface_clip.h;
                    vp.camera.view_det = matrix_det3(view);
                    vp.camera.valid = true;
                    vp.depth_projection = clip_z_w;
                    vp.viewport_offset = viewport_offset;
                    vp.size_scale = {constants.size_scale[0], constants.size_scale[1]};
                    using namespace DirectX;
                    XMFLOAT4X4 vm(view.data());
                    const auto inv_m = XMMatrixInverse(nullptr, XMLoadFloat4x4(&vm));
                    if (!XMMatrixIsNaN(inv_m) && !XMMatrixIsInfinite(inv_m))
                    {
                        XMFLOAT4X4 inv_f;
                        XMStoreFloat4x4(&inv_f, inv_m);
                        std::memcpy(vp.inv_view.data(), &inv_f, sizeof(inv_f));
                    }
                    stage_lighting = read_xbox_stage_lighting(cpu, &vp.camera.view);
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
                    last_split_stage_slot = split_slot;
                    if (stage_lighting.valid)
                    {
                        const float shadow_scale = std::clamp(stage_lighting.shadow_strength / 0.7f, 0.55f, 1.15f) *
                                                   (stage_lighting.is_night ? 0.55f : 1.0f);
                        const float direct_weight = std::clamp(stage_lighting.direct_share * shadow_scale, 0.12f, 0.95f);
                        vp.key_light = {stage_lighting.sun_eye_dir[0], stage_lighting.sun_eye_dir[1], stage_lighting.sun_eye_dir[2], direct_weight};
                        vp.sun_radiance = {stage_lighting.sun_diffuse[0], stage_lighting.sun_diffuse[1], stage_lighting.sun_diffuse[2], stage_lighting.sun_strength};
                        last_course_key_light = vp.key_light;
                        last_course_sun_radiance = vp.sun_radiance;
                    }
                    split_shadow_viewports.push_back(std::move(vp));
                    active_split_vp = &split_shadow_viewports.back();
                }
            }
        }
        else if (last_split_stage_slot != split_slot)
        {
            stage_lighting = read_xbox_stage_lighting(cpu, &active_split_vp->camera.view);
            upload_stage_lighting(false);
            last_split_stage_slot = split_slot;
        }
    }
    const bool full_3d = fixed && depth_target && !mirror_active && !count_visibility && !hud_overlay_pass &&
        !surface_clip.x && !surface_clip.y && surface_clip.w >= 640 && surface_clip.h >= 480 &&
        color_format == rgba_target_format;
    if (full_3d && (race_3d || (active_scene < 3u && (indexed_car || temporal_frame + 1 == guest_frame ||
        geom_frame + 1 == guest_frame || ao_frame + 1 == guest_frame || rtgi_frame + 1 == guest_frame || ssr_frame + 1 == guest_frame || interp_recording_active()))))
    {
        if (!current_camera.valid)
            sample_scene_camera(cpu, race_3d);
        else if (active_scene < 3u && indexed_car && car_lighting_frame != guest_frame)
        {
            // Refresh stage lighting once when the parked car renders so Bank 1 car lights
            // (e.g. overhead point lights in Garage/Showroom) are guaranteed merged with Bank 0.
            car_lighting_frame = guest_frame;
            stage_lighting = read_xbox_stage_lighting(cpu, &current_camera.view);
            upload_stage_lighting(false);
        }
        if (use_mirror && temporal_provider != "off" && current_camera.valid && jitter_frame != guest_frame && !interp_recording_active())
        {
            const unsigned target_w = surface_clip.w * cached_color_target_scale;
            const unsigned target_h = surface_clip.h * cached_color_target_scale;
            if (ensure_temporal(target_w, target_h, log))
            {
                if (temporal_frame + 1 != guest_frame || !camera_continuous)
                    temporal->reset();
                current_jitter = temporal->jitter();
                current_jitter_ndc = {
                    2.f * current_jitter[0] / float(temporal->render_width()),
                    -2.f * current_jitter[1] / float(temporal->render_height())};
                jitter_frame = guest_frame;
            }
        }
    }
    const bool apply_jitter = jitter_frame == guest_frame && full_3d && temporal && temporal->active();
    // Keep continuous subpixel vertex coordinates for all 3D fixed-function draws.
    // Snapping XY to 1/16th of a 640x480 guest pixel without adjusting Z tilts grazing
    // ground-decal depth planes past reversed-Z D32_FLOAT depth bias when AA is off.
    const bool subpixel_precision = apply_jitter || fixed;
    constants.motion_jitter = {
        apply_jitter ? current_jitter_ndc[0] : 0.f,
        apply_jitter ? current_jitter_ndc[1] : 0.f,
        subpixel_precision ? 1.f : 0.f,
        0.f};
    constants.prev_uv_row0 = {};
    constants.prev_uv_row1 = {};
    constants.prev_w_row = {};
    bool interp_has_prev_mv = false;
    bool interp_is_static_world = false;
    bool interp_is_car = false;
    std::array<float, 16> interp_prev_mv{};
    std::array<float, 16> interp_prev_comp{};
    std::array<float, 4> wheel_curr_uv0{}, wheel_curr_uv1{}, wheel_curr_w{};
    bool wheel_motion_resolved = false;
    if (full_3d)
    {
        current_viewport_offset = viewport_offset;
        current_size_scale = {constants.size_scale[0], constants.size_scale[1]};
    }
    if (full_3d && (use_motion_blur || (use_mirror && temporal_provider != "off") || use_gtao || use_rtgi || use_ssr || interp_recording_active()))
    {
        const auto uv_rows_from_comp = [](const std::array<float, 16>& comp_t,
                                          const std::array<float, 4>& vp_off,
                                          const std::array<float, 2>& sz,
                                          const std::array<float, 2>& orig,
                                          std::array<float, 4>& r0,
                                          std::array<float, 4>& r1,
                                          std::array<float, 4>& rw) {
            const float inv_sx = sz[0] > 0 ? 1.f / sz[0] : 0.f;
            const float inv_sy = sz[1] > 0 ? 1.f / sz[1] : 0.f;
            const float bx = vp_off[0] * inv_sx - orig[0] * .5f;
            const float by = vp_off[1] * inv_sy + orig[1] * .5f;
            for (unsigned k = 0; k < 4; ++k)
            {
                r0[k] = comp_t[k] * inv_sx + comp_t[12 + k] * bx;
                r1[k] = comp_t[4 + k] * inv_sy + comp_t[12 + k] * by;
                rw[k] = comp_t[12 + k];
            }
        };
        current_viewport_offset = viewport_offset;
        current_size_scale = {constants.size_scale[0], constants.size_scale[1]};
        current_raster_origin = {constants.origin[0], constants.origin[1]};
        const auto effect = car_effect_key(cpu);
        const bool is_car = !effect && indexed_motion_car && original_material && indexed_motion_mesh.owner < 16;
        interp_is_car = is_car;
        const bool has_mv = current_camera.valid &&
            (model_view[0][15] != 0.f || model_view[0][0] != 0.f || model_view[0][5] != 0.f || model_view[0][10] != 0.f);
        const bool need_extra = interp_recording_active() || (is_car && indexed_motion_mesh.rotating_wheel());
        bool is_identity_world = false;
        if (!effect && !is_car && !interp_recording_active() && has_mv && fog_enabled && draw_depth.enable_depth_write)
        {
            is_identity_world = true;
            for (size_t k = 0; k < 16; ++k)
            {
                if (std::fabs(model_view[0][k] - current_view_t[k]) > 1e-4f)
                {
                    is_identity_world = false;
                    break;
                }
            }
        }
        bool resolved = false;
        if (is_identity_world)
        {
            if (camera_continuous && static_prev_clip_valid)
            {
                const bool cache_hit = cached_static_motion_epoch == curr_motion_epoch &&
                    std::memcmp(cached_static_motion_comp.data(), composite_matrix.data(), sizeof(composite_matrix)) == 0 &&
                    cached_static_motion_vp_off == previous_viewport_offset &&
                    cached_static_motion_sz == previous_size_scale &&
                    cached_static_motion_orig == previous_raster_origin;
                if (!cache_hit)
                {
                    std::array<float, 16> prev_comp_t{};
                    for (unsigned r = 0; r < 4; ++r)
                        for (unsigned c = 0; c < 4; ++c)
                            prev_comp_t[r * 4 + c] =
                                static_prev_clip[0 * 4 + r] * composite_matrix[0 * 4 + c] +
                                static_prev_clip[1 * 4 + r] * composite_matrix[1 * 4 + c] +
                                static_prev_clip[2 * 4 + r] * composite_matrix[2 * 4 + c] +
                                static_prev_clip[3 * 4 + r] * composite_matrix[3 * 4 + c];
                    uv_rows_from_comp(prev_comp_t, previous_viewport_offset, previous_size_scale, previous_raster_origin,
                                      cached_static_prev_uv0, cached_static_prev_uv1, cached_static_prev_w);
                    cached_static_motion_epoch = curr_motion_epoch;
                    cached_static_motion_comp = composite_matrix;
                    cached_static_motion_vp_off = previous_viewport_offset;
                    cached_static_motion_sz = previous_size_scale;
                    cached_static_motion_orig = previous_raster_origin;
                }
                constants.prev_uv_row0 = cached_static_prev_uv0;
                constants.prev_uv_row1 = cached_static_prev_uv1;
                constants.prev_w_row = cached_static_prev_w;
                resolved = true;
            }
        }
        else
        {
            std::array<float, 4> curr_uv_row0{}, curr_uv_row1{}, curr_w_row{};
            uv_rows_from_comp(composite_matrix, current_viewport_offset, current_size_scale, current_raster_origin,
                              curr_uv_row0, curr_uv_row1, curr_w_row);
            wheel_curr_uv0 = curr_uv_row0;
            wheel_curr_uv1 = curr_uv_row1;
            wheel_curr_w = curr_w_row;
            std::array<float, 3> world_pos{};
            if (has_mv)
            {
                const float ex = model_view[0][3], ey = model_view[0][7], ez = model_view[0][11];
                world_pos = {
                    ex * current_inv_view[0] + ey * current_inv_view[4] + ez * current_inv_view[8] + current_inv_view[12],
                    ex * current_inv_view[1] + ey * current_inv_view[5] + ez * current_inv_view[9] + current_inv_view[13],
                    ex * current_inv_view[2] + ey * current_inv_view[6] + ez * current_inv_view[10] + current_inv_view[14]};
            }
            if (is_car && has_mv && !indexed_motion_mesh.rotating_wheel() && indexed_motion_mesh.corner == UINT32_MAX &&
                !curr_car_worlds[indexed_motion_mesh.owner].valid)
            {
                using namespace DirectX;
                XMFLOAT4X4 mv_t(model_view[0].data()), inv_v(current_inv_view.data());
                const auto world_m = XMMatrixTranspose(XMLoadFloat4x4(&mv_t)) * XMLoadFloat4x4(&inv_v);
                if (!XMMatrixIsNaN(world_m) && !XMMatrixIsInfinite(world_m))
                {
                    XMFLOAT4X4 w;
                    XMStoreFloat4x4(&w, world_m);
                    std::memcpy(curr_car_worlds[indexed_motion_mesh.owner].world.data(), &w, sizeof(w));
                    curr_car_worlds[indexed_motion_mesh.owner].valid = true;
                }
            }
            DrawMotionKey base_key{};
            if (effect)
            {
                // A missing lamp or shadow must not shift the next emitter's history.
                base_key.a = (1ull << 62) | effect;
                base_key.b = (uint64_t(original_material ? indexed_material : 0u) << 32) | uint32_t(input_count);
            }
            else if (is_car)
            {
                base_key.a = (1ull << 63) |
                    (uint64_t(indexed_motion_mesh.owner & 0xffu) << 55) |
                    (uint64_t(indexed_motion_mesh.corner & 0xfu) << 51) |
                    (uint64_t(indexed_motion_mesh.wheel & 0xfu) << 47) |
                    (uint64_t(indexed_motion_mesh.caller & 0x7fffu) << 32) |
                    uint64_t(indexed_material);
                base_key.b = (uint64_t(indexed_motion_mesh.model & 0xffffu) << 48) |
                    (uint64_t(input_count & 0xffffu) << 32) |
                    uint64_t(vertex_offsets[0]);
            }
            else
            {
                base_key.a = (uint64_t(indexed_material) << 32) | uint64_t(vertex_offsets[0]);
                base_key.b = (uint64_t(input_count & 0xffffffffu) << 32) |
                    (uint64_t(primitive & 0xffu) << 24) |
                    uint64_t(vertex_formats[0] & 0xffffffu);
            }
            const auto mix64 = [](uint64_t x) {
                x ^= x >> 33;
                x *= 0xff51afd7ed558ccdull;
                x ^= x >> 33;
                x *= 0xc4ceb9fe1a85ec53ull;
                return x ^ (x >> 33);
            };
            uint16_t occ = 0;
            const size_t occ_mask = draw_motion_occ_key.size() - 1;
            size_t occ_slot = size_t(mix64(base_key.a ^ mix64(base_key.b))) & occ_mask;
            for (size_t step = 0; step < 16; ++step)
            {
                const size_t idx = (occ_slot + step) & occ_mask;
                if (draw_motion_occ_epoch[idx] != curr_motion_epoch)
                {
                    draw_motion_occ_epoch[idx] = curr_motion_epoch;
                    draw_motion_occ_key[idx] = base_key;
                    draw_motion_occ_count[idx] = 1;
                    occ = 0;
                    break;
                }
                if (draw_motion_occ_key[idx] == base_key)
                {
                    occ = draw_motion_occ_count[idx]++;
                    break;
                }
            }
            const DrawMotionKey key{base_key.a, base_key.b ^ (uint64_t(occ) * 0x9e3779b97f4a7c15ull)};
            const size_t slot_mask = draw_motion_slots - 1;
            const size_t hslot = size_t(mix64(key.a ^ mix64(key.b))) & slot_mask;
            // Record this draw's exact unjittered UV projection for the next frame.
            for (size_t step = 0; step < 16; ++step)
            {
                const size_t slot_idx = (hslot + step) & slot_mask;
                auto& dst = curr_draw_transforms[slot_idx];
                if (dst.epoch != curr_motion_epoch || dst.key == key)
                {
                    dst.key = key;
                    dst.epoch = curr_motion_epoch;
                    dst.uv_row0 = curr_uv_row0;
                    dst.uv_row1 = curr_uv_row1;
                    dst.w_row = curr_w_row;
                    dst.world_pos = world_pos;
                    dst.has_world_pos = has_mv;
                    dst.has_mv = has_mv && need_extra;
                    if (dst.has_mv)
                    {
                        auto& extra = curr_draw_extra[slot_idx];
                        extra.model_view = model_view[0];
                        extra.composite = composite_matrix;
                    }
                    break;
                }
            }
            // Resolve previous frame UV projection.
            if (camera_continuous && prev_motion_epoch)
            {
                const SavedDrawMotion* prev_entry = nullptr;
                size_t prev_slot_idx = 0;
                for (size_t step = 0; step < 16; ++step)
                {
                    const size_t slot_idx = (hslot + step) & slot_mask;
                    const auto& cand = prev_draw_transforms[slot_idx];
                    if (cand.epoch != prev_motion_epoch) break;
                    if (cand.key == key)
                    {
                        prev_entry = &cand;
                        prev_slot_idx = slot_idx;
                        break;
                    }
                }
                if (prev_entry)
                {
                    bool ok = true;
                    if (has_mv && prev_entry->has_world_pos)
                    {
                        const float dx = world_pos[0] - prev_entry->world_pos[0];
                        const float dy = world_pos[1] - prev_entry->world_pos[1];
                        const float dz = world_pos[2] - prev_entry->world_pos[2];
                        const float dist_sq = dx * dx + dy * dy + dz * dz;
                        const float limit_sq = is_car ? 225.f : (!draw_depth.enable_depth_write ? 225.f : occ == 0 ? 25.f : 0.04f);
                        ok = dist_sq < limit_sq;
                    }
                    if (ok)
                    {
                        constants.prev_uv_row0 = prev_entry->uv_row0;
                        constants.prev_uv_row1 = prev_entry->uv_row1;
                        constants.prev_w_row = prev_entry->w_row;
                        if (prev_entry->has_mv)
                        {
                            const auto& prev_extra = prev_draw_extra[prev_slot_idx];
                            interp_has_prev_mv = true;
                            interp_prev_mv = prev_extra.model_view;
                            interp_prev_comp = prev_extra.composite;
                            if (indexed_motion_mesh.rotating_wheel() && has_mv && previous_camera.valid)
                            {
                                // Remove the wheel's axle spin from screen-space velocity so upscalers,
                                // frame generation, and temporal AO/RTGI follow the wheel silhouette instead
                                // of a large rotational chord pointing onto the road or bumper.
                                const auto mul_dir = [](const std::array<float, 3>& d, const std::array<float, 16>& m) -> std::array<float, 3>
                                {
                                    return {
                                        d[0] * m[0] + d[1] * m[4] + d[2] * m[8],
                                        d[0] * m[1] + d[1] * m[5] + d[2] * m[9],
                                        d[0] * m[2] + d[1] * m[6] + d[2] * m[10]
                                    };
                                };
                                const auto& pmv = prev_extra.model_view;
                                const std::array<float, 3> c1_curr{model_view[0][1], model_view[0][5], model_view[0][9]};
                                const std::array<float, 3> c1_prev{pmv[1], pmv[5], pmv[9]};
                                const std::array<float, 3> c2_prev{pmv[2], pmv[6], pmv[10]};
                                const float len1 = std::sqrt(c1_prev[0] * c1_prev[0] + c1_prev[1] * c1_prev[1] + c1_prev[2] * c1_prev[2]);
                                const float len2 = std::sqrt(c2_prev[0] * c2_prev[0] + c2_prev[1] * c2_prev[1] + c2_prev[2] * c2_prev[2]);
                                if (len1 > 1e-5f && len2 > 1e-5f)
                                {
                                    const auto y_prev = mul_dir(mul_dir(c1_curr, current_inv_view), previous_camera.view);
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
                                        rot_cols(constants.prev_uv_row0);
                                        rot_cols(constants.prev_uv_row1);
                                        rot_cols(constants.prev_w_row);
                                    }
                                }
                            }
                            if (interp_recording_active() && !interp.current->has_moving_3d)
                            {
                                for (size_t k = 0; k < 16; ++k)
                                {
                                    if (std::fabs(model_view[0][k] - prev_extra.model_view[k]) > 1e-5f)
                                    {
                                        interp.current->has_moving_3d = true;
                                        break;
                                    }
                                }
                            }
                        }
                        resolved = true;
                    }
                }
                if (!resolved && is_car && has_mv && previous_vp980_valid &&
                    curr_car_worlds[indexed_motion_mesh.owner].valid && prev_car_worlds[indexed_motion_mesh.owner].valid)
                {
                    using namespace DirectX;
                    XMFLOAT4X4 mv_t(model_view[0].data()), inv_v(current_inv_view.data());
                    XMFLOAT4X4 cw(curr_car_worlds[indexed_motion_mesh.owner].world.data());
                    XMFLOAT4X4 pw(prev_car_worlds[indexed_motion_mesh.owner].world.data());
                    XMFLOAT4X4 pvp(previous_vp980.data());
                    const auto prev_comp_m = XMMatrixTranspose(XMLoadFloat4x4(&mv_t)) * XMLoadFloat4x4(&inv_v) *
                        XMMatrixInverse(nullptr, XMLoadFloat4x4(&cw)) * XMLoadFloat4x4(&pw) * XMLoadFloat4x4(&pvp);
                    if (!XMMatrixIsNaN(prev_comp_m) && !XMMatrixIsInfinite(prev_comp_m))
                    {
                        XMFLOAT4X4 pc_t;
                        XMStoreFloat4x4(&pc_t, XMMatrixTranspose(prev_comp_m));
                        std::array<float, 16> prev_comp_t{};
                        std::memcpy(prev_comp_t.data(), &pc_t, sizeof(pc_t));
                        uv_rows_from_comp(prev_comp_t, previous_viewport_offset, previous_size_scale, previous_raster_origin,
                                          constants.prev_uv_row0, constants.prev_uv_row1, constants.prev_w_row);
                        interp_prev_comp = prev_comp_t;
                        resolved = true;
                    }
                }
                if (!resolved && !is_car && static_prev_clip_valid)
                {
                    std::array<float, 16> prev_comp_t{};
                    for (unsigned r = 0; r < 4; ++r)
                        for (unsigned c = 0; c < 4; ++c)
                            prev_comp_t[r * 4 + c] =
                                static_prev_clip[0 * 4 + r] * composite_matrix[0 * 4 + c] +
                                static_prev_clip[1 * 4 + r] * composite_matrix[1 * 4 + c] +
                                static_prev_clip[2 * 4 + r] * composite_matrix[2 * 4 + c] +
                                static_prev_clip[3 * 4 + r] * composite_matrix[3 * 4 + c];
                    uv_rows_from_comp(prev_comp_t, previous_viewport_offset, previous_size_scale, previous_raster_origin,
                                      constants.prev_uv_row0, constants.prev_uv_row1, constants.prev_w_row);
                    interp_is_static_world = true;
                    interp_prev_comp = prev_comp_t;
                    resolved = true;
                }
            }
        }
        if (resolved)
        {
            wheel_motion_resolved = true;
            constants.motion_jitter[3] = is_car
                ? (indexed_motion_mesh.rotating_wheel()
                    ? float(32u + indexed_motion_mesh.owner * 4u + (indexed_motion_mesh.corner & 3u))
                    : float(2u + indexed_motion_mesh.owner))
                : 1.f;
        }
    }
    if (projected_texture)
    {
        // The retail program reads two matrices and generates stage 0 UV from clip XY/W.
        std::memcpy(constants.projected.inputs.data(), vertex_constants[96].data(), 3 * 16);
        std::memcpy(constants.model.data(), vertex_constants[100].data(), 4 * 16);
        std::memcpy(constants.composite.data(), vertex_constants[108].data(), 4 * 16);
        std::memcpy(constants.projected.uv.data(), vertex_constants[112].data(), 2 * 16);
        std::memcpy(constants.bias.data(), vertex_constants[58].data(), 16);
        std::memcpy(constants.offset.data(), vertex_constants[59].data(), 16);
        constants.fixed_transform = {4, rev_z ? -depth_clip[1] : depth_clip[1], pitched ? 1.f / unit.width : 1.f,
                                    pitched ? 1.f / unit.height : 1.f};
        if (!(depth_clip[1] > 0)) cpu.stop(cpu.eip, "Xbox projected texture depth range");
    }
    if (points && !fixed)
    {
        std::memcpy(constants.composite.data(), vertex_constants[96].data(), 4 * 16);
        std::memcpy(constants.offset.data(), vertex_constants[59].data(), 16);
        std::memcpy(constants.size_scale.data() + 2, vertex_constants[58].data(), 8);
        std::memcpy(constants.bias.data(), vertex_constants[104].data(), 16);
        constants.fixed_transform = {3, rev_z ? -depth_clip[1] : depth_clip[1], 0, 0};
        std::memcpy(&constants.fixed_transform[2], vertex_constants[105].data(), 4);
        std::memcpy(&constants.fixed_transform[3], &vertex_constants[58][2], 4);
        const int lights = point_program_light_count(cpu);
        if (lights > 0)
        {
            constants.fixed_transform[0] = 5;
            std::memcpy(constants.model.data(), vertex_constants[100].data(), 3 * 16);
            std::memcpy(constants.inverse.data(), vertex_constants[105].data(), 16);
            constants.inverse[4] = float(lights);
            std::memcpy(constants.texmat, vertex_constants[106].data(), (lights == 2 ? 15 : 7) * 16);
        }
        if (!(depth_clip[1] > 0)) cpu.stop(cpu.eip, "Xbox point sprite depth range");
    }
    if (preview)
    {
        // Retail shader at 0x49fa4c: DP4 for X/Y, constant Z/W, then
        // the SDK viewport MUL/RCC + MAD. Its primary color is constant 108.
        std::memcpy(constants.composite.data(), vertex_constants[96].data(), 16);
        std::memcpy(constants.composite.data() + 4, vertex_constants[97].data(), 16);
        std::memcpy(constants.composite.data() + 8, vertex_constants[58].data(), 16);
        std::memcpy(constants.offset.data(), vertex_constants[59].data(), 16);
        constants.fixed_transform = {2, rev_z ? -depth_clip[1] : depth_clip[1], 0, 0};
        std::memcpy(&constants.fixed_transform[2], &vertex_constants[112][3], sizeof(float));
        if (!(constants.fixed_transform[2] > 0 && depth_clip[1] > 0))
            cpu.stop(cpu.eip, "Xbox preview shader clip W or depth range");
    }
    if (material.reflections || planar_base)
    {
        constants.model = model_view[0];
        constants.inverse = inverse_model_view[0];
        constants.reflect_options = {1, float(normalize_normals), float(infinite_texgen_viewer),
                                    material.planar_masked_plain ? 9.f : (material.planar_detail_reflections || material.planar_blended_base) ? 8.f : material.textured_three_planar ? 7.f : material.three_planar ? 6.f : (material.detail_reflections || material.blended_base_cube) ? 5.f : (material.reflected_base || planar_base) ? 4.f : material.planar_reflections ? 3.f : (material.triple_cube || material.textured_three_reflections) ? 2.f : float(material.pair_before_texture || material.reflection_before_texture || material.single_reflection || material.reflective_texture || material.masked_texture)};
        for (unsigned i = 0; i < 4; ++i)
        {
            const auto& source = texture_units[material.slots.matrix_units[i]];
            if (source.matrix_enabled) constants.texmat[i] = source.matrix;
            else for (unsigned k = 0; k < 4; ++k) constants.texmat[i][5*k] = 1;
        }
    }
    if (radial_fog)
    {
        if (!direct_table) constants.model = model_view[0];
        constants.fog = {1, fog_parameters[0], fog_parameters[1], 0};
    }
    if (material.four_tap) constants.reflect_options[0] = 3;
    const bool linear = ((unit.filter >> 16) & 1) == 0;
    // Only perspective draws require anisotropic sampling along a receding surface.
    const auto clip_w = [&](size_t index) {
        if (!fixed) return vertices[index][0][3];
        if (direct && direct->static_vb)
        {
            if (direct->static_ib_guest)
            {
                uint16_t idx;
                std::memcpy(&idx, direct->static_ib_guest + index, sizeof(idx));
                index = idx - direct->static_vb_lowest;
            }
        }
        else if (indexed_strip) index = strip_indices[index];
        std::array<float, 3> position;
        const bool direct_packed = direct && direct->data;
        if (direct_packed) std::memcpy(position.data(), direct->data + index * (packed_normal ? sizeof(NormalVertex) : sizeof(ColorVertex)), sizeof(position));
        const auto* p = direct_packed ? position.data() : packed_normal ? normal_vertices[index].position.data() : packed_color ? color_vertices[index].position.data() : vertices[index][0].data();
        const float w = packed_normal || packed_color ? 1.f : p[3];
        return p[0] * composite_matrix[12] + p[1] * composite_matrix[13] +
               p[2] * composite_matrix[14] + w * composite_matrix[15];
    };
    bool eligible_for_anisotropy = false;
    if ((anisotropic_filtering || check_geometry) && !material.diffuse && (linear || material.sampler_count > 1) && !pitched && input_count > 1)
    {
        if (fixed && composite_matrix[12] == 0.f && composite_matrix[13] == 0.f && composite_matrix[14] == 0.f)
        {
            eligible_for_anisotropy = false;
        }
        else if (static_expanded_entry)
        {
            if (!fixed)
                eligible_for_anisotropy = static_expanded_entry->pos_first[3] != static_expanded_entry->pos_last[3] ||
                                          static_expanded_entry->pos_first[3] != static_expanded_entry->pos_mid[3];
            else
            {
                const auto eval_w = [&](const std::array<float, 4>& p) {
                    return p[0] * composite_matrix[12] + p[1] * composite_matrix[13] +
                           p[2] * composite_matrix[14] + p[3] * composite_matrix[15];
                };
                const float w0 = eval_w(static_expanded_entry->pos_first);
                eligible_for_anisotropy = eval_w(static_expanded_entry->pos_last) != w0 ||
                                          eval_w(static_expanded_entry->pos_mid) != w0 ||
                                          static_expanded_entry->pos_varies;
            }
        }
        else if (fixed && direct && direct->static_vb)
        {
            const auto eval_w3 = [&](const std::array<float, 3>& p) {
                return p[0] * composite_matrix[12] + p[1] * composite_matrix[13] +
                       p[2] * composite_matrix[14] + composite_matrix[15];
            };
            const float w0 = eval_w3(direct->pos_first);
            eligible_for_anisotropy = eval_w3(direct->pos_last) != w0 ||
                                      eval_w3(direct->pos_mid) != w0 ||
                                      direct->pos_varies;
        }
        else
        {
            const float first_w = clip_w(0);
            eligible_for_anisotropy = clip_w(input_count - 1) != first_w ||
                                      (input_count > 2 && clip_w(input_count / 2) != first_w);
            for (size_t i = 1; i < input_count && !eligible_for_anisotropy; ++i)
                eligible_for_anisotropy = clip_w(i) != first_w;
        }
    }
    const bool anisotropic = eligible_for_anisotropy && anisotropic_filtering;
    // Bitmap sprites and glyphs use the SDK screen program with a single asset texture.
    const bool ui_texture = !fixed && !preview && !projected_texture && !points && !pitched &&
        !sampled_target && !unit.texture && material.sampler_count == 1 && !material.projector_only;
    const bool ui_bilinear = ui_texture && anisotropic_filtering;
    if (ui_texture && logged_ui_filter != int(ui_bilinear))
    {
        log << "Screen-space bitmap sampler: " << (ui_bilinear ? "bilinear" : "Xbox")
            << ", original filter 0x" << std::hex << unit.filter << std::dec << ".\n" << std::flush;
        logged_ui_filter = int(ui_bilinear);
    }
    const auto sampler_for = [&](const TextureUnit& t, bool aniso, bool hd_pbr_mip = false) {
        const unsigned minify = (t.filter >> 16) & 255;
        // Each Xbox texture stage owns its minification/magnification filters.
        // Point-sampled masks stay point-sampled, and D3D12 anisotropic filtering
        // requires linear min/mag/mip filters (non-mipmapped textures stay locked
        // to mip 0 via min_lod == max_lod == 0).
        const bool min_linear = hd_pbr_mip || ui_bilinear || !(minify & 1);
        const bool mag_linear = hd_pbr_mip || ui_bilinear || (t.filter >> 24) == 2;
        aniso = aniso && min_linear && mag_linear;
        const bool mipmapped = hd_pbr_mip || (minify >= 3 && minify <= 6);
        // Each 2D image or cube face uses U/V. W only addresses slices on a
        // volume. The replay retains its previous volume's W border mode.
        const uint32_t address = black_border_reflection(t) ? 0x030303 : (t.format & 0xf0) == 0x20 ? (t.address_mode & ~0xf0000u) | 0x10000 : t.address_mode;
        const std::array<uint32_t, 3> key{address, t.filter, unsigned(aniso) | (unsigned(ui_bilinear) << 1) | (unsigned(hd_pbr_mip) << 2)};
        const uint32_t shash = ((key[0] * 31u + key[1]) * 31u + key[2]) * 2654435761u;
        auto& last = recent_samplers[shash >> 24];
        if (last && last->first == key)
        {
            if (profile_end_ms) ++profile_sampler_reuses;
            return last->second;
        }
        auto entry = texture_samplers.try_emplace(key, nullptr).first;
        last = &*entry;
        auto& sampler = entry->second;
        if (sampler) return sampler;
        SDL_GPUSamplerCreateInfo desc{};
        desc.min_filter = min_linear ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
        desc.mag_filter = mag_linear ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
        if (hd_pbr_mip)
        {
            desc.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
            desc.mip_lod_bias = 0.f;
            desc.max_lod = 15.f;
        }
        else if (mipmapped)
        {
            desc.mipmap_mode = (aniso || minify >= 5) ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
            const int bias = int(t.filter & 0xfff) - int(t.filter & 0x1000);
            desc.mip_lod_bias = std::clamp(bias / 256.f, -16.f, 15.99f);
            desc.max_lod = 15.f;
        }
        else if (aniso)
        {
            desc.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        }
        desc.enable_anisotropy = aniso;
        desc.max_anisotropy = aniso ? 16.f : 1.f;
        constexpr SDL_GPUSamplerAddressMode addressing[]{SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
            SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE};
        const auto wrap = [&](unsigned shift) {
            const unsigned mode = (address >> shift) & 15;
            if (mode < 1 || mode > 3)
            {
                log << "Xbox texture unit " << (&t - texture_units.data()) << " in " << material.shader_name
                    << ", format/address/filter/border " << std::hex << t.format << '/' << t.address_mode
                    << '/' << t.filter << '/' << t.border_color << std::dec << ", axis " << shift / 8 << '\n' << std::flush;
                cpu.stop(cpu.eip, "Xbox texture wrap mode");
            }
            return addressing[mode - 1];
        };
        desc.address_mode_u = wrap(0);
        desc.address_mode_v = wrap(8);
        desc.address_mode_w = wrap(16);
        sampler = SDL_CreateGPUSampler(device, &desc);
        if (!sampler) throw std::runtime_error(SDL_GetError());
        return sampler;
    };
    SDL_GPUTexture* texture = nullptr;
    sgt::host::HdPbrMaps hd_pbr{};
    if (!material.diffuse && !material.reflection_only && !material.projector_only)
    {
        if (sampled_target && swizzled_target->second == color_target) texture = color_target;
        else if (pitched && unit.texture) texture = unit.texture;
        else
        {
            const auto glyph = (ui_texture && !glyph_offsets.empty()) ? glyph_offsets.find(unit.offset) : glyph_offsets.end();
            texture = upload_guest_texture(cpu, unit, glyph != glyph_offsets.end(), &hd_pbr);
            static const bool verify_scenes_env = SDL_getenv("SGT_VERIFY_SCENES") != nullptr;
            if (glyph != glyph_offsets.end() && verify_scenes_env)
            {
                static bool reported = false;
                const auto* node = recent_textures[((unit.offset >> 6) * 2654435761u) >> 21];
                if (!reported && node && texture && node->second.glyph == texture)
                {
                    log << "Bound 4x outline texture for original Xbox glyph " << glyph->second << '\n' << std::flush;
                    reported = true;
                }
            }
        }
    }
    if (verified_mip_chain && !reported_mip_chain)
    {
        log << "Xbox course texture readback matched all " << verified_mip_chain << " mip levels.\n" << std::flush;
        reported_mip_chain = true;
    }
    const bool filterable_scene_read = material.sampler_count == 1 || material.four_tap || material.edge_filter || material.glare_sum;
    const bool filter_source_eligible = texture && filterable_scene_read && !fixed && !preview && !projected_texture &&
        (sampled_target || (pitched && unit.texture));
    SDL_GPUTexture* const interp_raw_tex0 = texture;
    bool interp_tex0_filtered = false;
    bool feedback = texture == color_target;
    if (feedback && filter_source_eligible && scene_images.find(texture) != scene_images.end())
    {
        const unsigned width = pitched ? unit.width : 1u << ((unit.format >> 20) & 15);
        const unsigned height = pitched ? unit.height : 1u << ((unit.format >> 24) & 15);
        auto* filtered = filter_scene(texture, width, height, log);
        if (interp_recording_active() && interp.current->recorded_filter_source == texture &&
            interp.current->recorded_filter_rev == texture_revisions[texture])
            interp_tex0_filtered = true;
        if (filtered != color_target)
        {
            texture = filtered;
            feedback = false;
        }
    }
    SDL_GPUTextureCreateInfo snapshot{};
    if (feedback)
    {
        finish_mirror();
        if (!pitched || (material.sampler_count != 1 && !material.glare_sum && !material.edge_filter)) cpu.stop(cpu.eip, "Xbox non-linear or multitexture render-target feedback");
        snapshot.type = SDL_GPU_TEXTURETYPE_2D;
        snapshot.format = color_format;
        snapshot.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        snapshot.width = unit.width * target_scale(texture);
        snapshot.height = unit.height * target_scale(texture);
        snapshot.layer_count_or_depth = snapshot.num_levels = 1;
        auto& copy = feedback_copies[{snapshot.width, snapshot.height, uint32_t(snapshot.format)}];
        if (!copy) copy = SDL_CreateGPUTexture(device, &snapshot);
        if (!copy) throw std::runtime_error(SDL_GetError());
        texture = copy;
    }
    const bool live_draw_during_interp = interp_recording_active() && !is_guest_surface_recordable(color_target);
    if (!feedback && live_draw_during_interp && texture && (sampled_target || (pitched && unit.texture)))
    {
        const unsigned width = pitched ? unit.width : 1u << ((unit.format >> 20) & 15);
        const unsigned height = pitched ? unit.height : 1u << ((unit.format >> 24) & 15);
        texture = materialize_interp_surface(texture, filter_source_eligible, width, height, log);
    }
    else if (!feedback && filter_source_eligible)
    {
        const unsigned width = pitched ? unit.width : 1u << ((unit.format >> 20) & 15);
        const unsigned height = pitched ? unit.height : 1u << ((unit.format >> 24) & 15);
        auto* const pre_filter = texture;
        texture = filter_scene(texture, width, height, log);
        if (interp_recording_active() && interp.current->recorded_filter_source == pre_filter &&
            interp.current->recorded_filter_rev == texture_revisions[pre_filter])
            interp_tex0_filtered = true;
    }
    if ((gaussian_ramp || material.projector_only) && !screen_pipeline) create_screen_pipeline();
    SDL_GPUTextureSamplerBinding bindings[4]{{texture, material.diffuse ? nullptr : (gaussian_ramp || material.projector_only) ? screen_sampler : sampler_for(unit, anisotropic, hd_pbr.albedo != nullptr)}};
    if (use_pbr && fixed && !lighting && texture_table && !material.diffuse && !unlit_pbr &&
        (hd_pbr.normal || hd_pbr.orm) && !count_visibility && !mirror_active && !preview &&
        !projected_texture && !paint && !hud_overlay_pass &&
        draw_depth.enable_depth_test &&
        (!blend.enable_blend || showroom_floor_pass ||
         blend.dst_color_blendfactor != SDL_GPU_BLENDFACTOR_ONE))
    {
        unlit_pbr = true;
        unlit_pbr_flags = 128u | (showroom_floor_pass ? 8192u : 0u) | ((blend.enable_blend && blend.src_color_blendfactor == SDL_GPU_BLENDFACTOR_SRC_ALPHA) ? 4096u : 0u);
        unlit_pbr_params = {0.5f, 0.0f, 0.0f, 0.0f};
        if (stage_lighting.valid)
        {
            unlit_sun_dir = {stage_lighting.sun_eye_dir[0], stage_lighting.sun_eye_dir[1], stage_lighting.sun_eye_dir[2], stage_lighting.direct_share};
            unlit_sun_radiance = {stage_lighting.scenery_diffuse[0], stage_lighting.scenery_diffuse[1], stage_lighting.scenery_diffuse[2], stage_lighting.scenery_strength};
        }
    }
    if (material.projector)
    {
        const auto& t = texture_units[0];
        // Both filters are linear at level zero. The SDK varies its mip bias
        // during the countdown, even though this volume has no other level.
        if (t.format != 0x43410039 || (t.filter & ~0x1fffu) != 0x02022000 || t.border_color ||
            t.control != 0x4003ffc0 || !t.matrix_enabled || t.address_mode != 0x040404 ||
            t.texgen != std::array<uint32_t,4>{0x2400, 0x2400, 0x2400, 0} || (!material.projector_only && unit.texgen != std::array<uint32_t,4>{}))
        {
            log << "Xbox projector address/filter/control " << std::hex << t.address_mode << '/' << t.filter << '/'
                << t.control << ", matrix " << t.matrix_enabled << std::dec << '\n' << std::flush;
            cpu.stop(cpu.eip, "Xbox projected volume state");
        }
        constants.model = model_view[0];
        constants.texmat[1] = t.matrix;
        constants.reflect_options[0] = 4;
        if (material.dual_projector)
        {
            const auto& second = texture_units[1];
            if (second.format != t.format || second.control != t.control ||
                second.address_mode != t.address_mode || (second.filter & ~0x1fffu) != 0x02022000 ||
                second.border_color != t.border_color || second.texgen != t.texgen || !second.matrix_enabled)
            {
                log << "Second projected volume format/address/filter/control/border " << std::hex
                    << second.format << '/' << second.address_mode << '/' << second.filter << '/' << second.control
                    << '/' << second.border_color << ", texgen " << second.texgen[0] << ' ' << second.texgen[1]
                    << ' ' << second.texgen[2] << ' ' << second.texgen[3] << ", matrix " << second.matrix_enabled << std::dec << '\n';
                cpu.stop(cpu.eip, "Xbox second projected volume state");
            }
            bindings[2] = {upload_guest_texture(cpu, second), bindings[0].sampler};
            constants.texmat[2] = second.matrix;
            constants.reflect_options[0] = 6;
        }
        bindings[material.projector_only ? 0 : 1] = {upload_guest_texture(cpu, t), bindings[0].sampler};
    }
    if (eligible_for_anisotropy && linear && last_anisotropic_sample != int(anisotropic) && check_geometry)
    {
        log << "Xbox perspective sampler anisotropy " << (anisotropic ? 16 : 1) << "x.\n" << std::flush;
        last_anisotropic_sample = int(anisotropic);
    }
    if (material.four_tap)
        for (unsigned i = 1; i < 4; ++i)
        {
            const auto& t = texture_units[i];
            auto* source = t.texture ? t.texture : upload_guest_texture(cpu, t);
            if (source == color_target) cpu.stop(cpu.eip, "Xbox four-tap framebuffer feedback");
            if (live_draw_during_interp && t.texture)
                source = materialize_interp_surface(source, !fixed && scene_images.find(source) != scene_images.end(), t.width, t.height, log);
            else if (!fixed && t.texture && scene_images.find(source) != scene_images.end())
                source = filter_scene(source, t.width, t.height, log);
            bindings[i] = {source, sampler_for(t, false)};
        }
    if (second_uv)
    {
        const auto& t = texture_units[detail_unit];
        const auto view = t.format & 0xf000ffff;
        if (material.edge_filter)
        {
            if (!gaussian_ramp || t.format != unit.format || t.texture != unit.texture ||
                t.width != unit.width || t.height != unit.height || t.pitch != unit.pitch ||
                t.filter != 0x04074000 || t.address_mode != unit.address_mode || t.control != unit.control)
            {
                log << "Replay filter Gaussian " << gaussian_ramp << ", secondary texture "
                    << std::hex << t.format << '/' << t.offset << '/' << t.filter << '/' << t.address_mode
                    << ", base " << unit.format << '/' << unit.offset << '/' << unit.filter << '/' << unit.address_mode
                    << std::dec << ", equal surfaces " << (t.texture == unit.texture) << ".\n" << std::flush;
                cpu.stop(cpu.eip, "Xbox replay edge-filter source views");
            }
            bindings[1] = bindings[0];
        }
        else if (material.glare_sum)
        {
            if (!gaussian_ramp || t.format != 0x11e29 || !t.texture || t.texture == color_target ||
                !t.width || !t.height || t.filter != 0x02022000 || t.control != 0x4003ffc0 || t.address_mode != 0x10303)
                cpu.stop(cpu.eip, "Xbox glare accumulation surface");
            bindings[1] = {t.texture, sampler_for(t, false)};
        }
        else if ((view != 0x0629 && view != 0x0c29 && view != 0x0e29 && view != 0x0f29) ||
            t.texgen != std::array<uint32_t,4>{} || !texture_filter_supported(t.filter) || t.control != 0x4003ffc0)
        {
            log << "Xbox blended texture format/filter/control " << std::hex << t.format << '/' << t.filter
                << '/' << t.control << ", texgen";
            for (auto coordinate : t.texgen) log << ' ' << coordinate;
            log << std::dec << '\n' << std::flush;
            cpu.stop(cpu.eip, "Xbox blended texture stage");
        }
        else bindings[detail_unit] = {upload_guest_texture(cpu, t), sampler_for(t, anisotropic)};
        if (!material.detail_reflections && !material.blended_base_cube)
        {
            constants.reflect_options[0] = material.dual_projector ? 7.f : material.projector_detail ? 5.f : 2.f;
            if (t.matrix_enabled && !material.edge_filter && !material.glare_sum) constants.texmat[detail_unit] = t.matrix;
            else constants.texmat[detail_unit] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        }
    }
    if (material.masked_texture)
    {
        if ((texture_units[1].format & 0xf000ffff) != 0x0029)
            cpu.stop(cpu.eip, "Xbox car reflection mask format");
        bindings[1] = {upload_guest_texture(cpu, texture_units[1]), sampler_for(texture_units[1], anisotropic)};
    }
    const bool car_cubes = material.reflections && !material.planar_reflections && original_material && indexed_car;
    const bool compare_cubes = check_car_reflections && car_cubes && garage_capture && !awaiting_garage_probe &&
        !live_reflections && !compared_garage_reflections;
    SDL_GPUTexture* live_cubes[4]{};
    bool refreshed_cube = false;
    std::array<float, 4> reflection_borders{};
    if (material.planar_reflections && black_border_reflection(unit)) reflection_borders[0] = 1;
    if (material.reflections)
        for (unsigned i = first_reflection; i < material.sampler_count; ++i)
        {
            const auto& t = texture_units[material.slots.reflection_units[i]];
            const auto view = t.format & 0xf000ffff;
            if (material.planar_reflections && view != 0x0629 && view != 0x0c29 && view != 0x0e29 && view != 0x0f29)
            {
                log << "Planar reflection stage " << i << ", texture descriptor 0x" << std::hex
                    << t.format << ", offset 0x" << t.offset << std::dec << ".\n" << std::flush;
                cpu.stop(cpu.eip, "Xbox planar reflection texture format");
            }
            bool is_rendered_cube = false;
            bindings[i] = {material.planar_reflections ? upload_guest_texture(cpu, t) : preview_cube(cpu, t, car_cubes && !live_reflections, &refreshed_cube, &is_rendered_cube), sampler_for(t, anisotropic)};
            if (!material.planar_reflections && i == first_reflection && (is_rendered_cube || (car_cubes && !is_course_scene(scene_id))) && !mirror_active && !preview)
            {
                active_stage_env_cube = bindings[i].texture;
                active_stage_env_cube_frame = guest_frame;
            }
            if (black_border_reflection(t)) reflection_borders[i] = float(1u << ((t.format >> 20) & 15));
            if (compare_cubes) live_cubes[i] = preview_cube(cpu, t);
        }
    if (linear_argb && !unit.texture && !verified_movie_frame && !pending_movie_frame && check_scenes)
    {
        const auto* source = reinterpret_cast<const uint32_t*>(cpu.host(0x80000000u + unit.offset));
        for (uint32_t y = 0; y < unit.height && !pending_movie_frame; ++y)
        {
            const auto* row = source + y * (unit.pitch / 4);
            pending_movie_frame = std::any_of(row, row + unit.width, [&](uint32_t p) { return ((p ^ *source) & 0xffffff) != 0; });
        }
    }
    if (linear_argb && !unit.texture && !verified_linear_texture && check_gpu_clear)
    {
        const auto pixels = read_target(texture, unit.width, unit.height);
        const auto* source = cpu.host(0x80000000u + unit.offset);
        for (uint32_t y = 0; y < unit.height; ++y)
            if (std::memcmp(pixels.data() + y * unit.width, source + y * unit.pitch, unit.width * 4))
                throw std::runtime_error("Xbox linear texture GPU readback differed from guest memory");
        log << "Xbox linear texture readback matched " << pixels.size() << " pixels at pitch "
            << unit.pitch << ".\n" << std::flush;
        verified_linear_texture = true;
    }
    const auto rgba = [](uint32_t packed) -> std::array<float, 4> {
        return {((packed >> 16) & 255) / 255.f, ((packed >> 8) & 255) / 255.f,
                (packed & 255) / 255.f, (packed >> 24) / 255.f};
    };
    std::array<float, 4> fragment[10];
    fragment[0] = {alpha_reference / 255.f, float(alpha_test ? alpha_compare : SDL_GPU_COMPAREOP_ALWAYS),
                   float(opaque_texture || material.vertex_alpha), material.fragment_modes[unsigned(gaussian_ramp) * 2 + unsigned(point_smoothing)]};
    fragment[1] = rgba(stage.factor0);
    fragment[5] = {(fog_color & 255) / 255.f, ((fog_color >> 8) & 255) / 255.f, ((fog_color >> 16) & 255) / 255.f, float(count_visibility)};
    // Courses with authored spotlights (0x447eac, e.g. White Steps) use a volume
    // texture for the long road beam. The modern pass lights nearby geometry.
    const bool road_beam = stage_lighting.from_course_table && stage_lighting.has_headlights;
    const bool draw_legacy_projector = use_projector && (mirror_active || road_beam ||
        !(use_modern_headlights() && !check_purchase && cpu.rd32(0x51fc60) >= 3u));
    fragment[8] = material.fragment_blend[unsigned(draw_legacy_projector)];
    fragment[9] = {1, 1, 1, float(extended_scene_active() && color_format == rgba_target_format && (fixed || preview || points || projected_texture || unit.texture))};
    if (!direct_table)
    {
        fragment[2] = rgba(combiners[1].factor0);
        fragment[3] = rgba(combiners[1].factor1);
        fragment[4] = rgba(combiners[2].factor0);
        fragment[6] = gaussian_ramp ? std::array<float, 4>{1.f / unit.width, 1.f / unit.height, 0, 0} : rgba(stage.factor1);
        fragment[7] = {float(texture_units[0].format == 0x11e29), float(texture_units[1].format == 0x11e29),
                       float(texture_units[2].format == 0x11e29), float(texture_units[3].format == 0x11e29)};
        if (material.reflections) fragment[7] = reflection_borders;
        if (material.edge_filter || material.print_filter) fragment[3] = rgba(combiners[2].factor1);
        if (material.glare_extract)
        {
            fragment[3] = rgba(combiners[6].factor0);
            fragment[8][0] = float((unit.control & 4) != 0);
        }
    }
    SDL_Rect clip{};
    if (!SDL_GetRectIntersection(&surface_clip, &window_clip, &clip)) return;
    std::vector<uint32_t> before;
    auto& verified_draw = material.reflections ? verified_reflections : lighting ? verified_lit_draw : verified_fixed_draw;
    const bool check_projected_draw = projected_texture && !verified_projected_draw;
    const bool check_point_draw = points && !verified_point_draw;
    const bool check_race_draw = course_renderer_entered && !verified_race_draw;
    const bool check_cube_pair_alpha = check_purchase && !verified_cube_pair_alpha && material.reflection_pair &&
        !material.planar_pair && material.add_secondary_alpha && !mirror_active && !count_visibility;
    auto& detail_verified = material.double_detail ? verified_double_detail : verified_detail_modulate;
    const bool check_detail = check_purchase && material.detail_modulate && !detail_verified && !mirror_active && !count_visibility;
    auto& verified_late_pair = material.planar_reflections ? verified_late_planar_pair : verified_late_cube_pair;
    const bool check_late_reflection_pair = check_purchase && material.late_reflection_pair && !verified_late_pair && !mirror_active && !count_visibility;
    // A recorded draw may never write the guest colour target. Comparing it
    // twice would stall every frame without ever validating the replay.
    const bool check_detail_reflections = check_scenes && material.detail_reflections && !verified_detail_reflections &&
        !mirror_active && !count_visibility && (!interp_recording_active() || live_draw_during_interp);
    const bool check_planar_pair = material.planar_pair && !verified_planar_pair && check_watch;
    auto& verified_showroom = material.planar_pair_before_texture ? verified_planar_pair_before_texture : material.three_planar ? verified_three_planar : material.reflected_base ? verified_showroom_reflected_base : verified_showroom_draw;
    const bool check_showroom = (material.pair_before_texture || material.reflected_base) && !verified_showroom && check_purchase;
    // A 128-byte vertex record used to overrun the 4096-byte Vulkan uniform
    // range after vertex 32. Exercise a car strip larger than that boundary.
    const bool garage_car_material = check_purchase && !awaiting_garage_probe && indexed_car && input_count > 32;
    const bool check_normal_strip = packed_normal && reference_vertices.size() == input_count && original_material && (garage_car_material ||
        (check_geometry && course_renderer_entered && cpu.rd32(0x51fc60) == 3)) && active_lights && !mirror_active && !count_visibility &&
        !feedback && !surface_clip.x && !surface_clip.y && color_format == rgba_target_format;
    const bool compare_color = packed_color && reference_vertices.size() == input_count &&
        !count_visibility && !mirror_active && !feedback && !surface_clip.x && !surface_clip.y &&
        color_format == rgba_target_format;
    WheelFrame* wheel = nullptr;
    unsigned wheel_id = 0;
    const bool track_wheel = indexed_motion_mesh.rotating_wheel() && original_material &&
        course_renderer_entered && fixed && !mirror_active && !count_visibility &&
        (use_motion_blur || interp_recording_active() || (check_geometry && !verified_wheel));
    if (track_wheel)
    {
        wheel_id = 1 + indexed_motion_mesh.owner * 4 + indexed_motion_mesh.wheel;
        wheel = &wheel_frames[wheel_id - 1];
        if (wheel->frame != guest_frame)
        {
            const bool consecutive = wheel->frame + 1 == guest_frame && wheel->model == indexed_motion_mesh.model;
            float delta = 0.f;
            if (consecutive)
            {
                constexpr float k_pi = 3.14159265358979323846f;
                constexpr float k_two_pi = 2.f * k_pi;
                delta = indexed_motion_mesh.spin - wheel->spin;
                if (wheel->has_prev_delta)
                {
                    delta += k_two_pi * std::round((wheel->delta - delta) / k_two_pi);
                }
                else if (std::abs(delta) > k_pi)
                {
                    delta -= k_two_pi * std::round(delta / k_two_pi);
                }
            }
            *wheel = {guest_frame, indexed_motion_mesh.model, indexed_motion_mesh.spin, delta, consecutive, consecutive};
        }
    }
    const bool check_wheel = check_geometry && !verified_wheel && wheel && wheel->history && std::abs(wheel->delta) > 1e-6f &&
        depth_target && draw_depth.enable_depth_write && !draw_raster.enable_depth_bias &&
        !surface_clip.x && !surface_clip.y && cpu.rd32(0x51fc60) == 3;
    const bool check_color_strip = check_geometry && packed_color && !verified_color_strip && !mirror_active && !count_visibility && !surface_clip.x && !surface_clip.y;
    const bool check_paint = check_road_paint && paint && paint->displacement > 1e-5f && !verified_road_paint && !mirror_active && !surface_clip.x && !surface_clip.y;
    const bool check_ending_ramp = ending_ramp_pending && primitive == 9 && material.preview_color && fragment[4][0] >= .5f;
    const bool check_double_rgb = check_purchase && material.double_rgb && !verified_double_rgb && !mirror_active && !count_visibility;
    if (color_format == rgba_target_format && (check_double_rgb || check_ending_ramp || check_wheel || check_color_strip || check_paint || check_showroom || check_planar_pair || check_cube_pair_alpha || check_late_reflection_pair || check_detail || check_detail_reflections ||
        (((fixed && (!verified_draw || check_race_draw)) || check_point_draw || check_projected_draw) && check_geometry)))
        before = read_target(color_target, surface_clip.w, surface_clip.h);
    SDL_GPUColorTargetInfo color{};
    color.texture = mirror_active ? mirror_color : color_target;
    color.load_op = SDL_GPU_LOADOP_LOAD;
    color.store_op = SDL_GPU_STOREOP_STORE;
    const auto scale = cached_color_target_scale;
    if (count_visibility)
    {
        const auto header = cpu.rd32(0x214f90 + 0x1a04);
        const auto extent = cpu.rd32(header + 16);
        if (!extent) cpu.stop(cpu.eip, "Xbox visibility draw into swizzled target");
        const auto w = ((extent & 4095) + 1) * scale;
        const auto h = (((extent >> 12) & 4095) + 1) * scale;
        if (w != visibility_width || h != visibility_height || scale != visibility_scale)
        {
            finish_visibility(cpu, log);
            if (visibility_target) SDL_ReleaseGPUTexture(device, visibility_target);
            SDL_GPUTextureCreateInfo counts{};
            counts.type = SDL_GPU_TEXTURETYPE_2D;
            counts.format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
            counts.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
            counts.width = w;
            counts.height = h;
            counts.layer_count_or_depth = counts.num_levels = 1;
            visibility_target = SDL_CreateGPUTexture(device, &counts);
            if (!visibility_target) throw std::runtime_error(SDL_GetError());
            visibility_width = w;
            visibility_height = h;
            visibility_scale = scale;
        }
        color.texture = visibility_target;
        color.load_op = visibility_bounds.w ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR;
        if (begin_occlusion && !check_geometry)
        {
            if (!visibility_bounds.w) color.load_op = SDL_GPU_LOADOP_DONT_CARE;
            color.store_op = SDL_GPU_STOREOP_DONT_CARE;
        }
    }
    SDL_GPUDepthStencilTargetInfo depth{};
    depth.texture = mirror_active ? mirror_depth : depth_target;
    depth.load_op = depth.stencil_load_op = SDL_GPU_LOADOP_LOAD;
    depth.store_op = depth.stencil_store_op = SDL_GPU_STOREOP_STORE;
    const size_t triangles = points ? input_count * 2 : primitive == 8 ? input_count / 4 * 2 : input_count - 2;
    const size_t count = paint ? paint->grounded.size() : strip ? input_count : triangles * 3;
    const bool static_vb = (direct && direct->static_vb) || static_expanded_entry != nullptr;
    const bool static_ib_draw = (direct && direct->static_ib) || (static_expanded_entry && static_expanded_entry->indexed);
    const bool any_indexed_strip = indexed_strip || static_ib_draw;
    const bool indexed_polygon = !paint && !check_wheel && (primitive == 7 || primitive == 8) &&
        input_count >= 4 && input_count <= polygon_vertices;
    const auto upload_count = indexed_strip ? record_count :
                              indexed_polygon ? input_count : count;
    const unsigned upload_stride = vertex_stride + ((check_normal_strip || compare_color) ? attribute_count * 16 : 0);
    if (count > UINT32_MAX / upload_stride) cpu.stop(cpu.eip, "Xbox vertex upload exceeds SDL buffer size");
    const auto bytes = uint32_t(upload_count * vertex_stride + count * (upload_stride - vertex_stride));
    if (indexed_strip) stage_strip_indices();
    ResidentStrip* resident = nullptr;
    const auto* packed = direct ? direct->data : packed_normal ? reinterpret_cast<const uint8_t*>(normal_vertices.data()) :
                         packed_color ? reinterpret_cast<const uint8_t*>(color_vertices.data()) : nullptr;
    bool reuse_strip = static_vb;
    uint32_t upload_bytes = 0;
    bool wrap = false;
    uint32_t vertex_offset = 0;
    uint8_t* output = nullptr;
    if (!static_vb)
    {
        if (packed && count && !check_normal_strip && !compare_color && bytes <= 65536)
        {
            uint32_t first, middle, last;
            std::memcpy(&first, packed, sizeof(first));
            std::memcpy(&middle, packed + (upload_count / 2) * vertex_stride + 4, sizeof(middle));
            std::memcpy(&last, packed + bytes - vertex_stride + 8, sizeof(last));
            const uint32_t hash = ((first * 31u + middle) * 31u + last + bytes) * 2654435761u;
            auto& bucket = resident_strips[(uint64_t(hash) * resident_strips.size()) >> 32];
            resident = &bucket.front();
            for (auto& entry : bucket)
            {
                if (entry.generation == mesh_generation && entry.size == bytes &&
                    !std::memcmp(mesh_shadow.get() + entry.offset, packed, bytes))
                {
                    resident = &entry;
                    reuse_strip = true;
                    break;
                }
                // Within a generation, smaller offsets were uploaded earlier.
                if (entry.generation != mesh_generation || (resident->generation == mesh_generation && entry.offset < resident->offset))
                    resident = &entry;
            }
        }
        upload_bytes = reuse_strip ? 0 : bytes;
        // Align the first vertex to its stride so successive meshes can bind the
        // same GPU buffer at byte zero and select their range with first_vertex.
        const auto remainder = upload_bytes ? mesh_cursor % vertex_stride : 0;
        auto padding = remainder ? vertex_stride - remainder : 0;
        if (uint64_t(upload_bytes) + padding > mesh_capacity - mesh_cursor) submit_draws();
        if (bytes > mesh_capacity)
        {
            if (mesh_buffer) SDL_ReleaseGPUBuffer(device, mesh_buffer);
            if (mesh_upload) SDL_ReleaseGPUTransferBuffer(device, mesh_upload);
            mesh_capacity = (std::max)(bytes, 16u * 1024u * 1024u);
            // Cached offsets refer to this GPU buffer. Keep the comparison bytes
            // at the same offsets so replacing a strip needs no heap allocation.
            mesh_shadow.reset(new uint8_t[mesh_capacity]);
            create_draw_stream(mesh_buffer, mesh_upload, SDL_GPU_BUFFERUSAGE_VERTEX, mesh_capacity);
            mesh_cursor = padding = 0;
        }
        // Append into disjoint ranges. Cycle both buffers before reusing a range
        // that an earlier draw or upload can still be reading.
        wrap = uint64_t(upload_bytes) + padding > mesh_capacity - mesh_cursor;
        // Offsets belong to one GPU backing buffer, including across submissions.
        if (wrap || !mesh_cursor) ++mesh_generation;
        mesh_cursor = wrap ? 0 : mesh_cursor + padding;
        if (upload_bytes && !mesh_mapped)
        {
            mesh_mapped = static_cast<uint8_t*>(map_draw_stream(mesh_buffer, mesh_upload, wrap));
            mesh_upload_start = mesh_cursor;
        }
        vertex_offset = reuse_strip ? resident->offset : mesh_cursor;
        output = upload_bytes ? mesh_mapped + vertex_offset : nullptr;
    }
    const bool opaque_car_reflection = car_cubes && material.is_reflections &&
        !blend.enable_blend && (mask & 7) == 7 && !mirror_active && !count_visibility && !feedback &&
        !surface_clip.x && !surface_clip.y && color_format == rgba_target_format;
    const uint32_t ssr_scene = cpu.rd32(0x51fc60);
    const bool ssr_scene_ok = (course_renderer_entered && is_course_scene(ssr_scene) && !cpu.rd32(0x4e42f4)) || ssr_scene == 0;
    const bool capture_baseline = use_ssr && (!use_pbr || check_geometry) && opaque_car_reflection &&
        depth_target && draw_depth.enable_depth_write && !draw_raster.enable_depth_bias && surface_clip.w >= 640 &&
        ssr_scene_ok;
    const bool aux_owned_by_scene =
        (pbr_spec_source && pbr_spec_source != color_target && pbr_spec_depth == depth_target &&
         scene_depths.find(pbr_spec_source) != scene_depths.end()) ||
        (ssr_surface_source && ssr_surface_source != color_target && ssr_surface_depth == depth_target &&
         scene_depths.find(ssr_surface_source) != scene_depths.end());
    const bool mirrored_reflection_draw = current_camera.valid && matrix_det3(model_view[0]) * current_camera.view_det < 0.f;
    const bool need_pbr_aux = use_gtao || use_rtgi || use_ssr || use_shadows;
    const bool capture_pbr_spec = need_pbr_aux && use_pbr && fixed && !hud_overlay_pass && (texture_table || reflection_table) &&
        !mirrored_reflection_draw && !aux_owned_by_scene && !capture_baseline && (!blend.enable_blend || reflection_table || showroom_floor_pass || ((pbr_lit_flags | unlit_pbr_flags) & (256u | 512u)) != 0u) && (mask & 7) == 7 && !mirror_active &&
        !count_visibility && !feedback && depth_target && draw_depth.enable_depth_write &&
        (!draw_raster.enable_depth_bias || showroom_floor_tile_pass) && !surface_clip.x && !surface_clip.y && surface_clip.w >= 640 &&
        color_format == rgba_target_format;
    const bool want_scene_velocity = (use_motion_blur || (use_mirror && temporal_provider != "off") || sgt::host::frame_generation::active() || need_pbr_aux) &&
        !aux_owned_by_scene && !hud_overlay_pass && !mirror_active && !count_visibility && !feedback && depth_target &&
        !surface_clip.x && !surface_clip.y && surface_clip.w >= 640 && surface_clip.h >= 480 &&
        color_format == rgba_target_format;
    const bool capture_velocity = want_scene_velocity &&
        (fixed || (velocity_source == color_target && velocity_depth == depth_target));
    const bool capture_ssr_surface = capture_pbr_spec && capture_velocity;
    // Keep auxiliary MRT targets bound across the entire 3D render pass once velocity is active.
    // Opaque depth-writing non-table draws (e.g. parked/legacy car shaders) still write zeroed
    // pbrSpec/ssrSurface so background normals and specular never bleed through foreground cars.
    const bool attach_pbr_spec = !capture_baseline && capture_velocity && use_pbr && need_pbr_aux;
    const bool attach_ssr_surface = attach_pbr_spec;
    const bool clear_pbr_aux_opaque = attach_pbr_spec && !capture_pbr_spec && fixed && !hud_overlay_pass &&
        !aux_owned_by_scene && !blend.enable_blend && draw_depth.enable_depth_write && (mask & 7) == 7 &&
        !mirror_active && !count_visibility && !feedback && depth_target &&
        !surface_clip.x && !surface_clip.y && surface_clip.w >= 640 && color_format == rgba_target_format;
    const bool write_pbr_spec = attach_pbr_spec && (capture_pbr_spec || clear_pbr_aux_opaque);
    const bool write_ssr_surface = attach_ssr_surface && (capture_ssr_surface || clear_pbr_aux_opaque);
    bool clear_baseline = false, clear_pbr_spec = false, clear_velocity = false, clear_ssr_surface = false;
    const bool record_interp_aux = interp_recording_active();
    if (capture_baseline)
    {
        if (!record_interp_aux)
        {
            const auto extent = cpu.rd32(cpu.rd32(0x214f90 + 0x1a04) + 16);
            const unsigned w = ((extent & 4095) + 1) * scale, h = (((extent >> 12) & 4095) + 1) * scale;
            if (!race_baseline || baseline_width != w || baseline_height != h)
            {
                end_mesh_pass();
                if (race_baseline) SDL_ReleaseGPUTexture(device, race_baseline);
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
                desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                desc.width = baseline_width = w;
                desc.height = baseline_height = h;
                desc.layer_count_or_depth = desc.num_levels = 1;
                race_baseline = SDL_CreateGPUTexture(device, &desc);
                if (!race_baseline) throw std::runtime_error(SDL_GetError());
                baseline_source = nullptr;
            }
        }
        clear_baseline = baseline_source != color_target || baseline_depth != depth_target;
        baseline_source = color_target;
        baseline_depth = depth_target;
    }
    if (attach_pbr_spec)
    {
        if (!record_interp_aux)
        {
            const auto extent = cpu.rd32(cpu.rd32(0x214f90 + 0x1a04) + 16);
            const unsigned w = ((extent & 4095) + 1) * scale, h = (((extent >> 12) & 4095) + 1) * scale;
            if (!pbr_spec_target || pbr_spec_width != w || pbr_spec_height != h)
            {
                end_mesh_pass();
                if (pbr_spec_target) SDL_ReleaseGPUTexture(device, pbr_spec_target);
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                desc.width = pbr_spec_width = w;
                desc.height = pbr_spec_height = h;
                desc.layer_count_or_depth = desc.num_levels = 1;
                pbr_spec_target = SDL_CreateGPUTexture(device, &desc);
                if (!pbr_spec_target) throw std::runtime_error(SDL_GetError());
                pbr_spec_source = nullptr;
            }
        }
        clear_pbr_spec = pbr_spec_source != color_target || pbr_spec_depth != depth_target;
        pbr_spec_source = color_target;
        pbr_spec_depth = depth_target;
    }
    if (capture_velocity)
    {
        if (!record_interp_aux)
        {
            const auto extent = cpu.rd32(cpu.rd32(0x214f90 + 0x1a04) + 16);
            const unsigned w = ((extent & 4095) + 1) * scale, h = (((extent >> 12) & 4095) + 1) * scale;
            if (!scene_velocity || velocity_width != w || velocity_height != h)
            {
                end_mesh_pass();
                if (scene_velocity) SDL_ReleaseGPUTexture(device, scene_velocity);
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                desc.width = velocity_width = w;
                desc.height = velocity_height = h;
                desc.layer_count_or_depth = desc.num_levels = 1;
                scene_velocity = SDL_CreateGPUTexture(device, &desc);
                if (!scene_velocity) throw std::runtime_error(SDL_GetError());
                velocity_source = nullptr;
            }
        }
        clear_velocity = velocity_source != color_target || velocity_depth != depth_target;
        velocity_source = color_target;
        velocity_depth = depth_target;
    }
    if (attach_ssr_surface)
    {
        if (!record_interp_aux)
        {
            const auto extent = cpu.rd32(cpu.rd32(0x214f90 + 0x1a04) + 16);
            const unsigned w = ((extent & 4095) + 1) * scale, h = (((extent >> 12) & 4095) + 1) * scale;
            if (!ssr_surface_target || ssr_surface_width != w || ssr_surface_height != h)
            {
                end_mesh_pass();
                if (ssr_surface_target) SDL_ReleaseGPUTexture(device, ssr_surface_target);
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                desc.width = ssr_surface_width = w;
                desc.height = ssr_surface_height = h;
                desc.layer_count_or_depth = desc.num_levels = 1;
                ssr_surface_target = SDL_CreateGPUTexture(device, &desc);
                if (!ssr_surface_target) throw std::runtime_error(SDL_GetError());
                ssr_surface_source = nullptr;
            }
        }
        clear_ssr_surface = ssr_surface_source != color_target || ssr_surface_depth != depth_target;
        ssr_surface_source = color_target;
        ssr_surface_depth = depth_target;
    }
    // Compatible Xbox draws can change shaders, samplers and scissor inside
    // one render pass. Finish it for a target change, clear or feedback copy.
    const bool additive_hud = float_scene && color_format == rgba_target_format && !count_visibility && !mirror_active &&
        !fixed && !preview && !points && !projected_texture && !unit.texture && blend.enable_blend &&
        blend.dst_color_blendfactor == SDL_GPU_BLENDFACTOR_ONE && blend.color_blend_op == SDL_GPU_BLENDOP_ADD;
    const auto scale_rect = [scale](SDL_Rect r) -> SDL_Rect {
        return {r.x * int(scale), r.y * int(scale), r.w * int(scale), r.h * int(scale)};
    };
    const auto hud_bounds = scale_rect(surface_clip);
    bool need_feedback_copy = feedback;
    if (feedback)
    {
        bool has_rect = false;
        bool offscreen = false;
        SDL_Rect fb_write_rect{}, sample_rect{};
        if (!fixed && !preview && !points && !projected_texture && pitched && material.sampler_count == 1 && !transform_uv)
        {
            bool has_bounds = false;
            float pminx = 0, pmaxx = 0, pminy = 0, pmaxy = 0;
            float uminx = 0, umaxx = 0, uminy = 0, umaxy = 0;
            if (static_expanded_entry)
            {
                pminx = static_expanded_entry->pos_min_x; pmaxx = static_expanded_entry->pos_max_x;
                pminy = static_expanded_entry->pos_min_y; pmaxy = static_expanded_entry->pos_max_y;
                uminx = static_expanded_entry->uv_min_x;  umaxx = static_expanded_entry->uv_max_x;
                uminy = static_expanded_entry->uv_min_y;  umaxy = static_expanded_entry->uv_max_y;
                has_bounds = true;
            }
            else if (!vertices.empty())
            {
                pminx = pmaxx = vertices[0][0][0]; pminy = pmaxy = vertices[0][0][1];
                uminx = umaxx = vertices[0][9 + base_unit][0]; uminy = umaxy = vertices[0][9 + base_unit][1];
                for (size_t i = 1; i < vertices.size(); ++i)
                {
                    pminx = (std::min)(pminx, vertices[i][0][0]); pmaxx = (std::max)(pmaxx, vertices[i][0][0]);
                    pminy = (std::min)(pminy, vertices[i][0][1]); pmaxy = (std::max)(pmaxy, vertices[i][0][1]);
                    uminx = (std::min)(uminx, vertices[i][9 + base_unit][0]); umaxx = (std::max)(umaxx, vertices[i][9 + base_unit][0]);
                    uminy = (std::min)(uminy, vertices[i][9 + base_unit][1]); umaxy = (std::max)(umaxy, vertices[i][9 + base_unit][1]);
                }
                has_bounds = true;
            }
            if (has_bounds)
            {
                const float sx = constants.size_scale[2], sy = constants.size_scale[3];
                const float bx = constants.bias[0], by = constants.bias[1];
                const float wx0 = (std::min)(pminx * sx, pmaxx * sx) + bx;
                const float wx1 = (std::max)(pminx * sx, pmaxx * sx) + bx;
                const float wy0 = (std::min)(pminy * sy, pmaxy * sy) + by;
                const float wy1 = (std::max)(pminy * sy, pmaxy * sy) + by;
                const int x0 = int(std::floor(wx0)) - 1, y0 = int(std::floor(wy0)) - 1;
                const int x1 = int(std::ceil(wx1)) + 1,  y1 = int(std::ceil(wy1)) + 1;
                fb_write_rect = {x0, y0, (std::max)(0, x1 - x0), (std::max)(0, y1 - y0)};
                const int ux0 = int(std::floor(uminx)) - 2, uy0 = int(std::floor(uminy)) - 2;
                const int ux1 = int(std::ceil(umaxx)) + 2,  uy1 = int(std::ceil(umaxy)) + 2;
                sample_rect = {ux0, uy0, (std::max)(0, ux1 - ux0), (std::max)(0, uy1 - uy0)};
                has_rect = true;
            }
        }
        else if (projected_texture && pitched && material.sampler_count == 1 && !fixed && !preview && !points)
        {
            const auto dot4 = [](const float* row, const float v[4]) -> float {
                return row[0] * v[0] + row[1] * v[1] + row[2] * v[2] + row[3] * v[3];
            };
            bool any_front = false, any_bad = false, all_behind = true, proj_init = false;
            float wx0 = 0, wx1 = 0, wy0 = 0, wy1 = 0, ux0f = 0, ux1f = 0, uy0f = 0, uy1f = 0;
            const auto eval_point = [&](float px, float py, float pz, float pw) {
                const float p[4]{px * constants.projected.inputs[2][0], py * constants.projected.inputs[2][1], pz, pw};
                const float world[4]{
                    dot4(&constants.model[0], p) + constants.projected.inputs[0][0],
                    dot4(&constants.model[4], p) + constants.projected.inputs[0][1],
                    dot4(&constants.model[8], p) + constants.projected.inputs[0][2],
                    dot4(&constants.model[12], p)
                };
                const float clip[4]{
                    dot4(&constants.composite[0], world),
                    dot4(&constants.composite[4], world),
                    dot4(&constants.composite[8], world),
                    dot4(&constants.composite[12], world)
                };
                if (clip[3] > 0.f) all_behind = false;
                if (clip[3] <= 1e-4f) { any_bad = true; return; }
                any_front = true;
                const float inv_w = 1.f / clip[3];
                const float sx = clip[0] * constants.bias[0] * inv_w + constants.offset[0];
                const float sy = clip[1] * constants.bias[1] * inv_w + constants.offset[1];
                const float ux = clip[0] * constants.projected.uv[0][0] * inv_w + constants.projected.uv[1][0];
                const float uy = clip[1] * constants.projected.uv[0][1] * inv_w + constants.projected.uv[1][1];
                if (!proj_init)
                {
                    wx0 = wx1 = sx; wy0 = wy1 = sy;
                    ux0f = ux1f = ux; uy0f = uy1f = uy;
                    proj_init = true;
                }
                else
                {
                    if (sx < wx0) wx0 = sx;
                    if (sx > wx1) wx1 = sx;
                    if (sy < wy0) wy0 = sy;
                    if (sy > wy1) wy1 = sy;
                    if (ux < ux0f) ux0f = ux;
                    if (ux > ux1f) ux1f = ux;
                    if (uy < uy0f) uy0f = uy;
                    if (uy > uy1f) uy1f = uy;
                }
            };
            bool evaluated = false;
            if (static_expanded_entry && static_expanded_entry->pos_w_one)
            {
                const float xs[2]{static_expanded_entry->pos_min_x, static_expanded_entry->pos_max_x};
                const float ys[2]{static_expanded_entry->pos_min_y, static_expanded_entry->pos_max_y};
                const float zs[2]{static_expanded_entry->pos_min_z, static_expanded_entry->pos_max_z};
                const unsigned nz = (zs[0] == zs[1]) ? 1u : 2u;
                for (unsigned xi = 0; xi < 2; ++xi)
                    for (unsigned yi = 0; yi < 2; ++yi)
                        for (unsigned zi = 0; zi < nz; ++zi)
                            eval_point(xs[xi], ys[yi], zs[zi], 1.f);
                evaluated = true;
            }
            else if (!vertices.empty())
            {
                for (const auto& v : vertices)
                    eval_point(v[0][0], v[0][1], v[0][2], v[0][3]);
                evaluated = true;
            }
            if (evaluated)
            {
                if (all_behind)
                {
                    offscreen = true;
                }
                else if (any_front && !any_bad && proj_init)
                {
                    const int x0 = int(std::floor(wx0)) - 1, y0 = int(std::floor(wy0)) - 1;
                    const int x1 = int(std::ceil(wx1)) + 1,  y1 = int(std::ceil(wy1)) + 1;
                    fb_write_rect = {x0, y0, (std::max)(0, x1 - x0), (std::max)(0, y1 - y0)};
                    const int ux0 = int(std::floor(ux0f)) - 2, uy0 = int(std::floor(uy0f)) - 2;
                    const int ux1 = int(std::ceil(ux1f)) + 2,  uy1 = int(std::ceil(uy1f)) + 2;
                    sample_rect = {ux0, uy0, (std::max)(0, ux1 - ux0), (std::max)(0, uy1 - uy0)};
                    const SDL_Rect screen_rect{0, 0, int(surface_clip.w), int(surface_clip.h)};
                    if (!SDL_HasRectIntersection(&fb_write_rect, &screen_rect))
                        offscreen = true;
                    else
                        has_rect = true;
                }
            }
        }
        if (offscreen)
        {
            need_feedback_copy = false;
        }
        else if (has_rect)
        {
            if (feedback_snapshot_target == color_target && feedback_dirty_rects.size() < 128)
            {
                bool overlaps = false;
                for (const auto& dirty : feedback_dirty_rects)
                {
                    if (SDL_HasRectIntersection(&sample_rect, &dirty)) { overlaps = true; break; }
                }
                if (!overlaps) need_feedback_copy = false;
            }
            if (need_feedback_copy)
            {
                feedback_snapshot_target = color_target;
                feedback_dirty_rects.clear();
            }
            feedback_dirty_rects.push_back(fb_write_rect);
        }
        else
        {
            feedback_snapshot_target = nullptr;
            feedback_dirty_rects.clear();
        }
        if (profile_end_ms) ++(need_feedback_copy ? profile_feedback_copies : profile_feedback_reuses);
    }
    else if (color.texture == feedback_snapshot_target)
    {
        feedback_snapshot_target = nullptr;
        feedback_dirty_rects.clear();
    }
    if (count_visibility)
        interp.seen_visibility_this_frame = true;
    const bool record_interp = interp_recording_active() && is_guest_surface_recordable(color_target) && !count_visibility;
    // Course scenes can issue hardware visibility queries (0x45f00 sun flare, 0x4538b car flares,
    // 0x2de80 track lamps) on any frame — including the first frame the sun enters the frustum —
    // so keep guest depth populated for all 3D depth-writing occluders (including alpha-tested
    // foliage, trees, and fences that have blend enabled alongside depth writes).
    const bool want_guest_depth = interp.need_guest_depth || (is_course_scene(active_scene) && course_renderer_entered);
    const bool depth_occluder_3d = fixed && depth_target && !mirror_active && !hud_overlay_pass &&
        draw_depth.enable_depth_write && color_format == rgba_target_format;
    const bool skip_guest_gpu = record_interp && (!want_guest_depth || !depth_occluder_3d);
    auto* const secondary_target = record_interp ? nullptr : (capture_baseline ? race_baseline : attach_pbr_spec ? pbr_spec_target : nullptr);
    const bool clear_secondary = record_interp ? false : (capture_baseline ? clear_baseline : attach_pbr_spec ? clear_pbr_spec : false);
    auto* const velocity_target = record_interp ? nullptr : (capture_velocity ? scene_velocity : nullptr);
    auto* const ssr_target = record_interp ? nullptr : (attach_ssr_surface ? ssr_surface_target : nullptr);
    const bool guest_clear_velocity = record_interp ? false : clear_velocity;
    const bool guest_clear_ssr = record_interp ? false : clear_ssr_surface;
    if (!skip_guest_gpu && (limit_hud != additive_hud || (limit_hud && !SDL_RectsEqual(&hud_bounds, &hud_area)) ||
        mesh_color != color.texture || mesh_depth != depth.texture || clear_secondary || guest_clear_velocity || guest_clear_ssr ||
        mesh_baseline != secondary_target || mesh_velocity != velocity_target || mesh_ssr_surface != ssr_target ||
        color.load_op != SDL_GPU_LOADOP_LOAD || need_feedback_copy))
    {
        next_pass_end_reason = (mesh_color != color.texture || mesh_depth != depth.texture || color.load_op != SDL_GPU_LOADOP_LOAD) ? 0
            : (clear_secondary || guest_clear_velocity || guest_clear_ssr || mesh_baseline != secondary_target || mesh_velocity != velocity_target || mesh_ssr_surface != ssr_target) ? 1
            : (limit_hud != additive_hud || (limit_hud && !SDL_RectsEqual(&hud_bounds, &hud_area))) ? 2
            : 3;
        end_mesh_pass();
    }
    auto* command = skip_guest_gpu ? nullptr : (pending_draws ? pending_draws : draw_commands());
    if (!skip_guest_gpu && need_feedback_copy)
    {
        // Finish prior draws before sampling their color surface in this submission.
        auto* copy_pass = SDL_BeginGPUCopyPass(command);
        if (!copy_pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        SDL_GPUTextureLocation from{}, to{};
        from.texture = color_target;
        to.texture = texture;
        SDL_CopyGPUTextureToTexture(copy_pass, &from, &to, snapshot.width, snapshot.height, 1, false);
        SDL_EndGPUCopyPass(copy_pass);
    }
    uint32_t recorded_vb_offset = 0;
    uint8_t* recorded_vertices = nullptr;
    if (record_interp && !static_vb)
    {
        auto& buffer = interp.current->dynamic_vb;
        recorded_vb_offset = uint32_t((buffer.size() + 15u) & ~size_t(15u));
        const size_t size = upload_count * vertex_stride;
        buffer.resize(recorded_vb_offset + size);
        if (packed_normal || packed_color)
            std::memcpy(buffer.data() + recorded_vb_offset, packed, size);
        else
            recorded_vertices = buffer.data() + recorded_vb_offset;
    }
    const auto pack_vertex = [&](const Vertex& source, unsigned corner) {
        DrawVertex vertex{};
        vertex.position = source[0];
        vertex.color = source[projected_texture ? 5 : 3];
        vertex.texcoord = source[9 + base_unit];
        vertex.normal = source[2];
        if (second_uv) vertex.taps[0] = source[detail_slot];
        if (material.edge_filter || material.glare_sum)
        {
            vertex.taps[0][0] /= texture_units[1].width;
            vertex.taps[0][1] /= texture_units[1].height;
        }
        if (specular || (fixed && lighting)) vertex.secondary = source[4];
        if (!(fixed && lighting) && (!specular || !(light_control & 0x20000))) vertex.secondary[3] = 1;
        if (points)
        {
            constexpr std::array<float, 4> corners[]{
                {0,0,0,1}, {1,0,0,1}, {1,1,0,1}, {0,0,0,1}, {1,1,0,1}, {0,1,0,1}};
            vertex.texcoord = corners[corner];
            if (!fixed) vertex.secondary = {};
        }
        if (preview)
        {
            std::memcpy(vertex.color.data(), vertex_constants[108].data(), 16);
            if (specular) std::memcpy(vertex.secondary.data(), vertex_constants[113].data(), 16);
            const auto& uv = source[7];
            vertex.texcoord = {uv[0], uv[1], 0, 1};
        }
        if (transform_uv) vertex.texcoord = source[9];
        if (pitched && material.four_tap)
        {
            auto uv = [&](unsigned slot) {
                auto coord = source[slot];
                coord[0] /= texture_units[slot - 9].width;
                coord[1] /= texture_units[slot - 9].height;
                return coord;
            };
            vertex.taps[0] = uv(10);
            vertex.taps[1] = uv(11);
            vertex.taps[2] = uv(12);
        }
        // Assemble cached values locally and stream each byte into mapped memory once.
        const size_t stride_bytes = attribute_count * 16;
        if (recorded_vertices)
        {
            std::memcpy(recorded_vertices, &vertex, stride_bytes);
            recorded_vertices += stride_bytes;
        }
        if (!skip_guest_gpu)
        {
            std::memcpy(output, &vertex, offsetof(DrawVertex, taps));
            if (material.four_tap) std::memcpy(output + offsetof(DrawVertex, taps), vertex.taps.data(), sizeof(vertex.taps));
            else if (second_uv) std::memcpy(output + offsetof(DrawVertex, taps), vertex.taps.data(), sizeof(vertex.taps[0]));
            output += stride_bytes;
        }
    };
    if (static_vb)
    {
        // Static VRAM vertex buffer already holds the vertices; skip staging.
    }
    else if (packed_normal || packed_color)
    {
        const auto packed_bytes = upload_count * vertex_stride;
        if (!reuse_strip && !skip_guest_gpu)
        {
            std::memcpy(output, packed, packed_bytes);
            output += packed_bytes;
            if (resident)
            {
                std::memcpy(mesh_shadow.get() + vertex_offset, packed, packed_bytes);
                resident->size = uint32_t(packed_bytes);
                resident->offset = vertex_offset;
                resident->generation = mesh_generation;
            }
        }
        if (!skip_guest_gpu && (check_normal_strip || compare_color))
            for (const auto& vertex : reference_vertices) pack_vertex(vertex, 0);
    }
    else if (paint || strip || indexed_polygon)
    {
        for (const auto& vertex : paint ? paint->grounded : vertices) pack_vertex(vertex, 0);
    }
    else
    {
        for (size_t i = 0; i < triangles; ++i)
        {
            std::array<size_t, 3> indices{0, i + 1, i + 2}; // Triangle fan.
            if (points) indices.fill(i / 2);
            if (primitive == 8)
            {
                const size_t base = i / 2 * 4;
                indices = {base, base + 1 + (i & 1), base + 2 + (i & 1)};
            }
            for (unsigned j = 0; j < 3; ++j)
                pack_vertex(vertices[indices[j]], unsigned(i & 1) * 3 + j);
        }
    }
    if (!skip_guest_gpu)
    {
        mesh_cursor += upload_bytes;
        // Cycling selects a new GPU backing buffer. Record that first copy before
        // binding the new version. Subsequent draws share one contiguous upload.
        if (wrap) record_mesh_upload(true);
    }
    if ((texture_table || reflection_table) && !texture_slots)
    {
        SDL_GPUTransferBuffer* upload = nullptr;
        std::vector<uint32_t> slots(draw_table_capacity);
        for (uint32_t i = 0; i < draw_table_capacity; ++i) slots[i] = i;
        const Uint32 slot_bytes = Uint32(slots.size() * sizeof(uint32_t));
        create_draw_stream(texture_slots, upload, SDL_GPU_BUFFERUSAGE_VERTEX, slot_bytes);
        std::memcpy(map_draw_stream(texture_slots, upload, false), slots.data(), slot_bytes);
        finish_draw_stream(texture_slots, upload, 0, slot_bytes, false);
        if (upload) SDL_ReleaseGPUTransferBuffer(device, upload);
    }
    if (((texture_table && material.diffuse) || reflection_table) && !dummy_table_texture)
    {
        SDL_GPUTextureCreateInfo dummy_info{};
        dummy_info.type = SDL_GPU_TEXTURETYPE_2D;
        dummy_info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        dummy_info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        dummy_info.width = dummy_info.height = 1;
        dummy_info.layer_count_or_depth = dummy_info.num_levels = 1;
        dummy_table_texture = SDL_CreateGPUTexture(device, &dummy_info);
        if (!dummy_table_texture) throw std::runtime_error(SDL_GetError());
        SDL_GPUSamplerCreateInfo sampler_info{};
        sampler_info.min_filter = sampler_info.mag_filter = SDL_GPU_FILTER_NEAREST;
        sampler_info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        sampler_info.address_mode_u = sampler_info.address_mode_v = sampler_info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        dummy_table_sampler = SDL_CreateGPUSampler(device, &sampler_info);
        if (!dummy_table_sampler) throw std::runtime_error(SDL_GetError());
    }
    if (texture_table || reflection_table)
    {
        ensure_draw_table_buffers();
        ensure_stage_ibl_resources();
    }
    SDL_GPUTextureSamplerBinding refl_bindings[masked_reflection_table_samplers]{};
    unsigned refl_base_sampler_count = material.sampler_count;
    unsigned refl_sampler_count = material.sampler_count;
    const bool refl_has_2d_albedo = reflection_table && (cube_refl_variant == 0u || cube_refl_variant == 3u);
    std::array<float, 4> refl_borders = fragment[7];
    if (reflection_table)
    {
        const SDL_GPUTextureSamplerBinding dummy_2d{dummy_table_texture, dummy_table_sampler};
        const SDL_GPUTextureSamplerBinding dummy_cube{dummy_ibl_cube, stage_env_sampler};
        if (cube_refl_variant != 0u)
        {
            refl_base_sampler_count = 3u;
            if (cube_refl_variant == 1u)
            {
                refl_bindings[0] = dummy_2d;
                refl_bindings[1] = bindings[0];
                refl_bindings[2] = dummy_cube;
                refl_borders = {0.f, fragment[7][0], 0.f, 0.f};
            }
            else if (cube_refl_variant == 2u)
            {
                refl_bindings[0] = dummy_2d;
                refl_bindings[1] = bindings[0];
                refl_bindings[2] = bindings[1];
                refl_borders = {0.f, fragment[7][0], fragment[7][1], 0.f};
            }
            else
            {
                refl_bindings[0] = bindings[0];
                refl_bindings[1] = bindings[1];
                refl_bindings[2] = dummy_cube;
                refl_borders = {0.f, fragment[7][1], 0.f, 0.f};
            }
        }
        else
        {
            refl_base_sampler_count = material.masked_texture ? 4u : 3u;
            for (unsigned bi = 0; bi < refl_base_sampler_count && bi < 4u; ++bi)
                refl_bindings[bi] = bindings[bi];
        }
        refl_bindings[refl_base_sampler_count + 0u] = (refl_has_2d_albedo && hd_pbr.normal)
            ? SDL_GPUTextureSamplerBinding{hd_pbr.normal, bindings[0].sampler}
            : dummy_2d;
        refl_bindings[refl_base_sampler_count + 1u] = (refl_has_2d_albedo && hd_pbr.orm)
            ? SDL_GPUTextureSamplerBinding{hd_pbr.orm, bindings[0].sampler}
            : dummy_2d;
        refl_bindings[refl_base_sampler_count + 2u] = stage_env_cube_binding(color_target);
        refl_sampler_count = refl_base_sampler_count + reflection_extra_samplers;
    }
    else
    {
        for (unsigned bi = 0; bi < material.sampler_count && bi < 4u; ++bi)
            refl_bindings[bi] = bindings[bi];
    }
    if (indexed_polygon) prepare_polygon_indices();
    if (!skip_guest_gpu && !mesh_pass)
    {
        if (additive_hud) remember_hud_background(command, color.texture, hud_bounds);
        SDL_GPUColorTargetInfo targets[4]{};
        targets[0] = color;
        unsigned num_targets = 1;
        if (capture_baseline)
        {
            if (secondary_target)
            {
                targets[num_targets].texture = secondary_target;
                targets[num_targets].load_op = clear_secondary ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                targets[num_targets].clear_color.a = -1.f;
                targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                ++num_targets;
            }
            if (velocity_target)
            {
                targets[num_targets].texture = velocity_target;
                targets[num_targets].load_op = clear_velocity ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                targets[num_targets].clear_color = {0, 0, 0, 0};
                targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                ++num_targets;
            }
        }
        else
        {
            if (velocity_target)
            {
                targets[num_targets].texture = velocity_target;
                targets[num_targets].load_op = clear_velocity ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                targets[num_targets].clear_color = {0, 0, 0, 0};
                targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                ++num_targets;
            }
            if (secondary_target)
            {
                targets[num_targets].texture = secondary_target;
                targets[num_targets].load_op = clear_secondary ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                targets[num_targets].clear_color = {0, 0, 0, 0};
                targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                ++num_targets;
            }
            if (ssr_target)
            {
                targets[num_targets].texture = ssr_target;
                targets[num_targets].load_op = clear_ssr_surface ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
                targets[num_targets].clear_color = {0, 0, 0, 0};
                targets[num_targets].store_op = SDL_GPU_STOREOP_STORE;
                ++num_targets;
            }
        }
        mesh_pass = SDL_BeginGPURenderPass(command, targets, num_targets, depth_target ? &depth : nullptr);
        if (!mesh_pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        if (count_visibility && begin_occlusion)
        {
            if (available_visibility_buffers.empty())
            {
                SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, sizeof(uint64_t)};
                active_query = SDL_CreateGPUTransferBuffer(device, &info);
                if (!active_query) throw std::runtime_error(SDL_GetError());
            }
            else
            {
                active_query = available_visibility_buffers.back();
                available_visibility_buffers.pop_back();
            }
            if (!begin_occlusion(command))
            {
                SDL_ReleaseGPUTransferBuffer(device, active_query);
                active_query = nullptr;
                throw std::runtime_error(SDL_GetError());
            }
        }
        limit_hud = additive_hud;
        mesh_color = color.texture;
        mesh_depth = depth.texture;
        mesh_baseline = secondary_target;
        last_gpu_pass = preview ? "preview_cube_face" : (full_3d ? "draw_3d_scene" : "draw_2d");
        mesh_velocity = velocity_target;
        mesh_ssr_surface = ssr_target;
    }
    // Identical cached bytes can also be drawn with a different vertex stride.
    auto* const vb_buffer = static_expanded_entry ? static_expanded_vb : static_vb ? static_packed_vb : mesh_buffer;
    const uint32_t range_offset = static_vb ? 0u : reuse_strip ? vertex_offset % vertex_stride : 0;
    const uint32_t range_first = static_expanded_entry ? static_expanded_entry->vb_first_vertex : static_vb ? direct->static_vb_first : vertex_offset / vertex_stride;
    const bool same_binding = mesh_pipeline && mesh_vertex_binding == vb_buffer && mesh_binding_offset == range_offset;
    std::vector<uint32_t> group_reference;
    std::array<SDL_GPUTextureSamplerBinding, 15> reference_textures;
    std::vector<uint32_t> reference_slots;
    unsigned reference_texture_count = 0;
    const auto command_words = any_indexed_strip || indexed_polygon ? indexed_words : plain_words;
    uint32_t group_reference_offset = 0;
    auto lighting_alias = share_vertex_uniform;
    const auto draw = [&](SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, SDL_Rect bounds, SDL_Rect scissor,
                          bool reference = false, bool use_range = false, SDL_GPUGraphicsPipeline* override_pipeline = nullptr, bool replay_group = false, bool indirect = false) {
        const bool replay_table = replay_group && indirect && reference_texture_count;
        // Recorded colour is produced by replay, including materialized surface
        // reads. Keep the same vertex transform, depth and culling for flare
        // queries. Only opaque early-Z pipelines can omit fragment shading.
        const bool guest_depth = record_interp && interp.enabled && course_scene && pass == mesh_pass &&
            use_range && !feedback && before.empty() && (texture_table || reflection_table);
        const auto pipeline = override_pipeline ? override_pipeline : reference ? pipeline_for(false, false, true) :
            guest_depth ? pipeline_for(packed_normal, false, false, false, texture_table, reflection_table,
                                       false, false, false, false, false, true) :
            (texture_table || reflection_table) && pass != mesh_pass && !replay_table ? pipeline_for(packed_normal) : get_textured_pipeline();
        const bool table = texture_table && pass == mesh_pass && (!override_pipeline || (!capture_baseline && (capture_pbr_spec || capture_velocity))) && !reference;
        const bool refl_table = reflection_table && pass == mesh_pass && (!override_pipeline || (!capture_baseline && (capture_pbr_spec || capture_velocity))) && !reference;
        const bool uses_draw_table = table || refl_table;
        const bool reuse = use_range && same_binding;
        const uint32_t first_vertex = use_range ? range_first : 0;
        const SDL_GPUBufferBinding binding{vb_buffer, use_range ? range_offset :
            vertex_offset + (reference ? uint32_t(upload_count * vertex_stride) : 0)};
        const bool indexed = indexed_polygon || (any_indexed_strip && !reference);
        const bool shared_pass = pass == mesh_pass;
        const bool rebind = !shared_pass || mesh_pipeline != pipeline;
        const auto constant = [](SDL_GPUBlendFactor factor) {
            return factor == SDL_GPU_BLENDFACTOR_CONSTANT_COLOR || factor == SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR;
        };
        const bool blend_constants = blend.enable_blend && (constant(blend.src_color_blendfactor) || constant(blend.dst_color_blendfactor));
        const bool blend_changed = blend_constants && (!shared_pass || mesh_blend_alpha != blend_constant_alpha);
        const bool table_mix = table && material.texture_mix;
        const bool has_hd_normal = ((table && !material.diffuse) || refl_has_2d_albedo) && hd_pbr.normal != nullptr;
        const bool has_hd_orm = ((table && !material.diffuse) || refl_has_2d_albedo) && hd_pbr.orm != nullptr;
        const SDL_GPUTextureSamplerBinding hd_normal_binding{hd_pbr.normal, bindings[0].sampler};
        const SDL_GPUTextureSamplerBinding hd_orm_binding{hd_pbr.orm, bindings[0].sampler};
        const auto match_pair = [](const auto& a, const auto& b) { return a.texture == b.texture && a.sampler == b.sampler; };
        unsigned slot = 0, slot1 = 0, slot_normal = 0, slot_orm = 0;
        bool table_full = false;
        if (table && !material.diffuse)
        {
            unsigned need = 0;
            const auto check_binding = [&](const SDL_GPUTextureSamplerBinding& b, const SDL_GPUTextureSamplerBinding* added, unsigned added_count) -> unsigned {
                for (unsigned i = 0; i < group_texture_count; ++i)
                    if (match_pair(group_textures[i], b)) return i;
                for (unsigned i = 0; i < added_count; ++i)
                    if (match_pair(added[i], b)) return group_texture_count + i;
                return group_texture_count + added_count;
            };
            SDL_GPUTextureSamplerBinding pending[4]{};
            slot = check_binding(bindings[0], pending, need);
            if (slot == group_texture_count + need) pending[need++] = bindings[0];
            if (table_mix)
            {
                slot1 = check_binding(bindings[1], pending, need);
                if (slot1 == group_texture_count + need) pending[need++] = bindings[1];
            }
            if (has_hd_normal)
            {
                slot_normal = check_binding(hd_normal_binding, pending, need);
                if (slot_normal == group_texture_count + need) pending[need++] = hd_normal_binding;
            }
            if (has_hd_orm)
            {
                slot_orm = check_binding(hd_orm_binding, pending, need);
                if (slot_orm == group_texture_count + need) pending[need++] = hd_orm_binding;
            }
            table_full = (group_texture_count + need > group_textures.size());
        }
        const auto* active_samplers = refl_table ? refl_bindings : bindings;
        const unsigned active_sampler_count = refl_table ? refl_sampler_count : material.sampler_count;
        const bool sampler_change = table ? (!material.diffuse && table_full) : !material.diffuse && (!shared_pass || !mesh_pipeline || group_texture_count || mesh_sampler_count != active_sampler_count ||
            !std::equal(active_samplers, active_samplers + active_sampler_count, mesh_samplers.begin(),
                        [](const auto& a, const auto& b) { return a.texture == b.texture && a.sampler == b.sampler; }));
        // SDL viewport and scissor remain active across pipeline binds in the same pass.
        const bool first_draw = !shared_pass || !mesh_pipeline;
        const bool new_bounds = first_draw || !SDL_RectsEqual(&bounds, &mesh_bounds);
        const bool new_scissor = first_draw || !SDL_RectsEqual(&scissor, &mesh_scissor);
        const auto changed = [&](uint8_t* cached, size_t& cached_size, const void* bytes, size_t length) {
            if (!shared_pass) return true;
            if (mesh_pipeline && cached_size == length && !std::memcmp(bytes, cached, length)) return false;
            std::memcpy(cached, bytes, length);
            cached_size = length;
            return true;
        };
        const auto vertex_bytes = offsetof(DrawConstants, lights) + active_lights * sizeof(ShaderLight);
        const bool table_uniforms = uses_draw_table && !check_geometry;
        const bool fragment_changed = table_uniforms ? false : changed(mesh_fragment_constants.data(), mesh_fragment_constants_size, fragment, sizeof(fragment));
        // SDL uniform slots persist across pipeline changes in this command buffer.
        // A fresh render pass has no mesh_pipeline and always binds its own data.
        const bool vertex_changed = table_uniforms ? false : changed(mesh_vertex_constants.data(), mesh_vertex_constants_size, &constants, vertex_bytes);
        const bool same_bindings = reuse && shared_pass && !rebind && !blend_changed && !sampler_change && !new_bounds && !new_scissor;
        const bool same_state = same_bindings && !vertex_changed && !fragment_changed;
        const auto index_buffer = static_ib_draw ? static_ib : indexed_strip ? strip_index_buffer : polygon_indices;
        const bool can_cull_batch = shared_pass && uses_draw_table && !check_geometry && !replay_group &&
            !blend.enable_blend && draw_depth.enable_depth_test && draw_depth.enable_depth_write &&
            !count_visibility && !(resolved_pipeline_key[4] & (1u << 16)) && !linear_w_course_bias &&
            !vs_const_depth_bias && !showroom_floor_pass;
        const uint32_t batch_bucket = (resolved_pipeline_key[4] & 4u) ? (resolved_pipeline_key[4] & 3u) : 3u;
        auto key_no_cull = resolved_pipeline_key;
        key_no_cull[4] &= ~7u;
        const bool joins_cull_batch = cull_batch_active && can_cull_batch &&
            cull_batch_is_table == table && cull_batch_indexed == indexed &&
            key_no_cull == cull_batch_key && reuse && !blend_changed && !sampler_change &&
            !new_bounds && !new_scissor && (!indexed || mesh_index_binding == index_buffer);
        if (profile_end_ms && same_bindings && !same_state && argument_count != group_start &&
            group_indexed == indexed && (!indexed || mesh_index_binding == index_buffer))
            ++profile_uniform_group_breaks;
        if (shared_pass && !joins_cull_batch && (cull_batch_active || !same_state || group_indexed != indexed || (indexed && mesh_index_binding != index_buffer)))
        {
            if (profile_end_ms && (argument_count != group_start || cull_batch_active))
            {
                const bool index_change = group_indexed != indexed || (indexed && mesh_index_binding != index_buffer);
                const unsigned changes = unsigned(!reuse) | (unsigned(rebind) << 1) | (unsigned(sampler_change) << 2) |
                    (unsigned(blend_changed) << 3) | (unsigned(new_bounds || new_scissor) << 4) |
                    (unsigned(vertex_changed) << 5) | (unsigned(fragment_changed) << 6) | (unsigned(index_change) << 7);
                ++profile_group_state_changes[changes];
                if (rebind && mesh_pipeline)
                {
                    const uint32_t d0 = resolved_pipeline_key[0] ^ mesh_pipeline_key[0];
                    const uint32_t d1 = resolved_pipeline_key[1] ^ mesh_pipeline_key[1];
                    const uint32_t d2 = resolved_pipeline_key[2] ^ mesh_pipeline_key[2];
                    const uint32_t d4 = resolved_pipeline_key[4] ^ mesh_pipeline_key[4];
                    const uint32_t d5 = (resolved_pipeline_key[5] ^ mesh_pipeline_key[5]) | (resolved_pipeline_key[6] ^ mesh_pipeline_key[6]);
                    if (d0 & 0x1fu) ++profile_pipeline_break_bits[0];
                    if (d0 & (1u << 5)) ++profile_pipeline_break_bits[1];
                    if (d0 & (0x7fu << 8)) ++profile_pipeline_break_bits[2];
                    if (d0 & (1u << 15)) ++profile_pipeline_break_bits[3];
                    if (d1) ++profile_pipeline_break_bits[4];
                    if (d2 & ~2u) ++profile_pipeline_break_bits[5];
                    if (d2 & 2u) ++profile_pipeline_break_bits[6];
                    if (d4 & 0xffffu) ++profile_pipeline_break_bits[7];
                    if ((d4 & (1u << 16)) || d5) ++profile_pipeline_break_bits[8];
                    if (d4 & ((3u << 18) | (3u << 24))) ++profile_pipeline_break_bits[9];
                    if (d4 & (1u << 21)) ++profile_pipeline_break_bits[10];
                    if (d4 & (1u << 23)) ++profile_pipeline_break_bits[11];
                    if (!uses_draw_table)
                    {
                        std::string tag = material.shader_name;
                        if (preview) tag += ":prev";
                        if (points) tag += ":pts";
                        if (projected_texture) tag += ":proj";
                        if (planar_base) tag += ":planar";
                        ++profile_nontable_shaders[tag];
                    }
                }
                else if (vertex_changed && !uses_draw_table)
                {
                    std::string tag = std::string(material.shader_name) + ":uni";
                    if (points) tag += ":pts";
                    if (projected_texture) tag += ":proj";
                    ++profile_nontable_shaders[tag];
                }
                if (changes == 4 && !table)
                {
                    unsigned resources = (mesh_sampler_count != material.sampler_count) ? 4u : 0u;
                    for (unsigned i = 0; i < (std::min)(unsigned(mesh_sampler_count), unsigned(material.sampler_count)); ++i)
                    {
                        if (bindings[i].texture != mesh_samplers[i].texture) resources |= 1;
                        if (bindings[i].sampler != mesh_samplers[i].sampler) resources |= 2;
                    }
                    ++profile_sampler_group_changes[resources];
                }
            }
            flush_mesh_group();
        }
        const bool rebind_now = !joins_cull_batch && (!shared_pass || mesh_pipeline != pipeline);
        uint32_t draw_instance = slot;
        if (uses_draw_table)
        {
            if (table)
            {
                if (material.diffuse)
                {
                    slot = slot1 = slot_normal = slot_orm = 0;
                    if (!group_texture_count) group_textures[group_texture_count++] = {dummy_table_texture, dummy_table_sampler};
                }
                else
                {
                    const auto alloc_table_slot = [&](const SDL_GPUTextureSamplerBinding& b) -> unsigned {
                        unsigned idx = 0;
                        while (idx < group_texture_count && !match_pair(group_textures[idx], b)) ++idx;
                        if (idx == group_texture_count) group_textures[group_texture_count++] = b;
                        return idx;
                    };
                    slot = alloc_table_slot(bindings[0]);
                    if (table_mix) slot1 = alloc_table_slot(bindings[1]);
                    if (has_hd_normal) slot_normal = alloc_table_slot(hd_normal_binding);
                    if (has_hd_orm) slot_orm = alloc_table_slot(hd_orm_binding);
                }
            }
            if (!shared_pass || !mesh_texture_slots_bound)
            {
                const SDL_GPUBufferBinding selector{texture_slots, 0};
                SDL_BindGPUVertexBuffers(pass, 1, &selector, 1);
                if (shared_pass) mesh_texture_slots_bound = true;
            }
            if (draw_table_cycle_pending)
            {
                if (!draw_table_upload) draw_table_mapped = static_cast<DrawTableEntry*>(map_mapped_draw(device, draw_table_buffer, true));
                draw_table_cycle_pending = false;
                if (shared_pass) mesh_draw_table_mode = 0;
            }
            else if (!draw_table_upload && !draw_table_mapped)
            {
                draw_table_mapped = static_cast<DrawTableEntry*>(map_mapped_draw(device, draw_table_buffer, false));
            }
            if (draw_lights_cycle_pending)
            {
                if (!draw_lights_upload) draw_lights_mapped = map_mapped_draw(device, draw_lights_buffer, true);
                draw_lights_cycle_pending = false;
                if (shared_pass) mesh_draw_table_mode = 0;
            }
            else if (!draw_lights_upload && !draw_lights_mapped)
            {
                draw_lights_mapped = map_mapped_draw(device, draw_lights_buffer, false);
            }
            const unsigned want_mode = 1u;
            if (!shared_pass || mesh_draw_table_mode != want_mode)
            {
                ensure_stage_ibl_resources();
                SDL_GPUBuffer* storage_buffers[3]{draw_table_buffer, draw_lights_buffer, stage_ibl_buffer};
                if (!shared_pass || mesh_draw_table_mode == 0)
                    SDL_BindGPUVertexStorageBuffers(pass, 0, storage_buffers, 2);
                SDL_BindGPUFragmentStorageBuffers(pass, 0, storage_buffers, 3u);
                if (shared_pass) mesh_draw_table_mode = want_mode;
            }
            uint32_t light_offset = 0;
            if (active_lights)
            {
                if (draw_lights_last_revision == shader_lights_revision)
                {
                    light_offset = draw_lights_last_offset;
                }
                else
                {
                    light_offset = draw_lights_base + draw_lights_count;
                    ShaderLight* dst_lights = draw_lights_mapped ? (static_cast<ShaderLight*>(draw_lights_mapped) + light_offset) : (draw_lights_cpu.data() + draw_lights_count);
                    std::memcpy(dst_lights, shader_lights.data(), active_lights * sizeof(ShaderLight));
                    draw_lights_count += active_lights;
                    draw_lights_last_revision = shader_lights_revision;
                    draw_lights_last_offset = light_offset;
                }
            }
            auto& entry = draw_table_mapped ? staged_draw_entry : draw_table_cpu[draw_table_count];
            entry.size_scale = constants.size_scale;
            entry.bias = {constants.bias[0], constants.bias[1], constants.origin[0], constants.origin[1]};
            if (fixed || preview || projected_texture)
            {
                entry.composite = (fixed && direct_table) ? draw_composite : constants.composite;
                entry.viewport_offset = direct_table ? viewport_offset : constants.offset;
            }
            entry.fixed_transform = constants.fixed_transform;
            if ((fixed && lighting) || radial_fog || refl_table || projected_texture)
                entry.model = direct_table ? model_view[0] : constants.model;
            else if (unlit_pbr && table)
                entry.model = model_view[0];
            if ((fixed && lighting) || refl_table)
                entry.inverse_model = direct_table ? inverse_model_view[0] : constants.inverse;
            else if (unlit_pbr && table)
                entry.inverse_model = inverse_transpose_3x3_nv2a_draw(model_view[0]);
            if (projected_texture)
            {
                std::memcpy(&entry.inverse_model[0], constants.projected.inputs.data(), 48);
                std::memcpy(&entry.inverse_model[12], constants.bias.data(), 16);
                std::memcpy(&entry.texmat0[0], constants.projected.uv.data(), 32);
            }
            if (fixed && lighting)
            {
                if (direct_table)
                {
                    entry.material = material_emission_alpha;
                    entry.scene_ambient = {scene_ambient[0], scene_ambient[1], scene_ambient[2], 0.f};
                    entry.eye_position = eye_position;
                    entry.specular_power = {specular_parameters[0], specular_parameters[1], specular_parameters[2], 0.f};
                }
                else
                {
                    entry.material = constants.material;
                    entry.scene_ambient = constants.ambient;
                    entry.eye_position = constants.eye;
                    entry.specular_power = constants.power;
                }
                entry.pbr = unlit_pbr ? unlit_pbr_params : constants.pbr;
            }
            else if (unlit_pbr && table)
            {
                entry.pbr = unlit_pbr_params;
                entry.eye_position = unlit_sun_dir;
                entry.scene_ambient = unlit_sun_radiance;
            }
            if ((transform_uv || refl_table) && !projected_texture)
                entry.texmat0 = direct_table ? unit.matrix : constants.texmat[0];
            if (table_mix)
            {
                std::memcpy(&entry.texmat1[0], &constants.texmat[1][0], 32);
                std::memcpy(&entry.texmat1[8], &constants.texmat[1][12], 16);
            }
            else if (refl_table)
            {
                std::memcpy(&entry.texmat1[0], &constants.texmat[1][0], 48);
            }
            entry.fog = constants.fog;
            if (packed_normal)
            {
                entry.current_color = constants.stream.color;
                entry.current_secondary = constants.stream.secondary;
                entry.current_uv = constants.stream.uv;
                entry.current_tap = constants.stream.tap;
            }
            entry.array_enabled = constants.stream.enabled;
            entry.uv_transform = constants.uv_transform;
            if (linear_w_course_bias) entry.uv_transform[3] = linear_w_bias_meters;
            else if (vs_const_depth_bias) entry.uv_transform[3] = draw_raster.depth_bias_constant_factor;
            entry.lighting_options = constants.lighting_options;
            entry.lighting_options[0] |= linear_w_bias_flag;
            const int pbr_comb = int(fragment[0][3]);
            const bool unlit_pbr_combiner = refl_table
                ? (cube_refl_variant == 0u && int(fragment[9][2]) == 5)
                : (!material.diffuse && (table_mix ? (pbr_comb == 24) : (pbr_comb == 1 || pbr_comb == 11 || pbr_comb == 21)));
            if (pbr_lit_flags && !unlit_pbr_combiner && (refl_table || table))
            {
                entry.lighting_options[0] |= pbr_lit_flags;
                if ((color_material & 0x0fu) == 0u &&
                    (material_emissive_rgb[0] > 0.f || material_emissive_rgb[1] > 0.f || material_emissive_rgb[2] > 0.f))
                {
                    for (unsigned c = 0; c < 3; ++c)
                    {
                        entry.material[c] = material_emissive_rgb[c];
                        entry.scene_ambient[c] = (std::max)(0.f, entry.scene_ambient[c] - material_emissive_rgb[c]);
                    }
                }
            }
            else if (use_per_pixel_lighting && fixed && lighting && !count_visibility && !check_geometry && (refl_table || table))
                entry.lighting_options[0] |= 8u;
            if (unlit_pbr && table)
                entry.lighting_options[0] |= unlit_pbr_flags;
            entry.alpha_test = fragment[0];
            entry.dot_factor = fragment[1];
            entry.fog_color = fragment[5];
            uint32_t cull_op = 0;
            if (!points && draw_raster.cull_mode != SDL_GPU_CULLMODE_NONE)
            {
                const bool keep_ccw = (draw_raster.cull_mode == SDL_GPU_CULLMODE_BACK) ==
                                      (draw_raster.front_face == SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE);
                cull_op = keep_ccw ? 1u : 2u;
            }
            const uint32_t mode = (refl_table ? 3u : material.diffuse ? 1u : table_mix ? 2u : 0u) |
                (fragment[8][3] != 0.f ? 0x100u : 0u) | (fragment[9][3] != 0.f ? 0x200u : 0u) |
                (refl_table ? (cube_refl_variant << 12) : 0u);
            const uint32_t packed_slots = slot | (slot1 << 4) |
                (has_hd_normal ? ((slot_normal << 8) | (1u << 16)) : 0u) |
                (has_hd_orm ? ((slot_orm << 12) | (1u << 17)) : 0u);
            entry.draw_meta = {packed_slots, light_offset, cull_op, mode};
            entry.prev_uv_row0 = constants.prev_uv_row0;
            entry.prev_uv_row1 = constants.prev_uv_row1;
            entry.prev_w_row = constants.prev_w_row;
            entry.motion_jitter = constants.motion_jitter;
            if (draw_table_mapped)
            {
                std::memcpy(&draw_table_mapped[draw_table_base + draw_table_count], &staged_draw_entry, sizeof(DrawTableEntry));
                if (check_geometry) draw_table_cpu[draw_table_count].draw_meta = staged_draw_entry.draw_meta;
            }
            draw_instance = draw_table_base + draw_table_count++;
            if (refl_table)
            {
                if (draw_table_mapped)
                {
                    auto& extra = draw_table_mapped[draw_table_base + draw_table_count];
                    std::memcpy(extra.size_scale.data(), &constants.texmat[1][12], 16);
                    std::memcpy(extra.bias.data(), &constants.texmat[2][0], 16);
                    std::memcpy(&extra.composite[0], &constants.texmat[2][4], 48);
                    std::memcpy(&extra.composite[12], &constants.texmat[3][0], 16);
                    std::memcpy(extra.viewport_offset.data(), &constants.texmat[3][4], 16);
                    std::memcpy(extra.fixed_transform.data(), &constants.texmat[3][8], 16);
                    std::memcpy(&extra.model[0], &constants.texmat[3][12], 16);
                    std::memcpy(&extra.model[4], refl_borders.data(), 16);
                    std::memcpy(&extra.model[8], fragment[8].data(), 16);
                    std::memcpy(&extra.model[12], fragment[9].data(), 16);
                    const std::array<uint32_t, 4> refl_arr{uint32_t(constants.reflect_options[0]), uint32_t(constants.reflect_options[1]),
                                                           uint32_t(constants.reflect_options[2]), uint32_t(constants.reflect_options[3])};
                    std::memcpy(extra.array_enabled.data(), refl_arr.data(), 16);
                }
                else
                {
                    auto& extra = draw_table_cpu[draw_table_count];
                    std::memcpy(extra.size_scale.data(), &constants.texmat[1][12], 16);
                    std::memcpy(extra.bias.data(), &constants.texmat[2][0], 16);
                    std::memcpy(&extra.composite[0], &constants.texmat[2][4], 48);
                    std::memcpy(&extra.composite[12], &constants.texmat[3][0], 16);
                    std::memcpy(extra.viewport_offset.data(), &constants.texmat[3][4], 16);
                    std::memcpy(extra.fixed_transform.data(), &constants.texmat[3][8], 16);
                    std::memcpy(&extra.model[0], &constants.texmat[3][12], 16);
                    std::memcpy(&extra.model[4], refl_borders.data(), 16);
                    std::memcpy(&extra.model[8], fragment[8].data(), 16);
                    std::memcpy(&extra.model[12], fragment[9].data(), 16);
                    extra.array_enabled = {uint32_t(constants.reflect_options[0]), uint32_t(constants.reflect_options[1]),
                                           uint32_t(constants.reflect_options[2]), uint32_t(constants.reflect_options[3])};
                }
                ++draw_table_count;
            }
        }
        else if (shared_pass) mesh_draw_table_mode = 0;
        if (rebind_now) SDL_BindGPUGraphicsPipeline(pass, pipeline);
        if (blend_changed)
        {
            SDL_SetGPUBlendConstants(pass, {blend_constant_alpha, blend_constant_alpha, blend_constant_alpha, blend_constant_alpha});
            if (shared_pass) mesh_blend_alpha = blend_constant_alpha;
        }
        if (sampler_change && !table)
        {
            SDL_BindGPUFragmentSamplers(pass, 0, active_samplers, active_sampler_count);
            if (shared_pass)
            {
                std::copy_n(active_samplers, active_sampler_count, mesh_samplers.begin());
                mesh_sampler_count = active_sampler_count;
            }
        }
        if (new_bounds)
        {
            const SDL_GPUViewport viewport{float(bounds.x), float(bounds.y), float(bounds.w), float(bounds.h), 0, 1};
            SDL_SetGPUViewport(pass, &viewport);
        }
        if (new_scissor) SDL_SetGPUScissor(pass, &scissor);
        if (!uses_draw_table && !replay_table)
        {
            if (fragment_changed)
                SDL_PushGPUFragmentUniformData(cmd, 0, fragment, sizeof(fragment));
            if (vertex_changed) SDL_PushGPUVertexUniformData(cmd, 0, &constants, Uint32(vertex_bytes));
            if (shared_pass && vertex_changed) mesh_lighting_constants_current = false;
            if (track_lighting && (!shared_pass || !mesh_lighting_constants_current))
            {
                if (lighting_alias && lighting_alias(cmd, 0, 1))
                {
                    if (profile_end_ms) profile_shared_lighting_bytes += vertex_bytes;
                }
                else SDL_PushGPUFragmentUniformData(cmd, 1, &constants, Uint32(vertex_bytes));
                if (shared_pass) mesh_lighting_constants_current = true;
            }
            else if (profile_end_ms && track_lighting && rebind_now) ++profile_lighting_uniform_reuses;
            if (profile_end_ms && shared_pass && rebind_now && !vertex_changed) ++profile_vertex_uniform_reuses;
        }
        if (profile_end_ms && shared_pass && rebind_now && !material.diffuse && !sampler_change) ++profile_sampler_binding_reuses;
        if (!reuse || !shared_pass) SDL_BindGPUVertexBuffers(pass, 0, &binding, 1);
        if (shared_pass && !joins_cull_batch)
        {
            mesh_pipeline = pipeline;
            mesh_pipeline_key = resolved_pipeline_key;
            mesh_vertex_binding = binding.buffer;
            mesh_bounds = bounds;
            mesh_scissor = scissor;
            if (reuse && profile_end_ms) ++profile_vertex_binding_reuses;
            mesh_binding_offset = binding.offset;
            group_indexed = indexed;
        }
        if (indexed)
        {
            const SDL_GPUBufferBinding index_binding{index_buffer, 0};
            if (!shared_pass || mesh_index_binding != index_binding.buffer)
            {
                SDL_BindGPUIndexBuffer(pass, &index_binding, SDL_GPU_INDEXELEMENTSIZE_16BIT);
                if (shared_pass) mesh_index_binding = index_binding.buffer;
            }
            if (shared_pass && profile_end_ms)
            {
                if (any_indexed_strip) ++profile_gpu_strips;
                else ++profile_indexed_polygons;
            }
        }
        const auto start_index = (static_expanded_entry && static_expanded_entry->indexed) ? static_expanded_entry->ib_first_index : static_ib_draw ? direct->static_ib_first : indexed_strip ? strip_first_index : primitive == 8 ? 0u : fan_index_offset;
        if (shared_pass)
        {
            if (joins_cull_batch || (can_cull_batch && argument_count == group_start))
            {
                if (!cull_batch_active)
                {
                    cull_batch_active = true;
                    cull_batch_indexed = indexed;
                    cull_batch_is_table = table;
                    cull_batch_key = key_no_cull;
                    cull_batch_pipelines = {};
                }
                cull_batch_pipelines[batch_bucket] = pipeline;
                auto& dst_vec = cull_batch_cmds[batch_bucket];
                const size_t pos = dst_vec.size();
                if (indexed)
                {
                    const SDL_GPUIndexedIndirectDrawCommand cmd_args{uint32_t(count), 1, start_index, Sint32(first_vertex), draw_instance};
                    dst_vec.resize(pos + indexed_words);
                    std::memcpy(dst_vec.data() + pos, &cmd_args, sizeof(cmd_args));
                }
                else
                {
                    const SDL_GPUIndirectDrawCommand cmd_args{uint32_t(count), 1, first_vertex, draw_instance};
                    dst_vec.resize(pos + plain_words);
                    std::memcpy(dst_vec.data() + pos, &cmd_args, sizeof(cmd_args));
                }
            }
            else
            {
                const auto append = [&](const auto& args) {
                    std::memcpy(&draw_arguments[argument_count], &args, sizeof(args));
                    argument_count += sizeof(args) / sizeof(uint32_t);
                };
                if (indexed) append(SDL_GPUIndexedIndirectDrawCommand{uint32_t(count), 1, start_index, Sint32(first_vertex), draw_instance});
                else append(SDL_GPUIndirectDrawCommand{uint32_t(count), 1, first_vertex, draw_instance});
            }
        }
        else if (replay_group && indirect)
        {
            if (replay_table)
            {
                ensure_stage_ibl_resources();
                const SDL_GPUBufferBinding selector{texture_slots, 0};
                SDL_BindGPUVertexBuffers(pass, 1, &selector, 1);
                // Bind zeroed StageIbl during indirect-vs-explicit parity replay so the table
                // shader matches the non-table reference shader bit-for-bit.
                SDL_GPUBuffer* storage_buffers[3]{draw_table_buffer, draw_lights_buffer, stage_ibl_zero_buffer};
                SDL_BindGPUVertexStorageBuffers(pass, 0, storage_buffers, 2);
                SDL_BindGPUFragmentStorageBuffers(pass, 0, storage_buffers, 3);
                std::array<SDL_GPUTextureSamplerBinding, 16> replay_samplers{};
                std::copy_n(reference_textures.begin(), reference_textures.size(), replay_samplers.begin());
                replay_samplers[15] = {dummy_ibl_cube, stage_env_sampler};
                SDL_BindGPUFragmentSamplers(pass, 0, replay_samplers.data(), Uint32(replay_samplers.size()));
            }
            const auto draws = uint32_t(group_reference.size() / command_words);
            if (indexed) SDL_DrawGPUIndexedPrimitivesIndirect(pass, argument_buffer, group_reference_offset, draws);
            else SDL_DrawGPUPrimitivesIndirect(pass, argument_buffer, group_reference_offset, draws);
        }
        else if (replay_group)
        {
            for (size_t i = 0, draw_idx = 0; i < group_reference.size(); i += command_words, ++draw_idx)
            {
                const auto* args = group_reference.data() + i;
                if (reference_texture_count)
                    SDL_BindGPUFragmentSamplers(pass, 0, &reference_textures.at(reference_slots.at(draw_idx)), 1);
                const auto first = indexed ? args[3] : args[2];
                const uint32_t explicit_stride = static_vb ? uint32_t(sizeof(StaticVertex)) : vertex_stride;
                const SDL_GPUBufferBinding explicit_binding{vb_buffer, range_offset + first * explicit_stride};
                SDL_BindGPUVertexBuffers(pass, 0, &explicit_binding, 1);
                if (indexed) SDL_DrawGPUIndexedPrimitives(pass, args[0], 1, args[2], 0, 0);
                else SDL_DrawGPUPrimitives(pass, args[0], 1, 0, 0);
            }
        }
        else if (indexed) SDL_DrawGPUIndexedPrimitives(pass, uint32_t(count), 1, start_index, Sint32(first_vertex), 0);
        else SDL_DrawGPUPrimitives(pass, uint32_t(count), 1, first_vertex, 0);
    };
    const auto guest_scissor = clip;
    SDL_Rect bounds = scale_rect(surface_clip);
    if (mirror_active)
    {
        mirror_drew = true;
        bounds = {0, 0, int(mirror_width), int(mirror_height)};
        clip = {(clip.x - mirror_view.x) * int(mirror_scale), (clip.y - mirror_view.y) * int(mirror_scale),
                clip.w * int(mirror_scale), clip.h * int(mirror_scale)};
    }
    else clip = scale_rect(clip);
    uint32_t interp_recorded_draw_index = UINT32_MAX;
    if (record_interp)
    {
        auto& rec = *interp.current;
        interp_recorded_draw_index = uint32_t(rec.draws.size());
        auto& op = rec.draws.emplace_back();
        op.color_target = color_target;
        op.depth_target = depth_target;
        op.color_format = color_format;
        op.is_mirror = mirror_active;
        op.capture_baseline = capture_baseline;
        op.capture_pbr_spec = attach_pbr_spec;
        op.capture_velocity = capture_velocity;
        op.capture_ssr_surface = attach_ssr_surface;
        op.additive_hud = additive_hud;
        op.hud_bounds = hud_bounds;
        op.feedback_copy = need_feedback_copy;
        op.feedback_width = snapshot.width;
        op.feedback_height = snapshot.height;
        op.feedback_source = feedback ? color_target : nullptr;
        op.target_scale = scale;

        auto* const replay_override =
            capture_baseline ? pipeline_for(packed_normal, false, false, true, false, false, false, capture_velocity) :
            capture_velocity ? pipeline_for(packed_normal, false, false, false, texture_table, reflection_table, attach_pbr_spec, true, attach_ssr_surface, write_pbr_spec, write_ssr_surface) : nullptr;
        op.pipeline = replay_override ? replay_override : get_textured_pipeline();
        op.bounds = bounds;
        op.scissor = clip;
        const auto constant_factor = [](SDL_GPUBlendFactor factor) {
            return factor == SDL_GPU_BLENDFACTOR_CONSTANT_COLOR || factor == SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR;
        };
        op.blend_constants = blend.enable_blend &&
            (constant_factor(blend.src_color_blendfactor) || constant_factor(blend.dst_color_blendfactor));
        op.blend_alpha = blend_constant_alpha;

        const bool rec_table = texture_table && (!replay_override || (!capture_baseline && (capture_pbr_spec || capture_velocity)));
        const bool rec_refl_table = reflection_table && (!replay_override || (!capture_baseline && (capture_pbr_spec || capture_velocity)));
        op.uses_draw_table = rec_table || rec_refl_table;
        op.refl_table = rec_refl_table;
        op.table_mix = rec_table && material.texture_mix;
        op.material_diffuse = material.diffuse;
        op.track_lighting = track_lighting;
        op.hd_normal = ((rec_table && !material.diffuse) || (rec_refl_table && refl_has_2d_albedo)) ? hd_pbr.normal : nullptr;
        op.hd_orm = ((rec_table && !material.diffuse) || (rec_refl_table && refl_has_2d_albedo)) ? hd_pbr.orm : nullptr;
        const auto* rec_samplers = rec_refl_table ? refl_bindings : bindings;
        const unsigned rec_sampler_count = rec_refl_table ? refl_base_sampler_count : material.sampler_count;
        op.sampler_count = uint8_t(rec_sampler_count);
        for (unsigned s = 0; s < rec_sampler_count && s < 4u; ++s)
        {
            op.samplers[s] = rec_samplers[s];
            if (s == 0 && feedback && !(rec_refl_table && (cube_refl_variant == 1u || cube_refl_variant == 2u)))
            {
                op.feedback_sampler_mask |= 1u;
                op.samplers[0].texture = interp_raw_tex0;
                if (interp_tex0_filtered)
                    op.filtered_sampler_mask |= 1u;
            }
            else if (s == 0 && interp_tex0_filtered && !(rec_refl_table && (cube_refl_variant == 1u || cube_refl_variant == 2u)))
            {
                op.filtered_sampler_mask |= 1u;
                op.samplers[0].texture = interp_raw_tex0;
            }
            else if (rec.recorded_filter_source && rec_samplers[s].texture == rec.recorded_filter_source &&
                     rec.recorded_filter_rev == texture_revisions[rec_samplers[s].texture])
            {
                op.filtered_sampler_mask |= uint8_t(1u << s);
            }
        }

        // Geometry capture: static meshes reference persistent GPU buffers directly (zero copy).
        op.vb_stride = static_vb ? (static_expanded_entry ? uint32_t(vertex_stride) : uint32_t(sizeof(StaticVertex))) : uint32_t(vertex_stride);
        if (static_vb)
        {
            op.static_vb = vb_buffer;
            op.vb_offset = range_offset;
            op.first_vertex = range_first;
            op.dynamic_vb = false;
        }
        else
        {
            op.dynamic_vb = true;
            op.vb_offset = recorded_vb_offset;
            op.first_vertex = 0;
        }

        op.indexed = indexed_polygon || any_indexed_strip;
        op.count = uint32_t(count);
        if (op.indexed)
        {
            if ((static_expanded_entry && static_expanded_entry->indexed) || static_ib_draw)
            {
                op.static_ib = static_ib;
                op.ib_offset = (static_expanded_entry && static_expanded_entry->indexed)
                    ? static_expanded_entry->ib_first_index : direct->static_ib_first;
                op.dynamic_ib = false;
            }
            else if (indexed_polygon)
            {
                op.static_ib = polygon_indices;
                op.ib_offset = primitive == 8 ? 0u : fan_index_offset;
                op.dynamic_ib = false;
            }
            else
            {
                op.dynamic_ib = true;
                op.ib_offset = uint32_t(rec.dynamic_ib.size());
                rec.dynamic_ib.insert(rec.dynamic_ib.end(), strip_indices.begin(), strip_indices.end());
            }
        }

        // Uniform capture.
        if (op.uses_draw_table)
        {
            op.light_count = active_lights;
            if (active_lights)
            {
                // Match the live draw table. A stable offset lets replay reuse
                // the transformed lights across consecutive material draws.
                if (rec.light_revision != shader_lights_revision)
                {
                    rec.light_revision = shader_lights_revision;
                    rec.light_offset = uint32_t(rec.lights.size());
                    rec.lights.resize(rec.lights.size() + active_lights);
                    static_assert(sizeof(XboxInterpShaderLight) == sizeof(ShaderLight));
                    std::memcpy(rec.lights.data() + rec.light_offset, shader_lights.data(), active_lights * sizeof(ShaderLight));
                }
                op.light_offset = rec.light_offset;
            }
            op.draw_entry_index = uint32_t(rec.draw_entries.size());
            auto& entry = rec.draw_entries.emplace_back();
            entry.size_scale = constants.size_scale;
            entry.bias = {constants.bias[0], constants.bias[1], constants.origin[0], constants.origin[1]};
            if (fixed || preview || projected_texture)
            {
                entry.composite = (fixed && direct_table) ? draw_composite : constants.composite;
                entry.viewport_offset = direct_table ? viewport_offset : constants.offset;
            }
            entry.fixed_transform = constants.fixed_transform;
            if ((fixed && lighting) || radial_fog || rec_refl_table || projected_texture)
                entry.model = direct_table ? model_view[0] : constants.model;
            else if (unlit_pbr && rec_table)
                entry.model = model_view[0];
            if ((fixed && lighting) || rec_refl_table)
                entry.inverse_model = direct_table ? inverse_model_view[0] : constants.inverse;
            else if (unlit_pbr && rec_table)
                entry.inverse_model = inverse_transpose_3x3_nv2a_draw(model_view[0]);
            if (projected_texture)
            {
                std::memcpy(&entry.inverse_model[0], constants.projected.inputs.data(), 48);
                std::memcpy(&entry.inverse_model[12], constants.bias.data(), 16);
                std::memcpy(&entry.texmat0[0], constants.projected.uv.data(), 32);
            }
            if (fixed && lighting)
            {
                if (direct_table)
                {
                    entry.material = material_emission_alpha;
                    entry.scene_ambient = {scene_ambient[0], scene_ambient[1], scene_ambient[2], 0.f};
                    entry.eye_position = eye_position;
                    entry.specular_power = {specular_parameters[0], specular_parameters[1], specular_parameters[2], 0.f};
                }
                else
                {
                    entry.material = constants.material;
                    entry.scene_ambient = constants.ambient;
                    entry.eye_position = constants.eye;
                    entry.specular_power = constants.power;
                }
                entry.pbr = unlit_pbr ? unlit_pbr_params : constants.pbr;
            }
            else if (unlit_pbr && rec_table)
            {
                entry.pbr = unlit_pbr_params;
                entry.eye_position = unlit_sun_dir;
                entry.scene_ambient = unlit_sun_radiance;
            }
            if ((transform_uv || rec_refl_table) && !projected_texture)
                entry.texmat0 = direct_table ? unit.matrix : constants.texmat[0];
            if (op.table_mix)
            {
                std::memcpy(&entry.texmat1[0], &constants.texmat[1][0], 32);
                std::memcpy(&entry.texmat1[8], &constants.texmat[1][12], 16);
            }
            else if (rec_refl_table)
            {
                std::memcpy(&entry.texmat1[0], &constants.texmat[1][0], 48);
            }
            entry.fog = constants.fog;
            if (packed_normal)
            {
                entry.current_color = constants.stream.color;
                entry.current_secondary = constants.stream.secondary;
                entry.current_uv = constants.stream.uv;
                entry.current_tap = constants.stream.tap;
            }
            entry.array_enabled = constants.stream.enabled;
            entry.uv_transform = constants.uv_transform;
            if (linear_w_course_bias) entry.uv_transform[3] = linear_w_bias_meters;
            else if (vs_const_depth_bias) entry.uv_transform[3] = draw_raster.depth_bias_constant_factor;
            entry.lighting_options = constants.lighting_options;
            entry.lighting_options[0] |= linear_w_bias_flag;
            const int rec_pbr_comb = int(fragment[0][3]);
            const bool rec_unlit_pbr_combiner = rec_refl_table
                ? (cube_refl_variant == 0u && int(fragment[9][2]) == 5)
                : (!material.diffuse && (op.table_mix ? (rec_pbr_comb == 24) : (rec_pbr_comb == 1 || rec_pbr_comb == 11 || rec_pbr_comb == 21)));
            if (pbr_lit_flags && !rec_unlit_pbr_combiner && (rec_refl_table || rec_table))
            {
                entry.lighting_options[0] |= pbr_lit_flags;
                if ((color_material & 0x0fu) == 0u &&
                    (material_emissive_rgb[0] > 0.f || material_emissive_rgb[1] > 0.f || material_emissive_rgb[2] > 0.f))
                {
                    for (unsigned c = 0; c < 3; ++c)
                    {
                        entry.material[c] = material_emissive_rgb[c];
                        entry.scene_ambient[c] = (std::max)(0.f, entry.scene_ambient[c] - material_emissive_rgb[c]);
                    }
                }
            }
            else if (use_per_pixel_lighting && fixed && lighting && !count_visibility && !check_geometry && (rec_refl_table || rec_table))
                entry.lighting_options[0] |= 8u;
            if (unlit_pbr && rec_table)
                entry.lighting_options[0] |= unlit_pbr_flags;
            entry.alpha_test = fragment[0];
            entry.dot_factor = fragment[1];
            entry.fog_color = fragment[5];
            uint32_t cull_op = 0;
            if (!points && draw_raster.cull_mode != SDL_GPU_CULLMODE_NONE)
            {
                const bool keep_ccw = (draw_raster.cull_mode == SDL_GPU_CULLMODE_BACK) ==
                                      (draw_raster.front_face == SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE);
                cull_op = keep_ccw ? 1u : 2u;
            }
            const uint32_t mode = (rec_refl_table ? 3u : material.diffuse ? 1u : op.table_mix ? 2u : 0u) |
                (fragment[8][3] != 0.f ? 0x100u : 0u) | (fragment[9][3] != 0.f ? 0x200u : 0u) |
                (rec_refl_table ? (cube_refl_variant << 12) : 0u);
            entry.draw_meta = {0u, 0u, cull_op, mode};
            entry.prev_uv_row0 = constants.prev_uv_row0;
            entry.prev_uv_row1 = constants.prev_uv_row1;
            entry.prev_w_row = constants.prev_w_row;
            entry.motion_jitter = constants.motion_jitter;
            if (rec_refl_table)
            {
                auto& extra = rec.draw_entries.emplace_back();
                std::memcpy(extra.size_scale.data(), &constants.texmat[1][12], 16);
                std::memcpy(extra.bias.data(), &constants.texmat[2][0], 16);
                std::memcpy(&extra.composite[0], &constants.texmat[2][4], 48);
                std::memcpy(&extra.composite[12], &constants.texmat[3][0], 16);
                std::memcpy(extra.viewport_offset.data(), &constants.texmat[3][4], 16);
                std::memcpy(extra.fixed_transform.data(), &constants.texmat[3][8], 16);
                std::memcpy(&extra.model[0], &constants.texmat[3][12], 16);
                std::memcpy(&extra.model[4], refl_borders.data(), 16);
                std::memcpy(&extra.model[8], fragment[8].data(), 16);
                std::memcpy(&extra.model[12], fragment[9].data(), 16);
                extra.array_enabled = {uint32_t(constants.reflect_options[0]), uint32_t(constants.reflect_options[1]),
                                       uint32_t(constants.reflect_options[2]), uint32_t(constants.reflect_options[3])};
            }
        }
        else
        {
            const auto rec_vertex_bytes = offsetof(DrawConstants, lights) + active_lights * sizeof(ShaderLight);
            op.vc_offset = uint32_t(rec.vertex_uniforms.size());
            op.vc_bytes = uint32_t(rec_vertex_bytes);
            op.light_count = active_lights;
            rec.vertex_uniforms.resize(op.vc_offset + op.vc_bytes);
            std::memcpy(rec.vertex_uniforms.data() + op.vc_offset, &constants, op.vc_bytes);
            op.fc_index = uint32_t(rec.fragment_uniforms.size());
            std::array<std::array<float, 4>, 10> fc_copy{};
            std::memcpy(fc_copy.data(), fragment, sizeof(fc_copy));
            rec.fragment_uniforms.push_back(fc_copy);
        }

        op.is_3d = full_3d && !mirror_active;
        op.is_hud = hud_overlay_pass;
        op.is_fixed = fixed;
        op.is_points = points;
        op.is_projected = projected_texture;
        op.has_prev_mv = interp_has_prev_mv;
        op.is_static_world = interp_is_static_world;
        op.is_car = interp_is_car;
        op.car_owner = interp_is_car ? uint8_t(indexed_motion_mesh.owner) : 0xffu;
        op.is_wheel = interp_is_car && indexed_motion_mesh.rotating_wheel();
        op.wheel_slot = (op.is_wheel && wheel_id > 0 && wheel_id <= 64) ? uint8_t(wheel_id - 1) : 0xffu;
        op.wheel_delta_spin = (wheel && wheel->history) ? wheel->delta : 0.f;
        if (op.is_wheel && op.wheel_slot < 64)
        {
            if (static_expanded_entry && static_expanded_entry->pos_w_one)
            {
                op.wheel_local_min = {static_expanded_entry->pos_min_x, static_expanded_entry->pos_min_y, static_expanded_entry->pos_min_z};
                op.wheel_local_max = {static_expanded_entry->pos_max_x, static_expanded_entry->pos_max_y, static_expanded_entry->pos_max_z};
                op.has_wheel_bounds = true;
            }
            else if (direct && direct->has_bounds)
            {
                op.wheel_local_min = direct->pos_min;
                op.wheel_local_max = direct->pos_max;
                op.has_wheel_bounds = true;
            }
            else
            {
                std::array<float, 3> mn{FLT_MAX, FLT_MAX, FLT_MAX}, mx{-FLT_MAX, -FLT_MAX, -FLT_MAX};
                bool any_v = false;
                auto accum = [&](const float* p) {
                    for (int k = 0; k < 3; ++k)
                    {
                        if (p[k] < mn[k]) mn[k] = p[k];
                        if (p[k] > mx[k]) mx[k] = p[k];
                    }
                    any_v = true;
                };
                if (packed_normal && !normal_vertices.empty())
                {
                    for (const auto& v : normal_vertices) accum(v.position.data());
                }
                else if (packed_color && !color_vertices.empty())
                {
                    for (const auto& v : color_vertices) accum(v.position.data());
                }
                else if (!vertices.empty())
                {
                    for (const auto& v : vertices) accum(v[0].data());
                }
                if (any_v)
                {
                    op.wheel_local_min = mn;
                    op.wheel_local_max = mx;
                    op.has_wheel_bounds = true;
                }
            }
        }
        op.rev_z = rev_z;
        op.has_proj_z = interp_rev_z_built_from_mv;
        op.depth_scale = interp_rev_z_dscale;
        op.proj_m10 = interp_rev_z_m10;
        op.proj_m11 = interp_rev_z_m11;
        op.proj_m14 = interp_rev_z_m14;
        op.proj_w_scale = interp_rev_z_w_scale;
        op.has_mv_lighting = (fixed && lighting) || radial_fog || rec_refl_table || (unlit_pbr && rec_table);
        op.has_unlit_pbr = unlit_pbr && rec_table && !(fixed && lighting);
        op.want_velocity = capture_velocity;
        op.motion_layer = constants.motion_jitter[3];
        op.curr_mv = model_view[0];
        op.prev_mv = interp_prev_mv;
        op.curr_comp = draw_composite;
        op.prev_comp = interp_prev_comp;
        op.viewport_offset = viewport_offset;
        op.size_scale = {constants.size_scale[0], constants.size_scale[1]};
        op.raster_origin = {constants.origin[0], constants.origin[1]};

        rec.ops.push_back({XboxInterpOpKind::Draw, interp_recorded_draw_index});
    }
    if (!record_interp && use_motion_blur && wheel && wheel->history && wheel_id > 0 && wheel_id <= 64 &&
        full_3d && !mirror_active && !count_visibility && wheel_motion_resolved && constants.motion_jitter[3] >= 32.f)
    {
        std::array<float, 3> wheel_min{FLT_MAX, FLT_MAX, FLT_MAX}, wheel_max{-FLT_MAX, -FLT_MAX, -FLT_MAX};
        bool wheel_has_bounds = false;
        if (static_expanded_entry && static_expanded_entry->pos_w_one)
        {
            wheel_min = {static_expanded_entry->pos_min_x, static_expanded_entry->pos_min_y, static_expanded_entry->pos_min_z};
            wheel_max = {static_expanded_entry->pos_max_x, static_expanded_entry->pos_max_y, static_expanded_entry->pos_max_z};
            wheel_has_bounds = true;
        }
        else if (direct && direct->has_bounds)
        {
            wheel_min = direct->pos_min;
            wheel_max = direct->pos_max;
            wheel_has_bounds = true;
        }
        else
        {
            auto accum = [&](const float* p) {
                for (int k = 0; k < 3; ++k)
                {
                    if (p[k] < wheel_min[k]) wheel_min[k] = p[k];
                    if (p[k] > wheel_max[k]) wheel_max[k] = p[k];
                }
                wheel_has_bounds = true;
            };
            if (packed_normal && !normal_vertices.empty())
            {
                for (const auto& v : normal_vertices) accum(v.position.data());
            }
            else if (packed_color && !color_vertices.empty())
            {
                for (const auto& v : color_vertices) accum(v.position.data());
            }
            else if (!vertices.empty())
            {
                for (const auto& v : vertices) accum(v[0].data());
            }
        }
        record_radial_wheel_hub(wheel_id - 1, uint32_t(constants.motion_jitter[3] + 0.5f), wheel->delta,
                                model_view[0], wheel_curr_uv0, wheel_curr_uv1, wheel_curr_w,
                                true, constants.prev_uv_row0, constants.prev_uv_row1, constants.prev_w_row,
                                wheel_has_bounds, wheel_min, wheel_max);
    }
    if (!skip_guest_gpu)
    {
        draw(command, mesh_pass, bounds, clip, false, true,
             record_interp ? nullptr :
             capture_baseline ? pipeline_for(packed_normal, false, false, true, false, false, false, capture_velocity) :
             capture_velocity ? pipeline_for(packed_normal, false, false, false, texture_table, reflection_table, attach_pbr_spec, true, attach_ssr_surface, write_pbr_spec, write_ssr_surface) : nullptr);
    }
    if (indexed_car && fixed && !hud_overlay_pass && depth_target && !mirror_active && !count_visibility &&
        !points && !projected_texture && !preview && !showroom_floor_pass &&
        !surface_clip.x && !surface_clip.y && surface_clip.w >= 640 && surface_clip.h >= 480)
    {
        if ((scene_id < 3u || indexed_mesh.owner == 0) && !indexed_mesh.rotating_wheel() && indexed_mesh.corner == UINT32_MAX)
        {
            const auto& mv = model_view[0];
            const float det3 = matrix_det3(mv);
            const float view_det = current_camera.valid ? current_camera.view_det : 1.f;
            const float car_z = std::abs(mv[11]);
            if (det3 * view_det > 0.f && std::isfinite(car_z) && car_z > 0.25f && car_z < 500.f)
            {
                if (player_car_dof_target != color_target || player_car_dof_z <= 0.f)
                {
                    player_car_dof_target = color_target;
                    player_car_dof_z = car_z;
                }
            }
        }
    }
    if (use_shadows && fixed && !hud_overlay_pass && depth_target && draw_depth.enable_depth_write && !mirror_active && !count_visibility &&
        !points && !projected_texture && !preview && !showroom_floor_pass && !translucent_particle && (!emissive_only_material || (use_pbr && baked_scenery)) &&
        ((!surface_clip.x && !surface_clip.y && surface_clip.w >= 640 && surface_clip.h >= 480) || active_split_vp != nullptr) &&
        (!blend.enable_blend || alpha_test))
    {
        const bool is_sky = !indexed_car && course_scene && !fog_enabled;
        const bool baked_static_course = !indexed_car && course_scene && course_shadow_cache.valid &&
            course_shadow_cache.has_baked_material(indexed_material);
        const auto& mv = model_view[0];
        const float view_det = active_split_vp ? active_split_vp->camera.view_det
            : (current_camera.valid ? current_camera.view_det : 1.f);
        if (!is_sky && !baked_static_course && count > 0 && matrix_det3(mv) * view_det > 0.f)
        {
            if (!active_split_vp && shadow_casters_target != color_target)
            {
                shadow_casters.clear();
                shadow_casters_target = color_target;
            }
            ShadowCasterDraw caster{};
            caster.vb = vb_buffer;
            caster.vb_offset = range_offset;
            if (static_expanded_entry)
            {
                caster.vb_stride = vertex_stride;
                caster.uv_offset = 32;
                caster.static_generation = static_cache_generation;
            }
            else if (static_vb)
            {
                caster.vb_stride = sizeof(StaticVertex);
                caster.uv_offset = offsetof(StaticVertex, uv);
                caster.static_generation = static_cache_generation;
            }
            else if (packed_normal)
            {
                caster.vb_stride = sizeof(NormalVertex);
                caster.uv_offset = offsetof(NormalVertex, uv);
                caster.vb_generation = mesh_generation;
            }
            else if (packed_color)
            {
                caster.vb_stride = sizeof(ColorVertex);
                caster.uv_offset = offsetof(ColorVertex, uv);
                caster.vb_generation = mesh_generation;
            }
            else
            {
                caster.vb_stride = vertex_stride;
                caster.uv_offset = 32;
                caster.vb_generation = mesh_generation;
            }
            caster.indexed = indexed_polygon || any_indexed_strip;
            caster.strip = strip;
            caster.count = uint32_t(count);
            caster.first_vertex = Sint32(range_first);
            if (caster.indexed)
            {
                auto* const caster_ib = (static_expanded_entry && static_expanded_entry->indexed) || static_ib_draw ? static_ib
                    : indexed_strip ? strip_index_buffer : polygon_indices;
                caster.ib = caster_ib;
                caster.first_index = (static_expanded_entry && static_expanded_entry->indexed) ? static_expanded_entry->ib_first_index
                    : static_ib_draw ? direct->static_ib_first
                    : indexed_strip ? strip_first_index
                    : primitive == 8 ? 0u : fan_index_offset;
                if (caster_ib == strip_index_buffer) caster.ib_generation = strip_index_generation;
            }
            caster.is_car = indexed_car;
            uint32_t focal_car = 0u;
            if (active_split_vp)
            {
                const uint32_t actor_idx = active_split_vp->slot <= 2u ? (active_split_vp->slot - 1u) : (active_split_vp->slot - 3u);
                focal_car = active_split_vp->camera.actor ? cpu.rd32(active_split_vp->camera.actor + 0x1e0u) : actor_idx;
            }
            caster.is_player_car = indexed_car && (scene_id == 0 || indexed_mesh.owner == focal_car);
            caster.car_owner = indexed_car ? indexed_mesh.owner : UINT32_MAX;
            caster.model_view = mv;
            const bool slot0_is_2d = !material.diffuse && !material.projector_only &&
                !(material.reflections && !material.planar_reflections && first_reflection == 0);
            if (alpha_test && alpha_compare != SDL_GPU_COMPAREOP_ALWAYS && slot0_is_2d && bindings[0].texture && bindings[0].sampler)
            {
                caster.alpha_tested = true;
                caster.alpha_ref = alpha_reference / 255.f;
                caster.alpha_compare = uint32_t(alpha_compare);
                caster.alpha_texture = bindings[0].texture;
                caster.alpha_sampler = bindings[0].sampler;
            }
            if (static_expanded_entry && static_expanded_entry->pos_w_one)
            {
                caster.local_min = {static_expanded_entry->pos_min_x, static_expanded_entry->pos_min_y, static_expanded_entry->pos_min_z};
                caster.local_max = {static_expanded_entry->pos_max_x, static_expanded_entry->pos_max_y, static_expanded_entry->pos_max_z};
                caster.has_bounds = true;
            }
            else if (direct && direct->has_bounds)
            {
                caster.local_min = direct->pos_min;
                caster.local_max = direct->pos_max;
                caster.has_bounds = true;
            }
            else if (caster.is_car)
            {
                std::array<float, 3> mn{FLT_MAX, FLT_MAX, FLT_MAX}, mx{-FLT_MAX, -FLT_MAX, -FLT_MAX};
                bool any_v = false;
                auto accum = [&](const float* p) {
                    for (int k = 0; k < 3; ++k)
                    {
                        if (p[k] < mn[k]) mn[k] = p[k];
                        if (p[k] > mx[k]) mx[k] = p[k];
                    }
                    any_v = true;
                };
                if (packed_normal && !normal_vertices.empty())
                {
                    for (const auto& v : normal_vertices) accum(v.position.data());
                }
                else if (packed_color && !color_vertices.empty())
                {
                    for (const auto& v : color_vertices) accum(v.position.data());
                }
                else if (!vertices.empty())
                {
                    for (const auto& v : vertices) accum(v[0].data());
                }
                if (any_v)
                {
                    caster.local_min = mn;
                    caster.local_max = mx;
                    caster.has_bounds = true;
                }
            }
            if (active_split_vp)
            {
                active_split_vp->shadow_casters.push_back(caster);
            }
            else if (record_interp && interp_recorded_draw_index != UINT32_MAX)
            {
                auto& rec = *interp.current;
                auto& op = rec.draws[interp_recorded_draw_index];
                XboxInterpShadowCaster sc{};
                sc.static_vb = op.static_vb;
                sc.vb_offset = op.vb_offset;
                sc.vb_stride = caster.vb_stride;
                sc.uv_offset = caster.uv_offset;
                sc.static_generation = caster.static_generation;
                sc.static_ib = op.static_ib;
                sc.count = op.count;
                sc.first_index = op.ib_offset;
                sc.first_vertex = Sint32(op.first_vertex);
                sc.indexed = op.indexed;
                sc.strip = caster.strip;
                sc.dynamic_vb = op.dynamic_vb;
                sc.dynamic_ib = op.dynamic_ib;
                sc.is_car = caster.is_car;
                sc.is_player_car = caster.is_player_car;
                sc.car_owner = caster.car_owner;
                sc.has_bounds = caster.has_bounds;
                sc.alpha_tested = caster.alpha_tested;
                sc.alpha_ref = caster.alpha_ref;
                sc.alpha_compare = caster.alpha_compare;
                sc.alpha_texture = caster.alpha_texture;
                sc.alpha_sampler = caster.alpha_sampler;
                sc.curr_mv = op.curr_mv;
                sc.prev_mv = op.prev_mv;
                sc.has_prev_mv = op.has_prev_mv;
                sc.is_static_world = op.is_static_world;
                sc.is_wheel = op.is_wheel;
                sc.wheel_delta_spin = op.wheel_delta_spin;
                sc.local_min = caster.local_min;
                sc.local_max = caster.local_max;
                op.shadow_caster_index = uint32_t(rec.shadow_casters.size());
                rec.shadow_casters.push_back(sc);
            }
            else
            {
                shadow_casters.push_back(caster);
            }
        }
    }
    if (use_rtgi && fixed && !hud_overlay_pass && depth_target && draw_depth.enable_depth_write && !mirror_active && !count_visibility &&
        !points && !projected_texture && !preview && !translucent_particle && !showroom_floor_mask_pass &&
        !active_split_vp && current_camera.valid &&
        !surface_clip.x && !surface_clip.y && surface_clip.w >= 640 && surface_clip.h >= 480 &&
        (!blend.enable_blend || alpha_test || showroom_floor_tile_pass) && count >= 3)
    {
        const bool is_sky = !indexed_car && course_scene && !fog_enabled;
        const bool baked_static_course = !indexed_car && course_scene && course_shadow_cache.valid &&
            course_shadow_cache.has_baked_material(indexed_material);
        const auto& mv = model_view[0];
        const float view_det = current_camera.view_det;
        if (!is_sky && !baked_static_course && matrix_det3(mv) * view_det > 0.f)
        {
            sgt::host::RtDynamicMesh* dst_rt = &rt_dynamic_mesh;
            if (record_interp && interp.current)
            {
                dst_rt = &interp.current->rt_dynamic_mesh;
            }
            else if (showroom_scene)
            {
                // The room, car and floor share a world but alternate colour
                // targets. Keep the whole frame's geometry and associate it
                // with the parked car depth image used by filter_scene.
                if (indexed_car && original_material && lighting)
                    rt_dynamic_target = color_target;
            }
            else if (rt_dynamic_target != color_target)
            {
                rt_dynamic_mesh.positions.clear();
                rt_dynamic_mesh.indices.clear();
                rt_dynamic_mesh.tri_attrs.clear();
                rt_dynamic_target = color_target;
            }
            // Match the per-frame geometry upload limits in rtgi.cpp.
            constexpr uint32_t max_rt_verts = 131072u;
            constexpr uint32_t max_rt_tris = 98304u;
            const uint32_t rt_chunk_first_vert = uint32_t(dst_rt->positions.size());
            const uint32_t rt_chunk_first_tri = uint32_t(dst_rt->tri_attrs.size());
            using namespace DirectX;
            XMFLOAT4X4 mv_t(mv.data()), inv_v(current_inv_view.data());
            const auto world_m = XMMatrixTranspose(XMLoadFloat4x4(&mv_t)) * XMLoadFloat4x4(&inv_v);
            if (rt_chunk_first_vert < max_rt_verts && rt_chunk_first_tri < max_rt_tris &&
                !XMMatrixIsNaN(world_m) && !XMMatrixIsInfinite(world_m))
            {
                // Frame resets retain these buffers. Reserving each draw's exact
                // size would repeatedly copy the entire grid as more cars appear.
                if (rt_chunk_first_vert == 0)
                {
                    dst_rt->positions.reserve(max_rt_verts);
                    dst_rt->indices.reserve(max_rt_tris * 3u);
                    dst_rt->tri_attrs.reserve(max_rt_tris);
                }
                XMFLOAT4X4 wm{};
                XMStoreFloat4x4(&wm, world_m);
                const float* w = &wm._11;

                // Resolve linear surface albedo + emissive from D3DMATERIAL8 and bound base texture average.
                auto srgb_lin = [](float c) -> float {
                    c = std::clamp(c, 0.0f, 1.0f);
                    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
                };
                float alb_r = 0.45f, alb_g = 0.45f, alb_b = 0.45f, emission = 0.0f;
                bool has_mat = false;
                if (indexed_material >= 0x10000u && indexed_material < 0xf0000000u)
                {
                    bool mat_ok = true;
                    if (indexed_material >= 0x80000000u && indexed_material < 0x84000000u && guest_memory)
                    {
                        uint32_t checked = 0;
                        mat_ok = guest_memory->try_dma_address(indexed_material - 0x80000000u, 0x74u, checked);
                    }
                    if (mat_ok)
                    {
                        bool used_custom_paint = false;
                        if (paint_studio && indexed_car && !indexed_mesh.rotating_wheel() && indexed_mesh.corner == UINT32_MAX &&
                            (cpu.rd8(indexed_material + 0xe0u) & 1u) != 0u)
                        {
                            const uint32_t race_model_id = (scene_id >= 3u && indexed_mesh.owner < 16u) ? cpu.rd32(0x523338u + indexed_mesh.owner * 4u) : 0xffffu;
                            const auto cp = paint_studio->resolve_paint_for_draw(scene_id, indexed_mesh.owner, race_model_id);
                            if (cp.active)
                            {
                                alb_r = srgb_lin(cp.r);
                                alb_g = srgb_lin(cp.g);
                                alb_b = srgb_lin(cp.b);
                                has_mat = true;
                                used_custom_paint = true;
                            }
                        }
                        if (!used_custom_paint)
                        {
                            const float dr = cpu.rdf32(indexed_material + 0x34u);
                            const float dg = cpu.rdf32(indexed_material + 0x38u);
                            const float db = cpu.rdf32(indexed_material + 0x3cu);
                            if (std::isfinite(dr) && std::isfinite(dg) && std::isfinite(db) &&
                                (dr > 0.01f || dg > 0.01f || db > 0.01f))
                            {
                                alb_r = srgb_lin(dr);
                                alb_g = srgb_lin(dg);
                                alb_b = srgb_lin(db);
                                has_mat = true;
                            }
                        }
                        // D3DMATERIAL8 layout at +0x34: Diffuse(+0x34), Ambient(+0x44), Specular(+0x54), Emissive(+0x64).
                        const float er = cpu.rdf32(indexed_material + 0x64u);
                        const float eg = cpu.rdf32(indexed_material + 0x68u);
                        const float eb = cpu.rdf32(indexed_material + 0x6cu);
                        if (std::isfinite(er) && std::isfinite(eg) && std::isfinite(eb))
                            emission = srgb_lin((std::max)({er, eg, eb}));
                    }
                }
                const bool slot0_is_2d = !material.diffuse && !material.projector_only &&
                    !(material.reflections && !material.planar_reflections && first_reflection == 0);
                if (slot0_is_2d && bindings[0].texture)
                {
                    if (auto it = texture_avg_albedo.find(bindings[0].texture); it != texture_avg_albedo.end())
                    {
                        if (has_mat)
                        {
                            alb_r *= it->second[0];
                            alb_g *= it->second[1];
                            alb_b *= it->second[2];
                        }
                        else
                        {
                            alb_r = it->second[0];
                            alb_g = it->second[1];
                            alb_b = it->second[2];
                            has_mat = true;
                        }
                    }
                }
                if (baked_scenery) emission = 0.f;
                const uint32_t packed_albedo =
                    uint32_t(std::clamp(alb_r, 0.0f, 1.0f) * 255.0f + 0.5f) |
                    (uint32_t(std::clamp(alb_g, 0.0f, 1.0f) * 255.0f + 0.5f) << 8u) |
                    (uint32_t(std::clamp(alb_b, 0.0f, 1.0f) * 255.0f + 0.5f) << 16u) |
                    (uint32_t(std::clamp(emission, 0.0f, 1.0f) * 255.0f + 0.5f) << 24u);

                auto append_indexed_mesh = [&](const std::array<float, 3>* pos_ptr, size_t pos_count,
                                               const uint32_t* idx_ptr, size_t idx_count)
                {
                    const size_t tri_count = idx_count / 3u;
                    if (!pos_count || !tri_count) return;
                    if (pos_count > max_rt_verts - rt_chunk_first_vert || tri_count > max_rt_tris - rt_chunk_first_tri) return;
                    const uint32_t base_v = rt_chunk_first_vert;
                    dst_rt->positions.resize(base_v + pos_count);
                    for (size_t i = 0; i < pos_count; ++i)
                    {
                        const float lx = pos_ptr[i][0], ly = pos_ptr[i][1], lz = pos_ptr[i][2];
                        dst_rt->positions[base_v + i] = {
                            lx * w[0] + ly * w[4] + lz * w[8] + w[12],
                            lx * w[1] + ly * w[5] + lz * w[9] + w[13],
                            lx * w[2] + ly * w[6] + lz * w[10] + w[14]};
                    }
                    // Allocate the whole indexed draw once. Compact in place
                    // when a strip has degenerate triangles or invalid indices.
                    const size_t first_index = dst_rt->indices.size();
                    dst_rt->indices.resize(first_index + tri_count * 3u);
                    dst_rt->tri_attrs.resize(rt_chunk_first_tri + tri_count);
                    auto* indices = dst_rt->indices.data() + first_index;
                    auto* attrs = dst_rt->tri_attrs.data() + rt_chunk_first_tri;
                    size_t written = 0;
                    for (size_t t = 0; t < tri_count; ++t)
                    {
                        const uint32_t i0 = idx_ptr[t * 3u], i1 = idx_ptr[t * 3u + 1u], i2 = idx_ptr[t * 3u + 2u];
                        if (i0 >= pos_count || i1 >= pos_count || i2 >= pos_count) continue;
                        const auto& p0 = dst_rt->positions[base_v + i0];
                        const auto& p1 = dst_rt->positions[base_v + i1];
                        const auto& p2 = dst_rt->positions[base_v + i2];
                        const float e1x = p1[0] - p0[0], e1y = p1[1] - p0[1], e1z = p1[2] - p0[2];
                        const float e2x = p2[0] - p0[0], e2y = p2[1] - p0[1], e2z = p2[2] - p0[2];
                        float nx = e1y * e2z - e1z * e2y;
                        float ny = e1z * e2x - e1x * e2z;
                        float nz = e1x * e2y - e1y * e2x;
                        const float nlen = std::sqrt(nx * nx + ny * ny + nz * nz);
                        if (!(nlen > 1e-6f)) continue;
                        const float inv_n = 1.0f / nlen;
                        indices[written * 3u] = base_v + i0;
                        indices[written * 3u + 1u] = base_v + i1;
                        indices[written * 3u + 2u] = base_v + i2;
                        attrs[written++] = {nx * inv_n, ny * inv_n, nz * inv_n, packed_albedo};
                    }
                    if (written < tri_count)
                    {
                        dst_rt->indices.resize(first_index + written * 3u);
                        dst_rt->tri_attrs.resize(rt_chunk_first_tri + written);
                    }
                };

                if (static_expanded_entry && !static_expanded_entry->rt_positions.empty() && !static_expanded_entry->rt_indices.empty())
                {
                    append_indexed_mesh(static_expanded_entry->rt_positions.data(), static_expanded_entry->rt_positions.size(),
                                        static_expanded_entry->rt_indices.data(), static_expanded_entry->rt_indices.size());
                }
                else if (direct && direct->rt_positions && direct->rt_indices &&
                         !direct->rt_positions->empty() && !direct->rt_indices->empty())
                {
                    append_indexed_mesh(direct->rt_positions->data(), direct->rt_positions->size(),
                                        direct->rt_indices->data(), direct->rt_indices->size());
                }
                else
                {
                    // Dynamic uncached draw (e.g. deforming or non-static car/showroom buffers).
                    auto emit_raw = [&](auto get_pos, size_t vcount)
                    {
                        if (vcount < 3 || vcount > max_rt_verts - rt_chunk_first_vert) return;
                        const uint32_t base_v = rt_chunk_first_vert;
                        dst_rt->positions.resize(base_v + vcount);
                        for (size_t i = 0; i < vcount; ++i)
                        {
                            const auto p = get_pos(i);
                            dst_rt->positions[base_v + i] = {
                                p[0] * w[0] + p[1] * w[4] + p[2] * w[8] + w[12],
                                p[0] * w[1] + p[1] * w[5] + p[2] * w[9] + w[13],
                                p[0] * w[2] + p[1] * w[6] + p[2] * w[10] + w[14]};
                        }
                        auto push_tri = [&](uint32_t a, uint32_t b, uint32_t c)
                        {
                            if (a >= vcount || b >= vcount || c >= vcount || a == b || b == c || a == c) return;
                            const auto& p0 = dst_rt->positions[base_v + a];
                            const auto& p1 = dst_rt->positions[base_v + b];
                            const auto& p2 = dst_rt->positions[base_v + c];
                            const float e1x = p1[0] - p0[0], e1y = p1[1] - p0[1], e1z = p1[2] - p0[2];
                            const float e2x = p2[0] - p0[0], e2y = p2[1] - p0[1], e2z = p2[2] - p0[2];
                            float nx = e1y * e2z - e1z * e2y;
                            float ny = e1z * e2x - e1x * e2z;
                            float nz = e1x * e2y - e1y * e2x;
                            const float nlen = std::sqrt(nx * nx + ny * ny + nz * nz);
                            if (!(nlen > 1e-6f)) return;
                            const float inv_n = 1.0f / nlen;
                            dst_rt->indices.push_back(base_v + a);
                            dst_rt->indices.push_back(base_v + b);
                            dst_rt->indices.push_back(base_v + c);
                            dst_rt->tri_attrs.push_back({nx * inv_n, ny * inv_n, nz * inv_n, packed_albedo});
                        };
                        if (indexed_strip && strip_indices.size() >= 3)
                        {
                            for (size_t t = 0; t + 2 < strip_indices.size() && dst_rt->tri_attrs.size() < max_rt_tris; ++t)
                            {
                                uint32_t i0 = strip_indices[t], i1 = strip_indices[t + 1], i2 = strip_indices[t + 2];
                                if (t & 1u) std::swap(i0, i1);
                                push_tri(i0, i1, i2);
                            }
                        }
                        else if (strip)
                        {
                            for (size_t t = 0; t + 2 < vcount && dst_rt->tri_attrs.size() < max_rt_tris; ++t)
                            {
                                uint32_t i0 = uint32_t(t), i1 = uint32_t(t + 1), i2 = uint32_t(t + 2);
                                if (t & 1u) std::swap(i0, i1);
                                push_tri(i0, i1, i2);
                            }
                        }
                        else if (primitive == 5)
                        {
                            for (size_t t = 0; t + 2 < vcount && dst_rt->tri_attrs.size() < max_rt_tris; t += 3)
                                push_tri(uint32_t(t), uint32_t(t + 1), uint32_t(t + 2));
                        }
                        else if (primitive == 7)
                        {
                            for (size_t t = 1; t + 1 < vcount && dst_rt->tri_attrs.size() < max_rt_tris; ++t)
                                push_tri(0u, uint32_t(t), uint32_t(t + 1));
                        }
                        else if (primitive == 8)
                        {
                            for (size_t t = 0; t + 3 < vcount && dst_rt->tri_attrs.size() < max_rt_tris; t += 4)
                            {
                                push_tri(uint32_t(t), uint32_t(t + 1), uint32_t(t + 2));
                                if (dst_rt->tri_attrs.size() >= max_rt_tris) break;
                                push_tri(uint32_t(t), uint32_t(t + 2), uint32_t(t + 3));
                            }
                        }
                    };
                    if (direct && direct->data && !direct->static_vb)
                    {
                        // Immediate packed strips can bypass the CPU vertex vectors.
                        const size_t stride = direct->normal ? sizeof(NormalVertex) : sizeof(ColorVertex);
                        emit_raw([&](size_t i)
                        {
                            std::array<float, 3> position;
                            std::memcpy(position.data(), direct->data + i * stride, sizeof(position));
                            return position;
                        }, direct->count);
                    }
                    else if (packed_normal && !normal_vertices.empty())
                        emit_raw([&](size_t i) { return normal_vertices[i].position; }, normal_vertices.size());
                    else if (packed_color && !color_vertices.empty())
                        emit_raw([&](size_t i) { return color_vertices[i].position; }, color_vertices.size());
                    else if (!vertices.empty())
                        emit_raw([&](size_t i) { return std::array<float, 3>{vertices[i][0][0], vertices[i][0][1], vertices[i][0][2]}; }, vertices.size());
                }

                if (record_interp && interp.current)
                {
                    const uint32_t added_verts = uint32_t(dst_rt->positions.size()) - rt_chunk_first_vert;
                    const uint32_t added_tris = uint32_t(dst_rt->tri_attrs.size()) - rt_chunk_first_tri;
                    if (added_verts > 0 && added_tris > 0)
                    {
                        XboxInterpRtChunk chunk{};
                        chunk.first_vert = rt_chunk_first_vert;
                        chunk.vert_count = added_verts;
                        chunk.first_tri = rt_chunk_first_tri;
                        chunk.tri_count = added_tris;
                        chunk.is_car = indexed_car;
                        chunk.car_owner = indexed_car ? indexed_mesh.owner : UINT32_MAX;
                        chunk.curr_mv = mv;
                        chunk.is_static_world = !indexed_car;
                        if (interp_recorded_draw_index != UINT32_MAX &&
                            interp_recorded_draw_index < interp.current->draws.size())
                        {
                            const auto& rop = interp.current->draws[interp_recorded_draw_index];
                            chunk.curr_mv = rop.curr_mv;
                            chunk.prev_mv = rop.prev_mv;
                            chunk.has_prev_mv = rop.has_prev_mv;
                            chunk.is_static_world = rop.is_static_world;
                        }
                        interp.current->rt_dynamic_chunks.push_back(chunk);
                    }
                }
            }
        }
    }
    if (check_mirror && !verified_mirror_pixels && mirror_cleared_surface == color_target &&
        !count_visibility && SDL_RectsEqual(&surface_clip, &mirror_view))
    {
        ++mirror_guest_draws;
        if (mirror_active) ++mirror_scaled_draws;
    }
    if (material.textured_three_reflections && !material.textured_three_planar && !reported_three_cube_material)
    {
        reported_three_cube_material = true;
        log << "Xbox GPU submitted the textured three-cube material.\n" << std::flush;
    }
    if (check_pbr && original_material && active_lights && previous_mesh_pbr != int(use_pbr))
    {
        previous_mesh_pbr = int(use_pbr);
        log << "Xbox indexed mesh used PBR " << (use_pbr ? "on" : "off") << ".\n" << std::flush;
    }
    if (check_geometry && (group_texture_count ? group_texture_count > 1 && !verified_texture_table : !verified_indirect_group[group_indexed]) &&
        argument_count - group_start >= 2 * command_words &&
        !count_visibility && !mirror_active && !feedback && !capture_baseline && !capture_pbr_spec && !surface_clip.x && !surface_clip.y &&
        course_renderer_entered && color_format == rgba_target_format)
    {
        group_reference.assign(draw_arguments.begin() + group_start, draw_arguments.begin() + argument_count);
        reference_texture_count = group_texture_count;
        if (reference_texture_count)
        {
            reference_textures = group_textures;
            std::fill(reference_textures.begin() + reference_texture_count, reference_textures.end(), reference_textures[0]);
            reference_slots.clear();
            for (size_t i = 0; i < group_reference.size(); i += command_words)
            {
                const uint32_t instance = group_reference[i + command_words - 1];
                reference_slots.push_back(draw_table_cpu.at(instance - draw_table_base).draw_meta[0]);
            }
        }
    }
    if (!skip_guest_gpu && (++pending_draw_count >= max_draws_per_submission || !group_reference.empty())) submit_draws();
    if (!group_reference.empty()) group_reference_offset = uint32_t((argument_base - group_reference.size()) * sizeof(draw_arguments[0]));
    const bool check_material = reviewed_texture && !awaiting_garage_probe && !verified_pbr && !count_visibility && !feedback &&
        !surface_clip.x && !surface_clip.y && color_format == rgba_target_format && check_pbr;
    const bool check_track = check_pbr && track_lighting && !verified_track_lighting && !mirror_active &&
        !feedback && !surface_clip.x && !surface_clip.y && color_format == rgba_target_format;
    const bool check_spot = check_purchase && !verified_spot_cone && fixed && lighting && !mirror_active &&
        (light_mask & (light_mask >> 1) & 0x5555) && !feedback && !count_visibility &&
        !surface_clip.x && !surface_clip.y && color_format == rgba_target_format;
    if (check_purchase && material.projector && !use_projector && verified_projector)
    {
        verified_projector = false;
        log << "Headlight illumination disabled the projected beam.\n" << std::flush;
    }
    const bool check_projector = check_purchase && material.projector && use_projector && !verified_projector && !mirror_active &&
        !count_visibility && !feedback && !surface_clip.x && !surface_clip.y && color_format == rgba_target_format;
    const bool check_receiver_detail = check_purchase && material.projector_detail && !verified_projector_detail && !mirror_active &&
        !count_visibility && !feedback && !surface_clip.x && !surface_clip.y && color_format == rgba_target_format;
    if (check_car_reflections && garage_capture && refreshed_cube && !checked_reflection_refresh)
    {
        checked_reflection_refresh = true;
        log << "My Garage refreshed the held car reflection after 60 presents.\n" << std::flush;
    }
    if (compared_garage_reflections && garage_capture && car_cubes && live_reflections && !mirror_active && !count_visibility)
    {
        log << "My Garage resumed live car reflection captures.\n" << std::flush;
        compared_garage_reflections = false;
    }
    const bool check_held_cube = compare_cubes && !mirror_active && !count_visibility &&
        !feedback && !surface_clip.x && !surface_clip.y && color_format == rgba_target_format;
    const bool check_binding = same_binding && range_first && !verified_vertex_binding && !count_visibility && !mirror_active &&
        !feedback && !surface_clip.x && !surface_clip.y && color_format == rgba_target_format &&
        ((check_geometry && course_renderer_entered) || (check_pbr && garage_capture && indexed_car && !awaiting_garage_probe));
    const bool check_cube_baseline = check_geometry && !verified_race_cube_baseline && opaque_car_reflection &&
        course_renderer_entered && cpu.rd32(0x51fc60) == 3;
    const bool check_anisotropy = check_geometry && !verified_race_anisotropy && anisotropic && linear &&
        fixed && material.sampler_count == 1 && !feedback && !mirror_active && !count_visibility && course_renderer_entered &&
        !surface_clip.x && !surface_clip.y && color_format == rgba_target_format &&
        cpu.rd32(0x51fc60) == 3 && !gaussian_ramp && !material.projector_only;
    if (!group_reference.empty() || check_anisotropy || check_normal_strip || compare_color || check_material || check_track || check_spot || check_projector || check_receiver_detail || check_held_cube || check_binding || check_cube_baseline)
    {
        // Replay the same draw on private color and depth targets for a pixel comparison.
        submit_draws();
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = color_format;
        desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = surface_clip.w;
        desc.height = surface_clip.h;
        desc.layer_count_or_depth = desc.num_levels = 1;
        const auto release = [this](SDL_GPUTexture* t) { SDL_ReleaseGPUTexture(device, t); };
        std::unique_ptr<SDL_GPUTexture, decltype(release)> trial_color(SDL_CreateGPUTexture(device, &desc), release);
        desc.format = depth_format;
        desc.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        std::unique_ptr<SDL_GPUTexture, decltype(release)> trial_depth(depth_target ? SDL_CreateGPUTexture(device, &desc) : nullptr, release);
        if (!trial_color || (depth_target && !trial_depth)) throw std::runtime_error(SDL_GetError());
        auto trial = [&](bool reference = false, bool reuse_range = false, SDL_GPUTexture* baseline = nullptr, bool replay_group = false, bool indirect = false) {
            auto* cmd = acquire_commands();
            if (!cmd) throw std::runtime_error(SDL_GetError());
            auto c = color;
            c.texture = trial_color.get();
            c.load_op = SDL_GPU_LOADOP_CLEAR;
            auto z = depth;
            z.texture = trial_depth.get();
            z.load_op = z.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
            z.clear_depth = draw_depth.compare_op == SDL_GPU_COMPAREOP_GREATER ||
                            draw_depth.compare_op == SDL_GPU_COMPAREOP_GREATER_OR_EQUAL ? 0.f : 1.f;
            SDL_GPUColorTargetInfo targets[]{c, c};
            targets[1].texture = baseline;
            auto* pass = SDL_BeginGPURenderPass(cmd, targets, baseline ? 2 : 1, z.texture ? &z : nullptr);
            if (!pass)
            {
                const std::string error = SDL_GetError();
                SDL_CancelGPUCommandBuffer(cmd);
                throw std::runtime_error(error);
            }
            draw(cmd, pass, surface_clip, guest_scissor, reference, reuse_range,
                 baseline ? pipeline_for(packed_normal, false, false, true) : nullptr, replay_group, indirect);
            SDL_EndGPURenderPass(pass);
            if (!SDL_SubmitGPUCommandBuffer(cmd)) throw std::runtime_error(SDL_GetError());
            return read_target(trial_color.get(), surface_clip.w, surface_clip.h, float_scene && color_format == rgba_target_format);
        };
        const auto enhanced = trial();
        if (!group_reference.empty())
        {
            const auto direct_pixels = trial(false, true, nullptr, true);
            const auto grouped = trial(false, true, nullptr, true, true);
            if (direct_pixels != grouped) cpu.stop(cpu.eip, "SDL indirect mesh group differs from explicit draws");
            if (direct_pixels != enhanced)
            {
                if (reference_texture_count)
                {
                    verified_texture_table = true;
                    log << "SDL texture table matched explicit texture changes across " << direct_pixels.size()
                        << " pixels using " << reference_texture_count << " texture/sampler pairs.\n";
                }
                else verified_indirect_group[indexed_polygon || indexed_strip] = true;
                log << (indexed_polygon || indexed_strip ? "SDL indexed indirect group matched " : "SDL indirect group matched ")
                    << group_reference.size() / command_words << " explicit draws across "
                    << direct_pixels.size() << " pixels, with an earlier draw visible.\n" << std::flush;
            }
        }
        if (check_anisotropy)
        {
            const auto original_sampler = bindings[0].sampler;
            bindings[0].sampler = sampler_for(unit, false);
            const auto isotropic = trial();
            bindings[0].sampler = original_sampler;
            size_t changed = 0;
            for (size_t i = 0; i < enhanced.size(); ++i)
                changed += ((enhanced[i] ^ isotropic[i]) & 0xffffff) != 0;
            if (changed >= 64)
            {
                verified_race_anisotropy = true;
                log << "Anisotropic sampling changed " << changed << " RGB pixels on the same race mesh.\n" << std::flush;
            }
        }
        if (check_cube_baseline)
        {
            // Measure the cubemap's contribution after the original combiner,
            // including its texture masks and saturation. Keep sampled alpha.
            const auto radiance = fragment[9];
            fragment[9] = {0, 0, 0, radiance[3]};
            const auto without_cube = trial();
            fragment[9] = radiance;
            size_t changed = 0;
            for (size_t i = 0; i < enhanced.size(); ++i)
            {
                const auto difference = enhanced[i] ^ without_cube[i];
                if (difference & 0xff000000) cpu.stop(cpu.eip, "Car reflection baseline changed pixel alpha");
                changed += (difference & 0xffffff) != 0;
            }
            if (changed >= 32)
            {
                desc.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
                desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                std::unique_ptr<SDL_GPUTexture, decltype(release)> baseline(SDL_CreateGPUTexture(device, &desc), release);
                if (!baseline) throw std::runtime_error(SDL_GetError());
                if (trial(false, false, baseline.get()) != enhanced)
                    cpu.stop(cpu.eip, "Capturing reflection baseline changed original car color");
                const auto pixels = read_target(baseline.get(), surface_clip.w, surface_clip.h, false, 4);
                std::array<float, 256> srgb_to_linear{};
                for (unsigned i = 0; i < srgb_to_linear.size(); ++i)
                {
                    const float s = i / 255.f;
                    srgb_to_linear[i] = s <= .04045f ? s / 12.92f : std::pow((s + .055f) / 1.055f, 2.4f);
                }
                for (size_t i = 0; i < enhanced.size(); ++i)
                {
                    std::array<float, 4> recorded;
                    std::memcpy(recorded.data(), pixels.data() + 4 * i, sizeof(recorded));
                    for (unsigned channel = 0; channel < 3; ++channel)
                    {
                        const unsigned shift = 8 * (2 - channel); // B8G8R8A8 readback
                        const unsigned lit = (enhanced[i] >> shift) & 255, base = (without_cube[i] >> shift) & 255;
                        const float error = recorded[channel] - (srgb_to_linear[lit] - srgb_to_linear[base]);
                        // A clipped UNORM8 reference only bounds an HDR component on one side.
                        if (!std::isfinite(error) || (error < -.0091f && base < 255) || (error > .0091f && lit < 255))
                            cpu.stop(cpu.eip, "GPU reflection baseline differs from two-draw reference");
                    }
                }
                verified_race_cube_baseline = true;
                log << "GPU cubemap baseline matched two reference draws across " << enhanced.size() << " pixels.\n";
                log << "Original race car cubemap contributed to " << changed << " RGB pixels in "
                    << material.shader_name << " with matching alpha.\n" << std::flush;
            }
        }
        if (check_binding)
        {
            const auto reused = trial(false, true);
            if (enhanced != reused) cpu.stop(cpu.eip, "Ranged Xbox vertex binding differs from explicit offset");
            const auto visible = std::count_if(reused.begin(), reused.end(), [](uint32_t p) { return (p & 0xffffff) != 0; });
            if (visible >= 32)
            {
                verified_vertex_binding = true;
                log << "Ranged Xbox vertex binding matched explicit offset across " << reused.size()
                    << " pixels (" << visible << " colored), first vertex " << range_first << ".\n" << std::flush;
            }
        }
        if (check_held_cube)
        {
            for (unsigned i = first_reflection; i < material.sampler_count; ++i)
                std::swap(bindings[i].texture, live_cubes[i]);
            const auto live = trial();
            size_t changed = 0;
            for (size_t i = 0; i < live.size(); ++i)
                changed += ((live[i] ^ enhanced[i]) & 0xffffff) != 0;
            for (unsigned i = first_reflection; i < material.sampler_count; ++i)
                std::swap(bindings[i].texture, live_cubes[i]);
            if (changed)
            {
                compared_garage_reflections = true;
                log << "My Garage held reflection maps changed " << changed << " car pixels against live captures.\n" << std::flush;
            }
        }
        if (check_receiver_detail)
        {
            fragment[8][1] = 0;
            const auto base_only = trial();
            fragment[8][1] = 1;
            size_t changed = 0;
            for (size_t i = 0; i < enhanced.size(); ++i)
                changed += ((base_only[i] ^ enhanced[i]) & 0xffffff) != 0;
            if (changed)
            {
                verified_projector_detail = true;
                log << "Projected receiver detail changed " << changed << " RGB pixels.\n" << std::flush;
            }
        }
        if (check_projector)
        {
            fragment[8][2] = 0;
            const auto unlit = trial();
            fragment[8][2] = 1;
            size_t changed = 0;
            for (size_t i = 0; i < enhanced.size(); ++i)
                changed += ((unlit[i] ^ enhanced[i]) & 0xffffff) != 0;
            if (changed)
            {
                verified_projector = true;
                log << "Xbox headlight volume changed " << changed << " RGB pixels on the receiver.\n" << std::flush;
            }
        }
        if (check_spot)
        {
            std::array<float, 8> types;
            for (unsigned i = 0; i < active_lights; ++i)
            {
                auto& type = constants.lights[i].direction[3];
                types[i] = type;
                if (type == 3) type = 2;
            }
            const auto point_lit = trial();
            for (unsigned i = 0; i < active_lights; ++i) constants.lights[i].direction[3] = types[i];
            size_t changed = 0;
            for (size_t i = 0; i < enhanced.size(); ++i)
                changed += ((point_lit[i] ^ enhanced[i]) & 0xffffff) != 0;
            if (changed)
            {
                verified_spot_cone = true;
                log << "Xbox spotlight cone changed " << changed << " RGB pixels on the same draw.\n" << std::flush;
            }
        }
        if (check_normal_strip || compare_color)
        {
            const auto expanded = trial(true);
            if (expanded != enhanced) cpu.stop(cpu.eip, "Packed GPU output differs from expanded vertices");
            const auto visible = std::count_if(expanded.begin(), expanded.end(), [](uint32_t p) { return (p & 0xffffff) != 0; });
            if (indexed_strip && visible >= 32 && !verified_gpu_indices[packed_normal])
            {
                verified_gpu_indices[packed_normal] = true;
                log << "Native GPU indices matched expanded " << (packed_normal ? "normal" : "color")
                    << " strip across " << visible << " colored pixels (" << count << " indices, "
                    << upload_count << " source records).\n" << std::flush;
            }
            if (indexed_strip && visible >= 32 && !verified_dense_indices[packed_normal] &&
                upload_count * vertex_stride + input_count * sizeof(uint16_t) >= input_count * vertex_stride)
            {
                verified_dense_indices[packed_normal] = true;
                log << "Dense-span GPU indices matched expanded " << (packed_normal ? "normal" : "color")
                    << " strip across " << visible << " colored pixels (" << input_count << " indices, "
                    << upload_count << " source records).\n" << std::flush;
            }
            if (compare_color && fragmented_strip && visible >= 32)
            {
                verified_fragmented_color = true;
                log << "Fragmented color strip matched expanded GPU output for " << count << " vertices.\n" << std::flush;
            }
            if (check_normal_strip && visible >= 32)
            {
                verified_normal_strip = true;
                if (fragmented_strip && !verified_fragmented_normals)
                {
                    verified_fragmented_normals = true;
                    log << "Fragmented normal strip matched expanded GPU output for " << count << " vertices.\n";
                }
                log << "Packed normal strip matched expanded GPU output across " << expanded.size()
                    << " pixels (" << visible << " colored), " << count << " vertices.\n" << std::flush;
            }
        }
        if (check_track)
        {
            constants.lighting_options[0] &= ~8u;
            const auto original = trial();
            constants.lighting_options[0] |= 8u;
            size_t changed = 0;
            for (size_t i = 0; i < enhanced.size(); ++i)
                changed += ((original[i] ^ enhanced[i]) & 0xffffff) != 0;
            if (changed >= 32)
            {
                if (lighting_alias)
                {
                    lighting_alias = nullptr;
                    if (trial() != enhanced) cpu.stop(cpu.eip, "Shared and separate course lighting uniforms differ");
                    lighting_alias = share_vertex_uniform;
                    log << "Shared and separate lighting uniforms matched across " << enhanced.size()
                        << " pixels on a lit course mesh.\n" << std::flush;
                }
                verified_track_lighting = true;
                log << "Per-pixel course lighting changed " << changed << " RGB pixels using " << active_lights
                    << " original lights on the same indexed mesh.\n" << std::flush;
            }
        }
        if (check_material)
        {
            constants.pbr = {};
            const auto original = trial();
            unsigned changed = 0;
            for (size_t i = 0; i < enhanced.size(); ++i)
                changed += ((original[i] ^ enhanced[i]) & 0xffffff) != 0;
            if (changed)
            {
                verified_pbr = true;
                log << "Xbox reviewed PBR texture " << reviewed_texture << " changed " << changed
                    << " RGB pixels on the same indexed mesh.\n" << std::flush;
            }
        }
    }
    if (count_visibility)
    {
        if (!visibility_bounds.w) visibility_bounds = clip;
        else SDL_GetRectUnion(&visibility_bounds, &clip, &visibility_bounds);
        ++visibility_draws;
        return;
    }
    const bool want_scene = (fixed && !hud_overlay_pass) || preview || points || projected_texture;
    if (want_scene != cached_color_target_scene)
    {
        if (want_scene) scene_images.insert(color_target);
        else scene_images.erase(color_target);
        cached_color_target_scene = want_scene;
    }
    if (!cached_color_target_depth_ready &&
        ((use_mirror && temporal_provider != "off") || use_motion_blur || use_dof || use_exposure || use_shafts || use_shadows || use_rtgi || use_gtao || use_ssr || use_pbr || use_modern_headlights() || check_geometry || showroom_ao_probe || garage_capture) &&
        fixed && !hud_overlay_pass && depth_target && draw_depth.enable_depth_write && !mirror_active &&
        !surface_clip.x && !surface_clip.y && surface_clip.w >= 640 && surface_clip.h >= 480)
    {
        auto image = scene_depths.find(color_target);
        if (image == scene_depths.end())
        {
            const auto scene = cpu.rd32(0x51fc60);
            const bool race = is_course_scene(scene) && course_renderer_entered && !cpu.rd32(0x4e42f4);
            const bool parked_car = scene < 3u && ((use_mirror && temporal_provider != "off") || use_dof || use_shadows || use_rtgi || use_gtao || use_ssr || showroom_ao_probe || garage_capture) &&
                indexed_car && original_material && lighting;
            // D3DDevice_GetTransform(1) reads the SDK projection after 0x16f650
            // has applied the Xbox Z convention. Keep it paired with this image.
            const uint32_t projection = cpu.rd32(0x214f88) + 0xca0;
            const float m10 = cpu.rdf32(projection + 40), m11 = cpu.rdf32(projection + 44);
            const float m14 = cpu.rdf32(projection + 56), m15 = cpu.rdf32(projection + 60);
            const std::array<float, 4> clip_z_w = rev_z
                ? std::array<float, 4>{float(double(m11) - double(m10)), m11, float(double(m15) - double(m14)), m15}
                : std::array<float, 4>{m10, m11, m14, m15};
            if ((race || parked_car) && clip_z_w[1] && !clip_z_w[3])
            {
                static bool logged_first_3d_milestone = false;
                if (!logged_first_3d_milestone)
                {
                    logged_first_3d_milestone = true;
                    char milestone[128]{};
                    std::snprintf(milestone, sizeof(milestone),
                                  "First 3D scene draw: %dx%d (%ux, %s)",
                                  surface_clip.w * int(scale), surface_clip.h * int(scale),
                                  scale, race ? "race" : "car/showroom");
                    sgt::host::crash_context(milestone);
                }
                if (race && !logged_scene_extent)
                {
                    log << "Race scene raster " << surface_clip.w * scale << 'x' << surface_clip.h * scale
                        << " (" << scale << "x).\n" << std::flush;
                    logged_scene_extent = true;
                }
                sample_scene_camera(cpu, race);
                image = scene_depths.emplace(color_target, SceneDepth{depth_target, clip_z_w, parked_car}).first;
            }
        }
        if ((use_shadows || use_shafts || use_pbr || use_gtao || use_rtgi) && image != scene_depths.end() &&
            image->second.texture == depth_target && !image->second.key_light[3])
        {
            // Prefer authoritative un-premultiplied stage lighting (0x447eac / 0x523960 / device+0x7ac)
            // so shadows, contact shadows, CORTAO, RTGI, and volumetric shafts never inherit
            // material.Diffuse-corrupted shader_lights values.
            if (stage_lighting.valid)
            {
                const float shadow_scale = std::clamp(stage_lighting.shadow_strength / 0.7f, 0.55f, 1.15f) *
                                           (stage_lighting.is_night ? 0.55f : 1.0f);
                const float direct_weight = std::clamp(stage_lighting.direct_share * shadow_scale, 0.12f, 0.95f);
                image->second.key_light = {stage_lighting.sun_eye_dir[0], stage_lighting.sun_eye_dir[1], stage_lighting.sun_eye_dir[2], direct_weight};
                image->second.sun_radiance = {stage_lighting.sun_diffuse[0], stage_lighting.sun_diffuse[1], stage_lighting.sun_diffuse[2], stage_lighting.sun_strength};
                last_course_key_light = image->second.key_light;
                last_course_sun_radiance = image->second.sun_radiance;
            }
            else if (active_lights)
            {
                const auto luminance = [](const float* rgb) {
                    return .2126f * rgb[0] + .7152f * rgb[1] + .0722f * rgb[2];
                };
                float strongest = 0, total = luminance(scene_ambient.data());
                for (unsigned i = 0; i < active_lights; ++i)
                {
                    const auto& light = shader_lights[i];
                    const float strength = luminance(light.diffuse.data());
                    total += strength + luminance(light.ambient.data());
                    if (light.direction[3] == 1 && strength > strongest)
                    {
                        strongest = strength;
                        image->second.key_light = light.direction;
                        image->second.sun_radiance = light.diffuse;
                    }
                }
                if (strongest > 0 && total > 0)
                {
                    image->second.key_light[3] = strongest / total;
                    last_course_key_light = image->second.key_light;
                    last_course_sun_radiance = image->second.sun_radiance;
                }
            }
        }
        if (image != scene_depths.end() && (!(use_shadows || use_shafts || use_pbr || use_gtao || use_rtgi) || image->second.key_light[3]))
            cached_color_target_depth_ready = true;
    }
    ++*bound_color_revision;
    if (!before.empty())
    {
        const auto after = read_target(color_target, surface_clip.w, surface_clip.h);
        size_t changed = 0;
        for (size_t i = 0; i < before.size(); ++i)
            if ((before[i] ^ after[i]) & 0xffffff) ++changed;
        if (changed)
        {
            if (check_wheel && changed >= 4)
            {
                // Confirm the four-channel wheel input at a pixel which this exact
                // draw changed on the main color target, with its original depth still bound.
                const auto mismatch = std::mismatch(before.begin(), before.end(), after.begin(),
                    [](uint32_t a, uint32_t b) { return ((a ^ b) & 0xffffff) == 0; });
                const size_t pixel = size_t(mismatch.first - before.begin());
                const unsigned x = unsigned(pixel % surface_clip.w) * scale + scale/2;
                const unsigned y = unsigned(pixel / surface_clip.w) * scale + scale/2;
                struct WheelMaskConstants
                {
                    std::array<float, 4> size_scale, bias;
                    std::array<float, 16> composite;
                    std::array<float, 4> offset, fixed_transform, origin, motion_jitter;
                } wheel_constants{
                    constants.size_scale, constants.bias,
                    direct_table ? draw_composite : constants.composite,
                    direct_table ? viewport_offset : constants.offset,
                    constants.fixed_transform, constants.origin, constants.motion_jitter};
                const auto plane = sample_wheel_mask(pipeline_for(packed_normal, true), depth, bounds, clip,
                    &wheel_constants, sizeof(wheel_constants), vertex_offset, uint32_t(count), wheel_id, wheel->delta, x, y);
                if (plane[3] == wheel_id)
                {
                    if (!std::isfinite(plane[0]) || !std::isfinite(plane[1]) || !std::isfinite(plane[2]) ||
                        plane[2] != wheel->delta)
                        cpu.stop(cpu.eip, "Xbox wheel mask lost its plane or spin delta");
                    log << "Depth-tested wheel mask at (" << x << ", " << y << "): wheel " << wheel_id
                        << ", plane (" << plane[0] << ", " << plane[1] << "), delta " << plane[2] << " rad.\n";
                    log << "Original rotating wheel draw changed " << changed << " RGB pixels, owner " << indexed_mesh.owner
                        << ", corner " << indexed_mesh.wheel << ", model " << indexed_mesh.model << ", rotation "
                        << indexed_mesh.spin << " rad.\n" << std::flush;
                    verified_wheel = true;
                }
            }
            if (check_color_strip)
            {
                log << "Packed color strip changed " << changed << " RGB pixels using " << count
                    << " original 28-byte vertices.\n" << std::flush;
                verified_color_strip = true;
            }
            if (check_paint)
            {
                verified_road_paint = true;
                log << "Grounded original road paint changed " << changed << " RGB pixels, maximum adjustment "
                    << paint->displacement << " m.\n" << std::flush;
            }
            if (check_projected_draw)
            {
                verified_projected_draw = true;
                log << "Xbox projected texture program 0x49cf24 changed " << changed << " RGB pixels.\n" << std::flush;
            }
            if (check_point_draw)
            {
                log << "Xbox point sprites changed " << changed << " RGB pixels from " << input_count
                    << " original vertices.\n" << std::flush;
                verified_point_draw = true;
            }
            if (check_race_draw)
            {
                verified_race_draw = true;
                log << "Xbox race geometry changed " << changed << " RGB pixels after course draw entry.\n" << std::flush;
            }
            if (check_showroom)
            {
                verified_showroom = true;
                log << "Career showroom " << (material.planar_pair_before_texture ? "two reflections then UV" : material.three_planar ? "three-planar" : material.reflected_base ? "planar and cube" : "cube") << " material changed " << changed << " RGB pixels.\n" << std::flush;
            }
            if (check_detail)
            {
                detail_verified = true;
                log << (material.double_detail ? "Doubled base RGB with detail modulation changed " : "Two-stage detail modulation changed ")
                    << changed << " RGB pixels.\n" << std::flush;
            }
            if (check_detail_reflections)
            {
                verified_detail_reflections = true;
                log << "Two UV textures and two " << (material.planar_detail_reflections ? "planar" : "cube")
                    << " reflections changed " << changed << " RGB pixels.\n" << std::flush;
            }
            if (check_late_reflection_pair)
            {
                verified_late_pair = true;
                log << (material.planar_reflections ? "Career T2/T3 planar reflection draw changed " : "Career T2/T3 reflection draw changed ")
                    << changed << " RGB pixels.\n" << std::flush;
            }
            if (check_ending_ramp)
            {
                ending_ramp_pending = false;
                log << "Ending color ramp changed " << changed << " RGB pixels at weight " << fragment[4][0] << ".\n" << std::flush;
            }
            if (check_double_rgb)
            {
                verified_double_rgb = true;
                log << "Double-modulated course material changed " << changed << " RGB pixels.\n" << std::flush;
            }
            if (check_cube_pair_alpha)
            {
                verified_cube_pair_alpha = true;
                log << "Career secondary-alpha cube pair changed " << changed << " RGB pixels.\n" << std::flush;
            }
            if (check_planar_pair)
            {
                verified_planar_pair = true;
                log << "Watch preview planar reflections changed " << changed << " RGB pixels.\n" << std::flush;
            }
            if (fixed) verified_draw = true;
            if (fixed) log << (material.planar_reflections ? "Xbox planar reflection draw changed " : material.reflections ? "Xbox cube reflection draw changed " : lighting ? "Xbox lit draw changed " :
                    "Xbox fixed-function draw changed ")
                << changed << " RGB pixels from "
                << input_count << " vertices.\n" << std::flush;
        }
    }
    if (primitive == 8 && format == 0x0f29 && !captured_font_frame && SDL_getenv("SGT_CAPTURE_FONT_PPM"))
        pending_font_frame = true;
    if (!logged_textured_draw)
    {
        log << "Xbox GPU submitted the first inline textured triangle strip.\n" << std::flush;
        logged_textured_draw = true;
    }
}

std::array<float, 4> XboxGraphics::sample_wheel_mask(SDL_GPUGraphicsPipeline* pipeline, const SDL_GPUDepthStencilTargetInfo& depth,
    const SDL_Rect& bounds, const SDL_Rect& clip, const void* constants, Uint32 uniform_bytes,
    unsigned vertex_offset, unsigned count, unsigned wheel_id, float delta, unsigned x, unsigned y)
{
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = bounds.w;
    info.height = bounds.h;
    info.layer_count_or_depth = info.num_levels = 1;
    const auto release = [this](SDL_GPUTexture* t) { SDL_ReleaseGPUTexture(device, t); };
    std::unique_ptr<SDL_GPUTexture, decltype(release)> mask_texture(SDL_CreateGPUTexture(device, &info), release);
    if (!mask_texture) throw std::runtime_error(SDL_GetError());
    auto* cmd = acquire_commands();
    if (!cmd) throw std::runtime_error(SDL_GetError());
    SDL_GPUColorTargetInfo target{};
    target.texture = mask_texture.get();
    target.load_op = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    auto mask_depth = depth;
    mask_depth.load_op = mask_depth.stencil_load_op = SDL_GPU_LOADOP_LOAD;
    auto* pass = SDL_BeginGPURenderPass(cmd, &target, 1, &mask_depth);
    if (!pass)
    {
        SDL_CancelGPUCommandBuffer(cmd);
        throw std::runtime_error(SDL_GetError());
    }
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    const SDL_GPUBufferBinding binding{mesh_buffer, vertex_offset};
    SDL_BindGPUVertexBuffers(pass, 0, &binding, 1);
    const SDL_GPUViewport viewport{float(bounds.x), float(bounds.y), float(bounds.w), float(bounds.h), 0, 1};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_SetGPUScissor(pass, &clip);
    SDL_PushGPUVertexUniformData(cmd, 0, constants, uniform_bytes);
    const std::array<float, 4> spin{delta, float(wheel_id), 0, 0};
    SDL_PushGPUFragmentUniformData(cmd, 0, spin.data(), sizeof(spin));
    if (strip_indices.empty()) SDL_DrawGPUPrimitives(pass, count, 1, 0, 0);
    else
    {
        const SDL_GPUBufferBinding indices{strip_index_buffer, 0};
        SDL_BindGPUIndexBuffer(pass, &indices, SDL_GPU_INDEXELEMENTSIZE_16BIT);
        SDL_DrawGPUIndexedPrimitives(pass, count, 1, strip_first_index, 0, 0);
    }
    SDL_EndGPURenderPass(pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) throw std::runtime_error(SDL_GetError());
    const auto sample = read_target(mask_texture.get(), 1, 1, false, 4, x, y);
    std::array<float, 4> plane;
    std::memcpy(plane.data(), sample.data(), sizeof(plane));
    return plane;
}

SDL_GPUSampler* XboxGraphics::point_sampler()
{
    if (!mirror_point)
    {
        SDL_GPUSamplerCreateInfo sampler{};
        sampler.min_filter = sampler.mag_filter = SDL_GPU_FILTER_NEAREST;
        sampler.address_mode_u = sampler.address_mode_v = sampler.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        mirror_point = SDL_CreateGPUSampler(device, &sampler);
        if (!mirror_point) throw std::runtime_error(SDL_GetError());
    }
    return mirror_point;
}

void XboxGraphics::begin_mirror(uint32_t mask)
{
    const unsigned width = unsigned(mirror_view.w) * mirror_scale, height = unsigned(mirror_view.h) * mirror_scale;
    if (mirror_width != width || mirror_height != height ||
        mirror_color_format != color_format || mirror_depth_format != depth_format)
    {
        if (mirror_color) SDL_ReleaseGPUTexture(device, mirror_color);
        if (mirror_depth) SDL_ReleaseGPUTexture(device, mirror_depth);
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.layer_count_or_depth = desc.num_levels = 1;
        desc.width = width;
        desc.height = height;
        desc.format = color_format;
        desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        mirror_color = SDL_CreateGPUTexture(device, &desc);
        desc.format = depth_format;
        desc.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        mirror_depth = SDL_CreateGPUTexture(device, &desc);
        if (!mirror_color || !mirror_depth) throw std::runtime_error(SDL_GetError());
        if (mirror_color_format != color_format || mirror_depth_format != depth_format)
        {
            if (mirror_resolve) SDL_ReleaseGPUGraphicsPipeline(device, mirror_resolve);
            mirror_resolve = nullptr;
        }
        mirror_width = width;
        mirror_height = height;
        mirror_color_format = color_format;
        mirror_depth_format = depth_format;
    }
    if (!screen_pipeline) create_screen_pipeline();
    point_sampler();
    if (!mirror_resolve)
    {
        auto vertex = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
        auto fragment = load_shader(device, "xbox_mirror_resolve", SDL_GPU_SHADERSTAGE_FRAGMENT, 2, 1);
        SDL_GPUColorTargetDescription color{};
        color.format = color_format;
        SDL_GPUGraphicsPipelineCreateInfo pipeline{};
        pipeline.vertex_shader = vertex.get();
        pipeline.fragment_shader = fragment.get();
        pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        pipeline.target_info.num_color_targets = 1;
        pipeline.target_info.color_target_descriptions = &color;
        pipeline.target_info.has_depth_stencil_target = true;
        pipeline.target_info.depth_stencil_format = depth_format;
        pipeline.depth_stencil_state.enable_depth_test = pipeline.depth_stencil_state.enable_depth_write = true;
        pipeline.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
        mirror_resolve = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
        if (!mirror_resolve) throw std::runtime_error(SDL_GetError());
    }
    if (interp_recording_active() && is_guest_surface_recordable(color_target))
    {
        XboxInterpMirrorBeginOp mop{};
        mop.dest_color = color_target;
        mop.dest_depth = depth_target;
        mop.color_format = color_format;
        mop.depth_format = depth_format;
        mop.mirror_view = mirror_view;
        mop.mirror_width = width;
        mop.mirror_height = height;
        mop.mask = mask;
        mop.clear_color = unpack_clear_color();
        mop.clear_depth = unpack_clear_depth();
        mop.clear_stencil = uint8_t(clear_zstencil);
        record_interp_mirror_begin(mop);
        mirror_destination = color_target;
        mirror_destination_depth = depth_target;
        mirror_drew = false;
        mirror_active = true;
        return;
    }
    SDL_GPUColorTargetInfo color{};
    color.texture = mirror_color;
    color.load_op = SDL_GPU_LOADOP_CLEAR;
    color.store_op = SDL_GPU_STOREOP_STORE;
    color.clear_color = unpack_clear_color();
    SDL_GPUDepthStencilTargetInfo depth{};
    depth.texture = mirror_depth;
    depth.load_op = SDL_GPU_LOADOP_CLEAR;
    depth.stencil_load_op = (mask & 2) ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_DONT_CARE;
    depth.store_op = depth.stencil_store_op = SDL_GPU_STOREOP_STORE;
    depth.clear_depth = unpack_clear_depth();
    depth.clear_stencil = uint8_t(clear_zstencil);
    auto* command = draw_commands();
    auto* pass = SDL_BeginGPURenderPass(command, &color, 1, &depth);
    if (!pass) throw std::runtime_error(SDL_GetError());
    SDL_EndGPURenderPass(pass);
    mirror_destination = color_target;
    mirror_destination_depth = depth_target;
    mirror_drew = false;
    mirror_active = true;
}

// Preserve the HDR scene under additive instrument layers. The Xbox UNORM
// target saturated those layers at white after blending. MIN restores that
// ceiling wherever the underlying scene was SDR and preserves brighter pixels.
void XboxGraphics::remember_hud_background(SDL_GPUCommandBuffer* command, SDL_GPUTexture* target, SDL_Rect area)
{
    if (!hud_background || area.w != hud_area.w || area.h != hud_area.h)
    {
        if (hud_background) SDL_ReleaseGPUTexture(device, hud_background);
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = rgba_target_format;
        desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = area.w;
        desc.height = area.h;
        desc.layer_count_or_depth = desc.num_levels = 1;
        hud_background = SDL_CreateGPUTexture(device, &desc);
        if (!hud_background) throw std::runtime_error(SDL_GetError());
    }
    if (!hud_limit)
    {
        auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
        auto fs = load_shader(device, "xbox_hud_limit", SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 0);
        SDL_GPUColorTargetDescription color{};
        color.format = rgba_target_format;
        auto& limit_blend = color.blend_state;
        limit_blend.enable_blend = limit_blend.enable_color_write_mask = true;
        limit_blend.color_write_mask = SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B;
        limit_blend.color_blend_op = limit_blend.alpha_blend_op = SDL_GPU_BLENDOP_MIN;
        limit_blend.src_color_blendfactor = limit_blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        limit_blend.src_alpha_blendfactor = limit_blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        SDL_GPUGraphicsPipelineCreateInfo p{};
        p.vertex_shader = vs.get();
        p.fragment_shader = fs.get();
        p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        p.target_info.color_target_descriptions = &color;
        p.target_info.num_color_targets = 1;
        hud_limit = SDL_CreateGPUGraphicsPipeline(device, &p);
        if (!hud_limit) throw std::runtime_error(SDL_GetError());
    }
    SDL_GPUTextureLocation from{}, to{};
    from.texture = target;
    from.x = area.x;
    from.y = area.y;
    to.texture = hud_background;
    auto* copy = SDL_BeginGPUCopyPass(command);
    if (!copy) throw std::runtime_error(SDL_GetError());
    SDL_CopyGPUTextureToTexture(copy, &from, &to, area.w, area.h, 1, false);
    SDL_EndGPUCopyPass(copy);
    hud_area = area;
}

void XboxGraphics::finish_hud()
{
    limit_hud = false;
    SDL_GPUColorTargetInfo target{};
    target.texture = mesh_color;
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    auto* pass = SDL_BeginGPURenderPass(pending_draws, &target, 1, nullptr);
    if (!pass) throw std::runtime_error(SDL_GetError());
    SDL_BindGPUGraphicsPipeline(pass, hud_limit);
    SDL_GPUViewport viewport{float(hud_area.x), float(hud_area.y), float(hud_area.w), float(hud_area.h), 0, 1};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_GPUTextureSamplerBinding binding{hud_background, point_sampler()};
    SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

void XboxGraphics::finish_mirror()
{
    if (!mirror_active) return;
    mirror_active = false;
    if (interp_recording_active())
    {
        XboxInterpMirrorEndOp mop{};
        mop.dest_color = mirror_destination;
        mop.dest_depth = mirror_destination_depth;
        mop.mirror_view = mirror_view;
        mop.mirror_width = mirror_width;
        mop.mirror_height = mirror_height;
        record_interp_mirror_end(mop);
        return;
    }
    // Resolve both attachments. Subsequent Xbox draws can still depth-test
    // against the rear scene before the race controller clears depth again.
    SDL_GPUColorTargetInfo color{};
    color.texture = mirror_destination;
    color.load_op = SDL_GPU_LOADOP_LOAD;
    color.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPUDepthStencilTargetInfo depth{};
    depth.texture = mirror_destination_depth;
    depth.load_op = depth.stencil_load_op = SDL_GPU_LOADOP_LOAD;
    depth.store_op = depth.stencil_store_op = SDL_GPU_STOREOP_STORE;
    auto* cmd = draw_commands();
    auto* pass = SDL_BeginGPURenderPass(cmd, &color, 1, &depth);
    if (!pass) throw std::runtime_error(SDL_GetError());
    const auto area = raster_rect(mirror_view, mirror_destination);
    const SDL_GPUViewport viewport{float(area.x), float(area.y), float(area.w), float(area.h), 0, 1};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_SetGPUScissor(pass, &area);
    SDL_BindGPUGraphicsPipeline(pass, mirror_resolve);
    const SDL_GPUTextureSamplerBinding sources[]{{mirror_color, screen_sampler}, {mirror_depth, mirror_point}};
    SDL_BindGPUFragmentSamplers(pass, 0, sources, 2);
    const std::array<float, 4> resolve_extents{float(mirror_width), float(mirror_height), float(area.w), float(area.h)};
    SDL_PushGPUFragmentUniformData(cmd, 0, resolve_extents.data(), sizeof(resolve_extents));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    verified_mirror_resolve = mirror_drew;
}

void XboxGraphics::clear_region(uint32_t mask, int aux_target)
{
    if (interp_recording_active() && aux_target == 0 && is_guest_surface_recordable(color_target))
    {
        XboxInterpClearOp cop{};
        cop.color_target = color_target;
        cop.depth_target = depth_target;
        cop.color_format = color_format;
        cop.depth_format = depth_format;
        cop.mask = mask;
        cop.clear_color = unpack_clear_color();
        cop.clear_depth = unpack_clear_depth();
        cop.clear_stencil = uint8_t(clear_zstencil);
        cop.partial = true;
        cop.is_mirror = mirror_active || (mirror_view.w && SDL_RectsEqual(&clear_rect, &mirror_view));
        cop.clear_rect = clear_rect;
        record_interp_clear(cop);
    }
    const auto channels = (mask >> 4) & 15;
    const auto target_format = aux_target == 1 ? SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT :
                               (aux_target == 2 || aux_target == 3 || aux_target == 4) ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT : color_format;
    auto& pipeline = clear_pipelines[mask | (uint32_t(target_format) << 16) | (uint32_t(depth_format) << 8)];
    if (!pipeline)
    {
        auto vert = load_shader(device, "xbox_clear", SDL_GPU_SHADERSTAGE_VERTEX, 0);
        auto frag = load_shader(device, channels ? "xbox_clear" : "xbox_shadow_depth", SDL_GPU_SHADERSTAGE_FRAGMENT, 0, channels ? 1u : 0u);
        SDL_GPUGraphicsPipelineCreateInfo desc{};
        desc.vertex_shader = vert.get();
        desc.fragment_shader = frag.get();
        desc.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        SDL_GPUColorTargetDescription color{};
        color.format = target_format;
        color.blend_state.enable_color_write_mask = true;
        color.blend_state.color_write_mask = static_cast<SDL_GPUColorComponentFlags>(channels);
        if (channels)
        {
            desc.target_info.num_color_targets = 1;
            desc.target_info.color_target_descriptions = &color;
        }
        if (mask & 3)
        {
            desc.target_info.has_depth_stencil_target = true;
            desc.target_info.depth_stencil_format = depth_format;
            auto& state = desc.depth_stencil_state;
            state.enable_depth_test = state.enable_depth_write = (mask & 1) != 0;
            state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
            state.enable_stencil_test = (mask & 2) != 0;
            state.write_mask = state.compare_mask = 0xff;
            state.front_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
            state.front_stencil_state.pass_op = SDL_GPU_STENCILOP_REPLACE;
            state.front_stencil_state.fail_op = state.front_stencil_state.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
            state.back_stencil_state = state.front_stencil_state;
        }
        pipeline = SDL_CreateGPUGraphicsPipeline(device, &desc);
        if (!pipeline) throw std::runtime_error(SDL_GetError());
    }
    SDL_GPUColorTargetInfo color{};
    color.texture = aux_target == 1 ? race_baseline : aux_target == 2 ? pbr_spec_target : aux_target == 3 ? scene_velocity : aux_target == 4 ? ssr_surface_target : color_target;
    color.load_op = SDL_GPU_LOADOP_LOAD;
    color.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPUDepthStencilTargetInfo depth{};
    depth.texture = depth_target;
    depth.load_op = depth.stencil_load_op = SDL_GPU_LOADOP_LOAD;
    depth.store_op = depth.stencil_store_op = SDL_GPU_STOREOP_STORE;
    auto* command = draw_commands();
    auto* pass = SDL_BeginGPURenderPass(command, channels ? &color : nullptr, channels ? 1 : 0, (mask & 3) ? &depth : nullptr);
    if (!pass)
    {
        const std::string error = SDL_GetError();
        cancel_draws();
        throw std::runtime_error(error);
    }
    const float z[] = {unpack_clear_depth(), 0, 0, 0};
    const auto rgba = aux_target == 1 ? SDL_FColor{0, 0, 0, -1} : (aux_target == 2 || aux_target == 3 || aux_target == 4) ? SDL_FColor{0, 0, 0, 0} : unpack_clear_color();
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    const auto clip = raster_rect(clear_rect, aux_target == 1 ? baseline_source : aux_target == 2 ? pbr_spec_source : aux_target == 3 ? velocity_source : aux_target == 4 ? ssr_surface_source : channels ? color_target : depth_target);
    SDL_SetGPUScissor(pass, &clip);
    SDL_SetGPUStencilReference(pass, uint8_t(clear_zstencil));
    SDL_PushGPUVertexUniformData(command, 0, z, sizeof(z));
    if (channels) SDL_PushGPUFragmentUniformData(command, 0, &rgba, sizeof(rgba));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    if (++pending_draw_count >= max_draws_per_submission) submit_draws();
    if (channels && !aux_target) ++texture_revisions[color_target];
}
