// DXR 1.1 Hardware Ray-Traced Specular Reflections (RTR) for car paint, glass,
// chrome trim, wheels, and glossy showroom/garage floors.
// Runs at full AO resolution with fast early-out on matte surfaces (~85% of pixels skipped).
// Uses smooth per-pixel interpolated normals from ssrSurface (bound at t5) and the shared
// DXR 1.1 TLAS + Aether GI multi-bounce radiance cache + hybrid screen-space HD radiance.
#include "rtgi_common.hlsli"

RaytracingAccelerationStructure gSceneTlas : register(t0, space0);
StructuredBuffer<RtTriangleAttr> gTriAttrs : register(t1, space0);
StructuredBuffer<RtInstanceMeta> gInstanceMeta : register(t2, space0);
Texture2D<float4> gSceneColor : register(t3, space0);
Texture2D<float4> gAoGeometry : register(t4, space0);
Texture2D<float4> gSsrSurface : register(t5, space0); // Smooth octNormal.rg, ssrWeight.b, signedRoughness.a
Texture2D<float4> gVelocity : register(t6, space0);
Texture2D<float4> gPbrSpec : register(t7, space0);
RWTexture2D<float4> gRtReflOut : register(u3, space0);

SamplerState sampler_bilinear_clamp : register(s0, space0);
SamplerState gPointClamp : register(s1, space0);

#include "spartan/rt_gi_common.hlsl"
#include "spartan/surface.hlsli"

float3 rtgiDecodeOctNormal(float2 e)
{
    float3 v = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
        v.xy = (1.0 - abs(v.yx)) * float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    return rtgiSafeNormalize(v, float3(0, 1, 0));
}

// Importance-sample a GGX microfacet half-vector around worldN.
float3 rtgiSampleGgxHalf(float3 worldN, float roughness, float2 u)
{
    float a = max(roughness * roughness, 0.002);
    float a2 = a * a;
    float phi = RTGI_TWO_PI * u.x;
    float cosTheta = sqrt(saturate((1.0 - u.y) / max(1.0 + (a2 - 1.0) * u.y, 1e-5)));
    float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
    float3 t, bt;
    rt_gi_build_basis(worldN, t, bt);
    return rtgiSafeNormalize(t * (sinTheta * cos(phi)) + bt * (sinTheta * sin(phi)) + worldN * cosTheta, worldN);
}

// Adapted from Spartan Engine's reflection shading (c) 2015-2026 Panos Karabelas.
// The triangle stream supplies diffuse albedo, emission and a world normal.
// Until a cell has enough samples, test the sky instead of lighting enclosed hits.
float3 rtgiReflectionLighting(RaySurface hit, bool secondary, out float3 direct)
{
    float confidence, openness;
    float3 cachedDirect;
    float3 cached = radiance_cache_lookup_filtered(hit.position, hit.normal, 0.0f, confidence, openness, cachedDirect);
    bool noLights = sunDirStrength.w <= 0.01f && (frameFlags.w & 0xffffu) == 0u;
    if (secondary && confidence >= 0.85f && (any(cachedDirect > 0.0f) || noLights))
        direct = cachedDirect;
    else
        direct = direct_light(hit.position, hit.normal);

    float3 indirect = cached;
    if (confidence < 1.0f)
    {
        if (confidence < 0.5f)
            openness = sky_visibility(hit.position, hit.normal);
        indirect = lerp(rtgiSampleSky(hit.normal) * openness, cached, confidence);
    }
    return hit.emission + hit.albedo * (direct + indirect);
}

