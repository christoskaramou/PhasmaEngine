#include "Scene/ClusterStreaming.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <future>
#include <meshoptimizer.h>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include "Base/PhasmaExport.h"
#include "Base/ThreadPool.h"

namespace pe
{
    namespace
    {
        struct CompletedRead
        {
            uint64_t generation = 0;
            uint32_t pageId = 0;
            bool fromDisk = false;
            std::vector<uint32_t> indices;
        };

        constexpr uint64_t kFnv1aOffsetBasis = 14695981039346656037ull;
        constexpr uint64_t kFnv1aPrime = 1099511628211ull;
        constexpr uint64_t kMinActiveResidencyFrames = 30ull;
        constexpr float kPriorityEvictHysteresis = 1.5f;

        uint64_t ColdWindowFrames(uint32_t swapCount)
        {
            return std::max<uint64_t>(static_cast<uint64_t>(swapCount) + 4ull, 8ull);
        }

        float PriorityToError(uint32_t prio)
        {
            if (prio >= 0x7F7FFFFFu)
                return FLT_MAX;

            float val = 0.0f;
            std::memcpy(&val, &prio, sizeof(float));
            return (std::isfinite(val) && val > 0.0f) ? val : static_cast<float>(prio);
        }

        uint64_t HashIndicesContinue(uint64_t hash, std::span<const uint32_t> indices)
        {
            for (uint32_t idx : indices)
            {
                hash ^= static_cast<uint64_t>(idx);
                hash *= kFnv1aPrime;
            }
            return hash;
        }

        std::vector<uint32_t> ReadDiskPageIndices(const std::filesystem::path &file,
                                                  uint64_t diskOffset,
                                                  uint32_t diskBytes,
                                                  uint32_t rawIndexCount,
                                                  uint32_t baseVertexIndex,
                                                  bool compressed,
                                                  uint64_t expectedIndexHash)
        {
            if (file.empty() || rawIndexCount == 0 || diskBytes == 0)
                return {};

            std::ifstream in(file, std::ios::binary);
            if (!in.is_open())
                return {};

            in.seekg(static_cast<std::streamoff>(diskOffset), std::ios::beg);
            if (!in)
                return {};

            std::vector<uint32_t> indices(rawIndexCount);
            if (compressed)
            {
                const uint64_t maxSaneBytes = static_cast<uint64_t>(rawIndexCount) * 8ull + 64ull;
                if (diskBytes > maxSaneBytes)
                    return {};

                std::vector<unsigned char> encoded(diskBytes);
                if (!in.read(reinterpret_cast<char *>(encoded.data()), static_cast<std::streamsize>(diskBytes)))
                    return {};

                if (meshopt_decodeIndexSequence(indices.data(), rawIndexCount, encoded.data(), diskBytes) != 0)
                    return {};

                if (baseVertexIndex != 0u)
                {
                    for (uint32_t &idx : indices)
                    {
                        if (idx > UINT32_MAX - baseVertexIndex)
                            return {};

                        idx += baseVertexIndex;
                    }
                }
            }
            else
            {
                const uint64_t expectedRawBytes = static_cast<uint64_t>(rawIndexCount) * sizeof(uint32_t);
                if (diskBytes != expectedRawBytes)
                    return {};

                if (!in.read(reinterpret_cast<char *>(indices.data()), static_cast<std::streamsize>(diskBytes)))
                    return {};
            }

            if (HashIndicesContinue(kFnv1aOffsetBasis, indices) != expectedIndexHash)
                return {};

            return indices;
        }

        void DeduplicateEdges(std::vector<uint32_t> &edges)
        {
            std::sort(edges.begin(), edges.end());
            edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
        }
    } // namespace

    struct ClusterStreamingManager::IoState
    {
        std::atomic<uint64_t> generation{1};
        std::atomic<uint32_t> inFlight{0};
        std::atomic<uint32_t> completedCount{0};
        std::mutex mutex;
        std::vector<CompletedRead> completed;
    };

    ClusterStreamingManager::ClusterStreamingManager()
        : m_ioState(std::make_shared<IoState>())
    {
        m_ioState->generation.store(m_generation.load());
    }

    ClusterStreamingManager::~ClusterStreamingManager()
    {
        if (m_ioState)
            m_ioState->generation.fetch_add(1);

        CleanupPageCacheFile();
    }

    void ClusterStreamingManager::CleanupPageCacheFile()
    {
        if (m_pageCacheOut.is_open())
            m_pageCacheOut.close();

        if (!m_pageCacheFile.empty())
        {
            std::error_code ec;
            std::filesystem::remove(m_pageCacheFile, ec);
            m_pageCacheFile.clear();
        }

        m_pageCacheWriteOffset = 0;
        m_diskBytesRaw = 0;
        m_diskBytesCompressed = 0;
        m_pageCacheFinalized = false;
    }

    void ClusterStreamingManager::FinalizePageCacheWrite()
    {
        if (m_pageCacheFinalized)
            return;

        m_pageCacheFinalized = true;

        if (m_pageCacheOut.is_open())
        {
            m_pageCacheOut.flush();
            m_pageCacheOut.close();
        }

#ifdef PE_INFO
        if (m_diskBytesRaw > 0)
        {
            const double ratio =
                m_diskBytesCompressed > 0
                    ? static_cast<double>(m_diskBytesRaw) / static_cast<double>(m_diskBytesCompressed)
                    : 1.0;
            PE_INFO("[ClusterStreaming] Disk page cache finalized: %llu B raw -> %llu B on disk (%.2fx)",
                    static_cast<unsigned long long>(m_diskBytesRaw),
                    static_cast<unsigned long long>(m_diskBytesCompressed),
                    ratio);
        }
#endif
    }

    void ClusterStreamingManager::Reset()
    {
        const uint64_t nextGen = m_generation.fetch_add(1) + 1;

        if (m_ioState)
            m_ioState->generation.store(nextGen);

        m_ioState = std::make_shared<IoState>();
        m_ioState->generation.store(nextGen);

        CleanupPageCacheFile();

        m_pages.clear();
        m_multiPageGroups.clear();
        m_freeSlots.clear();
        m_activeGroupReservedSlots.clear();
        m_activeMultiPageGroup = kClusterPageInvalid;
        m_pendingMultiPageGroup = kClusterPageInvalid;
        m_retiredSlots.clear();
        m_readyQueue.clear();
        m_pagePublished.clear();
        m_visitStamp.clear();
        m_visitGeneration = 0u;
        m_gpuPageTable.clear();

        m_active = false;
        m_poolPages = 0;
        m_pinnedPages = 0;
        m_uploadsTotal = 0;
        m_evictionsTotal = 0;
        m_diskReadsTotal = 0;
        m_memoryReadsTotal = 0;
        m_viewGeneration = 1;
    }

