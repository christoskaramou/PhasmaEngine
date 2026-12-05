#ifndef PE_VSM_COMMON_HLSL
#define PE_VSM_COMMON_HLSL

static const uint VSM_CLIPMAP_COUNT = 6u;
static const uint VSM_PAGES_PER_AXIS = 64u;
static const uint VSM_PAGES_PER_LEVEL = 4096u; // 64 * 64
static const uint VSM_TOTAL_VIRTUAL_PAGES = 24576u; // 6 * 4096
static const uint VSM_PAGE_SIZE = 128u;
static const uint VSM_VIRTUAL_SIZE = 8192u; // 64 * 128
static const uint VSM_ATLAS_PAGES_PER_AXIS = 32u;
static const uint VSM_ATLAS_SIZE = 4096u; // 32 * 128
static const uint VSM_PAGE_VALID_BIT = 0x80000000u;

uint VsmPagePhysX(uint entry)
{
    return entry & 0xFFu;
}

uint VsmPagePhysY(uint entry)
{
    return (entry >> 8u) & 0xFFu;
}

bool VsmPageIsValid(uint entry)
{
    return (entry & VSM_PAGE_VALID_BIT) != 0u;
}

uint VsmSelectClipmapLevel(float3 worldPos, float3 cameraPos, float4 levelParams[VSM_CLIPMAP_COUNT])
{
    float dist = distance(worldPos, cameraPos);
    for (uint l = 0u; l < VSM_CLIPMAP_COUNT; ++l)
    {
        if (dist < levelParams[l].w)
            return l;
    }

    return VSM_CLIPMAP_COUNT - 1u;
}

float3 VsmProjectToVirtualUV(float3 worldPos, float4x4 vp)
{
    float4 clip = mul(float4(worldPos, 1.0), vp);
    float3 ndc = clip.xyz / clip.w;
    float2 uv = ndc.xy * 0.5 + 0.5;
    return float3(uv, ndc.z);
}

#endif // PE_VSM_COMMON_HLSL
