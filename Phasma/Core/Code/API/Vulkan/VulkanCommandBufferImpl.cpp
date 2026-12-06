#include "API/Vulkan/VulkanCommandBufferImpl.h"
#include "API/Buffer.h"
#include "API/Descriptor.h"
#include "API/Event.h"
#include "API/Framebuffer.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "API/RenderPass.h"
#include "API/Semaphore.h"
#include "API/Vulkan/Helpers_Vulkan.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/VulkanBufferImpl.h"
#include "API/Vulkan/VulkanCommandPoolImpl.h"
#include "API/Vulkan/VulkanDescriptorImpl.h"
#include "API/Vulkan/VulkanFramebufferImpl.h"
#include "API/Vulkan/VulkanImageImpl.h"
#include "API/Vulkan/VulkanImageViewImpl.h"
#include "API/Vulkan/VulkanPipelineImpl.h"
#include "API/Vulkan/VulkanRenderPassImpl.h"
#include "API/Vulkan/VulkanQueryPool.h"
#include "API/Vulkan/VulkanRHITypeUtils.h"
#include "API/Vulkan/VulkanSamplerImpl.h"

namespace pe
{
    VulkanCommandBufferImpl::VulkanCommandBufferImpl(CommandBuffer *owner, CommandPool *commandPool, const std::string &name)
        : m_owner{owner}
    {
        vk::CommandBufferAllocateInfo cbai{};
        cbai.commandPool = pe::GetVulkanCommandPool(commandPool);
        cbai.level = vk::CommandBufferLevel::ePrimary;
        cbai.commandBufferCount = 1;

        m_apiHandle = VulkanRhi::Device().allocateCommandBuffers(cbai)[0];
        m_owner->m_apiHandle = detail::ToUintPtr(m_apiHandle);

        Debug::SetObjectName(m_apiHandle, name);
    }

    VulkanCommandBufferImpl::~VulkanCommandBufferImpl()
    {
        // Vulkan command buffers are freed when their pool is destroyed.
    }

    void VulkanCommandBufferImpl::Begin()
    {
        PE_ERROR_IF(m_owner->m_recording, "CommandBuffer::Begin: CommandBuffer is already recording!");
        PE_ERROR_IF(m_owner->m_threadId != std::this_thread::get_id(), "CommandBuffer::Begin: CommandBuffer is used in a different thread!");

        Reset();

        vk::CommandBufferBeginInfo beginInfo{};
        beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
        m_apiHandle.begin(beginInfo);
        m_owner->m_recording = true;
    }

    void VulkanCommandBufferImpl::End()
    {
        PE_ERROR_IF(!m_owner->m_recording, "CommandBuffer::End: CommandBuffer is not in recording state!");
        PE_ERROR_IF(m_owner->m_threadId != std::this_thread::get_id(), "CommandBuffer::End: CommandBuffer is used in a different thread!");

        FlushBarriers();
        m_apiHandle.end();
        m_owner->m_recording = false;
    }

    void VulkanCommandBufferImpl::Reset()
    {
        m_owner->ClearBoundGraphicsState();
        // A buffer reaching Reset() with pending callbacks means the prior recording was
        // abandoned without Wait() — never submitted, or submitted but never waited and
        // now being recycled. Either way the GPU isn't using whatever those callbacks
        // hold (staging allocations, refcounts), so run them before reuse to avoid
        // leaking pinned resources into the next recording's lifetime.
        if (!m_owner->m_afterWaitCallbacks.IsEmpty())
        {
            m_owner->m_afterWaitCallbacks.ReverseInvoke();
            m_owner->m_afterWaitCallbacks.Clear();
        }

        m_pendingBufferBarriers.clear();
        m_pendingImageBarriers.clear();
        m_pendingMemoryBarriers.clear();

        for (auto &state : m_heapStates)
            state = {};
        m_heapStateOwner = UINT32_MAX;

        PE_ERROR_IF(!(m_owner->m_commandPool->GetFlags() & PE_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER), "CommandBuffer::Reset: CommandPool does not have the reset flag!");
        m_apiHandle.reset();

#if PE_DEBUG_MODE
        m_owner->m_gpuTimerInfosCount = 0;
        while (!m_owner->m_gpuTimerIdsStack.empty())
            m_owner->m_gpuTimerIdsStack.pop();
        // Cached timers may carry m_inUse=true from an abandoned recording.
        for (auto &info : m_owner->m_gpuTimerInfos)
            if (info.timer)
                info.timer->ResetState();
#endif
    }

    void VulkanCommandBufferImpl::FlushBarriers()
    {
        if (m_pendingBufferBarriers.empty() && m_pendingImageBarriers.empty() && m_pendingMemoryBarriers.empty())
            return;
        vk::DependencyInfo dep{};
        dep.bufferMemoryBarrierCount = static_cast<uint32_t>(m_pendingBufferBarriers.size());
        dep.pBufferMemoryBarriers = m_pendingBufferBarriers.data();
        dep.imageMemoryBarrierCount = static_cast<uint32_t>(m_pendingImageBarriers.size());
        dep.pImageMemoryBarriers = m_pendingImageBarriers.data();
        dep.memoryBarrierCount = static_cast<uint32_t>(m_pendingMemoryBarriers.size());
        dep.pMemoryBarriers = m_pendingMemoryBarriers.data();
        PE_PROFILE_COUNTER("Vk PipelineBarrier2 Calls", 1);
        m_apiHandle.pipelineBarrier2(dep);
        m_pendingBufferBarriers.clear();
        m_pendingImageBarriers.clear();
        m_pendingMemoryBarriers.clear();
    }

    void VulkanCommandBufferImpl::SetDepthBias(float constantFactor, float clamp, float slopeFactor)
    {
        m_apiHandle.setDepthBias(constantFactor, clamp, slopeFactor);
    }

