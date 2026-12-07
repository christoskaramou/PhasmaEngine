#include "Scene/ClusterGeometry.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <limits>
#include <meshoptimizer.h>
#define CLUSTERLOD_IMPLEMENTATION
#include <clusterlod.h>

namespace pe
{
    namespace
    {
        float ExpandSphereRadius(float cx, float cy, float cz, float radius, const float otherCenter[3], float otherRadius)
        {
            const double dx = static_cast<double>(otherCenter[0]) - static_cast<double>(cx);
            const double dy = static_cast<double>(otherCenter[1]) - static_cast<double>(cy);
            const double dz = static_cast<double>(otherCenter[2]) - static_cast<double>(cz);
            const double clampedOther = static_cast<double>(std::max(otherRadius, 0.0f));
            const double needed = std::sqrt(dx * dx + dy * dy + dz * dz) + clampedOther;

            if (!std::isfinite(needed))
                return std::numeric_limits<float>::max();

            const float neededFloat = static_cast<float>(needed);
            if (!std::isfinite(neededFloat))
                return std::numeric_limits<float>::max();

            return std::max(radius, neededFloat);
        }

        float ApplyBoundsMargin(float radius)
        {
            if (!std::isfinite(radius) || radius < 0.0f)
                return radius;

            const float expanded = radius * 1.0001f + 1e-5f;
            return std::isfinite(expanded) ? expanded : std::numeric_limits<float>::max();
        }

        ClusterBvhNodeGPU ComputeLeafBvhNode(const ClusterGeometry &geometry,
                                             uint32_t groupIndex,
                                             uint32_t firstCluster,
                                             uint32_t clusterCount,
                                             std::span<const uint32_t> clusterOrder)
        {
            const ClusterGroup &group = geometry.groups[groupIndex];
            const float cx = group.center[0];
            const float cy = group.center[1];
            const float cz = group.center[2];
            float r = std::max(group.radius, 0.0f);

            float minFinerError = clusterCount > 0 ? std::numeric_limits<float>::max() : 0.0f;
            bool hasUnrefinedCluster = false;

            for (uint32_t k = 0; k < clusterCount; ++k)
            {
                const GeometryCluster &cluster = geometry.clusters[clusterOrder[firstCluster + k]];
                r = ExpandSphereRadius(cx, cy, cz, r, cluster.center, cluster.radius);

                if (cluster.refinedGroup < 0)
                {
                    hasUnrefinedCluster = true;
                    continue;
                }

                const ClusterGroup &finer = geometry.groups[cluster.refinedGroup];
                r = ExpandSphereRadius(cx, cy, cz, r, finer.center, finer.radius);
                minFinerError = std::min(minFinerError, finer.error);
            }

            if (hasUnrefinedCluster)
                minFinerError = 0.0f;

            if (clusterCount > 0 || r > 0.0f)
                r = ApplyBoundsMargin(r);

            ClusterBvhNodeGPU node{};
            node.bounds[0] = cx;
            node.bounds[1] = cy;
            node.bounds[2] = cz;
            node.bounds[3] = r;
            node.maxCoarserError = group.error;
            node.minFinerError = minFinerError;
            node.childOffset = firstCluster;
            node.childCount = clusterCount | kClusterBvhLeafBit;
            return node;
        }

