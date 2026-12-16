#include "Device.h"
#include "Buffer.h"
#include "Texture.h"
#include "ExternalTexture.h"
#include "BindGroup.h"
#include "RenderBundle.h"
#include "CommandEncoder.h"
#include "FormatMap.h"
#include "Instance.h"
#include "QuerySet.h"
#include "QueryCommands.h"
#include "Utils.h"
#include "API/Command.h"
#include "API/QueryPool.h"
#include "API/Queue.h"
#include "API/Semaphore.h"
#include "API/Image.h"
#include "API/ImageView.h"
#include "API/Buffer.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/VulkanCommandBufferImpl.h"
#include "API/RHI.h"
#include "API/StagingManager.h"
#if defined(PE_WIN32)
#include "API/DX12/Dx12CommandBufferImpl.h"
#include "API/DX12/Dx12ImageImpl.h"
#endif

#undef MemoryBarrier

pe::Semaphore *WGPUQueueImpl::GetSemaphore() const
{
    return peQueue ? peQueue->GetSubmissionsSemaphore() : nullptr;
}

void WGPUQueueImpl::RecyclePendingSubmits()
{
    pe::Semaphore *sem = GetSemaphore();
    if (!sem)
        return;
    const uint64_t completedSerial = sem->GetValue();

    bool recycledAny = false;
    {
        std::lock_guard<std::mutex> lock(pendingMutex);
        auto it = pendingSubmits.begin();
        while (it != pendingSubmits.end())
        {
            if (completedSerial >= it->serial)
            {
                it->cmd->Wait();
                it->cmd->Return();
                for (auto *view : it->nativeImageViews)
                    pe::ImageView::Destroy(view);
                for (auto *native : it->nativeBuffers)
                    pe::Buffer::Destroy(native);
                it = pendingSubmits.erase(it);
                recycledAny = true;
            }
            else
            {
                ++it;
            }
        }
    }

    if (auto *sm = pe::GetRHI().GetStagingManager())
        sm->RemoveUnused();
    if (device)
    {
        device->ReclaimCompletedDeferredResources();
        if (recycledAny)
            device->dx12EvictionEpoch.fetch_add(1, std::memory_order_release);
    }
}

namespace
{
    void DestroyVulkanDescriptorPools(std::vector<PeBackendHandle> &pools)
    {
        if (pools.empty())
            return;

        if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_VULKAN)
        {
            vk::Device vkDevice = pe::VulkanRhi::Device();
            for (PeBackendHandle pool : pools)
            {
                if (pool)
                {
                    vkDevice.destroyDescriptorPool(vk::DescriptorPool{
                        PeFromBackendHandle<VkDescriptorPool>(pool)});
                }
            }
        }

        pools.clear();
    }
} // namespace

#if defined(PE_WIN32)
namespace
{
    UINT CalcDx12Subresource(UINT mipSlice, UINT arraySlice, UINT planeSlice, UINT mipLevels, UINT arraySize)
    {
        return mipSlice + arraySlice * mipLevels + planeSlice * mipLevels * arraySize;
    }

    uint64_t AlignUpU64(uint64_t value, uint64_t alignment)
    {
        return (value + alignment - 1) & ~(alignment - 1);
    }