    ClusterMeshPageRange ClusterStreamingManager::RegisterMesh(const ClusterGeometry &geometry,
                                                               const ClusterBvhBuildResult &bvh,
                                                               uint32_t clusterBase,
                                                               uint32_t bvhNodeBase,
                                                               std::vector<GeometryClusterGPU> &outClusters,
                                                               std::vector<ClusterPageRefGPU> &outPageRefs)
    {
        (void)clusterBase;
        (void)bvhNodeBase;

        const uint32_t pageBase = static_cast<uint32_t>(m_pages.size());

        if (geometry.clusters.empty() || geometry.groups.empty() || bvh.clusterOrder.empty())
            return {pageBase, 0u};

        const size_t groupCount = geometry.groups.size();
        std::vector<uint32_t> groupFirstInOrder(groupCount, 0);
        std::vector<uint32_t> groupClusterCount(groupCount, 0);

        for (uint32_t idx = 0; idx < static_cast<uint32_t>(bvh.clusterOrder.size()); ++idx)
        {
            const uint32_t g = geometry.clusters[bvh.clusterOrder[idx]].group;

            if (groupClusterCount[g] == 0)
                groupFirstInOrder[g] = idx;

            groupClusterCount[g]++;
        }

        std::vector<uint32_t> rawDepth(groupCount, 0);
        std::vector<uint8_t> isRefinedChild(groupCount, 0);
        uint32_t maxRawDepth = 0;

        for (size_t g = 0; g < groupCount; ++g)
        {
            const uint32_t first = groupFirstInOrder[g];
            const uint32_t count = groupClusterCount[g];

            for (uint32_t k = 0; k < count; ++k)
            {
                const int32_t refined = geometry.clusters[bvh.clusterOrder[first + k]].refinedGroup;

                if (refined >= 0)
                {
                    isRefinedChild[static_cast<size_t>(refined)] = 1;
                    rawDepth[g] = std::max(rawDepth[g], rawDepth[static_cast<size_t>(refined)] + 1u);
                }
            }

            maxRawDepth = std::max(maxRawDepth, rawDepth[g]);
        }

        std::vector<uint32_t> groupPage(groupCount, kClusterPageInvalid);
        std::vector<std::vector<uint32_t>> groupPages(groupCount);
        std::vector<uint32_t> clusterPage(bvh.clusterOrder.size(), kClusterPageInvalid);
        std::vector<uint32_t> clusterLocalOffset(bvh.clusterOrder.size(), 0);

        bool sourceDiskValid = false;
        if (!geometry.diskFile.empty() && !geometry.indices.empty())
        {
            std::error_code ec;
            const uint64_t fileSize = std::filesystem::file_size(geometry.diskFile, ec);
            const uint64_t requiredBytes =
                geometry.indicesFileOffset + static_cast<uint64_t>(geometry.indices.size()) * sizeof(uint32_t);
            sourceDiskValid = !ec && fileSize >= requiredBytes;
        }

        if (sourceDiskValid && !m_pageCacheFinalized && !m_pageCacheOut.is_open())
        {
            static std::atomic<uint64_t> s_cacheSeq{0};
            std::error_code tempEc;
            const std::filesystem::path tempDir = std::filesystem::temp_directory_path(tempEc);
            if (!tempEc && !tempDir.empty())
            {
                const uint64_t seq = s_cacheSeq.fetch_add(1, std::memory_order_relaxed);
                m_pageCacheFile = tempDir / ("phasma_cluster_pages_" + std::to_string(seq) + ".pepages");
                m_pageCacheOut.open(m_pageCacheFile, std::ios::binary | std::ios::trunc);
                if (!m_pageCacheOut.is_open())
                    m_pageCacheFile.clear();
            }
        }

        bool usePageCache = sourceDiskValid && m_pageCacheOut.is_open();

        bool hasOpenPage = false;
        uint32_t openPageEndIndexOffset = 0;
        std::vector<uint32_t> openPageIndices;
        std::vector<uint32_t> rebasedIndices;
        std::vector<unsigned char> encodeBuffer;
        uint64_t openPageFallbackOffset = 0;
        bool openPageFallbackValid = false;

        auto flushOpenDiskPage = [&]()
        {
            if (m_pages.empty() || !m_pages.back().diskBacked)
            {
                openPageIndices.clear();
                openPageFallbackValid = false;
                return;
            }

            PageRecord &page = m_pages.back();

            if (openPageIndices.empty())
            {
                m_diskBytesRaw += static_cast<uint64_t>(page.rawIndexCount) * sizeof(uint32_t);
                m_diskBytesCompressed += page.diskBytes;
                openPageFallbackValid = false;
                return;
            }

            const uint64_t rawBytes = static_cast<uint64_t>(openPageIndices.size()) * sizeof(uint32_t);
            uint32_t minIdx = UINT32_MAX;
            uint32_t maxIdx = 0u;
            for (uint32_t idx : openPageIndices)
            {
                minIdx = std::min(minIdx, idx);
                maxIdx = std::max(maxIdx, idx);
            }

            rebasedIndices.resize(openPageIndices.size());
            for (size_t i = 0; i < openPageIndices.size(); ++i)
                rebasedIndices[i] = openPageIndices[i] - minIdx;

            const uint64_t vertexSpan = static_cast<uint64_t>(maxIdx) - static_cast<uint64_t>(minIdx) + 1ull;
            const size_t clampedVertexCount = static_cast<size_t>(std::min<uint64_t>(vertexSpan, SIZE_MAX));
            const size_t bound = meshopt_encodeIndexSequenceBound(rebasedIndices.size(), clampedVertexCount);
            if (encodeBuffer.size() < bound)
                encodeBuffer.resize(bound);

            const size_t encodedSize = meshopt_encodeIndexSequence(
                encodeBuffer.data(),
                bound,
                rebasedIndices.data(),
                rebasedIndices.size());

            bool wroteToCache = false;
            if (usePageCache && m_pageCacheOut.is_open())
            {
                if (encodedSize > 0 && encodedSize < rawBytes)
                {
                    m_pageCacheOut.write(
                        reinterpret_cast<const char *>(encodeBuffer.data()),
                        static_cast<std::streamsize>(encodedSize));
                    if (m_pageCacheOut.good())
                    {
                        page.diskFile = m_pageCacheFile;
                        page.diskOffset = m_pageCacheWriteOffset;
                        page.diskBytes = static_cast<uint32_t>(encodedSize);
                        page.baseVertexIndex = minIdx;
                        page.compressed = true;
                        m_pageCacheWriteOffset += encodedSize;
                        wroteToCache = true;
                    }
                }
                else
                {
                    m_pageCacheOut.write(
                        reinterpret_cast<const char *>(openPageIndices.data()),
                        static_cast<std::streamsize>(rawBytes));
                    if (m_pageCacheOut.good())
                    {
                        page.diskFile = m_pageCacheFile;
                        page.diskOffset = m_pageCacheWriteOffset;
                        page.diskBytes = static_cast<uint32_t>(rawBytes);
                        page.baseVertexIndex = 0u;
                        page.compressed = false;
                        m_pageCacheWriteOffset += rawBytes;
                        wroteToCache = true;
                    }
                }

                if (!wroteToCache)
                {
                    m_pageCacheOut.clear();
                    m_pageCacheOut.close();
                    usePageCache = false;
                }
            }

            if (!wroteToCache)
            {
                if (openPageFallbackValid)
                {
                    page.diskFile = geometry.diskFile;
                    page.diskOffset = openPageFallbackOffset;
                    page.diskBytes = static_cast<uint32_t>(rawBytes);
                    page.baseVertexIndex = 0u;
                    page.compressed = false;
                }
                else
                {
                    page.diskBacked = false;
                    page.diskFile.clear();
                    page.diskOffset = 0ull;
                    page.diskBytes = 0u;
                    page.baseVertexIndex = 0u;
                    page.compressed = false;
                    page.memoryFallback = openPageIndices;
                }
            }

            if (page.diskBacked)
            {
                m_diskBytesRaw += rawBytes;
                m_diskBytesCompressed += page.diskBytes;
            }

            openPageIndices.clear();
            openPageFallbackValid = false;
        };

        auto openNewPage = [&](bool diskBacked,
                               const std::filesystem::path &diskFile,
                               uint32_t startIdx,
                               bool pinned,
                               bool contiguousSource)
        {
            flushOpenDiskPage();

            PageRecord page{};
            page.diskBacked = diskBacked;
            page.compressed = false;
            page.diskFile = (diskBacked && !usePageCache) ? diskFile : std::filesystem::path{};
            page.diskOffset =
                (diskBacked && !usePageCache)
                    ? geometry.indicesFileOffset + static_cast<uint64_t>(startIdx) * sizeof(uint32_t)
                    : 0ull;
            page.expectedIndexHash = kFnv1aOffsetBasis;
            page.pinned = pinned;
            m_pages.push_back(std::move(page));
            hasOpenPage = true;
            openPageEndIndexOffset = startIdx;
            openPageFallbackOffset =
                geometry.indicesFileOffset + static_cast<uint64_t>(startIdx) * sizeof(uint32_t);
            openPageFallbackValid = diskBacked && contiguousSource;
        };

        auto appendClusterMemoryIndices = [&](PageRecord &page, const GeometryCluster &cluster)
        {
            const size_t begin = cluster.indexOffset;
            const size_t end = begin + cluster.indexCount;
            page.memoryFallback.insert(
                page.memoryFallback.end(),
                geometry.indices.begin() + static_cast<std::ptrdiff_t>(begin),
                geometry.indices.begin() + static_cast<std::ptrdiff_t>(end));
        };

        auto appendClusterDiskIndices = [&](PageRecord &page, const GeometryCluster &cluster)
        {
            const std::span<const uint32_t> slice{
                geometry.indices.data() + cluster.indexOffset,
                cluster.indexCount};
            page.expectedIndexHash = HashIndicesContinue(page.expectedIndexHash, slice);

            if (usePageCache)
            {
                openPageIndices.insert(openPageIndices.end(), slice.begin(), slice.end());
            }
            else
            {
                page.diskBytes += static_cast<uint32_t>(cluster.indexCount * sizeof(uint32_t));
            }
        };

        for (size_t g = 0; g < groupCount; ++g)
        {
            const uint32_t first = groupFirstInOrder[g];
            const uint32_t count = groupClusterCount[g];

            if (count == 0)
                continue;

            const bool isRootGroup =
                (rawDepth[g] == maxRawDepth) || (geometry.groups[g].error == FLT_MAX) || (isRefinedChild[g] == 0);

            uint32_t groupIndexCount = 0;
            const uint32_t groupStart = geometry.clusters[bvh.clusterOrder[first]].indexOffset;
            uint32_t expectedOffset = groupStart;
            bool groupContiguous = !geometry.diskFile.empty();

            for (uint32_t k = 0; k < count; ++k)
            {
                const GeometryCluster &cluster = geometry.clusters[bvh.clusterOrder[first + k]];

                if (cluster.indexOffset != expectedOffset)
                    groupContiguous = false;

                expectedOffset += cluster.indexCount;
                groupIndexCount += cluster.indexCount;
            }

            if (groupIndexCount <= kClusterPageIndices)
            {
                if (usePageCache || groupContiguous)
                {
                    const bool canExtend =
                        hasOpenPage &&
                        m_pages.back().diskBacked &&
                        m_pages.back().pinned == isRootGroup &&
                        (usePageCache || openPageEndIndexOffset == groupStart) &&
                        m_pages.back().rawIndexCount + groupIndexCount <= kClusterPageIndices;

                    if (!canExtend)
                    {
                        openNewPage(true, geometry.diskFile, groupStart, isRootGroup, groupContiguous);
                    }
                    else if (!groupContiguous || openPageEndIndexOffset != groupStart)
                    {
                        openPageFallbackValid = false;
                    }

                    const uint32_t pageId = static_cast<uint32_t>(m_pages.size() - 1);
                    PageRecord &page = m_pages.back();
                    groupPage[g] = pageId;
                    groupPages[g].push_back(pageId);

                    for (uint32_t k = 0; k < count; ++k)
                    {
                        const uint32_t orderIdx = first + k;
                        const GeometryCluster &cluster = geometry.clusters[bvh.clusterOrder[orderIdx]];
                        clusterPage[orderIdx] = pageId;
                        clusterLocalOffset[orderIdx] = page.rawIndexCount;
                        appendClusterDiskIndices(page, cluster);
                        page.rawIndexCount += cluster.indexCount;
                    }

                    openPageEndIndexOffset = groupStart + groupIndexCount;
                }
                else
                {
                    const bool canExtend =
                        hasOpenPage &&
                        !m_pages.back().diskBacked &&
                        m_pages.back().pinned == isRootGroup &&
                        m_pages.back().rawIndexCount + groupIndexCount <= kClusterPageIndices;

                    if (!canExtend)
                        openNewPage(false, {}, 0u, isRootGroup, false);

                    const uint32_t pageId = static_cast<uint32_t>(m_pages.size() - 1);
                    PageRecord &page = m_pages.back();
                    groupPage[g] = pageId;
                    groupPages[g].push_back(pageId);

                    for (uint32_t k = 0; k < count; ++k)
                    {
                        const uint32_t orderIdx = first + k;
                        const GeometryCluster &cluster = geometry.clusters[bvh.clusterOrder[orderIdx]];
                        clusterPage[orderIdx] = pageId;
                        clusterLocalOffset[orderIdx] = page.rawIndexCount;
                        appendClusterMemoryIndices(page, cluster);
                        page.rawIndexCount += cluster.indexCount;
                    }
                }
            }
            else
            {
                // Isolate oversized multi-page groups on dedicated pages so atomic residency never blocks unrelated groups.
                flushOpenDiskPage();
                hasOpenPage = false;

                for (uint32_t k = 0; k < count; ++k)
                {
                    const uint32_t orderIdx = first + k;
                    const GeometryCluster &cluster = geometry.clusters[bvh.clusterOrder[orderIdx]];
                    const bool clusterDiskBacked = usePageCache || !geometry.diskFile.empty();
                    const bool canExtend =
                        hasOpenPage &&
                        m_pages.back().diskBacked == clusterDiskBacked &&
                        m_pages.back().pinned == isRootGroup &&
                        (!clusterDiskBacked || usePageCache || openPageEndIndexOffset == cluster.indexOffset) &&
                        m_pages.back().rawIndexCount + cluster.indexCount <= kClusterPageIndices;

                    if (!canExtend)
                    {
                        openNewPage(clusterDiskBacked, geometry.diskFile, cluster.indexOffset, isRootGroup, true);
                    }
                    else if (openPageEndIndexOffset != cluster.indexOffset)
                    {
                        openPageFallbackValid = false;
                    }

                    const uint32_t pageId = static_cast<uint32_t>(m_pages.size() - 1);
                    PageRecord &page = m_pages.back();

                    if (groupPage[g] == kClusterPageInvalid)
                        groupPage[g] = pageId;
                    if (groupPages[g].empty() || groupPages[g].back() != pageId)
                        groupPages[g].push_back(pageId);

                    clusterPage[orderIdx] = pageId;
                    clusterLocalOffset[orderIdx] = page.rawIndexCount;

                    if (clusterDiskBacked)
                        appendClusterDiskIndices(page, cluster);
                    else
                        appendClusterMemoryIndices(page, cluster);

                    page.rawIndexCount += cluster.indexCount;
                    openPageEndIndexOffset = cluster.indexOffset + cluster.indexCount;
                }

                flushOpenDiskPage();
                hasOpenPage = false;

                if (groupPages[g].size() > 1)
                {
                    DeduplicateEdges(groupPages[g]);
                    const uint32_t mgIdx = static_cast<uint32_t>(m_multiPageGroups.size());
                    m_multiPageGroups.push_back(groupPages[g]);
                    for (uint32_t pid : groupPages[g])
                        m_pages[pid].multiPageGroup = mgIdx;
                }
            }
        }

        flushOpenDiskPage();

        for (size_t orderIdx = 0; orderIdx < bvh.clusterOrder.size(); ++orderIdx)
        {
            const uint32_t ci = bvh.clusterOrder[orderIdx];
            const GeometryCluster &cluster = geometry.clusters[ci];
            const ClusterGroup &coarser = geometry.groups[cluster.group];
            const ClusterGroup finer =
                cluster.refinedGroup >= 0 ? geometry.groups[cluster.refinedGroup] : ClusterGroup{};

            outClusters.push_back({
                {cluster.center[0], cluster.center[1], cluster.center[2], cluster.radius},
                {coarser.center[0], coarser.center[1], coarser.center[2], coarser.radius},
                {finer.center[0], finer.center[1], finer.center[2], finer.radius},
                coarser.error,
                finer.error,
                clusterLocalOffset[orderIdx],
                cluster.indexCount,
            });

            const uint32_t myPageId = clusterPage[orderIdx];
            const uint32_t refinedPageId = cluster.refinedGroup >= 0
                                               ? groupPage[static_cast<size_t>(cluster.refinedGroup)]
                                               : kClusterPageInvalid;
            outPageRefs.push_back({myPageId, refinedPageId});

            if (cluster.refinedGroup >= 0)
            {
                for (uint32_t childPageId : groupPages[static_cast<size_t>(cluster.refinedGroup)])
                {
                    if (childPageId != kClusterPageInvalid && myPageId != childPageId)
                    {
                        m_pages[myPageId].childPages.push_back(childPageId);
                        m_pages[childPageId].parentPages.push_back(myPageId);
                    }
                }
            }
        }

        const uint32_t newPageCount = static_cast<uint32_t>(m_pages.size()) - pageBase;

        for (uint32_t p = pageBase; p < m_pages.size(); ++p)
        {
            DeduplicateEdges(m_pages[p].parentPages);
            DeduplicateEdges(m_pages[p].childPages);
        }

        // Propagate pinning upward if any pinned page ended up with a parent edge.
        bool changed = true;
        while (changed)
        {
            changed = false;
            for (uint32_t p = pageBase; p < m_pages.size(); ++p)
            {
                if (!m_pages[p].pinned)
                    continue;

                for (uint32_t parentId : m_pages[p].parentPages)
                {
                    if (!m_pages[parentId].pinned)
                    {
                        m_pages[parentId].pinned = true;
                        changed = true;

                        const uint32_t mg = m_pages[parentId].multiPageGroup;
                        if (mg != kClusterPageInvalid)
                        {
                            for (uint32_t sib : m_multiPageGroups[mg])
                            {
                                if (!m_pages[sib].pinned)
                                {
                                    m_pages[sib].pinned = true;
                                    changed = true;
                                }
                            }
                        }
                    }
                }
            }
        }

        return {pageBase, newPageCount};
    }

