// Reuses finished car draws. The title submits the same car materials every frame
// and normally only their pose, lights and motion change. A match here skips the
// Xbox material setup and the draw preparation, and refreshes just those values.
#define NOMINMAX
#include "render/xbox_graphics.h"
#include "render/xbox_interpolation.h"
#include "xbox/memory.h"
#include "xbox/fixed_transforms.h"
#include "x86_ops.h"
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>

namespace
{
constexpr size_t car_material_slots = 4096;
constexpr size_t max_car_materials = car_material_slots * 3 / 4;
constexpr uint32_t max_mesh_records = 32;
constexpr size_t max_repeats = 8;
// Every saved draw takes the full path again after this many frames, so state
// missing from the comparison cannot stay wrong.
constexpr uint64_t refresh_frames = 48;

uint64_t mix_key(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    return x ^ (x >> 33);
}
}

bool XboxGraphics::read_car_material_inputs(Cpu& cpu, uint32_t material, const XboxCarMesh& mesh, CarMaterialInputs& out)
{
    out.size = 0;
    const auto add = [&](const void* data, size_t size)
    {
        std::memcpy(out.bytes.data() + out.size, data, size);
        out.size += uint32_t(size);
    };
    const auto add_guest = [&](uint32_t address, size_t size) { add(cpu.host(address), size); };
    const auto add_value = [&](const auto& value) { add(&value, sizeof(value)); };

    const uint32_t records = cpu.rd32(material + 0x78);
    if (!records || records > max_mesh_records) return false;
    add_guest(material, 0xe8);
    add_guest(cpu.rd32(material + 0x7c), records * 0x48);

    // Title and SDK state that a car material uses but does not set itself.
    add_value(uint32_t(cpu.rd8(0x628d19)));
    for (const uint32_t address : {0x62b608u, 0x6317d8u, 0x6317dcu, 0x5230d0u, 0x214dfcu, 0x631c84u, 0x51fc60u, 0x4e42f4u,
                                   0x214ebcu, 0x214f14u, 0x214f24u, 0x214f28u})
        add_value(cpu.rd32(address));
    add_guest(0x214e60, 24); // fog enable, mode, start, end, density, range
    if (mesh.owner < 16) add_value(cpu.rd32(0x523338u + mesh.owner * 4u));

    const auto paint = resolve_custom_car_paint(cpu, material);
    add_value(uint32_t(paint.active));
    if (paint.active)
        for (const float value : {paint.r, paint.g, paint.b, paint.amb_r, paint.amb_g, paint.amb_b, paint.spec_r, paint.spec_g, paint.spec_b,
                                  paint.roughness, paint.metallic, paint.clear_coat, paint.clear_coat_roughness})
            add_value(value);

    add_value(color_target);
    add_value(depth_target);
    add_value(surface_clip);
    add_value(window_clip);
    add_value(viewport_offset);
    add_value(depth_clip[1]); // the near value moves every frame and no draw uses it
    add_value(eye_position);
    add_value(fog_color);
    add_value(static_cache_generation);
    add_value(guest_memory->dma_mapping_revision());
    uint32_t options = 0;
    for (const bool option : {use_shadows, use_rtgi, use_gtao, use_ssr, use_pbr, use_motion_blur, use_mirror, use_projector, use_track_lighting,
                              use_hd_textures, use_factory_paints, anisotropic_filtering, live_reflections, infinite_texgen_viewer,
                              extended_scene_active(), sgt::host::frame_generation::active(), temporal_provider != "off",
                              stage_lighting.from_course_table && stage_lighting.has_headlights, course_shadow_cache.valid})
        options = options * 2 + option;
    add_value(options);
    return true;
}

void XboxGraphics::update_car_transform(Cpu& cpu)
{
    const uint32_t dev = cpu.rd32(0x214f88);
    std::array<float, 48> source;
    std::memcpy(source.data(), cpu.host(dev + 0xde0), 64);
    std::memcpy(source.data() + 16, cpu.host(dev + 0xc60), 64);
    std::memcpy(source.data() + 32, cpu.host(dev + 0x980), 64);
    auto& cached = car_transform;
    if (!cached.valid || std::memcmp(source.data(), cached.source.data(), sizeof(source)))
    {
        cached.source = source;
        cached.valid = xbox_services::compute_fixed_transforms(cpu, dev, true, cached.model_view.data(), cached.inverse.data(), cached.composite.data());
    }
}

