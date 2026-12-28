#ifndef SGT_RTGI_COMMON_HLSLI
#define SGT_RTGI_COMMON_HLSLI

#include "srgb.hlsli"

static const float RTGI_PI = 3.14159265359;
static const float RTGI_INV_PI = 0.31830988618;
static const float RTGI_TWO_PI = 6.28318530718;
static const float PI = RTGI_PI;
static const float PI2 = RTGI_TWO_PI;
static const float FLT_MIN = 1.17549435e-38f;

struct RtTriangleAttr
{
    float3 normal;       // World-space geometric normal
    uint packedAlbedo;   // R8G8B8A8_UNORM: linear RGB albedo in .rgb, emissive in .a
    uint packedMaterial; // R8G8_UNORM: roughness, metallic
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
    float4 camRight;        // xyz = current camera world right, w = jitterX
    float4 camUp;           // xyz = current camera world up, w = jitterY
    float4 camForward;      // xyz = current camera world forward, w = velZScale
    float4 oldCamRight;     // xyz = previous camera world right, w = jitterX
    float4 oldCamUp;        // xyz = previous camera world up, w = jitterY
    float4 oldCamForward;   // xyz = previous camera world forward, w = cameraStatic (0/1)
    float2 sizes;           // x = fullW, y = fullH
    uint radiance_cache_reset_frame;
    uint ray_reconstruction; // 1 = skip the denoisers and use uncorrelated noise
    float4 invSizes;        // x = 1/fullW, y = 1/fullH, z = camera travel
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
    // Current eye-relative world position to previous clip coordinates.
    float4 previousClipX, previousClipY, previousClipW;
    float4 previousProjection;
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

// Quasi-random R2 + IGN sequence for low-discrepancy hemisphere sampling.
float2 rtgiQuasiRand2(uint2 pixel, uint frame, uint sampleIdx)
{
    float2 fp = float2(pixel);
    float b0 = frac(52.9829189 * frac(dot(fp, float2(0.06711056, 0.00583715))));
    float b1 = frac(52.9829189 * frac(dot(fp.yx + float2(37.0, 17.0), float2(0.06711056, 0.00583715))));
    float t = float((frame * 4u + sampleIdx) & 4095u);
    return float2(frac(b0 + t * 0.7548776662466927), frac(b1 + t * 0.5698402909980532));
}

// Uncorrelated in space and time, as DLSS Ray Reconstruction expects.
uint rtgiWhiteNoiseSeed(uint2 pixel, uint frame)
{
    uint seed = pixel.x + pixel.y * 16384u + frame * 0x9E3779B9u;
    seed = (seed ^ (seed >> 16u)) * 0x7FEB352Du;
    seed = (seed ^ (seed >> 15u)) * 0x846CA68Bu;
    return seed ^ (seed >> 16u);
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

// Evaluate live sky hemisphere radiance from XboxStageLighting / StageIbl.
float3 rtgiSampleSky(float3 worldDir)
{
    float up = worldDir.y;
    float3 sky = (up >= 0.0)
        ? lerp(skyHorizon.rgb, skyZenith.rgb, pow(saturate(up), 0.55))
        : lerp(skyHorizon.rgb, skyGround.rgb, saturate(-up * 2.5));
    return max(sky, 0.0);
}


float3 get_camera_position()
{
    return float3(invViewRow0.w, invViewRow1.w, invViewRow2.w);
}

static const float FLT_MAX_16U = 65504.0f;
#define luminance rtgiLuma
#include "spartan/common_hash.hlsl"
#include "spartan/common_radiance_cache.hlsl"
#endif
