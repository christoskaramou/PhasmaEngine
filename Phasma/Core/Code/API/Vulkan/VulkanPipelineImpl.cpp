#include "API/Vulkan/VulkanPipelineImpl.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/RHI.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/Helpers_Vulkan.h"
#include "API/RenderPass.h"
#include "API/Shader.h"
#include "API/Vulkan/VulkanDescriptorImpl.h"
#include "API/Vulkan/VulkanImageImpl.h"
#include "API/Vulkan/VulkanRenderPassImpl.h"
#include "API/Vulkan/VulkanRHITypeUtils.h"
#include "API/Vulkan/VulkanShaderImpl.h"

namespace pe
{
    namespace
    {
        VkDescriptorSetAndBindingMappingEXT HeapBindingMapping(
            uint32_t set, const DescriptorBindingInfo &binding, const VulkanHeapBinding &heapBinding)
        {
            VkDescriptorSetAndBindingMappingEXT mapping{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT};
            mapping.descriptorSet = set;
            mapping.firstBinding = binding.binding;
            mapping.bindingCount = 1;
            mapping.resourceMask = VK_SPIRV_RESOURCE_TYPE_ALL_EXT;
            const uint32_t pushOffset = VulkanHeapSetPushOffset + set * sizeof(VulkanHeapSetData);
            const bool indexedSamplers = binding.type == PE_DESCRIPTOR_TYPE_SAMPLER ||
                                         binding.type == PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            if (!indexedSamplers)
            {
                mapping.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;
                auto &source = mapping.sourceData.pushIndex;
                source.heapOffset = heapBinding.resourceOffset;
                source.pushOffset = pushOffset + offsetof(VulkanHeapSetData, resourceOffset);
                source.heapIndexStride = 1;
                source.heapArrayStride = heapBinding.resourceStride;
                return mapping;
            }

            mapping.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT;
            auto &source = mapping.sourceData.indirectIndexArray;
            source.pushOffset = pushOffset;
            source.addressOffset = heapBinding.indexOffset;
            source.heapIndexStride = 1;
            source.samplerPushOffset = source.pushOffset;
            source.samplerAddressOffset = heapBinding.samplerIndexOffset;
            source.samplerHeapIndexStride = 1;
            return mapping;
        }

        // Slang declares a combined binding as an OpTypeImage plus an OpTypeSampler ([[vk::combinedImageSampler]] is
        // ignored). The sampler* fields serve only OpTypeSampledImage, so a lone sampler would read the image table.
        VkDescriptorSetAndBindingMappingEXT SeparateSamplerMapping(VkDescriptorSetAndBindingMappingEXT combined)
        {
            auto &source = combined.sourceData.indirectIndexArray;
            combined.resourceMask = VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT;
            source.addressOffset = source.samplerAddressOffset;
            return combined;
        }
    } // namespace

