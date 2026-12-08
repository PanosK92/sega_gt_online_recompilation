#include "srgb.hlsli"
Texture2D<float4> scene : register(t0, space2);
#ifdef XBOX_CONTACT_SHADOWS
Texture2D<float> visibility : register(t1, space2);
Texture2D<float> sceneDepth : register(t2, space2);
Texture2D<float4> surfaces : register(t3, space2);
Texture2D<float> sunShadow : register(t4, space2);
Texture2D<float> playerShadow : register(t5, space2);
Texture2D<float4> pbrSpec : register(t6, space2);
Texture2D<float> pointShadow : register(t7, space2);
Texture2D<float4> aoVisibility : register(t8, space2);
Texture2D<float4> ssgiBounce : register(t9, space2);
Texture2D<float4> ssrSurface : register(t10, space2);
ByteAddressBuffer stageIbl : register(t11, space2);
SamplerState colorSampler : register(s0, space2);
SamplerState aoSampler : register(s1, space2);
SamplerState depthSampler : register(s2, space2);
SamplerState surfaceSampler : register(s3, space2);
SamplerComparisonState sunSampler : register(s4, space2);
SamplerComparisonState playerShadowSampler : register(s5, space2);
SamplerState specSampler : register(s6, space2);
SamplerComparisonState pointShadowSampler : register(s7, space2);
SamplerState aoVisSampler : register(s8, space2);
SamplerState ssgiSampler : register(s9, space2);
SamplerState ssrSurfaceSampler : register(s10, space2);
#else
Texture2D<float4> visibility : register(t1, space2);
Texture2D<float> sceneDepth : register(t2, space2);
Texture2D<float4> surfaces : register(t3, space2);
Texture2D<float4> pbrSpec : register(t4, space2);
Texture2D<float4> ssgiBounce : register(t5, space2);
ByteAddressBuffer stageIbl : register(t6, space2);
SamplerState colorSampler : register(s0, space2);
SamplerState aoSampler : register(s1, space2);
SamplerState depthSampler : register(s2, space2);
SamplerState surfaceSampler : register(s3, space2);
SamplerState specSampler : register(s4, space2);
SamplerState ssgiSampler : register(s5, space2);
#endif
#include "xbox_stage_ibl.hlsli"
cbuffer Settings : register(b0, space3)
{
    float4 options, clipZW, focalOffset;
#ifdef XBOX_CONTACT_SHADOWS
    float4 viewSign;          // xyz = sign of proj (m0, m5, m11), w = flags (bit0 CSM, bit1 player, bit2 SSS, bit3 pbrSpec, bit4 parked, bit5 pointShadow)
    float4 sunLightView;      // xyz = positive-Z view-space direction toward sun, w = SSS intensity
    float4 mirrorRect;        // normalized UV rect (x0, y0, x1, y1) of rear-view mirror to exclude
    float4 invViewRow0;       // eye -> world transform rows
    float4 invViewRow1;
    float4 invViewRow2;
    float4 sunRight;          // xyz = world light right, w = 1 / cascadeSize
    float4 sunUp;             // xyz = world light up, w = sun angular radius
    float4 sunForward;        // xyz = world light forward, w = max shadow distance
    float4 sunOrigins[4];     // xyz = cascade origin in world space, w = 1 / cascadeHalfExtent
    float4 sunDepthRanges[4]; // x = zNear, y = 1 / (zFar - zNear), z = splitNear, w = splitFar
    float4 playerOrigin;      // xyz = player shadow origin in world space, w = 1 / playerHalfExtent
    float4 playerDepthRange;  // x = zNear, y = 1 / (zFar - zNear), z = 1 / playerSize, w = enabled
    float4 pointLightPos;     // xyz = world position of local point light, w = range
    float4 pointLightColor;   // xyz = linear diffuse, w = shadow weight (0 = inactive)
    float4 pointLightAtten;   // x = att0, y = att1, z = att2, w = 1 / pointTileSize
    float4 pointShadowProj;   // x = zNear, y = zFar, z = physical light radius (m), w = dir shadow weight
    float4 aoParams;          // x = aoIntensity (0=disabled), y = ssgiIntensity (0=disabled), z = bentNormals (0/1), w = sunShare
    float4 aoViewUp;          // xyz = world up in view space, w = sunShare
    float4 aoSunLight;        // xyz = eye-space sun direction, w = unused
#else
    float4 viewUp;     // xyz = world up in view space, w = direct sun share
    float4 sunLight;   // xyz = eye-space sun direction, w = bit0 bentNormals, bit1 pbrSpecValid
    float4 mirrorRect; // normalized UV rect (x0, y0, x1, y1) of rear-view mirror to exclude
    float4 ssgiParams; // x = fused SSGI bounce intensity (0 = disabled)
#endif
};

float3 depthSurfaceAt(int2 coord, float2 invDepthSize)
{
    float d = sceneDepth.Load(int3(coord, 0));
    if (d <= 0.0 || d >= 1.0) return 0.0;
    float2 tapUV = (float2(coord) + 0.5) * invDepthSize;
    float z = abs((clipZW.z - d * clipZW.w) / (d * clipZW.y - clipZW.x));
    return float3((tapUV * float2(2.0, -2.0) + float2(-1.0, 1.0) - focalOffset.zw) * z / focalOffset.xy, z);
}

float3 depthDiff(float3 p, float3 minus, float3 plus)
{
    if (plus.z <= 0.0 || (minus.z > 0.0 && abs(p.z - minus.z) < abs(plus.z - p.z)))
        return minus.z > 0.0 ? p - minus : 0.0;
    return plus - p;
}

// Reconstruct surface normal at native depth-buffer resolution for silhouette
// fallback (e.g. tires on a garage floor) and distant terrain where FP16 surf.w quantizes.
float3 reconstructDepthNormal(float2 uv, float3 fallback, bool tightStep)
{
    uint dw, dh;
    sceneDepth.GetDimensions(dw, dh);
    int2 depthSize = int2(dw, dh);
    float2 invDepthSize = 1.0 / float2(depthSize);
    int2 stepPx = tightStep ? int2(1, 1) : max(int2(round(float2(depthSize) / max(options.yz, float2(1.0, 1.0)))), int2(2, 2));
    int2 c = clamp(int2(uv * float2(depthSize)), int2(0, 0), depthSize - 1);
    float3 p = depthSurfaceAt(c, invDepthSize);
    if (p.z <= 0.0) return fallback;
    int2 xm = int2(max(c.x - stepPx.x, 0), c.y);
    int2 xp = int2(min(c.x + stepPx.x, depthSize.x - 1), c.y);
    int2 ym = int2(c.x, max(c.y - stepPx.y, 0));
    int2 yp = int2(c.x, min(c.y + stepPx.y, depthSize.y - 1));
    float3 dx = depthDiff(p, depthSurfaceAt(xm, invDepthSize), depthSurfaceAt(xp, invDepthSize));
    float3 dy = depthDiff(p, depthSurfaceAt(ym, invDepthSize), depthSurfaceAt(yp, invDepthSize));
    float3 n = cross(dx, dy);
    float len2 = dot(n, n);
    if (len2 <= 1e-24) return fallback;
    n *= rsqrt(len2);
    return dot(n, p) > 0.0 ? -n : n;
}

#ifdef XBOX_CONTACT_SHADOWS
static const float2 kVogel6[6] = {
    float2( 0.288675,  0.000000),
    float2(-0.368723,  0.337546),
    float2( 0.056400, -0.643008),
    float2( 0.428643,  0.631553),
    float2(-0.857827, -0.123107),
    float2( 0.777221, -0.613528)
};

static const float2 kVogel8[8] = {
    float2( 0.250000,  0.000000),
    float2(-0.319323,  0.292323),
    float2( 0.048844, -0.556862),
    float2( 0.371216,  0.546941),
    float2(-0.742900, -0.106614),
    float2( 0.673093, -0.531331),
    float2(-0.181841,  0.903227),
    float2(-0.569820, -0.793111)
};

static const float2 kVogel10[10] = {
    float2( 0.223607,  0.000000),
    float2(-0.285611,  0.261462),
    float2( 0.043687, -0.498072),
    float2( 0.332026,  0.489199),
    float2(-0.664470, -0.095358),
    float2( 0.602033, -0.475237),
    float2(-0.162643,  0.807871),
    float2(-0.509662, -0.709380),
    float2( 0.920663,  0.129322),
    float2(-0.804469,  0.581163)
};

static const float2 kVogel12[12] = {
    float2( 0.204124,  0.000000),
    float2(-0.260726,  0.238681),
    float2( 0.039881, -0.454676),
    float2( 0.303097,  0.446575),
    float2(-0.606575, -0.087050),
    float2( 0.549578, -0.433830),
    float2(-0.148473,  0.737482),
    float2(-0.465256, -0.647572),
    float2( 0.840446,  0.118054),
    float2(-0.734376,  0.530527),
    float2( 0.232391, -0.892412),
    float2( 0.568173,  0.779837)
};

static const float2 kVogel16[16] = {
    float2( 0.176777,  0.000000),
    float2(-0.225795,  0.206704),
    float2( 0.034538, -0.393761),
    float2( 0.262490,  0.386745),
    float2(-0.525309, -0.075387),
    float2( 0.475948, -0.375708),
    float2(-0.128581,  0.638678),
    float2(-0.402924, -0.560814),
    float2( 0.727848,  0.102238),
    float2(-0.635988,  0.459450),
    float2( 0.201256, -0.772851),
    float2( 0.492053,  0.675359),
    float2(-0.880814, -0.070671),
    float2( 0.761614, -0.517726),
    float2(-0.263307,  0.880970),
    float2(-0.564642, -0.765421)
};