    void VulkanCommandBufferImpl::BlitImage(Image *src, Image *dst, const ImageBlit &region, PeFilter filter)
    {
        dst->Blit(m_owner, src, region, filter);
    }

    namespace
    {
        void FillTransferDstBarriers(const std::vector<Image *> &images, std::vector<ImageBarrierInfo> &barriers)
        {
            barriers.resize(images.size());
            for (uint32_t i = 0; i < images.size(); i++)
            {
                barriers[i] = {};
                barriers[i].image = images[i];
                barriers[i].layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                barriers[i].stageFlags = PE_STAGE_TRANSFER;
                barriers[i].accessMask = PE_ACCESS_TRANSFER_WRITE;
            }
        }
    } // namespace

    void VulkanCommandBufferImpl::ClearColors(std::vector<Image *> images)
    {
        thread_local std::vector<ImageBarrierInfo> barriers;
        FillTransferDstBarriers(images, barriers);
        Image::Barriers(m_owner, barriers);
        FlushBarriers();

        for (uint32_t i = 0; i < images.size(); i++)
        {
            Image *image = images[i];
            const vec4 &color = image->m_clearColor;

            vk::ClearColorValue clearValue{};
            clearValue.float32[0] = color[0];
            clearValue.float32[1] = color[1];
            clearValue.float32[2] = color[2];
            clearValue.float32[3] = color[3];

            vk::ImageSubresourceRange range{};
            range.aspectMask = VulkanHelpers::GetAspectMask(pe::ToVkFormat(image->GetFormat()));
            range.baseMipLevel = 0;
            range.levelCount = 1;
            range.baseArrayLayer = 0;
            range.layerCount = image->GetArrayLayers();

            BeginDebugRegion("Clear Color: " + image->m_name);
            m_apiHandle.clearColorImage(pe::GetVulkanImage(image), vk::ImageLayout::eTransferDstOptimal, &clearValue, 1, &range);
            EndDebugRegion();
        }
    }

    void VulkanCommandBufferImpl::ClearDepthStencils(std::vector<Image *> images)
    {
        thread_local std::vector<ImageBarrierInfo> barriers;
        FillTransferDstBarriers(images, barriers);
        Image::Barriers(m_owner, barriers);
        FlushBarriers();

        for (uint32_t i = 0; i < images.size(); i++)
        {
            Image *image = images[i];

            vk::ClearDepthStencilValue clearValue{};
            clearValue.depth = image->m_clearColor[0];
            clearValue.stencil = static_cast<uint32_t>(image->m_clearColor[1]);

            vk::ImageSubresourceRange range{};
            range.aspectMask = VulkanHelpers::GetAspectMask(pe::ToVkFormat(image->GetFormat()));
            range.baseMipLevel = 0;
            range.levelCount = 1;
            range.baseArrayLayer = 0;
            range.layerCount = 1;

            BeginDebugRegion("Clear Depth: " + image->m_name);
            m_apiHandle.clearDepthStencilImage(pe::GetVulkanImage(image), vk::ImageLayout::eTransferDstOptimal, &clearValue, 1, &range);
            EndDebugRegion();
        }
    }

