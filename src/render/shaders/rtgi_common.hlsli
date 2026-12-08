// Shared structures, math, RNG, Spatial Hash Radiance Cache (SHaRC), and ReSTIR GI
// reservoir utilities for Sega GT Online Hybrid Path-Traced Global Illumination.
#ifndef SGT_RTGI_COMMON_HLSLI
#define SGT_RTGI_COMMON_HLSLI

#include "srgb.hlsli"

static const float RTGI_PI = 3.14159265359;
static const float RTGI_INV_PI = 0.31830988618;
static const float RTGI_TWO_PI = 6.28318530718;
static const uint RTGI_HASH_CAPACITY = 65536u;
static const uint RTGI_HASH_MASK = 65535u;
static const float RTGI_HASH_SCALE = 1024.0; // Fixed-point scale for atomic radiance accumulation.

struct RtTriangleAttr
{
    float3 normal;       // Local-space (dynamic) or world-space (static track) unit geometric normal
    uint packedAlbedo;   // R8G8B8A8_UNORM: linear RGB albedo in .rgb, emissive/material class in .a
};

struct RtInstanceMeta
{
    uint triAttrOffset;  // Offset into gTriAttrs for this BLAS
    uint flags;          // bit 0: world-space static track, bit 1: car, bit 2: player car, bit 3: emissive
    float2 pad0;
    float4 albedoTint;   // rgb = linear tint multiplier, a = extra emissive boost
};

// ReSTIR GI Reservoir (48 bytes per half-res pixel).
struct RtReservoir
{
    float3 hitPos;       // World-space bounce hit point (or sky direction * 1000 if miss)
    float wSum;          // Running RIS weight sum / finalized unbiased weight W
    float3 hitNormal;    // World-space normal at hit point (0 if sky miss)
    float M;             // Effective sample count (capped for responsiveness)
    float3 radiance;     // Linear outgoing radiance arriving from hit point
    float skyVis;        // Filtered world-space sky visibility [0..1]
};

// World-space Spatial Hash Radiance Cache cell (32 bytes).
struct RtHashCell
{
    uint keyHi;          // Spatial key hash (0 = empty)
    uint rAccum;         // Fixed-point linear R * RTGI_HASH_SCALE
    uint gAccum;         // Fixed-point linear G * RTGI_HASH_SCALE
    uint bAccum;         // Fixed-point linear B * RTGI_HASH_SCALE
    uint sampleCount;    // Accumulated sample count (capped)
    uint lastFrame;      // Frame index of most recent write
    uint pad0;
    uint pad1;
};

struct RtLocalLight
{
    float4 posRange;     // xyz = world position, w = range
    float4 colorType;    // xyz = linear diffuse, w = type (1=point, 2=spot)
    float4 dirAtten;     // xyz = ray travel dir (spot), w = att0
    float4 attenExtra;   // x = att1, y = att2, z = weight, w = unused
};

struct RtHeadlight
{
    float4 posHalfSep;   // xyz = world position, w = half separation
    float4 fwdIntensity; // xyz = world forward, w = intensity
    float4 rightPad;     // xyz = world right, w = unused
};

