#include "microfacet.hlsli"

struct Light
{
    float4 ambient, diffuse, specular, direction, halfVector, position, attenuation;
};

Light loadLight(ByteAddressBuffer buf, uint idx)
{
    uint b = idx * 112u;
    Light l;
    l.ambient = asfloat(buf.Load4(b + 0u));
    l.diffuse = asfloat(buf.Load4(b + 16u));
    l.specular = asfloat(buf.Load4(b + 32u));
    l.direction = asfloat(buf.Load4(b + 48u));
    l.halfVector = asfloat(buf.Load4(b + 64u));
    l.position = asfloat(buf.Load4(b + 80u));
    l.attenuation = asfloat(buf.Load4(b + 96u));
    return l;
}

#ifdef XBOX_TEXTURE_TABLE
#include "xbox_draw_table.hlsli"
#ifdef XBOX_TRACK_LIGHTING
TextureCube<float4> stageEnvCube : register(t15, space2);
SamplerState stageEnvSampler : register(s15, space2);
ByteAddressBuffer drawTable : register(t16, space2);
ByteAddressBuffer drawLights : register(t17, space2);
ByteAddressBuffer stageIbl : register(t18, space2);
#include "xbox_stage_ibl.hlsli"
#define XBOX_STAGE_IBL_BOUND
#define XBOX_STAGE_ENV_CUBE_BOUND
#else
ByteAddressBuffer drawTable : register(t0, space0);
ByteAddressBuffer drawLights : register(t1, space0);
#endif
static DrawTableEntry dt;
#define XBOX_DT_BOUND
#elif defined(XBOX_REFLECTION_TABLE)
#include "xbox_draw_table.hlsli"
#ifdef XBOX_REFLECTION_MASK
Texture2D<float4> hdNormalTex : register(t4, space2);
SamplerState hdNormalSampler : register(s4, space2);
Texture2D<float4> hdOrmTex : register(t5, space2);
SamplerState hdOrmSampler : register(s5, space2);
TextureCube<float4> stageEnvCube : register(t6, space2);
SamplerState stageEnvSampler : register(s6, space2);
ByteAddressBuffer drawTable : register(t7, space2);
ByteAddressBuffer drawLights : register(t8, space2);
ByteAddressBuffer stageIbl : register(t9, space2);
#else
Texture2D<float4> hdNormalTex : register(t3, space2);
SamplerState hdNormalSampler : register(s3, space2);
Texture2D<float4> hdOrmTex : register(t4, space2);
SamplerState hdOrmSampler : register(s4, space2);
TextureCube<float4> stageEnvCube : register(t5, space2);
SamplerState stageEnvSampler : register(s5, space2);
ByteAddressBuffer drawTable : register(t6, space2);
ByteAddressBuffer drawLights : register(t7, space2);
ByteAddressBuffer stageIbl : register(t8, space2);
#endif
#include "xbox_stage_ibl.hlsli"
#define XBOX_STAGE_IBL_BOUND
#define XBOX_STAGE_ENV_CUBE_BOUND
static DrawTableEntry dt;
static DrawTableEntry dt2;
#define XBOX_DT_BOUND
#endif

#ifdef XBOX_DT_BOUND
#ifndef XBOX_REFLECTION_TABLE
#define sizeScale dt.sizeScale
#define bias dt.bias
#define composite dt.composite
#define arrayEnabled dt.arrayEnabled
#define rasterOrigin bias.zw
#define model dt.model
#define inverseModel dt.inverseModel
#define material dt.material
#endif
#define viewportOffset dt.viewportOffset
#define fixedTransform dt.fixedTransform
#define texmat dt.texmat0
#define fog dt.fog
#define currentColor dt.currentColor
#define currentSecondary dt.currentSecondary
#define currentUV dt.currentUV
#define currentTap dt.currentTap
#define uvTransform dt.uvTransform
#define lightingOptions dt.lightingOptions
#define sceneAmbient dt.sceneAmbient
#define eyePosition dt.eyePosition
#define specularPower dt.specularPower
#define pbr dt.pbr
#define prevUVRow0 dt.prevUVRow0
#define prevUVRow1 dt.prevUVRow1
#define prevWRow dt.prevWRow
#define motionJitter dt.motionJitter
#define DRAW_LIGHT(i) loadLight(drawLights, dt.drawMeta.y + (i))
#else
#ifdef XBOX_TRACK_LIGHTING
cbuffer DrawConstants : register(b1, space3)
#else
cbuffer DrawConstants : register(b0, space1)
#endif
{
    float4 sizeScale;
    float4 bias;
    float4 composite[4];
    float4 viewportOffset;
    float4 fixedTransform; // enabled, maximum depth
    float4 model[4], inverseModel[4], texmat[16];
    float4 reflectOptions;
    float4 fog;
#ifdef XBOX_PACKED_NORMAL
    float4 currentColor, currentSecondary, currentUV, currentTap;
    uint4 arrayEnabled;
#else
    float4 projectedInputs[3], projectedUV[2];
#endif
    float4 uvTransform;
    uint4 lightingOptions; // enable flags, light control, material sources, active count
    float4 material, sceneAmbient, eyePosition, specularPower, pbr, rasterOrigin;
    float4 prevUVRow0, prevUVRow1, prevWRow, motionJitter;
    Light lights[8];
};
#define DRAW_LIGHT(i) lights[(i)]
#endif

struct DrawVertex
{
    float4 position : TEXCOORD0;
    float4 color : TEXCOORD1;
    float4 texcoord : TEXCOORD2;
    float4 normal : TEXCOORD3;
    float4 secondary : TEXCOORD4;
    float4 tap1 : TEXCOORD5;
    float4 tap2 : TEXCOORD6;
    float4 tap3 : TEXCOORD7;
};

float3 unitVector(float3 vectorValue)
{
    float magnitude = length(vectorValue);
    return magnitude > 0 ? vectorValue / magnitude : 0;
}

float4 materialSource(uint source, DrawVertex v)
{
    return source == 1 ? v.color : source == 2 ? v.secondary : 1;
}

#ifndef XBOX_REFLECTION_TABLE
void lightSurface(DrawVertex v, inout float4 primary, inout float4 secondary)
{
    float4 eye = float4(dot(v.position, model[0]), dot(v.position, model[1]),
                        dot(v.position, model[2]), dot(v.position, model[3]));
    float3 normal = float3(dot(v.normal.xyz, inverseModel[0].xyz),
                           dot(v.normal.xyz, inverseModel[1].xyz), dot(v.normal.xyz, inverseModel[2].xyz));
    if ((lightingOptions.x & 2) || pbr.x > 0) normal = unitVector(normal);
    bool specular = (lightingOptions.x & 4) != 0;
    bool localEye = (lightingOptions.y & 0x10000) != 0;
    float3 view = specular && localEye ? unitVector(eyePosition.xyz / eyePosition.w - eye.xyz / eye.w) : 0;
    if (pbr.x > 0) view = unitVector(-eye.xyz / eye.w);
    uint sources = lightingOptions.z;
    uint e = sources & 3, a = (sources >> 2) & 3, d = (sources >> 4) & 3;
    float3 ambient = materialSource(a, v).rgb;
    float4 diffuse = materialSource(d, v);
    float3 color = sceneAmbient.rgb;
    if (e && a) color = materialSource(e, v).rgb + ambient * material.rgb;
    else if (e || a) color += materialSource(e | a, v).rgb * material.rgb;
    float3 highlight = 0;
    for (uint i = 0; i < lightingOptions.w; ++i)
    {
        Light light = DRAW_LIGHT(i);
        bool positional = light.direction.w >= 2;
        float3 direction = light.direction.xyz;
        float attenuation = 1;
        if (positional)
        {
            direction = light.position.xyz - eye.xyz / eye.w;
            float distance = length(direction);
            if (distance > light.position.w) continue;
            if (distance > 0) direction /= distance;
            attenuation = rcp(max(1e-5, light.attenuation.x + distance * (light.attenuation.y + distance * light.attenuation.z)));
            if (light.direction.w == 3)
            {
                float cone = dot(direction, light.direction.xyz) + light.halfVector.w;
                if (cone <= 0) continue;
                if (cone < 1)
                {
                    float3 falloff = light.halfVector.xyz;
                    float numerator = cone + falloff.x;
                    float denominator = cone * falloff.y + falloff.z;
                    if (numerator <= 0 || denominator <= 0) continue;
                    if (denominator > 0) attenuation *= saturate(numerator / denominator);
                }
            }
        }
        else direction = unitVector(direction);
        float facing = max(0, dot(normal, direction));
        if (specular && facing > 0)
        {
            float3 halfway = localEye || positional ? unitVector(direction + view) : light.halfVector.xyz;
            float cosine = max(0, dot(normal, halfway));
            if (cosine > -specularPower.x)
            {
                float denom = specularPower.y * cosine + specularPower.z;
                float power = denom == 0 ? 10000 : denom < 0 ? 0 : clamp((cosine + specularPower.x) / denom, 0, 10000);
                highlight += attenuation * power * light.specular.rgb * materialSource((sources >> 6) & 3, v).rgb;
            }
        }
        color += attenuation * (ambient * light.ambient.rgb + diffuse.rgb * light.diffuse.rgb * facing);
    }
    if (specular && (lightingOptions.y & 1)) secondary.rgb = (lightingOptions.x & 16) ? max(highlight, 0) : saturate(highlight);
    else color += highlight;
    if (!specular) secondary.rgb = 0;
    if (!specular || !(lightingOptions.y & 0x20000)) secondary.a = 1;
    primary = float4((lightingOptions.x & 16) ? max(color, 0) : saturate(color), saturate(d ? diffuse.a : material.a));
}
#endif