float shadowIGN(float2 p)
{
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float2 rotVogel(float2 v, float ca, float sa)
{
    return float2(v.x * ca - v.y * sa, v.x * sa + v.y * ca);
}

float2 sunAtlasUV(float2 q, int cascade)
{
    float2 tile = float2(float(cascade & 1), float(cascade >> 1));
    return (q + tile) * 0.5;
}

bool sunCascadeCoords(float3 worldPos, int cascade, out float2 uv, out float depth)
{
    float4 origin = sunOrigins[cascade];
    float4 depthRange = sunDepthRanges[cascade];
    if (origin.w <= 0.0 || depthRange.y <= 0.0 || depthRange.w <= depthRange.z)
    {
        uv = 0.0;
        depth = 0.0;
        return false;
    }
    float3 rel = worldPos - origin.xyz;
    uv = float2(dot(rel, sunRight.xyz), -dot(rel, sunUp.xyz)) * origin.w * 0.5 + 0.5;
    depth = (dot(rel, sunForward.xyz) - depthRange.x) * depthRange.y;
    return all(uv > 0.01) && all(uv < 0.99) && depth > 0.002 && depth < 0.998;
}

float3 decodeOctNormal(float2 e)
{
    float3 v = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
        v.xy = (1.0 - abs(v.yx)) * float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    return normalize(v);
}

float sampleSunCascade(float3 worldPos, float3 worldNormal, float csmNdotL, int cascade, bool isParked, float ca, float sa, float pixelWorld)
{
    float4 origin = sunOrigins[cascade];
    float4 depthRange = sunDepthRanges[cascade];
    float texel = sunRight.w;
    float worldTexel = 2.0 * texel / origin.w;
    float clampedNdotL = max(csmNdotL, 0.0);
    float slope = saturate(1.0 - clampedNdotL);
    float tanSlope = min(sqrt(max(1.0 - clampedNdotL * clampedNdotL, 0.0)) / max(clampedNdotL, 0.16), 5.5);
    float normalBias;
    float bias;
    if (cascade >= 2)
    {
        // Scale distant cascade bias with the active render pixel footprint (especially under
        // upscalers like DLSS/FSR) and grazing slope so distant mountains never self-shadow or flicker.
        float farStep = max(worldTexel, pixelWorld * 0.75);
        normalBias = min(farStep * (1.8 + 2.8 * slope), cascade == 2 ? 1.1 : 2.4);
        float pcfSlopeZ = farStep * (1.1 + 1.05 * tanSlope);
        bias = max(0.00025, min(pcfSlopeZ, cascade == 2 ? 1.5 : 3.2) * depthRange.y);
    }
    else
    {
        // Keep Cascade 0 tight for car/road contact, while scaling Cascade 1 with the render
        // pixel footprint so mid-range hillsides stay bias-matched under DLSS/FSR upscaling.
        float nearStep = (cascade == 1 && !isParked) ? max(worldTexel, pixelWorld * 0.55) : worldTexel;
        normalBias = min(max(nearStep * (1.8 + 3.0 * slope), isParked ? (0.020 + 0.028 * slope) : 0.0), cascade == 1 ? 0.55 : 0.35);
        float nearSlopeZ = nearStep * (0.80 + 0.95 * tanSlope);
        bias = max(isParked ? 0.00045 : 0.00018, min(nearSlopeZ, cascade == 1 ? 0.85 : 0.45) * depthRange.y);
    }
    float3 biasedPos = worldPos + worldNormal * normalBias;
    float3 rel = biasedPos - origin.xyz;
    float2 uv = float2(dot(rel, sunRight.xyz), -dot(rel, sunUp.xyz)) * origin.w * 0.5 + 0.5;
    float depth = (dot(rel, sunForward.xyz) - depthRange.x) * depthRange.y;
    if (any(uv <= 0.001) || any(uv >= 0.999) || depth <= 0.0 || depth >= 1.0)
        return 1.0;

    float reference = depth - bias;
    // Receiver-plane depth gradient in shadow UV space so PCF/PCSS taps stay on the receiver
    // triangle's own plane instead of self-shadowing across steep grazing slopes.
    float2 rpSlope = float2(dot(worldNormal, sunRight.xyz), -dot(worldNormal, sunUp.xyz))
                   * (2.0 * depthRange.y / (origin.w * max(clampedNdotL, 0.14)));
    float maxRpOffset = bias * 4.0;
    float angularRadius = sunUp.w;
    float halfTexel = 0.5 * texel;
    float maxTexel = 1.0 - halfTexel;

    // Distant cascades (52..460m) have sub-pixel penumbrae; rotated 4-tap PCF matches PCSS
    // visually while eliminating blocker search and extra atlas fetches per distant pixel.
    // Tighten PCF spread on steep grazing faces so taps stay on the receiver plane.
    [branch] if (cascade >= 2)
    {
        float baseFarRadius = (cascade == 2 ? 2.0 : 2.6) * texel;
        float farRadius = lerp(baseFarRadius, 0.85 * texel, slope * slope);
        float vis = 0.0;
        [unroll] for (int j = 0; j < 4; ++j)
        {
            float2 tapDelta = rotVogel(kVogel8[j * 2], ca, sa) * farRadius;
            float2 q = clamp(uv + tapDelta, halfTexel, maxTexel);
            float tapRef = clamp(reference + clamp(dot(rpSlope, q - uv), -maxRpOffset, maxRpOffset), 0.0, 1.0);
            vis += sunShadow.SampleCmpLevelZero(sunSampler, sunAtlasUV(q, cascade), tapRef);
        }
        return vis * 0.25;
    }

    float atlasSize = 2.0 / texel;
    float2 atlasDim = float2(atlasSize, atlasSize);
    int2 atlasMax = int2(int(atlasSize + 0.5) - 1, int(atlasSize + 0.5) - 1);
    float grazingTighten = cascade == 1 ? lerp(1.0, 0.35, slope * slope) : lerp(1.0, 0.55, slope * slope);
    float searchRadius = clamp(angularRadius * (1.0 / max(depthRange.y, 1e-4)) * origin.w * 0.08 * grazingTighten, texel * 1.2, 8.0 * texel);
    float blockers = 0.0;
    float blockerDepth = 0.0;
    float maxBlocker = 0.0;
    int2 centerPx = min(int2(sunAtlasUV(clamp(uv, halfTexel, maxTexel), cascade) * atlasDim), atlasMax);
    float centerTap = sunShadow.Load(int3(centerPx, 0));
    if (centerTap < reference)
    {
        blockerDepth += centerTap;
        maxBlocker = max(maxBlocker, centerTap);
        blockers += 1.0;
    }
    [unroll] for (int i = 0; i < 4; ++i)
    {
        float2 tapDelta = rotVogel(kVogel8[i * 2 + 1], ca, sa) * searchRadius;
        float2 q = clamp(uv + tapDelta, halfTexel, maxTexel);
        int2 px = min(int2(sunAtlasUV(q, cascade) * atlasDim), atlasMax);
        float tap = sunShadow.Load(int3(px, 0));
        float rpOff = clamp(dot(rpSlope, q - uv), -maxRpOffset, maxRpOffset);
        float tapRef = clamp(reference + rpOff, 0.0, 1.0);
        if (tap < tapRef)
        {
            float adjTap = tap - rpOff;
            blockerDepth += adjTap;
            maxBlocker = max(maxBlocker, adjTap);
            blockers += 1.0;
        }
    }
    if (blockers <= 0.0)
    {
        float centerVis = sunShadow.SampleCmpLevelZero(sunSampler, sunAtlasUV(clamp(uv, halfTexel, maxTexel), cascade), reference);
        if (centerVis >= 0.999) return 1.0;
        blockerDepth = reference;
        blockers = 1.0;
    }

    float avgBlocker = blockerDepth / blockers;
    float blockerRamp = smoothstep(0.0, 0.30, blockers * 0.2);
    float separation = max(0.0, (depth - avgBlocker) / depthRange.y);
    float radius = clamp(separation * angularRadius * origin.w * 0.55 * blockerRamp * grazingTighten, 0.75 * texel, 10.0 * texel);
    if (blockers >= 5.0 && maxBlocker < reference - bias * 2.0 && radius <= searchRadius * 0.65)
        return 0.0;
    float vis = 0.0;
    [branch] if (cascade == 0)
    {
        [unroll] for (int j = 0; j < 8; ++j)
        {
            float2 tapDelta = rotVogel(kVogel8[j], ca, sa) * radius;
            float2 q = clamp(uv + tapDelta, halfTexel, maxTexel);
            float tapRef = clamp(reference + clamp(dot(rpSlope, q - uv), -maxRpOffset, maxRpOffset), 0.0, 1.0);
            vis += sunShadow.SampleCmpLevelZero(sunSampler, sunAtlasUV(q, cascade), tapRef);
        }
        return vis * 0.125;
    }
    [unroll] for (int j = 0; j < 4; ++j)
    {
        float2 tapDelta = rotVogel(kVogel8[j * 2 + 1], ca, sa) * radius;
        float2 q = clamp(uv + tapDelta, halfTexel, maxTexel);
        float tapRef = clamp(reference + clamp(dot(rpSlope, q - uv), -maxRpOffset, maxRpOffset), 0.0, 1.0);
        vis += sunShadow.SampleCmpLevelZero(sunSampler, sunAtlasUV(q, cascade), tapRef);
    }
    return vis * 0.25;
}

float samplePlayerShadow(float3 worldPos, float3 worldNormal, float csmNdotL, float ca, float sa)
{
    if (playerDepthRange.w <= 0.0) return 1.0;
    float texel = playerDepthRange.z;
    float worldTexel = 2.0 * texel / playerOrigin.w;
    float clampedNdotL = max(csmNdotL, 0.0);
    float slope = saturate(1.0 - clampedNdotL);
    float tanSlope = min(sqrt(max(1.0 - clampedNdotL * clampedNdotL, 0.0)) / max(clampedNdotL, 0.16), 5.0);
    float normalBias = min(worldTexel * (1.4 + 2.8 * slope), 0.12);
    float3 biasedPos = worldPos + worldNormal * normalBias;
    float3 rel = biasedPos - playerOrigin.xyz;
    float2 uv = float2(dot(rel, sunRight.xyz), -dot(rel, sunUp.xyz)) * playerOrigin.w * 0.5 + 0.5;
    float depth = (dot(rel, sunForward.xyz) - playerDepthRange.x) * playerDepthRange.y;
    if (any(uv <= 0.001) || any(uv >= 0.999) || depth <= 0.0 || depth >= 1.0)
        return 1.0;

    float slopeZ = worldTexel * (0.65 + 0.85 * tanSlope);
    float bias = max(0.00010, min(slopeZ, 0.25) * playerDepthRange.y);
    float reference = depth - bias;
    // Receiver-plane depth gradient in shadow UV space so blocker search and PCF taps stay
    // on the car panel's own tangent plane across curved fenders, hoods, and trunks.
    float2 rpSlope = float2(dot(worldNormal, sunRight.xyz), -dot(worldNormal, sunUp.xyz))
                   * (2.0 * playerDepthRange.y / (playerOrigin.w * max(clampedNdotL, 0.16)));
    float maxRpOffset = bias * 4.0;
    float angularRadius = sunUp.w;

    float mapSize = 1.0 / texel;
    float2 mapDim = float2(mapSize, mapSize);
    int2 mapMax = int2(int(mapSize + 0.5) - 1, int(mapSize + 0.5) - 1);
    float grazingTighten = lerp(1.0, 0.50, slope * slope);
    float searchRadius = clamp(angularRadius * (1.0 / max(playerDepthRange.y, 1e-4)) * playerOrigin.w * 0.12 * grazingTighten, texel * 1.5, 12.0 * texel);
    float blockers = 0.0;
    float blockerDepth = 0.0;
    float maxBlocker = 0.0;
    float halfTexel = 0.5 * texel;
    float maxTexel = 1.0 - halfTexel;
    int2 centerPx = min(int2(clamp(uv, halfTexel, maxTexel) * mapDim), mapMax);
    float centerTap = playerShadow.Load(int3(centerPx, 0));
    if (centerTap < reference)
    {
        blockerDepth += centerTap;
        maxBlocker = max(maxBlocker, centerTap);
        blockers += 1.0;
    }
    [unroll] for (int i = 0; i < 4; ++i)
    {
        float2 q = clamp(uv + rotVogel(kVogel8[i * 2 + 1], ca, sa) * searchRadius, halfTexel, maxTexel);
        int2 px = min(int2(q * mapDim), mapMax);
        float tap = playerShadow.Load(int3(px, 0));
        float rpOff = clamp(dot(rpSlope, q - uv), -maxRpOffset, maxRpOffset);
        float tapRef = clamp(reference + rpOff, 0.0, 1.0);
        if (tap < tapRef)
        {
            float adjTap = tap - rpOff;
            blockerDepth += adjTap;
            maxBlocker = max(maxBlocker, adjTap);
            blockers += 1.0;
        }
    }
    if (blockers <= 0.0)
    {
        float centerVis = playerShadow.SampleCmpLevelZero(playerShadowSampler, clamp(uv, halfTexel, maxTexel), reference);
        if (centerVis >= 0.999) return 1.0;
        blockerDepth = reference;
        blockers = 1.0;
    }

    float avgBlocker = blockerDepth / blockers;
    float blockerRamp = smoothstep(0.0, 0.25, blockers * 0.2);
    float separation = max(0.0, (depth - avgBlocker) / playerDepthRange.y);
    float radius = clamp(separation * angularRadius * playerOrigin.w * 0.55 * blockerRamp * grazingTighten, 0.65 * texel, 14.0 * texel);
    float vis = 0.0;
    if (!(blockers >= 5.0 && maxBlocker < reference - bias * 2.0 && radius <= searchRadius * 0.65))
    {
        [unroll] for (int j = 0; j < 8; ++j)
        {
            float2 q = clamp(uv + rotVogel(kVogel8[j], ca, sa) * radius, halfTexel, maxTexel);
            float tapRef = clamp(reference + clamp(dot(rpSlope, q - uv), -maxRpOffset, maxRpOffset), 0.0, 1.0);
            vis += playerShadow.SampleCmpLevelZero(playerShadowSampler, q, tapRef);
        }
        vis *= 0.125;
    }
    float2 edge = min(uv, 1.0 - uv);
    float borderFade = smoothstep(0.0, 0.03, min(edge.x, edge.y));
    return lerp(1.0, vis, borderFade);
}

void pointCubeFaceBasis(float3 delta, out int face, out float3 right, out float3 up, out float3 fwd)
{
    float3 ad = abs(delta);
    if (ad.x >= ad.y && ad.x >= ad.z)
    {
        if (delta.x >= 0.0)
        {
            face = 0; right = float3(0, 0, -1); up = float3(0, 1, 0); fwd = float3(1, 0, 0);
        }
        else
        {
            face = 1; right = float3(0, 0, 1); up = float3(0, 1, 0); fwd = float3(-1, 0, 0);
        }
    }
    else if (ad.y >= ad.x && ad.y >= ad.z)
    {
        if (delta.y >= 0.0)
        {
            face = 2; right = float3(1, 0, 0); up = float3(0, 0, -1); fwd = float3(0, 1, 0);
        }
        else
        {
            face = 3; right = float3(1, 0, 0); up = float3(0, 0, 1); fwd = float3(0, -1, 0);
        }
    }
    else
    {
        if (delta.z >= 0.0)
        {
            face = 4; right = float3(1, 0, 0); up = float3(0, 1, 0); fwd = float3(0, 0, 1);
        }
        else
        {
            face = 5; right = float3(-1, 0, 0); up = float3(0, 1, 0); fwd = float3(0, 0, -1);
        }
    }
}

float samplePointShadowPCSS(float3 worldPos, float3 worldNormal, float ptNdotL, float ca, float sa)
{
    float3 delta0 = worldPos - pointLightPos.xyz;
    float dist0 = length(delta0);
    float zNear = pointShadowProj.x;
    float zFar = pointShadowProj.y;
    if (dist0 <= zNear || dist0 >= zFar) return 1.0;

    int face0;
    float3 r0, u0, f0;
    pointCubeFaceBasis(delta0, face0, r0, u0, f0);
    float lz0 = max(dot(delta0, f0), zNear);
    float texel = pointLightAtten.w;
    float texelWorld = 2.0 * lz0 * texel;
    float slope = saturate(1.0 - max(ptNdotL, 0.0));
    float3 biasedPos = worldPos + worldNormal * (texelWorld * (2.6 + 4.8 * slope));

    float3 bDelta = biasedPos - pointLightPos.xyz;
    int face;
    float3 right, up, fwd;
    pointCubeFaceBasis(bDelta, face, right, up, fwd);

    float lx = dot(bDelta, right);
    float ly = dot(bDelta, up);
    float lz = dot(bDelta, fwd);
    if (lz <= zNear || lz >= zFar) return 1.0;

    float2 uv = float2(lx / lz, -ly / lz) * 0.5 + 0.5;
    if (any(uv <= 0.0) || any(uv >= 1.0)) return 1.0;

    float depth = (zFar / (zFar - zNear)) * (1.0 - zNear / lz);
    float dDepthDz = (zNear * zFar) / ((zFar - zNear) * lz * lz);
    float bias = clamp(dDepthDz * texelWorld * (2.4 + 3.8 * slope), 0.00006, 0.010);
    float reference = saturate(depth - bias);

    float col = fmod((float)face, 3.0);
    float row = floor((float)face / 3.0);
    uint width, height;
    pointShadow.GetDimensions(width, height);
    float2 tileSize = float2((float)width * (1.0 / 3.0), (float)height * 0.5);
    int2 tileMin = int2((int)col * (int)tileSize.x, (int)row * (int)tileSize.y);
    int2 tileMax = tileMin + int2((int)tileSize.x - 1, (int)tileSize.y - 1);

    // PCSS blocker search driven by the physical size of the overhead light fixture.
    float lightRadius = pointShadowProj.z;
    float searchRadius = clamp(lightRadius * max(lz - zNear, 0.0) / max(lz * lz, 0.05) * 0.5, 1.5 * texel, 18.0 * texel);
    float blockers = 0.0;
    float blockerDepth = 0.0;
    float halfTexel = 0.5 * texel;
    float maxTexel = 1.0 - halfTexel;
    [unroll] for (int i = 0; i < 12; ++i)
    {
        float2 q = clamp(uv + rotVogel(kVogel12[i], ca, sa) * searchRadius, halfTexel, maxTexel);
        int2 px = clamp(tileMin + int2(q * tileSize), tileMin, tileMax);
        float tap = pointShadow.Load(int3(px, 0));
        if (tap < reference)
        {
            blockerDepth += tap;
            blockers += 1.0;
        }
    }
    if (blockers <= 0.0) return 1.0;

    float avgBlocker = blockerDepth / blockers;
    float blockerRamp = smoothstep(0.0, 0.30, blockers * (1.0 / 12.0));
    float blockerZ = (zNear * zFar) / max(zFar - avgBlocker * (zFar - zNear), 1e-4);
    float penumbraWorld = max(0.0, (lz - blockerZ) / max(blockerZ, 0.12)) * lightRadius * blockerRamp;
    float filterRadius = clamp((penumbraWorld * 0.5) / max(lz, 0.2), 0.70 * texel, 18.0 * texel);

    float vis = 0.0;
    [unroll] for (int j = 0; j < 16; ++j)
    {
        float2 q = clamp(uv + rotVogel(kVogel16[j], ca, sa) * filterRadius, halfTexel, maxTexel);
        float2 atlasUV = float2((col + q.x) * (1.0 / 3.0), (row + q.y) * 0.5);
        vis += pointShadow.SampleCmpLevelZero(pointShadowSampler, atlasUV, reference);
    }
    return vis * 0.0625;
}
#endif

// Jimenez et al. (SIGGRAPH 2016) multi-bounce colored AO approximation:
// keeps cavities on painted cars and warm concrete saturated instead of muddy grey.
float3 gtaoMultiBounce(float vis, float3 albedo)
{
    float3 a =  2.0404 * albedo - 0.3324;
    float3 b = -4.7951 * albedo + 0.6417;
    float3 c =  2.7552 * albedo + 0.6903;
    return max(float3(vis, vis, vis), ((vis * a + b) * vis + c) * vis);
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int2 pixel = int2(position.xy);
    float4 color = scene.SampleLevel(colorSampler, uv, 0);
#ifdef XBOX_CONTACT_SHADOWS
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw)) return color;
    float depth = sceneDepth.SampleLevel(depthSampler, uv, 0);
    if (depth <= 0.0 || depth >= 1.0) return color;
    float eyeZ = abs((clipZW.z - depth * clipZW.w) / (depth * clipZW.y - clipZW.x));

    bool fuseAo = aoParams.x > 0.001;
    float aoDistFade = fuseAo ? (1.0 - smoothstep(100.0, 180.0, eyeZ)) : 0.0;
    bool doAo = fuseAo && aoDistFade > 0.001;
    bool rtgiActive = aoSunLight.w > 0.5;
    float giMaxDist = rtgiActive ? 650.0 : 58.0;
    float giFadeStart = rtgiActive ? 420.0 : 28.0;
    bool doSsgi = aoParams.y > 0.001 && eyeZ < giMaxDist;
    float ssgiFarFade = doSsgi ? (1.0 - smoothstep(giFadeStart, giMaxDist, eyeZ)) : 0.0;
    doSsgi = doSsgi && ssgiFarFade > 0.001;
    bool inShadowRange = eyeZ <= sunForward.w;
    if (eyeZ <= 0.01 || (!inShadowRange && !doAo && !doSsgi)) return color;

    float3 p = float3((uv * float2(2, -2) + float2(-1, 1) - focalOffset.zw) * eyeZ / focalOffset.xy, eyeZ);
    float3 V = normalize(-p);

    uint flags = uint(viewSign.w + 0.5);
    bool hasCSM = inShadowRange && (flags & 1u) != 0u;
    bool hasPlayer = inShadowRange && (flags & 2u) != 0u;
    bool hasSSS = inShadowRange && (flags & 4u) != 0u;
    bool hasPbrSpec = (flags & 8u) != 0u;
    bool isParked = (flags & 16u) != 0u;
    bool hasPoint = inShadowRange && (flags & 32u) != 0u && pointLightColor.w > 0.001;
    bool hasDir = (hasCSM || hasPlayer || hasSSS) && options.x > 0.001;

    float3 N = V;
    float ao = 1.0;
    float3 B = 0.0;
    float3 ssgiIncident = 0.0;
    float ssgiWeight = 0.0;
    float rtSkyVisSum = 0.0;
    bool aoValid = false;
    if (eyeZ > 100.0 && !doAo && !doSsgi)
    {
        // Past 100 m, FP16 ao_geometry surf.w (1 - 1/z) quantizes into coarse depth buckets;
        // reconstruct N directly from native D32_FLOAT sceneDepth so distant mountains never flip.
        N = reconstructDepthNormal(uv, V, true);
    }
    else if (abs(options.w - 1.0) < 0.05)
    {
        float4 surf = surfaces.Load(int3(pixel, 0));
        bool surfGood = surf.w < 1.0 && dot(surf.xyz, surf.xyz) > 1e-4;
        if (eyeZ > 100.0)
        {
            N = reconstructDepthNormal(uv, V, true);
        }
        else if (surfGood)
        {
            float surfZ = 1.0 / (1.0 - surf.w);
            N = (abs(surfZ - eyeZ) <= max(0.25, eyeZ * 0.02)) ? surf.xyz : reconstructDepthNormal(uv, V, false);
        }
        else
        {
            N = reconstructDepthNormal(uv, V, false);
        }
        if (doAo)
        {
            float4 vis = aoVisibility.Load(int3(pixel, 0));
            ao = vis.x;
            B = vis.yzw;
            aoValid = surfGood;
        }
        if (doSsgi && surf.w < 0.999999 && dot(surf.xyz, surf.xyz) >= 0.5)
        {
            float4 light = ssgiBounce.Load(int3(pixel, 0));
            if (light.a > 0.001)
            {
                ssgiIncident = light.rgb;
                rtSkyVisSum = saturate(light.a - 1.0);
                ssgiWeight = 1.0;
            }
        }
    }
    else
    {
        // Fast hardware-bilinear upsample when all 4 half-res depth corners lie on the same
        // smooth surface; fall back to the 2x2 plane-aware bilateral loop only on depth/normal edges.
        float4 gW = surfaces.GatherAlpha(surfaceSampler, uv);
        float zTolFast = max(0.25, eyeZ * 0.018);
        float wMin = 1.0 - 1.0 / max(eyeZ - zTolFast, 0.01);
        float wMax = 1.0 - 1.0 / (eyeZ + zTolFast);
        bool fastBilinear = false;
        if (all(gW < 0.999999) && all(gW >= wMin) && all(gW <= wMax))
        {
            float4 surfLin = surfaces.SampleLevel(surfaceSampler, uv, 0);
            if (dot(surfLin.xyz, surfLin.xyz) > 0.92)
            {
                N = eyeZ > 100.0 ? reconstructDepthNormal(uv, V, true) : surfLin.xyz;
                if (doAo)
                {
                    float4 visLin = aoVisibility.SampleLevel(aoVisSampler, uv, 0);
                    ao = visLin.x;
                    B = visLin.yzw;
                    aoValid = true;
                }
                if (doSsgi)
                {
                    float4 gSa = ssgiBounce.GatherAlpha(ssgiSampler, uv);
                    if (all(gSa > 0.001))
                    {
                        float4 slLin = ssgiBounce.SampleLevel(ssgiSampler, uv, 0);
                        ssgiIncident = slLin.rgb;
                        rtSkyVisSum = saturate(slLin.a - 1.0);
                        ssgiWeight = 1.0;
                    }
                    else if (any(gSa > 0.001))
                    {
                        float2 sc = uv * options.yz - 0.5;
                        int2 sb = int2(floor(sc));
                        float2 sf = frac(sc);
                        [unroll] for (int sy = 0; sy < 2; ++sy) [unroll] for (int sx = 0; sx < 2; ++sx)
                        {
                            int2 sq = clamp(sb + int2(sx, sy), int2(0, 0), int2(options.yz) - 1);
                            float4 sl = ssgiBounce.Load(int3(sq, 0));
                            if (sl.a > 0.001)
                            {
                                float sw = (sx ? sf.x : 1.0 - sf.x) * (sy ? sf.y : 1.0 - sf.y);
                                ssgiIncident += sw * sl.rgb;
                                rtSkyVisSum += sw * saturate(sl.a - 1.0);
                                ssgiWeight += sw;
                            }
                        }
                    }
                }
                fastBilinear = true;
            }
        }
        if (!fastBilinear)
        {
        float2 coord = uv * options.yz - 0.5;
        int2 base = int2(floor(coord));
        float2 f = frac(coord);
        float2 invGrid = 1.0 / options.yz;
        float2 invFocal = 1.0 / focalOffset.xy;
        float invPlaneDen = 1.0 / max(0.012, eyeZ * 0.003);
        float invDepthDen = 1.0 / max(0.5, eyeZ * 0.025);
        float invSsgiPlaneDen = 1.0 / max(0.015, eyeZ * 0.003);
        float invSsgiDepthDen = 1.0 / max(0.35, eyeZ * 0.025);
        float weight = 0.0, aoSum = 0.0;
        float3 normSum = 0.0, bentSum = 0.0;
        float bestDepthDiff = 1e20;
        float bestAo = 1.0;
        float3 bestBent = 0.0;
        float bestSsgiDepthDiff = 1e20;
        float3 bestSsgiLight = 0.0;
        float bestRtSkyVis = 1.0;
        [unroll] for (int y = 0; y < 2; ++y) [unroll] for (int x = 0; x < 2; ++x)
        {
            int2 q = base + int2(x, y);
            if (any(q < 0) || any(q >= int2(options.yz))) continue;
            float4 surface = surfaces.Load(int3(q, 0));
            if (surface.w >= 1.0) continue;
            float z = 1.0 / (1.0 - surface.w);
            float dz = abs(z - eyeZ);
            float2 tapUV = (float2(q) + 0.5) * invGrid;
            float3 tap = float3((tapUV * float2(2, -2) + float2(-1, 1) - focalOffset.zw) * z * invFocal, z);
            float planeDist = abs(dot(tap - p, surface.xyz));
            float bil = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);
            float w = bil * saturate(1.0 - planeDist * invPlaneDen) * saturate(1.0 - dz * invDepthDen);
            normSum += w * surface.xyz;
            weight += w;
            if (doAo)
            {
                float4 vis = aoVisibility.Load(int3(q, 0));
                float bentLenSq = dot(vis.yzw, vis.yzw);
                bool bentOk = all(isfinite(vis.yzw)) && bentLenSq > 0.25;
                float3 tapBent = bentOk ? (vis.yzw * rsqrt(bentLenSq)) : surface.xyz;
                if (dz < bestDepthDiff)
                {
                    bestDepthDiff = dz;
                    bestAo = vis.x;
                    bestBent = tapBent;
                }
                aoSum += w * vis.x;
                if (bentOk) bentSum += w * tapBent;
            }
            if (doSsgi && surface.w < 0.999999 && dot(surface.xyz, surface.xyz) >= 0.5)
            {
                float ws = bil * saturate(1.0 - planeDist * invSsgiPlaneDen) * saturate(1.0 - dz * invSsgiDepthDen);
                if (ws > 0.001 || dz < bestSsgiDepthDiff)
                {
                    float4 light = ssgiBounce.Load(int3(q, 0));
                    if (light.a > 0.001)
                    {
                        if (dz < bestSsgiDepthDiff)
                        {
                            bestSsgiDepthDiff = dz;
                            bestSsgiLight = light.rgb;
                            bestRtSkyVis = saturate(light.a - 1.0);
                        }
                        ssgiIncident += ws * light.rgb;
                        rtSkyVisSum += ws * saturate(light.a - 1.0);
                        ssgiWeight += ws;
                    }
                }
            }
        }
        if (weight > 0.001 && dot(normSum, normSum) > 1e-4)
        {
            N = eyeZ > 100.0 ? reconstructDepthNormal(uv, V, true) : normSum;
            if (doAo) { ao = aoSum / weight; B = bentSum; aoValid = true; }
        }
        else
        {
            N = reconstructDepthNormal(uv, V, eyeZ > 100.0);
            if (doAo && bestDepthDiff < 1e19) { ao = bestAo; B = bestBent; aoValid = true; }
        }
        if (doSsgi && ssgiWeight <= 0.001 && bestSsgiDepthDiff < max(0.45, eyeZ * 0.05))
        {
            ssgiIncident = bestSsgiLight;
            rtSkyVisSum = bestRtSkyVis;
            ssgiWeight = 1.0;
        }
        }
    }
    N = normalize(N);
    bool hasSsrSurface = (flags & 64u) != 0u;
    bool isLitSmooth = false;
    if (hasSsrSurface)
    {
        float4 smoothSurf = ssrSurface.SampleLevel(ssrSurfaceSampler, uv, 0);
        if (smoothSurf.a > 0.001)
        {
            float3 nSmooth = normalize(decodeOctNormal(smoothSurf.rg) * viewSign.xyz);
            float ndv = dot(nSmooth, V);
            if (ndv < 0.02) nSmooth = normalize(nSmooth + (0.02 - ndv) * V);
            if (dot(nSmooth, N) > 0.35)
            {
                N = nSmooth;
                isLitSmooth = true;
            }
        }
    }
    if (!isLitSmooth && dot(N, V) < 0.0) N = -N;

    if (doAo && aoValid)
    {
        B = (all(isfinite(B)) && dot(B, B) > 1e-4) ? normalize(B) : N;
        if (dot(B, N) <= 0.0) B = N;
        ao = lerp(1.0, saturate(ao), aoDistFade);
        B = normalize(lerp(N, B, aoDistFade));
    }
    else
    {
        ao = 1.0;
        B = N;
    }

    float3 indirectIrr = (doSsgi && ssgiWeight > 0.001) ? ((ssgiIncident / ssgiWeight) * ssgiFarFade) : float3(0, 0, 0);
    float rtSkyVisVal = 1.0;
    bool hasRtSkyVis = false;
    if (rtgiActive && doSsgi && ssgiWeight > 0.001)
    {
        rtSkyVisVal = saturate(rtSkyVisSum / ssgiWeight);
        hasRtSkyVis = true;
    }
    bool hasSsgi = doSsgi && any(indirectIrr > 0) && dot(indirectIrr, float3(0.2126, 0.7152, 0.0722)) > 1e-5;
    bool hasAo = doAo && aoValid && ao < 0.999;

    // Evaluate shadows first (without decoding sRGB or fetching pbrSpec until needed).
    float3 diffShadow = float3(1.0, 1.0, 1.0);
    float specShadow = 1.0;
    bool hasShadow = false;
    bool loadedStageIbl = false;
    StageIblData cachedStageIbl = (StageIblData)0;
    if (hasDir || hasPoint)
    {
        float4 eyePos = float4(p * viewSign.xyz, 1.0);
        float3 worldPos = float3(dot(eyePos, invViewRow0), dot(eyePos, invViewRow1), dot(eyePos, invViewRow2));
        float3 N_eye = N * viewSign.xyz;
        float3 worldNormal = normalize(float3(dot(N_eye, invViewRow0.xyz), dot(N_eye, invViewRow1.xyz), dot(N_eye, invViewRow2.xyz)));

        float3 L_view = dot(sunLightView.xyz, sunLightView.xyz) > 1e-4 ? normalize(sunLightView.xyz) : float3(0, 1, 0);
        float NdotL = dot(N, L_view);
        float csmNdotL = dot(worldNormal, -sunForward.xyz);
        float litFacing = hasDir ? smoothstep(0.0, 0.16, NdotL) : 0.0;
        // Unlit baked course terrain (hills, cliffs, banks) already carries smooth artist-baked
        // Gouraud shading across low-poly triangles and only has flat reconstructed face normals.
        // Back-facing and ultra-grazing facets (csmNdotL <= 0.02) receive no direct sunlight and
        // would self-shadow behind their own hill crests into harsh flat-shaded dark polygons;
        // fade cast shadows smoothly across the terminator while keeping flat roads (sun.y >= 0.12)
        // near full strength even on low-sunset courses.
        float unlitFacing = hasDir ? smoothstep(0.02, 0.14, csmNdotL) : 0.0;
        float dirFacing = isLitSmooth ? litFacing : unlitFacing;

        float3 toPoint = pointLightPos.xyz - worldPos;
        float ptDist = length(toPoint);
        float3 L_pt = ptDist > 1e-4 ? (toPoint / ptDist) : float3(0, 1, 0);
        float ptNdotL = dot(worldNormal, L_pt);
        float ptRatio = saturate(ptDist / max(pointLightPos.w, 1.0));
        float ptRatio2 = ptRatio * ptRatio;
        float ptRangeFade = hasPoint ? saturate(1.0 - ptRatio2 * ptRatio2) : 0.0;
        float ptFacing = (hasPoint && ptRangeFade > 0.001) ? smoothstep(0.0, 0.16, ptNdotL) : 0.0;

        if (dirFacing > 0.001 || ptFacing > 0.001)
        {
            float rotAngle = shadowIGN(position.xy) * 6.2831853;
            float sa, ca;
            sincos(rotAngle, sa, ca);

            float dirVis = 1.0;
            if (dirFacing > 0.001)
            {
                float sssVis = 1.0;
                if (hasSSS && litFacing > 0.001 && eyeZ < 32.0)
                {
                    uint sw = 1u, sh = 1u;
                    visibility.GetDimensions(sw, sh);
                    int2 sssPx = clamp(int2(uv * float2(sw, sh)), int2(0, 0), int2(sw, sh) - 1);
                    float rawSss = visibility.Load(int3(sssPx, 0));
                    float2 screenEdge = min(uv, 1.0 - uv);
                    float edgeFade = smoothstep(0.0, 0.06, min(screenEdge.x, screenEdge.y));
                    float sssFade = smoothstep(32.0, 14.0, eyeZ) * edgeFade * saturate(sunLightView.w) * litFacing;
                    sssVis = lerp(1.0, saturate(rawSss), sssFade);
                }
                if (sssVis <= 0.001)
                {
                    dirVis = 0.0;
                }
                else
                {
                    float playerVis = hasPlayer ? samplePlayerShadow(worldPos, worldNormal, csmNdotL, ca, sa) : 1.0;
                    if (playerVis <= 0.001)
                    {
                        dirVis = 0.0;
                    }
                    else
                    {
                        float csmVis = 1.0;
                        if (hasCSM)
                        {
                            uint depthW, depthH;
                            sceneDepth.GetDimensions(depthW, depthH);
                            float renderH = min(float(depthH), max(options.z * options.w, 1.0));
                            float pixelWorld = (2.0 * eyeZ) / max(focalOffset.y * renderH, 1.0);
                            int chosen = -1;
                            float2 chosenUV = 0.0;
                            float chosenDepth = 0.0;
                            [unroll] for (int ci = 0; ci < 4; ++ci)
                            {
                                float2 testUV;
                                float testDepth;
                                if (chosen < 0 && sunCascadeCoords(worldPos, ci, testUV, testDepth))
                                {
                                    chosen = ci;
                                    chosenUV = testUV;
                                    chosenDepth = testDepth;
                                }
                            }
                            if (chosen >= 0)
                            {
                                csmVis = sampleSunCascade(worldPos, worldNormal, csmNdotL, chosen, isParked, ca, sa, pixelWorld);
                                float maxCoord = max(abs(chosenUV.x - 0.5), abs(chosenUV.y - 0.5)) * 2.0;
                                float blend = smoothstep(0.82, 0.96, maxCoord);
                                [branch] if (blend > 0.001)
                                {
                                    float vNext = 1.0;
                                    if (chosen < 3)
                                    {
                                        float2 nextUV;
                                        float nextDepth;
                                        if (sunCascadeCoords(worldPos, chosen + 1, nextUV, nextDepth))
                                            vNext = sampleSunCascade(worldPos, worldNormal, csmNdotL, chosen + 1, isParked, ca, sa, pixelWorld);
                                    }
                                    csmVis = lerp(csmVis, vNext, blend);
                                }
                            }
                            float farFade = smoothstep(sunForward.w, sunForward.w * 0.68, eyeZ);
                            csmVis = lerp(1.0, csmVis, farFade);
                        }
                        dirVis = min(min(csmVis, playerVis), sssVis);
                    }
                }
            }

            float ptVis = 1.0;
            [branch] if (ptFacing > 0.001)
                ptVis = samplePointShadowPCSS(worldPos, worldNormal, ptNdotL, ca, sa);

            if (hasPoint)
            {
                float ptAtt = 1.0 / max(pointLightAtten.x + ptDist * (pointLightAtten.y + ptDist * pointLightAtten.z), 0.15);
                float dirE = hasDir ? max(pointShadowProj.w, options.x) * max(NdotL, 0.05) * dirFacing : 0.0;
                float ptE = pointLightColor.w * ptAtt * ptRangeFade * max(ptNdotL, 0.05) * ptFacing;
                float ambFloor = isParked ? 0.16 : 0.25;
                float unshadowed = ambFloor + dirE + ptE;
                float shadowed = ambFloor + dirE * dirVis + ptE * ptVis;
                float lightRatio = saturate(shadowed / max(unshadowed, 1e-4));
                float shadowFactor = saturate(1.0 - lightRatio);
                if (shadowFactor > 0.0005)
                {
                    float3 shadowTint = isParked ? float3(0.95, 0.97, 1.0) : float3(0.86, 0.93, 1.08);
                    diffShadow = lerp(float3(1.0, 1.0, 1.0), shadowTint, shadowFactor) * lightRatio;
                    specShadow = lerp(1.0, isParked ? 0.35 : 0.62, shadowFactor);
                    hasShadow = true;
                }
            }
            else
            {
                float shadowFactor = (1.0 - dirVis) * dirFacing;
                if (shadowFactor > 0.0005)
                {
                    cachedStageIbl = loadStageIbl(stageIbl);
                    loadedStageIbl = true;
                    StageIblData shadowIbl = cachedStageIbl;
                    bool shadowIblOk = stageIblValid(shadowIbl);
                    bool isNightShadow = shadowIblOk && stageIblIsCourse(shadowIbl) && stageIblIsNight(shadowIbl);
                    float directDarken;
                    if (isParked)
                    {
                        directDarken = clamp(options.x * 1.15, 0.48, 0.72);
                    }
                    else if (isNightShadow)
                    {
                        // Night stages have no blinding sun; keep cast shadows soft so shadowed
                        // cars and grandstands retain night ambient instead of crushing to black.
                        directDarken = clamp(options.x * 0.72, 0.16, 0.36);
                    }
                    else
                    {
                        float maxDarken = shadowIblOk ? lerp(0.74, 0.88, shadowIbl.sunStrength) : 0.82;
                        directDarken = clamp(options.x * 1.55, 0.64, maxDarken);
                    }
                    float3 skyTint = float3(1.0, 1.0, 1.0);
                    if (!isParked)
                    {
                        if (shadowIblOk)
                        {
                            float3 skyAvg = shadowIbl.skyZenith * 0.62 + shadowIbl.skyHorizon * 0.38;
                            float skyAvgL = dot(skyAvg, float3(0.2126, 0.7152, 0.0722));
                            float3 skyChroma = skyAvgL > 0.015 ? clamp(skyAvg / skyAvgL, 0.74, 1.28) : float3(0.84, 0.93, 1.14);
                            skyTint = lerp(float3(1.0, 1.0, 1.0), skyChroma, isNightShadow ? 0.35 : 0.85);
                        }
                        else
                        {
                            skyTint = float3(0.84, 0.93, 1.14);
                        }
                    }
                    diffShadow = lerp(float3(1.0, 1.0, 1.0), (1.0 - directDarken) * skyTint, shadowFactor);
                    specShadow = lerp(1.0, isNightShadow ? 0.78 : 0.22, shadowFactor);
                    hasShadow = true;
                }
            }
        }
    }

    if (!hasShadow && !hasAo && !hasSsgi && !(rtgiActive && hasRtSkyVis)) return color;

    float3 linColor = decodeSRGBFastHdr(color.rgb);
    float4 specBuf = hasPbrSpec ? pbrSpec.SampleLevel(specSampler, uv, 0) : float4(0, 0, 0, 0);
    float rough = specBuf.a;
    // Preserve pre-shadow diffuse radiance so Path-Traced GI estimates true surface albedo
    // even inside cast sun shadows (pit walls, grandstand undersides, shaded car flanks).
    float3 preShadowSpec = (hasPbrSpec && rough > 0.001) ? min(max(specBuf.rgb, 0.0), max(linColor, 0.0)) : float3(0, 0, 0);
    float3 preShadowDiff = max(linColor - preShadowSpec, 0.0);

    // Apply shadows.
    if (hasShadow)
    {
        if (hasPbrSpec && rough > 0.001)
        {
            linColor = min(preShadowDiff * diffShadow + preShadowSpec * specShadow, linColor);
        }
        else
        {
            linColor = min(linColor * diffShadow, linColor);
        }
    }

    // Apply fused AO + SSGI / RTGI.
    if (hasAo || hasSsgi || (rtgiActive && hasRtSkyVis))
    {
        float3 preAoLin = max(linColor, 0.0);
        float3 specIbl = (hasPbrSpec && rough > 0.001) ? min(max(specBuf.rgb, 0.0), preAoLin) : float3(0, 0, 0);
        float3 diffusePart = max(preAoLin - specIbl, 0.0);
        float3 skyUp = dot(aoViewUp.xyz, aoViewUp.xyz) > 0.25 ? normalize(aoViewUp.xyz) : float3(0, 1, 0);
        float3 aoLin = preAoLin;

        if (hasAo)
        {
            bool bentEnabled = doAo && (aoParams.z > 0.5);
            // When GTAO is disabled (mutually exclusive with Path-Traced GI), ao holds ray-traced
            // sky occlusion and must apply at unit exponent instead of pow(ao, 0) == 1.
            float aoExp = doAo ? aoParams.x : 1.0;
            float aoVis = pow(ao, aoExp);
            float occAmount = saturate(1.0 - aoVis);
            float NoV = max(dot(N, V), 0.001);
            float3 R = reflect(-V, N);

            float groundLuma;
            float skyLuma;
            uint iblFlags;
            if (loadedStageIbl)
            {
                groundLuma = dot(max(cachedStageIbl.skyGround, 0.0), float3(0.2126, 0.7152, 0.0722));
                skyLuma = max(max(cachedStageIbl.skyLuma, 0.0), max(cachedStageIbl.horizonLuma, 0.0));
                iblFlags = cachedStageIbl.flags;
            }
            else
            {
                float4 iblS0 = asfloat(stageIbl.Load4(0u));
                float4 iblS1 = asfloat(stageIbl.Load4(16u));
                float4 iblS3 = asfloat(stageIbl.Load4(48u));
                iblFlags = uint(asfloat(stageIbl.Load4(112u)).w + 0.5);
                groundLuma = dot(max(iblS3.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
                skyLuma = max(max(iblS0.a, 0.0), max(iblS1.a, 0.0));
            }
            if ((iblFlags & 1u) != 0u && (iblFlags & 4u) != 0u && (iblFlags & 8u) != 0u)
            {
                aoVis = lerp(aoVis, max(aoVis, 0.40), 0.55);
                occAmount = saturate(1.0 - aoVis);
            }
            float hemiFloor = ((iblFlags & 1u) != 0u) ? clamp(groundLuma / max(skyLuma, 0.025), 0.22, 0.62) : 0.32;
            float hemiN = lerp(hemiFloor, 1.0, saturate(dot(N, skyUp) * 0.5 + 0.5));
            float hemiB = lerp(hemiFloor, 1.0, saturate(dot(B, skyUp) * 0.5 + 0.5));
            float bentDiffShift = bentEnabled ? clamp(hemiB / max(hemiN, 0.12), 0.50, 1.0) : 1.0;

            if (hasPbrSpec && rough > 0.001)
            {
                float sunProtect = 0;
                float sunShare = saturate(aoViewUp.w);
                if (sunShare > 0.01 && dot(aoSunLight.xyz, aoSunLight.xyz) > 0.25)
                {
                    float3 L = normalize(aoSunLight.xyz);
                    float NoL = saturate(dot(N, L));
                    float BoL = bentEnabled ? saturate(dot(B, L)) : NoL;
                    // Never let sunProtect wash out tight under-car RT occlusion; only protect open sunlit pixels.
                    float protectGate = rtgiActive ? smoothstep(0.55, 0.92, aoVis) : smoothstep(0.15, 0.72, aoVis);
                    sunProtect = sunShare * NoL * lerp(1.0, saturate(BoL / max(NoL, 0.05)), 0.5) * 0.35 * protectGate;
                }

                // RTGI already computes true ray-traced multi-bounce indirect light below; do not double-count
                // with synthetic gtaoMultiBounce (which otherwise lifts and washes out under-car darkening).
                float3 multiBounce = (rtgiActive && !doAo)
                    ? float3(aoVis, aoVis, aoVis)
                    : lerp(float3(aoVis, aoVis, aoVis), gtaoMultiBounce(aoVis, saturate(diffusePart * 1.35)), 0.50);
                float3 diffFactor = lerp(multiBounce * bentDiffShift, float3(1, 1, 1), sunProtect);

                float specOccBase = saturate(pow(NoV + aoVis, exp2(-16.0 * rough - 1.0)) - 1.0 + aoVis);
                float specOcc = specOccBase;
                if (bentEnabled)
                {
                    float cosAperture = sqrt(saturate(1.0 - aoVis));
                    float lobeWidth = lerp(0.05, 0.42, rough * rough);
                    float coneAlign = saturate((dot(R, B) - cosAperture + lobeWidth) / max(1.0 - cosAperture + lobeWidth, 0.08));
                    float bentWeight = smoothstep(0.02, 0.28, occAmount);
                    specOcc = lerp(specOccBase, specOccBase * lerp(0.05, 1.0, coneAlign), bentWeight);
                }
                aoLin = min(diffusePart * diffFactor + specIbl * specOcc, preAoLin);
            }
            else
            {
                float3 multiBounce = (rtgiActive && !doAo)
                    ? float3(aoVis, aoVis, aoVis)
                    : lerp(float3(aoVis, aoVis, aoVis), gtaoMultiBounce(aoVis, saturate(preAoLin * 1.25)), 0.50);
                float bentFactor = bentDiffShift;
                if (bentEnabled)
                {
                    float cosAperture = sqrt(saturate(1.0 - aoVis));
                    float coneAlign = saturate((dot(R, B) - cosAperture + 0.16) / max(1.0 - cosAperture + 0.16, 0.1));
                    float bentWeight = smoothstep(0.04, 0.32, occAmount);
                    float u = 1.0 - NoV;
                    float grazing = (u * u * u) * 0.45;
                    bentFactor *= lerp(1.0, lerp(0.42, 1.0, coneAlign), bentWeight * (0.35 + grazing));
                }
                aoLin = min(preAoLin * multiBounce * bentFactor, preAoLin);
            }
        }

        linColor = aoLin;
        if (rtgiActive && hasRtSkyVis)
        {
            // Single-pass physically calibrated RT Sky Occlusion & Sky-Chroma Tinting:
            // Deep contact grounding right under cars/tires/curbs, while roofs, grandstands,
            // bridges, and shaded car flanks stay luminous and readable instead of crushing black.
            float sunShareRt = saturate(aoViewUp.w);
            float sunFacingRt = 0.0;
            if (sunShareRt > 0.01 && dot(aoSunLight.xyz, aoSunLight.xyz) > 0.25)
                sunFacingRt = saturate(dot(N, normalize(aoSunLight.xyz)));
            float sunLitEstimate = sunShareRt * sunFacingRt * (hasShadow ? dot(diffShadow, float3(0.333, 0.333, 0.334)) : 1.0);
            float tightOcc = 1.0 - smoothstep(0.08, 0.34, rtSkyVisVal);
            float castShadRt = hasShadow ? saturate(1.0 - dot(diffShadow, float3(0.333, 0.333, 0.334))) : 0.0;
            float shadowWeight = max(saturate(1.0 - sunLitEstimate * 0.65), tightOcc * 0.92);
            // Smooth physical sky-visibility floor: tight under-car/tire/curb contact reaches ~0.20
            // for crisp grounded cars, while covered pit bays & grandstands stay ~0.60..0.85 and
            // never triple-darken inside cast CSM shadows so RTGI bounce illuminates them cleanly.
            float rtSkyFloor = lerp(lerp(0.62, 0.20, tightOcc), lerp(0.72, 0.32, tightOcc), castShadRt * 0.75);
            float rtSkyGround = lerp(rtSkyFloor, 1.0, pow(rtSkyVisVal, 1.05));
            float3 rtAmbMod = float3(rtSkyGround, rtSkyGround, rtSkyGround);

            if (!isParked)
            {
                if (!loadedStageIbl)
                {
                    cachedStageIbl = loadStageIbl(stageIbl);
                    loadedStageIbl = true;
                }
                if (stageIblValid(cachedStageIbl) && !(stageIblIsCourse(cachedStageIbl) && stageIblIsNight(cachedStageIbl)))
                {
                    float3 skyAvg = cachedStageIbl.skyZenith * 0.60 + cachedStageIbl.skyHorizon * 0.40;
                    float skyAvgL = dot(skyAvg, float3(0.2126, 0.7152, 0.0722));
                    float3 skyChroma = skyAvgL > 0.015 ? clamp(skyAvg / skyAvgL, 0.74, 1.28) : float3(0.84, 0.93, 1.16);
                    rtAmbMod *= lerp(float3(1.0, 1.0, 1.0), skyChroma, 0.55 * rtSkyVisVal * shadowWeight);
                }
            }

            float3 curDiff = max(linColor - specIbl, 0.0);
            float3 curSpec = min(specIbl, linColor);
            float3 groundedDiff = curDiff * lerp(float3(1.0, 1.0, 1.0), rtAmbMod, ssgiFarFade * shadowWeight);
            linColor = groundedDiff + curSpec * lerp(1.0, lerp(0.26, 1.0, rtSkyVisVal), ssgiFarFade * shadowWeight * 0.85);
        }
        if (hasSsgi)
        {
            float hemi = lerp(0.30, 0.72, saturate(dot(N, skyUp) * 0.5 + 0.5));
            float sunTerm = 0.0;
            float sunShare = saturate(aoViewUp.w);
            if (sunShare > 0.01 && dot(aoSunLight.xyz, aoSunLight.xyz) > 0.25)
            {
                float3 L = normalize(aoSunLight.xyz);
                sunTerm = sunShare * saturate(dot(N, L)) * 0.55;
            }
            float estIrr = max(hemi + sunTerm, 0.24);
            // Estimate albedo from pre-shadow diffuse so shadowed surfaces retain full bounce reflectance!
            float3 albedoSrc = rtgiActive ? preShadowDiff : diffusePart;
            float3 estAlbedo = clamp(albedoSrc / estIrr, 0.0, 0.88);
            float diffLum = dot(albedoSrc, float3(0.2126, 0.7152, 0.0722));
            estAlbedo *= smoothstep(rtgiActive ? 0.0005 : 0.0025, rtgiActive ? 0.008 : 0.022, diffLum);

            float diffuseShare = 1.0;
            if (hasPbrSpec && rough > 0.001)
            {
                float specLum = dot(specIbl, float3(0.2126, 0.7152, 0.0722));
                float specFrac = specLum / max(specLum + diffLum, 1e-4);
                diffuseShare = rtgiActive
                    ? (lerp(1.0, 0.58, saturate(specFrac)) * smoothstep(0.012, 0.12, rough))
                    : (lerp(1.0, 0.30, saturate(specFrac * 1.15)) * smoothstep(0.04, 0.22, rough));
            }

            float linLum = dot(linColor, float3(0.2126, 0.7152, 0.0722));
            float shoulder = 1.0 / (1.0 + linLum * (rtgiActive ? 0.28 : 0.42));
            // Shadowed regions (cast sun shadows, pit overhangs, shaded car flanks) reveal rich
            // multi-bounce colored indirect GI from sunlit asphalt, curbs, grass, and painted cars.
            float shadowBoost = 1.0;
            if (rtgiActive)
            {
                float castShad = hasShadow ? saturate(1.0 - dot(diffShadow, float3(0.333, 0.333, 0.334))) : 0.0;
                float skyOcc = hasRtSkyVis ? saturate(1.0 - rtSkyVisVal) : 0.0;
                shadowBoost = lerp(1.0, 2.45, max(castShad, skyOcc * 0.90));
            }
            // RTGI outputs incident irradiance E_inc (W/m^2); Lambertian reflected exitance is (albedo / PI) * E_inc.
            float brdfScale = rtgiActive ? 0.31830988618 : 1.0;
            float3 diffuseBounce = estAlbedo * indirectIrr * (brdfScale * aoParams.y * diffuseShare * shoulder * shadowBoost);
            linColor = max(linColor + max(diffuseBounce, 0.0), linColor);
        }
    }

    color.rgb = encodeSRGBFastHdr(max(linColor, 0.0));
    return color;
#else
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw)) return color;
    float depth = sceneDepth.SampleLevel(depthSampler, uv, 0);
    if (depth <= 0 || depth >= 1) return color;
    float eyeZ = abs((clipZW.z - depth * clipZW.w) / (depth * clipZW.y - clipZW.x));
    float distFade = 1.0 - smoothstep(100.0, 180.0, eyeZ);
    if (distFade <= 0.001) return color;

    float3 p = float3((uv * float2(2,-2) + float2(-1,1) - focalOffset.zw) * eyeZ / focalOffset.xy, eyeZ);
    float3 V = normalize(-p);

    bool rtgiActive = ssgiParams.y > 0.5;
    float giMaxDist = rtgiActive ? 650.0 : 58.0;
    float giFadeStart = rtgiActive ? 420.0 : 28.0;
    bool doSsgi = ssgiParams.x > 0.001 && eyeZ < giMaxDist;
    float ssgiFarFade = doSsgi ? (1.0 - smoothstep(giFadeStart, giMaxDist, eyeZ)) : 0.0;
    doSsgi = doSsgi && ssgiFarFade > 0.001;

    float ao = 1;
    float3 B = 0;
    float3 N = 0;
    float3 ssgiIncident = 0;
    float ssgiWeight = 0;
    float rtSkyVisSum = 0;
    if (abs(options.w - 1.0) < 0.05)
    {
        float4 vis = visibility.Load(int3(pixel, 0));
        float4 surf = surfaces.Load(int3(pixel, 0));
        ao = vis.x;
        B = vis.yzw;
        N = surf.xyz;
        if (doSsgi && surf.w < 0.999999 && dot(surf.xyz, surf.xyz) >= 0.5)
        {
            float4 light = ssgiBounce.Load(int3(pixel, 0));
            if (light.a > 0.001)
            {
                ssgiIncident = light.rgb;
                rtSkyVisSum = saturate(light.a - 1.0);
                ssgiWeight = 1.0;
            }
        }
    }
    else
    {
        // Joint plane/depth bilateral upsample for AO visibility, bent normal, and fused SSGI,
        // with closest-depth fallback so tire/silhouette boundaries never flash to unoccluded 1.0.
        float2 coord = uv * options.yz - .5;
        int2 base = int2(floor(coord));
        float2 f = frac(coord);
        float2 invGrid = 1.0 / options.yz;
        float2 invFocal = 1.0 / focalOffset.xy;
        float invPlaneDen = 1.0 / max(.012, eyeZ * .003);
        float invDepthDen = 1.0 / max(.5, eyeZ * .025);
        float invSsgiPlaneDen = 1.0 / max(.015, eyeZ * .003);
        float invSsgiDepthDen = 1.0 / max(.35, eyeZ * .025);
        float weight = 0, aoSum = 0;
        float3 bentSum = 0, normSum = 0;
        float bestDepthDiff = 1e20;
        float bestAo = 1.0;
        float3 bestBent = 0;
        float bestSsgiDepthDiff = 1e20;
        float3 bestSsgiLight = 0;
        float bestRtSkyVis = 1.0;
        [unroll] for (int y = 0; y < 2; ++y) [unroll] for (int x = 0; x < 2; ++x)
        {
            int2 q = base + int2(x, y);
            if (any(q < 0) || any(q >= int2(options.yz))) continue;
            float4 surface = surfaces.Load(int3(q, 0));
            if (surface.w >= 1) continue;
            float z = 1 / (1 - surface.w);
            float4 vis = visibility.Load(int3(q, 0));
            float bentLen = length(vis.yzw);
            float3 tapBent = (all(isfinite(vis.yzw)) && bentLen > 0.5) ? (vis.yzw / bentLen) : surface.xyz;
            float dz = abs(z - eyeZ);
            if (dz < bestDepthDiff)
            {
                bestDepthDiff = dz;
                bestAo = vis.x;
                bestBent = tapBent;
            }
            float2 tapUV = (float2(q) + 0.5) * invGrid;
            float3 tap = float3((tapUV * float2(2,-2) + float2(-1,1) - focalOffset.zw) * z * invFocal, z);
            float planeDist = abs(dot(tap - p, surface.xyz));
            float bil = (x ? f.x : 1 - f.x) * (y ? f.y : 1 - f.y);
            float w = bil * saturate(1 - planeDist * invPlaneDen) * saturate(1 - dz * invDepthDen);
            aoSum += w * vis.x;
            if (all(isfinite(vis.yzw)) && bentLen > 0.5) bentSum += w * tapBent;
            normSum += w * surface.xyz;
            weight += w;
            if (doSsgi && surface.w < 0.999999 && dot(surface.xyz, surface.xyz) >= 0.5)
            {
                float4 light = ssgiBounce.Load(int3(q, 0));
                if (light.a > 0.001)
                {
                    if (dz < bestSsgiDepthDiff)
                    {
                        bestSsgiDepthDiff = dz;
                        bestSsgiLight = light.rgb;
                        bestRtSkyVis = saturate(light.a - 1.0);
                    }
                    float ws = bil * saturate(1 - planeDist * invSsgiPlaneDen) * saturate(1 - dz * invSsgiDepthDen);
                    ssgiIncident += ws * light.rgb;
                    rtSkyVisSum += ws * saturate(light.a - 1.0);
                    ssgiWeight += ws;
                }
            }
        }
        if (weight > .001)
        {
            ao = aoSum / weight;
            B = bentSum;
            N = normSum;
        }
        else if (bestDepthDiff < 1e19)
        {
            ao = bestAo;
            B = bestBent;
            N = reconstructDepthNormal(uv, V, false);
        }
        else
        {
            return color;
        }
        if (doSsgi && ssgiWeight <= 0.001 && bestSsgiDepthDiff < max(0.45, eyeZ * 0.05))
        {
            ssgiIncident = bestSsgiLight;
            rtSkyVisSum = bestRtSkyVis;
            ssgiWeight = 1.0;
        }
    }

    if (dot(N, N) < 1e-4) return color;
    N = normalize(N);
    float ndvAo = dot(N, V);
    if (ndvAo < 0.02) N = normalize(N + (0.02 - ndvAo) * V);
    B = (all(isfinite(B)) && dot(B, B) > 1e-4) ? normalize(B) : N;
    if (dot(B, N) <= 0) B = N;

    ao = lerp(1.0, saturate(ao), distFade);
    B = normalize(lerp(N, B, distFade));

    float3 indirectIrr = (doSsgi && ssgiWeight > 0.001) ? ((ssgiIncident / ssgiWeight) * ssgiFarFade) : float3(0, 0, 0);
    float rtSkyVisVal = 1.0;
    bool hasRtSkyVis = false;
    if (rtgiActive && doSsgi && ssgiWeight > 0.001)
    {
        rtSkyVisVal = saturate(rtSkyVisSum / ssgiWeight);
        hasRtSkyVis = true;
    }
    bool hasSsgi = doSsgi && any(indirectIrr > 0) && dot(indirectIrr, float3(0.2126, 0.7152, 0.0722)) > 1e-5;
    if (ao >= 0.999 && !hasSsgi && !(rtgiActive && hasRtSkyVis)) return color;

    uint flags = uint(sunLight.w + 0.5);
    bool bentEnabled = (flags & 1u) != 0u;
    bool hasSpecBuf = (flags & 2u) != 0u;
    float3 skyUp = dot(viewUp.xyz, viewUp.xyz) > 0.25 ? normalize(viewUp.xyz) : float3(0, 1, 0);
    float3 preAoLin = decodeSRGBFastHdr(color.rgb);
    float4 specBuf = hasSpecBuf ? pbrSpec.SampleLevel(specSampler, uv, 0) : float4(0, 0, 0, 0);
    float rough = specBuf.a;
    float3 specIbl = (rough > 0.001) ? min(max(specBuf.rgb, 0), preAoLin) : float3(0, 0, 0);
    float3 diffusePart = max(preAoLin - specIbl, 0);

    float3 aoLin = preAoLin;
    if (ao < 0.999)
    {
        float aoVis = pow(ao, options.x);
        float occAmount = saturate(1.0 - aoVis);
        float NoV = max(dot(N, V), 0.001);
        float3 R = reflect(-V, N);

        StageIblData ibl = loadStageIbl(stageIbl);
        if (stageIblValid(ibl) && stageIblIsCourse(ibl) && stageIblIsNight(ibl))
        {
            aoVis = lerp(aoVis, max(aoVis, 0.40), 0.55);
            occAmount = saturate(1.0 - aoVis);
        }
        float groundLuma = dot(ibl.skyGround, float3(0.2126, 0.7152, 0.0722));
        float skyLuma = max(ibl.skyLuma, ibl.horizonLuma);
        float hemiFloor = stageIblValid(ibl) ? clamp(groundLuma / max(skyLuma, 0.025), 0.22, 0.62) : 0.32;
        float hemiN = lerp(hemiFloor, 1.0, saturate(dot(N, skyUp) * 0.5 + 0.5));
        float hemiB = lerp(hemiFloor, 1.0, saturate(dot(B, skyUp) * 0.5 + 0.5));
        float bentDiffShift = bentEnabled ? clamp(hemiB / max(hemiN, 0.12), 0.50, 1.0) : 1.0;

        if (rough > 0.001)
        {
            float sunProtect = 0;
            float sunShare = saturate(viewUp.w);
            if (sunShare > 0.01 && dot(sunLight.xyz, sunLight.xyz) > 0.25)
            {
                float3 L = normalize(sunLight.xyz);
                float NoL = saturate(dot(N, L));
                float BoL = bentEnabled ? saturate(dot(B, L)) : NoL;
                sunProtect = sunShare * NoL * lerp(1.0, saturate(BoL / max(NoL, 0.05)), 0.5) * 0.35 * smoothstep(0.15, 0.72, aoVis);
            }

            float3 multiBounce = lerp(float3(aoVis, aoVis, aoVis), gtaoMultiBounce(aoVis, saturate(diffusePart * 1.35)), 0.50);
            float3 diffFactor = lerp(multiBounce * bentDiffShift, float3(1, 1, 1), sunProtect);

            float specOccBase = saturate(pow(NoV + aoVis, exp2(-16.0 * rough - 1.0)) - 1.0 + aoVis);
            float specOcc = specOccBase;
            if (bentEnabled)
            {
                float cosAperture = sqrt(saturate(1.0 - aoVis));
                float lobeWidth = lerp(0.05, 0.42, rough * rough);
                float coneAlign = saturate((dot(R, B) - cosAperture + lobeWidth) / max(1.0 - cosAperture + lobeWidth, 0.08));
                float bentWeight = smoothstep(0.02, 0.28, occAmount);
                specOcc = lerp(specOccBase, specOccBase * lerp(0.05, 1.0, coneAlign), bentWeight);
            }

            aoLin = min(diffusePart * diffFactor + specIbl * specOcc, preAoLin);
        }
        else
        {
            float3 multiBounce = lerp(float3(aoVis, aoVis, aoVis), gtaoMultiBounce(aoVis, saturate(preAoLin * 1.25)), 0.50);
            float bentFactor = bentDiffShift;
            if (bentEnabled)
            {
                float cosAperture = sqrt(saturate(1.0 - aoVis));
                float coneAlign = saturate((dot(R, B) - cosAperture + 0.16) / max(1.0 - cosAperture + 0.16, 0.1));
                float bentWeight = smoothstep(0.04, 0.32, occAmount);
                float u = 1.0 - NoV;
                float grazing = (u * u * u) * 0.45;
                bentFactor *= lerp(1.0, lerp(0.42, 1.0, coneAlign), bentWeight * (0.35 + grazing));
            }
            aoLin = min(preAoLin * multiBounce * bentFactor, preAoLin);
        }
    }

    float3 finalLin = aoLin;
    if (rtgiActive && hasRtSkyVis)
    {
        float sunShareRt = saturate(viewUp.w);
        float sunFacingRt = (sunShareRt > 0.01 && dot(sunLight.xyz, sunLight.xyz) > 0.25) ? saturate(dot(N, normalize(sunLight.xyz))) : 0.0;
        float tightOcc = 1.0 - smoothstep(0.06, 0.42, rtSkyVisVal);
        float shadowWeight = max(saturate(1.0 - sunShareRt * sunFacingRt * 0.65), tightOcc * 0.92);
        float rtSkyFloor = lerp(0.58, 0.18, tightOcc);
        float rtSkyGround = lerp(rtSkyFloor, 1.0, pow(rtSkyVisVal, 1.10));
        float3 curDiff = max(finalLin - specIbl, 0.0);
        float3 curSpec = min(specIbl, finalLin);
        finalLin = curDiff * lerp(1.0, rtSkyGround, ssgiFarFade * shadowWeight) +
                   curSpec * lerp(1.0, lerp(0.26, 1.0, rtSkyVisVal), ssgiFarFade * shadowWeight * 0.85);
    }
    if (hasSsgi)
    {
        float hemi = lerp(0.32, 0.78, saturate(dot(N, skyUp) * 0.5 + 0.5));
        float sunTerm = 0.0;
        float sunShare = saturate(viewUp.w);
        if (sunShare > 0.01 && dot(sunLight.xyz, sunLight.xyz) > 0.25)
        {
            float3 L = normalize(sunLight.xyz);
            sunTerm = sunShare * saturate(dot(N, L)) * 0.55;
        }
            float estIrr = max(hemi + sunTerm, 0.26);
            float3 estAlbedo = clamp(diffusePart / estIrr, 0.0, 0.88);
            float diffLum = dot(diffusePart, float3(0.2126, 0.7152, 0.0722));
            estAlbedo *= smoothstep(rtgiActive ? 0.0015 : 0.0025, rtgiActive ? 0.015 : 0.022, diffLum);

            float diffuseShare = 1.0;
            if (rough > 0.001)
            {
                float specLum = dot(specIbl, float3(0.2126, 0.7152, 0.0722));
                float specFrac = specLum / max(specLum + diffLum, 1e-4);
                diffuseShare = rtgiActive
                    ? (lerp(1.0, 0.52, saturate(specFrac)) * smoothstep(0.015, 0.14, rough))
                    : (lerp(1.0, 0.30, saturate(specFrac * 1.15)) * smoothstep(0.04, 0.22, rough));
            }

            float linLum = dot(finalLin, float3(0.2126, 0.7152, 0.0722));
            float shoulder = 1.0 / (1.0 + linLum * (rtgiActive ? 0.32 : 0.42));
            float brdfScale = rtgiActive ? 0.31830988618 : 1.0;
            float3 diffuseBounce = estAlbedo * indirectIrr * (brdfScale * ssgiParams.x * diffuseShare * shoulder);
            finalLin = max(finalLin + max(diffuseBounce, 0), finalLin);
    }

    color.rgb = encodeSRGBFastHdr(max(finalLin, 0));
    return color;
#endif
}
