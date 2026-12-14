#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "OpenPBRMask.h"

namespace pe
{
    class Buffer;
    class Camera;
    class CommandBuffer;
    class Image;
    struct NodeId;
    class PassInfo;
    class Scene;

    inline constexpr uint32_t kVsmClipmapCount = 6u;
    inline constexpr uint32_t kVsmPagesPerAxis = 64u;
    inline constexpr uint32_t kVsmPagesPerLevel = kVsmPagesPerAxis * kVsmPagesPerAxis;      // 4096
    inline constexpr uint32_t kVsmTotalVirtualPages = kVsmClipmapCount * kVsmPagesPerLevel; // 24576
    inline constexpr uint32_t kVsmMaxSpotLights = 4u;
    inline constexpr uint32_t kVsmSpotPagesPerAxis = 4u;
    inline constexpr uint32_t kVsmSpotPagesPerLevel = kVsmSpotPagesPerAxis * kVsmSpotPagesPerAxis; // 16
    inline constexpr uint32_t kVsmSpotVirtualPages = kVsmMaxSpotLights * kVsmSpotPagesPerLevel;    // 64
    inline constexpr uint32_t kVsmMaxPointLights = 4u;
    inline constexpr uint32_t kVsmPointFacesPerLight = 6u;
    inline constexpr uint32_t kVsmPointMaxFaces = kVsmMaxPointLights * kVsmPointFacesPerLight; // 24
    inline constexpr uint32_t kVsmPointPagesPerAxis = 4u;
    inline constexpr uint32_t kVsmPointPagesPerLevel = kVsmPointPagesPerAxis * kVsmPointPagesPerAxis;  // 16
    inline constexpr uint32_t kVsmPointVirtualPages = kVsmPointMaxFaces * kVsmPointPagesPerLevel;      // 384
    inline constexpr uint32_t kVsmSpotLevelBase = kVsmClipmapCount;                                    // 6
    inline constexpr uint32_t kVsmPointLevelBase = kVsmSpotLevelBase + kVsmMaxSpotLights;              // 10
    inline constexpr uint32_t kVsmTotalLevels = kVsmPointLevelBase + kVsmPointMaxFaces;                // 34
    inline constexpr uint32_t kVsmPointPageTableOffset = kVsmTotalVirtualPages + kVsmSpotVirtualPages; // 24640
    inline constexpr uint32_t kVsmTotalPageTableEntries =
        kVsmTotalVirtualPages + kVsmSpotVirtualPages + kVsmPointVirtualPages; // 25024
    inline constexpr uint32_t kVsmRequestSummarySlot = kVsmTotalPageTableEntries;
    inline constexpr uint32_t kVsmRequestBufferCount = kVsmTotalPageTableEntries + 1u;
    inline constexpr uint32_t kVsmPageSize = 128u;
    inline constexpr uint32_t kVsmVirtualSize = kVsmPagesPerAxis * kVsmPageSize;           // 8192
    inline constexpr uint32_t kVsmSpotVirtualSize = kVsmSpotPagesPerAxis * kVsmPageSize;   // 512
    inline constexpr uint32_t kVsmPointVirtualSize = kVsmPointPagesPerAxis * kVsmPageSize; // 512
    inline constexpr uint32_t kVsmAtlasPagesPerAxis = 32u;
    inline constexpr uint32_t kVsmPhysicalPageCount = kVsmAtlasPagesPerAxis * kVsmAtlasPagesPerAxis; // 1024
    inline constexpr uint32_t kVsmAtlasSize = kVsmAtlasPagesPerAxis * kVsmPageSize;                  // 4096
    inline constexpr uint32_t kVsmPageValidBit = 0x80000000u;
    inline constexpr uint32_t kVsmMaxDirtyPagesPerLevel = 64u;
    inline constexpr uint32_t kVsmMaxDrawsPerPage = 16384u;
    inline constexpr uint32_t kVsmMaxAlphaCutDrawsPerPage = 4096u;