#if defined(XBOX_TRACK_LIGHTING) || defined(XBOX_REFLECTION_TABLE)
// Captures per-pixel linear indirect specular/IBL radiance (RGB) and effective
// roughness (A) so CORTAO bent normals and SSR can apply exact specular occlusion
// and cubemap fallback same-frame.
static float4 gPbrSpecOut = 0;
// Captures smooth eye-space normal (oct-encoded RG), physical Fresnel reflection
// weight (B), and effective reflection roughness (A) for screen-space reflections.
static float4 gSsrSurfaceOut = 0;

#ifdef XBOX_STAGE_IBL_BOUND
static StageIblData gStageIblCache;
static bool gStageIblCached = false;
StageIblData getStageIblCached()
{
    if (!gStageIblCached)
    {
        gStageIblCache = loadStageIbl(stageIbl);
        gStageIblCached = true;
    }
    return gStageIblCache;
}
#endif

float2 encodeOctNormal(float3 n)
{
    float invL1 = 1.0 / max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
    float2 p = n.xy * invL1;
    if (n.z < 0.0)
        p = (1.0 - abs(p.yx)) * float2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
    return p;
}

// Gently expand near-clipped 8-bit SDR highlights (sun disk, overhead lamps) into
// linear HDR without blowing up ordinary daytime skies or night scenes into mirror slabs.
float3 expandSdrEnv(float3 sdrRgb, float boost)
{
    float3 lin = decodeSRGBFast(sdrRgb);
    float luma = dot(lin, float3(0.2126, 0.7152, 0.0722));
    float hot = smoothstep(0.60, 1.0, luma);
    return lin * (1.0 + boost * hot * hot);
}

// Resolve a smooth per-pixel shading normal without 180-degree flips on grazing curved silhouettes.
// Only genuinely back-facing double-sided triangles (normal opposite to geometric face normal) are
// inverted; smooth vertex normals that dip slightly past perpendicular to V bend gently toward V.
float3 smoothShadingNormal(float3 eyePos, float3 eyeNormal, float3 V)
{
    float3 N_geom = unitVector(cross(ddx(eyePos), ddy(eyePos)));
    bool hasGeom = dot(N_geom, N_geom) > 0.001;
    if (hasGeom && dot(N_geom, V) < 0.0) N_geom = -N_geom;
    float3 N = unitVector(eyeNormal);
    if (dot(N, N) < 0.001) return hasGeom ? N_geom : V;
    if (hasGeom && dot(N, N_geom) < -0.25) N = -N;
    float ndv = dot(N, V);
    if (ndv < 0.02) N = unitVector(N + (0.02 - ndv) * V);
    return N;
}

// Per-fragment optional HD PBR material maps populated by XBOX_TEXTURE_TABLE draws.
static bool gHasHdNormal = false;
static float2 gHdNormalXY = 0;
static float2 gHdUv = 0;
static bool gHasHdOrm = false;
static float3 gHdOrm = float3(1.0, 0.5, 0.0);

float3 applyHdNormalMap(float3 N_base, float3 eyePos, float3 V, float2 uv, float2 nxy, float strength)
{
    float3 dPdx = ddx(eyePos);
    float3 dPdy = ddy(eyePos);
    float2 duv1 = ddx(uv);
    float2 duv2 = ddy(uv);
    float det = duv1.x * duv2.y - duv1.y * duv2.x;
    if (abs(det) < 1e-10) return N_base;
    float invDet = 1.0 / det;
    float3 T = (dPdx * duv2.y - dPdy * duv1.y) * invDet;
    float3 B = (dPdy * duv1.x - dPdx * duv2.x) * invDet;
    T = T - N_base * dot(T, N_base);
    B = B - N_base * dot(B, N_base);
    float tLen2 = dot(T, T);
    float bLen2 = dot(B, B);
    if (tLen2 < 1e-10 || bLen2 < 1e-10) return N_base;
    T *= rsqrt(tLen2);
    B *= rsqrt(bLen2);
    // DirectX (+Y down) tangent normal maps: +X aligns with +U (T), +Y aligns with +V (B).
    float2 xy = nxy * strength;
    float nz = sqrt(saturate(1.0 - dot(nxy, nxy)));
    float3 N_out = unitVector(T * xy.x + B * xy.y + N_base * max(nz, 0.05));
    float ndv = dot(N_out, V);
    if (ndv < 0.02) N_out = unitVector(N_out + (0.02 - ndv) * V);
    return N_out;
}

// Per-pixel NV2A lighting evaluated directly in eye space from interpolated eyePos and
// smooth per-pixel eyeNormal (perturbed by HD normal map when bound). Used whenever a
// lit surface does not enter pbrShadeLit so ZERO geometry falls back to per-vertex Gouraud shading.
void lightSurfaceEye(float3 eyePos, float3 eyeNormal, float4 vColor, float4 vSecondary,
                     inout float4 primary, inout float4 secondary)
{
#ifdef XBOX_REFLECTION_TABLE
    float4 matVal = dt.material;
#else
    float4 matVal = material;
#endif
    float3 viewEye = unitVector(-eyePos);
    float3 normal = smoothShadingNormal(eyePos, eyeNormal, viewEye);
    if (gHasHdNormal)
    {
        normal = applyHdNormalMap(normal, eyePos, viewEye, gHdUv, gHdNormalXY, 1.0);
    }
    bool specular = (lightingOptions.x & 4u) != 0u;
    bool localEye = (lightingOptions.y & 0x10000u) != 0u;
    float3 view = specular && localEye ? unitVector(eyePosition.xyz / max(abs(eyePosition.w), 1e-6) - eyePos) : 0;
    uint sources = lightingOptions.z;
    uint e = sources & 3u, a = (sources >> 2) & 3u, d = (sources >> 4) & 3u;
    float3 ambient = (a == 1u ? vColor.rgb : a == 2u ? vSecondary.rgb : float3(1, 1, 1));
    float4 diffuse = (d == 1u ? vColor : d == 2u ? vSecondary : float4(1, 1, 1, 1));
    float3 emisSrc = (e == 1u ? vColor.rgb : e == 2u ? vSecondary.rgb : float3(1, 1, 1));
    float3 color = sceneAmbient.rgb;
    if (e && a) color = emisSrc + ambient * matVal.rgb;
    else if (e || a) color += ((e | a) == 1u ? vColor.rgb : (e | a) == 2u ? vSecondary.rgb : float3(1, 1, 1)) * matVal.rgb;
    float3 highlight = 0;
    for (uint i = 0; i < lightingOptions.w; ++i)
    {
        Light light = DRAW_LIGHT(i);
        bool positional = light.direction.w >= 2;
        float3 direction = light.direction.xyz;
        float attenuation = 1;
        if (positional)
        {
            direction = light.position.xyz - eyePos;
            float distance = length(direction);
            if (distance > light.position.w) continue;
            if (distance > 0) direction /= distance;
            attenuation = rcp(max(1e-5, light.attenuation.x + distance * (light.attenuation.y + distance * light.attenuation.z)));
            if (light.direction.w == 3)
            {
                float cone = dot(direction, light.direction.xyz) + light.halfVector.w;
                if (cone <= 0) continue;
                if (cone < 1)
                {
                    float3 falloff = light.halfVector.xyz;
                    float numerator = cone + falloff.x;
                    float denominator = cone * falloff.y + falloff.z;
                    if (numerator <= 0 || denominator <= 0) continue;
                    if (denominator > 0) attenuation *= saturate(numerator / denominator);
                }
            }
        }
        else direction = unitVector(direction);
        float facing = max(0, dot(normal, direction));
        if (specular && facing > 0)
        {
            float3 halfway = localEye || positional ? unitVector(direction + view) : light.halfVector.xyz;
            float cosine = max(0, dot(normal, halfway));
            if (cosine > -specularPower.x)
            {
                float denom = specularPower.y * cosine + specularPower.z;
                float power = denom == 0 ? 10000 : denom < 0 ? 0 : clamp((cosine + specularPower.x) / denom, 0, 10000);
                uint s = (sources >> 6) & 3u;
                float3 specSrc = (s == 1u ? vColor.rgb : s == 2u ? vSecondary.rgb : float3(1, 1, 1));
                highlight += attenuation * power * light.specular.rgb * specSrc;
            }
        }
        color += attenuation * (ambient * light.ambient.rgb + diffuse.rgb * light.diffuse.rgb * facing);
    }
    if (specular && (lightingOptions.y & 1u)) secondary.rgb = (lightingOptions.x & 16u) ? max(highlight, 0) : saturate(highlight);
    else color += highlight;
    if (!specular) secondary.rgb = 0;
    if (!specular || !(lightingOptions.y & 0x20000u)) secondary.a = 1;
    primary = float4((lightingOptions.x & 16u) ? max(color, 0) : saturate(color), saturate(d ? diffuse.a : matVal.a));
}

