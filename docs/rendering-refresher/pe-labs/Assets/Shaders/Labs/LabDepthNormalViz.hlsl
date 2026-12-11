// Lab 3 Fullscreen Diagnostic Pass: reversed-Z depth (left) and the G-buffer normal target as stored (right).
// Uses standalone bindings (no engine Shaders/Common include required in project Assets).
[[vk::combinedImageSampler]][[vk::binding(0, 0)]] Texture2D Depth;
[[vk::combinedImageSampler]][[vk::binding(0, 0)]] SamplerState sampler_Depth;
[[vk::combinedImageSampler]][[vk::binding(1, 0)]] Texture2D Normal;
[[vk::combinedImageSampler]][[vk::binding(1, 0)]] SamplerState sampler_Normal;

struct PushConstants_LabOverlay
{
    float4 sizeThicknessNear; // x = 1/w, y = 1/h, z = thickness, w = camera near
    float4 params;            // x = splitX (0.5), y = blend, z = showFaultMarker, w = unused
};
[[vk::push_constant]] PushConstants_LabOverlay pc;

struct Varyings
{
    float2 uv : TEXCOORD0;
    float4 position : SV_POSITION;
};

Varyings mainVS(uint vertexID : SV_VertexID)
{
    Varyings output;
    output.uv = float2((vertexID << 1) & 2, vertexID & 2);
    float4 pos = float4(output.uv * 2.0f - 1.0f, 0.0f, 1.0f);
#if defined(PE_DX12)
    // Match engine ApplyViewportYConvention (Structures.hlsl:251) so UV aligns with DX12 viewport Y.
    pos.y = -pos.y;
#endif
    output.position = pos;
    return output;
}

float4 mainPS(Varyings input) : SV_Target0
{
    float depth = Depth.Sample(sampler_Depth, input.uv).x;
    float3 normal = Normal.Sample(sampler_Normal, input.uv).xyz;

    // Reversed-Z visualization: near=1.0 (bright), far=0.0 (dark), boosted with sqrt for readability
    float visDepth = sqrt(saturate(depth * 24.0f));
    float3 depthCol = float3(visDepth, visDepth * 0.92f, visDepth * 1.0f);
    float3 normCol = abs(normal); // GBufferPS writes normalWS * 0.5 + 0.5, so this is already 0..1

    float split = pc.params.x > 0.0f ? pc.params.x : 0.5f;
    float3 outCol = (input.uv.x < split) ? depthCol : normCol;

    // Crisp vertical divider line
    if (abs(input.uv.x - split) < pc.sizeThicknessNear.x * 2.0f)
        outCol = float3(0.22f, 0.74f, 0.97f);

    // Subtle red top border if launched in fault mode
    if (pc.params.z > 0.5f && input.uv.y < pc.sizeThicknessNear.y * 8.0f)
        outCol = float3(0.95f, 0.25f, 0.25f);

    return float4(outCol, saturate(pc.params.y));
}
