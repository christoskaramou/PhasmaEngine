[[vk::binding(20, 1)]] Texture2D<uint4> ptPrevReservoir;
[[vk::binding(21, 1)]] [[vk::image_format("rgba32ui")]] RWTexture2D<uint4> ptNextReservoir;
[[vk::binding(22, 1)]] Texture2D<float4> ptPrevGeometry;

// Rotate the one history writer per tile. Clamp partial tiles to a real surface sample.
uint2 PtRepresentative(uint2 tile, uint frame)
{
    uint2 offset = uint2(frame, frame >> 1u) & 1u;
    return min(tile * 2u + offset, DispatchRaysDimensions().xy - 1u);
}

void PtStoreReservoir(uint2 pixel, uint4 packed)
{
    uint2 tile = pixel / 2u;
    if (all(pixel == PtRepresentative(tile, cb_pathSample)))
        ptNextReservoir[tile] = packed;
}

struct PtReservoir
{
    uint key;
    uint count;
    float sum;
    float density;
    float3 pointWS;
    float3 color;
};

// UV12:12 and panel index8. Reproject the light sample in local space, not world space.
uint PtPanelKey(AreaLight light, uint index, float3 pointWS)
{
    float4 inverseRotation = light.rotation * float4(-1, -1, -1, 1);
    float2 local = RotateVectorByQuat(pointWS - light.position.xyz, inverseRotation).xy;
    uint2 uv = uint2(round(saturate(local / max(light.size.xy, 1e-10) + 0.5) * 4095.0));
    return (index << 24) | (uv.y << 12) | uv.x;
}

void PtStream(inout PtReservoir r, PtSurface s, uint key, float3 pointWS, float factor, float u)
{
    float3 color = RT_ComputeAreaLight(key >> 24, s.P, s.origin, s.N, s.V, s.albedo, s.metallic,
                                       s.roughness, s.F0, 1.0, s.energyCompensation, true, pointWS);
    color = all(isfinite(color)) ? max(color, 0.0) : 0.0.xxx;

    // Keep support even across a moving terminator. The floor cancels in W, not added to radiance.
    float density = max(dot(color, float3(0.2126, 0.7152, 0.0722)), 1e-5);
    float weight = density * factor;
    if (!(weight > 0.0 && isfinite(r.sum + weight)))
        return;

    r.sum += weight;
    if (u * r.sum < weight)
    {
        r.key = key;
        r.density = density;
        r.pointWS = pointWS;
        r.color = color;
    }
}

void PtReuse(inout PtReservoir r, PtSurface s, uint2 packed, uint parity, uint limit, float u)
{
    uint count = min(packed.y & 15u, limit);
    if (count == 0u)
        return;

    float W = asfloat(packed.y & ~15u);
    if (W == 0.0)
    {
        // A stream consisting entirely of null glossy proposals still contributes M.
        r.count += count;
        return;
    }

    uint index = packed.x >> 24;
    if (index >= cb_numAreaLights || (index & 1u) != parity || !isfinite(W) || W < 0.0)
        return;

    AreaLight light = LoadAreaLight(index);
    float2 uv = float2(packed.x & 4095u, (packed.x >> 12) & 4095u) / 4095.0;
    float3 local = float3((uv - 0.5) * light.size.xy, 0.0);
    float3 pointWS = light.position.xyz + RotateVectorByQuat(local, light.rotation);
    r.count += count;
    PtStream(r, s, packed.x, pointWS, W * count, u);
}

uint4 PtReadHistory(int2 pixel, float depth, float3 normal)
{
    if (any(pixel < 0) || any(pixel >= int2(DispatchRaysDimensions().xy)))
        return 0u.xxxx;

    uint2 tile = uint2(pixel) / 2u;
    float4 g = ptPrevGeometry[PtRepresentative(tile, cb_pathSample - 1u)];
    float len = length(g.xyz);
    bool compatible = abs(g.w - depth) <= depth * 0.015 && dot(g.xyz, normal) > 0.93 * len;
    if (!compatible || len > 1.05)
        return 0u.xxxx;

    return ptPrevReservoir[tile];
}

float3 PtPanelStratum(PtSurface s, uint parity, uint seed, uint2 temporal, uint2 spatial, out uint2 packed)
{
    PtReservoir r = (PtReservoir)0;
    uint panels = (cb_numAreaLights + 1u - parity) / 2u;
    [loop]
    for (uint i = 0u; i < 4u; ++i)
    {
        ++r.count;
        uint slot = min(uint(ProbeRandom(seed + i) * panels), panels - 1u);
        uint index = parity + slot * 2u;
        AreaLight light = LoadAreaLight(index);
        float3 forward = normalize(RotateVectorByQuat(float3(0, 0, -1), light.rotation));
        float3 pointWS;
        float2 u = PtCameraPair(15u + parity + i * 2u);
        float ratio = PtPanel(light, s.P, s.N, s.V, forward, s.roughness, u, pointWS);
        if (ratio > 0.0)
        {
            uint key = PtPanelKey(light, index, pointWS);
            PtStream(r, s, key, pointWS, panels * ratio, ProbeRandom(seed + 4u + i));
        }
    }

    PtReuse(r, s, temporal, parity, 4u, ProbeRandom(seed + 8u));
    PtReuse(r, s, spatial, parity, 2u, ProbeRandom(seed + 9u));

    float W = r.density > 0.0 ? r.sum / (r.count * r.density) : 0.0;
    W = isfinite(W) ? W : 0.0;
    packed = uint2(r.key, (asuint(W) & ~15u) | r.count);
    if (W <= 0.0 || !any(r.color > 0.0))
        return 0.0.xxx;

    return r.color * W * TraceAreaShadow(s.origin, r.pointWS);
}

float3 PtResamplePanels(PtSurface s, float3 previous)
{
    uint2 p = DispatchRaysIndex().xy;
    uint2 size = DispatchRaysDimensions().xy;
    uint seed = ProbeHash(p.x + p.y * size.x + ProbeHash(cb_pathSample));
    uint4 temporal = 0u.xxxx;
    uint4 spatial = 0u.xxxx;
    if (cb_pathSample != 0u && previous.z > 0.0 && previous.z <= 65504.0)
    {
        float2 uv = RT_PreviousNdc(previous) * 0.5 + 0.5;
        if (all(uv >= 0.0) && all(uv < 1.0))
        {
            int2 q = int2(uv * size);
            int2 offset = int2(float2(ProbeRandom(seed + 20u), ProbeRandom(seed + 21u)) * 7.0) - 3;
            temporal = PtReadHistory(q, previous.z, s.N);
            if (any((q + offset) / 2 != q / 2))
                spatial = PtReadHistory(q + offset, previous.z, s.N);
        }
    }

    uint4 packed = 0u.xxxx;
    float3 color = PtPanelStratum(s, 0u, seed, temporal.xy, spatial.xy, packed.xy);
    if (cb_numAreaLights > 1u)
        color += PtPanelStratum(s, 1u, seed + 10u, temporal.zw, spatial.zw, packed.zw);

    PtStoreReservoir(p, packed);
    return color;
}
