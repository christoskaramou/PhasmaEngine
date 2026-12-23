#include "DOF.hlsl"

// One group per tile: packs each pixel's colour with its inverse depth, so a gather tap is one fetch, and writes the
// tile's largest blur radius.
[[vk::binding(0, 0)]] Texture2D<float4> Frame;
[[vk::binding(1, 0)]] Texture2D<float> Depth;
[[vk::binding(2, 0)]] Texture2D<float> TransparentDepth;
[[vk::image_format("rgba16f")]][[vk::binding(3, 0)]] RWTexture2D<float4> Packed;
[[vk::image_format("r32f")]][[vk::binding(4, 0)]] RWTexture2D<float> Tiles;
[[vk::binding(5, 0)]] Texture2D<float> OpaqueDepth;

[[vk::push_constant]] ConstantBuffer<DOFParams> pc;

groupshared uint g_tileRadius;

// Depth is jittered and can be at the render scale, while the frame is neither.
float2 DepthPosition(Texture2D<float> tex, uint2 pixel, float2 frameSize)
{
    uint width, height;
    tex.GetDimensions(width, height);
    const float2 size = float2(width, height);
    return clamp(((float2(pixel) + 0.5) / frameSize + pc.jitter) * size, 0.5, size - 0.5);
}

float LoadDepth(Texture2D<float> tex, uint2 pixel, float2 frameSize)
{
    return tex.Load(int3(DepthPosition(tex, pixel, frameSize), 0));
}

// The perspective projection is infinite reverse-Z (d = near / z), so d / near is the inverse view depth.
float InverseDepth(uint2 pixel, float2 frameSize)
{
    float d = LoadDepth(Depth, pixel, frameSize);

    // The forward pass writes depth for its own surfaces, faint panes included: when it ran, take the scene depth
    // from before it, and the transparent surfaces that hide what is behind them, which it leaves in TransparentDepth.
    if ((pc.flags & DOF_TRANSPARENT_DEPTH) != 0u)
    {
        const float opaque = LoadDepth(OpaqueDepth, pixel, frameSize);
        d = max(opaque, LoadDepth(TransparentDepth, pixel, frameSize));
    }

    return d / pc.nearPlane;
}

// A reconstructed colour can include foreground that the nearest depth texel misses.
// Check the adjacent display samples towards the other side of the depth footprint.
// Keep the original focus sample and never expand an in-focus silhouette.
float ResolveNearDepth(uint2 pixel, uint2 size, float depth, float focus, float scale)
{
    uint width, height;
    Depth.GetDimensions(width, height);
    if (width >= size.x && height >= size.y)
        return depth;

    if (depth > focus || all(pixel == size / 2))
        return depth;

    float2 st = DepthPosition(Depth, pixel, float2(size));
    int2 stepDir = int2(sign(frac(st) - 0.5));
    uint2 adjacent = uint2(clamp(int2(pixel) + stepDir, 0, int2(size) - 1));
    float nearDepth = max(InverseDepth(uint2(adjacent.x, pixel.y), float2(size)),
                          InverseDepth(uint2(pixel.x, adjacent.y), float2(size)));
    nearDepth = max(nearDepth, InverseDepth(adjacent, float2(size)));

    if (nearDepth > focus && BlurRadius(nearDepth, focus, scale, pc) >= 2.0)
        return nearDepth;

    return depth;
}

[numthreads(DOF_TILE, DOF_TILE, 1)] void mainCS(uint3 pixel : SV_DispatchThreadID,
                                                uint3 tile : SV_GroupID,
                                                uint index : SV_GroupIndex)
{
    if (index == 0)
        g_tileRadius = 0;

    GroupMemoryBarrierWithGroupSync();

    uint width, height;
    Packed.GetDimensions(width, height);
    const float2 frameSize = float2(width, height);

    if (pixel.x < width && pixel.y < height)
    {
        float inverseDepth = InverseDepth(pixel.xy, frameSize);

        if ((pc.flags & DOF_PERSPECTIVE) != 0u)
        {
            const float inverseFocus = InverseFocus(InverseDepth(uint2(width, height) / 2, frameSize), pc);
            const float scale = BlurPerInverseDepth(inverseFocus, pc);
            inverseDepth = ResolveNearDepth(pixel.xy, uint2(width, height), inverseDepth, inverseFocus, scale);
            const float radius = BlurRadius(inverseDepth, inverseFocus, scale, pc);
            InterlockedMax(g_tileRadius, asuint(radius)); // non-negative floats order like their bits
        }

        Packed[pixel.xy] = float4(Frame.Load(int3(pixel.xy, 0)).rgb, inverseDepth);
    }

    GroupMemoryBarrierWithGroupSync();

    if (index == 0)
        Tiles[tile.xy] = asfloat(g_tileRadius);
}
