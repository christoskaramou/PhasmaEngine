#include "Scene/InstanceBvh.h"
#include <algorithm>
#include <array>
#include <limits>

namespace pe
{
    namespace
    {
        constexpr uint32_t kNumSahBins = 8u;
        constexpr uint32_t kMaxSahDepth = 48u;

        struct BuildItem
        {
            vec3 aabbMin;
            vec3 aabbMax;
            vec3 centroid;
            uint32_t slot;
        };

        struct BinaryNode
        {
            vec3 aabbMin;
            vec3 aabbMax;
            uint32_t left = 0u;
            uint32_t right = 0u;
            bool isLeaf = false;
        };

        struct BuildTask
        {
            uint32_t nodeIdx;
            uint32_t begin;
            uint32_t end;
            uint32_t depth;
        };

        struct SahBin
        {
            vec3 aabbMin{std::numeric_limits<float>::max()};
            vec3 aabbMax{-std::numeric_limits<float>::max()};
            uint32_t count = 0u;
        };

        float HalfArea(const vec3 &mn, const vec3 &mx)
        {
            const vec3 e = glm::max(mx - mn, vec3(0.0f));
            return e.x * e.y + e.y * e.z + e.z * e.x;
        }

        void WriteNodeBounds(InstanceBvhNodeGPU &node, const vec3 &mn, const vec3 &mx)
        {
            node.aabbMin[0] = mn.x;
            node.aabbMin[1] = mn.y;
            node.aabbMin[2] = mn.z;
            node.aabbMax[0] = mx.x;
            node.aabbMax[1] = mx.y;
            node.aabbMax[2] = mx.z;
        }

        bool NodeBoundsEqual(const InstanceBvhNodeGPU &node, const vec3 &mn, const vec3 &mx)
        {
            return node.aabbMin[0] == mn.x &&
                   node.aabbMin[1] == mn.y &&
                   node.aabbMin[2] == mn.z &&
                   node.aabbMax[0] == mx.x &&
                   node.aabbMax[1] == mx.y &&
                   node.aabbMax[2] == mx.z;
        }

        int LongestAxis(const vec3 &extent)
        {
            int axis = 0;

            if (extent.y > extent.x)
                axis = 1;

            if (extent.z > extent[axis])
                axis = 2;

            return axis;
        }

        void ComputeRangeBounds(std::span<const BuildItem> items,
                                uint32_t begin,
                                uint32_t end,
                                vec3 &outMin,
                                vec3 &outMax,
                                vec3 &outCMin,
                                vec3 &outCMax)
        {
            outMin = vec3(std::numeric_limits<float>::max());
            outMax = vec3(-std::numeric_limits<float>::max());
            outCMin = vec3(std::numeric_limits<float>::max());
            outCMax = vec3(-std::numeric_limits<float>::max());

            for (uint32_t i = begin; i < end; ++i)
            {
                const BuildItem &item = items[i];
                outMin = glm::min(outMin, item.aabbMin);
                outMax = glm::max(outMax, item.aabbMax);
                outCMin = glm::min(outCMin, item.centroid);
                outCMax = glm::max(outCMax, item.centroid);
            }
        }

        void EvaluateAxisSahSplit(std::span<const SahBin, kNumSahBins> bins,
                                  int axis,
                                  float axisMin,
                                  float axisExtent,
                                  float &bestCost,
                                  int &bestAxis,
                                  float &bestSplitPos,
                                  bool &found)
        {
            std::array<vec3, kNumSahBins - 1> rightMin{};
            std::array<vec3, kNumSahBins - 1> rightMax{};
            std::array<uint32_t, kNumSahBins - 1> rightCount{};

            vec3 curMin(std::numeric_limits<float>::max());
            vec3 curMax(-std::numeric_limits<float>::max());
            uint32_t curCount = 0u;

            for (int i = static_cast<int>(kNumSahBins) - 1; i > 0; --i)
            {
                const SahBin &bin = bins[i];

                if (bin.count > 0u)
                {
                    curMin = glm::min(curMin, bin.aabbMin);
                    curMax = glm::max(curMax, bin.aabbMax);
                    curCount += bin.count;
                }

                rightMin[i - 1] = curMin;
                rightMax[i - 1] = curMax;
                rightCount[i - 1] = curCount;
            }

            curMin = vec3(std::numeric_limits<float>::max());
            curMax = vec3(-std::numeric_limits<float>::max());
            curCount = 0u;

            const float binWidth = axisExtent / static_cast<float>(kNumSahBins);

            for (uint32_t i = 0u; i < kNumSahBins - 1u; ++i)
            {
                const SahBin &bin = bins[i];

                if (bin.count > 0u)
                {
                    curMin = glm::min(curMin, bin.aabbMin);
                    curMax = glm::max(curMax, bin.aabbMax);
                    curCount += bin.count;
                }

                if (curCount == 0u || rightCount[i] == 0u)
                    continue;

                const float cost =
                    HalfArea(curMin, curMax) * static_cast<float>(curCount) +
                    HalfArea(rightMin[i], rightMax[i]) * static_cast<float>(rightCount[i]);

                if (cost < bestCost)
                {
                    bestCost = cost;
                    bestAxis = axis;
                    bestSplitPos = axisMin + binWidth * static_cast<float>(i + 1u);
                    found = true;
                }
            }
        }

