#define PARTICLE_INDIRECT
[[vk::binding(2, 0)]] StructuredBuffer<uint> simSlots;
#include "ParticleCS.hlsl"
