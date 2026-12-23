struct PtSurface
{
    float3 P;
    float3 origin;
    float3 N;
    float3 V;
    float3 albedo;
    float3 F0;
    float3 energyCompensation;
    float metallic;
    float roughness;
    float transmission;
    float ior;
    float3 tint;
    float3 absorption;
    float thickness;
    float3 emission;
    float coverage;
    bool exiting;
    bool thin;
    bool unlit;
};

// Low-bit-first nested permutation: each output bit depends only on its prefix.
// Scramble the index separately per pair so different pairs don't share strata.
uint PtPermute(uint x, uint key)
{
    x += key;
    x ^= x * 0x6c50b47cu;
    x ^= x * 0xb82f1e52u;
    x ^= x * 0xc7afe638u;
    return x;
}

float2 PtCameraPair(uint pairIndex)
{
    uint2 pixel = DispatchRaysIndex().xy;
    uint id = pixel.x + pixel.y * DispatchRaysDimensions().x;
    uint key = ProbeHash(id ^ ProbeHash(pairIndex + 0x9e3779b9u));
    uint x = reversebits(PtPermute(reversebits(cb_pathSample), key));

    // Second Sobol coordinate: binary Pascal transform in five butterfly stages.
    uint y = x;
    y ^= (y >> 1) & 0x55555555u;
    y ^= (y >> 2) & 0x33333333u;
    y ^= (y >> 4) & 0x0f0f0f0fu;
    y ^= (y >> 8) & 0x00ff00ffu;
    y ^= y >> 16;

    x = PtPermute(x, ProbeHash(key + 1u));
    y = PtPermute(y, ProbeHash(key + 2u));
    return float2(reversebits(x) >> 8, reversebits(y) >> 8) / 16777216.0;
}