    struct VsmUniforms
    {
        uint32_t vsmEnabled = 0;
        uint32_t vsmScreenWidth = 0;
        uint32_t vsmScreenHeight = 0;
        float vsmMarkMarginTexels = 2.0f;
        vec4 vsmCameraPos = vec4(0.f);
        mat4 vsmInvViewProj = mat4(1.f);
        vec4 vsmLevelParams[6]{}; // x = texelSizeWorld, y = levelWorldSize, z = pageWorldSize, w = splitMaxDist
        mat4 vsmViewProj[6]{};    // world -> clip space matching ShadowsVS
        vec4 vsmCamForward = vec4(0.f);
        uint32_t vsmSpotCount = 0;
        uint32_t vsmPointLightCount = 0;
        float vsmPointNormalBias = 0.f;
        float vsmPointFilterRadius = 0.f;
        vec4 vsmSpotParams[4]{}; // x = spotLightIndex, y = range, z = normalBiasScale, w = active
        mat4 vsmSpotViewProj[4]{};
        vec4 vsmPointPosRange[4]{};      // xyz = worldPos, w = range
        vec4 vsmPointParams[4]{};        // x = pointLightIndex, y = normalBiasScale, z = active, w = unused
        mat4 vsmPointFaceViewProj[24]{}; // 4 point lights * 6 cube faces (+X, -X, +Y, -Y, +Z, -Z)
    };
    static_assert(sizeof(VsmUniforms) == 2592, "VsmUniforms must match VsmMarkPagesCS.hlsl and Lighting.hlsl");
    static_assert(sizeof(VsmUniforms) <= 16384, "VsmUniforms must fit within 16 KB UBO limit");

    void BuildLocalShadowViews(Scene &scene, Camera *camera, VsmUniforms &out);
    void ConfigureAlphaCutShadow(std::shared_ptr<PassInfo> &info, const char *name, bool generated, bool pull);

    struct VsmStats
    {
        bool enabled = false;
        uint32_t physicalPages = 0;
        uint32_t allocatedPages = 0;
        uint32_t dirtyPagesLastFrame = 0;
        uint32_t cachedHitsLastFrame = 0;
        uint64_t totalPageRenders = 0;
        uint64_t invalidations = 0;
        uint32_t staticPagesCached = 0;
        uint32_t dynamicPagesComposited = 0;
        uint64_t totalDynamicComposites = 0;
    };

    class VirtualShadowMapPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void DeclareOutputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

        [[nodiscard]] bool HasLiveResources() const;
        [[nodiscard]] Image *GetPhysicalAtlas() const { return m_physicalAtlas; }
        [[nodiscard]] Buffer *GetPageTableBuffer() const { return m_pageTableBuffer; }
        [[nodiscard]] Buffer *GetUniform(uint32_t frame) const;
        [[nodiscard]] VsmStats GetStats() const;
        void SetScene(Scene *scene) { m_scene = scene; }
        // MaterialX opacity-mask casters draw through their generated mask module, once per mesh-constants copy.
        OpenPBRMask &GetMasks() { return m_masks; }
        OpenPBRMask &GetDynamicMasks() { return m_dynamicMasks; }
        void SyncMaskModules(Scene &scene, bool enabled);

    private:
        struct WorldPageKey
        {
            uint32_t level = 0;
            int32_t worldX = 0;
            int32_t worldY = 0;

            bool operator==(const WorldPageKey &other) const noexcept
            {
                return level == other.level && worldX == other.worldX && worldY == other.worldY;
            }
        };

        struct WorldPageKeyHash
        {
            size_t operator()(const WorldPageKey &k) const noexcept
            {
                size_t h = std::hash<uint32_t>{}(k.level);
                h ^= std::hash<int32_t>{}(k.worldX) + 0x9e3779b9u + (h << 6) + (h >> 2);
                h ^= std::hash<int32_t>{}(k.worldY) + 0x9e3779b9u + (h << 6) + (h >> 2);
                return h;
            }
        };

        struct PhysicalPageSlot
        {
            bool occupied = false;
            bool fallbackOnly = false;
            bool staticValid = false;
            bool dynamicDirty = false;
            bool hasDynamicOverlay = false;
            uint32_t level = 0;
            int32_t worldPageX = 0;
            int32_t worldPageY = 0;
            uint64_t lastUsedFrame = 0;
        };