// Fragment-stage physically based lighting in linear light.
// lightingOptions.x bits: 32 = per-pixel lit PBR, 64 = wheel atlas split,
// 128 = unlit track specular, 256 = glass, 512 = water, 1024 = asphalt,
// 2048 = lit scenery, 4096 = alpha-weight MRTs, 8192 = suppress screen/RT specular reflection.
float3 pbrShadeLit(float3 eyePos, float3 eyeNormal, float4 vColor, float4 vSecondary,
                   float3 texRgb, bool hasTex, float3 envCube, float3 hiCube, bool hasEnv,
                   float envMask, float3 fogRgb, out float outAlpha)
{
    float3 V = unitVector(-eyePos);
    float3 N = smoothShadingNormal(eyePos, eyeNormal, V);
    if (gHasHdNormal)
    {
        N = applyHdNormalMap(N, eyePos, V, gHdUv, gHdNormalXY, 1.0);
    }
    float NoV = max(dot(N, V), 0.001);

    // Tokuyoshi & Kaplanyan (2019) geometric specular AA for low-poly and normal-mapped surfaces.
    float3 dndx = ddx(N), dndy = ddy(N);
    float nVar = 0.15 * (dot(dndx, dndx) + dot(dndy, dndy));
    float aaKernel = min(2.0 * nVar, 0.12);

    bool isWheelAtlas = (lightingOptions.x & 64u) != 0u;
    bool isGlass = (lightingOptions.x & 256u) != 0u;
    bool isWater = (lightingOptions.x & 512u) != 0u;
    bool isScenery = (lightingOptions.x & 2048u) != 0u;
    bool suppressScreenRefl = (lightingOptions.x & 8192u) != 0u;

    float3 texLin = hasTex ? decodeSRGBFast(texRgb) : float3(1, 1, 1);
    float hdAo = gHasHdOrm ? saturate(gHdOrm.r) : 1.0;
    float rough = pbr.x;
    float metallic = pbr.y;
    float clearCoat = hasEnv ? pbr.z * lerp(0.65, 1.0, envMask) : pbr.z * envMask;
    bool authoredPaint = (lightingOptions.x & 32768u) != 0u;
    float coatRough = pbr.w;
    if (gHasHdOrm && !authoredPaint)
    {
        rough = clamp(gHdOrm.g, 0.045, 0.96);
        metallic = saturate(gHdOrm.b);
        if (isWheelAtlas || (rough > 0.45 && metallic < 0.1))
            clearCoat = 0.0;
    }
    else if (isWheelAtlas && hasTex)
    {
        float wheelLuma = dot(texLin, float3(0.2126, 0.7152, 0.0722));
        float metalMask = smoothstep(0.035, 0.22, wheelLuma);
        metallic = metalMask * 0.85;
        rough = lerp(0.86, 0.22, metalMask);
        clearCoat = metalMask * 0.30;
        coatRough = 0.08;
    }
    else if (!authoredPaint && hasTex && metallic > 0.01)
    {
        float texLuma = dot(texLin, float3(0.2126, 0.7152, 0.0722));
        float texMetalMask = smoothstep(0.025, 0.18, texLuma);
        metallic *= texMetalMask;
        rough = lerp(max(rough, 0.72), rough, texMetalMask);
    }

    {
        float rC = clamp(rough, 0.045, 0.96);
        float r2 = rC * rC;
        rough = sqrt(sqrt(saturate(r2 * r2 + aaKernel)));
        if (clearCoat > 0.001)
        {
            float crC = clamp(coatRough, 0.02, 0.7);
            float cr2 = crC * crC;
            coatRough = sqrt(sqrt(saturate(cr2 * cr2 + aaKernel)));
        }
    }

    uint sources = lightingOptions.z;
    uint e = sources & 3u, a = (sources >> 2) & 3u, d = (sources >> 4) & 3u;
    float3 vertAmbSrgb = saturate(a == 1u ? vColor.rgb : a == 2u ? vSecondary.rgb : 1);
    float3 vertDiff = decodeSRGBFast(saturate(d == 1u ? vColor.rgb : d == 2u ? vSecondary.rgb : 1));
#ifdef XBOX_REFLECTION_TABLE
    float4 matParam = dt.material;
#else
    float4 matParam = material;
#endif
    float3 totalAmbSrgb = max(sceneAmbient.rgb, 0);
    float3 emissiveSrgb = 0;
    if (e != 0u && a != 0u)
    {
        emissiveSrgb = saturate(e == 1u ? vColor.rgb : e == 2u ? vSecondary.rgb : 1);
        totalAmbSrgb = vertAmbSrgb * max(matParam.rgb, 0);
    }
    else if (e != 0u)
    {
        emissiveSrgb = saturate(e == 1u ? vColor.rgb : e == 2u ? vSecondary.rgb : 1) * max(matParam.rgb, 0);
    }
    else if (a != 0u)
    {
        totalAmbSrgb += vertAmbSrgb * max(matParam.rgb, 0);
    }
    else
    {
        emissiveSrgb = max(matParam.rgb, 0);
    }
    outAlpha = saturate(d != 0u ? (d == 1u ? vColor.a : vSecondary.a) : matParam.a);

    // Physical conductor / dielectric F0 (Water IOR 1.333 => 0.02037, common dielectrics IOR 1.5 => 0.04).
    // Clearcoated automotive paint (solid, pearl, metallic, deep_metallic) has a dielectric clearcoat
    // over a pigmented/metallic-flake basecoat, whereas raw_metal (clearCoat <= 0.35) and chrome trim are bare metal.
    bool coatedPaint = (clearCoat > 0.45 || (clearCoat > 0.05 && metallic < 0.5)) && !isGlass;
    float diffMetal = coatedPaint ? (metallic * 0.50) : metallic;
    float dielectricF0 = isWater ? 0.02037 : 0.04;
    float3 baseF0 = float3(dielectricF0, dielectricF0, dielectricF0);
    if (metallic > 0.001 || clearCoat > 0.001)
    {
        float3 surfaceColor = texLin * vertDiff;
        if (!hasTex && d == 0u && lightingOptions.w > 0u)
        {
            float3 peakLight = 0;
            float peakVal = 0;
            for (uint k = 0; k < lightingOptions.w; ++k)
            {
                float3 ld = decodeSRGBFast(DRAW_LIGHT(k).diffuse.rgb);
                float m = max(ld.r, max(ld.g, ld.b));
                if (m > peakVal) { peakVal = m; peakLight = ld; }
            }
            if (peakVal > 0.01)
                surfaceColor *= coatedPaint ? peakLight : (peakLight / peakVal);
        }
        float scPeak = max(surfaceColor.r, max(surfaceColor.g, surfaceColor.b));
        float3 metalF0 = coatedPaint
            ? clamp(surfaceColor * lerp(1.0, 1.45, metallic), 0.04, 0.82)
            : (hasTex
                ? clamp(surfaceColor, 0.04, 0.98)
                : (scPeak > 0.015 ? clamp(surfaceColor * max(1.0, 0.80 / scPeak), 0.12, 0.98)
                                  : (hasEnv ? float3(0.78, 0.80, 0.84) : float3(0.04, 0.04, 0.04))));
        float3 F0 = lerp(float3(dielectricF0, dielectricF0, dielectricF0), metalF0, metallic);
        baseF0 = lerp(F0, max(surfaceColor * 0.35, float3(0.05, 0.05, 0.05)), clearCoat * (1.0 - metallic) * 0.30);
    }

#ifdef XBOX_STAGE_IBL_BOUND
    StageIblData stageIblData = getStageIblCached();
    bool hasStageIbl = stageIblValid(stageIblData);
    bool isCourseStage = hasStageIbl && stageIblIsCourse(stageIblData);
    bool isNightCourse = isCourseStage && stageIblIsNight(stageIblData);
#else
    bool hasStageIbl = false;
    bool isCourseStage = false;
    bool isNightCourse = false;
#endif
#ifdef XBOX_STAGE_IBL_BOUND
    // Daytime car cubes capture nearby signs as well as sky. Expanding
    // bright texels as light sources flashes the whole field under gantries.
    bool daylightCar = isCourseStage && !isNightCourse && !isScenery;
    float sunStrS1 = sqrt(max(stageIblData.sunStrength, 0.0));
    float courseEnvScale = isCourseStage
        ? (isNightCourse ? 0.65 : lerp(1.35, 2.00, sunStrS1 * sqrt(sunStrS1)))
        : 2.35;
    float envHotBoost = isCourseStage
        ? (isNightCourse ? 0.50 : lerp(2.60, 5.20, stageIblData.sunStrength))
        : 7.50;
    float hiEnvScale = isCourseStage
        ? (isNightCourse ? 0.60 : lerp(1.35, 2.40, stageIblData.sunStrength))
        : 2.65;
    if (daylightCar)
    {
        courseEnvScale = 1.0;
        envHotBoost = 0.0;
    }
#else
    float courseEnvScale = 1.45;
    float envHotBoost = 3.80;
    float hiEnvScale = 1.50;
#endif

    // The garage cube contains the brightly lit exterior and floor. It is
    // shared by glass, plastic and trim as well as paint. Expanding those
    // broad surfaces like emitters makes even a plastic bumper look metallic.
    if (!isCourseStage && !isScenery)
    {
        courseEnvScale = 1.0;
        envHotBoost = 0.0;
        hiEnvScale = 1.0;
    }

    float3 envBaseLin = hasEnv ? decodeSRGBFast(envCube) : 0;
    float3 baseAmbGuess = decodeSRGBFast(totalAmbSrgb);
    float envLuma = hasEnv ? dot(envBaseLin, float3(0.2126, 0.7152, 0.0722))
                           : dot(baseAmbGuess, float3(0.2126, 0.7152, 0.0722));
    // Expand bright sky/sun patches & studio softboxes from 8-bit SDR cubemaps into true HDR radiance
    // (sRGB 0.44..0.52 is linear 0.14..0.22; the old 0.42..0.60 threshold missed almost all studio lights!).
    float envHot = hasEnv ? smoothstep(isCourseStage ? 0.22 : 0.14, 0.78, envLuma) : 0.0;
    float3 envLin = hasEnv ? envBaseLin * (1.0 + envHotBoost * envHot * envHot) : 0;

    // Split-sum environment DFG + Kulla-Conty multi-scattering energy compensation.
    // The flakes form a broad coloured lobe beneath the sharp clearcoat.
    float baseFlakeRough = coatedPaint ? max(rough, lerp(0.18, 0.42, metallic)) : rough;
    float2 baseDfg = envBrdfAB(NoV, baseFlakeRough);
    float3 msComp = multiScatterEnergy(baseF0, baseDfg);
    float3 baseBrdf = (baseF0 * baseDfg.x + baseDfg.y) * msComp;
    float2 coatDfg = clearCoat > 0.001 ? envBrdfAB(NoV, coatRough) : float2(0.0, 0.0);
    float coatBrdf = clearCoat > 0.001 ? (clearCoat * (0.04 * coatDfg.x + coatDfg.y)) : 0.0;
    float coatTrans_v = 1.0 - coatBrdf;

    float3 directDiffuse = 0, directSpec = 0;
    float3 peakRawDiffLin = 0;
    float peakRawDiffMax = 0;

    for (uint i = 0; i < lightingOptions.w; ++i)
    {
        Light light = DRAW_LIGHT(i);
        bool positional = light.direction.w >= 2;
        float3 L = light.direction.xyz;
        float attenuation = 1;
        if (positional)
        {
            L = light.position.xyz - eyePos;
            float distance = length(L);
            if (distance > light.position.w) continue;
            if (distance > 0) L /= distance;
            attenuation = rcp(max(1e-5, light.attenuation.x + distance * (light.attenuation.y + distance * light.attenuation.z)));
            if (light.direction.w == 3)
            {
                float cone = dot(L, light.direction.xyz) + light.halfVector.w;
                if (cone <= 0) continue;
                if (cone < 1)
                {
                    float3 falloff = light.halfVector.xyz;
                    float numerator = cone + falloff.x;
                    float denominator = cone * falloff.y + falloff.z;
                    if (numerator <= 0 || denominator <= 0) continue;
                    if (denominator > 0) attenuation *= saturate(numerator / denominator);
                }
            }
        }
        else L = unitVector(L);

        totalAmbSrgb += attenuation * max(light.ambient.rgb, 0) * vertAmbSrgb;

        float3 rawDiffLin = decodeSRGBFast(light.diffuse.rgb);
        float rawDiffMax = max(rawDiffLin.r, max(rawDiffLin.g, rawDiffLin.b));
        if (!positional && rawDiffMax > peakRawDiffMax)
        {
            peakRawDiffMax = rawDiffMax;
            peakRawDiffLin = rawDiffLin;
        }

        float NoL = saturate(dot(N, L));
        if (NoL > 0.0)
        {
            float3 lightDiffLin = rawDiffLin * vertDiff * texLin;
            float3 authSpecLin = decodeSRGBFast(light.specular.rgb);
            float authSpecMax = max(authSpecLin.r, max(authSpecLin.g, authSpecLin.b));
            float3 specLight;
            if (!isCourseStage && !isScenery)
            {
                // The Xbox light bank already supplies the room fixtures. A
                // cubemap sample is not a second light aimed at this surface.
                specLight = authSpecMax > 0.005 ? authSpecLin : rawDiffLin;
            }
            else if (rawDiffMax < 0.005 && authSpecMax < 0.005 && clearCoat < 0.01 && !hasEnv)
            {
                specLight = 0;
            }
#ifdef XBOX_STAGE_IBL_BOUND
            else if (isScenery)
            {
                specLight = max(authSpecLin, rawDiffLin);
            }
            else if (!positional && i == 0u && hasStageIbl)
            {
                float3 stageSpecBase = max(stageIblData.sunSpecularLin, stageIblData.sunDiffuseLin * 0.85);
                float stageScale = lerp(isNightCourse ? 0.30 : 0.45, 1.35, stageIblData.sunStrength);
                specLight = max(authSpecLin * 1.4, stageSpecBase * stageScale);
            }
            else
#else
            else
#endif
            {
                float sunScale = (!positional && i == 0u) ? clamp(max(rawDiffMax * 1.25, envLuma * 1.8), 0.40, 2.2) : rawDiffMax * 0.75;
                specLight = isScenery ? max(authSpecLin, rawDiffLin) : max(authSpecLin * 1.4, float3(1.0, 0.96, 0.90) * sunScale * 1.25);
            }

            float3 H = unitVector(V + L);
            float NoH = saturate(dot(N, H));
            float VoH = saturate(dot(V, H));
            float3 F = fresnel(VoH, baseF0);
            float coatF = clearCoat > 0.001 ? (clearCoat * fresnel(VoH, 0.04).r) : 0.0;
            float coatTrans = (1.0 - coatF) * (1.0 - coatF);

            // Physically energy-conserving Lambert diffuse + multi-scattered GGX specular + dual-lobe clearcoat.
            // Xbox light.diffuse is premultiplied by 1/PI (unit white diffuse => 1.0 at NoL=1), so E = PI * lightDiff.
            float directSunPunch = (isCourseStage && !isNightCourse && !positional && i == 0u) ? (isScenery ? 1.50 : 1.78) : (!isCourseStage && isScenery && !positional && i == 0u ? 1.25 : 1.0);
            float specSunPunch = (isCourseStage && !isNightCourse && !positional && i == 0u) ? 2.45 : (!isCourseStage && isScenery && !positional && i == 0u ? 1.45 : 1.0);
            directDiffuse += attenuation * lightDiffLin * (1.0 - diffMetal) * (1.0 - F) * coatTrans * NoL * directSunPunch;
            float3 lobe = microfacet(NoV, NoL, NoH, baseFlakeRough) * F * msComp * coatTrans;
            if (coatF > 0.0)
                lobe += microfacet(NoV, NoL, NoH, coatRough) * coatF * 1.25;
            directSpec += attenuation * lobe * NoL * 3.14159265359 * specLight * specSunPunch;
        }
    }

    float3 totalAmbLin = decodeSRGBFast(totalAmbSrgb) * texLin;
    float3 emissiveLin = decodeSRGBFast(emissiveSrgb) * texLin;

    // Diffuse irradiance from live L2 Spherical Harmonics + directional modulation for normal-mapped surfaces.
    float3 R = reflect(-V, N);
    float3 shIrradiance = 0;
    float3 diffuseIblMod = 1.0;
    float nUpFactor = 0.5;
    float3 worldUpVec = float3(0, 1, 0);
#ifdef XBOX_STAGE_IBL_BOUND
    bool useStageIbl = hasStageIbl && stageIblEnabled(stageIblData);
    if (hasStageIbl)
    {
        worldUpVec = stageIblData.viewUpEye;
        nUpFactor = saturate(dot(N, worldUpVec) * 0.5 + 0.5);
    }
    if (useStageIbl)
    {
        shIrradiance = evalStageIrradianceSH(stageIblData, N);
        float3 shMean = max(stageIblData.shValid > 0.5 ? (stageIblData.sh[0] * 0.28209479) : evalStageHemisphereIbl(stageIblData, worldUpVec * 0.1), 0.01);
        float shMeanL = max(dot(shMean, float3(0.2126, 0.7152, 0.0722)), 0.01);
        float3 shRel = clamp(shIrradiance / shMeanL, 0.45, 1.65);
        diffuseIblMod = lerp(float3(1, 1, 1), shRel, isScenery ? 0.55 : 0.75);
    }
    else if (!hasStageIbl)
#else
    bool useStageIbl = true;
#endif
    {
        float3 skyBase = any(fogRgb > 0.02) ? decodeSRGBFast(fogRgb) : float3(0.62, 0.68, 0.78);
        nUpFactor = saturate(N.y * 0.5 + 0.5);
        shIrradiance = lerp(skyBase * 0.35, skyBase, smoothstep(0.15, 0.85, nUpFactor));
        diffuseIblMod = lerp(0.65, 1.30, smoothstep(0.15, 0.85, nUpFactor));
    }

    // Physical diffuse ambient with true metallic energy conservation and HD ambient occlusion.
    float3 diffuseKeep = (1.0 - diffMetal) * (1.0 - saturate(baseBrdf)) * coatTrans_v;
    // Strongly ground legacy Xbox flat grey ambient on sunlit courses & studio showrooms so
    // live L2 SH sky irradiance and path-traced GI bounce sculpt real 3D form with a rich key-to-fill ratio.
    float ambGround = isCourseStage
        ? (isNightCourse ? 1.0 : (isScenery ? 0.48 : 0.40))
        : (isScenery ? 0.72 : 0.62);
    float3 ambientDiffuse = totalAmbLin * diffuseIblMod * diffuseKeep * hdAo * ambGround;

    // Recover surface albedo for physical L2 SH irradiance bounce on dark/shadowed sides.
    float3 albedoEst = texLin * vertDiff;
    if (!hasTex && d == 0u)
    {
        float3 ambGuess = decodeSRGBFast(totalAmbSrgb);
#ifdef XBOX_STAGE_IBL_BOUND
        float sunRefPeak = hasStageIbl ? max(stageIblData.sunDiffuseLin.r, max(stageIblData.sunDiffuseLin.g, stageIblData.sunDiffuseLin.b)) : 0.0;
        if (sunRefPeak > 0.015 && peakRawDiffMax > 0.002)
            albedoEst = clamp(peakRawDiffLin / sunRefPeak, 0.0, 0.90);
        else
            albedoEst = clamp(max(peakRawDiffLin, ambGuess) * 2.2, 0.0, 0.78);
#else
        albedoEst = clamp(max(peakRawDiffLin, ambGuess) * 2.2, 0.0, 0.78);
#endif
    }
    if (useStageIbl)
    {
        if (isNightCourse)
        {
            float3 nightSkyMin = lerp(float3(0.022, 0.026, 0.036), float3(0.062, 0.074, 0.102), smoothstep(0.12, 0.88, nUpFactor));
            float3 nightIrr = max(shIrradiance * 0.55, nightSkyMin) * (isScenery ? 0.70 : 1.0);
            float3 hemiDiffFloor = albedoEst * nightIrr * diffuseKeep * hdAo;
            ambientDiffuse = max(ambientDiffuse, hemiDiffFloor) + hemiDiffFloor * 0.20;
        }
        else
        {
            float bounceScale = isScenery ? 0.14 : 0.22;
            float3 hemiDiffFloor = albedoEst * shIrradiance * bounceScale * diffuseKeep * hdAo;
            ambientDiffuse = max(ambientDiffuse, hemiDiffFloor);
        }
    }

    // Split-sum specular IBL using GGX-prefiltered FP16 cubemap + Frostbite specular occlusion.
    float specAo = specularOcclusion(NoV, hdAo, baseFlakeRough);
    float coatSpecAo = clearCoat > 0.001 ? specularOcclusion(NoV, hdAo, coatRough) : 1.0;

    float3 prefilteredBase = 0;
    float3 prefilteredCoat = 0;
#if defined(XBOX_STAGE_IBL_BOUND) && defined(XBOX_STAGE_ENV_CUBE_BOUND)
    // Both rooms and courses now provide a world-space prefiltered environment.
    if (useStageIbl && stageIblData.prefilterMaxMip > 0.0)
    {
        prefilteredBase = samplePrefilteredEnv(stageEnvCube, stageEnvSampler, stageIblData, R, baseFlakeRough);
        prefilteredCoat = clearCoat > 0.001 ? samplePrefilteredEnv(stageEnvCube, stageEnvSampler, stageIblData, R, coatRough) : prefilteredBase;
    }
    else if (useStageIbl)
    {
        prefilteredBase = evalStageHemisphereIbl(stageIblData, R);
        prefilteredCoat = prefilteredBase;
    }
#elif defined(XBOX_STAGE_IBL_BOUND)
    if (useStageIbl)
    {
        prefilteredBase = evalStageHemisphereIbl(stageIblData, R);
        prefilteredCoat = prefilteredBase;
    }
#else
    {
        float3 skyBase = any(fogRgb > 0.02) ? decodeSRGBFast(fogRgb) : float3(0.62, 0.68, 0.78);
        float rUp = saturate(R.y * 0.5 + 0.5);
        prefilteredBase = lerp(skyBase * 0.35, skyBase * 1.15, smoothstep(0.20, 0.85, rUp));
        prefilteredCoat = prefilteredBase;
    }
#endif

    float3 envRefl = 0;
    float3 ssrFallbackRefl = 0;
    float3 ssrWeightRgb = 0;
    if (hasEnv)
    {
        float3 hiLin = decodeSRGBFast(hiCube);
        if (coatedPaint)
        {
            // The room cube and highlight map describe the same studio lights.
            // Apply the coat Fresnel once, keeping coloured flakes in the base lobe.
            float3 coatEnv = isCourseStage ? envLin * courseEnvScale : envBaseLin;
            float3 coatLight = max(lerp(coatEnv, prefilteredCoat, smoothstep(0.08, 0.30, coatRough)),
                                   hiLin * hiEnvScale);
            float3 baseEnv = lerp(coatEnv, prefilteredBase, smoothstep(0.08, 0.30, baseFlakeRough));
            float3 baseRefl = baseEnv * baseBrdf * coatTrans_v * envMask * specAo;
            float coatWeight = coatBrdf * coatSpecAo;
            float3 coatRefl = coatLight * coatWeight;
            envRefl = baseRefl + coatRefl;
            // The scalar reflection target cannot preserve the tint of the base lobe.
            ssrFallbackRefl = coatRefl;
            ssrWeightRgb = coatWeight.xxx;
        }
        else
        {
            // Bare metal / chrome / glass / textured car parts: mirror-smooth uses the exact
            // texmat1-aligned authored cubemap (`envLin`); rougher surfaces transition smoothly
            // into rotation-invariant sky/horizon/ground hemisphere IBL (never rotating/wet artifacts).
            float prefilterMix = smoothstep(0.08, 0.38, rough);
            float3 baseEnv = lerp(envLin * courseEnvScale, prefilteredBase, prefilterMix);
            float glassBoost = isGlass && isCourseStage ? (isNightCourse ? 1.20 : 1.55) : 1.0;
            float glassMask = isGlass ? max(envMask, 0.55) : lerp(envMask, 1.0, prefilterMix * 0.5);
            float3 baseRefl = baseEnv * baseBrdf * coatTrans_v * glassMask * glassBoost * specAo;
            float3 coatRefl = envLin * courseEnvScale * coatBrdf * coatSpecAo;
            float3 hiRefl = hiLin * (baseBrdf * coatTrans_v * (1.0 - prefilterMix) * (isGlass ? 0.65 : 0.45) + coatBrdf * 0.45) * hiEnvScale * specAo;
            envRefl = baseRefl + coatRefl + hiRefl;
            ssrFallbackRefl = envRefl;
            ssrWeightRgb = saturate(baseBrdf * coatTrans_v * (1.0 - prefilterMix) * (isGlass ? 1.35 : 1.0) * specAo + coatBrdf * coatSpecAo);
        }
    }
    else
    {
        float iblVis = 1.0;
        if (isScenery && !isGlass && !isWater)
        {
            float localLit = dot(totalAmbLin + directDiffuse, float3(0.2126, 0.7152, 0.0722));
            iblVis = smoothstep(0.004, 0.06, localLit) * lerp(0.35, 1.0, saturate(dot(N, worldUpVec) * 0.5 + 0.5));
        }
        float3 baseW = baseBrdf * coatTrans_v * specAo * iblVis;
        float coatW = coatBrdf * coatSpecAo * iblVis;
        envRefl = prefilteredBase * baseW + prefilteredCoat * coatW;
        ssrFallbackRefl = coatedPaint ? (prefilteredCoat * coatW) : envRefl;
        float ssrRoughKeep = 1.0 - smoothstep(0.15, 0.55, baseFlakeRough);
        ssrWeightRgb = coatedPaint ? saturate(coatW).xxx : saturate(baseW * ssrRoughKeep + coatW);
    }

    float3 totalLin = max(ambientDiffuse + directDiffuse + envRefl + directSpec + emissiveLin, 0);
    float specRough = max(lerp(baseFlakeRough, coatRough, clearCoat * 0.6), 0.04);
    gPbrSpecOut = float4(max(ssrFallbackRefl, 0), specRough);

    float ssrWeight = suppressScreenRefl ? 0.0 : saturate(dot(ssrWeightRgb, float3(0.2126, 0.7152, 0.0722)));
    float ssrRough = clearCoat > 0.35 ? coatRough : lerp(rough, coatRough, saturate(clearCoat * 0.85));
    gSsrSurfaceOut = float4(encodeOctNormal(N), ssrWeight, max(ssrRough, 0.02));
    return totalLin;
}

