#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/IBL.hlsl"
#include "../GlobalIllumination/ReflectionSampling.hlsl"

// Sampler Declarations
TexSamplerDecl(0, 0, Color)
TexSamplerDecl(1, 0, Depth)
TexSamplerDecl(2, 0, Normal)
TexSamplerDecl(3, 0, MetallicRoughness)
TexSamplerDecl(4, 0, Albedo)
CubeSamplerDecl(6, 0, Cube)
TexSamplerDecl(7, 0, LutIBL)
TexSamplerDecl(8, 0, Ssao)
TexSamplerDecl(9, 0, Transparency)

struct PushConstants_SSRBlend
{
    float blend;
    uint historyValid;
    float probeIntensity;
    uint linearColor; // albedo target holds sRGB-encoded albedo
};
[[vk::push_constant]] ConstantBuffer<PushConstants_SSRBlend> pc;

// Camera Buffer
[[vk::binding(5, 0)]] cbuffer Camera : register(b5, space0)
{
    float4 cb_camPos;
    float4 cb_camFront;
    float4 cb_env; // LightPass's IBL intensity (0 = IBL off), fog density, fog start and cb_ssao AO flags
    float4 cb_march; // x: maximum steps, y: thickness coefficient, z: stochastic phase or zero
    float4x4 cb_projection;
    float4x4 cb_view;
    float4x4 cb_invProj;
    float4x4 cb_toPreviousView;
}

// Only orthographic cameras support a forward depth range.
float OrderedDepth(float depth)
{
    return cb_projection[3][3] != 0 && cb_projection[2][2] > 0 ? 1 - depth : depth;
}

static const int SSR_MIN_LOOPS = 5;

float2 GetUVFromViewPos(float3 view_position)
{
    float4 clip = mul(float4(view_position, 1.0), cb_projection);
    return NdcToUv(clip.xy / clip.w);
}

#include "SSRHierarchy.hlsl"

static const float SSR_MISS = 65536;
static const int SSR_REFINEMENTS = 6;
static const int SSR_MAX_CANDIDATES = 2;
static const float SSR_MIN_SHARE = 1.0 / 255; // less cannot change an 8-bit level of a white reflection
static const float SSR_MAX_BEND = 1.5; // slope change within a curved surface
static const float SSR_REACH = 4; // pixels in which two hits are the same surface
static const float SSR_CONTACT_PIXELS = 4; // ValidateHit fades nearer hits

// A view-space ray on screen. Device depth is linear in pixels, in perspective and orthographic alike.
struct ScreenRay
{
    float2 origin;
    float2 step; // one pixel along the longer axis
    float depth;
    float slope;
    float length;
    float away; // 1 when the ray continues straight away from the eye, 0 when it returns
};

float RayDepth(ScreenRay ray, float t)
{
    return ray.depth + ray.slope * t;
}

int3 RayPixel(ScreenRay ray, float t)
{
    return int3(ray.origin + ray.step * t, 0);
}

float SurfaceDepth(ScreenRay ray, float t)
{
    return OrderedDepth(Depth.Load(RayPixel(ray, t)).r);
}

// Pixels until a value that changes by step per pixel leaves 0..limit.
float RoomAhead(float value, float step, float limit)
{
    const float room = step > 0 ? limit - value : value;
    return room / max(abs(step), 1e-12);
}

ScreenRay ProjectRay(float3 position, float3 direction, float2 uv, float2 size, bool orthographic)
{
    const float3 ahead = position + direction * (orthographic ? 1 : min(1, position.z * 0.5));
    const float4 from = mul(float4(position, 1), cb_projection);
    const float4 to = mul(float4(ahead, 1), cb_projection);
    const float2 pixels = (NdcToUv(to.xy / to.w) - uv) * size;
    const float extent = max(max(abs(pixels.x), abs(pixels.y)), 1e-5);

    ScreenRay ray;
    ray.origin = uv * size;
    ray.step = pixels / extent;
    ray.depth = OrderedDepth(from.z / from.w);
    ray.slope = (OrderedDepth(to.z / to.w) - ray.depth) / extent;

    const float toBorder = min(RoomAhead(ray.origin.x, ray.step.x, size.x), RoomAhead(ray.origin.y, ray.step.y, size.y));
    const float toDepthLimit = RoomAhead(ray.depth, ray.slope, 1);
    ray.length = max(min(toBorder, toDepthLimit) - 0.01, 0);
    ray.away = saturate(dot(direction, orthographic ? float3(0, 0, 1) : normalize(position)));
    return ray;
}

