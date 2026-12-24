#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "API/Shader.h"
#include "OpenPBRMask.h"

namespace pe
{
    class Buffer;
    class Camera;
    class CommandBuffer;
    class Image;
    struct Mesh;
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
    inline constexpr uint32_t kVsmNextSunLevelBase = kVsmPointLevelBase + kVsmPointMaxFaces;           // 34
    inline constexpr uint32_t kVsmTotalLevels = kVsmNextSunLevelBase + kVsmClipmapCount;               // 40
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

    // The sun owns two sets of clipmap levels: the one on screen and the next direction's, drawn before it is shown.
    constexpr bool IsNextSunLevel(uint32_t level)
    {
        return level >= kVsmNextSunLevelBase;
    }

    constexpr bool IsSunLevel(uint32_t level)
    {
        return level < kVsmClipmapCount || IsNextSunLevel(level);
    }

    constexpr uint32_t SunClipmap(uint32_t level)
    {
        return IsNextSunLevel(level) ? level - kVsmNextSunLevelBase : level;
    }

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

    // Counter slots ShadowCullCS writes for its indirect lists.
    constexpr uint32_t kShadowRegularCounter = 0u;
    constexpr uint32_t kShadowVoxelCounter = 1u;
    constexpr uint32_t kShadowAlphaCutCounter = 3u; // legacy cutouts and generated masks
    constexpr uint32_t kShadowTintCounter = 4u;

    // Setup shared by the cascade and the virtual shadow passes.
    void ConfigureShadowRasterPassInfo(std::shared_ptr<PassInfo> &passInfo,
                                       const std::string &name,
                                       const std::string &shaderPath,
                                       const std::vector<Define> &vertDefines = {},
                                       const std::string &fragShaderPath = {});
    void ConfigureAlphaCutShadow(std::shared_ptr<PassInfo> &info, const char *name, bool generated, bool pull);
    void ConfigureComputePassInfo(std::shared_ptr<PassInfo> &info,
                                  const std::string &name,
                                  const std::string &shaderPath,
                                  const std::vector<Define> &defines = {});
    void SetShadowDepthBias(CommandBuffer *cmd);
    [[nodiscard]] std::array<vec4, 6> ExtractFrustumPlanes(const mat4 &m);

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

    // Settings baked into every cached page: a change to any of them redraws the whole atlas.
    struct VsmRasterSettings
    {
        std::array<float, 3> depthBias{};
        float shadowLodBias = -1.0f;
        float clusterErrorPixels = -1.0f;
        bool clusterGeometry = false;
        bool lodEnabled = false;
        float lodBias = -1.0f;
        std::array<float, 3> lodDistances{};

        bool operator==(const VsmRasterSettings &) const = default;
    };

    // Inclusive page rectangle of one level, in pages from the level's current origin.
    struct VsmPageRange
    {
        int64_t minX;
        int64_t maxX;
        int64_t minY;
        int64_t maxY;

        bool Contains(int64_t x, int64_t y) const
        {
            return minX <= x && x <= maxX && minY <= y && y <= maxY;
        }
    };

    // One sun direction and the clipmap grid drawn along it.
    struct VsmSunView
    {
        vec3 lightDirection = vec3(0.f, -1.f, 0.f);
        mat4 lightRotation = mat4(1.f);
        vec3 cameraLightSpace = vec3(0.f);
        float depthCenterZ = 0.f;
        float level0Width = 0.f;
        std::array<int32_t, kVsmClipmapCount> originX{};
        std::array<int32_t, kVsmClipmapCount> originY{};
        std::array<mat4, kVsmClipmapCount> viewProj{};
    };

    struct VsmSunPage
    {
        uint32_t level = 0;
        int32_t worldX = 0;
        int32_t worldY = 0;
        bool fallbackOnly = false;
    };

    // World size of one screen pixel, as a function of view distance.
    struct VsmPixelSize
    {
        float atCamera = 0.f;
        float perMeter = 0.f;
        float radians = 0.f;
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
            uint32_t level = 0;
            int32_t worldPageX = 0;
            int32_t worldPageY = 0;
            uint64_t lastUsedFrame = 0;
        };