// Physically based shading for baked/unlit course geometry:
// Uses smooth interpolated per-pixel vertex normals whenever present (never flat triangle facets),
// applies full-strength HD normal maps (or subtle per-pixel luminance micro-relief when no normal
// map exists), HD ambient occlusion + Frostbite specular occlusion, Kulla-Conty GGX sun specular,
// true metallic energy conservation, and 6-mip GGX-prefiltered split-sum IBL.
float3 pbrShadeUnlit(float3 eyePos, float3 eyeNormal, float3 baseRgb, float3 texRgb, float3 fogRgb)
{
    float3 bakedLin = decodeSRGBFast(baseRgb);
    float dist = length(eyePos);
    float distFade = 1.0 - smoothstep(130.0, 260.0, dist);
    if (distFade <= 0.001) return bakedLin;

    float3 V = unitVector(-eyePos);
    bool hasVertexNormal = dot(eyeNormal, eyeNormal) > 1e-6;
    float3 N_base = smoothShadingNormal(eyePos, eyeNormal, V);
    if (dot(N_base, N_base) < 0.001) return bakedLin;

    bool isGlass = (lightingOptions.x & 256u) != 0u;
    bool isWater = (lightingOptions.x & 512u) != 0u;
    bool isAsphalt = (lightingOptions.x & 1024u) != 0u;
    bool suppressScreenRefl = (lightingOptions.x & 8192u) != 0u;
    bool smoothSurface = isGlass || isWater;
    // Clear-coat strength is also present on plastics and painted signs.
    bool polishedFloor = suppressScreenRefl;
    bool foliage = (lightingOptions.x & 16384u) != 0u;
    float hdAo = gHasHdOrm ? saturate(gHdOrm.r) : 1.0;
    float rough = clamp(gHasHdOrm ? gHdOrm.g : pbr.x, 0.045, 0.96);
    float metallic = gHasHdOrm ? saturate(gHdOrm.b) : pbr.y;

    float3 texLin = decodeSRGBFast(saturate(texRgb));
    float texLumaLin = dot(texLin, float3(0.2126, 0.7152, 0.0722));
    float texPeak = max(texLin.r, max(texLin.g, texLin.b));
    float texTrough = min(texLin.r, min(texLin.g, texLin.b));
    float texSat = (texPeak - texTrough) / max(texPeak, 1e-4);
    // Painted trackside sponsor banners/billboards carry dielectric paint, not bare mirror metal;
    // keep bare grey/silver steel metallic while preventing saturated painted signs from turning black.
    if (!smoothSurface && !polishedFloor)
        metallic *= 1.0 - 0.88 * smoothstep(0.22, 0.50, texSat);

    float3 worldUp = float3(0, 1, 0);
#ifdef XBOX_STAGE_IBL_BOUND
    StageIblData stageIblData = getStageIblCached();
    bool hasStageIbl = stageIblValid(stageIblData);
    bool useStageIbl = hasStageIbl && stageIblEnabled(stageIblData);
    bool isNightStage = hasStageIbl && stageIblIsCourse(stageIblData) && stageIblIsNight(stageIblData);
    if (hasStageIbl)
        worldUp = stageIblData.viewUpEye;
#else
    bool hasStageIbl = false;
    bool useStageIbl = false;
    bool isNightStage = false;
#endif

    // Catch both explicitly classified asphalt AND unclassified horizontal neutral/warm tarmac & concrete
    // roads (including golden-hour sunset courses like City Sunset whose baked road texture has linear
    // saturation ~0.55), while cleanly excluding green grass, vivid red curbs, and yellow/white paint lines.
    bool isGreenFoliage = texLin.g > texLin.r * 1.08 && texLin.g > texLin.b * 1.12;
    bool isVividRed = texLin.r > texLin.g * 1.65 && texSat > 0.45;
    bool isVividYellowLine = texLin.r > texLin.b * 2.85 && texLin.g > texLin.b * 2.05 && texSat > 0.62;
    float horizRoad = (!smoothSurface && !polishedFloor && !foliage && !isGreenFoliage && !isVividRed && !isVividYellowLine)
        ? (smoothstep(0.84, 0.96, dot(N_base, worldUp))
           * (1.0 - smoothstep(0.56, 0.76, texSat))
           * smoothstep(0.02, 0.07, texLumaLin)
           * (1.0 - smoothstep(0.72, 0.92, texLumaLin)))
        : 0.0;
    float roadMask = isAsphalt ? 1.0 : horizRoad;
    if (roadMask > 0.01)
    {
        // Worn dry race-track asphalt sits in a realistic micro-textured roughness band (0.36..0.62)
        // with smoother rubbered-in dark racing lines: crisp direct sun micro-glint and subtle horizon
        // sky Fresnel without turning the tarmac into a flat milky-grey glaze.
        float roadRough = gHasHdOrm
            ? clamp(lerp(0.36, 0.62, saturate((rough - 0.12) / 0.82)), 0.34, 0.65)
            : clamp(lerp(0.38, 0.64, smoothstep(0.04, 0.42, texLumaLin)), 0.36, 0.66);
        rough = lerp(rough, roadRough, roadMask);
    }

    float NoV_base = max(dot(N_base, V), 0.001);

    // Calibrated HD tangent normal map: cohesive micro-relief on roads (avoids noisy static grain),
    // crisp masonry/concrete relief on walls, and attenuated on vivid flat painted logos/banners.
    float3 N = N_base;
    if (gHasHdNormal && !smoothSurface)
    {
        float nFade = 1.0 - smoothstep(65.0, 200.0, dist);
        if (nFade > 0.01)
        {
            float logoFlat = 1.0 - 0.72 * smoothstep(0.30, 0.65, texSat);
            float nStrength = lerp(0.68 * logoFlat, 0.46, roadMask) * nFade;
            N = applyHdNormalMap(N_base, eyePos, V, gHdUv, gHdNormalXY, nStrength);
        }
    }
    else if (!smoothSurface && !polishedFloor && !suppressScreenRefl)
    {
        float bumpFade = (1.0 - smoothstep(24.0, 95.0, dist)) * smoothstep(0.06, 0.30, NoV_base);
        if (bumpFade > 0.001)
        {
            float3 dPdx = ddx(eyePos), dPdy = ddy(eyePos);
            float3 texSat = saturate(texRgb);
            float texLuma = dot(texSat * texSat, float3(0.2126, 0.7152, 0.0722));
            float dLdx = ddx(texLuma), dLdy = ddy(texLuma);
            float3 r1 = cross(dPdy, N_base), r2 = cross(N_base, dPdx);
            float det = dot(dPdx, r1);
            float absDet = abs(det);
            if (absDet > 1e-7)
            {
                float3 grad = (sign(det) / absDet) * (dLdx * r1 + dLdy * r2);
                float gMag = length(grad);
                if (gMag > 1e-5)
                {
                    float gBounded = gMag / (1.0 + gMag * 1.2);
                    float bumpStrength = (isAsphalt ? 0.34 : lerp(0.24, 0.38, saturate(rough))) * bumpFade;
                    N = unitVector(N_base - (bumpStrength * gBounded / gMag) * grad);
                }
            }
        }
    }

    // Tokuyoshi & Kaplanyan (2019) geometric specular AA on normal-mapped course surfaces.
    {
        float3 dndx = ddx(N), dndy = ddy(N);
        float nVar = 0.15 * (dot(dndx, dndx) + dot(dndy, dndy));
        float aaKernel = min(2.0 * nVar, 0.12);
        float r2 = rough * rough;
        rough = sqrt(sqrt(saturate(r2 * r2 + aaKernel)));
    }

    float NoV = max(dot(N, V), 0.001);
    float dielectricF0 = isWater ? 0.02037 : 0.04;
    // Use true surface albedo (texLin) for conductor F0 so shaded metals retain accurate colored specular.
    float3 metalF0 = clamp(texLin, 0.04, 0.98);
    float3 F0 = lerp(float3(dielectricF0, dielectricF0, dielectricF0), metalF0, metallic);

    float bakedLuma = dot(bakedLin, float3(0.2126, 0.7152, 0.0722));
    float bakedVis = smoothstep(0.012, 0.10, bakedLuma);

    float2 unlitDfg = envBrdfAB(NoV, rough);
    float3 msComp = multiScatterEnergy(F0, unlitDfg);

    float3 sunDirVec = eyePosition.xyz;
    float sunActive = eyePosition.w;
    float sceneryStrength = saturate(sceneAmbient.a);
    float3 sceneryDiffLin = decodeSRGBFast(sceneAmbient.rgb);
    float3 sunLin = sceneryDiffLin * sceneryStrength;
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl)
    {
        sunDirVec = stageIblData.sunEyeDir;
        sunActive = stageIblData.directShare;
    }