// Narrows a span whose end lies behind the scene to the pixel where the ray enters it.
float2 RefineSpan(ScreenRay ray, float2 span)
{
    for (int i = 0; i < SSR_REFINEMENTS && span.y - span.x > 1; ++i)
    {
        const float middle = 0.5 * (span.x + span.y);
        if (RayDepth(ray, middle) < SurfaceDepth(ray, middle))
            span.y = middle;
        else
            span.x = middle;
    }

    return span;
}

// Depth change per pixel along one axis of the surface at cell. The smaller side belongs to it, the other may be a silhouette.
float SlopeAlong(int2 cell, int2 axis, float surface)
{
    const float after = abs(OrderedDepth(Depth.Load(int3(cell + axis, 0)).r) - surface);
    const float before = abs(OrderedDepth(Depth.Load(int3(cell - axis, 0)).r) - surface);
    return min(after, before);
}

// How far the surface moves in depth between the two pixels where the ray enters it. A silhouette, which the ray may as well
// pass behind, jumps much more than the surface's own slope, and counts as 0.
float SubpixelDepth(ScreenRay ray, float2 span)
{
    const float before = SurfaceDepth(ray, span.x);
    if (RayDepth(ray, span.x) < before)
        return 0;

    const int2 cell = RayPixel(ray, span.y).xy;
    const int2 moved = abs(cell - RayPixel(ray, span.x).xy);
    const float surface = SurfaceDepth(ray, span.y);
    const float entering = abs(surface - before);
    const float slope = moved.x * SlopeAlong(cell, int2(1, 0), surface) + moved.y * SlopeAlong(cell, int2(0, 1), surface);
    return entering <= SSR_MAX_BEND * slope ? entering : 0;
}

float4 HitInSpan(ScreenRay ray, float2 span, float2 size, float3 direction, bool orthographic)
{
    const float surface = SurfaceDepth(ray, span.y);
    const float nearest = max(RayDepth(ray, span.x), RayDepth(ray, span.y));
    const float farthest = min(RayDepth(ray, span.x), RayDepth(ray, span.y));
    if (farthest > surface)
        return 0;

    const uint2 cell = RayPixel(ray, span.y).xy;
    const float entry = OrderedDepth(nearest + SubpixelDepth(ray, span));
    const float contact = max(span.y, SSR_CONTACT_PIXELS); // the facing test already rejects the ray's own surface
    return ValidateHit(cell, size, OrderedDepth(surface), entry, direction, orthographic, contact);
}

// Where the ray enters the scene around t: between start and t, or in the few pixels after t.
float2 SpanAround(ScreenRay ray, float start, float t)
{
    const bool behind = RayDepth(ray, t) < SurfaceDepth(ray, t);
    return behind ? float2(start, t) : float2(t, min(t + SSR_REACH, ray.length));
}

float4 HitNear(ScreenRay ray, float t, float2 size, float3 direction, bool orthographic)
{
    if (t >= ray.length)
        return 0;

    return HitInSpan(ray, RefineSpan(ray, SpanAround(ray, max(t - SSR_REACH, 0), t)), size, direction, orthographic);
}

// Where a receding ray in front of a surface comes down to its depth. The surface may end before the next sample.
float DistanceToDepth(ScreenRay ray, float t, float surface)
{
    return ray.slope < 0 ? t + (surface - RayDepth(ray, t)) / ray.slope : SSR_MISS;
}

struct ScreenHit
{
    float4 color; // rgb and confidence
    float distance; // in pixels, SSR_MISS without a hit
};

// The four rays of a quad sample between each other, so each needs less than the whole budget.
int StepCount(ScreenRay ray)
{
    return int((10 + 0.3 * cb_march.x) * lerp(0.5, 1, ray.away));
}

