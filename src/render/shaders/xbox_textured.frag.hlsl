#include "xbox_gaussian.hlsli"
#include "srgb.hlsli"
#ifdef XBOX_REFLECTIONS_BASELINE
#define XBOX_REFLECTIONS
#endif
#if defined(XBOX_MASKED_REFLECTIONS) || defined(XBOX_DETAIL_REFLECTIONS)
#define XBOX_REFLECTIONS
#define XBOX_REFLECTION_MASK
#endif
#if defined(XBOX_TRACK_TEXTURED) || defined(XBOX_TRACK_DIFFUSE)
#define XBOX_TRACK_LIGHTING
#endif
#if defined(XBOX_TRACK_LIGHTING) || defined(XBOX_REFLECTION_TABLE)
#include "xbox_lighting.hlsli"
#endif
#ifdef XBOX_TRACK_DIFFUSE
#define XBOX_DIFFUSE
#endif
#ifdef XBOX_TRIPLE_CUBE
TextureCube<float4> cube3 : register(t2, space2);
SamplerState sampler3 : register(s2, space2);
#endif
#if defined(XBOX_CUBE_PAIR) || defined(XBOX_SINGLE_CUBE) || defined(XBOX_TRIPLE_CUBE)
TextureCube<float4> cube1 : register(t0, space2);
TextureCube<float4> cube2 : register(t1, space2);
SamplerState sampler1 : register(s0, space2);
SamplerState sampler2 : register(s1, space2);
#elif defined(XBOX_PROJECTOR_ONLY)
Texture3D<float> projectorVolume : register(t0, space2);
#else
Texture2D<float4> source : register(t0, space2);
SamplerState textureSampler : register(s0, space2);
#endif
#ifdef XBOX_TEXTURE_TABLE
Texture2D<float4> table1 : register(t1, space2);
Texture2D<float4> table2 : register(t2, space2);
Texture2D<float4> table3 : register(t3, space2);
Texture2D<float4> table4 : register(t4, space2);
Texture2D<float4> table5 : register(t5, space2);
Texture2D<float4> table6 : register(t6, space2);
Texture2D<float4> table7 : register(t7, space2);
Texture2D<float4> table8 : register(t8, space2);
Texture2D<float4> table9 : register(t9, space2);
Texture2D<float4> table10 : register(t10, space2);
Texture2D<float4> table11 : register(t11, space2);
Texture2D<float4> table12 : register(t12, space2);
Texture2D<float4> table13 : register(t13, space2);
Texture2D<float4> table14 : register(t14, space2);
SamplerState state1 : register(s1, space2);
SamplerState state2 : register(s2, space2);
SamplerState state3 : register(s3, space2);
SamplerState state4 : register(s4, space2);
SamplerState state5 : register(s5, space2);
SamplerState state6 : register(s6, space2);
SamplerState state7 : register(s7, space2);
SamplerState state8 : register(s8, space2);
SamplerState state9 : register(s9, space2);
SamplerState state10 : register(s10, space2);
SamplerState state11 : register(s11, space2);
SamplerState state12 : register(s12, space2);
SamplerState state13 : register(s13, space2);
SamplerState state14 : register(s14, space2);
#endif
#ifdef XBOX_TEXTURED_THREE_CUBES
TextureCube<float4> cube2 : register(t2, space2);
TextureCube<float4> cube3 : register(t3, space2);
SamplerState sampler2 : register(s2, space2);
SamplerState sampler3 : register(s3, space2);
#endif
#if defined(XBOX_SINGLE_REFLECTION) || defined(XBOX_TEXTURED_THREE_CUBES)
TextureCube<float4> cube1 : register(t1, space2);
SamplerState sampler1 : register(s1, space2);
#endif
#ifdef XBOX_PLANAR_PAIR
Texture2D<float4> highlightMap : register(t1, space2);
SamplerState highlightSampler : register(s1, space2);
#endif
#if defined(XBOX_PLANAR_REFLECTIONS) || defined(XBOX_TEXTURED_THREE_PLANAR)
Texture2D<float4> remap1 : register(t1, space2);
Texture2D<float4> remap2 : register(t2, space2);
SamplerState sampler1 : register(s1, space2);
SamplerState sampler2 : register(s2, space2);
#endif
#ifdef XBOX_TEXTURED_THREE_PLANAR
Texture2D<float4> remap3 : register(t3, space2);
SamplerState sampler3 : register(s3, space2);
#endif
#ifdef XBOX_BLENDED_BASE_CUBE
TextureCube<float4> reflectedCube : register(t2, space2);
SamplerState reflectedSampler : register(s2, space2);
#endif
#if defined(XBOX_TEXTURE_MIX) || defined(XBOX_BLENDED_BASE_CUBE)
Texture2D<float4> detailTexture : register(t1, space2);
SamplerState detailSampler : register(s1, space2);
#endif
#ifdef XBOX_DUAL_PROJECTOR_DETAIL
#define XBOX_DUAL_PROJECTOR
#define XBOX_PROJECTOR_DETAIL
#endif
#ifdef XBOX_DUAL_PROJECTOR
#define XBOX_PROJECTOR
Texture3D<float> secondProjector : register(t2, space2);
#endif
#ifdef XBOX_PROJECTOR_DETAIL
#ifndef XBOX_PROJECTOR
#define XBOX_PROJECTOR
#endif
#ifdef XBOX_DUAL_PROJECTOR
Texture2D<float4> detailTexture : register(t3, space2);
SamplerState detailSampler : register(s3, space2);
#else
Texture2D<float4> detailTexture : register(t2, space2);
SamplerState detailSampler : register(s2, space2);
#endif
#endif
#ifdef XBOX_PROJECTOR
Texture3D<float> projectorVolume : register(t1, space2);
#endif
#if defined(XBOX_PROJECTOR) || defined(XBOX_PROJECTOR_ONLY)
#include "projector_volume.hlsli"
#endif
#ifdef XBOX_FOUR_TAP
Texture2D<float4> tap1 : register(t1, space2);
Texture2D<float4> tap2 : register(t2, space2);
Texture2D<float4> tap3 : register(t3, space2);
SamplerState sampler1 : register(s1, space2);
SamplerState sampler2 : register(s2, space2);
SamplerState sampler3 : register(s3, space2);
#endif
#ifdef XBOX_REFLECTIONS
#ifdef XBOX_REFLECTION_MASK
Texture2D<float4> reflectionMask : register(t1, space2);
SamplerState maskSampler : register(s1, space2);
TextureCube<float4> cube1 : register(t2, space2);
TextureCube<float4> cube2 : register(t3, space2);
SamplerState sampler1 : register(s2, space2);
SamplerState sampler2 : register(s3, space2);
#else
TextureCube<float4> cube1 : register(t1, space2);
TextureCube<float4> cube2 : register(t2, space2);
SamplerState sampler1 : register(s1, space2);
SamplerState sampler2 : register(s2, space2);
#endif
#endif
#ifdef XBOX_TEXTURE_TABLE
#ifndef XBOX_TRACK_LIGHTING
#include "xbox_draw_table.hlsli"
ByteAddressBuffer drawTable : register(t16, space2);
static DrawTableEntry dt;
#endif
#define alphaTest dt.alphaTest
#define dotFactor dt.dotFactor
#define fogColor dt.fogColor
#elif defined(XBOX_REFLECTION_TABLE)
#define alphaTest dt.alphaTest
#define dotFactor dt.dotFactor
#define fogColor dt.fogColor
#define opaqueTaps dt2.model[1]
#define reflectionBlend dt2.model[2]
#define cubeRadianceScale dt2.model[3]
#else
cbuffer Combiner : register(b0, space3)
{
    float4 alphaTest;
    float4 dotFactor, positiveColor, negativeColor, mixFactor;
    float4 fogColor;
    float4 tapWeight1;
    float4 opaqueTaps;
    float4 reflectionBlend;
    float4 cubeRadianceScale;
};
#endif

// SDL cube samplers cross face edges. Keep all taps inside the selected
// Xbox face and apply the missing black-border contributions explicitly.
float4 sampleCubeFace(TextureCube<float4> image, SamplerState state, float3 direction, float size)
{
    if (size == 0) return image.Sample(state, direction);
    float3 magnitude = abs(direction);
    int axis = magnitude.z >= max(magnitude.x, magnitude.y) ? 2 : magnitude.y >= magnitude.x ? 1 : 0;
    float3 face = direction / magnitude[axis];
    float3 weight = saturate((1 - abs(face)) * (.5 * size) + .5);
    weight[axis] = 1;
    float limit = 1 - 1 / size;
    float3 inside = clamp(face, -limit, limit);
    inside[axis] = face[axis];
    return image.SampleLevel(state, inside, 0) * weight.x * weight.y * weight.z;
}

