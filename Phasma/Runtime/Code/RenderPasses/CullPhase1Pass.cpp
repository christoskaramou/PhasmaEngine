#include "CullPhase1Pass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Render/SceneRendererHost.h"
#include "Scene/ModelAsset.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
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
        RebuildComputePass(*m_passInfo, "CullPhase1_pipeline", "Shaders/Compute/CullingCS.hlsl", {Define{"PHASE1", "1"}});

        const std::vector<Define> hiZ{Define{"HIZ_OCCLUSION", "1"}};
        m_clusterPasses.Rebuild("CullPhase1", hiZ, hiZ);
    }

    void CullPhase1Pass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;

        m_prevOcclusionUniforms = CreateOcclusionUniforms(sizeof(OcclusionUBO), "CullPhase1PrevHiZ_uniform_buffer");
    }

    void CullPhase1Pass::Update()
    {
        AcquirePyramid();
        if (!m_scene || m_prevOcclusionUniforms.empty())
            return;

        const TemporalHiZ history = FindTemporalHiZ(m_scene, m_prevHiZ);
        if (!history.pyramid)
            return;

        OcclusionUBO ubo = MakeOcclusionUBO(*history.pyramid, history.viewProj);
        BufferRange range{};
        range.data = &ubo;
        range.size = sizeof(ubo);
        range.offset = 0;
        m_prevOcclusionUniforms[RHII.GetFrameIndex()]->Copy(1, &range, false);
    }

    void CullPhase1Pass::DeclareInputs(RGBuilder &builder)
    {
        Scene *scene = m_scene ? m_scene : GetActiveScene();
        if (ReadsVoxelHiZHistory(scene, m_prevHiZ))
            builder.ReadCompute(m_prevHiZ, true);

        if (scene)
            builder.WriteBuffer(scene->GetOccCountersA(RHII.GetFrameIndex()));
    }

    void CullPhase1Pass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_scene || m_scene->GetMeshCount() == 0)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Buffer *prevUbo = !m_prevOcclusionUniforms.empty() ? m_prevOcclusionUniforms[frame] : nullptr;
        Image *noHistory = ModelAsset::GetDefaultResources(cmd).black;
        Image *prevHiZ = PrepareTemporalHiZ(cmd, *m_scene, m_prevHiZ, noHistory, prevUbo);

        cmd->BeginDebugRegion("CullPhase1Pass");
        m_scene->DispatchCullingPhase(cmd,
                                      m_passInfo.get(),
                                      Scene::CullPhase::Phase1,
                                      prevHiZ,
                                      prevUbo,
                                      m_clusterPasses.GetPipelines());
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

        m_clusterPasses.Destroy();
        DestroyOcclusionUniforms(m_prevOcclusionUniforms);
        m_prevHiZ = nullptr;
    }
} // namespace pe
