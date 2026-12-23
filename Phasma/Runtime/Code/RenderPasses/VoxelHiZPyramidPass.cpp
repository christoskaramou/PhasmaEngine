#include "VoxelHiZPyramidPass.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Render/SceneRendererHost.h"
#include "Scene/Scene.h"

namespace pe
{
    void VoxelHiZPyramidPass::SetScene(Scene *scene)
    {
        if (m_scene != scene)
            InvalidateHistory();

        m_scene = scene;
    }

    bool VoxelHiZPyramidPass::HasValidHistoryFor(const Scene *scene) const
    {
        if (!IsEnabled() || !scene || scene->GetCameras().empty())
            return false;

        const Camera *activeCamera = scene->GetActiveCamera();
        if (!activeCamera || m_lastWrittenCamera != activeCamera)
            return false;

        if (m_lastWrittenScene != scene || m_lastWrittenSceneGeneration != scene->GetGeneration())
            return false;

        if (m_lastWrittenGeometryVersion != scene->GetGeometryVersion())
            return false;

        // Voxel rejects have no current-frame retest. Even a small move can cross a wall.
        // Ignore projection jitter here, but sample with the exact VP that wrote the pyramid.
        if (m_lastWrittenStableViewProj != activeCamera->GetProjectionNoJitter() * activeCamera->GetView())
            return false;

        return m_lastWrittenFrameCounter != ~0ull &&
               m_lastWrittenFrameCounter + 1ull == static_cast<uint64_t>(RHII.GetFrameCounter());
    }

    void VoxelHiZPyramidPass::InvalidateHistory()
    {
        m_lastWrittenFrameCounter = ~0ull;
        m_lastWrittenScene = nullptr;
        m_lastWrittenSceneGeneration = 0;
        m_lastWrittenCamera = nullptr;
        m_lastWrittenViewProj = mat4(1.0f);
    }

    void VoxelHiZPyramidPass::Init()
    {
        InvalidateHistory();
        if (!m_copyPassInfo)
            m_copyPassInfo = std::make_shared<PassInfo>();
        AcquireTargets();
    }

    void VoxelHiZPyramidPass::AcquireTargets()
    {
        m_depth = RequireActiveSceneRendererHost().GetDepthStencilTarget("depthStencil");
        m_pyramid.Acquire("voxelHiZ");
    }

    void VoxelHiZPyramidPass::UpdatePassInfo()
    {
        HiZPyramid::RebuildPipelines(*m_copyPassInfo, *m_passInfo, "VoxelHiZ");
    }

    void VoxelHiZPyramidPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;
        UpdateDescriptorSets();
    }

    void VoxelHiZPyramidPass::UpdateDescriptorSets()
    {
        m_pyramid.UpdateDescriptors(m_depth, "VoxelHiZ");
    }

    void VoxelHiZPyramidPass::DeclareInputs(RGBuilder &builder)
    {
        builder.ReadCompute(m_depth);
        builder.WriteCompute(m_pyramid.GetImage());
    }

    void VoxelHiZPyramidPass::DeclareOutputs(RGBuilder &builder)
    {
        (void)builder;
        // Same rationale as DepthPyramidPass: leave the pyramid in GENERAL/WRITE so next frame's
        // CullingPass ReadCompute emits the real WRITE->READ barrier itself (no pre-marking here).
    }

    void VoxelHiZPyramidPass::ExecutePass(CommandBuffer *cmd)
    {
        // Only arena voxels need the post-G-buffer depth pyramid; non-voxel cluster PrevHiZ
        // ping-pongs in DepthPyramidPass@250.
        const bool hasSceneNeed = m_scene && m_scene->HasArenaVoxels();
        const Camera *activeCamera = (m_scene && !m_scene->GetCameras().empty()) ? m_scene->GetActiveCamera() : nullptr;

        if (!m_pyramid.IsReady() || !m_depth || !hasSceneNeed || !activeCamera)
        {
            InvalidateHistory();
            return;
        }

        // Continued motion would discard this pyramid. Rebuild on the first stationary frame.
        if (activeCamera->GetView() != activeCamera->GetPreviousView())
        {
            InvalidateHistory();
            return;
        }

        cmd->BeginDebugRegion("VoxelHiZPyramidPass");
        m_pyramid.Build(cmd, *m_depth, *m_copyPassInfo, *m_passInfo);
        cmd->EndDebugRegion();

        m_lastWrittenFrameCounter = RHII.GetFrameCounter();
        m_lastWrittenScene = m_scene;
        m_lastWrittenSceneGeneration = m_scene->GetGeneration();
        m_lastWrittenGeometryVersion = m_scene->GetGeometryVersion();
        m_lastWrittenCamera = activeCamera;
        m_lastWrittenStableViewProj = activeCamera->GetProjectionNoJitter() * activeCamera->GetView();
        m_lastWrittenViewProj = activeCamera->GetViewProjection();
    }

    void VoxelHiZPyramidPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

        InvalidateHistory();
        AcquireTargets();
        UpdateDescriptorSets();
    }

    void VoxelHiZPyramidPass::Destroy()
    {
        m_pyramid.DestroyDescriptors();
        m_pyramid.Forget();

        if (m_passInfo)
            Shader::Destroy(m_passInfo->pCompShader);

        if (m_copyPassInfo)
        {
            Shader::Destroy(m_copyPassInfo->pCompShader);
            m_copyPassInfo.reset();
        }

        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
            rs->DestroyRenderTarget("voxelHiZ");

        m_depth = nullptr;
        m_scene = nullptr;
        InvalidateHistory();
    }

    std::vector<PassInfo *> VoxelHiZPyramidPass::GetPassInfos() noexcept
    {
        return {m_passInfo.get(), m_copyPassInfo.get()};
    }
} // namespace pe
