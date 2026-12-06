#include "../Compute/ClusterCommon.hlsl"

[[vk::binding(0, 0)]] ByteAddressBuffer GeometryBuffer;
[[vk::binding(1, 0)]] ByteAddressBuffer ClusterSwQueue;
[[vk::binding(2, 0)]] StructuredBuffer<uint64_t> SwVisBuffer;

struct PushConstants_ClusterSwResolve
{
    uint viewportWidth;
    uint viewportHeight;
    uint swQueueCapacity;
    uint phaseBit;
};
[[vk::push_constant]] PushConstants_ClusterSwResolve pc;

float4 mainVS(uint vid : SV_VertexID) : SV_Position
{
    if (ClusterSwQueue.Load(0u) == 0u)
        return float4(0.0, 0.0, 0.0, 0.0);

    float2 pos = float2((vid == 2u) ? 3.0 : -1.0, (vid == 1u) ? 3.0 : -1.0);
    return float4(pos, 0.0, 1.0);
}

uint4 mainPS(float4 pos : SV_Position, out float outDepth : SV_Depth) : SV_Target0
{
    uint2 px = uint2(pos.xy);
    if (px.x >= pc.viewportWidth || px.y >= pc.viewportHeight)
        discard;

    uint64_t packed = SwVisBuffer[px.y * pc.viewportWidth + px.x];
    if (packed == 0ull)
        discard;

    outDepth = asfloat(uint(packed >> 32u));
    uint payload = uint(packed & 0xFFFFFFFFu);
    uint drawPayload = payload >> 7u;
    if ((drawPayload & PE_CLUSTER_SW_PHASE_BIT) != pc.phaseBit)
        discard;

    uint rawId = drawPayload & ~PE_CLUSTER_SW_PHASE_BIT;
    if (rawId == 0u)
        discard;

    uint swDrawIdx = rawId - 1u;
    uint triIdx = payload & 0x7Fu;
    if (swDrawIdx >= pc.swQueueCapacity)
        discard;

    uint4 raw = ClusterSwQueue.Load4(PE_CLUSTER_SW_PAYLOAD_OFFSET + swDrawIdx * 16u);
    uint3 idx3 = GeometryBuffer.Load3((raw.y + triIdx * 3u) * 4u);
    int vo = asint(raw.w);

    return uint4(raw.x + 1u, uint(int(idx3.x) + vo), uint(int(idx3.y) + vo), uint(int(idx3.z) + vo));
}
