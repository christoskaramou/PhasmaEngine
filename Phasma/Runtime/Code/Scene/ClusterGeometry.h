#pragma once
#include "API/Vertex.h"
#include <filesystem>

namespace pe
{
    struct ClusterGroup
    {
        float center[3];
        float radius;
        float error;
    };

    struct GeometryCluster
    {
        float center[3];
        float radius;
        uint32_t indexOffset;
        uint32_t indexCount;
        uint32_t group;
        int32_t refinedGroup;
    };

    static_assert(sizeof(ClusterGroup) == 20 && sizeof(GeometryCluster) == 32);

    constexpr uint32_t kBakedPageFlagCompressed = 1u << 0;
    constexpr uint32_t kBakedPageFlagHasVertices = 1u << 1;
    constexpr uint32_t kBakedPageFlagPinned = 1u << 2;

    struct BakedClusterPage
    {
        uint64_t payloadOffset = 0; // byte offset relative to start of .pemesh within diskFile
        uint32_t diskBytes = 0;
        uint32_t rawIndexCount = 0;
        uint32_t baseVertexIndex = 0;
        uint32_t flags = 0;
        uint64_t indexHash = 0;
        uint32_t firstClusterInOrder = 0;
        uint32_t clusterCount = 0;
        uint32_t groupDepth = 0;
        uint64_t vertexPayloadOffset = 0; // byte offset relative to start of .pemesh within diskFile
        uint32_t vertexPayloadBytes = 0;
        uint32_t uniqueVertexCount = 0;

        bool IsCompressed() const { return (flags & kBakedPageFlagCompressed) != 0u; }
        bool HasBakedVertices() const { return (flags & kBakedPageFlagHasVertices) != 0u; }
        bool IsPinned() const { return (flags & kBakedPageFlagPinned) != 0u; }
    };

    struct ClusterGeometry
    {
        std::vector<ClusterGroup> groups;
        std::vector<GeometryCluster> clusters;
        std::vector<uint32_t> indices;
        std::filesystem::path diskFile;
        uint64_t diskBaseOffset = 0;    // byte offset of .pemesh start within diskFile (0 if loose)
        uint64_t indicesFileOffset = 0; // byte offset of raw uint32_t indices array in diskFile (0 if memory-only)
        std::vector<BakedClusterPage> bakedPages;
    };

    constexpr uint32_t kClusterPageIndices = 16384u; // 64 KiB of uint32_t indices per streaming page
    constexpr uint32_t kClusterPageInvalid = 0xFFFFFFFFu;

    struct PlannedClusterPage
    {
        uint32_t firstClusterInOrder = 0;
        uint32_t clusterCount = 0;
        uint32_t rawIndexCount = 0;
        uint32_t groupDepth = 0;
        bool pinned = false;
        bool contiguousSource = false;
        uint32_t sourceStartIndex = 0;
        uint32_t multiPageGroup = kClusterPageInvalid;
        std::vector<uint32_t> parentPages;
        std::vector<uint32_t> childPages;
    };

    struct ClusterPageLayout
    {
        std::vector<PlannedClusterPage> pages;
        std::vector<std::vector<uint32_t>> multiPageGroups;
        std::vector<uint32_t> groupPage;
        std::vector<std::vector<uint32_t>> groupPages;
        std::vector<uint32_t> clusterPage;
        std::vector<uint32_t> clusterLocalOffset;
    };

    struct ClusterPageRefGPU
    {
        uint32_t myPageId;
        uint32_t refinedPageId; // kClusterPageInvalid if refinedGroup < 0
    };
    static_assert(sizeof(ClusterPageRefGPU) == 8);

    struct GeometryClusterGPU
    {
        float bounds[4];
        float coarserBounds[4];
        float finerBounds[4];
        float coarserError;
        float finerError;
        uint32_t firstIndex;
        uint32_t indexCount;
    };
    static_assert(sizeof(GeometryClusterGPU) == 64);

