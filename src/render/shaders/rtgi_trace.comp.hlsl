// Pass 1: Hybrid DXR 1.1 Inline RayQuery Path-Traced GI + Multi-Bounce Spatial Hash Radiance Cache.
// Runs at half of AO resolution. Traces 2 cosine-weighted diffuse rays per pixel against the
// full scene TLAS (static course + dynamic cars/showroom), evaluates direct sun (RT shadow ray),
// local lights, headlights, multi-bounce SHaRC cache, and hybrid screen-space emissive/HD radiance.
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

// Fast hardware-RT shadow ray (accept first hit).
bool rtgiTraceShadowRay(float3 origin, float3 dir, float maxT)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 0.04;
    ray.TMax = maxT;

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gSceneTlas, RAY_FLAG_NONE, 0xFFu, ray);
    q.Proceed();
    return q.CommittedStatus() != COMMITTED_NOTHING;
}

// Evaluate direct lighting + multi-bounce radiance cache + hybrid on-screen radiance at a hit point.
float3 rtgiShadeHit(float3 hitPos, float3 hitN, float3 albedo, float emissiveBoost, float camDist, uint currentFrame, float3 camPos)
{
    float3 directIrr = 0.0;

    // 1. Primary directional sun/moon with exact hardware-RT shadow ray.
    if (sunDirStrength.w > 0.01)
    {
        float3 L = sunDirStrength.xyz;
        float NoL = dot(hitN, L);
        if (NoL > 0.01)
        {
            bool occluded = rtgiTraceShadowRay(hitPos + hitN * 0.06, L, 220.0);
            if (!occluded)
            {
                directIrr += sunColorShadow.rgb * NoL;
            }
        }
    }

    // 2. Local point/spot lights (Showroom / Garage studio lamps, tunnel lights).
    uint localCount = frameFlags.w & 255u;
    for (uint li = 0u; li < localCount && li < 4u; ++li)
    {
        RtLocalLight lt = localLights[li];
        float3 toLight = lt.posRange.xyz - hitPos;
        float distSq = dot(toLight, toLight);
        float range = max(lt.posRange.w, 1.0);
        if (distSq < range * range && distSq > 1e-4)
        {
            float dist = sqrt(distSq);
            float3 L = toLight / dist;
            float NoL = dot(hitN, L);
            if (NoL > 0.01)
            {
                float atten = 1.0 / max(lt.dirAtten.w + lt.attenExtra.x * dist + lt.attenExtra.y * distSq, 0.25);
                float r2 = saturate(dist / range);
                float smoothFade = saturate(1.0 - r2 * r2 * r2 * r2);
                float spotFactor = 1.0;
                if (lt.colorType.w > 1.5)
                {
                    float cosAng = dot(-L, normalize(lt.dirAtten.xyz));
                    spotFactor = smoothstep(0.35, 0.85, cosAng);
                }
                if (spotFactor > 0.01)
                {
                    bool occ = (li == 0u) ? rtgiTraceShadowRay(hitPos + hitN * 0.05, L, max(dist - 0.1, 0.05)) : false;
                    if (!occ)
                        directIrr += lt.colorType.rgb * (NoL * atten * smoothFade * spotFactor);
                }
            }
        }
    }

    // 3. Car headlights at night/dusk (bounces warm headlight illumination off walls, curbs, cars).
    uint hlCount = (frameFlags.w >> 8u) & 255u;
    for (uint hi = 0u; hi < hlCount && hi < 6u; ++hi)
    {
        RtHeadlight hl = headlights[hi];
        float3 toHit = hitPos - hl.posHalfSep.xyz;
        float distSq = dot(toHit, toHit);
        if (distSq > 0.25 && distSq < 65.0 * 65.0)
        {
            float dist = sqrt(distSq);
            float3 dir = toHit / dist;
            float cone = dot(dir, hl.fwdIntensity.xyz);
            if (cone > 0.55)
            {
                float NoL = saturate(dot(hitN, -dir));
                float coneFall = smoothstep(0.55, 0.94, cone);
                float distFall = 1.0 / (1.0 + dist * 0.14 + distSq * 0.012);
                directIrr += float3(1.15, 1.02, 0.82) * (hl.fwdIntensity.w * coneFall * distFall * NoL * 2.2);
            }
        }
    }

    // 4. Multi-bounce indirect irradiance from World-Space Spatial Hash Radiance Cache (SHaRC).
    float3 cachedIndirect = rtgiQueryRadianceCache(gRadianceHash, hitPos, hitN, camDist, currentFrame);

    // Subtle open-sky ambient fill on hit surfaces so shadowed surfaces still carry natural sky bounce
    // before the hash grid warms up on disoccluded areas.
    float skyFillWeight = (skyHorizon.w > 0.5) ? 0.12 : 0.28;
    float3 ambientSky = rtgiSampleSky(hitN) * skyFillWeight;

    // Energy-conserving bounce albedo: preserve true physical reflectance (<= 0.80)
    // so multi-bounce SHaRC accumulation stays strictly convergent and never looks self-lit.
    float3 bounceAlbedo = saturate(albedo);
    float bLuma = rtgiLuma(bounceAlbedo);
    if (bLuma > 0.80) bounceAlbedo *= 0.80 / bLuma;

    float3 worldOutgoing = bounceAlbedo * ((directIrr + ambientSky) * RTGI_INV_PI + cachedIndirect * 0.78) + albedo * emissiveBoost * 1.20;

    // 5. Hybrid On-Screen Radiance Enhancement:
    // If the hit point is cleanly visible in the current rendered frame (depth AND normal validated),
    // blend in the exact rendered linear diffuse radiance so bounce rays pick up 2K HD textures,
    // painted signage, emissive brake lights, and glowing tunnel lamps without leaking sunlit
    // exterior car panels onto shadowed car undersides.
    float4 clipPos = float4(
        dot(float4(hitPos, 1.0), viewProjRow0),
        dot(float4(hitPos, 1.0), viewProjRow1),
        dot(float4(hitPos, 1.0), viewProjRow2),
        dot(float4(hitPos, 1.0), viewProjRow3));
    if (clipPos.w > 0.15)
    {
        float2 ndc = clipPos.xy / clipPos.w;
        float2 hitUV = ndc * float2(0.5, -0.5) + 0.5;
        bool inScreen = all(hitUV > 0.015) && all(hitUV < 0.985);
        bool inMirror = mirrorRect.z > mirrorRect.x && all(hitUV >= mirrorRect.xy) && all(hitUV <= mirrorRect.zw);
        if (inScreen && !inMirror)
        {
            uint2 fullSize = uint2(sizes.xy);
            uint2 samplePx = min(uint2(hitUV * sizes.xy), fullSize - 1u);
            float4 hitGeom = gAoGeometry.Load(int3(samplePx, 0));
            if (hitGeom.w < 0.999999 && dot(hitGeom.xyz, hitGeom.xyz) >= 0.5)
            {
                float3 screenViewPos = rtgiViewPosFromGeom((float2(samplePx) + 0.5) * invSizes.xy, hitGeom.w);
                float3 screenWorldPos = rtgiViewToWorldPos(screenViewPos);
                float3 screenWorldN = rtgiViewToWorldDir(normalize(hitGeom.xyz));
                float posErr = length(screenWorldPos - hitPos);
                float hitDistFromCam = length(hitPos - camPos);
                float tol = max(0.18, hitDistFromCam * 0.025);
                float normalAgree = dot(screenWorldN, hitN);
                if (posErr < tol && normalAgree > 0.45)
                {
                    float3 screenLin = decodeSRGBFastHdr(max(gSceneColor.SampleLevel(gLinearClamp, hitUV, 0).rgb, 0.0));
                    if (frameFlags.z != 0u)
                    {
                        float4 sp = gPbrSpec.SampleLevel(gLinearClamp, hitUV, 0);
                        if (sp.a > 0.001)
                            screenLin = max(screenLin - max(sp.rgb, 0.0) * 0.85, 0.0);
                    }
                    float edgeFade = saturate(min(min(hitUV.x, hitUV.y), min(1.0 - hitUV.x, 1.0 - hitUV.y)) * 12.0);
                    float depthMatch = saturate(1.0 - posErr / tol);
                    float normMatch = smoothstep(0.45, 0.85, normalAgree);
                    float blend = edgeFade * depthMatch * normMatch * 0.68;
                    worldOutgoing = lerp(worldOutgoing, screenLin * 1.05, blend);
                }
            }
        }
    }

    // Firefly limiter so single-ray bright hits cannot cause spatial/temporal boiling while keeping bounce punch.
    float peak = max(worldOutgoing.r, max(worldOutgoing.g, worldOutgoing.b));
    if (peak > 5.0) worldOutgoing *= 5.0 / peak;

    // Feed shaded outgoing radiance back into the World-Space Spatial Hash Radiance Cache for next-frame multi-bounce.
    rtgiUpdateRadianceCache(gRadianceHash, hitPos, hitN, camDist, worldOutgoing, currentFrame);
    return worldOutgoing;
}