        uint32_t FinalizeBvhNode(uint32_t nodeIndex,
                                 const ClusterGeometry &geometry,
                                 std::span<const clodNode> clodNodes,
                                 std::span<const uint32_t> groupFirstCluster,
                                 std::span<const uint32_t> groupClusterCount,
                                 ClusterBvhBuildResult &result)
        {
            const clodNode &src = clodNodes[nodeIndex];

            if (src.group >= 0)
            {
                const uint32_t g = static_cast<uint32_t>(src.group);
                result.nodes[nodeIndex] = ComputeLeafBvhNode(
                    geometry,
                    g,
                    groupFirstCluster[g],
                    groupClusterCount[g],
                    result.clusterOrder);
                return 0u;
            }

            uint32_t maxChildHeight = 0;
            float maxCoarserError = 0.0f;
            float minFinerError = src.child_count > 0 ? std::numeric_limits<float>::max() : 0.0f;

            for (uint32_t i = 0; i < src.child_count; ++i)
            {
                const uint32_t childIndex = src.child_offset + i;
                const uint32_t childHeight = FinalizeBvhNode(
                    childIndex,
                    geometry,
                    clodNodes,
                    groupFirstCluster,
                    groupClusterCount,
                    result);

                maxChildHeight = std::max(maxChildHeight, childHeight);

                const ClusterBvhNodeGPU &child = result.nodes[childIndex];
                maxCoarserError = std::max(maxCoarserError, child.maxCoarserError);
                minFinerError = std::min(minFinerError, child.minFinerError);
            }

            const meshopt_Bounds merged = meshopt_computeSphereBounds(
                &result.nodes[src.child_offset].bounds[0],
                src.child_count,
                sizeof(ClusterBvhNodeGPU),
                &result.nodes[src.child_offset].bounds[3],
                sizeof(ClusterBvhNodeGPU));

            const float cx = merged.center[0];
            const float cy = merged.center[1];
            const float cz = merged.center[2];
            float r = std::max(merged.radius, 0.0f);

            for (uint32_t i = 0; i < src.child_count; ++i)
            {
                const ClusterBvhNodeGPU &child = result.nodes[src.child_offset + i];
                r = ExpandSphereRadius(cx, cy, cz, r, child.bounds, child.bounds[3]);
            }

            if (src.child_count > 0 || r > 0.0f)
                r = ApplyBoundsMargin(r);

            ClusterBvhNodeGPU &dst = result.nodes[nodeIndex];
            dst.bounds[0] = cx;
            dst.bounds[1] = cy;
            dst.bounds[2] = cz;
            dst.bounds[3] = r;
            dst.maxCoarserError = maxCoarserError;
            dst.minFinerError = minFinerError;
            dst.childOffset = src.child_offset;
            dst.childCount = src.child_count;

            return 1u + maxChildHeight;
        }

        uint32_t Quantize21Unorm(float value, float minVal, float maxVal)
        {
            constexpr uint32_t kMax21 = (1u << 21) - 1u;
            const float extent = maxVal - minVal;
            const float rawT = (extent > 1e-12f) ? ((value - minVal) / extent) : 0.0f;
            const float t = std::isfinite(rawT) ? std::clamp(rawT, 0.0f, 1.0f) : 0.0f;
            const long rounded = std::lround(t * static_cast<float>(kMax21));

            return static_cast<uint32_t>(std::clamp<long>(rounded, 0L, static_cast<long>(kMax21)));
        }