    std::vector<ClusterPageUpload> ClusterStreamingManager::FinalizeAndPinRoots(
        uint32_t poolBudgetMb,
        uint64_t maxPoolBytes,
        uint32_t swapCount,
        const std::vector<ClusterBvhNodeGPU> &bvhNodes,
        const std::vector<ClusterPageRefGPU> &pageRefs)
    {
        std::vector<ClusterPageUpload> uploads;

        if (m_pages.empty())
        {
            FinalizePageCacheWrite();
            m_active = false;
            m_poolPages = 0;
            m_freeSlots.clear();
            m_gpuPageTable.clear();
            return uploads;
        }

        FinalizePageCacheWrite();

        const uint64_t pageBytes = static_cast<uint64_t>(kClusterPageIndices) * sizeof(uint32_t);
        const uint64_t budgetBytes = static_cast<uint64_t>(std::clamp(poolBudgetMb, 1u, 1024u)) * 1024ull * 1024ull;
        const uint32_t budgetPages = std::max(1u, static_cast<uint32_t>(budgetBytes / pageBytes));
        const uint32_t maxFitPages =
            static_cast<uint32_t>(std::min<uint64_t>(maxPoolBytes / pageBytes, UINT32_MAX));

        uint32_t pinnedCount = 0;
        for (const PageRecord &page : m_pages)
        {
            if (page.pinned)
                pinnedCount++;
        }

        const uint32_t maxAllowedPages = std::min(budgetPages, maxFitPages);
        if (maxAllowedPages < std::max(1u, pinnedCount))
        {
            PE_WARN("[ClusterStreaming] Pool budget/headroom (%u pages) cannot fit %u pinned root pages; "
                    "falling back to ordinary mesh draws",
                    maxAllowedPages,
                    pinnedCount);
            m_active = false;
            m_poolPages = 0;
            m_freeSlots.clear();
            m_gpuPageTable.clear();
            return uploads;
        }

        const uint32_t totalPages = static_cast<uint32_t>(m_pages.size());
        m_active = true;
        m_poolPages = std::min(totalPages, maxAllowedPages);
        m_pinnedPages = pinnedCount;

        m_freeSlots.clear();
        m_freeSlots.reserve(m_poolPages);
        for (uint32_t slot = m_poolPages; slot-- > 0;)
            m_freeSlots.push_back(slot);

        m_retiredSlots.clear();
        m_readyQueue.clear();
        m_activeGroupReservedSlots.clear();
        m_activeMultiPageGroup = kClusterPageInvalid;
        m_pagePublished.assign(totalPages, 0u);

        auto abortPinnedInit = [&]()
        {
            for (PageRecord &rec : m_pages)
            {
                rec.resident = false;
                rec.physicalSlot = kClusterPageInvalid;
                rec.residentChildCount = 0;
            }
            m_active = false;
            m_poolPages = 0;
            m_pinnedPages = 0;
            m_freeSlots.clear();
            m_pagePublished.clear();
            m_gpuPageTable.clear();
            uploads.clear();
        };

        for (uint32_t p = 0; p < totalPages; ++p)
        {
            PageRecord &page = m_pages[p];
            if (!page.pinned)
                continue;
            if (m_freeSlots.empty())
            {
                PE_WARN("[ClusterStreaming] Pool exhausted while pinning root page %u; falling back to ordinary draws", p);
                abortPinnedInit();
                return uploads;
            }

            std::vector<uint32_t> indices;
            if (page.diskBacked)
            {
                indices = ReadDiskPageIndices(page.diskFile,
                                              page.diskOffset,
                                              page.diskBytes,
                                              page.rawIndexCount,
                                              page.baseVertexIndex,
                                              page.compressed,
                                              page.expectedIndexHash);
                m_diskReadsTotal++;
            }
            else
            {
                indices = page.memoryFallback;
                m_memoryReadsTotal++;
            }

            if (indices.size() != page.rawIndexCount)
            {
                PE_WARN("[ClusterStreaming] Failed to read pinned root page %u (%zu/%u indices); "
                        "falling back to ordinary mesh draws",
                        p,
                        indices.size(),
                        page.rawIndexCount);
                abortPinnedInit();
                return uploads;
            }

            const uint32_t slot = m_freeSlots.back();
            m_freeSlots.pop_back();

            page.resident = true;
            page.physicalSlot = slot;
            page.lastUsedFrame = 0;

            for (uint32_t parentId : page.parentPages)
                m_pages[parentId].residentChildCount++;

            uploads.push_back({p, slot, std::move(indices)});
            m_uploadsTotal++;
        }

        RebuildGpuPageTable(bvhNodes, pageRefs);
        return uploads;
    }

