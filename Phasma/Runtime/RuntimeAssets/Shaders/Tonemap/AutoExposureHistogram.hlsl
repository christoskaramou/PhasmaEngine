struct HistogramPC
{
    uint width;
    uint height;
    uint stride;
    uint pad;
};
[[vk::push_constant]] ConstantBuffer<HistogramPC> pc;
[[vk::binding(0, 0)]] Texture2D<float4> Color;
[[vk::binding(1, 0)]] RWStructuredBuffer<uint> Histogram;

groupshared uint bins[256];

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    for (uint i = lane; i < 256; i += 64)
        bins[i] = 0;

    GroupMemoryBarrierWithGroupSync();

    uint2 pixel = id.xy * pc.stride;
    if (pixel.x < pc.width && pixel.y < pc.height)
    {
        float3 rgb = Color.Load(int3(pixel, 0)).rgb;
        float luminance = dot(rgb, float3(0.2126, 0.7152, 0.0722));
        if (luminance > 0 && asuint(luminance) < 0x7f800000u)
        {
            // 1/8-stop bins relative to middle gray, with saturated tails.
            float stops = log2(luminance / 0.18);
            uint bin = (uint)clamp(round(stops * 8) + 128, 0, 255);
            InterlockedAdd(bins[bin], 1);
        }
    }

    GroupMemoryBarrierWithGroupSync();

    for (uint j = lane; j < 256; j += 64)
    {
        if (bins[j] != 0)
            InterlockedAdd(Histogram[j], bins[j]);
    }
}
