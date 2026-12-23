#include "ColorGradingPass.h"
#include "API/Descriptor.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/FullscreenPass.h"

namespace pe
{
    // Must match PushConstants_ColorGrading in Phasma/Runtime/RuntimeAssets/Shaders/Common/Structures.hlsl.
    // Each color triplet uses a 16-byte lane to match the HLSL float4 fields on Vulkan and DX12.
    struct ColorGradingPushConstants
    {
        float lift[4];
        float gamma[4];
        float gain[4];
        float saturation;
        float contrast;
        float intensity;
        float blend;
        float useMask;
        float lutBlend;
        float secondaryLutBlend;
        float pad;
    };
    static_assert(sizeof(ColorGradingPushConstants) == 80, "ColorGradingPushConstants must match HLSL PushConstants_ColorGrading");

    void ColorGradingPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_displayRT = rs->GetRenderTarget("display");
        m_frameImage = rs->CreateFSSampledImage(m_displayRT);

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_displayRT;
    }

    void ColorGradingPass::UpdatePassInfo()
    {
        Shader *fragment = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/ColorGrading/ColorGradingPS.hlsl",
                                           .entryPoint = "mainPS",
                                           .stage = PE_SHADER_STAGE_FRAGMENT});
        ConfigureFullscreenPass(*m_passInfo, "color_grading_pipeline", fragment, m_displayRT->GetFormat());
    }

    void ColorGradingPass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void ColorGradingPass::UpdateDescriptorSets()
    {
        // Binding 1 must always be valid; before a mask loads, the frame image stands in
        // (never sampled into the result while use_mask is 0).
        Image *mask = m_maskImage ? m_maskImage : m_frameImage;
        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            auto *DSet = m_passInfo->GetDescriptors(i)[0];
            DSet->SetImageView(0, m_frameImage->GetSRV(), m_frameImage->GetSampler());
            DSet->SetImageView(1, mask->GetSRV(), mask->GetSampler());
            for (int slot = 0; slot < 2; ++slot)
            {
                Image *lut = m_lutImage[slot] ? m_lutImage[slot] : m_frameImage;
                DSet->SetImageView(2 + slot, lut->GetSRV(), lut->GetSampler());
            }

            DSet->Update();
        }
    }

    void ColorGradingPass::Update()
    {
        // A cleared path keeps the cached mask bound (use_mask just drops to 0), so scripts can
        // pulse a mask on/off per frame; only a different non-empty path pays a real load.
        const std::string &path = ActivePostProcessProfile().color_grading_mask;
        if (!path.empty() && path != m_maskPath)
            LoadMask(path, -1);

        const auto &lut = ActivePostProcessProfile().color_grading_lut;
        const auto &second = ActivePostProcessBlend().secondaryLut;
        if (!lut.empty() && lut != m_lutPath[0] && lut != m_lutPath[1])
        {
            const bool keepFirst = second.empty() ? m_lutPath[1].empty() && !m_lutPath[0].empty()
                                                  : second == m_lutPath[0];
            LoadMask(lut, keepFirst ? 1 : 0);
        }

        if (!second.empty() && second != m_lutPath[0] && second != m_lutPath[1])
            LoadMask(second, lut == m_lutPath[0] ? 1 : 0);
    }

    void ColorGradingPass::LoadMask(const std::string &path, int lutSlot)
    {
        const bool lut = lutSlot >= 0;
        auto &cached = lut ? m_lutPath[lutSlot] : m_maskPath;
        Image *&image = lut ? m_lutImage[lutSlot] : m_maskImage;

        Queue *queue = RHII.GetMainQueue();
        if (!queue)
            return;

        cached = path;
        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        // ponytail: grayscale PNG decoded as RGBA8, shader reads .r; switch to an R8 LoadRaw path
        // if mask VRAM ever matters.
        Image *mask = Image::LoadRGBA8(cmd, Path::ResolveAsset(path));
        cmd->End();
        if (mask)
        {
            queue->Submit(1, &cmd, nullptr, nullptr);
            cmd->Wait();

            if (lut)
            {
                const auto n = mask->GetHeight();
                if (n < 2 || mask->GetWidth() != n * n)
                {
                    PE_WARN("[ColorGrading] expected N*N by N LUT strip: %s", path.c_str());
                    Image::Destroy(mask);
                    mask = nullptr;
                }
            }
        }

        if (mask)
        {
            // Screen masks must not interpolate with the opposite edge when magnified.
            Sampler *original = mask->GetSampler();
            SamplerDesc desc = original->GetDesc();
            desc.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            desc.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            if (lut)
            {
                desc.anisotropyEnable = false;
                desc.mipLodBias = 0.f;
                desc.maxLod = 0.f;
            }

            mask->SetSampler(Sampler::Create(desc));
            Sampler::Destroy(original);
        }
        else
        {
            PE_WARN("[ColorGrading] mask or LUT failed to load: %s", path.c_str());
        }
        cmd->Return();

        // Rare (a new mask path, usually once per scene): drain the GPU so no in-flight frame
        // still references the old binding, then rewrite all descriptor sets.
        RHII.WaitDeviceIdle();
        Image::Destroy(image);
        image = mask;
        UpdateDescriptorSets();
    }

    void ColorGradingPass::ExecutePass(CommandBuffer *cmd)
    {
        const auto &gSettings = ActivePostProcessProfile();
        const auto &blend = ActivePostProcessBlend();
        if (gSettings.color_grading_intensity <= 0.f || blend.color_grading <= 0.f)
            return;

        cmd->BeginDebugRegion("ColorGradingPass");
        CopyForSampling(cmd, m_displayRT, m_frameImage);

        ColorGradingPushConstants pc{};
        pc.lift[0] = gSettings.color_grading_lift_r;
        pc.lift[1] = gSettings.color_grading_lift_g;
        pc.lift[2] = gSettings.color_grading_lift_b;
        pc.lift[3] = 0.0f;
        pc.gamma[0] = gSettings.color_grading_gamma_r;
        pc.gamma[1] = gSettings.color_grading_gamma_g;
        pc.gamma[2] = gSettings.color_grading_gamma_b;
        pc.gamma[3] = 1.0f;
        pc.gain[0] = gSettings.color_grading_gain_r;
        pc.gain[1] = gSettings.color_grading_gain_g;
        pc.gain[2] = gSettings.color_grading_gain_b;
        pc.gain[3] = 1.0f;
        pc.saturation = gSettings.color_grading_saturation;
        pc.contrast = gSettings.color_grading_contrast;
        pc.intensity = gSettings.color_grading_intensity;
        pc.blend = blend.color_grading;
        for (int slot = 0; slot < 2; ++slot)
        {
            if (!m_lutImage[slot])
                continue;

            float &weight = slot == 0 ? pc.lutBlend : pc.secondaryLutBlend;
            if (m_lutPath[slot] == gSettings.color_grading_lut)
                weight = gSettings.color_grading_lut_blend;
            else if (m_lutPath[slot] == blend.secondaryLut)
                weight = blend.secondaryLutBlend;
        }

        pc.useMask = m_maskImage && !gSettings.color_grading_mask.empty() ? 1.0f : 0.0f;

        cmd->BeginPass(1, m_attachments.data(), "ColorGrading");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetConstants(pc);
        cmd->PushConstants();
        DrawFullscreen(cmd, *m_displayRT);
        cmd->EndPass();

        cmd->EndDebugRegion();
    }

    void ColorGradingPass::Resize(uint32_t width, uint32_t height)
    {
        Image::Destroy(m_frameImage);
        Init();
        UpdateDescriptorSets();
    }

    void ColorGradingPass::Destroy()
    {
        Image::Destroy(m_frameImage);
        Image::Destroy(m_maskImage);
        m_maskPath.clear();
        for (int slot = 0; slot < 2; ++slot)
        {
            Image::Destroy(m_lutImage[slot]);
            m_lutPath[slot].clear();
        }
    }
} // namespace pe
