#pragma once

#include "Animation/SkinnedBounds.h"

namespace pe
{
    class Descriptor;
    class Entity;
    class Image;
    class Material;
    class MaterialInstance;
    class Sampler;

    // Stable node identity — heap allocated, never moves while alive.
    // Scene-wide rebuilds retire old ids so stale editor pointers can fail
    // liveness checks without dereferencing freed memory.
    // On swap-and-pop deletion, only NodeId::index is updated.
    struct NodeId
    {
        Entity *entity = nullptr;
        uint32_t index;
        uint32_t revision = 0;
    };

    // Component presence flags — editor reads these to know which panels to show
    enum ComponentFlags : uint32_t
    {
        Component_None = 0,
        Component_Mesh = 1 << 0,
        Component_Light = 1 << 1,
        Component_Physics = 1 << 2,
        Component_Camera = 1 << 3,
        Component_Script = 1 << 4,
        Component_Audio = 1 << 5,
        Component_GpuPending = 1 << 6, // Node geometry not yet uploaded to GPU
        Component_Skybox = 1 << 8,
        Component_RuntimeUi = 1 << 9,
        Component_Physics2D = 1 << 10,
        Component_Prefab = 1 << 11,
        Component_Sprite = 1 << 12,
        // 1 << 13 retired (was Component_PostProcessVolume; folded into Component_TriggerZone)
        Component_SceneSettings = 1 << 14, // Singleton anchor node; its inspector edits SceneSettings
        Component_TriggerZone = 1 << 15,   // Bounded box: script on_enter/on_exit + post-process + audio sections
        Component_VoxelWorld = 1 << 16,    // Singleton voxel-world authoring node; VoxelSystem reconciles it
        Component_Terrain = 1 << 17,       // Singleton heightfield-terrain authoring node; TerrainSystem reconciles it
    };

    // Lightweight mesh descriptor — references into Scene's data stores
    struct Mesh
    {
        uint32_t vertexOffset = 0;
        uint32_t vertexCount = 0;
        uint32_t indexOffset = 0;
        uint32_t indexCount = 0;
        uint32_t positionsOffset = 0;

        size_t aabbVertexOffset = 0;
        uint32_t aabbColor = 0;
        AABB boundingBox;

        RenderType renderType;

        // First-class material reference
        Material *material = nullptr;
        MaterialInstance *materialInstance = nullptr;

        bool skinned = false;
        bool live = true;
        uint32_t refCount = 0; // nodes referencing this mesh; kept by Set/Add/RemoveMeshRef and DeleteNode

        // Discrete LODs: index ranges into the shared index buffer (all share this mesh's vertexOffset,
        // since meshopt produces a subset of the same vertices). lods[0] = full detail; lodCount==1 means
        // no simplified levels. Built at load in AddModelGeometry via meshopt_simplify. The GPU cull shader
        // picks a level by camera distance and overrides the draw's firstIndex/indexCount.
        static constexpr uint32_t kMaxLods = 4;
        uint32_t lodIndexOffset[kMaxLods] = {0, 0, 0, 0};
        uint32_t lodIndexCount[kMaxLods] = {0, 0, 0, 0};
        float lodError[kMaxLods] = {1.0f, 1.0f, 1.0f, 1.0f}; // relative to the mesh extent; 1 = never measured
        uint32_t lodCount = 1;
        uint32_t clusterOffset = 0;
        uint32_t clusterCount = 0;
        uint32_t clusterBvhRootOffset = 0;
        uint32_t clusterBvhRootCount = 0;
        uint32_t clusterVertexOffset = 0xFFFFFFFFu;
        uint32_t clusterGroupCount = 0;
        uint32_t clusterBvhNodeCount = 0;
        // Per-mesh LOD controls (authored in the Mesh Component panel; gated by the global Scene Settings
        // Mesh LOD master switch). lodEnabled=false makes this mesh always full detail. lodShift is added to
        // the distance-picked level (0 = automatic, 1+ forces that many levels coarser, clamped to lodCount-1).
        // lodBias multiplies the camera distance for this mesh (>1 = drop detail sooner, <1 = keep longer).
        bool lodEnabled = true;
        uint32_t lodShift = 0;
        float lodBias = 1.0f;
    };