    void VulkanPipelineImpl::ConfigureDescriptorHeap(vk::PipelineShaderStageCreateInfo *stages, uint32_t count)
    {
        if (!UsesVulkanDescriptorHeap())
            return;

        const auto &descriptors = m_info.GetDescriptors(0);
        const auto maxPushDataSize = VulkanRhi::Impl()->m_descriptorHeapProperties.maxPushDataSize;
        if (VulkanHeapSetPushOffset + descriptors.size() * sizeof(VulkanHeapSetData) > maxPushDataSize)
            return;

        for (uint32_t set = 0; set < descriptors.size(); ++set)
        {
            if (!descriptors[set])
                continue;

            const auto *layout = VulkanDescriptorLayoutImpl::From(descriptors[set]->GetLayout());
            if (!layout->m_heapLayout || !layout->m_heapLayout->supported)
                return;

            const auto &bindings = descriptors[set]->GetBindingInfos();
            for (uint32_t i = 0; i < bindings.size(); ++i)
            {
                const auto &heapBinding = layout->m_heapLayout->bindings[i];
                m_heapMappings.push_back(HeapBindingMapping(set, bindings[i], heapBinding));

                if (bindings[i].type == PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
                {
                    m_heapMappings.back().resourceMask &= ~VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT;
                    m_heapMappings.push_back(SeparateSamplerMapping(m_heapMappings.back()));
                }
            }
        }

        m_heapMappingInfo.sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT;
        m_heapMappingInfo.mappingCount = static_cast<uint32_t>(m_heapMappings.size());
        m_heapMappingInfo.pMappings = m_heapMappings.data();
        for (uint32_t i = 0; i < count; ++i)
            stages[i].pNext = &m_heapMappingInfo;

        m_heapPipelineFlags.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO;
        m_heapPipelineFlags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
        m_usesDescriptorHeap = true;
    }

    static vk::BlendFactor ToVulkanBlendFactor(PeBlendFactor factor)
    {
        switch (factor)
        {
        case PE_BLEND_FACTOR_ZERO:
            return vk::BlendFactor::eZero;
        case PE_BLEND_FACTOR_ONE:
            return vk::BlendFactor::eOne;
        case PE_BLEND_FACTOR_SRC_ALPHA:
            return vk::BlendFactor::eSrcAlpha;
        case PE_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
            return vk::BlendFactor::eOneMinusSrcAlpha;
        case PE_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
            return vk::BlendFactor::eOneMinusSrcColor;
        default:
            return vk::BlendFactor::eOne;
        }
    }

    static vk::BlendOp ToVulkanBlendOp(PeBlendOp op)
    {
        switch (op)
        {
        case PE_BLEND_OP_ADD:
            return vk::BlendOp::eAdd;
        case PE_BLEND_OP_SUBTRACT:
            return vk::BlendOp::eSubtract;
        case PE_BLEND_OP_REVERSE_SUBTRACT:
            return vk::BlendOp::eReverseSubtract;
        case PE_BLEND_OP_MIN:
            return vk::BlendOp::eMin;
        case PE_BLEND_OP_MAX:
            return vk::BlendOp::eMax;
        default:
            return vk::BlendOp::eAdd;
        }
    }

    static vk::ColorComponentFlags ToVulkanColorWriteMask(PeColorComponentFlags mask)
    {
        vk::ColorComponentFlags result{};
        if (mask & PE_COLOR_COMPONENT_R)
            result |= vk::ColorComponentFlagBits::eR;
        if (mask & PE_COLOR_COMPONENT_G)
            result |= vk::ColorComponentFlagBits::eG;
        if (mask & PE_COLOR_COMPONENT_B)
            result |= vk::ColorComponentFlagBits::eB;
        if (mask & PE_COLOR_COMPONENT_A)
            result |= vk::ColorComponentFlagBits::eA;
        return result;
    }

    static vk::PipelineColorBlendAttachmentState ToVulkanBlendAttachment(const BlendState &state, bool globalBlendEnable)
    {
        vk::PipelineColorBlendAttachmentState attachment{};
        attachment.blendEnable = state.blendEnable && globalBlendEnable ? VK_TRUE : VK_FALSE;
        attachment.srcColorBlendFactor = ToVulkanBlendFactor(state.srcColorBlendFactor);
        attachment.dstColorBlendFactor = ToVulkanBlendFactor(state.dstColorBlendFactor);
        attachment.colorBlendOp = ToVulkanBlendOp(state.colorBlendOp);
        attachment.srcAlphaBlendFactor = ToVulkanBlendFactor(state.srcAlphaBlendFactor);
        attachment.dstAlphaBlendFactor = ToVulkanBlendFactor(state.dstAlphaBlendFactor);
        attachment.alphaBlendOp = ToVulkanBlendOp(state.alphaBlendOp);
        attachment.colorWriteMask = ToVulkanColorWriteMask(state.colorWriteMask);
        return attachment;
    }
    VulkanPipelineImpl::VulkanPipelineImpl(Pipeline *owner, RenderPass *renderPass, PassInfo &info) : m_owner{owner}, m_info(info)
    {
        if (info.pCompShader)
        {
            CreateComputePipeline();
        }
        else if (info.acceleration.rayGen)
        {
            CreateRayTracingPipeline();
        }
        else
        {
            CreateGraphicsPipeline(renderPass);
        }
    }

    VulkanPipelineImpl::~VulkanPipelineImpl()
    {
        if (m_layout)
        {
            VulkanRhi::Device().destroyPipelineLayout(m_layout);
            m_layout = vk::PipelineLayout{};
        }

        if (m_pipeline)
        {
            VulkanRhi::Device().destroyPipeline(m_pipeline);
            m_pipeline = vk::Pipeline{};
        }

        if (m_sbtBuffer)
        {
            Buffer::Destroy(m_sbtBuffer);
            m_sbtBuffer = nullptr;
        }
    }

    void VulkanPipelineImpl::CreateComputePipeline()
    {
        m_info.m_pushConstantStages.clear();
        m_info.m_pushConstantOffsets.clear();
        m_info.m_pushConstantSizes.clear();

        vk::ShaderModuleCreateInfo csmci{};
        csmci.codeSize = GetVulkanShaderSpirvSizeBytes(m_info.pCompShader);
        csmci.pCode = GetVulkanShaderSpirv(m_info.pCompShader);

        vk::PushConstantRange pcr{};
        const PushConstantDesc &pushConstantComp = m_info.pCompShader->GetPushConstantDesc();
        if (pushConstantComp.size > 0)
        {
            pcr.size = static_cast<uint32_t>(pushConstantComp.size);
            pcr.offset = 0;
            pcr.stageFlags = vk::ShaderStageFlagBits::eCompute;
            PE_ERROR_IF(pcr.size > 128, "Compute push constant size is greater than 128 bytes");
            m_info.m_pushConstantStages.push_back(PE_SHADER_STAGE_COMPUTE);
            m_info.m_pushConstantOffsets.push_back(pcr.offset);
            m_info.m_pushConstantSizes.push_back(pcr.size);
        }

        std::vector<vk::DescriptorSetLayout> layouts{};
        const auto &descriptors = m_info.GetDescriptors(0);
        for (uint32_t i = 0; i < descriptors.size(); i++)
        {
            if (descriptors[i])
                layouts.push_back(pe::GetVulkanDescriptorLayout(descriptors[i]->GetLayout()));
            else
                layouts.push_back(pe::GetVulkanDescriptorLayout(DescriptorLayout::GetOrCreate({}, PE_SHADER_STAGE_ALL)));
        }

        vk::PipelineLayoutCreateInfo plci{};
        plci.setLayoutCount = static_cast<uint32_t>(layouts.size());
        plci.pSetLayouts = layouts.data();
        plci.pushConstantRangeCount = pcr.size ? 1 : 0;
        plci.pPushConstantRanges = pcr.size ? &pcr : nullptr;

        vk::ShaderModule module = VulkanRhi::Device().createShaderModule(csmci);
        vk::ComputePipelineCreateInfo compinfo{};
        compinfo.stage.module = module;
        compinfo.stage.pName = m_info.pCompShader->GetEntryName().c_str();
        compinfo.stage.stage = vk::ShaderStageFlagBits::eCompute;

        ConfigureDescriptorHeap(&compinfo.stage, 1);
        if (!m_usesDescriptorHeap)
            m_layout = VulkanRhi::Device().createPipelineLayout(plci);
        compinfo.layout = m_layout;

        if (m_usesDescriptorHeap)
            compinfo.pNext = &m_heapPipelineFlags;

        auto result = VulkanRhi::Device().createComputePipeline(VulkanRhi::PipelineCache(), compinfo);
        PE_ERROR_IF(result.result != vk::Result::eSuccess, "Failed to create compute pipeline!");
        m_pipeline = result.value;

        VulkanRhi::Device().destroyShaderModule(module);

        Debug::SetObjectName(m_pipeline, m_info.name);
    }

    void VulkanPipelineImpl::CreateGraphicsPipeline(RenderPass *renderPass)
    {
        m_info.m_pushConstantStages.clear();
        m_info.m_pushConstantOffsets.clear();
        m_info.m_pushConstantSizes.clear();

        vk::GraphicsPipelineCreateInfo pipeinfo{};

        // Shader stages
        vk::ShaderModule vertModule;
        vk::ShaderModule taskModule;
        vk::ShaderModule meshModule;
        vk::ShaderModule fragModule;

        std::vector<vk::PipelineShaderStageCreateInfo> stages;
        stages.reserve(3);

        auto addShaderStage = [&](Shader *shader, vk::ShaderStageFlagBits vkStage, vk::ShaderModule &outModule)
        {
            if (!shader)
                return;

            vk::ShaderModuleCreateInfo smci{};
            smci.codeSize = GetVulkanShaderSpirvSizeBytes(shader);
            smci.pCode = GetVulkanShaderSpirv(shader);
            outModule = VulkanRhi::Device().createShaderModule(smci);

            vk::PipelineShaderStageCreateInfo pssci{};
            pssci.stage = vkStage;
            pssci.module = outModule;
            pssci.pName = shader->GetEntryName().c_str();
            stages.push_back(pssci);
        };

        if (m_info.pMeshShader)
        {
            addShaderStage(m_info.pTaskShader, vk::ShaderStageFlagBits::eTaskEXT, taskModule);
            addShaderStage(m_info.pMeshShader, vk::ShaderStageFlagBits::eMeshEXT, meshModule);
        }
        else
        {
            addShaderStage(m_info.pVertShader, vk::ShaderStageFlagBits::eVertex, vertModule);
        }

        addShaderStage(m_info.pFragShader, vk::ShaderStageFlagBits::eFragment, fragModule);

        pipeinfo.stageCount = static_cast<uint32_t>(stages.size());
        pipeinfo.pStages = stages.data();

        // Vertex Input and Input Assembly states (unused for mesh shader pipelines)
        std::vector<vk::VertexInputBindingDescription> vibds;
        std::vector<vk::VertexInputAttributeDescription> vidas;
        vk::PipelineVertexInputStateCreateInfo pvisci{};
        vk::PipelineInputAssemblyStateCreateInfo piasci{};

        if (!m_info.pMeshShader && m_info.pVertShader)
        {
            const std::vector<VertexInputBinding> neutralBindings = m_info.pVertShader->GetReflection().GetVertexBindings();
            const std::vector<VertexInputAttribute> neutralAttribs = m_info.pVertShader->GetReflection().GetVertexAttributes();

            const auto &inputs = m_info.pVertShader->GetReflection().GetInputs();
            const bool hasDrawIdInput = std::any_of(inputs.begin(), inputs.end(),
                                                    [](const ShaderInOutDesc &input)
                                                    { return input.name == "in.var.PE_DRAW_ID"; });
            PE_ERROR_IF(hasDrawIdInput && std::any_of(inputs.begin(), inputs.end(),
                                                      [](const ShaderInOutDesc &input)
                                                      { return input.binding == 1 && input.name != "in.var.PE_DRAW_ID"; }),
                        "PE_DRAW_ID reserves vertex input slot 1");

            vibds.reserve(neutralBindings.size());
            for (const VertexInputBinding &b : neutralBindings)
            {
                vk::VertexInputBindingDescription d{};
                d.binding = b.binding;
                d.stride = b.stride;
                d.inputRate = hasDrawIdInput && b.binding == 1 ? vk::VertexInputRate::eInstance : vk::VertexInputRate::eVertex;
                vibds.push_back(d);
            }

            vidas.reserve(neutralAttribs.size());
            for (const VertexInputAttribute &a : neutralAttribs)
            {
                vk::VertexInputAttributeDescription d{};
                d.location = a.location;
                d.binding = a.binding;
                d.format = ToVkFormat(a.format);
                d.offset = a.offset;
                vidas.push_back(d);
            }

            pvisci.vertexBindingDescriptionCount = static_cast<uint32_t>(vibds.size());
            pvisci.pVertexBindingDescriptions = vibds.data();
            pvisci.vertexAttributeDescriptionCount = static_cast<uint32_t>(vidas.size());
            pvisci.pVertexAttributeDescriptions = vidas.data();
            pipeinfo.pVertexInputState = &pvisci;

            piasci.topology = ToVkTopology(m_info.topology);
            piasci.primitiveRestartEnable = VK_FALSE;
            pipeinfo.pInputAssemblyState = &piasci;
        }

        // Dynamic states
        std::vector<vk::DynamicState> vkDynamicStates;
        vkDynamicStates.reserve(m_info.dynamicStates.size());
        for (PeDynamicState ds : m_info.dynamicStates)
        {
            if (!RHII.GetCaps().extendedDynamicState &&
                (ds == PE_DYNAMIC_STATE_DEPTH_TEST_ENABLE || ds == PE_DYNAMIC_STATE_DEPTH_WRITE_ENABLE))
                continue;
            vkDynamicStates.push_back(ToVkDynamicState(ds));
        }
        vk::PipelineDynamicStateCreateInfo dsi{};
        dsi.dynamicStateCount = static_cast<uint32_t>(vkDynamicStates.size());
        dsi.pDynamicStates = vkDynamicStates.data();
        pipeinfo.pDynamicState = &dsi;

        // Viewports and Scissors
        vk::PipelineViewportStateCreateInfo pvsci{};
        pvsci.viewportCount = 1;
        pvsci.scissorCount = 1;
        pipeinfo.pViewportState = &pvsci;

        // Rasterization state
        vk::PipelineRasterizationStateCreateInfo prsci{};
        prsci.depthClampEnable = VK_FALSE;
        prsci.rasterizerDiscardEnable = VK_FALSE;
        prsci.polygonMode = ToVkPolygonMode(m_info.polygonMode);
        prsci.cullMode = ToVkCullMode(m_info.cullMode);
        prsci.frontFace = vk::FrontFace::eClockwise;
        bool depthBiasDynamic = false;
        for (PeDynamicState ds : m_info.dynamicStates)
            depthBiasDynamic |= ds == PE_DYNAMIC_STATE_DEPTH_BIAS;
        prsci.depthBiasEnable = m_info.depthBiasEnable || depthBiasDynamic;
        prsci.depthBiasConstantFactor = m_info.depthBiasConstantFactor;
        prsci.depthBiasClamp = m_info.depthBiasClamp;
        prsci.depthBiasSlopeFactor = m_info.depthBiasSlopeFactor;
        prsci.lineWidth = max(m_info.lineWidth, 1.0f);
        pipeinfo.pRasterizationState = &prsci;

        // Multisample state
        vk::PipelineMultisampleStateCreateInfo pmsci{};
        pmsci.rasterizationSamples = vk::SampleCountFlagBits::e1;
        pmsci.sampleShadingEnable = VK_FALSE;
        pmsci.minSampleShading = 1.0f;
        pmsci.pSampleMask = nullptr;
        pmsci.alphaToCoverageEnable = VK_FALSE;
        pmsci.alphaToOneEnable = VK_FALSE;
        pipeinfo.pMultisampleState = &pmsci;

        // Depth stencil state
        vk::PipelineDepthStencilStateCreateInfo pdssci{};
        pdssci.depthTestEnable = m_info.depthTestEnable;
        pdssci.depthWriteEnable = m_info.depthWriteEnable;
        pdssci.depthCompareOp = ToVkCompareOp(m_info.depthCompareOp);
        pdssci.stencilTestEnable = m_info.stencilTestEnable;
        pdssci.front.failOp = ToVkStencilOp(m_info.stencilFailOp);
        pdssci.front.passOp = ToVkStencilOp(m_info.stencilPassOp);
        pdssci.front.depthFailOp = ToVkStencilOp(m_info.stencilDepthFailOp);
        pdssci.front.compareOp = ToVkCompareOp(m_info.stencilCompareOp);
        pdssci.front.compareMask = m_info.stencilCompareMask;
        pdssci.front.writeMask = m_info.stencilWriteMask;
        pdssci.front.reference = m_info.stencilReference;
        pdssci.back = pdssci.front;
        pdssci.depthBoundsTestEnable = VK_FALSE;
        pdssci.minDepthBounds = 0.0f;
        pdssci.maxDepthBounds = 0.0f;
        pipeinfo.pDepthStencilState = &pdssci;

        // Color Blending state
        std::vector<vk::PipelineColorBlendAttachmentState> colorBlendAttachments;
        colorBlendAttachments.reserve(m_info.colorBlendAttachments.size());
        for (const auto &attachment : m_info.colorBlendAttachments)
            colorBlendAttachments.push_back(ToVulkanBlendAttachment(attachment, m_info.blendEnable));

        vk::PipelineColorBlendStateCreateInfo pcbsci{};
        pcbsci.logicOpEnable = VK_FALSE;
        pcbsci.logicOp = vk::LogicOp::eAnd;
        pcbsci.attachmentCount = static_cast<uint32_t>(colorBlendAttachments.size());
        pcbsci.pAttachments = colorBlendAttachments.data();
        pcbsci.blendConstants[0] = 0.0f;
        pcbsci.blendConstants[1] = 0.0f;
        pcbsci.blendConstants[2] = 0.0f;
        pcbsci.blendConstants[3] = 0.0f;
        pipeinfo.pColorBlendState = &pcbsci;

        // Push Constant Range
        struct StagePushConst
        {
            const PushConstantDesc *desc = nullptr;
            vk::ShaderStageFlagBits vkStage{};
            PeShaderStageFlags peStage = 0;
        };

        std::vector<StagePushConst> activePushConsts;
        auto gatherPushConst = [&](Shader *shader, vk::ShaderStageFlagBits vkStage, PeShaderStageFlags peStage)
        {
            if (!shader)
                return;

            const PushConstantDesc &desc = shader->GetPushConstantDesc();
            if (desc.size > 0)
                activePushConsts.push_back({&desc, vkStage, peStage});
        };

        if (m_info.pMeshShader)
        {
            gatherPushConst(m_info.pTaskShader, vk::ShaderStageFlagBits::eTaskEXT, PE_SHADER_STAGE_TASK_EXT);
            gatherPushConst(m_info.pMeshShader, vk::ShaderStageFlagBits::eMeshEXT, PE_SHADER_STAGE_MESH_EXT);
        }
        else
        {
            gatherPushConst(m_info.pVertShader, vk::ShaderStageFlagBits::eVertex, PE_SHADER_STAGE_VERTEX);
        }
        gatherPushConst(m_info.pFragShader, vk::ShaderStageFlagBits::eFragment, PE_SHADER_STAGE_FRAGMENT);

        std::vector<vk::PushConstantRange> pcrs;
        if (!activePushConsts.empty())
        {
            const PushConstantDesc &firstDesc = *activePushConsts[0].desc;
            bool allShared = activePushConsts.size() > 1;
            for (size_t i = 1; i < activePushConsts.size(); ++i)
            {
                if (!(*activePushConsts[i].desc == firstDesc))
                {
                    allShared = false;
                    break;
                }
            }

            if (allShared)
            {
                vk::PushConstantRange sharedPcr{};
                sharedPcr.size = static_cast<uint32_t>(firstDesc.size);
                sharedPcr.offset = 0;

                PeShaderStageFlags peStages = 0;
                for (const StagePushConst &entry : activePushConsts)
                {
                    sharedPcr.stageFlags |= entry.vkStage;
                    peStages |= entry.peStage;
                }

                PE_ERROR_IF(sharedPcr.size > RHII.GetMaxPushConstantsSize(),
                            "Push constant size is greater than maxPushConstantsSize");
                pcrs.push_back(sharedPcr);

                m_info.m_pushConstantStages.push_back(peStages);
                m_info.m_pushConstantOffsets.push_back(sharedPcr.offset);
                m_info.m_pushConstantSizes.push_back(sharedPcr.size);
            }
            else
            {
                uint32_t runningOffset = 0;
                for (const StagePushConst &entry : activePushConsts)
                {
                    vk::PushConstantRange stagePcr{};
                    stagePcr.size = static_cast<uint32_t>(entry.desc->size);
                    stagePcr.offset = runningOffset;
                    stagePcr.stageFlags = entry.vkStage;
                    PE_ERROR_IF(stagePcr.offset + stagePcr.size > RHII.GetMaxPushConstantsSize(),
                                "Push constant size is greater than maxPushConstantsSize");
                    pcrs.push_back(stagePcr);

                    m_info.m_pushConstantStages.push_back(entry.peStage);
                    m_info.m_pushConstantOffsets.push_back(stagePcr.offset);
                    m_info.m_pushConstantSizes.push_back(stagePcr.size);

                    runningOffset += stagePcr.size;
                }
            }
        }

        // Pipeline Layout
        std::vector<vk::DescriptorSetLayout> layouts{};
        const auto &descriptors = m_info.GetDescriptors(0);
        for (uint32_t i = 0; i < descriptors.size(); i++)
        {
            if (descriptors[i])
                layouts.push_back(pe::GetVulkanDescriptorLayout(descriptors[i]->GetLayout()));
            else
                layouts.push_back(pe::GetVulkanDescriptorLayout(DescriptorLayout::GetOrCreate({}, PE_SHADER_STAGE_ALL)));
        }

        vk::PipelineLayoutCreateInfo plci{};
        plci.setLayoutCount = static_cast<uint32_t>(layouts.size());
        plci.pSetLayouts = layouts.data();
        plci.pushConstantRangeCount = static_cast<uint32_t>(pcrs.size());
        plci.pPushConstantRanges = pcrs.data();
        ConfigureDescriptorHeap(stages.data(), static_cast<uint32_t>(stages.size()));
        if (!m_usesDescriptorHeap)
            pipeinfo.layout = VulkanRhi::Device().createPipelineLayout(plci);
        m_layout = pipeinfo.layout;

        // Render Pass
        vk::PipelineRenderingCreateInfo prci{};
        std::vector<vk::Format> vkColorFormats;
        if (RHII.GetCaps().dynamicRendering && Settings::Get<SceneSettings>().dynamic_rendering)
        {
            vkColorFormats.reserve(m_info.colorFormats.size());
            for (::PeFormat f : m_info.colorFormats)
                vkColorFormats.push_back(ToVkFormat(f));

            const vk::Format vkDepthFormat = ToVkFormat(m_info.depthFormat);

            prci.colorAttachmentCount = static_cast<uint32_t>(m_info.colorBlendAttachments.size());
            prci.pColorAttachmentFormats = vkColorFormats.data();
            if (VulkanHelpers::HasDepth(vkDepthFormat))
                prci.depthAttachmentFormat = vkDepthFormat;
            if (VulkanHelpers::HasStencil(vkDepthFormat))
                prci.stencilAttachmentFormat = vkDepthFormat;

            pipeinfo.pNext = &prci;
            pipeinfo.renderPass = nullptr;
        }
        else
        {
            PE_ERROR_IF(!renderPass, "RenderPass is null");
            pipeinfo.renderPass = pe::GetVulkanRenderPass(renderPass);
        }

        // Subpass (Index of renderpass subpass this pipeline will be used in)
        pipeinfo.subpass = 0;

        // Base Pipeline
        pipeinfo.basePipelineHandle = nullptr;

        // Base Pipeline Index
        pipeinfo.basePipelineIndex = -1;

        if (m_usesDescriptorHeap)
        {
            m_heapPipelineFlags.pNext = pipeinfo.pNext;
            m_heapPipelineFlags.flags |= static_cast<VkPipelineCreateFlags>(pipeinfo.flags);
            pipeinfo.pNext = &m_heapPipelineFlags;
        }

        auto result = VulkanRhi::Device().createGraphicsPipeline(VulkanRhi::PipelineCache(), pipeinfo);
        PE_ERROR_IF(result.result != vk::Result::eSuccess, "Failed to create graphics pipeline!");
        m_pipeline = result.value;

        if (vertModule)
            VulkanRhi::Device().destroyShaderModule(vertModule);
        if (taskModule)
            VulkanRhi::Device().destroyShaderModule(taskModule);
        if (meshModule)
            VulkanRhi::Device().destroyShaderModule(meshModule);
        if (fragModule)
            VulkanRhi::Device().destroyShaderModule(fragModule);

        Debug::SetObjectName(m_pipeline, m_info.name);
    }

    void VulkanPipelineImpl::CreateRayTracingPipeline()
    {
        PE_ERROR_IF(!RHII.GetCaps().rayTracing, "VulkanPipelineImpl: ray tracing is not supported on this device");

        m_info.m_pushConstantStages.clear();
        m_info.m_pushConstantOffsets.clear();
        m_info.m_pushConstantSizes.clear();

        std::vector<vk::PipelineShaderStageCreateInfo> stages;
        std::vector<vk::RayTracingShaderGroupCreateInfoKHR> groups;

        uint32_t currentStageIndex = 0;
        std::vector<vk::ShaderModule> tempModules;

        // RayGen
        if (m_info.acceleration.rayGen)
        {
            vk::PipelineShaderStageCreateInfo stage{};
            stage.stage = vk::ShaderStageFlagBits::eRaygenKHR;
            stage.module = VulkanRhi::Device().createShaderModule({{}, GetVulkanShaderSpirvSizeBytes(m_info.acceleration.rayGen), GetVulkanShaderSpirv(m_info.acceleration.rayGen)});
            stage.pName = m_info.acceleration.rayGen->GetEntryName().c_str();
            stages.push_back(stage);
            tempModules.push_back(stage.module);

            vk::RayTracingShaderGroupCreateInfoKHR group{};
            group.type = vk::RayTracingShaderGroupTypeKHR::eGeneral;
            group.generalShader = currentStageIndex++;
            group.closestHitShader = VK_SHADER_UNUSED_KHR;
            group.anyHitShader = VK_SHADER_UNUSED_KHR;
            group.intersectionShader = VK_SHADER_UNUSED_KHR;
            groups.push_back(group);
        }

        // Miss
        for (auto *shader : m_info.acceleration.miss)
        {
            vk::PipelineShaderStageCreateInfo stage{};
            stage.stage = vk::ShaderStageFlagBits::eMissKHR;
            stage.module = VulkanRhi::Device().createShaderModule({{}, GetVulkanShaderSpirvSizeBytes(shader), GetVulkanShaderSpirv(shader)});
            stage.pName = shader->GetEntryName().c_str();
            stages.push_back(stage);
            tempModules.push_back(stage.module);

            vk::RayTracingShaderGroupCreateInfoKHR group{};
            group.type = vk::RayTracingShaderGroupTypeKHR::eGeneral;
            group.generalShader = currentStageIndex++;
            group.closestHitShader = VK_SHADER_UNUSED_KHR;
            group.anyHitShader = VK_SHADER_UNUSED_KHR;
            group.intersectionShader = VK_SHADER_UNUSED_KHR;
            groups.push_back(group);
        }

        // Hit Groups
        for (auto &hg : m_info.acceleration.hitGroups)
        {
            vk::RayTracingShaderGroupCreateInfoKHR group{};
            group.type = vk::RayTracingShaderGroupTypeKHR::eTrianglesHitGroup;
            group.generalShader = VK_SHADER_UNUSED_KHR;
            group.closestHitShader = VK_SHADER_UNUSED_KHR;
            group.anyHitShader = VK_SHADER_UNUSED_KHR;
            group.intersectionShader = VK_SHADER_UNUSED_KHR;

            if (hg.closestHit)
            {
                vk::PipelineShaderStageCreateInfo stage{};
                stage.stage = vk::ShaderStageFlagBits::eClosestHitKHR;
                stage.module = VulkanRhi::Device().createShaderModule({{}, GetVulkanShaderSpirvSizeBytes(hg.closestHit), GetVulkanShaderSpirv(hg.closestHit)});
                stage.pName = hg.closestHit->GetEntryName().c_str();
                stages.push_back(stage);
                tempModules.push_back(stage.module);
                group.closestHitShader = currentStageIndex++;
            }
            if (hg.anyHit)
            {
                vk::PipelineShaderStageCreateInfo stage{};
                stage.stage = vk::ShaderStageFlagBits::eAnyHitKHR;
                stage.module = VulkanRhi::Device().createShaderModule({{}, GetVulkanShaderSpirvSizeBytes(hg.anyHit), GetVulkanShaderSpirv(hg.anyHit)});
                stage.pName = hg.anyHit->GetEntryName().c_str();
                stages.push_back(stage);
                tempModules.push_back(stage.module);
                group.anyHitShader = currentStageIndex++;
            }

            groups.push_back(group);
        }

        // Pipeline Layout
        std::vector<vk::DescriptorSetLayout> layouts;
        const auto &descriptors = m_info.GetDescriptors(0);
        for (auto *desc : descriptors)
            layouts.push_back(pe::GetVulkanDescriptorLayout(desc->GetLayout()));

        // Push Constants
        std::vector<vk::PushConstantRange> pcrs{};
        uint32_t pushConstantSize = 0;
        vk::ShaderStageFlags pushConstantStages = {};

        auto checkShader = [&](Shader *shader, vk::ShaderStageFlagBits stage)
        {
            if (shader)
            {
                auto &desc = shader->GetPushConstantDesc();
                if (desc.size > 0)
                {
                    pushConstantSize = std::max(pushConstantSize, static_cast<uint32_t>(desc.size)); // Assumes same block setup
                    pushConstantStages |= stage;
                }
            }
        };

        checkShader(m_info.acceleration.rayGen, vk::ShaderStageFlagBits::eRaygenKHR);
        for (auto *shader : m_info.acceleration.miss)
            checkShader(shader, vk::ShaderStageFlagBits::eMissKHR);
        for (auto &hg : m_info.acceleration.hitGroups)
        {
            checkShader(hg.closestHit, vk::ShaderStageFlagBits::eClosestHitKHR);
            checkShader(hg.anyHit, vk::ShaderStageFlagBits::eAnyHitKHR);
            checkShader(hg.intersection, vk::ShaderStageFlagBits::eIntersectionKHR);
        }

        if (pushConstantSize > 0)
        {
            vk::PushConstantRange pcr{};
            pcr.stageFlags = pushConstantStages;
            pcr.offset = 0;
            pcr.size = pushConstantSize;
            pcrs.push_back(pcr);

            PE_ERROR_IF(pcr.size > RHII.GetMaxPushConstantsSize(), "RayTracing push constant size is greater than maxPushConstantsSize");
            m_info.m_pushConstantStages.push_back(FromVkShaderStageFlags(pushConstantStages));
            m_info.m_pushConstantOffsets.push_back(pcr.offset);
            m_info.m_pushConstantSizes.push_back(pcr.size);
        }

        vk::PipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.setLayoutCount = static_cast<uint32_t>(layouts.size());
        layoutInfo.pSetLayouts = layouts.data();
        layoutInfo.pushConstantRangeCount = static_cast<uint32_t>(pcrs.size());
        layoutInfo.pPushConstantRanges = pcrs.data();

        // ponytail: ray tracing pipelines stay on descriptor sets. Created with the descriptor heap flag, the NVIDIA
        // driver (617.14, 2026-11-05) never served them from the pipeline cache, so switching to Full RT recompiled them
        // on every launch (31.8 s, against 0.4 s with sets). Upgrade: heap RT pipelines once the driver caches them.
        m_layout = VulkanRhi::Device().createPipelineLayout(layoutInfo);

        vk::RayTracingPipelineCreateInfoKHR pipelineInfo{};
        pipelineInfo.stageCount = static_cast<uint32_t>(stages.size());
        pipelineInfo.pStages = stages.data();
        pipelineInfo.groupCount = static_cast<uint32_t>(groups.size());
        pipelineInfo.pGroups = groups.data();
        pipelineInfo.maxPipelineRayRecursionDepth = m_info.acceleration.maxRecursionDepth;
        pipelineInfo.layout = m_layout;

        if (m_usesDescriptorHeap)
            pipelineInfo.pNext = &m_heapPipelineFlags;

        auto result = VulkanRhi::Device().createRayTracingPipelineKHR(nullptr, VulkanRhi::PipelineCache(), pipelineInfo);
        PE_ERROR_IF(result.result != vk::Result::eSuccess, "Failed to create Ray Tracing pipeline!");
        m_pipeline = result.value;

        // Create SBT must happen while modules are valid?
        // No, Handles are retrieved from pipeline. Modules can be destroyed after pipeline creation.
        // But for safety and consistency with previous logic which deferred destruction, let's create SBT here?
        // Wait, SBT needs buffer allocation which is instant.
        CreateSBT();

        for (auto &m : tempModules)
            VulkanRhi::Device().destroyShaderModule(m);

        Debug::SetObjectName(m_pipeline, m_info.name);
    }

    void VulkanPipelineImpl::CreateSBT()
    {
        vk::PhysicalDeviceRayTracingPipelinePropertiesKHR rtProps{};
        vk::PhysicalDeviceProperties2 props2{};
        props2.pNext = &rtProps;
        VulkanRhi::Gpu().getProperties2(&props2);

        uint32_t handleSize = rtProps.shaderGroupHandleSize;
        uint32_t handleAlignment = rtProps.shaderGroupHandleAlignment;
        uint32_t baseAlignment = rtProps.shaderGroupBaseAlignment;

        auto alignedSize = [&](uint32_t value)
        {
            return (value + baseAlignment - 1) & ~(baseAlignment - 1);
        };

        uint32_t groupCount = 1 + static_cast<uint32_t>(m_info.acceleration.miss.size()) + static_cast<uint32_t>(m_info.acceleration.hitGroups.size());
        uint32_t sbtSize = groupCount * handleSize;

        uint32_t handleSizeAligned = (handleSize + handleAlignment - 1) & ~(handleAlignment - 1);

        m_rgenRegion.stride = alignedSize(handleSizeAligned);
        m_rgenRegion.size = m_rgenRegion.stride;

        m_missRegion.stride = handleSizeAligned;
        m_missRegion.size = alignedSize(static_cast<uint32_t>(m_info.acceleration.miss.size()) * handleSizeAligned);

        m_hitRegion.stride = handleSizeAligned;
        m_hitRegion.size = alignedSize(static_cast<uint32_t>(m_info.acceleration.hitGroups.size()) * handleSizeAligned);

        m_callRegion = vk::StridedDeviceAddressRegionKHR();

        vk::DeviceSize totalSize = m_rgenRegion.size + m_missRegion.size + m_hitRegion.size + m_callRegion.size;

        m_sbtBuffer = Buffer::Create({
            .size = totalSize,
            .usage = PE_BUFFER_USAGE_SHADER_BINDING_TABLE_KHR | PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
            .name = m_info.name + "_SBT",
        });

        m_rgenRegion.deviceAddress = m_sbtBuffer->GetDeviceAddress();
        m_missRegion.deviceAddress = m_rgenRegion.deviceAddress + m_rgenRegion.size;
        m_hitRegion.deviceAddress = m_missRegion.deviceAddress + m_missRegion.size;

        std::vector<uint8_t> handles = VulkanRhi::Device().getRayTracingShaderGroupHandlesKHR<uint8_t>(m_pipeline, 0, groupCount, groupCount * handleSize);

        m_sbtBuffer->Map();
        auto *data = static_cast<uint8_t *>(m_sbtBuffer->Data());

        uint32_t handleIdx = 0;
        memcpy(data, handles.data() + (handleIdx++ * handleSize), handleSize);

        auto *missData = data + m_rgenRegion.size;
        for (size_t i = 0; i < m_info.acceleration.miss.size(); i++)
        {
            memcpy(missData + i * handleSizeAligned, handles.data() + (handleIdx++ * handleSize), handleSize);
        }

        auto *hitData = missData + m_missRegion.size;
        for (size_t i = 0; i < m_info.acceleration.hitGroups.size(); i++)
        {
            memcpy(hitData + i * handleSizeAligned, handles.data() + (handleIdx++ * handleSize), handleSize);
        }

        m_sbtBuffer->Flush();
        m_sbtBuffer->Unmap();
    }

} // namespace pe
