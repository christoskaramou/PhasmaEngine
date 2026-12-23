#pragma once

#include "RenderPasses/PassInfoUtils.h"

namespace pe
{
    class Buffer;
    class CommandBuffer;
    class Image;
    class PassInfo;
    class Scene;
    struct ClusterCullPipelines;

    // The pipelines a culling pass hands to Scene for clustered meshes and the instance BVH. The web profile has none.
    class ClusterCullPasses
    {
    public:
        void Rebuild(const std::string &namePrefix,
                     const std::vector<Define> &traverseDefines,
                     const std::vector<Define> &emitDefines);
        void Destroy();
        void AppendTo(std::vector<PassInfo *> &passInfos) const;
        ClusterCullPipelines GetPipelines() const;

    private:
        std::shared_ptr<PassInfo> m_traverse;
        std::shared_ptr<PassInfo> m_emit;
        std::shared_ptr<PassInfo> m_instanceBvh;
    };

    // Must match cbuffer OcclusionUBO in CullingCS.hlsl, ClusterBvhTraverseCS.hlsl and ClusterEmitCS.hlsl.
    struct OcclusionUBO
    {
        mat4 viewProj;
        uint32_t pyrWidth;
        uint32_t pyrHeight;
        uint32_t mipCount; // 0 turns the occlusion test off
        float bias;
    };
    static_assert(sizeof(OcclusionUBO) == 80);

    OcclusionUBO MakeOcclusionUBO(const Image &pyramid, const mat4 &viewProj);
    std::vector<Buffer *> CreateOcclusionUniforms(size_t size, const char *name);
    void DestroyOcclusionUniforms(std::vector<Buffer *> &uniforms);

    // Last frame's Hi-Z pyramid and the camera it was built with.
    struct TemporalHiZ
    {
        Image *pyramid = nullptr;
        mat4 viewProj = mat4(1.0f);
    };

    // No pyramid when occlusion culling is off or no pyramid was built last frame for this scene.
    TemporalHiZ FindTemporalHiZ(const Scene *scene, Image *voxelHiZ);

    // The pyramid the cluster tests sample this frame: the temporal one, or `fallback` with a zeroed uniform.
    Image *PrepareTemporalHiZ(CommandBuffer *cmd,
                              const Scene &scene,
                              Image *voxelHiZ,
                              Image *fallback,
                              Buffer *uniform);

    // The voxel pyramid is written after the culling passes, so the graph must know it as cross-frame history.
    // The depth pyramid ping-pongs inside DepthPyramidPass; PrepareTemporalHiZ transitions it.
    bool ReadsVoxelHiZHistory(const Scene *scene, const Image *voxelHiZ);
} // namespace pe
