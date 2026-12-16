#include "BindGroup.h"
#include "Buffer.h"
#include "DescriptorBuffer.h"
#include "Device.h"
#include "ExternalTexture.h"
#include "Sampler.h"
#include "Texture.h"
#include "Utils.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"

namespace
{
    void ReleaseDescriptorBufferSlice(WGPUBindGroupImpl *bg)
    {
        if (!bg || !bg->descriptorBufferValid)
            return;

        const uint64_t offset = bg->descriptorBufferOffset;
        const uint64_t size = bg->descriptorBufferSize;
        const uint64_t serial = bg->lastUsageSerial.load(std::memory_order_acquire);
        if (pwgpu::IsQueueSerialPending(bg->device, serial))
        {
            std::lock_guard<std::mutex> lock(bg->device->pendingResourceDeletionsMutex);
            bg->device->pendingDescriptorBufferSlices.push_back({offset, size, serial});
        }
        else
        {
            pwgpu::FreeDescriptorBufferSlice(bg->device, offset, size);
        }

        bg->descriptorBufferValid = false;
        bg->descriptorBufferOffset = 0;
        bg->descriptorBufferSize = 0;
    }

    // Keep materialized DX12 descriptors well below PhasmaCore's 1M-slot CBV/SRV/UAV
    // heap ceiling (~975 simultaneous UAV tables at 1,028 slots each).
    constexpr size_t kDx12MaxLiveBindGroupDescriptors = 256;

    size_t DetachIdleDx12Descriptors(WGPUDeviceImpl *device,
                                     const WGPUBindGroupImpl *keep,
                                     std::vector<pe::Descriptor *> &outDescriptors,
                                     bool &hasInFlightSubmitted)
    {
        hasInFlightSubmitted = false;
        if (!device)
            return 0;

        std::lock_guard<std::mutex> lock(device->dx12BindGroupsMutex);
        const size_t initialOutCount = outDescriptors.size();
        auto it = device->dx12MaterializedBindGroups.begin();
        while (it != device->dx12MaterializedBindGroups.end())
        {
            WGPUBindGroupImpl *other = *it;
            if (!other || other == keep)
            {
                ++it;
                continue;
            }

            const uint32_t recorded = other->activeRecordedCount.load(std::memory_order_acquire);
            const uint64_t serial = other->lastUsageSerial.load(std::memory_order_acquire);
            const bool serialPending = pwgpu::IsQueueSerialPending(device, serial);
            if (recorded == 0 && !serialPending)
            {
                if (other->descriptor)
                {
                    outDescriptors.push_back(other->descriptor);
                    other->descriptor = nullptr;
                }
                it = device->dx12MaterializedBindGroups.erase(it);
            }
            else
            {
                if (serialPending)
                    hasInFlightSubmitted = true;
                ++it;
            }
        }

        if (outDescriptors.size() > initialOutCount)
            device->dx12LastFailedEvictionEpoch = 0;

        return device->dx12MaterializedBindGroups.size();
    }
} // namespace

bool HasBindGroupDescriptor(const WGPUBindGroupImpl *bg)
{
    if (!bg)
        return false;

    if (!bg->dx12Entries.empty())
        return true;

    return bg->descriptor != nullptr;
}

void EvictIdleDx12BindGroupDescriptors(WGPUDeviceImpl *device, const WGPUBindGroupImpl *keep)
{
    if (!device || pe::GetRHI().GetApi() != PE_GRAPHICS_API_DX12)
        return;

    if (device->queue)
        device->queue->RecyclePendingSubmits();

    std::vector<pe::Descriptor *> toDestroy;
    bool hasInFlightSubmitted = false;
    DetachIdleDx12Descriptors(device, keep, toDestroy, hasInFlightSubmitted);

    for (pe::Descriptor *desc : toDestroy)
        pe::Descriptor::Destroy(desc);
}