        struct DynamicDrawItem
        {
            uint32_t slot = 0;
            uint32_t indexCount = 0;
            uint32_t firstIndex = 0;
            int32_t vertexOffset = 0;
            uint32_t lodCount = 1;
            uint32_t lodShift = 0;
            bool lodEnabled = true;
            bool isAlphaCut = false;
            float lodBias = 1.0f;
            std::array<uint32_t, 4> lodIndexOffset{};
            std::array<uint32_t, 4> lodIndexCount{};
            AABB worldAABB{};
        };

        struct DirtyPage
        {
            uint32_t localX = 0;
            uint32_t localY = 0;
            uint32_t physX = 0;
            uint32_t physY = 0;
        };
        static_assert(sizeof(DirtyPage) == 16, "DirtyPage must match uint4 in VsmBinDrawsCS.hlsl");

        struct RequestedMiss
        {
            uint32_t level = 0;
            uint32_t localX = 0;
            uint32_t localY = 0;
            int32_t worldX = 0;
            int32_t worldY = 0;
            bool fallbackOnly = false;
        };

        struct SpotLightCacheState
        {
            bool active = false;
            uint32_t gpuSpotIndex = UINT32_MAX;
            const NodeId *nodeId = nullptr;
            uint32_t nodeRevision = 0u;
            vec3 position = vec3(0.f);
            vec3 direction = vec3(0.f, 0.f, -1.f);
            float outerHalfAngleDeg = 0.f;
            float range = 0.f;
            mat4 viewProj = mat4(1.f);
            float texelSizeWorld = 0.f;
            uint64_t ownerGeneration = 0ull;
            uint64_t projectionGeneration = 0ull;
        };

        struct PointLightCacheState
        {
            bool active = false;
            uint32_t gpuPointIndex = UINT32_MAX;
            const NodeId *nodeId = nullptr;
            uint32_t nodeRevision = 0u;
            vec3 position = vec3(0.f);
            float range = 0.f;
            std::array<mat4, kVsmPointFacesPerLight> faceViewProj{};
            float texelSizeWorld = 0.f;
            uint64_t ownerGeneration = 0ull;
            uint64_t projectionGeneration = 0ull;
        };

        struct CachedMeshConstantsVersion
        {
            uint64_t staticMaskVersion = 0ull;
            uint64_t meshConstantsVersion = 0ull;
            uint64_t sourceBufferId = 0ull;
            uint32_t meshCount = 0u;
            bool valid = false;

            bool operator==(const CachedMeshConstantsVersion &other) const noexcept
            {
                return valid &&
                       other.valid &&
                       staticMaskVersion == other.staticMaskVersion &&
                       meshConstantsVersion == other.meshConstantsVersion &&
                       sourceBufferId == other.sourceBufferId &&
                       meshCount == other.meshCount;
            }
        };

        struct ClusterPullDecision
        {
            bool runClusterTraversal = false;
            bool useClusterPull = false;
        };

        [[nodiscard]] const mat4 &LevelViewProj(uint32_t level) const;
        [[nodiscard]] uint32_t LevelPagesPerAxis(uint32_t level) const;
        [[nodiscard]] uint32_t LevelVirtualSize(uint32_t level) const;
        [[nodiscard]] uint32_t LevelPageTableOffset(uint32_t level) const;
        [[nodiscard]] int32_t LevelOriginX(uint32_t level) const;
        [[nodiscard]] int32_t LevelOriginY(uint32_t level) const;
        [[nodiscard]] float LevelTexelSizeWorld(uint32_t level) const;

        void EnsurePerFrameBuffers();
        void DestroyPerFrameBuffers();
        void EnsureBinBuffers();
        void DestroyBinBuffers();
        void EnsureAlphaCutBinBuffers();
        void DestroyAlphaCutBinBuffers();
        void DestroyStaticMeshConstants();
        void DestroyDynamicMeshConstants();
        void RefreshAlphaCutCasterPresence();
        void CalculateClipmaps(Camera *camera);
        friend void BuildLocalShadowViews(Scene &scene, Camera *camera, VsmUniforms &out);
        static uint32_t SelectSpotViews(Scene *scene,
                                        std::array<SpotLightCacheState, kVsmMaxSpotLights> &nextStates,
                                        float resolution);