// The first surface the ray enters, by even steps over its whole path on screen.
ScreenHit MarchRay(ScreenRay ray, float phase, float2 size, float3 direction, bool orthographic)
{
    const int steps = StepCount(ray);
    const float stride = ray.length / steps;
    ScreenHit hit = {0.0.xxxx, SSR_MISS};
    int candidates = 0;
    float previous = 0;
    bool wasInFront = true;
    [loop]
    for (int i = 0; i < steps && candidates < SSR_MAX_CANDIDATES; ++i)
    {
        const float t = (i + phase) * stride;
        const float surface = SurfaceDepth(ray, t);
        const bool inFront = RayDepth(ray, t) >= surface;
        const bool enters = !inFront && (wasInFront || RayDepth(ray, previous) >= surface);
        const float landing = DistanceToDepth(ray, t, surface);
        const bool lands = inFront && landing < min(t + stride, ray.length);
        [branch]
        if (enters || lands)
        {
            const float2 span = RefineSpan(ray, enters ? float2(previous, t) : SpanAround(ray, t, landing));
            hit.color = HitInSpan(ray, span, size, direction, orthographic);
            hit.distance = span.y;
            if (hit.color.a > 0)
                return hit;

            candidates += enters;
        }

        previous = t;
        wasInFront = inFront;
    }

    hit.color = 0;
    hit.distance = SSR_MISS;
    return hit;
}

// Neighbour values of a 2x2 pixel quad. Derivatives need every pixel of the quad to get here.
float4 AcrossX(float4 value, float2 toNeighbour)
{
    return value + toNeighbour.x * ddx_fine(value);
}

float4 AcrossY(float4 value, float2 toNeighbour)
{
    return value + toNeighbour.y * ddy_fine(value);
}

float NearestInQuad(float distance, float2 toNeighbour)
{
    const float nearest = min(distance, AcrossX(distance, toNeighbour).x);
    return min(nearest, AcrossY(nearest, toNeighbour).x);
}

// Drops a hit that no neighbour in the quad shares, and fills a gap or a weak hit between two stronger ones.
// Plain arithmetic: behind a branch, compilers move the colour derivatives into it, where they are undefined.
float4 AgreeInQuad(float4 hit, float2 toNeighbour)
{
    const float visible = 1e-3; // above the rounding of the derivatives
    const float4 beside = AcrossX(hit, toNeighbour);
    const float4 above = AcrossY(hit, toNeighbour);
    const float isGap = min(beside.a, above.a) > 2 * hit.a + visible;
    const float isShared = max(beside.a, above.a) > visible;
    return isShared * lerp(hit, 0.5 * (beside + above), isGap);
}

// The pixels of a quad sample their rays at different places and share the nearest hit, which quarters the gaps.
float4 ScreenSpaceReflections(float3 position, float3 direction, bool orthographic, float2 uv, bool reflects)
{
    uint width, height;
    Depth.GetDimensions(width, height);
    const float2 size = float2(width, height);
    const uint2 odd = uint2(uv * size) & 1;
    const float2 toNeighbour = 1 - 2 * float2(odd);
    const float phases[4] = {0.25, 0.75, 1, 0.5};

    const ScreenRay ray = ProjectRay(position, direction, uv, size, orthographic);
    ScreenHit own = {0.0.xxxx, SSR_MISS};
    if (reflects)
        own = MarchRay(ray, phases[odd.y * 2 + odd.x], size, direction, orthographic);

    const float nearest = NearestInQuad(own.distance, toNeighbour);
    float4 hit = own.color;
    [branch]
    if (reflects && nearest + SSR_REACH < own.distance)
    {
        const float4 nearer = HitNear(ray, nearest, size, direction, orthographic);
        if (2 * nearer.a > hit.a)
            hit = nearer;
    }

    return AgreeInQuad(hit, toNeighbour);
}

// LightingPS's specular occlusion from the AO target; cb_env.w holds its cb_ssao flags (2 = GTAO, 8 = bent normals).
float SpecularOcclusion(float2 uv, float3 R, float roughness, bool transparent)
{
    uint flags = uint(cb_env.w);
    if (flags == 0u || transparent)
        return 1.0f;

    float4 ao = SampleAO(Ssao, sampler_Ssao, uv);
    if ((flags & 2u) == 0u)
        return ao.r;

    float3 bentNormal = ao.rgb * 2.0f - 1.0f;
    if ((flags & 8u) == 0u || dot(bentNormal, bentNormal) <= 1e-6f)
        return ao.a;

    return ComputeBentSpecularOcclusion(R, normalize(bentNormal), ao.a, roughness);
}