        using LevelSlots = std::array<std::vector<uint32_t>, kVsmTotalLevels>;

        // What moved since the last frame, as world bounds.
        struct CasterChanges
        {
            std::vector<AABB> staticBounds;       // pages here are freed
            std::vector<AABB> dynamicBounds;      // pages here get their moving casters again
            std::vector<AABB> matchedBounds;      // scene dirty bounds already covered; without the WPO pad, like them
            std::vector<AABB> posedInPlaceBounds; // skinned nodes whose bounds did not change
            bool dynamicSetChanged = false;
        };

        struct WpoCaster
        {
            AABB bounds;
            float pad = 0.0f;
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
            bool visible = false; // asked for by a pixel, not only kept ready for camera turns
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

        // How a light differs from the one its page-table slot cached.
        struct LocalLightChange
        {
            bool owner = false;         // another light took the slot
            bool projection = false;    // the cached pages no longer match the view
            bool discontinuous = false; // requests recorded for the old view are useless
        };

        // Everything a page request readback depends on. Requests recorded under an equal state still name the same pages.
        struct RequestState
        {
            uint64_t gridGeneration = 0ull;
            uint64_t pageRemovalVersion = 0ull;
            std::array<int32_t, kVsmClipmapCount> originX{};
            std::array<int32_t, kVsmClipmapCount> originY{};
            std::array<uint64_t, kVsmMaxSpotLights> spotOwners{};
            std::array<uint64_t, kVsmMaxSpotLights> spotProjections{};
            std::array<uint64_t, kVsmMaxPointLights> pointOwners{};
            std::array<uint64_t, kVsmMaxPointLights> pointProjections{};

            bool operator==(const RequestState &) const = default;
        };

        struct RecordedRequests
        {
            bool valid = false;
            RequestState state{};
            VsmSunView sunView{};
        };

        struct MeshConstantsVersion
        {
            uint64_t staticMaskVersion = 0ull;
            uint64_t meshConstantsVersion = 0ull;
            uint64_t sourceBufferId = 0ull;
            uint32_t meshCount = 0u;
            bool valid = false;

            bool operator==(const MeshConstantsVersion &) const = default;
        };

        // Per-frame copies of the scene's mesh constants with either the static or the dynamic casters hidden.
        struct MaskedMeshConstants
        {
            const char *name;
            std::vector<Buffer *> buffers;
            std::vector<MeshConstantsVersion> synced;
        };

        // The static and the dynamic page draws use the same shaders but own separate descriptor sets.
        struct CasterPipelines
        {
            PassInfo *cull = nullptr;
            PassInfo *traverse = nullptr;
            PassInfo *emit = nullptr;
            PassInfo *opaque = nullptr;
            PassInfo *opaquePull = nullptr;
            PassInfo *alphaCut = nullptr;
            PassInfo *alphaCutPull = nullptr;
            PassInfo *binOpaque = nullptr;
            PassInfo *binAlphaCut = nullptr;
        };

        struct CasterPipelineUse
        {
            bool opaque = false;
            bool opaquePull = false;
            bool alphaCut = false;
            bool alphaCutPull = false;

            void Add(bool clusterPull, bool drawsOpaque, bool drawsAlphaCut);
        };

        struct ClusterPullDecision
        {
            bool runClusterTraversal = false;
            bool useClusterPull = false;
        };

        // One culled indirect list. A binned list draws each page from its own bin and replays the whole list only for
        // pages whose bin overflowed.
        struct CasterList
        {
            Buffer *indirect = nullptr;
            Buffer *counters = nullptr;
            uint32_t counterIndex = 0u;
            Buffer *binIndirect = nullptr;
            Buffer *binCounters = nullptr;
            uint32_t maxDrawsPerPage = 0u;
            bool binned = false;
        };

        struct LevelCasterLists
        {
            CasterList opaque;
            CasterList alphaCut;
        };

        struct LevelCaster
        {
            uint32_t item = 0u; // index into m_dynamicDrawItems
            VsmPageRange pages{};
            uint32_t firstIndex = 0u;
            uint32_t indexCount = 0u;
        };

