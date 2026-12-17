#include "../Common/Common.hlsl"

// Ground Truth Ambient Occlusion (GTAO), Jimenez et al. / XeGTAO lineage:
//   1. GTAO_DEPTH_COPY_PASS   -> half-res linear view-Z into depth pyramid mip 0
//   2. GTAO_DEPTH_REDUCE_PASS -> foreground-preserving weighted depth reduction (mips 1..N-1)
//   3. Default (no define)    -> half-res horizon-search GTAO + bent-normal deviation into RawAO
//   4. GTAO_DENOISE_PASS      -> single-pass LDS-cached separable 5x5 joint bilateral denoise
//   5. GTAO_UPSAMPLE_PASS     -> LDS-cached 2x2-quad full-res bilateral upsample + curve + pack

static const float kSkyDepth = 60000.0f;

#ifdef PE_WEB_PROFILE
#define GTAO_DEPTH_FORMAT "r32f"
#else
#define GTAO_DEPTH_FORMAT "r16f"
#endif

#define GTAO_WORK_FORMAT "rgba16f"
#define GTAO_OUT_FORMAT "rgba8"

struct GTAOUniforms
{
    float4x4 invProjection;
    float4x4 normalsToView;
    float4x4 invView;
    float4 framebuffer;     // working (half-res) size: xy = size, zw = 1 / size
    float4 fullFramebuffer; // full-res size: xy = size, zw = 1 / size
    float4 uvToView;        // uv -> view ray (perspective) or view xy (ortho)
    float4 params;          // x = radius, y = falloff, z = intensity * blend, w = power
    float4 misc;            // x = slices, y = steps, z = maxMip, w = isOrtho
    float4 temporal;        // x = temporalIndex (0 when TAA off), y = bentNormalsEnabled, z = clear depth
};

float PyramidDepth(float2 uv, float depth, float4x4 invProjection, bool isOrtho)
{
    // Ortho only needs Z differences. Measure from the near plane so crossing the eye
    // preserves ordering, half-float precision, filter thresholds and the self-occlusion bias.
    if (isOrtho)
    {
        float span = invProjection._m22;
        float nearDepth = span < 0.0f ? 1.0f : 0.0f;
        return min((depth - nearDepth) * span, kSkyDepth * 0.45f);
    }

    float4 ndc = float4(UvToNdc(uv), depth, 1.0f);
    float4 colZ = float4(invProjection._m02,
                         invProjection._m12,
                         invProjection._m22,
                         invProjection._m32);
    float4 colW = float4(invProjection._m03,
                         invProjection._m13,
                         invProjection._m23,
                         invProjection._m33);
    float z = dot(ndc, colZ);
    float w = dot(ndc, colW);

    if (abs(w) < FLT_EPSILON)
        w = FLT_EPSILON;

    return clamp(abs(z / w), 1e-4f, kSkyDepth * 0.45f);
}

float Pow8(float x)
{
    float x2 = x * x;
    float x4 = x2 * x2;
    return x4 * x4;
}

#if defined(GTAO_DEPTH_COPY_PASS)

[[vk::binding(0, 0)]] Texture2D<float> Depth : register(t0, space0);
[[vk::binding(1, 0)]] [[vk::image_format(GTAO_DEPTH_FORMAT)]] RWTexture2D<float> CopyDstDepth : register(u1, space0);
[[vk::binding(2, 0)]] cbuffer GTAODepthCopyConstants : register(b2, space0)
{
    GTAOUniforms cb;
};

[numthreads(8, 8, 1)]
void mainCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= uint(cb.framebuffer.x) || id.y >= uint(cb.framebuffer.y))
        return;

    uint2 fullMax = uint2(uint(cb.fullFramebuffer.x) - 1u, uint(cb.fullFramebuffer.y) - 1u);
    uint2 fullPixel = min(id.xy * 2u, fullMax);

    float depth = Depth.Load(int3(int2(fullPixel), 0));
    if (depth == cb.temporal.z)
    {
        CopyDstDepth[id.xy] = kSkyDepth;
        return;
    }

    float2 uv = (float2(fullPixel) + 0.5f) * cb.fullFramebuffer.zw;
    CopyDstDepth[id.xy] = PyramidDepth(uv, depth, cb.invProjection, cb.misc.w > 0.5f);
}

#elif defined(GTAO_DEPTH_REDUCE_PASS)

