// Full-resolution bilateral upsample and diffuse lighting integration for CORTAO SSGI.
#include "srgb.hlsli"

Texture2D<float4> scene : register(t0, space2);
Texture2D<float4> bounce : register(t1, space2);
Texture2D<float> depth : register(t2, space2);
Texture2D<float4> geometry : register(t3, space2);
Texture2D<float4> pbrSpec : register(t4, space2);
Texture2D<float4> preAoScene : register(t5, space2);
SamplerState colorSampler : register(s0, space2);
SamplerState bounceSampler : register(s1, space2);
SamplerState depthSampler : register(s2, space2);
SamplerState surfaceSampler : register(s3, space2);
SamplerState specSampler : register(s4, space2);
SamplerState preAoSampler : register(s5, space2);

cbuffer Settings : register(b0, space3)
{
    float4 clipZW;
    float4 focal;
    float4 grid;       // motionW, motionH, scale (width/motionW), bounceIntensity
    float4 viewUp;     // xyz = world up in view space, w = direct sun share
    float4 sunLight;   // xyz = eye-space sun direction, w = pbrSpecValid (0/1)
    float4 mirrorRect; // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int2 pixel = int2(position.xy);
    float4 color = scene.SampleLevel(colorSampler, uv, 0);
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw))
        return color;

    float d = depth.SampleLevel(depthSampler, uv, 0);
    if (d <= 0 || d >= 1) return color;
    float z = abs((clipZW.z - d * clipZW.w) / (d * clipZW.y - clipZW.x));
    uint giFlags = uint(sunLight.w + 0.5);
    bool rtgiActive = (giFlags & 2u) != 0u;
    float farFade = rtgiActive ? (1.0 - smoothstep(420.0, 650.0, z)) : (1.0 - smoothstep(28.0, 58.0, z));
    if (farFade <= 0.001) return color;

    float3 p = float3((uv * float2(2, -2) + float2(-1, 1) - focal.zw) * z / focal.xy, z);
    float scale = max(grid.z, 1.0);
    float3 incident = 0;
    float3 normSum = 0;
    float rtSkyVisSum = 0;
    float weight = 0;
    if (abs(grid.z - 1.0) < 0.05)
    {
        float4 surf = geometry.Load(int3(pixel, 0));
        float4 light = bounce.Load(int3(pixel, 0));
        if (surf.w < 0.999999 && dot(surf.xyz, surf.xyz) >= 0.5 && light.a > 0.001)
        {
            incident = light.rgb;
            normSum = surf.xyz;
            rtSkyVisSum = saturate(light.a - 1.0);
            weight = 1.0;
        }
    }
    else
    {
        float2 coord = uv * grid.xy - 0.5;
        int2 base = int2(floor(coord));
        float2 f = frac(coord);
        float bestDepthDiff = 1e20;
        float3 bestLight = 0;
        float3 bestNorm = float3(0, 1, 0);
        float bestRtSkyVis = 1.0;
        [unroll] for (int y = 0; y < 2; ++y)
        [unroll] for (int x = 0; x < 2; ++x)
        {
            int2 q = base + int2(x, y);
            if (any(q < 0) || any(q >= int2(grid.xy))) continue;
            float4 surf = geometry.Load(int3(q, 0));
            if (surf.w >= 0.999999 || dot(surf.xyz, surf.xyz) < 0.5) continue;
            float4 light = bounce.Load(int3(q, 0));
            if (light.a <= 0.001) continue;

            float qz = 1.0 / max(1.0 - surf.w, 1e-7);
            float dz = abs(qz - z);
            if (dz < bestDepthDiff)
            {
                bestDepthDiff = dz;
                bestLight = light.rgb;
                bestNorm = surf.xyz;
                bestRtSkyVis = saturate(light.a - 1.0);
            }
            float2 tapUV = (float2(q) + 0.5) / grid.xy;
            float3 tap = float3((tapUV * float2(2, -2) + float2(-1, 1) - focal.zw) * qz / focal.xy, qz);
            float w = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);
            w *= saturate(1.0 - abs(dot(tap - p, surf.xyz)) / max(0.015, z * 0.003));
            w *= saturate(1.0 - dz / max(0.35, z * 0.025));
            incident += w * light.rgb;
            normSum += w * surf.xyz;
            rtSkyVisSum += w * saturate(light.a - 1.0);
            weight += w;
        }
        if (weight <= 0.001 && bestDepthDiff < max(0.45, z * 0.05))
        {
            incident = bestLight;
            normSum = bestNorm;
            rtSkyVisSum = bestRtSkyVis;
            weight = 1.0;
        }
    }

    if (weight <= 0.001) return color;
    float3 indirectIrr = (incident / weight) * farFade;
    float rtSkyVisVal = saturate(rtSkyVisSum / weight);
    bool hasBounce = any(indirectIrr > 0) && dot(indirectIrr, float3(0.2126, 0.7152, 0.0722)) > 1e-5;
    if (!hasBounce && !(rtgiActive && rtSkyVisVal < 0.995)) return color;

    float3 N = dot(normSum, normSum) > 1e-4 ? normalize(normSum) : float3(0, 1, 0);
    float3 V = normalize(-p);
    if (dot(N, V) < 0) N = -N;

    float3 linColor = decodeSRGBFastHdr(max(color.rgb, 0));
    float3 preAoLin = decodeSRGBFastHdr(max(preAoScene.SampleLevel(preAoSampler, uv, 0).rgb, 0));
    bool hasSpecBuf = (giFlags & 1u) != 0u;
    float4 specBuf = hasSpecBuf ? pbrSpec.SampleLevel(specSampler, uv, 0) : float4(0, 0, 0, 0);
    float rough = specBuf.a;

    // Separate specular/IBL from the pre-AO diffuse color so AO darkening in crevices
    // does not suppress diffuse albedo recovery where 1-bounce fill belongs most.
    float3 specIbl = (rough > 0.001) ? min(max(specBuf.rgb, 0), preAoLin) : float3(0, 0, 0);
    float3 diffuseLit = max(preAoLin - specIbl, 0);

    float3 skyUp = dot(viewUp.xyz, viewUp.xyz) > 0.25 ? normalize(viewUp.xyz) : float3(0, 1, 0);
    float hemi = lerp(0.32, 0.78, saturate(dot(N, skyUp) * 0.5 + 0.5));
    float sunTerm = 0.0;
    float sunShare = saturate(viewUp.w);
    if (sunShare > 0.01 && dot(sunLight.xyz, sunLight.xyz) > 0.25)
    {
        float3 L = normalize(sunLight.xyz);
        sunTerm = sunShare * saturate(dot(N, L)) * 0.55;
    }

    float3 groundedLin = linColor;
    if (rtgiActive)
    {
        // Physically grounded ray-traced hemisphere sky occlusion without crushing overhangs/walls black.
        float tightOcc = 1.0 - smoothstep(0.06, 0.42, rtSkyVisVal);
        float rtSkyFloor = lerp(0.58, 0.18, tightOcc);
        float rtao = lerp(rtSkyFloor, 1.0, pow(rtSkyVisVal, 1.10));
        float sunFacingRt = (sunShare > 0.01 && dot(sunLight.xyz, sunLight.xyz) > 0.25) ? saturate(dot(N, normalize(sunLight.xyz))) : 0.0;
        float sunProtect = sunShare * sunFacingRt * 0.48 * smoothstep(0.42, 0.88, rtao);
        float diffVis = lerp(rtao, 1.0, sunProtect * (1.0 - tightOcc * 0.75));
        float3 curSpec = min(specIbl, groundedLin);
        float3 curDiff = max(groundedLin - curSpec, 0.0);
        groundedLin = curDiff * lerp(1.0, diffVis, farFade) +
                      curSpec * lerp(1.0, lerp(0.32, 1.0, pow(rtSkyVisVal, 1.15)), farFade * 0.80);
    }

    float3 finalLin = groundedLin;
    if (hasBounce)
    {
        float estIrr = max(hemi + sunTerm, 0.26);
        float3 estAlbedo = clamp(diffuseLit / estIrr, 0.0, 0.88);
        // Preserve hue in dark crevices without inventing color on pure-black tires/voids.
        float diffLum = dot(diffuseLit, float3(0.2126, 0.7152, 0.0722));
        float darkGate = smoothstep(rtgiActive ? 0.0015 : 0.0025, rtgiActive ? 0.015 : 0.022, diffLum);
        estAlbedo *= darkGate;

        // Attenuate diffuse bounce on smooth mirror-like / chrome pixels.
        float diffuseShare = 1.0;
        if (rough > 0.001)
        {
            float specLum = dot(specIbl, float3(0.2126, 0.7152, 0.0722));
            float specFrac = specLum / max(specLum + diffLum, 1e-4);
            diffuseShare = rtgiActive
                ? (lerp(1.0, 0.52, saturate(specFrac)) * smoothstep(0.015, 0.14, rough))
                : (lerp(1.0, 0.30, saturate(specFrac * 1.15)) * smoothstep(0.04, 0.22, rough));
        }

        // Soft highlight shoulder prevents blowing out already-bright sunlit surfaces while
        // letting bounce light cleanly warm and lift shadowed undersides, walls, and curbs.
        float linLum = dot(groundedLin, float3(0.2126, 0.7152, 0.0722));
        float shoulder = 1.0 / (1.0 + linLum * (rtgiActive ? 0.28 : 0.42));
        float shadowBoost = rtgiActive ? lerp(1.0, 2.45, saturate(1.0 - rtSkyVisVal) * 0.90) : 1.0;
        float brdfScale = rtgiActive ? 0.31830988618 : 1.0;
        float3 diffuseBounce = estAlbedo * indirectIrr * (brdfScale * grid.w * diffuseShare * shoulder * shadowBoost);
        finalLin = max(groundedLin + max(diffuseBounce, 0), groundedLin);
    }
    color.rgb = encodeSRGBFastHdr(max(finalLin, 0));
    return color;
}