        struct DynamicPageBatch
        {
            std::vector<DirtyPage> pages;
            std::vector<uint8_t> hasOpaque;
            std::vector<uint8_t> hasAlphaCut;
            bool anyOpaque = false;
            bool anyAlphaCut = false;
            ClusterPullDecision cluster{};
        };

        [[nodiscard]] const VsmSunView &SunViewOf(uint32_t level) const;
        [[nodiscard]] const mat4 &LevelViewProj(uint32_t level) const;
        [[nodiscard]] uint32_t LevelPagesPerAxis(uint32_t level) const;
        [[nodiscard]] uint32_t LevelVirtualSize(uint32_t level) const;
        [[nodiscard]] uint32_t LevelPageTableOffset(uint32_t level) const;
        [[nodiscard]] int32_t LevelOriginX(uint32_t level) const;
        [[nodiscard]] int32_t LevelOriginY(uint32_t level) const;
        [[nodiscard]] float LevelTexelSizeWorld(uint32_t level) const;

        [[nodiscard]] static uint32_t PhysicalSlot(const DirtyPage &page) { return page.physY * kVsmAtlasPagesPerAxis + page.physX; }
        [[nodiscard]] bool LocalPageOf(const PhysicalPageSlot &slot, DirtyPage &page) const;
        [[nodiscard]] mat4 PageViewProj(uint32_t level, const DirtyPage &page) const;
        [[nodiscard]] std::array<vec4, 6> PageAreaPlanes(uint32_t level, const std::vector<DirtyPage> &pages) const;

        // Setup
        [[nodiscard]] std::array<std::shared_ptr<PassInfo> *, 21> OwnedPassInfos();
        void EnsurePerFrameBuffers();
        void DestroyPerFrameBuffers();
        void EnsureBinBuffers();
        void DestroyBinBuffers();
        void EnsureAlphaCutBinBuffers();
        void DestroyAlphaCutBinBuffers();
        void ResetCacheState();
        void BindScene(PassInfo &info, Scene &scene, uint32_t frame, Buffer *meshConstants);
        void BindAlphaCutScene(PassInfo &info, Scene &scene, uint32_t frame, Buffer *meshConstants);
        void UpdateFrameDescriptors(uint32_t frame, Scene *scene);

        // Views
        void CalculateClipmaps(Camera *camera);
        void UpdateMarkingUniforms(Camera &camera);
        void UpdatePendingInvalidation(const Scene *scene, bool sunMoved);
        void TrackSunSpeed(const vec3 &sunDirection);
        void AimSunView(VsmSunView &view, const vec3 &lightDirection, const Camera &camera) const;
        void PlaceSunView(VsmSunView &view, const Camera &camera, float level0Width);
        void UploadUniforms();
        friend void BuildLocalShadowViews(Scene &scene, Camera *camera, VsmUniforms &out);
        static uint32_t SelectSpotViews(Scene *scene,
                                        std::array<SpotLightCacheState, kVsmMaxSpotLights> &nextStates,
                                        float resolution);
        [[nodiscard]] static LocalLightChange CompareSpot(const SpotLightCacheState &next, const SpotLightCacheState &prev);
        [[nodiscard]] static LocalLightChange ComparePoint(const PointLightCacheState &next, const PointLightCacheState &prev);
        void CalculateSpotLights(Scene *scene);
        [[nodiscard]] std::array<PointLightCacheState, kVsmMaxPointLights> AssignPointSlots(Scene *scene, Camera *camera) const;
        void CalculatePointLights(Scene *scene, Camera *camera);

        // Cache invalidation
        void InvalidateLevels(uint32_t firstLevel, uint32_t levelCount);
        void InvalidateCache(uint64_t fullInvVersion, uint64_t transformVersion);
        void InvalidateChangedPages(uint64_t transformVersion, bool sunGridChanged);
        [[nodiscard]] bool ApplyPendingInvalidation();
        void RebuildDynamicNodeTracking();
        void RebuildDynamicSlots();
        void ProcessTransformUpdates();
        void TrackCasterNode(uint32_t nodeIndex, CasterChanges &changes);
        [[nodiscard]] std::vector<WpoCaster> GatherWpoCasters() const;
        template <class Predicate>
        [[nodiscard]] LevelSlots CollectLevelSlots(Predicate &&wanted) const;
        template <class Visit>
        void VisitCasterPages(const AABB &bounds, uint32_t level, std::vector<uint32_t> &levelSlots, Visit &&visit);
        void InvalidateWpoDynamicPages();
        void InvalidatePagesInBounds(const std::vector<AABB> &bounds, bool staticInvalidate);

