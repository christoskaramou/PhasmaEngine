#pragma once
#include "Scene/ClusterGeometry.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

namespace pe
{
    struct ClusterStreamingStats
    {
        bool enabled = false;
        uint32_t totalPages = 0;
        uint32_t pinnedPages = 0;
        uint32_t residentPages = 0;
        uint32_t poolPages = 0;
        uint32_t pendingIo = 0;
        uint64_t uploadsTotal = 0;
        uint64_t evictionsTotal = 0;
        uint64_t diskReadsTotal = 0;
        uint64_t memoryReadsTotal = 0;
        uint64_t diskBytesRaw = 0;
        uint64_t diskBytesCompressed = 0;
        uint32_t vertexPoolStride = 0;
        uint64_t vertexPoolBytes = 0;
        uint32_t streamedVertexPages = 0;
    };

    struct ClusterPageUpload
    {
        uint32_t pageId = 0;
        uint32_t physicalSlot = 0;
        bool hasStreamedVertices = false;
        std::vector<uint32_t> indices; // <= kClusterPageIndices
        std::vector<ClusterPositionGPU> positions;
        std::vector<ClusterAttributeGPU> attributes;
    };

    struct ClusterPageVertexData
    {
        std::vector<ClusterPositionGPU> positions;
        std::vector<ClusterAttributeGPU> attributes;
        std::vector<uint32_t> sourceVertexIndices;
    };

    struct ClusterMeshPageRange
    {
        uint32_t firstPage = 0;
        uint32_t pageCount = 0;
        bool streamedVertices = false;
    };

    class ClusterStreamingManager
    {
    public:
        static constexpr uint32_t kMaxUploadsPerFrame = 8u;
        static constexpr uint32_t kMaxInFlightReads = 16u;
        static constexpr uint8_t kMaxReadRetries = 2u;

        ClusterStreamingManager();
        ~ClusterStreamingManager();
        ClusterStreamingManager(const ClusterStreamingManager &) = delete;
        ClusterStreamingManager &operator=(const ClusterStreamingManager &) = delete;

        void Reset();

        ClusterMeshPageRange RegisterMesh(const ClusterGeometry &geometry,
                                          const ClusterBvhBuildResult &bvh,
                                          uint32_t clusterBase,
                                          uint32_t bvhNodeBase,
                                          std::vector<GeometryClusterGPU> &outClusters,
                                          std::vector<ClusterPageRefGPU> &outPageRefs,
                                          bool allowStreamedVertices = true);

        std::vector<ClusterPageUpload> FinalizeAndPinRoots(uint32_t poolBudgetMb,
                                                           uint64_t maxPoolBytes,
                                                           uint32_t swapCount,
                                                           const std::vector<ClusterBvhNodeGPU> &bvhNodes,
                                                           const std::vector<ClusterPageRefGPU> &pageRefs,
                                                           uint32_t residentVertexCount = 0u,
                                                           uint64_t maxAttrPoolBytes = UINT64_MAX);

        std::vector<ClusterPageUpload> Tick(uint64_t frameCounter,
                                            uint32_t swapCount,
                                            std::span<const uint32_t> gpuRequests,
                                            const std::vector<ClusterBvhNodeGPU> &bvhNodes,
                                            const std::vector<ClusterPageRefGPU> &pageRefs,
                                            bool &outPageTableDirty,
                                            bool viewChanged = false);

        bool IsActive() const { return m_active; }
        uint32_t GetPageCount() const { return static_cast<uint32_t>(m_pages.size()); }
        uint32_t GetPoolPageCount() const { return m_poolPages; }
        uint32_t GetPoolIndexCapacity() const { return m_poolPages * kClusterPageIndices; }
        uint32_t GetVertexPoolStride() const { return m_vertexPoolStride; }
        uint32_t GetResidentVertexBase() const { return m_residentVertexBase; }
        uint32_t GetPoolVertexCapacity() const { return m_poolPages * m_vertexPoolStride; }
        bool HasStreamedVertices() const { return m_vertexPoolStride > 0u; }
        const std::vector<uint32_t> &GetGpuPageTable() const { return m_gpuPageTable; }
        ClusterStreamingStats GetStats() const;

        bool ReadPageVertices(uint32_t pageId, ClusterPageVertexData &outVertices) const;
        static bool ReadDiskPageVertices(const std::filesystem::path &file,
                                         uint64_t vertexDiskOffset,
                                         uint32_t vertexDiskBytes,
                                         uint32_t uniqueVertexCount,
                                         ClusterPageVertexData &outVertices);