#endif

    // True physical PBR relighting for daylight/sunset tracks:
    // Instead of keeping Xbox's flat 2003 baked vertex grey (`bakedLin`), extract pure 2K albedo
    // + vertex chroma, preserve dark tunnels/underpasses via `tunnelVis`, and shade per-pixel with:
    //   1. Full 2K normal-mapped directional sunlight (`physSunIrr * NoL`),
    //   2. Live L2 SH Sky Dome irradiance (`evalStageIrradianceSH(stageIblData, N)`),
    //   3. Real HDR GGX direct sun specular (`hdrSunSpec`, ~20x stronger than Xbox's dead SDR 0.12!).
    float3 L = unitVector(sunDirVec);
    float NoL_base = saturate(dot(N_base, L));
    float NoL = saturate(dot(N, L));

    float3 sunChroma = float3(1.06, 1.01, 0.92);
    float3 skyChroma = float3(0.84, 0.93, 1.14);
    float sunStr = saturate(sceneryStrength);
    float3 shN = float3(0.45, 0.50, 0.58);
    float3 shBase = float3(0.45, 0.50, 0.58);
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl)
    {
        sunStr = saturate(max(sceneryStrength, stageIblData.sunStrength));
        float sunL = dot(stageIblData.sunDiffuseLin, float3(0.2126, 0.7152, 0.0722));
        if (sunL > 0.015)
            sunChroma = lerp(float3(1.06, 1.01, 0.92), clamp(stageIblData.sunDiffuseLin / sunL, 0.82, 1.22), 0.72);
        if (useStageIbl)
        {
            shN = evalStageIrradianceSH(stageIblData, N);
            shBase = evalStageIrradianceSH(stageIblData, N_base);
            float3 skyRef = stageIblData.skyZenith * 0.58 + stageIblData.skyHorizon * 0.42;
            float skyL = dot(skyRef, float3(0.2126, 0.7152, 0.0722));
            if (skyL > 0.015)
                skyChroma = lerp(float3(0.84, 0.93, 1.14), clamp(skyRef / skyL, 0.76, 1.24), 0.78);
        }
    }
