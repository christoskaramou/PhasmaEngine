#include "../Common/Common.hlsl"
#include "../Shadows/VsmCommon.hlsl"

static const uint VSM_MAX_SPOT_LIGHTS = 4u;
static const uint VSM_SPOT_PAGES_PER_AXIS = 4u;
static const uint VSM_SPOT_PAGES_PER_LEVEL = 16u;
static const uint VSM_SPOT_VIRTUAL_SIZE = 512u;
static const uint VSM_SPOT_PAGE_TABLE_OFFSET = VSM_TOTAL_VIRTUAL_PAGES;
static const uint VSM_MAX_POINT_LIGHTS = 4u;
static const uint VSM_POINT_FACES_PER_LIGHT = 6u;
static const uint VSM_POINT_MAX_FACES = VSM_MAX_POINT_LIGHTS * VSM_POINT_FACES_PER_LIGHT;
static const uint VSM_POINT_PAGES_PER_AXIS = 4u;
static const uint VSM_POINT_PAGES_PER_LEVEL = 16u;
static const uint VSM_POINT_VIRTUAL_SIZE = 512u;
static const uint VSM_POINT_PAGE_TABLE_OFFSET =
    VSM_SPOT_PAGE_TABLE_OFFSET + VSM_MAX_SPOT_LIGHTS * VSM_SPOT_PAGES_PER_LEVEL;
static const uint VSM_REQUEST_SUMMARY_SLOT =
    VSM_POINT_PAGE_TABLE_OFFSET + VSM_POINT_MAX_FACES * VSM_POINT_PAGES_PER_LEVEL;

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
    uint vsmSpotCount;
    uint vsmPointLightCount;
    float vsmPointNormalBias;
    float vsmPointFilterRadius;
    float4 vsmSpotParams[VSM_MAX_SPOT_LIGHTS];
    float4x4 vsmSpotViewProj[VSM_MAX_SPOT_LIGHTS];
    float4 vsmPointPosRange[VSM_MAX_POINT_LIGHTS];
    float4 vsmPointParams[VSM_MAX_POINT_LIGHTS];
    float4x4 vsmPointFaceViewProj[VSM_POINT_MAX_FACES];
};

[[vk::binding(2, 0)]] RWStructuredBuffer<uint> VsmPageRequests;
[[vk::binding(3, 0)]] StructuredBuffer<uint> VsmPageTable;

uint VsmPointFacePageMask(float3 worldPos,
                          float3 lightPos,
                          float4x4 faceVP,
                          float biasWorld,
                          float pcfNdcPad,
                          float depthPadWorld)
{
    float3 d0 = worldPos - lightPos;
    float3 axisX = float3(faceVP[0][0], faceVP[1][0], faceVP[2][0]);
    float3 axisY = float3(faceVP[0][1], faceVP[1][1], faceVP[2][1]);
    float3 axisZ = float3(faceVP[0][3], faceVP[1][3], faceVP[2][3]);

    float bX = biasWorld * length(axisX);
    float bY = biasWorld * length(axisY);
    float bZ = biasWorld * length(axisZ);

    float x0 = dot(d0, axisX);
    float y0 = dot(d0, axisY);
    float z0 = dot(d0, axisZ);

    float zMax = z0 + bZ;
    if (zMax <= 1e-4f)
        return 0u;

    float4 worldPos4 = float4(worldPos, 1.0f);
    float4 colDepth = float4(faceVP[0][2], faceVP[1][2], faceVP[2][2], faceVP[3][2]);
    float4 colW = float4(faceVP[0][3], faceVP[1][3], faceVP[2][3], faceVP[3][3]);
    float4 colZW = colDepth - colW;

    float clipZMax = dot(worldPos4, colDepth) + depthPadWorld * length(colDepth.xyz);
    float clipZWMin = dot(worldPos4, colZW) - depthPadWorld * length(colZW.xyz);
    if (clipZMax < 0.0f || clipZWMin > 0.0f)
        return 0u;

    float zMin = max(z0 - bZ, 1e-4f);
    float xMin = x0 - bX;
    float xMax = x0 + bX;
    float yMin = y0 - bY;
    float yMax = y0 + bY;

    float ndcMinX = ((xMin >= 0.0f) ? (xMin / zMax) : (xMin / zMin)) - pcfNdcPad;
    float ndcMaxX = ((xMax <= 0.0f) ? (xMax / zMax) : (xMax / zMin)) + pcfNdcPad;
    float ndcMinY = ((yMin >= 0.0f) ? (yMin / zMax) : (yMin / zMin)) - pcfNdcPad;
    float ndcMaxY = ((yMax <= 0.0f) ? (yMax / zMax) : (yMax / zMin)) + pcfNdcPad;

    const bool outOfBounds = ndcMaxX < -1.0f ||
                             ndcMinX > 1.0f ||
                             ndcMaxY < -1.0f ||
                             ndcMinY > 1.0f;
    if (outOfBounds)
        return 0u;

    float2 minUV = saturate(float2(ndcMinX, ndcMinY) * 0.5f + 0.5f);
    float2 maxUV = saturate(float2(ndcMaxX, ndcMaxY) * 0.5f + 0.5f);

    int2 minPage = clamp(int2(floor(minUV * float(VSM_POINT_PAGES_PER_AXIS))),
                         0,
                         int(VSM_POINT_PAGES_PER_AXIS) - 1);
    int2 maxPage = clamp(int2(floor(maxUV * float(VSM_POINT_PAGES_PER_AXIS))),
                         0,
                         int(VSM_POINT_PAGES_PER_AXIS) - 1);

    uint mask = 0u;
    for (int py = minPage.y; py <= maxPage.y; ++py)
    {
        for (int px = minPage.x; px <= maxPage.x; ++px)
            mask |= (1u << uint(py * int(VSM_POINT_PAGES_PER_AXIS) + px));
    }

    return mask;
}

