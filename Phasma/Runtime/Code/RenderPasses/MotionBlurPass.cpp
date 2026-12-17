#include "MotionBlurPass.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Render/SceneRendererHost.h"

namespace pe
{
    namespace
    {
        Image *CreateBlurSource(Image &display)
        {
            ImageDesc desc{};
            desc.format = display.GetFormat();
            desc.width = display.GetWidth();
            desc.height = display.GetHeight();
            desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_TRANSFER_DST;
            desc.name = "MotionBlurSource";
            Image *image = Image::Create(desc);
            image->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);

            SamplerDesc sampler = Sampler::CreateInfoInit();
            sampler.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sampler.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            image->SetSampler(Sampler::Create(sampler, "MotionBlurSource_sampler"));
            return image;
        }

        // Taps along each pixel's velocity; High is the motion_blur_samples default. The shader clamps to 32.
        constexpr int kMotionBlurPresetSamples[] = {6, 10, 16, 24};

        int EffectiveMotionBlurSamples(const PostProcessProfile &pp)
        {
            const QualityTier tier = ResolveQualityTier(pp.motion_blur_quality);
            if (tier == QualityTier::Custom)
                return std::clamp(pp.motion_blur_samples, 1, 32);

            return kMotionBlurPresetSamples[static_cast<int>(tier)];
        }
    } // namespace

    std::string MotionBlurQualityDetail(const PostProcessProfile &pp)
    {
        const int samples = EffectiveMotionBlurSamples(pp);
        if (samples <= 1 || pp.motion_blur_strength <= 0.f || ActivePostProcessBlend().motion_blur <= 0.f)
            return "Scheduled; no blur at current samples, strength or blend";

        return std::to_string(samples) + " samples";
    }

    void MotionBlurPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_displayRT = rs->GetRenderTarget("hdrDisplay");
        m_velocityRT = rs->GetRenderTarget("velocity");
        m_depth = rs->GetDepthStencilTarget("depthStencil");

        m_frameImage = CreateBlurSource(*m_displayRT);

        if (m_velocityRT)
        {
            // MotionTilesCS reduces 64x64 velocity pixels per 16x16 workgroup.
            constexpr uint32_t tileSize = 64;
            ImageDesc desc{};
            desc.format = PE_FORMAT_R16G16B16A16_SFLOAT;
            desc.width = 2 * ((m_velocityRT->GetWidth() + tileSize - 1) / tileSize);
            desc.height = (m_velocityRT->GetHeight() + tileSize - 1) / tileSize;
            desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_STORAGE;
            desc.name = "MotionTiles";
            m_tiles = Image::Create(desc);
            m_tiles->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
            m_tiles->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, 0);
        }

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_displayRT;
    }

    void MotionBlurPass::UpdatePassInfo()
    {
        if (!m_tileInfo)
            m_tileInfo = std::make_shared<PassInfo>();

        m_tileInfo->name = "motionTiles_pipeline";
        m_tileInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/MotionBlur/MotionTilesCS.hlsl",
                                                  .entryPoint = "mainCS",
                                                  .stage = PE_SHADER_STAGE_COMPUTE,
                                                  .defines = std::vector<Define>{}});
        m_tileInfo->Update();

        m_passInfo->name = "motionBlur_pipeline";
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        m_passInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/MotionBlur/MotionBlurPS.hlsl", .entryPoint = "mainPS", .stage = PE_SHADER_STAGE_FRAGMENT, .defines = std::vector<Define>{}});
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->colorBlendAttachments = {BlendState::Default};
        m_passInfo->colorFormats = {m_displayRT->GetFormat()};
        m_passInfo->depthTestEnable = false;
        m_passInfo->depthWriteEnable = false;
        m_passInfo->stencilTestEnable = false;
        m_passInfo->Update();
    }

    void MotionBlurPass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void MotionBlurPass::UpdateDescriptorSets()
    {
        if (!m_frameImage || !m_depth || !m_velocityRT)
            return;

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); ++i)
        {
            auto *DSet = m_passInfo->GetDescriptors(i)[0];
            DSet->SetImageView(0, m_frameImage->GetSRV(), m_frameImage->GetSampler());
            DSet->SetImageView(1, m_depth->GetSRV(), m_depth->GetSampler());
            DSet->SetImageView(2, m_velocityRT->GetSRV(), m_velocityRT->GetSampler());
            DSet->SetImageView(3, m_tiles->GetSRV());
            DSet->Update();

            auto *tiles = m_tileInfo->GetDescriptors(i)[0];
            tiles->SetImageView(0, m_velocityRT->GetSRV());
            tiles->SetImageView(1, m_tiles->GetUAV(0));
            tiles->Update();
        }
    }

    void MotionBlurPass::DeclareInputs(RGBuilder &builder)
    {
        builder.Read(m_velocityRT);
        builder.Read(m_depth);
    }

    std::vector<PassInfo *> MotionBlurPass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> infos{m_passInfo.get()};
        if (m_tileInfo)
            infos.push_back(m_tileInfo.get());

        return infos;
    }

    void MotionBlurPass::BuildMotionTiles(CommandBuffer *cmd)
    {
        ImageBarrierInfo barrier{};
        barrier.image = m_velocityRT;
        barrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.stageFlags = PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
        cmd->ImageBarrier(barrier);

        barrier.image = m_tiles;
        barrier.layout = PE_IMAGE_LAYOUT_GENERAL;
        barrier.stageFlags = PE_STAGE_COMPUTE_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_WRITE;
        cmd->ImageBarrier(barrier);

        cmd->BindPipeline(*m_tileInfo);
        cmd->Dispatch(m_tiles->GetWidth() / 2, m_tiles->GetHeight(), 1);

        barrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
        cmd->ImageBarrier(barrier);
    }

    void MotionBlurPass::ExecutePass(CommandBuffer *cmd)
    {
        auto &gSettings = ActivePostProcessProfile();
        const float blend = ActivePostProcessBlend().motion_blur;
        const int samples = EffectiveMotionBlurSamples(gSettings);
        if (!m_velocityRT || samples <= 1 || gSettings.motion_blur_strength <= 0.f || blend <= 0.f)
            return;

        Camera *camera = GetActiveScene()->GetActiveCamera();

        // Match TAA's discontinuity rule; previous velocities cannot describe a cut.
        const uint32_t frame = RHII.GetFrameCounter();
        const bool continuous = camera == m_previousCamera &&
                                frame - m_previousFrame <= 1u &&
                                camera->IsOrthographic() == m_previousOrtho;
        const bool cut = !continuous || dot(camera->GetFront(), m_previousFront) < 0.866f;
        m_previousCamera = camera;
        m_previousFront = camera->GetFront();
        m_previousFrame = frame;
        m_previousOrtho = camera->IsOrthographic();
        if (cut)
            return;

        const mat4 skyReprojection = camera->GetSkyReprojection();

        ImageBarrierInfo frameBarrier{};
        frameBarrier.image = m_frameImage;
        frameBarrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        frameBarrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
        frameBarrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;

        cmd->BeginDebugRegion("MotionBlurPass");
        if (samples >= 16)
            BuildMotionTiles(cmd);
        else
        {
            frameBarrier.image = m_tiles;
            cmd->ImageBarrier(frameBarrier);
            frameBarrier.image = m_frameImage;
        }

        cmd->CopyImage(m_displayRT, m_frameImage);
        cmd->ImageBarrier(frameBarrier);

        cmd->BeginPass(1, m_attachments.data(), "MotionBlur");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetViewport(0.f, 0.f, m_displayRT->GetWidth_f(), m_displayRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_displayRT->GetWidth(), m_displayRT->GetHeight());
        cmd->SetConstantAt(0, 1.0f / (static_cast<float>(FrameTimer::Instance().GetDelta()) + FLT_EPSILON));
        cmd->SetConstantAt(1, gSettings.motion_blur_strength);
        cmd->SetConstantAt(2, samples);
        cmd->SetConstantAt(3, blend);
        cmd->SetConstantAt(4, skyReprojection);
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();

        cmd->EndDebugRegion();
    }

    void MotionBlurPass::Resize(uint32_t width, uint32_t height)
    {
        Image::Destroy(m_tiles);
        Image::Destroy(m_frameImage);
        Init();
        if (m_velocityRT)
            UpdateDescriptorSets();
    }

    void MotionBlurPass::Destroy()
    {
        if (m_tileInfo)
        {
            Shader::Destroy(m_tileInfo->pCompShader);
            m_tileInfo.reset();
        }

        Image::Destroy(m_tiles);
        Image::Destroy(m_frameImage);
    }
} // namespace pe
