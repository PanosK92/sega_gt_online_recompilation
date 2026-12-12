/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/
#include "bindings.hlsli"

// post-temporal geometry-guided a-trous wavelet spatial denoiser for screen-probe rt gi
// reads the temporally accumulated irradiance without modifying the temporal history buffer itself,
// so history never smears over frames while probe-scale variance is eliminated cleanly without oily edge-locking
// Step 1 decodes both age and visibility from temporal history.
// Subsequent steps carry visibility in alpha and read age from untouched history.

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID)
{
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

    // multi-scale steps (1, 2, 4) cancel 1-px stochastic penumbra noise on pass 0 without smearing contact shadows
    int    step_size     = max(int(pass_phase), 1);
    float4 center_sample = tex[thread_id.xy];
    float3 center_rgb    = center_sample.rgb;
    float2 history       = decode_history(step_size == 1 ? center_sample.a : tex2[thread_id.xy].a);
    float  center_age    = history.x;
    float  visibility    = step_size == 1 ? history.y : center_sample.a;

    float2 uv            = (float2(thread_id.xy) + 0.5f) / resolution;
    float3 pos           = get_position(depth, uv);
    float  cam_dist      = length(pos - get_camera_position());
    float3 guide_n = read_normal(thread_id.xy);
    float3 view_dir      = normalize(get_camera_position() - pos);
    if (dot(guide_n, view_dir) < 0.0f)
    {
        guide_n = -guide_n;
    }

    // geometry-guided color stopping: generous on fresh/moving pixels (cancels stochastic noise without boiling)
    // and symmetric in luminance so dark occluded pixels never edge-lock into black salt-and-pepper speckles
    float center_luma = luminance(center_rgb);
    float plane_tol   = max(0.018f, cam_dist * 0.009f);
    float age_t       = saturate((center_age - 4.0f) / 28.0f);
    float pass_boost  = (step_size == 1) ? 1.55f : 1.0f;
    float color_scale = lerp(3.60f, 1.55f, age_t) * pass_boost;
    float color_floor = lerp(0.24f, 0.075f, age_t) * pass_boost;

    float3 sum   = center_rgb;
    float  w_sum = 1.0f;

    // steps 1 and 2 run full 8-tap 3x3 to cleanly remove both 1-px stochastic noise and low-age motion mottling;
    // step 4 runs an axial cross so wide smoothing stays sharp and inexpensive
    static const int2 k_offsets_8[8] =
    {
        int2( 0, -1), int2(-1,  0), int2( 1,  0), int2( 0,  1),
        int2(-1, -1), int2( 1, -1), int2(-1,  1), int2( 1,  1)
    };
    uint  tap_count     = (step_size <= 2) ? 8u : 4u;
    float step_weight   = (step_size == 1) ? 0.92f : ((step_size == 2) ? lerp(0.90f, 0.65f, age_t) : lerp(0.85f, 0.50f, age_t));
    float inv_plane_tol = rcp(plane_tol);

    [loop]
    for (uint i = 0u; i < tap_count; i++)
    {
        int2  offset = k_offsets_8[i];
        int2  np     = clamp(int2(thread_id.xy) + offset * step_size, int2(0, 0), int2(active_res) - 1);
        float nd     = read_depth(np);
        if (nd <= 0.0f)
            continue;

        float3 nn = read_normal(uint2(np));
        if (dot(nn, view_dir) < 0.0f)
        {
            nn = -nn;
        }
        float ndot = dot(guide_n, nn);
        if (ndot <= 0.82f)
            continue;

        float2 nuv       = (float2(np) + 0.5f) / resolution;
        float3 npos      = get_position(nd, nuv);
        float3 diff      = npos - pos;
        float  plane_err = max(abs(dot(diff, guide_n)), abs(dot(diff, nn)));
        float  w_plane   = exp2(-plane_err * inv_plane_tol);
        if (w_plane < 0.02f)
            continue;

        float4 neighbor  = tex[uint2(np)];
        float3 nrgb      = neighbor.rgb;
        float  ref_luma  = max(center_luma, luminance(nrgb));
        float  phi_color = max(ref_luma * color_scale + color_floor, color_floor);
        float  n2        = ndot * ndot;
        float  n4        = n2 * n2;
        float  w_norm    = n4 * n4 * n4 * n2;
        float  w_color   = exp2(-length(nrgb - center_rgb) * rcp(phi_color));
        float  w_diag    = (i >= 4u) ? 0.70f : 1.0f;
        float  w         = step_weight * w_diag * w_plane * w_norm * w_color;

        visibility += (step_size == 1 ? decode_history(neighbor.a).y : neighbor.a) * w;
        sum   += nrgb * w;
        w_sum += w;
    }

    // The game composites E/pi with 1 + sky visibility in alpha.
    visibility = saturate(visibility / w_sum) + (step_size == 4 ? 1.0f : 0.0f);
    tex_uav[thread_id.xy] = validate_output(float4(max(sum / max(w_sum, 1e-4f), 0.0f), visibility));
}
