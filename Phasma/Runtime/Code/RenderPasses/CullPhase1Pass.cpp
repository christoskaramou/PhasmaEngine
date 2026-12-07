#include "CullPhase1Pass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Render/SceneRenderTargets.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/DepthPyramidPass.h"
#include "RenderPasses/VoxelHiZPyramidPass.h"
#include "Scene/ModelAsset.h"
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

    void CullPhase1Pass::Init()
    {
        AcquirePyramid();
    }

    void CullPhase1Pass::AcquirePyramid()
    {
        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
            m_prevHiZ = rs->GetRenderTarget("voxelHiZ");
        else
            m_prevHiZ = nullptr;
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

        Image *prevHiZ = nullptr;
        mat4 prevViewProj(1.0f);
        if (!ResolveTemporalHiZ(m_scene, m_prevHiZ, prevHiZ, prevViewProj))
            return;

        OcclusionUBO ubo{};
        ubo.viewProj = prevViewProj;
        ubo.pyrWidth = prevHiZ->GetWidth();
        ubo.pyrHeight = prevHiZ->GetHeight();
        ubo.mipCount = prevHiZ->GetMipLevels();
        ubo.bias = Settings::Get<SceneSettings>().occlusion_culling_bias;

        const uint32_t frame = RHII.GetFrameIndex();
        BufferRange range{};
        range.data = &ubo;
        range.size = sizeof(ubo);
        range.offset = 0;
        m_prevOcclusionUniforms[frame]->Copy(1, &range, false);
    }

    void CullPhase1Pass::DeclareInputs(RGBuilder &builder)
    {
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
            builder.WriteBuffer(scene->GetOccCountersA(RHII.GetFrameIndex()));
    }

    void CullPhase1Pass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_scene || m_scene->GetMeshCount() == 0)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Image *resolvedPrevHiZ = nullptr;
        mat4 prevViewProj(1.0f);
        const bool hasPrevHiZ = !m_prevOcclusionUniforms.empty() &&
                                ResolveTemporalHiZ(m_scene, m_prevHiZ, resolvedPrevHiZ, prevViewProj);
        Image *prevHiZ = hasPrevHiZ ? resolvedPrevHiZ : ModelAsset::GetDefaultResources(cmd).black;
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
    }

    void CullPhase1Pass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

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
    }
} // namespace pe