    std::vector<ClusterPageUpload> ClusterStreamingManager::Tick(uint64_t frameCounter,
                                                                 uint32_t swapCount,
                                                                 std::span<const uint32_t> gpuRequests,
                                                                 const std::vector<ClusterBvhNodeGPU> &bvhNodes,
                                                                 const std::vector<ClusterPageRefGPU> &pageRefs,
                                                                 bool &outPageTableDirty,
                                                                 bool viewChanged)
    {
        outPageTableDirty = false;
        std::vector<ClusterPageUpload> uploads;

        if (!m_active)
            return uploads;

        if (viewChanged)
            ++m_viewGeneration;

        // 1. Reclaim cooled-down evicted slots.
        for (size_t i = 0; i < m_retiredSlots.size();)
        {
            if (frameCounter >= m_retiredSlots[i].readyFrame)
            {
                m_freeSlots.push_back(m_retiredSlots[i].slot);
                m_retiredSlots[i] = m_retiredSlots.back();
                m_retiredSlots.pop_back();
            }
            else
            {
                ++i;
            }
        }

        // 2. Consume GPU requests (expanding multi-page refinement groups so all sibling pages stay warm together).
        const size_t reqCount = std::min(gpuRequests.size(), m_pages.size());
        auto touchPage = [&](uint32_t pageId, uint32_t priority)
        {
            PageRecord &rec = m_pages[pageId];
            if (rec.lastUsedFrame < frameCounter)
            {
                rec.lastUsedFrame = frameCounter;
                rec.lastPriority = priority;
            }
            else
            {
                rec.lastPriority = std::max(rec.lastPriority, priority);
            }

            TouchAncestors(pageId, frameCounter, priority);
        };
        for (size_t p = 0; p < reqCount; ++p)
        {
            if (gpuRequests[p] == 0)
                continue;

            const uint32_t pageId = static_cast<uint32_t>(p);
            touchPage(pageId, gpuRequests[p]);

            const uint32_t mg = m_pages[pageId].multiPageGroup;
            if (mg != kClusterPageInvalid)
            {
                for (uint32_t sibling : m_multiPageGroups[mg])
                {
                    if (sibling != pageId)
                        touchPage(sibling, gpuRequests[p]);
                }
            }
        }

        // 3. Drain completed async I/O.
        std::vector<CompletedRead> completed;
        {
            std::lock_guard<std::mutex> lock(m_ioState->mutex);
            completed.swap(m_ioState->completed);
            m_ioState->completedCount.store(0u);
        }

        const uint64_t currentGen = m_generation.load();

        for (CompletedRead &item : completed)
        {
            if (item.generation != currentGen || item.pageId >= m_pages.size())
                continue;

            PageRecord &page = m_pages[item.pageId];
            page.ioPending = false;

            if (item.fromDisk)
                m_diskReadsTotal++;
            else
                m_memoryReadsTotal++;

            if (item.indices.size() != page.rawIndexCount)
            {
                if (page.failedReads < kMaxReadRetries)
                    ++page.failedReads;
                continue;
            }
            page.failedReads = 0u;

            if (page.resident || !AllParentsResident(item.pageId) || !CanStreamPageOrGroup(item.pageId))
                continue;

            if (!IsInReadyQueue(item.pageId))
                m_readyQueue.push_back({item.pageId, std::move(item.indices)});
        }

        // Reconcile the active multi-page group: cancel and reclaim its slots if it became stale,
        // failed, or lost a parent, otherwise protect its parents while its remaining siblings stream.
        const uint64_t staleWindow = std::max<uint64_t>(static_cast<uint64_t>(swapCount) + 2u, 4u);
        auto cancelActiveMultiPageGroup = [&]()
        {
            if (m_activeMultiPageGroup == kClusterPageInvalid)
                return;

            for (uint32_t slot : m_activeGroupReservedSlots)
                m_freeSlots.push_back(slot);
            m_activeGroupReservedSlots.clear();

            for (uint32_t sib : m_multiPageGroups[m_activeMultiPageGroup])
            {
                PageRecord &rec = m_pages[sib];
                if (rec.resident)
                {
                    const uint32_t freedSlot = rec.physicalSlot;
                    rec.resident = false;
                    rec.physicalSlot = kClusterPageInvalid;
                    if (sib < m_pagePublished.size())
                        m_pagePublished[sib] = 0u;
                    for (uint32_t parentId : rec.parentPages)
                    {
                        if (m_pages[parentId].residentChildCount > 0)
                            m_pages[parentId].residentChildCount--;
                    }
                    m_retiredSlots.push_back({freedSlot, frameCounter + static_cast<uint64_t>(swapCount) + 1ull});
                    m_evictionsTotal++;
                    outPageTableDirty = true;
                }
            }
            m_activeMultiPageGroup = kClusterPageInvalid;
        };

        if (m_activeMultiPageGroup != kClusterPageInvalid)
        {
            const auto &group = m_multiPageGroups[m_activeMultiPageGroup];
            uint64_t groupLastUsed = 0u;
            bool allResident = true;
            bool allValid = true;
            for (uint32_t sib : group)
            {
                const PageRecord &rec = m_pages[sib];
                groupLastUsed = std::max(groupLastUsed, rec.lastUsedFrame);
                if (!rec.resident)
                    allResident = false;
                if (!CanStreamPageOrGroup(sib) || !AllParentsResident(sib))
                    allValid = false;
            }

            if (allResident)
            {
                for (uint32_t slot : m_activeGroupReservedSlots)
                    m_freeSlots.push_back(slot);
                m_activeGroupReservedSlots.clear();
                m_activeMultiPageGroup = kClusterPageInvalid;
            }
            else if (!allValid || frameCounter > groupLastUsed + staleWindow)
            {
                cancelActiveMultiPageGroup();
            }
            else
            {
                for (uint32_t sib : group)
                    TouchAncestors(sib, frameCounter, m_pages[sib].lastPriority);
            }
        }

        // Drop stale/completed/unstreamable/non-active-group ready entries, prioritize currently
        // requested pages first, and protect ancestors of the next upload batch.
        for (auto it = m_readyQueue.begin(); it != m_readyQueue.end();)
        {
            const PageRecord &rec = m_pages[it->pageId];
            const bool wrongMultiPageGroup =
                rec.multiPageGroup != kClusterPageInvalid && rec.multiPageGroup != m_activeMultiPageGroup;
            const bool stale = frameCounter > rec.lastUsedFrame + staleWindow;
            const bool suppressed = IsPageColdSuppressed(it->pageId, rec.lastPriority);
            if (rec.resident || wrongMultiPageGroup || !AllParentsResident(it->pageId) ||
                !CanStreamPageOrGroup(it->pageId) || stale || suppressed)
            {
                it = m_readyQueue.erase(it);
            }
            else
            {
                ++it;
            }
        }
        std::stable_sort(m_readyQueue.begin(), m_readyQueue.end(), [&](const ReadyPage &a, const ReadyPage &b)
                         {
                             const PageRecord &pa = m_pages[a.pageId];
                             const PageRecord &pb = m_pages[b.pageId];
                             const bool aActive = pa.multiPageGroup != kClusterPageInvalid &&
                                                  pa.multiPageGroup == m_activeMultiPageGroup;
                             const bool bActive = pb.multiPageGroup != kClusterPageInvalid &&
                                                  pb.multiPageGroup == m_activeMultiPageGroup;
                             if (aActive != bActive)
                                 return aActive;
                             if (pa.lastUsedFrame != pb.lastUsedFrame)
                                 return pa.lastUsedFrame > pb.lastUsedFrame;
                             return pa.lastPriority > pb.lastPriority; });
        const size_t protectCount = std::min<size_t>(m_readyQueue.size(), kMaxUploadsPerFrame);
        for (size_t i = 0; i < protectCount; ++i)
        {
            const uint32_t pid = m_readyQueue[i].pageId;
            TouchAncestors(pid, frameCounter, m_pages[pid].lastPriority);
        }

        // Validate any multi-page group waiting on slot cooldowns so Step 4 only consumes
        // surplus free slots (or yields to strictly higher-priority single pages).
        uint64_t pendingGroupLastUsed = 0u;
        uint32_t pendingGroupPriority = 0u;
        size_t pendingGroupNeededSlots = 0u;
        if (m_pendingMultiPageGroup != kClusterPageInvalid)
        {
            if (m_activeMultiPageGroup != kClusterPageInvalid ||
                m_pendingMultiPageGroup >= m_multiPageGroups.size())
            {
                m_pendingMultiPageGroup = kClusterPageInvalid;
            }
            else
            {
                bool allValid = true;
                for (uint32_t sib : m_multiPageGroups[m_pendingMultiPageGroup])
                {
                    const PageRecord &rec = m_pages[sib];
                    if (rec.lastUsedFrame > pendingGroupLastUsed)
                    {
                        pendingGroupLastUsed = rec.lastUsedFrame;
                        pendingGroupPriority = rec.lastPriority;
                    }
                    else if (rec.lastUsedFrame == pendingGroupLastUsed)
                    {
                        pendingGroupPriority = std::max(pendingGroupPriority, rec.lastPriority);
                    }

                    if (!rec.resident)
                        ++pendingGroupNeededSlots;
                    if (!CanStreamPageOrGroup(sib) || !AllParentsResident(sib))
                        allValid = false;
                }

                const bool stale = frameCounter > pendingGroupLastUsed + staleWindow;
                const bool sufficientPool =
                    m_freeSlots.size() + m_retiredSlots.size() >= pendingGroupNeededSlots;
                if (pendingGroupNeededSlots == 0u || !allValid || stale || !sufficientPool)
                {
                    m_pendingMultiPageGroup = kClusterPageInvalid;
                    pendingGroupNeededSlots = 0u;
                }
            }
        }

        // 4. Upload ready pages strictly capped at kMaxUploadsPerFrame. Single pages use m_freeSlots;
        // siblings of m_activeMultiPageGroup upload incrementally into m_activeGroupReservedSlots and
        // publish atomically once the final sibling completes.
        size_t qi = 0u;
        while (qi < m_readyQueue.size() && uploads.size() < kMaxUploadsPerFrame)
        {
            const uint32_t pageId = m_readyQueue[qi].pageId;
            PageRecord &page = m_pages[pageId];
            if (page.resident || !AllParentsResident(pageId) || !CanStreamPageOrGroup(pageId))
            {
                m_readyQueue.erase(m_readyQueue.begin() + static_cast<std::ptrdiff_t>(qi));
                continue;
            }

            const bool isActiveGroupPage =
                page.multiPageGroup != kClusterPageInvalid && page.multiPageGroup == m_activeMultiPageGroup;
            if (page.multiPageGroup != kClusterPageInvalid && !isActiveGroupPage)
            {
                m_readyQueue.erase(m_readyQueue.begin() + static_cast<std::ptrdiff_t>(qi));
                continue;
            }

            std::vector<uint32_t> &slotPool = isActiveGroupPage ? m_activeGroupReservedSlots : m_freeSlots;
            if (slotPool.empty())
            {
                ++qi;
                continue;
            }

            if (!isActiveGroupPage && m_pendingMultiPageGroup != kClusterPageInvalid)
            {
                const bool singleOutranksPending =
                    (page.lastUsedFrame > pendingGroupLastUsed) ||
                    (page.lastUsedFrame == pendingGroupLastUsed && page.lastPriority > pendingGroupPriority);
                if (!singleOutranksPending && m_freeSlots.size() <= pendingGroupNeededSlots)
                {
                    ++qi;
                    continue;
                }
            }

            ReadyPage ready = std::move(m_readyQueue[qi]);
            m_readyQueue.erase(m_readyQueue.begin() + static_cast<std::ptrdiff_t>(qi));

            const uint32_t slot = slotPool.back();
            slotPool.pop_back();

            page.resident = true;
            page.physicalSlot = slot;
            page.lastUsedFrame = frameCounter;
            page.uploadedFrame = frameCounter;
            page.uploadedViewGen = m_viewGeneration;
            page.uploadedPriority = page.lastPriority;
            page.coldEvictedViewGen = 0u;
            page.coldEvictedPriority = 0u;

            for (uint32_t parentId : page.parentPages)
                m_pages[parentId].residentChildCount++;

            if (!isActiveGroupPage)
            {
                if (pageId < m_pagePublished.size())
                    m_pagePublished[pageId] = 1u;
            }
            else
            {
                bool allSiblingsResident = true;
                for (uint32_t sib : m_multiPageGroups[m_activeMultiPageGroup])
                {
                    if (!m_pages[sib].resident)
                    {
                        allSiblingsResident = false;
                        break;
                    }
                }
                if (allSiblingsResident)
                {
                    for (uint32_t sib : m_multiPageGroups[m_activeMultiPageGroup])
                    {
                        if (sib < m_pagePublished.size())
                            m_pagePublished[sib] = 1u;
                    }
                    for (uint32_t leftover : m_activeGroupReservedSlots)
                        m_freeSlots.push_back(leftover);
                    m_activeGroupReservedSlots.clear();
                    m_activeMultiPageGroup = kClusterPageInvalid;
                }
            }

            uploads.push_back({pageId, slot, std::move(ready.indices)});
            m_uploadsTotal++;
            outPageTableDirty = true;
        }

        // If single-page ready entries are blocked on a full pool, evict LRU (or lower-priority) leaves to cool down slots.
        if (!m_readyQueue.empty() && m_freeSlots.empty() && uploads.size() < kMaxUploadsPerFrame)
        {
            size_t singleReadyCount = 0u;
            for (const ReadyPage &ready : m_readyQueue)
            {
                if (m_pages[ready.pageId].multiPageGroup == kClusterPageInvalid)
                    ++singleReadyCount;
            }

            const size_t targetCooling =
                std::min<size_t>(singleReadyCount, static_cast<size_t>(kMaxUploadsPerFrame) - uploads.size());

            auto nthSingleReadyPage = [&](size_t idx) -> uint32_t
            {
                size_t seen = 0u;
                for (const ReadyPage &ready : m_readyQueue)
                {
                    if (m_pages[ready.pageId].multiPageGroup != kClusterPageInvalid)
                        continue;

                    if (seen == idx)
                        return ready.pageId;

                    ++seen;
                }

                return kClusterPageInvalid;
            };

            while (m_retiredSlots.size() < targetCooling)
            {
                const uint32_t reqPageId = nthSingleReadyPage(m_retiredSlots.size());
                if (reqPageId == kClusterPageInvalid)
                    break;

                const PageRecord &reqPage = m_pages[reqPageId];
                const bool allowSameFrame = reqPage.lastUsedFrame >= frameCounter;
                if (!EvictOneLruPage(frameCounter, swapCount, reqPageId, reqPage.lastPriority, allowSameFrame))
                    break;

                outPageTableDirty = true;
            }
        }

        // 5. Schedule async reads for top non-resident requested pages (parent-first).
        std::vector<uint8_t> visited(m_pages.size(), 0);
        std::vector<std::pair<uint32_t, uint32_t>> rawCandidates;

        auto enqueueTarget = [&](uint32_t pageId, uint32_t priority)
        {
            if (!m_pages[pageId].resident && !m_pages[pageId].ioPending && !IsInReadyQueue(pageId) &&
                CanStreamPageOrGroup(pageId) && !IsPageColdSuppressed(pageId, priority))
            {
                CollectNeededAncestors(pageId, priority, frameCounter, visited, rawCandidates);
            }
        };

        for (uint32_t p = 0; p < static_cast<uint32_t>(reqCount); ++p)
        {
            if (gpuRequests[p] == 0)
                continue;

            enqueueTarget(p, m_pages[p].lastPriority);

            const uint32_t mg = m_pages[p].multiPageGroup;
            if (mg != kClusterPageInvalid)
            {
                for (uint32_t sibling : m_multiPageGroups[mg])
                    enqueueTarget(sibling, m_pages[p].lastPriority);
            }
        }

        std::sort(rawCandidates.begin(), rawCandidates.end(),
                  [](const auto &a, const auto &b)
                  {
                      if (a.first != b.first)
                          return a.first > b.first;

                      return a.second < b.second;
                  });

        std::vector<uint32_t> candidates;
        std::vector<uint8_t> examinedCandidate(m_pages.size(), 0);
        std::vector<uint8_t> scheduledCandidate(m_pages.size(), 0);

        // If a multi-page group is already active, prioritize its remaining siblings first so it
        // finishes without interference from unrelated groups.
        if (m_activeMultiPageGroup != kClusterPageInvalid)
        {
            for (uint32_t sib : m_multiPageGroups[m_activeMultiPageGroup])
            {
                const PageRecord &rec = m_pages[sib];
                if (!rec.resident && !rec.ioPending && !IsInReadyQueue(sib) &&
                    AllParentsResident(sib) && CanStreamPageOrGroup(sib))
                {
                    examinedCandidate[sib] = 1;
                    scheduledCandidate[sib] = 1;
                    candidates.push_back(sib);
                }
            }
        }

        auto activateMultiPageGroup = [&](uint32_t mg, size_t neededSlots)
        {
            m_activeMultiPageGroup = mg;
            m_pendingMultiPageGroup = kClusterPageInvalid;
            m_activeGroupReservedSlots.reserve(neededSlots);
            for (size_t s = 0; s < neededSlots; ++s)
            {
                m_activeGroupReservedSlots.push_back(m_freeSlots.back());
                m_freeSlots.pop_back();
            }
            for (uint32_t sib : m_multiPageGroups[mg])
            {
                const PageRecord &rec = m_pages[sib];
                if (!rec.resident && !rec.ioPending && !IsInReadyQueue(sib) && !scheduledCandidate[sib])
                {
                    examinedCandidate[sib] = 1;
                    scheduledCandidate[sib] = 1;
                    candidates.push_back(sib);
                }
            }
        };

        size_t groupEvictionTarget = 0u;
        size_t groupEvictionNeededSlots = 0u;
        uint32_t groupEvictionPageId = kClusterPageInvalid;
        uint32_t groupEvictionMg = kClusterPageInvalid;
        uint32_t groupEvictionPriority = 0u;
        bool groupEvictionAllowSameFrame = false;
        for (const auto &entry : rawCandidates)
        {
            const uint32_t pageId = entry.second;
            if (examinedCandidate[pageId] != 0 || scheduledCandidate[pageId] != 0)
                continue;

            examinedCandidate[pageId] = 1;
            const PageRecord &page = m_pages[pageId];
            if (page.resident || page.ioPending || IsInReadyQueue(pageId) ||
                !AllParentsResident(pageId) || !CanStreamPageOrGroup(pageId))
            {
                continue;
            }

            const uint32_t mg = page.multiPageGroup;
            if (mg == kClusterPageInvalid)
            {
                scheduledCandidate[pageId] = 1;
                candidates.push_back(pageId);
                continue;
            }

            if (m_activeMultiPageGroup == kClusterPageInvalid)
            {
                // Admit at most one multi-page group at a time, reserving all its slots up front
                // so partial siblings never deadlock a full pool or split the I/O budget.
                const auto &group = m_multiPageGroups[mg];
                size_t neededSlots = 0u;
                bool parentsPublished = true;
                for (uint32_t sib : group)
                {
                    if (!m_pages[sib].resident)
                        ++neededSlots;
                    if (!AllParentsResident(sib))
                        parentsPublished = false;
                }
                if (!parentsPublished || neededSlots == 0u)
                    continue;

                const bool blockedByPending =
                    m_pendingMultiPageGroup != kClusterPageInvalid &&
                    mg != m_pendingMultiPageGroup &&
                    entry.first <= pendingGroupPriority &&
                    m_freeSlots.size() < neededSlots + pendingGroupNeededSlots;

                const bool blockedByCurrentEviction =
                    groupEvictionMg != kClusterPageInvalid &&
                    mg != groupEvictionMg &&
                    entry.first <= groupEvictionPriority &&
                    m_freeSlots.size() < neededSlots + groupEvictionNeededSlots;

                const bool blocked = blockedByPending || blockedByCurrentEviction;

                if (!blocked && m_freeSlots.size() >= neededSlots)
                {
                    activateMultiPageGroup(mg, neededSlots);
                }
                else if (groupEvictionPageId == kClusterPageInvalid && !blocked)
                {
                    groupEvictionTarget = neededSlots - std::min(neededSlots, m_freeSlots.size());
                    groupEvictionNeededSlots = neededSlots;
                    groupEvictionPageId = pageId;
                    groupEvictionMg = mg;
                    groupEvictionPriority = entry.first;
                    groupEvictionAllowSameFrame = page.lastUsedFrame >= frameCounter;
                }
            }
        }

        if (m_activeMultiPageGroup == kClusterPageInvalid && groupEvictionTarget > 0u)
        {
            while (m_retiredSlots.size() < groupEvictionTarget)
            {
                if (!EvictOneLruPage(frameCounter,
                                     swapCount,
                                     groupEvictionPageId,
                                     groupEvictionPriority,
                                     groupEvictionAllowSameFrame))
                {
                    break;
                }
                outPageTableDirty = true;
            }

            m_pendingMultiPageGroup =
                (m_retiredSlots.size() >= groupEvictionTarget) ? groupEvictionMg : kClusterPageInvalid;
        }
        else if (m_activeMultiPageGroup == kClusterPageInvalid && m_pendingMultiPageGroup != kClusterPageInvalid)
        {
            size_t neededSlots = 0u;
            bool allValid = true;
            for (uint32_t sib : m_multiPageGroups[m_pendingMultiPageGroup])
            {
                if (!m_pages[sib].resident)
                    ++neededSlots;
                if (!CanStreamPageOrGroup(sib) || !AllParentsResident(sib))
                    allValid = false;
            }

            if (!allValid || neededSlots == 0u || m_freeSlots.size() + m_retiredSlots.size() < neededSlots)
                m_pendingMultiPageGroup = kClusterPageInvalid;
            else if (m_freeSlots.size() >= neededSlots)
                activateMultiPageGroup(m_pendingMultiPageGroup, neededSlots);
        }

        // When the pool is full and nothing is cooling down, check whether any resident leaf is
        // evictable before scheduling disk reads so converged views do zero wasted disk I/O.
        const bool poolFull = m_freeSlots.empty() && m_retiredSlots.empty();
        bool hasColdEvictable = false;
        float minActiveVictimErr = FLT_MAX;
        if (poolFull)
        {
            const uint64_t coldWindow = ColdWindowFrames(swapCount);
            for (uint32_t p = 0; p < static_cast<uint32_t>(m_pages.size()); ++p)
            {
                const PageRecord &rec = m_pages[p];
                const bool inActiveGroup =
                    m_activeMultiPageGroup != kClusterPageInvalid && rec.multiPageGroup == m_activeMultiPageGroup;
                const bool recentlyUploaded = frameCounter < rec.uploadedFrame + coldWindow;
                if (!rec.resident || rec.pinned || inActiveGroup || recentlyUploaded || rec.residentChildCount != 0)
                    continue;

                bool groupHasDescendants = false;
                if (rec.multiPageGroup != kClusterPageInvalid)
                {
                    for (uint32_t sib : m_multiPageGroups[rec.multiPageGroup])
                    {
                        if (m_pages[sib].residentChildCount != 0)
                        {
                            groupHasDescendants = true;
                            break;
                        }
                    }
                }
                if (groupHasDescendants)
                    continue;

                if (rec.lastUsedFrame + coldWindow < frameCounter)
                {
                    hasColdEvictable = true;
                    break;
                }

                if (frameCounter >= rec.uploadedFrame + kMinActiveResidencyFrames)
                {
                    const float err = PriorityToError(rec.lastPriority);
                    if (err < minActiveVictimErr)
                        minActiveVictimErr = err;
                }
            }
        }

        for (uint32_t pageId : candidates)
        {
            const bool isActiveGroupPage = m_activeMultiPageGroup != kClusterPageInvalid &&
                                           m_pages[pageId].multiPageGroup == m_activeMultiPageGroup;
            if (!isActiveGroupPage && poolFull && !hasColdEvictable)
            {
                const float candErr = PriorityToError(m_pages[pageId].lastPriority);
                const bool canOutrank =
                    (minActiveVictimErr < FLT_MAX * 0.5f) &&
                    (candErr > minActiveVictimErr * kPriorityEvictHysteresis);
                if (!canOutrank)
                    continue;
            }

            uint32_t pendingTotal =
                m_ioState->inFlight.load() + m_ioState->completedCount.load() + static_cast<uint32_t>(m_readyQueue.size());
            // Reclaim a lower-priority non-active ready entry if single-page ready entries would
            // otherwise block the active multi-page group from reading its next sibling.
            if (pendingTotal >= kMaxInFlightReads && isActiveGroupPage)
            {
                for (size_t r = m_readyQueue.size(); r-- > 0u;)
                {
                    if (m_pages[m_readyQueue[r].pageId].multiPageGroup != m_activeMultiPageGroup)
                    {
                        m_readyQueue.erase(m_readyQueue.begin() + static_cast<std::ptrdiff_t>(r));
                        --pendingTotal;
                        break;
                    }
                }
            }
            if (pendingTotal >= kMaxInFlightReads)
                break;

            PageRecord &page = m_pages[pageId];
            page.ioPending = true;
            m_ioState->inFlight.fetch_add(1);

            std::shared_ptr<IoState> ioState = m_ioState;
            const bool diskBacked = page.diskBacked;
            const std::filesystem::path diskFile = page.diskFile;
            const uint64_t diskOffset = page.diskOffset;
            const uint32_t diskBytes = page.diskBytes;
            const uint32_t rawIndexCount = page.rawIndexCount;
            const uint32_t baseVertexIndex = page.baseVertexIndex;
            const bool compressed = page.compressed;
            const uint64_t expectedIndexHash = page.expectedIndexHash;
            std::vector<uint32_t> memoryCopy = diskBacked ? std::vector<uint32_t>{} : page.memoryFallback;

            ThreadPool::Update.Enqueue(
                [ioState,
                 currentGen,
                 pageId,
                 diskBacked,
                 diskFile,
                 diskOffset,
                 diskBytes,
                 rawIndexCount,
                 baseVertexIndex,
                 compressed,
                 expectedIndexHash,
                 memoryCopy = std::move(memoryCopy)]() mutable
                {
                    std::vector<uint32_t> data;

                    if (ioState->generation.load() == currentGen)
                    {
                        if (diskBacked)
                        {
                            data = ReadDiskPageIndices(diskFile,
                                                       diskOffset,
                                                       diskBytes,
                                                       rawIndexCount,
                                                       baseVertexIndex,
                                                       compressed,
                                                       expectedIndexHash);
                        }
                        else
                        {
                            data = std::move(memoryCopy);
                        }
                    }

                    std::lock_guard<std::mutex> lock(ioState->mutex);
                    if (ioState->generation.load() == currentGen)
                    {
                        ioState->completed.push_back({currentGen, pageId, diskBacked, std::move(data)});
                        ioState->completedCount.fetch_add(1);
                    }

                    ioState->inFlight.fetch_sub(1);
                });
        }

        // 6. Rebuild GPU page table if residency changed.
        if (outPageTableDirty)
            RebuildGpuPageTable(bvhNodes, pageRefs);

        return uploads;
    }

