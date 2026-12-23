#include "HiZPyramid.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/PassInfoUtils.h"

namespace pe
{
    namespace
    {
        constexpr const char *kPyramidShader = "Shaders/Compute/DepthPyramidCS.hlsl";
        constexpr uint32_t kGroupSize = 8; // numthreads in DepthPyramidCS.hlsl

        uint32_t MipDim(uint32_t base, uint32_t mip)
        {
            return std::max(1u, base >> mip);
        }

        void DispatchReduction(CommandBuffer *cmd, uint32_t dstW, uint32_t dstH, uint32_t srcW, uint32_t srcH)
        {
            struct DepthPyramidPushConstants
            {
                uint32_t dstWidth;
                uint32_t dstHeight;
                uint32_t srcWidth;
                uint32_t srcHeight;
            } constants{dstW, dstH, srcW, srcH};

            cmd->SetConstants(constants);
            cmd->PushConstants();
            cmd->Dispatch((dstW + kGroupSize - 1) / kGroupSize, (dstH + kGroupSize - 1) / kGroupSize, 1);
        }

        Descriptor *CreateReductionSet(PeDescriptorType sourceType, PeImageLayout sourceLayout, const std::string &name)
        {
            std::vector<DescriptorBindingInfo> bindings(2);
            bindings[0].binding = 0;
            bindings[0].type = sourceType;
            bindings[0].imageLayout = sourceLayout;
            bindings[1].binding = 1;
            bindings[1].type = PE_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            bindings[1].imageLayout = PE_IMAGE_LAYOUT_GENERAL;
            return Descriptor::Create(bindings, PE_SHADER_STAGE_COMPUTE, false, name);
        }

        void SetReductionViews(Descriptor &set, ImageView *source, ImageView *destination)
        {
            set.SetImageView(0, source);
            set.SetImageView(1, destination);
            set.Update();
        }
    } // namespace

    void HiZPyramid::RebuildPipelines(PassInfo &copyPass, PassInfo &reducePass, const std::string &namePrefix)
    {
        RebuildComputePass(reducePass, namePrefix + "Reduce_pipeline", kPyramidShader, {});
        RebuildComputePass(copyPass, namePrefix + "Copy_pipeline", kPyramidShader, {Define{"PYRAMID_FROM_DEPTH", "1"}});
    }

    void HiZPyramid::Acquire(const char *name)
    {
        SceneRendererHost &host = RequireActiveSceneRendererHost();
        m_image = host.GetRenderTarget(name);
        if (!m_image)
        {
            m_image = host.CreateRenderTarget(name,
                                              PE_FORMAT_R32_SFLOAT,
                                              PE_IMAGE_USAGE_STORAGE | PE_IMAGE_USAGE_SAMPLED,
                                              true, // useRenderTargetScale (match depth)
                                              true, // useMips (full Hi-Z chain)
                                              Color::Transparent);
        }

        for (uint32_t mip = 0; mip < m_image->GetMipLevels(); ++mip)
        {
            if (!m_image->HasUAV(mip))
                m_image->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, mip);
        }
    }

    void HiZPyramid::UpdateDescriptors(Image *depth, const std::string &name)
    {
        if (!m_image || !depth)
        {
            DestroyDescriptors();
            return;
        }

        const uint32_t mips = m_image->GetMipLevels();
        const uint32_t reduceCount = mips > 0 ? mips - 1 : 0;
        if (!m_copySet || m_reduceSets.size() != reduceCount)
        {
            DestroyDescriptors();

            m_copySet = CreateReductionSet(PE_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                           PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                           name + "Copy_descriptor");
            for (uint32_t i = 0; i < reduceCount; ++i)
            {
                m_reduceSets.push_back(CreateReductionSet(PE_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                          PE_IMAGE_LAYOUT_GENERAL,
                                                          name + "Reduce_descriptor_" + std::to_string(i)));
            }
        }

        SetReductionViews(*m_copySet, depth->GetSRV(), m_image->GetUAV(0));
        for (uint32_t i = 0; i < reduceCount; ++i)
            SetReductionViews(*m_reduceSets[i], m_image->GetUAV(i), m_image->GetUAV(i + 1));
    }

    void HiZPyramid::DestroyDescriptors()
    {
        Descriptor::Destroy(m_copySet); // also nulls the pointer

        for (Descriptor *set : m_reduceSets)
            Descriptor::Destroy(set);

        m_reduceSets.clear();
    }

    void HiZPyramid::Build(CommandBuffer *cmd, const Image &depth, PassInfo &copyPass, PassInfo &reducePass)
    {
        const uint32_t mips = m_image->GetMipLevels();
        const uint32_t baseW = m_image->GetWidth();
        const uint32_t baseH = m_image->GetHeight();

        cmd->BindPipeline(copyPass, false);
        cmd->BindDescriptors(1, &m_copySet);
        DispatchReduction(cmd, baseW, baseH, depth.GetWidth(), depth.GetHeight());

        if (mips > 1)
            cmd->BindPipeline(reducePass, false);

        MemoryBarrierInfo previousLevelWritten{};
        previousLevelWritten.srcStageMask = PE_STAGE_COMPUTE_SHADER;
        previousLevelWritten.srcAccessMask = PE_ACCESS_SHADER_WRITE;
        previousLevelWritten.dstStageMask = PE_STAGE_COMPUTE_SHADER;
        previousLevelWritten.dstAccessMask = PE_ACCESS_SHADER_READ;

        for (uint32_t mip = 1; mip < mips; ++mip)
        {
            cmd->MemoryBarrier(previousLevelWritten);
            cmd->BindDescriptors(1, &m_reduceSets[mip - 1]);
            DispatchReduction(cmd,
                              MipDim(baseW, mip),
                              MipDim(baseH, mip),
                              MipDim(baseW, mip - 1),
                              MipDim(baseH, mip - 1));
        }
    }
} // namespace pe
