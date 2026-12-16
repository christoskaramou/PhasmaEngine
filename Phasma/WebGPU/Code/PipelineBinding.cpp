#include "PipelineBinding.h"

#include "BindGroup.h"
#include "Buffer.h"
#include "ComputePipeline.h"
#include "Device.h"
#include "PipelineLayout.h"
#include "RenderPipeline.h"
#include "Utils.h"

#include "API/Buffer.h"
#include "API/RHI.h"
#include "API/Vulkan/VulkanBufferImpl.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/VulkanCommandBufferImpl.h"
#include "API/Vulkan/VulkanRHITypeUtils.h"

#include <algorithm>
#include <iterator>

#if defined(PE_WIN32)
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/DX12/Dx12CommandBufferImpl.h"
#include "API/DX12/Dx12DescriptorHeap.h"
#include "API/DX12/Dx12DescriptorImpl.h"
#include "API/DX12/Dx12RhiImpl.h"
#include "API/DX12/Dx12RootSignature.h"
#include "dxcapi.h"
#include <d3d12.h>
#include <wrl/client.h>
#endif

#undef MemoryBarrier

namespace pwgpu
{
    namespace
    {
        vk::PipelineBindPoint ToVkBindPoint(PipelineBindingPoint point)
        {
            return point == PipelineBindingPoint::Compute
                       ? vk::PipelineBindPoint::eCompute
                       : vk::PipelineBindPoint::eGraphics;
        }

        bool BackendUnsupported(const char *operation)
        {
            PE_ERROR("[WebGPU] %s has no %s backend binding path yet",
                     operation, PeGraphicsApiName(pe::GetRHI().GetApi()));
            return false;
        }

        void RecordBindingFailure(WebGPUBindingCache *cache,
                                  WGPUErrorType errorType,
                                  const char *message)
        {
            if (!cache)
                return;

            cache->allocationFailed = true;
            if (cache->failureErrorType == WGPUErrorType_NoError)
            {
                cache->failureErrorType = errorType;
                cache->failureErrorMessage = message;
            }
        }

        void ReportBindingError(WGPUDeviceImpl *device,
                                WebGPUBindingCache *cache,
                                WGPUErrorType errorType,
                                const char *message)
        {
            if (cache)
            {
                RecordBindingFailure(cache, errorType, message);
                return;
            }

            if (device)
                device->reportError(errorType, ToStringView(message));
        }

        std::vector<WebGPUBindGroupCacheEntry> &BindGroupCacheForPoint(
            WebGPUBindingCache &cache, PipelineBindingPoint point)
        {
            return point == PipelineBindingPoint::Compute
                       ? cache.computeBindGroups
                       : cache.renderBindGroups;
        }

        bool DynamicOffsetsEqual(const std::vector<uint32_t> &cached,
                                 size_t dynamicOffsetCount,
                                 const uint32_t *dynamicOffsets)
        {
            if (cached.size() != dynamicOffsetCount)
                return false;
            if (dynamicOffsetCount == 0)
                return true;
            if (!dynamicOffsets)
                return false;
            return std::equal(cached.begin(), cached.end(), dynamicOffsets);
        }

        bool IsCachedBindGroup(WebGPUBindingCache *cache,
                               PipelineBindingPoint point,
                               WGPUPipelineLayoutImpl *layout,
                               uint32_t groupIndex,
                               WGPUBindGroupImpl *group,
                               size_t dynamicOffsetCount,
                               const uint32_t *dynamicOffsets)
        {
            if (!cache)
                return false;

            const auto &entries =
                point == PipelineBindingPoint::Compute
                    ? cache->computeBindGroups
                    : cache->renderBindGroups;
            if (groupIndex >= entries.size())
                return false;

            const WebGPUBindGroupCacheEntry &entry = entries[groupIndex];
            return entry.layout == layout &&
                   entry.group == group &&
                   DynamicOffsetsEqual(entry.dynamicOffsets, dynamicOffsetCount, dynamicOffsets);
        }

        void CacheBindGroup(WebGPUBindingCache *cache,
                            PipelineBindingPoint point,
                            WGPUPipelineLayoutImpl *layout,
                            uint32_t groupIndex,
                            WGPUBindGroupImpl *group,
                            size_t dynamicOffsetCount,
                            const uint32_t *dynamicOffsets)
        {
            if (!cache)
                return;

            auto &entries = BindGroupCacheForPoint(*cache, point);
            if (entries.size() <= groupIndex)
                entries.resize(groupIndex + 1);

            WebGPUBindGroupCacheEntry &entry = entries[groupIndex];
            entry.layout = layout;
            entry.group = group;
            if (dynamicOffsetCount > 0 && dynamicOffsets)
                entry.dynamicOffsets.assign(dynamicOffsets, dynamicOffsets + dynamicOffsetCount);
            else
                entry.dynamicOffsets.clear();
        }

        bool IsCachedVertexBuffer(WebGPUBindingCache *cache,
                                  uint32_t firstBinding,
                                  pe::Buffer *buffer,
                                  size_t offset,
                                  uint32_t bindingCount)
        {
            if (!cache || firstBinding >= cache->vertexBuffers.size())
                return false;

            const WebGPUVertexBufferCacheEntry &entry =
                cache->vertexBuffers[firstBinding];
            return entry.buffer == buffer &&
                   entry.offset == offset &&
                   entry.bindingCount == bindingCount;
        }

        void CacheVertexBuffer(WebGPUBindingCache *cache,
                               uint32_t firstBinding,
                               pe::Buffer *buffer,
                               size_t offset,
                               uint32_t bindingCount)
        {
            if (!cache)
                return;

            if (cache->vertexBuffers.size() <= firstBinding)
                cache->vertexBuffers.resize(firstBinding + 1);

            WebGPUVertexBufferCacheEntry &entry = cache->vertexBuffers[firstBinding];
            entry.buffer = buffer;
            entry.offset = offset;
            entry.bindingCount = bindingCount;
        }

        bool IsCachedIndexBuffer(WebGPUBindingCache *cache,
                                 pe::Buffer *buffer,
                                 size_t offset,
                                 PeIndexType indexType)
        {
            return cache &&
                   cache->indexBuffer == buffer &&
                   cache->indexBufferOffset == offset &&
                   cache->indexBufferType == indexType;
        }

        void CacheIndexBuffer(WebGPUBindingCache *cache,
                              pe::Buffer *buffer,
                              size_t offset,
                              PeIndexType indexType)
        {
            if (!cache)
                return;

            cache->indexBuffer = buffer;
            cache->indexBufferOffset = offset;
            cache->indexBufferType = indexType;
        }

        void NoteBindingModel(WebGPUBindingCache *cache, WGPUPipelineLayoutImpl *layout)
        {
            if (!cache || !layout)
                return;

            const bool descriptorBufferModel =
                layout->bindingModel == WGPUBindingModel::DescriptorBuffer;
            if (cache->hasDescriptorBufferModel &&
                cache->descriptorBufferModel != descriptorBufferModel)
            {
                cache->renderBindGroups.clear();
                cache->computeBindGroups.clear();
            }
            cache->hasDescriptorBufferModel = true;
            cache->descriptorBufferModel = descriptorBufferModel;
        }

        bool EnsureDescriptorBufferBound(pe::CommandBuffer *cmd,
                                         WGPUDeviceImpl *device,
                                         WebGPUBindingCache *cache)
        {
            if (!cmd || !device || !device->descriptorBuffer.enabled ||
                !device->descriptorBuffer.buffer)
                return false;
            if (cache && cache->descriptorBufferBound)
                return true;

            vk::DescriptorBufferBindingInfoEXT bindingInfo{};
            bindingInfo.address = device->descriptorBuffer.buffer->GetDeviceAddress();
            bindingInfo.usage = vk::BufferUsageFlagBits::eResourceDescriptorBufferEXT |
                                vk::BufferUsageFlagBits::eSamplerDescriptorBufferEXT;
            pe::GetVulkanCommandBuffer(cmd).bindDescriptorBuffersEXT(1, &bindingInfo);
            if (cache)
                cache->descriptorBufferBound = true;
            return true;
        }

#if defined(PE_WIN32)
        D3D12_PRIMITIVE_TOPOLOGY ToDx12Topology(WGPUPrimitiveTopology topology)
        {
            switch (topology)
            {
            case WGPUPrimitiveTopology_PointList:
                return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
            case WGPUPrimitiveTopology_LineList:
                return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
            case WGPUPrimitiveTopology_LineStrip:
                return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
            case WGPUPrimitiveTopology_TriangleStrip:
                return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
            case WGPUPrimitiveTopology_TriangleList:
            default:
                return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            }
        }

        struct Dx12DynamicPatch
        {
            pe::Dx12DescriptorImpl::DynamicBufferBinding binding{};
        };

        struct Dx12DynamicTable
        {
            uint32_t dxSpace = 0;
            uint32_t firstSlot = pe::Dx12DescriptorImpl::InvalidSlot;
            uint32_t count = 0;
            D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{};
        };