// See spartan/license.md. Screen probes supply filtered irradiance for visible
// hits. Off-screen surfaces need another diffuse ray to keep converging.
void rtgiFeedReflectionCache(RaySurface hit, uint2 pixel, float3 direct, bool onScreen)
{
    float confidence, openness;
    float3 cachedDirect;
    radiance_cache_lookup(hit.position, hit.normal, 0.0f, confidence, openness, cachedDirect);
    // The low six frame bits already select a lane. Rotate the converged
    // 1-in-8 refresh once per sweep so every row stays eligible.
    uint sweep = frameFlags.x >> 6u;
    if (confidence >= 0.85f && ((pixel.x * 7u + pixel.y * 13u + sweep) & 7u) != 0u)
        return;

    if (onScreen && confidence >= 0.35f)
    {
        radiance_cache_update_direct(hit.position, hit.normal, 0.0f, direct);
        return;
    }

    uint seed = (pixel.x * 1973u + pixel.y * 9277u + frameFlags.x * 26699u) | 1u;
    float2 xi = float2(rt_gi_hash_float(seed), rt_gi_hash_float(seed));
    float3 t, b;
    rt_gi_build_basis(hit.normal, t, b);
    float radius = sqrt(xi.x);
    float phi = xi.y * RTGI_TWO_PI;
    float3 bounce = normalize(t * (radius * cos(phi)) + b * (radius * sin(phi)) + hit.normal * sqrt(max(0.0f, 1.0f - xi.x)));

    RayDesc ray = {hit.position + hit.normal * 0.01f, 0.001f, bounce, 32.0f};
    RaySurface farEnd = ray_surface_trace(ray);
    float3 incoming;
    if (farEnd.hit)
    {
        float3 farDirect;
        incoming = rtgiReflectionLighting(farEnd, true, farDirect);
    }
    else
        incoming = rtgiSampleSky(bounce);
    bool emissive = farEnd.hit && any(farEnd.emission > 1e-4f);
    if (!emissive)
        incoming = rt_gi_compress_radiance(max(incoming, 0.0f), 2.0f, 4.0f);
    radiance_cache_update(hit.position, hit.normal, 0.0f, incoming, farEnd.hit ? 0.0f : 1.0f, direct, emissive);
}

float3 rtgiShadeReflHit(RaySurface hit, float3 camPos, uint2 pixel, bool feedCache)
{
    float3 hitPos = hit.position;
    float3 direct;
    float3 worldOut = rtgiReflectionLighting(hit, false, direct);
    bool onScreen = false;

    // Recover rendered texture detail for visible hits that agree with the depth buffer.
    float4 clipPos = float4(
        dot(float4(hitPos, 1.0), viewProjRow0),
        dot(float4(hitPos, 1.0), viewProjRow1),
        dot(float4(hitPos, 1.0), viewProjRow2),
        dot(float4(hitPos, 1.0), viewProjRow3));
    if (clipPos.w > 0.15)
    {
        float2 ndc = clipPos.xy / clipPos.w;
        float2 hitUV = ndc * float2(0.5, -0.5) + 0.5;
        bool inScreen = all(hitUV > 0.01) && all(hitUV < 0.99);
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
                // Clip w also includes the Xbox projection scale. Compare both depths in view space.
                float hitViewZ = dot(hitPos - camPos, camForward.xyz);
                onScreen = abs(screenViewPos.z - hitViewZ) < hitViewZ * 0.08f + 0.15f;
                float posErr = length(screenWorldPos - hitPos);
                float hitDistFromCam = length(hitPos - camPos);
                float tol = max(0.32, hitDistFromCam * 0.04);
                if (posErr < tol)
                {
                    float3 screenLin = decodeSRGBFastHdr(max(gSceneColor.SampleLevel(sampler_bilinear_clamp, hitUV, 0).rgb, 0.0));
                    float edgeFade = saturate(min(min(hitUV.x, hitUV.y), min(1.0 - hitUV.x, 1.0 - hitUV.y)) * 16.0);
                    float depthMatch = saturate(1.0 - posErr / tol);
                    worldOut = lerp(worldOut, screenLin, edgeFade * depthMatch * 0.92);
                }
            }
        }
    }

    // Only the physical light enters the cache, never the composited screen color.
    if (feedCache)
        rtgiFeedReflectionCache(hit, pixel, direct, onScreen);

    float peak = max(worldOut.r, max(worldOut.g, worldOut.b));
    if (peak > 8.0) worldOut *= 8.0 / peak;
    return max(worldOut, 0.0);
}

