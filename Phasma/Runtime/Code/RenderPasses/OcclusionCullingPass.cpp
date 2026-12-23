#include "OcclusionCullingPass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/DepthPyramidPass.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        void WriteUniform(Buffer &uniform, OcclusionUBO ubo)
        {
            BufferRange range{};
            range.data = &ubo;
            range.size = sizeof(ubo);
            range.offset = 0;
            uniform.Copy(1, &range, false);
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
        const Define hiZ{"HIZ_OCCLUSION", "1"};
        RebuildComputePass(*m_passInfo,
                           "CullPhase2_pipeline",
                           "Shaders/Compute/CullingCS.hlsl",
                           {hiZ, Define{"PHASE2", "1"}});
        m_clusterPasses.Rebuild("CullPhase2", {hiZ}, {hiZ, Define{"PHASE2_PREV_HIZ", "1"}});
    }

    void OcclusionCullingPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;

        m_occlusionUniforms = CreateOcclusionUniforms(sizeof(OcclusionUBO), "OcclusionCulling_uniform_buffer");
        m_prevOcclusionUniforms = CreateOcclusionUniforms(sizeof(OcclusionUBO), "OcclusionCullingPrevHiZ_uniform_buffer");
    }

    void OcclusionCullingPass::Update()
    {
        AcquirePyramid();
        if (!m_scene || !m_pyramid || m_occlusionUniforms.empty())
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        const Camera *camera = !m_scene->GetCameras().empty() ? m_scene->GetActiveCamera() : nullptr;
        if (camera)
            WriteUniform(*m_occlusionUniforms[frame], MakeOcclusionUBO(*m_pyramid, camera->GetViewProjection()));

        const TemporalHiZ history = FindTemporalHiZ(m_scene, m_prevHiZ);
        if (history.pyramid && !m_prevOcclusionUniforms.empty())
            WriteUniform(*m_prevOcclusionUniforms[frame], MakeOcclusionUBO(*history.pyramid, history.viewProj));
    }

    void OcclusionCullingPass::DeclareInputs(RGBuilder &builder)
    {
        AcquirePyramid();

        // Order this cull after the depth-pyramid build (250) wrote the pyramid.
        if (m_pyramid)
            builder.ReadCompute(m_pyramid);

        Scene *scene = m_scene ? m_scene : GetActiveScene();
        if (ReadsVoxelHiZHistory(scene, m_prevHiZ))
            builder.ReadCompute(m_prevHiZ, true);

        if (scene)
            builder.WriteBuffer(scene->GetOccCountersB(RHII.GetFrameIndex()));
    }

    void OcclusionCullingPass::ExecutePass(CommandBuffer *cmd)
    {
        AcquirePyramid();
        if (!m_scene || m_scene->GetMeshCount() == 0 || !m_pyramid || m_occlusionUniforms.empty())
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Buffer *prevUbo = !m_prevOcclusionUniforms.empty() ? m_prevOcclusionUniforms[frame] : nullptr;
        Image *prevHiZ = PrepareTemporalHiZ(cmd, *m_scene, m_prevHiZ, m_pyramid, prevUbo);

        cmd->BeginDebugRegion("CullPhase2Pass");
        m_scene->DispatchCullingPhase(cmd,
                                      m_passInfo.get(),
                                      Scene::CullPhase::Phase2,
                                      m_pyramid,
                                      m_occlusionUniforms[frame],
                                      m_clusterPasses.GetPipelines(),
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

        m_clusterPasses.Destroy();
        DestroyOcclusionUniforms(m_occlusionUniforms);
        DestroyOcclusionUniforms(m_prevOcclusionUniforms);
        m_pyramid = nullptr;
        m_prevHiZ = nullptr;
    }
} // namespace pe
