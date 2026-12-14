#define PARTICLE_SCHEDULE
#include "ParticleCS.hlsl"

[[vk::binding(2, 0)]] RWStructuredBuffer<uint> simSlots;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> args;

bool NeedsUpdate(uint index)
{
    // Include the death step and clean up nonpositive lifetimes written by Reset.
    Particle p = particles[index];
    if (p.position.w != 0.0 || p.color.a != 0.0)
        return true;

    uint emitterIndex = pc.emitterCount == 1 ? 0 : FindEmitter(index);
    if (emitterIndex >= pc.emitterCount)
        return false;

    ParticleEmitter emitter = emitters[emitterIndex];
    float rate = emitter.physics.x;
    if (rate < 0.0)
        return abs(p.extra.w - emitter.position.w) > 0.5;

    if (rate == 0.0)
        return false;

    uint seed = Hash(index + Hash(asuint(pc.totalTime)));
    return rand(seed) < saturate(rate * pc.deltaTime);
}

#ifndef PE_WEB_PROFILE
groupshared uint nonempty;
#endif

[numthreads(256, 1, 1)]
void mainCS(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    if (pc.endParticle == 0)
    {
        if (id.x == 0)
        {
            simSlots[0] = 0;
            args[0] = 0;
            args[1] = 1;
            args[2] = 1;
        }

        return;
    }

    uint index = pc.firstParticle + id.x;
    bool active = false;
    if (index < pc.endParticle)
        active = NeedsUpdate(index);

#ifndef PE_WEB_PROFILE
    // Same 256-slot groups and range order as draw compaction.
    if (lane == 0)
        nonempty = 0;

    GroupMemoryBarrierWithGroupSync();
    if (active)
        InterlockedOr(nonempty, 1);

    GroupMemoryBarrierWithGroupSync();
    if (lane == 0)
        args[5 + pc.blockBase + group.x] = nonempty;
#endif

    if (!active)
        return;

    // Order is private to simulation. Draw compaction rescans in absolute slot order.
    uint offset;
    InterlockedAdd(simSlots[0], 1, offset);
    simSlots[1 + offset] = index;
    if (offset % 256 == 0)
        InterlockedAdd(args[0], 1);
}