void XboxGraphics::update_car_light_geometry(Cpu& cpu)
{
    const uint32_t dev = cpu.rd32(0x214f88);
    auto& lights = car_lights;
    CarLightGeometry::Source source{};
    source.mask = cpu.rd32(dev + 0x7cc);
    std::memcpy(source.view.data(), cpu.host(dev + 0xc60), 64);
    std::memcpy(source.slots.data(), cpu.host(dev + 0x7ac), 32);
    for (unsigned i = 0; i < 8; ++i)
        if (((source.mask >> (2 * i)) & 3) && source.slots[i])
            std::memcpy(source.lights[i].data(), cpu.host(source.slots[i]), sizeof(source.lights[i]));
    if (lights.valid && !std::memcmp(&source, &lights.source, sizeof(source))) return;
    lights.source = source;
    lights.valid = true;
    ++lights.revision;
    for (unsigned i = 0; i < 8; ++i)
    {
        if (!((source.mask >> (2 * i)) & 3) || !source.slots[i]) continue;
        lights.banks[i] = light_parameters[i];
        xbox_services::light_bank_geometry(source.lights[i].data(), source.view.data(), lights.banks[i].data());
    }
}

unsigned XboxGraphics::write_car_lights(const CarDraw& draw, bool suppress_spots, std::array<ShaderLight, 8>& out) const
{
    unsigned count = 0;
    for (unsigned i = 0; i < 8; ++i)
    {
        const unsigned type = (car_lights.source.mask >> (2 * i)) & 3;
        if (!type || (type == 3 && suppress_spots)) continue;
        auto bank = car_lights.banks[i];
        xbox_services::light_bank_colors(car_lights.source.lights[i].data(), draw.light_material.data(), draw.light_sources, bank.data());
        pack_shader_light(bank, type, out[count++]);
    }
    return count;
}

bool XboxGraphics::car_draw_current(Cpu& cpu, CarDraw& draw)
{
    // Indices outside the write barrier are compared with the copy that was uploaded.
    const auto indices_current = [&](auto& e)
    {
        if (!draw.guest_indices) return true;
        if (e.ib_protected) return range_pages_clean(e.ib_first_page, e.ib_last_page, e.ib_validated_write);
        return e.ib_shadow.size() == e.count && !std::memcmp(e.ib_shadow.data(), cpu.host(e.source), e.count * 2);
    };
    if (draw.expanded)
    {
        auto& e = *draw.expanded;
        if (e.serial != draw.geometry_serial || e.generation != static_cache_generation) return false;
        for (uint8_t i = 0; i < e.vb_range_count; ++i)
            if (!range_pages_clean(e.vb_ranges[i].first_page, e.vb_ranges[i].last_page, e.vb_ranges[i].validated_write)) return false;
        if (!indices_current(e)) return false;
    }
    else
    {
        auto& e = *draw.packed;
        if (e.serial != draw.geometry_serial || e.generation != static_cache_generation) return false;
        if (!range_pages_clean(e.vb_first_page, e.vb_last_page, e.vb_validated_write)) return false;
        if (!indices_current(e)) return false;
    }
    if (draw.has_rt)
    {
        const auto& mesh = interp.current->rt_dynamic_mesh;
        if (!rtgi || !rtgi->can_transform_meshes() || _MM_GET_ROUNDING_MODE() != _MM_ROUND_NEAREST ||
            mesh.positions.size() + draw.rt_positions->size() > mesh.max_vertices ||
            mesh.triangles() + draw.rt_indices->size() / 3 >= mesh.max_triangles)
            return false;
    }
    for (unsigned i = 0; i < draw.texture_count; ++i)
    {
        const auto& t = draw.textures[i];
        bool refreshed = false, rendered = false;
        auto* const texture = t.cube ? preview_cube(cpu, t.unit, !live_reflections, &refreshed, &rendered) : upload_guest_texture(cpu, t.unit);
        if (texture != t.texture || (t.cube && rendered != t.rendered_cube)) return false;
        if (t.stage_cube)
        {
            active_stage_env_cube = texture;
            active_stage_env_cube_frame = guest_frame;
        }
    }
    return true;
}

