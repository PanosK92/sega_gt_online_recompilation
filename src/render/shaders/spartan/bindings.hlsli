// Sega GT's DXR scene, AO geometry and motion buffers in Spartan's conventions.
#include "../rtgi_common.hlsli"

cbuffer ProbePass : register(b1)
{
    uint2 grid_size;
    uint adaptive_capacity;
    uint pass_phase;
};

RaytracingAccelerationStructure gSceneTlas : register(t0);
StructuredBuffer<RtTriangleAttr> gTriAttrs : register(t1);
Texture2D<float4> geometry : register(t4);
Texture2D<float4> old_geometry : register(t5);
Texture2D<float4> velocity_map : register(t6);
Texture2D<float4> tex : register(t8);
Texture2D<float4> tex2 : register(t9);
RWTexture2D<float4> tex_uav : register(u3);
SamplerState sampler_bilinear_clamp : register(s0);

static const float2 jitter_delta = float2(oldCamRight.w, oldCamUp.w) - float2(camRight.w, camUp.w);

// Temporal history is point-loaded RGBA16F. Use positive, normal half values
// for 64 ages with 448 visibility levels each, reserving zero for invalid texels.
// Decode before weighting taps, since the encoded value is nonlinear.
float encode_history(float age, float visibility)
{
    uint bin = uint(clamp(round(age), 1.0f, 64.0f)) - 1u;
    return f16tof32(0x0400u + bin * 448u + uint(round(saturate(visibility) * 447.0f)));
}

float2 decode_history(float encoded)
{
    uint code = f32tof16(encoded);
    if (code < 0x0400u) return 0.0f;
    code -= 0x0400u;
    return float2(1u + code / 448u, (code % 448u) / 447.0f);
}

float4 validate_output(float4 value)
{
    return all(isfinite(value)) ? clamp(value, -FLT_MAX_16U, FLT_MAX_16U) : 0.0f;
}

// AO stores 1 - 1/z with an invalid normal for background. Probes use positive
// reciprocal depth and zero for missing surfaces, including the separate mirror view.
float read_depth(uint2 p)
{
    float2 uv = (float2(p) + 0.5f) * invSizes.xy;
    if (all(uv >= mirrorRect.xy) && all(uv < mirrorRect.zw)) return 0.0f;
    float4 g = geometry[p];
    return dot(g.xyz, g.xyz) >= 0.5f && g.w < 0.999999f ? 1.0f - g.w : 0.0f;
}

float previous_depth(uint2 p)
{
    float4 g = old_geometry[p];
    return dot(g.xyz, g.xyz) >= 0.5f && g.w < 0.999999f ? 1.0f - g.w : 0.0f;
}

float linearize_depth(float depth) { return rcp(max(depth, 1e-7f)); }
float3 read_normal(uint2 p) { return rtgiViewToWorldDir(geometry[p].xyz); }
float3 previous_normal(uint2 p) { return rtgiWorldNormalFromOld(old_geometry[p].xyz); }

float3 get_position(float depth, float2 uv)
{
    return rtgiViewToWorldPos(rtgiViewPosFromGeom(uv, 1.0f - depth));
}

// Keep nearby surfaces in camera-relative space. The previous rows include
// the change in camera origin and the previous viewport offset and jitter.
float3 rt_gi_camera_previous(float2 screen_uv, float depth)
{
    float3 eye = rtgiViewPosFromGeom(screen_uv, 1.0f - depth) * viewSign.xyz;
    float4 p = float4(dot(eye, invViewRow0.xyz), dot(eye, invViewRow1.xyz), dot(eye, invViewRow2.xyz), 1.0f);
    float w = dot(p, previousClipW);
    if (w <= 1e-4f)
        return float3(-1.0f, -1.0f, 0.0f);

    // Xbox clip w includes the projection scale. Undo it for reciprocal view depth.
    float2 ndc = float2(dot(p, previousClipX), dot(p, previousClipY)) / w;
    return float3(ndc * float2(0.5f, -0.5f) + 0.5f, length(previousClipW.xyz) / w);
}

// A surface moving with the camera has little screen motion or change in
// view depth, even when its world position changes substantially.
float rt_gi_surface_stability(float motion_px, float depth, float previous_z)
{
    if (previous_z <= 0.0f || previous_z >= FLT_MAX_16U)
        return 0.0f;

    float z            = linearize_depth(depth);
    float depth_change = abs(z - previous_z) / max(z, 0.1f);
    return (1.0f - smoothstep(1.0f, 3.0f, motion_px)) * (1.0f - smoothstep(0.005f, 0.02f, depth_change));
}

float4 motion_at(uint2 pixel)
{
    uint2 extent;
    velocity_map.GetDimensions(extent.x, extent.y);
    uint2 p = min(uint2((pixel + 0.5f) * invSizes.xy * extent), extent - 1u);
    return velocity_map[p];
}

// Xbox motion stores unjittered UV displacement and scaled previous view depth.
// Where the object has no motion sample, use the camera's reprojection.
float3 rt_gi_motion(uint2 pixel, float2 camera_velocity)
{
    float4 motion = motion_at(pixel);
    if (motion.w == 0.0f)
        return float3(jitter_delta - camera_velocity * float2(2.0f, -2.0f), 0.0f);

    return float3(motion.xy * float2(2.0f, -2.0f), abs(motion.z) / max(camForward.w, 1e-5f));
}

// Compare eye-relative positions using the object's unjittered UV motion.
bool radiance_cache_receiver_rides(uint2 pixel, float3 position)
{
    float travel = invSizes.z;
    if (frameFlags.y == 0u || travel < 0.004f)
        return false;

    float4 motion = motion_at(pixel);
    float z = abs(motion.z) / max(camForward.w, 1e-5f);
    if (motion.w == 0.0f || z <= 0.0f || z >= FLT_MAX_16U)
        return false;

    float2 uv = (float2(pixel) + 0.5f) * invSizes.xy - motion.xy;
    float2 ndc = uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f) + jitter_delta;
    float2 xy = (ndc - previousProjection.zw) * z / max(previousProjection.xy, 1e-4f);
    float3 previous = oldCamRight.xyz * xy.x + oldCamUp.xyz * xy.y + oldCamForward.xyz * z;
    return length((position - get_camera_position()) - previous) < travel * 0.35f;
}

float rt_trace_occluder(float3 origin, float3 direction, float t_min, float t_max)
{
    RayDesc ray = {origin, t_min, direction, t_max};
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gSceneTlas, RAY_FLAG_NONE, 0xff, ray);
    q.Proceed();
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() : -1.0f;
}
