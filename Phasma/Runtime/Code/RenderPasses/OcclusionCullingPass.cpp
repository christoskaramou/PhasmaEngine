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
    } // namespace

    void OcclusionCullingPass::Init()
    {
        m_prevHiZValid = false;
        AcquirePyramid();
    }

    void OcclusionCullingPass::AcquirePyramid()
    {
        Image *prevHiZ = nullptr;
        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
        {
            m_pyramid = rs->GetRenderTarget("depthPyramid");
            prevHiZ = rs->GetRenderTarget("voxelHiZ");
        }
        else
        {
            m_pyramid = nullptr;
        }

        if (prevHiZ != m_prevHiZ)
        {
            m_prevHiZ = prevHiZ;
            m_prevHiZValid = false;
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

        Camera *camera = m_scene->GetActiveCamera();
        if (!camera)
            return;

        const float bias = Settings::Get<SceneSettings>().occlusion_culling_bias;
        const uint32_t frame = RHII.GetFrameIndex();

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

        if (!m_prevOcclusionUniforms.empty())
        {
            OcclusionUBO prevUbo{};
            if (m_prevHiZValid && m_prevHiZ)
            {
                prevUbo.viewProj = camera->GetPreviousViewProjection();
                prevUbo.pyrWidth = m_prevHiZ->GetWidth();
                prevUbo.pyrHeight = m_prevHiZ->GetHeight();
                prevUbo.mipCount = m_prevHiZ->GetMipLevels();
                prevUbo.bias = bias;
            }

            BufferRange prevRange{};
            prevRange.data = &prevUbo;
            prevRange.size = sizeof(prevUbo);
            prevRange.offset = 0;
            m_prevOcclusionUniforms[frame]->Copy(1, &prevRange, false);
        }
    }

    void OcclusionCullingPass::DeclareInputs(RGBuilder &builder)
    {
        // Order this cull after the depth-pyramid build (250) wrote the pyramid.
        if (m_pyramid)
            builder.ReadCompute(m_pyramid);

        // Read last frame's voxelHiZ (WRITE->READ barrier), matching CullingPass::DeclareInputs.
        if (m_prevHiZ)
            builder.ReadCompute(m_prevHiZ);

        if (Scene *scene = GetActiveScene())
            builder.WriteBuffer(scene->GetOccCountersB(RHII.GetFrameIndex()));
    }

    void OcclusionCullingPass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_scene || m_scene->GetMeshCount() == 0 || !m_pyramid || m_occlusionUniforms.empty())
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        const bool hasPrevHiZ = !m_prevOcclusionUniforms.empty() && m_prevHiZ;
        Image *prevHiZ = hasPrevHiZ ? m_prevHiZ : nullptr;
        Buffer *prevUbo = hasPrevHiZ ? m_prevOcclusionUniforms[frame] : nullptr;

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

        const bool prevHiZWrittenThisFrame = m_prevHiZ && m_scene &&
                                             (m_scene->HasArenaVoxels() ||
                                              (Settings::Get<SceneSettings>().cluster_geometry &&
                                               m_scene->GetClusterBvhBuffer() != nullptr));
        m_prevHiZValid = prevHiZWrittenThisFrame;
    }

    void OcclusionCullingPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

        m_prevHiZValid = false;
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
        m_prevHiZValid = false;
    }
} // namespace pe
