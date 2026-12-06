#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace pe
{
    class Buffer;
    class Camera;
    class CommandBuffer;
    class Image;
    class PassInfo;
    class Scene;

    inline constexpr uint32_t kVsmClipmapCount = 6u;
    inline constexpr uint32_t kVsmPagesPerAxis = 64u;
    inline constexpr uint32_t kVsmPagesPerLevel = kVsmPagesPerAxis * kVsmPagesPerAxis;      // 4096
    inline constexpr uint32_t kVsmTotalVirtualPages = kVsmClipmapCount * kVsmPagesPerLevel; // 24576
    inline constexpr uint32_t kVsmPageSize = 128u;
    inline constexpr uint32_t kVsmVirtualSize = kVsmPagesPerAxis * kVsmPageSize; // 8192
    inline constexpr uint32_t kVsmAtlasPagesPerAxis = 32u;
    inline constexpr uint32_t kVsmPhysicalPageCount = kVsmAtlasPagesPerAxis * kVsmAtlasPagesPerAxis; // 1024
    inline constexpr uint32_t kVsmAtlasSize = kVsmAtlasPagesPerAxis * kVsmPageSize;                  // 4096
    inline constexpr uint32_t kVsmPageValidBit = 0x80000000u;
    inline constexpr uint32_t kVsmMaxDirtyPagesPerLevel = 64u;
    inline constexpr uint32_t kVsmMaxDrawsPerPage = 16384u;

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
    };
    static_assert(sizeof(VsmUniforms) == 592, "VsmUniforms must match VsmMarkPagesCS.hlsl and Lighting.hlsl prefix");

    struct VsmStats
    {
        bool enabled = false;
        uint32_t physicalPages = 0;
        uint32_t allocatedPages = 0;
        uint32_t dirtyPagesLastFrame = 0;
        uint32_t cachedHitsLastFrame = 0;
        uint64_t totalPageRenders = 0;
        uint64_t invalidations = 0;
    };

    class VirtualShadowMapPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override {}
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
            uint32_t level = 0;
            int32_t worldPageX = 0;
            int32_t worldPageY = 0;
            uint64_t lastUsedFrame = 0;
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

        void EnsurePerFrameBuffers();
        void DestroyPerFrameBuffers();
        void EnsureBinBuffers();
        void DestroyBinBuffers();
        void CalculateClipmaps(Camera *camera);
        void BindScene(PassInfo &info, Scene &scene, uint32_t frame);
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
        void InvalidatePagesInBounds(const std::vector<AABB> &bounds);
        void ProcessPageRequests(uint32_t frame, bool invalidate);
        uint32_t AllocateOrEvictSlot(bool allowEvictFallback);
        uint32_t AllocateOldestFallbackSlot();
        void RebuildCpuPageTable();
        void UploadPageTableIfDirty(CommandBuffer *cmd);
        bool PrepareBinLevelBuffers(CommandBuffer *cmd,
                                    uint32_t level,
                                    const std::vector<DirtyPage> &dirtyPages,
                                    uint32_t frame,
                                    Buffer *regularIndirect,
                                    Buffer *counters);
        bool BinLevelDraws(CommandBuffer *cmd,
                           uint32_t level,
                           const std::vector<DirtyPage> &dirtyPages,
                           uint32_t frame,
                           Buffer *regularIndirect,
                           Buffer *counters,
                           bool barrierCountersForVoxels);
        void RenderDirtyLevelPages(CommandBuffer *cmd,
                                   uint32_t level,
                                   const std::vector<DirtyPage> &dirtyPages,
                                   uint32_t frame,
                                   uint32_t regularCount,
                                   bool hasVoxels,
                                   uint32_t voxelCount);
        void RecordPageMarking(CommandBuffer *cmd, uint32_t frame);

        Image *m_physicalAtlas = nullptr;
        Image *m_depthStencil = nullptr;
        Buffer *m_pageTableBuffer = nullptr;
        std::vector<Buffer *> m_uniforms;
        std::vector<Buffer *> m_pageRequests;
        std::vector<Buffer *> m_pageRequestsReadback;
        std::vector<Buffer *> m_binDirtyPages;
        std::vector<Buffer *> m_binCounters;
        std::vector<Buffer *> m_binIndirect;
        std::vector<bool> m_requestsRecorded;
        std::vector<uint64_t> m_recordedGridGeneration;
        std::vector<std::array<int32_t, kVsmClipmapCount>> m_recordedOriginX;
        std::vector<std::array<int32_t, kVsmClipmapCount>> m_recordedOriginY;

        std::shared_ptr<PassInfo> m_voxelPassInfo;
        std::shared_ptr<PassInfo> m_markPagesPassInfo;
        std::shared_ptr<PassInfo> m_clearTilePassInfo;
        std::shared_ptr<PassInfo> m_cullPassInfo;
        std::shared_ptr<PassInfo> m_binPassInfo;
        std::shared_ptr<PassInfo> m_clusterTraversePassInfo;
        std::shared_ptr<PassInfo> m_clusterEmitPassInfo;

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
        std::unordered_map<WorldPageKey, size_t, WorldPageKeyHash> m_queuedMissKeys;
        std::array<std::vector<DirtyPage>, kVsmClipmapCount> m_dirtyPagesByLevel;

        uint64_t m_frameCounter = 0;
        uint64_t m_lastExecuteFrameCounter = ~0ull;
        uint64_t m_gridGeneration = 0;
        uint64_t m_lastFullInvalidationVersion = ~0ull;
        uint64_t m_lastTransformVersion = ~0ull;
        bool m_cacheInitialized = false;
        bool m_pendingFullInvalidate = false;
        bool m_pendingGridChanged = false;
        bool m_atlasNeedsFullClear = true;
        bool m_pageTableUploadedOnce = false;
        bool m_cpuPageTableDirty = true;
    };
} // namespace pe
