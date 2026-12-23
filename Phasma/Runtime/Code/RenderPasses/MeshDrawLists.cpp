#include "MeshDrawLists.h"
#include "API/RHI.h"
#include "Render/SceneRenderTargets.h"
#include "Scene/Scene.h"

namespace pe
{
    namespace
    {
        SidedDrawLists SingleSided(Buffer *opaque, Buffer *alphaCut, Buffer *clusters)
        {
            return {false, opaque, alphaCut, clusters, OpaqueBucket, AlphaCutBucket, ClusterBucket, ClusterMeshTaskArgs};
        }

        SidedDrawLists DoubleSided(Buffer *opaque, Buffer *alphaCut, Buffer *clusters)
        {
            return {true,
                    opaque,
                    alphaCut,
                    clusters,
                    OpaqueDoubleSidedBucket,
                    AlphaCutDoubleSidedBucket,
                    ClusterDoubleSidedBucket,
                    ClusterDoubleSidedMeshTaskArgs};
        }
    } // namespace

    MeshDrawLists GetMeshDrawLists(const Scene &scene, MeshDrawSet set)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        switch (set)
        {
        case MeshDrawSet::VisibleLastFrame:
            return {scene.GetOccCountersA(frame),
                    scene.GetClusterSwQueueA(frame),
                    {SingleSided(scene.GetOccOpaqueSSA(frame),
                                 scene.GetOccAlphaCutSSA(frame),
                                 scene.GetOccClusterHwSSA(frame)),
                     DoubleSided(scene.GetOccOpaqueDSA(frame),
                                 scene.GetOccAlphaCutDSA(frame),
                                 scene.GetOccClusterHwDSA(frame))}};
        case MeshDrawSet::NewlyVisible:
            return {scene.GetOccCountersB(frame),
                    scene.GetClusterSwQueueB(frame),
                    {SingleSided(scene.GetOccOpaqueSSB(frame),
                                 scene.GetOccAlphaCutSSB(frame),
                                 scene.GetOccClusterHwSSB(frame)),
                     DoubleSided(scene.GetOccOpaqueDSB(frame),
                                 scene.GetOccAlphaCutDSB(frame),
                                 scene.GetOccClusterHwDSB(frame))}};
        default:
            return {scene.GetCullingCountersBuffer(frame),
                    scene.GetClusterSwQueue(frame),
                    {SingleSided(scene.GetIndirectOpaqueSS(frame),
                                 scene.GetIndirectAlphaCutSS(frame),
                                 scene.GetIndirectClusterHwSS(frame)),
                     DoubleSided(scene.GetIndirectOpaqueDS(frame),
                                 scene.GetIndirectAlphaCutDS(frame),
                                 scene.GetIndirectClusterHwDS(frame))}};
        }
    }

    void DrawMeshLists(CommandBuffer *cmd, Scene &scene, const MeshDrawLists &lists, const SidedDrawLists &side)
    {
        // Clusters share the opaque list only while no visibility buffer resolves them.
        const uint32_t meshCapacity = scene.GetMeshIndirectCapacity();
        const uint32_t opaqueCapacity = SceneUsesClusterVisBuffer() ? meshCapacity : scene.GetIndirectCapacity();

        scene.DrawBucket(cmd, side.opaque, lists.counters, side.opaqueBucket, opaqueCapacity);
        scene.DrawBucket(cmd, side.alphaCut, lists.counters, side.alphaCutBucket, meshCapacity);
    }
} // namespace pe