// The weight LightPass gives its cubemap specular (ImageBasedLighting's Fr and specular occlusion, then
// LightingPS's transmission and fog lerps); a reflection that replaces the cubemap carries the same weight.
float3 SpecularWeight(float2 uv, float3 position, float3 N, float3 V, float3 R, float4 metRough, float4 albedo)
{
    float roughness = metRough.g;
    float3 F0       = lerp(0.04f, albedo.rgb, metRough.b);
    float NdV       = clamp(dot(N, V), 0.001f, 1.0f);
    float2 envBRDF  = LutIBL.SampleLevel(sampler_LutIBL, float2(NdV, roughness), 0.0f).xy;
    float E_spec    = envBRDF.x + envBRDF.y;
    float3 Fr       = (F0 * envBRDF.x + envBRDF.y) * (1.0f + F0 * (1.0f / max(E_spec, 0.001f) - 1.0f));

    // Match LightTransparent's discard and source alpha; opaque cutouts contribute at full weight.
    bool transparent    = Transparency.SampleLevel(sampler_Transparency, uv, 0.0f).r >= 0.5f;
    float opacity       = transparent ? albedo.a : 1.0f;
    float specOcclusion = SpecularOcclusion(uv, R, roughness, transparent) * metRough.r;
    float transmission  = 1.0f - saturate(metRough.a) * 0.8f;
    float fog           = exp(-max(length(position) - cb_env.z, 0.0f) * cb_env.y);

    return Fr * specOcclusion * transmission * fog * opacity;
}

// World space, for the cubemap: cb_view's rotation is orthonormal, so multiplying from the left inverts it.
float3 TowardsEye(float3 incident, bool orthographic)
{
    return orthographic ? normalize(-cb_camFront.xyz) : normalize(mul((float3x3)cb_view, -incident));
}

// ImageBasedLighting's prefiltered cubemap sample, times the IBL intensity LightPass applies.
float3 CubeSpecular(float3 R, float roughness)
{
    float width, height, levels;
    Cube.GetDimensions(0, width, height, levels);

    return Cube.SampleLevel(sampler_Cube, R, roughness * max(0.0f, levels - 1.0f)).rgb * cb_env.x;
}

// Gather outgoing light before SSR writes it. Reject separated layers and occluded chords.
float3 ScreenBounce(float2 uv, float3 position, float3 normal, float scale)
{
    uint width, height;
    Depth.GetDimensions(width, height);
    float2 size = float2(width, height);
    float3 sum = 0;
    [unroll]
    for (uint i = 0; i < 8; ++i)
    {
        float angle = i * 2.399963;
        float2 offset = float2(cos(angle), sin(angle)) * ((i + 1) * 0.006 * height) / size;
        float2 source = uv + offset;
        if (any(source <= 0) || any(source >= 1))
            continue;

        int3 tap = int3(source * size, 0);
        float depth = Depth.Load(tap).r;
        if (OrderedDepth(depth) == 0 || Transparency.Load(tap).r >= 0.5)
            continue;

        float3 delta = GetPosFromUV(source, depth, cb_invProj) - position;
        float distance = length(delta);
        float3 L = delta / max(distance, 1e-5);
        float cosine = saturate(dot(normal, L));
        if (cosine == 0 || distance > scale * 0.25)
            continue;

        float3 mid = position + 0.5 * delta;
        float2 midUV = GetUVFromViewPos(mid);
        float z = Depth.Load(int3(midUV * size, 0)).r;
        if (OrderedDepth(z) > 0 && GetPosFromUV(midUV, z, cb_invProj).z < mid.z - scale * 0.002)
            continue;

        float3 n = Normal.Load(tap).xyz * 2 - 1;
        float facing = saturate(-dot(mul(float4(n, 0), cb_view).xyz, L));
        sum += Color.Load(tap).rgb * cosine * facing * saturate(1 - distance * 4 / scale);
    }

    return sum / 8;
}

