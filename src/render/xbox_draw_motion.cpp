// Transform maths shared by the full draw path and the car draw cache.
#define NOMINMAX
#include "render/xbox_graphics.h"
#include "render/xbox_interpolation.h"
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <cstring>

// Rewrites the clip Z row of an uploaded transform for reversed depth.
XboxGraphics::ReversedDepth XboxGraphics::reverse_depth_row(const Cpu& cpu, std::array<float, 16>& draw_composite)
{
    ReversedDepth out;
    const double dscale = double(depth_clip[1]);
    out.depth_scale = depth_clip[1];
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
        out.from_model_view = rev_z_cache.built_from_mv;
        if (rev_z_cache.built_from_mv)
        {
            out.m10 = m10;
            out.m11 = m11;
            out.m14 = m14;
            out.w_scale = rev_z_cache.w_scale;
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
                out.from_model_view = true;
                out.m10 = m10;
                out.m11 = m11;
                out.m14 = m14;
                out.w_scale = float(w_scale);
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
        rev_z_cache.w_scale = out.w_scale;
        std::memcpy(rev_z_cache.row2.data(), &draw_composite[8], 4 * sizeof(float));
    }
    return out;
}

void XboxGraphics::advance_wheel(WheelFrame& wheel, const XboxCarMesh& mesh) const
{
    if (wheel.frame != guest_frame)
    {
        const bool consecutive = wheel.frame + 1 == guest_frame && wheel.model == mesh.model;
        float delta = 0.f;
        if (consecutive)
        {
            constexpr float k_pi = 3.14159265358979323846f;
            constexpr float k_two_pi = 2.f * k_pi;
            delta = mesh.spin - wheel.spin;
            if (wheel.has_prev_delta)
            {
                delta += k_two_pi * std::round((wheel.delta - delta) / k_two_pi);
            }
            else if (std::abs(delta) > k_pi)
            {
                delta -= k_two_pi * std::round(delta / k_two_pi);
            }
        }
        wheel = {guest_frame, mesh.model, mesh.spin, delta, consecutive, consecutive};
    }
}

// Stores this draw's projection for the next frame and finds the previous one.
XboxGraphics::DrawMotion XboxGraphics::resolve_draw_motion(const DrawMotionInput& in)
{
    DrawMotion out;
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
    current_size_scale = in.size_scale;
    current_raster_origin = in.origin;
    const auto effect = in.effect;
    const bool is_car = in.is_car;
    const bool has_mv = current_camera.valid &&
        (model_view[0][15] != 0.f || model_view[0][0] != 0.f || model_view[0][5] != 0.f || model_view[0][10] != 0.f);
    const bool need_extra = interp_recording_active() || (is_car && indexed_motion_mesh.rotating_wheel());
    bool is_identity_world = false;
    if (!effect && !is_car && !interp_recording_active() && has_mv && fog_enabled && in.depth_write)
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
            out.prev_uv_row0 = cached_static_prev_uv0;
            out.prev_uv_row1 = cached_static_prev_uv1;
            out.prev_w_row = cached_static_prev_w;
            resolved = true;
        }
    }
    else
    {
        std::array<float, 4> curr_uv_row0{}, curr_uv_row1{}, curr_w_row{};
        uv_rows_from_comp(composite_matrix, current_viewport_offset, current_size_scale, current_raster_origin,
                          curr_uv_row0, curr_uv_row1, curr_w_row);
        out.curr_uv_row0 = curr_uv_row0;
        out.curr_uv_row1 = curr_uv_row1;
        out.curr_w_row = curr_w_row;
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
            base_key.b = (uint64_t(in.effect_material) << 32) | uint32_t(in.input_count);
        }
        else if (is_car)
        {
            base_key.a = (1ull << 63) |
                (uint64_t(indexed_motion_mesh.owner & 0xffu) << 55) |
                (uint64_t(indexed_motion_mesh.corner & 0xfu) << 51) |
                (uint64_t(indexed_motion_mesh.wheel & 0xfu) << 47) |
                (uint64_t(indexed_motion_mesh.caller & 0x7fffu) << 32) |
                uint64_t(in.material);
            base_key.b = (uint64_t(indexed_motion_mesh.model & 0xffffu) << 48) |
                (uint64_t(in.input_count & 0xffffu) << 32) |
                uint64_t(in.vertex_base);
        }
        else
        {
            base_key.a = (uint64_t(in.material) << 32) | uint64_t(in.vertex_base);
            base_key.b = (uint64_t(in.input_count & 0xffffffffu) << 32) |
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
                    const float limit_sq = is_car ? 225.f : (!in.depth_write ? 225.f : occ == 0 ? 25.f : 0.04f);
                    ok = dist_sq < limit_sq;
                }
                if (ok)
                {
                    out.prev_uv_row0 = prev_entry->uv_row0;
                    out.prev_uv_row1 = prev_entry->uv_row1;
                    out.prev_w_row = prev_entry->w_row;
                    if (prev_entry->has_mv)
                    {
                        const auto& prev_extra = prev_draw_extra[prev_slot_idx];
                        out.has_prev_mv = true;
                        out.prev_mv = prev_extra.model_view;
                        out.prev_comp = prev_extra.composite;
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
                                    rot_cols(out.prev_uv_row0);
                                    rot_cols(out.prev_uv_row1);
                                    rot_cols(out.prev_w_row);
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
                                      out.prev_uv_row0, out.prev_uv_row1, out.prev_w_row);
                    out.prev_comp = prev_comp_t;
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
                                  out.prev_uv_row0, out.prev_uv_row1, out.prev_w_row);
                out.is_static_world = true;
                out.prev_comp = prev_comp_t;
                resolved = true;
            }
        }
    }
    if (resolved)
    {
        out.resolved = true;
        out.layer = is_car
            ? (indexed_motion_mesh.rotating_wheel()
                ? float(32u + indexed_motion_mesh.owner * 4u + (indexed_motion_mesh.corner & 3u))
                : float(2u + indexed_motion_mesh.owner))
            : 1.f;
    }
    return out;
}