pe::Descriptor *EnsureWebGPUBindGroupDescriptor(WGPUBindGroupImpl *bg,
                                                bool *outAllocationFailed)
{
    if (outAllocationFailed)
        *outAllocationFailed = false;

    if (!bg)
        return nullptr;

    if (pe::GetRHI().GetApi() != PE_GRAPHICS_API_DX12)
        return bg->descriptor;

    WGPUDeviceImpl *device = bg->device;
    if (!device || !bg->layout || !bg->layout->layout || bg->layout->bindingInfos.empty())
        return nullptr;

    size_t liveCount = 0;
    uint64_t currentEpoch = 0;
    bool shouldAttemptEvict = false;
    {
        std::lock_guard<std::mutex> lock(device->dx12BindGroupsMutex);
        if (bg->descriptor)
            return bg->descriptor;

        liveCount = device->dx12MaterializedBindGroups.size();
        currentEpoch = device->dx12EvictionEpoch.load(std::memory_order_acquire);
        shouldAttemptEvict = (liveCount >= kDx12MaxLiveBindGroupDescriptors) &&
                             (device->dx12LastFailedEvictionEpoch != currentEpoch);
    }

    // Skip GPU descriptor materialization when a bound resource has already been
    // destroyed; §3.3 rejects the submission at queue.submit().
    for (const auto &entry : bg->dx12Entries)
    {
        if (entry.kind == WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::Buffer)
        {
            if (!entry.buffer)
                return nullptr;

            std::lock_guard<std::mutex> lock(entry.buffer->stateMutex);
            if (entry.buffer->internalState == BufferInternalState::Destroyed ||
                !entry.buffer->peBuffer)
            {
                return nullptr;
            }
        }
        else if (entry.kind == WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::SampledTextureView ||
                 entry.kind == WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::StorageTextureView)
        {
            if (!entry.textureView || !entry.textureView->texture ||
                entry.textureView->texture->destroyed)
            {
                return nullptr;
            }
        }
    }

    if (shouldAttemptEvict)
    {
        if (device->queue)
            device->queue->RecyclePendingSubmits();

        std::vector<pe::Descriptor *> toDestroy;
        bool hasInFlightSubmitted = false;
        liveCount = DetachIdleDx12Descriptors(device, bg, toDestroy, hasInFlightSubmitted);
        for (pe::Descriptor *desc : toDestroy)
            pe::Descriptor::Destroy(desc);

        // Only stall the queue when submitted work can actually release descriptors;
        // descriptors pinned solely by unsubmitted encoders cannot be reclaimed by WaitIdle.
        if (liveCount >= kDx12MaxLiveBindGroupDescriptors &&
            hasInFlightSubmitted &&
            device->queue && device->queue->peQueue)
        {
            device->queue->peQueue->WaitIdle();
            device->queue->RecyclePendingSubmits();

            toDestroy.clear();
            liveCount = DetachIdleDx12Descriptors(device, bg, toDestroy, hasInFlightSubmitted);
            for (pe::Descriptor *desc : toDestroy)
                pe::Descriptor::Destroy(desc);
        }

        if (liveCount >= kDx12MaxLiveBindGroupDescriptors && !hasInFlightSubmitted)
        {
            std::lock_guard<std::mutex> lock(device->dx12BindGroupsMutex);
            if (device->dx12EvictionEpoch.load(std::memory_order_acquire) == currentEpoch)
                device->dx12LastFailedEvictionEpoch = currentEpoch;
        }
    }

    pe::Descriptor *descriptor = nullptr;
    try
    {
        descriptor = pe::Descriptor::Create(
            bg->layout->bindingInfos,
            bg->layout->stage,
            false,
            bg->label.empty() ? "wgpu_bg" : bg->label);
    }
    catch (...)
    {
        if (outAllocationFailed)
            *outAllocationFailed = true;
        return nullptr;
    }

    if (!descriptor)
    {
        if (outAllocationFailed)
            *outAllocationFailed = true;
        return nullptr;
    }

    for (const auto &entry : bg->dx12Entries)
    {
        switch (entry.kind)
        {
        case WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::Buffer:
        {
            pe::Buffer *nativeBuf = nullptr;
            {
                std::lock_guard<std::mutex> lock(entry.buffer->stateMutex);
                nativeBuf = entry.buffer->peBuffer;
            }
            if (nativeBuf)
                descriptor->SetBuffer(entry.binding, nativeBuf, entry.offset, entry.size);
            break;
        }
        case WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::Sampler:
            if (entry.sampler && entry.sampler->sampler)
                descriptor->SetSampler(entry.binding, entry.sampler->sampler);
            break;
        case WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::SampledTextureView:
            if (pe::ImageView *nativeView = pwgpu::TextureBindingImageView(entry.textureView))
                descriptor->SetImageView(entry.binding, nativeView);
            break;
        case WGPUBindGroupImpl::Dx12DescriptorEntry::Kind::StorageTextureView:
            if (pe::ImageView *nativeView = pwgpu::StorageBindingImageView(entry.textureView))
                descriptor->SetImageView(entry.binding, nativeView);
            break;
        }
    }

    descriptor->Update();

    pe::Descriptor *result = nullptr;
    pe::Descriptor *discard = nullptr;
    {
        std::lock_guard<std::mutex> lock(device->dx12BindGroupsMutex);
        if (bg->descriptor)
        {
            result = bg->descriptor;
            discard = descriptor;
        }
        else
        {
            bg->descriptor = descriptor;
            device->dx12MaterializedBindGroups.insert(bg);
            result = descriptor;
        }
    }

    if (discard)
        pe::Descriptor::Destroy(discard);

    return result;
}