    ClusterStreamingStats ClusterStreamingManager::GetStats() const
    {
        ClusterStreamingStats stats{};
        stats.enabled = m_active;
        stats.totalPages = static_cast<uint32_t>(m_pages.size());
        stats.poolPages = m_poolPages;
        stats.pendingIo = m_ioState ? m_ioState->inFlight.load() : 0u;
        stats.uploadsTotal = m_uploadsTotal;
        stats.evictionsTotal = m_evictionsTotal;
        stats.diskReadsTotal = m_diskReadsTotal;
        stats.memoryReadsTotal = m_memoryReadsTotal;
        stats.diskBytesRaw = m_diskBytesRaw;
        stats.diskBytesCompressed = m_diskBytesCompressed;

        for (const PageRecord &page : m_pages)
        {
            if (page.pinned)
                stats.pinnedPages++;

            if (page.resident)
                stats.residentPages++;
        }

        return stats;
    }

    void ClusterStreamingManager::RecomputePublishedFlags()
    {
        const size_t pageCount = m_pages.size();
        m_pagePublished.assign(pageCount, 0u);
        std::vector<uint8_t> evalState(pageCount, 0u); // 0 = unvisited, 1 = visiting, 2 = done

        auto evalPage = [&](auto &self, uint32_t pageId) -> uint8_t
        {
            if (pageId >= pageCount)
                return 0u;
            if (evalState[pageId] == 2u)
                return m_pagePublished[pageId];
            if (evalState[pageId] == 1u)
                return 0u;

            const uint32_t mg = m_pages[pageId].multiPageGroup;
            if (mg == kClusterPageInvalid)
            {
                evalState[pageId] = 1u;
                uint8_t pub = m_pages[pageId].resident ? 1u : 0u;
                if (pub != 0u)
                {
                    for (uint32_t parentId : m_pages[pageId].parentPages)
                    {
                        if (self(self, parentId) == 0u)
                        {
                            pub = 0u;
                            break;
                        }
                    }
                }
                m_pagePublished[pageId] = pub;
                evalState[pageId] = 2u;
                return pub;
            }

            const auto &group = m_multiPageGroups[mg];
            for (uint32_t sib : group)
                evalState[sib] = 1u;

            uint8_t pub = 1u;
            for (uint32_t sib : group)
            {
                if (!m_pages[sib].resident)
                {
                    pub = 0u;
                    break;
                }
            }
            if (pub != 0u)
            {
                for (uint32_t sib : group)
                {
                    for (uint32_t parentId : m_pages[sib].parentPages)
                    {
                        if (self(self, parentId) == 0u)
                        {
                            pub = 0u;
                            break;
                        }
                    }
                    if (pub == 0u)
                        break;
                }
            }

            for (uint32_t sib : group)
            {
                m_pagePublished[sib] = pub;
                evalState[sib] = 2u;
            }
            return pub;
        };

        for (uint32_t p = 0; p < static_cast<uint32_t>(pageCount); ++p)
            evalPage(evalPage, p);
    }

