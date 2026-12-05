[[vk::binding(0, 0)]] Texture2D<uint4> pe_visibility;
[[vk::binding(1, 0)]] Texture2D<float> pe_depth;

float4 mainVS(uint vid : SV_VertexID) : SV_Position
{
    float2 pos = float2((vid == 2u) ? 3.0 : -1.0, (vid == 1u) ? 3.0 : -1.0);
    return float4(pos, 0.0, 1.0);
}

uint2 mainPS(float4 pos : SV_Position) : SV_Target0
{
    int3 coord = int3(pos.xy, 0);
    uint4 vis = pe_visibility.Load(coord);
    if (vis.x == 0u)
        discard;

    float depth = pe_depth.Load(coord);
    return uint2(vis.x, asuint(depth));
}