void RetainRecordedBindGroup(WGPUBindGroupImpl *bg)
{
    if (!bg)
        return;

    wgpuBindGroupAddRef(bg);
    bg->activeRecordedCount.fetch_add(1, std::memory_order_acq_rel);
}

void ReleaseRecordedBindGroup(WGPUBindGroupImpl *bg)
{
    if (!bg)
        return;

    if (bg->activeRecordedCount.fetch_sub(1, std::memory_order_acq_rel) == 1 && bg->device)
        bg->device->dx12EvictionEpoch.fetch_add(1, std::memory_order_release);

    wgpuBindGroupRelease(bg);
}

bool BglGroupEquivalent(const WGPUBindGroupLayoutImpl *a, const WGPUBindGroupLayoutImpl *b)
{
    if (a == b)
        return true;
    if (!a || !b)
        return false;
    // §10.2.7 default pipeline layout: a BGL synthesized by an `auto`-layout
    // pipeline is identity-bound to that pipeline. Two such BGLs match iff
    // they come from the SAME pipeline (then we still require structural
    // equivalence below). A default BGL is NEVER equivalent to a BGL from a
    // different pipeline or to an explicit BGL.
    if (a->exclusivePipeline != b->exclusivePipeline)
        return false;
    if (a->entries.size() != b->entries.size())
        return false;

    auto kindOf = [](const WGPUBindGroupLayoutEntryResolved &e) -> int
    {
        if (e.buffer.type != WGPUBufferBindingType_BindingNotUsed)
            return 1;
        if (e.sampler.type != WGPUSamplerBindingType_BindingNotUsed)
            return 2;
        if (e.texture.sampleType != WGPUTextureSampleType_BindingNotUsed)
            return 3;
        if (e.storageTexture.access != WGPUStorageTextureAccess_BindingNotUsed)
            return 4;
        if (e.hasExternalTexture)
            return 5;
        return 0;
    };

    for (auto &ea : a->entries)
    {
        const WGPUBindGroupLayoutEntryResolved *eb = nullptr;
        for (auto &candidate : b->entries)
        {
            if (candidate.binding == ea.binding)
            {
                eb = &candidate;
                break;
            }
        }
        if (!eb)
            return false;
        if (ea.visibility != eb->visibility)
            return false;
        int ka = kindOf(ea), kb = kindOf(*eb);
        if (ka != kb)
            return false;
        switch (ka)
        {
        case 1:
            if (ea.buffer.type != eb->buffer.type ||
                ea.buffer.hasDynamicOffset != eb->buffer.hasDynamicOffset ||
                ea.buffer.minBindingSize != eb->buffer.minBindingSize)
                return false;
            break;
        case 2:
            if (ea.sampler.type != eb->sampler.type)
                return false;
            break;
        case 3:
            if (ea.texture.sampleType != eb->texture.sampleType ||
                ea.texture.viewDimension != eb->texture.viewDimension ||
                ea.texture.multisampled != eb->texture.multisampled)
                return false;
            break;
        case 4:
            if (ea.storageTexture.access != eb->storageTexture.access ||
                ea.storageTexture.format != eb->storageTexture.format ||
                ea.storageTexture.viewDimension != eb->storageTexture.viewDimension)
                return false;
            break;
        default:
            break;
        }
    }
    return true;
}

namespace
{
    // Fast path for the common case, so per-draw callers skip the per-subresource walk.
    bool TextureFullyInitialized(WGPUTextureImpl *tex)
    {
        std::lock_guard<std::mutex> lk(tex->stateMutex);
        return tex->uninitializedSubresources.empty();
    }
} // namespace

bool BindGroupHasUninitializedTextures(const WGPUBindGroupImpl *bg)
{
    for (const auto &use : bg->textureUses)
    {
        const WGPUTextureViewImpl *view = use.view;
        if (!view || !view->texture || TextureFullyInitialized(view->texture))
            continue;

        if (pwgpu::RangeHasAnyUninitialized(view->texture,
                                            view->baseMipLevel,
                                            view->mipLevelCount,
                                            view->baseArrayLayer,
                                            view->arrayLayerCount,
                                            pwgpu::AspectsForView(view->texture->format, view->aspect)))
            return true;
    }
    return false;
}

