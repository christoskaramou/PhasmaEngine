#include "CullingPipelines.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "Render/SceneRenderTargets.h"
#include "RenderPasses/DepthPyramidPass.h"
#include "RenderPasses/VoxelHiZPyramidPass.h"
#include "Scene/Scene.h"

namespace pe
{
    void ClusterCullPasses::Rebuild(const std::string &namePrefix,
                                    const std::vector<Define> &traverseDefines,
                                    const std::vector<Define> &emitDefines)
    {
        if (SceneUsesWebProfile())
        {
            Destroy();
            return;
        }

        EnsurePassInfo(m_traverse);
        RebuildComputePass(*m_traverse,
                           namePrefix + "ClusterBvhTraverse_pipeline",
                           "Shaders/Compute/ClusterBvhTraverseCS.hlsl",
                           traverseDefines);

        EnsurePassInfo(m_emit);
        RebuildComputePass(*m_emit,
                           namePrefix + "ClusterEmit_pipeline",
                           "Shaders/Compute/ClusterEmitCS.hlsl",
                           emitDefines);

        EnsurePassInfo(m_instanceBvh);
        RebuildComputePass(*m_instanceBvh,
                           namePrefix + "InstanceBvh_pipeline",
                           "Shaders/Compute/InstanceBvhCullCS.hlsl",
                           {});
    }

    void ClusterCullPasses::Destroy()
    {
        RetirePassInfo(m_traverse);
        RetirePassInfo(m_emit);
        RetirePassInfo(m_instanceBvh);
    }

    void ClusterCullPasses::AppendTo(std::vector<PassInfo *> &passInfos) const
    {
        for (PassInfo *info : {m_traverse.get(), m_emit.get(), m_instanceBvh.get()})
        {
            if (info)
                passInfos.push_back(info);
        }
    }

    ClusterCullPipelines ClusterCullPasses::GetPipelines() const
    {
        return {m_traverse.get(), m_emit.get(), m_instanceBvh.get()};
    }

    OcclusionUBO MakeOcclusionUBO(const Image &pyramid, const mat4 &viewProj)
    {
        OcclusionUBO ubo{};
        ubo.viewProj = viewProj;
        ubo.pyrWidth = pyramid.GetWidth();
        ubo.pyrHeight = pyramid.GetHeight();
        ubo.mipCount = pyramid.GetMipLevels();
        ubo.bias = Settings::Get<SceneSettings>().occlusion_culling_bias;
        return ubo;
    }

    std::vector<Buffer *> CreateOcclusionUniforms(size_t size, const char *name)
    {
        std::vector<Buffer *> uniforms(RHII.GetFrameSlotCount());
        for (Buffer *&uniform : uniforms)
        {
            uniform = Buffer::Create({
                .size = RHII.AlignUniform(size),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = name,
            });
            uniform->Map();
            uniform->Zero();
            uniform->Flush();
            uniform->Unmap();
        }

        return uniforms;
    }

    void DestroyOcclusionUniforms(std::vector<Buffer *> &uniforms)
    {
        for (Buffer *uniform : uniforms)
            Buffer::Destroy(uniform);

        uniforms.clear();
    }

    TemporalHiZ FindTemporalHiZ(const Scene *scene, Image *voxelHiZ)
    {
        const auto &settings = Settings::Get<SceneSettings>();
        if (!scene || scene->GetMeshCount() == 0 || !settings.occlusion_culling)
            return {};

        if (scene->HasArenaVoxels())
        {
            const auto *voxelPass = GetGlobalComponent<VoxelHiZPyramidPass>();
            if (!voxelHiZ || !voxelPass || !voxelPass->HasValidHistoryFor(scene))
                return {};

            return {voxelHiZ, voxelPass->GetLastWrittenViewProjection()};
        }

        const bool testsClusters = settings.cluster_geometry && scene->GetClusterBvhBuffer() != nullptr;
        const auto *depthPass = GetGlobalComponent<DepthPyramidPass>();
        if (!testsClusters || !depthPass || !depthPass->IsEnabled() || !depthPass->HasValidHistoryFor(scene))
            return {};

        return {depthPass->GetPrevPyramid(), depthPass->GetLastWrittenViewProjection()};
    }

    Image *PrepareTemporalHiZ(CommandBuffer *cmd,
                              const Scene &scene,
                              Image *voxelHiZ,
                              Image *fallback,
                              Buffer *uniform)
    {
        const TemporalHiZ history = uniform ? FindTemporalHiZ(&scene, voxelHiZ) : TemporalHiZ{};
        if (!history.pyramid)
        {
            if (uniform)
            {
                OcclusionUBO disabled{};
                BufferRange range{};
                range.data = &disabled;
                range.size = sizeof(disabled);
                range.offset = 0;
                uniform->Copy(1, &range, false);
            }

            return fallback;
        }

        if (!scene.HasArenaVoxels())
        {
            ImageBarrierInfo barrier{};
            barrier.image = history.pyramid;
            barrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.stageFlags = PE_STAGE_COMPUTE_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
            cmd->ImageBarrier(barrier);
        }

        return history.pyramid;
    }

    bool ReadsVoxelHiZHistory(const Scene *scene, const Image *voxelHiZ)
    {
        const auto *voxelPass = GetGlobalComponent<VoxelHiZPyramidPass>();
        return voxelHiZ &&
               Settings::Get<SceneSettings>().occlusion_culling &&
               scene &&
               scene->HasArenaVoxels() &&
               voxelPass &&
               voxelPass->IsEnabled();
    }
} // namespace pe
