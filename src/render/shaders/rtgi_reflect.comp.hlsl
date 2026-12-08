// Pass 5: DXR 1.1 Hardware Ray-Traced Specular Reflections (RTR) for car paint, glass,
// chrome trim, wheels, and glossy showroom/garage floors.
// Runs at full AO resolution with fast early-out on matte surfaces (~85% of pixels skipped).
// Uses smooth per-pixel interpolated normals from ssrSurface (bound at t5) and the shared
// DXR 1.1 TLAS + SHaRC multi-bounce radiance cache + hybrid screen-space HD radiance.
#include "rtgi_common.hlsli"

RaytracingAccelerationStructure gSceneTlas : register(t0, space0);
StructuredBuffer<RtTriangleAttr> gTriAttrs : register(t1, space0);
StructuredBuffer<RtInstanceMeta> gInstanceMeta : register(t2, space0);
Texture2D<float4> gSceneColor : register(t3, space0);
Texture2D<float4> gAoGeometry : register(t4, space0);
Texture2D<float4> gSsrSurface : register(t5, space0); // Smooth octNormal.rg, ssrWeight.b, signedRoughness.a
Texture2D<float4> gVelocity : register(t6, space0);
Texture2D<float4> gPbrSpec : register(t7, space0);
StructuredBuffer<RtReservoir> gReservoirPrev : register(t8, space0);
Texture2D<float4> gHalfGiInput : register(t9, space0);

RWStructuredBuffer<RtReservoir> gReservoirOut : register(u0, space0);
RWStructuredBuffer<RtHashCell> gRadianceHash : register(u1, space0);
RWTexture2D<float4> gHalfGiOut : register(u2, space0);
RWTexture2D<float4> gRtReflOut : register(u3, space0);

SamplerState gLinearClamp : register(s0, space0);
SamplerState gPointClamp : register(s1, space0);

float3 rtgiDecodeOctNormal(float2 e)
{
    float3 v = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
        v.xy = (1.0 - abs(v.yx)) * float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    return rtgiSafeNormalize(v, float3(0, 1, 0));
}

bool rtgiReflShadowRay(float3 origin, float3 dir, float maxT)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 0.05;
    ray.TMax = maxT;

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gSceneTlas, RAY_FLAG_NONE, 0xFFu, ray);
    q.Proceed();
    return q.CommittedStatus() != COMMITTED_NOTHING;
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
    rtgiBuildBasis(worldN, t, bt);
    return rtgiSafeNormalize(t * (sinTheta * cos(phi)) + bt * (sinTheta * sin(phi)) + worldN * cosTheta, worldN);
}

float3 rtgiShadeReflHit(float3 hitPos, float3 hitN, float3 albedo, float emissiveBoost, float camDist, uint currentFrame, float3 camPos)
{
    float3 directIrr = 0.0;

    // 1. Primary sun with exact RT shadow ray.
    if (sunDirStrength.w > 0.01)
    {
        float3 L = sunDirStrength.xyz;
        float NoL = dot(hitN, L);
        if (NoL > 0.01)
        {
            if (!rtgiReflShadowRay(hitPos + hitN * 0.06, L, 220.0))
                directIrr += sunColorShadow.rgb * (NoL * 1.75);
        }
    }

    // 2. Local showroom / tunnel / track lights.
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
                    directIrr += lt.colorType.rgb * (NoL * atten * smoothFade * spotFactor * 2.0);
            }
        }
    }

    // 3. Car headlights.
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
                directIrr += float3(1.15, 1.02, 0.82) * (hl.fwdIntensity.w * coneFall * distFall * NoL * 2.4);
            }
        }
    }

    // 4. Multi-bounce indirect light from SHaRC cache + live sky fill.
    float3 cachedIndirect = rtgiQueryRadianceCache(gRadianceHash, hitPos, hitN, camDist, currentFrame);
    float skyFillWeight = (skyHorizon.w > 0.5) ? 0.20 : 0.58;
    float3 ambientSky = rtgiSampleSky(hitN) * skyFillWeight;
    float3 worldOut = albedo * ((directIrr * 1.35 + ambientSky) * RTGI_INV_PI + cachedIndirect * 1.10) + albedo * emissiveBoost * 1.25;

    // 5. Hybrid On-Screen HD Radiance: if the reflection hit lies on-screen and matches depth,
    // blend up to 92% crisp rendered scene color (logos, 2K textures, brake lights, car liveries!).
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
                float posErr = length(screenWorldPos - hitPos);
                float hitDistFromCam = length(hitPos - camPos);
                float tol = max(0.32, hitDistFromCam * 0.04);
                if (posErr < tol)
                {
                    float3 screenLin = decodeSRGBFastHdr(max(gSceneColor.SampleLevel(gLinearClamp, hitUV, 0).rgb, 0.0));
                    float edgeFade = saturate(min(min(hitUV.x, hitUV.y), min(1.0 - hitUV.x, 1.0 - hitUV.y)) * 16.0);
                    float depthMatch = saturate(1.0 - posErr / tol);
                    worldOut = lerp(worldOut, screenLin, edgeFade * depthMatch * 0.92);
                }
            }
        }
    }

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
        float2 u = rtgiQuasiRand2(px, frameFlags.x, 7u);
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

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gSceneTlas, RAY_FLAG_NONE, 0xFFu, ray);
    q.Proceed();

    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        float hitT = q.CommittedRayT();
        float3 hitPos = ray.Origin + R * hitT;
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
        hitN = rtgiSafeNormalize(hitN, -R);
        if (dot(hitN, R) > 0.0) hitN = -hitN;

        float4 packed = rtgiUnpackRgba8(attr.packedAlbedo);
        float3 albedo = saturate(packed.rgb * meta.albedoTint.rgb);
        float emissive = packed.a * 1.8 + meta.albedoTint.a;

        float3 reflRad = rtgiShadeReflHit(hitPos, hitN, albedo, emissive, camDist, frameFlags.x, camPos);
        // Smooth range fade into live sky/horizon cubemap at max trace distance.
        float distFade = 1.0 - smoothstep(ray.TMax * 0.78, ray.TMax, hitT);
        gRtReflOut[px] = float4(reflRad, distFade);
    }
    else
    {
        // Escaped to open sky: alpha = 0 hands off seamlessly to live high-res sky/cloud cubemap!
        gRtReflOut[px] = float4(0.0, 0.0, 0.0, 0.0);
    }
}