    bool ClusterStreamingManager::IsPagePublished(uint32_t pageId) const
    {
        return pageId < m_pagePublished.size() && m_pagePublished[pageId] != 0u;
    }

    uint32_t ClusterStreamingManager::NextVisitStamp()
    {
        if (m_visitStamp.size() != m_pages.size())
        {
            m_visitStamp.assign(m_pages.size(), 0u);
            m_visitGeneration = 0u;
        }

        if (m_visitGeneration == UINT32_MAX)
        {
            std::fill(m_visitStamp.begin(), m_visitStamp.end(), 0u);
            m_visitGeneration = 1u;
        }
        else
        {
            ++m_visitGeneration;
        }

        return m_visitGeneration;
    }

    bool ClusterStreamingManager::CanStreamPageOrGroup(uint32_t pageId)
    {
        if (pageId >= m_pages.size())
            return false;

        const PageRecord &page = m_pages[pageId];
        if (page.failedReads >= kMaxReadRetries)
            return false;

        const uint32_t nonPinnedCapacity = m_poolPages > m_pinnedPages ? (m_poolPages - m_pinnedPages) : 0u;
        const uint32_t mg = page.multiPageGroup;

        // Count all distinct non-pinned pages required to be resident simultaneously: this page
        // (or its entire multi-page sibling group) plus every non-pinned ancestor and ancestor sibling.
        const uint32_t visitGen = NextVisitStamp();
        std::vector<uint32_t> stack;
        uint32_t requiredNonPinned = 0u;

        auto markRequired = [&](uint32_t pid) -> bool
        {
            if (pid >= m_pages.size() || m_visitStamp[pid] == visitGen)
                return true;

            if (!m_pages[pid].resident && m_pages[pid].failedReads >= kMaxReadRetries)
                return false;

            m_visitStamp[pid] = visitGen;

            if (!m_pages[pid].pinned)
            {
                ++requiredNonPinned;
                if (requiredNonPinned > nonPinnedCapacity)
                    return false;
            }

            stack.push_back(pid);
            return true;
        };

        if (mg == kClusterPageInvalid)
        {
            if (!markRequired(pageId))
                return false;
        }
        else
        {
            for (uint32_t sib : m_multiPageGroups[mg])
            {
                if (m_pages[sib].failedReads >= kMaxReadRetries || !markRequired(sib))
                    return false;
            }
        }

        while (!stack.empty())
        {
            const uint32_t cur = stack.back();
            stack.pop_back();

            for (uint32_t parentId : m_pages[cur].parentPages)
            {
                if (!markRequired(parentId))
                    return false;

                const uint32_t pmg = m_pages[parentId].multiPageGroup;
                if (pmg != kClusterPageInvalid)
                {
                    for (uint32_t sib : m_multiPageGroups[pmg])
                    {
                        if (!markRequired(sib))
                            return false;
                    }
                }
            }
        }

        return requiredNonPinned <= nonPinnedCapacity;
    }