// Fills in everything that follows the pose. model_view, inverse_model_view and
// composite_matrix already hold this draw's transform.
void XboxGraphics::pose_car_draw(const Cpu& cpu, const CarDraw& draw, const DrawMotion& motion, float wheel_delta, PosedCarDraw& out)
{
    out.op = draw.op;
    out.entry = draw.entry;
    auto& op = out.op;
    auto& entry = out.entry;
    auto composite = composite_matrix;
    if (op.rev_z)
    {
        const auto reversed = reverse_depth_row(cpu, composite);
        op.has_proj_z = reversed.from_model_view;
        op.proj_m10 = reversed.m10;
        op.proj_m11 = reversed.m11;
        op.proj_m14 = reversed.m14;
        op.proj_w_scale = reversed.w_scale;
        op.depth_scale = reversed.depth_scale;
    }
    op.proj980_match = -1;
    op.curr_mv = model_view[0];
    op.curr_comp = composite;
    op.prev_mv = motion.prev_mv;
    op.prev_comp = motion.prev_comp;
    op.has_prev_mv = motion.has_prev_mv;
    op.is_static_world = motion.is_static_world;
    op.motion_layer = motion.resolved ? motion.layer : 0.f;
    op.wheel_delta_spin = wheel_delta;
    entry.composite = composite;
    if (draw.uses_model) entry.model = model_view[0];
    if (draw.uses_inverse) entry.inverse_model = inverse_model_view[0];
    entry.prev_uv_row0 = motion.prev_uv_row0;
    entry.prev_uv_row1 = motion.prev_uv_row1;
    entry.prev_w_row = motion.prev_w_row;
    entry.motion_jitter[3] = op.motion_layer;
    if (draw.has_caster)
    {
        out.caster = draw.caster;
        out.caster.curr_mv = op.curr_mv;
        out.caster.prev_mv = op.prev_mv;
        out.caster.has_prev_mv = op.has_prev_mv;
        out.caster.is_static_world = op.is_static_world;
        out.caster.wheel_delta_spin = op.wheel_delta_spin;
    }
}

void XboxGraphics::append_car_rt(const CarDraw& draw, const XboxInterpDrawOp& op)
{
    using namespace DirectX;
    XMFLOAT4X4 mv_t(op.curr_mv.data()), inv_v(current_inv_view.data()), world;
    const auto world_m = XMMatrixTranspose(XMLoadFloat4x4(&mv_t)) * XMLoadFloat4x4(&inv_v);
    if (XMMatrixIsNaN(world_m) || XMMatrixIsInfinite(world_m)) return;
    XMStoreFloat4x4(&world, world_m);
    auto& mesh = interp.current->rt_dynamic_mesh;
    XboxInterpRtChunk chunk{};
    chunk.first_vert = uint32_t(mesh.positions.size());
    chunk.first_tri = uint32_t(mesh.triangles());
    mesh.append(*draw.rt_positions, *draw.rt_indices, &world._11, draw.rt_albedo, draw.rt_material, true);
    chunk.vert_count = uint32_t(mesh.positions.size()) - chunk.first_vert;
    chunk.tri_count = uint32_t(mesh.triangles()) - chunk.first_tri;
    if (!chunk.vert_count || !chunk.tri_count) return;
    chunk.is_car = true;
    chunk.car_owner = op.car_owner;
    chunk.curr_mv = op.curr_mv;
    chunk.prev_mv = op.prev_mv;
    chunk.has_prev_mv = op.has_prev_mv;
    chunk.is_static_world = op.is_static_world;
    std::memcpy(chunk.world.data(), &world, sizeof(world));
    interp.current->rt_dynamic_chunks.push_back(chunk);
}

