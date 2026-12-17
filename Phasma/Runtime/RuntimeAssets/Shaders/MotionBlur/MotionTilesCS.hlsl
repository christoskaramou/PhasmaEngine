[[vk::binding(0, 0)]] Texture2D<float4> Velocity;
[[vk::image_format("rgba16f")]][[vk::binding(1, 0)]] RWTexture2D<float4> Tiles;

groupshared uint winners[2];

[numthreads(16, 16, 1)]
void mainCS(uint3 tile : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint width, height;
    Velocity.GetDimensions(width, height);
    uint2 origin = tile.xy * 64u;
    if (origin.x >= width || origin.y >= height)
        return;

    if (lane < 2)
        winners[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();

    uint2 best = 0u;
    for (uint offset = lane; offset < 4096u; offset += 256u)
    {
        uint2 pixel = origin + uint2(offset & 63u, offset >> 6u);
        if (pixel.x >= width || pixel.y >= height)
            continue;

        float2 motion = Velocity.Load(int3(pixel, 0)).xy * float2(width, height);
        float speed2 = dot(motion, motion);
        // Positive floats sort as uint. Reserve twelve mantissa bits for the local pixel index.
        if (speed2 > 0.0 && asuint(speed2) < 0x7f800000u)
        {
            uint axis = abs(motion.y) > abs(motion.x) ? 1u : 0u;
            best[axis] = max(best[axis], (asuint(speed2) & 0xfffff000u) | offset);
        }
    }
    if (best.x != 0u)
        InterlockedMax(winners[0], best.x);
    if (best.y != 0u)
        InterlockedMax(winners[1], best.y);
    GroupMemoryBarrierWithGroupSync();

    if (lane < 2)
    {
        uint winner = winners[lane];
        uint2 pixel = origin + uint2(winner & 63u, (winner >> 6u) & 63u);
        float2 velocity = winner != 0u ? Velocity.Load(int3(pixel, 0)).xy : 0.0;
        Tiles[uint2(tile.x * 2 + lane, tile.y)] = float4(velocity * 0.5, (float2(pixel) + 0.5) / float2(width, height));
    }
}