        uint32_t PackOctSnorm16(float x, float y, float z)
        {
            const float len = std::sqrt(x * x + y * y + z * z);
            float nx = 0.0f;
            float ny = 0.0f;
            float nz = 1.0f;

            if (std::isfinite(len) && len > 1e-12f)
            {
                nx = x / len;
                ny = y / len;
                nz = z / len;
            }

            const float invL1 = 1.0f / (std::abs(nx) + std::abs(ny) + std::abs(nz));
            float ox = nx * invL1;
            float oy = ny * invL1;

            if (nz < 0.0f)
            {
                const float rx = (1.0f - std::abs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
                const float ry = (1.0f - std::abs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
                ox = rx;
                oy = ry;
            }

            const int16_t ix = static_cast<int16_t>(std::clamp<long>(std::lround(ox * 32767.0f), -32767L, 32767L));
            const int16_t iy = static_cast<int16_t>(std::clamp<long>(std::lround(oy * 32767.0f), -32767L, 32767L));

            return static_cast<uint32_t>(static_cast<uint16_t>(ix)) |
                   (static_cast<uint32_t>(static_cast<uint16_t>(iy)) << 16u);
        }
    } // namespace

    ClusterPositionGPU PackClusterPosition(const float pos[3],
                                           float tangentW,
                                           const float aabbMin[3],
                                           const float aabbMax[3])
    {
        const uint32_t qx = Quantize21Unorm(pos[0], aabbMin[0], aabbMax[0]);
        const uint32_t qy = Quantize21Unorm(pos[1], aabbMin[1], aabbMax[1]);
        const uint32_t qz = Quantize21Unorm(pos[2], aabbMin[2], aabbMax[2]);
        const uint32_t tangentSign = tangentW < 0.0f ? 1u : 0u;

        ClusterPositionGPU out{};
        out.w0 = qx | ((qy & 0x7FFu) << 21u);
        out.w1 = (qy >> 11u) | (qz << 10u) | (tangentSign << 31u);

        return out;
    }

    ClusterAttributeGPU PackClusterAttribute(const Vertex &v)
    {
        ClusterAttributeGPU out{};
        out.octNormal = PackOctSnorm16(v.normals[0], v.normals[1], v.normals[2]);
        out.octTangent = PackOctSnorm16(v.tangent[0], v.tangent[1], v.tangent[2]);
        out.uv[0] = v.uv[0];
        out.uv[1] = v.uv[1];

        uint32_t colorRgba8 = 0u;

        for (int c = 0; c < 4; ++c)
        {
            const float clamped = std::isfinite(v.color[c]) ? std::clamp(v.color[c], 0.0f, 1.0f) : 0.0f;
            const uint8_t byteVal = static_cast<uint8_t>(std::clamp<long>(std::lround(clamped * 255.0f), 0L, 255L));
            colorRgba8 |= static_cast<uint32_t>(byteVal) << (c * 8);
        }

        out.colorRgba8 = colorRgba8;

        return out;
    }

    void PackClusterVertices(std::span<const Vertex> vertices,
                             const float aabbMin[3],
                             const float aabbMax[3],
                             std::vector<ClusterPositionGPU> &outPositions,
                             std::vector<ClusterAttributeGPU> &outAttributes)
    {
        outPositions.resize(vertices.size());
        outAttributes.resize(vertices.size());

        for (size_t i = 0; i < vertices.size(); ++i)
        {
            const Vertex &v = vertices[i];
            outPositions[i] = PackClusterPosition(v.position, v.tangent[3], aabbMin, aabbMax);
            outAttributes[i] = PackClusterAttribute(v);
        }
    }

    bool ValidateClusterGeometry(const ClusterGeometry &geometry, size_t vertexCount)
    {
        if (geometry.clusters.empty())
            return geometry.groups.empty() && geometry.indices.empty();
        if (geometry.groups.empty() || geometry.indices.size() > UINT32_MAX || geometry.groups.size() > INT32_MAX || geometry.clusters.size() > UINT32_MAX)
            return false;
        for (const ClusterGroup &group : geometry.groups)
            if (!std::isfinite(group.center[0]) || !std::isfinite(group.center[1]) ||
                !std::isfinite(group.center[2]) || !std::isfinite(group.radius) || group.radius < 0.f ||
                !std::isfinite(group.error) || group.error < 0.f)
                return false;
        for (const GeometryCluster &cluster : geometry.clusters)
        {
            if (!std::isfinite(cluster.center[0]) || !std::isfinite(cluster.center[1]) ||
                !std::isfinite(cluster.center[2]) || !std::isfinite(cluster.radius) || cluster.radius < 0.f ||
                cluster.group >= geometry.groups.size() || cluster.refinedGroup < -1 ||
                (cluster.refinedGroup >= 0 && static_cast<size_t>(cluster.refinedGroup) >= cluster.group) ||
                !cluster.indexCount || cluster.indexCount % 3 || cluster.indexCount > 128 * 3 ||
                cluster.indexOffset > geometry.indices.size() ||
                cluster.indexCount > geometry.indices.size() - cluster.indexOffset)
                return false;
        }
        return std::all_of(geometry.indices.begin(), geometry.indices.end(),
                           [vertexCount](uint32_t index)
                           { return index < vertexCount; });
    }

    ClusterGeometry BuildClusterGeometry(std::span<const Vertex> vertices, std::span<const uint32_t> indices)
    {
        ClusterGeometry result;
        if (vertices.empty() || indices.empty() || indices.size() % 3 ||
            indices.size() > UINT32_MAX || vertices.size() > UINT32_MAX)
            return result;
        for (uint32_t index : indices)
            if (index >= vertices.size())
                return result;
        std::vector<float> attributes(vertices.size() * 9);
        for (size_t i = 0; i < vertices.size(); ++i)
        {
            const Vertex &vertex = vertices[i];
            for (float position : vertex.position)
                if (!std::isfinite(position))
                    return {};
            std::copy_n(vertex.normals, 3, attributes.data() + i * 9);
            std::copy_n(vertex.uv, 2, attributes.data() + i * 9 + 3);
            std::copy_n(vertex.color, 4, attributes.data() + i * 9 + 5);
        }
        for (float attribute : attributes)
            if (!std::isfinite(attribute))
                return {};
        const float weights[] = {0.1f, 0.1f, 0.1f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f};
        clodConfig config = clodDefaultConfig(128);
        config.simplify_permissive = false;
        config.simplify_fallback_permissive = false;
        config.simplify_fallback_sloppy = false;
        clodMesh mesh{};
        mesh.indices = indices.data();
        mesh.index_count = indices.size();
        mesh.vertex_count = vertices.size();
        mesh.vertex_positions = vertices[0].position;
        mesh.vertex_positions_stride = sizeof(Vertex);
        mesh.vertex_attributes = attributes.data();
        mesh.vertex_attributes_stride = 9 * sizeof(float);
        mesh.attribute_weights = weights;
        mesh.attribute_count = 9;
        clodBuild(config, mesh, [&](clodGroup group, const clodCluster *clusters, size_t count)
                  {
            const uint32_t groupIndex = static_cast<uint32_t>(result.groups.size());
            result.groups.push_back({{group.simplified.center[0], group.simplified.center[1], group.simplified.center[2]},
                                     group.simplified.radius, group.simplified.error});
            for (size_t i = 0; i < count; ++i)
            {
                const clodCluster &source = clusters[i];
                GeometryCluster cluster{{source.bounds.center[0], source.bounds.center[1], source.bounds.center[2]},
                                        source.bounds.radius, static_cast<uint32_t>(result.indices.size()),
                                        static_cast<uint32_t>(source.index_count), groupIndex, source.refined};
                result.clusters.push_back(cluster);
                result.indices.insert(result.indices.end(), source.indices, source.indices + source.index_count);
            }
            return static_cast<int>(groupIndex); });
        return ValidateClusterGeometry(result, vertices.size()) ? std::move(result) : ClusterGeometry{};
    }

    ClusterBvhBuildResult BuildClusterBvh(const ClusterGeometry &geometry)
    {
        ClusterBvhBuildResult result;

        if (geometry.clusters.empty() || geometry.groups.empty())
            return result;

        const size_t groupCount = geometry.groups.size();
        const size_t clusterCount = geometry.clusters.size();

        std::vector<uint32_t> groupClusterCount(groupCount, 0);

        for (const GeometryCluster &cluster : geometry.clusters)
        {
            if (cluster.group >= groupCount)
                return {};

            if (cluster.refinedGroup >= 0 && static_cast<size_t>(cluster.refinedGroup) >= cluster.group)
                return {};

            groupClusterCount[cluster.group]++;
        }

        std::vector<uint32_t> groupFirstCluster(groupCount, 0);
        uint32_t runningOffset = 0;

        for (size_t g = 0; g < groupCount; ++g)
        {
            groupFirstCluster[g] = runningOffset;
            runningOffset += groupClusterCount[g];
        }

        result.clusterOrder.resize(clusterCount);
        std::vector<uint32_t> writeOffset = groupFirstCluster;

        for (size_t ci = 0; ci < clusterCount; ++ci)
        {
            const uint32_t g = geometry.clusters[ci].group;
            result.clusterOrder[writeOffset[g]++] = static_cast<uint32_t>(ci);
        }

        std::vector<uint32_t> rawDepth(groupCount, 0);
        uint32_t maxRawDepth = 0;

        for (size_t g = 0; g < groupCount; ++g)
        {
            const uint32_t first = groupFirstCluster[g];
            const uint32_t count = groupClusterCount[g];

            for (uint32_t k = 0; k < count; ++k)
            {
                const int32_t refined = geometry.clusters[result.clusterOrder[first + k]].refinedGroup;

                if (refined >= 0)
                    rawDepth[g] = std::max(rawDepth[g], rawDepth[refined] + 1u);
            }

            maxRawDepth = std::max(maxRawDepth, rawDepth[g]);
        }

        std::vector<int> depthMap(static_cast<size_t>(maxRawDepth) + 1, -1);

        for (uint32_t d : rawDepth)
            depthMap[d] = 0;

        uint32_t compactedLevelCount = 0;

        for (int &mapped : depthMap)
        {
            if (mapped == 0)
                mapped = static_cast<int>(compactedLevelCount++);
        }

        std::vector<clodGroup> clodGroups(groupCount);

        for (size_t g = 0; g < groupCount; ++g)
        {
            const ClusterGroup &src = geometry.groups[g];
            clodGroup &dst = clodGroups[g];
            dst.depth = depthMap[rawDepth[g]];
            dst.simplified.center[0] = src.center[0];
            dst.simplified.center[1] = src.center[1];
            dst.simplified.center[2] = src.center[2];
            dst.simplified.radius = src.radius;
            dst.simplified.error = src.error;
        }

        const size_t bound = clodBuildHierarchyBound(groupCount, kClusterBvhNodeWidth, compactedLevelCount);
        std::vector<clodNode> clodNodes(bound);
        const size_t nodeCount = clodBuildHierarchy(
            clodNodes.data(),
            clodGroups.data(),
            groupCount,
            kClusterBvhNodeWidth,
            compactedLevelCount);

        result.nodes.resize(nodeCount);
        result.rootCount = compactedLevelCount;

        for (uint32_t root = 0; root < compactedLevelCount; ++root)
        {
            const uint32_t height = FinalizeBvhNode(
                root,
                geometry,
                clodNodes,
                groupFirstCluster,
                groupClusterCount,
                result);
            result.maxDepth = std::max(result.maxDepth, height);
        }

        return result;
    }

    namespace
    {
        void DeduplicatePageEdges(std::vector<uint32_t> &edges)
        {
            std::sort(edges.begin(), edges.end());
            edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
        }

        void BuildClusterPageEdges(const ClusterGeometry &geometry,
                                   const ClusterBvhBuildResult &bvh,
                                   ClusterPageLayout &layout)
        {
            for (size_t orderIdx = 0; orderIdx < bvh.clusterOrder.size(); ++orderIdx)
            {
                const uint32_t ci = bvh.clusterOrder[orderIdx];
                const GeometryCluster &cluster = geometry.clusters[ci];
                if (cluster.refinedGroup < 0)
                    continue;

                const uint32_t myPageId = layout.clusterPage[orderIdx];
                for (uint32_t childPageId : layout.groupPages[static_cast<size_t>(cluster.refinedGroup)])
                {
                    if (childPageId == kClusterPageInvalid || myPageId == childPageId)
                        continue;

                    layout.pages[myPageId].childPages.push_back(childPageId);
                    layout.pages[childPageId].parentPages.push_back(myPageId);
                }
            }

            for (PlannedClusterPage &page : layout.pages)
            {
                DeduplicatePageEdges(page.parentPages);
                DeduplicatePageEdges(page.childPages);
            }
        }

        void PropagatePinnedToParents(ClusterPageLayout &layout)
        {
            bool changed = true;

            while (changed)
            {
                changed = false;

                for (size_t p = 0; p < layout.pages.size(); ++p)
                {
                    if (!layout.pages[p].pinned)
                        continue;

                    for (uint32_t parentId : layout.pages[p].parentPages)
                    {
                        if (!layout.pages[parentId].pinned)
                        {
                            layout.pages[parentId].pinned = true;
                            changed = true;
                        }

                        const uint32_t mg = layout.pages[parentId].multiPageGroup;
                        if (mg == kClusterPageInvalid)
                            continue;

                        for (uint32_t sib : layout.multiPageGroups[mg])
                        {
                            if (!layout.pages[sib].pinned)
                            {
                                layout.pages[sib].pinned = true;
                                changed = true;
                            }
                        }
                    }
                }
            }
        }
    } // namespace

    ClusterPageLayout BuildClusterPageLayout(const ClusterGeometry &geometry,
                                             const ClusterBvhBuildResult &bvh,
                                             bool requireContiguousSource)
    {
        ClusterPageLayout layout;

        if (geometry.clusters.empty() || geometry.groups.empty() || bvh.clusterOrder.empty())
            return layout;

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

        layout.groupPage.assign(groupCount, kClusterPageInvalid);
        layout.groupPages.resize(groupCount);
        layout.clusterPage.assign(bvh.clusterOrder.size(), kClusterPageInvalid);
        layout.clusterLocalOffset.assign(bvh.clusterOrder.size(), 0);

        bool hasOpenPage = false;
        uint32_t openPageEndIndexOffset = 0;

        auto openPage = [&](uint32_t firstOrder,
                            uint32_t startIdx,
                            bool pinned,
                            uint32_t depth,
                            bool contiguous)
        {
            PlannedClusterPage page{};
            page.firstClusterInOrder = firstOrder;
            page.sourceStartIndex = startIdx;
            page.pinned = pinned;
            page.groupDepth = depth;
            page.contiguousSource = contiguous;
            layout.pages.push_back(std::move(page));
            hasOpenPage = true;
            openPageEndIndexOffset = startIdx;
        };

        for (size_t g = 0; g < groupCount; ++g)
        {
            const uint32_t first = groupFirstInOrder[g];
            const uint32_t count = groupClusterCount[g];

            if (count == 0)
                continue;

            const bool isRootGroup =
                (rawDepth[g] == maxRawDepth) ||
                (geometry.groups[g].error == FLT_MAX) ||
                (isRefinedChild[g] == 0);

            uint32_t groupIndexCount = 0;
            const uint32_t groupStart = geometry.clusters[bvh.clusterOrder[first]].indexOffset;
            uint32_t expectedOffset = groupStart;
            bool groupContiguous = true;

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
                const bool canExtend =
                    hasOpenPage &&
                    layout.pages.back().pinned == isRootGroup &&
                    (!requireContiguousSource ||
                     (layout.pages.back().contiguousSource == groupContiguous &&
                      (!groupContiguous || openPageEndIndexOffset == groupStart))) &&
                    layout.pages.back().rawIndexCount + groupIndexCount <= kClusterPageIndices;

                if (!canExtend)
                {
                    openPage(first, groupStart, isRootGroup, rawDepth[g], groupContiguous);
                }
                else
                {
                    layout.pages.back().groupDepth = std::max(layout.pages.back().groupDepth, rawDepth[g]);
                    if (!groupContiguous || openPageEndIndexOffset != groupStart)
                        layout.pages.back().contiguousSource = false;
                }

                const uint32_t pageId = static_cast<uint32_t>(layout.pages.size() - 1);
                PlannedClusterPage &page = layout.pages.back();
                layout.groupPage[g] = pageId;
                layout.groupPages[g].push_back(pageId);

                for (uint32_t k = 0; k < count; ++k)
                {
                    const uint32_t orderIdx = first + k;
                    const GeometryCluster &cluster = geometry.clusters[bvh.clusterOrder[orderIdx]];
                    layout.clusterPage[orderIdx] = pageId;
                    layout.clusterLocalOffset[orderIdx] = page.rawIndexCount;
                    page.clusterCount++;
                    page.rawIndexCount += cluster.indexCount;
                }

                openPageEndIndexOffset = groupStart + groupIndexCount;
            }
            else
            {
                hasOpenPage = false;

                for (uint32_t k = 0; k < count; ++k)
                {
                    const uint32_t orderIdx = first + k;
                    const GeometryCluster &cluster = geometry.clusters[bvh.clusterOrder[orderIdx]];
                    const bool canExtend =
                        hasOpenPage &&
                        layout.pages.back().pinned == isRootGroup &&
                        (!requireContiguousSource || openPageEndIndexOffset == cluster.indexOffset) &&
                        layout.pages.back().rawIndexCount + cluster.indexCount <= kClusterPageIndices;

                    if (!canExtend)
                    {
                        openPage(orderIdx, cluster.indexOffset, isRootGroup, rawDepth[g], true);
                    }
                    else if (openPageEndIndexOffset != cluster.indexOffset)
                    {
                        layout.pages.back().contiguousSource = false;
                    }

                    const uint32_t pageId = static_cast<uint32_t>(layout.pages.size() - 1);
                    PlannedClusterPage &page = layout.pages.back();

                    if (layout.groupPage[g] == kClusterPageInvalid)
                        layout.groupPage[g] = pageId;

                    if (layout.groupPages[g].empty() || layout.groupPages[g].back() != pageId)
                        layout.groupPages[g].push_back(pageId);

                    layout.clusterPage[orderIdx] = pageId;
                    layout.clusterLocalOffset[orderIdx] = page.rawIndexCount;
                    page.clusterCount++;
                    page.rawIndexCount += cluster.indexCount;
                    openPageEndIndexOffset = cluster.indexOffset + cluster.indexCount;
                }

                hasOpenPage = false;

                if (layout.groupPages[g].size() > 1)
                {
                    DeduplicatePageEdges(layout.groupPages[g]);
                    const uint32_t mgIdx = static_cast<uint32_t>(layout.multiPageGroups.size());
                    layout.multiPageGroups.push_back(layout.groupPages[g]);

                    for (uint32_t pid : layout.groupPages[g])
                        layout.pages[pid].multiPageGroup = mgIdx;
                }
            }
        }

        BuildClusterPageEdges(geometry, bvh, layout);
        PropagatePinnedToParents(layout);

        return layout;
    }