    void VulkanCommandBufferImpl::BeginPass(uint32_t count,
                                            Attachment *attachments,
                                            const std::string &name,
                                            bool skipDynamicPass)
    {
        // Raw Vulkan recorded around passes (ImGui) binds native descriptor sets, which invalidate heap push data.
        m_heapStateOwner = UINT32_MAX;
        BeginDebugRegion(name + "_pass");
        m_owner->m_dynamicPass = RHII.GetCaps().dynamicRendering &&
                                 Settings::Get<SceneSettings>().dynamic_rendering &&
                                 !skipDynamicPass;
        m_owner->m_attachmentCount = count;
        m_owner->m_attachments = attachments;

        // Thread-local scratch avoids per-pass heap allocations.
        thread_local std::vector<ImageBarrierInfo> attachmentBarriers;
        attachmentBarriers.clear();
        attachmentBarriers.reserve(count);

        if (m_owner->m_dynamicPass)
        {
            thread_local std::vector<vk::RenderingAttachmentInfo> colorInfos;
            colorInfos.clear();
            colorInfos.reserve(count);
            vk::RenderingAttachmentInfo depthInfo{};
            bool hasDepth = false;
            bool hasStencil = false;

            for (uint32_t i = 0; i < count; i++)
            {
                const Attachment &attachment = attachments[i];

                ImageBarrierInfo barrier{};
                barrier.image = attachment.image;

                const vk::Format attVkFormat = pe::ToVkFormat(attachment.image->GetFormat());
                if (VulkanHelpers::HasDepthOrStencil(attVkFormat))
                {
                    barrier.layout = PE_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    hasDepth |= VulkanHelpers::HasDepth(attVkFormat);
                    hasStencil |= VulkanHelpers::HasStencil(attVkFormat);

                    const vec4 &clearColor = attachment.image->m_clearColor;
                    const float clearDepth = clearColor[0];
                    uint32_t clearStencil = static_cast<uint32_t>(clearColor[1]);

                    depthInfo.imageView = pe::GetVulkanImageView(attachment.view ? attachment.view : attachment.image->GetRTV());
                    depthInfo.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
                    depthInfo.loadOp = ToVkLoadOp(attachment.loadOp);
                    depthInfo.storeOp = ToVkStoreOp(attachment.storeOp);
                    depthInfo.clearValue.depthStencil = vk::ClearDepthStencilValue{clearDepth, clearStencil};

                    barrier.stageFlags = PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS;
                    if (attachment.loadOp == PE_LOAD_OP_LOAD)
                        barrier.accessMask = PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ;
                    else
                        barrier.accessMask = PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE;
                }
                else
                {
                    barrier.layout = PE_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    const vec4 &clearColor = attachment.image->m_clearColor;

                    vk::RenderingAttachmentInfo colorInfo{};
                    colorInfo.imageView = pe::GetVulkanImageView(attachment.view ? attachment.view : attachment.image->GetRTV());
                    colorInfo.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
                    colorInfo.loadOp = ToVkLoadOp(attachment.loadOp);
                    colorInfo.storeOp = ToVkStoreOp(attachment.storeOp);
                    colorInfo.clearValue.color = {clearColor[0], clearColor[1], clearColor[2], clearColor[3]};
                    colorInfos.push_back(colorInfo);

                    barrier.stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT;
                    if (attachment.loadOp == PE_LOAD_OP_LOAD)
                        barrier.accessMask = PE_ACCESS_COLOR_ATTACHMENT_READ;
                    else
                        barrier.accessMask = PE_ACCESS_COLOR_ATTACHMENT_WRITE;
                }

                attachmentBarriers.push_back(barrier);
            }

            Image::Barriers(m_owner, attachmentBarriers);
            FlushBarriers();

            vk::RenderingInfo renderingInfo{};
            renderingInfo.renderArea = {0, 0, attachments[0].image->GetWidth(), attachments[0].image->GetHeight()};
            renderingInfo.layerCount = 1;
            renderingInfo.colorAttachmentCount = static_cast<uint32_t>(colorInfos.size());
            renderingInfo.pColorAttachments = colorInfos.data();
            renderingInfo.pDepthAttachment = hasDepth ? &depthInfo : nullptr;
            renderingInfo.pStencilAttachment = hasStencil ? &depthInfo : nullptr;

            m_apiHandle.beginRendering(renderingInfo);
        }
        else
        {
            thread_local std::vector<vk::ClearValue> clearValues;
            clearValues.assign(count, vk::ClearValue{});
            uint32_t clearOps = 0;

            for (uint32_t i = 0; i < count; i++)
            {
                const Attachment &attachment = attachments[i];
                Image *renderTarget = attachment.image;
                if (VulkanHelpers::HasDepthOrStencil(pe::ToVkFormat(renderTarget->GetFormat())) && (attachment.loadOp == PE_LOAD_OP_CLEAR || attachment.stencilLoadOp == PE_LOAD_OP_CLEAR))
                {
                    const float clearDepth = renderTarget->m_clearColor[0];
                    uint32_t clearStencil = static_cast<uint32_t>(renderTarget->m_clearColor[1]);
                    clearValues[clearOps].depthStencil = vk::ClearDepthStencilValue{clearDepth, clearStencil};
                    clearOps++;
                }
                else if (attachment.loadOp == PE_LOAD_OP_CLEAR)
                {
                    const vec4 &clearColor = renderTarget->m_clearColor;
                    clearValues[clearOps].color = {clearColor[0], clearColor[1], clearColor[2], clearColor[3]};
                    clearOps++;
                }

                ImageBarrierInfo barrier{};
                barrier.image = attachment.image;
                if (VulkanHelpers::HasDepthOrStencil(pe::ToVkFormat(renderTarget->GetFormat())))
                {
                    barrier.layout = PE_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    barrier.stageFlags = PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS;
                    barrier.accessMask = PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE;
                }
                else
                {
                    barrier.layout = PE_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    barrier.stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT;
                    barrier.accessMask = PE_ACCESS_COLOR_ATTACHMENT_WRITE;
                }
                attachmentBarriers.push_back(barrier);
            }

            Image::Barriers(m_owner, attachmentBarriers);
            FlushBarriers();

            m_owner->m_renderPass = CommandBuffer::GetRenderPass(count, attachments);
            m_owner->m_framebuffer = CommandBuffer::GetFramebuffer(m_owner->m_renderPass, count, attachments);

            vk::RenderPassBeginInfo rpi{};
            rpi.renderPass = pe::GetVulkanRenderPass(m_owner->m_renderPass);
            rpi.framebuffer = pe::GetVulkanFramebuffer(m_owner->m_framebuffer);
            rpi.renderArea.offset = vk::Offset2D{0, 0};
            rpi.renderArea.extent = vk::Extent2D{m_owner->m_framebuffer->GetWidth(), m_owner->m_framebuffer->GetHeight()};
            rpi.clearValueCount = static_cast<uint32_t>(clearValues.size());
            rpi.pClearValues = clearValues.data();

            vk::SubpassBeginInfo sbi{};
            sbi.contents = vk::SubpassContents::eInline;

            m_apiHandle.beginRenderPass2(rpi, sbi);
        }
    }

    void VulkanCommandBufferImpl::EndPass()
    {
        // Attachments entered with *_ATTACHMENT_READ on LOAD_OP_LOAD; the pass writes, so
        // the tracker must report *_ATTACHMENT_WRITE before the next barrier query.
        m_owner->FixupLoadOpAttachmentWriteAccess();

        if (m_owner->m_dynamicPass)
            m_apiHandle.endRendering();
        else
            m_apiHandle.endRenderPass();

        EndDebugRegion();

        m_owner->ClearBoundGraphicsState();
        m_heapStateOwner = UINT32_MAX;
    }

    static void BatchBindDescriptorsVk(vk::CommandBuffer apiHandle, Pipeline *boundPipeline, vk::PipelineBindPoint point, uint32_t count, Descriptor *const *descriptors)
    {
        thread_local std::vector<vk::DescriptorSet> dsets;

        uint32_t start = 0;
        while (start < count)
        {
            // skip nulls
            while (start < count && !descriptors[start])
                ++start;

            if (start >= count)
                break;

            dsets.clear();

            uint32_t end = start;
            while (end < count && descriptors[end])
            {
                dsets.push_back(pe::GetVulkanDescriptorSet(descriptors[end]));
                ++end;
            }

            apiHandle.bindDescriptorSets(
                point,
                GetVulkanPipelineLayout(boundPipeline),
                start,
                static_cast<uint32_t>(dsets.size()),
                dsets.data(),
                0, nullptr);

            start = end;
        }
    }

