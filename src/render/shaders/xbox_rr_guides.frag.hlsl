// Noise-free material guides for DLSS Ray Reconstruction, at render resolution.
#include "srgb.hlsli"

Texture2D<float4> scene : register(t0, space2);      // rasterized scene before ray-traced light
Texture2D<float> sceneDepth : register(t1, space2);
Texture2D<float4> geometry : register(t2, space2);   // view normal, 1 - 1 / z
Texture2D<float4> pbrSpec : register(t3, space2);    // environment light, roughness
Texture2D<float4> ssrSurface : register(t4, space2); // octahedral normal, reflection weight, signed roughness
Texture2D<float4> rtRefl : register(t5, space2);     // reflected light, hit distance (0 = miss)
SamplerState sceneSampler : register(s0, space2);
SamplerState depthSampler : register(s1, space2);
SamplerState geometrySampler : register(s2, space2);
SamplerState specSampler : register(s3, space2);
SamplerState surfaceSampler : register(s4, space2);
SamplerState reflSampler : register(s5, space2);

cbuffer Settings : register(b0, space3)
{
    float4 clipZW;
    float4 focal;
    float4 viewSign;    // xyz = sign(m0, m5, m11), w = flags (1 = material buffers, 2 = hit distance)
    float4 viewUp;      // xyz = world up in view space, w = direct sun share
    float4 sunLight;    // xyz = view-space sun direction
    float4 invViewRow0;
    float4 invViewRow1;
    float4 invViewRow2;
};

struct Guides
{
    float4 diffuseAlbedo : SV_Target0;
    float4 specularAlbedo : SV_Target1;
    float4 normalRoughness : SV_Target2;
    float hitDistance : SV_Target3;
};

static const float skyDistance = 65504.0;

// Split-sum environment BRDF for a dielectric, matching the ray-traced hits.
float dielectricEnvironment(float roughness, float ndv)
{
    float4 r = roughness * float4(-1.0, -0.0275, -0.572, 0.022) + float4(1.0, 0.0425, 1.04, -0.04);
    float a004 = min(r.x * r.x, exp2(-9.28 * ndv)) * r.x + r.y;
    float2 env = float2(-1.04, 1.04) * a004 + r.zw;
    return saturate(0.04 * env.x + env.y);
}

Guides main(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    // NVIDIA's defaults for pixels without a surface.
    Guides result;
    result.diffuseAlbedo = float4(0.5, 0.5, 0.5, 1.0);
    result.specularAlbedo = float4(0.0, 0.0, 0.0, 1.0);
    result.normalRoughness = float4(0.0, 0.0, 0.0, 0.0);
    result.hitDistance = skyDistance;

    float d = sceneDepth.SampleLevel(depthSampler, uv, 0);
    float4 geom = geometry.SampleLevel(geometrySampler, uv, 0);
    if (d <= 0.0 || d >= 1.0 || geom.w >= 0.999999 || dot(geom.xyz, geom.xyz) < 0.5)
        return result;

    float z = abs((clipZW.z - d * clipZW.w) / (d * clipZW.y - clipZW.x));
    float3 viewPos = float3((uv * float2(2.0, -2.0) + float2(-1.0, 1.0) - focal.zw) * z / focal.xy, z);
    float3 V = normalize(-viewPos);
    float3 N = normalize(geom.xyz);
    if (dot(N, V) < 0.0) N = -N;

    uint flags = uint(viewSign.w + 0.5);
    bool hasMaterial = (flags & 1u) != 0u;
    float4 spec = hasMaterial ? pbrSpec.SampleLevel(specSampler, uv, 0) : float4(0.0, 0.0, 0.0, 0.0);
    float4 surface = hasMaterial ? ssrSurface.SampleLevel(surfaceSampler, uv, 0) : float4(0.0, 0.0, 0.0, 0.0);
    float roughness = abs(surface.a) > 0.001 ? abs(surface.a) : 0.9;

    // The game has no albedo buffer. Divide its rasterized diffuse light by
    // the same irradiance estimate the bounce light composite uses.
    float3 lit = decodeSRGBFastHdr(max(scene.SampleLevel(sceneSampler, uv, 0).rgb, 0.0));
    float3 diffuse = max(lit - min(max(spec.rgb, 0.0), lit), 0.0);
    float3 up = dot(viewUp.xyz, viewUp.xyz) > 0.25 ? normalize(viewUp.xyz) : float3(0.0, 1.0, 0.0);
    float irradiance = lerp(0.32, 0.78, saturate(dot(N, up) * 0.5 + 0.5));
    if (viewUp.w > 0.01 && dot(sunLight.xyz, sunLight.xyz) > 0.25)
        irradiance += saturate(viewUp.w) * saturate(dot(N, normalize(sunLight.xyz))) * 0.55;
    result.diffuseAlbedo.rgb = clamp(diffuse / max(irradiance, 0.26), 0.0, 0.9);

    // Reflections are composited with this exact weight, so it is their albedo.
    float specular = max(saturate(surface.b), dielectricEnvironment(roughness, saturate(dot(N, V))));
    result.specularAlbedo.rgb = specular;

    float3 eyeN = N * viewSign.xyz;
    float3 worldN = float3(dot(eyeN, invViewRow0.xyz), dot(eyeN, invViewRow1.xyz), dot(eyeN, invViewRow2.xyz));
    result.normalRoughness = float4(normalize(worldN), roughness);

    if ((flags & 2u) != 0u)
    {
        float hit = rtRefl.SampleLevel(reflSampler, uv, 0).a;
        if (hit > 0.0) result.hitDistance = hit;
    }
    return result;
}