[[vk::binding(0, 0)]] [[vk::image_format(GTAO_DEPTH_FORMAT)]] RWTexture2D<float> ReduceSrcDepth : register(u0, space0);
[[vk::binding(1, 0)]] [[vk::image_format(GTAO_DEPTH_FORMAT)]] RWTexture2D<float> ReduceDstDepth : register(u1, space0);

struct GTAOReducePushConstants
{
    uint dstWidth;
    uint dstHeight;
    uint srcWidth;
    uint srcHeight;
    float radius;
};

[[vk::push_constant]] GTAOReducePushConstants pc;

[numthreads(8, 8, 1)]
void mainCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= pc.dstWidth || id.y >= pc.dstHeight)
        return;

    uint x0 = (id.x * pc.srcWidth) / pc.dstWidth;
    uint y0 = (id.y * pc.srcHeight) / pc.dstHeight;
    uint x1 = max(x0 + 1u, ((id.x + 1u) * pc.srcWidth) / pc.dstWidth);
    uint y1 = max(y0 + 1u, ((id.y + 1u) * pc.srcHeight) / pc.dstHeight);
    x1 = min(x1, pc.srcWidth);
    y1 = min(y1, pc.srcHeight);

    float zMin = kSkyDepth;
    uint validCount = 0u;

    for (uint y = y0; y < y1; ++y)
    {
        for (uint x = x0; x < x1; ++x)
        {
            float z = ReduceSrcDepth[uint2(x, y)];
            if (z < kSkyDepth * 0.5f)
            {
                zMin = min(zMin, z);
                validCount += 1u;
            }
        }
    }

    if (validCount == 0u)
    {
        ReduceDstDepth[id.xy] = kSkyDepth;
        return;
    }

    float denom = max(pc.radius * 0.5f, zMin * 0.05f);
    float weightedSum = 0.0f;
    float weightSum = 0.0f;

    for (uint y = y0; y < y1; ++y)
    {
        for (uint x = x0; x < x1; ++x)
        {
            float z = ReduceSrcDepth[uint2(x, y)];
            if (z >= kSkyDepth * 0.5f)
                continue;

            float w = saturate(1.0f - (z - zMin) / denom);
            weightedSum += z * w;
            weightSum += w;
        }
    }

    ReduceDstDepth[id.xy] = weightSum > 0.0f ? (weightedSum / weightSum) : zMin;
}

#elif defined(GTAO_DENOISE_PASS)

[[vk::binding(0, 0)]] Texture2D<float4> FilterInput : register(t0, space0);
[[vk::binding(1, 0)]] Texture2D<float> FilterViewDepth : register(t1, space0);
[[vk::binding(2, 0)]] Texture2D<float4> FilterNormal : register(t2, space0);
[[vk::binding(3, 0)]] [[vk::image_format(GTAO_WORK_FORMAT)]] RWTexture2D<float4> FilterOutput : register(u3, space0);
[[vk::binding(4, 0)]] cbuffer GTAODenoiseConstants : register(b4, space0)
{
    GTAOUniforms cb;
};

static const float kSpatialWeights[5] = {0.12f, 0.22f, 0.32f, 0.22f, 0.12f};

groupshared float4 sAO[144];
groupshared float sZ[144];
groupshared float3 sN[144];
groupshared float4 sH[96];