    namespace
    {
        vk::PipelineBindPoint GetVulkanBindPoint(const Pipeline *pipeline)
        {
            PE_ERROR_IF(!pipeline, "GetVulkanBindPoint: pipeline is null");

            switch (pipeline->GetType())
            {
            case Pipeline::Type::Compute:
                return vk::PipelineBindPoint::eCompute;
            case Pipeline::Type::RayTracing:
                return vk::PipelineBindPoint::eRayTracingKHR;
            case Pipeline::Type::Graphics:
                return vk::PipelineBindPoint::eGraphics;
            }

            PE_ERROR("GetVulkanBindPoint: unknown pipeline type %u", static_cast<uint32_t>(pipeline->GetType()));
            return vk::PipelineBindPoint::eGraphics;
        }

        uint32_t HeapStateIndex(const Pipeline *pipeline)
        {
            switch (GetVulkanBindPoint(pipeline))
            {
            case vk::PipelineBindPoint::eCompute:
                return 1;
            case vk::PipelineBindPoint::eRayTracingKHR:
                return 2;
            default:
                return 0;
            }
        }
    } // namespace

    void VulkanCommandBufferImpl::ClaimHeapState(uint32_t bindPoint)
    {
        if (m_heapStateOwner == bindPoint)
            return;

        VulkanRhi::Impl()->m_descriptorHeaps->Bind(m_apiHandle);
        PushVulkanHeapState(m_apiHandle, m_heapStates[bindPoint]);
        m_heapStateOwner = bindPoint;
    }

    void VulkanCommandBufferImpl::BindPipeline(PassInfo &passInfo, bool bindDescriptors)
    {
        Pipeline *pipeline = CommandBuffer::GetPipeline(m_owner->m_renderPass, passInfo);
        if (pipeline != m_owner->m_boundPipeline)
        {
            m_owner->m_boundPipeline = pipeline;
            m_apiHandle.bindPipeline(GetVulkanBindPoint(m_owner->m_boundPipeline), GetVulkanPipeline(m_owner->m_boundPipeline));
        }

        // Without new descriptors the pipeline keeps its bind point's earlier ones, as with descriptor sets.
        if (!bindDescriptors && VulkanPipelineImpl::From(pipeline)->m_usesDescriptorHeap)
            ClaimHeapState(HeapStateIndex(pipeline));

        if (bindDescriptors)
        {
            // auto bind descriptor sets
            auto descriptors = passInfo.GetDescriptors(RHII.GetFrameIndex());
            uint32_t count = static_cast<uint32_t>(descriptors.size());
            BindDescriptors(count, descriptors.data());
        }
    }

    void VulkanCommandBufferImpl::BindVertexBuffer(Buffer *buffer, size_t offset, uint32_t firstBinding, uint32_t bindingCount)
    {
        PE_ERROR_IF(bindingCount == 0, "VulkanCommandBufferImpl::BindVertexBuffer: bindingCount is zero");
        if (m_owner->m_boundVertexBuffer == buffer &&
            m_owner->m_boundVertexBufferOffset == offset &&
            m_owner->m_boundVertexBufferFirstBinding == firstBinding &&
            m_owner->m_boundVertexBufferBindingCount == bindingCount)
            return;

        PE_ERROR_IF(!buffer, "VulkanCommandBufferImpl::BindVertexBuffer: null buffer");

        m_owner->m_boundVertexBuffer = buffer;
        m_owner->m_boundVertexBufferOffset = offset;
        m_owner->m_boundVertexBufferFirstBinding = firstBinding;
        m_owner->m_boundVertexBufferBindingCount = bindingCount;

        const vk::Buffer buff = pe::GetVulkanBuffer(buffer);
        const vk::DeviceSize vkOffset = offset;
        if (bindingCount == 1)
        {
            m_apiHandle.bindVertexBuffers(firstBinding, 1, &buff, &vkOffset);
            return;
        }

        // Same buffer bound to consecutive slots — matches Dx12CommandBufferImpl.
        thread_local std::vector<vk::Buffer> buffers;
        thread_local std::vector<vk::DeviceSize> offsets;
        buffers.assign(bindingCount, buff);
        offsets.assign(bindingCount, vkOffset);
        m_apiHandle.bindVertexBuffers(firstBinding, bindingCount, buffers.data(), offsets.data());
    }

    void VulkanCommandBufferImpl::BindIndexBuffer(Buffer *buffer, size_t offset, PeIndexType indexType)
    {
        if (m_owner->m_boundIndexBuffer == buffer && m_owner->m_boundIndexBufferOffset == offset &&
            m_owner->m_boundIndexBufferType == indexType)
            return;

        m_owner->m_boundIndexBuffer = buffer;
        m_owner->m_boundIndexBufferOffset = offset;
        m_owner->m_boundIndexBufferType = indexType;
        m_apiHandle.bindIndexBuffer(pe::GetVulkanBuffer(buffer), offset, ToVkIndexType(indexType));
    }

    void VulkanCommandBufferImpl::BindDescriptors(uint32_t count, Descriptor *const *descriptors)
    {
        PE_ERROR_IF(!m_owner->m_boundPipeline, "CommandBuffer::BindDescriptors: No bound pipeline found!");

        if (VulkanPipelineImpl::From(m_owner->m_boundPipeline)->m_usesDescriptorHeap)
        {
            const uint32_t bindPoint = HeapStateIndex(m_owner->m_boundPipeline);
            VulkanRhi::Impl()->m_descriptorHeaps->Bind(m_apiHandle);
            if (m_heapStateOwner != bindPoint)
            {
                PushVulkanHeapState(m_apiHandle, m_heapStates[bindPoint]);
                m_heapStateOwner = bindPoint;
            }

            BindVulkanHeapDescriptors(m_apiHandle, m_heapStates[bindPoint], count, descriptors);
            return;
        }

        // Native sets invalidate heap push data. ponytail: a set pipeline's own sets are not restored after heap pushes.
        // On heap devices only ray tracing pipelines use sets (VulkanPipelineImpl), and RayTracingPass binds them with
        // the pipeline just before tracing; track set state per bind point if a pass ever traces again after a push.
        m_heapStateOwner = UINT32_MAX;
        const vk::PipelineBindPoint point = GetVulkanBindPoint(m_owner->m_boundPipeline);
        BatchBindDescriptorsVk(m_apiHandle, m_owner->m_boundPipeline, point, count, descriptors);
    }