        const pe::DescriptorBindingInfo *FindBindingInfo(WGPUBindGroupImpl *group, uint32_t binding)
        {
            if (!group || !group->layout)
                return nullptr;

            for (const pe::DescriptorBindingInfo &info : group->layout->bindingInfos)
                if (info.binding == binding)
                    return &info;
            return nullptr;
        }

        bool BindDx12DynamicTables(pe::CommandBuffer *cmd,
                                   PipelineBindingPoint point,
                                   uint32_t sourceDxSpace,
                                   uint32_t targetDxSpace,
                                   WGPUBindGroupImpl *group,
                                   pe::Descriptor *descriptor,
                                   size_t dynamicOffsetCount,
                                   const uint32_t *dynamicOffsets,
                                   bool *outAllocationFailed = nullptr)
        {
            if (outAllocationFailed)
                *outAllocationFailed = false;
            if (!cmd || !group || dynamicOffsetCount == 0)
                return true;
            if (!dynamicOffsets || dynamicOffsetCount != group->dynamicBindings.size())
                return false;

            const pe::Dx12DescriptorImpl *descriptorImpl =
                pe::Dx12DescriptorImpl::TryFrom(descriptor);
            if (!descriptorImpl)
                return false;

            std::map<uint32_t, std::vector<Dx12DynamicPatch>> patchesBySpace;
            for (size_t i = 0; i < dynamicOffsetCount; ++i)
            {
                const WGPUBindGroupImpl::DynamicBinding &dynamicBinding =
                    group->dynamicBindings[i];
                const pe::DescriptorBindingInfo *bindingInfo =
                    FindBindingInfo(group, dynamicBinding.binding);
                if (!bindingInfo)
                    return false;

                Dx12DynamicPatch patch{};
                patch.binding.binding = dynamicBinding.binding;
                patch.binding.buffer = dynamicBinding.buffer ? dynamicBinding.buffer->peBuffer : nullptr;
                patch.binding.offset =
                    dynamicBinding.baseOffset + static_cast<uint64_t>(dynamicOffsets[i]);
                patch.binding.range = dynamicBinding.bindingSize;
                if (!patch.binding.buffer)
                    return false;
                patchesBySpace[bindingInfo->dxSpace].push_back(patch);
            }

            std::vector<Dx12DynamicTable> dynamicTables;
            dynamicTables.reserve(patchesBySpace.size());
            for (const auto &[dxSpace, patches] : patchesBySpace)
            {
                Dx12DynamicTable table{};
                std::vector<pe::Dx12DescriptorImpl::DynamicBufferBinding> dynamicBindings;
                dynamicBindings.reserve(patches.size());
                for (const Dx12DynamicPatch &patch : patches)
                    dynamicBindings.push_back(patch.binding);

                if (!descriptorImpl->CreateDynamicCbvSrvUavTable(
                        dxSpace,
                        dynamicBindings.data(),
                        static_cast<uint32_t>(dynamicBindings.size()),
                        table.firstSlot,
                        table.count,
                        table.gpuHandle))
                {
                    auto *rhi = static_cast<pe::Dx12RhiImpl *>(pe::GetRHI().GetImpl());
                    if (rhi && rhi->GetCbvSrvUavHeap())
                    {
                        for (const Dx12DynamicTable &allocated : dynamicTables)
                            rhi->GetCbvSrvUavHeap()->FreeRange(allocated.firstSlot, allocated.count);
                    }
                    if (outAllocationFailed)
                        *outAllocationFailed = true;
                    return false;
                }
                table.dxSpace = dxSpace;
                dynamicTables.push_back(table);
            }

            auto freeDynamicTables = [&dynamicTables]()
            {
                auto *rhi = static_cast<pe::Dx12RhiImpl *>(pe::GetRHI().GetImpl());
                if (!rhi || !rhi->GetCbvSrvUavHeap())
                    return;
                for (const Dx12DynamicTable &table : dynamicTables)
                    rhi->GetCbvSrvUavHeap()->FreeRange(table.firstSlot, table.count);
            };

            ID3D12GraphicsCommandList *list = pe::GetDx12CommandList(cmd);
            if (!list)
            {
                freeDynamicTables();
                return false;
            }

            for (const Dx12DynamicTable &table : dynamicTables)
            {
                const uint32_t rootIdx = pe::Dx12CbvSrvUavRootIndex(
                    table.dxSpace == sourceDxSpace ? targetDxSpace : table.dxSpace);
                if (point == PipelineBindingPoint::Compute)
                    list->SetComputeRootDescriptorTable(rootIdx, table.gpuHandle);
                else
                    list->SetGraphicsRootDescriptorTable(rootIdx, table.gpuHandle);
            }

            cmd->AddAfterWaitCallback(
                [dynamicTables = std::move(dynamicTables)]()
                {
                    auto *rhi = static_cast<pe::Dx12RhiImpl *>(pe::GetRHI().GetImpl());
                    if (!rhi || !rhi->GetCbvSrvUavHeap())
                        return;
                    for (const Dx12DynamicTable &table : dynamicTables)
                        rhi->GetCbvSrvUavHeap()->FreeRange(table.firstSlot, table.count);
                });
            return true;
        }
#endif
    } // namespace

    void PushWebGPUImmediates(pe::CommandBuffer *cmd,
                              const WGPUPipelineLayoutImpl *layout,
                              const WebGPUImmediates &immediates,
                              bool isCompute,
                              WebGPUBindingCache *cache)
    {
        PushWebGPUImmediates(cmd, layout, immediates, isCompute);
        if (isCompute || !cache)
            return;

        if (!layout || layout->immediateSize == 0)
        {
            cache->lastRenderImmediatesSize = 0;
            return;
        }

        const uint32_t size = std::min<uint32_t>(
            layout->immediateSize,
            static_cast<uint32_t>(cache->lastRenderImmediates.size()));
        std::memcpy(cache->lastRenderImmediates.data(), immediates.data.data(), size);
        cache->lastRenderImmediatesSize = size;
    }