    struct ClusterBvhNodeGPU
    {
        float bounds[4];       // xyz = sphere center, w = radius (conservatively encloses all cluster, coarser & finer spheres in subtree)
        float maxCoarserError; // max(coarserError) in subtree (FLT_MAX for terminal groups)
        float minFinerError;   // min(finerError) in subtree (0.f if any cluster in subtree has refinedGroup < 0)
        uint32_t childOffset;  // internal: first child node index (mesh-local); leaf: first cluster index in clusterOrder
        uint32_t childCount;   // internal: 1..8 (bit 31 == 0); leaf: clusterCount | kClusterBvhLeafBit
    };
    static_assert(sizeof(ClusterBvhNodeGPU) == 32);

    constexpr uint32_t kClusterBvhLeafBit = 0x80000000u;
    constexpr uint32_t kClusterBvhNodeWidth = 8u;

    struct ClusterBvhBuildResult
    {
        std::vector<ClusterBvhNodeGPU> nodes; // [0..rootCount) are the per-level roots
        std::vector<uint32_t> clusterOrder;   // permutation of [0..geometry.clusters.size()) grouped contiguously by group
        uint32_t rootCount = 0;               // number of per-level roots (== levelCount)
        uint32_t maxDepth = 0;                // max edges from a root to a leaf (0 if all roots are leaves)
    };

    // 8-byte quantized position + tangent handedness bit (matches ClusterCommon.hlsl PeUnpackClusterPosition).
    // Quantized against the owning mesh's local AABB [aabbMin, aabbMax] so vertices shared across cluster
    // boundaries decode to bit-identical float3 coordinates (zero cracks).
    //   w0: posX[0..20] (21-bit UNORM) | posY_lo[21..31] (low 11 bits of 21-bit UNORM Y)
    //   w1: posY_hi[0..9] (high 10 bits of 21-bit UNORM Y) | posZ[10..30] (21-bit UNORM) | tangentSign[31] (1 if tangent.w < 0)
    struct ClusterPositionGPU
    {
        uint32_t w0;
        uint32_t w1;
    };
    static_assert(sizeof(ClusterPositionGPU) == 8);

    // 20-byte packed cluster shading attributes (matches ClusterCommon.hlsl PeUnpackClusterAttribute).
    //   octNormal:  2 x int16_t snorm octahedral normal (low 16 = x, high 16 = y)
    //   octTangent: 2 x int16_t snorm octahedral tangent (low 16 = x, high 16 = y)
    //   uv:         full fp32 float2 (preserves precision for high-tiling UVs)
    //   colorRgba8: 4 x uint8_t UNORM RGBA (R=bits 0..7, G=8..15, B=16..23, A=24..31)
    struct ClusterAttributeGPU
    {
        uint32_t octNormal;
        uint32_t octTangent;
        float uv[2];
        uint32_t colorRgba8;
    };
    static_assert(sizeof(ClusterAttributeGPU) == 20);

    ClusterPositionGPU PackClusterPosition(const float pos[3],
                                           float tangentW,
                                           const float aabbMin[3],
                                           const float aabbMax[3]);

    ClusterAttributeGPU PackClusterAttribute(const Vertex &v);

    void PackClusterVertices(std::span<const Vertex> vertices,
                             const float aabbMin[3],
                             const float aabbMax[3],
                             std::vector<ClusterPositionGPU> &outPositions,
                             std::vector<ClusterAttributeGPU> &outAttributes);

    bool ValidateClusterGeometry(const ClusterGeometry &geometry, size_t vertexCount);
    ClusterGeometry BuildClusterGeometry(std::span<const Vertex> vertices, std::span<const uint32_t> indices);
    ClusterBvhBuildResult BuildClusterBvh(const ClusterGeometry &geometry);

    ClusterPageLayout BuildClusterPageLayout(const ClusterGeometry &geometry,
                                             const ClusterBvhBuildResult &bvh,
                                             bool requireContiguousSource = false);

    uint64_t HashClusterIndices(std::span<const uint32_t> indices, uint64_t seed = 14695981039346656037ull);

    void EncodeClusterPageIndices(std::span<const uint32_t> indices,
                                  std::vector<uint8_t> &outPayload,
                                  uint32_t &outBaseVertexIndex,
                                  bool &outCompressed);
} // namespace pe