void LazyInitBindGroupTextures(pe::CommandBuffer *cmd, const WGPUBindGroupImpl *bg)
{
    for (const auto &use : bg->textureUses)
    {
        const WGPUTextureViewImpl *view = use.view;
        if (!view || !view->texture || TextureFullyInitialized(view->texture))
            continue;

        pwgpu::LazyInitViewRangeOnEncoder(cmd,
                                          view->texture,
                                          view->baseMipLevel,
                                          view->mipLevelCount,
                                          view->baseArrayLayer,
                                          view->arrayLayerCount,
                                          pwgpu::AspectsForView(view->texture->format, view->aspect));
    }
}

bool BindGroupHasDx12SliceShadows(const WGPUBindGroupImpl *bg)
{
    if (!bg || bg->invalid)
        return false;

    for (const auto &use : bg->textureUses)
    {
        if (use.kind != pwgpu::SubresourceUsageKind::Sampled)
            continue;

        if (!use.view || !use.view->texture || use.view->texture->destroyed)
            continue;

        if (pwgpu::TextureViewNeedsDx12SliceShadowSync(use.view))
            return true;
    }

    return false;
}

void SyncBindGroupDx12SliceShadows(pe::CommandBuffer *cmd, const WGPUBindGroupImpl *bg)
{
    if (!cmd || !bg || bg->invalid)
        return;

    for (const auto &use : bg->textureUses)
    {
        if (use.kind != pwgpu::SubresourceUsageKind::Sampled)
            continue;

        if (!use.view || !use.view->texture || use.view->texture->destroyed)
            continue;

        if (pwgpu::TextureViewNeedsDx12SliceShadowSync(use.view))
            pwgpu::SyncDx12TextureViewSliceShadow(cmd, use.view);
    }
}

extern "C"
{

    void wgpuBindGroupLayoutAddRef(WGPUBindGroupLayout bgl)
    {
        if (bgl)
            bgl->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuBindGroupLayoutRelease(WGPUBindGroupLayout bgl)
    {
        if (!bgl)
            return;
        if (bgl->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            pwgpu::DestroyDescriptorBufferLayout(bgl);
            if (bgl->layout)
                pe::DescriptorLayout::Destroy(bgl->layout);
            WGPUDeviceImpl *dev = bgl->device;
            delete bgl;
            if (dev)
                pwgpu::ReleaseDevice(dev);
        }
    }

    void wgpuBindGroupLayoutSetLabel(WGPUBindGroupLayout bgl, WGPUStringView label)
    {
        if (bgl)
            bgl->label = pwgpu::ToString(label);
    }

    void wgpuBindGroupAddRef(WGPUBindGroup bg)
    {
        if (bg)
            bg->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuBindGroupRelease(WGPUBindGroup bg)
    {
        if (!bg)
            return;
        if (bg->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            ReleaseDescriptorBufferSlice(bg);
            if (bg->layout)
                wgpuBindGroupLayoutRelease(bg->layout);
            if (bg->device)
            {
                std::lock_guard<std::mutex> lock(bg->device->dx12BindGroupsMutex);
                bg->device->dx12MaterializedBindGroups.erase(bg);
            }
            if (pe::Descriptor *descriptor = bg->descriptor)
            {
                bg->descriptor = nullptr;
                const uint64_t serial = bg->lastUsageSerial.load(std::memory_order_acquire);
                if (!pwgpu::IsQueueSerialPending(bg->device, serial))
                {
                    pe::Descriptor::Destroy(descriptor);
                }
                else if (bg->device)
                {
                    std::lock_guard<std::mutex> lock(bg->device->pendingResourceDeletionsMutex);
                    bg->device->pendingDeleters.push_back(
                        {serial, [descriptor]() mutable
                         { pe::Descriptor::Destroy(descriptor); }});
                }
                else
                {
                    pe::Descriptor::Destroy(descriptor);
                }
            }
            for (auto &use : bg->bufferUses)
                wgpuBufferRelease(use.buffer);
            for (auto &use : bg->textureUses)
                wgpuTextureViewRelease(use.view);
            for (auto *sampler : bg->retainedSamplers)
                wgpuSamplerRelease(sampler);
            for (auto *et : bg->retainedExternalTextures)
                wgpuExternalTextureRelease(et);
            WGPUDeviceImpl *dev = bg->device;
            delete bg;
            if (dev)
                pwgpu::ReleaseDevice(dev);
        }
    }

    void wgpuBindGroupSetLabel(WGPUBindGroup bg, WGPUStringView label)
    {
        if (bg)
            bg->label = pwgpu::ToString(label);
    }

} // extern "C"