        bool FindBestSahSplit(std::span<const BuildItem> items,
                              uint32_t begin,
                              uint32_t end,
                              const vec3 &cMin,
                              const vec3 &cMax,
                              int &outAxis,
                              float &outSplitPos)
        {
            const vec3 extent = cMax - cMin;
            std::array<std::array<SahBin, kNumSahBins>, 3> axisBins{};
            std::array<bool, 3> axisValid{
                extent.x > 1e-6f,
                extent.y > 1e-6f,
                extent.z > 1e-6f,
            };

            if (!axisValid[0] && !axisValid[1] && !axisValid[2])
                return false;

            const vec3 scale(
                axisValid[0] ? static_cast<float>(kNumSahBins) / extent.x : 0.0f,
                axisValid[1] ? static_cast<float>(kNumSahBins) / extent.y : 0.0f,
                axisValid[2] ? static_cast<float>(kNumSahBins) / extent.z : 0.0f);

            for (uint32_t i = begin; i < end; ++i)
            {
                const BuildItem &item = items[i];

                for (int a = 0; a < 3; ++a)
                {
                    if (!axisValid[a])
                        continue;

                    int binIdx = static_cast<int>((item.centroid[a] - cMin[a]) * scale[a]);
                    binIdx = std::clamp(binIdx, 0, static_cast<int>(kNumSahBins) - 1);

                    SahBin &bin = axisBins[a][binIdx];
                    bin.aabbMin = glm::min(bin.aabbMin, item.aabbMin);
                    bin.aabbMax = glm::max(bin.aabbMax, item.aabbMax);
                    bin.count += 1u;
                }
            }

            float bestCost = std::numeric_limits<float>::max();
            bool found = false;

            for (int a = 0; a < 3; ++a)
            {
                if (axisValid[a])
                    EvaluateAxisSahSplit(axisBins[a], a, cMin[a], extent[a], bestCost, outAxis, outSplitPos, found);
            }

            return found;
        }

        uint32_t PartitionRange(std::vector<BuildItem> &items,
                                uint32_t begin,
                                uint32_t end,
                                const vec3 &cMin,
                                const vec3 &cMax,
                                uint32_t depth)
        {
            const uint32_t count = end - begin;
            uint32_t mid = begin + count / 2u;

            if (depth < kMaxSahDepth)
            {
                int splitAxis = 0;
                float splitPos = 0.0f;

                if (FindBestSahSplit(items, begin, end, cMin, cMax, splitAxis, splitPos))
                {
                    auto it = std::partition(
                        items.begin() + begin,
                        items.begin() + end,
                        [splitAxis, splitPos](const BuildItem &item)
                        {
                            return item.centroid[splitAxis] < splitPos;
                        });

                    mid = static_cast<uint32_t>(it - items.begin());

                    if (mid > begin && mid < end)
                        return mid;

                    mid = begin + count / 2u;
                }
            }

            const vec3 extent = cMax - cMin;
            const int axis = LongestAxis(extent);

            if (extent[axis] > 1e-6f)
            {
                std::nth_element(
                    items.begin() + begin,
                    items.begin() + mid,
                    items.begin() + end,
                    [axis](const BuildItem &a, const BuildItem &b)
                    {
                        return a.centroid[axis] < b.centroid[axis];
                    });
            }

            return mid;
        }

        void BuildBinaryBvh(std::vector<BuildItem> &items, std::vector<BinaryNode> &outNodes)
        {
            const uint32_t itemCount = static_cast<uint32_t>(items.size());
            outNodes.clear();
            outNodes.reserve(std::max(1u, itemCount / 4u + 16u));
            outNodes.push_back(BinaryNode{});

            std::vector<BuildTask> stack;
            stack.reserve(128u);
            stack.push_back(BuildTask{0u, 0u, itemCount, 0u});

            while (!stack.empty())
            {
                const BuildTask task = stack.back();
                stack.pop_back();

                vec3 nodeMin;
                vec3 nodeMax;
                vec3 cMin;
                vec3 cMax;
                ComputeRangeBounds(items, task.begin, task.end, nodeMin, nodeMax, cMin, cMax);

                const uint32_t count = task.end - task.begin;
                outNodes[task.nodeIdx].aabbMin = nodeMin;
                outNodes[task.nodeIdx].aabbMax = nodeMax;

                if (count <= kInstanceBvhMaxLeafInstances)
                {
                    outNodes[task.nodeIdx].left = task.begin;
                    outNodes[task.nodeIdx].right = count;
                    outNodes[task.nodeIdx].isLeaf = true;
                    continue;
                }

                const uint32_t mid = PartitionRange(items, task.begin, task.end, cMin, cMax, task.depth);
                const uint32_t leftIdx = static_cast<uint32_t>(outNodes.size());
                const uint32_t rightIdx = leftIdx + 1u;

                outNodes[task.nodeIdx].left = leftIdx;
                outNodes[task.nodeIdx].right = rightIdx;
                outNodes[task.nodeIdx].isLeaf = false;

                outNodes.push_back(BinaryNode{});
                outNodes.push_back(BinaryNode{});

                stack.push_back(BuildTask{rightIdx, mid, task.end, task.depth + 1u});
                stack.push_back(BuildTask{leftIdx, task.begin, mid, task.depth + 1u});
            }
        }

