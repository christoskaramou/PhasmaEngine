#include "QueryCommands.h"

#include "Buffer.h"
#include "Device.h"
#include "QuerySet.h"
#include "Utils.h"

#include "API/Command.h"
#include "API/QueryPool.h"
#include "API/RHI.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/VulkanBufferImpl.h"
#include "API/Vulkan/VulkanCommandBufferImpl.h"
#if defined(PE_WIN32)
#include "API/DX12/Dx12CommandBufferImpl.h"
#endif

namespace pwgpu
{
    namespace
    {
        QueryBackendResult QueryInternalError(std::string message)
        {
            QueryBackendResult result;
            result.errorType = WGPUErrorType_Internal;
            result.message = std::move(message);
            return result;
        }

        PeGraphicsApi DeviceApi(WGPUDeviceImpl *device)
        {
            return (device && device->rhi) ? device->rhi->GetApi() : pe::GetRHI().GetApi();
        }

        PeGraphicsApi QuerySetApi(WGPUQuerySetImpl *querySet)
        {
            return querySet ? DeviceApi(querySet->device) : pe::GetRHI().GetApi();
        }

        bool BackendUnsupported(const char *operation, PeGraphicsApi api)
        {
            PE_ERROR("[WebGPU] query %s has no %s backend path yet",
                     operation, PeGraphicsApiName(api));
            return false;
        }

        PeQueryType ToPeQueryType(WGPUQueryType type)
        {
            return type == WGPUQueryType_Timestamp ? PE_QUERY_TYPE_TIMESTAMP : PE_QUERY_TYPE_OCCLUSION;
        }

        bool QueryIndexInRange(uint32_t queryIndex, uint32_t firstQuery, uint32_t queryCount)
        {
            const uint64_t idx = queryIndex;
            const uint64_t rangeBegin = firstQuery;
            const uint64_t rangeEnd = rangeBegin + queryCount;
            return idx >= rangeBegin && idx < rangeEnd;
        }
    } // namespace

    QueryBackendResult CreateWebGPUQuerySetBackend(WGPUDeviceImpl *device,
                                                   WGPUQueryType type,
                                                   uint32_t count)
    {
        if (!device || count == 0)
            return QueryInternalError("createQuerySet: invalid backend creation descriptor");

        pe::QueryPoolDesc desc{};
        desc.type = ToPeQueryType(type);
        desc.count = count;
        desc.name = "WebGPUQuerySet";

        pe::QueryPool *pool = nullptr;
        try
        {
            pool = pe::QueryPool::Create(desc);
        }
        catch (...)
        {
            return QueryInternalError("createQuerySet: backend query pool creation failed");
        }
        if (!pool)
            return QueryInternalError("createQuerySet: backend query pool creation failed");

        QueryBackendResult result;
        result.backendQueryPool = pool;
        return result;
    }

