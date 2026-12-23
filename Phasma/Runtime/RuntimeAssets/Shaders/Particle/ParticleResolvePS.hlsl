#include "../Common/Structures.hlsl"

[[vk::binding(0, 0)]] Texture2D<float4> emission;
[[vk::binding(1, 0)]] Texture2D<float> depth;

struct ResolveParams
{
    float2 jitter;
    // Depth difference at which a tap stops counting: a share of the depth (perspective) plus a fixed step (orthographic).
    float relativeTolerance;
    float absoluteTolerance;
};
[[vk::push_constant]] ResolveParams resolveParams;

// Bilinear upsample of the half-resolution emission that keeps each surface's particles on that surface.
PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    uint width, height;
    emission.GetDimensions(width, height);
    float2 size = float2(width, height);
    int2 last = int2(width, height) - 1;

    float2 jitter = resolveParams.jitter * size;
    int2 centre = clamp(int2(input.uv * size + jitter), int2(0, 0), last);
    float centreDepth = depth.Load(int3(centre, 0));
    float tolerance = max(1e-6, centreDepth * resolveParams.relativeTolerance + resolveParams.absoluteTolerance);

    float2 position = input.uv * size - 0.5;
    float2 fraction = frac(position);
    float3 sum = 0.0;
    float total = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        int2 delta = int2(i & 1, i >> 1);
        int2 pixel = clamp(int2(floor(position)) + delta, int2(0, 0), last);
        int2 surface = clamp(int2(float2(pixel) + 0.5 + jitter), int2(0, 0), last);
        float tapDepth = depth.Load(int3(surface, 0));

        float2 bilinear = lerp(1.0 - fraction, fraction, float2(delta));
        float weight = bilinear.x * bilinear.y * saturate(1.0 - abs(tapDepth - centreDepth) / tolerance);
        sum += emission.Load(int3(pixel, 0)).rgb * weight;
        total += weight;
    }

    PS_OUTPUT_Color output;
    output.color = float4(sum / max(total, 1e-6), 1.0);
    return output;
}