void VsmMarkPageWave(bool laneActive, uint key, uint mask, inout bool anyReq, inout bool anyMiss)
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
            anyReq = true;
            if ((VsmPageTable[firstKey] & VSM_PAGE_VALID_BIT) == 0u)
                anyMiss = true;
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

    bool pixelValid = (dtid.x < vsmScreenWidth) && (dtid.y < vsmScreenHeight);
    float depth = pixelValid ? DepthTex.Load(int3(dtid.xy, 0)) : 0.0;
    pixelValid = pixelValid && (depth > 0.0);

    if (!WaveActiveAnyTrue(pixelValid))
        return;

    float3 worldPos = float3(0.0, 0.0, 0.0);
    bool dirValid = false;
    uint chosenLevel = 0u;
    int2 page = int2(0, 0);
    int minDx = 0;
    int maxDx = 0;
    int minDy = 0;
    int maxDy = 0;
    bool hasBorderMargin = false;
    bool hasCoarse = false;
    uint coarseKey = 0u;
    float margin = max(vsmMarkMarginTexels, 2.0);

    if (pixelValid)
    {
        float2 uv = (float2(dtid.xy) + 0.5) / float2(vsmScreenWidth, vsmScreenHeight);
        worldPos = GetPosFromUV(uv, depth, vsmInvViewProj);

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
                dirValid = true;
                float2 vTexel = chosenProj.xy * float(VSM_VIRTUAL_SIZE);
                page = clamp(int2(floor(vTexel / float(VSM_PAGE_SIZE))), 0, int(VSM_PAGES_PER_AXIS) - 1);

                float2 localTexel = vTexel - float2(page) * float(VSM_PAGE_SIZE);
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
        }
    }

    bool anyReq = false;
    bool anyMiss = false;

    if (WaveActiveAnyTrue(dirValid))
    {
        uint centerKey = dirValid
                             ? (chosenLevel * VSM_PAGES_PER_LEVEL + uint(page.y) * VSM_PAGES_PER_AXIS + uint(page.x))
                             : 0u;
        VsmMarkPageWave(dirValid, centerKey, 1u, anyReq, anyMiss);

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
                        VsmMarkPageWave(activeNeighbor, neighborKey, 1u, anyReq, anyMiss);
                    }
                }
            }
        }

        if (WaveActiveAnyTrue(hasCoarse))
            VsmMarkPageWave(hasCoarse, coarseKey, 2u, anyReq, anyMiss);
    }

    if (vsmSpotCount > 0u)
    {
        uint spotCount = min(vsmSpotCount, VSM_MAX_SPOT_LIGHTS);

        for (uint s = 0u; s < spotCount; ++s)
        {
            bool spotValid = pixelValid && (vsmSpotParams[s].w > 0.5);
            int2 spotPage = int2(0, 0);
            int sMinDx = 0;
            int sMaxDx = 0;
            int sMinDy = 0;
            int sMaxDy = 0;
            bool spotHasMargin = false;

            if (spotValid)
            {
                float4 clip = mul(float4(worldPos, 1.0), vsmSpotViewProj[s]);
                if (clip.w > 1e-5)
                {
                    float3 ndc = clip.xyz / clip.w;
                    float3 proj = float3(ndc.xy * 0.5 + 0.5, ndc.z);
                    const bool inBounds = all(proj.xy >= 0.0) &&
                                          all(proj.xy <= 1.0) &&
                                          proj.z >= 0.0 &&
                                          proj.z <= 1.0;
                    if (inBounds)
                    {
                        float2 vTexel = proj.xy * float(VSM_SPOT_VIRTUAL_SIZE);
                        spotPage = clamp(int2(floor(vTexel / float(VSM_PAGE_SIZE))),
                                         0,
                                         int(VSM_SPOT_PAGES_PER_AXIS) - 1);

                        float2 localTexel = vTexel - float2(spotPage) * float(VSM_PAGE_SIZE);
                        sMinDx = (localTexel.x < margin && spotPage.x > 0) ? -1 : 0;
                        sMaxDx = (localTexel.x > float(VSM_PAGE_SIZE) - margin &&
                                  spotPage.x + 1 < int(VSM_SPOT_PAGES_PER_AXIS))
                                     ? 1
                                     : 0;
                        sMinDy = (localTexel.y < margin && spotPage.y > 0) ? -1 : 0;
                        sMaxDy = (localTexel.y > float(VSM_PAGE_SIZE) - margin &&
                                  spotPage.y + 1 < int(VSM_SPOT_PAGES_PER_AXIS))
                                     ? 1
                                     : 0;
                        spotHasMargin = (sMinDx < 0 || sMaxDx > 0 || sMinDy < 0 || sMaxDy > 0);
                    }
                    else
                    {
                        spotValid = false;
                    }
                }
                else
                {
                    spotValid = false;
                }
            }

            if (!WaveActiveAnyTrue(spotValid))
                continue;

            uint spotBase = VSM_SPOT_PAGE_TABLE_OFFSET + s * VSM_SPOT_PAGES_PER_LEVEL;
            uint spotKey = spotValid
                               ? (spotBase + uint(spotPage.y) * VSM_SPOT_PAGES_PER_AXIS + uint(spotPage.x))
                               : 0u;
            VsmMarkPageWave(spotValid, spotKey, 1u, anyReq, anyMiss);

            if (WaveActiveAnyTrue(spotHasMargin))
            {
                [unroll]
                for (int dy = -1; dy <= 1; ++dy)
                {
                    [unroll]
                    for (int dx = -1; dx <= 1; ++dx)
                    {
                        if (dx == 0 && dy == 0)
                            continue;

                        bool activeNeighbor = spotHasMargin &&
                                              (dx >= sMinDx && dx <= sMaxDx) &&
                                              (dy >= sMinDy && dy <= sMaxDy);
                        if (WaveActiveAnyTrue(activeNeighbor))
                        {
                            int2 nPage = spotPage + int2(dx, dy);
                            uint neighborKey = activeNeighbor
                                                   ? (spotBase +
                                                      uint(nPage.y) * VSM_SPOT_PAGES_PER_AXIS +
                                                      uint(nPage.x))
                                                   : 0u;
                            VsmMarkPageWave(activeNeighbor, neighborKey, 1u, anyReq, anyMiss);
                        }
                    }
                }
            }
        }
    }

    if (vsmPointLightCount > 0u)
    {
        uint pointCount = min(vsmPointLightCount, VSM_MAX_POINT_LIGHTS);
        float footprint = 2.0f * (vsmPointFilterRadius + 1.0f) / float(VSM_POINT_VIRTUAL_SIZE);
        // On a neighboring face both the numerator and denominator of projected UV can shift.
        float pcfNdcPad = 2.0f * footprint / max(1.0f - footprint, 1e-5f);

        for (uint p = 0u; p < pointCount; ++p)
        {
            if (vsmPointParams[p].z <= 0.5f)
                continue;

            float3 lightPos = vsmPointPosRange[p].xyz;
            float range = vsmPointPosRange[p].w;
            float dist = length(worldPos - lightPos);
            bool pointActive = pixelValid && (dist > 1e-4f) && (dist <= range);

            if (!WaveActiveAnyTrue(pointActive))
                continue;

            float biasWorld = vsmPointNormalBias * vsmPointParams[p].y;
            float tapPadWorld = 1.41421356f * footprint * (dist + biasWorld);
            float depthPadWorld = biasWorld + tapPadWorld;
            uint pointLightBase =
                VSM_POINT_PAGE_TABLE_OFFSET + p * VSM_POINT_FACES_PER_LIGHT * VSM_POINT_PAGES_PER_LEVEL;

            for (uint f = 0u; f < VSM_POINT_FACES_PER_LIGHT; ++f)
            {
                uint faceMask = pointActive
                                    ? VsmPointFacePageMask(worldPos,
                                                           lightPos,
                                                           vsmPointFaceViewProj[p * VSM_POINT_FACES_PER_LIGHT + f],
                                                           biasWorld,
                                                           pcfNdcPad,
                                                           depthPadWorld)
                                    : 0u;

                if (footprint >= 1.0f && pointActive)
                    faceMask = 0xffffu;

                uint waveMask = WaveActiveBitOr(faceMask);
                if (waveMask != 0u && WaveIsFirstLane())
                {
                    uint faceBase = pointLightBase + f * VSM_POINT_PAGES_PER_LEVEL;
                    while (waveMask != 0u)
                    {
                        uint pageIdx = firstbitlow(waveMask);
                        waveMask &= waveMask - 1u;
                        uint key = faceBase + pageIdx;
                        uint prev;
                        InterlockedOr(VsmPageRequests[key], 1u, prev);
                        anyReq = true;
                        if ((VsmPageTable[key] & VSM_PAGE_VALID_BIT) == 0u)
                            anyMiss = true;
                    }
                }
            }
        }
    }

    const bool waveHasReq = WaveActiveAnyTrue(anyReq);
    const bool waveHasMiss = WaveActiveAnyTrue(anyMiss);
    if (waveHasReq && WaveIsFirstLane())
    {
        uint summaryBits = 1u | (waveHasMiss ? 2u : 0u);
        uint prevSummary;
        InterlockedOr(VsmPageRequests[VSM_REQUEST_SUMMARY_SLOT], summaryBits, prevSummary);
    }
}