    bool ResetWebGPUQuerySet(pe::CommandBuffer *cmd,
                             WGPUQuerySetImpl *querySet,
                             uint32_t firstQuery,
                             uint32_t queryCount)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool || queryCount == 0)
            return false;

        // Vulkan records vkCmdResetQueryPool; DX12 has no reset (slots are reused on
        // the next Begin/EndQuery). Both honored by the neutral CommandBuffer method.
        cmd->ResetQueryPool(querySet->backendQueryPool, firstQuery, queryCount);
        return true;
    }

    bool BeginWebGPUOcclusionQuery(pe::CommandBuffer *cmd,
                                   WGPUQuerySetImpl *querySet,
                                   uint32_t queryIndex)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool)
            return false;

        cmd->BeginQuery(querySet->backendQueryPool, queryIndex);
        return true;
    }

    bool EndWebGPUOcclusionQuery(pe::CommandBuffer *cmd,
                                 WGPUQuerySetImpl *querySet,
                                 uint32_t queryIndex)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool)
            return false;

        cmd->EndQuery(querySet->backendQueryPool, queryIndex);
        return true;
    }

    bool WriteWebGPUTimestamp(pe::CommandBuffer *cmd,
                              WGPUQuerySetImpl *querySet,
                              uint32_t queryIndex)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool)
            return false;

        cmd->WriteTimestamp(querySet->backendQueryPool, queryIndex);
        return true;
    }

    void MarkWebGPUQueryRangeReset(WGPUQuerySetImpl *querySet,
                                   uint32_t firstQuery,
                                   uint32_t queryCount)
    {
        if (!querySet || queryCount == 0)
            return;

        const uint64_t rangeBegin = firstQuery;
        const uint64_t rangeEnd = rangeBegin + queryCount;
        for (auto it = querySet->submittedIndices.begin(); it != querySet->submittedIndices.end();)
        {
            const uint64_t idx = *it;
            if (idx >= rangeBegin && idx < rangeEnd)
                it = querySet->submittedIndices.erase(it);
            else
                ++it;
        }
    }

    void MarkWebGPUQueryWritten(WGPUQuerySetImpl *querySet,
                                uint32_t queryIndex)
    {
        if (!querySet)
            return;

        querySet->submittedIndices.insert(queryIndex);
    }

    bool ResolveWebGPUQuerySet(pe::CommandBuffer *cmd,
                               WGPUQuerySetImpl *querySet,
                               uint32_t firstQuery,
                               uint32_t queryCount,
                               WGPUBufferImpl *dst,
                               uint64_t dstOffset)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool ||
            !dst || !dst->peBuffer || queryCount == 0)
            return false;

        // WebGPU requires unbegun slots to resolve to zero; only submitted written indices
        // carry a real result. Zero-init the range, then copy just the written slots. The
        // native copy is issued through the neutral CommandBuffer::ResolveQueryPool; the
        // surrounding zero-fill + state handling stays backend-specific.
        const uint64_t totalBytes = static_cast<uint64_t>(queryCount) * sizeof(uint64_t);

        switch (QuerySetApi(querySet))
        {
        case PE_GRAPHICS_API_VULKAN:
        {
            pwgpu::FlushPendingBarriers(cmd);

            // Order any prior commands on dst (from earlier command segments) before zero-fill.
            vk::MemoryBarrier2 priorToFill{};
            priorToFill.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands;
            priorToFill.srcAccessMask =
                vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
            priorToFill.dstStageMask = vk::PipelineStageFlagBits2::eClear;
            priorToFill.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;
            vk::DependencyInfo preDep{};
            preDep.memoryBarrierCount = 1;
            preDep.pMemoryBarriers = &priorToFill;
            pe::GetVulkanCommandBuffer(cmd).pipelineBarrier2(preDep);

            pe::GetVulkanCommandBuffer(cmd).fillBuffer(
                pe::GetVulkanBuffer(dst->peBuffer), dstOffset, totalBytes, 0u);

            vk::MemoryBarrier2 fillToCopy{};
            fillToCopy.srcStageMask = vk::PipelineStageFlagBits2::eClear;
            fillToCopy.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
            fillToCopy.dstStageMask = vk::PipelineStageFlagBits2::eCopy;
            fillToCopy.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;

            vk::MemoryBarrier2 workToCopy{};
            workToCopy.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands;
            workToCopy.srcAccessMask = vk::AccessFlagBits2::eMemoryWrite;
            workToCopy.dstStageMask = vk::PipelineStageFlagBits2::eCopy;
            workToCopy.dstAccessMask =
                vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite;

            vk::MemoryBarrier2 mbs[2] = {fillToCopy, workToCopy};
            vk::DependencyInfo dep{};
            dep.memoryBarrierCount = 2;
            dep.pMemoryBarriers = mbs;
            pe::GetVulkanCommandBuffer(cmd).pipelineBarrier2(dep);

            for (uint32_t idx : querySet->submittedIndices)
            {
                if (!QueryIndexInRange(idx, firstQuery, queryCount))
                    continue;

                const uint64_t slotOffset =
                    dstOffset + static_cast<uint64_t>(idx - firstQuery) * sizeof(uint64_t);
                cmd->ResolveQueryPool(querySet->backendQueryPool, idx, 1,
                                      dst->peBuffer, slotOffset, sizeof(uint64_t),
                                      PE_QUERY_RESULT_64_BIT | PE_QUERY_RESULT_WAIT);
            }

            return true;
        }
#if defined(PE_WIN32)
        case PE_GRAPHICS_API_DX12:
        {
            // wgpuCommandEncoderResolveQuerySet transitioned dst to COPY_DEST at the end of
            // the preceding segment, so dst is already in COPY_DEST at this point on the GPU
            // timeline. Avoid calling cmd->FillBuffer(dst) which would read a later segment's
            // CPU-tracked state and emit a mismatched transition; copy directly from the
            // engine's zero fill source instead.
            pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(cmd);
            ID3D12GraphicsCommandList *list = dxCmd->Get();
            pe::Buffer *fillSrc = pe::GetRHI().GetDx12FillSource(0u);
            ID3D12Resource *dstRes = pe::GetDx12BufferResource(dst->peBuffer);
            if (fillSrc && fillSrc->Size() > 0 && dstRes && list)
            {
                pe::BufferBarrierInfo srcBarrier{};
                srcBarrier.buffer = fillSrc;
                srcBarrier.stageMask = PE_STAGE_TRANSFER;
                srcBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
                cmd->BufferBarrier(srcBarrier);
                dxCmd->FlushBarriers();

                ID3D12Resource *srcRes = pe::GetDx12BufferResource(fillSrc);
                const uint64_t chunkMax = fillSrc->Size();
                uint64_t remaining = totalBytes;
                uint64_t curOffset = dstOffset;
                while (remaining > 0)
                {
                    const uint64_t chunk = std::min(remaining, chunkMax);
                    list->CopyBufferRegion(dstRes, curOffset, srcRes, 0, chunk);
                    curOffset += chunk;
                    remaining -= chunk;
                }
            }
            else
            {
                cmd->FillBuffer(dst->peBuffer, static_cast<size_t>(dstOffset),
                                static_cast<size_t>(totalBytes), 0u);
            }

            for (uint32_t idx : querySet->submittedIndices)
            {
                if (!QueryIndexInRange(idx, firstQuery, queryCount))
                    continue;

                const uint64_t slotOffset =
                    dstOffset + static_cast<uint64_t>(idx - firstQuery) * sizeof(uint64_t);
                cmd->ResolveQueryPool(querySet->backendQueryPool, idx, 1,
                                      dst->peBuffer, slotOffset, sizeof(uint64_t),
                                      PE_QUERY_RESULT_64_BIT);
            }

            return true;
        }
#endif
        default:
            return BackendUnsupported("resolve", QuerySetApi(querySet));
        }
    }
} // namespace pwgpu