#endif

    // Extract vertex-color tint (chroma) and tunnel/artist baked occlusion mask cleanly.
    float3 vRatio = texLumaLin > 0.012 ? clamp(bakedLin / max(texLin, 0.015), 0.08, 1.60) : float3(1.0, 1.0, 1.0);
    float vRatioL = max(dot(vRatio, float3(0.2126, 0.7152, 0.0722)), 0.04);
    float3 vChroma = lerp(float3(1.0, 1.0, 1.0), clamp(vRatio / vRatioL, 0.72, 1.32), 0.65);
    float3 albedo = clamp(texLin * vChroma, 0.0, 0.96);
    float bakedAoMask = texLumaLin > 0.012 ? clamp(bakedLuma / texLumaLin, 0.06, 1.25) : bakedVis;
    float tunnelVis = smoothstep(0.10, 0.45, bakedAoMask);

    // True HDR GGX direct sun specular on daylight tracks (blocked in cast shadows via diffShadow!).
    float3 specAdd = 0;
    if (sunActive > 0.02 && NoL > 0.0)
    {
        float3 H = unitVector(V + L);
        float NoH = saturate(dot(N, H));
        float VoH = saturate(dot(V, H));
        float3 F = fresnel(VoH, F0);
        float3 hdrSunSpec = isNightStage
            ? (sunLin * 1.15)
            : (sunChroma * lerp(1.85, 3.60, sunStr) * max(sunActive, 0.55) * lerp(0.22, 1.0, tunnelVis));
        float trackSpecGain = lerp(metallic > 0.25 ? 1.75 : 1.25, 1.70, roadMask);
        specAdd = microfacet(NoV, NoL, NoH, rough) * F * msComp * NoL * 3.14159265359 * hdrSunSpec * trackSpecGain;
    }

    // True split-sum rotation-invariant hemisphere specular IBL + Frostbite specular occlusion.
    float3 envBrdf = (F0 * unlitDfg.x + unlitDfg.y) * msComp;
    float specAo = specularOcclusion(NoV, hdAo, rough);
    float3 R = reflect(-V, N);
    float3 envSky = 0;
