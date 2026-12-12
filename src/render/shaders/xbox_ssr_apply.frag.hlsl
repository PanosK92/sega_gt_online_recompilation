// Screen-space reflections with full-resolution depth raymarching, smooth
// interpolated view-space normals, glossy cone filtering, and seamless
// cubemap fallback where screen-space rays miss.
#include "srgb.hlsli"

Texture2D<float4> sceneColor : register(t0, space2);
Texture2D<float> sceneDepth : register(t1, space2);
Texture2D<float4> pbrSpec : register(t2, space2);
Texture2D<float4> ssrSurface : register(t3, space2);
Texture2D<float4> baseline : register(t4, space2);
Texture2D<float4> geometry : register(t5, space2);
Texture2D<float4> rtRefl : register(t6, space2);
SamplerState linearClamp : register(s0, space2);
SamplerState depthPoint : register(s1, space2);
SamplerState specPoint : register(s2, space2);
SamplerState surfacePoint : register(s3, space2);
SamplerState baselinePoint : register(s4, space2);
SamplerState geomPoint : register(s5, space2);
SamplerState rtReflLinear : register(s6, space2);

cbuffer Settings : register(b0, space3)
{
    float4 clipZW;
    float4 focalOffset;
    float4 viewSignFlags; // xyz = sign(m[0], m[5], m[11]), w = flags (1=ssrSurface, 2=baseline, 4=hdr, 8=parked, 16=rtRefl)
    float4 frameInfo;     // width, height, invW, invH
    float4 mirrorRect;    // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
    float4 extra;         // frameIndex, rtReflInvW, rtReflInvH, 0
};

float linearDepth(float rawDepth)
{
    if (rawDepth <= 0.0 || rawDepth >= 1.0) return 0.0;
    return abs((clipZW.z - rawDepth * clipZW.w) / (rawDepth * clipZW.y - clipZW.x));
}

float3 viewPosition(float2 uv, float z)
{
    return float3((uv * float2(2.0, -2.0) + float2(-1.0, 1.0) - focalOffset.zw) * z / focalOffset.xy, z);
}

float2 projectUV(float3 p)
{
    float2 ndc = p.xy / p.z * focalOffset.xy + focalOffset.zw;
    return ndc * float2(0.5, -0.5) + float2(0.5, 0.5);
}

float3 decodeOctNormal(float2 e)
{
    float3 v = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
        v.xy = (1.0 - abs(v.yx)) * float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    return normalize(v);
}

bool inMirror(float2 uv)
{
    return mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw);
}