        // Page requests
        [[nodiscard]] RequestState CurrentRequestState() const;
        bool RequestPage(uint32_t level, uint32_t localX, uint32_t localY, bool fallbackOnly, bool visible);
        uint32_t PinCoarseClipmapPages();
        [[nodiscard]] const uint32_t *RecordedRequestWords(uint32_t frame) const;
        void GatherSunRequests(const uint32_t *requests, const VsmSunView &recorded);
        uint32_t RequestSunPages(const VsmSunView &recorded);
        uint32_t ScanLocalRequests(const uint32_t *requests, uint32_t level);
        uint32_t ApplyRecordedRequests(uint32_t frame, bool invalidate);
        uint32_t AllocateMissingPages(uint32_t pageLimit);
        void AssignPage(uint32_t physSlot, const RequestedMiss &miss);
        void PlanNextSunView(const VsmSunView &recorded, uint32_t pageLimit);
        uint32_t DrawNextSunView(uint32_t frame, uint32_t pageLimit);
        void AdoptNextSunView();
        void ScheduleDynamicComposites();
        void ProcessPageRequests(uint32_t frame, bool invalidate);
        uint32_t AllocateOrEvictSlot(bool allowEvictFallback);
        uint32_t AllocateOldestFallbackSlot();
        void RebuildCpuPageTable();
        void UploadPageTableIfDirty(CommandBuffer *cmd);

        // Shared by the static and the dynamic page draws
        [[nodiscard]] CasterPipelines StaticPipelines() const;
        [[nodiscard]] CasterPipelines DynamicPipelines() const;
        [[nodiscard]] ClusterPullDecision EvaluateClusterPull(float texelSizeWorld,
                                                              const CasterPipelines &pipelines,
                                                              bool needsAlphaCut) const;
        void BindUsedPipelines(const CasterPipelines &pipelines,
                               const CasterPipelineUse &use,
                               uint32_t frame,
                               Buffer *meshConstants);
        [[nodiscard]] static bool EnsureMeshConstantsCopy(MaskedMeshConstants &copies, uint32_t frame, size_t bytes);
        static void DestroyMeshConstants(MaskedMeshConstants &copies);
        Buffer *SyncMaskedMeshConstants(CommandBuffer *cmd,
                                        MaskedMeshConstants &copies,
                                        uint32_t frame,
                                        bool hideDynamicCasters);
        void CullLevelCasters(CommandBuffer *cmd,
                              uint32_t level,
                              const std::vector<DirtyPage> &pages,
                              const CasterPipelines &pipelines,
                              bool runClusterTraversal,
                              float texelSizeWorld,
                              Buffer *meshConstants);
        [[nodiscard]] LevelCasterLists BinLevelCasters(CommandBuffer *cmd,
                                                       uint32_t level,
                                                       const std::vector<DirtyPage> &pages,
                                                       uint32_t frame,
                                                       const CasterPipelines &pipelines,
                                                       bool binOpaque,
                                                       bool binAlphaCut,
                                                       Buffer *meshConstants,
                                                       uint32_t dirtyPageOffset);
        bool BinCasterList(CommandBuffer *cmd,
                           PassInfo &binPass,
                           uint32_t level,
                           const std::vector<DirtyPage> &pages,
                           uint32_t frame,
                           const CasterList &list,
                           Buffer *meshConstants,
                           uint32_t dirtyPageOffset,
                           bool uploadDirtyPages);
        void UploadBinPages(uint32_t frame, const std::vector<DirtyPage> &pages, uint32_t dirtyPageOffset);
        void BindCasterGeometry(CommandBuffer *cmd, bool clusterPull) const;
        void PushPageConstants(CommandBuffer *cmd, const mat4 &pageViewProj) const;
        void DrawCasterList(CommandBuffer *cmd, const CasterList &list, uint32_t page) const;
        void DrawMaskCasters(CommandBuffer *cmd,
                             const OpenPBRMask &masks,
                             const mat4 &pageViewProj,
                             const CasterList &list,
                             uint32_t page) const;

