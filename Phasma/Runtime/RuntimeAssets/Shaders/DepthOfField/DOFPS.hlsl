#include "DOFGather.hlsl"

[[vk::binding(2, 0)]] Texture2D<float4> HalfGather;

float3 Composite(int2 pixel, float4 centre, int2 size)
{
    if (Reach.Load(int3(pixel / DOF_TILE, 0)) == 0.0)
        return centre.rgb;

    float focus = InverseFocus(Packed.Load(int3(size / 2, 0)).a, pc);
    float radius = BlurRadius(centre.a, focus, BlurPerInverseDepth(focus, pc), pc);
    if (radius < 2.0)
        return DepthOfField(pixel, centre, size);

    float3 sum = 0.0;
    float total = 0.0;
    float2 fraction = float2(pixel & 1) * 0.5;
    for (int i = 0; i < 4; ++i)
    {
        int2 delta = int2(i & 1, i >> 1);
        int2 at = min(pixel / 2 + delta, (size - 1) / 2);
        float4 tap = HalfGather.Load(int3(at, 0));
        float2 w = lerp(1.0 - fraction, fraction, float2(delta));
        float tolerance = max(1e-6, centre.a * 0.02);
        float weight = w.x * w.y * saturate(1.0 - abs(tap.a - centre.a) / tolerance);
        sum += weight * tap.rgb;
        total += weight;
    }

    // Subpixel silhouettes may have no matching half-resolution sample.
    if (total < 0.25)
        return DepthOfField(pixel, centre, size);

    return sum / total;
}

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    uint width, height;
    Packed.GetDimensions(width, height);
    const int2 size = int2(width, height);
    const int2 pixel = min(int2(input.uv * float2(size)), size - 1);
    const float4 centre = Packed.Load(int3(pixel, 0));

    // The pipeline writes colour only: the display target keeps its alpha.
    PS_OUTPUT_Color output;
    output.color = float4(lerp(centre.rgb, Composite(pixel, centre, size), saturate(pc.blend)), 1.0);

    return output;
}
