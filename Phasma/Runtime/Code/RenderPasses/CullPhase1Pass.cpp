#include "CullPhase1Pass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Pipeline.h"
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
        // Must match cbuffer OcclusionUBO in ClusterBvhTraverseCS.hlsl / ClusterEmitCS.hlsl (HIZ_OCCLUSION).
        struct OcclusionUBO
        {
            mat4 viewProj;
            uint32_t pyrWidth;
            uint32_t pyrHeight;
            uint32_t mipCount;
            float bias;
        };
    } // namespace

    void CullPhase1Pass::Init()
    {
        m_prevHiZValid = false;
        AcquirePyramid();
    }

    void CullPhase1Pass::AcquirePyramid()
    {
        Image *prevHiZ = nullptr;
        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
            prevHiZ = rs->GetRenderTarget("voxelHiZ");

        if (prevHiZ != m_prevHiZ)
        {
            m_prevHiZ = prevHiZ;
            m_prevHiZValid = false;
        }
    }

    void CullPhase1Pass::UpdatePassInfo()
    {
        Shader *oldComp = m_passInfo->pCompShader;
        m_passInfo->name = "CullPhase1_pipeline";
        try
        {
            m_passInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/CullingCS.hlsl",
                                                      .entryPoint = "mainCS",
                                                      .stage = PE_SHADER_STAGE_COMPUTE,
                                                      .defines = std::vector<Define>{Define{"PHASE1", "1"}}});
            m_passInfo->Update();
        }
        catch (...)
        {
            if (m_passInfo->pCompShader != oldComp)
                Shader::Destroy(m_passInfo->pCompShader);
            m_passInfo->pCompShader = oldComp;
            throw;
        }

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
            const std::vector<Define> hizDefines{Define{"HIZ_OCCLUSION", "1"}};
            updateComputePass(m_clusterTraversePassInfo,
                              "CullPhase1ClusterBvhTraverse_pipeline",
                              Path::RuntimeAssets + "Shaders/Compute/ClusterBvhTraverseCS.hlsl",
                              hizDefines);
            updateComputePass(m_clusterEmitPassInfo,
                              "CullPhase1ClusterEmit_pipeline",
                              Path::RuntimeAssets + "Shaders/Compute/ClusterEmitCS.hlsl",
                              hizDefines);
            updateComputePass(m_instanceBvhPassInfo,
                              "CullPhase1InstanceBvh_pipeline",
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

    void CullPhase1Pass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;

        m_prevOcclusionUniforms.resize(RHII.GetSwapchainImageCount());
        for (auto &uniform : m_prevOcclusionUniforms)
        {
            uniform = Buffer::Create({
                .size = RHII.AlignUniform(sizeof(OcclusionUBO)),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "CullPhase1PrevHiZ_uniform_buffer",
            });
            uniform->Map();
            uniform->Zero();
            uniform->Flush();
            uniform->Unmap();
        }
    }

    void CullPhase1Pass::Update()
    {
        AcquirePyramid();
        if (!m_scene || m_prevOcclusionUniforms.empty())
            return;

        Camera *camera = m_scene->GetActiveCamera();

        OcclusionUBO ubo{};
        if (m_prevHiZValid && m_prevHiZ && camera)
        {
            ubo.viewProj = camera->GetPreviousViewProjection();
            ubo.pyrWidth = m_prevHiZ->GetWidth();
            ubo.pyrHeight = m_prevHiZ->GetHeight();
            ubo.mipCount = m_prevHiZ->GetMipLevels();
            ubo.bias = Settings::Get<SceneSettings>().occlusion_culling_bias;
        }

        const uint32_t frame = RHII.GetFrameIndex();
        BufferRange range{};
        range.data = &ubo;
        range.size = sizeof(ubo);
        range.offset = 0;
        m_prevOcclusionUniforms[frame]->Copy(1, &range, false);
    }

    void CullPhase1Pass::DeclareInputs(RGBuilder &builder)
    {
        // Read last frame's voxelHiZ (WRITE->READ barrier), matching CullingPass::DeclareInputs.
        if (m_prevHiZ)
            builder.ReadCompute(m_prevHiZ);

        if (Scene *scene = GetActiveScene())
            builder.WriteBuffer(scene->GetOccCountersA(RHII.GetFrameIndex()));
    }

    void CullPhase1Pass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_scene || m_scene->GetMeshCount() == 0)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        const bool hasPrevHiZ = !m_prevOcclusionUniforms.empty() && m_prevHiZ;
        Image *prevHiZ = hasPrevHiZ ? m_prevHiZ : nullptr;
        Buffer *prevUbo = hasPrevHiZ ? m_prevOcclusionUniforms[frame] : nullptr;

        cmd->BeginDebugRegion("CullPhase1Pass");
        m_scene->DispatchCullingPhase(cmd,
                                      m_passInfo.get(),
                                      Scene::CullPhase::Phase1,
                                      prevHiZ,
                                      prevUbo,
                                      {m_clusterTraversePassInfo.get(),
                                       m_clusterEmitPassInfo.get(),
                                       m_instanceBvhPassInfo.get()});
        cmd->EndDebugRegion();

        const bool prevHiZWrittenThisFrame = m_prevHiZ && m_scene &&
                                             (m_scene->HasArenaVoxels() ||
                                              (Settings::Get<SceneSettings>().cluster_geometry &&
                                               m_scene->GetClusterBvhBuffer() != nullptr));
        m_prevHiZValid = prevHiZWrittenThisFrame;
    }

    void CullPhase1Pass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

        m_prevHiZValid = false;
        AcquirePyramid();
    }

    void CullPhase1Pass::Destroy()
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

        for (Buffer *b : m_prevOcclusionUniforms)
            Buffer::Destroy(b);

        m_prevOcclusionUniforms.clear();
        m_prevHiZ = nullptr;
        m_prevHiZValid = false;
    }
} // namespace pe
