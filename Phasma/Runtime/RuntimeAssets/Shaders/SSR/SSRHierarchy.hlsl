[[vk::binding(10, 0)]] Texture2D<float> Near4;
[[vk::binding(11, 0)]] Texture2D<float> Near16;
[[vk::binding(12, 0)]] Texture2D<float4> PreviousReflection;
[[vk::binding(13, 0)]] Texture2D<float4> PreviousSurface;
[[vk::binding(14, 0)]] Texture2D<float2> Velocity;
[[vk::binding(15, 0)]] Texture2D<float4> LocalIrradiance;
[[vk::binding(16, 0)]] Texture2D<float> Near64;

struct ReflectionOutput
{
    float4 color : SV_Target0;
    float4 radiance : SV_Target1;
    float4 surface : SV_Target2;
};

float4 ValidateHit(uint2 cell, float2 size, float nearZ, float entry, float3 direction, bool ortho, float t)
{
    float2 hitUV = (float2(cell) + 0.5) / size;
    float sceneZ = GetPosFromUV(hitUV, nearZ, cb_invProj).z;
    float rayZ = GetPosFromUV(hitUV, saturate(entry), cb_invProj).z;
    float scale = ortho ? abs(cb_invProj[1][1]) : abs(sceneZ);
    float error = max(rayZ - sceneZ, 0) / (cb_march.y * (1 + scale));
    float3 n = Normal.Load(int3(cell, 0)).xyz * 2 - 1;
    float facing = -dot(mul(float4(n, 0), cb_view).xyz, direction);
    float2 border = min(hitUV, 1 - hitUV);
    float confidence = saturate(1 - error) * saturate(5 * facing);
    confidence *= smoothstep(0, 0.1, min(border.x, border.y)) * smoothstep(1, 4, t);
    if (confidence > 0)
        return float4(Color.Load(int3(cell, 0)).rgb, confidence);

    return 0;
}

float4 TraceHierarchy(float3 position, float3 direction, float2 uv, bool ortho)
{
    uint width, height;
    Depth.GetDimensions(width, height);
    float2 size = float2(width, height);
    float3 end = position + direction * (ortho ? 1 : min(1, position.z * 0.5));
    float4 clip = mul(float4(end, 1), cb_projection);
    float4 start = mul(float4(position, 1), cb_projection);
    if (clip.w <= 0)
        return 0;

    float2 pixels = (NdcToUv(clip.xy / clip.w) - uv) * size;
    float extent = max(abs(pixels.x), abs(pixels.y));
    if (extent < 1e-5)
        return 0;

    // Device Z is linear along the projected line, even in perspective.
    float2 step = pixels / extent;
    float origin = OrderedDepth(start.z / start.w);
    float slope = (OrderedDepth(clip.z / clip.w) - origin) / extent;
    float t = 1.01;
    uint tile = 1;
    float3 incident = ortho ? float3(0, 0, 1) : normalize(position);
    int budget = int(lerp(float(SSR_MIN_LOOPS), cb_march.x, saturate(dot(direction, incident))));
    for (int i = 0; i < budget; ++i)
    {
        float2 p = uv * size + step * t;
        float z = origin + slope * t;
        if (any(p < 0) || any(p >= size) || z <= 0 || z > 1)
            break;

        uint2 cell = uint2(p) / tile;
        float2 edge = (float2(cell) + float2(step >= 0)) * tile;
        float2 d = abs(edge - p) / max(abs(step), 1e-8);
        float next = t + min(d.x, d.y);
        float exitZ = origin + slope * next;
        float nearZ;
        if (tile == 64)
            nearZ = Near64.Load(int3(cell, 0));
        else if (tile == 16)
            nearZ = Near16.Load(int3(cell, 0));
        else if (tile == 4)
            nearZ = Near4.Load(int3(cell, 0));
        else
            nearZ = OrderedDepth(Depth.Load(int3(cell, 0)).r);

        if (nearZ > 0 && min(z, exitZ) <= nearZ)
        {
            if (tile > 1)
            {
                // In reverse Z, no child can intersect before the tile's nearest surface.
                if (z > nearZ && slope < 0)
                    t = min(next, t + (z - nearZ) / -slope);

                tile /= 4;
                continue;
            }

            float4 candidate = ValidateHit(cell, size, OrderedDepth(nearZ), OrderedDepth(max(z, exitZ)), direction, ortho, t);
            if (candidate.a > 0)
                return candidate;
        }

        t = next + 0.001;
        uint parent = min(tile * 4, 64u);
        if (any(floor((uv * size + step * t) / parent) != floor(p / parent)))
            tile = parent;
    }

    return 0;
}

// Octahedral world normal, signed view Z, material roughness.
float4 Surface(float3 n, float z, float roughness)
{
    n /= max(dot(abs(n), 1.0.xxx), 1e-6);
    float2 oct = n.z >= 0 ? n.xy : (1 - abs(n.yx)) * sign(n.xy + 1e-8);
    return float4(oct, clamp(z, -65504, 65504), roughness);
}

float4 ResolveReflection(float2 uv, float4 hit, float4 surface, float3 position, float adjacent)
{
    if (pc.historyValid == 0)
        return hit;

    uint width, height;
    Depth.GetDimensions(width, height);
    float2 size = float2(width, height);
    float4 previousPosition = mul(float4(position, 1), cb_toPreviousView);
    float4 clip = mul(previousPosition, cb_projection);
    if (clip.w <= 0)
        return hit;

    float2 motion = NdcToUv(clip.xy / clip.w) - uv;
    if (cb_march.w > 0)
        motion = Velocity.Load(int3(uint2(uv * size), 0)) * 0.5;

    float2 prevUV = uv + motion;
    if (any(prevUV < 0) || any(prevUV >= 1))
        return hit;

    int3 tap = int3(prevUV * size, 0);
    float4 old = PreviousSurface.Load(tap);
    float expected = previousPosition.z;
    if (abs(expected) >= 65504 || abs(old.z) >= 65504)
        return hit;

    float tolerance = cb_projection[3][3] != 0 ? abs(cb_invProj[1][1]) : abs(expected);
    if (abs(old.z - expected) > 0.01 * (1 + tolerance) ||
        any(abs(old.xy - surface.xy) > 0.06) || abs(old.w - surface.w) > 0.04)
        return hit;

    float4 previous = PreviousReflection.Load(tap);
    float feedback = 0.85 * exp(-length(motion * size) * 0.08);
    // A coherent miss on a smooth mirror usually means the reflected object
    // left the view. Retain the old weight for isolated misses and rough lobes.
    if (hit.a <= 0)
        feedback *= 0.35 * max(adjacent, smoothstep(REFLECTION_MIN_ROUGHNESS, 0.35, surface.w));
    else
    {
        float3 change = abs(previous.rgb - hit.rgb) / (previous.rgb + hit.rgb + 0.1);
        float mismatch = max(change.r, max(change.g, change.b));
        feedback *= 1 - hit.a * smoothstep(0.5, 0.95, mismatch);
        previous.rgb = min(previous.rgb, 2 * hit.rgb + 0.1);
    }

    float a = lerp(hit.a, previous.a, feedback);
    float3 rgb = lerp(hit.rgb * hit.a, previous.rgb * previous.a, feedback);
    return float4(rgb / max(a, 1e-5), a);
}