float ign(float2 pixel, float frame)
{
    float2 p = pixel + frac(frame * 0.61803398875) * 5.588238;
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    uint cw, ch;
    sceneColor.GetDimensions(cw, ch);
    int2 colorPx = clamp(int2(uv * float2(cw, ch)), int2(0, 0), int2(cw, ch) - 1);
    float4 color = sceneColor.Load(int3(colorPx, 0));
    if (inMirror(uv)) return color;

    uint flags = uint(viewSignFlags.w + 0.5);
    bool hasSsrSurface = (flags & 1u) != 0u;
    bool hasBaseline = (flags & 2u) != 0u;
    bool hdrOutput = (flags & 4u) != 0u;
    bool parked = (flags & 8u) != 0u;
    bool hasRtRefl = (flags & 16u) != 0u;

    float rawDepth = sceneDepth.SampleLevel(depthPoint, uv, 0);
    float z = linearDepth(rawDepth);
    if (z <= 0.0) return color;

    float3 viewPos = viewPosition(uv, z);
    float3 viewDir = normalize(viewPos);

    float3 N = 0;
    float ssrWeight = 0;
    float ssrRough = 1.0;
    float3 fallbackRefl = 0;
    bool usePbrPath = false;

    if (hasSsrSurface)
    {
        float4 surf = ssrSurface.SampleLevel(surfacePoint, uv, 0);
        float rawRough = abs(surf.a);
        if (surf.b > 0.004 && rawRough > 0.001)
        {
            float3 eyeN = decodeOctNormal(surf.rg);
            N = normalize(eyeN * viewSignFlags.xyz);
            float ndv = dot(N, -viewDir);
            if (ndv < 0.02) N = normalize(N + (0.02 - ndv) * (-viewDir));
            ssrWeight = surf.b;
            ssrRough = rawRough;
            fallbackRefl = max(pbrSpec.SampleLevel(specPoint, uv, 0).rgb, 0.0);
            usePbrPath = true;
        }
    }

    if (!usePbrPath)
    {
        if (!hasBaseline) return color;
        float4 car = baseline.SampleLevel(baselinePoint, uv, 0);
        if (car.a < 0.0 || abs(car.a - rawDepth) > 1e-4) return color;
        float strength = saturate(max(car.r, max(car.g, car.b)));
        if (strength < 0.01) return color;
        float4 g = geometry.SampleLevel(geomPoint, uv, 0);
        if (g.a >= 1.0 || dot(g.xyz, g.xyz) < 0.25) return color;
        N = normalize(g.xyz);
        if (dot(N, viewDir) > 0.0) N = -N;
        ssrWeight = saturate(max(strength, 0.28));
        ssrRough = 0.08;
        fallbackRefl = max(car.rgb, 0.0);
    }

    // Rough matte surfaces rely on cubemap/IBL; skip tracing cleanly.
    float roughFade = 1.0 - smoothstep(0.32, 0.58, ssrRough);
    if (roughFade <= 0.002) return color;

    // Fast DXR 1.1 Hardware Ray-Traced Reflection composite (360-degree world reflections,
    // including off-screen cars, barriers, buildings, bridges & showroom interiors!).
    if (hasRtRefl && usePbrPath)
    {
        float rtRoughFade = 1.0 - smoothstep(0.42, 0.62, ssrRough);
        float rtDistFade = parked ? 1.0 : (1.0 - smoothstep(115.0, 185.0, z));
        if (rtRoughFade <= 0.002 || rtDistFade <= 0.002) return color;

        float4 centerRt = rtRefl.SampleLevel(rtReflLinear, uv, 0);
        float3 rtSum = centerRt.rgb * (2.0 * centerRt.a);
        float alphaSum = centerRt.a * 2.0;
        float wSum = 2.0;

        // Roughness-aware bilateral smoothing on satin paint/floors; mirror-sharp on chrome/clearcoat.
        float blurRad = clamp((ssrRough - 0.04) * 5.0, 0.0, 2.2);
        if (blurRad > 0.15)
        {
            float2 rtStep = max(extra.yz, frameInfo.zw) * blurRad;
            static const float2 kCross[4] = {
                float2( 1.0,  0.0), float2(-1.0,  0.0),
                float2( 0.0,  1.0), float2( 0.0, -1.0)
            };
            float zTol = max(0.35, z * 0.05);
            [unroll] for (int ti = 0; ti < 4; ++ti)
            {
                float2 tapUV = clamp(uv + kCross[ti] * rtStep, 0.001, 0.999);
                if (inMirror(tapUV)) continue;
                float tapZ = linearDepth(sceneDepth.SampleLevel(depthPoint, tapUV, 0));
                if (tapZ > 0.0 && abs(tapZ - z) < zTol)
                {
                    float4 tapRt = rtRefl.SampleLevel(rtReflLinear, tapUV, 0);
                    rtSum += tapRt.rgb * tapRt.a;
                    alphaSum += tapRt.a;
                    wSum += 1.0;
                }
            }
        }

        float rtAlpha = saturate(alphaSum / wSum);
        float confidence = saturate(rtAlpha * rtRoughFade * rtDistFade);
        if (confidence <= 0.002) return color;

        float3 hitLin = max(rtSum / max(alphaSum, 1e-4), 0.0);
        if (!hdrOutput)
        {
            float hitLuma = dot(hitLin, float3(0.2126, 0.7152, 0.0722));
            float hot = smoothstep(0.60, 1.0, hitLuma);
            hitLin *= 1.0 + 0.55 * hot * hot;
        }
        float3 sceneLin = decodeSRGB(max(color.rgb, 0.0));
        float3 clampedFallback = min(fallbackRefl, sceneLin);
        // Replace the sampled environment using the same material weight.
        float3 rtRadiance = hitLin * ssrWeight;
        // The authored light cards are absent from the ray-tracing geometry.
        // Retain those highlights when a ray finds a darker surface behind
        // them. Use incident radiance so this also works on dark paint.
        float3 incident = fallbackRefl / max(ssrWeight, 1e-4);
        float highlight = smoothstep(0.35, 1.0, dot(incident, float3(0.2126, 0.7152, 0.0722)));
        rtRadiance = lerp(rtRadiance, max(rtRadiance, clampedFallback), highlight);
        float3 finalLin = max(sceneLin + confidence * (rtRadiance - clampedFallback), 0.0);
        return float4(encodeSRGB(finalLin), color.a);
    }

    // Distance fade so distant low-res horizon geometry stays on cubemap.
    float distFade = parked ? 1.0 : (1.0 - smoothstep(45.0, 95.0, z));
    if (distFade <= 0.002) return color;

    float3 R = reflect(viewDir, N);
    // Smoothly fall back to cubemap when the reflection ray points almost straight back at the camera.
    float facingFade = smoothstep(-0.88, -0.22, R.z);
    if (facingFade <= 0.002) return color;

    // Start slightly off the surface along the normal to prevent self-intersection.
    float normalBias = max(0.015, z * 0.003);
    float3 p0 = viewPos + N * normalBias;
    float maxTraceDist = parked ? 32.0 : 85.0;
    float3 p1 = p0 + R * maxTraceDist;

    // Clip endpoint against the near plane so invZ stays positive and finite.
    float nearZ = max(0.20, p0.z * 0.04);
    if (p1.z < nearZ && R.z < -1e-5)
    {
        float tNear = max((nearZ - p0.z) / R.z, 0.0);
        p1 = p0 + R * tNear;
    }
    if (p1.z <= 0.01) return color;

    float2 uv0 = projectUV(p0);
    float2 uv1 = projectUV(p1);
    float invZ0 = 1.0 / p0.z;
    float invZ1 = 1.0 / p1.z;

    // Clip the 2D screen segment to [0, 1] x [0, 1] so every step stays on-screen.
    float2 duv = uv1 - uv0;
    float tMax = 1.0;
    if (duv.x > 1e-6) tMax = min(tMax, (1.0 - uv0.x) / duv.x);
    else if (duv.x < -1e-6) tMax = min(tMax, (0.0 - uv0.x) / duv.x);
    if (duv.y > 1e-6) tMax = min(tMax, (1.0 - uv0.y) / duv.y);
    else if (duv.y < -1e-6) tMax = min(tMax, (0.0 - uv0.y) / duv.y);
    tMax = saturate(tMax);

    float2 endUV = uv0 + duv * tMax;
    float pixelSpan = length((endUV - uv0) * frameInfo.xy);
    if (pixelSpan < 2.0) return color;

    float jitter = ign(position.xy, extra.x);
    const int kSteps = 64;
    const float kInvSteps = 1.0 / float(kSteps);

    bool hit = false;
    float2 hitUV = 0;
    float hitS = 0;
    float hitZ = 0;
    float prevS = 0;
    float prevRayZ = p0.z;

    [loop]
    for (int i = 1; i <= kSteps; ++i)
    {
        float u = (float(i) - 1.0 + jitter) * kInvSteps;
        float s = tMax * pow(u, 1.35);
        float2 sampleUV = lerp(uv0, uv1, s);
        if (any(sampleUV <= 0.001) || any(sampleUV >= 0.999)) break;

        float invZ = lerp(invZ0, invZ1, s);
        if (invZ <= 1e-5) break;
        float rayZ = 1.0 / invZ;

        if (!inMirror(sampleUV))
        {
            float sampleRaw = sceneDepth.SampleLevel(depthPoint, sampleUV, 0);
            float sceneZ = linearDepth(sampleRaw);
            if (sceneZ > 0.0)
            {
                float dz = rayZ - sceneZ;
                float stepDz = abs(rayZ - prevRayZ);
                float thickness = max(parked ? 0.22 : 0.35, rayZ * 0.04 + stepDz * 1.6);
                if (dz > 0.0 && dz < thickness)
                {
                    // Refine intersection with 5-step binary search between prevS and s.
                    float lo = prevS;
                    float hi = s;
                    float bestS = s;
                    float bestZ = sceneZ;
                    [unroll]
                    for (int b = 0; b < 5; ++b)
                    {
                        float mid = 0.5 * (lo + hi);
                        float2 midUV = lerp(uv0, uv1, mid);
                        float midRayZ = 1.0 / lerp(invZ0, invZ1, mid);
                        float midSceneZ = linearDepth(sceneDepth.SampleLevel(depthPoint, midUV, 0));
                        if (midSceneZ > 0.0 && midRayZ >= midSceneZ && (midRayZ - midSceneZ) < thickness * 1.2)
                        {
                            hi = mid;
                            bestS = mid;
                            bestZ = midSceneZ;
                        }
                        else
                        {
                            lo = mid;
                        }
                    }

                    float2 refinedUV = lerp(uv0, uv1, bestS);
                    float refinedRayZ = 1.0 / lerp(invZ0, invZ1, bestS);
                    float refinedSceneZ = linearDepth(sceneDepth.SampleLevel(depthPoint, refinedUV, 0));
                    float finalDz = refinedRayZ - refinedSceneZ;
                    if (!inMirror(refinedUV) && refinedSceneZ > 0.0 && finalDz > -0.06 && finalDz < thickness * 1.25)
                    {
                        // Reject immediate self-hits within ~1.5 pixels of the origin.
                        float2 deltaPx = (refinedUV - uv) * frameInfo.xy;
                        if (dot(deltaPx, deltaPx) > 2.25)
                        {
                            hit = true;
                            hitUV = refinedUV;
                            hitS = bestS / max(tMax, 1e-4);
                            hitZ = refinedSceneZ;
                            break;
                        }
                    }
                }
            }
        }
        prevS = s;
        prevRayZ = rayZ;
    }

    if (!hit) return color;

    // Smooth edge and range attenuation so SSR hands off seamlessly to the cubemap.
    float edgeDist = min(min(hitUV.x, 1.0 - hitUV.x), min(hitUV.y, 1.0 - hitUV.y));
    float edgeFade = smoothstep(0.0, 0.10, edgeDist);
    float rangeFade = 1.0 - smoothstep(0.88, 1.0, hitS);
    float confidence = saturate(edgeFade * rangeFade * facingFade * roughFade * distFade);
    if (confidence <= 0.002) return color;

    // Roughness-aware glossy cone filter around hitUV with depth-outlier rejection
    // so blurred reflections stay clean and never bleed foreground silhouettes.
    float hitPxDist = length((hitUV - uv) * frameInfo.xy);
    float conePx = clamp(ssrRough * ssrRough * hitPxDist * 0.22 + (ssrRough > 0.04 ? 0.5 : 0.0), 0.0, 7.0);
    float3 hitLin = decodeSRGB(max(sceneColor.SampleLevel(linearClamp, hitUV, 0).rgb, 0.0));
    if (conePx > 0.35)
    {
        float angle = jitter * 6.2831853;
        float ca = cos(angle), sa = sin(angle);
        float2 offsets[4] = {
            float2( ca,  sa),
            float2(-sa,  ca),
            float2(-ca, -sa),
            float2( sa, -ca)
        };
        float3 sumLin = hitLin * 1.5;
        float sumW = 1.5;
        float depthTol = max(0.35, hitZ * 0.12);
        [unroll]
        for (int k = 0; k < 4; ++k)
        {
            float2 tapUV = clamp(hitUV + offsets[k] * conePx * frameInfo.zw, 0.001, 0.999);
            if (inMirror(tapUV)) continue;
            float tapZ = linearDepth(sceneDepth.SampleLevel(depthPoint, tapUV, 0));
            if (tapZ > 0.0 && abs(tapZ - hitZ) < depthTol)
            {
                sumLin += decodeSRGB(max(sceneColor.SampleLevel(linearClamp, tapUV, 0).rgb, 0.0));
                sumW += 1.0;
            }
        }
        hitLin = sumLin / sumW;
    }

    // In SDR scenes, match the dynamic-range highlight boost that pbrShadeLit gives
    // to bright cubemap spots so reflected lights and walls carry matching energy.
    if (!hdrOutput && usePbrPath)
    {
        float hitLuma = dot(hitLin, float3(0.2126, 0.7152, 0.0722));
        float hot = smoothstep(0.60, 1.0, hitLuma);
        hitLin *= 1.0 + 0.65 * hot * hot;
    }

    float3 sceneLin = decodeSRGB(max(color.rgb, 0.0));
    float3 clampedFallback = min(fallbackRefl, sceneLin);
    float3 ssrRadiance = hitLin * ssrWeight;

    // Replace the cubemap contribution on SSR hits; leave misses untouched as exact cubemap fallback.
    float3 finalLin = max(sceneLin + confidence * (ssrRadiance - clampedFallback), 0.0);
    return float4(encodeSRGB(finalLin), color.a);
}