    void VulkanCommandBufferImpl::PushDescriptor(uint32_t set, const std::vector<PushDescriptorInfo> &info)
    {
        m_heapStateOwner = UINT32_MAX;
        PE_ERROR_IF(!m_owner->m_boundPipeline, "CommandBuffer::PushDescriptor: No bound pipeline found!");
        PE_ERROR_IF(!RHII.GetCaps().pushDescriptor, "CommandBuffer::PushDescriptor: push descriptors are not supported on this device");

        std::vector<vk::WriteDescriptorSet> writes{};
        std::vector<std::vector<vk::DescriptorImageInfo>> imageInfo{};
        std::vector<std::vector<vk::DescriptorBufferInfo>> bufferInfo{};
        imageInfo.resize(info.size());
        bufferInfo.resize(info.size());
        writes.resize(info.size());

        for (uint32_t i = 0; i < info.size(); i++)
        {
            writes[i] = vk::WriteDescriptorSet{};
            writes[i].dstBinding = info[i].binding;
            writes[i].dstArrayElement = 0;
            writes[i].descriptorType = ToVkDescriptorType(info[i].type);
            if (info[i].views.size() > 0)
            {
                imageInfo[i].resize(info[i].views.size());
                for (uint32_t j = 0; j < info[i].views.size(); j++)
                {
                    imageInfo[i][j] = vk::DescriptorImageInfo{};
                    imageInfo[i][j].imageView = pe::GetVulkanImageView(info[i].views[j]);
                    imageInfo[i][j].imageLayout = ToVkImageLayout(info[i].imageLayout);
                    imageInfo[i][j].sampler = info[i].type == PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? pe::GetVulkanSampler(info[i].samplers[j]) : vk::Sampler{};
                }

                writes[i].descriptorCount = static_cast<uint32_t>(imageInfo[i].size());
                writes[i].pImageInfo = imageInfo[i].data();
            }
            else if (info[i].buffers.size() > 0)
            {
                bufferInfo[i].resize(info[i].buffers.size());
                for (uint32_t j = 0; j < info[i].buffers.size(); j++)
                {
                    bufferInfo[i][j] = vk::DescriptorBufferInfo{};
                    bufferInfo[i][j].buffer = pe::GetVulkanBuffer(info[i].buffers[j]);
                    bufferInfo[i][j].offset = info[i].offsets.size() > 0 ? info[i].offsets[j] : 0;
                    bufferInfo[i][j].range = info[i].ranges.size() > 0 ? info[i].ranges[j] : vk::WholeSize;
                }

                writes[i].descriptorCount = static_cast<uint32_t>(bufferInfo[i].size());
                writes[i].pBufferInfo = bufferInfo[i].data();
            }
            else if (info[i].samplers.size() > 0 && info[i].type != PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
            {
                imageInfo[i].resize(info[i].samplers.size());
                for (uint32_t j = 0; j < info[i].samplers.size(); j++)
                {
                    imageInfo[i][j] = vk::DescriptorImageInfo{};
                    imageInfo[i][j].imageView = nullptr;
                    imageInfo[i][j].imageLayout = vk::ImageLayout::eUndefined;
                    imageInfo[i][j].sampler = pe::GetVulkanSampler(info[i].samplers[j]);
                }

                writes[i].descriptorCount = static_cast<uint32_t>(imageInfo[i].size());
                writes[i].pImageInfo = imageInfo[i].data();
            }
            else
            {
                PE_ERROR("[Command] PushDescriptor: No views or buffers or samplers found!");
            }
        }

        static auto vkCmdPushDescriptorSetFn = (PFN_vkCmdPushDescriptorSet)vkGetDeviceProcAddr(VulkanRhi::Device(), "vkCmdPushDescriptorSet");
        if (!vkCmdPushDescriptorSetFn)
        {
            vkCmdPushDescriptorSetFn =
                reinterpret_cast<PFN_vkCmdPushDescriptorSet>(vkGetDeviceProcAddr(VulkanRhi::Device(), "vkCmdPushDescriptorSetKHR"));
        }
        PE_ERROR_IF(!vkCmdPushDescriptorSetFn, "CommandBuffer::PushDescriptor: vkCmdPushDescriptorSet not found!");

        vkCmdPushDescriptorSetFn(m_apiHandle,
                                 static_cast<VkPipelineBindPoint>(GetVulkanBindPoint(m_owner->m_boundPipeline)),
                                 GetVulkanPipelineLayout(m_owner->m_boundPipeline),
                                 set,
                                 static_cast<uint32_t>(writes.size()),
                                 reinterpret_cast<const VkWriteDescriptorSet *>(writes.data()));
    }

    void VulkanCommandBufferImpl::SetViewport(float x, float y, float width, float height, float minDepth, float maxDepth)
    {
        vk::Viewport viewport{};
        viewport.x = x;
        viewport.y = y;
        viewport.width = width;
        viewport.height = height;
        viewport.minDepth = minDepth;
        viewport.maxDepth = maxDepth;

        m_apiHandle.setViewport(0, 1, &viewport);
    }

    void VulkanCommandBufferImpl::SetScissor(int x, int y, uint32_t width, uint32_t height)
    {
        vk::Rect2D scissor{};
        scissor.offset = vk::Offset2D{x, y};
        scissor.extent = vk::Extent2D{width, height};

        m_apiHandle.setScissor(0, 1, &scissor);
    }

    void VulkanCommandBufferImpl::SetBlendConstants(const float constants[4])
    {
        m_apiHandle.setBlendConstants(constants);
    }

    void VulkanCommandBufferImpl::SetStencilReference(uint32_t reference)
    {
        m_apiHandle.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, reference);
    }

