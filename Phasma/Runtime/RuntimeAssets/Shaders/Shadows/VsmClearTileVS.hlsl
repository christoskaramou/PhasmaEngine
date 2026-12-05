float4 mainVS(uint vid : SV_VertexID) : SV_Position
{
    float2 pos = float2((vid == 2u) ? 3.0 : -1.0, (vid == 1u) ? 3.0 : -1.0);
    return float4(pos, 0.0, 1.0);
}
