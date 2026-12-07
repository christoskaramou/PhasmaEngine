#include "DepthPyramidPass.h"
#include "API/Command.h"
#include "API/Descriptor.h"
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
        struct DepthPyramidPushConstants
        {
            uint32_t dstWidth;
            uint32_t dstHeight;
            uint32_t srcWidth;
            uint32_t srcHeight;
        };

        constexpr uint32_t kGroupSize = 8;

        inline uint32_t MipDim(uint32_t base, uint32_t mip)
        {
            return std::max(1u, base >> mip);
        }
    } // namespace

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

        if (!m_pyramids[1] && m_depth)
        {
            AcquireSlot(1, "depthPyramidPrev");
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
        if (!ShouldPingPong() || !m_pyramids[1] || m_curr.frameCounter == ~0ull)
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
            return m_pyramids[m_curr.slot];

        return m_pyramids[GetWriteSlot()];
    }

    Image *DepthPyramidPass::GetPrevPyramid() const
    {
        const PyramidRecord &prev = SelectPrevRecord();
        if (prev.slot >= kPingPongCount)
            return nullptr;

        return m_pyramids[prev.slot];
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
               m_pyramids[prev.slot] != nullptr;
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

    void DepthPyramidPass::AcquireSlot(uint32_t slot, const char *name)
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        Image *pyramid = rs->GetRenderTarget(name);
        if (!pyramid)
        {
            pyramid = rs->CreateRenderTarget(name,
                                             PE_FORMAT_R32_SFLOAT,
                                             PE_IMAGE_USAGE_STORAGE | PE_IMAGE_USAGE_SAMPLED,
                                             true, // useRenderTargetScale (match depth)
                                             true, // useMips (full Hi-Z chain)
                                             Color::Transparent);
        }

        const uint32_t mips = pyramid->GetMipLevels();
        for (uint32_t i = 0; i < mips; ++i)
        {
            if (!pyramid->HasUAV(i))
                pyramid->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, i);
        }

        m_pyramids[slot] = pyramid;
    }

    void DepthPyramidPass::AcquireTargets()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        m_depth = rs->GetDepthStencilTarget("depthStencil");

        AcquireSlot(0, "depthPyramid");

        if (ShouldPingPong())
            AcquireSlot(1, "depthPyramidPrev");
        else
            m_pyramids[1] = nullptr;
    }

    void DepthPyramidPass::UpdatePassInfo()
    {
        // Reduce pipeline: previous pyramid level read as a storage image -> base m_passInfo.
        m_passInfo->name = "DepthPyramidReduce_pipeline";
        m_passInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/DepthPyramidCS.hlsl",
                                                  .entryPoint = "mainCS",
                                                  .stage = PE_SHADER_STAGE_COMPUTE,
                                                  .defines = std::vector<Define>{}});
        m_passInfo->Update();

        // Copy pipeline: scene depth sampled into pyramid mip 0.
        m_copyPassInfo->name = "DepthPyramidCopy_pipeline";
        m_copyPassInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/DepthPyramidCS.hlsl",
                                                      .entryPoint = "mainCS",
                                                      .stage = PE_SHADER_STAGE_COMPUTE,
                                                      .defines = std::vector<Define>{Define{"PYRAMID_FROM_DEPTH", "1"}}});
        m_copyPassInfo->Update();
    }

    void DepthPyramidPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;
        UpdateDescriptorSets();
    }

    void DepthPyramidPass::DestroySlotDescriptors(uint32_t slot)
    {
        Descriptor::Destroy(m_copySets[slot]);

        for (Descriptor *set : m_reduceSets[slot])
            Descriptor::Destroy(set);

        m_reduceSets[slot].clear();
    }

    void DepthPyramidPass::DestroyDescriptors()
    {
        for (uint32_t slot = 0; slot < kPingPongCount; ++slot)
            DestroySlotDescriptors(slot);
    }

    void DepthPyramidPass::UpdateSlotDescriptorSets(uint32_t slot)
    {
        Image *pyramid = m_pyramids[slot];
        if (!pyramid || !m_depth)
        {
            DestroySlotDescriptors(slot);
            return;
        }

        const uint32_t mips = pyramid->GetMipLevels();
        const uint32_t reduceCount = mips > 0 ? mips - 1 : 0;

        std::vector<DescriptorBindingInfo> copyBindings(2);
        copyBindings[0].binding = 0;
        copyBindings[0].type = PE_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        copyBindings[0].imageLayout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        copyBindings[1].binding = 1;
        copyBindings[1].type = PE_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        copyBindings[1].imageLayout = PE_IMAGE_LAYOUT_GENERAL;

        std::vector<DescriptorBindingInfo> reduceBindings(2);
        reduceBindings[0].binding = 0;
        reduceBindings[0].type = PE_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        reduceBindings[0].imageLayout = PE_IMAGE_LAYOUT_GENERAL;
        reduceBindings[1].binding = 1;
        reduceBindings[1].type = PE_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        reduceBindings[1].imageLayout = PE_IMAGE_LAYOUT_GENERAL;

        Descriptor *&copySet = m_copySets[slot];
        std::vector<Descriptor *> &reduceSets = m_reduceSets[slot];

        if (!copySet || reduceSets.size() != reduceCount)
        {
            DestroySlotDescriptors(slot);

            const std::string slotSuffix = slot == 0 ? "" : "_slot" + std::to_string(slot);
            copySet = Descriptor::Create(copyBindings,
                                         PE_SHADER_STAGE_COMPUTE,
                                         false,
                                         "DepthPyramidCopy_descriptor" + slotSuffix);
            reduceSets.resize(reduceCount);
            for (uint32_t i = 0; i < reduceCount; ++i)
            {
                reduceSets[i] = Descriptor::Create(reduceBindings,
                                                   PE_SHADER_STAGE_COMPUTE,
                                                   false,
                                                   "DepthPyramidReduce_descriptor" + slotSuffix + "_" + std::to_string(i));
            }
        }

        copySet->SetImageView(0, m_depth->GetSRV());
        copySet->SetImageView(1, pyramid->GetUAV(0));
        copySet->Update();

        for (uint32_t i = 0; i < reduceCount; ++i)
        {
            reduceSets[i]->SetImageView(0, pyramid->GetUAV(i));     // source = mip i
            reduceSets[i]->SetImageView(1, pyramid->GetUAV(i + 1)); // dest   = mip i + 1
            reduceSets[i]->Update();
        }
    }

    void DepthPyramidPass::UpdateDescriptorSets()
    {
        for (uint32_t slot = 0; slot < kPingPongCount; ++slot)
            UpdateSlotDescriptorSets(slot);
    }

    void DepthPyramidPass::DeclareInputs(RGBuilder &builder)
    {
        builder.ReadCompute(m_depth);

        Image *pyramid = m_pyramids[GetWriteSlot()];
        if (pyramid)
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
        Image *pyramid = m_pyramids[writeSlot];
        Descriptor *copySet = m_copySets[writeSlot];
        const std::vector<Descriptor *> &reduceSets = m_reduceSets[writeSlot];

        if (!pyramid || !m_depth || !copySet)
        {
            InvalidateHistory();
            return;
        }

        const uint32_t mips = pyramid->GetMipLevels();
        const uint32_t baseW = pyramid->GetWidth();
        const uint32_t baseH = pyramid->GetHeight();

        auto dispatch = [&](uint32_t dstW, uint32_t dstH, uint32_t srcW, uint32_t srcH)
        {
            DepthPyramidPushConstants pc{dstW, dstH, srcW, srcH};
            cmd->SetConstants(pc);
            cmd->PushConstants();
            cmd->Dispatch((dstW + kGroupSize - 1) / kGroupSize, (dstH + kGroupSize - 1) / kGroupSize, 1);
        };

        // UAV write->read hazard between consecutive levels (whole pyramid stays GENERAL).
        MemoryBarrierInfo uavBarrier{};
        uavBarrier.srcStageMask = PE_STAGE_COMPUTE_SHADER;
        uavBarrier.srcAccessMask = PE_ACCESS_SHADER_WRITE;
        uavBarrier.dstStageMask = PE_STAGE_COMPUTE_SHADER;
        uavBarrier.dstAccessMask = PE_ACCESS_SHADER_READ;

        cmd->BeginDebugRegion("DepthPyramidPass");

        // mip 0: reduce the scene depth buffer (sampled) into the full-res pyramid level.
        cmd->BindPipeline(*m_copyPassInfo, false);
        cmd->BindDescriptors(1, &copySet);
        dispatch(MipDim(baseW, 0), MipDim(baseH, 0), m_depth->GetWidth(), m_depth->GetHeight());

        // mips 1..N-1: reduce the previous pyramid level (storage source / storage dest).
        if (mips > 1)
            cmd->BindPipeline(*m_passInfo, false);

        for (uint32_t i = 1; i < mips; ++i)
        {
            cmd->MemoryBarrier(uavBarrier);
            cmd->BindDescriptors(1, &reduceSets[i - 1]);
            dispatch(MipDim(baseW, i), MipDim(baseH, i), MipDim(baseW, i - 1), MipDim(baseH, i - 1));
        }

        cmd->EndDebugRegion();

        const Camera *activeCamera = (m_scene && !m_scene->GetCameras().empty()) ? m_scene->GetActiveCamera() : nullptr;
        if (ShouldPingPong() && activeCamera)
        {
            m_prev = m_curr;
            m_curr.slot = writeSlot;
            m_curr.frameCounter = static_cast<uint64_t>(RHII.GetFrameCounter());
            m_curr.scene = m_scene;
            m_curr.sceneGeneration = m_scene->GetGeneration();
            m_curr.camera = activeCamera;
            m_curr.viewProj = activeCamera->GetViewProjection();
        }
        else
        {
            InvalidateHistory();
        }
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
        DestroyDescriptors();

        if (m_passInfo)
            Shader::Destroy(m_passInfo->pCompShader);

        if (m_copyPassInfo)
        {
            Shader::Destroy(m_copyPassInfo->pCompShader);
            m_copyPassInfo.reset();
        }

        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
        {
            rs->DestroyRenderTarget("depthPyramid");
            rs->DestroyRenderTarget("depthPyramidPrev");
        }

        m_pyramids.fill(nullptr);
        m_depth = nullptr;
        m_scene = nullptr;
        InvalidateHistory();
    }

    std::vector<PassInfo *> DepthPyramidPass::GetPassInfos() noexcept
    {
        return {m_passInfo.get(), m_copyPassInfo.get()};
    }
} // namespace pe
