#include "../Common/Common.hlsl"
#include "../Shadows/VsmCommon.hlsl"

[[vk::binding(0, 0)]] Texture2D<float> DepthTex;

[[vk::binding(1, 0)]] cbuffer VsmMarkUBO
{
    uint vsmEnabled;
    uint vsmScreenWidth;
    uint vsmScreenHeight;
    float vsmMarkMarginTexels;
    float4 vsmCameraPos;
    float4x4 vsmInvViewProj;
    float4 vsmLevelParams[VSM_CLIPMAP_COUNT];
    float4x4 vsmViewProj[VSM_CLIPMAP_COUNT];
};

[[vk::binding(2, 0)]] RWStructuredBuffer<uint> VsmPageRequests;

void VsmMarkPage(uint level, int2 page, uint mask)
{
    uint prev;
    InterlockedOr(VsmPageRequests[level * VSM_PAGES_PER_LEVEL + uint(page.y) * VSM_PAGES_PER_AXIS + uint(page.x)],
                  mask,
                  prev);
}

[numthreads(8, 8, 1)]
void mainCS(uint3 dtid : SV_DispatchThreadID)
{
    if (vsmEnabled == 0u)
        return;

    if (dtid.x >= vsmScreenWidth || dtid.y >= vsmScreenHeight)
        return;

    float depth = DepthTex.Load(int3(dtid.xy, 0));
    if (depth <= 0.0)
        return;

    float2 uv = (float2(dtid.xy) + 0.5) / float2(vsmScreenWidth, vsmScreenHeight);
    float3 worldPos = GetPosFromUV(uv, depth, vsmInvViewProj);

    // Match LightingPS's view-depth cutoff so out-of-range receivers never consume atlas pages.
    float3 nearCenter = GetPosFromUV(float2(0.5, 0.5), 0.9, vsmInvViewProj);
    float3 farCenter = GetPosFromUV(float2(0.5, 0.5), 0.1, vsmInvViewProj);
    float3 camForward = normalize(farCenter - nearCenter);
    float viewDepth = max(0.0, dot(worldPos - vsmCameraPos.xyz, camForward));
    if (viewDepth >= vsmCameraPos.w)
        return;

    uint startLevel = VsmSelectClipmapLevel(worldPos, vsmCameraPos.xyz, vsmLevelParams);
    uint chosenLevel = startLevel;
    float3 chosenProj = float3(0.0, 0.0, 0.0);
    bool found = false;

    for (uint l = startLevel; l < VSM_CLIPMAP_COUNT; ++l)
    {
        float3 proj = VsmProjectToVirtualUV(worldPos, vsmViewProj[l]);
        if (all(proj.xy >= 0.0) && all(proj.xy <= 1.0) && proj.z >= 0.0 && proj.z <= 1.0)
        {
            chosenLevel = l;
            chosenProj = proj;
            found = true;
            break;
        }
    }

    if (!found)
        return;

    float2 vTexel = chosenProj.xy * float(VSM_VIRTUAL_SIZE);
    int2 page = clamp(int2(floor(vTexel / float(VSM_PAGE_SIZE))), 0, int(VSM_PAGES_PER_AXIS) - 1);

    float2 localTexel = vTexel - float2(page) * float(VSM_PAGE_SIZE);
    float margin = max(vsmMarkMarginTexels, 2.0);
    int minDx = (localTexel.x < margin && page.x > 0) ? -1 : 0;
    int maxDx = (localTexel.x > float(VSM_PAGE_SIZE) - margin && page.x + 1 < int(VSM_PAGES_PER_AXIS)) ? 1 : 0;
    int minDy = (localTexel.y < margin && page.y > 0) ? -1 : 0;
    int maxDy = (localTexel.y > float(VSM_PAGE_SIZE) - margin && page.y + 1 < int(VSM_PAGES_PER_AXIS)) ? 1 : 0;

    for (int dy = minDy; dy <= maxDy; ++dy)
    {
        for (int dx = minDx; dx <= maxDx; ++dx)
            VsmMarkPage(chosenLevel, page + int2(dx, dy), 1u);
    }

    uint coarseLevel = VSM_CLIPMAP_COUNT - 1u;
    if (chosenLevel < coarseLevel)
    {
        float3 coarseProj = VsmProjectToVirtualUV(worldPos, vsmViewProj[coarseLevel]);
        if (all(coarseProj.xy >= 0.0) && all(coarseProj.xy <= 1.0) && coarseProj.z >= 0.0 && coarseProj.z <= 1.0)
        {
            int2 coarsePage = clamp(int2(floor(coarseProj.xy * float(VSM_VIRTUAL_SIZE) / float(VSM_PAGE_SIZE))),
                                    0, int(VSM_PAGES_PER_AXIS) - 1);
            VsmMarkPage(coarseLevel, coarsePage, 2u);
        }
    }
}
