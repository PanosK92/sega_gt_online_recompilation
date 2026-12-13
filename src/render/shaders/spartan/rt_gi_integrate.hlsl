/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/
#include "bindings.hlsli"

#include "rt_gi_common.hlsl"

// tex     = rt_gi_probe_irradiance
// tex_uav = rt_gi_raw (rgb = indirect diffuse irradiance E/PI, a = sky visibility)

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID)
{
    uint grid_w         = grid_size.x;
    uint grid_h         = grid_size.y;
    uint max_adaptive   = adaptive_capacity;
    uint atlas_probes_x = grid_size.x;

    float2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_res = uint2(resolution);
    if (any(thread_id.xy >= active_res))
        return;

    float depth = read_depth(thread_id.xy);
    if (depth <= 0.0f)
    {
        tex_uav[thread_id.xy] = 0.0f;
        return;
    }

    float2 atlas_res;
    tex.GetDimensions(atlas_res.x, atlas_res.y);
    float2 inv_atlas_res = rcp(atlas_res);

    float2 uv            = (float2(thread_id.xy) + 0.5f) / resolution;
    float3 pos           = get_position(depth, uv);
    float  cam_dist      = length(pos - get_camera_position());
    float3 shading_n = read_normal(thread_id.xy);
    float3 guide_n = shading_n;
    if (dot(guide_n, get_camera_position() - pos) < 0.0f)
    {
        guide_n = -guide_n;
    }

    float3 sample_n = shading_n;
    if (dot(sample_n, get_camera_position() - pos) < 0.0f)
    {
        sample_n = guide_n;
    }

    float3 eval_normal = sample_n;
    // lumen-style plane-validated spatial screen jitter: breaks up 16x16 probe tile seams on coplanar surfaces
    float2 bn_px     = rtgiQuasiRand2(thread_id.xy, 0u, 0u);
    float2 jitter_px = 0.0f;
    {
        float  eff_jitter = lerp(0.22f, 0.12f, saturate((cam_dist - 5.0f) / 5.0f)) * float(rt_gi_tile_size);
        float2 cand_off   = (bn_px * 2.0f - 1.0f) * eff_jitter;
        int2   jit_px     = clamp(int2(round(float2(thread_id.xy) + cand_off)), int2(0, 0), int2(active_res) - 1);
        float  jit_depth  = read_depth(jit_px);
        if (jit_depth > 0.0f)
        {
            float2 jit_uv   = (float2(jit_px) + 0.5f) / resolution;
            float3 jit_pos  = get_position(jit_depth, jit_uv);
            float  p_dist   = abs(dot(jit_pos - pos, guide_n));
            float  rel_p    = p_dist / max(cam_dist, 0.5f);
            float  w_jit    = exp2(-40000.0f * rel_p * rel_p);
            jitter_px       = cand_off * w_jit;
        }
    }

    // 1. smooth bilinear bilateral interpolation from enclosing 2x2 uniform 16x16 probes (with lumen fallback weights)
    float2 probe_coord   = (float2(thread_id.xy) + jitter_px + 0.5f) / float(rt_gi_tile_size) - 0.5f;
    int2   base_tile     = int2(floor(probe_coord));
    float2 frac_tile     = saturate(probe_coord - float2(base_tile));

    float4 irrad_sum     = 0.0f;
    float  weight_sum    = 0.0f;
    float4 fb_irrad_sum  = 0.0f;
    float  fb_weight_sum = 0.0f;
    uint   best_probe    = rt_gi_probe_invalid;
    float  best_weight   = 0.0f;

    [unroll]
    for (int dy = 0; dy <= 1; dy++)
    {
        [unroll]
        for (int dx = 0; dx <= 1; dx++)
        {
            int2 tc     = clamp(base_tile + int2(dx, dy), int2(0, 0), int2(int(grid_w) - 1, int(grid_h) - 1));
            uint p_idx  = uint(tc.y) * grid_w + uint(tc.x);
            RtGiProbe p = rt_gi_probes[p_idx];

            float w_bi = (dx == 0 ? (1.0f - frac_tile.x) : frac_tile.x) * (dy == 0 ? (1.0f - frac_tile.y) : frac_tile.y);
            float w_gb = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p);
            float w    = w_gb * max(w_bi, 0.02f);
            bool strict_match = w > 1e-4f;
            if (!strict_match)
            {
                // Strict weights can only increase. Once the fallback is ruled out, skip its atlas lookup.
                if (weight_sum >= 0.01f || !rt_gi_probe_is_valid(p) || dot(guide_n, p.normal) <= 0.15f)
                    continue;
                float3 diff  = pos - p.position;
                float  p_err = max(abs(dot(diff, guide_n)), abs(dot(diff, p.normal)));
                w = exp2(-p_err * rcp(max(0.25f, cam_dist * 0.12f))) * max(w_bi, 0.02f);
                if (w <= 1e-4f)
                    continue;
            }

            float4 irr = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
            if (strict_match)
            {
                irrad_sum  += irr * w;
                weight_sum += w;
                if (w > best_weight)
                {
                    best_weight = w;
                    best_probe  = p_idx;
                }
            }
            else
            {
                fb_irrad_sum  += irr * w;
                fb_weight_sum += w;
            }
        }
    }

    // 2. smooth bilinear bilateral blend from enclosing 2x2 adaptive 8x8 probes (corners, discontinuities, crevices)
    uint   uniform_count = grid_w * grid_h;
    uint   sub_w         = grid_w * 2u;
    uint   sub_h         = grid_h * 2u;
    float2 sub_coord     = (float2(thread_id.xy) + jitter_px * 0.5f + 0.5f) / float(rt_gi_adaptive_size) - 0.5f;
    int2   base_sub      = int2(floor(sub_coord));
    float2 frac_sub      = saturate(sub_coord - float2(base_sub));

    [unroll]
    for (int dy = 0; dy <= 1; dy++)
    {
        [unroll]
        for (int dx = 0; dx <= 1; dx++)
        {
            int2 sc = clamp(base_sub + int2(dx, dy), int2(0, 0), int2(int(sub_w) - 1, int(sub_h) - 1));
            uint slot = rt_gi_adaptive_grid[1u + uint(sc.y) * sub_w + uint(sc.x)];
            if (slot == 0u || slot > max_adaptive)
                continue;

            uint p_idx  = uniform_count + (slot - 1u);
            RtGiProbe p = rt_gi_probes[p_idx];
            float w_bi  = (dx == 0 ? (1.0f - frac_sub.x) : frac_sub.x) * (dy == 0 ? (1.0f - frac_sub.y) : frac_sub.y);
            float w_gb  = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p);
            float w     = w_gb * max(w_bi, 0.02f) * 1.5f;
            if (w > 1e-4f)
            {
                float4 irr    = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
                irrad_sum    += irr * w;
                weight_sum   += w;
                if (w > best_weight)
                {
                    best_weight = w;
                    best_probe  = p_idx;
                }
            }
        }
    }

    // 3. widen to 3x3 uniform neighborhood only when the tight 2x2 + adaptive gather missed (thin bevels / silhouettes)
    if (weight_sum < 0.02f)
    {
        int2 center_tile = int2(round(probe_coord));
        [unroll]
        for (int dy = -1; dy <= 1; dy++)
        {
            [unroll]
            for (int dx = -1; dx <= 1; dx++)
            {
                int2 tc = center_tile + int2(dx, dy);
                if (tc.x < 0 || tc.y < 0 || tc.x >= int(grid_w) || tc.y >= int(grid_h))
                    continue;

                uint p_idx  = uint(tc.y) * grid_w + uint(tc.x);
                RtGiProbe p = rt_gi_probes[p_idx];
                float2 dt   = float2(tc) - probe_coord;
                float  w    = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p) * exp2(-dot(dt, dt) * 1.5f);
                if (w > 1e-4f)
                {
                    float4 irr = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
                    irrad_sum  += irr * w;
                    weight_sum += w;
                    if (w > best_weight)
                    {
                        best_weight = w;
                        best_probe  = p_idx;
                    }
                }
            }
        }
    }

    // lumen fallback weight adoption: if strict bilateral weights failed, smoothly adopt relaxed fallback weights before cache
    if (weight_sum < 0.01f && fb_weight_sum > 1e-4f)
    {
        irrad_sum  = fb_irrad_sum * 0.5f;
        weight_sum = fb_weight_sum * 0.5f;
    }

    float3 irradiance = weight_sum > 1e-4f ? (irrad_sum.rgb / weight_sum) : 0.0f;
    // Preserve the probe sky fraction separately from temporal history age.
    float openness = weight_sum > 1e-4f ? saturate(irrad_sum.a / weight_sum) : 1.0f;
    float  confidence = saturate(weight_sum * 16.0f);

    if (confidence < 1.0f)
    {
        float  cache_conf;
        float  cache_open;
        float3 cache_direct;
        float3 cache_bounced = radiance_cache_lookup_filtered(pos, sample_n, 0.0f, cache_conf, cache_open, cache_direct);

        float3 near_irrad = 0.0f;
        float  near_wsum  = 0.0f;
        if (cache_conf < 1.0f)
        {
            float dist_tol = max(0.75f, cam_dist * 0.22f);
            [unroll]
            for (int dy = 0; dy <= 1; dy++)
            {
                [unroll]
                for (int dx = 0; dx <= 1; dx++)
                {
                    int2 tc = clamp(base_tile + int2(dx, dy), int2(0, 0), int2(int(grid_w) - 1, int(grid_h) - 1));
                    uint p_idx  = uint(tc.y) * grid_w + uint(tc.x);
                    RtGiProbe p = rt_gi_probes[p_idx];
                    if (!rt_gi_probe_is_valid(p))
                        continue;

                    float dist = length(pos - p.position);
                    float wn   = exp2(-dist * rcp(dist_tol));
                    if (wn > 0.02f)
                    {
                        float3 eval_n = dot(sample_n, p.normal) > 0.15f ? sample_n : p.normal;
                        near_irrad += rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_n).rgb * wn;
                        near_wsum  += wn;
                    }
                }
            }
        }

        float3 fallback;
        if (near_wsum > 1e-4f)
        {
            fallback = near_irrad / near_wsum;
        }
        else if (cache_conf >= 1.0f)
        {
            fallback = cache_bounced;
        }
        else
        {
            float3 sky_fallback = rtgiSampleSky(sample_n) * lerp(1.0f, cache_open, cache_conf);
            fallback            = lerp(sky_fallback, cache_bounced, cache_conf);
        }
        fallback   = rt_gi_compress_radiance(max(fallback, 0.0f), 16.0f, 32.0f);
        irradiance = lerp(fallback, irradiance, confidence);
    }

    // 4. probe-invariant short-range stratified RT contact visibility (1.6m radius):
    //    completely independent of the 16x16 probe grid so moving cars/cameras never trigger tile-boundary popping;
    // Fade short-range visibility to the probe result beyond 20 m.
    if (cam_dist < 30.0f)
    {
        float3 ref_t, ref_b;
        rt_gi_build_basis(guide_n, ref_t, ref_b);

        // short 4-frame periodic R2 sequence eliminates 10-28 frame low-frequency temporal crawling on corrugated/detailed surfaces
        float2 r2_seq       = rt_gi_r2(frameFlags.x & 3u);
        float2 base_u       = frac(bn_px + r2_seq);
        float3 to_cam       = normalize(get_camera_position() - pos);
        float  origin_bias  = max(0.012f, cam_dist * 0.003f);
        float3 ray_origin   = pos + guide_n * origin_bias + to_cam * (origin_bias * 0.5f);

        static const float k_contact_radius = 1.6f;
        const uint ray_count = cam_dist < 18.0f ? 2u : 1u;
        const uint frame_bit = frameFlags.x & 1u;
        const uint frame_off = frameFlags.x & 3u;
        float occ_sum = 0.0f;

        for (uint ray_i = 0u; ray_i < ray_count; ray_i++)
        {
            // antithetic diagonal Latin-hypercube pairing ((0,3) on even frames, (1,2) on odd frames) so every frame
            // spans both inner/outer elevation and opposite azimuth halves, slashing per-frame contact-AO variance
            uint   strat_i = (ray_count == 2u)
                ? (ray_i == 0u ? frame_bit : (3u - frame_bit))
                : ((ray_i + frame_off) & 3u);
            float2 cell_o  = float2(float(strat_i & 1u), float(strat_i >> 1u));
            float2 xi      = (cell_o + frac(base_u + rt_gi_r2(strat_i + 1u))) * 0.5f;
            float  r_disk  = sqrt(saturate(xi.x));
            float  phi     = xi.y * PI2;
            float  cos_t   = sqrt(max(0.0f, 1.0f - xi.x));
            float3 ray_dir = normalize(ref_t * (r_disk * cos(phi)) + ref_b * (r_disk * sin(phi)) + guide_n * cos_t);

            float hit_t = rt_trace_occluder(ray_origin, ray_dir, 0.015f, k_contact_radius);
            if (hit_t >= 0.0f)
            {
                float u_dist = 1.0f - saturate(hit_t * rcp(k_contact_radius));
                occ_sum     += u_dist * sqrt(u_dist);
            }
        }

        float vis_factor  = max(1.0f - (occ_sum * rcp((float)ray_count)) * 0.72f, 0.20f);
        float dist_fade   = 1.0f - smoothstep(20.0f, 30.0f, cam_dist);
        float contact = lerp(1.0f, vis_factor, dist_fade);
        irradiance *= contact;
        openness = min(openness, contact);
    }

    tex_uav[thread_id.xy] = validate_output(float4(max(irradiance, 0.0f), openness));
}
