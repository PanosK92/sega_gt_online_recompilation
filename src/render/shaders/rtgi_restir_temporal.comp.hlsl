// Pass 2: ReSTIR GI Temporal Resampling + Temporal Sky-Visibility Filtering.
// Reprojects previous frame's half-res GI reservoir via motion vectors with world-normal
// and depth validation, applies surface-area Jacobian determinant, and caps M <= 16.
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
    uint2 hp = dispatchThreadId.xy;
    uint2 halfSize = uint2(sizes.zw);
    if (any(hp >= halfSize)) return;

    uint idx = hp.y * halfSize.x + hp.x;
    RtReservoir curr = gReservoirOut[idx];

    if (frameFlags.y == 0u || curr.M <= 0.0)
        return;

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
    if (bestDepth >= 0.999999) return;

    float2 uv = (float2(pixel) + 0.5) * invSizes.xy;
    float4 geom = gAoGeometry.Load(int3(pixel, 0));
    if (dot(geom.xyz, geom.xyz) < 0.5) return;

    float zNow = 1.0 / max(1.0 - bestDepth, 1e-7);
    float3 viewPos = rtgiViewPosFromGeom(uv, bestDepth);
    float3 viewDir = rtgiSafeNormalize(-viewPos, float3(0, 0, -1));
    float3 viewN = normalize(geom.xyz);
    if (dot(viewN, viewDir) < 0.0) viewN = -viewN;

    float3 worldPos = rtgiViewToWorldPos(viewPos);
    float3 worldN = rtgiWorldNormalFromCurr(viewN);

    uint vw, vh;
    gVelocity.GetDimensions(vw, vh);
    int2 velPx = clamp(int2(uv * float2(vw, vh)), int2(0, 0), int2(int(vw) - 1, int(vh) - 1));
    float4 motion = gVelocity.Load(int3(velPx, 0));
    motion.z = abs(motion.z) / max(camForward.w, 1e-5);
    if (motion.w == 0.0 && oldCamForward.w > 0.5)
        motion = float4(0.0, 0.0, zNow, 1.0);

    float2 oldUV = uv - motion.xy + (float2(camRight.w, camUp.w) - float2(oldCamRight.w, oldCamUp.w)) * float2(0.5, -0.5);
    if (motion.w == 0.0 || any(oldUV < 0.0) || any(oldUV > 1.0))
        return;

    int2 oldFullPx = clamp(int2(oldUV * sizes.xy), int2(0, 0), int2(fullSize) - 1);
    float4 oldGeom = gOldAoGeometry.Load(int3(oldFullPx, 0));
    if (oldGeom.w >= 0.999999 || dot(oldGeom.xyz, oldGeom.xyz) < 0.5)
        return;

    float oldZ = 1.0 / max(1.0 - oldGeom.w, 1e-7);
    if (abs(oldZ - motion.z) > max(0.12, motion.z * 0.06))
        return;

    float3 oldWorldN = rtgiWorldNormalFromOld(normalize(oldGeom.xyz));
    if (dot(oldWorldN, worldN) < 0.84)
        return;

    uint2 oldHp = clamp(uint2(oldUV * sizes.zw), uint2(0, 0), halfSize - 1u);
    RtReservoir prev = gReservoirPrev[oldHp.y * halfSize.x + oldHp.x];
    if (prev.M <= 0.0) return;

    // Gather current-frame 3x3 bilateral sky-visibility neighborhood from Pass 1 scratch texture
    // (36 fresh rays/neighborhood, zero lag) to clamp stale shadows left behind by moving cars.
    float curSum = curr.skyVis;
    float curSum2 = curr.skyVis * curr.skyVis;
    float curW = 1.0;
    float vMin = curr.skyVis;
    float vMax = curr.skyVis;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    [unroll] for (int dx = -1; dx <= 1; ++dx)
    {
        if (dx == 0 && dy == 0) continue;
        int2 nHp = int2(hp) + int2(dx, dy);
        if (any(nHp < 0) || any(nHp >= int2(halfSize))) continue;

        float4 rawTap = gHalfGiInput.Load(int3(nHp, 0));
        if (rawTap.z < 0.5) continue;

        float zDiff = abs(rawTap.y - zNow);
        if (zDiff > max(0.25, zNow * 0.05)) continue;

        uint2 nPx = min(uint2(nHp) * 2u, fullSize - 1u);
        float4 nGeom = gAoGeometry.Load(int3(nPx, 0));
        if (nGeom.w >= 0.999999 || dot(nGeom.xyz, nGeom.xyz) < 0.5) continue;

        float3 nViewN = normalize(nGeom.xyz);
        if (dot(nViewN, viewDir) < 0.0) nViewN = -nViewN;
        float nd = dot(viewN, nViewN);
        if (nd < 0.80) continue;

        float w = pow(saturate(nd), 4.0) * exp(-zDiff / max(0.18, zNow * 0.025));
        float sv = saturate(rawTap.x);
        curSum += sv * w;
        curSum2 += sv * sv * w;
        curW += w;
        vMin = min(vMin, sv);
        vMax = max(vMax, sv);
    }
    float spatialMean = curSum / curW;
    float spatialVar = max(curSum2 / curW - spatialMean * spatialMean, 0.0);
    float spatialSigma = sqrt(spatialVar);

    // 2x2 bilateral-validated bilinear fetch for previous skyVis to avoid sub-pixel panning drift.
    float2 prevHalfPos = oldUV * sizes.zw - 0.5;
    int2 prevBase = int2(floor(prevHalfPos));
    float2 frac = saturate(prevHalfPos - float2(prevBase));
    float prevSkySum = 0.0;
    float prevSkyW = 0.0;
    [unroll] for (int by = 0; by <= 1; ++by)
    [unroll] for (int bx = 0; bx <= 1; ++bx)
    {
        int2 qHp = prevBase + int2(bx, by);
        if (any(qHp < 0) || any(qHp >= int2(halfSize))) continue;

        uint2 qFull = min(uint2(qHp) * 2u, fullSize - 1u);
        float4 qGeom = gOldAoGeometry.Load(int3(qFull, 0));
        if (qGeom.w >= 0.999999 || dot(qGeom.xyz, qGeom.xyz) < 0.5) continue;

        float qZ = 1.0 / max(1.0 - qGeom.w, 1e-7);
        if (abs(qZ - motion.z) > max(0.16, motion.z * 0.07)) continue;

        float3 qWorldN = rtgiWorldNormalFromOld(normalize(qGeom.xyz));
        if (dot(qWorldN, worldN) < 0.80) continue;

        RtReservoir qr = gReservoirPrev[uint(qHp.y) * halfSize.x + uint(qHp.x)];
        if (qr.M <= 0.0) continue;

        float bw = (bx == 0 ? (1.0 - frac.x) : frac.x) * (by == 0 ? (1.0 - frac.y) : frac.y);
        prevSkySum += qr.skyVis * bw;
        prevSkyW += bw;
    }
    float prevSkyVis = (prevSkyW > 1e-4) ? (prevSkySum / prevSkyW) : prev.skyVis;

    // Variance/AABB clamping + moving-occluder disocclusion detection.
    // Static road pixels keep matching depth/normal after a car drives past; clamping prevSkyVis
    // to the fresh 3x3 neighborhood and collapsing history on large divergence eliminates shadow trails.
    float varHalf = max(spatialSigma * 1.35, (vMax - vMin) * 0.5);
    float clampLo = max(0.0, min(vMin, spatialMean - varHalf) - 0.02);
    float clampHi = min(1.0, max(vMax, spatialMean + varHalf) + 0.02);
    float clampedPrevSky = clamp(prevSkyVis, clampLo, clampHi);
    float clipDist = abs(prevSkyVis - clampedPrevSky);
    float occluderRelease = smoothstep(0.03, 0.14, clipDist);
    float brightenRelease = smoothstep(0.04, 0.14, spatialMean - prevSkyVis - spatialSigma);
    float disocc = max(occluderRelease, brightenRelease);

    // Limit temporal history cleanly during rapid motion while keeping GI reservoirs temporally stable.
    float motionPx = length(motion.xy * sizes.xy);
    float maxM = lerp(24.0, 10.0, saturate(motionPx * 0.06));
    float prevM = min(prev.M, maxM) * (1.0 - disocc * 0.85);

    // Combine current and temporal reservoirs via RIS.
    float3 currDir = rtgiSafeNormalize(curr.hitPos - worldPos, worldN);
    float currPHat = (rtgiLuma(curr.radiance) > 1e-5) ? rtgiTargetPdf(curr.radiance, worldN, currDir) : 0.0;
    float currWeight = currPHat * curr.wSum * curr.M;

    float3 prevDir = rtgiSafeNormalize(prev.hitPos - worldPos, worldN);
    float prevPHat = (rtgiLuma(prev.radiance) > 1e-5) ? rtgiTargetPdf(prev.radiance, worldN, prevDir) : 0.0;

    // Reconstruct approximate previous world pos for Jacobian (if moving rapidly, attenuate weight).
    float jac = (dot(prev.hitNormal, prev.hitNormal) > 0.25)
        ? rtgiJacobian(prev.hitPos, prev.hitNormal, worldPos, worldPos)
        : 1.0;
    float prevWeight = prevPHat * prev.wSum * prevM * jac;

    float totalWeight = currWeight + prevWeight;
    float totalM = min(curr.M + prevM, maxM + curr.M);

    uint rng = rtgiSeed(hp, frameFlags.x, 2u);
    RtReservoir merged = curr;
    float chosenPHat = currPHat;
    if (prevWeight > 0.0 && rtgiRand(rng) * totalWeight < prevWeight)
    {
        merged.hitPos = prev.hitPos;
        merged.hitNormal = prev.hitNormal;
        merged.radiance = prev.radiance;
        chosenPHat = prevPHat;
    }

    merged.M = totalM;
    merged.wSum = (chosenPHat > 1e-5 && totalM > 0.0) ? min(totalWeight / (totalM * chosenPHat), 4.5) : 0.0;

    // Neighborhood-clamped temporal EMA on sky visibility with instant moving-occluder release.
    float motionBoost = smoothstep(2.0, 16.0, motionPx);
    float skyPrevM = min(prev.M, lerp(8.0, 3.0, motionBoost)) * (1.0 - disocc);
    float alpha = 1.0 / (1.0 + skyPrevM);
    float freshSky = lerp(curr.skyVis, spatialMean, disocc * 0.55);
    merged.skyVis = lerp(clampedPrevSky, freshSky, alpha);

    gReservoirOut[idx] = merged;
}
