// Pass 3: ReSTIR GI Spatial Resampling & Irradiance Evaluation.
// Gathers 4 bilateral neighbor reservoirs (normal/depth/plane validated) with surface-area
// Jacobian weighting, turning 2 rays/pixel into ~32-64 effective path-traced GI samples/pixel.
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

float3 evalReservoirIrradiance(RtReservoir r, float3 worldPos, float3 worldN)
{
    if (r.wSum <= 0.0 || rtgiLuma(r.radiance) <= 1e-5) return 0.0;
    float3 dir = rtgiSafeNormalize(r.hitPos - worldPos, worldN);
    float NoL = saturate(dot(worldN, dir));
    // W = wSum / (M * p_hat) with p_hat = luma * NoL and source pdf = NoL / PI,
    // so (NoL * W) integrates cos(theta) dw = PI * avg(L_o) = true incident irradiance (W/m^2).
    float3 irr = r.radiance * (NoL * r.wSum);
    float peak = max(irr.r, max(irr.g, irr.b));
    if (peak > 3.5) irr *= 3.5 / peak;
    return max(irr, 0.0);
}

[numthreads(8, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint2 hp = dispatchThreadId.xy;
    uint2 halfSize = uint2(sizes.zw);
    if (any(hp >= halfSize)) return;

    uint idx = hp.y * halfSize.x + hp.x;
    RtReservoir center = gReservoirPrev[idx];

    uint2 fullSize = uint2(sizes.xy);
    uint2 block = hp * 2u;
    uint2 pixel = block;
    float bestDepth = 1.0;
    [unroll] for (uint y = 0u; y < 2u; ++y)
    [unroll] for (uint x = 0u; x < 2u; ++x)
    {
        uint2 q = min(block + uint2(x, y), fullSize - 1u);
        float d = gAoGeometry.Load(int3(q, 0)).w;
        if (d < bestDepth) { bestDepth = d; pixel = q; }
    }

    if (bestDepth >= 0.999999 || center.M <= 0.0)
    {
        gHalfGiOut[hp] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float2 uv = (float2(pixel) + 0.5) * invSizes.xy;
    float4 geom = gAoGeometry.Load(int3(pixel, 0));
    if (dot(geom.xyz, geom.xyz) < 0.5)
    {
        gHalfGiOut[hp] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float z = 1.0 / max(1.0 - bestDepth, 1e-7);
    float3 viewPos = rtgiViewPosFromGeom(uv, bestDepth);
    float3 viewDir = rtgiSafeNormalize(-viewPos, float3(0, 0, -1));
    float3 viewN = normalize(geom.xyz);
    if (dot(viewN, viewDir) < 0.0) viewN = -viewN;
    float3 worldPos = rtgiViewToWorldPos(viewPos);
    float3 worldN = rtgiViewToWorldDir(viewN);

    // Combine center reservoir + 16 deterministic two-ring bilateral neighbors (zero frame-to-frame
    // random rotation jitter) for silky-smooth, flicker-free indirect bounce irradiance.
    float3 centerIrr = evalReservoirIrradiance(center, worldPos, worldN);
    float3 irrSum = centerIrr;
    float weightSum = 1.0;

    // Static per-pixel interleaved gradient rotation breaks grid banding without temporal boiling.
    float baseAngle = frac(52.9829189 * frac(dot(float2(hp), float2(0.06711056, 0.00583715)))) * RTGI_TWO_PI;

    static const uint SPATIAL_TAPS = 16u;
    [unroll] for (uint ti = 0u; ti < SPATIAL_TAPS; ++ti)
    {
        bool outerRing = (ti >= 8u);
        uint ringIdx = ti & 7u;
        float ang = baseAngle + float(ringIdx) * (RTGI_TWO_PI / 8.0) + (outerRing ? (RTGI_TWO_PI / 16.0) : 0.0);
        float rad = outerRing ? 6.5 : 2.5;
        int2 nHp = int2(hp) + int2(round(float2(cos(ang), sin(ang)) * rad));
        if (any(nHp < 0) || any(nHp >= int2(halfSize))) continue;

        uint2 nPx = min(uint2(nHp) * 2u, fullSize - 1u);
        float4 nGeom = gAoGeometry.Load(int3(nPx, 0));
        if (nGeom.w >= 0.999999 || dot(nGeom.xyz, nGeom.xyz) < 0.5) continue;

        float nZ = 1.0 / max(1.0 - nGeom.w, 1e-7);
        float zDiff = abs(nZ - z);
        if (zDiff > max(0.30, z * 0.06)) continue;

        float3 nViewN = normalize(nGeom.xyz);
        if (dot(nViewN, viewDir) < 0.0) nViewN = -nViewN;
        float nd = dot(viewN, nViewN);
        if (nd < 0.80) continue;

        float2 nUV = (float2(nPx) + 0.5) * invSizes.xy;
        float3 nViewPos = rtgiViewPosFromGeom(nUV, nGeom.w);
        float planeDist = abs(dot(nViewPos - viewPos, viewN));
        if (planeDist > max(0.15, z * 0.02)) continue;

        RtReservoir nr = gReservoirPrev[uint(nHp.y) * halfSize.x + uint(nHp.x)];
        if (nr.M <= 0.0) continue;

        float3 nWorldPos = rtgiViewToWorldPos(nViewPos);
        float jac = (dot(nr.hitNormal, nr.hitNormal) > 0.25)
            ? rtgiJacobian(nr.hitPos, nr.hitNormal, worldPos, nWorldPos)
            : 1.0;

        float ringW = outerRing ? 0.55 : 1.0;
        float w = ringW * pow(saturate(nd), 6.0) * exp(-zDiff / max(0.20, z * 0.03));
        float3 nIrr = evalReservoirIrradiance(nr, worldPos, worldN) * min(jac, 1.5);
        // Firefly-suppress extreme single-neighbor outliers relative to running average.
        float runningLuma = rtgiLuma(irrSum / weightSum);
        float nLuma = rtgiLuma(nIrr);
        float maxAllowed = max(runningLuma * 2.5, 0.40) + 0.35;
        if (nLuma > maxAllowed) nIrr *= maxAllowed / nLuma;
        irrSum += nIrr * w;
        weightSum += w;
    }

    // Keep sky visibility (contact/ambient occlusion) localized to a tight 3x3 half-res bilateral
    // neighborhood so wide GI bounce taps on flat roads never smear open-sky visibility under cars.
    float skySum = center.skyVis * 3.0;
    float skyWeightSum = 3.0;
    [unroll] for (int sdy = -1; sdy <= 1; ++sdy)
    [unroll] for (int sdx = -1; sdx <= 1; ++sdx)
    {
        if (sdx == 0 && sdy == 0) continue;
        int2 nHp = int2(hp) + int2(sdx, sdy);
        if (any(nHp < 0) || any(nHp >= int2(halfSize))) continue;

        uint2 nPx = min(uint2(nHp) * 2u, fullSize - 1u);
        float4 nGeom = gAoGeometry.Load(int3(nPx, 0));
        if (nGeom.w >= 0.999999 || dot(nGeom.xyz, nGeom.xyz) < 0.5) continue;

        float nZ = 1.0 / max(1.0 - nGeom.w, 1e-7);
        float zDiff = abs(nZ - z);
        if (zDiff > max(0.22, z * 0.04)) continue;

        float3 nViewN = normalize(nGeom.xyz);
        if (dot(nViewN, viewDir) < 0.0) nViewN = -nViewN;
        float nd = dot(viewN, nViewN);
        if (nd < 0.85) continue;

        float2 nUV = (float2(nPx) + 0.5) * invSizes.xy;
        float3 nViewPos = rtgiViewPosFromGeom(nUV, nGeom.w);
        float planeDist = abs(dot(nViewPos - viewPos, viewN));
        if (planeDist > max(0.10, z * 0.015)) continue;

        RtReservoir nr = gReservoirPrev[uint(nHp.y) * halfSize.x + uint(nHp.x)];
        if (nr.M <= 0.0) continue;

        float sw = ((sdx == 0 || sdy == 0) ? 1.0 : 0.5) * pow(saturate(nd), 8.0) * exp(-zDiff / max(0.15, z * 0.025));
        skySum += nr.skyVis * sw;
        skyWeightSum += sw;
    }

    float3 finalIrr = (irrSum / max(weightSum, 1e-4)) * skyGround.w;
    float finalSkyVis = saturate(skySum / max(skyWeightSum, 1e-4));

    // Store half-res denoised GI: rgb = linear indirect irradiance, a = 1.0 + skyVis (>0 means valid).
    gHalfGiOut[hp] = float4(finalIrr, 1.0 + finalSkyVis);
}