// Main Pixel Shader
#ifdef SSR_ULTRA
typedef ReflectionOutput PassOutput;
#else
typedef PS_OUTPUT_Color PassOutput;
#endif
PassOutput mainPS(PS_INPUT_UV input)
{
    PassOutput output = (PassOutput)0;

    float4 albedo            = Albedo.Sample(sampler_Albedo, input.uv);
    if (pc.linearColor != 0)
        albedo.rgb = SrgbToLinear(albedo.rgb);
    float4 color             = Color.Sample(sampler_Color, input.uv);
    float depth              = DepthAt(Depth, sampler_Depth, input.uv);

    output.color = color;
    const bool sky = OrderedDepth(depth) == 0.0;
#ifdef SSR_ULTRA
    output.surface.w = -1;
#endif

    float3 position = float3(0, 0, 1);
    float3 worldNormal = float3(0, 0, 1);
    float4 metallicRoughness = 0;
    if (!sky)
    {
        position = GetPosFromUV(input.uv, depth, cb_invProj);
        worldNormal = normalize(Normal.SampleLevel(sampler_Normal, input.uv, 0).xyz * 2.0 - 1.0);
        metallicRoughness = MetallicRoughness.SampleLevel(sampler_MetallicRoughness, input.uv, 0);
    }

    float3 normal = normalize(mul(float4(worldNormal, 0.0), cb_view).xyz);
    float roughness = metallicRoughness.g;

    bool orthographic = cb_projection[3][3] != 0.0f;
    if (!sky && cb_camPos.w > 0 && Transparency.SampleLevel(sampler_Transparency, input.uv, 0).r < 0.5)
    {
        float scale = orthographic ? abs(cb_invProj[1][1]) : abs(position.z);
        float diffuse = (1 - metallicRoughness.b) * (1 - metallicRoughness.a) * metallicRoughness.r;
        color.rgb += ScreenBounce(input.uv, position, normal, scale) * albedo.rgb * diffuse * cb_camPos.w;
        output.color = color;
    }

    // Fades reflections out towards fully rough surfaces, which would pay for a ray that adds nothing.
    const float reflectivity = (1.0f - roughness) * saturate(pc.blend);
    float3 incident = orthographic ? float3(0.0f, 0.0f, 1.0f) : normalize(position);
    float3 reflection = reflect(incident, normalize(normal));
    bool stochastic = !sky && cb_march.z > 0.0 && roughness > REFLECTION_MIN_ROUGHNESS;
    if (stochastic)
    {
        uint width, height;
        Depth.GetDimensions(width, height);
        uint2 pixel = uint2(input.uv * float2(width, height));
        float2 random = ReflectionRandom(pixel, uint(cb_march.z));
        reflection = ReflectionSample(normal, -incident, roughness, random).xyz;
    }

#ifdef SSR_ULTRA
    float4 hit = 0;
    if (!sky && roughness < 1.0f && dot(normal, reflection) > 0)
        hit = TraceHierarchy(position, reflection, input.uv, orthographic);

    // A missed stochastic ray can have a hit next door. Evaluate the quad
    // before sky pixels leave; for a miss the derivatives are the adjacent confidences.
    const float adjacent = saturate(abs(ddx_fine(hit.a)) + abs(ddy_fine(hit.a)));
    if (sky)
        return output;

    output.surface = Surface(worldNormal, position.z, roughness);
    bool glass = Transparency.SampleLevel(sampler_Transparency, input.uv, 0).r >= 0.5;
    if (glass)
        output.surface.w = -1;

    // A stationary receiver does not imply a stationary reflected object.
    // Deterministic rays already have the current answer, including misses.
    if (!glass && stochastic)
        hit = ResolveReflection(input.uv, hit, output.surface, position, adjacent);

    output.radiance = hit;
    // Screen probes supply cosine-integrated irradiance, suitable only for broad glossy lobes.
    // The unclaimed fraction keeps LightPass's prefiltered sky.
    if (!glass && pc.probeIntensity > 0)
    {
        uint w, h;
        LocalIrradiance.GetDimensions(w, h);
        float4 probe = LocalIrradiance.Load(int3(input.uv * float2(w, h), 0));
        float local = (1 - hit.a) * saturate(probe.a) * smoothstep(0.35, 0.85, roughness);
        hit.rgb = (hit.rgb * hit.a + local * probe.rgb * (pc.probeIntensity / PI)) / max(hit.a + local, 1e-5);
        hit.a += local;
    }
#else
    const float3 toEye = TowardsEye(incident, orthographic);
    const float3 mirror = reflect(-toEye, worldNormal);
    const float3 share = reflectivity * SpecularWeight(input.uv, position, worldNormal, toEye, mirror, metallicRoughness, albedo);
    const bool reflects = !sky && any(share > SSR_MIN_SHARE);
    float4 hit = ScreenSpaceReflections(position, reflection, orthographic, input.uv, reflects);
#endif
    float confidence = hit.a * reflectivity;
    if (confidence <= 0.0f)
        return output;

    float3 V = TowardsEye(incident, orthographic);
    float3 R = reflect(-V, worldNormal);

    // Replace, not add: the hit swaps out the cubemap specular LightPass wrote, in proportion to its confidence
    float3 weight      = SpecularWeight(input.uv, position, worldNormal, V, R, metallicRoughness, albedo);
    float3 replacement = weight * (hit.rgb - CubeSpecular(R, roughness));
    output.color.rgb   = max(color.rgb + confidence * replacement, 0.0f);

    return output;
}