float3 PtDirection(float3 N, float cosine, float azimuth)
{
    float3 axis = abs(N.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 T = normalize(cross(axis, N));
    float angle = 2.0 * PI * azimuth;
    return N * cosine + sqrt(saturate(1.0 - cosine * cosine)) * (T * cos(angle) + cross(N, T) * sin(angle));
}

// The share of light a white single-scatter GGX lobe loses between microfacets. Fitted to the exact integral: the
// compensated lobe returns 0.988 to 1.009 for roughness 0.03 to 1 and cosTheta 0.02 to 1 (pt_bsdf_furnace.py).
float PtGgxLoss(float cosTheta, float a)
{
    float s = cosTheta / a;
    float numerator = s * (0.302 + a * (0.0209 + a * 3.4097));
    float linearTerm = 1.5302 + a * (2.5624 + a * 1.4822);
    float squareTerm = 0.1982 - a * 1.9484;
    float cubicTerm = 0.2822 + a * 0.2581;
    return numerator / (1.0 + s * (linearTerm + s * (squareTerm + s * cubicTerm)));
}

// RT_EnergyCompensation without its table: one texture read at every bounce cost 0.4 ms on Sponza.
float3 PtEnergyCompensation(float NoV, float roughness, float3 F0)
{
    float loss = PtGgxLoss(NoV, roughness * roughness);
    return 1.0 + F0 * (loss / (1.0 - loss));
}

// GGX visible normals by sampling the spherical cap in stretched space.
float3 PtVisibleNormal(float3 N, float3 stretched, float cosine, float a, float2 u)
{
    float3 cap = PtDirection(N, 1.0 - u.x * (1.0 + cosine), u.y);
    float3 h = stretched + cap;
    return normalize(a * h + (1.0 - a) * dot(N, h) * N);
}

// Single-sample mixture: target broad panels uniformly and sharp reflections via GGX.
// Return the density ratio relative to the engine's uniform-area estimator.
float PtPanel(AreaLight light, float3 P, float3 N, float3 V, float3 forward,
              float roughness, float2 u, out float3 target)
{
    float3 centre = light.position.xyz;
    float3 toCentre = centre - P;
    float plane = dot(toCentre, forward);
    float area = light.size.x * light.size.y;
    float view = saturate(dot(N, V));
    float a = roughness * roughness;
    float3 stretched = a * (V - view * N) + view * N;
    float len = length(stretched);
    bool glossy = roughness < 0.5 && area > 0.0 && plane < 0.0;
    if (glossy && u.x < 0.5)
    {
        float3 H = PtVisibleNormal(N, stretched / len, view / len, a, float2(u.x * 2.0, u.y));
        float3 L = reflect(-V, H);
        float denom = dot(L, forward);
        target = P;
        if (denom >= 0.0 || dot(L, N) <= 0.0)
            return 0.0;

        target = P + L * (plane / denom);
        float4 inverseRotation = light.rotation * float4(-1, -1, -1, 1);
        float2 local = RotateVectorByQuat(target - centre, inverseRotation).xy;
        if (any(abs(local) > 0.5 * light.size.xy))
            return 0.0;
    }
    else
    {
        if (glossy)
            u.x = 2.0 * u.x - 1.0;

        target = centre + RotateVectorByQuat(float3((u - 0.5) * light.size.xy, 0.0), light.rotation);
        if (!glossy)
            return 1.0;
    }

    float3 delta = target - P;
    float d = length(delta);
    float3 halfVector = normalize(V + delta / d);
    float pdf = DGGX(roughness, N, halfVector) / (2.0 * (view + len));
    return 2.0 / (1.0 + pdf * area * (-plane) / (d * d * d));
}

// Estimator per lobe: f * NoL / (selection probability * directional pdf).
float3 PtScatter(PtSurface s, uint pairIndex, out float3 L)
{
    float2 u = PtCameraPair(pairIndex);
    float view = saturate(dot(s.N, s.V));
    float NoV = max(view, 0.001);
    float3 F = Fresnel(s.F0, NoV);
    float3 luma = float3(0.2126, 0.7152, 0.0722);
    float spec = dot(F, luma);
    // Schlick visibility suppresses the grazing peak; diffuse sees half angles, not NoV.
    if (cb_use_Disney_PBR == 0)
    {
        float r = s.roughness + 1.0;
        float k = r * r * 0.125;
        spec *= NoV / lerp(k, 1.0, NoV);
    }

    float diff = dot(s.albedo * (1.0 - s.F0), luma) * (1.0 - s.metallic);
    float p = s.metallic >= 1.0 ? 1.0 : clamp(spec / max(spec + diff, 1e-6), 0.05, 0.95);

    if (PtCameraPair(pairIndex + 1u).x < p)
    {
        float a = s.roughness * s.roughness;
        float3 stretched = a * (s.V - view * s.N) + view * s.N;
        float len = length(stretched);
        float3 H = PtVisibleNormal(s.N, stretched / len, view / len, a, u);
        float VoH = saturate(dot(s.V, H));
        L = reflect(-s.V, H);
        float NoL = saturate(dot(s.N, L));
        if (VoH <= 0.0 || NoL <= 0.0)
            return 0.0.xxx;

        // VNDF reflection pdf = D / (2 * (view + len)); retain the chosen BRDF visibility.
        float visibility = cb_use_Disney_PBR != 0 ? V_SmithGGXCorrelated(NoV, NoL, s.roughness)
                                                 : GSchlick(s.roughness, NoV, NoL);
        return Fresnel(s.F0, VoH) * s.energyCompensation * (visibility * NoL * 2.0 * (view + len) / p);
    }

    // Cosine hemisphere pdf = NoL / PI.
    float NoL = sqrt(1.0 - u.x);
    L = PtDirection(s.N, NoL, u.y);
    float VoH = saturate(dot(s.V, normalize(s.V + L)));
    float3 diffuse = cb_use_Disney_PBR != 0 ? PI * DisneyDiffuse(s.albedo, NoV, NoL, VoH, s.roughness)
                                           : s.albedo;
    return diffuse * (1.0 - Fresnel(s.F0, VoH)) * ((1.0 - s.metallic) / (1.0 - p));
}

// Primary + three continuations leave level five for the last visibility ray.
float3 PtTrace(HitPayload parent, float3 origin, float3 L, out float distanceHit, bool coverageOnly = false)
{
    distanceHit = -1.0;
    if (parent.depth >= 3u || !all(isfinite(L)))
        return 0.0.xxx;

    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = L;
    ray.TMin = 0.001;
    ray.TMax = 3.402823466e+38f;
    HitPayload child = (HitPayload)0;
    child.depth = parent.depth + 1u;
    // Only uninterrupted camera coverage sees the visible sky instead of indirect IBL.
    if (coverageOnly && (parent.depth == 0u || parent.rayType == 3u))
        child.rayType = 3u;
    child.coneWidth = RT_ConeWidthAtHit(parent);
    child.coneSpread = parent.coneSpread;
    child.opaqueTMax = ray.TMax;
    TraceRay(tlas, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, child);
    distanceHit = child.t;
#ifdef LIVE_PATH_TRACING
    // Suppress single-sample HDRI sun fireflies on deeper bounces (e.g. opaque bounces seen through glass).
    if (parent.depth >= 1u && !coverageOnly)
    {
        float peak = max(child.radiance.r, max(child.radiance.g, child.radiance.b));
        if (peak > 16.0)
            child.radiance *= 16.0 / peak;
    }
#endif

    return child.radiance;
}

float3 PtGlass(PtSurface s, HitPayload parent, uint pairIndex)
{
    float3 L = s.thin ? -s.V : refract(-s.V, s.N, s.exiting ? s.ior : rcp(s.ior));
    float f = (s.ior - 1.0) / (s.ior + 1.0);

    // Schlick takes the angle outside the glass on both faces, so the exit grows into total internal reflection.
    float cosOutside = s.exiting ? dot(-s.N, L) : dot(s.N, s.V);
    float reflectance = Fresnel((f * f).xxx, saturate(cosOutside)).x;
    bool reflected = dot(L, L) <= 0.0 || PtCameraPair(pairIndex + 1u).y < reflectance;
    float dist;
    float3 incoming = PtTrace(parent, s.P, reflected ? reflect(-s.V, s.N) : normalize(L), dist);

    // The next ray crosses the glass after entering it or after reflecting off its far face.
    if (reflected != s.exiting)
        return incoming;

    float lengthInside = s.thickness > 0.0 ? s.thickness : max(dist, 0.0);
    float3 tint = s.exiting ? 1.0.xxx : s.tint;
    return incoming * tint * exp(-s.absorption * lengthInside);
}

#ifdef LIVE_PATH_TRACING
[[vk::binding(17, 1)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> ptNormalRough;
[[vk::binding(19, 1)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> ptAlbedoReactive;

#include "ReSTIR.hlsl"

// Describes the camera hit to LivePathResolve. Its own emission carries no noise, so it travels here and the resolve
// adds it back unfiltered: the caller must leave it out of the traced radiance.
void PtSurfaceGuides(PtSurface s, uint renderType)
{
    uint2 pixel = DispatchRaysIndex().xy;
    float n2 = dot(s.N, s.N);
    float3 normal = isfinite(n2) && n2 > 1e-8 ? s.N * rsqrt(n2) : s.V;
    float roughness = isfinite(s.roughness) ? saturate(s.roughness) : 1.0;
    float3 albedo = all(isfinite(s.albedo)) ? saturate(s.albedo) : 0.0.xxx;
    bool opaque = renderType < 3u && s.transmission == 0.0 && !any(s.emission > 0.0);

    bool emits = s.unlit || !s.exiting;
    float3 emission = emits ? s.emission * s.coverage : 0.0.xxx;
    emission = all(isfinite(emission)) ? clamp(emission, 0.0, 65504.0) : 0.0.xxx;

    // LivePathResolve filters opaque surfaces (0) over space and time. Glass, blended sheets and emitters (-1) reuse only
    // still history, apart from opaque history and ReSTIR: what shows through them does not move with the surface.
    // A covered unlit surface (1) has nothing to filter.
    float response = opaque ? 0.0 : -1.0;
    if (s.unlit && s.coverage >= 1.0)
        response = 1.0;

    ptNormalRough[pixel] = float4(normal, roughness);
    ptAlbedoReactive[pixel] = float4(response == 0.0 ? albedo : emission, response);
}
#endif

float3 PtShade(PtSurface s, HitPayload parent, uint renderType)
{
#ifdef LIVE_PATH_TRACING
    bool primary = parent.depth == 0u && parent.rayType == 0u;
    bool opaque = renderType < 3u && s.coverage >= 1.0 && s.transmission == 0.0;
    bool lit = !s.unlit && !any(s.emission > 0.0);
    bool supported = cb_numAreaLights > 0u && cb_numAreaLights <= 256u;
    bool useReservoir = primary && opaque && lit && supported;
    // Reactive pixels cannot average a binary coverage decision over time.
    // Split only at the camera hit, never recursively or for refractive glass.
    bool splitCoverage = primary && s.coverage < 1.0 && s.transmission == 0.0;
    if (primary)
    {
        PtSurfaceGuides(s, renderType);
        if (!useReservoir)
            PtStoreReservoir(DispatchRaysIndex().xy, 0u.xxxx);

        s.emission = 0.0.xxx;
    }
#else
    const bool useReservoir = false;
    const bool splitCoverage = false;
#endif

    float dist;
    if (s.unlit && s.coverage >= 1.0)
        return s.emission;

    if (s.unlit)
        return s.emission * s.coverage + (1.0 - s.coverage) * PtTrace(parent, s.P, -s.V, dist, true);

    // Camera jitter and lens reserve pairs 0 and 1. Three disjoint pairs per vertex:
    // coverage/transmission, direction, lobe/glass.
    uint pairIndex = 2u + 3u * parent.depth;
    if (dot(s.N, s.V) < 0.0)
        s.N = -s.N;

    float3 result = s.exiting ? 0.0.xxx : s.emission;
    [branch]
    if (!splitCoverage && (s.coverage < 1.0 || s.transmission > 0.0))
    {
        float2 choices = PtCameraPair(pairIndex);
        if (choices.x >= s.coverage)
            return PtTrace(parent, s.P, -s.V, dist, true);

        if (choices.y < s.transmission)
            return result + PtGlass(s, parent, pairIndex + 1u);
    }

    s.roughness = clamp(s.roughness, 0.04, 1.0);
    s.energyCompensation = PtEnergyCompensation(max(dot(s.N, s.V), 0.001), s.roughness, s.F0);
#ifdef LIVE_PATH_TRACING
    if (useReservoir)
        result += PtResamplePanels(s, parent.previousXYW);
#endif

    result += RT_LightOpaque(s.P, s.origin, s.N, s.V, s.albedo, s.metallic, s.roughness,
                             s.F0, 1.0, 0.0.xx, s.energyCompensation, useReservoir);

    if (parent.depth >= 3u)
        return result;

    float3 L;
    float3 weight = PtScatter(s, pairIndex + 1u, L);
    if (any(weight > 0.0) && all(isfinite(weight)))
        result += weight * PtTrace(parent, s.origin, L, dist);

    [branch]
    if (splitCoverage)
        return lerp(PtTrace(parent, s.P, -s.V, dist, true), result, s.coverage);

    return result;
}