        void CalculateSpotLights(Scene *scene);
        void CalculatePointLights(Scene *scene, Camera *camera);
        void InvalidateSpotSlot(uint32_t spotSlot);
        void InvalidatePointSlot(uint32_t pointSlot);
        void BindScene(PassInfo &info, Scene &scene, uint32_t frame, Buffer *meshConstants);
        void BindAlphaCutScene(PassInfo &info, Scene &scene, uint32_t frame, Buffer *meshConstants);
        void DrawMaskCasters(CommandBuffer *cmd,
                             const OpenPBRMask &masks,
                             const mat4 &vp,
                             uint32_t frame,
                             uint32_t page,
                             bool binned,
                             Buffer *alphaCutIndirect,
                             Buffer *counters) const;
        void UpdateFrameDescriptors(uint32_t frame, Scene *scene);
        [[nodiscard]] ClusterPullDecision EvaluateClusterPull(float texelSizeWorld,
                                                              const PassInfo *cullPass,
                                                              const PassInfo *traversePass,
                                                              const PassInfo *emitPass,
                                                              const PassInfo *pullOpaquePass,
                                                              const PassInfo *pullAlphaCutPass,
                                                              bool needsAlphaCut) const;
        void InvalidateCache(const vec3 &lightDir,
                             float depthCenterZ,
                             float shadowDistance,
                             const std::array<float, 3> &depthBias,
                             float shadowLodBias,
                             float clusterErrorPixels,
                             bool clusterGeometry,
                             bool lodEnabled,
                             float lodBias,
                             const std::array<float, 3> &lodDistances,
                             uint64_t fullInvVersion,
                             uint64_t transformVersion);
        void RebuildDynamicNodeTracking();
        void RebuildDynamicSlots();
        void ProcessTransformUpdates();
        void InvalidateWpoDynamicPages();
        void InvalidatePagesInBounds(const std::vector<AABB> &bounds, bool staticInvalidate);
        void ProcessPageRequests(uint32_t frame, bool invalidate);
        uint32_t AllocateOrEvictSlot(bool allowEvictFallback);
        uint32_t AllocateOldestFallbackSlot();
        void RebuildCpuPageTable();
        void UploadPageTableIfDirty(CommandBuffer *cmd);
        bool PrepareBinLevelBuffers(CommandBuffer *cmd,
                                    uint32_t level,
                                    const std::vector<DirtyPage> &dirtyPages,
                                    uint32_t frame,
                                    Buffer *srcIndirect,
                                    Buffer *srcCounters,
                                    Buffer *dstCounters,
                                    Buffer *dstIndirect,
                                    bool uploadDirtyPages,
                                    uint32_t dirtyPageSlotOffset = 0u);
        bool BinBucketDraws(CommandBuffer *cmd,
                            PassInfo &binPassInfo,
                            uint32_t level,
                            const std::vector<DirtyPage> &dirtyPages,
                            uint32_t frame,
                            Buffer *srcIndirect,
                            Buffer *srcCounters,
                            uint32_t srcCounterIndex,
                            uint32_t maxInputDraws,
                            Buffer *dstCounters,
                            Buffer *dstIndirect,
                            uint32_t maxDrawsPerPage,
                            bool uploadDirtyPages,
                            Buffer *meshConstantsOverride = nullptr,
                            uint32_t dirtyPageSlotOffset = 0u);
        Buffer *SyncStaticMeshConstants(CommandBuffer *cmd, uint32_t frame);
        Buffer *SyncDynamicMeshConstants(CommandBuffer *cmd, uint32_t frame);
        void RenderDirtyLevelPages(CommandBuffer *cmd,
                                   uint32_t level,
                                   const std::vector<DirtyPage> &dirtyPages,
                                   uint32_t frame,
                                   uint32_t regularCount,
                                   bool hasVoxels,
                                   uint32_t voxelCount,
                                   Buffer *staticMc);
        void GatherDynamicDrawItems();
        void CompositeAndDrawDynamicPages(CommandBuffer *cmd,
                                          const std::array<std::vector<DirtyPage>, kVsmTotalLevels> &compositePagesByLevel,
                                          uint32_t frame);
        void RecordPageMarking(CommandBuffer *cmd, uint32_t frame);

