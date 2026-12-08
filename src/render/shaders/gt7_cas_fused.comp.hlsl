// Fused GT7 tonemapping (with exposure & bloom) + FidelityFX CAS 1:1 sharpen in one LDS compute pass.
// Eliminates an entire full-resolution RGBA16F intermediate write and 5x full-res texture reads
// with bit-for-bit identical math to gt7_output + cas.
#include "gt7_tonemapping.hlsli"
#include "srgb.hlsli"

Texture2D<float4> scene    : register(t0, space0);
Texture2D<float>  exposure : register(t1, space0);
Texture2D<float4> bloom    : register(t2, space0);
SamplerState sceneSampler    : register(s0, space0);
SamplerState exposureSampler : register(s1, space0);
SamplerState bloomSampler    : register(s2, space0);

RWTexture2D<float4> outTex : register(u0, space1);

cbuffer Settings : register(b0, space2)
{
    float4 settings;   // x: hdr, y: maxNits, z: paperWhiteNits, w: extendedSrgb
    float4 fuseFlags;  // x: applyExposure, y: applyBloom, z: darkStage, w: displayHeadroom
    float4 dimensions; // x: width, y: height, z: 1/width, w: 1/height
};

groupshared float3 g_tile[18][18];

float3 eval_gt7_linear(int2 px, int2 maxCoord, float expScale, out float outAlpha)
{
    int2 c = clamp(px, int2(0, 0), maxCoord);
    float4 color = scene.Load(int3(c, 0));
    outAlpha = color.a;
    float3 linearColor = settings.w != 0.0 ? decodeSRGBFastHdr(color.rgb) : max(color.rgb, 0.0);
    if (fuseFlags.x > 0.5)
        linearColor *= expScale;
    if (fuseFlags.y > 0.5)
    {
        float2 uv = (float2(c) + 0.5) * dimensions.zw;
        linearColor += bloom.SampleLevel(bloomSampler, uv, 0).rgb * 0.09;
    }

    linearColor = max(linearColor, 0.0);
    float luma = dot(linearColor, float3(0.2126, 0.7152, 0.0722));
    if (luma > 1e-5)
    {
        float darkStage = saturate(fuseFlags.z);
        float toeMask = (1.0 - smoothstep(0.0, 0.14, luma)) * smoothstep(0.0004, 0.0035, luma);
        float shadowLift = 1.0 + lerp(0.0, 0.68, darkStage) * toeMask;
        float dayContrast = lerp(1.15, 1.0, darkStage);
        float dayCurve = (darkStage >= 0.999) ? 1.0 : clamp(exp2((dayContrast - 1.0) * log2(max(luma, 0.008) / 0.18)), 0.85, 1.22);
        float gradeScale = shadowLift * dayCurve;
        linearColor *= gradeScale;
        luma *= gradeScale;

        float peak = max(linearColor.r, max(linearColor.g, linearColor.b));
        float trough = min(linearColor.r, min(linearColor.g, linearColor.b));
        float sat = (peak - trough) / max(peak, 1e-4);
        float lumaWeight = smoothstep(0.008, 0.060, luma) * (1.0 - 0.35 * smoothstep(0.55, 1.50, luma));
        float chromaBoost = 1.0 + lerp(0.32, 0.08, sat) * lumaWeight;
        linearColor = max(luma + (linearColor - luma) * chromaBoost, 0.0);
    }

    float inputWhite = settings.x != 0.0 ? settings.z / 100.0 : 2.5;
    float3 mapped = gran_turismo_7(linearColor * inputWhite, settings.y, settings.x != 0.0);
    return settings.x != 0.0
        ? min(max(gt7_to_rec709(mapped), 0.0) * 100.0 / settings.z, settings.y / settings.z)
        : saturate(mapped);
}

[numthreads(16, 16, 1)]
void main(uint3 group_id : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID)
{
    const int2 size = int2(dimensions.xy);
    const int2 maxCoord = size - 1;
    const int2 groupOrigin = int2(group_id.xy) * 16 - 1;
    const float expScale = fuseFlags.x > 0.5 ? exposure.Load(int3(0, 0, 0)) : 1.0;

    // 1. Every thread computes its own center pixel directly into g_tile[gtid.y + 1][gtid.x + 1]
    //    and keeps its alpha in a register.
    float centerAlpha = 1.0;
    const int2 selfPx = int2(dtid.xy);
    g_tile[gtid.y + 1][gtid.x + 1] = eval_gt7_linear(selfPx, maxCoord, expScale, centerAlpha);

    // 2. Cooperatively fill the 64-texel 1px border (top, bottom, left, right — CAS never reads corners).
    const uint flat = gtid.y * 16u + gtid.x;
    if (flat < 64u)
    {
        uint bx, by;
        if (flat < 16u)
        {
            bx = flat + 1u;
            by = 0u;
        }
        else if (flat < 32u)
        {
            bx = flat - 15u;
            by = 17u;
        }
        else if (flat < 48u)
        {
            bx = 0u;
            by = flat - 31u;
        }
        else
        {
            bx = 17u;
            by = flat - 47u;
        }
        float unusedAlpha;
        g_tile[by][bx] = eval_gt7_linear(groupOrigin + int2(bx, by), maxCoord, expScale, unusedAlpha);
    }

    GroupMemoryBarrierWithGroupSync();

    if (any(selfPx >= size))
        return;

    // 3. Exact FidelityFX CAS 1:1 sharpen (sharpness = 0.3) from zero-latency LDS.
    const float white = fuseFlags.w;
    const float invWhite = 1.0 / white;
    const uint lx = gtid.x + 1u;
    const uint ly = gtid.y + 1u;

    float3 e = saturate(g_tile[ly][lx] * invWhite);
    float3 b = saturate(g_tile[ly - 1u][lx] * invWhite);
    float3 d = saturate(g_tile[ly][lx - 1u] * invWhite);
    float3 f = saturate(g_tile[ly][lx + 1u] * invWhite);
    float3 h = saturate(g_tile[ly + 1u][lx] * invWhite);

    float mnG = min(min(d.g, e.g), min(f.g, min(b.g, h.g)));
    float mxG = max(max(d.g, e.g), max(f.g, max(b.g, h.g)));
    float ampG = sqrt(saturate(min(mnG, 1.0 - mxG) / max(mxG, 1e-6)));
    float wG = ampG * (-1.0 / 7.1);
    float rcpWeight = 1.0 / (1.0 + 4.0 * wG);
    float3 color = saturate(((b + d + f + h) * wG + e) * rcpWeight) * white;
    if (settings.w != 0.0)
        color = white > 1.001 ? encodeSRGBFastHdr(color) : encodeSRGBFast(color);
    outTex[dtid.xy] = float4(color, centerAlpha);
}
