#include "gt7_tonemapping.hlsli"
#include "srgb.hlsli"
Texture2D<float4> scene : register(t0, space2);
Texture2D<float> exposure : register(t1, space2);
Texture2D<float4> bloom : register(t2, space2);
SamplerState sceneSampler : register(s0, space2);
SamplerState exposureSampler : register(s1, space2);
SamplerState bloomSampler : register(s2, space2);
cbuffer Settings : register(b0, space3)
{
    float4 settings;
    float4 fuseFlags; // x: applyExposure, y: applyBloom, z: darkStage (0 day/sunset, 1 night), w: unused
}
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 color = scene.Load(int3(int2(position.xy), 0));
    float3 linearColor = settings.w != 0 ? decodeSRGBFastHdr(color.rgb) : max(color.rgb, 0);
    if (fuseFlags.x > 0.5) linearColor *= exposure.Load(int3(0, 0, 0));
    if (fuseFlags.y > 0.5) linearColor += bloom.SampleLevel(bloomSampler, uv, 0).rgb * .11;

    // Calibrate legacy Xbox SDR linear light into GT7's photographic dynamic range:
    // 1. Let GT7's official filmic curve handle contrast and highlight rolloff directly without
    //    a redundant pre-tonemap S-curve or highlight boost that clips bright midday tracks.
    // 2. Apply a smooth, multiplicative deep-shadow toe guard (zero at pure black, 1.0 in mids/highs)
    //    so GT7's toe (toe_strength=1.28) does not crush dark night surfaces to pure black.
    // 3. Restrained perceptual vibrance keeps painted cars and foliage rich without neon clipping.
    linearColor = max(linearColor, 0.0);
    float luma = dot(linearColor, float3(0.2126, 0.7152, 0.0722));
    if (luma > 1e-5)
    {
        float darkStage = saturate(fuseFlags.z);
        float toeMask = (1.0 - smoothstep(0.0, 0.14, luma)) * smoothstep(0.0004, 0.0035, luma);
        float shadowLift = 1.0 + lerp(0.0, 0.68, darkStage) * toeMask;
        // Clean photographic contrast expansion around 18% middle grey on daylight/sunset tracks
        // to ground flat legacy Xbox shadows and give sunlit highlights crisp GT7 dynamic range.
        float dayContrast = lerp(1.06, 1.0, darkStage);
        float dayCurve = (darkStage >= 0.999) ? 1.0 : clamp(exp2((dayContrast - 1.0) * log2(max(luma, 0.008) / 0.18)), 0.94, 1.14);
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

    float inputWhite = settings.x != 0 ? settings.z / 100.0 : 2.5;
    float3 mapped = gran_turismo_7(linearColor * inputWhite, settings.y, settings.x != 0);
    // SDL expects linear Rec.709 relative to OS SDR white, rather than GT7's 100-nit units.
    color.rgb = settings.x != 0 ? min(max(gt7_to_rec709(mapped), 0) * 100.0 / settings.z, settings.y / settings.z) : saturate(mapped);
    if (settings.w != 0 && fuseFlags.w < 0.5)
        color.rgb = settings.x != 0 ? encodeSRGBFastHdr(color.rgb) : encodeSRGBFast(color.rgb);
    return color;
}