cbuffer RtgiConstants : register(b0, space0)
{
    float4 projection;      // x = focalX, y = focalY, z = principalX + jitterX, w = principalY + jitterY
    float4 viewSign;        // xyz = sign(m0, m5, m11), w = maxRayDist
    float4 invViewRow0;     // eye -> world row 0
    float4 invViewRow1;     // eye -> world row 1
    float4 invViewRow2;     // eye -> world row 2
    float4 viewProjRow0;    // world -> clip row 0 (for hybrid screen-space hit projection)
    float4 viewProjRow1;    // world -> clip row 1
    float4 viewProjRow2;    // world -> clip row 2
    float4 viewProjRow3;    // world -> clip row 3
    float4 camRight;        // xyz = current camera world right, w = oldFocalJitterX
    float4 camUp;           // xyz = current camera world up, w = oldFocalJitterY
    float4 camForward;      // xyz = current camera world forward, w = velZScale
    float4 oldCamRight;     // xyz = previous camera world right, w = jitterX
    float4 oldCamUp;        // xyz = previous camera world up, w = jitterY
    float4 oldCamForward;   // xyz = previous camera world forward, w = cameraStatic (0/1)
    float4 sizes;           // x = fullW, y = fullH, z = halfW, w = halfH
    float4 invSizes;        // x = 1/fullW, y = 1/fullH, z = 1/halfW, w = 1/halfH
    float4 mirrorRect;      // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
    float4 sunDirStrength;  // xyz = world dir TOWARD sun, w = sunStrength (0..1)
    float4 sunColorShadow;  // xyz = linear sun radiance, w = directShare
    float4 skyZenith;       // xyz = linear zenith sky radiance, w = iblValid (0/1)
    float4 skyHorizon;      // xyz = linear horizon sky radiance, w = isNight (0/1)
    float4 skySunSide;      // xyz = linear sun-side sky radiance, w = isParked (0/1)
    float4 skyGround;       // xyz = linear ground bounce radiance, w = bounceGain
    uint4 frameFlags;       // x = frameIndex, y = historyValid, z = pbrSpecValid, w = localLightCount | (headlightCount << 8)
    RtLocalLight localLights[4];
    RtHeadlight headlights[6];
};

float3 rtgiSafeNormalize(float3 v, float3 fallback)
{
    float len2 = dot(v, v);
    return len2 > 1e-10 ? (v * rsqrt(len2)) : fallback;
}