void XboxGraphics::emit_car_draw(Cpu& cpu, const CarDraw& draw, uint32_t material)
{
    auto& rec = *interp.current;
    float wheel_delta = 0.f;
    if (draw.op.is_wheel)
    {
        auto& wheel = wheel_frames[indexed_motion_mesh.owner * 4 + indexed_motion_mesh.wheel];
        advance_wheel(wheel, indexed_motion_mesh);
        if (wheel.history) wheel_delta = wheel.delta;
    }
    const auto motion = resolve_draw_motion({0, true, material, material, draw.input_count, draw.vertex_base, draw.depth_write,
                                             draw.op.size_scale, draw.op.raster_origin});
    PosedCarDraw posed;
    pose_car_draw(cpu, draw, motion, wheel_delta, posed);
    auto& op = posed.op;
    op.light_count = 0;
    if (draw.lit)
    {
        // Neighbouring parts often share a material colour. Replay then reuses
        // the lights it already transformed.
        const bool suppress = use_modern_headlights() && !check_purchase;
        auto& last = car_light_output;
        if (last.frame != guest_frame || last.recording != &rec || last.revision != car_lights.revision || last.suppress != suppress ||
            last.sources != draw.light_sources || last.material != draw.light_material)
        {
            std::array<ShaderLight, 8> lights;
            last.count = write_car_lights(draw, suppress, lights);
            last.offset = uint32_t(rec.lights.size());
            rec.lights.resize(rec.lights.size() + last.count);
            std::memcpy(rec.lights.data() + last.offset, lights.data(), last.count * sizeof(ShaderLight));
            last.frame = guest_frame;
            last.recording = &rec;
            last.revision = car_lights.revision;
            last.suppress = suppress;
            last.sources = draw.light_sources;
            last.material = draw.light_material;
        }
        op.light_count = last.count;
        op.light_offset = last.offset;
    }
    op.draw_entry_index = uint32_t(rec.draw_entries.size());
    rec.draw_entries.push_back(posed.entry);
    if (op.refl_table) rec.draw_entries.push_back(draw.extra);
    op.shadow_caster_index = UINT32_MAX;
    if (draw.has_caster)
    {
        op.shadow_caster_index = uint32_t(rec.shadow_casters.size());
        rec.shadow_casters.push_back(posed.caster);
    }
    if (draw.has_rt) append_car_rt(draw, op);
    if (draw.focus_candidate)
    {
        const float depth = std::abs(op.curr_mv[11]);
        if (std::isfinite(depth) && depth > .25f && depth < 500.f && (player_car_dof_target != color_target || player_car_dof_z <= 0.f))
        {
            player_car_dof_target = color_target;
            player_car_dof_z = depth;
        }
    }
    rec.ops.push_back({XboxInterpOpKind::Draw, uint32_t(rec.draws.size())});
    rec.draws.push_back(op);
    // Later draws can read attributes left by the last vertex.
    if (draw.packed) latch_static_entry(*draw.packed);
    else
        for (unsigned slot = 0; slot < 16; ++slot)
            if (draw.vertex_slots & (1u << slot)) vertex_attributes[slot] = draw.expanded->last_vertex[slot];
    ++car_submission_count;
    record_material_draw();
}

