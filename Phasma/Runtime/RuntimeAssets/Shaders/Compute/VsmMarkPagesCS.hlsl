#include "../Common/Common.hlsl"
#include "../Shadows/VsmCommon.hlsl"

static const uint VSM_MAX_SPOT_LIGHTS = 4u;
static const uint VSM_MAX_POINT_LIGHTS = 4u;
static const uint VSM_POINT_FACES_PER_LIGHT = 6u;
static const uint VSM_POINT_MAX_FACES = VSM_MAX_POINT_LIGHTS * VSM_POINT_FACES_PER_LIGHT;

// Every spot and every point face owns one map of 4x4 pages.
static const uint VSM_LOCAL_PAGES_PER_AXIS = 4u;
static const uint VSM_LOCAL_PAGES_PER_MAP = VSM_LOCAL_PAGES_PER_AXIS * VSM_LOCAL_PAGES_PER_AXIS;
static const uint VSM_LOCAL_VIRTUAL_SIZE = VSM_LOCAL_PAGES_PER_AXIS * VSM_PAGE_SIZE;
static const uint VSM_LOCAL_ALL_PAGES = 0xffffu;

static const uint VSM_SPOT_PAGE_TABLE_OFFSET = VSM_TOTAL_VIRTUAL_PAGES;
static const uint VSM_POINT_PAGE_TABLE_OFFSET =
    VSM_SPOT_PAGE_TABLE_OFFSET + VSM_MAX_SPOT_LIGHTS * VSM_LOCAL_PAGES_PER_MAP;
static const uint VSM_REQUEST_SUMMARY_SLOT =
    VSM_POINT_PAGE_TABLE_OFFSET + VSM_POINT_MAX_FACES * VSM_LOCAL_PAGES_PER_MAP;

static const uint VSM_REQUEST_RECEIVER = 1u; // a visible pixel samples this page
static const uint VSM_REQUEST_FALLBACK = 2u; // coarse stand-in while the receiver page is missing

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

bool VsmInsideMap(float3 proj)
{
    return all(proj.xy >= 0.0f) && all(proj.xy <= 1.0f) && proj.z >= 0.0f && proj.z <= 1.0f;
}

uint VsmClipmapPageKey(uint level, int2 page)
{
    return level * VSM_PAGES_PER_LEVEL + uint(page.y) * VSM_PAGES_PER_AXIS + uint(page.x);
}

int2 VsmClipmapPage(float2 virtualUV)
{
    return clamp(int2(floor(virtualUV * float(VSM_VIRTUAL_SIZE) / float(VSM_PAGE_SIZE))),
                 0,
                 int(VSM_PAGES_PER_AXIS) - 1);
}

