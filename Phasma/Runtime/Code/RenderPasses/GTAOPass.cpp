#include "GTAOPass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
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
        struct GTAOUniformData
        {
            mat4 invProjection;
            mat4 normalsToView;
            mat4 invView;
            vec4 framebuffer;     // working (half-res) size: xy = size, zw = 1 / size
            vec4 fullFramebuffer; // full-res size: xy = size, zw = 1 / size
            vec4 uvToView;
            vec4 params;
            vec4 misc;
            vec4 temporal; // x = temporalIndex, y = bentNormalsEnabled
        };

        struct GTAOReducePushConstants
        {
            uint32_t dstWidth;
            uint32_t dstHeight;
            uint32_t srcWidth;
            uint32_t srcHeight;
            float radius;
        };

        constexpr uint32_t kGroupSize = 8;
        constexpr uint32_t kMaxPyramidMips = 4;

        uint32_t DivideRoundUp(uint32_t value, uint32_t divisor)
        {
            return (value + divisor - 1u) / divisor;
        }

        uint32_t MipDim(uint32_t base, uint32_t mip)
        {
            return std::max(1u, base >> mip);
        }

        void Barrier(CommandBuffer *cmd, Image *image, PeImageLayout layout, PeBarrierSync stage, PeBarrierAccess access)
        {
            ImageBarrierInfo barrier{};
            barrier.image = image;
            barrier.layout = layout;
            barrier.stageFlags = stage;
            barrier.accessMask = access;
            cmd->ImageBarrier(barrier);
        }

        void ReadBarrier(CommandBuffer *cmd, Image *image, PeBarrierSync stage)
        {
            Barrier(cmd, image, PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, stage, PE_ACCESS_SHADER_SAMPLED_READ);
        }

        void WriteBarrier(CommandBuffer *cmd, Image *image)
        {
            Barrier(cmd, image, PE_IMAGE_LAYOUT_GENERAL, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_WRITE);
        }

        Image *CreateInternalImage(const char *name, ::PeFormat format, uint32_t width, uint32_t height, uint32_t mipLevels)
        {
            ImageDesc desc{};
            desc.format = format;
            desc.width = width;
            desc.height = height;
            desc.mipLevels = mipLevels;
            desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_STORAGE;
            desc.name = name;

            Image *image = Image::Create(desc);
            image->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);

            for (uint32_t mip = 0; mip < mipLevels; ++mip)
                image->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, mip);

            return image;
        }

        void UpdateComputePassInfo(const std::shared_ptr<PassInfo> &info,
                                   const char *name,
                                   std::vector<Define> defines)
        {
            if (SceneUsesWebProfile())
                defines.push_back(Define{"PE_WEB_PROFILE", "1"});

            info->name = name;
            info->pCompShader = Shader::Create({
                .sourcePath = Path::RuntimeAssets + "Shaders/Compute/GTAOCS.hlsl",
                .entryPoint = "mainCS",
                .stage = PE_SHADER_STAGE_COMPUTE,
                .defines = std::move(defines),
            });
            info->Update();
        }

        void DestroyComputePassInfo(std::shared_ptr<PassInfo> &info)
        {
            if (!info)
                return;

            Shader::Destroy(info->pCompShader);
            info.reset();
        }

        // Horizon slices and steps per slice; High is the gtao_slices / gtao_steps default.
        constexpr int kGtaoPresetSlices[] = {1, 2, 3, 8};
        constexpr int kGtaoPresetSteps[] = {2, 2, 3, 4};

        std::pair<int, int> EffectiveGtaoSlicesSteps(const PostProcessProfile &pp)
        {
            const QualityTier tier = ResolveQualityTier(pp.gtao_quality);
            if (tier == QualityTier::Custom)
                return {std::clamp(pp.gtao_slices, 1, 16), std::clamp(pp.gtao_steps, 1, 16)};

            const int index = static_cast<int>(tier);
            return {kGtaoPresetSlices[index], kGtaoPresetSteps[index]};
        }

        vec4 ComputeUvToView(const mat4 &invProj, bool isOrtho)
        {
            auto unprojectCorner = [&](float ndcX, float ndcY) -> vec4
            {
                vec4 p = invProj * vec4(ndcX, ndcY, 1.0f, 1.0f);
                if (std::abs(p.w) > 1e-7f)
                    p /= p.w;

                return p;
            };

            const vec4 p00 = unprojectCorner(-1.0f, -1.0f);
            const vec4 p10 = unprojectCorner(1.0f, -1.0f);
            const vec4 p01 = unprojectCorner(-1.0f, 1.0f);

            if (isOrtho)
                return vec4(p10.x - p00.x, p01.y - p00.y, p00.x, p00.y);

            auto projectRay = [](const vec4 &p) -> vec2
            {
                const float z = std::abs(p.z) > 1e-7f ? p.z : 1e-7f;
                return vec2(p.x / z, p.y / z);
            };

            const vec2 r00 = projectRay(p00);
            const vec2 r10 = projectRay(p10);
            const vec2 r01 = projectRay(p01);

            return vec4(r10.x - r00.x, r01.y - r00.y, r00.x, r00.y);
        }
    } // namespace

    std::string GTAOQualityDetail(const PostProcessProfile &pp)
    {
        const auto [slices, steps] = EffectiveGtaoSlicesSteps(pp);
        return std::to_string(slices) + " slices x " + std::to_string(steps) + " steps";
    }

    void GTAOPass::Init()
    {
        if (!m_depthCopyPassInfo)
            m_depthCopyPassInfo = std::make_shared<PassInfo>();

        if (!m_depthReducePassInfo)
            m_depthReducePassInfo = std::make_shared<PassInfo>();

        if (!m_denoisePassInfo)
            m_denoisePassInfo = std::make_shared<PassInfo>();

        if (!m_upsamplePassInfo)
            m_upsamplePassInfo = std::make_shared<PassInfo>();

        AcquireTargets();
        m_uniforms.resize(RHII.GetFrameSlotCount(), nullptr);
    }

    void GTAOPass::AcquireTargets()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        m_gtaoRT = rs->GetRenderTarget("gtao");
        if (!m_gtaoRT)
            m_gtaoRT = rs->CreateRenderTarget("gtao", PE_FORMAT_R8G8B8A8_UNORM);

        m_normalRT = rs->GetRenderTarget("normal");
        m_depth = rs->GetDepthStencilTarget("depthStencil");

        CreateInternalTargets();
    }

    void GTAOPass::CreateInternalTargets()
    {
        if (!m_gtaoRT)
            return;

        // Heavy horizon integration and separable bilateral denoise run at half resolution
        // (quarter pixel count, matching SSAOPass), followed by a full-res bilateral upsample.
        const uint32_t halfW = std::max(1u, (m_gtaoRT->GetWidth() + 1u) / 2u);
        const uint32_t halfH = std::max(1u, (m_gtaoRT->GetHeight() + 1u) / 2u);
        const uint32_t mipLevels = std::min(kMaxPyramidMips, Image::CalculateMips(halfW, halfH));

        const bool pyramidOk = m_depthPyramid &&
                               m_depthPyramid->GetWidth() == halfW &&
                               m_depthPyramid->GetHeight() == halfH &&
                               m_depthPyramid->GetMipLevels() == mipLevels;
        const bool rawOk = m_rawRT && m_rawRT->GetWidth() == halfW && m_rawRT->GetHeight() == halfH;
        const bool blurOk = m_blurRT && m_blurRT->GetWidth() == halfW && m_blurRT->GetHeight() == halfH;

        if (pyramidOk && rawOk && blurOk)
            return;

        DestroyInternalTargets();

        const ::PeFormat depthFormat = SceneUsesWebProfile() ? PE_FORMAT_R32_SFLOAT : PE_FORMAT_R16_SFLOAT;
        m_depthPyramid = CreateInternalImage("gtaoDepthPyramid", depthFormat, halfW, halfH, mipLevels);
        m_rawRT = CreateInternalImage("gtaoRaw", PE_FORMAT_R16G16B16A16_SFLOAT, halfW, halfH, 1);
        m_blurRT = CreateInternalImage("gtaoBlur", PE_FORMAT_R16G16B16A16_SFLOAT, halfW, halfH, 1);
    }

    void GTAOPass::DestroyInternalTargets()
    {
        Image::Destroy(m_depthPyramid);
        Image::Destroy(m_rawRT);
        Image::Destroy(m_blurRT);
    }

    void GTAOPass::DestroyReduceDescriptors()
    {
        for (Descriptor *set : m_reduceSets)
            Descriptor::Destroy(set);

        m_reduceSets.clear();
    }

    void GTAOPass::UpdatePassInfo()
    {
        UpdateComputePassInfo(m_depthCopyPassInfo, "GTAODepthCopy_pipeline", {Define{"GTAO_DEPTH_COPY_PASS", "1"}});
        UpdateComputePassInfo(m_depthReducePassInfo, "GTAODepthReduce_pipeline", {Define{"GTAO_DEPTH_REDUCE_PASS", "1"}});
        UpdateComputePassInfo(m_passInfo, "GTAO_pipeline", {});
        UpdateComputePassInfo(m_denoisePassInfo, "GTAODenoise_pipeline", {Define{"GTAO_DENOISE_PASS", "1"}});
        UpdateComputePassInfo(m_upsamplePassInfo, "GTAOUpsample_pipeline", {Define{"GTAO_UPSAMPLE_PASS", "1"}});
        DestroyReduceDescriptors();
    }

    void GTAOPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;

        m_uniforms.resize(RHII.GetFrameSlotCount(), nullptr);
        for (Buffer *&uniform : m_uniforms)
        {
            if (uniform)
                continue;

            uniform = Buffer::Create({
                .size = RHII.AlignUniform(sizeof(GTAOUniformData)),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "GTAO_uniform_buffer",
            });
            uniform->Map();
            uniform->Zero();
            uniform->Flush();
            uniform->Unmap();
        }

        UpdateDescriptorSets();
    }

    void GTAOPass::UpdateDescriptorSets()
    {
        if (!m_depth || !m_normalRT || !m_depthPyramid || !m_rawRT || !m_blurRT || !m_gtaoRT ||
            m_uniforms.size() != RHII.GetFrameSlotCount())
            return;

        const uint32_t mips = m_depthPyramid->GetMipLevels();
        const uint32_t reduceCount = mips > 1 ? mips - 1 : 0;

        if (reduceCount > 0 && m_depthReducePassInfo && !m_depthReducePassInfo->GetDescriptors(0).empty())
        {
            const std::vector<DescriptorBindingInfo> &reduceBindings =
                m_depthReducePassInfo->GetDescriptors(0)[0]->GetBindingInfos();

            if (m_reduceSets.size() != reduceCount)
            {
                DestroyReduceDescriptors();
                m_reduceSets.resize(reduceCount, nullptr);
                for (uint32_t i = 0; i < reduceCount; ++i)
                {
                    m_reduceSets[i] = Descriptor::Create(reduceBindings,
                                                         PE_SHADER_STAGE_COMPUTE,
                                                         false,
                                                         "GTAODepthReduce_descriptor_" + std::to_string(i));
                }
            }

            for (uint32_t i = 0; i < reduceCount; ++i)
            {
                m_reduceSets[i]->SetImageView(0, m_depthPyramid->GetUAV(i));
                m_reduceSets[i]->SetImageView(1, m_depthPyramid->GetUAV(i + 1));
                m_reduceSets[i]->Update();
            }
        }
        else if (reduceCount == 0)
        {
            DestroyReduceDescriptors();
        }

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); ++i)
        {
            if (!m_uniforms[i])
                continue;

            if (m_depthCopyPassInfo && !m_depthCopyPassInfo->GetDescriptors(i).empty())
            {
                Descriptor *dset = m_depthCopyPassInfo->GetDescriptors(i)[0];
                dset->SetImageView(0, m_depth->GetSRV());
                dset->SetImageView(1, m_depthPyramid->GetUAV(0));
                dset->SetBuffer(2, m_uniforms[i]);
                dset->Update();
            }

            if (m_passInfo && !m_passInfo->GetDescriptors(i).empty())
            {
                Descriptor *dset = m_passInfo->GetDescriptors(i)[0];
                dset->SetImageView(0, m_depthPyramid->GetSRV());
                dset->SetImageView(1, m_normalRT->GetSRV());
                dset->SetImageView(2, m_rawRT->GetUAV(0));
                dset->SetBuffer(3, m_uniforms[i]);
                dset->Update();
            }

            if (m_denoisePassInfo && !m_denoisePassInfo->GetDescriptors(i).empty())
            {
                Descriptor *dset = m_denoisePassInfo->GetDescriptors(i)[0];
                dset->SetImageView(0, m_rawRT->GetSRV());
                dset->SetImageView(1, m_depthPyramid->GetSRV());
                dset->SetImageView(2, m_normalRT->GetSRV());
                dset->SetImageView(3, m_blurRT->GetUAV(0));
                dset->SetBuffer(4, m_uniforms[i]);
                dset->Update();
            }

            if (m_upsamplePassInfo && !m_upsamplePassInfo->GetDescriptors(i).empty())
            {
                Descriptor *dset = m_upsamplePassInfo->GetDescriptors(i)[0];
                dset->SetImageView(0, m_blurRT->GetSRV());
                dset->SetImageView(1, m_depthPyramid->GetSRV());
                dset->SetImageView(2, m_depth->GetSRV());
                dset->SetImageView(3, m_normalRT->GetSRV());
                dset->SetImageView(4, m_gtaoRT->GetUAV(0));
                dset->SetBuffer(5, m_uniforms[i]);
                dset->Update();
            }
        }
    }

    void GTAOPass::Update()
    {
        auto &gSettings = ActivePostProcessProfile();
        if (!gSettings.gtao || m_uniforms.empty() || !m_gtaoRT || !m_depthPyramid)
            return;

        Scene *scene = GetActiveScene();
        Camera *camera = scene ? scene->GetActiveCamera() : nullptr;
        if (!camera)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        if (frame >= m_uniforms.size() || !m_uniforms[frame])
            return;

        const mat4 invProj = camera->GetInvProjection();
        const bool isOrtho = camera->IsOrthographic();

        const float fullW = std::max(m_gtaoRT->GetWidth_f(), 1.0f);
        const float fullH = std::max(m_gtaoRT->GetHeight_f(), 1.0f);
        const float halfW = std::max(m_depthPyramid->GetWidth_f(), 1.0f);
        const float halfH = std::max(m_depthPyramid->GetHeight_f(), 1.0f);
        const float gtaoBlend = std::clamp(ActivePostProcessBlend().gtao, 0.0f, 1.0f);
        const float radius = std::max(gSettings.gtao_radius, 0.001f);
        const float falloff = std::clamp(gSettings.gtao_falloff, 0.05f, 0.99f);
        const float intensity = std::max(gSettings.gtao_intensity, 0.0f) * gtaoBlend;
        const float power = std::max(gSettings.gtao_power, 0.001f);
        const auto [sliceCount, stepCount] = EffectiveGtaoSlicesSteps(gSettings);
        const float slices = static_cast<float>(sliceCount);
        const float steps = static_cast<float>(stepCount);
        const uint32_t mips = m_depthPyramid->GetMipLevels();
        const float maxMip = static_cast<float>(mips > 0 ? mips - 1 : 0);
        const float temporalIndex = gSettings.taa ? static_cast<float>(RHII.GetFrameCounter() % 64u) : 0.0f;

        GTAOUniformData data{};
        data.invProjection = invProj;
        data.normalsToView = camera->GetView();
        data.invView = camera->GetInvView();
        data.framebuffer = vec4(halfW, halfH, 1.0f / halfW, 1.0f / halfH);
        data.fullFramebuffer = vec4(fullW, fullH, 1.0f / fullW, 1.0f / fullH);
        data.uvToView = ComputeUvToView(invProj, isOrtho);
        data.params = vec4(radius, falloff, intensity, power);
        data.misc = vec4(slices, steps, maxMip, isOrtho ? 1.0f : 0.0f);
        data.temporal = vec4(temporalIndex, gSettings.gtao_bent_normals ? 1.0f : 0.0f, m_depth->GetClearColor().x, 0.0f);

        BufferRange range{};
        range.data = &data;
        range.size = sizeof(data);
        range.offset = 0;
        m_uniforms[frame]->Copy(1, &range, false);
    }

    void GTAOPass::DeclareInputs(RGBuilder &builder)
    {
        builder.ReadCompute(m_normalRT);
        builder.ReadCompute(m_depth);
        builder.WriteCompute(m_gtaoRT);
    }

    void GTAOPass::DeclareOutputs(RGBuilder &builder)
    {
        builder.OutputCustom(m_gtaoRT,
                             PE_IMAGE_LAYOUT_GENERAL,
                             PE_STAGE_COMPUTE_SHADER,
                             PE_ACCESS_SHADER_WRITE);
    }

    void GTAOPass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_gtaoRT || !m_depthPyramid || !m_rawRT || !m_blurRT || !m_depth || !m_normalRT ||
            !m_depthCopyPassInfo || !m_depthReducePassInfo || !m_denoisePassInfo || !m_upsamplePassInfo)
            return;

        const uint32_t halfW = m_depthPyramid->GetWidth();
        const uint32_t halfH = m_depthPyramid->GetHeight();
        const uint32_t halfGroupX = DivideRoundUp(halfW, kGroupSize);
        const uint32_t halfGroupY = DivideRoundUp(halfH, kGroupSize);
        const uint32_t mips = m_depthPyramid->GetMipLevels();
        const float radius = std::max(ActivePostProcessProfile().gtao_radius, 0.001f);

        MemoryBarrierInfo uavBarrier{};
        uavBarrier.srcAccessMask = PE_ACCESS_SHADER_WRITE;
        uavBarrier.dstAccessMask = PE_ACCESS_SHADER_READ;
        uavBarrier.srcStageMask = PE_STAGE_COMPUTE_SHADER;
        uavBarrier.dstStageMask = PE_STAGE_COMPUTE_SHADER;

        cmd->BeginDebugRegion("GTAOPass");

        // 1. Copy hardware reverse-Z depth to positive linear view-Z in half-res mip 0.
        cmd->BeginDebugRegion("GTAO_DepthCopy");
        WriteBarrier(cmd, m_depthPyramid);
        cmd->BindPipeline(*m_depthCopyPassInfo);
        cmd->Dispatch(halfGroupX, halfGroupY, 1);
        cmd->EndDebugRegion();

        // 2. Build foreground-preserving depth prefilter pyramid (mips 1..N-1).
        if (mips > 1 && m_reduceSets.size() == mips - 1)
        {
            cmd->BeginDebugRegion("GTAO_DepthReduce");
            cmd->BindPipeline(*m_depthReducePassInfo, false);
            for (uint32_t mip = 1; mip < mips; ++mip)
            {
                const uint32_t dstW = MipDim(halfW, mip);
                const uint32_t dstH = MipDim(halfH, mip);
                const uint32_t srcW = MipDim(halfW, mip - 1);
                const uint32_t srcH = MipDim(halfH, mip - 1);

                cmd->MemoryBarrier(uavBarrier);
                cmd->BindDescriptors(1, &m_reduceSets[mip - 1]);

                GTAOReducePushConstants pc{dstW, dstH, srcW, srcH, radius};
                cmd->SetConstants(pc);
                cmd->PushConstants();
                cmd->Dispatch(DivideRoundUp(dstW, kGroupSize), DivideRoundUp(dstH, kGroupSize), 1);
            }
            cmd->EndDebugRegion();
        }

        // 3. Transition depth pyramid for sampled reads and run half-res horizon integration.
        cmd->BeginDebugRegion("GTAO_Main");
        ReadBarrier(cmd, m_depthPyramid, PE_STAGE_COMPUTE_SHADER);
        WriteBarrier(cmd, m_rawRT);
        cmd->BindPipeline(*m_passInfo);
        cmd->Dispatch(halfGroupX, halfGroupY, 1);
        cmd->EndDebugRegion();

        // 4. Single-pass LDS-cached separable 5x5 joint bilateral denoise at half-res (rawRT -> blurRT).
        cmd->BeginDebugRegion("GTAO_Denoise");
        ReadBarrier(cmd, m_rawRT, PE_STAGE_COMPUTE_SHADER);
        WriteBarrier(cmd, m_blurRT);
        cmd->BindPipeline(*m_denoisePassInfo);
        cmd->Dispatch(halfGroupX, halfGroupY, 1);
        cmd->EndDebugRegion();

        // 5. LDS-cached 2x2-quad full-res bilateral upsample + curve + bent normal pack (blurRT -> gtaoRT).
        cmd->BeginDebugRegion("GTAO_Upsample");
        ReadBarrier(cmd, m_blurRT, PE_STAGE_COMPUTE_SHADER);
        cmd->BindPipeline(*m_upsamplePassInfo);
        cmd->Dispatch(halfGroupX, halfGroupY, 1);
        cmd->EndDebugRegion();

        cmd->EndDebugRegion();
    }

    void GTAOPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

        AcquireTargets();
        UpdateDescriptorSets();
    }

    void GTAOPass::Destroy()
    {
        DestroyReduceDescriptors();

        for (Buffer *&uniform : m_uniforms)
            Buffer::Destroy(uniform);
        m_uniforms.clear();

        if (m_passInfo)
            Shader::Destroy(m_passInfo->pCompShader);

        DestroyComputePassInfo(m_depthCopyPassInfo);
        DestroyComputePassInfo(m_depthReducePassInfo);
        DestroyComputePassInfo(m_denoisePassInfo);
        DestroyComputePassInfo(m_upsamplePassInfo);

        DestroyInternalTargets();

        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
            rs->DestroyRenderTarget("gtao");

        m_gtaoRT = nullptr;
        m_normalRT = nullptr;
        m_depth = nullptr;
    }

    std::vector<PassInfo *> GTAOPass::GetPassInfos() noexcept
    {
        return {
            m_depthCopyPassInfo.get(),
            m_depthReducePassInfo.get(),
            m_passInfo.get(),
            m_denoisePassInfo.get(),
            m_upsamplePassInfo.get(),
        };
    }
} // namespace pe