bool XboxGraphics::reuse_car_material(Cpu& cpu, uint32_t material, std::ostream& log)
{
    car_capture = {};
    const auto recordable = [&]
    {
        return interp_recording_active() && !interp.draw_guest_depth && !mirror_active && !count_visibility &&
               current_camera.valid && course_renderer_entered && is_course_scene(cpu.rd32(0x51fc60));
    };
    if (!use_car_cache || check_geometry || check_pbr || check_purchase || !recordable()) return false;
    if (!active_car_stack || cpu.fs_base != active_car_thread || cpu.r[4] >= active_car_stack || active_car_mesh.owner >= 16 || car_effect_key(cpu))
        return false;
    consume_commands_inline(cpu, log);
    if (!recordable() || !is_guest_surface_recordable(color_target)) return false;

    const auto mesh = active_car_mesh;
    CarMaterialInputs inputs;
    if (!read_car_material_inputs(cpu, material, mesh, inputs)) return false;
    if (car_materials.empty() || car_material_count >= max_car_materials || car_material_generation != static_cache_generation)
    {
        car_materials.clear();
        car_materials.resize(car_material_slots);
        car_material_count = 0;
        car_material_generation = static_cache_generation;
    }
    const std::array<uint32_t, 6> key{material, mesh.model, mesh.owner, mesh.wheel, mesh.corner, mesh.caller};
    uint64_t hash = 0;
    for (const uint32_t word : key) hash = mix_key(hash ^ word);
    size_t index = size_t(hash) & (car_material_slots - 1);
    while (car_materials[index].key[0] && car_materials[index].key != key) index = (index + 1) & (car_material_slots - 1);
    auto& slot = car_materials[index];
    if (!slot.key[0])
    {
        slot.key = key;
        ++car_material_count;
    }
    if (slot.frame != guest_frame)
    {
        slot.frame = guest_frame;
        slot.repeats = 0;
    }
    const size_t repeat = slot.repeats++;
    if (repeat >= max_repeats) return false;
    if (slot.materials.size() <= repeat) slot.materials.resize(repeat + 1);
    auto& saved = slot.materials[repeat];

    bool current = !saved.draws.empty() && guest_frame - saved.refreshed < refresh_frames + (hash >> 60) && saved.inputs == inputs;
    if (current) update_car_transform(cpu);
    current = current && car_transform.valid;
    for (size_t i = 0; current && i < saved.draws.size(); ++i) current = car_draw_current(cpu, saved.draws[i]);
    if (!current || check_car_cache)
    {
        if (current) car_check_draws = saved.draws;
        car_capture = {&saved, uint32_t(interp.current->draws.size()), true, current};
        saved.draws.clear();
        saved.inputs = inputs;
        return false;
    }

    indexed_material = material;
    indexed_material_thread = cpu.fs_base;
    indexed_car = indexed_motion_car = true;
    indexed_mesh = indexed_motion_mesh = mesh;
    set_fixed_transforms_direct(car_transform.model_view.data(), car_transform.inverse.data(), car_transform.composite.data());
    update_car_light_geometry(cpu);
    for (const auto& draw : saved.draws) emit_car_draw(cpu, draw, material);
    if (profile_end_ms) ++profile_reused_materials;
    return true;
}

void XboxGraphics::finish_car_material(Cpu& cpu, bool returned, std::ostream& log)
{
    auto capture = car_capture;
    car_capture = {};
    if (!capture.saved) return;
    auto& saved = *capture.saved;
    const size_t recorded = interp_recording_active() ? interp.current->draws.size() - capture.first_draw : 0;
    if (!returned || !capture.reusable || saved.draws.size() != recorded) saved.draws.clear();
    saved.refreshed = guest_frame;
    // The rest of an unfinished material is recorded later, so there is nothing to compare yet.
    if (!returned) capture.compare = false;
    if (check_car_cache) check_car_material(cpu, capture, recorded, log);
}

