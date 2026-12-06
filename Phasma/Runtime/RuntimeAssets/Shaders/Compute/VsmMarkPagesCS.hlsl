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
    float4 vsmCamForward;
};

[[vk::binding(2, 0)]] RWStructuredBuffer<uint> VsmPageRequests;

void VsmMarkPageWave(bool laneActive, uint key, uint mask)
{
    while (WaveActiveAnyTrue(laneActive))
    {
        uint firstKey = WaveActiveMin(laneActive ? key : 0xFFFFFFFFu);
        bool match = laneActive && (key == firstKey);
        uint combinedMask = WaveActiveBitOr(match ? mask : 0u);
        uint laneSlot = WavePrefixCountBits(match);
        if (match && laneSlot == 0u)
        {
            uint prev;
            InterlockedOr(VsmPageRequests[firstKey], combinedMask, prev);
        }

        if (match)
            laneActive = false;
    }
}

[numthreads(8, 8, 1)]
void mainCS(uint3 dtid : SV_DispatchThreadID)
{
    if (vsmEnabled == 0u)
        return;

    bool valid = (dtid.x < vsmScreenWidth) && (dtid.y < vsmScreenHeight);
    float depth = valid ? DepthTex.Load(int3(dtid.xy, 0)) : 0.0;
    valid = valid && (depth > 0.0);

    if (!WaveActiveAnyTrue(valid))
        return;

    uint chosenLevel = 0u;
    int2 page = int2(0, 0);
    int minDx = 0;
    int maxDx = 0;
    int minDy = 0;
    int maxDy = 0;
    bool hasBorderMargin = false;
    bool hasCoarse = false;
    uint coarseKey = 0u;

    if (valid)
    {
        float2 uv = (float2(dtid.xy) + 0.5) / float2(vsmScreenWidth, vsmScreenHeight);
        float3 worldPos = GetPosFromUV(uv, depth, vsmInvViewProj);

        // Match LightingPS's view-depth cutoff so out-of-range receivers never consume atlas pages.
        float viewDepth = max(0.0, dot(worldPos - vsmCameraPos.xyz, vsmCamForward.xyz));
        if (viewDepth < vsmCameraPos.w)
        {
            uint startLevel = VsmSelectClipmapLevel(worldPos, vsmCameraPos.xyz, vsmLevelParams);
            float3 chosenProj = float3(0.0, 0.0, 0.0);
            bool found = false;

            for (uint l = startLevel; l < VSM_CLIPMAP_COUNT; ++l)
            {
                float3 proj = VsmProjectToVirtualUV(worldPos, vsmViewProj[l]);
                const bool inBounds = all(proj.xy >= 0.0) &&
                                      all(proj.xy <= 1.0) &&
                                      proj.z >= 0.0 &&
                                      proj.z <= 1.0;
                if (inBounds)
                {
                    chosenLevel = l;
                    chosenProj = proj;
                    found = true;
                    break;
                }
            }

            if (found)
            {
                float2 vTexel = chosenProj.xy * float(VSM_VIRTUAL_SIZE);
                page = clamp(int2(floor(vTexel / float(VSM_PAGE_SIZE))), 0, int(VSM_PAGES_PER_AXIS) - 1);

                float2 localTexel = vTexel - float2(page) * float(VSM_PAGE_SIZE);
                float margin = max(vsmMarkMarginTexels, 2.0);
                minDx = (localTexel.x < margin && page.x > 0) ? -1 : 0;
                maxDx = (localTexel.x > float(VSM_PAGE_SIZE) - margin &&
                         page.x + 1 < int(VSM_PAGES_PER_AXIS))
                            ? 1
                            : 0;
                minDy = (localTexel.y < margin && page.y > 0) ? -1 : 0;
                maxDy = (localTexel.y > float(VSM_PAGE_SIZE) - margin &&
                         page.y + 1 < int(VSM_PAGES_PER_AXIS))
                            ? 1
                            : 0;
                hasBorderMargin = (minDx < 0 || maxDx > 0 || minDy < 0 || maxDy > 0);

                uint coarseLevel = VSM_CLIPMAP_COUNT - 1u;
                if (chosenLevel < coarseLevel)
                {
                    float3 coarseProj = VsmProjectToVirtualUV(worldPos, vsmViewProj[coarseLevel]);
                    const bool coarseInBounds = all(coarseProj.xy >= 0.0) &&
                                                all(coarseProj.xy <= 1.0) &&
                                                coarseProj.z >= 0.0 &&
                                                coarseProj.z <= 1.0;
                    if (coarseInBounds)
                    {
                        int2 coarsePage = clamp(
                            int2(floor(coarseProj.xy * float(VSM_VIRTUAL_SIZE) / float(VSM_PAGE_SIZE))),
                            0,
                            int(VSM_PAGES_PER_AXIS) - 1);
                        coarseKey = coarseLevel * VSM_PAGES_PER_LEVEL +
                                    uint(coarsePage.y) * VSM_PAGES_PER_AXIS +
                                    uint(coarsePage.x);
                        hasCoarse = true;
                    }
                }
            }
            else
            {
                valid = false;
            }
        }
        else
        {
            valid = false;
        }
    }

    if (!WaveActiveAnyTrue(valid))
        return;

    uint centerKey = valid
                         ? (chosenLevel * VSM_PAGES_PER_LEVEL + uint(page.y) * VSM_PAGES_PER_AXIS + uint(page.x))
                         : 0u;
    VsmMarkPageWave(valid, centerKey, 1u);

    if (WaveActiveAnyTrue(hasBorderMargin))
    {
        [unroll]
        for (int dy = -1; dy <= 1; ++dy)
        {
            [unroll]
            for (int dx = -1; dx <= 1; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;

                bool activeNeighbor = hasBorderMargin &&
                                      (dx >= minDx && dx <= maxDx) &&
                                      (dy >= minDy && dy <= maxDy);
                if (WaveActiveAnyTrue(activeNeighbor))
                {
                    int2 nPage = page + int2(dx, dy);
                    uint neighborKey = activeNeighbor
                                           ? (chosenLevel * VSM_PAGES_PER_LEVEL +
                                              uint(nPage.y) * VSM_PAGES_PER_AXIS +
                                              uint(nPage.x))
                                           : 0u;
                    VsmMarkPageWave(activeNeighbor, neighborKey, 1u);
                }
            }
        }
    }

    if (WaveActiveAnyTrue(hasCoarse))
        VsmMarkPageWave(hasCoarse, coarseKey, 2u);
}