float4 samplePlanar(Texture2D<float4> image, SamplerState state, float2 uv, float border)
{
    if (border == 0) return image.Sample(state, uv);
    uint width, height;
    image.GetDimensions(width, height);
    float2 weight = saturate(min(uv, 1 - uv) * float2(width, height) + .5);
    return image.SampleLevel(state, saturate(uv), 0) * weight.x * weight.y;
}

// Preserve radiance at color-combiner outputs on FP16 surfaces. Alpha,
// interpolation factors and signed intermediate registers retain Xbox limits.
#ifdef XBOX_TEXTURE_TABLE
float3 colorRange(float3 rgb) { return (dt.drawMeta.w & 0x200u) != 0u ? max(rgb, 0) : saturate(rgb); }
#else
float3 colorRange(float3 rgb) { return cubeRadianceScale.w != 0 ? max(rgb, 0) : saturate(rgb); }
#endif
float4 colorRange(float4 rgba) { return float4(colorRange(rgba.rgb), saturate(rgba.a)); }

float3 applyReflection(float3 base, float3 reflection, float interpolate)
{
    return interpolate != 0 ? lerp(base, reflection, dotFactor.a) : colorRange(base + reflection);
}

#ifdef XBOX_TEXTURE_TABLE
float4 sampleTableSlot(uint s, float2 uv)
{
    switch (s)
    {
    case 1: return table1.Sample(state1, uv);
    case 2: return table2.Sample(state2, uv);
    case 3: return table3.Sample(state3, uv);
    case 4: return table4.Sample(state4, uv);
    case 5: return table5.Sample(state5, uv);
    case 6: return table6.Sample(state6, uv);
    case 7: return table7.Sample(state7, uv);
    case 8: return table8.Sample(state8, uv);
    case 9: return table9.Sample(state9, uv);
    case 10: return table10.Sample(state10, uv);
    case 11: return table11.Sample(state11, uv);
    case 12: return table12.Sample(state12, uv);
    case 13: return table13.Sample(state13, uv);
    case 14: return table14.Sample(state14, uv);
    default: return source.Sample(textureSampler, uv);
    }
}
#endif