    bool BindWebGPURenderPipeline(pe::CommandBuffer *cmd,
                                  WGPURenderPipelineImpl *pipeline,
                                  WebGPUBindingCache *cache)
    {
        if (!cmd || !pipeline || pipeline->backendPipeline == 0)
            return false;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_VULKAN:
            if (cache && cache->renderPipeline == pipeline)
                return true;
            pe::GetVulkanCommandBuffer(cmd).bindPipeline(
                vk::PipelineBindPoint::eGraphics,
                vk::Pipeline{PeFromBackendHandle<VkPipeline>(pipeline->backendPipeline)});
            if (cache)
            {
                cache->renderPipeline = pipeline;
                if (!pipeline->layout || pipeline->layout->immediateSize == 0)
                    cache->lastRenderImmediatesSize = 0;
            }
            return true;
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
        {
            std::vector<uint32_t> strides;
            strides.resize(pipeline->vertexBufferLayouts.size(), 0u);
            for (size_t i = 0; i < pipeline->vertexBufferLayouts.size(); ++i)
            {
                const auto &layout = pipeline->vertexBufferLayouts[i];
                if (layout.used)
                    strides[i] = static_cast<uint32_t>(layout.arrayStride);
            }
            pe::Dx12CommandBufferImpl::From(cmd)->BindExternalRenderPipeline(
                PeFromBackendHandle<ID3D12PipelineState *>(pipeline->backendPipeline),
                ToDx12Topology(pipeline->primitiveTopology),
                strides);
            if (cache)
            {
                cache->renderPipeline = pipeline;
                if (!pipeline->layout || pipeline->layout->immediateSize == 0)
                    cache->lastRenderImmediatesSize = 0;
            }
            return true;
        }
#else
            return BackendUnsupported("render pipeline bind");
#endif
        default:
            return BackendUnsupported("render pipeline bind");
        }
    }

    bool BindWebGPUComputePipeline(pe::CommandBuffer *cmd,
                                   WGPUComputePipelineImpl *pipeline,
                                   WebGPUBindingCache *cache)
    {
        if (!cmd || !pipeline || pipeline->backendPipeline == 0)
            return false;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_VULKAN:
            if (cache && cache->computePipeline == pipeline)
                return true;
            pe::GetVulkanCommandBuffer(cmd).bindPipeline(
                vk::PipelineBindPoint::eCompute,
                vk::Pipeline{PeFromBackendHandle<VkPipeline>(pipeline->backendPipeline)});
            if (cache)
                cache->computePipeline = pipeline;
            return true;
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
            pe::Dx12CommandBufferImpl::From(cmd)->BindExternalComputePipeline(
                PeFromBackendHandle<ID3D12PipelineState *>(pipeline->backendPipeline));
            return true;
#else
            return BackendUnsupported("compute pipeline bind");
#endif
        default:
            return BackendUnsupported("compute pipeline bind");
        }
    }

    bool BindWebGPUBindGroup(pe::CommandBuffer *cmd,
                             PipelineBindingPoint point,
                             WGPUPipelineLayoutImpl *layout,
                             uint32_t groupIndex,
                             WGPUBindGroupImpl *group,
                             size_t dynamicOffsetCount,
                             const uint32_t *dynamicOffsets,
                             WebGPUBindingCache *cache)
    {
        if (!cmd || !layout || !group)
            return false;

        const auto &bgls = layout->bindGroupLayouts;
        if (groupIndex >= bgls.size() || !bgls[groupIndex])
            return false;
        if (!BglGroupEquivalent(group->layout, bgls[groupIndex]))
            return false;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_VULKAN:
        {
            if (layout->backendLayout == 0)
                return false;

            NoteBindingModel(cache, layout);

            if (layout->bindingModel == WGPUBindingModel::DescriptorBuffer)
            {
                if (!group->descriptorBufferValid || dynamicOffsetCount != 0)
                    return false;

                if (IsCachedBindGroup(cache, point, layout, groupIndex, group,
                                      dynamicOffsetCount, dynamicOffsets))
                    return true;

                if (!EnsureDescriptorBufferBound(cmd, layout->device, cache))
                    return false;

                vk::PipelineLayout vkLayout{
                    PeFromBackendHandle<VkPipelineLayout>(layout->backendLayout)};
                const uint32_t bufferIndex = 0;
                const vk::DeviceSize offset =
                    static_cast<vk::DeviceSize>(group->descriptorBufferOffset);
                pe::GetVulkanCommandBuffer(cmd).setDescriptorBufferOffsetsEXT(
                    ToVkBindPoint(point), vkLayout, groupIndex, 1,
                    &bufferIndex, &offset);
                CacheBindGroup(cache, point, layout, groupIndex, group,
                               dynamicOffsetCount, dynamicOffsets);
                return true;
            }

            if (!group->descriptor)
                return false;

            if (IsCachedBindGroup(cache, point, layout, groupIndex, group,
                                  dynamicOffsetCount, dynamicOffsets))
                return true;

            vk::PipelineLayout vkLayout{
                PeFromBackendHandle<VkPipelineLayout>(layout->backendLayout)};
            vk::DescriptorSet ds = pe::GetVulkanDescriptorSet(group->descriptor);
            pe::GetVulkanCommandBuffer(cmd).bindDescriptorSets(
                ToVkBindPoint(point), vkLayout, groupIndex, 1, &ds,
                static_cast<uint32_t>(dynamicOffsetCount), dynamicOffsets);
            CacheBindGroup(cache, point, layout, groupIndex, group,
                           dynamicOffsetCount, dynamicOffsets);
            return true;
        }
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
        {
            constexpr uint32_t kWebGPUDescriptorSourceSpace = 0;
            if (groupIndex >= pe::DX12_DESCRIPTOR_SPACE_COUNT)
                return false;

            bool allocationFailed = false;
            pe::Descriptor *dxDesc = EnsureWebGPUBindGroupDescriptor(group, &allocationFailed);
            if (!dxDesc)
            {
                if (allocationFailed)
                {
                    static constexpr const char *kMsg =
                        "BindWebGPUBindGroup: DX12 descriptor heap allocation failed";
                    ReportBindingError(group->device, cache, WGPUErrorType_OutOfMemory, kMsg);
                }
                return false;
            }

            if (point == PipelineBindingPoint::Compute)
            {
                pe::Dx12CommandBufferImpl::From(cmd)->BindExternalComputeDescriptorSpace(
                    dxDesc, kWebGPUDescriptorSourceSpace, groupIndex);
            }
            else
            {
                pe::Dx12CommandBufferImpl::From(cmd)->BindExternalRenderDescriptorSpace(
                    dxDesc, kWebGPUDescriptorSourceSpace, groupIndex);
            }

            bool dynamicAllocationFailed = false;
            if (!BindDx12DynamicTables(
                    cmd, point, kWebGPUDescriptorSourceSpace, groupIndex, group, dxDesc,
                    dynamicOffsetCount, dynamicOffsets, &dynamicAllocationFailed))
            {
                if (dynamicAllocationFailed)
                {
                    static constexpr const char *kMsg =
                        "BindWebGPUBindGroup: DX12 dynamic descriptor table allocation failed";
                    ReportBindingError(group->device, cache, WGPUErrorType_OutOfMemory, kMsg);
                }
                return false;
            }

            return true;
        }
#else
            return BackendUnsupported("bind group bind");
#endif
        default:
            return BackendUnsupported("bind group bind");
        }
    }

    void FlushPendingBarriers(pe::CommandBuffer *cmd)
    {
        if (cmd && pe::GetRHI().GetApi() == PE_GRAPHICS_API_VULKAN)
            pe::VulkanCommandBufferImpl::From(cmd)->FlushBarriers();
    }

    bool DispatchWebGPUCompute(pe::CommandBuffer *cmd, uint32_t x, uint32_t y, uint32_t z)
    {
        if (!cmd)
            return false;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_VULKAN:
            FlushPendingBarriers(cmd);
            pe::GetVulkanCommandBuffer(cmd).dispatch(x, y, z);
            return true;
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
            pe::Dx12CommandBufferImpl::From(cmd)->DispatchExternalCompute(x, y, z);
            return true;
#else
            return BackendUnsupported("compute dispatch");
#endif
        default:
            return BackendUnsupported("compute dispatch");
        }
    }

    bool BindWebGPUVertexBuffer(pe::CommandBuffer *cmd,
                                pe::Buffer *buffer,
                                size_t offset,
                                uint32_t firstBinding,
                                uint32_t bindingCount,
                                WebGPUBindingCache *cache,
                                uint32_t stride,
                                uint64_t size)
    {
        if (!cmd || !buffer)
            return false;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_VULKAN:
        {
            if (IsCachedVertexBuffer(cache, firstBinding, buffer, offset, bindingCount))
                return true;

            vk::Buffer vkBuffer = pe::GetVulkanBuffer(buffer);
            vk::DeviceSize vkOffset = static_cast<vk::DeviceSize>(offset);
            pe::GetVulkanCommandBuffer(cmd).bindVertexBuffers(
                firstBinding, bindingCount, &vkBuffer, &vkOffset);
            CacheVertexBuffer(cache, firstBinding, buffer, offset, bindingCount);
            return true;
        }
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
        {
            if (bindingCount == 0)
                return false;

            ID3D12GraphicsCommandList *list = pe::GetDx12CommandList(cmd);
            ID3D12Resource *res = pe::GetDx12BufferResource(buffer);
            if (!list || !res)
                return false;

            const uint64_t bufSize = buffer->Size();
            const uint64_t maxAvail = (offset <= bufSize) ? (bufSize - offset) : 0u;
            const uint64_t effectiveSize = (size <= maxAvail) ? size : maxAvail;

            if (effectiveSize > 0 &&
                (buffer->GetTrackInfo().accessMask & PE_ACCESS_VERTEX_ATTRIBUTE_READ) == 0)
            {
                pe::BufferBarrierInfo barrier{};
                barrier.buffer = buffer;
                barrier.stageMask = PE_STAGE_VERTEX_ATTRIBUTE_INPUT;
                barrier.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ;
                cmd->BufferBarrier(barrier);
            }

            D3D12_VERTEX_BUFFER_VIEW vbv{};
            if (effectiveSize > 0)
            {
                vbv.BufferLocation = res->GetGPUVirtualAddress() + static_cast<UINT64>(offset);
                vbv.SizeInBytes = static_cast<UINT>(std::min<uint64_t>(effectiveSize, UINT32_MAX));
            }
            vbv.StrideInBytes = stride;

            if (bindingCount == 1)
            {
                list->IASetVertexBuffers(firstBinding, 1, &vbv);
            }
            else
            {
                std::vector<D3D12_VERTEX_BUFFER_VIEW> views(bindingCount, vbv);
                list->IASetVertexBuffers(firstBinding, bindingCount, views.data());
            }

            return true;
        }
#else
            (void)stride;
            (void)size;
            return false;
#endif
        default:
            return false;
        }
    }

    bool BindWebGPUIndexBuffer(pe::CommandBuffer *cmd,
                               pe::Buffer *buffer,
                               size_t offset,
                               PeIndexType indexType,
                               WebGPUBindingCache *cache)
    {
        if (!cmd || !buffer)
            return false;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_VULKAN:
        {
            if (IsCachedIndexBuffer(cache, buffer, offset, indexType))
                return true;

            pe::GetVulkanCommandBuffer(cmd).bindIndexBuffer(
                pe::GetVulkanBuffer(buffer), offset, pe::ToVkIndexType(indexType));
            CacheIndexBuffer(cache, buffer, offset, indexType);
            return true;
        }
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
            cmd->BindIndexBuffer(buffer, offset, indexType);
            return true;
#else
            return false;
#endif
        default:
            return false;
        }
    }

    void DrawWebGPU(pe::CommandBuffer *cmd,
                    uint32_t vertexCount,
                    uint32_t instanceCount,
                    uint32_t firstVertex,
                    uint32_t firstInstance)
    {
        if (!cmd)
            return;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_VULKAN:
            pe::GetVulkanCommandBuffer(cmd).draw(
                vertexCount, instanceCount, firstVertex, firstInstance);
            return;
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
            if (auto *dxCmd = pe::Dx12CommandBufferImpl::From(cmd); dxCmd && dxCmd->Get())
            {
                const uint32_t special[3] = {firstVertex, firstInstance, 0u};
                dxCmd->Get()->SetGraphicsRoot32BitConstants(
                    pe::DX12_ROOT_CONSTANTS_INDEX, 3u, special, 16u);
            }
            cmd->Draw(vertexCount, instanceCount, firstVertex, firstInstance);
#endif
            return;
        default:
            return;
        }
    }

    void DrawIndexedWebGPU(pe::CommandBuffer *cmd,
                           uint32_t indexCount,
                           uint32_t instanceCount,
                           uint32_t firstIndex,
                           int32_t vertexOffset,
                           uint32_t firstInstance)
    {
        if (!cmd)
            return;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_VULKAN:
            pe::GetVulkanCommandBuffer(cmd).drawIndexed(
                indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
            return;
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
            if (auto *dxCmd = pe::Dx12CommandBufferImpl::From(cmd); dxCmd && dxCmd->Get())
            {
                const uint32_t special[3] = {static_cast<uint32_t>(vertexOffset), firstInstance, 0u};
                dxCmd->Get()->SetGraphicsRoot32BitConstants(
                    pe::DX12_ROOT_CONSTANTS_INDEX, 3u, special, 16u);
            }
            cmd->DrawIndexed(indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
#endif
            return;
        default:
            return;
        }
    }

    namespace
    {
        pe::Buffer *AllocateIndirectScratchBuffer(WGPUDeviceImpl *device,
                                                  PeBufferUsageFlags usage,
                                                  const char *name,
                                                  std::vector<pe::Buffer *> *retainedNativeBuffers,
                                                  WebGPUBindingCache *cache,
                                                  const char *errorMessage)
        {
            pe::Buffer *scratch = nullptr;
            try
            {
                scratch = pe::Buffer::Create({
                    .size = 32,
                    .usage = usage,
                    .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                    .name = name,
                });
            }
            catch (...)
            {
                scratch = nullptr;
            }

            if (!scratch)
            {
                ReportBindingError(device, cache, WGPUErrorType_OutOfMemory, errorMessage);
                return nullptr;
            }

            retainedNativeBuffers->push_back(scratch);
            return scratch;
        }
    } // namespace

#if defined(PE_WIN32)
    namespace
    {
        ID3D12CommandSignature *EnsureDx12IndirectDrawSignature(WGPUDeviceImpl *device, bool indexed)
        {
            if (!device || !device->rhi)
                return nullptr;

            std::lock_guard<std::mutex> lock(device->indirectValidationMutex);
            PeBackendHandle &cached =
                indexed ? device->dx12DrawIndexedIndirectSignature : device->dx12DrawIndirectSignature;
            if (cached)
                return PeFromBackendHandle<ID3D12CommandSignature *>(cached);

            auto *dx12 = static_cast<pe::Dx12RhiImpl *>(device->rhi->GetImpl());
            ID3D12Device *d3dDevice = dx12 ? dx12->GetDevice() : nullptr;
            ID3D12RootSignature *sharedRootSig =
                (dx12 && dx12->GetSharedRootSig()) ? dx12->GetSharedRootSig()->Get() : nullptr;
            if (!d3dDevice || !sharedRootSig)
                return nullptr;

            D3D12_INDIRECT_ARGUMENT_DESC arguments[2] = {};
            arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
            arguments[0].Constant.RootParameterIndex = pe::DX12_ROOT_CONSTANTS_INDEX;
            arguments[0].Constant.DestOffsetIn32BitValues = 16;
            arguments[0].Constant.Num32BitValuesToSet = 2;
            arguments[1].Type = indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED
                                        : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;

            D3D12_COMMAND_SIGNATURE_DESC desc{};
            desc.ByteStride = static_cast<UINT>(
                sizeof(uint32_t) * 2 +
                (indexed ? sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) : sizeof(D3D12_DRAW_ARGUMENTS)));
            desc.NumArgumentDescs = 2;
            desc.pArgumentDescs = arguments;

            ID3D12CommandSignature *sig = nullptr;
            if (FAILED(d3dDevice->CreateCommandSignature(&desc, sharedRootSig, IID_PPV_ARGS(&sig))) || !sig)
                return nullptr;

            cached = PeToBackendHandle(sig);
            return sig;
        }

        struct Dx12IndirectDrawValidationParams
        {
            uint32_t srcOffset = 0;
            uint32_t indexed = 0;
        };

        bool CompileDx12IndirectDrawValidationShader(Microsoft::WRL::ComPtr<IDxcBlob> &outDxil)
        {
            static constexpr char kDx12IndirectDrawValidationHlsl[] = R"HLSL(
cbuffer Params : register(b0)
{
    uint srcOffset;
    uint indexed;
};
ByteAddressBuffer src : register(t0);
RWByteAddressBuffer dst : register(u0);

[RootSignature("RootFlags(0), RootConstants(num32BitConstants=2, b0), SRV(t0), UAV(u0)")]
[numthreads(1, 1, 1)]
void main()
{
    if (indexed != 0u)
    {
        const uint4 a = src.Load4(srcOffset);
        const uint firstInstance = src.Load(srcOffset + 16u);
        const bool valid = (firstInstance == 0u);
        dst.Store2(0u, valid ? uint2(a.w, 0u) : uint2(0u, 0u));
        dst.Store4(8u, valid ? a : uint4(0u, 0u, 0u, 0u));
        dst.Store(24u, 0u);
    }
    else
    {
        const uint4 a = src.Load4(srcOffset);
        const bool valid = (a.w == 0u);
        dst.Store2(0u, valid ? uint2(a.z, 0u) : uint2(0u, 0u));
        dst.Store4(8u, valid ? uint4(a.x, a.y, a.z, 0u) : uint4(0u, 0u, 0u, 0u));
    }
}
)HLSL";

            Microsoft::WRL::ComPtr<IDxcUtils> utils;
            if (FAILED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) || !utils)
                return false;

            Microsoft::WRL::ComPtr<IDxcCompiler3> compiler;
            if (FAILED(DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))) || !compiler)
                return false;

            Microsoft::WRL::ComPtr<IDxcBlobEncoding> source;
            const HRESULT blobHr = utils->CreateBlob(
                kDx12IndirectDrawValidationHlsl,
                static_cast<UINT32>(sizeof(kDx12IndirectDrawValidationHlsl) - 1),
                CP_UTF8,
                &source);
            if (FAILED(blobHr) || !source)
                return false;

            DxcBuffer sourceBuffer{};
            sourceBuffer.Ptr = source->GetBufferPointer();
            sourceBuffer.Size = source->GetBufferSize();
            sourceBuffer.Encoding = 0;

            LPCWSTR dxcArgs[] = {L"-T", L"cs_6_0", L"-E", L"main", L"-O3"};
            Microsoft::WRL::ComPtr<IDxcResult> result;
            const HRESULT compileHr = compiler->Compile(
                &sourceBuffer,
                dxcArgs,
                static_cast<UINT32>(std::size(dxcArgs)),
                nullptr,
                IID_PPV_ARGS(&result));
            if (FAILED(compileHr) || !result)
                return false;

            HRESULT compileStatus = S_OK;
            result->GetStatus(&compileStatus);
            if (FAILED(compileStatus))
                return false;

            result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&outDxil), nullptr);
            return outDxil && outDxil->GetBufferPointer() && outDxil->GetBufferSize() > 0;
        }

        bool EnsureDx12IndirectDrawValidationPipeline(WGPUDeviceImpl *device)
        {
            if (!device || !device->rhi)
                return false;

            std::lock_guard<std::mutex> lock(device->indirectValidationMutex);
            if (device->dx12IndirectDrawValidationRootSig && device->dx12IndirectDrawValidationPso)
                return true;

            auto *dx12 = static_cast<pe::Dx12RhiImpl *>(device->rhi->GetImpl());
            ID3D12Device *d3dDevice = dx12 ? dx12->GetDevice() : nullptr;
            if (!d3dDevice)
                return false;

            Microsoft::WRL::ComPtr<IDxcBlob> dxil;
            if (!CompileDx12IndirectDrawValidationShader(dxil))
                return false;

            Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig;
            const HRESULT rootHr = d3dDevice->CreateRootSignature(
                0, dxil->GetBufferPointer(), dxil->GetBufferSize(), IID_PPV_ARGS(&rootSig));
            if (FAILED(rootHr) || !rootSig)
                return false;

            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = rootSig.Get();
            psoDesc.CS.pShaderBytecode = dxil->GetBufferPointer();
            psoDesc.CS.BytecodeLength = dxil->GetBufferSize();

            Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
            const HRESULT psoHr = d3dDevice->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso));
            if (FAILED(psoHr) || !pso)
                return false;

            device->dx12IndirectDrawValidationRootSig = PeToBackendHandle(rootSig.Detach());
            device->dx12IndirectDrawValidationPso = PeToBackendHandle(pso.Detach());
            return true;
        }

        bool ExecuteDx12IndirectDrawValidated(WGPUDeviceImpl *device,
                                              pe::CommandBuffer *cmd,
                                              pe::Dx12CommandBufferImpl *dxCmd,
                                              ID3D12GraphicsCommandList *list,
                                              pe::Buffer *indirectBuffer,
                                              ID3D12Resource *srcRes,
                                              uint64_t offset,
                                              ID3D12CommandSignature *cmdSig,
                                              std::vector<pe::Buffer *> *retainedNativeBuffers,
                                              bool indexed,
                                              WebGPUBindingCache *cache)
        {
            ID3D12PipelineState *graphicsPso =
                (cache && cache->renderPipeline && cache->renderPipeline->backendPipeline != 0)
                    ? PeFromBackendHandle<ID3D12PipelineState *>(
                          cache->renderPipeline->backendPipeline)
                    : nullptr;
            if (!graphicsPso)
            {
                static constexpr const char *kMsg =
                    "DrawIndirect: active DX12 graphics pipeline unavailable for indirect validation";
                ReportBindingError(device, cache, WGPUErrorType_Internal, kMsg);
                return false;
            }

            if (!EnsureDx12IndirectDrawValidationPipeline(device))
            {
                static constexpr const char *kMsg =
                    "DrawIndirect: DX12 indirect-first-instance validation pipeline unavailable";
                ReportBindingError(device, cache, WGPUErrorType_Internal, kMsg);
                return false;
            }

            static constexpr const char *kScratchErr =
                "DrawIndirect: failed to allocate DX12 indirect validation scratch buffer";
            pe::Buffer *scratch = AllocateIndirectScratchBuffer(
                device,
                PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_STORAGE_BUFFER,
                indexed ? "wgpu_dx12_indirect_draw_indexed_validated_args"
                        : "wgpu_dx12_indirect_draw_validated_args",
                retainedNativeBuffers,
                cache,
                kScratchErr);
            ID3D12Resource *scratchRes = scratch ? pe::GetDx12BufferResource(scratch) : nullptr;
            if (!scratch || !scratchRes)
            {
                if (scratch && !scratchRes)
                    ReportBindingError(device, cache, WGPUErrorType_OutOfMemory, kScratchErr);

                return false;
            }

            // GENERIC_READ keeps indirectBuffer simultaneously valid for the compute SRV
            // read and any concurrent vertex/index/uniform/SRV reads within the same render pass.
            pe::BufferBarrierInfo srcBarrier{};
            srcBarrier.buffer = indirectBuffer;
            srcBarrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_DRAW_INDIRECT;
            srcBarrier.accessMask = PE_ACCESS_MEMORY_READ;
            cmd->BufferBarrier(srcBarrier);

            pe::BufferBarrierInfo dstBarrier{};
            dstBarrier.buffer = scratch;
            dstBarrier.stageMask = PE_STAGE_COMPUTE_SHADER;
            dstBarrier.accessMask = PE_ACCESS_SHADER_WRITE;
            cmd->BufferBarrier(dstBarrier);
            dxCmd->FlushBarriers();

            const uint64_t alignedBase = offset & ~255ull;
            const uint32_t localOffset = static_cast<uint32_t>(offset - alignedBase);

            Dx12IndirectDrawValidationParams params{};
            params.srcOffset = localOffset;
            params.indexed = indexed ? 1u : 0u;

            auto *valRootSig = PeFromBackendHandle<ID3D12RootSignature *>(
                device->dx12IndirectDrawValidationRootSig);
            auto *valPso = PeFromBackendHandle<ID3D12PipelineState *>(
                device->dx12IndirectDrawValidationPso);

            list->SetComputeRootSignature(valRootSig);
            list->SetPipelineState(valPso);
            list->SetComputeRoot32BitConstants(0, 2, &params, 0);
            list->SetComputeRootShaderResourceView(1, srcRes->GetGPUVirtualAddress() + alignedBase);
            list->SetComputeRootUnorderedAccessView(2, scratchRes->GetGPUVirtualAddress());
            list->Dispatch(1, 1, 1);

            // Restore the bound graphics PSO immediately — compute dispatch shares only
            // the active pipeline state object with graphics in D3D12.
            list->SetPipelineState(graphicsPso);

            pe::BufferBarrierInfo indirectBarrier{};
            indirectBarrier.buffer = scratch;
            indirectBarrier.stageMask = PE_STAGE_DRAW_INDIRECT;
            indirectBarrier.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ;
            cmd->BufferBarrier(indirectBarrier);
            dxCmd->FlushBarriers();

            list->ExecuteIndirect(cmdSig, 1, scratchRes, 0, nullptr, 0);
            return true;
        }

        bool ExecuteDx12IndirectDraw(WGPUDeviceImpl *device,
                                     pe::CommandBuffer *cmd,
                                     pe::Buffer *indirectBuffer,
                                     uint64_t offset,
                                     std::vector<pe::Buffer *> *retainedNativeBuffers,
                                     bool indexed,
                                     WebGPUBindingCache *cache)
        {
            pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(cmd);
            ID3D12GraphicsCommandList *list = dxCmd ? dxCmd->Get() : nullptr;
            ID3D12Resource *srcRes = pe::GetDx12BufferResource(indirectBuffer);
            ID3D12CommandSignature *cmdSig = EnsureDx12IndirectDrawSignature(device, indexed);
            if (!list || !srcRes || !cmdSig || !retainedNativeBuffers)
            {
                static constexpr const char *kMsg =
                    "DrawIndirect: DX12 indirect draw command signature unavailable";
                ReportBindingError(device, cache, WGPUErrorType_Internal, kMsg);
                return false;
            }

            const bool allowFirstInstance =
                device &&
                wgpuDeviceHasFeature(device, WGPUFeatureName_IndirectFirstInstance) == WGPU_TRUE;
            if (!allowFirstInstance)
            {
                return ExecuteDx12IndirectDrawValidated(device,
                                                        cmd,
                                                        dxCmd,
                                                        list,
                                                        indirectBuffer,
                                                        srcRes,
                                                        offset,
                                                        cmdSig,
                                                        retainedNativeBuffers,
                                                        indexed,
                                                        cache);
            }

            static constexpr const char *kScratchErr =
                "DrawIndirect: failed to allocate DX12 indirect scratch buffer";
            pe::Buffer *scratch = AllocateIndirectScratchBuffer(
                device,
                PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                indexed ? "wgpu_dx12_indirect_draw_indexed_args"
                        : "wgpu_dx12_indirect_draw_args",
                retainedNativeBuffers,
                cache,
                kScratchErr);
            ID3D12Resource *scratchRes = scratch ? pe::GetDx12BufferResource(scratch) : nullptr;
            if (!scratch || !scratchRes)
            {
                if (scratch && !scratchRes)
                    ReportBindingError(device, cache, WGPUErrorType_OutOfMemory, kScratchErr);

                return false;
            }

            // GENERIC_READ keeps indirectBuffer simultaneously valid for CopyBufferRegion
            // and any concurrent vertex/index/uniform/SRV reads within the same render pass.
            pe::BufferBarrierInfo srcBarrier{};
            srcBarrier.buffer = indirectBuffer;
            srcBarrier.stageMask = PE_STAGE_TRANSFER | PE_STAGE_DRAW_INDIRECT;
            srcBarrier.accessMask = PE_ACCESS_MEMORY_READ;
            cmd->BufferBarrier(srcBarrier);

            pe::BufferBarrierInfo dstBarrier{};
            dstBarrier.buffer = scratch;
            dstBarrier.stageMask = PE_STAGE_TRANSFER;
            dstBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
            cmd->BufferBarrier(dstBarrier);
            dxCmd->FlushBarriers();

            // Pack [firstVertex/baseVertex, firstInstance] at bytes 0..7 for root constants
            // (b0, space0 packoffset(c4)), followed by the draw arguments at bytes 8..23/27.
            const uint64_t offsetFieldsByte = indexed ? (offset + 12u) : (offset + 8u);
            const uint64_t drawArgsBytes = indexed ? PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE
                                                   : PE_DRAW_INDIRECT_COMMAND_SIZE;
            list->CopyBufferRegion(scratchRes, 0, srcRes, offsetFieldsByte, sizeof(uint32_t) * 2);
            list->CopyBufferRegion(scratchRes, sizeof(uint32_t) * 2, srcRes, offset, drawArgsBytes);

            pe::BufferBarrierInfo indirectBarrier{};
            indirectBarrier.buffer = scratch;
            indirectBarrier.stageMask = PE_STAGE_DRAW_INDIRECT;
            indirectBarrier.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ;
            cmd->BufferBarrier(indirectBarrier);
            dxCmd->FlushBarriers();

            list->ExecuteIndirect(cmdSig, 1, scratchRes, 0, nullptr, 0);
            return true;
        }
    } // namespace