[numthreads(8, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint2 px = dispatchThreadId.xy;
    uint2 fullSize = uint2(sizes.xy);
    if (any(px >= fullSize)) return;

    // Rotate one cache sample per 8x8 tile. The game traces and shades in
    // one pass, so swap those lanes into one group per 64x64 block. Swap
    // only in-bounds pairs to cover the partial blocks at the image edges.
    uint2 slot = uint2(frameFlags.x, frameFlags.x >> 3u) & 7u;
    uint2 tile = (px >> 3u) & 7u;
    uint2 lane = px & 7u;
    uint2 partner = (px & ~63u) | (lane << 3u) | tile;
    if ((all(tile == slot) || all(lane == slot)) && all(partner < fullSize))
        px = partner;
    bool feedCache = all((px & 7u) == slot);

    float2 uv = (float2(px) + 0.5) * invSizes.xy;
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw))
    {
        gRtReflOut[px] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    // Fast early-out: trace specular rays on all glossy/reflective lit AND unlit surfaces
    // (player & AI cars, windshields, chrome, glass buildings, water, metallic railings, showroom floors).
    float4 surf = gSsrSurface.SampleLevel(gPointClamp, uv, 0);
    float rawRough = abs(surf.a);
    float ssrWeight = surf.b;
    if (rawRough <= 0.001 || ssrWeight <= 0.010 || rawRough >= 0.62)
    {
        gRtReflOut[px] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float4 geom = gAoGeometry.Load(int3(px, 0));
    if (geom.w >= 0.999999)
    {
        gRtReflOut[px] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float z = 1.0 / max(1.0 - geom.w, 1e-7);
    if (z > 165.0)
    {
        gRtReflOut[px] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float3 viewPos = rtgiViewPosFromGeom(uv, geom.w);
    float3 viewDir = rtgiSafeNormalize(-viewPos, float3(0, 0, -1));
    float3 eyeN = rtgiDecodeOctNormal(surf.rg);
    float3 viewN = rtgiSafeNormalize(eyeN * viewSign.xyz, float3(0, 1, 0));
    float ndv = dot(viewN, viewDir);
    if (ndv < 0.02) viewN = rtgiSafeNormalize(viewN + (0.02 - ndv) * viewDir, viewN);

    float3 worldPos = rtgiViewToWorldPos(viewPos);
    float3 worldN = rtgiViewToWorldDir(viewN);
    float3 camPos = float3(invViewRow0.w, invViewRow1.w, invViewRow2.w);
    float3 V = rtgiSafeNormalize(camPos - worldPos, float3(0, 0, 1));
    float camDist = length(worldPos - camPos);

    // Mirror-sharp reflection for clearcoat/chrome/glass; tight GGX lobe for satin paint & floors.
    float3 R = reflect(-V, worldN);
    if (rawRough > 0.16)
    {
        // This pass has only a spatial resolve. Keep its sampling pattern stable.
        float2 u = rtgiQuasiRand2(px, 0u, 7u);
        float3 H = rtgiSampleGgxHalf(worldN, rawRough * 0.18, u);
        float3 ggxR = reflect(-V, H);
        if (dot(ggxR, worldN) > 0.02) R = rtgiSafeNormalize(ggxR, R);
    }

    // Bias along geometric normal to eliminate self-intersection on flat billboards & coarse car panels.
    float3 geomWorldN = (dot(geom.xyz, geom.xyz) >= 0.5) ? rtgiViewToWorldDir(normalize(geom.xyz)) : worldN;
    if (dot(geomWorldN, V) < 0.0) geomWorldN = -geomWorldN;
    float3 biasN = rtgiSafeNormalize(geomWorldN + worldN * 0.35, geomWorldN);
    float normalBias = max(0.085, camDist * 0.005);

    RayDesc ray;
    ray.Origin = worldPos + biasN * normalBias;
    ray.Direction = R;
    ray.TMin = 0.12;
    ray.TMax = (skySunSide.w > 0.5) ? 45.0 : 165.0;

    RaySurface hit = ray_surface_trace(ray);
    if (hit.hit)
    {
        float3 reflRad = rtgiShadeReflHit(hit, camPos, px, feedCache);
        // Smooth range fade into live sky/horizon cubemap at max trace distance.
        float distFade = 1.0 - smoothstep(ray.TMax * 0.78, ray.TMax, hit.hit_distance);
        // Premultiply before the full-resolution resolve interpolates hits with misses.
        gRtReflOut[px] = float4(reflRad * distFade, distFade);
    }
    else
    {
        // Escaped to open sky: alpha = 0 hands off seamlessly to live high-res sky/cloud cubemap!
        gRtReflOut[px] = float4(0.0, 0.0, 0.0, 0.0);
    }
}