[numthreads(8, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint2 hp = dispatchThreadId.xy;
    uint2 halfSize = uint2(sizes.zw);
    if (any(hp >= halfSize)) return;

    uint outIdx = hp.y * halfSize.x + hp.x;
    RtReservoir res = (RtReservoir)0;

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

    if (bestDepth >= 0.999999)
    {
        gReservoirOut[outIdx] = res;
        gHalfGiOut[hp] = float4(1.0, 0.0, 0.0, 0.0);
        return;
    }

    float2 centerUV = (float2(pixel) + 0.5) * invSizes.xy;
    if (mirrorRect.z > mirrorRect.x && all(centerUV >= mirrorRect.xy) && all(centerUV <= mirrorRect.zw))
    {
        gReservoirOut[outIdx] = res;
        gHalfGiOut[hp] = float4(1.0, 0.0, 0.0, 0.0);
        return;
    }

    float4 geom = gAoGeometry.Load(int3(pixel, 0));
    if (dot(geom.xyz, geom.xyz) < 0.5)
    {
        gReservoirOut[outIdx] = res;
        gHalfGiOut[hp] = float4(1.0, 0.0, 0.0, 0.0);
        return;
    }

    float z = 1.0 / max(1.0 - bestDepth, 1e-7);
    if (z > 650.0)
    {
        gReservoirOut[outIdx] = res;
        gHalfGiOut[hp] = float4(1.0, 0.0, 0.0, 0.0);
        return;
    }

    float3 viewPos = rtgiViewPosFromGeom(centerUV, bestDepth);
    float3 viewDir = rtgiSafeNormalize(-viewPos, float3(0, 0, -1));
    float3 viewN = normalize(geom.xyz);
    if (dot(viewN, viewDir) < 0.0) viewN = -viewN;

    float3 worldPos = rtgiViewToWorldPos(viewPos);
    float3 worldN = rtgiViewToWorldDir(viewN);
    float3 camPos = float3(invViewRow0.w, invViewRow1.w, invViewRow2.w);
    float camDist = length(worldPos - camPos);

    // Offset ray origin slightly along world normal to eliminate self-intersection without
    // jumping through low-clearance car chassis (~0.12-0.25m above the road).
    float normalBias = max(0.020, camDist * 0.0014);
    float3 rayOrigin = worldPos + worldN * normalBias;

    uint currentFrame = frameFlags.x;
    uint rng = rtgiSeed(hp, currentFrame, 1u);

    static const uint NUM_RAYS = 4u;
    float skyVisAccum = 0.0;
    float chosenTargetPdf = 0.0;

    [unroll] for (uint ri = 0u; ri < NUM_RAYS; ++ri)
    {
        float2 u = rtgiQuasiRand2(hp, currentFrame, ri);
        float pdf = 1.0;
        float3 rayDir = rtgiSampleCosineHemisphere(worldN, u, pdf);

        RayDesc ray;
        ray.Origin = rayOrigin;
        ray.Direction = rayDir;
        ray.TMin = 0.015;
        ray.TMax = viewSign.w;

        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        q.TraceRayInline(gSceneTlas, RAY_FLAG_NONE, 0xFFu, ray);
        q.Proceed();

        float3 sampleRad = 0.0;
        float3 sampleHitPos = rayOrigin + rayDir * 1000.0;
        float3 sampleHitN = -rayDir;

        if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            float hitT = q.CommittedRayT();
            sampleHitPos = rayOrigin + rayDir * hitT;

            uint instId = q.CommittedInstanceID();
            uint primIdx = q.CommittedPrimitiveIndex();
            RtInstanceMeta meta = gInstanceMeta[instId];
            RtTriangleAttr attr = gTriAttrs[meta.triAttrOffset + primIdx];

            float3 hitN = attr.normal;
            if ((meta.flags & 1u) == 0u)
            {
                float3x4 o2w = q.CommittedObjectToWorld3x4();
                hitN = float3(
                    dot(o2w[0].xyz, attr.normal),
                    dot(o2w[1].xyz, attr.normal),
                    dot(o2w[2].xyz, attr.normal));
            }
            hitN = rtgiSafeNormalize(hitN, -rayDir);
            if (dot(hitN, rayDir) > 0.0) hitN = -hitN;
            sampleHitN = hitN;

            float4 packed = rtgiUnpackRgba8(attr.packedAlbedo);
            float3 albedo = saturate(packed.rgb * meta.albedoTint.rgb);
            float emissive = packed.a * 1.5 + meta.albedoTint.a;

            sampleRad = rtgiShadeHit(sampleHitPos, hitN, albedo, emissive, camDist, currentFrame, camPos);

            // True physical multi-scale sky visibility:
            // deep contact occlusion ONLY under tight car chassis/tires/curbs (<1.6m), gentle architectural
            // occlusion from overhangs/pit-bays (1.6..10m), so covered pit bays and grandstands stay luminous
            // and receive warm GI bounce instead of crushing to pitch black.
            skyVisAccum += 0.08 + smoothstep(0.08, 1.6, hitT) * 0.44 + smoothstep(1.6, 10.0, hitT) * 0.28 + smoothstep(10.0, 38.0, hitT) * 0.14;
        }
        else
        {
            // Ray escaped to open sky: full sky visibility. Keep surface-to-surface indirect bounce at 0
            // (since base forward pass already integrates live sky IBL) so we never double-count ambient sky!
            skyVisAccum += 1.0;
            sampleRad = 0.0;
        }

        // RIS reservoir update: sample weight w = (p_hat / p_source) where source pdf = cos(theta)/PI.
        // Because cosine-weighted sampling cancels the BRDF cosine/PI factor, p_hat(L) / pdf = luma(L) * PI.
        float NoL = saturate(dot(worldN, rayDir));
        float pHat = rtgiTargetPdf(sampleRad, worldN, rayDir);
        float w = (rtgiLuma(sampleRad) > 1e-5) ? (pHat / max(pdf, 1e-4)) : 0.0;

        res.wSum += w;
        res.M += 1.0;
        if (w > 0.0 && (rtgiRand(rng) * res.wSum <= w || chosenTargetPdf <= 0.0))
        {
            res.hitPos = sampleHitPos;
            res.hitNormal = sampleHitN;
            res.radiance = sampleRad;
            chosenTargetPdf = pHat;
        }
    }

    // Finalize initial reservoir unbiased contribution weight W = wSum / (M * p_hat).
    float W = (chosenTargetPdf > 1e-5 && res.M > 0.0) ? (res.wSum / (res.M * chosenTargetPdf)) : 0.0;
    res.wSum = min(W, 4.5);
    res.skyVis = skyVisAccum * (1.0 / float(NUM_RAYS));
    gReservoirOut[outIdx] = res;
    // Publish current-frame raw sky visibility + linear depth in scratch half_gi_tex for
    // race-free 3x3 bilateral neighborhood clamping in Pass 2 (overwritten by Pass 3).
    gHalfGiOut[hp] = float4(res.skyVis, z, 1.0, 0.0);
}
