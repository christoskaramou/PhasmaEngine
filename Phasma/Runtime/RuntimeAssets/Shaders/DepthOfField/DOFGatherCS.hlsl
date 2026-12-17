#include "DOFGather.hlsl"

[[vk::image_format("rgba16f")]][[vk::binding(2, 0)]] RWTexture2D<float4> HalfGather;

[numthreads(8, 8, 1)]
void mainCS(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    Packed.GetDimensions(width, height);
    int2 size = int2(width, height);
    int2 pixel = int2(id.xy) * 2;
    if (any(pixel >= size))
        return;

    float4 centre = Packed.Load(int3(pixel, 0));
    float focus = InverseFocus(Packed.Load(int3(size / 2, 0)).a, pc);
    float radius = BlurRadius(centre.a, focus, BlurPerInverseDepth(focus, pc), pc);
    // Keep fine detail and narrow disks at full resolution.
    if (radius < 2.0)
    {
        HalfGather[id.xy] = float4(0, 0, 0, -1);
        return;
    }

    HalfGather[id.xy] = float4(DepthOfField(pixel, centre, size), centre.a);
}