    // Utility: bit mask for texture slots
    inline constexpr uint32_t TextureBit(TextureType type)
    {
        return 1u << static_cast<uint32_t>(type);
    }

    // GPU-side data uploaded per node (world + previous world matrices only;
    // material data lives in the material table StructuredBuffer).
    struct NodeGpuData
    {
        mat4 worldMatrix = mat4(1.f);
        mat4 previousWorldMatrix = mat4(1.f);
        // Per-instance render-visible flag (read by CullingCS at byte offset 128) — clearing it
        // culls the node's draws without a RebuildRasterInstances / TLAS rebuild. Padded to 16B so
        // the skinned-joint tail (uploaded at dataOffset + sizeof(NodeGpuData)) stays 16-byte
        // aligned; shaders read joints at MESH_DATA_SIZE = sizeof(NodeGpuData) = 144 (keep in sync).
        uint32_t renderVisible = 1u;
        uint32_t skinBoundsOffset = 0u; // optional world AABB after the joint tail; 0 for static nodes
        // Joints in the tail's current pose; the previous frame's pose follows it (skinned motion vectors).
        uint32_t jointCount = 0u;
        float clusterDisplacementPad = 0.f; // Max world radius over this node's cluster draws, excluding wind.
    };
    static_assert(offsetof(NodeGpuData, clusterDisplacementPad) == 140);
    static_assert(sizeof(NodeGpuData) == 144, "NodeGpuData layout must match shader storage offsets");

    struct NodeRuntime
    {
        size_t dataOffset = static_cast<size_t>(-1);
        std::vector<uint32_t> meshRefIndirect; // parallel to meshRefs
        std::vector<int> rtInstanceIndices;    // parallel to meshRefs
        AABB worldAABB;
        NodeGpuData gpuData;
        bool worldMatrixInitialized = false;
        bool dirty = false;
        bool gpuPending = false;
        bool hasUniformData = false; // cached: node has at least one drawable mesh
        uint8_t dirtyUniforms = 0;   // bitmask per frame slot (max 8); replaces vector<bool>
        // gpuData.renderVisible = !hidden && !viewCulled: a script's choice and the off-screen animation cull.
        bool hidden = false;
        bool viewCulled = false;
        bool cutawaySubject = false;
        bool publishedCutawaySubject = false; // has a raster slot with the subject bit, even while hidden

        std::vector<mat4> jointMatrices;
        // The pose the previous rendered frame showed, and the pose last uploaded (rolled into it on
        // the node's first upload of a frame), so a skinned mesh's motion vectors follow its bones.
        std::vector<mat4> prevJointMatrices;
        std::vector<mat4> shownJointMatrices;
        uint32_t jointRollFrame = UINT32_MAX;
        vec4 skinBoundsGpu[2]{};
    };

    // Image view indices and material GPU index (per mesh)
    struct MeshRuntime
    {
        uint32_t imageViewIndices[5] = {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};
        uint32_t materialGpuIndex = 0xFFFFFFFF;
        Descriptor *materialSet = nullptr; // web profile: bind group of the five textures above (spec decision 9)
        SkinnedBounds skinBounds;
    };
    // Transform an AABB by a matrix (8-corner method)
    inline AABB TransformAabb(const AABB &local, const mat4 &m)
    {
        const vec3 &mn = local.min;
        const vec3 &mx = local.max;

        const vec3 corners[8] = {
            {mn.x, mn.y, mn.z},
            {mx.x, mn.y, mn.z},
            {mx.x, mx.y, mn.z},
            {mn.x, mx.y, mn.z},
            {mn.x, mn.y, mx.z},
            {mx.x, mn.y, mx.z},
            {mx.x, mx.y, mx.z},
            {mn.x, mx.y, mx.z},
        };

        vec3 outMin(std::numeric_limits<float>::max());
        vec3 outMax(-std::numeric_limits<float>::max());

        for (const vec3 &c : corners)
        {
            vec4 t = m * vec4(c, 1.f);
            vec3 p(t.x, t.y, t.z);
            outMin = min(outMin, p);
            outMax = max(outMax, p);
        }

        return AABB{outMin, outMax};
    }
} // namespace pe