    void ClusterStreamingManager::RebuildGpuPageTable(const std::vector<ClusterBvhNodeGPU> &bvhNodes,
                                                      const std::vector<ClusterPageRefGPU> &pageRefs)
    {
        RecomputePublishedFlags();
        const uint32_t pageCount = static_cast<uint32_t>(m_pages.size());
        const uint32_t nodeWords = static_cast<uint32_t>((bvhNodes.size() + 31u) / 32u);
        m_gpuPageTable.assign(static_cast<size_t>(pageCount) + nodeWords, 0u);

        for (uint32_t p = 0; p < pageCount; ++p)
            m_gpuPageTable[p] = m_pagePublished[p] ? m_pages[p].physicalSlot : kClusterPageInvalid;

        if (bvhNodes.empty())
            return;

        std::vector<uint8_t> nodeFinerResident(bvhNodes.size(), 0);
        std::vector<uint8_t> evalState(bvhNodes.size(), 0); // 0 = unvisited, 1 = visiting, 2 = done

        auto evalNode = [&](auto &self, size_t nodeIndex) -> uint8_t
        {
            if (evalState[nodeIndex] == 2)
                return nodeFinerResident[nodeIndex];

            if (evalState[nodeIndex] == 1)
                return 0;

            evalState[nodeIndex] = 1;
            const ClusterBvhNodeGPU &node = bvhNodes[nodeIndex];
            uint8_t finerResident = 1;

            if ((node.childCount & kClusterBvhLeafBit) != 0u)
            {
                const uint32_t count = node.childCount & ~kClusterBvhLeafBit;
                for (uint32_t k = 0; k < count; ++k)
                {
                    const uint32_t clusterIdx = node.childOffset + k;
                    if (clusterIdx >= pageRefs.size())
                    {
                        finerResident = 0;
                        break;
                    }

                    const uint32_t refinedPage = pageRefs[clusterIdx].refinedPageId;
                    if (refinedPage != kClusterPageInvalid && !IsPagePublished(refinedPage))
                    {
                        finerResident = 0;
                        break;
                    }
                }
            }
            else
            {
                if (node.childCount == 0)
                    finerResident = 0;

                for (uint32_t k = 0; k < node.childCount; ++k)
                {
                    const uint32_t childIdx = node.childOffset + k;
                    if (childIdx >= bvhNodes.size())
                    {
                        finerResident = 0;
                        break;
                    }

                    finerResident &= self(self, childIdx);
                }
            }

            nodeFinerResident[nodeIndex] = finerResident;
            evalState[nodeIndex] = 2;
            return finerResident;
        };

        for (size_t ni = 0; ni < bvhNodes.size(); ++ni)
        {
            if (evalNode(evalNode, ni) != 0)
                m_gpuPageTable[pageCount + (ni >> 5u)] |= (1u << (ni & 31u));
        }
    }

    bool ClusterStreamingManager::AllParentsResident(uint32_t pageId) const
    {
        for (uint32_t parentId : m_pages[pageId].parentPages)
        {
            if (!IsPagePublished(parentId))
                return false;
        }

        return true;
    }

    bool ClusterStreamingManager::IsPageColdSuppressed(uint32_t pageId, uint32_t requestPriority) const
    {
        auto isSuppressed = [&](uint32_t pid) -> bool
        {
            if (pid >= m_pages.size())
                return false;

            const PageRecord &rec = m_pages[pid];
            if (rec.coldEvictedViewGen != m_viewGeneration)
                return false;

            const float reqErr = PriorityToError(requestPriority);
            const float evErr = PriorityToError(rec.coldEvictedPriority);
            if (evErr >= FLT_MAX * 0.5f && reqErr >= FLT_MAX * 0.5f)
                return true;

            if (evErr <= 0.0f || evErr >= FLT_MAX * 0.5f)
                return false;

            return std::abs(reqErr - evErr) <= evErr * 0.02f;
        };

        if (isSuppressed(pageId))
            return true;

        const uint32_t mg = (pageId < m_pages.size()) ? m_pages[pageId].multiPageGroup : kClusterPageInvalid;
        if (mg != kClusterPageInvalid)
        {
            for (uint32_t sib : m_multiPageGroups[mg])
            {
                if (isSuppressed(sib))
                    return true;
            }
        }

        return false;
    }