    bool Dx12WriteTexturePlaneAndFormat(WGPUTextureImpl *tex,
                                        WGPUTextureAspect aspect,
                                        UINT &outPlaneSlice,
                                        DXGI_FORMAT &outFootprintFormat)
    {
        if (!tex || !tex->image)
            return false;

        const DXGI_FORMAT viewFmt = pe::Dx12ImageImpl::From(tex->image)->GetViewFormat();
        if (aspect == WGPUTextureAspect_StencilOnly || tex->format == WGPUTextureFormat_Stencil8)
        {
            if (viewFmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                viewFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
            {
                outPlaneSlice = 1;
                outFootprintFormat = DXGI_FORMAT_R8_UINT;
                return true;
            }

            return false;
        }

        if (aspect == WGPUTextureAspect_DepthOnly || pwgpu::HasDepthAspect(tex->format))
        {
            outPlaneSlice = 0;
            if (viewFmt == DXGI_FORMAT_D16_UNORM)
            {
                outFootprintFormat = DXGI_FORMAT_R16_UNORM;
                return true;
            }

            if (viewFmt == DXGI_FORMAT_D32_FLOAT ||
                viewFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
            {
                outFootprintFormat = DXGI_FORMAT_R32_FLOAT;
                return true;
            }

            return false;
        }

        outPlaneSlice = 0;
        outFootprintFormat = viewFmt;
        return viewFmt != DXGI_FORMAT_UNKNOWN;
    }
} // namespace
#endif

extern "C"
{

    void wgpuQueueAddRef(WGPUQueue queue)
    {
        if (queue)
            queue->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuQueueRelease(WGPUQueue queue)
    {
        if (!queue)
            return;
        if (queue->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete queue;
    }

    // ---- §19.1 submit() ----

    void wgpuQueueSubmit(WGPUQueue queue, size_t commandCount, WGPUCommandBuffer const *commands)
    {
        if (!queue || !queue->peQueue)
            return;
        if (!commandCount || !commands)
            return;

        // §22 device-lost: operations that send no message back skip their usual steps.
        // Return backing command buffers and mark CBs submitted so later release is safe.
        if (queue->device && queue->device->destroyed)
        {
            for (size_t i = 0; i < commandCount; ++i)
            {
                if (!commands[i])
                    continue;
                commands[i]->ReturnUnsubmittedCommandBuffers();
                commands[i]->retained.ReleaseAll();
                commands[i]->submitted = true;
            }
            return;
        }

        queue->RecyclePendingSubmits();
        if (queue->device)
            queue->device->ReclaimCompletedDeferredResources();

        std::vector<WGPUCommandBuffer> validCBs;
        validCBs.reserve(commandCount);

        bool submitInvalid = false;
        auto failSubmit = [&](const char *msg)
        {
            if (!submitInvalid && queue->device)
                queue->device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
            submitInvalid = true;
        };

        {
            std::unordered_set<WGPUCommandBuffer> seen;
            seen.reserve(commandCount);
            for (size_t i = 0; i < commandCount; ++i)
            {
                WGPUCommandBuffer cb = commands[i];
                if (!cb)
                    continue;
                if (!seen.insert(cb).second)
                {
                    failSubmit("Submit: commandBuffers must be unique (duplicate entry)");
                    break;
                }
            }
        }

        for (size_t i = 0; i < commandCount && !submitInvalid; ++i)
        {
            WGPUCommandBuffer cb = commands[i];
            if (!cb)
            {
                failSubmit("Submit: command buffer is null");
                break;
            }

            if (cb->submitted)
            {
                failSubmit("Submit: command buffer has already been submitted");
                break;
            }

            if (cb->invalid)
            {
                failSubmit("Submit: command buffer is invalid");
                break;
            }

            // §3.3: bind group references a resource destroyed before submit.
            if (cb->deferredResourceError)
            {
                failSubmit("Submit: command buffer references a destroyed resource");
                break;
            }

            if (cb->device && queue->device && cb->device != queue->device)
            {
                failSubmit("Submit: command buffer belongs to a different device");
                break;
            }

            if (cb->segments.empty())
            {
                failSubmit("Submit: command buffer has no backing command list");
                break;
            }

            for (auto *buf : cb->retained.usedBuffers)
            {
                if (!buf)
                    continue;
                std::lock_guard<std::mutex> lock(buf->stateMutex);
                if (buf->internalState != BufferInternalState::Available)
                {
                    failSubmit("Submit: buffer [[internal state]] is not 'available'");
                    break;
                }
            }
            if (submitInvalid)
                break;

            for (auto *tv : cb->retained.textureViews)
            {
                if (!tv || !tv->texture)
                    continue;
                if (tv->texture->destroyed || tv->texture->invalid)
                {
                    failSubmit("Submit: command buffer references a destroyed texture");
                    break;
                }
            }
            if (submitInvalid)
                break;

            for (auto *tex : cb->retained.usedTextures)
            {
                if (!tex)
                    continue;
                if (tex->destroyed || tex->invalid)
                {
                    failSubmit("Submit: command buffer references a destroyed texture");
                    break;
                }
            }
            if (submitInvalid)
                break;

            auto scanBg = [&](WGPUBindGroupImpl *bg) -> bool
            {
                if (!bg)
                    return false;
                for (auto &use : bg->bufferUses)
                {
                    WGPUBufferImpl *buf = use.buffer;
                    if (!buf)
                        continue;
                    std::lock_guard<std::mutex> lock(buf->stateMutex);
                    if (buf->internalState != BufferInternalState::Available)
                    {
                        failSubmit("Submit: bind group references a destroyed buffer");
                        return true;
                    }
                }
                for (auto &use : bg->textureUses)
                {
                    if (!use.view || !use.view->texture)
                        continue;
                    if (use.view->texture->destroyed || use.view->texture->invalid)
                    {
                        failSubmit("Submit: bind group references a destroyed texture");
                        return true;
                    }
                }
                for (auto *et : bg->retainedExternalTextures)
                {
                    if (!et)
                        continue;

                    if (et->expired || et->invalid)
                    {
                        failSubmit("Submit: bind group references an expired external texture");
                        return true;
                    }
                }
                return false;
            };

            for (auto *bg : cb->retained.bindGroups)
            {
                if (scanBg(bg))
                    break;
            }
            if (submitInvalid)
                break;

            for (auto *rb : cb->retained.renderBundles)
            {
                if (!rb)
                    continue;
                for (auto *bg : rb->retainedBindGroups)
                {
                    if (scanBg(bg))
                        break;
                }
                if (submitInvalid)
                    break;
            }
            if (submitInvalid)
                break;

            for (auto *rb : cb->retained.renderBundles)
            {
                if (!rb)
                    continue;
                for (auto *buf : rb->retainedBuffers)
                {
                    if (!buf)
                        continue;
                    std::lock_guard<std::mutex> lock(buf->stateMutex);
                    if (buf->internalState != BufferInternalState::Available)
                    {
                        failSubmit("Submit: render bundle references a destroyed buffer");
                        break;
                    }
                }
                if (submitInvalid)
                    break;
            }
            if (submitInvalid)
                break;

            for (auto *qs : cb->retained.querySets)
            {
                if (qs && qs->destroyed)
                {
                    failSubmit("Submit: command buffer references a destroyed query set");
                    break;
                }
            }
            if (submitInvalid)
                break;

            validCBs.push_back(cb);
        }

        if (submitInvalid || validCBs.empty())
        {
            // Submit failed — the cb will never execute, so return its backing
            // pe::CommandBuffers to the RHI pool before marking submitted. Without
            // this, wgpuCommandBufferRelease sees submitted=true and skips Return,
            // leaking the CB + its cached GpuTimers + Event at RHI shutdown.
            for (size_t i = 0; i < commandCount; ++i)
            {
                if (!commands[i])
                    continue;
                commands[i]->ReturnUnsubmittedCommandBuffers();
                commands[i]->retained.ReleaseAll();
                commands[i]->submitted = true;
            }
            return;
        }

        for (auto *cb : validCBs)
            cb->submitted = true;

        struct QuerySetSnapshot
        {
            std::unordered_set<uint32_t> submittedIndices;
            std::unordered_map<uint32_t, std::vector<pe::QueryPool *>> vulkanContinuationPools;
        };

        std::vector<pe::CommandBuffer *> submitCmds;
        std::vector<WGPUCommandBuffer> submitCmdOwners;
        submitCmds.reserve(validCBs.size());
        submitCmdOwners.reserve(validCBs.size());
        std::vector<pe::QueryPool *> retiredQueryPools;
        std::unordered_map<WGPUQuerySetImpl *, QuerySetSnapshot> querySnapshots;
        std::vector<pe::QueryPool *> addedContinuationPools;
        std::vector<pe::Buffer *> resolveScratchBuffers;
        std::vector<PeBackendHandle> resolveDescriptorPools;
        bool resolveFailed = false;
        bool resolveErrorReported = false;

        auto snapshotQuerySet = [&](WGPUQuerySetImpl *qs)
        {
            if (!qs)
                return;

            if (querySnapshots.find(qs) != querySnapshots.end())
                return;

            querySnapshots.emplace(qs,
                                   QuerySetSnapshot{
                                       qs->submittedIndices,
                                       qs->vulkanContinuationPools,
                                   });
        };

        // Replay segments in exact submission order: apply recorded query ops to the
        // queue-timeline submittedIndices before recording any DeferredResolve segment.
        for (auto *cb : validCBs)
        {
            bool attachedNative = false;
            for (auto &seg : cb->segments)
            {
                if (seg.kind == WGPUCommandSegment::Kind::CommandBuffer)
                {
                    if (seg.cmd)
                    {
                        submitCmds.push_back(seg.cmd);
                        submitCmdOwners.push_back(attachedNative ? nullptr : cb);
                        attachedNative = true;
                        seg.cmd = nullptr;
                    }

                    for (WGPUQueryOp &op : seg.queryOps)
                    {
                        switch (op.kind)
                        {
                        case WGPUQueryOp::Kind::Reset:
                            snapshotQuerySet(op.querySet);
                            pwgpu::MarkWebGPUQueryRangeReset(op.querySet,
                                                             op.firstQuery,
                                                             op.queryCount,
                                                             &retiredQueryPools);
                            break;
                        case WGPUQueryOp::Kind::AppendContinuation:
                            snapshotQuerySet(op.querySet);
                            if (op.querySet && !op.querySet->destroyed)
                            {
                                for (pe::QueryPool *pool : op.continuationPools)
                                {
                                    if (pool)
                                        addedContinuationPools.push_back(pool);
                                }
                            }

                            pwgpu::AppendWebGPUQueryContinuations(op.querySet,
                                                                  op.firstQuery,
                                                                  op.continuationPools);
                            break;
                        case WGPUQueryOp::Kind::Write:
                            snapshotQuerySet(op.querySet);
                            pwgpu::MarkWebGPUQueryWritten(op.querySet, op.firstQuery);
                            break;
                        }
                    }
                }
                else if (seg.kind == WGPUCommandSegment::Kind::DeferredResolve)
                {
                    pe::CommandBuffer *resolveCmd = queue->peQueue->AcquireCommandBuffer();
                    resolveCmd->Begin();
                    const bool resolveOk = pwgpu::ResolveWebGPUQuerySet(resolveCmd,
                                                                        seg.querySet,
                                                                        seg.firstQuery,
                                                                        seg.queryCount,
                                                                        seg.dst,
                                                                        seg.dstOffset,
                                                                        &resolveScratchBuffers,
                                                                        &resolveDescriptorPools,
                                                                        &resolveErrorReported);
                    resolveCmd->End();
                    if (!resolveOk)
                    {
                        resolveCmd->Return();
                        resolveFailed = true;
                        break;
                    }

                    submitCmds.push_back(resolveCmd);
                    submitCmdOwners.push_back(attachedNative ? nullptr : cb);
                    attachedNative = true;
                }
            }

            if (resolveFailed)
                break;
        }

        if (resolveFailed)
        {
            for (auto &[qs, snap] : querySnapshots)
            {
                qs->submittedIndices = std::move(snap.submittedIndices);
                qs->vulkanContinuationPools = std::move(snap.vulkanContinuationPools);
            }

            for (pe::QueryPool *&pool : addedContinuationPools)
            {
                if (pool)
                    pe::QueryPool::Destroy(pool);
            }

            for (pe::Buffer *&buf : resolveScratchBuffers)
            {
                if (buf)
                    pe::Buffer::Destroy(buf);
            }

            DestroyVulkanDescriptorPools(resolveDescriptorPools);

            for (pe::CommandBuffer *cmd : submitCmds)
            {
                if (cmd)
                    cmd->Return();
            }

            for (auto *cb : validCBs)
            {
                cb->ReturnUnsubmittedCommandBuffers();
                cb->retained.ReleaseAll();
            }

            if (!resolveErrorReported && queue->device)
            {
                queue->device->reportError(
                    WGPUErrorType_Internal,
                    pwgpu::ToStringView("wgpuQueueSubmit: failed to resolve query set"));
            }

            return;
        }

        auto deferRetiredQueryPools = [&]()
        {
            if (retiredQueryPools.empty())
                return;

            pwgpu::DeferDestroy(queue->device,
                                [pools = std::move(retiredQueryPools)]() mutable
                                {
                                    for (pe::QueryPool *pool : pools)
                                    {
                                        if (pool)
                                            pe::QueryPool::Destroy(pool);
                                    }
                                });
            retiredQueryPools.clear();
        };

        auto deferResolveDescriptorPools = [&]()
        {
            if (resolveDescriptorPools.empty())
                return;

            pwgpu::DeferDestroy(queue->device,
                                [pools = std::move(resolveDescriptorPools)]() mutable
                                {
                                    DestroyVulkanDescriptorPools(pools);
                                });
            resolveDescriptorPools.clear();
        };

        if (submitCmds.empty())
        {
            for (pe::Buffer *&buf : resolveScratchBuffers)
            {
                if (buf)
                    pe::Buffer::Destroy(buf);
            }

            deferResolveDescriptorPools();
            deferRetiredQueryPools();
            for (auto *cb : validCBs)
                cb->retained.ReleaseAll();

            return;
        }

        queue->peQueue->Submit(static_cast<uint32_t>(submitCmds.size()), submitCmds.data(), nullptr, nullptr);
        const uint64_t serial = queue->peQueue->GetSubmissionCount();

        {
            std::lock_guard<std::mutex> lock(queue->pendingMutex);
            for (size_t i = 0; i < submitCmds.size(); ++i)
            {
                WGPUPendingSubmit pending{};
                pending.cmd = submitCmds[i];
                pending.serial = serial;
                if (submitCmdOwners[i])
                {
                    pending.nativeImageViews = std::move(submitCmdOwners[i]->retained.nativeImageViews);
                    pending.nativeBuffers = std::move(submitCmdOwners[i]->retained.nativeBuffers);
                }

                if (i + 1 == submitCmds.size() && !resolveScratchBuffers.empty())
                {
                    pending.nativeBuffers.insert(pending.nativeBuffers.end(),
                                                 resolveScratchBuffers.begin(),
                                                 resolveScratchBuffers.end());
                    resolveScratchBuffers.clear();
                }

                queue->pendingSubmits.push_back(std::move(pending));
            }
        }

        queue->lastSubmissionSerial.store(serial, std::memory_order_release);
        deferResolveDescriptorPools();
        deferRetiredQueryPools();
        if (queue->device)
            queue->device->dx12EvictionEpoch.fetch_add(1, std::memory_order_release);

        for (auto *cb : validCBs)
        {
            auto markBindGroupBuffers = [serial](WGPUBindGroupImpl *bg)
            {
                if (!bg)
                    return;
                bg->lastUsageSerial.store(serial, std::memory_order_release);
                for (auto &use : bg->bufferUses)
                {
                    if (use.buffer)
                        use.buffer->lastUsageSerial.store(serial, std::memory_order_release);
                }
                for (auto &use : bg->textureUses)
                {
                    if (use.view && use.view->texture)
                        use.view->texture->lastUsageSerial.store(serial, std::memory_order_release);
                }
            };

            for (auto *buf : cb->retained.usedBuffers)
            {
                if (buf)
                    buf->lastUsageSerial.store(serial, std::memory_order_release);
            }
            for (auto *bg : cb->retained.bindGroups)
                markBindGroupBuffers(bg);
            for (auto *rb : cb->retained.renderBundles)
            {
                if (!rb)
                    continue;
                rb->lastUsageSerial.store(serial, std::memory_order_release);
                for (auto *buf : rb->retainedBuffers)
                {
                    if (buf)
                        buf->lastUsageSerial.store(serial, std::memory_order_release);
                }
                for (auto *bg : rb->retainedBindGroups)
                    markBindGroupBuffers(bg);
            }
            for (auto *tv : cb->retained.textureViews)
            {
                if (tv && tv->texture)
                    tv->texture->lastUsageSerial.store(serial, std::memory_order_release);
            }
            for (auto *tex : cb->retained.usedTextures)
            {
                if (tex)
                    tex->lastUsageSerial.store(serial, std::memory_order_release);
            }
        }

        // Consumed command buffers can never be resubmitted (§19.1). Transfer
        // their retained references to the queue timeline so resources (notably
        // DX12 bind-group descriptors) can be reclaimed as soon as this submit
        // completes rather than staying pinned until the JS/C++ wrapper dies.
        if (queue->device)
        {
            auto movedRetained = std::make_shared<RetainedResources>();
            for (auto *cb : validCBs)
                movedRetained->MergeFrom(cb->retained);

            const bool hasRetained =
                !movedRetained->renderPipelines.empty() ||
                !movedRetained->computePipelines.empty() ||
                !movedRetained->bindGroups.empty() ||
                !movedRetained->querySets.empty() ||
                !movedRetained->textureViews.empty() ||
                !movedRetained->renderBundles.empty() ||
                !movedRetained->usedBuffers.empty() ||
                !movedRetained->usedTextures.empty() ||
                !movedRetained->nativeImageViews.empty() ||
                !movedRetained->nativeBuffers.empty();
            if (hasRetained)
            {
                std::lock_guard<std::mutex> lock(queue->device->pendingResourceDeletionsMutex);
                queue->device->pendingDeleters.push_back(
                    {serial, [movedRetained]() mutable
                     { movedRetained->ReleaseAll(); }});
            }
        }
    }

    // ---- §19.2 writeBuffer (immediate) ----

    void wgpuQueueWriteBuffer(WGPUQueue queue, WGPUBuffer buffer,
                              uint64_t bufferOffset, void const *data, size_t size)
    {
        if (!queue)
            return;
        if (!buffer)
            return;
        queue->RecyclePendingSubmits();
        if (queue->device)
            queue->device->ReclaimCompletedDeferredResources();

        WGPUDeviceImpl *reportDevice =
            (queue && queue->device) ? queue->device : buffer->device;
        auto reportValidation = [&](const char *msg)
        {
            if (reportDevice)
                reportDevice->reportError(WGPUErrorType_Validation,
                                          pwgpu::ToStringView(std::string("writeBuffer: ") + msg));
        };

        if (!data && size > 0)
        {
            reportValidation("data is null");
            return;
        }
        if (buffer->invalid)
        {
            reportValidation("buffer is invalid");
            return;
        }
        if (queue && buffer->device != queue->device)
        {
            reportValidation("buffer belongs to a different device");
            return;
        }
        {
            BufferInternalState st = buffer->internalState.load(std::memory_order_acquire);
            if (st == BufferInternalState::Destroyed)
            {
                reportValidation("buffer is destroyed");
                return;
            }
            if (st != BufferInternalState::Available)
            {
                reportValidation("buffer internal state is not \"available\" (mapped or pending map)");
                return;
            }
        }
        if (!(buffer->usage & WGPUBufferUsage_CopyDst))
        {
            reportValidation("buffer usage must include COPY_DST");
            return;
        }
        if (bufferOffset % 4 != 0)
        {
            reportValidation("bufferOffset must be multiple of 4");
            return;
        }
        if (size % 4 != 0)
        {
            reportValidation("size must be multiple of 4");
            return;
        }
        if (bufferOffset > buffer->size || size > buffer->size - bufferOffset)
        {
            reportValidation("bufferOffset + size exceeds buffer size");
            return;
        }

        pe::Buffer *backing = nullptr;
        {
            std::lock_guard<std::mutex> lock(buffer->stateMutex);
            if (buffer->internalState != BufferInternalState::Available ||
                !buffer->peBuffer)
            {
                reportValidation("buffer state changed during writeBuffer");
                return;
            }
            backing = buffer->peBuffer;
        }

        if (size == 0)
            return;

        // A host-visible buffer still in flight takes the staged GPU copy instead of
        // stalling the CPU on its last submission.
        // ponytail: DX12 upload heaps cannot be copy destinations, so that backend
        // keeps the wait.
        const uint64_t lastUsage = buffer->lastUsageSerial.load(std::memory_order_acquire);
        const bool busy = queue && pwgpu::IsQueueSerialPending(queue->device, lastUsage);
        const bool canStage = queue && queue->peQueue &&
                              pe::GetRHI().GetApi() == PE_GRAPHICS_API_VULKAN;
        if (buffer->hostVisible && !(busy && canStage))
        {
            if (busy)
            {
                pe::Semaphore *sem = queue->GetSemaphore();
                if (sem && sem->GetValue() < lastUsage)
                    sem->WaitTimeout(lastUsage, UINT64_MAX);
            }

            pe::BufferRange range{const_cast<void *>(data), size, static_cast<size_t>(bufferOffset)};
            backing->Copy(1, &range, true);
            backing->Flush(size, static_cast<size_t>(bufferOffset));

            pe::BufferTrackInfo &trackInfo = backing->GetTrackInfo();
            trackInfo.stageMask = PE_STAGE_HOST;
            trackInfo.accessMask = PE_ACCESS_HOST_WRITE;
        }
        else if (queue && queue->peQueue)
        {
            pe::CommandBuffer *cmd = queue->peQueue->AcquireCommandBuffer();
            cmd->Begin();
            cmd->CopyBufferStaged(backing, const_cast<void *>(data), size,
                                  static_cast<size_t>(bufferOffset));

            if (size > 0)
            {
                pe::MemoryBarrierInfo uploadBarrier{};
                uploadBarrier.srcStageMask = PE_STAGE_TRANSFER;
                uploadBarrier.srcAccessMask = PE_ACCESS_TRANSFER_WRITE;
                uploadBarrier.dstStageMask = PE_STAGE_ALL_COMMANDS;
                uploadBarrier.dstAccessMask = PE_ACCESS_MEMORY_READ | PE_ACCESS_MEMORY_WRITE;
                cmd->MemoryBarrier(uploadBarrier);

                pe::BufferTrackInfo &trackInfo = backing->GetTrackInfo();
                trackInfo.stageMask = PE_STAGE_ALL_COMMANDS;
                trackInfo.accessMask = PE_ACCESS_MEMORY_READ | PE_ACCESS_MEMORY_WRITE;
            }

            cmd->End();
            queue->peQueue->Submit(1, &cmd, nullptr, nullptr);

            const uint64_t serial = queue->peQueue->GetSubmissionCount();
            {
                std::lock_guard<std::mutex> lock(queue->pendingMutex);
                queue->pendingSubmits.push_back({cmd, serial});
            }
            queue->lastSubmissionSerial.store(serial, std::memory_order_release);
            buffer->lastUsageSerial.store(serial, std::memory_order_release);
        }
    }

    static bool IsDSWriteTextureAspectSupported(WGPUTextureFormat fmt, WGPUTextureAspect aspect)
    {
        if (aspect == WGPUTextureAspect_Undefined)
            aspect = WGPUTextureAspect_All;

        const bool hasD = pwgpu::HasDepthAspect(fmt);
        const bool hasS = pwgpu::HasStencilAspect(fmt);
        if (!hasD && !hasS)
            return aspect == WGPUTextureAspect_All;

        const bool all = (aspect == WGPUTextureAspect_All);
        const bool depth = (aspect == WGPUTextureAspect_DepthOnly);
        const bool sten = (aspect == WGPUTextureAspect_StencilOnly);
        switch (fmt)
        {
        case WGPUTextureFormat_Stencil8:
            return all || sten;
        case WGPUTextureFormat_Depth16Unorm:
            return all || depth;
        case WGPUTextureFormat_Depth32Float:
            return false;
        case WGPUTextureFormat_Depth24Plus:
            return false;
        case WGPUTextureFormat_Depth24PlusStencil8:
            return sten;
        case WGPUTextureFormat_Depth32FloatStencil8:
            return sten;
        default:
            return false;
        }
    }

    // ---- §19.3 writeTexture (immediate) ----

    void wgpuQueueWriteTexture(WGPUQueue queue,
                               WGPUTexelCopyTextureInfo const *destination,
                               void const *data,
                               size_t dataSize,
                               WGPUTexelCopyBufferLayout const *dataLayout,
                               WGPUExtent3D const *writeSize)
    {
        if (!queue || !queue->peQueue)
            return;

        auto fail = [&](const char *msg)
        {
            if (queue->device)
            {
                std::string full = std::string("writeTexture: ") + msg;
                queue->device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(full));
            }
        };

        if (queue->device && queue->device->destroyed)
        {
            fail("device is destroyed");
            return;
        }

        queue->RecyclePendingSubmits();
        if (queue->device)
            queue->device->ReclaimCompletedDeferredResources();
        if (!destination || !destination->texture || !dataLayout || !writeSize)
        {
            fail("null descriptor");
            return;
        }
        if (!data && dataSize > 0)
        {
            fail("data is null but dataSize > 0");
            return;
        }
        if (destination->texture->destroyed)
        {
            fail("destination texture is destroyed");
            return;
        }
        if (destination->texture->invalid || !destination->texture->image)
        {
            fail("destination texture is invalid");
            return;
        }
        if (destination->texture->device != queue->device)
        {
            fail("destination texture belongs to a different device");
            return;
        }
        if (destination->mipLevel >= destination->texture->mipLevelCount)
        {
            fail("mipLevel exceeds texture.mipLevelCount");
            return;
        }
        if (destination->texture->sampleCount > 1)
        {
            fail("destination texture must be single-sampled");
            return;
        }
        if (!(destination->texture->usage & WGPUTextureUsage_CopyDst))
        {
            fail("destination texture usage must include COPY_DST");
            return;
        }
        const WGPUTextureAspect aspect =
            (destination->aspect == WGPUTextureAspect_Undefined) ? WGPUTextureAspect_All : destination->aspect;
        if (!IsDSWriteTextureAspectSupported(destination->texture->format, aspect))
        {
            fail("aspect is not valid for writeTexture on this texture format");
            return;
        }
        {
            WGPUTextureImpl *tex = destination->texture;
            uint32_t mipW = std::max(1u, tex->size.width >> destination->mipLevel);
            uint32_t mipH = std::max(1u, tex->size.height >> destination->mipLevel);
            uint32_t mipD = (tex->dimension == WGPUTextureDimension_3D)
                                ? std::max(1u, tex->size.depthOrArrayLayers >> destination->mipLevel)
                                : tex->size.depthOrArrayLayers;
            uint32_t bw, bh;
            pwgpu::GetTexelBlockSize(tex->format, bw, bh);
            // W3C §11.2.6 "validating texture copy range": the bounds check
            // (origin + copySize ≤ subresourceSize) uses the *physical*
            // miplevel-specific texture extent — logical extent rounded up to
            // the texel block dimensions. For block-compressed formats whose
            // logical mip is smaller than one block (e.g. BC1 mip with logical
            // 1x1), the physical extent is one full block (4x4) and a
            // block-aligned copy of that block is in-bounds. The depth axis is
            // not block-rounded.
            const uint32_t physW = ((mipW + bw - 1) / bw) * bw;
            const uint32_t physH = ((mipH + bh - 1) / bh) * bh;
            uint64_t ox = destination->origin.x;
            uint64_t oy = destination->origin.y;
            uint64_t oz = destination->origin.z;
            if (ox + writeSize->width > physW ||
                oy + writeSize->height > physH ||
                oz + writeSize->depthOrArrayLayers > mipD)
            {
                fail("origin+writeSize exceeds mip extent");
                return;
            }
            if (pwgpu::HasDepthAspect(tex->format) || pwgpu::HasStencilAspect(tex->format))
            {
                if (ox != 0 || oy != 0 ||
                    writeSize->width != mipW || writeSize->height != mipH)
                {
                    fail("depth/stencil write must cover the entire mip");
                    return;
                }
            }
            if (bw > 1 || bh > 1)
            {
                if (ox % bw != 0 || oy % bh != 0)
                {
                    fail("origin is not block-aligned");
                    return;
                }
                if (ox + writeSize->width != physW && writeSize->width % bw != 0)
                {
                    fail("writeSize.width is not block-aligned");
                    return;
                }
                if (oy + writeSize->height != physH && writeSize->height % bh != 0)
                {
                    fail("writeSize.height is not block-aligned");
                    return;
                }
            }
        }

        pe::Image *image = destination->texture->image;
        WGPUTextureFormat fmt = destination->texture->format;
        bool is3D = (destination->texture->dimension == WGPUTextureDimension_3D);

        uint32_t blockW, blockH;
        pwgpu::GetTexelBlockSize(fmt, blockW, blockH);
        uint32_t footprint = pwgpu::TexelBlockCopyFootprint(fmt, aspect);
        if (footprint == 0)
        {
            fail("format/aspect combination has no texel copy footprint");
            return;
        }

        {
            uint32_t widthInBlocks = (writeSize->width + blockW - 1) / blockW;
            uint32_t heightInBlocks = (writeSize->height + blockH - 1) / blockH;
            uint32_t minBytesPerRow = widthInBlocks * footprint;
            uint32_t depth = writeSize->depthOrArrayLayers;
            bool bprProvided = (dataLayout->bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED);
            bool rpiProvided = (dataLayout->rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED);
            bool bytesPerRowRequired = (heightInBlocks > 1) || (depth > 1);
            if (bytesPerRowRequired && !bprProvided)
            {
                fail("bytesPerRow is required but not provided");
                return;
            }
            if (bprProvided && dataLayout->bytesPerRow < minBytesPerRow)
            {
                fail("bytesPerRow is below minimum for writeSize");
                return;
            }
            if (depth > 1 && !rpiProvided)
            {
                fail("rowsPerImage is required for multi-layer writes");
                return;
            }
            if (rpiProvided && dataLayout->rowsPerImage < heightInBlocks)
            {
                fail("rowsPerImage is below minimum for writeSize");
                return;
            }
            if (!pwgpu::ValidateBufferCopyLayout(dataSize, dataLayout->offset,
                                                 dataLayout->bytesPerRow, dataLayout->rowsPerImage,
                                                 *writeSize, footprint, blockW, blockH))
            {
                fail("dataSize is smaller than required copy bytes");
                return;
            }
        }

        if (writeSize->width == 0 || writeSize->height == 0 || writeSize->depthOrArrayLayers == 0)
            return;

        vk::ImageAspectFlags vkAspect = pwgpu::ToVkAspect(aspect, fmt);

        // §23.x lazy initialization: full-coverage write replaces the whole subresource;
        // partial write to an uninitialized subresource needs a zero-clear first so
        // unwritten texels read as zero.
        const uint32_t dstMipW = std::max(1u, destination->texture->size.width >> destination->mipLevel);
        const uint32_t dstMipH = std::max(1u, destination->texture->size.height >> destination->mipLevel);
        const uint32_t dstMipD = is3D ? std::max(1u, destination->texture->size.depthOrArrayLayers >> destination->mipLevel)
                                      : destination->texture->size.depthOrArrayLayers;
        const uint32_t dstPhysW = ((dstMipW + blockW - 1) / blockW) * blockW;
        const uint32_t dstPhysH = ((dstMipH + blockH - 1) / blockH) * blockH;
        const bool dstFullCoverage =
            destination->origin.x == 0 && destination->origin.y == 0 &&
            writeSize->width == dstPhysW && writeSize->height == dstPhysH &&
            (is3D
                 ? (destination->origin.z == 0 && writeSize->depthOrArrayLayers == dstMipD)
                 : (destination->origin.z + writeSize->depthOrArrayLayers <= dstMipD));
        const uint32_t dstBaseLayer = is3D ? 0u : destination->origin.z;
        const uint32_t dstLayerCount = is3D ? 1u : writeSize->depthOrArrayLayers;
        auto dstAspects = pwgpu::AspectsForView(fmt, aspect);
#if defined(PE_WIN32)
        const bool useDx12Upload = pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12;
        UINT dx12PlaneSlice = 0;
        DXGI_FORMAT dx12FootprintFormat = DXGI_FORMAT_UNKNOWN;
        if (useDx12Upload &&
            !Dx12WriteTexturePlaneAndFormat(destination->texture,
                                            aspect,
                                            dx12PlaneSlice,
                                            dx12FootprintFormat))
        {
            fail("unsupported DX12 writeTexture format or aspect");
            return;
        }
#endif

        pe::CommandBuffer *cmd = queue->peQueue->AcquireCommandBuffer();
        cmd->Begin();

        bool didLazyInit = false;
        if (!dstFullCoverage &&
            pwgpu::RangeHasAnyUninitialized(destination->texture, destination->mipLevel, 1,
                                            dstBaseLayer, dstLayerCount, dstAspects))
        {
            pwgpu::LazyInitViewRangeOnEncoder(cmd, destination->texture, destination->mipLevel, 1,
                                              dstBaseLayer, dstLayerCount, dstAspects);
            didLazyInit = true;
        }

        pe::ImageBarrierInfo barrier{};
        barrier.image = image;
        barrier.stageFlags = PE_STAGE_TRANSFER;
        barrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
        barrier.layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.baseMipLevel = destination->mipLevel;
        barrier.mipLevels = 1;
        barrier.baseArrayLayer = is3D ? 0 : destination->origin.z;
        barrier.arrayLayers = is3D ? 1 : writeSize->depthOrArrayLayers;
        cmd->ImageBarrier(barrier);

        // Order the lazy-clear's transferWrite before the upcoming copy's transferWrite.
        if (didLazyInit)
        {
            pe::MemoryBarrierInfo mb{};
            mb.srcStageMask = PE_STAGE_TRANSFER;
            mb.srcAccessMask = PE_ACCESS_TRANSFER_WRITE;
            mb.dstStageMask = PE_STAGE_TRANSFER;
            mb.dstAccessMask = PE_ACCESS_TRANSFER_WRITE;
            cmd->MemoryBarrier(mb);
        }

        // §19.3: dataLayout.offset is into the user's CPU buffer, not the GPU staging buffer.
        // The user's bytesPerRow / rowsPerImage may not be representable as Vulkan's
        // (bufferRowLength, bufferImageHeight): Vulkan addresses the source as a 3D grid
        // of texels (or compressed blocks) where the byte stride between rows is exactly
        // bufferRowLength * texelBlockSize / blockW. WebGPU writeTexture imposes no such
        // constraint on bytesPerRow (e.g. CTS issues bytesPerRow = 31 for an rgba8unorm
        // copy of width 4 → minBytesPerRow 16, padding 15 → 31, which has no integer
        // bufferRowLength because 31 is not a multiple of footprint=4). Repack the source
        // CPU data into a tightly-packed staging layout (widthInBlocks * footprint per row,
        // heightInBlocks rows per layer) so we can leave bufferRowLength / bufferImageHeight
        // unset and Vulkan derives them from imageExtent. This also avoids leaking user
        // dataLayout.offset alignment to Vulkan (depth/stencil formats require GPU
        // bufferOffset to be a multiple of 4 per VUID-VkCopyBufferToImageInfo2-dstImage-07978).
        const uint32_t widthInBlocks = (writeSize->width + blockW - 1) / blockW;
        const uint32_t heightInBlocks = (writeSize->height + blockH - 1) / blockH;
        const uint32_t copyDepth = writeSize->depthOrArrayLayers;
        const uint64_t tightBytesPerRow = static_cast<uint64_t>(widthInBlocks) * footprint;
        const uint64_t tightRowsPerImage = heightInBlocks;
        const uint64_t tightBytesPerImage = tightBytesPerRow * tightRowsPerImage;
        const uint64_t stagingBytes = tightBytesPerImage * copyDepth;
        auto copyRowsToStaging = [&](uint8_t *dstBase, uint64_t dstRowPitch, uint64_t dstSliceStride)
        {
            const bool bprProvided = (dataLayout->bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED);
            const bool rpiProvided = (dataLayout->rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED);
            const uint64_t srcBytesPerRow = bprProvided ? dataLayout->bytesPerRow : tightBytesPerRow;
            const uint64_t srcRowsPerImage = rpiProvided ? dataLayout->rowsPerImage : heightInBlocks;
            const uint64_t srcBytesPerImage = srcBytesPerRow * srcRowsPerImage;
            const uint8_t *srcBase =
                static_cast<const uint8_t *>(data) + static_cast<size_t>(dataLayout->offset);
            for (uint32_t z = 0; z < copyDepth; ++z)
            {
                for (uint32_t y = 0; y < heightInBlocks; ++y)
                {
                    const uint8_t *srcRow = srcBase + z * srcBytesPerImage + y * srcBytesPerRow;
                    uint8_t *dstRow = dstBase + z * dstSliceStride + y * dstRowPitch;
                    std::memcpy(dstRow, srcRow, static_cast<size_t>(tightBytesPerRow));
                }
            }
        };

#if defined(PE_WIN32)
        if (useDx12Upload)
        {
            auto *dxCmd = pe::Dx12CommandBufferImpl::From(cmd);
            auto *dxImg = pe::Dx12ImageImpl::From(image);
            ID3D12GraphicsCommandList *cmdList = dxCmd ? dxCmd->Get() : nullptr;

            if (stagingBytes > 0 && dxCmd && cmdList && dxImg && dxImg->GetResource())
            {
                const bool isDepthStencil = pwgpu::IsDepthStencilFormat(fmt);
                const uint32_t physCopyW = widthInBlocks * blockW;
                const uint32_t physCopyH = heightInBlocks * blockH;
                const uint64_t alignedRowPitch =
                    AlignUpU64(tightBytesPerRow, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
                const uint64_t sliceBytes = alignedRowPitch * heightInBlocks;
                const uint64_t sliceStride =
                    is3D ? sliceBytes : AlignUpU64(sliceBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
                const uint64_t totalStagingBytes = sliceStride * copyDepth;

                pe::StagingAllocation alloc =
                    pe::GetRHI().GetStagingManager()->Allocate(static_cast<size_t>(totalStagingBytes));
                if (data)
                    copyRowsToStaging(static_cast<uint8_t *>(alloc.data), alignedRowPitch, sliceStride);

                alloc.buffer->Flush(static_cast<size_t>(totalStagingBytes), 0);
                dxCmd->FlushBarriers();

                ID3D12Resource *stagingRes = pe::GetDx12BufferResource(alloc.buffer);
                const UINT mipLevels = image->GetMipLevels();
                const UINT arrayLayers = image->GetArrayLayers();
                const uint32_t layerCount = is3D ? 1u : copyDepth;
                const uint32_t footprintDepth = is3D ? copyDepth : 1u;

                for (uint32_t layer = 0; layer < layerCount; ++layer)
                {
                    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                    srcLoc.pResource = stagingRes;
                    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    srcLoc.PlacedFootprint.Offset = static_cast<uint64_t>(layer) * sliceStride;
                    srcLoc.PlacedFootprint.Footprint.Format = dx12FootprintFormat;
                    srcLoc.PlacedFootprint.Footprint.Width = physCopyW;
                    srcLoc.PlacedFootprint.Footprint.Height = physCopyH;
                    srcLoc.PlacedFootprint.Footprint.Depth = footprintDepth;
                    srcLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(alignedRowPitch);

                    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                    dstLoc.pResource = dxImg->GetResource();
                    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    dstLoc.SubresourceIndex = CalcDx12Subresource(
                        destination->mipLevel,
                        is3D ? 0u : (destination->origin.z + layer),
                        dx12PlaneSlice,
                        mipLevels,
                        arrayLayers);

                    if (isDepthStencil)
                    {
                        cmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
                    }
                    else
                    {
                        D3D12_BOX srcBox{};
                        srcBox.left = 0;
                        srcBox.top = 0;
                        srcBox.front = 0;
                        srcBox.right = physCopyW;
                        srcBox.bottom = physCopyH;
                        srcBox.back = footprintDepth;

                        cmdList->CopyTextureRegion(&dstLoc,
                                                   destination->origin.x,
                                                   destination->origin.y,
                                                   is3D ? destination->origin.z : 0u,
                                                   &srcLoc,
                                                   &srcBox);
                    }
                }

                cmd->AddAfterWaitCallback([alloc = std::move(alloc)]() mutable
                                          { pe::GetRHI().GetStagingManager()->SetUnused(alloc); });
            }

            pwgpu::MarkRangeInitialized(destination->texture,
                                        destination->mipLevel,
                                        1,
                                        dstBaseLayer,
                                        dstLayerCount,
                                        dstAspects);

            cmd->End();
            queue->peQueue->Submit(1, &cmd, nullptr, nullptr);

            const uint64_t serial = queue->peQueue->GetSubmissionCount();
            {
                std::lock_guard<std::mutex> lock(queue->pendingMutex);
                queue->pendingSubmits.push_back({cmd, serial});
            }
            queue->lastSubmissionSerial.store(serial, std::memory_order_release);
            destination->texture->lastUsageSerial.store(serial, std::memory_order_release);
            return;
        }
#endif

        pe::StagingAllocation alloc = pe::GetRHI().GetStagingManager()->Allocate(stagingBytes);
        if (stagingBytes > 0 && data)
            copyRowsToStaging(static_cast<uint8_t *>(alloc.data), tightBytesPerRow, tightBytesPerImage);
        if (stagingBytes > 0)
            alloc.buffer->Flush(stagingBytes, 0);

        vk::BufferImageCopy2 region{};
        region.bufferOffset = 0;
        // bufferRowLength = 0 / bufferImageHeight = 0 means "tightly packed, derived from
        // imageExtent" — we pre-packed the staging buffer above to match exactly that.
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = vkAspect;
        region.imageSubresource.mipLevel = destination->mipLevel;
        region.imageSubresource.baseArrayLayer = is3D ? 0 : destination->origin.z;
        region.imageSubresource.layerCount = is3D ? 1 : writeSize->depthOrArrayLayers;
        region.imageOffset = vk::Offset3D{static_cast<int32_t>(destination->origin.x),
                                          static_cast<int32_t>(destination->origin.y),
                                          is3D ? static_cast<int32_t>(destination->origin.z) : 0};
        // Clamp to logical mip bounds for small compressed mips where physical writeSize exceeds
        // logical mip extent (VUID-VkCopyBufferToImageInfo2-imageOffset-00200).
        const uint32_t copyExtentW = std::min(writeSize->width, dstMipW - destination->origin.x);
        const uint32_t copyExtentH = std::min(writeSize->height, dstMipH - destination->origin.y);
        region.imageExtent = vk::Extent3D{copyExtentW, copyExtentH,
                                          is3D ? writeSize->depthOrArrayLayers : 1};

        vk::CopyBufferToImageInfo2 copyInfo{};
        copyInfo.srcBuffer = pe::GetVulkanBuffer(alloc.buffer);
        copyInfo.dstImage = pe::GetVulkanImage(image);
        copyInfo.dstImageLayout = vk::ImageLayout::eTransferDstOptimal;

        const std::vector<vk::BufferImageCopy2> regions = pwgpu::SplitDepthStencilLayers(region, tightBytesPerImage);
        copyInfo.regionCount = static_cast<uint32_t>(regions.size());
        copyInfo.pRegions = regions.data();

        pwgpu::FlushPendingBarriers(cmd);
        pe::GetVulkanCommandBuffer(cmd).copyBufferToImage2(copyInfo);

        // §23.x: dst (mip, [baseLayer..baseLayer+layerCount)) is fully initialized after
        // the write — full coverage overwrites everything; partial writes were preceded
        // by a lazy-clear.
        pwgpu::MarkRangeInitialized(destination->texture, destination->mipLevel, 1,
                                    dstBaseLayer, dstLayerCount, dstAspects);

        cmd->AddAfterWaitCallback([alloc = std::move(alloc)]() mutable
                                  { pe::GetRHI().GetStagingManager()->SetUnused(alloc); });

        cmd->End();
        queue->peQueue->Submit(1, &cmd, nullptr, nullptr);

        const uint64_t serial = queue->peQueue->GetSubmissionCount();
        {
            std::lock_guard<std::mutex> lock(queue->pendingMutex);
            queue->pendingSubmits.push_back({cmd, serial});
        }
        queue->lastSubmissionSerial.store(serial, std::memory_order_release);
        destination->texture->lastUsageSerial.store(serial, std::memory_order_release);
    }

    WGPUFuture wgpuQueueOnSubmittedWorkDone(WGPUQueue queue, WGPUQueueWorkDoneCallbackInfo callbackInfo)
    {
        WGPUInstanceImpl *inst = (queue && queue->device) ? queue->device->instance : nullptr;
        if (!inst || !callbackInfo.callback)
            return inst ? inst->futures.NextId() : WGPUFuture{0};
        auto cb = callbackInfo.callback;
        auto u1 = callbackInfo.userdata1;
        auto u2 = callbackInfo.userdata2;
        uint64_t serial = queue->lastSubmissionSerial.load(std::memory_order_acquire);
        return inst->futures.TrackEvent(callbackInfo.mode, [cb, u1, u2]()
                                        { cb(WGPUQueueWorkDoneStatus_Success, {nullptr, 0}, u1, u2); }, queue, serial);
    }

    void wgpuQueueSetLabel(WGPUQueue queue, WGPUStringView label)
    {
        if (queue)
            queue->label = pwgpu::ToString(label);
    }

} // extern "C"