float4 shade(float4 position, float4 color, float3 uvq, float3 env1, float3 env2,
             float4 secondaryColor, float3 maskUV, float fogFactor, float3 cubeScale,
             float3 eyePos, float3 eyeNormal, uint textureSlot = 0)
{
#if defined(XBOX_TRACK_LIGHTING) || defined(XBOX_REFLECTION_TABLE)
    gPbrSpecOut = 0;
    gSsrSurfaceOut = 0;
    gHasHdNormal = false;
    gHasHdOrm = false;
#endif
#if defined(XBOX_TRACK_LIGHTING) && !defined(XBOX_TEXTURE_TABLE)
    if ((lightingOptions.x & 8u) != 0u && (lightingOptions.x & 32u) == 0u)
    {
        lightSurfaceEye(eyePos, eyeNormal, color, secondaryColor, color, secondaryColor);
    }
#endif
#ifdef XBOX_DIFFUSE
    float4 result = colorRange(color);
    if (alphaTest.w == 5) result *= result;
    if (alphaTest.w == 12)
    {
        float radius = length(uvq.xy - .5);
        float coverage = saturate((.5 - radius) / max(length(float2(ddx(radius), ddy(radius))), 1e-6) + .5);
        if (coverage == 0) discard;
        result.a *= coverage;
    }
#elif defined(XBOX_PLANAR_PAIR)
    bool hasDiffuseMap = alphaTest.w == 3 || alphaTest.w == 17 || reflectionBlend.z == 3;
    float4 first = samplePlanar(source, textureSampler, hasDiffuseMap ? uvq.xy / uvq.z : env1.xy / env1.z, opaqueTaps.x);
    float4 base = hasDiffuseMap ? colorRange(color * first) : float4(lerp(color.rgb, first.rgb, dotFactor.a), color.a);
    if (alphaTest.w == 13) base = float4(colorRange(color.rgb + first.rgb), color.a);
    float2 highlightUV = hasDiffuseMap ? env1.xy / env1.z : env2.xy / env2.z;
    float3 highlight = samplePlanar(highlightMap, highlightSampler, highlightUV, opaqueTaps.y).rgb;
    float alpha = alphaTest.w == 4 ? base.a * secondaryColor.a : base.a;
    float4 result = alphaTest.w == 17 ? colorRange(float4(lerp(color.rgb, highlight, dotFactor.a), color.a) * first) :
        colorRange(float4(applyReflection(base.rgb, highlight, reflectionBlend.x), alpha));
    if (alphaTest.w == 25) result *= color;
#elif defined(XBOX_PLANAR_REFLECTIONS)
    float4 first = samplePlanar(source, textureSampler, uvq.xy / uvq.z, opaqueTaps.x);
    float4 result;
    if (reflectionBlend.z == 7)
    {
        float4 second = remap1.Sample(sampler1, maskUV.xy / maskUV.z);
        float3 refl = samplePlanar(remap2, sampler2, env1.xy / env1.z, opaqueTaps.z).rgb;
        result = colorRange(color * lerp(first, second, dotFactor.a));
        result.rgb = colorRange(lerp(result.rgb, refl, dotFactor.a));
    }
    else
    {
        float3 reflection1 = samplePlanar(remap1, sampler1, env1.xy / env1.z, opaqueTaps.y).rgb;
        float4 reflection2Tap = samplePlanar(remap2, sampler2, env2.xy / env2.z, opaqueTaps.z);
        float3 reflection2 = reflection2Tap.rgb;
        if (alphaTest.w == 14)
            result = colorRange(float4(colorRange(lerp(color.rgb, reflection1, dotFactor.a) + reflection2), color.a) * first);
        else if (alphaTest.w == 6 || alphaTest.w == 10)
        {
            float3 mixed = lerp(color.rgb, reflection1, dotFactor.a);
            result = float4(colorRange(mixed * first.rgb + reflection2),
                            color.a * first.a * (alphaTest.w == 10 ? secondaryColor.a : 1));
        }
        else if (alphaTest.w == 25 || alphaTest.w == 36)
        {
            float4 base2 = alphaTest.w == 36 ? colorRange(color * first) : first;
            result = float4(colorRange(lerp(base2.rgb, reflection1, dotFactor.a) + reflection2), base2.a) * colorRange(color);
        }
        else if (reflectionBlend.z == 6)
        {
            float3 painted = colorRange(colorRange(first.rgb + reflection1) * color.rgb);
            result = float4(lerp(painted, reflection2, dotFactor.a), saturate(first.a * color.a));
        }
        else if (alphaTest.w == 0 || alphaTest.w == 4)
        {
            float weight = saturate(first.r * dotFactor.a + dotFactor.b);
            float3 base = lerp(color.rgb, reflection1, weight);
            float alpha = color.a * (alphaTest.w == 4 ? saturate(secondaryColor.a + reflection2Tap.a) : 1);
            result = colorRange(float4(base + reflection2, alpha));
        }
        else
        {
            float4 material = colorRange(color * first);
            if (reflectionBlend.z == 5)
                material = first;
            else if (reflectionBlend.z == 4)
                material = colorRange(color * color);
            else if (reflectionBlend.z >= 2)
                material = float4(colorRange(color.rgb + first.rgb - (reflectionBlend.z == 2 ? .5 : 0)), color.a);
            else if (reflectionBlend.z == 1)
                material = float4(lerp(color.rgb, first.rgb, dotFactor.a), color.a);
            if (reflectionBlend.w != 0) material = colorRange(material * color);
            float3 base = applyReflection(material.rgb, reflection1, reflectionBlend.x);
            result = colorRange(float4(applyReflection(base, reflection2, reflectionBlend.y), material.a));
        }
    }
#elif defined(XBOX_FOUR_TAP)
    float4 t0 = source.Sample(textureSampler, uvq.xy / uvq.z);
    float4 t1 = tap1.Sample(sampler1, env1.xy / env1.z);
    float4 t2 = tap2.Sample(sampler2, env2.xy / env2.z);
    float4 t3 = tap3.Sample(sampler3, maskUV.xy / maskUV.z);
    if (opaqueTaps.x != 0) t0.a = 1;
    if (opaqueTaps.y != 0) t1.a = 1;
    if (opaqueTaps.z != 0) t2.a = 1;
    if (opaqueTaps.w != 0) t3.a = 1;
    float4 r0 = clamp(2 * (dotFactor * t0 + tapWeight1 * t1), -1, 1);
    float4 r1 = clamp(2 * (positiveColor * t2 + negativeColor * t3), -1, 1);
    float4 result = saturate((r0 + r1) * 0.5);
#elif defined(XBOX_PROJECTOR) || defined(XBOX_PROJECTOR_ONLY)
    float beam = reflectionBlend.z != 0 ? projectorSample(env1) : 0;
    float4 result = float4(colorRange(color.rgb + beam), color.a);
#ifdef XBOX_DUAL_PROJECTOR
    if (reflectionBlend.z != 0) result.rgb = colorRange(result.rgb + projectorSample(secondProjector, env2));
#endif
#ifndef XBOX_PROJECTOR_ONLY
    result *= source.Sample(textureSampler, uvq.xy / uvq.z);
#endif
#ifdef XBOX_PROJECTOR_DETAIL
    float3 detailUV = reflectionBlend.w != 0 ? maskUV : env2;
    if (reflectionBlend.y != 0) result *= detailTexture.Sample(detailSampler, detailUV.xy / detailUV.z);
#endif
#elif defined(XBOX_TEXTURE_MIX)
    float4 base = source.Sample(textureSampler, uvq.xy / uvq.z);
    float4 detail = detailTexture.Sample(detailSampler, env1.xy / env1.z);
    float4 result = colorRange(base * color);
    if (alphaTest.w == 16 || alphaTest.w == 22)
        result.rgb = colorRange(2 * base.rgb * color.rgb);
    if (alphaTest.w == 34)
    {
        base = xboxGaussian(source, textureSampler, uvq.xy / uvq.z, tapWeight1.xy);
        result = float4(colorRange(base.rgb + detail.rgb), dotFactor.a);
    }
    else if (alphaTest.w == 31 || alphaTest.w == 32)
    {
        base = xboxGaussian(source, textureSampler, uvq.xy / uvq.z, tapWeight1.xy);
        detail = xboxGaussian(detailTexture, detailSampler, env1.xy / env1.z, tapWeight1.xy);
        float difference = dot(base.rgb - detail.rgb, positiveColor.rgb);
        if (alphaTest.w == 31) result = saturate(difference * mixFactor + negativeColor);
        else
        {
            float4 amplified = clamp(2 * clamp(4 * difference, -1, 1) * mixFactor, -1, 1);
            result = saturate(dot(amplified.rgb, amplified.rgb)).xxxx;
        }
    }
    else if (alphaTest.w == 18 || alphaTest.w == 16)
    {
        result *= detail;
        if (reflectionBlend.w != 0) result *= colorRange(color);
    }
    else if (alphaTest.w == 8 || alphaTest.w == 22)
        result.rgb = lerp(result.rgb, detail.rgb, detail.a);
    else if (alphaTest.w == 24)
        result = lerp(base, detail, dotFactor.a);
    else
        result = colorRange(lerp(alphaTest.w == 20 ? result : base, detail, dotFactor.a) * color);
#elif defined(XBOX_SINGLE_REFLECTION)
    float4 texel = source.Sample(textureSampler, uvq.xy / uvq.z);
    float4 result = reflectionBlend.z != 0 ? float4(lerp(color.rgb, texel.rgb, dotFactor.a), color.a) : colorRange(color * texel);
    if (alphaTest.w == 13) result = float4(colorRange(color.rgb + texel.rgb), color.a);
    float3 reflection = (sampleCubeFace(cube1, sampler1, env1, opaqueTaps.y).rgb * cubeScale);
    if (alphaTest.w == 17)
        result = colorRange(float4(lerp(color.rgb, reflection, dotFactor.a), color.a) * texel);
    else
        result.rgb = applyReflection(result.rgb, reflection, reflectionBlend.x);
#elif defined(XBOX_TEXTURED_THREE_CUBES) || defined(XBOX_TEXTURED_THREE_PLANAR)
    float4 texel = samplePlanar(source, textureSampler, uvq.xy / uvq.z, opaqueTaps.x);
    float4 result;
#ifdef XBOX_TEXTURED_THREE_PLANAR
    if (reflectionBlend.w == 2)
    {
        float weight = saturate(remap1.Sample(sampler1, maskUV.xy / maskUV.z).r * dotFactor.a + dotFactor.b);
        float4 material = colorRange(color * texel);
        float3 reflected = samplePlanar(remap2, sampler2, env1.xy / env1.z, opaqueTaps.z).rgb;
        float4 highlight = samplePlanar(remap3, sampler3, env2.xy / env2.z, opaqueTaps.w);
        float alpha = material.a * (alphaTest.w == 4 ? saturate(secondaryColor.a + highlight.a) : 1);
        result = colorRange(float4(lerp(material.rgb, reflected, weight) + highlight.rgb, alpha));
    }
    else if (reflectionBlend.w != 0)
    {
        float4 detail = remap1.Sample(sampler1, maskUV.xy / maskUV.z);
        float4 material = colorRange(colorRange(color * texel) * detail);
        float3 reflected = samplePlanar(remap2, sampler2, env1.xy / env1.z, opaqueTaps.z).rgb;
        float3 highlight = samplePlanar(remap3, sampler3, env2.xy / env2.z, opaqueTaps.w).rgb;
        result = float4(colorRange(colorRange(lerp(material.rgb, reflected, dotFactor.a) + highlight) + secondaryColor.rgb), material.a);
    }
    else
#endif
    {
#ifdef XBOX_TEXTURED_THREE_PLANAR
        float3 first = samplePlanar(remap1, sampler1, env1.xy / env1.z, opaqueTaps.y).rgb;
        float3 second = samplePlanar(remap2, sampler2, env2.xy / env2.z, opaqueTaps.z).rgb;
        float3 third = samplePlanar(remap3, sampler3, maskUV.xy / maskUV.z, opaqueTaps.w).rgb;
#else
        float3 first = sampleCubeFace(cube1, sampler1, env1, opaqueTaps.y).rgb * cubeScale;
        float3 second = sampleCubeFace(cube2, sampler2, env2, opaqueTaps.z).rgb * cubeScale;
        float3 third = sampleCubeFace(cube3, sampler3, maskUV, opaqueTaps.w).rgb * cubeScale;
#endif
        float4 material = reflectionBlend.z == 2 ? texel : reflectionBlend.z == 1 ? float4(colorRange(color.rgb + texel.rgb), color.a) : colorRange(color * texel);
        float3 base = reflectionBlend.z == 3 ? colorRange(lerp(color.rgb, first, dotFactor.a) * texel.rgb)
                                             : applyReflection(material.rgb, first, reflectionBlend.x);
        base = applyReflection(base, second, reflectionBlend.y);
        result = float4(colorRange(base + third), material.a);
    }
#elif defined(XBOX_SINGLE_CUBE)
    float3 reflection = (sampleCubeFace(cube1, sampler1, env1, opaqueTaps.x).rgb * cubeScale);
    float4 result = float4(alphaTest.w == 13 ? colorRange(color.rgb + reflection) : lerp(color.rgb, reflection, dotFactor.a), color.a);
#elif defined(XBOX_CUBE_PAIR) || defined(XBOX_TRIPLE_CUBE)
    float3 first = (sampleCubeFace(cube1, sampler1, env1, opaqueTaps.x).rgb * cubeScale);
    float3 base = alphaTest.w == 13 ? colorRange(color.rgb + first) : lerp(color.rgb, first, dotFactor.a);
    float alpha = reflectionBlend.w != 0 ? color.a * secondaryColor.a : color.a;
    float4 result = colorRange(float4(applyReflection(base, (sampleCubeFace(cube2, sampler2, env2, opaqueTaps.y).rgb * cubeScale), reflectionBlend.x), alpha));
    if (alphaTest.w == 25) result *= color;
#ifdef XBOX_TRIPLE_CUBE
    result.rgb = applyReflection(result.rgb, (sampleCubeFace(cube3, sampler3, maskUV, opaqueTaps.z).rgb * cubeScale), reflectionBlend.y);
#endif
#elif defined(XBOX_BLENDED_BASE_CUBE)
    float4 first = source.Sample(textureSampler, uvq.xy / uvq.z);
    float4 second = detailTexture.Sample(detailSampler, maskUV.xy / maskUV.z);
    float4 result = colorRange(color * lerp(first, second, dotFactor.a));
    result.rgb = colorRange(lerp(result.rgb, sampleCubeFace(reflectedCube, reflectedSampler, env1, opaqueTaps.z).rgb * cubeScale, dotFactor.a));
#elif defined(XBOX_DETAIL_REFLECTIONS)
    float4 base = colorRange(color * source.Sample(textureSampler, uvq.xy / uvq.z));
    base = colorRange(base * reflectionMask.Sample(maskSampler, maskUV.xy / maskUV.z));
    float3 reflected = lerp(base.rgb, sampleCubeFace(cube1, sampler1, env1, opaqueTaps.z).rgb * cubeScale, dotFactor.a);
    float4 result = float4(colorRange(reflected + sampleCubeFace(cube2, sampler2, env2, opaqueTaps.w).rgb * cubeScale), base.a);
    result.rgb = colorRange(result.rgb + secondaryColor.rgb);
#elif defined(XBOX_REFLECTIONS)
    float2 reflUv = uvq.xy / uvq.z;
    float4 texel = source.Sample(textureSampler, reflUv);
#ifdef XBOX_REFLECTION_TABLE
    gHasHdNormal = false;
    gHasHdOrm = false;
    if ((dt.drawMeta.x & (1u << 16)) != 0u)
    {
        gHdNormalXY = hdNormalTex.Sample(hdNormalSampler, reflUv).xy * 2.0 - 1.0;
        gHdUv = reflUv;
        gHasHdNormal = true;
    }
    if ((dt.drawMeta.x & (1u << 17)) != 0u)
    {
        gHdOrm = hdOrmTex.Sample(hdOrmSampler, reflUv).rgb;
        gHasHdOrm = true;
    }
    if ((lightingOptions.x & 8u) != 0u && (lightingOptions.x & 32u) == 0u)
    {
        lightSurfaceEye(eyePos, eyeNormal, color, secondaryColor, color, secondaryColor);
    }
#endif
    bool textured = alphaTest.w == 3;
    float weight = textured ? dotFactor.a : saturate(texel.r * dotFactor.a + dotFactor.b);
    float4 material = textured ? colorRange(color * texel) : color;
    if (reflectionBlend.z == 5)
        material = texel;
    else if (reflectionBlend.z == 4)
        material = colorRange(color * color);
    else if (reflectionBlend.z >= 2)
        material = float4(colorRange(color.rgb + texel.rgb - (reflectionBlend.z == 2 ? .5 : 0)), color.a);
    else if (reflectionBlend.z == 1)
        material = float4(lerp(color.rgb, texel.rgb, dotFactor.a), color.a);
    if (textured && reflectionBlend.w != 0) material = colorRange(material * color);
#ifdef XBOX_REFLECTION_MASK
    weight = saturate(reflectionMask.Sample(maskSampler, maskUV.xy / maskUV.z).r * dotFactor.a + dotFactor.b);
    material = colorRange(color * texel);
#endif
#ifdef XBOX_REFLECTION_TABLE
    // Evaluate reflection vectors per-pixel from the smooth interpolated eyeNormal (perturbed by HD normal map
    // when bound) so curved car bodywork and textured grilles/wheels/emblems reflect accurately per pixel.
    if ((lightingOptions.x & (32u | 8u)) != 0u && (dt.drawMeta.w & 15u) == 3u && dot(eyeNormal, eyeNormal) > 1e-6)
    {
        float3 vPx = unitVector(-eyePos);
        float3 nPx = smoothShadingNormal(eyePos, eyeNormal, vPx);
        if (gHasHdNormal)
            nPx = applyHdNormalMap(nPx, eyePos, vPx, gHdUv, gHdNormalXY, 1.0);
        // Keep both entries live. Swapping dt with dt2 makes DXC drop the
        // first matrix loads and sample one cube direction across every car.
        uint4 ro = dt2.arrayEnabled;
        float3 dirPx = reflect(ro.z != 0u ? float3(0, 0, 1) : -vPx, nPx);
        float4 reflPx = float4(dirPx, 1.0);
        env1 = float3(dot(reflPx, dt.texmat1[0]), dot(reflPx, dt.texmat1[1]), dot(reflPx, dt.texmat1[2]));
        env2 = float3(dot(reflPx, dt2.bias), dot(reflPx, dt2.composite[0]), dot(reflPx, dt2.composite[1]));
        if (ro.w == 3u || ro.w >= 6u)
        {
            env1.z = dot(reflPx, dt2.sizeScale);
            env2.z = dot(reflPx, dt2.composite[2]);
        }
    }
#endif
#ifdef XBOX_REFLECTION_MASK
    float4 firstCube = sampleCubeFace(cube1, sampler1, env1, opaqueTaps.z);
    float4 secondCube = sampleCubeFace(cube2, sampler2, env2, opaqueTaps.w);
#else
    float4 firstCube = sampleCubeFace(cube1, sampler1, env1, opaqueTaps.y);
    float4 secondCube = sampleCubeFace(cube2, sampler2, env2, opaqueTaps.z);
#endif
    firstCube.rgb *= cubeScale;
    secondCube.rgb *= cubeScale;
    float4 result;
#ifdef XBOX_REFLECTION_TABLE
    uint reflVariant = (dt.drawMeta.w >> 12u) & 7u;
    if (reflVariant == 1u || reflVariant == 3u)
        secondCube = float4(0, 0, 0, 0);
    if ((lightingOptions.x & 32u) != 0u)
    {
#ifdef XBOX_REFLECTION_MASK
        bool hasTexAlbedo = true;
        float authoredStrength = saturate(max((dotFactor.a + dotFactor.b) * 2.0, 0.35));
        float envMask = saturate(reflectionMask.Sample(maskSampler, maskUV.xy / maskUV.z).r) * authoredStrength;
#else
        bool blendTexAfterLit = (reflVariant == 0u) && (reflectionBlend.z == 1 || reflectionBlend.z == 2 || reflectionBlend.z == 3);
        bool hasTexAlbedo;
        float envMask;
        if (reflVariant == 1u || reflVariant == 2u)
        {
            hasTexAlbedo = false;
            bool additiveVar = (alphaTest.w == 13) || (reflVariant == 2u && reflectionBlend.x == 0);
            envMask = additiveVar ? 1.0 : saturate(max(dotFactor.a * 2.1, 0.45));
        }
        else if (reflVariant == 3u)
        {
            hasTexAlbedo = (reflectionBlend.z == 0 && alphaTest.w != 13);
            bool additiveVar = (alphaTest.w != 17 && reflectionBlend.x == 0);
            envMask = additiveVar ? 1.0 : saturate(max(dotFactor.a * 2.0, 0.40));
        }
        else
        {
            hasTexAlbedo = !blendTexAfterLit &&
                           (alphaTest.w == 3 || alphaTest.w == 6 || alphaTest.w == 10 || alphaTest.w == 14 ||
                            alphaTest.w == 25 || alphaTest.w == 36 || reflectionBlend.z == 5 || reflectionBlend.z == 6);
            bool additiveCube = (alphaTest.w == 3 && (reflectionBlend.x == 0 || reflectionBlend.y == 0)) ||
                                alphaTest.w == 14 || alphaTest.w == 25 || alphaTest.w == 36;
            envMask = additiveCube
                ? 1.0
                : hasTexAlbedo ? saturate(max((dotFactor.a + dotFactor.b) * 1.9, 0.35))
                               : saturate(max((dotFactor.a + dotFactor.b) * 2.1, 0.40));
            // Combiners 6/10/14 multiply cubemap reflection by texel.rgb; mask non-glass dark cutouts.
            if ((alphaTest.w == 6 || alphaTest.w == 10 || alphaTest.w == 14) && (lightingOptions.x & 256u) == 0u)
            {
                float texMaskLuma = dot(texel.rgb, float3(0.2126, 0.7152, 0.0722));
                envMask *= lerp(0.15, 1.0, smoothstep(0.02, 0.20, texMaskLuma));
            }
        }
#endif
        float litAlpha = 1;
        float3 pbrLin = pbrShadeLit(eyePos, eyeNormal, color, secondaryColor, texel.rgb, hasTexAlbedo,
                                    firstCube.rgb, secondCube.rgb, true, envMask, fogColor.rgb, litAlpha);
#ifndef XBOX_REFLECTION_MASK
        if (reflVariant == 0u)
        {
            if (reflectionBlend.z == 1)
                pbrLin = lerp(pbrLin, decodeSRGBFast(texel.rgb), dotFactor.a);
            else if (reflectionBlend.z == 2 || reflectionBlend.z == 3)
                pbrLin = max(pbrLin + decodeSRGBFast(saturate(texel.rgb - (reflectionBlend.z == 2 ? 0.5 : 0.0))), 0);
        }
        else if (reflVariant == 3u)
        {
            if (reflectionBlend.z != 0)
                pbrLin = lerp(pbrLin, decodeSRGBFast(texel.rgb), dotFactor.a);
            else if (alphaTest.w == 13)
                pbrLin = max(pbrLin + decodeSRGBFast(texel.rgb), 0);
        }
#endif
        float outA = hasTexAlbedo ? ((reflVariant == 0u && reflectionBlend.z == 5) ? texel.a : saturate(litAlpha * texel.a)) : litAlpha;
        if (reflVariant == 0u)
        {
            if (alphaTest.w == 4) outA *= saturate(secondaryColor.a + secondCube.a);
            else if (alphaTest.w == 10) outA *= secondaryColor.a;
        }
        else if (reflVariant == 2u && reflectionBlend.w != 0)
        {
            outA *= secondaryColor.a;
        }
        result = float4(colorRange(encodeSRGBFastHdr(pbrLin)), saturate(outA));
    }
    else
#endif
    {
#ifdef XBOX_REFLECTION_TABLE
        if (reflVariant == 1u)
        {
            result = float4(alphaTest.w == 13 ? colorRange(color.rgb + firstCube.rgb) : lerp(color.rgb, firstCube.rgb, dotFactor.a), color.a);
        }
        else if (reflVariant == 2u)
        {
            float3 baseVar = alphaTest.w == 13 ? colorRange(color.rgb + firstCube.rgb) : lerp(color.rgb, firstCube.rgb, dotFactor.a);
            float alphaVar = reflectionBlend.w != 0 ? color.a * secondaryColor.a : color.a;
            result = colorRange(float4(applyReflection(baseVar, secondCube.rgb, reflectionBlend.x), alphaVar));
            if (alphaTest.w == 25) result *= color;
        }
        else if (reflVariant == 3u)
        {
            result = reflectionBlend.z != 0 ? float4(lerp(color.rgb, texel.rgb, dotFactor.a), color.a) : colorRange(color * texel);
            if (alphaTest.w == 13) result = float4(colorRange(color.rgb + texel.rgb), color.a);
            if (alphaTest.w == 17)
                result = colorRange(float4(lerp(color.rgb, firstCube.rgb, dotFactor.a), color.a) * texel);
            else
                result.rgb = applyReflection(result.rgb, firstCube.rgb, reflectionBlend.x);
        }
        else
#endif
        {
        float3 base = lerp(material.rgb, firstCube.rgb, weight);
        float4 highlight = clamp(secondaryColor + secondCube, -1, 1);
        if (cubeRadianceScale.w != 0) highlight.rgb = max(secondaryColor.rgb + secondCube.rgb, -1);
        result = colorRange(float4(base + highlight.rgb, material.a * (alphaTest.w == 4 ? highlight.a : 1)));
        if (textured)
        {
            base = applyReflection(material.rgb, firstCube.rgb, reflectionBlend.x);
            result.rgb = colorRange(applyReflection(base, secondCube.rgb, reflectionBlend.y) + secondaryColor.rgb);
        }
        if (reflectionBlend.z == 6)
        {
            float3 painted = colorRange(colorRange(texel.rgb + firstCube.rgb) * color.rgb);
            result = float4(colorRange(lerp(painted, secondCube.rgb, dotFactor.a) + secondaryColor.rgb), saturate(texel.a * color.a));
        }
        if (alphaTest.w == 14)
        {
            float3 reflected = colorRange(lerp(color.rgb, firstCube.rgb, dotFactor.a)
                                        + secondCube.rgb);
            result = colorRange(float4(reflected, color.a) * texel);
            result.rgb = colorRange(result.rgb + secondaryColor.rgb);
        }
        if (alphaTest.w == 6 || alphaTest.w == 10)
        {
            float3 mixed = lerp(color.rgb, firstCube.rgb, dotFactor.a);
            result = colorRange(float4(mixed * texel.rgb + highlight.rgb, color.a * texel.a * (alphaTest.w == 10 ? secondaryColor.a : 1)));
        }
        if (alphaTest.w == 25 || alphaTest.w == 36)
        {
            float4 base2 = alphaTest.w == 36 ? colorRange(texel * color) : texel;
            result = float4(colorRange(lerp(base2.rgb, firstCube.rgb, dotFactor.a) + secondCube.rgb), base2.a) * colorRange(color);
        }
        }
#ifdef XBOX_REFLECTION_TABLE
        float3 V_unlit = unitVector(-eyePos);
        float3 N_unlit = smoothShadingNormal(eyePos, eyeNormal, V_unlit);
        if (gHasHdNormal)
            N_unlit = applyHdNormalMap(N_unlit, eyePos, V_unlit, gHdUv, gHdNormalXY, 1.0);
        float cubeWeight = textured ? saturate(max(reflectionBlend.x, reflectionBlend.y)) : saturate(max(weight, dotFactor.a));
        if (alphaTest.w == 14 || alphaTest.w == 6 || alphaTest.w == 10 || alphaTest.w == 25 || alphaTest.w == 36 || reflectionBlend.z == 6)
            cubeWeight = saturate(dotFactor.a + 0.15);
        float unlitSsrScale = 1.0;
#ifdef XBOX_STAGE_IBL_BOUND
        StageIblData unlitReflIbl = loadStageIbl(stageIbl);
        if (stageIblValid(unlitReflIbl) && stageIblIsCourse(unlitReflIbl) && stageIblIsNight(unlitReflIbl))
            unlitSsrScale = 0.28;
#endif
        float3 envApprox = decodeSRGB(max(firstCube.rgb, 0)) * cubeWeight + decodeSRGB(max(secondCube.rgb, 0)) * 0.5;
        gPbrSpecOut = float4(envApprox * unlitSsrScale, 0.10);
        gSsrSurfaceOut = float4(encodeOctNormal(N_unlit), saturate(cubeWeight * unlitSsrScale), 0.10);
#endif
    }
#else
#ifdef XBOX_TEXTURE_TABLE
    float4 result;
    float3 pbrTexRgb = 1;
#ifdef XBOX_TRACK_LIGHTING
    gHasHdNormal = false;
    gHasHdOrm = false;
#endif
    const uint drawMode = dt.drawMeta.w & 15u;
    if (drawMode == 1u)
    {
#ifdef XBOX_TRACK_LIGHTING
        if ((lightingOptions.x & 8u) != 0u && (lightingOptions.x & 32u) == 0u)
        {
            lightSurfaceEye(eyePos, eyeNormal, color, secondaryColor, color, secondaryColor);
        }
#endif
        result = colorRange(color);
        if (alphaTest.w == 5) result *= result;
#ifndef XBOX_OPAQUE_EARLY_Z
        if (alphaTest.w == 12)
        {
            float radius = length(uvq.xy - .5);
            float coverage = saturate((.5 - radius) / max(length(float2(ddx(radius), ddy(radius))), 1e-6) + .5);
            if (coverage == 0) discard;
            result.a *= coverage;
        }
#endif
#ifdef XBOX_TRACK_LIGHTING
        if ((lightingOptions.x & 32u) != 0u)
        {
            float litAlpha = 1;
            float3 pbrLin = pbrShadeLit(eyePos, eyeNormal, color, secondaryColor, 1, false, 0, 0, false, 1, fogColor.rgb, litAlpha);
            result = float4(colorRange(encodeSRGBFastHdr(pbrLin)), litAlpha);
        }
#endif
    }
    else if (drawMode == 2u)
    {
        float2 uv = uvq.xy / uvq.z;
        float4 base = sampleTableSlot(textureSlot & 15u, uv);
        float4 detail = sampleTableSlot((textureSlot >> 4) & 15u, env1.xy / env1.z);
#ifdef XBOX_TRACK_LIGHTING
        if ((textureSlot & (1u << 16)) != 0u)
        {
            gHdNormalXY = sampleTableSlot((textureSlot >> 8) & 15u, uv).xy * 2.0 - 1.0;
            gHdUv = uv;
            gHasHdNormal = true;
        }
        if ((textureSlot & (1u << 17)) != 0u)
        {
            gHdOrm = sampleTableSlot((textureSlot >> 12) & 15u, uv).rgb;
            gHasHdOrm = true;
        }
        if ((lightingOptions.x & 8u) != 0u && (lightingOptions.x & 32u) == 0u)
        {
            lightSurfaceEye(eyePos, eyeNormal, color, secondaryColor, color, secondaryColor);
        }
#endif
        pbrTexRgb = base.rgb;
        result = colorRange(base * color);
        if (alphaTest.w == 16 || alphaTest.w == 22)
            result.rgb = colorRange(2 * base.rgb * color.rgb);
        if (alphaTest.w == 18 || alphaTest.w == 16)
        {
            result *= detail;
            if ((dt.drawMeta.w & 0x100u) != 0u) result *= colorRange(color);
            pbrTexRgb = base.rgb * detail.rgb;
        }
        else if (alphaTest.w == 8 || alphaTest.w == 22)
        {
            result.rgb = lerp(result.rgb, detail.rgb, detail.a);
            pbrTexRgb = lerp(base.rgb, detail.rgb, detail.a);
        }
        else if (alphaTest.w == 24)
        {
            result = lerp(base, detail, dotFactor.a);
            pbrTexRgb = result.rgb;
        }
        else
        {
            result = colorRange(lerp(alphaTest.w == 20 ? result : base, detail, dotFactor.a) * color);
            pbrTexRgb = lerp(base.rgb, detail.rgb, dotFactor.a);
        }
#ifdef XBOX_TRACK_LIGHTING
        if ((lightingOptions.x & 32u) != 0u)
        {
            float litAlpha = 1;
            bool unlitDetailBlend = (alphaTest.w == 8 || alphaTest.w == 22);
            float3 shadeTex = unlitDetailBlend ? base.rgb : pbrTexRgb;
            float3 pbrLin = pbrShadeLit(eyePos, eyeNormal, color, secondaryColor, shadeTex, true, 0, 0, false, 1, fogColor.rgb, litAlpha);
            if (alphaTest.w == 16 || alphaTest.w == 22)
                pbrLin *= 2.0;
            if (unlitDetailBlend)
                pbrLin = lerp(pbrLin, decodeSRGBFast(detail.rgb), detail.a);
            result.rgb = colorRange(encodeSRGBFastHdr(pbrLin));
            result.a = saturate(litAlpha * base.a * ((alphaTest.w == 18 || alphaTest.w == 16) ? detail.a : 1));
        }
        else if ((lightingOptions.x & 128u) != 0u)
        {
            result.rgb = colorRange(encodeSRGBFastHdr(pbrShadeUnlit(eyePos, eyeNormal, result.rgb, pbrTexRgb, fogColor.rgb)));
        }
#endif
    }
    else
    {
        float2 uv = uvq.xy / uvq.z;
        float4 texel = sampleTableSlot(textureSlot & 15u, uv);
#ifdef XBOX_TRACK_LIGHTING
        if ((textureSlot & (1u << 16)) != 0u)
        {
            gHdNormalXY = sampleTableSlot((textureSlot >> 8) & 15u, uv).xy * 2.0 - 1.0;
            gHdUv = uv;
            gHasHdNormal = true;
        }
        if ((textureSlot & (1u << 17)) != 0u)
        {
            gHdOrm = sampleTableSlot((textureSlot >> 12) & 15u, uv).rgb;
            gHasHdOrm = true;
        }
        if ((lightingOptions.x & 8u) != 0u && (lightingOptions.x & 32u) == 0u)
        {
            lightSurfaceEye(eyePos, eyeNormal, color, secondaryColor, color, secondaryColor);
        }
#endif
        if (alphaTest.z != 0) texel.a = 1;
        pbrTexRgb = texel.rgb;
#ifdef XBOX_TRACK_LIGHTING
        if ((lightingOptions.x & 32u) != 0u)
        {
            float litAlpha = 1;
            bool texAppliedAfterLit = (alphaTest.w == 13 || alphaTest.w == 23);
            float3 pbrLin = pbrShadeLit(eyePos, eyeNormal, color, secondaryColor, texel.rgb, !texAppliedAfterLit, 0, 0, false, 1, fogColor.rgb, litAlpha);
            if (alphaTest.w == 16)
                pbrLin *= 2.0;
            else if (alphaTest.w == 13)
                pbrLin += decodeSRGBFast(texel.rgb);
            else if (alphaTest.w == 23)
                pbrLin = lerp(pbrLin, decodeSRGBFast(texel.rgb), dotFactor.a);
            float outA = saturate(litAlpha * texel.a);
            if (alphaTest.w == 19) outA *= dotFactor.a;
            if (alphaTest.w == 21) outA = texel.a;
            if (alphaTest.w == 13 || alphaTest.w == 23 || alphaTest.w == 1) outA = litAlpha;
            result = float4(colorRange(encodeSRGBFastHdr(pbrLin)), saturate(outA));
        }
        else
#endif
        {
            result = colorRange(color * texel);
            if (alphaTest.w == 26) result = colorRange(result * color);
            if (alphaTest.w == 19) result.a *= dotFactor.a;
            if (alphaTest.w == 21) result = texel;
            if (alphaTest.w == 13) result = float4(colorRange(color.rgb + texel.rgb), color.a);
            if (alphaTest.w == 23) result = float4(lerp(color.rgb, texel.rgb, dotFactor.a), color.a);
            if (alphaTest.w == 16) result.rgb = colorRange(2 * color.rgb * texel.rgb);
            if (alphaTest.w == 11) result.rgb = texel.rgb; // T0 RGB, T0.a * V0.a.
            if (alphaTest.w == 1) result = colorRange(float4(texel.rgb, color.a));
#ifdef XBOX_TRACK_LIGHTING
            if ((lightingOptions.x & 128u) != 0u)
                result.rgb = colorRange(encodeSRGBFastHdr(pbrShadeUnlit(eyePos, eyeNormal, result.rgb, pbrTexRgb, fogColor.rgb)));
#endif
        }
    }
#else
    float2 uv = uvq.xy / uvq.z;
    float4 texel = (alphaTest.w == 15 || alphaTest.w == 27 || alphaTest.w == 29) ? xboxGaussian(source, textureSampler, uv, tapWeight1.xy) :
                                      source.Sample(textureSampler, uv);
    if (alphaTest.z != 0) texel.a = 1;
    float4 result = colorRange(color * texel);
    if (alphaTest.w >= 27 && alphaTest.w <= 30)
    {
        bool high = dot(texel.rgb, dotFactor.rgb) + positiveColor.a >= 1;
        if (alphaTest.w <= 28) result = high ? 1 - texel : texel;
        else result = high ? mixFactor : negativeColor;
    }
    if (alphaTest.w == 26) result = colorRange(result * color);
    if (alphaTest.w == 33)
    {
        if (reflectionBlend.x != 0 && texel.a == 0) discard;
        float luminance = saturate(dot(texel.rgb, dotFactor.rgb));
        float3 above = saturate(texel.rgb - mixFactor.rgb);
        float excess = saturate(above.r + above.g + above.b);
        result = excess + luminance >= mixFactor.a ? texel : negativeColor;
    }
    if (alphaTest.w == 19) result.a *= dotFactor.a;
    if (alphaTest.w == 21) result = texel;
    if (alphaTest.w == 13) result = float4(colorRange(color.rgb + texel.rgb), color.a);
    if (alphaTest.w == 23) result = float4(lerp(color.rgb, texel.rgb, dotFactor.a), color.a);
    if (alphaTest.w == 16) result.rgb = colorRange(2 * color.rgb * texel.rgb);
    if (alphaTest.w == 11) result.rgb = texel.rgb; // T0 RGB, T0.a * V0.a.
    if (alphaTest.w == 1) result = colorRange(float4(texel.rgb, color.a));
    if (alphaTest.w == 2 || alphaTest.w == 15)
    {
        // Stage 0 replicates its dot product into R0 RGB and alpha. Stages
        // 1 and 2 blend the per-stage factors, then stage 3 applies vertex alpha.
        float weight = saturate(dot(texel.rgb, dotFactor.rgb));
        float4 ramp = lerp(negativeColor, positiveColor, weight);
        result = colorRange(lerp(texel, ramp, mixFactor));
        result.a *= saturate(color.a);
    }
#endif
#endif
#ifndef XBOX_REFLECTIONS
#ifdef XBOX_TRACK_LIGHTING
    if (alphaTest.w != 7 && (lightingOptions.x & 32u) == 0u) result.rgb = colorRange(result.rgb + secondaryColor.rgb);
#else
    if (alphaTest.w != 7) result.rgb = colorRange(result.rgb + secondaryColor.rgb);
#endif
#endif
    float a = result.a, ref = alphaTest.x;
    float3 effectiveFog = fogColor.rgb;
    float effectiveFogFactor = fogFactor;
#ifdef XBOX_STAGE_IBL_BOUND
    // Enhanced atmospheric fog: harmonize distant fog with live sky-horizon IBL, gently clear
    // legacy Xbox foreground grey haze while keeping seamless far-horizon blend, and add Mie sun glow.
    // Preserves exact original fogColor.rgb and fogFactor whenever upgrades are off or fogFactor == 1.
    if (fogFactor < 0.999 && dot(eyePos, eyePos) > 1e-4)
    {
        StageIblData fogIbl = getStageIblCached();
        if (stageIblValid(fogIbl) && stageIblEnhancedAtmosphere(fogIbl))
        {
            float3 fogLin = decodeSRGBFast(fogColor.rgb);
            float3 horizonLin = lerp(fogIbl.skyHorizon, fogIbl.skyZenith, 0.28);
            bool nightFog = stageIblIsNight(fogIbl);
            if (!nightFog)
                effectiveFogFactor = pow(saturate(fogFactor), 0.52);
            // Distant horizon fog naturally picks up cool Rayleigh sky-scatter toward the horizon.
            float3 rayleighHorizon = nightFog ? horizonLin : lerp(horizonLin, horizonLin * float3(0.76, 0.94, 1.22), 0.55 * fogIbl.sunStrength);
            float atmoBlend = (nightFog ? 0.18 : 0.72) * fogIbl.liveValid;
            float3 atmoLin = lerp(fogLin, rayleighHorizon, atmoBlend);
            if (fogIbl.sunStrength > 0.03 && dot(fogIbl.sunEyeDir, fogIbl.sunEyeDir) > 0.25)
            {
                float3 viewRay = normalize(eyePos);
                float3 sunDir = normalize(fogIbl.sunEyeDir);
                float sDot = saturate(dot(viewRay, sunDir));
                float sDot2 = sDot * sDot;
                float sunGlow = sDot2 * sDot2 * sDot;
                atmoLin += fogIbl.sunDiffuseLin * (sunGlow * fogIbl.sunStrength * 0.22);
            }
            effectiveFog = colorRange(encodeSRGBFastHdr(atmoLin));
        }
    }
#endif
    result.rgb = lerp(effectiveFog, result.rgb, effectiveFogFactor);
#if defined(XBOX_TRACK_LIGHTING) || defined(XBOX_REFLECTION_TABLE)
    // Ensure EVERY 3D surface writes a smooth per-pixel normal to ssrSurface (even without a normal map
    // or PBR) so GTAO, CORTAO, SSGI, RTGI, and SSR backface validation always see true per-pixel normals.
    if (gSsrSurfaceOut.a == 0.0 && dot(eyePos, eyePos) > 1e-4 && (lightingOptions.x & 4096u) == 0u)
    {
        float3 vFb = unitVector(-eyePos);
        bool hasVn = dot(eyeNormal, eyeNormal) > 1e-6;
        float3 nFb = smoothShadingNormal(eyePos, eyeNormal, vFb);
        if (gHasHdNormal)
            nFb = applyHdNormalMap(nFb, eyePos, vFb, gHdUv, gHdNormalXY, 1.0);
        if (dot(nFb, nFb) > 0.001)
            gSsrSurfaceOut = float4(encodeOctNormal(nFb), 0.0, (hasVn || gHasHdNormal) ? 0.90 : -0.90);
    }
    gPbrSpecOut.rgb *= fogFactor;
    gSsrSurfaceOut.b *= fogFactor;
#endif
#ifndef XBOX_OPAQUE_EARLY_Z
    switch (int(alphaTest.y))
    {
    case 1: discard;
    case 2: if (a >= ref) discard; break;
    case 3: if (a != ref) discard; break;
    case 4: if (a > ref) discard; break;
    case 5: if (a <= ref) discard; break;
    case 6: if (a == ref) discard; break;
    case 7: if (a < ref) discard; break;
    }
#endif
    return fogColor.w != 0 ? float4(1, 0, 0, 0) : result;
}