        Image *m_physicalAtlas = nullptr;
        Image *m_staticPhysicalAtlas = nullptr;
        Image *m_depthStencil = nullptr;
        Buffer *m_pageTableBuffer = nullptr;
        std::vector<Buffer *> m_uniforms;
        std::vector<Buffer *> m_pageRequests;
        std::vector<Buffer *> m_pageRequestsReadback;
        std::vector<Buffer *> m_binDirtyPages;
        std::vector<Buffer *> m_binCounters;
        std::vector<Buffer *> m_binIndirect;
        std::vector<Buffer *> m_binAlphaCutCounters;
        std::vector<Buffer *> m_binAlphaCutIndirect;
        std::vector<Buffer *> m_staticMeshConstants;
        std::vector<CachedMeshConstantsVersion> m_staticMcSyncedVersion;
        std::vector<Buffer *> m_dynamicMeshConstants;
        std::vector<CachedMeshConstantsVersion> m_dynamicMcSyncedVersion;
        std::vector<bool> m_requestsRecorded;
        std::vector<uint64_t> m_recordedGridGeneration;
        std::vector<uint64_t> m_recordedPageRemovalVersion;
        std::vector<std::array<int32_t, kVsmClipmapCount>> m_recordedOriginX;
        std::vector<std::array<int32_t, kVsmClipmapCount>> m_recordedOriginY;
        std::vector<std::array<uint64_t, kVsmMaxSpotLights>> m_recordedSpotOwnerGenerations;
        std::vector<std::array<uint64_t, kVsmMaxSpotLights>> m_recordedSpotProjectionGenerations;
        std::vector<std::array<uint64_t, kVsmMaxPointLights>> m_recordedPointOwnerGenerations;
        std::vector<std::array<uint64_t, kVsmMaxPointLights>> m_recordedPointProjectionGenerations;

        std::shared_ptr<PassInfo> m_clusterPullPassInfo;
        std::shared_ptr<PassInfo> m_alphaCutPassInfo;
        std::shared_ptr<PassInfo> m_alphaCutClusterPullPassInfo;
        std::shared_ptr<PassInfo> m_dynamicPassInfo;
        std::shared_ptr<PassInfo> m_dynamicClusterPullPassInfo;
        std::shared_ptr<PassInfo> m_dynamicAlphaCutPassInfo;
        std::shared_ptr<PassInfo> m_dynamicAlphaCutClusterPullPassInfo;
        std::shared_ptr<PassInfo> m_copyTilePassInfo;
        std::shared_ptr<PassInfo> m_voxelPassInfo;
        std::shared_ptr<PassInfo> m_markPagesPassInfo;
        std::shared_ptr<PassInfo> m_clearTilePassInfo;
        std::shared_ptr<PassInfo> m_cullPassInfo;
        std::shared_ptr<PassInfo> m_dynamicCullPassInfo;
        std::shared_ptr<PassInfo> m_binOpaquePassInfo;
        std::shared_ptr<PassInfo> m_binAlphaCutPassInfo;
        std::shared_ptr<PassInfo> m_dynamicBinOpaquePassInfo;
        std::shared_ptr<PassInfo> m_dynamicBinAlphaCutPassInfo;
        std::shared_ptr<PassInfo> m_clusterTraversePassInfo;
        std::shared_ptr<PassInfo> m_dynamicClusterTraversePassInfo;
        std::shared_ptr<PassInfo> m_clusterEmitPassInfo;
        std::shared_ptr<PassInfo> m_dynamicClusterEmitPassInfo;

        Scene *m_scene = nullptr;
        VsmUniforms m_ubo{};
        VsmStats m_stats{};

