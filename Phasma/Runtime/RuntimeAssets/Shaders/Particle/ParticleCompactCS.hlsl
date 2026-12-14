#include "../Common/Structures.hlsl"

struct CompactConstants
{
    uint mode;
    uint first;
    uint count;
    uint blockBase;
    uint emitterCount;
};

[[vk::push_constant]] CompactConstants pc;
[[vk::binding(0, 0)]] StructuredBuffer<Particle> particles;
[[vk::binding(1, 0)]] RWStructuredBuffer<uint> drawable;
// Four draw words and the simulation sample, followed by one count (then exclusive offset) per dispatched block.
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> args;

groupshared uint prefix[256];

uint Scan(uint lane, uint value)
{
    prefix[lane] = value;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 1; step < 256; step *= 2)
    {
        uint addend = prefix[lane >= step ? lane - step : lane];
        GroupMemoryBarrierWithGroupSync();
        if (lane >= step)
            prefix[lane] += addend;

        GroupMemoryBarrierWithGroupSync();
    }

    return prefix[lane] - value;
}

void ScanBlocks(uint lane)
{
    // One contiguous chunk per lane; no cross-group synchronization or unordered append.
    uint chunk = (pc.count + 255) / 256;
    uint begin = lane * chunk;
    uint end = min(begin + chunk, pc.count);
    uint sum = 0;
    for (uint i = begin; i < end; ++i)
        sum += args[5 + i];

    uint offset = Scan(lane, sum);
    for (uint j = begin; j < end; ++j)
    {
        uint count = args[5 + j];
        args[5 + j] = count == 0 ? 0xffffffffu : offset;
        offset += count;
    }

    if (lane == 0)
    {
        args[0] = 6 * prefix[255];
        args[1] = 1;
        args[2] = 0;
        args[3] = 0;
        if (pc.first != 0)
            args[4] = drawable[0]; // Simulation count, before scatter reuses the list.
    }
}

[numthreads(256, 1, 1)]
void mainCS(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    if (pc.mode == 1)
    {
        ScanBlocks(lane);
        return;
    }

    uint block = 5 + pc.blockBase + group.x;
#ifndef PE_WEB_PROFILE
    // These decisions are group-uniform, but WGSL cannot infer that for storage loads.
    [branch]
    if (pc.mode == 3)
    {
        if (args[block] == 0)
            return;

        // Finish reading the occupancy word before lane 255 overwrites it.
        DeviceMemoryBarrierWithGroupSync();
    }
    else if (pc.mode == 2)
    {
        if (args[block] == 0xffffffffu)
            return;
    }
#endif

    uint slot = pc.first + id.x;
    uint keep = 0;
    if (id.x < pc.count)
    {
        Particle p = particles[slot];
        bool dead = p.position.w <= 0.0 || p.color.a <= 0.0 || p.velocity.w <= 0.0;
        keep = dead || (uint)p.extra.x >= pc.emitterCount ? 0 : 1;
    }

    uint localOffset = Scan(lane, keep);
    if (pc.mode != 2)
    {
        if (lane == 255)
            args[block] = localOffset + keep;
    }
    else if (keep != 0)
    {
        drawable[args[block] + localOffset] = slot;
    }
}
