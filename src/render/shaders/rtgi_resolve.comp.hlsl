// Pass 4: Full AO-Resolution Joint Plane/Depth/Normal Bilateral Denoise & Upsample.
// Upsamples half-res ReSTIR Path-Traced GI into SDL's rtgi_output texture in the exact
// format consumed by xbox_ao_apply / xbox_contact_apply / xbox_ssgi_apply:
//   rgb = linear multi-bounce indirect irradiance
//   a   = 1.0 + saturate(rtSkyVis)  (0.0 = invalid / sky pixel)
#include "rtgi_common.hlsli"

RaytracingAccelerationStructure gSceneTlas : register(t0, space0);
StructuredBuffer<RtTriangleAttr> gTriAttrs : register(t1, space0);
StructuredBuffer<RtInstanceMeta> gInstanceMeta : register(t2, space0);
Texture2D<float4> gSceneColor : register(t3, space0);
Texture2D<float4> gAoGeometry : register(t4, space0);
Texture2D<float4> gOldAoGeometry : register(t5, space0);
Texture2D<float4> gVelocity : register(t6, space0);
Texture2D<float4> gPbrSpec : register(t7, space0);
StructuredBuffer<RtReservoir> gReservoirPrev : register(t8, space0);
Texture2D<float4> gHalfGiInput : register(t9, space0);

RWStructuredBuffer<RtReservoir> gReservoirOut : register(u0, space0);
RWStructuredBuffer<RtHashCell> gRadianceHash : register(u1, space0);
RWTexture2D<float4> gHalfGiOut : register(u2, space0);
RWTexture2D<float4> gFullGiOut : register(u3, space0);

SamplerState gLinearClamp : register(s0, space0);
SamplerState gPointClamp : register(s1, space0);

[numthreads(8, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint2 pixel = dispatchThreadId.xy;
    uint2 fullSize = uint2(sizes.xy);
    if (any(pixel >= fullSize)) return;

    float4 geom = gAoGeometry.Load(int3(pixel, 0));
    if (geom.w >= 0.999999 || dot(geom.xyz, geom.xyz) < 0.5)
    {
        gFullGiOut[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float2 uv = (float2(pixel) + 0.5) * invSizes.xy;
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw))
    {
        gFullGiOut[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float z = 1.0 / max(1.0 - geom.w, 1e-7);
    if (z > 650.0)
    {
        gFullGiOut[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float3 n = normalize(geom.xyz);
    float3 p = rtgiViewPosFromGeom(uv, geom.w);
    float2 invFocal = 1.0 / projection.xy;
    float footprint = z * max(invSizes.x * invFocal.x, invSizes.y * invFocal.y);
    float invPlaneDenom = 1.0 / max(footprint * 2.5, max(0.02, z * 0.005));
    float invDepthDenom = 1.0 / max(0.35, z * 0.03);

    int2 halfSize = int2(sizes.zw);
    int2 center = int2(pixel / 2u);

    float3 irrSum = 0.0;
    float skySum = 0.0;
    float weightSum = 0.0;
    float skyWeightSum = 0.0;
    float bestDepthDiff = 1e20;
    float3 bestIrr = 0.0;
    float bestSky = 1.0;

    [unroll] for (int dy = -3; dy <= 3; ++dy)
    [unroll] for (int dx = -3; dx <= 3; ++dx)
    {
        int2 q = center + int2(dx, dy);
        if (any(q < 0) || any(q >= halfSize)) continue;

        float4 tap = gHalfGiInput.Load(int3(q, 0));
        if (tap.a <= 0.5) continue;

        uint2 samplePx = min(uint2(q) * 2u, fullSize - 1u);
        float4 tapGeom = gAoGeometry.Load(int3(samplePx, 0));
        if (tapGeom.w >= 0.999999 || dot(tapGeom.xyz, tapGeom.xyz) < 0.5) continue;

        float tapZ = 1.0 / max(1.0 - tapGeom.w, 1e-7);
        float tapSky = saturate(tap.a - 1.0);
        float dz = abs(tapZ - z);
        if (dz < bestDepthDiff)
        {
            bestDepthDiff = dz;
            bestIrr = tap.rgb;
            bestSky = tapSky;
        }

        float3 tapN = normalize(tapGeom.xyz);
        float nd = saturate(dot(n, tapN));
        float nd2 = nd * nd;
        float nd4 = nd2 * nd2;
        float normalWeight = nd4 * nd4;

        float2 tapUV = (float2(samplePx) + 0.5) * invSizes.xy;
        float3 sampleP = rtgiViewPosFromGeom(tapUV, tapGeom.w);
        float planeDist = abs(dot(sampleP - p, n));
        float2 offset = (float2(q * 2) + 1.0 - (float2(pixel) + 0.5)) * 0.5;
        float off2 = dot(offset, offset);

        float geomW = normalWeight * exp(-(planeDist * invPlaneDenom + dz * invDepthDenom));
        float w = geomW * exp(-off2 * 0.075);
        irrSum += tap.rgb * w;
        weightSum += w;
        if (abs(dx) <= 1 && abs(dy) <= 1)
        {
            // Keep sky-visibility upsample sharp (3x3 tight kernel) so contact darkening stays crisp under cars.
            float ws = geomW * exp(-off2 * 0.95);
            skySum += tapSky * ws;
            skyWeightSum += ws;
        }
    }

    if (weightSum <= 1e-4)
    {
        if (bestDepthDiff < max(0.8, z * 0.08))
            gFullGiOut[pixel] = float4(bestIrr, 1.0 + bestSky);
        else
            gFullGiOut[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float3 outIrr = irrSum / weightSum;
    float outSky = (skyWeightSum > 1e-4) ? saturate(skySum / skyWeightSum) : bestSky;
    gFullGiOut[pixel] = float4(outIrr, 1.0 + outSky);
}