#ifdef XBOX_STAGE_IBL_BOUND
    if (useStageIbl)
    {
#ifdef XBOX_STAGE_ENV_CUBE_BOUND
        if (stageIblData.prefilterMaxMip > 0.0)
            envSky = samplePrefilteredEnv(stageEnvCube, stageEnvSampler, stageIblData, R, rough);
        else
#endif
            envSky = evalStageHemisphereIbl(stageIblData, R);
    }
    else if (!hasStageIbl)
#endif
    {
        float up = saturate(R.y * 0.5 + 0.5);
        float3 skyBase = any(fogRgb > 0.02) ? decodeSRGBFast(fogRgb) : float3(0.45, 0.55, 0.72);
        envSky = lerp(skyBase * 0.25, skyBase * 1.15, up * up);
    }

    float envVis;
    if (smoothSurface)
    {
        envVis = 1.15;
    }
    else if (polishedFloor)
    {
        envVis = hdAo;
    }
    else
    {
        float skyFacing = lerp(0.28, 1.0, saturate(dot(N_base, worldUp) * 0.5 + 0.5));
        float unlitVis = isNightStage ? smoothstep(0.003, 0.05, bakedLuma) : bakedVis;
        envVis = unlitVis * skyFacing;
    }

    float3 nightAmbFill = 0;
    if (isNightStage)
    {
        float nUpUnlit = saturate(dot(N_base, worldUp) * 0.5 + 0.5);
        float3 nightSkyUnlit = lerp(float3(0.011, 0.014, 0.020), float3(0.028, 0.035, 0.050), smoothstep(0.15, 0.85, nUpUnlit));
#ifdef XBOX_STAGE_IBL_BOUND
        if (hasStageIbl)
            nightSkyUnlit = max(nightSkyUnlit, evalStageIrradianceSH(stageIblData, N_base) * 0.30);
#endif
        float starveMask = smoothstep(0.0003, 0.0035, bakedLuma) * (1.0 - smoothstep(0.025, 0.085, bakedLuma));
        nightAmbFill = texLin * nightSkyUnlit * 0.72 * starveMask * (1.0 - metallic);
    }

    float roadGraze = lerp(1.0, 1.30, roadMask * smoothstep(0.18, 0.78, 1.0 - NoV));
    float3 envSheen = envSky * envBrdf * envVis * specAo * roadGraze;
    float3 diffuseKeep = (1.0 - metallic) * (1.0 - saturate(envBrdf) * envVis);

    // Legacy/night/tunnel fallback diffuse with normal-map relief.
    float shNLuma = max(dot(shN, float3(0.2126, 0.7152, 0.0722)), 0.02);
    float shBaseLuma = max(dot(shBase, float3(0.2126, 0.7152, 0.0722)), 0.02);
    float directW = saturate(sunActive * max(sunStr, 0.35));
    float microRelief = clamp((directW * NoL + (1.0 - directW) * shNLuma + 0.08) / (directW * NoL_base + (1.0 - directW) * shBaseLuma + 0.08), 0.45, 1.50);
    float3 legacyDiff = (bakedLin + nightAmbFill) * microRelief * lerp(1.0, hdAo, 0.72) * diffuseKeep;

    float3 diffuseTerm = legacyDiff;
    bool isCourseUnlit = true;
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl)
        isCourseUnlit = stageIblIsCourse(stageIblData);