        uint32_t CollectWideChildren(std::span<const BinaryNode> binNodes,
                                     uint32_t binIdx,
                                     std::array<uint32_t, kInstanceBvhNodeWidth> &outChildren)
        {
            outChildren[0] = binNodes[binIdx].left;
            outChildren[1] = binNodes[binIdx].right;
            uint32_t childCount = 2u;

            while (childCount < kInstanceBvhNodeWidth)
            {
                uint32_t bestPos = UINT32_MAX;
                float bestArea = -1.0f;

                for (uint32_t i = 0u; i < childCount; ++i)
                {
                    const BinaryNode &child = binNodes[outChildren[i]];

                    if (child.isLeaf)
                        continue;

                    const float area = HalfArea(child.aabbMin, child.aabbMax);

                    if (area > bestArea)
                    {
                        bestArea = area;
                        bestPos = i;
                    }
                }

                if (bestPos == UINT32_MAX)
                    break;

                const BinaryNode &expand = binNodes[outChildren[bestPos]];
                outChildren[bestPos] = expand.left;
                outChildren[childCount] = expand.right;
                childCount += 1u;
            }

            return childCount;
        }

        void CollapseToWide8(std::span<const BinaryNode> binNodes,
                             std::span<const BuildItem> items,
                             std::vector<InstanceBvhNodeGPU> &outNodes,
                             std::vector<uint32_t> &outNodeParent,
                             std::vector<uint32_t> &outInstanceOrder,
                             std::vector<uint32_t> &outSlotToLeafNode)
        {
            outNodes.reserve(binNodes.size());
            outNodeParent.reserve(binNodes.size());
            outInstanceOrder.reserve(items.size());

            outNodes.push_back(InstanceBvhNodeGPU{});
            outNodeParent.push_back(UINT32_MAX);

            struct CollapseItem
            {
                uint32_t wideIdx;
                uint32_t binIdx;
            };

            std::vector<CollapseItem> bfs;
            bfs.reserve(binNodes.size());
            bfs.push_back(CollapseItem{0u, 0u});

            for (size_t head = 0u; head < bfs.size(); ++head)
            {
                const CollapseItem cur = bfs[head];
                const BinaryNode &bNode = binNodes[cur.binIdx];
                WriteNodeBounds(outNodes[cur.wideIdx], bNode.aabbMin, bNode.aabbMax);

                if (bNode.isLeaf)
                {
                    const uint32_t firstOrder = static_cast<uint32_t>(outInstanceOrder.size());
                    const uint32_t count = bNode.right;

                    outNodes[cur.wideIdx].childOffset = firstOrder;
                    outNodes[cur.wideIdx].childCount = count | kInstanceBvhLeafBit;

                    for (uint32_t i = 0u; i < count; ++i)
                    {
                        const uint32_t slot = items[bNode.left + i].slot;
                        outInstanceOrder.push_back(slot);
                        outSlotToLeafNode[slot] = cur.wideIdx;
                    }

                    continue;
                }

                std::array<uint32_t, kInstanceBvhNodeWidth> children{};
                const uint32_t childCount = CollectWideChildren(binNodes, cur.binIdx, children);
                const uint32_t firstChild = static_cast<uint32_t>(outNodes.size());

                outNodes[cur.wideIdx].childOffset = firstChild;
                outNodes[cur.wideIdx].childCount = childCount;

                outNodes.resize(firstChild + childCount);
                outNodeParent.resize(firstChild + childCount, cur.wideIdx);

                for (uint32_t i = 0u; i < childCount; ++i)
                    bfs.push_back(CollapseItem{firstChild + i, children[i]});
            }
        }
    } // namespace

    void InstanceBvh::Clear()
    {
        m_nodes.clear();
        m_instanceOrder.clear();
        m_nodeParent.clear();
        m_slotToLeafNode.clear();
        m_slotMin.clear();
        m_slotMax.clear();
        m_dirtyMin = UINT32_MAX;
        m_dirtyMax = 0u;
    }

