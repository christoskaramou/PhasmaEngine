#include "DepthPyramidPass.h"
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
    namespace
    {
        constexpr std::array<const char *, 2> kTargetNames{"depthPyramid", "depthPyramidPrev"};
    }

    void DepthPyramidPass::SetScene(Scene *scene)
    {
        if (m_scene != scene)
            InvalidateHistory();

        m_scene = scene;
    }

    void DepthPyramidPass::SyncPingPongTarget(Scene &scene, bool enabled)
    {
        SetScene(&scene);

        if (!enabled || !ShouldPingPong())
        {
            InvalidateHistory();
            return;
        }

        if (!m_pyramids[1].GetImage() && m_depth)
        {
            m_pyramids[1].Acquire(kTargetNames[1]);
            UpdateSlotDescriptorSets(1);
        }
    }

    bool DepthPyramidPass::ShouldPingPong() const
    {
        return m_scene &&
               !m_scene->HasArenaVoxels() &&
               Settings::Get<SceneSettings>().cluster_geometry &&
               m_scene->GetClusterBvhBuffer() != nullptr;
    }

    uint32_t DepthPyramidPass::GetWriteSlot() const
    {
        if (!ShouldPingPong() || !m_pyramids[1].GetImage() || m_curr.frameCounter == ~0ull)
            return 0u;

        return m_curr.slot ^ 1u;
    }

    const DepthPyramidPass::PyramidRecord &DepthPyramidPass::SelectPrevRecord() const
    {
        const uint64_t currentFrame = static_cast<uint64_t>(RHII.GetFrameCounter());
        return (m_curr.frameCounter == currentFrame) ? m_prev : m_curr;
    }

    Image *DepthPyramidPass::GetPyramid() const
    {
        const uint64_t currentFrame = static_cast<uint64_t>(RHII.GetFrameCounter());
        if (m_curr.frameCounter == currentFrame && m_curr.slot < kPingPongCount)
            return m_pyramids[m_curr.slot].GetImage();

        return m_pyramids[GetWriteSlot()].GetImage();
    }

    Image *DepthPyramidPass::GetPrevPyramid() const
    {
        const PyramidRecord &prev = SelectPrevRecord();
        if (prev.slot >= kPingPongCount)
            return nullptr;

        return m_pyramids[prev.slot].GetImage();
    }

    bool DepthPyramidPass::HasValidHistoryFor(const Scene *scene) const
    {
        if (!IsEnabled() || !scene || scene->GetCameras().empty())
            return false;

        const Camera *activeCamera = scene->GetActiveCamera();
        const PyramidRecord &prev = SelectPrevRecord();
        if (!activeCamera || prev.camera != activeCamera)
            return false;

        if (prev.scene != scene || prev.sceneGeneration != scene->GetGeneration())
            return false;

        const uint64_t currentFrame = static_cast<uint64_t>(RHII.GetFrameCounter());
        return prev.frameCounter != ~0ull &&
               prev.frameCounter + 1ull == currentFrame &&
               prev.slot < kPingPongCount &&
               m_pyramids[prev.slot].GetImage() != nullptr;
    }

    const mat4 &DepthPyramidPass::GetLastWrittenViewProjection() const
    {
        return SelectPrevRecord().viewProj;
    }

    void DepthPyramidPass::InvalidateHistory()
    {
        m_curr = {};
        m_prev = {};
    }

    void DepthPyramidPass::Init()
    {
        InvalidateHistory();

        if (!m_copyPassInfo)
            m_copyPassInfo = std::make_shared<PassInfo>();

        AcquireTargets();
    }

    void DepthPyramidPass::AcquireTargets()
    {
        m_depth = RequireActiveSceneRendererHost().GetDepthStencilTarget("depthStencil");
        m_pyramids[0].Acquire(kTargetNames[0]);

        if (ShouldPingPong())
            m_pyramids[1].Acquire(kTargetNames[1]);
        else
            m_pyramids[1].Forget();
    }

    void DepthPyramidPass::UpdatePassInfo()
    {
        HiZPyramid::RebuildPipelines(*m_copyPassInfo, *m_passInfo, "DepthPyramid");
    }

    void DepthPyramidPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;
        UpdateDescriptorSets();
    }

    void DepthPyramidPass::UpdateSlotDescriptorSets(uint32_t slot)
    {
        m_pyramids[slot].UpdateDescriptors(m_depth, slot == 0 ? "DepthPyramid" : "DepthPyramidPrev");
    }

    void DepthPyramidPass::UpdateDescriptorSets()
    {
        for (uint32_t slot = 0; slot < kPingPongCount; ++slot)
            UpdateSlotDescriptorSets(slot);
    }

    void DepthPyramidPass::DeclareInputs(RGBuilder &builder)
    {
        builder.ReadCompute(m_depth);

        if (Image *pyramid = m_pyramids[GetWriteSlot()].GetImage())
            builder.WriteCompute(pyramid);
    }

    void DepthPyramidPass::DeclareOutputs(RGBuilder &builder)
    {
        (void)builder;
        // Deliberately declare NO output transition for the pyramid. WriteCompute (above)
        // already leaves the tracked state at GENERAL / COMPUTE / SHADER_WRITE and registers
        // this pass as the pyramid's producer, so the OcclusionCullingPass consumer's
        // ReadCompute emits the real GENERAL->SHADER_READ_ONLY (WRITE->READ) barrier itself.
        // Pre-marking the state to SHADER_READ here via OutputCustom only mutates tracked
        // state (no real barrier) and would make that consumer barrier a same-state no-op
        // (Image::Barriers skips requestRead && previousRead && sameState), dropping the
        // compute-write -> compute-read RAW dependency on the pyramid.
    }

    void DepthPyramidPass::ExecutePass(CommandBuffer *cmd)
    {
        const uint32_t writeSlot = GetWriteSlot();
        HiZPyramid &pyramid = m_pyramids[writeSlot];
        if (!m_depth || !pyramid.IsReady())
        {
            InvalidateHistory();
            return;
        }

        cmd->BeginDebugRegion("DepthPyramidPass");
        pyramid.Build(cmd, *m_depth, *m_copyPassInfo, *m_passInfo);
        cmd->EndDebugRegion();

        const Camera *activeCamera = (m_scene && !m_scene->GetCameras().empty()) ? m_scene->GetActiveCamera() : nullptr;
        if (!ShouldPingPong() || !activeCamera)
        {
            InvalidateHistory();
            return;
        }

        m_prev = m_curr;
        m_curr.slot = writeSlot;
        m_curr.frameCounter = static_cast<uint64_t>(RHII.GetFrameCounter());
        m_curr.scene = m_scene;
        m_curr.sceneGeneration = m_scene->GetGeneration();
        m_curr.camera = activeCamera;
        m_curr.viewProj = activeCamera->GetViewProjection();
    }

    void DepthPyramidPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

        InvalidateHistory();
        AcquireTargets();
        UpdateDescriptorSets();
    }

    void DepthPyramidPass::Destroy()
    {
        for (HiZPyramid &pyramid : m_pyramids)
        {
            pyramid.DestroyDescriptors();
            pyramid.Forget();
        }

        if (m_passInfo)
            Shader::Destroy(m_passInfo->pCompShader);

        if (m_copyPassInfo)
        {
            Shader::Destroy(m_copyPassInfo->pCompShader);
            m_copyPassInfo.reset();
        }

        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
        {
            for (const char *name : kTargetNames)
                rs->DestroyRenderTarget(name);
        }

        m_depth = nullptr;
        m_scene = nullptr;
        InvalidateHistory();
    }

    std::vector<PassInfo *> DepthPyramidPass::GetPassInfos() noexcept
    {
        return {m_passInfo.get(), m_copyPassInfo.get()};
    }
} // namespace pe