// Compares the draws a match would have produced with the ones just recorded.
void XboxGraphics::check_car_material(Cpu& cpu, const CarCapture& capture, size_t recorded, std::ostream& log)
{
    auto& check = car_check;
    ++check.materials;
    if (capture.compare)
    {
        ++check.matches;
        bool different = false;
        const auto expect = [&](const char* name, bool equal)
        {
            if (equal) return;
            ++check.differences[name];
            different = true;
        };
        const auto same = [](const auto& a, const auto& b) { return !std::memcmp(&a, &b, sizeof(a)); };
        const auto& rec = *interp.current;
        expect("draw count", recorded == car_check_draws.size());
        for (size_t i = 0; i < (std::min)(recorded, car_check_draws.size()); ++i)
        {
            const auto& draw = car_check_draws[i];
            const auto& op = rec.draws[capture.first_draw + i];
            DrawMotion motion;
            const auto& entry = rec.draw_entries[op.draw_entry_index];
            motion.resolved = op.motion_layer != 0.f;
            motion.layer = op.motion_layer;
            motion.has_prev_mv = op.has_prev_mv;
            motion.is_static_world = op.is_static_world;
            motion.prev_mv = op.prev_mv;
            motion.prev_comp = op.prev_comp;
            motion.prev_uv_row0 = entry.prev_uv_row0;
            motion.prev_uv_row1 = entry.prev_uv_row1;
            motion.prev_w_row = entry.prev_w_row;
            expect("model view", same(model_view[0], car_transform.model_view));
            expect("composite source", same(composite_matrix, car_transform.composite));
            expect("inverse", !draw.uses_inverse || !std::memcmp(inverse_model_view[0].data(), car_transform.inverse.data(), 48));
            PosedCarDraw posed;
            pose_car_draw(cpu, draw, motion, op.wheel_delta_spin, posed);
            const auto& p = posed.op;
            const auto& e = posed.entry;
            expect("target", p.color_target == op.color_target && p.depth_target == op.depth_target && p.color_format == op.color_format && p.target_scale == op.target_scale);
            expect("capture flags", p.capture_baseline == op.capture_baseline && p.capture_pbr_spec == op.capture_pbr_spec && p.capture_velocity == op.capture_velocity &&
                p.capture_ssr_surface == op.capture_ssr_surface && p.want_velocity == op.want_velocity);
            expect("pipeline", p.pipeline == op.pipeline);
            expect("rectangles", same(p.bounds, op.bounds) && same(p.scissor, op.scissor));
            expect("blend", p.blend_constants == op.blend_constants && (!op.blend_constants || p.blend_alpha == op.blend_alpha));
            expect("table kind", p.uses_draw_table == op.uses_draw_table && p.refl_table == op.refl_table && p.table_mix == op.table_mix &&
                p.material_diffuse == op.material_diffuse && p.track_lighting == op.track_lighting && p.has_mv_lighting == op.has_mv_lighting && p.has_unlit_pbr == op.has_unlit_pbr);
            expect("HD maps", p.hd_normal == op.hd_normal && p.hd_orm == op.hd_orm);
            // Cube materials inherit the wrap mode of the draw before them. Cube sampling ignores it.
            const auto same_binding = [&](size_t slot)
            {
                const auto& a = p.samplers[slot];
                const auto& b = op.samplers[slot];
                const auto is_cube = [&](const CarTexture& t) { return t.cube && t.texture == b.texture; };
                return a.texture == b.texture && (a.sampler == b.sampler || std::any_of(draw.textures.begin(), draw.textures.begin() + draw.texture_count, is_cube));
            };
            bool same_bindings = true;
            for (size_t slot = 0; slot < p.samplers.size(); ++slot) same_bindings = same_bindings && same_binding(slot);
            expect("textures", p.sampler_count == op.sampler_count && same_bindings &&
                p.filtered_sampler_mask == op.filtered_sampler_mask && p.feedback_sampler_mask == op.feedback_sampler_mask);
            expect("geometry", p.static_vb == op.static_vb && p.vb_offset == op.vb_offset && p.vb_stride == op.vb_stride && p.first_vertex == op.first_vertex &&
                p.static_ib == op.static_ib && p.ib_offset == op.ib_offset && p.count == op.count && p.indexed == op.indexed);
            expect("role", p.is_3d == op.is_3d && p.is_hud == op.is_hud && p.is_car == op.is_car && p.is_wheel == op.is_wheel && p.car_owner == op.car_owner && p.wheel_slot == op.wheel_slot);
            expect("wheel bounds", p.has_wheel_bounds == op.has_wheel_bounds && p.wheel_local_min == op.wheel_local_min && p.wheel_local_max == op.wheel_local_max);
            expect("depth projection", p.rev_z == op.rev_z && p.has_proj_z == op.has_proj_z && p.depth_scale == op.depth_scale && p.proj_m10 == op.proj_m10 &&
                p.proj_m11 == op.proj_m11 && p.proj_m14 == op.proj_m14 && p.proj_w_scale == op.proj_w_scale);
            expect("pose", same(p.curr_mv, op.curr_mv) && same(p.curr_comp, op.curr_comp));
            expect("viewport", p.viewport_offset == op.viewport_offset && p.size_scale == op.size_scale && p.raster_origin == op.raster_origin);
#define CHECK_ENTRY(field) expect("entry " #field, same(e.field, entry.field))
            // Untextured materials leave the texture state of the material before them and never read it.
            CHECK_ENTRY(size_scale); CHECK_ENTRY(bias); CHECK_ENTRY(composite); CHECK_ENTRY(viewport_offset); CHECK_ENTRY(fixed_transform);
            CHECK_ENTRY(model); CHECK_ENTRY(inverse_model); CHECK_ENTRY(texmat0); CHECK_ENTRY(texmat1); CHECK_ENTRY(fog);
            CHECK_ENTRY(current_color); CHECK_ENTRY(current_secondary); CHECK_ENTRY(current_uv); CHECK_ENTRY(current_tap);
            expect("entry array_enabled", (op.material_diffuse || !e.array_enabled[0] == !entry.array_enabled[0]) && (!op.table_mix || !e.array_enabled[1] == !entry.array_enabled[1]) &&
                e.array_enabled[2] == entry.array_enabled[2]);
            CHECK_ENTRY(uv_transform); CHECK_ENTRY(lighting_options); CHECK_ENTRY(material); CHECK_ENTRY(scene_ambient); CHECK_ENTRY(eye_position);
            CHECK_ENTRY(specular_power); CHECK_ENTRY(pbr); CHECK_ENTRY(alpha_test); CHECK_ENTRY(fog_color);
            expect("entry dot_factor", op.material_diffuse || same(e.dot_factor, entry.dot_factor));
            CHECK_ENTRY(draw_meta); CHECK_ENTRY(motion_jitter);
#undef CHECK_ENTRY
            expect("reflection entry", !op.refl_table || same(draw.extra, rec.draw_entries[op.draw_entry_index + 1]));
            if (draw.lit)
            {
                update_car_light_geometry(cpu);
                std::array<ShaderLight, 8> lights;
                const unsigned count = write_car_lights(draw, use_modern_headlights(), lights);
                expect("light count", count == op.light_count);
                for (unsigned l = 0; l < (std::min)(count, op.light_count); ++l)
                {
                    ShaderLight actual;
                    std::memcpy(&actual, &rec.lights[op.light_offset + l], sizeof(actual));
                    expect("light colour", same(actual.ambient, lights[l].ambient) && same(actual.diffuse, lights[l].diffuse) && same(actual.specular, lights[l].specular));
                    expect("light geometry", same(actual.direction, lights[l].direction) && same(actual.half_vector, lights[l].half_vector) &&
                        same(actual.position, lights[l].position) && same(actual.attenuation, lights[l].attenuation));
                }
            }
            else expect("light count", op.light_count == 0);
            expect("shadow caster", draw.has_caster == (op.shadow_caster_index != UINT32_MAX));
            if (draw.has_caster && op.shadow_caster_index != UINT32_MAX)
            {
                const auto& a = posed.caster;
                const auto& b = rec.shadow_casters[op.shadow_caster_index];
                expect("shadow caster values", a.static_vb == b.static_vb && a.vb_offset == b.vb_offset && a.vb_stride == b.vb_stride && a.uv_offset == b.uv_offset &&
                    a.static_generation == b.static_generation && a.static_ib == b.static_ib && a.count == b.count && a.first_index == b.first_index &&
                    a.first_vertex == b.first_vertex && a.indexed == b.indexed && a.strip == b.strip && a.is_car == b.is_car && a.is_player_car == b.is_player_car &&
                    a.car_owner == b.car_owner && a.has_bounds == b.has_bounds && a.alpha_tested == b.alpha_tested && a.alpha_ref == b.alpha_ref &&
                    a.alpha_compare == b.alpha_compare && a.alpha_texture == b.alpha_texture && a.alpha_sampler == b.alpha_sampler && a.curr_mv == b.curr_mv &&
                    a.is_wheel == b.is_wheel && a.local_min == b.local_min && a.local_max == b.local_max);
            }
            if (!capture.saved->draws.empty())
            {
                const auto& now = capture.saved->draws[i];
                expect("GI mesh", draw.has_rt == now.has_rt && draw.rt_albedo == now.rt_albedo && draw.rt_material == now.rt_material &&
                    draw.rt_positions == now.rt_positions && draw.rt_indices == now.rt_indices);
                expect("focus", draw.focus_candidate == now.focus_candidate);
            }
        }
        check.different += different;
    }
    else if (capture.saved->draws.empty()) ++check.unsupported;
    if (check.frame == guest_frame) return;
    check.frame = guest_frame;
    if (++check.frames < 300) return;
    log << "Car cache check, per frame: " << check.materials / 300. << " materials, " << check.matches / 300. << " matched, "
        << check.unsupported / 300. << " unsupported, " << check.different / 300. << " different.";
    for (const auto& [name, count] : check.differences) log << ' ' << name << '=' << count;
    log << '\n' << std::flush;
    check = {};
    check.frame = guest_frame;
}
