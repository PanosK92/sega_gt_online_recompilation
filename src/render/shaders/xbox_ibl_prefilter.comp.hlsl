#include "srgb.hlsli"
#include "xbox_stage_ibl.hlsli"

// ============================================================================
// GPU Split-Sum GGX Environment Prefilter (`xbox_ibl_prefilter.comp.hlsl`)
// ============================================================================
// Mode 0: Decode the room cubemap or reconstruct the course sky from stage samples.
// The directional light is evaluated separately in the surface BRDF.
// Mode 1: Copies mip 0 (roughness <= 0.001) or runs 64-sample Hammersley + GGX
//         NDF importance-sampled convolution (Karis 2013 split-sum IBL) into
//         mips 1..5 of `prefiltered_env_cube`.
// ============================================================================

TextureCube<float4> srcCube : register(t0, space0);
SamplerState linearSampler : register(s0, space0);
ByteAddressBuffer stageIbl : register(t1, space0);

RWTexture2D<float4> outFace0 : register(u0, space1);
RWTexture2D<float4> outFace1 : register(u1, space1);
RWTexture2D<float4> outFace2 : register(u2, space1);
RWTexture2D<float4> outFace3 : register(u3, space1);
RWTexture2D<float4> outFace4 : register(u4, space1);
RWTexture2D<float4> outFace5 : register(u5, space1);

cbuffer PrefilterParams : register(b0, space2)
{
    float4 params0; // x = mipSize, y = roughness, z = mode (0=buildSrc, 1=ggxPrefilter), w = hasLiveCube
};

static const float PI = 3.14159265359;

float3 cubeFaceDirection(uint face, float2 uv)
{
    // Standard DirectX / Vulkan TextureCube face mapping for uv in [-1, +1].
    float u = uv.x;
    float v = uv.y;
    if (face == 0u) return normalize(float3( 1.0, -v, -u)); // +X
    if (face == 1u) return normalize(float3(-1.0, -v,  u)); // -X
    if (face == 2u) return normalize(float3(   u, 1.0,  v)); // +Y
    if (face == 3u) return normalize(float3(   u,-1.0, -v)); // -Y
    if (face == 4u) return normalize(float3(   u, -v, 1.0)); // +Z
    return normalize(float3(-u, -v, -1.0));                  // -Z
}

void writeCubeFace(uint face, uint2 coord, float4 value)
{
    if (face == 0u) outFace0[coord] = value;
    else if (face == 1u) outFace1[coord] = value;
    else if (face == 2u) outFace2[coord] = value;
    else if (face == 3u) outFace3[coord] = value;
    else if (face == 4u) outFace4[coord] = value;
    else outFace5[coord] = value;
}

float radicalInverseVdC(uint bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10;
}

float2 hammersley(uint i, uint n)
{
    return float2(float(i) / float(n), radicalInverseVdC(i));
}

float3 importanceSampleGGX(float2 xi, float3 N, float roughness)
{
    float a = roughness * roughness;
    float phi = 2.0 * PI * xi.x;
    float cosTheta = sqrt((1.0 - xi.y) / (1.0 + (a * a - 1.0) * xi.y));
    float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));

    float3 H = float3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);
    float3 up = abs(N.z) < 0.999 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
    float3 tangent = normalize(cross(up, N));
    float3 bitangent = cross(N, tangent);
    return normalize(tangent * H.x + bitangent * H.y + N * H.z);
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    uint mipSize = uint(params0.x + 0.5);
    if (dtid.x >= mipSize || dtid.y >= mipSize || dtid.z >= 6u)
        return;

    float2 uv = ((float2(dtid.xy) + 0.5) / float(mipSize)) * 2.0 - 1.0;
    float3 N = cubeFaceDirection(dtid.z, uv);

    if (params0.z < 0.5)
    {
        // Mode 0: Build linear FP16 HDR mip 0 source cubemap.
        float3 rad;
        if (params0.w > 0.5)
        {
            float3 sdr = saturate(srcCube.SampleLevel(linearSampler, N, 0).rgb);
            rad = decodeSRGB(sdr);
        }
        else
        {
            StageIblData d = loadStageIbl(stageIbl);
            float3 lower = lerp(d.skyGround, d.skyHorizon, smoothstep(-0.35, 0.08, N.y));
            float3 sky = lerp(lower, d.skyZenith, smoothstep(0.05, 0.65, N.y));
            rad = sky;
        }
        rad = min(max(rad, 0.0), 8.0);
        writeCubeFace(dtid.z, dtid.xy, float4(rad, 1.0));
        return;
    }

    // Mode 1: Split-sum GGX importance-sampled convolution from linear HDR srcCube.
    float roughness = clamp(params0.y, 0.0, 1.0);
    if (roughness <= 0.001)
    {
        float3 c = max(srcCube.SampleLevel(linearSampler, N, 0).rgb, 0.0);
        writeCubeFace(dtid.z, dtid.xy, float4(c, 1.0));
        return;
    }

    float3 R = N;
    float3 V = R;
    const uint SAMPLE_COUNT = 64u;
    float3 prefiltered = 0.0;
    float totalWeight = 0.0;
    for (uint i = 0u; i < SAMPLE_COUNT; ++i)
    {
        float2 xi = hammersley(i, SAMPLE_COUNT);
        float3 H = importanceSampleGGX(xi, N, roughness);
        float3 L = normalize(2.0 * dot(V, H) * H - V);
        float NoL = saturate(dot(N, L));
        if (NoL > 0.0)
        {
            float3 sampleRad = max(srcCube.SampleLevel(linearSampler, L, 0).rgb, 0.0);
            prefiltered += sampleRad * NoL;
            totalWeight += NoL;
        }
    }
    prefiltered = totalWeight > 1e-5 ? (prefiltered / totalWeight) : max(srcCube.SampleLevel(linearSampler, N, 0).rgb, 0.0);
    writeCubeFace(dtid.z, dtid.xy, float4(prefiltered, 1.0));
}