        vec3 m_lightDir = vec3(0.f, -1.f, 0.f);
        vec3 m_lastLightDir = vec3(0.f, -1.f, 0.f);
        float m_camLightZ = 0.f;
        float m_depthCenterZ = 0.f;
        float m_pendingDepthCenterZ = 0.f;
        float m_maxCasterDepth = 250.f;
        float m_lastShadowDistance = 0.f;
        float m_pendingShadowDistance = 0.f;
        std::array<float, 3> m_cachedDepthBias{0.0f, 0.0f, 0.0f};
        std::array<float, 3> m_pendingDepthBias{0.0f, 0.0f, 0.0f};
        float m_cachedShadowLodBias = -1.0f;
        float m_pendingShadowLodBias = -1.0f;
        float m_cachedClusterErrorPixels = -1.0f;
        float m_pendingClusterErrorPixels = -1.0f;
        bool m_cachedClusterGeometry = false;
        bool m_pendingClusterGeometry = false;
        bool m_cachedLodEnabled = false;
        bool m_pendingLodEnabled = false;
        float m_cachedLodBias = -1.0f;
        float m_pendingLodBias = -1.0f;
        std::array<float, 3> m_cachedLodDistances{0.0f, 0.0f, 0.0f};
        std::array<float, 3> m_pendingLodDistances{0.0f, 0.0f, 0.0f};
        std::array<int32_t, kVsmClipmapCount> m_originPageX{};
        std::array<int32_t, kVsmClipmapCount> m_originPageY{};

        std::array<PhysicalPageSlot, kVsmPhysicalPageCount> m_physicalSlots{};
        std::unordered_map<WorldPageKey, uint32_t, WorldPageKeyHash> m_worldKeyToSlot;
        std::vector<uint32_t> m_cpuPageTable;
        std::vector<uint32_t> m_prevUploadedPageTable;
        std::vector<RequestedMiss> m_pendingMisses;
        std::vector<uint32_t> m_lastActiveSlots;
        std::unordered_map<WorldPageKey, size_t, WorldPageKeyHash> m_queuedMissKeys;
        std::array<std::vector<DirtyPage>, kVsmTotalLevels> m_dirtyPagesByLevel;
        std::array<std::vector<DirtyPage>, kVsmTotalLevels> m_dynamicDirtyPagesByLevel;
        std::array<uint32_t, kVsmTotalLevels> m_dynamicScanCursor{};
        std::array<SpotLightCacheState, kVsmMaxSpotLights> m_spotCache{};
        std::array<bool, kVsmMaxSpotLights> m_pendingSpotInvalidate{};
        std::array<PointLightCacheState, kVsmMaxPointLights> m_pointCache{};
        std::array<bool, kVsmMaxPointLights> m_pendingPointInvalidate{};

        std::vector<uint8_t> m_nodeIsDynamic;
        std::vector<uint8_t> m_nodePrevVisible;
        std::vector<AABB> m_nodeLastAabb;
        std::vector<uint32_t> m_dynamicNodeIndices;
        std::vector<uint32_t> m_dynamicSlotList;
        std::vector<DynamicDrawItem> m_dynamicDrawItems;

        uint64_t m_frameCounter = 0;
        uint64_t m_lastExecuteFrameCounter = ~0ull;
        uint64_t m_gridGeneration = 0;
        uint64_t m_pageRemovalVersion = 1ull;
        uint64_t m_staticMaskVersion = 1ull;
        uint64_t m_lastFullInvalidationVersion = ~0ull;
        uint64_t m_lastTransformVersion = ~0ull;
        uint64_t m_alphaCutPresenceGeoVersion = ~0ull;
        uint64_t m_alphaCutPresenceFullInvVersion = ~0ull;
        uint64_t m_alphaCutPresenceMeshConstantsVersion = ~0ull;
        uint32_t m_lastReqScanHits = 0u;
        bool m_hasAlphaCutCasters = false;
        OpenPBRMask m_masks;        // static pages: VsmStaticMeshConstants hides dynamic casters
        OpenPBRMask m_dynamicMasks; // dynamic pages: VsmDynamicMeshConstants hides static casters
        bool m_maskEnabled = false;
        size_t m_maskModuleCount = 0;
        bool m_cacheInitialized = false;
        bool m_pendingFullInvalidate = false;
        bool m_pendingSceneInvalidated = false;
        bool m_pendingGridChanged = false;
        bool m_atlasNeedsFullClear = true;
        bool m_pageTableUploadedOnce = false;
        bool m_cpuPageTableDirty = true;
    };
} // namespace pe
