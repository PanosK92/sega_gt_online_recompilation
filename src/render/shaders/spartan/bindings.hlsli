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
StructuredBuffer<RtInstanceMeta> gInstanceMeta : register(t2);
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

float4 previous_clip(float3 position)
{
    float4 p = float4(position, 1.0f);
    // Xbox clip w includes the projection scale. Match the geometry buffer's
    // reciprocal view depth after the homogeneous divide.
    return float4(dot(p, previousClipX), dot(p, previousClipY), length(previousClipW.xyz), dot(p, previousClipW));
}

float4 motion_at(uint2 pixel)
{
    uint2 extent;
    velocity_map.GetDimensions(extent.x, extent.y);
    uint2 p = min(uint2((pixel + 0.5f) * invSizes.xy * extent), extent - 1u);
    return velocity_map[p];
}

float2 get_velocity_uv(uint2 pixel)
{
    float4 motion = motion_at(pixel);
    if (motion.w != 0.0f) return motion.xy * float2(2.0f, -2.0f);
    float2 uv = (pixel + 0.5f) * invSizes.xy;
    float4 clip = previous_clip(get_position(read_depth(pixel), uv));
    return (uv - 0.5f) * float2(2.0f, -2.0f) - clip.xy / max(clip.w, 1e-4f) + jitter_delta;
}

float previous_z(uint2 pixel)
{
    float4 motion = motion_at(pixel);
    return motion.w != 0.0f ? abs(motion.z) / max(camForward.w, 1e-5f) : 0.0f;
}

float rt_trace_occluder(float3 origin, float3 direction, float t_min, float t_max)
{
    RayDesc ray = {origin, t_min, direction, t_max};
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gSceneTlas, RAY_FLAG_NONE, 0xff, ray);
    q.Proceed();
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() : -1.0f;
}