float4 computeVelocity(float4 currUVClip, float3 prevUVClip, float3 eyePos)
{
    if (currUVClip.w <= 0.0 || prevUVClip.z <= 0.1 || currUVClip.z <= 1e-6)
        return float4(0, 0, 0, 0);
    float2 currUV = currUVClip.xy / currUVClip.z;
    float2 prevUV = prevUVClip.xy / prevUVClip.z;
    // currUVClip.z and prevUVClip.z carry Xbox NV2A's scaled clip W (~5700x eye Z).
    // Convert previous depth to exact positive eye-space metres so AO, SSGI, and SSR
    // temporal reprojection match linear depth from ao_geometry / ssr_prepare 1:1.
    float prevEyeZ = abs(eyePos.z) > 1e-4
        ? abs(eyePos.z) * (prevUVClip.z / currUVClip.z)
        : prevUVClip.z;
    return float4(currUV - prevUV, prevEyeZ, currUVClip.w);
}

#ifdef XBOX_REFLECTIONS_BASELINE
struct ReflectionOutput
{
    float4 color : SV_Target0;
    float4 baseline : SV_Target1;
    float4 velocity : SV_Target2;
};
ReflectionOutput main(float4 position : SV_Position, float4 color : COLOR0, float3 uvq : TEXCOORD0,
            float3 env1 : TEXCOORD1, float3 env2 : TEXCOORD2, float4 secondaryColor : COLOR1,
            float3 maskUV : TEXCOORD3, float fogFactor : TEXCOORD4,
            float3 eyePos : TEXCOORD6, float3 eyeNormal : TEXCOORD7,
            float4 currUVClip : TEXCOORD8, float3 prevUVClip : TEXCOORD9)
{
    ReflectionOutput output;
    output.color = shade(position, color, uvq, env1, env2, secondaryColor, maskUV, fogFactor, 1, eyePos, eyeNormal);
    float3 base = shade(position, color, uvq, env1, env2, secondaryColor, maskUV, fogFactor, 0, eyePos, eyeNormal).rgb;
    output.baseline = float4(decodeSRGB(output.color.rgb) - decodeSRGB(base), position.z);
    output.velocity = computeVelocity(currUVClip, prevUVClip, eyePos);
    return output;
}
#elif defined(XBOX_PBR_SPEC_OUT)
struct PbrSpecOutput
{
    float4 color : SV_Target0;
    float4 velocity : SV_Target1;
    float4 spec : SV_Target2;
    float4 ssrSurface : SV_Target3;
};
#ifdef XBOX_OPAQUE_EARLY_Z
[earlydepthstencil]
#endif
PbrSpecOutput main(float4 position : SV_Position, float4 color : COLOR0, float3 uvq : TEXCOORD0,
            float3 env1 : TEXCOORD1, float3 env2 : TEXCOORD2, float4 secondaryColor : COLOR1,
            float3 maskUV : TEXCOORD3, float fogFactor : TEXCOORD4
#if defined(XBOX_TEXTURE_TABLE) || defined(XBOX_REFLECTION_TABLE)
            , nointerpolation uint drawIndex : TEXCOORD5
#endif
            , float3 eyePos : TEXCOORD6, float3 eyeNormal : TEXCOORD7
            , float4 currUVClip : TEXCOORD8, float3 prevUVClip : TEXCOORD9
#if (defined(XBOX_TEXTURE_TABLE) || defined(XBOX_REFLECTION_TABLE)) && !defined(XBOX_OPAQUE_EARLY_Z)
            , bool isFrontFace : SV_IsFrontFace
#endif
            )
{
#ifdef XBOX_TEXTURE_TABLE
#ifndef XBOX_OPAQUE_EARLY_Z
    uint cullOp = loadDrawTableCullOp(drawTable, drawIndex);
    if ((cullOp == 1u && !isFrontFace) || (cullOp == 2u && isFrontFace)) discard;
#endif
#ifdef XBOX_TRACK_LIGHTING
    dt = loadDrawTableFragLit(drawTable, drawIndex);
#else
    dt = loadDrawTableFragBase(drawTable, drawIndex);
#endif
#elif defined(XBOX_REFLECTION_TABLE)
#ifndef XBOX_OPAQUE_EARLY_Z
    uint cullOp = loadDrawTableCullOp(drawTable, drawIndex);
    if ((cullOp == 1u && !isFrontFace) || (cullOp == 2u && isFrontFace)) discard;
#endif
    dt = loadDrawTableFragLit(drawTable, drawIndex);
    dt2 = loadDrawTableReflFragExtra(drawTable, drawIndex + 1);
#endif
    PbrSpecOutput output;
    output.color = shade(position, color, uvq, env1, env2, secondaryColor, maskUV, fogFactor,
#ifdef XBOX_TEXTURE_TABLE
                 1, eyePos, eyeNormal, dt.drawMeta.x
#else
                 cubeRadianceScale.rgb, eyePos, eyeNormal
#endif
                 );
#if defined(XBOX_TRACK_LIGHTING) || defined(XBOX_REFLECTION_TABLE)
    // Alpha-blended SRCALPHA draws (e.g. translucent showroom floor, car glass) only contribute
    // alpha * envRefl to sceneColor while pbrSpec/ssrSurface MRTs have blending disabled.
    // Weight both auxiliary MRTs by blend alpha so SSR neither over-subtracts baseline IBL
    // nor over-reflects on top of underlying surfaces.
    float specAlpha = ((lightingOptions.x & 4096u) != 0u) ? saturate(output.color.a) : 1.0;
    output.spec = fogColor.w != 0 ? float4(0, 0, 0, 0) : float4(gPbrSpecOut.rgb * specAlpha, gPbrSpecOut.a);
    output.velocity = computeVelocity(currUVClip, prevUVClip, eyePos);
    output.ssrSurface = fogColor.w != 0 ? float4(0, 0, 0, 0) : float4(gSsrSurfaceOut.rg, gSsrSurfaceOut.b * specAlpha, gSsrSurfaceOut.a);
#else
    output.spec = float4(0, 0, 0, 0);
    output.velocity = computeVelocity(currUVClip, prevUVClip, eyePos);
    output.ssrSurface = float4(0, 0, 0, 0);
    if (fogColor.w == 0 && dot(eyePos, eyePos) > 1e-4 && dot(eyeNormal, eyeNormal) > 1e-6)
    {
        float3 nFb = normalize(eyeNormal);
        float3 vFb = normalize(-eyePos);
        if (dot(nFb, vFb) < 0.02) nFb = normalize(nFb + (0.02 - dot(nFb, vFb)) * vFb);
        float invL1 = 1.0 / max(abs(nFb.x) + abs(nFb.y) + abs(nFb.z), 1e-6);
        float2 oct = nFb.xy * invL1;
        if (nFb.z < 0.0)
            oct = (1.0 - abs(oct.yx)) * float2(oct.x >= 0.0 ? 1.0 : -1.0, oct.y >= 0.0 ? 1.0 : -1.0);
        output.ssrSurface = float4(oct, 0.0, 0.90);
    }
#endif
    return output;
}
#elif defined(XBOX_VELOCITY_OUT)
struct ColorVelocityOutput
{
    float4 color : SV_Target0;
    float4 velocity : SV_Target1;
};
#ifdef XBOX_OPAQUE_EARLY_Z
[earlydepthstencil]
#endif
ColorVelocityOutput main(float4 position : SV_Position, float4 color : COLOR0, float3 uvq : TEXCOORD0,
            float3 env1 : TEXCOORD1, float3 env2 : TEXCOORD2, float4 secondaryColor : COLOR1,
            float3 maskUV : TEXCOORD3, float fogFactor : TEXCOORD4
#if defined(XBOX_TEXTURE_TABLE) || defined(XBOX_REFLECTION_TABLE)
            , nointerpolation uint drawIndex : TEXCOORD5
#endif
            , float3 eyePos : TEXCOORD6, float3 eyeNormal : TEXCOORD7
            , float4 currUVClip : TEXCOORD8, float3 prevUVClip : TEXCOORD9
#if (defined(XBOX_TEXTURE_TABLE) || defined(XBOX_REFLECTION_TABLE)) && !defined(XBOX_OPAQUE_EARLY_Z)
            , bool isFrontFace : SV_IsFrontFace
#endif
            )
{
#ifdef XBOX_TEXTURE_TABLE
#ifndef XBOX_OPAQUE_EARLY_Z
    uint cullOp = loadDrawTableCullOp(drawTable, drawIndex);
    if ((cullOp == 1u && !isFrontFace) || (cullOp == 2u && isFrontFace)) discard;
#endif
#ifdef XBOX_TRACK_LIGHTING
    dt = loadDrawTableFragLit(drawTable, drawIndex);
#else
    dt = loadDrawTableFragBase(drawTable, drawIndex);
#endif
#elif defined(XBOX_REFLECTION_TABLE)
#ifndef XBOX_OPAQUE_EARLY_Z
    uint cullOp = loadDrawTableCullOp(drawTable, drawIndex);
    if ((cullOp == 1u && !isFrontFace) || (cullOp == 2u && isFrontFace)) discard;
#endif
    dt = loadDrawTableFragLit(drawTable, drawIndex);
    dt2 = loadDrawTableReflFragExtra(drawTable, drawIndex + 1);
#endif
    ColorVelocityOutput output;
    output.color = shade(position, color, uvq, env1, env2, secondaryColor, maskUV, fogFactor,
#ifdef XBOX_TEXTURE_TABLE
                 1, eyePos, eyeNormal, dt.drawMeta.x
#else
                 cubeRadianceScale.rgb, eyePos, eyeNormal
#endif
                 );
    output.velocity = computeVelocity(currUVClip, prevUVClip, eyePos);
    return output;
}
#else
#ifdef XBOX_OPAQUE_EARLY_Z
[earlydepthstencil]
#endif
float4 main(float4 position : SV_Position, float4 color : COLOR0, float3 uvq : TEXCOORD0,
            float3 env1 : TEXCOORD1, float3 env2 : TEXCOORD2, float4 secondaryColor : COLOR1,
            float3 maskUV : TEXCOORD3, float fogFactor : TEXCOORD4
#if defined(XBOX_TEXTURE_TABLE) || defined(XBOX_REFLECTION_TABLE)
            , nointerpolation uint drawIndex : TEXCOORD5
#endif
            , float3 eyePos : TEXCOORD6, float3 eyeNormal : TEXCOORD7
            , float4 currUVClip : TEXCOORD8, float3 prevUVClip : TEXCOORD9
#if (defined(XBOX_TEXTURE_TABLE) || defined(XBOX_REFLECTION_TABLE)) && !defined(XBOX_OPAQUE_EARLY_Z)
            , bool isFrontFace : SV_IsFrontFace
#endif
            ) : SV_Target0
{
#ifdef XBOX_TEXTURE_TABLE
#ifndef XBOX_OPAQUE_EARLY_Z
    uint cullOp = loadDrawTableCullOp(drawTable, drawIndex);
    if ((cullOp == 1u && !isFrontFace) || (cullOp == 2u && isFrontFace)) discard;
#endif
#ifdef XBOX_TRACK_LIGHTING
    dt = loadDrawTableFragLit(drawTable, drawIndex);
#else
    dt = loadDrawTableFragBase(drawTable, drawIndex);
#endif
#elif defined(XBOX_REFLECTION_TABLE)
#ifndef XBOX_OPAQUE_EARLY_Z
    uint cullOp = loadDrawTableCullOp(drawTable, drawIndex);
    if ((cullOp == 1u && !isFrontFace) || (cullOp == 2u && isFrontFace)) discard;
#endif
    dt = loadDrawTableFragLit(drawTable, drawIndex);
    dt2 = loadDrawTableReflFragExtra(drawTable, drawIndex + 1);
#endif
    return shade(position, color, uvq, env1, env2, secondaryColor, maskUV, fogFactor,
#ifdef XBOX_TEXTURE_TABLE
                 1, eyePos, eyeNormal, dt.drawMeta.x
#else
                 cubeRadianceScale.rgb, eyePos, eyeNormal
#endif
                 );
}
#endif