    void InstanceBvh::Build(std::span<const InstanceBvhInput> instances)
    {
        Clear();

        if (instances.empty())
            return;

        uint32_t maxSlot = 0u;

        for (const InstanceBvhInput &inst : instances)
            maxSlot = std::max(maxSlot, inst.instanceSlot);

        const size_t slotTableSize = static_cast<size_t>(maxSlot) + 1u;
        m_slotToLeafNode.assign(slotTableSize, UINT32_MAX);
        m_slotMin.assign(slotTableSize, vec3(0.0f));
        m_slotMax.assign(slotTableSize, vec3(0.0f));

        std::vector<BuildItem> items(instances.size());

        for (size_t i = 0u; i < instances.size(); ++i)
        {
            const InstanceBvhInput &src = instances[i];
            const vec3 mn = glm::min(src.aabbMin, src.aabbMax);
            const vec3 mx = glm::max(src.aabbMin, src.aabbMax);

            m_slotMin[src.instanceSlot] = mn;
            m_slotMax[src.instanceSlot] = mx;

            items[i].aabbMin = mn;
            items[i].aabbMax = mx;
            items[i].centroid = (mn + mx) * 0.5f;
            items[i].slot = src.instanceSlot;
        }

        std::vector<BinaryNode> binNodes;
        BuildBinaryBvh(items, binNodes);
        CollapseToWide8(binNodes, items, m_nodes, m_nodeParent, m_instanceOrder, m_slotToLeafNode);
    }

    bool InstanceBvh::RefitInstance(uint32_t instanceSlot, const vec3 &worldMin, const vec3 &worldMax)
    {
        if (instanceSlot >= m_slotToLeafNode.size())
            return false;

        const uint32_t leafIdx = m_slotToLeafNode[instanceSlot];

        if (leafIdx == UINT32_MAX || leafIdx >= m_nodes.size())
            return false;

        const vec3 mn = glm::min(worldMin, worldMax);
        const vec3 mx = glm::max(worldMin, worldMax);

        if (m_slotMin[instanceSlot] == mn && m_slotMax[instanceSlot] == mx)
            return false;

        m_slotMin[instanceSlot] = mn;
        m_slotMax[instanceSlot] = mx;

        InstanceBvhNodeGPU &leaf = m_nodes[leafIdx];
        const uint32_t leafCount = leaf.childCount & ~kInstanceBvhLeafBit;

        vec3 leafMin(std::numeric_limits<float>::max());
        vec3 leafMax(-std::numeric_limits<float>::max());

        for (uint32_t i = 0u; i < leafCount; ++i)
        {
            const uint32_t slot = m_instanceOrder[leaf.childOffset + i];
            leafMin = glm::min(leafMin, m_slotMin[slot]);
            leafMax = glm::max(leafMax, m_slotMax[slot]);
        }

        if (NodeBoundsEqual(leaf, leafMin, leafMax))
            return false;

        WriteNodeBounds(leaf, leafMin, leafMax);
        m_dirtyMin = std::min(m_dirtyMin, leafIdx);
        m_dirtyMax = std::max(m_dirtyMax, leafIdx);

        uint32_t parentIdx = m_nodeParent[leafIdx];

        while (parentIdx != UINT32_MAX)
        {
            InstanceBvhNodeGPU &parent = m_nodes[parentIdx];
            vec3 parentMin(std::numeric_limits<float>::max());
            vec3 parentMax(-std::numeric_limits<float>::max());

            for (uint32_t c = 0u; c < parent.childCount; ++c)
            {
                const InstanceBvhNodeGPU &child = m_nodes[parent.childOffset + c];
                parentMin = glm::min(parentMin, vec3(child.aabbMin[0], child.aabbMin[1], child.aabbMin[2]));
                parentMax = glm::max(parentMax, vec3(child.aabbMax[0], child.aabbMax[1], child.aabbMax[2]));
            }

            if (NodeBoundsEqual(parent, parentMin, parentMax))
                break;

            WriteNodeBounds(parent, parentMin, parentMax);
            m_dirtyMin = std::min(m_dirtyMin, parentIdx);
            m_dirtyMax = std::max(m_dirtyMax, parentIdx);

            parentIdx = m_nodeParent[parentIdx];
        }

        return true;
    }

    bool InstanceBvh::ConsumeDirtyNodes(uint32_t &outMinNode, uint32_t &outMaxNode)
    {
        if (m_dirtyMin > m_dirtyMax || m_nodes.empty())
            return false;

        outMinNode = m_dirtyMin;
        outMaxNode = m_dirtyMax;
        m_dirtyMin = UINT32_MAX;
        m_dirtyMax = 0u;
        return true;
    }
} // namespace pe
