#include "DOFPass.h"
#include "API/Descriptor.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "Camera/Camera.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/FullscreenPass.h"
#include "RenderPasses/LightPass.h"
#include "RenderPasses/PassInfoUtils.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        constexpr uint32_t kTileSize = 16;       // DOF_TILE in DOF.hlsl, the prepass group size
        constexpr uint32_t kDilateGroupSize = 8; // DOFTileDilateCS numthreads

        // DOF_* flags in DOF.hlsl.
        constexpr uint32_t kPerspective = 1u;
        constexpr uint32_t kTransparentDepth = 2u;

        // DOFParams in DOF.hlsl.
        struct DOFPushConstants
        {
            float maxRadius;
            float blend;
            float focusDistance;
            float nearPlane;
            float fStop;
            float focalLength;
            float sensorHeight;
            float imageHeight;
            uint32_t flags;
            uint32_t outerSamples;
            vec2 jitter;
        };

        constexpr int kDofPresetSamples[] = {48, 96, 160, 256};

        int EffectiveDofSamples(const PostProcessProfile &pp)
        {
            const QualityTier tier = ResolveQualityTier(pp.dof_quality);
            if (tier == QualityTier::Custom)
                return std::clamp(pp.dof_samples, 16, 256);

            return kDofPresetSamples[static_cast<int>(tier)];
        }

        DOFPushConstants MakePushConstants(Image *displayRT, Image *transparentDepth)
        {
            DOFPushConstants pc{};
            pc.maxRadius = std::max(ActivePostProcessProfile().dof_blur_range, 0.5f);
            pc.blend = ActivePostProcessBlend().dof;
            pc.imageHeight = displayRT->GetHeight_f();
            pc.outerSamples = static_cast<uint32_t>(EffectiveDofSamples(ActivePostProcessProfile()));

            OpenPBRForwardPass *forward = GetGlobalComponent<OpenPBRForwardPass>();
            if (transparentDepth && forward && forward->GetTransparentDepth() == transparentDepth)
                pc.flags |= kTransparentDepth;

            Scene *scene = GetActiveScene();
            Camera *camera = scene ? scene->GetActiveCamera() : nullptr;
            if (camera && !camera->IsOrthographic())
            {
                // Thin lens: the focal length that gives this vertical field of view on the camera's sensor.
                pc.sensorHeight = camera->GetSensorHeight() * 0.001f;
                pc.focalLength = 0.5f * pc.sensorHeight / std::tan(0.5f * camera->Fovy());
                pc.fStop = camera->GetFStop();
                pc.focusDistance = camera->GetFocusDistance();
                pc.nearPlane = camera->GetNearPlane();
                pc.jitter = camera->GetProjJitter() * 0.5f;
                pc.flags |= kPerspective;
            }

            return pc;
        }

        uint32_t DivideRoundUp(uint32_t value, uint32_t divisor)
        {
            return (value + divisor - 1) / divisor;
        }

        Image *CreateStorageImage(const char *name, ::PeFormat format, uint32_t width, uint32_t height)
        {
            ImageDesc desc{};
            desc.format = format;
            desc.width = width;
            desc.height = height;
            desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_STORAGE;
            desc.name = name;

            Image *image = Image::Create(desc);
            image->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
            image->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, 0);
            return image;
        }

        void MakeWritable(CommandBuffer *cmd, Image *image)
        {
            ImageBarrierInfo barrier{};
            barrier.image = image;
            barrier.layout = PE_IMAGE_LAYOUT_GENERAL;
            barrier.stageFlags = PE_STAGE_COMPUTE_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_WRITE;
            cmd->ImageBarrier(barrier);
        }

        void RebuildStage(std::shared_ptr<PassInfo> &info, const char *name, const char *shader)
        {
            EnsurePassInfo(info);
            RebuildComputePass(*info, name, shader, {});
        }

        void DispatchStage(CommandBuffer *cmd, PassInfo &info, const DOFPushConstants &pc, uint32_t groupsX, uint32_t groupsY)
        {
            cmd->BindPipeline(info);
            cmd->SetConstants(pc);
            cmd->PushConstants();
            cmd->Dispatch(groupsX, groupsY, 1);
        }

        void DestroyComputePassInfo(std::shared_ptr<PassInfo> &info)
        {
            if (!info)
                return;

            Shader::Destroy(info->pCompShader);
            info.reset();
        }
    } // namespace

    std::string DOFQualityDetail(const PostProcessProfile &pp)
    {
        return std::to_string(EffectiveDofSamples(pp)) + " outer taps";
    }

    void DOFPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_displayRT = rs->GetRenderTarget("hdrDisplay");
        m_depth = rs->GetDepthStencilTarget("depthStencil");
        m_transparentDepth = rs->GetRenderTarget("transparentDepth"); // OpenPBR scenes only
        m_opaqueDepth = rs->GetRenderTarget("opaqueDepth");           // with it: the depth before the forward draws

        // Pass-owned, at the display's size: the frame packed with inverse depth, and each tile's largest blur before
        // and after spreading it over the blur cap.
        const uint32_t width = m_displayRT->GetWidth();
        const uint32_t height = m_displayRT->GetHeight();
        const uint32_t tilesX = DivideRoundUp(width, kTileSize);
        const uint32_t tilesY = DivideRoundUp(height, kTileSize);
        m_packed = CreateStorageImage("dofPacked", PE_FORMAT_R16G16B16A16_SFLOAT, width, height);
        m_tiles = CreateStorageImage("dofTiles", PE_FORMAT_R32_SFLOAT, tilesX, tilesY);
        m_halfGather = CreateStorageImage("dofHalfGather", PE_FORMAT_R16G16B16A16_SFLOAT,
                                          DivideRoundUp(width, 2u), DivideRoundUp(height, 2u));
        m_reach = CreateStorageImage("dofReach", PE_FORMAT_R32_SFLOAT, tilesX, tilesY);

        // Loaded: the gather writes colour only, and the display keeps its alpha.
        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_displayRT;
        m_attachments[0].loadOp = PE_LOAD_OP_LOAD;
    }

    void DOFPass::UpdatePassInfo()
    {
        RebuildStage(m_prepassInfo, "dof_prepass_pipeline", "Shaders/DepthOfField/DOFPrepassCS.hlsl");
        RebuildStage(m_gatherInfo, "dof_half_pipeline", "Shaders/DepthOfField/DOFGatherCS.hlsl");
        RebuildStage(m_dilateInfo, "dof_dilate_pipeline", "Shaders/DepthOfField/DOFTileDilateCS.hlsl");

        // Colour only: the packed frame's alpha holds depth, and the display target keeps its own.
        constexpr BlendState keepAlpha(false,
                                       PE_BLEND_FACTOR_ONE,
                                       PE_BLEND_FACTOR_ZERO,
                                       PE_BLEND_OP_ADD,
                                       PE_BLEND_FACTOR_ONE,
                                       PE_BLEND_FACTOR_ZERO,
                                       PE_BLEND_OP_ADD,
                                       PE_COLOR_COMPONENT_R | PE_COLOR_COMPONENT_G | PE_COLOR_COMPONENT_B);

        Shader *fragment = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/DepthOfField/DOFPS.hlsl",
                                           .entryPoint = "mainPS",
                                           .stage = PE_SHADER_STAGE_FRAGMENT});
        ConfigureFullscreenPass(*m_passInfo, "dof_pipeline", fragment, m_displayRT->GetFormat(), keepAlpha);
    }

    void DOFPass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void DOFPass::UpdateDescriptorSets()
    {
        if (!m_prepassInfo || !m_dilateInfo || !m_gatherInfo)
            return;

        Image *transparentDepth = m_transparentDepth ? m_transparentDepth : m_depth;
        Image *opaqueDepth = m_opaqueDepth ? m_opaqueDepth : m_depth;
        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            Descriptor *prepass = m_prepassInfo->GetDescriptors(i)[0];
            prepass->SetImageView(0, m_displayRT->GetSRV());
            prepass->SetImageView(1, m_depth->GetSRV());
            prepass->SetImageView(2, transparentDepth->GetSRV());
            prepass->SetImageView(3, m_packed->GetUAV(0));
            prepass->SetImageView(4, m_tiles->GetUAV(0));
            prepass->SetImageView(5, opaqueDepth->GetSRV());
            prepass->Update();

            Descriptor *dilate = m_dilateInfo->GetDescriptors(i)[0];
            dilate->SetImageView(0, m_tiles->GetUAV(0));
            dilate->SetImageView(1, m_reach->GetUAV(0));
            dilate->Update();

            Descriptor *gather = m_gatherInfo->GetDescriptors(i)[0];
            gather->SetImageView(0, m_packed->GetSRV());
            gather->SetImageView(1, m_reach->GetSRV());
            gather->SetImageView(2, m_halfGather->GetUAV(0));
            gather->Update();

            Descriptor *composite = m_passInfo->GetDescriptors(i)[0];
            composite->SetImageView(0, m_packed->GetSRV());
            composite->SetImageView(1, m_reach->GetSRV());
            composite->SetImageView(2, m_halfGather->GetSRV());
            composite->Update();
        }
    }

    void DOFPass::DeclareInputs(RGBuilder &builder)
    {
        builder.ReadCompute(m_depth);
    }

    void DOFPass::ExecutePass(CommandBuffer *cmd)
    {
        const DOFPushConstants pc = MakePushConstants(m_displayRT, m_transparentDepth);
        const bool hasLens = (pc.flags & kPerspective) != 0u;
        if (!hasLens || pc.blend <= 0.f)
            return;

        const uint32_t tilesX = m_tiles->GetWidth();
        const uint32_t tilesY = m_tiles->GetHeight();

        cmd->BeginDebugRegion("DOFPass");

        // Prepass. transparentDepth is not a graph read: its only writer, OpenPBRForwardPass, leaves the graph in
        // scenes without forward meshes, while the descriptor still needs the image readable.
        for (Image *source : {m_displayRT, m_transparentDepth, m_opaqueDepth})
        {
            if (source)
                MakeSampleable(cmd, source, PE_STAGE_COMPUTE_SHADER);
        }

        MakeWritable(cmd, m_packed);
        MakeWritable(cmd, m_tiles);
        DispatchStage(cmd, *m_prepassInfo, pc, tilesX, tilesY);

        // Dilate: the tiles stay storage images, so a memory barrier orders the read after the prepass's writes.
        MemoryBarrierInfo tilesWritten{};
        tilesWritten.srcStageMask = PE_STAGE_COMPUTE_SHADER;
        tilesWritten.srcAccessMask = PE_ACCESS_SHADER_WRITE;
        tilesWritten.dstStageMask = PE_STAGE_COMPUTE_SHADER;
        tilesWritten.dstAccessMask = PE_ACCESS_SHADER_READ;
        cmd->MemoryBarrier(tilesWritten);

        MakeWritable(cmd, m_reach);
        DispatchStage(cmd, *m_dilateInfo, pc, DivideRoundUp(tilesX, kDilateGroupSize), DivideRoundUp(tilesY, kDilateGroupSize));

        // Half-resolution gather, then the full-resolution composite into the display target.
        MakeSampleable(cmd, m_packed, PE_STAGE_COMPUTE_SHADER);
        MakeSampleable(cmd, m_reach, PE_STAGE_COMPUTE_SHADER);
        MakeWritable(cmd, m_halfGather);
        DispatchStage(cmd, *m_gatherInfo, pc, tilesX, tilesY);

        for (Image *source : {m_halfGather, m_packed, m_reach})
            MakeSampleable(cmd, source, PE_STAGE_FRAGMENT_SHADER);

        cmd->BeginPass(1, m_attachments.data(), "DOF");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetConstants(pc);
        cmd->PushConstants();
        DrawFullscreen(cmd, *m_displayRT);
        cmd->EndPass();

        cmd->EndDebugRegion();
    }

    void DOFPass::Resize(uint32_t width, uint32_t height)
    {
        DestroyImages();
        Init();
        UpdateDescriptorSets();
    }

    void DOFPass::Destroy()
    {
        DestroyImages();
        DestroyComputePassInfo(m_prepassInfo);
        DestroyComputePassInfo(m_dilateInfo);
        DestroyComputePassInfo(m_gatherInfo);
    }

    std::vector<PassInfo *> DOFPass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos{m_passInfo.get()};
        for (const auto &stage : {m_prepassInfo, m_dilateInfo, m_gatherInfo})
        {
            if (stage)
                passInfos.push_back(stage.get());
        }

        return passInfos;
    }

    void DOFPass::DestroyImages()
    {
        Image::Destroy(m_packed);
        Image::Destroy(m_tiles);
        Image::Destroy(m_halfGather);
        Image::Destroy(m_reach);
    }
} // namespace pe
