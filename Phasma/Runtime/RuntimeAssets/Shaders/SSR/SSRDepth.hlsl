[[vk::binding(0, 0)]] Texture2D<float> SceneDepth;
[[vk::binding(1, 0)]] RWTexture2D<float> Near4;
[[vk::binding(2, 0)]] RWTexture2D<float> Near16;

[[vk::binding(3, 0)]] RWTexture2D<float> Near64;

struct DepthOrder
{
    uint forward;
};
[[vk::push_constant]] ConstantBuffer<DepthOrder> order;

groupshared float nearest[256];

// Final receiver depth, not the earlier culling pyramid (which stores farthest depth).
[numthreads(16, 16, 1)]
void mainCS(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    uint width, height;
    SceneDepth.GetDimensions(width, height);
    uint2 base = id.xy * 4;
    float z = 0;
    [unroll]
    for (uint y = 0; y < 4; ++y)
    {
        [unroll]
        for (uint x = 0; x < 4; ++x)
        {
            uint2 p = base + uint2(x, y);
            if (any(p >= uint2(width, height)))
                continue;

            if (order.forward != 0)
                z = max(z, 1 - SceneDepth.Load(int3(p, 0)));
            else
                z = max(z, SceneDepth.Load(int3(p, 0)));
        }
    }

    if (all(base < uint2(width, height)))
        Near4[id.xy] = z;

    nearest[index] = z;
    GroupMemoryBarrierWithGroupSync();
    // Each aligned lane owns a disjoint 4x4 block, including zero-padded edge blocks.
    if (all(id.xy % 4 == 0))
    {
        [unroll]
        for (uint j = 0; j < 16; ++j)
            z = max(z, nearest[index + (j / 4) * 16 + j % 4]);

        nearest[index] = z;
        if (all(base < uint2(width, height)))
            Near16[id.xy / 4] = z;
    }

    GroupMemoryBarrierWithGroupSync();
    if (index == 0)
    {
        [unroll]
        for (uint i = 1; i < 16; ++i)
            z = max(z, nearest[(i / 4) * 64 + (i % 4) * 4]);

        Near64[id.xy / 16] = z;
    }
}