float rtgiLuma(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float4 rtgiUnpackRgba8(uint p)
{
    return float4(
        float(p & 255u) * (1.0 / 255.0),
        float((p >> 8u) & 255u) * (1.0 / 255.0),
        float((p >> 16u) & 255u) * (1.0 / 255.0),
        float((p >> 24u) & 255u) * (1.0 / 255.0));
}

// Fast PCG hash RNG for per-pixel stochastic path tracing & ReSTIR resampling.
uint rtgiPcg(uint v)
{
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

uint rtgiSeed(uint2 pixel, uint frame, uint salt)
{
    return rtgiPcg(pixel.x + rtgiPcg(pixel.y + rtgiPcg(frame * 17u + salt * 131u)));
}

float rtgiRand(inout uint state)
{
    state = rtgiPcg(state);
    return float(state & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

// Quasi-random R2 + IGN sequence for low-discrepancy hemisphere sampling.
float2 rtgiQuasiRand2(uint2 pixel, uint frame, uint sampleIdx)
{
    float2 fp = float2(pixel);
    float b0 = frac(52.9829189 * frac(dot(fp, float2(0.06711056, 0.00583715))));
    float b1 = frac(52.9829189 * frac(dot(fp.yx + float2(37.0, 17.0), float2(0.06711056, 0.00583715))));
    float t = float((frame * 2u + sampleIdx) & 4095u);
    return float2(frac(b0 + t * 0.7548776662466927), frac(b1 + t * 0.5698402909980532));
}

void rtgiBuildBasis(float3 n, out float3 t, out float3 bt)
{
    float signZ = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (signZ + n.z);
    float b = n.x * n.y * a;
    t = float3(1.0 + signZ * n.x * n.x * a, signZ * b, -signZ * n.x);
    bt = float3(b, signZ + n.y * n.y * a, -n.y);
}

// Cosine-weighted hemisphere sample around world normal n. PDF = cos(theta) / PI.
float3 rtgiSampleCosineHemisphere(float3 n, float2 u, out float pdf)
{
    float r = sqrt(saturate(u.x));
    float phi = RTGI_TWO_PI * u.y;
    float x = r * cos(phi);
    float y = r * sin(phi);
    float z = sqrt(max(0.0, 1.0 - u.x));
    float3 t, bt;
    rtgiBuildBasis(n, t, bt);
    pdf = max(z * RTGI_INV_PI, 1e-4);
    return rtgiSafeNormalize(t * x + bt * y + n * z, n);
}

// Reconstruct positive-Z view position from full-res pixel coordinate and ao_geometry.w.
float3 rtgiViewPosFromGeom(float2 uv, float geomW)
{
    float z = 1.0 / max(1.0 - geomW, 1e-7);
    float2 invFocal = 1.0 / projection.xy;
    return float3((uv * float2(2.0, -2.0) + float2(-1.0, 1.0) - projection.zw) * z * invFocal, z);
}

float3 rtgiViewToWorldPos(float3 viewPos)
{
    float4 eyePos = float4(viewPos * viewSign.xyz, 1.0);
    return float3(dot(eyePos, invViewRow0), dot(eyePos, invViewRow1), dot(eyePos, invViewRow2));
}

float3 rtgiViewToWorldDir(float3 viewDir)
{
    float3 d = viewDir * viewSign.xyz;
    return rtgiSafeNormalize(float3(dot(d, invViewRow0.xyz), dot(d, invViewRow1.xyz), dot(d, invViewRow2.xyz)), float3(0, 1, 0));
}

float3 rtgiWorldNormalFromOld(float3 oldViewNormal)
{
    return rtgiSafeNormalize(oldCamRight.xyz * oldViewNormal.x + oldCamUp.xyz * oldViewNormal.y + oldCamForward.xyz * oldViewNormal.z, float3(0, 1, 0));
}

float3 rtgiWorldNormalFromCurr(float3 viewNormal)
{
    return rtgiSafeNormalize(camRight.xyz * viewNormal.x + camUp.xyz * viewNormal.y + camForward.xyz * viewNormal.z, float3(0, 1, 0));
}

// Evaluate live sky hemisphere radiance from XboxStageLighting / StageIbl.
float3 rtgiSampleSky(float3 worldDir)
{
    float up = worldDir.y;
    float3 sky = (up >= 0.0)
        ? lerp(skyHorizon.rgb, skyZenith.rgb, pow(saturate(up), 0.55))
        : lerp(skyHorizon.rgb, skyGround.rgb, saturate(-up * 2.5));
    if (sunDirStrength.w > 0.05)
    {
        float sunAlign = saturate(dot(worldDir, sunDirStrength.xyz));
        float sunLobe = pow(sunAlign, 5.0) * 0.62 * sunDirStrength.w;
        sky = lerp(sky, max(sky, skySunSide.rgb * 1.25), sunLobe);
    }
    return max(sky, 0.0);
}

// Spatial Hash Radiance Cache (SHaRC) key calculation: adaptive voxel size based on distance.
uint2 rtgiSpatialHashKeys(float3 worldPos, float3 worldNormal, float camDist)
{
    float cellSize = clamp(0.45 + camDist * 0.035, 0.45, 4.0);
    int3 cell = int3(floor(worldPos / cellSize));
    int3 nq = int3(round(worldNormal * 2.0));
    uint h1 = uint(cell.x) * 73856093u ^ uint(cell.y) * 19349663u ^ uint(cell.z) * 83492791u;
    h1 ^= (uint(nq.x + 3) << 1u) ^ (uint(nq.y + 3) << 5u) ^ (uint(nq.z + 3) << 9u);
    uint slot = rtgiPcg(h1) & RTGI_HASH_MASK;
    uint keyHi = rtgiPcg(h1 ^ 0x9E3779B9u) | 1u;
    return uint2(slot, keyHi);
}

float3 rtgiQueryRadianceCache(RWStructuredBuffer<RtHashCell> cache, float3 worldPos, float3 worldNormal, float camDist, uint currentFrame)
{
    uint2 keys = rtgiSpatialHashKeys(worldPos, worldNormal, camDist);
    uint slot = keys.x;
    uint keyHi = keys.y;
    [unroll] for (uint probe = 0u; probe < 4u; ++probe)
    {
        uint idx = (slot + probe) & RTGI_HASH_MASK;
        RtHashCell c = cache[idx];
        if (c.keyHi == keyHi && c.sampleCount > 0u)
        {
            uint age = currentFrame - c.lastFrame;
            if (age <= 24u)
            {
                float inv = 1.0 / (float(c.sampleCount) * RTGI_HASH_SCALE);
                return float3(float(c.rAccum), float(c.gAccum), float(c.bAccum)) * inv;
            }
            return 0.0;
        }
        if (c.keyHi == 0u) return 0.0;
    }
    return 0.0;
}

void rtgiUpdateRadianceCache(RWStructuredBuffer<RtHashCell> cache, float3 worldPos, float3 worldNormal, float camDist, float3 radiance, uint currentFrame)
{
    // Clamp extreme specular/emissive spikes before storing in multi-bounce cache.
    float peak = max(radiance.r, max(radiance.g, radiance.b));
    if (peak > 4.0) radiance *= 4.0 / peak;
    radiance = max(radiance, 0.0);

    uint2 keys = rtgiSpatialHashKeys(worldPos, worldNormal, camDist);
    uint slot = keys.x;
    uint keyHi = keys.y;

    uint qR = uint(round(radiance.r * RTGI_HASH_SCALE));
    uint qG = uint(round(radiance.g * RTGI_HASH_SCALE));
    uint qB = uint(round(radiance.b * RTGI_HASH_SCALE));

    [unroll] for (uint probe = 0u; probe < 4u; ++probe)
    {
        uint idx = (slot + probe) & RTGI_HASH_MASK;
        uint existing = cache[idx].keyHi;
        if (existing == keyHi)
        {
            uint count = cache[idx].sampleCount;
            uint age = currentFrame - cache[idx].lastFrame;
            if (age > 16u || count >= 64u)
            {
                // Atomically halve running totals to keep exponential moving average responsive without data races.
                uint orig = 0u;
                InterlockedCompareExchange(cache[idx].sampleCount, count, max(count >> 1u, 1u), orig);
                if (orig == count)
                {
                    uint curR = cache[idx].rAccum;
                    uint curG = cache[idx].gAccum;
                    uint curB = cache[idx].bAccum;
                    InterlockedAdd(cache[idx].rAccum, 0u - (curR >> 1u));
                    InterlockedAdd(cache[idx].gAccum, 0u - (curG >> 1u));
                    InterlockedAdd(cache[idx].bAccum, 0u - (curB >> 1u));
                }
            }
            InterlockedAdd(cache[idx].rAccum, qR);
            InterlockedAdd(cache[idx].gAccum, qG);
            InterlockedAdd(cache[idx].bAccum, qB);
            InterlockedAdd(cache[idx].sampleCount, 1u);
            cache[idx].lastFrame = currentFrame;
            return;
        }
        if (existing == 0u || (currentFrame - cache[idx].lastFrame) > 20u)
        {
            uint prevKey = 0u;
            InterlockedCompareExchange(cache[idx].keyHi, existing, keyHi, prevKey);
            if (prevKey == existing)
            {
                cache[idx].rAccum = qR;
                cache[idx].gAccum = qG;
                cache[idx].bAccum = qB;
                cache[idx].sampleCount = 1u;
                cache[idx].lastFrame = currentFrame;
                return;
            }
        }
    }
}

// Target PDF p_hat for ReSTIR GI: cosine-weighted luminance of incoming bounce radiance.
float rtgiTargetPdf(float3 radiance, float3 shadingNormal, float3 sampleDir)
{
    float NoL = saturate(dot(shadingNormal, sampleDir));
    return max(rtgiLuma(radiance) * NoL, 1e-4);
}

// Surface-area Jacobian determinant from neighbor pixel q to current pixel p for ReSTIR GI reuse.
float rtgiJacobian(float3 hitPos, float3 hitNormal, float3 currPos, float3 prevPos)
{
    float3 vCurr = currPos - hitPos;
    float3 vPrev = prevPos - hitPos;
    float d2Curr = max(dot(vCurr, vCurr), 1e-4);
    float d2Prev = max(dot(vPrev, vPrev), 1e-4);
    float3 dirCurr = vCurr * rsqrt(d2Curr);
    float3 dirPrev = vPrev * rsqrt(d2Prev);
    float cosCurr = abs(dot(hitNormal, dirCurr));
    float cosPrev = abs(dot(hitNormal, dirPrev));
    if (cosCurr < 0.05 || cosPrev < 0.05) return 0.0;
    float j = (cosCurr * d2Prev) / max(cosPrev * d2Curr, 1e-4);
    return clamp(j, 0.1, 4.0);
}

#endif // SGT_RTGI_COMMON_HLSLI
