Texture2D<float4> sceneColor : register(t0, space2);
Texture2D<float4> scattering : register(t1, space2);
Texture2D<float> sceneDepth : register(t2, space2);
SamplerState colorSampler : register(s0, space2);
SamplerState scatteringSampler : register(s1, space2);
SamplerState depthSampler : register(s2, space2);
#ifdef XBOX_SHAFTS
ByteAddressBuffer stageIbl : register(t3, space2);
#include "srgb.hlsli"
#include "xbox_shafts.hlsli"
#include "xbox_stage_ibl.hlsli"
#else
cbuffer Settings : register(b0, space3)
{
    float4 eye, cameraRight, cameraUp, cameraForward, projection, jitter;
    float4 lightRight, lightUp, lightForward;
    float4 origins[3], ranges[3];
    float4 dimensions, radiance;
};
#endif

#include "srgb.hlsli"
float3 decode(float3 x) { return decodeSRGBFast(x); }
float3 encode(float3 x) { return encodeSRGBFast(x); }

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int2 pixel = int2(position.xy);
#ifdef XBOX_SHAFTS
    float4 color = sceneColor.SampleLevel(colorSampler, uv, 0);
#else
    float4 color = sceneColor.Load(int3(pixel, 0));
#endif
#ifdef XBOX_SHAFTS
    if (inShaftMirror(uv)) return color;
    float rawDepth = sceneDepth.SampleLevel(depthSampler, uv, 0);
    float maxRange = sunUp.w > 1.0 ? sunUp.w : shaftRange;
    float zLinear = shaftLinearDepth(rawDepth);
    float z = min(zLinear, maxRange);

    float2 resolvedScatter = 0;
    float4 gZ = scattering.GatherAlpha(scatteringSampler, uv);
    float zTol = max(0.5, z * 0.05);
    if (all(abs(gZ - z) <= zTol))
    {
        float4 tap = scattering.SampleLevel(scatteringSampler, uv, 0);
        resolvedScatter = max(tap.rb, 0);
    }
    else
    {
        uint w, h;
        scattering.GetDimensions(w, h);
        float2 coord = uv * float2(w, h);
        int2 center = int2(floor(coord));
        int2 maxCoord = int2(w, h) - 1;
        float invDepthDenomLog2 = (1.0 / max(0.35, z * 0.045)) * 1.44269504;
        const float spatialLog2 = 0.56 * 1.44269504;
        float2 scatter = 0;
        float weights = 0;
        // 3x3 depth-aware joint bilateral upsample on silhouette/depth discontinuities.
        [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            int2 p = clamp(center + int2(x, y), 0, maxCoord);
            float4 tap = scattering.Load(int3(p, 0));
            float2 offset = (float2(p) + 0.5) - coord;
            float weight = exp2(-(dot(offset, offset) * spatialLog2 + abs(tap.a - z) * invDepthDenomLog2));
            scatter += max(tap.rb, 0) * weight;
            weights += weight;
        }
        resolvedScatter = weights > 1e-5 ? max(scatter / weights, 0) : 0;
    }
    if (resolvedScatter.x + resolvedScatter.y <= 1e-5) return color;

    bool isClearedSky = rawDepth <= 0.0 || rawDepth >= 1.0 || zLinear >= shaftSkyDepth * 0.5;
    float farPlane = sunRadiance.w > maxRange ? sunRadiance.w : 1600.0;
    // Keep full aerial perspective on all distant course terrain (cliffs, trees, grandstands)
    // beyond maxRange, fading smoothly only near the far clip / skybox dome radius so no
    // sharp cutoff line can ever appear across the horizon.
    float farSkyStart = max(maxRange * 1.5, farPlane * 0.72);
    float farSkyEnd = max(farSkyStart + 120.0, farPlane * 0.94);
    float skyMask = isClearedSky ? 1.0 : smoothstep(farSkyStart, farSkyEnd, zLinear);
    uint flags = uint(viewSign.w + 0.5);
    bool hdr = (flags & 4u) != 0u;

    StageIblData ibl = loadStageIbl(stageIbl);
    bool isNight = stageIblIsNight(ibl) || ((flags & 8u) != 0u);
    float sunStrength = stageIblValid(ibl) ? ibl.sunStrength : saturate(sunWorldDir.w);
    float sunElev = saturate(sunViewDir.w);
    float3 sunLin = stageIblValid(ibl) ? ibl.sunDiffuseLin : max(sunRadiance.rgb, 0);

    // Distance factor toward the horizon (0 in foreground/midground, 1 in far distance).
    float farFrac = smoothstep(70.0, 310.0, z);
    float lowSun = 1.0 - smoothstep(0.25, 0.72, sunElev);

    // 1) Sky-IBL Rayleigh aerial perspective: driven by the live sky horizon + zenith
    //    gradient, shifting naturally cooler/bluer with distance toward the horizon
    //    (Rayleigh lambda^-4 scattering) while inheriting the real stage sky color.
    float skyVert = saturate(1.0 - uv.y * 1.45);
    float zenithMix = saturate(skyVert * 0.35 + farFrac * 0.45);
    float3 iblSky = min(lerp(ibl.skyHorizon, ibl.skyZenith, zenithMix), 1.25);
    // Luminance-neutral Rayleigh wavelength tilt: stronger blue scatter at longer paths.
    const float3 rayleighSpectrum = float3(0.76, 0.94, 1.24);
    float rayleighShift = isNight
        ? (0.25 * farFrac)
        : (lerp(0.26, 0.52, farFrac) * lerp(0.55, 1.0, sunStrength));
    float3 aerialColor = lerp(iblSky, iblSky * rayleighSpectrum, rayleighShift);
    float aerialLuma = dot(aerialColor, float3(0.2126, 0.7152, 0.0722));
    if (aerialLuma > 0.55)
        aerialColor *= (0.55 + (aerialLuma - 0.55) * 0.35) / aerialLuma;

    // 2) Directional Mie sunbeams: combine the authoritative directional sun/moon light
    //    with the live sun-side sky IBL via luminance-matched color mixing (never multiplying
    //    warm chromas together, which artificially saturated daylight & sunset fog yellow).
    float3 skySunRef = min(ibl.liveValid > 0.05 ? lerp(ibl.skyHorizon, ibl.skySunDir, 0.55) : ibl.skyHorizon, 1.0);
    float sunLuma = max(dot(sunLin, float3(0.2126, 0.7152, 0.0722)), 1e-4);
    float skyRefLuma = max(dot(skySunRef, float3(0.2126, 0.7152, 0.0722)), 1e-4);
    float3 skyHueMatched = skySunRef * (sunLuma / skyRefLuma);
    float3 sunBeamBase = lerp(sunLin, skyHueMatched, 0.42 * ibl.liveValid);
    // Distant Mie beams mix gently with sky-lit aerial perspective over long paths.
    float3 aerialMatched = aerialLuma > 0.02 ? (aerialColor * (sunLuma / aerialLuma)) : sunBeamBase;
    sunBeamBase = lerp(sunBeamBase, aerialMatched, 0.22 * farFrac);

    float airmassBoost = isNight ? 1.0 : lerp(1.0, 1.55, lowSun);
    float skyMieBase = isNight ? 0.20 : lerp(0.30, 0.58, lowSun);
    float skyMieMask = lerp(1.0, skyMieBase, skyMask);
    float mieIntensity = (isNight ? 0.12 : (lerp(0.26, 0.48, sunStrength) * airmassBoost)) * skyMieMask;
    float3 mieColor = sunBeamBase * mieIntensity;

    // 3) Physically energy-conserving radiative transfer:
    //    L_out = L_scene * T + L_rayleigh_aerial + L_mie_shafts
    //    Near geometry stays crisp (T ~ 1); far scenery softly attenuates into cool sky-IBL
    //    aerial perspective while sky pixels keep T = 1 and receive only subtle sun glow.
    float aerialStrength = isNight ? 0.32 : lerp(0.65, 1.05, sunStrength);
    float aerialTau = (1.0 - skyMask) * (resolvedScatter.y * aerialStrength);
    float transmittance = exp(-aerialTau);
    float3 rayleighLight = aerialColor * (1.0 - transmittance);
    float3 mieLight = mieColor * resolvedScatter.x;

    // Soft luminance shoulder on directional Mie so sunlit shafts stay airy without clipping.
    float maxMieVeil = isNight ? 0.05 : lerp(0.20, 0.30, lowSun);
    float mieLuma = dot(mieLight, float3(0.2126, 0.7152, 0.0722));
    if (mieLuma > 1e-5)
        mieLight *= maxMieVeil / (maxMieVeil + mieLuma);

    // The pre-tonemap scene buffer is always sRGB-encoded (extended sRGB in R16G16B16A16F
    // when HDR is enabled), matching xbox_ao_apply, xbox_ssr_apply, and xbox_headlights_apply.
    float3 baseLin = decodeSRGBFastHdr(max(color.rgb, 0.0));
    float3 attenuatedBase = baseLin * transmittance;
    float basePeak = max(attenuatedBase.r, max(attenuatedBase.g, attenuatedBase.b));
    if (hdr)
    {
        mieLight *= 1.0 / (1.0 + basePeak * 0.45);
        color.rgb = encodeSRGBFastHdr(max(attenuatedBase + rayleighLight + mieLight, 0.0));
    }
    else
    {
        float3 totalAdd = rayleighLight + mieLight;
        float headroom = saturate(1.0 - basePeak);
        totalAdd *= lerp(0.30, 1.0, sqrt(headroom));
        float3 linearColor = attenuatedBase + totalAdd;
        float peak = max(linearColor.r, max(linearColor.g, linearColor.b));
        if (peak > 1.0)
        {
            float maxAdd = max(totalAdd.r, max(totalAdd.g, totalAdd.b));
            if (maxAdd > 1e-5)
            {
                float safeScale = saturate((1.0 - basePeak) / maxAdd);
                linearColor = attenuatedBase + totalAdd * safeScale;
            }
        }
        color.rgb = encodeSRGBFastHdr(saturate(linearColor));
    }
    return color;
#else
    float depth = sceneDepth.Load(int3(pixel, 0));
    float z = min(projection.z / max(1 - depth, 1e-7), dimensions.w);
    bool hdr = dimensions.z != 0;
    uint w, h;
    scattering.GetDimensions(w, h);
    float2 coord = (position.xy - .5) * .5;
    float3 light = 0;
    float weights = 0;
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
    {
        int2 p = clamp(int2(coord) + int2(x, y), 0, int2(w, h) - 1);
        float4 tap = scattering.Load(int3(p, 0));
        float2 offset = p + .5 - coord;
        float weight = exp(-dot(offset, offset) * .65 - abs(tap.a - z) / max(.08, z * .025));
        light += tap.rgb * weight;
        weights += weight;
    }
    light = weights > 1e-5 ? max(light / weights, 0) : 0;
    float3 linearColor = hdr ? max(color.rgb, 0) : decode(saturate(color.rgb));
    linearColor += light;
    color.rgb = hdr ? linearColor : encode(saturate(linearColor));
    return color;
#endif
}