        // Static pages
        void RenderStaticPages(CommandBuffer *cmd, uint32_t frame);
        void RenderDirtyLevelPages(CommandBuffer *cmd,
                                   uint32_t level,
                                   const std::vector<DirtyPage> &dirtyPages,
                                   const CasterPipelines &pipelines,
                                   uint32_t frame,
                                   uint32_t regularCount,
                                   uint32_t voxelCount,
                                   Buffer *staticMc);

        // Composite pages: the static tile plus the moving casters
        bool GatherCompositePages();
        void GatherDynamicDrawItems();
        [[nodiscard]] static DynamicDrawItem MakeDynamicDrawItem(const Mesh &mesh, uint32_t slot, const AABB &bounds);
        bool GatherLevelCasters();
        void CopyStaticTiles(CommandBuffer *cmd);
        void CompositeAndDrawDynamicPages(CommandBuffer *cmd, uint32_t frame);
        bool BatchDynamicPages(bool drawAlphaCut);
        void DrawDynamicCastersIndirect(CommandBuffer *cmd, uint32_t frame);
        void RenderDynamicLevel(CommandBuffer *cmd,
                                uint32_t level,
                                const CasterPipelines &pipelines,
                                uint32_t frame,
                                Buffer *dynamicMc);
        void SelectDirectLods(uint32_t level);
        void DrawDynamicCastersDirect(CommandBuffer *cmd, uint32_t frame);

        void ClearEmptyScene(CommandBuffer *cmd, uint32_t frame);
        void ClearAtlasesIfNeeded(CommandBuffer *cmd);
        void RecordPageMarking(CommandBuffer *cmd, uint32_t frame);
        void PublishCounters();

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
        MaskedMeshConstants m_staticMeshConstants{"VsmStaticMeshConstants_"};
        MaskedMeshConstants m_dynamicMeshConstants{"VsmDynamicMeshConstants_"};
        std::vector<RecordedRequests> m_recordedRequests;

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

        VsmSunView m_sunView{};     // on screen
        VsmSunView m_nextSunView{}; // being drawn in the background
        bool m_drawsNextSunView = false;
        bool m_nextSunViewPlanned = false;
        vec3 m_lastSunDirection = vec3(0.f, -1.f, 0.f);
        uint32_t m_sunStillFrames = 0u;
        float m_sunRadiansPerFrame = 0.f;
        VsmPixelSize m_pixelSize{};
        uint32_t m_sunDetail = 0u; // index into kSunTexelPixels
        uint32_t m_nextSunDetail = 0u;
        uint32_t m_waitingPages = 0u;
        std::vector<VsmSunPage> m_sunRequests;
        std::vector<VsmSunPage> m_sunPlan;
        float m_lastShadowDistance = 0.f;
        float m_pendingShadowDistance = 0.f;
        VsmRasterSettings m_cachedRasterSettings{};
        VsmRasterSettings m_pendingRasterSettings{};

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
        std::array<std::vector<DirtyPage>, kVsmTotalLevels> m_compositePagesByLevel;
        std::array<std::vector<LevelCaster>, kVsmTotalLevels> m_levelCasters;
        std::array<DynamicPageBatch, kVsmTotalLevels> m_dynamicBatches;

        uint64_t m_frameCounter = 0;
        uint64_t m_lastExecuteFrameCounter = ~0ull;
        uint64_t m_gridGeneration = 0;
        uint64_t m_pageRemovalVersion = 1ull;
        uint64_t m_staticMaskVersion = 1ull;
        uint64_t m_lastFullInvalidationVersion = ~0ull;
        uint64_t m_lastTransformVersion = ~0ull;
        uint32_t m_lastReqScanHits = 0u;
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