    private:
        struct PageRecord
        {
            bool diskBacked = false;
            bool compressed = false;
            std::filesystem::path diskFile;
            uint64_t diskOffset = 0;
            uint32_t diskBytes = 0;
            uint32_t rawIndexCount = 0;
            uint32_t baseVertexIndex = 0;
            uint64_t expectedIndexHash = 0;
            uint64_t vertexDiskOffset = 0;
            uint32_t vertexDiskBytes = 0;
            uint32_t uniqueVertexCount = 0;
            bool hasStreamedVertices = false;
            std::vector<uint32_t> memoryFallback;

            bool pinned = false;
            bool resident = false;
            bool ioPending = false;
            uint8_t failedReads = 0;
            uint32_t physicalSlot = kClusterPageInvalid;
            uint32_t residentChildCount = 0;
            uint64_t lastUsedFrame = 0;
            uint64_t uploadedFrame = 0;
            uint64_t uploadedViewGen = 0;
            uint32_t uploadedPriority = 0;
            uint64_t coldEvictedViewGen = 0;
            uint32_t coldEvictedPriority = 0;
            uint32_t lastPriority = 0;
            uint32_t multiPageGroup = kClusterPageInvalid;

            std::vector<uint32_t> parentPages;
            std::vector<uint32_t> childPages;
        };

        struct ReadyPage
        {
            uint32_t pageId = 0;
            bool hasStreamedVertices = false;
            std::vector<uint32_t> indices;
            std::vector<ClusterPositionGPU> positions;
            std::vector<ClusterAttributeGPU> attributes;
        };

        struct RetiredSlot
        {
            uint32_t slot = 0;
            uint64_t readyFrame = 0;
        };

        struct IoState;

        void RebuildGpuPageTable(const std::vector<ClusterBvhNodeGPU> &bvhNodes,
                                 const std::vector<ClusterPageRefGPU> &pageRefs);
        void RecomputePublishedFlags();
        bool IsPagePublished(uint32_t pageId) const;
        bool CanStreamPageOrGroup(uint32_t pageId);
        uint32_t NextVisitStamp();
        bool AllParentsResident(uint32_t pageId) const;
        bool IsPageColdSuppressed(uint32_t pageId, uint32_t requestPriority) const;
        bool IsInReadyQueue(uint32_t pageId) const;
        void TouchAncestors(uint32_t pageId, uint64_t frameCounter, uint32_t priority);
        bool EvictOneLruPage(uint64_t frameCounter,
                             uint32_t swapCount,
                             uint32_t requesterPageId,
                             uint32_t requestPriority,
                             bool allowSameFramePriorityEvict);
        void CollectNeededAncestors(uint32_t pageId,
                                    uint32_t priority,
                                    uint64_t frameCounter,
                                    std::vector<uint8_t> &visited,
                                    std::vector<std::pair<uint32_t, uint32_t>> &outCandidates);
        void CleanupPageCacheFile();
        bool FinalizePageCacheWrite();

        std::vector<PageRecord> m_pages;
        std::vector<std::vector<uint32_t>> m_multiPageGroups;
        std::vector<uint32_t> m_freeSlots;
        std::vector<uint32_t> m_activeGroupReservedSlots;
        uint32_t m_activeMultiPageGroup = kClusterPageInvalid;
        uint32_t m_pendingMultiPageGroup = kClusterPageInvalid;
        std::vector<RetiredSlot> m_retiredSlots;
        std::deque<ReadyPage> m_readyQueue;
        std::vector<uint8_t> m_pagePublished;
        std::vector<uint32_t> m_visitStamp;
        uint32_t m_visitGeneration = 0u;
        std::vector<uint32_t> m_gpuPageTable;
        std::shared_ptr<IoState> m_ioState;
        std::atomic<uint64_t> m_generation{1};

        std::filesystem::path m_pageCacheFile;
        FILE *m_pageCacheOut = nullptr;
        uint64_t m_pageCacheWriteOffset = 0;
        uint64_t m_diskBytesRaw = 0;
        uint64_t m_diskBytesCompressed = 0;
        bool m_pageCacheFinalized = false;
        bool m_pageCacheFailed = false;

        bool m_active = false;
        uint32_t m_poolPages = 0;
        uint32_t m_pinnedPages = 0;
        uint32_t m_vertexPoolStride = 0;
        uint32_t m_residentVertexBase = 0;
        uint32_t m_streamedVertexPageCount = 0;
        uint64_t m_uploadsTotal = 0;
        uint64_t m_evictionsTotal = 0;
        uint64_t m_diskReadsTotal = 0;
        uint64_t m_memoryReadsTotal = 0;
        uint64_t m_viewGeneration = 1;
    };
} // namespace pe
