// Lab 4 Fullscreen Diagnostic Pass: compares Reference Linear vs Missing-sRGB-Decode washed-out gamma on the right half.
[[vk::combinedImageSampler]][[vk::binding(0, 0)]] Texture2D Depth;
[[vk::combinedImageSampler]][[vk::binding(0, 0)]] SamplerState sampler_Depth;
[[vk::combinedImageSampler]][[vk::binding(1, 0)]] Texture2D Normal;
[[vk::combinedImageSampler]][[vk::binding(1, 0)]] SamplerState sampler_Normal;

struct PushConstants_LabSrgb
{
    float4 sizeThicknessNear;
    float4 params; // x = splitX, y = simulateMissingSrgbDecode (0 = ok, 1 = fault), z = alpha
};
[[vk::push_constant]] PushConstants_LabSrgb pc;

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
    float3 n = normalize(Normal.Sample(sampler_Normal, input.uv).xyz * 2.0f - 1.0f);
    float ndotl = saturate(dot(n, normalize(float3(0.4f, 0.8f, 0.3f))));
    float3 baseAlbedo = float3(0.28f, 0.25f, 0.22f);

    // Left: properly decoded linear albedo * lighting
    float3 linearLit = baseAlbedo * (0.18f + 0.82f * ndotl);
    // Right (when fault enabled): simulates sampling sRGB-encoded bytes without sRGB decode (approx pow(x, 1/2.2) lift!)
    float3 unDecodedAlbedo = pow(saturate(baseAlbedo), 1.0f / 2.2f);
    float3 washedLit = unDecodedAlbedo * (0.18f + 0.82f * ndotl);

    float split = pc.params.x > 0.0f ? pc.params.x : 0.5f;
    bool faultSide = (pc.params.y > 0.5f) && (input.uv.x >= split);
    float3 col = faultSide ? washedLit : linearLit;

    if (abs(input.uv.x - split) < pc.sizeThicknessNear.x * 2.0f)
        return float4(faultSide ? float3(0.98f, 0.75f, 0.14f) : float3(0.20f, 0.83f, 0.60f), saturate(pc.params.z));

    // Mask out empty background sky pixels (Reversed-Z depth == 0) so the linear-vs-sRGB comparison highlights geometry.
    float geomMask = step(1e-5f, depth);
    return float4(col, saturate(pc.params.z) * geomMask);
}