#endif
    // Cutout tree cards have arbitrary facing. Retain their authored diffuse
    // shading and use two-sided sky irradiance instead of a one-sided sun lobe.
    if (foliage)
    {
        specAdd = 0;
        if (useStageIbl)
        {
#ifdef XBOX_STAGE_IBL_BOUND
            float3 sky = (shN + evalStageIrradianceSH(stageIblData, -N)) * 0.5;
            diffuseTerm = max(legacyDiff, albedo * sky * diffuseKeep * hdAo);
#endif
        }
    }
    else if (!isNightStage && !smoothSurface && isCourseUnlit && sunActive > 0.05 && texLumaLin > 0.008)
    {
        // Scene-referred physical PBR daylight/sunset lighting (~5:1 warm sun vs cool sky shadow):
        // - Compress 2003 over-bright baked wall albedos into realistic physical dielectric range
        //   (~0.58 max for concrete) so sunlit barriers keep crisp masonry detail instead of clipping white.
        // - Ground dry tarmac into deep charcoal asphalt (`0.36x`) so painted lane markings, rubber
        //   marks, HDR sun glints, and cast car/building shadows read with modern GT7 contrast.
        // - Un-bake shadowed pit bays & grandstands (`bayUnbake`) before CSM + RTGI run so real
        //   cast shadows and RTGI bounce sculpt them cleanly instead of triple-darkening to black.
        float3 physWallAlbedo = albedo / (1.0 + albedo * 0.38);
        float3 pbrAlbedo = lerp(physWallAlbedo, albedo * 0.36, roadMask);
        float3 physSunIrr = sunChroma * lerp(1.45, 2.05, sunStr) * max(sunActive, 0.55);
        float shL = max(dot(shN, float3(0.2126, 0.7152, 0.0722)), 0.02);
        float3 shDirNorm = clamp(shN / shL, 0.74, 1.36);
        float nUpSky = saturate(dot(N, worldUp) * 0.5 + 0.5);
        float3 skyHemi = skyChroma * shDirNorm * lerp(0.16, 0.26, nUpSky);
        float3 groundBounce = sunChroma * lerp(0.18, 0.04, nUpSky) * lerp(0.55, 1.0, sunStr);
        float3 physSkyIrr = (skyHemi + groundBounce) * lerp(0.84, 1.0, saturate(bakedAoMask));
        float3 pbrDiff = pbrAlbedo * (physSunIrr * NoL + physSkyIrr * lerp(0.62, 1.0, hdAo)) * diffuseKeep;
        // Keep backlit grandstands, canopies, and overhead sponsor gantries legible instead of crushing black.
        float backlitGuard = (1.0 - roadMask) * (1.0 - smoothstep(0.02, 0.28, NoL_base));
        float3 backlitFloor = physWallAlbedo * (skyChroma * 0.24 + sunChroma * 0.14) * diffuseKeep * lerp(0.60, 1.0, hdAo);
        pbrDiff = max(pbrDiff, backlitFloor * backlitGuard);
        float signPreserve = smoothstep(0.16, 0.48, texSat) * backlitGuard;
        float bayUnbake = smoothstep(0.03, 0.18, bakedAoMask);
        float relightMix = 0.90 * bayUnbake * (1.0 - 0.18 * smoothstep(0.86, 0.99, bakedLuma)) * (1.0 - 0.45 * signPreserve);
        diffuseTerm = lerp(legacyDiff, pbrDiff, relightMix);
        diffuseTerm = max(diffuseTerm, legacyDiff * (0.55 * backlitGuard));
    }
    else if (!isCourseUnlit && !smoothSurface && !polishedFloor && texLumaLin > 0.008)
    {
        // Indoor Showroom / Garage walls & architecture: ground flat fullbright 2003 white panels
        // into moody studio falloff so the clearcoat hero car is the luminous focal point.
        float studioUp = saturate(dot(N, worldUp) * 0.5 + 0.5);
        float studioSculpt = lerp(0.50, 0.80, studioUp) * lerp(0.72, 1.04, NoL);
        diffuseTerm = legacyDiff * studioSculpt;
    }

    float3 shadedLin = max(diffuseTerm + envSheen + specAdd, 0);
    // Keep only sky IBL sheen in gPbrSpecOut so direct sun specular (`specAdd`) is cleanly blocked
    // inside cast sun shadows by `diffShadow` in xbox_ao_apply!
    gPbrSpecOut = float4(max(envSheen * distFade, 0), max(rough, 0.04));
    bool allowSsrUnlit = !suppressScreenRefl && (smoothSurface || polishedFloor || (roadMask < 0.35 && rough < 0.42));
    float ssrWeightUnlit = allowSsrUnlit ? saturate(max(envBrdf.r, max(envBrdf.g, envBrdf.b)) * envVis * specAo * distFade) : 0.0;
    // Output smooth per-pixel normal with positive roughness whenever we have interpolated vertex normals
    // or an HD normal map so ao_geometry / ao_apply / GTAO / SSGI / RTGI all use per-pixel normals.
    float signedRough = (hasVertexNormal || gHasHdNormal) ? max(rough, 0.04) : -max(rough, 0.04);
    gSsrSurfaceOut = float4(encodeOctNormal(N), ssrWeightUnlit, signedRough);
    return lerp(bakedLin, shadedLin, distFade);
}
#endif