    void VulkanCommandBufferImpl::SetLineWidth(float width)
    {
        m_apiHandle.setLineWidth(width);
    }

    void VulkanCommandBufferImpl::SetDepthTestEnable(uint32_t enable)
    {
        if (!RHII.GetCaps().extendedDynamicState)
            return;
        m_apiHandle.setDepthTestEnable(enable);
    }

    void VulkanCommandBufferImpl::SetDepthWriteEnable(uint32_t enable)
    {
        if (!RHII.GetCaps().extendedDynamicState)
            return;
        m_apiHandle.setDepthWriteEnable(enable);
    }

    void VulkanCommandBufferImpl::Dispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ)
    {
        FlushBarriers();
        m_apiHandle.dispatch(groupCountX, groupCountY, groupCountZ);
    }

    void VulkanCommandBufferImpl::DispatchIndirect(Buffer *indirectBuffer, size_t offset)
    {
        FlushBarriers();
        m_apiHandle.dispatchIndirect(pe::GetVulkanBuffer(indirectBuffer), offset);
    }

    void VulkanCommandBufferImpl::PushConstants(const PushConstantsBlock<128> &constants)
    {
        PE_ERROR_IF(!m_owner->m_boundPipeline, "CommandBuffer::PushConstants: No bound pipeline found!");

        const auto &stages = m_owner->m_boundPipeline->GetPushConstantStages();
        const auto &offsets = m_owner->m_boundPipeline->GetPushConstantOffsets();
        const auto &sizes = m_owner->m_boundPipeline->GetPushConstantSizes();

        if (VulkanPipelineImpl::From(m_owner->m_boundPipeline)->m_usesDescriptorHeap)
        {
            const uint32_t size = sizes.empty() ? 0 : *std::max_element(sizes.begin(), sizes.end());
            PE_ERROR_IF(size > VulkanHeapSetPushOffset, "Push constants overlap descriptor heap set addresses");
            if (!size)
                return;

            const uint32_t bindPoint = HeapStateIndex(m_owner->m_boundPipeline);
            ClaimHeapState(bindPoint);

            auto &state = m_heapStates[bindPoint];
            std::memcpy(state.constants.data(), constants.Data(), size);
            state.constantsSize = std::max(state.constantsSize, size);
            PushVulkanHeapData(m_apiHandle, 0, size, constants.Data());
            return;
        }

        m_heapStateOwner = UINT32_MAX;
        for (size_t i = 0; i < stages.size(); i++)
        {
            m_apiHandle.pushConstants(GetVulkanPipelineLayout(m_owner->m_boundPipeline),
                                      ToVkShaderStageFlags(stages[i]),
                                      offsets[i],
                                      sizes[i],
                                      constants.Data());
        }
    }

    void VulkanCommandBufferImpl::Draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance)
    {
        FlushBarriers();
        m_apiHandle.draw(vertexCount, instanceCount, firstVertex, firstInstance);
    }

    void VulkanCommandBufferImpl::DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance)
    {
        FlushBarriers();
        m_apiHandle.drawIndexed(indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
    }

    void VulkanCommandBufferImpl::DrawIndirect(Buffer *indirectBuffer, size_t offset, uint32_t drawCount, uint32_t stride)
    {
        FlushBarriers();
        m_apiHandle.drawIndirect(pe::GetVulkanBuffer(indirectBuffer), offset, drawCount, stride);
    }

    void VulkanCommandBufferImpl::DrawIndexedIndirect(Buffer *indirectBuffer, size_t offset, uint32_t drawCount, uint32_t stride)
    {
        FlushBarriers();
        m_apiHandle.drawIndexedIndirect(pe::GetVulkanBuffer(indirectBuffer), offset, drawCount, stride);
    }

    void VulkanCommandBufferImpl::DrawIndexedIndirectCount(Buffer *indirectBuffer, size_t offset, Buffer *countBuffer, size_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride)
    {
        FlushBarriers();
        if (RHII.GetCaps().indirectCount)
        {
            m_apiHandle.drawIndexedIndirectCount(pe::GetVulkanBuffer(indirectBuffer),
                                                 offset,
                                                 pe::GetVulkanBuffer(countBuffer),
                                                 countBufferOffset,
                                                 maxDrawCount,
                                                 stride);
            return;
        }

        (void)countBuffer;
        (void)countBufferOffset;
        m_apiHandle.drawIndexedIndirect(pe::GetVulkanBuffer(indirectBuffer), offset, maxDrawCount, stride);
    }

    void VulkanCommandBufferImpl::DrawMeshTasks(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ)
    {
        PE_ERROR_IF(!RHII.GetCaps().meshShaders,
                    "VulkanCommandBufferImpl::DrawMeshTasks: mesh shaders are not supported on this device");
        FlushBarriers();
        m_apiHandle.drawMeshTasksEXT(groupCountX, groupCountY, groupCountZ);
    }

    void VulkanCommandBufferImpl::DrawMeshTasksIndirect(Buffer *indirectBuffer, size_t offset, uint32_t drawCount, uint32_t stride)
    {
        PE_ERROR_IF(!RHII.GetCaps().meshShaders,
                    "VulkanCommandBufferImpl::DrawMeshTasksIndirect: mesh shaders are not supported on this device");
        FlushBarriers();
        m_apiHandle.drawMeshTasksIndirectEXT(pe::GetVulkanBuffer(indirectBuffer), offset, drawCount, stride);
    }

    void VulkanCommandBufferImpl::FillBuffer(Buffer *buffer, size_t offset, size_t size, uint32_t data)
    {
        BufferBarrierInfo fillBarrier{};
        fillBarrier.buffer = buffer;
        fillBarrier.stageMask = PE_STAGE_CLEAR;
        fillBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
        fillBarrier.offset = offset;
        fillBarrier.size = size;
        Buffer::Barrier(m_owner, fillBarrier);
        FlushBarriers();

        m_apiHandle.fillBuffer(pe::GetVulkanBuffer(buffer), offset, size, data);

        // Record the transfer write so the next Buffer::Barrier emits srcStage=Clear,
        // srcAccess=TransferWrite. Without this, subsequent barriers inherit a stale
        // src state and readers at compute stage race with the fill.
        BufferTrackInfo &trackInfo = buffer->GetTrackInfo();
        trackInfo.stageMask = PE_STAGE_CLEAR;
        trackInfo.accessMask = PE_ACCESS_TRANSFER_WRITE;
    }

    void VulkanCommandBufferImpl::TraceRays(uint32_t width, uint32_t height, uint32_t depth)
    {
        PE_ERROR_IF(!m_owner->m_boundPipeline, "CommandBuffer::TraceRays: No bound pipeline found!");
        PE_ERROR_IF(!RHII.GetCaps().rayTracing, "CommandBuffer::TraceRays: ray tracing is not supported on this device");
        FlushBarriers();
        m_apiHandle.traceRaysKHR(GetVulkanRgenRegion(m_owner->m_boundPipeline),
                                 GetVulkanMissRegion(m_owner->m_boundPipeline),
                                 GetVulkanHitRegion(m_owner->m_boundPipeline),
                                 GetVulkanCallRegion(m_owner->m_boundPipeline),
                                 width, height, depth);
    }

    void VulkanCommandBufferImpl::BufferBarrier(const BufferBarrierInfo &info)
    {
        Buffer::Barrier(m_owner, info);
    }

    void VulkanCommandBufferImpl::BufferBarriers(const std::vector<BufferBarrierInfo> &infos)
    {
        Buffer::Barriers(m_owner, infos);
    }

    void VulkanCommandBufferImpl::ImageBarrier(const ImageBarrierInfo &info)
    {
        Image::Barrier(m_owner, info);
    }

    void VulkanCommandBufferImpl::ImageBarriers(const std::vector<ImageBarrierInfo> &infos)
    {
        Image::Barriers(m_owner, infos);
    }

    void VulkanCommandBufferImpl::MemoryBarrier(const MemoryBarrierInfo &info)
    {
        if (RHII.GetCaps().sync2)
        {
            vk::MemoryBarrier2 barrier{};
            barrier.srcStageMask = ToVkPipelineStageFlags(info.srcStageMask);
            barrier.srcAccessMask = ToVkAccessFlags(info.srcAccessMask);
            barrier.dstStageMask = ToVkPipelineStageFlags(info.dstStageMask);
            barrier.dstAccessMask = ToVkAccessFlags(info.dstAccessMask);

            PE_PROFILE_COUNTER("Vk PipelineBarrier2 Memory Items", 1);
            m_pendingMemoryBarriers.push_back(barrier);
        }
        else
        {
            vk::MemoryBarrier barrier{};
            barrier.srcAccessMask = ToVkAccessFlagsLegacy(info.srcAccessMask);
            barrier.dstAccessMask = ToVkAccessFlagsLegacy(info.dstAccessMask);

            vk::PipelineStageFlags srcStageMask = ToVkPipelineStageFlagsLegacy(info.srcStageMask);
            vk::PipelineStageFlags dstStageMask = ToVkPipelineStageFlagsLegacy(info.dstStageMask);
            if (!srcStageMask)
                srcStageMask = vk::PipelineStageFlagBits::eTopOfPipe;
            if (!dstStageMask)
                dstStageMask = vk::PipelineStageFlagBits::eBottomOfPipe;
            m_apiHandle.pipelineBarrier(srcStageMask, dstStageMask, {}, 1, &barrier, 0, nullptr, 0, nullptr);
        }
    }

    void VulkanCommandBufferImpl::MemoryBarriers(const std::vector<MemoryBarrierInfo> &infos)
    {
        if (infos.empty())
            return;

        if (RHII.GetCaps().sync2)
        {
            const size_t oldSize = m_pendingMemoryBarriers.size();
            m_pendingMemoryBarriers.reserve(oldSize + infos.size());
            for (const auto &info : infos)
            {
                vk::MemoryBarrier2 &barrier = m_pendingMemoryBarriers.emplace_back();
                barrier.srcStageMask = ToVkPipelineStageFlags(info.srcStageMask);
                barrier.srcAccessMask = ToVkAccessFlags(info.srcAccessMask);
                barrier.dstStageMask = ToVkPipelineStageFlags(info.dstStageMask);
                barrier.dstAccessMask = ToVkAccessFlags(info.dstAccessMask);
            }

            PE_PROFILE_COUNTER("Vk PipelineBarrier2 Memory Items", infos.size());
        }
        else
        {
            thread_local std::vector<vk::MemoryBarrier> barriers;
            barriers.assign(infos.size(), vk::MemoryBarrier{});
            vk::PipelineStageFlags srcStageMask{};
            vk::PipelineStageFlags dstStageMask{};
            for (size_t i = 0; i < infos.size(); ++i)
            {
                barriers[i].srcAccessMask = ToVkAccessFlagsLegacy(infos[i].srcAccessMask);
                barriers[i].dstAccessMask = ToVkAccessFlagsLegacy(infos[i].dstAccessMask);
                srcStageMask |= ToVkPipelineStageFlagsLegacy(infos[i].srcStageMask);
                dstStageMask |= ToVkPipelineStageFlagsLegacy(infos[i].dstStageMask);
            }
            if (!srcStageMask)
                srcStageMask = vk::PipelineStageFlagBits::eTopOfPipe;
            if (!dstStageMask)
                dstStageMask = vk::PipelineStageFlagBits::eBottomOfPipe;
            m_apiHandle.pipelineBarrier(srcStageMask, dstStageMask, {}, static_cast<uint32_t>(barriers.size()), barriers.data(), 0, nullptr, 0, nullptr);
        }
    }

    void VulkanCommandBufferImpl::CopyBuffer(Buffer *src, Buffer *dst, size_t size, size_t srcOffset, size_t dstOffset)
    {
        dst->CopyBuffer(m_owner, src, size, srcOffset, dstOffset);
    }

    void VulkanCommandBufferImpl::CopyBufferStaged(Buffer *buffer, void *data, size_t size, size_t dstOffset)
    {
        buffer->CopyBufferStaged(m_owner, data, size, dstOffset);
    }

    void VulkanCommandBufferImpl::CopyDataToImageStaged(Image *image, void *data, size_t size, uint32_t baseArrayLayer, uint32_t layerCount, uint32_t mipLevel)
    {
        image->CopyDataToImageStaged(m_owner, data, size, baseArrayLayer, layerCount, mipLevel);
    }

    void VulkanCommandBufferImpl::CopyImage(Image *src, Image *dst)
    {
        dst->CopyImage(m_owner, src);
    }

    void VulkanCommandBufferImpl::CopyImageToBuffer(Image *src, Buffer *dst, uint32_t mipLevel, uint32_t baseArrayLayer, uint32_t layerCount)
    {
        src->CopyToBuffer(m_owner, dst, mipLevel, baseArrayLayer, layerCount);
    }

    void VulkanCommandBufferImpl::GenerateMipMaps(Image *image)
    {
        image->GenerateMipMaps(m_owner);
    }

    void VulkanCommandBufferImpl::ResetQueryPool(QueryPool *pool, uint32_t firstQuery, uint32_t queryCount)
    {
        m_apiHandle.resetQueryPool(VulkanQueryPool::From(pool)->Handle(), firstQuery, queryCount);
    }

    void VulkanCommandBufferImpl::BeginQuery(QueryPool *pool, uint32_t queryIndex, PeQueryControlFlags flags)
    {
        PE_ERROR_IF(pool->GetType() != PE_QUERY_TYPE_OCCLUSION, "BeginQuery: pool is not an occlusion query pool");
        vk::QueryControlFlags vkFlags{};
        // PRECISE is only legal when the device advertises occlusionQueryPrecise.
        if ((flags & PE_QUERY_CONTROL_PRECISE) && RHII.GetGpuFeatureSupport().preciseOcclusionQuery)
            vkFlags |= vk::QueryControlFlagBits::ePrecise;
        m_apiHandle.beginQuery(VulkanQueryPool::From(pool)->Handle(), queryIndex, vkFlags);
    }

    void VulkanCommandBufferImpl::EndQuery(QueryPool *pool, uint32_t queryIndex)
    {
        PE_ERROR_IF(pool->GetType() != PE_QUERY_TYPE_OCCLUSION, "EndQuery: pool is not an occlusion query pool");
        m_apiHandle.endQuery(VulkanQueryPool::From(pool)->Handle(), queryIndex);
    }

    void VulkanCommandBufferImpl::WriteTimestamp(QueryPool *pool, uint32_t queryIndex)
    {
        PE_ERROR_IF(pool->GetType() != PE_QUERY_TYPE_TIMESTAMP, "WriteTimestamp: pool is not a timestamp query pool");
        const vk::QueryPool vkPool = VulkanQueryPool::From(pool)->Handle();
        // writeTimestamp2 is a synchronization2 entry point; the RHI only hard-requires
        // Vulkan 1.2, so fall back to the legacy writeTimestamp when sync2 is unavailable.
        if (RHII.GetCaps().sync2)
            m_apiHandle.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, vkPool, queryIndex);
        else
            m_apiHandle.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, vkPool, queryIndex);
    }

    void VulkanCommandBufferImpl::ResolveQueryPool(QueryPool *pool, uint32_t firstQuery, uint32_t queryCount,
                                                   Buffer *dst, uint64_t dstOffset, uint64_t stride, PeQueryResultFlags flags)
    {
        FlushBarriers(); // apply any batched dst transition before the copy
        vk::QueryResultFlags vkFlags{};
        if (flags & PE_QUERY_RESULT_64_BIT)
            vkFlags |= vk::QueryResultFlagBits::e64;
        if (flags & PE_QUERY_RESULT_WAIT)
            vkFlags |= vk::QueryResultFlagBits::eWait;
        if (flags & PE_QUERY_RESULT_WITH_AVAILABILITY)
            vkFlags |= vk::QueryResultFlagBits::eWithAvailability;
        m_apiHandle.copyQueryPoolResults(VulkanQueryPool::From(pool)->Handle(), firstQuery, queryCount,
                                         GetVulkanBuffer(dst), dstOffset, stride, vkFlags);
    }

    void VulkanCommandBufferImpl::SetEvent(Event *event, Image *image,
                                           PeImageLayout srcLayout, PeImageLayout dstLayout,
                                           PeBarrierSync srcStage, PeBarrierSync dstStage,
                                           PeBarrierAccess srcAccess, PeBarrierAccess dstAccess)
    {
        event->Set(m_owner, image, srcLayout, dstLayout, srcStage, dstStage, srcAccess, dstAccess);
    }

    void VulkanCommandBufferImpl::BeginDebugRegion(const std::string &name)
    {
        Debug::BeginCmdRegion(m_owner, name);
    }

    void VulkanCommandBufferImpl::InsertDebugLabel(const std::string &name)
    {
        Debug::InsertCmdLabel(m_owner, name);
    }

    void VulkanCommandBufferImpl::EndDebugRegion()
    {
        Debug::EndCmdRegion(m_owner);
    }

} // namespace pe