#endif

    namespace
    {
        // drawIndirect / drawIndexedIndirect, queue timeline (§17.2.4): without the
        // indirect-first-instance feature, a non-zero firstInstance makes the draw a GPU
        // no-op. Built offline from:
        //
        //     struct Params { uint64_t source; uint64_t destination; uint indexed; };
        //     [[vk::push_constant]] Params params;
        //
        //     [numthreads(1, 1, 1)]
        //     void main()
        //     {
        //         if (params.indexed != 0u)
        //         {
        //             const uint4 a = vk::RawBufferLoad<uint4>(params.source, 4);
        //             const uint firstInstance = vk::RawBufferLoad<uint>(params.source + 16ull, 4);
        //             const bool valid = (firstInstance == 0u);
        //             vk::RawBufferStore<uint4>(params.destination, valid ? a : uint4(0, 0, 0, 0), 4);
        //             vk::RawBufferStore<uint>(params.destination + 16ull, 0u, 4);
        //         }
        //         else
        //         {
        //             const uint4 a = vk::RawBufferLoad<uint4>(params.source, 4);
        //             const bool valid = (a.w == 0u);
        //             vk::RawBufferStore<uint4>(params.destination, valid ? a : uint4(0, 0, 0, 0), 4);
        //         }
        //     }
        //
        // with dxc -T cs_6_0 -E main -spirv -fspv-target-env=vulkan1.2 -O3 (Vulkan SDK 1.4.350.0).
        // clang-format off
        constexpr uint32_t kIndirectDrawValidationSpirv[] = {
            0x07230203, 0x00010500, 0x000e0000, 0x0000003d, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
            0x0000000b, 0x00020011, 0x000014e3, 0x0003000e, 0x000014e4, 0x00000001, 0x0006000f, 0x00000005,
            0x00000001, 0x6e69616d, 0x00000000, 0x00000002, 0x00060010, 0x00000001, 0x00000011, 0x00000001,
            0x00000001, 0x00000001, 0x00030003, 0x00000005, 0x00000258, 0x00090005, 0x00000003, 0x65707974,
            0x7375502e, 0x6e6f4368, 0x6e617473, 0x61502e74, 0x736d6172, 0x00000000, 0x00050006, 0x00000003,
            0x00000000, 0x72756f73, 0x00006563, 0x00060006, 0x00000003, 0x00000001, 0x74736564, 0x74616e69,
            0x006e6f69, 0x00050006, 0x00000003, 0x00000002, 0x65646e69, 0x00646578, 0x00040005, 0x00000002,
            0x61726170, 0x0000736d, 0x00040005, 0x00000001, 0x6e69616d, 0x00000000, 0x00050048, 0x00000003,
            0x00000000, 0x00000023, 0x00000000, 0x00050048, 0x00000003, 0x00000001, 0x00000023, 0x00000008,
            0x00050048, 0x00000003, 0x00000002, 0x00000023, 0x00000010, 0x00030047, 0x00000003, 0x00000002,
            0x00040015, 0x00000004, 0x00000020, 0x00000001, 0x0004002b, 0x00000004, 0x00000005, 0x00000002,
            0x00040015, 0x00000006, 0x00000020, 0x00000000, 0x0004002b, 0x00000006, 0x00000007, 0x00000000,
            0x0004002b, 0x00000004, 0x00000008, 0x00000000, 0x00040015, 0x00000009, 0x00000040, 0x00000000,
            0x0005002b, 0x00000009, 0x0000000a, 0x00000010, 0x00000000, 0x0004002b, 0x00000004, 0x0000000b,
            0x00000001, 0x00040017, 0x0000000c, 0x00000006, 0x00000004, 0x0007002c, 0x0000000c, 0x0000000d,
            0x00000007, 0x00000007, 0x00000007, 0x00000007, 0x0004002b, 0x00000004, 0x0000000e, 0x00000003,
            0x0005001e, 0x00000003, 0x00000009, 0x00000009, 0x00000006, 0x00040020, 0x0000000f, 0x00000009,
            0x00000003, 0x00020013, 0x00000010, 0x00030021, 0x00000011, 0x00000010, 0x00040020, 0x00000012,
            0x00000007, 0x0000000c, 0x00040020, 0x00000013, 0x00000007, 0x00000006, 0x00020014, 0x00000014,
            0x00040020, 0x00000015, 0x00000009, 0x00000006, 0x00040020, 0x00000016, 0x00000009, 0x00000009,
            0x00040020, 0x00000017, 0x000014e5, 0x0000000c, 0x00040020, 0x00000018, 0x000014e5, 0x00000006,
            0x0004003b, 0x0000000f, 0x00000002, 0x00000009, 0x00040017, 0x00000019, 0x00000014, 0x00000004,
            0x00050036, 0x00000010, 0x00000001, 0x00000000, 0x00000011, 0x000200f8, 0x0000001a, 0x0004003b,
            0x00000012, 0x0000001b, 0x00000007, 0x00050041, 0x00000015, 0x0000001c, 0x00000002, 0x00000005,
            0x0004003d, 0x00000006, 0x0000001d, 0x0000001c, 0x000500ab, 0x00000014, 0x0000001e, 0x0000001d,
            0x00000007, 0x000300f7, 0x0000001f, 0x00000000, 0x000400fa, 0x0000001e, 0x00000020, 0x00000021,
            0x000200f8, 0x00000020, 0x00050041, 0x00000016, 0x00000022, 0x00000002, 0x00000008, 0x0004003d,
            0x00000009, 0x00000023, 0x00000022, 0x0004007c, 0x00000017, 0x00000024, 0x00000023, 0x0006003d,
            0x0000000c, 0x00000025, 0x00000024, 0x00000002, 0x00000004, 0x00050080, 0x00000009, 0x00000026,
            0x00000023, 0x0000000a, 0x0004007c, 0x00000018, 0x00000027, 0x00000026, 0x0006003d, 0x00000006,
            0x00000028, 0x00000027, 0x00000002, 0x00000004, 0x000500aa, 0x00000014, 0x00000029, 0x00000028,
            0x00000007, 0x00050041, 0x00000016, 0x0000002a, 0x00000002, 0x0000000b, 0x0004003d, 0x00000009,
            0x0000002b, 0x0000002a, 0x00070050, 0x00000019, 0x0000002c, 0x00000029, 0x00000029, 0x00000029,
            0x00000029, 0x000600a9, 0x0000000c, 0x0000002d, 0x0000002c, 0x00000025, 0x0000000d, 0x0004007c,
            0x00000017, 0x0000002e, 0x0000002b, 0x0005003e, 0x0000002e, 0x0000002d, 0x00000002, 0x00000004,
            0x00050080, 0x00000009, 0x0000002f, 0x0000002b, 0x0000000a, 0x0004007c, 0x00000018, 0x00000030,
            0x0000002f, 0x0005003e, 0x00000030, 0x00000007, 0x00000002, 0x00000004, 0x000200f9, 0x0000001f,
            0x000200f8, 0x00000021, 0x00050041, 0x00000016, 0x00000031, 0x00000002, 0x00000008, 0x0004003d,
            0x00000009, 0x00000032, 0x00000031, 0x0004007c, 0x00000017, 0x00000033, 0x00000032, 0x0006003d,
            0x0000000c, 0x00000034, 0x00000033, 0x00000002, 0x00000004, 0x0003003e, 0x0000001b, 0x00000034,
            0x00050041, 0x00000013, 0x00000035, 0x0000001b, 0x0000000e, 0x0004003d, 0x00000006, 0x00000036,
            0x00000035, 0x000500aa, 0x00000014, 0x00000037, 0x00000036, 0x00000007, 0x00050041, 0x00000016,
            0x00000038, 0x00000002, 0x0000000b, 0x0004003d, 0x00000009, 0x00000039, 0x00000038, 0x00070050,
            0x00000019, 0x0000003a, 0x00000037, 0x00000037, 0x00000037, 0x00000037, 0x000600a9, 0x0000000c,
            0x0000003b, 0x0000003a, 0x00000034, 0x0000000d, 0x0004007c, 0x00000017, 0x0000003c, 0x00000039,
            0x0005003e, 0x0000003c, 0x0000003b, 0x00000002, 0x00000004, 0x000200f9, 0x0000001f, 0x000200f8,
            0x0000001f, 0x000100fd, 0x00010038,
        };
        // clang-format on

        // glslc -O check.comp -o check.spv
        // #version 450
        // layout(local_size_x = 1) in;
        // layout(binding = 0, std430) buffer Draw { uint args[5]; };
        // layout(push_constant) uniform Params { uint last; };
        // void main()
        // {
        //     if (args[last] != 0u)
        //     {
        //         args[0] = 0u;
        //         args[1] = 0u;
        //         args[2] = 0u;
        //         args[3] = 0u;
        //         args[4] = 0u;
        //     }
        // }
        // clang-format off
        constexpr uint32_t kIndirectDrawStorageSpirv[] = {
            0x07230203, 0x00010000, 0x000d000b, 0x00000028, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
            0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
            0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x00060010, 0x00000004, 0x00000011,
            0x00000001, 0x00000001, 0x00000001, 0x00040047, 0x00000008, 0x00000006, 0x00000004, 0x00030047,
            0x00000009, 0x00000003, 0x00050048, 0x00000009, 0x00000000, 0x00000023, 0x00000000, 0x00040047,
            0x0000000b, 0x00000021, 0x00000000, 0x00040047, 0x0000000b, 0x00000022, 0x00000000, 0x00030047,
            0x0000000e, 0x00000002, 0x00050048, 0x0000000e, 0x00000000, 0x00000023, 0x00000000, 0x00040047,
            0x00000027, 0x0000000b, 0x00000019, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
            0x00040015, 0x00000006, 0x00000020, 0x00000000, 0x0004002b, 0x00000006, 0x00000007, 0x00000005,
            0x0004001c, 0x00000008, 0x00000006, 0x00000007, 0x0003001e, 0x00000009, 0x00000008, 0x00040020,
            0x0000000a, 0x00000002, 0x00000009, 0x0004003b, 0x0000000a, 0x0000000b, 0x00000002, 0x00040015,
            0x0000000c, 0x00000020, 0x00000001, 0x0004002b, 0x0000000c, 0x0000000d, 0x00000000, 0x0003001e,
            0x0000000e, 0x00000006, 0x00040020, 0x0000000f, 0x00000009, 0x0000000e, 0x0004003b, 0x0000000f,
            0x00000010, 0x00000009, 0x00040020, 0x00000011, 0x00000009, 0x00000006, 0x00040020, 0x00000014,
            0x00000002, 0x00000006, 0x0004002b, 0x00000006, 0x00000017, 0x00000000, 0x00020014, 0x00000018,
            0x0004002b, 0x0000000c, 0x0000001d, 0x00000001, 0x0004002b, 0x0000000c, 0x0000001f, 0x00000002,
            0x0004002b, 0x0000000c, 0x00000021, 0x00000003, 0x0004002b, 0x0000000c, 0x00000023, 0x00000004,
            0x00040017, 0x00000025, 0x00000006, 0x00000003, 0x0004002b, 0x00000006, 0x00000026, 0x00000001,
            0x0006002c, 0x00000025, 0x00000027, 0x00000026, 0x00000026, 0x00000026, 0x00050036, 0x00000002,
            0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x00050041, 0x00000011, 0x00000012,
            0x00000010, 0x0000000d, 0x0004003d, 0x00000006, 0x00000013, 0x00000012, 0x00060041, 0x00000014,
            0x00000015, 0x0000000b, 0x0000000d, 0x00000013, 0x0004003d, 0x00000006, 0x00000016, 0x00000015,
            0x000500ab, 0x00000018, 0x00000019, 0x00000016, 0x00000017, 0x000300f7, 0x0000001b, 0x00000000,
            0x000400fa, 0x00000019, 0x0000001a, 0x0000001b, 0x000200f8, 0x0000001a, 0x00060041, 0x00000014,
            0x0000001c, 0x0000000b, 0x0000000d, 0x0000000d, 0x0003003e, 0x0000001c, 0x00000017, 0x00060041,
            0x00000014, 0x0000001e, 0x0000000b, 0x0000000d, 0x0000001d, 0x0003003e, 0x0000001e, 0x00000017,
            0x00060041, 0x00000014, 0x00000020, 0x0000000b, 0x0000000d, 0x0000001f, 0x0003003e, 0x00000020,
            0x00000017, 0x00060041, 0x00000014, 0x00000022, 0x0000000b, 0x0000000d, 0x00000021, 0x0003003e,
            0x00000022, 0x00000017, 0x00060041, 0x00000014, 0x00000024, 0x0000000b, 0x0000000d, 0x00000023,
            0x0003003e, 0x00000024, 0x00000017, 0x000200f9, 0x0000001b, 0x000200f8, 0x0000001b, 0x000100fd,
            0x00010038,
        };
        // clang-format on

        void CreateIndirectDrawStorage(WGPUDeviceImpl *device, vk::DescriptorSetLayout &setLayout)
        {
            const vk::Device gpu = pe::VulkanRhi::Device();
            constexpr vk::DescriptorType storage = vk::DescriptorType::eStorageBuffer;
            const vk::DescriptorSetLayoutBinding binding{0, storage, 1, vk::ShaderStageFlagBits::eCompute};
            setLayout = gpu.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{{}, 1, &binding});

            const vk::DescriptorPoolSize size{storage, 1};
            device->indirectDrawPool = gpu.createDescriptorPool(vk::DescriptorPoolCreateInfo{{}, 1, 1, &size});
            const vk::DescriptorSetAllocateInfo alloc{device->indirectDrawPool, 1, &setLayout};
            device->indirectDrawSet = gpu.allocateDescriptorSets(alloc)[0];

            device->indirectDrawScratch = pe::Buffer::Create({
                .size = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
                .usage = PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_INDIRECT_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "wgpu_vk_indirect_draw_storage",
            });
            if (!device->indirectDrawScratch)
                throw std::bad_alloc();

            const vk::DescriptorBufferInfo info{
                pe::GetVulkanBuffer(device->indirectDrawScratch), 0, PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE};
            const vk::WriteDescriptorSet write{device->indirectDrawSet, 0, 0, 1, storage, nullptr, &info};
            gpu.updateDescriptorSets(1, &write, 0, nullptr);
        }

        struct IndirectDrawValidationParams
        {
            uint64_t source = 0;
            uint64_t destination = 0;
            uint32_t indexed = 0;
            uint32_t pad = 0;
        };

        bool EnsureVulkanIndirectDrawValidationPipeline(WGPUDeviceImpl *device)
        {
            if (!device)
                return false;

            std::lock_guard<std::mutex> lock(device->indirectValidationMutex);
            if (device->indirectDrawValidationPipeline)
                return true;

            vk::Device vkDevice = pe::VulkanRhi::Device();
            vk::PipelineLayout layout{};
            vk::ShaderModule module{};
            vk::DescriptorSetLayout setLayout{};
            const bool storage = !device->rhi->GetCaps().bufferDeviceAddress;
            try
            {
                const uint32_t paramSize = storage ? sizeof(uint32_t) : sizeof(IndirectDrawValidationParams);
                const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, paramSize};
                vk::PipelineLayoutCreateInfo layoutInfo{};
                if (storage)
                {
                    CreateIndirectDrawStorage(device, setLayout);
                    layoutInfo.setLayoutCount = 1;
                    layoutInfo.pSetLayouts = &setLayout;
                }

                layoutInfo.pushConstantRangeCount = 1;
                layoutInfo.pPushConstantRanges = &range;
                layout = vkDevice.createPipelineLayout(layoutInfo);

                vk::ShaderModuleCreateInfo moduleInfo{};
                moduleInfo.codeSize = storage ? sizeof(kIndirectDrawStorageSpirv) : sizeof(kIndirectDrawValidationSpirv);
                moduleInfo.pCode = storage ? kIndirectDrawStorageSpirv : kIndirectDrawValidationSpirv;
                module = vkDevice.createShaderModule(moduleInfo);

                vk::ComputePipelineCreateInfo pipelineInfo{};
                pipelineInfo.stage.stage = vk::ShaderStageFlagBits::eCompute;
                pipelineInfo.stage.module = module;
                pipelineInfo.stage.pName = "main";
                pipelineInfo.layout = layout;
                const vk::Pipeline pipeline =
                    vkDevice.createComputePipeline(nullptr, pipelineInfo).value;

                vkDevice.destroyShaderModule(module);
                if (setLayout)
                    vkDevice.destroyDescriptorSetLayout(setLayout);

                device->indirectDrawValidationLayout =
                    PeToBackendHandle(static_cast<VkPipelineLayout>(layout));
                device->indirectDrawValidationPipeline =
                    PeToBackendHandle(static_cast<VkPipeline>(pipeline));
                return true;
            }
            catch (...)
            {
                if (module)
                    vkDevice.destroyShaderModule(module);

                if (layout)
                    vkDevice.destroyPipelineLayout(layout);
                if (setLayout)
                    vkDevice.destroyDescriptorSetLayout(setLayout);
                if (device->indirectDrawPool)
                {
                    vkDevice.destroyDescriptorPool(device->indirectDrawPool);
                    device->indirectDrawPool = nullptr;
                    device->indirectDrawSet = nullptr;
                }
                if (device->indirectDrawScratch)
                    pe::Buffer::Destroy(device->indirectDrawScratch);

                return false;
            }
        }

        void RestoreVulkanRenderImmediates(vk::CommandBuffer vkCmd, const WebGPUBindingCache *cache)
        {
            if (!cache || !cache->renderPipeline || !cache->renderPipeline->layout)
                return;

            const WGPUPipelineLayoutImpl *layout = cache->renderPipeline->layout;
            if (layout->backendLayout == 0 || cache->lastRenderImmediatesSize == 0)
                return;

            const uint32_t pushSize =
                std::min<uint32_t>(cache->lastRenderImmediatesSize, layout->immediateSize);
            if (pushSize == 0)
                return;

            constexpr vk::ShaderStageFlags kImmediateStages =
                vk::ShaderStageFlagBits::eVertex |
                vk::ShaderStageFlagBits::eFragment |
                vk::ShaderStageFlagBits::eCompute;
            const vk::PipelineLayout renderLayout{
                PeFromBackendHandle<VkPipelineLayout>(layout->backendLayout)};
            vkCmd.pushConstants(
                renderLayout, kImmediateStages, 0, pushSize, cache->lastRenderImmediates.data());
        }

        void IssueVulkanIndirectDraw(pe::CommandBuffer *cmd,
                                     pe::Buffer *buffer,
                                     size_t offset,
                                     bool indexed)
        {
            if (indexed)
            {
                cmd->DrawIndexedIndirect(buffer, offset, 1, PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
            }
            else
            {
                cmd->DrawIndirect(buffer, offset, 1, PE_DRAW_INDIRECT_COMMAND_SIZE);
            }
        }

        void ValidateVulkanDraw(WGPUDeviceImpl *device,
                                vk::CommandBuffer vkCmd,
                                pe::Buffer *indirectBuffer,
                                uint64_t offset,
                                pe::Buffer *scratch,
                                bool indexed)
        {
            const bool storage = device->indirectDrawScratch != nullptr;
            const vk::MemoryBarrier toShader{
                vk::AccessFlagBits::eMemoryWrite,
                vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite};
            vkCmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                                  vk::PipelineStageFlagBits::eComputeShader,
                                  {},
                                  toShader,
                                  {},
                                  {});

            const vk::PipelineLayout valLayout{
                PeFromBackendHandle<VkPipelineLayout>(device->indirectDrawValidationLayout)};
            const vk::Pipeline valPipeline{
                PeFromBackendHandle<VkPipeline>(device->indirectDrawValidationPipeline)};
            vkCmd.bindPipeline(vk::PipelineBindPoint::eCompute, valPipeline);
            if (storage)
            {
                vkCmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, valLayout, 0, device->indirectDrawSet, {});
                const uint32_t last = indexed ? 4u : 3u;
                vkCmd.pushConstants(valLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(last), &last);
            }
            else
            {
                IndirectDrawValidationParams params{};
                params.source = indirectBuffer->GetDeviceAddress() + offset;
                params.destination = scratch->GetDeviceAddress();
                params.indexed = indexed ? 1u : 0u;
                vkCmd.pushConstants(valLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(params), &params);
            }

            vkCmd.dispatch(1, 1, 1);

            const vk::MemoryBarrier toIndirect{
                vk::AccessFlagBits::eMemoryWrite, vk::AccessFlagBits::eIndirectCommandRead};
            vk::PipelineStageFlags writes = vk::PipelineStageFlagBits::eComputeShader;
            if (storage)
                writes |= vk::PipelineStageFlagBits::eTransfer;

            vkCmd.pipelineBarrier(writes,
                                  vk::PipelineStageFlagBits::eDrawIndirect,
                                  {},
                                  toIndirect,
                                  {},
                                  {});
        }

        bool ExecuteVulkanIndirectDraw(WGPUDeviceImpl *device,
                                       pe::CommandBuffer *cmd,
                                       pe::Buffer *indirectBuffer,
                                       uint64_t offset,
                                       std::vector<pe::Buffer *> *retainedNativeBuffers,
                                       bool indexed,
                                       WebGPUBindingCache *cache)
        {
            const bool allowFirstInstance =
                device &&
                wgpuDeviceHasFeature(device, WGPUFeatureName_IndirectFirstInstance) == WGPU_TRUE;
            if (allowFirstInstance)
            {
                IssueVulkanIndirectDraw(cmd, indirectBuffer, static_cast<size_t>(offset), indexed);
                return true;
            }

            const bool canSuspendResume =
                cache && cache->suspendRenderPass && cache->resumeRenderPass;
            if (!device || !retainedNativeBuffers || !canSuspendResume ||
                !EnsureVulkanIndirectDrawValidationPipeline(device))
            {
                static constexpr const char *kMsg =
                    "DrawIndirect: Vulkan indirect-first-instance validation pipeline unavailable";
                ReportBindingError(device, cache, WGPUErrorType_Internal, kMsg);
                return false;
            }

            static constexpr const char *kScratchErr =
                "DrawIndirect: failed to allocate Vulkan indirect validation scratch buffer";
            pe::Buffer *scratch = device->indirectDrawScratch;
            if (!scratch)
            {
                scratch = AllocateIndirectScratchBuffer(
                    device,
                    PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS,
                    indexed ? "wgpu_vk_indirect_draw_indexed_args"
                            : "wgpu_vk_indirect_draw_args",
                    retainedNativeBuffers,
                    cache,
                    kScratchErr);
                if (!scratch)
                    return false;
            }

            cache->suspendRenderPass(cache->renderPassUserData);

            vk::CommandBuffer vkCmd = pe::GetVulkanCommandBuffer(cmd);
            const bool storage = device->indirectDrawScratch != nullptr;
            if (storage)
            {
                // One queue, one immutable descriptor. Finish the previous indirect read before reuse.
                const vk::MemoryBarrier toCopy{
                    vk::AccessFlagBits::eMemoryWrite,
                    vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite};
                vkCmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                                      vk::PipelineStageFlagBits::eTransfer, {}, toCopy, {}, {});

                const vk::BufferCopy record{
                    offset, 0, indexed ? PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE : PE_DRAW_INDIRECT_COMMAND_SIZE};
                vkCmd.copyBuffer(pe::GetVulkanBuffer(indirectBuffer), pe::GetVulkanBuffer(scratch), record);
            }

            ValidateVulkanDraw(device, vkCmd, indirectBuffer, offset, scratch, indexed);
            cache->computePipeline = nullptr;
            RestoreVulkanRenderImmediates(vkCmd, cache);
            if (!cache->resumeRenderPass(cache->renderPassUserData))
            {
                static constexpr const char *kResumeErr =
                    "DrawIndirect: failed to resume Vulkan render pass after indirect validation";
                RecordBindingFailure(cache, WGPUErrorType_OutOfMemory, kResumeErr);
                return false;
            }

            IssueVulkanIndirectDraw(cmd, scratch, 0, indexed);
            return true;
        }
    } // namespace

    bool DrawIndirectWebGPU(WGPUDeviceImpl *device,
                            pe::CommandBuffer *cmd,
                            pe::Buffer *indirectBuffer,
                            uint64_t offset,
                            std::vector<pe::Buffer *> *retainedNativeBuffers,
                            WebGPUBindingCache *cache)
    {
        if (!cmd || !indirectBuffer)
            return false;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
            return ExecuteDx12IndirectDraw(
                device, cmd, indirectBuffer, offset, retainedNativeBuffers, false, cache);
#else
            (void)device;
            (void)offset;
            (void)retainedNativeBuffers;
            (void)cache;
            return BackendUnsupported("indirect draw");
#endif
        case PE_GRAPHICS_API_VULKAN:
            return ExecuteVulkanIndirectDraw(
                device, cmd, indirectBuffer, offset, retainedNativeBuffers, false, cache);
        default:
            return BackendUnsupported("indirect draw");
        }
    }

    bool DrawIndexedIndirectWebGPU(WGPUDeviceImpl *device,
                                   pe::CommandBuffer *cmd,
                                   pe::Buffer *indirectBuffer,
                                   uint64_t offset,
                                   std::vector<pe::Buffer *> *retainedNativeBuffers,
                                   WebGPUBindingCache *cache)
    {
        if (!cmd || !indirectBuffer)
            return false;

        switch (pe::GetRHI().GetApi())
        {
        case PE_GRAPHICS_API_DX12:
#if defined(PE_WIN32)
            return ExecuteDx12IndirectDraw(
                device, cmd, indirectBuffer, offset, retainedNativeBuffers, true, cache);
#else
            (void)device;
            (void)offset;
            (void)retainedNativeBuffers;
            (void)cache;
            return BackendUnsupported("indexed indirect draw");
#endif
        case PE_GRAPHICS_API_VULKAN:
            return ExecuteVulkanIndirectDraw(
                device, cmd, indirectBuffer, offset, retainedNativeBuffers, true, cache);
        default:
            return BackendUnsupported("indexed indirect draw");
        }
    }

    bool RebindWebGPUCompatibleBindGroups(
        pe::CommandBuffer *cmd,
        PipelineBindingPoint point,
        WGPUPipelineLayoutImpl *layout,
        const std::vector<WGPUBindGroupImpl *> &currentBindGroups,
        const std::vector<std::vector<uint32_t>> *currentDynamicOffsets,
        WebGPUBindingCache *cache)
    {
        if (!cmd || !layout)
            return true;

        if (cache && cache->allocationFailed)
            return false;

        const auto &bgls = layout->bindGroupLayouts;
        for (size_t i = 0; i < currentBindGroups.size() && i < bgls.size(); ++i)
        {
            WGPUBindGroupImpl *bg = currentBindGroups[i];
            if (!HasBindGroupDescriptor(bg) || !bgls[i])
                continue;
            if (!BglGroupEquivalent(bg->layout, bgls[i]))
                continue;

            const std::vector<uint32_t> *dynOffsets =
                (currentDynamicOffsets && i < currentDynamicOffsets->size())
                    ? &(*currentDynamicOffsets)[i]
                    : nullptr;
            BindWebGPUBindGroup(cmd, point, layout, static_cast<uint32_t>(i), bg,
                                dynOffsets ? dynOffsets->size() : 0u,
                                (dynOffsets && !dynOffsets->empty()) ? dynOffsets->data() : nullptr,
                                cache);
            if (cache && cache->allocationFailed)
                return false;
        }

        return true;
    }
} // namespace pwgpu