    uint64_t HashClusterIndices(std::span<const uint32_t> indices, uint64_t seed)
    {
        constexpr uint64_t kFnv1aPrime = 1099511628211ull;
        uint64_t hash = seed;

        for (uint32_t idx : indices)
        {
            hash ^= static_cast<uint64_t>(idx);
            hash *= kFnv1aPrime;
        }

        return hash;
    }

    void EncodeClusterPageIndices(std::span<const uint32_t> indices,
                                  std::vector<uint8_t> &outPayload,
                                  uint32_t &outBaseVertexIndex,
                                  bool &outCompressed)
    {
        outPayload.clear();
        outBaseVertexIndex = 0u;
        outCompressed = false;

        if (indices.empty())
            return;

        const uint64_t rawBytes = static_cast<uint64_t>(indices.size()) * sizeof(uint32_t);
        uint32_t minIdx = UINT32_MAX;
        uint32_t maxIdx = 0u;

        for (uint32_t idx : indices)
        {
            minIdx = std::min(minIdx, idx);
            maxIdx = std::max(maxIdx, idx);
        }

        std::vector<uint32_t> rebased(indices.size());
        for (size_t i = 0; i < indices.size(); ++i)
            rebased[i] = indices[i] - minIdx;

        const uint64_t vertexSpan = static_cast<uint64_t>(maxIdx) - static_cast<uint64_t>(minIdx) + 1ull;
        const size_t clampedVertexCount = static_cast<size_t>(std::min<uint64_t>(vertexSpan, SIZE_MAX));
        const size_t bound = meshopt_encodeIndexSequenceBound(rebased.size(), clampedVertexCount);

        outPayload.resize(bound);
        const size_t encodedSize = meshopt_encodeIndexSequence(
            outPayload.data(),
            bound,
            rebased.data(),
            rebased.size());

        if (encodedSize > 0 && encodedSize < rawBytes)
        {
            outPayload.resize(encodedSize);
            outBaseVertexIndex = minIdx;
            outCompressed = true;
            return;
        }

        outPayload.resize(static_cast<size_t>(rawBytes));
        std::memcpy(outPayload.data(), indices.data(), static_cast<size_t>(rawBytes));
        outBaseVertexIndex = 0u;
        outCompressed = false;
    }
} // namespace pe