    bool ClusterStreamingManager::IsInReadyQueue(uint32_t pageId) const
    {
        for (const ReadyPage &ready : m_readyQueue)
        {
            if (ready.pageId == pageId)
                return true;
        }

        return false;
    }

    void ClusterStreamingManager::TouchAncestors(uint32_t pageId, uint64_t frameCounter, uint32_t priority)
    {
        auto touchOne = [&](uint32_t pid)
        {
            PageRecord &rec = m_pages[pid];
            if (rec.lastUsedFrame < frameCounter)
            {
                rec.lastUsedFrame = frameCounter;
                rec.lastPriority = priority;
                TouchAncestors(pid, frameCounter, priority);
            }
            else if (rec.lastPriority < priority)
            {
                rec.lastPriority = priority;
                TouchAncestors(pid, frameCounter, priority);
            }
        };

        for (uint32_t parentId : m_pages[pageId].parentPages)
        {
            touchOne(parentId);
            const uint32_t mg = m_pages[parentId].multiPageGroup;
            if (mg != kClusterPageInvalid)
            {
                for (uint32_t sibling : m_multiPageGroups[mg])
                {
                    if (sibling != parentId)
                        touchOne(sibling);
                }
            }
        }
    }

    bool ClusterStreamingManager::EvictOneLruPage(uint64_t frameCounter,
                                                  uint32_t swapCount,
                                                  uint32_t requesterPageId,
                                                  uint32_t requestPriority,
                                                  bool allowSameFramePriorityEvict)
    {
        const uint32_t protectedStamp = NextVisitStamp();
        std::vector<uint32_t> protectStack;

        auto markProtected = [&](uint32_t pid)
        {
            if (pid >= m_pages.size() || m_visitStamp[pid] == protectedStamp)
                return;

            m_visitStamp[pid] = protectedStamp;
            protectStack.push_back(pid);
        };

        auto markGroupOrPage = [&](uint32_t pid)
        {
            if (pid >= m_pages.size())
                return;

            const uint32_t mg = m_pages[pid].multiPageGroup;
            if (mg == kClusterPageInvalid)
            {
                markProtected(pid);
                return;
            }

            for (uint32_t sib : m_multiPageGroups[mg])
                markProtected(sib);
        };

        if (requesterPageId != kClusterPageInvalid)
            markGroupOrPage(requesterPageId);

        if (m_activeMultiPageGroup != kClusterPageInvalid)
        {
            for (uint32_t sib : m_multiPageGroups[m_activeMultiPageGroup])
                markProtected(sib);
        }

        while (!protectStack.empty())
        {
            const uint32_t cur = protectStack.back();
            protectStack.pop_back();

            for (uint32_t parentId : m_pages[cur].parentPages)
                markGroupOrPage(parentId);
        }

        uint32_t bestOlderPage = kClusterPageInvalid;
        uint64_t bestOlderFrame = UINT64_MAX;
        uint32_t bestOlderPriority = UINT32_MAX;

        uint32_t bestSameFramePage = kClusterPageInvalid;
        uint64_t bestSameFrame = UINT64_MAX;
        uint32_t bestSameFramePriority = UINT32_MAX;

        auto hasResidentGroupDescendants = [&](uint32_t pageId) -> bool
        {
            if (m_pages[pageId].residentChildCount != 0)
                return true;

            const uint32_t mg = m_pages[pageId].multiPageGroup;
            if (mg != kClusterPageInvalid)
            {
                for (uint32_t sibling : m_multiPageGroups[mg])
                {
                    if (m_pages[sibling].residentChildCount != 0)
                        return true;
                }
            }
            return false;
        };

        // Protect freshly uploaded pages across the GPU request readback latency window so they
        // are rendered and touched before becoming eligible for eviction, and require hysteresis on
        // active-frame evictions so two visible pages never ping-pong evict each other.
        const uint64_t coldWindow = ColdWindowFrames(swapCount);
        const float reqErr = PriorityToError(requestPriority);

        for (uint32_t p = 0; p < static_cast<uint32_t>(m_pages.size()); ++p)
        {
            const PageRecord &page = m_pages[p];
            const bool inActiveGroup =
                m_activeMultiPageGroup != kClusterPageInvalid && page.multiPageGroup == m_activeMultiPageGroup;
            const bool isProtected = m_visitStamp[p] == protectedStamp;
            const bool recentlyUploaded = frameCounter < page.uploadedFrame + coldWindow;
            if (!page.resident || page.pinned || inActiveGroup || isProtected || recentlyUploaded ||
                hasResidentGroupDescendants(p))
            {
                continue;
            }

            if (page.lastUsedFrame + coldWindow < frameCounter)
            {
                const bool isOlder = page.lastUsedFrame < bestOlderFrame;
                const bool isSameFrameLowerPriority =
                    (page.lastUsedFrame == bestOlderFrame) && (page.lastPriority < bestOlderPriority);

                if (bestOlderPage == kClusterPageInvalid || isOlder || isSameFrameLowerPriority)
                {
                    bestOlderPage = p;
                    bestOlderFrame = page.lastUsedFrame;
                    bestOlderPriority = page.lastPriority;
                }
            }
            else if (allowSameFramePriorityEvict &&
                     frameCounter >= page.uploadedFrame + kMinActiveResidencyFrames &&
                     requestPriority > page.lastPriority)
            {
                const float victimErr = PriorityToError(page.lastPriority);
                const bool exceedsHysteresis =
                    (victimErr < FLT_MAX * 0.5f) && (reqErr > victimErr * kPriorityEvictHysteresis);
                if (!exceedsHysteresis)
                    continue;

                const bool isLowerPriority = page.lastPriority < bestSameFramePriority;
                const bool isEqualPriorityOlder =
                    (page.lastPriority == bestSameFramePriority) && (page.lastUsedFrame < bestSameFrame);

                if (bestSameFramePage == kClusterPageInvalid || isLowerPriority || isEqualPriorityOlder)
                {
                    bestSameFramePage = p;
                    bestSameFrame = page.lastUsedFrame;
                    bestSameFramePriority = page.lastPriority;
                }
            }
        }

        const uint32_t bestPage =
            (bestOlderPage != kClusterPageInvalid) ? bestOlderPage : bestSameFramePage;
        if (bestPage == kClusterPageInvalid)
            return false;

        PageRecord &victim = m_pages[bestPage];
        const bool isColdEviction = (bestPage == bestOlderPage);
        if (isColdEviction && victim.uploadedViewGen == m_viewGeneration)
        {
            const uint32_t evPrio = victim.uploadedPriority != 0u ? victim.uploadedPriority : victim.lastPriority;
            victim.coldEvictedViewGen = m_viewGeneration;
            victim.coldEvictedPriority = evPrio;
            if (victim.multiPageGroup != kClusterPageInvalid)
            {
                for (uint32_t sib : m_multiPageGroups[victim.multiPageGroup])
                {
                    PageRecord &sibRec = m_pages[sib];
                    sibRec.coldEvictedViewGen = m_viewGeneration;
                    sibRec.coldEvictedPriority =
                        sibRec.uploadedPriority != 0u ? sibRec.uploadedPriority : evPrio;
                }
            }
        }

        const uint32_t freedSlot = victim.physicalSlot;

        victim.resident = false;
        victim.physicalSlot = kClusterPageInvalid;
        if (bestPage < m_pagePublished.size())
            m_pagePublished[bestPage] = 0u;
        if (victim.multiPageGroup != kClusterPageInvalid)
        {
            for (uint32_t sib : m_multiPageGroups[victim.multiPageGroup])
            {
                if (sib < m_pagePublished.size())
                    m_pagePublished[sib] = 0u;
            }
        }

        for (uint32_t parentId : victim.parentPages)
        {
            if (m_pages[parentId].residentChildCount > 0)
                m_pages[parentId].residentChildCount--;
        }

        m_retiredSlots.push_back({freedSlot, frameCounter + static_cast<uint64_t>(swapCount) + 1ull});
        m_evictionsTotal++;
        return true;
    }

    void ClusterStreamingManager::CollectNeededAncestors(uint32_t pageId,
                                                         uint32_t priority,
                                                         uint64_t frameCounter,
                                                         std::vector<uint8_t> &visited,
                                                         std::vector<std::pair<uint32_t, uint32_t>> &outCandidates)
    {
        if (visited[pageId] != 0)
            return;

        visited[pageId] = 1;
        PageRecord &page = m_pages[pageId];
        if (page.lastUsedFrame < frameCounter)
        {
            page.lastUsedFrame = frameCounter;
            page.lastPriority = priority;
        }
        else
        {
            page.lastPriority = std::max(page.lastPriority, priority);
        }

        if (page.resident || !CanStreamPageOrGroup(pageId) || IsPageColdSuppressed(pageId, priority))
            return;

        if (AllParentsResident(pageId))
        {
            outCandidates.emplace_back(page.lastPriority, pageId);
            return;
        }

        for (uint32_t parentId : page.parentPages)
        {
            if (IsPagePublished(parentId))
                continue;

            if (!m_pages[parentId].resident)
                CollectNeededAncestors(parentId, priority, frameCounter, visited, outCandidates);

            const uint32_t mg = m_pages[parentId].multiPageGroup;
            if (mg != kClusterPageInvalid)
            {
                for (uint32_t sibling : m_multiPageGroups[mg])
                {
                    if (!m_pages[sibling].resident)
                        CollectNeededAncestors(sibling, priority, frameCounter, visited, outCandidates);
                }
            }
        }
    }
} // namespace pe