[numthreads(8, 8, 1)]
void mainCS(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint3 id : SV_DispatchThreadID)
{
    int2 halfMax = int2(int(cb.framebuffer.x) - 1, int(cb.framebuffer.y) - 1);
    int2 fullMax = int2(int(cb.fullFramebuffer.x) - 1, int(cb.fullFramebuffer.y) - 1);
    int2 tileOrigin = int2(gid.xy) * 8;
    uint flatTid = gtid.y * 8u + gtid.x;

    // Cooperatively load the 12x12 tile (8x8 + 2-texel halo) once into LDS.
    for (uint idx = flatTid; idx < 144u; idx += 64u)
    {
        int ly = int(idx / 12u);
        int lx = int(idx - uint(ly) * 12u);
        int2 p = clamp(tileOrigin + int2(lx - 2, ly - 2), int2(0, 0), halfMax);

        sAO[idx] = FilterInput.Load(int3(p, 0));
        sZ[idx] = FilterViewDepth.Load(int3(p, 0));

        float3 rn = FilterNormal.Load(int3(min(p * 2, fullMax), 0)).xyz * 2.0f - 1.0f;
        sN[idx] = dot(rn, rn) >= 1e-8f ? normalize(rn) : float3(0.0f, 0.0f, 0.0f);
    }

    GroupMemoryBarrierWithGroupSync();

    // Horizontal 5-tap bilateral filter across all 12 rows x 8 inner columns in LDS.
    for (uint idx = flatTid; idx < 96u; idx += 64u)
    {
        int ly = int(idx / 8u);
        int cx = int(idx - uint(ly) * 8u) + 2;
        int centerIdx = ly * 12 + cx;
        float centerZ = sZ[centerIdx];

        if (centerZ >= kSkyDepth * 0.5f)
        {
            sH[idx] = float4(0.0f, 0.0f, 0.0f, 1.0f);
            continue;
        }

        float3 centerN = sN[centerIdx];
        bool hasCenterN = dot(centerN, centerN) > 0.5f;

        float zL = sZ[centerIdx - 1];
        float zR = sZ[centerIdx + 1];
        float dzLeft = zL < kSkyDepth * 0.5f ? (centerZ - zL) : kSkyDepth;
        float dzRight = zR < kSkyDepth * 0.5f ? (zR - centerZ) : kSkyDepth;
        float slope = abs(dzLeft) < abs(dzRight) ? dzLeft : dzRight;
        if (abs(slope) > max(centerZ * 0.1f, 0.25f))
            slope = 0.0f;

        float sigma = max(centerZ * 0.02f, 0.03f);
        float invSigmaSq = 1.0f / max(2.0f * sigma * sigma, 1e-5f);

        float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
        float weightSum = 0.0f;

        [unroll]
        for (int i = 0; i < 5; ++i)
        {
            int tapIdx = centerIdx + (i - 2);
            float sampleZ = sZ[tapIdx];
            if (sampleZ >= kSkyDepth * 0.5f)
                continue;

            float diff = sampleZ - (centerZ + slope * float(i - 2));
            float depthW = 1.0f / (1.0f + diff * diff * invSigmaSq);

            float normalW = 1.0f;
            if (i != 2 && hasCenterN)
            {
                float3 sampleN = sN[tapIdx];
                if (dot(sampleN, sampleN) > 0.5f)
                    normalW = Pow8(saturate(dot(centerN, sampleN)));
            }

            float w = kSpatialWeights[i] * depthW * normalW;
            sum += sAO[tapIdx] * w;
            weightSum += w;
        }

        float4 hRes = weightSum > 1e-5f ? (sum / weightSum) : sAO[centerIdx];
        hRes.w = saturate(hRes.w);
        sH[idx] = hRes;
    }

    GroupMemoryBarrierWithGroupSync();

    if (id.x >= uint(cb.framebuffer.x) || id.y >= uint(cb.framebuffer.y))
        return;

    // Vertical 5-tap bilateral filter across the 8x8 output tile in LDS.
    int cx = int(gtid.x) + 2;
    int cy = int(gtid.y) + 2;
    int centerIdx = cy * 12 + cx;
    float centerZ = sZ[centerIdx];

    if (centerZ >= kSkyDepth * 0.5f)
    {
        FilterOutput[id.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }

    float3 centerN = sN[centerIdx];
    bool hasCenterN = dot(centerN, centerN) > 0.5f;

    float zU = sZ[centerIdx - 12];
    float zD = sZ[centerIdx + 12];
    float dzUp = zU < kSkyDepth * 0.5f ? (centerZ - zU) : kSkyDepth;
    float dzDown = zD < kSkyDepth * 0.5f ? (zD - centerZ) : kSkyDepth;
    float slope = abs(dzUp) < abs(dzDown) ? dzUp : dzDown;
    if (abs(slope) > max(centerZ * 0.1f, 0.25f))
        slope = 0.0f;

    float sigma = max(centerZ * 0.02f, 0.03f);
    float invSigmaSq = 1.0f / max(2.0f * sigma * sigma, 1e-5f);

    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float weightSum = 0.0f;

    [unroll]
    for (int i = 0; i < 5; ++i)
    {
        int ly = cy + (i - 2);
        int tapIdx = ly * 12 + cx;
        float sampleZ = sZ[tapIdx];
        if (sampleZ >= kSkyDepth * 0.5f)
            continue;

        float diff = sampleZ - (centerZ + slope * float(i - 2));
        float depthW = 1.0f / (1.0f + diff * diff * invSigmaSq);

        float normalW = 1.0f;
        if (i != 2 && hasCenterN)
        {
            float3 sampleN = sN[tapIdx];
            if (dot(sampleN, sampleN) > 0.5f)
                normalW = Pow8(saturate(dot(centerN, sampleN)));
        }

        float w = kSpatialWeights[i] * depthW * normalW;
        sum += sH[ly * 8 + int(gtid.x)] * w;
        weightSum += w;
    }

    float4 vRes = weightSum > 1e-5f ? (sum / weightSum) : sH[cy * 8 + int(gtid.x)];
    vRes.w = saturate(vRes.w);
    FilterOutput[id.xy] = vRes;
}

#elif defined(GTAO_UPSAMPLE_PASS)

[[vk::binding(0, 0)]] Texture2D<float4> UpsampleAO : register(t0, space0);
[[vk::binding(1, 0)]] Texture2D<float> UpsampleHalfDepth : register(t1, space0);
[[vk::binding(2, 0)]] Texture2D<float> UpsampleFullDepth : register(t2, space0);
[[vk::binding(3, 0)]] Texture2D<float4> UpsampleNormal : register(t3, space0);
[[vk::binding(4, 0)]] [[vk::image_format(GTAO_OUT_FORMAT)]] RWTexture2D<float4> UpsampleOutput : register(u4, space0);
[[vk::binding(5, 0)]] cbuffer GTAOUpsampleConstants : register(b5, space0)
{
    GTAOUniforms cb;
};

groupshared float4 sUpAO[169];
groupshared float4 sFiltered[81];
groupshared float sUpZ[169];
groupshared float3 sUpN[169];

float4 PackGTAO(float4 upsampled, float3 centerN)
{
    float vis = saturate(upsampled.w);
    float occlusion = saturate(1.0f - vis);
    float ao = pow(saturate(1.0f - occlusion * cb.params.z), max(cb.params.w, 0.001f));

    float3 bentWS = centerN;
    if (cb.temporal.y > 0.5f)
    {
        bentWS = centerN + upsampled.xyz * saturate(cb.params.z);
        bentWS = dot(bentWS, bentWS) >= 1e-8f ? normalize(bentWS) : centerN;
    }

    return float4(bentWS * 0.5f + 0.5f, ao);
}

void AccumulateTap(int ldsIdx,
                   float centerZ,
                   float3 centerN,
                   bool hasCenterN,
                   float invSigmaSq,
                   inout float4 sum,
                   inout float weightSum,
                   inout float bestDist,
                   inout float4 bestTap)
{
    float sampleZ = sUpZ[ldsIdx];
    if (sampleZ >= kSkyDepth * 0.5f)
        return;

    float4 sampleAO = sFiltered[(ldsIdx / 13 - 2) * 9 + ldsIdx % 13 - 2];
    float dz = abs(sampleZ - centerZ);
    if (dz < bestDist && dz * dz * invSigmaSq < 9.0f)
    {
        bestDist = dz;
        bestTap = sampleAO;
    }

    float depthW = 1.0f / (1.0f + dz * dz * invSigmaSq);
    float normalW = 1.0f;
    if (hasCenterN)
    {
        float3 sampleN = sUpN[ldsIdx];
        if (dot(sampleN, sampleN) > 0.5f)
            normalW = Pow8(saturate(dot(centerN, sampleN)));
    }

    float w = dz * dz * invSigmaSq < 9.0f ? depthW * normalW : 0.0f;
    sum += sampleAO * w;
    weightSum += w;
}

void WriteBilateralPixel(uint2 fullPixel, int idx0, int idx1, int idx2, int idx3, int tapCount)
{
    float rawDepth = UpsampleFullDepth.Load(int3(int2(fullPixel), 0));
    if (rawDepth == cb.temporal.z)
    {
        UpsampleOutput[fullPixel] = float4(0.5f, 0.5f, 1.0f, 1.0f);
        return;
    }

    float2 fullUv = (float2(fullPixel) + 0.5f) * cb.fullFramebuffer.zw;
    float centerZ = PyramidDepth(fullUv, rawDepth, cb.invProjection, cb.misc.w > 0.5f);

    float3 centerRawN = UpsampleNormal.Load(int3(int2(fullPixel), 0)).xyz * 2.0f - 1.0f;
    bool hasCenterN = dot(centerRawN, centerRawN) >= 1e-8f;
    float3 centerN = hasCenterN ? normalize(centerRawN) : float3(0.0f, 0.0f, 1.0f);

    float sigma = max(centerZ * 0.025f, 0.035f);
    float invSigmaSq = 1.0f / max(2.0f * sigma * sigma, 1e-5f);

    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float weightSum = 0.0f;
    float bestDist = kSkyDepth;
    float4 bestTap = float4(0.0f, 0.0f, 0.0f, 1.0f);

    AccumulateTap(idx0, centerZ, centerN, hasCenterN, invSigmaSq, sum, weightSum, bestDist, bestTap);
    AccumulateTap(idx1, centerZ, centerN, hasCenterN, invSigmaSq, sum, weightSum, bestDist, bestTap);
    if (tapCount == 4)
    {
        AccumulateTap(idx2, centerZ, centerN, hasCenterN, invSigmaSq, sum, weightSum, bestDist, bestTap);
        AccumulateTap(idx3, centerZ, centerN, hasCenterN, invSigmaSq, sum, weightSum, bestDist, bestTap);
    }

    float4 upsampled = weightSum > 1e-5f ? (sum / weightSum) : bestTap;
    UpsampleOutput[fullPixel] = PackGTAO(upsampled, centerN);
}

[numthreads(8, 8, 1)]
void mainCS(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint3 id : SV_DispatchThreadID)
{
    int2 halfMax = int2(int(cb.framebuffer.x) - 1, int(cb.framebuffer.y) - 1);
    int2 fullMax = int2(int(cb.fullFramebuffer.x) - 1, int(cb.fullFramebuffer.y) - 1);
    int2 tileOrigin = int2(gid.xy) * 8;
    uint flatTid = gtid.y * 8u + gtid.x;

    // Cooperatively load the 9x9 half-res neighborhood with a two-texel halo once into LDS.
    for (uint idx = flatTid; idx < 169u; idx += 64u)
    {
        int ly = int(idx / 13u);
        int lx = int(idx - uint(ly) * 13u);
        int2 hp = clamp(tileOrigin + int2(lx, ly) - 2, int2(0, 0), halfMax);

        sUpAO[idx] = UpsampleAO.Load(int3(hp, 0));
        sUpZ[idx] = UpsampleHalfDepth.Load(int3(hp, 0));

        float3 rn = UpsampleNormal.Load(int3(min(hp * 2, fullMax), 0)).xyz * 2.0f - 1.0f;
        sUpN[idx] = dot(rn, rn) >= 1e-8f ? normalize(rn) : float3(0.0f, 0.0f, 0.0f);
    }

    GroupMemoryBarrierWithGroupSync();

    // Average denoised contacts along continuous diagonals. Require both sides
    // to agree with the center surface so a crease is not blurred across faces.
    for (uint j = flatTid; j < 81u; j += 64u)
    {
        int center = (int(j / 9u) + 2) * 13 + int(j % 9u) + 2;
        float3 n = sUpN[center];
        float z = sUpZ[center];
        float sigma = max(0.01f * z, 0.015f);
        float4 sum = sUpAO[center];
        float weight = 1.0f;

        [unroll]
        for (int i = 0; i < 4; ++i)
        {
            int stride = (i % 2 == 0 ? 12 : 14) * (1 + i / 2);
            int a = center - stride;
            int b = center + stride;
            float alignment = min(dot(n, sUpN[a]), dot(n, sUpN[b]));
            float dz = (sUpZ[a] + sUpZ[b] - 2.0f * z) / sigma;
            float w = Pow8(saturate(alignment)) * (i < 2 ? 1.0f : 0.5f) / (1.0f + dz * dz);
            sum += (sUpAO[a] + sUpAO[b]) * w;
            weight += 2.0f * w;
        }

        sFiltered[j] = sum / weight;
    }

    GroupMemoryBarrierWithGroupSync();

    uint fullW = uint(cb.fullFramebuffer.x);
    uint fullH = uint(cb.fullFramebuffer.y);
    uint2 baseFull = id.xy * 2u;

    if (baseFull.x >= fullW || baseFull.y >= fullH)
        return;

    int i00 = (int(gtid.y) + 2) * 13 + int(gtid.x) + 2;
    int i10 = i00 + 1;
    int i01 = i00 + 13;
    int i11 = i01 + 1;

    // Even-even pixel matches the half-res sample directly (zero extra VRAM reads).
    if (sUpZ[i00] >= kSkyDepth * 0.5f)
    {
        UpsampleOutput[baseFull] = float4(0.5f, 0.5f, 1.0f, 1.0f);
    }
    else
    {
        float3 n00 = sUpN[i00];
        n00 = dot(n00, n00) > 0.5f ? n00 : float3(0.0f, 0.0f, 1.0f);
        UpsampleOutput[baseFull] = PackGTAO(sFiltered[flatTid + gtid.y], n00);
    }

    if (baseFull.x + 1u < fullW)
        WriteBilateralPixel(uint2(baseFull.x + 1u, baseFull.y), i00, i10, i00, i00, 2);

    if (baseFull.y + 1u < fullH)
        WriteBilateralPixel(uint2(baseFull.x, baseFull.y + 1u), i00, i01, i00, i00, 2);

    if (baseFull.x + 1u < fullW && baseFull.y + 1u < fullH)
        WriteBilateralPixel(uint2(baseFull.x + 1u, baseFull.y + 1u), i00, i10, i01, i11, 4);
}

#else // GTAO_MAIN_PASS

[[vk::binding(0, 0)]] Texture2D<float> ViewDepth : register(t0, space0);
[[vk::binding(1, 0)]] Texture2D<float4> Normal : register(t1, space0);
[[vk::binding(2, 0)]] [[vk::image_format(GTAO_WORK_FORMAT)]] RWTexture2D<float4> RawAO : register(u2, space0);
[[vk::binding(3, 0)]] cbuffer GTAOMainConstants : register(b3, space0)
{
    GTAOUniforms cb;
};

// Spread both R2 phases over short lines and 2x2 footprints for the High three-slice gather.
// Keep Hilbert elsewhere: this order increased contact noise at two and four slices.
static const uint kNoiseOrder4x4[16] = {
    1u, 5u, 11u, 2u,
    4u, 7u, 9u, 3u,
    14u, 8u, 6u, 13u,
    15u, 0u, 10u, 12u
};

static const uint kHilbert4x4[16] = {
    0u, 1u, 14u, 15u,
    3u, 2u, 13u, 12u,
    4u, 7u, 8u, 11u,
    5u, 6u, 9u, 10u
};

// Eberly cubic polynomial acos approximation (max error < 0.00007 rad).
float FastAcos(float x)
{
    float ax = abs(x);
    float res = ((-0.0187293f * ax + 0.0742610f) * ax - 0.2121144f) * ax + 1.5707288f;
    res *= sqrt(saturate(1.0f - ax));
    return x >= 0.0f ? res : (PI - res);
}

float3 ViewPosFromLinearZ(float2 uv, float viewZ)
{
    float2 xy = uv * cb.uvToView.xy + cb.uvToView.zw;
    return float3(cb.misc.w > 0.5f ? xy : xy * viewZ, viewZ);
}

float2 SpatioTemporalNoise(uint2 pixel)
{
    uint cell = ((pixel.y & 3u) << 2u) | (pixel.x & 3u);
    uint idx = cb.misc.x == 3.0f ? kNoiseOrder4x4[cell] : kHilbert4x4[cell];
    float2 r2 = float2(0.7548776662466927f, 0.5698402909980532f);
    float2 noise = frac((float(idx) + 0.5f) * r2);

    if (cb.temporal.x > 0.5f)
        noise = frac(noise + float(uint(cb.temporal.x) & 7u) * float2(0.375f, 0.625f));

    return noise;
}

float SampleHorizonCos(float2 sampleUv,
                       int mip,
                       int2 halfDims,
                       int2 fullMax,
                       float3 viewPos,
                       float3 V,
                       float falloffStart,
                       float invFalloffLen,
                       float currentMax)
{
    if (any(sampleUv < 0.0f) || any(sampleUv >= 1.0f))
        return currentMax;

    int2 mipDims = max(int2(1, 1), halfDims >> mip);
    int2 mipPixel = clamp(int2(sampleUv * float2(mipDims)), int2(0, 0), mipDims - 1);
    float sampleZ = ViewDepth.Load(int3(mipPixel, mip));

    if (sampleZ >= kSkyDepth * 0.5f)
        return currentMax;

    float2 sampleCenterUv = mip == 0
                                ? ((float2(min(mipPixel * 2, fullMax)) + 0.5f) * cb.fullFramebuffer.zw)
                                : ((float2(mipPixel) + 0.5f) / float2(mipDims));
    float3 samplePos = ViewPosFromLinearZ(sampleCenterUv, sampleZ);
    float3 delta = samplePos - viewPos;
    float distSq = dot(delta, delta);

    if (distSq < 1e-10f)
        return currentMax;

    float invDist = rsqrt(distSq);
    float dist = distSq * invDist;
    float shc = dot(delta * invDist, V);
    float falloff = saturate((dist - falloffStart) * invFalloffLen);
    shc = lerp(shc, -1.0f, falloff);

    return max(currentMax, shc);
}

float4 ComputeGTAO(uint2 pixel)
{
    int2 halfDims = int2(int(cb.framebuffer.x), int(cb.framebuffer.y));
    int2 fullMax = int2(int(cb.fullFramebuffer.x) - 1, int(cb.fullFramebuffer.y) - 1);
    float viewZ = ViewDepth.Load(int3(int2(pixel), 0));

    if (viewZ >= kSkyDepth * 0.5f)
        return float4(0.0f, 0.0f, 0.0f, 1.0f);

    int2 fullPixel = min(int2(pixel) * 2, fullMax);
    float3 rawNormal = Normal.Load(int3(fullPixel, 0)).xyz * 2.0f - 1.0f;
    if (dot(rawNormal, rawNormal) < 1e-8f)
        return float4(0.0f, 0.0f, 0.0f, 1.0f);

    float3 worldN = normalize(rawNormal);
    float2 uv = (float2(fullPixel) + 0.5f) * cb.fullFramebuffer.zw;
    float3 viewPos = ViewPosFromLinearZ(uv, viewZ);
    float3 V = cb.misc.w > 0.5f ? float3(0.0f, 0.0f, -1.0f) : normalize(-viewPos);
    float3 N = normalize(mul(float4(worldN, 0.0f), cb.normalsToView).xyz);

    // Nudge slightly toward the camera to prevent depth-quantization self-occlusion.
    viewPos += V * max(abs(viewZ) * 0.001f, 0.0005f);

    float radius = max(cb.params.x, 1e-4f);
    float uvWidthAtZ = abs(cb.uvToView.x) * (cb.misc.w > 0.5f ? 1.0f : abs(viewZ));
    float screenRadiusPx = (radius / max(uvWidthAtZ, 1e-5f)) * cb.framebuffer.x;
    screenRadiusPx = min(screenRadiusPx, min(min(cb.framebuffer.x, cb.framebuffer.y) * 0.25f, 128.0f));

    if (screenRadiusPx < 1.25f)
        return float4(0.0f, 0.0f, 0.0f, 1.0f);

    uint sliceCount = clamp(uint(cb.misc.x), 1u, 16u);
    uint stepCount = clamp(uint(cb.misc.y), 1u, 16u);
    int maxMip = max(0, int(cb.misc.z));
    bool computeBent = cb.temporal.y > 0.5f;

    float falloffRange = clamp(cb.params.y, 0.05f, 0.99f);
    float falloffStart = radius * (1.0f - falloffRange);
    float invFalloffLen = 1.0f / max(radius - falloffStart, 1e-5f);

    float2 noise = SpatioTemporalNoise(pixel);
    float noiseSlice = noise.x;

    float dirSignX = cb.uvToView.x >= 0.0f ? 1.0f : -1.0f;
    float dirSignY = cb.uvToView.y >= 0.0f ? 1.0f : -1.0f;

    float visibilitySum = 0.0f;
    float weightSum = 0.0f;
    float3 bentNormalDeltaVS = float3(0.0f, 0.0f, 0.0f);
    float validSliceCount = 0.0f;

    [loop]
    for (uint slice = 0u; slice < sliceCount; ++slice)
    {
        float phi = (float(slice) + noiseSlice) * (PI / float(sliceCount));
        float2 omega;
        sincos(phi, omega.y, omega.x);

        float3 directionVec = float3(omega.x * dirSignX, omega.y * dirSignY, 0.0f);
        float3 orthoDirectionVec = directionVec - dot(directionVec, V) * V;
        float orthoLenSq = dot(orthoDirectionVec, orthoDirectionVec);
        if (orthoLenSq < 1e-8f)
            continue;

        float3 tangentVec = orthoDirectionVec * rsqrt(orthoLenSq);
        float3 axisVec = normalize(cross(orthoDirectionVec, V));
        float3 projectedNormalVec = N - axisVec * dot(N, axisVec);
        float projectedNormalLen = length(projectedNormalVec);

        if (projectedNormalLen < 1e-4f)
            continue;

        float cosNorm = clamp(dot(projectedNormalVec, V) / projectedNormalLen, 0.0f, 1.0f);
        float signNorm = dot(projectedNormalVec, tangentVec) >= 0.0f ? 1.0f : -1.0f;
        float n = signNorm * FastAcos(cosNorm);
        float sinNorm = signNorm * sqrt(saturate(1.0f - cosNorm * cosNorm));

        float maxHorizonCos1 = -1.0f;
        float maxHorizonCos2 = -1.0f;
        // Stratify radii across slices so they do not all miss the same contact band.
        float noiseSample = frac(noise.y + float(slice) / float(sliceCount));
        float invSteps = 1.0f / float(stepCount);

        [loop]
        for (uint stepIdx = 0u; stepIdx < stepCount; ++stepIdx)
        {
            float s = (float(stepIdx) + noiseSample) * invSteps;
            float sampleDistPx = max(1.0f, s * sqrt(s) * screenRadiusPx);
            int mip = clamp(int(log2(sampleDistPx)) - 2, 0, maxMip);
            float2 uvOffset = omega * (sampleDistPx * cb.framebuffer.zw);

            maxHorizonCos1 = SampleHorizonCos(uv + uvOffset,
                                              mip,
                                              halfDims,
                                              fullMax,
                                              viewPos,
                                              V,
                                              falloffStart,
                                              invFalloffLen,
                                              maxHorizonCos1);
            maxHorizonCos2 = SampleHorizonCos(uv - uvOffset,
                                              mip,
                                              halfDims,
                                              fullMax,
                                              viewPos,
                                              V,
                                              falloffStart,
                                              invFalloffLen,
                                              maxHorizonCos2);
        }

        float h1 = clamp(FastAcos(clamp(maxHorizonCos1, -1.0f, 1.0f)), 0.0f, n + PI * 0.5f);
        float h2 = clamp(FastAcos(clamp(maxHorizonCos2, -1.0f, 1.0f)), 0.0f, PI * 0.5f - n);

        float sinH1, cosH1, sinH2, cosH2;
        sincos(h1, sinH1, cosH1);
        sincos(h2, sinH2, cosH2);

        float cos2h1mN = (2.0f * cosH1 * cosH1 - 1.0f) * cosNorm + (2.0f * sinH1 * cosH1) * sinNorm;
        float cos2h2pN = (2.0f * cosH2 * cosH2 - 1.0f) * cosNorm - (2.0f * sinH2 * cosH2) * sinNorm;

        float iarc1 = (-cos2h1mN + cosNorm + 2.0f * h1 * sinNorm) * 0.25f;
        float iarc2 = (-cos2h2pN + cosNorm - 2.0f * h2 * sinNorm) * 0.25f;

        visibilitySum += projectedNormalLen * (iarc1 + iarc2);
        weightSum += projectedNormalLen * (cosNorm + n * sinNorm);

        if (computeBent)
        {
            float cosH1_3 = cosH1 * cosH1 * cosH1;
            float sinH1_3 = sinH1 * sinH1 * sinH1;
            float cosH2_3 = cosH2 * cosH2 * cosH2;
            float sinH2_3 = sinH2 * sinH2 * sinH2;

            float iV = ((2.0f - cosH1_3 - cosH2_3) * cosNorm + (sinH1_3 - sinH2_3) * sinNorm) / 3.0f;
            float iT = ((sinH1_3 - sinH2_3) * cosNorm) / 3.0f +
                       ((4.0f / 3.0f) - (cosH1 + cosH2) + (cosH1_3 + cosH2_3) / 3.0f) * sinNorm;

            // Control-variate form: accumulate deviation from each slice's exact unoccluded integral
            // (2/3 cosNorm along V, 4/3 sinNorm along T) so off-axis perspective foreshortening and
            // finite slice counts introduce zero drift on unoccluded surfaces.
            float deltaV = iV - (2.0f / 3.0f) * cosNorm;
            float deltaT = iT - (4.0f / 3.0f) * sinNorm;
            bentNormalDeltaVS += projectedNormalLen * (deltaV * V + deltaT * tangentVec);
            validSliceCount += 1.0f;
        }
    }

    float rawVis = saturate(weightSum > 1e-5f ? (visibilitySum / weightSum) : 1.0f);
    if (!computeBent)
        return float4(0.0f, 0.0f, 0.0f, rawVis);

    float3 bentNormalVS = N * (2.0f / 3.0f) +
                          (validSliceCount > 0.0f ? (bentNormalDeltaVS / validSliceCount) : float3(0.0f, 0.0f, 0.0f));
    if (dot(bentNormalVS, bentNormalVS) > 1e-8f)
        bentNormalVS = normalize(bentNormalVS);
    else
        bentNormalVS = N;
    float3 rawBentWS = mul(float4(bentNormalVS, 0.0f), cb.invView).xyz;
    float3 bentNormalWS = dot(rawBentWS, rawBentWS) > 1e-8f ? normalize(rawBentWS) : worldN;
    // Store bend deviation from worldN so bilateral denoise never blurs unoccluded normal maps.
    return float4(bentNormalWS - worldN, rawVis);
}

[numthreads(8, 8, 1)]
void mainCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= uint(cb.framebuffer.x) || id.y >= uint(cb.framebuffer.y))
        return;

    RawAO[id.xy] = ComputeGTAO(id.xy);
}

#endif
