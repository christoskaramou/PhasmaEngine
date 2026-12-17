#ifndef PE_TRANSMISSION
#define PE_TRANSMISSION

[[vk::binding(26, 0)]] Texture2D<float4> pe_behindColor;
[[vk::binding(27, 0)]] Texture2D<float> pe_behindDepth;

// Both snapshots precede this layer. Never filter across a nearer silhouette.
bool TransmissionSample(uint2 pixel, float depth, float3 P, float3 N, float3 V, float ior, out float3 radiance)
{
    radiance = 0.0;
    float3 ray = refract(-V, faceforward(N, -V, N), rcp(max(ior, 1.0)));
    float forward = dot(ray, -V);
    if (forward <= 0.0)
        return false;

    float2 uv = (float2(pixel) + 0.5) / pc.framebufferSize;
    float background = pe_behindDepth.Load(int3(pixel, 0));
    if (background == cb_camForward.w)
        return false;

    float3 behind = GetPosFromUV(uv, background, cb_invViewProj);
    float gap = max(dot(behind - P, -V), 0.0);
    float3 lateral = (ray / forward + V) * gap;
    float3 dx = GetPosFromUV(uv + float2(1.0 / pc.framebufferSize.x, 0.0), background, cb_invViewProj) - behind;
    float3 dy = GetPosFromUV(uv + float2(0.0, 1.0 / pc.framebufferSize.y), background, cb_invViewProj) - behind;
    float2 offset = float2(dot(lateral, dx), dot(lateral, dy)) / max(float2(dot(dx, dx), dot(dy, dy)), 1e-12);
    int2 samplePixel = int2(pixel) + int2(round(offset));
    if (any(samplePixel < 0) || any(samplePixel >= int2(pc.framebufferSize)))
        return false;

    float z = pe_behindDepth.Load(int3(samplePixel, 0));
    if (z == cb_camForward.w || (cb_camForward.w == 0.0 ? z >= depth : z <= depth))
        samplePixel = int2(pixel);

    radiance = pe_behindColor.Load(int3(samplePixel, 0)).rgb;
    return true;
}

#endif