// Pages of one spot or point-face map that any normal-biased PCF tap of this receiver can read.
// The bias has no direction here, so it widens every clip axis; close to the light it spans many texels.
uint VsmLocalPageMask(float3 worldPos, float4x4 viewProj, float biasWorld, float pcfNdcPad, float depthPadWorld)
{
    float4 worldPos4 = float4(worldPos, 1.0f);
    float4 colX = float4(viewProj[0][0], viewProj[1][0], viewProj[2][0], viewProj[3][0]);
    float4 colY = float4(viewProj[0][1], viewProj[1][1], viewProj[2][1], viewProj[3][1]);
    float4 colDepth = float4(viewProj[0][2], viewProj[1][2], viewProj[2][2], viewProj[3][2]);
    float4 colW = float4(viewProj[0][3], viewProj[1][3], viewProj[2][3], viewProj[3][3]);
    float4 colZW = colDepth - colW;

    float w = dot(worldPos4, colW);
    float wPad = biasWorld * length(colW.xyz);
    float wMax = w + wPad;
    if (wMax <= 1e-4f)
        return 0u;

    float clipZMax = dot(worldPos4, colDepth) + depthPadWorld * length(colDepth.xyz);
    float clipZWMin = dot(worldPos4, colZW) - depthPadWorld * length(colZW.xyz);
    if (clipZMax < 0.0f || clipZWMin > 0.0f)
        return 0u;

    float2 clipXY = float2(dot(worldPos4, colX), dot(worldPos4, colY));
    float2 clipPad = biasWorld * float2(length(colX.xyz), length(colY.xyz));
    float2 clipMin = clipXY - clipPad;
    float2 clipMax = clipXY + clipPad;
    float wMin = max(w - wPad, 1e-4f);

    float ndcMinX = ((clipMin.x >= 0.0f) ? (clipMin.x / wMax) : (clipMin.x / wMin)) - pcfNdcPad;
    float ndcMaxX = ((clipMax.x <= 0.0f) ? (clipMax.x / wMax) : (clipMax.x / wMin)) + pcfNdcPad;
    float ndcMinY = ((clipMin.y >= 0.0f) ? (clipMin.y / wMax) : (clipMin.y / wMin)) - pcfNdcPad;
    float ndcMaxY = ((clipMax.y <= 0.0f) ? (clipMax.y / wMax) : (clipMax.y / wMin)) + pcfNdcPad;

    const bool outOfBounds = ndcMaxX < -1.0f ||
                             ndcMinX > 1.0f ||
                             ndcMaxY < -1.0f ||
                             ndcMinY > 1.0f;
    if (outOfBounds)
        return 0u;

    float2 minUV = saturate(float2(ndcMinX, ndcMinY) * 0.5f + 0.5f);
    float2 maxUV = saturate(float2(ndcMaxX, ndcMaxY) * 0.5f + 0.5f);

    const int lastPage = int(VSM_LOCAL_PAGES_PER_AXIS) - 1;
    int2 minPage = clamp(int2(floor(minUV * float(VSM_LOCAL_PAGES_PER_AXIS))), 0, lastPage);
    int2 maxPage = clamp(int2(floor(maxUV * float(VSM_LOCAL_PAGES_PER_AXIS))), 0, lastPage);

    uint mask = 0u;
    for (int py = minPage.y; py <= maxPage.y; ++py)
    {
        for (int px = minPage.x; px <= maxPage.x; ++px)
            mask |= (1u << uint(py * int(VSM_LOCAL_PAGES_PER_AXIS) + px));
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

void VsmMarkLocalPagesWave(uint mapBase, uint pageMask, inout bool anyReq, inout bool anyMiss)
{
    uint waveMask = WaveActiveBitOr(pageMask);
    if (waveMask == 0u || !WaveIsFirstLane())
        return;

    while (waveMask != 0u)
    {
        uint key = mapBase + firstbitlow(waveMask);
        waveMask &= waveMask - 1u;

        uint prev;
        InterlockedOr(VsmPageRequests[key], 1u, prev);
        anyReq = true;
        if ((VsmPageTable[key] & VSM_PAGE_VALID_BIT) == 0u)
            anyMiss = true;
    }
}

void MarkClipmapPages(bool pixelValid, float3 worldPos, inout bool anyReq, inout bool anyMiss)
{
    bool found = false;
    uint level = 0u;
    int2 page = int2(0, 0);
    int2 minNeighbor = int2(0, 0);
    int2 maxNeighbor = int2(0, 0);
    bool hasCoarse = false;
    uint coarseKey = 0u;

    // Match LightingPS's view-depth cutoff so out-of-range receivers never consume atlas pages.
    float viewDepth = max(0.0f, dot(worldPos - vsmCameraPos.xyz, vsmCamForward.xyz));
    if (pixelValid && viewDepth < vsmCameraPos.w)
    {
        float3 proj = float3(0.0f, 0.0f, 0.0f);
        for (level = VsmSelectClipmapLevel(worldPos, vsmCameraPos.xyz, vsmLevelParams);
             level < VSM_CLIPMAP_COUNT;
             ++level)
        {
            proj = VsmProjectToVirtualUV(worldPos, vsmViewProj[level]);
            if (VsmInsideMap(proj))
            {
                found = true;
                break;
            }
        }

        if (found)
        {
            const float margin = max(vsmMarkMarginTexels, 2.0f);
            const int lastPage = int(VSM_PAGES_PER_AXIS) - 1;
            page = VsmClipmapPage(proj.xy);

            float2 localTexel = proj.xy * float(VSM_VIRTUAL_SIZE) - float2(page) * float(VSM_PAGE_SIZE);
            minNeighbor.x = (localTexel.x < margin && page.x > 0) ? -1 : 0;
            minNeighbor.y = (localTexel.y < margin && page.y > 0) ? -1 : 0;
            maxNeighbor.x = (localTexel.x > float(VSM_PAGE_SIZE) - margin && page.x < lastPage) ? 1 : 0;
            maxNeighbor.y = (localTexel.y > float(VSM_PAGE_SIZE) - margin && page.y < lastPage) ? 1 : 0;

            const uint coarseLevel = VSM_CLIPMAP_COUNT - 1u;
            float3 coarseProj = VsmProjectToVirtualUV(worldPos, vsmViewProj[coarseLevel]);
            hasCoarse = level < coarseLevel && VsmInsideMap(coarseProj);
            coarseKey = VsmClipmapPageKey(coarseLevel, VsmClipmapPage(coarseProj.xy));
        }
    }

    if (!WaveActiveAnyTrue(found))
        return;

    VsmMarkPageWave(found, VsmClipmapPageKey(level, page), VSM_REQUEST_RECEIVER, anyReq, anyMiss);

    const bool hasNeighbors = any(minNeighbor < 0) || any(maxNeighbor > 0);
    if (WaveActiveAnyTrue(hasNeighbors))
    {
        [unroll]
        for (int dy = -1; dy <= 1; ++dy)
        {
            [unroll]
            for (int dx = -1; dx <= 1; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;

                const int2 offset = int2(dx, dy);
                const bool active = hasNeighbors && all(offset >= minNeighbor) && all(offset <= maxNeighbor);
                VsmMarkPageWave(active, VsmClipmapPageKey(level, page + offset), VSM_REQUEST_RECEIVER, anyReq, anyMiss);
            }
        }
    }

    VsmMarkPageWave(hasCoarse, coarseKey, VSM_REQUEST_FALLBACK, anyReq, anyMiss);
}

void MarkSpotPages(bool pixelValid, float3 worldPos, inout bool anyReq, inout bool anyMiss)
{
    const uint spotCount = min(vsmSpotCount, VSM_MAX_SPOT_LIGHTS);
    const float footprint = 2.0f * (vsmPointFilterRadius + 1.0f) / float(VSM_LOCAL_VIRTUAL_SIZE);

    for (uint s = 0u; s < spotCount; ++s)
    {
        if (vsmSpotParams[s].w <= 0.5f)
            continue;

        const float biasWorld = vsmPointNormalBias * vsmSpotParams[s].z;
        const uint pageMask = pixelValid
                                  ? VsmLocalPageMask(worldPos, vsmSpotViewProj[s], biasWorld, footprint, biasWorld)
                                  : 0u;
        VsmMarkLocalPagesWave(VSM_SPOT_PAGE_TABLE_OFFSET + s * VSM_LOCAL_PAGES_PER_MAP, pageMask, anyReq, anyMiss);
    }
}

void MarkPointPages(bool pixelValid, float3 worldPos, inout bool anyReq, inout bool anyMiss)
{
    const uint pointCount = min(vsmPointLightCount, VSM_MAX_POINT_LIGHTS);
    const float footprint = 2.0f * (vsmPointFilterRadius + 1.0f) / float(VSM_LOCAL_VIRTUAL_SIZE);
    // On a neighboring face both the numerator and denominator of projected UV can shift.
    const float pcfNdcPad = 2.0f * footprint / max(1.0f - footprint, 1e-5f);

    for (uint p = 0u; p < pointCount; ++p)
    {
        if (vsmPointParams[p].z <= 0.5f)
            continue;

        const float dist = length(worldPos - vsmPointPosRange[p].xyz);
        const bool inRange = pixelValid && dist > 1e-4f && dist <= vsmPointPosRange[p].w;
        if (!WaveActiveAnyTrue(inRange))
            continue;

        const float biasWorld = vsmPointNormalBias * vsmPointParams[p].y;
        const float tapPadWorld = 1.41421356f * footprint * (dist + biasWorld);

        for (uint f = 0u; f < VSM_POINT_FACES_PER_LIGHT; ++f)
        {
            const uint face = p * VSM_POINT_FACES_PER_LIGHT + f;
            uint pageMask = 0u;
            if (inRange)
            {
                pageMask = footprint >= 1.0f
                               ? VSM_LOCAL_ALL_PAGES
                               : VsmLocalPageMask(worldPos,
                                                  vsmPointFaceViewProj[face],
                                                  biasWorld,
                                                  pcfNdcPad,
                                                  biasWorld + tapPadWorld);
            }

            VsmMarkLocalPagesWave(VSM_POINT_PAGE_TABLE_OFFSET + face * VSM_LOCAL_PAGES_PER_MAP,
                                  pageMask,
                                  anyReq,
                                  anyMiss);
        }
    }
}

[numthreads(8, 8, 1)]
void mainCS(uint3 dtid : SV_DispatchThreadID)
{
    if (vsmEnabled == 0u)
        return;

    bool pixelValid = (dtid.x < vsmScreenWidth) && (dtid.y < vsmScreenHeight);
    float depth = pixelValid ? DepthTex.Load(int3(dtid.xy, 0)) : 0.0f;
    pixelValid = pixelValid && (depth > 0.0f);
    if (!WaveActiveAnyTrue(pixelValid))
        return;

    float2 uv = (float2(dtid.xy) + 0.5f) / float2(vsmScreenWidth, vsmScreenHeight);
    float3 worldPos = pixelValid ? GetPosFromUV(uv, depth, vsmInvViewProj) : float3(0.0f, 0.0f, 0.0f);

    bool anyReq = false;
    bool anyMiss = false;
    MarkClipmapPages(pixelValid, worldPos, anyReq, anyMiss);
    MarkSpotPages(pixelValid, worldPos, anyReq, anyMiss);
    MarkPointPages(pixelValid, worldPos, anyReq, anyMiss);

    const bool waveHasReq = WaveActiveAnyTrue(anyReq);
    const bool waveHasMiss = WaveActiveAnyTrue(anyMiss);
    if (waveHasReq && WaveIsFirstLane())
    {
        uint summaryBits = 1u | (waveHasMiss ? 2u : 0u);
        uint prevSummary;
        InterlockedOr(VsmPageRequests[VSM_REQUEST_SUMMARY_SLOT], summaryBits, prevSummary);
    }
}
