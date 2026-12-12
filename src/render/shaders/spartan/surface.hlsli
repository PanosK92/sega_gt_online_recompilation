// The course and dynamic BLAS both use world-space vertices. Material data
// is precomputed per triangle instead of fetched from Spartan's bindless mesh tables.
struct RaySurface
{
    bool hit;
    bool front_face;
    float hit_distance;
    float3 position;
    float3 normal;
    float3 albedo;
    float3 emission;
};

RaySurface ray_surface_trace(RayDesc ray)
{
    RaySurface hit = (RaySurface)0;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(gSceneTlas, RAY_FLAG_NONE, 0xff, ray);
    query.Proceed();
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return hit;

    RtInstanceMeta meta = gInstanceMeta[query.CommittedInstanceID()];
    RtTriangleAttr attr = gTriAttrs[meta.triAttrOffset + query.CommittedPrimitiveIndex()];
    hit.hit = true;
    hit.hit_distance = query.CommittedRayT();
    hit.position = ray.Origin + ray.Direction * hit.hit_distance;
    hit.normal = rtgiSafeNormalize(attr.normal, -ray.Direction);
    hit.front_face = dot(hit.normal, ray.Direction) <= 0.0f;
    if (!hit.front_face) hit.normal = -hit.normal;
    float4 packed = rtgiUnpackRgba8(attr.packedAlbedo);
    hit.albedo = saturate(packed.rgb * meta.albedoTint.rgb);
    hit.emission = hit.albedo * (packed.a * 1.5f + meta.albedoTint.a);
    return hit;
}

bool rtgiTraceShadowRay(float3 origin, float3 dir, float maxT)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 0.04;
    ray.TMax = maxT;

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gSceneTlas, RAY_FLAG_NONE, 0xFFu, ray);
    q.Proceed();
    return q.CommittedStatus() != COMMITTED_NOTHING;
}

// Evaluate direct lighting + multi-bounce radiance cache + hybrid on-screen radiance at a hit point.
float3 direct_light(float3 hitPos, float3 hitN)
{
    float3 directIrr = 0.0;

    // 1. Primary directional sun/moon with exact hardware-RT shadow ray.
    if (sunDirStrength.w > 0.01)
    {
        float3 L = sunDirStrength.xyz;
        float NoL = dot(hitN, L);
        if (NoL > 0.01)
        {
            bool occluded = rtgiTraceShadowRay(hitPos + hitN * 0.06, L, 220.0);
            if (!occluded)
            {
                directIrr += sunColorShadow.rgb * NoL;
            }
        }
    }

    // 2. Local point/spot lights (Showroom / Garage studio lamps, tunnel lights).
    uint localCount = frameFlags.w & 255u;
    for (uint li = 0u; li < localCount && li < 4u; ++li)
    {
        RtLocalLight lt = localLights[li];
        float3 toLight = lt.posRange.xyz - hitPos;
        float distSq = dot(toLight, toLight);
        float range = max(lt.posRange.w, 1.0);
        if (distSq < range * range && distSq > 1e-4)
        {
            float dist = sqrt(distSq);
            float3 L = toLight / dist;
            float NoL = dot(hitN, L);
            if (NoL > 0.01)
            {
                float atten = 1.0 / max(lt.dirAtten.w + lt.attenExtra.x * dist + lt.attenExtra.y * distSq, 0.25);
                float r2 = saturate(dist / range);
                float smoothFade = saturate(1.0 - r2 * r2 * r2 * r2);
                float spotFactor = 1.0;
                if (lt.colorType.w > 1.5)
                {
                    float cosAng = dot(-L, normalize(lt.dirAtten.xyz));
                    spotFactor = smoothstep(0.35, 0.85, cosAng);
                }
                if (spotFactor > 0.01)
                {
                    bool occ = (li == 0u) ? rtgiTraceShadowRay(hitPos + hitN * 0.05, L, max(dist - 0.1, 0.05)) : false;
                    if (!occ)
                        directIrr += lt.colorType.rgb * (NoL * atten * smoothFade * spotFactor);
                }
            }
        }
    }

    // 3. Car headlights at night/dusk (bounces warm headlight illumination off walls, curbs, cars).
    uint hlCount = (frameFlags.w >> 8u) & 255u;
    for (uint hi = 0u; hi < hlCount && hi < 6u; ++hi)
    {
        RtHeadlight hl = headlights[hi];
        float3 toHit = hitPos - hl.posHalfSep.xyz;
        float distSq = dot(toHit, toHit);
        if (distSq > 0.25 && distSq < 65.0 * 65.0)
        {
            float dist = sqrt(distSq);
            float3 dir = toHit / dist;
            float cone = dot(dir, hl.fwdIntensity.xyz);
            if (cone > 0.55)
            {
                float NoL = saturate(dot(hitN, -dir));
                float coneFall = smoothstep(0.55, 0.94, cone);
                float distFall = 1.0 / (1.0 + dist * 0.14 + distSq * 0.012);
                directIrr += float3(1.15, 1.02, 0.82) * (hl.fwdIntensity.w * coneFall * distFall * NoL * 2.2);
            }
        }
    }

    return directIrr * RTGI_INV_PI;
}

float sky_visibility(float3 p, float3 n)
{
    return rtgiTraceShadowRay(p + n * 0.02f, n, rt_gi_max_trace_dist) ? 0.0f : 1.0f;
}

float3 shade_secondary(RaySurface hit)
{
    float confidence, openness;
    float3 direct;
    float3 cached = radiance_cache_lookup_filtered(hit.position, hit.normal, 0.0f, confidence, openness, direct);
    float weight = saturate(confidence * 4.0f);
    if (confidence <= 0.05f) openness = sky_visibility(hit.position, hit.normal);
    float3 indirect = lerp(rtgiSampleSky(hit.normal) * openness, cached, weight);
    return hit.emission + hit.albedo * (direct_light(hit.position, hit.normal) + indirect);
}
