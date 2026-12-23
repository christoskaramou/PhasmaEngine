#pragma once

namespace pe
{
    class Buffer;
    class CommandBuffer;
    class Scene;

    // Slots of the culling counter buffer, one per draw list. Must match the WaveAppend calls in CullingCS.hlsl and
    // the counters ClusterEmitCS.hlsl writes.
    enum DrawBucket : uint32_t
    {
        OpaqueBucket = 0,
        AlphaCutBucket = 1,
        AlphaBlendBucket = 2,
        TransmissionBucket = 3,
        OpaqueDoubleSidedBucket = 5,
        AlphaCutDoubleSidedBucket = 6,
        VoxelBucket = 7,
        TerrainBucket = 8,
        ClusterBucket = 10,
        ClusterDoubleSidedBucket = 11,

        // Three-word mesh-task dispatches for the two cluster buckets, in the same buffer.
        ClusterMeshTaskArgs = 12,
        ClusterDoubleSidedMeshTaskArgs = 15,
    };

    // The opaque lists that share one cull mode.
    struct SidedDrawLists
    {
        bool doubleSided;
        Buffer *opaque;
        Buffer *alphaCut;
        Buffer *clusters; // hardware-rasterized clusters, one draw each
        DrawBucket opaqueBucket;
        DrawBucket alphaCutBucket;
        DrawBucket clusterBucket;
        DrawBucket clusterMeshTaskArgs;
    };

    struct MeshDrawLists
    {
        Buffer *counters;
        Buffer *clusterSwQueue;
        std::array<SidedDrawLists, 2> sides;
    };

    // Which culling result to draw. Without occlusion culling the frustum list holds everything; with it, the meshes
    // are split into the ones visible last frame (CullPhase1Pass) and the ones that came into view (OcclusionCullingPass).
    enum class MeshDrawSet
    {
        Frustum,
        VisibleLastFrame,
        NewlyVisible,
    };

    MeshDrawLists GetMeshDrawLists(const Scene &scene, MeshDrawSet set);

    // Draws the unclustered opaque and alpha-cut meshes of one side with the bound pipeline and geometry.
    void DrawMeshLists(CommandBuffer *cmd, Scene &scene, const MeshDrawLists &lists, const SidedDrawLists &side);
} // namespace pe
