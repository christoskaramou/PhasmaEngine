#pragma once

#include "Base/Math.h"
#include <cstdint>
#include <span>
#include <vector>

namespace pe
{
    constexpr uint32_t kInstanceBvhLeafBit = 0x80000000u;
    constexpr uint32_t kInstanceBvhNodeWidth = 8u;
    constexpr uint32_t kInstanceBvhMaxLeafInstances = 16u;

    struct InstanceBvhNodeGPU
    {
        float aabbMin[3];
        uint32_t childOffset; // internal: first child node index; leaf: first index into InstanceBvhOrder
        float aabbMax[3];
        uint32_t childCount; // internal: 1..8 (bit 31 == 0); leaf: instanceCount | kInstanceBvhLeafBit
    };
    static_assert(sizeof(InstanceBvhNodeGPU) == 32);

    struct InstanceBvhInput
    {
        uint32_t instanceSlot = 0; // indirect slot index [0..m_meshCount)
        vec3 aabbMin{0.0f};
        vec3 aabbMax{0.0f};
    };

    class InstanceBvh
    {
    public:
        void Clear();
        void Build(std::span<const InstanceBvhInput> instances);

        // Fast O(depth) incremental refit when an instance moves without rebuilding the whole tree.
        // Returns true if any node bounds changed (marks dirty range retrievable via ConsumeDirtyNodes).
        bool RefitInstance(uint32_t instanceSlot, const vec3 &worldMin, const vec3 &worldMax);

        bool IsEmpty() const { return m_nodes.empty(); }
        uint32_t GetNodeCount() const { return static_cast<uint32_t>(m_nodes.size()); }
        uint32_t GetInstanceCount() const { return static_cast<uint32_t>(m_instanceOrder.size()); }
        const std::vector<InstanceBvhNodeGPU> &GetNodes() const { return m_nodes; }
        const std::vector<uint32_t> &GetInstanceOrder() const { return m_instanceOrder; }
        bool ConsumeDirtyNodes(uint32_t &outMinNode, uint32_t &outMaxNode);

    private:
        std::vector<InstanceBvhNodeGPU> m_nodes; // node 0 is root
        std::vector<uint32_t> m_instanceOrder;   // leaf ranges index into this array -> indirect slot
        std::vector<uint32_t> m_nodeParent;      // parent node index per node (UINT32_MAX for root)
        std::vector<uint32_t> m_slotToLeafNode;  // indexed by instanceSlot -> leaf node index (UINT32_MAX if absent)
        std::vector<vec3> m_slotMin;             // current world AABB per instanceSlot
        std::vector<vec3> m_slotMax;
        uint32_t m_dirtyMin = UINT32_MAX;
        uint32_t m_dirtyMax = 0u;
    };
} // namespace pe
