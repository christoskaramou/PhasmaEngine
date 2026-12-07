#include "OcclusionCullingPass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Render/SceneRenderTargets.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/DepthPyramidPass.h"
#include "RenderPasses/VoxelHiZPyramidPass.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        // Must match cbuffer OcclusionUBO at binding 14 in CullingCS.hlsl (HIZ_OCCLUSION).
        struct OcclusionUBO
        {
            mat4 viewProj;
            uint32_t pyrWidth;
            uint32_t pyrHeight;
            uint32_t mipCount;
            float bias;
        };

        bool ResolveTemporalHiZ(const Scene *scene,
                                Image *voxelHiZImage,
                                Image *&outImage,
                                mat4 &outViewProj)
        {
            outImage = nullptr;
            outViewProj = mat4(1.0f);

            if (!scene || scene->GetMeshCount() == 0)
                return false;

            const auto &gs = Settings::Get<SceneSettings>();
            if (!gs.occlusion_culling)
                return false;

            if (scene->HasArenaVoxels())
            {
                const auto *voxelHiZ = GetGlobalComponent<VoxelHiZPyramidPass>();
                if (!voxelHiZImage || !voxelHiZ || !voxelHiZ->HasValidHistoryFor(scene))
                    return false;

                outImage = voxelHiZImage;
                outViewProj = voxelHiZ->GetLastWrittenViewProjection();
                return true;
            }

            if (gs.cluster_geometry && scene->GetClusterBvhBuffer() != nullptr)
            {
                const auto *depthPyramid = GetGlobalComponent<DepthPyramidPass>();
                if (!depthPyramid || !depthPyramid->IsEnabled() || !depthPyramid->HasValidHistoryFor(scene))
                    return false;

                Image *prevPyramid = depthPyramid->GetPrevPyramid();
                if (!prevPyramid)
                    return false;

                outImage = prevPyramid;
                outViewProj = depthPyramid->GetLastWrittenViewProjection();
                return true;
            }

            return false;
        }
    } // namespace

    void OcclusionCullingPass::Init()
    {
        AcquirePyramid();
    }

    void OcclusionCullingPass::AcquirePyramid()
    {
        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
        {
            const auto *depthPyramid = GetGlobalComponent<DepthPyramidPass>();
            m_pyramid = depthPyramid && depthPyramid->GetPyramid()
                            ? depthPyramid->GetPyramid()
                            : rs->GetRenderTarget("depthPyramid");
            m_prevHiZ = rs->GetRenderTarget("voxelHiZ");
        }
        else
        {
            m_pyramid = nullptr;
            m_prevHiZ = nullptr;
        }
    }

    void OcclusionCullingPass::UpdatePassInfo()
    {
        // Phase-2 cull: Hi-Z occlusion test (binding 13/14) + visibility rewrite (binding 15),
        // emitting only the newly-disoccluded opaque set B. No transparents/selected, no sort.
        m_passInfo->name = "CullPhase2_pipeline";
        m_passInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/CullingCS.hlsl",
                                                  .entryPoint = "mainCS",
                                                  .stage = PE_SHADER_STAGE_COMPUTE,
                                                  .defines = std::vector<Define>{Define{"HIZ_OCCLUSION", "1"}, Define{"PHASE2", "1"}}});
        m_passInfo->Update();

        auto updateComputePass = [](std::unique_ptr<PassInfo> &info,
                                    const char *name,
                                    const std::string &shaderPath,
                                    const std::vector<Define> &defines)
        {
            if (!info)
                info = std::make_unique<PassInfo>();

            Shader *oldShader = info->pCompShader;
            info->name = name;
            try
            {
                info->pCompShader = Shader::Create({.sourcePath = shaderPath,
                                                    .entryPoint = "mainCS",
                                                    .stage = PE_SHADER_STAGE_COMPUTE,
                                                    .defines = defines});
                info->Update();
            }
            catch (...)
            {
                if (info->pCompShader != oldShader)
                    Shader::Destroy(info->pCompShader);

                info->pCompShader = oldShader;
                throw;
            }
        };

        if (!SceneUsesWebProfile())
        {
            updateComputePass(m_clusterTraversePassInfo,
                              "CullPhase2ClusterBvhTraverse_pipeline",
                              Path::RuntimeAssets + "Shaders/Compute/ClusterBvhTraverseCS.hlsl",
                              std::vector<Define>{Define{"HIZ_OCCLUSION", "1"}});
            updateComputePass(m_clusterEmitPassInfo,
                              "CullPhase2ClusterEmit_pipeline",
                              Path::RuntimeAssets + "Shaders/Compute/ClusterEmitCS.hlsl",
                              std::vector<Define>{Define{"HIZ_OCCLUSION", "1"}, Define{"PHASE2_PREV_HIZ", "1"}});
            updateComputePass(m_instanceBvhPassInfo,
                              "CullPhase2InstanceBvh_pipeline",
                              Path::RuntimeAssets + "Shaders/Compute/InstanceBvhCullCS.hlsl",
                              {});
        }
        else
        {
            if (m_clusterTraversePassInfo)
            {
                Shader::Destroy(m_clusterTraversePassInfo->pCompShader);
                m_clusterTraversePassInfo.reset();
            }

            if (m_clusterEmitPassInfo)
            {
                Shader::Destroy(m_clusterEmitPassInfo->pCompShader);
                m_clusterEmitPassInfo.reset();
            }

            if (m_instanceBvhPassInfo)
            {
                Shader::Destroy(m_instanceBvhPassInfo->pCompShader);
                m_instanceBvhPassInfo.reset();
            }
        }
    }

    void OcclusionCullingPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;

        auto createOcclusionBuffers = [](std::vector<Buffer *> &buffers, const char *name)
        {
            buffers.resize(RHII.GetSwapchainImageCount());
            for (auto &uniform : buffers)
            {
                uniform = Buffer::Create({
                    .size = RHII.AlignUniform(sizeof(OcclusionUBO)),
                    .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                    .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                    .name = name,
                });
                uniform->Map();
                uniform->Zero();
                uniform->Flush();
                uniform->Unmap();
            }
        };

        createOcclusionBuffers(m_occlusionUniforms, "OcclusionCulling_uniform_buffer");
        createOcclusionBuffers(m_prevOcclusionUniforms, "OcclusionCullingPrevHiZ_uniform_buffer");
    }

    void OcclusionCullingPass::Update()
    {
        AcquirePyramid();
        if (!m_scene || !m_pyramid || m_occlusionUniforms.empty())
            return;

        Camera *camera = !m_scene->GetCameras().empty() ? m_scene->GetActiveCamera() : nullptr;
        const float bias = Settings::Get<SceneSettings>().occlusion_culling_bias;
        const uint32_t frame = RHII.GetFrameIndex();
        Image *resolvedPrevHiZ = nullptr;
        mat4 prevViewProj(1.0f);
        const bool hasPrevHiZ = ResolveTemporalHiZ(m_scene, m_prevHiZ, resolvedPrevHiZ, prevViewProj);

        if (camera)
        {
            OcclusionUBO ubo{};
            ubo.viewProj = camera->GetViewProjection();
            ubo.pyrWidth = m_pyramid->GetWidth();
            ubo.pyrHeight = m_pyramid->GetHeight();
            ubo.mipCount = m_pyramid->GetMipLevels();
            ubo.bias = bias;

            BufferRange range{};
            range.data = &ubo;
            range.size = sizeof(ubo);
            range.offset = 0;
            m_occlusionUniforms[frame]->Copy(1, &range, false);
        }

        if (hasPrevHiZ && resolvedPrevHiZ && !m_prevOcclusionUniforms.empty())
        {
            OcclusionUBO prevUbo{};
            prevUbo.viewProj = prevViewProj;
            prevUbo.pyrWidth = resolvedPrevHiZ->GetWidth();
            prevUbo.pyrHeight = resolvedPrevHiZ->GetHeight();
            prevUbo.mipCount = resolvedPrevHiZ->GetMipLevels();
            prevUbo.bias = bias;

            BufferRange prevRange{};
            prevRange.data = &prevUbo;
            prevRange.size = sizeof(prevUbo);
            prevRange.offset = 0;
            m_prevOcclusionUniforms[frame]->Copy(1, &prevRange, false);
        }
    }

    void OcclusionCullingPass::DeclareInputs(RGBuilder &builder)
    {
        AcquirePyramid();

        // Order this cull after the depth-pyramid build (250) wrote the pyramid.
        if (m_pyramid)
            builder.ReadCompute(m_pyramid);

        Scene *scene = m_scene ? m_scene : GetActiveScene();
        const auto &gs = Settings::Get<SceneSettings>();
        const auto *voxelHiZ = GetGlobalComponent<VoxelHiZPyramidPass>();

        // Declare cross-frame history only for VoxelHiZ (written later at order 310).
        // Non-voxel cluster PrevHiZ ping-pongs in DepthPyramidPass@250 and transitions explicitly below.
        if (m_prevHiZ &&
            gs.occlusion_culling &&
            scene &&
            scene->HasArenaVoxels() &&
            voxelHiZ &&
            voxelHiZ->IsEnabled())
        {
            builder.ReadCompute(m_prevHiZ, true);
        }

        if (scene)
            builder.WriteBuffer(scene->GetOccCountersB(RHII.GetFrameIndex()));
    }

    void OcclusionCullingPass::ExecutePass(CommandBuffer *cmd)
    {
        AcquirePyramid();
        if (!m_scene || m_scene->GetMeshCount() == 0 || !m_pyramid || m_occlusionUniforms.empty())
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Image *resolvedPrevHiZ = nullptr;
        mat4 prevViewProj(1.0f);
        const bool hasPrevHiZ = !m_prevOcclusionUniforms.empty() &&
                                ResolveTemporalHiZ(m_scene, m_prevHiZ, resolvedPrevHiZ, prevViewProj);
        Image *prevHiZ = hasPrevHiZ ? resolvedPrevHiZ : m_pyramid;
        Buffer *prevUbo = !m_prevOcclusionUniforms.empty() ? m_prevOcclusionUniforms[frame] : nullptr;

        if (!hasPrevHiZ && prevUbo)
        {
            OcclusionUBO zeroUbo{};
            BufferRange zeroRange{};
            zeroRange.data = &zeroUbo;
            zeroRange.size = sizeof(zeroUbo);
            zeroRange.offset = 0;
            prevUbo->Copy(1, &zeroRange, false);
        }
        else if (hasPrevHiZ && resolvedPrevHiZ && !m_scene->HasArenaVoxels())
        {
            ImageBarrierInfo prevBarrier{};
            prevBarrier.image = resolvedPrevHiZ;
            prevBarrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            prevBarrier.stageFlags = PE_STAGE_COMPUTE_SHADER;
            prevBarrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
            cmd->ImageBarrier(prevBarrier);
        }

        cmd->BeginDebugRegion("CullPhase2Pass");
        m_scene->DispatchCullingPhase(cmd,
                                      m_passInfo.get(),
                                      Scene::CullPhase::Phase2,
                                      m_pyramid,
                                      m_occlusionUniforms[frame],
                                      {m_clusterTraversePassInfo.get(),
                                       m_clusterEmitPassInfo.get(),
                                       m_instanceBvhPassInfo.get()},
                                      prevHiZ,
                                      prevUbo);
        cmd->EndDebugRegion();
    }

    void OcclusionCullingPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

        AcquirePyramid();
    }

    void OcclusionCullingPass::Destroy()
    {
        if (m_passInfo)
            Shader::Destroy(m_passInfo->pCompShader);

        if (m_clusterTraversePassInfo)
        {
            Shader::Destroy(m_clusterTraversePassInfo->pCompShader);
            m_clusterTraversePassInfo.reset();
        }

        if (m_clusterEmitPassInfo)
        {
            Shader::Destroy(m_clusterEmitPassInfo->pCompShader);
            m_clusterEmitPassInfo.reset();
        }

        if (m_instanceBvhPassInfo)
        {
            Shader::Destroy(m_instanceBvhPassInfo->pCompShader);
            m_instanceBvhPassInfo.reset();
        }

        for (Buffer *b : m_occlusionUniforms)
            Buffer::Destroy(b);
        m_occlusionUniforms.clear();

        for (Buffer *b : m_prevOcclusionUniforms)
            Buffer::Destroy(b);
        m_prevOcclusionUniforms.clear();

        m_pyramid = nullptr;
        m_prevHiZ = nullptr;
    }
} // namespace pe
