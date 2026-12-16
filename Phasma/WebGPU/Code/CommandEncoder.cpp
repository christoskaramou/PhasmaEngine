#include "CommandEncoder.h"
#include "RenderPass.h"
#include "ComputePass.h"
#include "RenderPipeline.h"
#include "ComputePipeline.h"
#include "BindGroup.h"
#include "Buffer.h"
#include "Texture.h"
#include "QuerySet.h"
#include "QueryCommands.h"
#include "Device.h"
#include "FormatMap.h"
#include "Utils.h"
#include "API/Image.h"
#include "API/ImageView.h"
#include "API/Buffer.h"
#include "API/QueryPool.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/VulkanCommandBufferImpl.h"
#if defined(PE_WIN32)
#include "API/DX12/Dx12CommandBufferImpl.h"
#include "API/DX12/Dx12ImageImpl.h"
#include "API/DX12/Dx12ImageViewImpl.h"
#include "API/DX12/Dx12Translate.h"
#endif

#undef MemoryBarrier

extern "C" void wgpuRenderPipelineRelease(WGPURenderPipeline);
extern "C" void wgpuComputePipelineRelease(WGPUComputePipeline);
extern "C" void wgpuBindGroupRelease(WGPUBindGroup);
extern "C" void wgpuQuerySetAddRef(WGPUQuerySet);
extern "C" void wgpuQuerySetRelease(WGPUQuerySet);
extern "C" void wgpuTextureViewRelease(WGPUTextureView);
extern "C" void wgpuRenderBundleRelease(WGPURenderBundle);

void RetainedResources::MergeFrom(RetainedResources &other)
{
    renderPipelines.insert(renderPipelines.end(), other.renderPipelines.begin(), other.renderPipelines.end());
    computePipelines.insert(computePipelines.end(), other.computePipelines.begin(), other.computePipelines.end());
    bindGroups.insert(bindGroups.end(), other.bindGroups.begin(), other.bindGroups.end());
    querySets.insert(querySets.end(), other.querySets.begin(), other.querySets.end());
    textureViews.insert(textureViews.end(), other.textureViews.begin(), other.textureViews.end());
    renderBundles.insert(renderBundles.end(), other.renderBundles.begin(), other.renderBundles.end());
    usedBuffers.insert(usedBuffers.end(), other.usedBuffers.begin(), other.usedBuffers.end());
    usedTextures.insert(usedTextures.end(), other.usedTextures.begin(), other.usedTextures.end());
    nativeImageViews.insert(nativeImageViews.end(), other.nativeImageViews.begin(), other.nativeImageViews.end());
    nativeBuffers.insert(nativeBuffers.end(), other.nativeBuffers.begin(), other.nativeBuffers.end());
    other.renderPipelines.clear();
    other.computePipelines.clear();
    other.bindGroups.clear();
    other.querySets.clear();
    other.textureViews.clear();
    other.renderBundles.clear();
    other.usedBuffers.clear();
    other.usedTextures.clear();
    other.nativeImageViews.clear();
    other.nativeBuffers.clear();
}

void RetainedResources::ReleaseAll()
{
    for (auto *p : renderPipelines)
        wgpuRenderPipelineRelease(p);
    for (auto *p : computePipelines)
        wgpuComputePipelineRelease(p);
    for (auto *bg : bindGroups)
        ReleaseRecordedBindGroup(bg);
    for (auto *qs : querySets)
        wgpuQuerySetRelease(qs);
    for (auto *tv : textureViews)
        wgpuTextureViewRelease(tv);
    for (auto *rb : renderBundles)
        wgpuRenderBundleRelease(rb);
    for (auto *view : nativeImageViews)
        pe::ImageView::Destroy(view);
    for (auto *native : nativeBuffers)
        pe::Buffer::Destroy(native);
    for (auto *buf : usedBuffers)
        wgpuBufferRelease(buf);
    for (auto *tex : usedTextures)
        wgpuTextureRelease(tex);
    renderPipelines.clear();
    computePipelines.clear();
    bindGroups.clear();
    querySets.clear();
    textureViews.clear();
    renderBundles.clear();
    usedBuffers.clear();
    usedTextures.clear();
    nativeImageViews.clear();
    nativeBuffers.clear();
}

namespace
{
    void DestroyQueryOpContinuations(std::vector<WGPUQueryOp> &ops)
    {
        for (WGPUQueryOp &op : ops)
        {
            for (pe::QueryPool *pool : op.continuationPools)
            {
                if (pool)
                    pe::QueryPool::Destroy(pool);
            }

            op.continuationPools.clear();
        }
    }
} // namespace

void WGPUCommandBufferImpl::ReturnUnsubmittedCommandBuffers()
{
    for (auto &seg : segments)
    {
        if (seg.kind == WGPUCommandSegment::Kind::CommandBuffer && seg.cmd)
        {
            seg.cmd->Return();
            seg.cmd = nullptr;
        }

        DestroyQueryOpContinuations(seg.queryOps);
    }
}

namespace
{
    enum class PassBeginKind
    {
        Render,
        Compute
    };

    const char *PassBeginLabel(PassBeginKind kind)
    {
        switch (kind)
        {
        case PassBeginKind::Render:
            return "beginRenderPass";
        case PassBeginKind::Compute:
            return "beginComputePass";
        default:
            return "beginPass";
        }
    }

    std::string MakePassBeginValidationMessage(PassBeginKind kind, const char *detail)
    {
        std::string message = PassBeginLabel(kind);
        message += ": ";
        message += detail;
        return message;
    }

    std::string ValidatePassTimestampWrites(WGPUDevice device,
                                            WGPUQuerySet querySet,
                                            uint32_t beginningOfPassWriteIndex,
                                            uint32_t endOfPassWriteIndex,
                                            PassBeginKind kind)
    {
        if (!device || wgpuDeviceHasFeature(device, WGPUFeatureName_TimestampQuery) != WGPU_TRUE)
            return MakePassBeginValidationMessage(kind, "timestamp-query feature is not enabled");
        if (!querySet)
            return MakePassBeginValidationMessage(kind, "timestampWrites.querySet is null");
        // §19.2 checks query-set destruction when recorded work is submitted.
        if (querySet->invalid || querySet->backendQueryPool == 0)
            return MakePassBeginValidationMessage(kind, "timestampWrites.querySet is invalid");
        if (querySet->device != device)
            return MakePassBeginValidationMessage(kind, "timestampWrites.querySet belongs to a different device");
        if (querySet->type != WGPUQueryType_Timestamp)
            return MakePassBeginValidationMessage(kind, "timestampWrites.querySet.type must be timestamp");

        const bool hasBegin = (beginningOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED);
        const bool hasEnd = (endOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED);
        if (!hasBegin && !hasEnd)
            return MakePassBeginValidationMessage(kind, "timestampWrites requires at least one write index");
        if (hasBegin && beginningOfPassWriteIndex >= querySet->count)
            return MakePassBeginValidationMessage(kind, "beginningOfPassWriteIndex >= querySet.count");
        if (hasEnd && endOfPassWriteIndex >= querySet->count)
            return MakePassBeginValidationMessage(kind, "endOfPassWriteIndex >= querySet.count");
        if (hasBegin && hasEnd && beginningOfPassWriteIndex == endOfPassWriteIndex)
            return MakePassBeginValidationMessage(kind,
                                                  "beginningOfPassWriteIndex equals endOfPassWriteIndex");

        return {};
    }

    // §13.7: encoder errors fire at finish(), not at the call site (first wins).
    void ReportEncoderValidation(WGPUCommandEncoder enc, const char *msg)
    {
        if (!enc)
            return;
        if (enc->deferredErrorMessage.empty())
            enc->deferredErrorMessage = msg ? msg : "";
    }

    bool EncoderOpen(WGPUCommandEncoder enc, const char *apiName)
    {
        if (!enc)
            return false;
        if (enc->finished)
        {
            // No future finish() to surface a deferred message — fire directly.
            if (enc->device)
            {
                std::string msg = std::string(apiName) + ": encoder is already finished";
                enc->device->reportError(WGPUErrorType_Validation,
                                         pwgpu::ToStringView(msg.c_str()));
            }
            return false;
        }
        if (enc->hasOpenPass)
        {
            std::string msg = std::string(apiName) + ": a pass is currently open on this encoder";
            ReportEncoderValidation(enc, msg.c_str());
            enc->invalid = true;
            return false;
        }
        // Encoders created invalid never acquired a command buffer; the error was
        // already reported at creation.
        if (!enc->cmd)
        {
            enc->invalid = true;
            return false;
        }
        return true;
    }

    WGPUExtent3D MipExtent(const WGPUTextureImpl *tex, uint32_t mipLevel)
    {
        uint32_t w = std::max(1u, tex->size.width >> mipLevel);
        uint32_t h = std::max(1u, tex->size.height >> mipLevel);
        uint32_t d = (tex->dimension == WGPUTextureDimension_3D) ? std::max(1u, tex->size.depthOrArrayLayers >> mipLevel) : tex->size.depthOrArrayLayers;
        return {w, h, d};
    }

    // §3.7.7: virtual extent rounded up to block dims (BC mips < block size still admit a single-block copy).
    WGPUExtent3D PhysicalMipExtent(const WGPUTextureImpl *tex, uint32_t mipLevel)
    {
        WGPUExtent3D virt = MipExtent(tex, mipLevel);
        uint32_t blockW = 1, blockH = 1;
        pwgpu::GetTexelBlockSize(tex->format, blockW, blockH);
        if (blockW > 1)
            virt.width = ((virt.width + blockW - 1) / blockW) * blockW;
        if (blockH > 1)
            virt.height = ((virt.height + blockH - 1) / blockH) * blockH;
        return virt;
    }

    vk::ImageAspectFlags AspectForCopy(WGPUTextureAspect aspect, WGPUTextureFormat fmt)
    {
        return pwgpu::ToVkAspect(aspect, fmt);
    }

    bool IsFullMipRegion(const WGPUTextureImpl *tex, uint32_t mipLevel,
                         const WGPUOrigin3D &origin, const WGPUExtent3D &copySize)
    {
        if (mipLevel >= tex->mipLevelCount)
            return false;

        WGPUExtent3D mip = PhysicalMipExtent(tex, mipLevel);
        if (origin.x != 0 || origin.y != 0 || origin.z != 0)
            return false;
        if (copySize.width != mip.width || copySize.height != mip.height)
            return false;

        uint32_t fullDepth = (tex->dimension == WGPUTextureDimension_3D)
                                 ? mip.depthOrArrayLayers
                                 : tex->size.depthOrArrayLayers;
        return copySize.depthOrArrayLayers == fullDepth;
    }

    // A 2D copy spanning the mip's x/y extent overwrites every layer it touches, so
    // none of them needs the lazy zero-clear (a 3D copy must cover the whole mip).
    bool CopyWritesWholeLayers(const WGPUTextureImpl *tex, uint32_t mipLevel,
                               const WGPUOrigin3D &origin, const WGPUExtent3D &copySize)
    {
        if (tex->dimension == WGPUTextureDimension_3D)
            return IsFullMipRegion(tex, mipLevel, origin, copySize);

        const WGPUExtent3D mip = PhysicalMipExtent(tex, mipLevel);
        return origin.x == 0 && origin.y == 0 &&
               copySize.width == mip.width && copySize.height == mip.height;
    }

    ::PeFormat ToPeTextureViewFormat(WGPUTextureViewImpl *view)
    {
        if (!view || !view->texture || !view->texture->image ||
            view->format == view->texture->format)
            return PE_FORMAT_UNDEFINED;

        const ::PeFormat format = pe::FromVkFormat(
            static_cast<vk::Format>(pwgpu::ToVkFormat(view->format)));
        return format == view->texture->image->GetFormat() ? PE_FORMAT_UNDEFINED : format;
    }

#if defined(PE_WIN32)
    pe::ImageView *CreateDx12ColorAttachmentSliceView(WGPUTextureViewImpl *view,
                                                      uint32_t depthSlice,
                                                      size_t attachmentIndex)
    {
        if (!view || !view->texture || !view->texture->image)
            return nullptr;

        pe::ImageViewDesc desc{};
        desc.viewType = PE_IMAGE_VIEW_TYPE_3D;
        desc.format = ToPeTextureViewFormat(view);
        desc.aspectMask = PE_IMAGE_ASPECT_COLOR;
        desc.baseMipLevel = view->baseMipLevel;
        desc.levelCount = 1;
        desc.baseArrayLayer = depthSlice;
        desc.layerCount = 1;

        try
        {
            return pe::Dx12ImageViewImpl::Create(
                view->texture->image,
                desc,
                pe::Dx12ImageViewKind::Rtv,
                "wgpu_3d_slice_rtv_" + std::to_string(attachmentIndex));
        }
        catch (...)
        {
            PE_WARN("[WebGPU] beginRenderPass: failed to create DX12 RTV slice view for 3D attachment %zu", attachmentIndex);
            return nullptr;
        }
    }

    UINT CalcDx12Subresource(UINT mipSlice, UINT arraySlice, UINT planeSlice, UINT mipLevels, UINT arraySize)
    {
        return mipSlice + arraySlice * mipLevels + planeSlice * mipLevels * arraySize;
    }

    uint64_t AlignUpU64(uint64_t value, uint64_t alignment)
    {
        return (value + alignment - 1) & ~(alignment - 1);
    }

    bool Dx12CopyPlaneAndFormat(WGPUTextureImpl *tex,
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

    UINT Dx12PlaneCountForCopy(WGPUTextureImpl *tex)
    {
        if (!tex || !tex->image)
            return 1;

        const DXGI_FORMAT viewFmt = pe::Dx12ImageImpl::From(tex->image)->GetViewFormat();
        if (viewFmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
            viewFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
            return 2;

        return 1;
    }

    void CopyDx12BufferRows(ID3D12GraphicsCommandList *list,
                            ID3D12Resource *srcRes,
                            uint64_t srcBaseOffset,
                            uint64_t srcSliceStride,
                            uint64_t srcRowPitch,
                            ID3D12Resource *dstRes,
                            uint64_t dstBaseOffset,
                            uint64_t dstSliceStride,
                            uint64_t dstRowPitch,
                            uint32_t copyDepth,
                            uint32_t heightInBlocks,
                            uint64_t rowBytes)
    {
        const bool tightlyPacked =
            (heightInBlocks == 1) || (srcRowPitch == rowBytes && dstRowPitch == rowBytes);
        if (tightlyPacked)
        {
            const uint64_t sliceBytes = static_cast<uint64_t>(heightInBlocks) * rowBytes;
            for (uint32_t z = 0; z < copyDepth; ++z)
            {
                list->CopyBufferRegion(
                    dstRes,
                    dstBaseOffset + static_cast<uint64_t>(z) * dstSliceStride,
                    srcRes,
                    srcBaseOffset + static_cast<uint64_t>(z) * srcSliceStride,
                    sliceBytes);
            }
            return;
        }

        for (uint32_t z = 0; z < copyDepth; ++z)
        {
            const uint64_t srcSliceBase = srcBaseOffset + static_cast<uint64_t>(z) * srcSliceStride;
            const uint64_t dstSliceBase = dstBaseOffset + static_cast<uint64_t>(z) * dstSliceStride;
            for (uint32_t row = 0; row < heightInBlocks; ++row)
            {
                list->CopyBufferRegion(
                    dstRes,
                    dstSliceBase + static_cast<uint64_t>(row) * dstRowPitch,
                    srcRes,
                    srcSliceBase + static_cast<uint64_t>(row) * srcRowPitch,
                    rowBytes);
            }
        }
    }

    bool RecordDx12CopyBufferToTexture(WGPUCommandEncoder enc,
                                       WGPUTexelCopyBufferInfo const *src,
                                       WGPUTexelCopyTextureInfo const *dst,
                                       WGPUExtent3D const *copySize,
                                       uint32_t blockW,
                                       uint32_t blockH,
                                       uint32_t footprint)
    {
        UINT planeSlice = 0;
        DXGI_FORMAT footprintFormat = DXGI_FORMAT_UNKNOWN;
        if (!Dx12CopyPlaneAndFormat(dst->texture, dst->aspect, planeSlice, footprintFormat))
            return false;

        pe::Dx12ImageImpl *dstImg = pe::Dx12ImageImpl::From(dst->texture->image);
        pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(enc->cmd);
        ID3D12GraphicsCommandList *list = dxCmd->Get();
        if (!dstImg || !dstImg->GetResource() || !list)
            return false;

        const bool is3D = (dst->texture->dimension == WGPUTextureDimension_3D);
        const bool isDepthStencil = pwgpu::IsDepthStencilFormat(dst->texture->format);
        const uint32_t widthInBlocks = (copySize->width + blockW - 1) / blockW;
        const uint32_t heightInBlocks = (copySize->height + blockH - 1) / blockH;
        const uint32_t physCopyW = widthInBlocks * blockW;
        const uint32_t physCopyH = heightInBlocks * blockH;
        const uint32_t copyDepth = copySize->depthOrArrayLayers;
        const uint64_t rowBytes = static_cast<uint64_t>(widthInBlocks) * footprint;

        const uint32_t mipW = std::max(1u, dst->texture->size.width >> dst->mipLevel);
        const uint32_t mipH = std::max(1u, dst->texture->size.height >> dst->mipLevel);
        const bool isFullSubresource =
            dst->origin.x == 0 && dst->origin.y == 0 && physCopyW == mipW && physCopyH == mipH;

        const bool bprProvided = (src->layout.bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED);
        const bool rpiProvided = (src->layout.rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED);
        const uint64_t srcRowPitch = bprProvided ? static_cast<uint64_t>(src->layout.bytesPerRow) : rowBytes;
        const uint32_t srcRowsPerImage = rpiProvided ? src->layout.rowsPerImage : heightInBlocks;
        const uint64_t dxRowPitch = AlignUpU64(srcRowPitch, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        const uint64_t srcLayerStride = srcRowPitch * srcRowsPerImage;

        const uint32_t layerCount = is3D ? 1u : copyDepth;
        const uint32_t footprintDepth = is3D ? copyDepth : 1u;
        const uint32_t dstMipLevels = dst->texture->image->GetMipLevels();
        const uint32_t dstArrayLayers = dst->texture->image->GetArrayLayers();

        const bool directOffsetAligned =
            (src->layout.offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) == 0;
        const bool directLayersAligned =
            (layerCount <= 1) || (srcLayerStride % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) == 0;
        const bool direct3DLayoutOk =
            !is3D || (copyDepth <= 1) || (srcRowsPerImage == heightInBlocks);
        const bool directPitchFits =
            bprProvided || (src->layout.offset + dxRowPitch <= src->buffer->size);
        const bool directRowPitchAligned = (heightInBlocks <= 1) || (srcRowPitch == dxRowPitch);
        const bool directDepthStencilOk = !isDepthStencil || isFullSubresource;
        const bool canDirect = directOffsetAligned && directLayersAligned && direct3DLayoutOk &&
                               directPitchFits && directRowPitchAligned && directDepthStencilOk;

        if (canDirect)
        {
            pe::BufferBarrierInfo srcBarrier{};
            srcBarrier.buffer = src->buffer->peBuffer;
            srcBarrier.stageMask = PE_STAGE_TRANSFER;
            srcBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
            enc->cmd->BufferBarrier(srcBarrier);

            pe::ImageBarrierInfo dstBarrier{};
            dstBarrier.image = dst->texture->image;
            dstBarrier.stageFlags = PE_STAGE_TRANSFER;
            dstBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
            dstBarrier.layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            dstBarrier.baseMipLevel = dst->mipLevel;
            dstBarrier.mipLevels = 1;
            dstBarrier.baseArrayLayer = is3D ? 0u : dst->origin.z;
            dstBarrier.arrayLayers = layerCount;
            enc->cmd->ImageBarrier(dstBarrier);
            dxCmd->FlushBarriers();

            ID3D12Resource *srcRes = pe::GetDx12BufferResource(src->buffer->peBuffer);
            for (uint32_t layer = 0; layer < layerCount; ++layer)
            {
                D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                srcLoc.pResource = srcRes;
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcLoc.PlacedFootprint.Offset =
                    src->layout.offset + static_cast<uint64_t>(layer) * srcLayerStride;
                srcLoc.PlacedFootprint.Footprint.Format = footprintFormat;
                srcLoc.PlacedFootprint.Footprint.Width = physCopyW;
                srcLoc.PlacedFootprint.Footprint.Height = physCopyH;
                srcLoc.PlacedFootprint.Footprint.Depth = footprintDepth;
                srcLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(dxRowPitch);

                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource = dstImg->GetResource();
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = CalcDx12Subresource(
                    dst->mipLevel, is3D ? 0u : (dst->origin.z + layer),
                    planeSlice, dstMipLevels, dstArrayLayers);

                if (isDepthStencil)
                {
                    list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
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

                    list->CopyTextureRegion(&dstLoc, dst->origin.x, dst->origin.y,
                                            is3D ? dst->origin.z : 0u, &srcLoc, &srcBox);
                }
            }
            return true;
        }

        const bool preserveExisting = isDepthStencil && !isFullSubresource;
        const uint32_t stageW = preserveExisting ? mipW : physCopyW;
        const uint32_t stageH = preserveExisting ? mipH : physCopyH;
        const uint32_t stageHeightInBlocks = preserveExisting ? mipH : heightInBlocks;
        const uint64_t stageRowBytes =
            preserveExisting ? (static_cast<uint64_t>(mipW) * footprint) : rowBytes;
        const uint64_t stageRowPitch = AlignUpU64(stageRowBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        const uint64_t scratchSliceBytes =
            (stageHeightInBlocks > 1 ? static_cast<uint64_t>(stageHeightInBlocks - 1) * stageRowPitch : 0) +
            stageRowBytes;
        const uint64_t scratchSliceStride =
            AlignUpU64(std::max(scratchSliceBytes, stageRowPitch), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        const uint64_t totalScratchBytes = scratchSliceStride * copyDepth;

        pe::Buffer *scratch = nullptr;
        try
        {
            scratch = pe::Buffer::Create({
                .size = static_cast<size_t>(totalScratchBytes),
                .usage = PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "wgpu_dx12_b2t_scratch",
            });
        }
        catch (...)
        {
            return false;
        }
        if (!scratch)
            return false;

        enc->retained.nativeBuffers.push_back(scratch);

        ID3D12Resource *scratchRes = pe::GetDx12BufferResource(scratch);
        ID3D12Resource *srcRes = pe::GetDx12BufferResource(src->buffer->peBuffer);

        if (preserveExisting)
        {
            pe::ImageBarrierInfo dstReadBarrier{};
            dstReadBarrier.image = dst->texture->image;
            dstReadBarrier.stageFlags = PE_STAGE_TRANSFER;
            dstReadBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
            dstReadBarrier.layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            dstReadBarrier.baseMipLevel = dst->mipLevel;
            dstReadBarrier.mipLevels = 1;
            dstReadBarrier.baseArrayLayer = dst->origin.z;
            dstReadBarrier.arrayLayers = layerCount;
            enc->cmd->ImageBarrier(dstReadBarrier);

            pe::BufferBarrierInfo scratchWriteBarrier{};
            scratchWriteBarrier.buffer = scratch;
            scratchWriteBarrier.stageMask = PE_STAGE_TRANSFER;
            scratchWriteBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
            enc->cmd->BufferBarrier(scratchWriteBarrier);
            dxCmd->FlushBarriers();

            for (uint32_t z = 0; z < copyDepth; ++z)
            {
                D3D12_TEXTURE_COPY_LOCATION existingLoc{};
                existingLoc.pResource = dstImg->GetResource();
                existingLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                existingLoc.SubresourceIndex = CalcDx12Subresource(
                    dst->mipLevel, dst->origin.z + z,
                    planeSlice, dstMipLevels, dstArrayLayers);

                D3D12_TEXTURE_COPY_LOCATION scratchLoc{};
                scratchLoc.pResource = scratchRes;
                scratchLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                scratchLoc.PlacedFootprint.Offset = static_cast<uint64_t>(z) * scratchSliceStride;
                scratchLoc.PlacedFootprint.Footprint.Format = footprintFormat;
                scratchLoc.PlacedFootprint.Footprint.Width = stageW;
                scratchLoc.PlacedFootprint.Footprint.Height = stageH;
                scratchLoc.PlacedFootprint.Footprint.Depth = 1;
                scratchLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(stageRowPitch);

                list->CopyTextureRegion(&scratchLoc, 0, 0, 0, &existingLoc, nullptr);
            }

            // Separate the readback CopyTextureRegion writes from the subsequent patch CopyBufferRegion writes.
            pe::BufferBarrierInfo scratchSyncBarrier{};
            scratchSyncBarrier.buffer = scratch;
            scratchSyncBarrier.stageMask = PE_STAGE_TRANSFER;
            scratchSyncBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
            enc->cmd->BufferBarrier(scratchSyncBarrier);
            dxCmd->FlushBarriers();
        }

        pe::BufferBarrierInfo srcReadBarrier{};
        srcReadBarrier.buffer = src->buffer->peBuffer;
        srcReadBarrier.stageMask = PE_STAGE_TRANSFER;
        srcReadBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
        enc->cmd->BufferBarrier(srcReadBarrier);

        pe::BufferBarrierInfo scratchPatchBarrier{};
        scratchPatchBarrier.buffer = scratch;
        scratchPatchBarrier.stageMask = PE_STAGE_TRANSFER;
        scratchPatchBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
        enc->cmd->BufferBarrier(scratchPatchBarrier);
        dxCmd->FlushBarriers();

        const uint64_t dstBaseOffset =
            preserveExisting
                ? (static_cast<uint64_t>(dst->origin.y) * stageRowPitch +
                   static_cast<uint64_t>(dst->origin.x) * footprint)
                : 0ull;
        CopyDx12BufferRows(list,
                           srcRes,
                           src->layout.offset,
                           srcLayerStride,
                           srcRowPitch,
                           scratchRes,
                           dstBaseOffset,
                           scratchSliceStride,
                           stageRowPitch,
                           copyDepth,
                           heightInBlocks,
                           rowBytes);

        pe::BufferBarrierInfo scratchBarrier{};
        scratchBarrier.buffer = scratch;
        scratchBarrier.stageMask = PE_STAGE_TRANSFER;
        scratchBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
        enc->cmd->BufferBarrier(scratchBarrier);

        pe::ImageBarrierInfo dstBarrier{};
        dstBarrier.image = dst->texture->image;
        dstBarrier.stageFlags = PE_STAGE_TRANSFER;
        dstBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
        dstBarrier.layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        dstBarrier.baseMipLevel = dst->mipLevel;
        dstBarrier.mipLevels = 1;
        dstBarrier.baseArrayLayer = is3D ? 0u : dst->origin.z;
        dstBarrier.arrayLayers = layerCount;
        enc->cmd->ImageBarrier(dstBarrier);
        dxCmd->FlushBarriers();

        for (uint32_t z = 0; z < copyDepth; ++z)
        {
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = scratchRes;
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint.Offset = static_cast<uint64_t>(z) * scratchSliceStride;
            srcLoc.PlacedFootprint.Footprint.Format = footprintFormat;
            srcLoc.PlacedFootprint.Footprint.Width = stageW;
            srcLoc.PlacedFootprint.Footprint.Height = stageH;
            srcLoc.PlacedFootprint.Footprint.Depth = 1;
            srcLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(stageRowPitch);

            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = dstImg->GetResource();
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = CalcDx12Subresource(
                dst->mipLevel, is3D ? 0u : (dst->origin.z + z),
                planeSlice, dstMipLevels, dstArrayLayers);

            if (isDepthStencil)
            {
                list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            }
            else
            {
                D3D12_BOX srcBox{};
                srcBox.left = 0;
                srcBox.top = 0;
                srcBox.front = 0;
                srcBox.right = physCopyW;
                srcBox.bottom = physCopyH;
                srcBox.back = 1;

                list->CopyTextureRegion(&dstLoc, dst->origin.x, dst->origin.y,
                                        is3D ? (dst->origin.z + z) : 0u, &srcLoc, &srcBox);
            }
        }
        return true;
    }

    bool RecordDx12CopyTextureToBuffer(WGPUCommandEncoder enc,
                                       WGPUTexelCopyTextureInfo const *src,
                                       WGPUTexelCopyBufferInfo const *dst,
                                       WGPUExtent3D const *copySize,
                                       uint32_t blockW,
                                       uint32_t blockH,
                                       uint32_t footprint)
    {
        UINT planeSlice = 0;
        DXGI_FORMAT footprintFormat = DXGI_FORMAT_UNKNOWN;
        if (!Dx12CopyPlaneAndFormat(src->texture, src->aspect, planeSlice, footprintFormat))
            return false;

        pe::Dx12ImageImpl *srcImg = pe::Dx12ImageImpl::From(src->texture->image);
        pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(enc->cmd);
        ID3D12GraphicsCommandList *list = dxCmd->Get();
        if (!srcImg || !srcImg->GetResource() || !list)
            return false;

        const bool is3D = (src->texture->dimension == WGPUTextureDimension_3D);
        const bool isDepthStencil = pwgpu::IsDepthStencilFormat(src->texture->format);
        const uint32_t widthInBlocks = (copySize->width + blockW - 1) / blockW;
        const uint32_t heightInBlocks = (copySize->height + blockH - 1) / blockH;
        const uint32_t physCopyW = widthInBlocks * blockW;
        const uint32_t physCopyH = heightInBlocks * blockH;
        const uint32_t copyDepth = copySize->depthOrArrayLayers;
        const uint64_t rowBytes = static_cast<uint64_t>(widthInBlocks) * footprint;

        const uint32_t mipW = std::max(1u, src->texture->size.width >> src->mipLevel);
        const uint32_t mipH = std::max(1u, src->texture->size.height >> src->mipLevel);
        const bool isFullSubresource =
            src->origin.x == 0 && src->origin.y == 0 && physCopyW == mipW && physCopyH == mipH;

        const bool bprProvided = (dst->layout.bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED);
        const bool rpiProvided = (dst->layout.rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED);
        const uint64_t dstRowPitch = bprProvided ? static_cast<uint64_t>(dst->layout.bytesPerRow) : rowBytes;
        const uint32_t dstRowsPerImage = rpiProvided ? dst->layout.rowsPerImage : heightInBlocks;
        const uint64_t dxRowPitch = AlignUpU64(dstRowPitch, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        const uint64_t dstLayerStride = dstRowPitch * dstRowsPerImage;

        const uint32_t layerCount = is3D ? 1u : copyDepth;
        const uint32_t footprintDepth = is3D ? copyDepth : 1u;
        const uint32_t srcMipLevels = src->texture->image->GetMipLevels();
        const uint32_t srcArrayLayers = src->texture->image->GetArrayLayers();

        const bool directOffsetAligned =
            (dst->layout.offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) == 0;
        const bool directLayersAligned =
            (layerCount <= 1) || (dstLayerStride % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) == 0;
        const bool direct3DLayoutOk =
            !is3D || (copyDepth <= 1) || (dstRowsPerImage == heightInBlocks);
        const bool directPitchFits =
            bprProvided || (dst->layout.offset + dxRowPitch <= dst->buffer->size);
        const bool directRowPitchAligned = (heightInBlocks <= 1) || (dstRowPitch == dxRowPitch);
        const bool directDepthStencilOk = !isDepthStencil || isFullSubresource;
        const bool canDirect = directOffsetAligned && directLayersAligned && direct3DLayoutOk &&
                               directPitchFits && directRowPitchAligned && directDepthStencilOk;

        if (canDirect)
        {
            pe::ImageBarrierInfo srcBarrier{};
            srcBarrier.image = src->texture->image;
            srcBarrier.stageFlags = PE_STAGE_TRANSFER;
            srcBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
            srcBarrier.layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            srcBarrier.baseMipLevel = src->mipLevel;
            srcBarrier.mipLevels = 1;
            srcBarrier.baseArrayLayer = is3D ? 0u : src->origin.z;
            srcBarrier.arrayLayers = layerCount;
            enc->cmd->ImageBarrier(srcBarrier);

            pe::BufferBarrierInfo dstBarrier{};
            dstBarrier.buffer = dst->buffer->peBuffer;
            dstBarrier.stageMask = PE_STAGE_TRANSFER;
            dstBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
            enc->cmd->BufferBarrier(dstBarrier);
            dxCmd->FlushBarriers();

            ID3D12Resource *dstRes = pe::GetDx12BufferResource(dst->buffer->peBuffer);
            for (uint32_t layer = 0; layer < layerCount; ++layer)
            {
                D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                srcLoc.pResource = srcImg->GetResource();
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                srcLoc.SubresourceIndex = CalcDx12Subresource(
                    src->mipLevel, is3D ? 0u : (src->origin.z + layer),
                    planeSlice, srcMipLevels, srcArrayLayers);

                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource = dstRes;
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dstLoc.PlacedFootprint.Offset =
                    dst->layout.offset + static_cast<uint64_t>(layer) * dstLayerStride;
                dstLoc.PlacedFootprint.Footprint.Format = footprintFormat;
                dstLoc.PlacedFootprint.Footprint.Width = physCopyW;
                dstLoc.PlacedFootprint.Footprint.Height = physCopyH;
                dstLoc.PlacedFootprint.Footprint.Depth = footprintDepth;
                dstLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(dxRowPitch);

                if (isDepthStencil)
                {
                    list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
                }
                else
                {
                    D3D12_BOX srcBox{};
                    srcBox.left = src->origin.x;
                    srcBox.top = src->origin.y;
                    srcBox.front = is3D ? src->origin.z : 0u;
                    srcBox.right = src->origin.x + physCopyW;
                    srcBox.bottom = src->origin.y + physCopyH;
                    srcBox.back = is3D ? (src->origin.z + copyDepth) : 1u;

                    list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &srcBox);
                }
            }

            pe::BufferTrackInfo &trackInfo = dst->buffer->peBuffer->GetTrackInfo();
            trackInfo.stageMask = PE_STAGE_TRANSFER;
            trackInfo.accessMask = PE_ACCESS_TRANSFER_WRITE;
            return true;
        }

        const bool stageFullMip = isDepthStencil;
        const uint32_t stageW = stageFullMip ? mipW : physCopyW;
        const uint32_t stageH = stageFullMip ? mipH : physCopyH;
        const uint32_t stageHeightInBlocks = stageFullMip ? mipH : heightInBlocks;
        const uint64_t stageRowBytes =
            stageFullMip ? (static_cast<uint64_t>(mipW) * footprint) : rowBytes;
        const uint64_t stageRowPitch = AlignUpU64(stageRowBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        const uint64_t scratchSliceBytes =
            (stageHeightInBlocks > 1 ? static_cast<uint64_t>(stageHeightInBlocks - 1) * stageRowPitch : 0) +
            stageRowBytes;
        const uint64_t scratchSliceStride =
            AlignUpU64(std::max(scratchSliceBytes, stageRowPitch), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        const uint64_t totalScratchBytes = scratchSliceStride * copyDepth;

        pe::Buffer *scratch = nullptr;
        try
        {
            scratch = pe::Buffer::Create({
                .size = static_cast<size_t>(totalScratchBytes),
                .usage = PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "wgpu_dx12_t2b_scratch",
            });
        }
        catch (...)
        {
            return false;
        }
        if (!scratch)
            return false;

        enc->retained.nativeBuffers.push_back(scratch);

        pe::ImageBarrierInfo srcBarrier{};
        srcBarrier.image = src->texture->image;
        srcBarrier.stageFlags = PE_STAGE_TRANSFER;
        srcBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
        srcBarrier.layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        srcBarrier.baseMipLevel = src->mipLevel;
        srcBarrier.mipLevels = 1;
        srcBarrier.baseArrayLayer = is3D ? 0u : src->origin.z;
        srcBarrier.arrayLayers = layerCount;
        enc->cmd->ImageBarrier(srcBarrier);

        pe::BufferBarrierInfo scratchBarrier{};
        scratchBarrier.buffer = scratch;
        scratchBarrier.stageMask = PE_STAGE_TRANSFER;
        scratchBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
        enc->cmd->BufferBarrier(scratchBarrier);
        dxCmd->FlushBarriers();

        ID3D12Resource *scratchRes = pe::GetDx12BufferResource(scratch);
        for (uint32_t z = 0; z < copyDepth; ++z)
        {
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = srcImg->GetResource();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = CalcDx12Subresource(
                src->mipLevel, is3D ? 0u : (src->origin.z + z),
                planeSlice, srcMipLevels, srcArrayLayers);

            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = scratchRes;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.PlacedFootprint.Offset = static_cast<uint64_t>(z) * scratchSliceStride;
            dstLoc.PlacedFootprint.Footprint.Format = footprintFormat;
            dstLoc.PlacedFootprint.Footprint.Width = stageW;
            dstLoc.PlacedFootprint.Footprint.Height = stageH;
            dstLoc.PlacedFootprint.Footprint.Depth = 1;
            dstLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(stageRowPitch);

            if (isDepthStencil)
            {
                list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            }
            else
            {
                D3D12_BOX srcBox{};
                srcBox.left = src->origin.x;
                srcBox.top = src->origin.y;
                srcBox.front = is3D ? (src->origin.z + z) : 0u;
                srcBox.right = src->origin.x + physCopyW;
                srcBox.bottom = src->origin.y + physCopyH;
                srcBox.back = is3D ? (src->origin.z + z + 1u) : 1u;

                list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &srcBox);
            }
        }

        pe::BufferBarrierInfo scratchReadBarrier{};
        scratchReadBarrier.buffer = scratch;
        scratchReadBarrier.stageMask = PE_STAGE_TRANSFER;
        scratchReadBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
        enc->cmd->BufferBarrier(scratchReadBarrier);

        pe::BufferBarrierInfo dstWriteBarrier{};
        dstWriteBarrier.buffer = dst->buffer->peBuffer;
        dstWriteBarrier.stageMask = PE_STAGE_TRANSFER;
        dstWriteBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
        enc->cmd->BufferBarrier(dstWriteBarrier);
        dxCmd->FlushBarriers();

        ID3D12Resource *dstRes = pe::GetDx12BufferResource(dst->buffer->peBuffer);
        const uint64_t srcBaseOffset =
            stageFullMip
                ? (static_cast<uint64_t>(src->origin.y) * stageRowPitch +
                   static_cast<uint64_t>(src->origin.x) * footprint)
                : 0ull;
        CopyDx12BufferRows(list,
                           scratchRes,
                           srcBaseOffset,
                           scratchSliceStride,
                           stageRowPitch,
                           dstRes,
                           dst->layout.offset,
                           dstLayerStride,
                           dstRowPitch,
                           copyDepth,
                           heightInBlocks,
                           rowBytes);

        pe::BufferTrackInfo &trackInfo = dst->buffer->peBuffer->GetTrackInfo();
        trackInfo.stageMask = PE_STAGE_TRANSFER;
        trackInfo.accessMask = PE_ACCESS_TRANSFER_WRITE;
        return true;
    }

    bool RecordDx12CopyTextureToTexture(WGPUCommandEncoder enc,
                                        WGPUTexelCopyTextureInfo const *src,
                                        WGPUTexelCopyTextureInfo const *dst,
                                        WGPUExtent3D const *copySize)
    {
        pe::Dx12ImageImpl *srcImg = pe::Dx12ImageImpl::From(src->texture->image);
        pe::Dx12ImageImpl *dstImg = pe::Dx12ImageImpl::From(dst->texture->image);
        pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(enc->cmd);
        ID3D12GraphicsCommandList *list = dxCmd->Get();
        if (!srcImg || !srcImg->GetResource() || !dstImg || !dstImg->GetResource() || !list)
            return false;

        const bool is3D = (src->texture->dimension == WGPUTextureDimension_3D);
        uint32_t blockW = 1;
        uint32_t blockH = 1;
        pwgpu::GetTexelBlockSize(src->texture->format, blockW, blockH);
        const uint32_t physCopyW = ((copySize->width + blockW - 1) / blockW) * blockW;
        const uint32_t physCopyH = ((copySize->height + blockH - 1) / blockH) * blockH;

        const uint32_t layerCount = is3D ? 1u : copySize->depthOrArrayLayers;
        const UINT planeCount = Dx12PlaneCountForCopy(src->texture);
        const uint32_t srcMipLevels = src->texture->image->GetMipLevels();
        const uint32_t srcArrayLayers = src->texture->image->GetArrayLayers();
        const uint32_t dstMipLevels = dst->texture->image->GetMipLevels();
        const uint32_t dstArrayLayers = dst->texture->image->GetArrayLayers();
        const bool multisampled = src->texture->sampleCount > 1;
        const bool sameImage = (src->texture->image == dst->texture->image);

        std::vector<D3D12_RESOURCE_BARRIER> intraRestoreBarriers;
        if (sameImage)
        {
            // Dx12ImageImpl tracks one resource-wide state. Transition the whole resource to
            // COPY_SOURCE, temporarily transition only the disjoint destination subresources
            // to COPY_DEST, then restore them to COPY_SOURCE after the copy.
            pe::ImageBarrierInfo srcBarrier{};
            srcBarrier.image = src->texture->image;
            srcBarrier.stageFlags = PE_STAGE_TRANSFER;
            srcBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
            srcBarrier.layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            srcBarrier.baseMipLevel = src->mipLevel;
            srcBarrier.mipLevels = 1;
            srcBarrier.baseArrayLayer = is3D ? 0u : src->origin.z;
            srcBarrier.arrayLayers = layerCount;
            enc->cmd->ImageBarrier(srcBarrier);
            dxCmd->FlushBarriers();

            std::vector<D3D12_RESOURCE_BARRIER> toDst;
            toDst.reserve(static_cast<size_t>(planeCount) * layerCount);
            intraRestoreBarriers.reserve(static_cast<size_t>(planeCount) * layerCount);
            for (UINT plane = 0; plane < planeCount; ++plane)
            {
                for (uint32_t layer = 0; layer < layerCount; ++layer)
                {
                    const UINT dstSub = CalcDx12Subresource(
                        dst->mipLevel, is3D ? 0u : (dst->origin.z + layer),
                        plane, dstMipLevels, dstArrayLayers);

                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = dstImg->GetResource();
                    b.Transition.Subresource = dstSub;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                    toDst.push_back(b);

                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    intraRestoreBarriers.push_back(b);
                }
            }
            if (!toDst.empty())
                list->ResourceBarrier(static_cast<UINT>(toDst.size()), toDst.data());
        }
        else
        {
            std::vector<pe::ImageBarrierInfo> barriers(2);
            barriers[0].image = src->texture->image;
            barriers[0].stageFlags = PE_STAGE_TRANSFER;
            barriers[0].accessMask = PE_ACCESS_TRANSFER_READ;
            barriers[0].layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barriers[0].baseMipLevel = src->mipLevel;
            barriers[0].mipLevels = 1;
            barriers[0].baseArrayLayer = is3D ? 0u : src->origin.z;
            barriers[0].arrayLayers = layerCount;

            barriers[1].image = dst->texture->image;
            barriers[1].stageFlags = PE_STAGE_TRANSFER;
            barriers[1].accessMask = PE_ACCESS_TRANSFER_WRITE;
            barriers[1].layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[1].baseMipLevel = dst->mipLevel;
            barriers[1].mipLevels = 1;
            barriers[1].baseArrayLayer = is3D ? 0u : dst->origin.z;
            barriers[1].arrayLayers = layerCount;

            enc->cmd->ImageBarriers(barriers);
            dxCmd->FlushBarriers();
        }

        D3D12_BOX srcBox{};
        srcBox.left = src->origin.x;
        srcBox.top = src->origin.y;
        srcBox.front = is3D ? src->origin.z : 0u;
        srcBox.right = src->origin.x + physCopyW;
        srcBox.bottom = src->origin.y + physCopyH;
        srcBox.back = is3D ? (src->origin.z + copySize->depthOrArrayLayers) : 1u;

        const bool wholeSubresourceOnly =
            multisampled || pwgpu::IsDepthStencilFormat(src->texture->format);
        const UINT dstX = wholeSubresourceOnly ? 0u : dst->origin.x;
        const UINT dstY = wholeSubresourceOnly ? 0u : dst->origin.y;
        const UINT dstZ = (wholeSubresourceOnly || !is3D) ? 0u : dst->origin.z;

        for (UINT plane = 0; plane < planeCount; ++plane)
        {
            for (uint32_t layer = 0; layer < layerCount; ++layer)
            {
                D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                srcLoc.pResource = srcImg->GetResource();
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                srcLoc.SubresourceIndex = CalcDx12Subresource(
                    src->mipLevel, is3D ? 0u : (src->origin.z + layer),
                    plane, srcMipLevels, srcArrayLayers);

                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource = dstImg->GetResource();
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = CalcDx12Subresource(
                    dst->mipLevel, is3D ? 0u : (dst->origin.z + layer),
                    plane, dstMipLevels, dstArrayLayers);

                list->CopyTextureRegion(&dstLoc, dstX, dstY, dstZ, &srcLoc,
                                        wholeSubresourceOnly ? nullptr : &srcBox);
            }
        }

        if (!intraRestoreBarriers.empty())
            list->ResourceBarrier(static_cast<UINT>(intraRestoreBarriers.size()),
                                  intraRestoreBarriers.data());

        return true;
    }
#endif

    bool ValidateTextureCopyRange(const WGPUTextureImpl *tex, uint32_t mipLevel,
                                  const WGPUOrigin3D &origin, const WGPUExtent3D &copySize)
    {
        if (mipLevel >= tex->mipLevelCount)
            return false;
        // Bounds check uses the *physical* mip extent (block-aligned for BC
        // formats) per W3C §3.7.7. Block-alignment of origin and the trailing
        // edge is then enforced relative to that same physical extent: a copy
        // ending exactly at the physical edge is allowed even if the trailing
        // size is not a whole block, because the leftover sliver inside the
        // last block is still a full block of compressed data.
        WGPUExtent3D mip = PhysicalMipExtent(tex, mipLevel);
        uint32_t blockW = 1, blockH = 1;
        pwgpu::GetTexelBlockSize(tex->format, blockW, blockH);
        if (pwgpu::HasDepthAspect(tex->format) || pwgpu::HasStencilAspect(tex->format))
        {
            // W3C: DS copies require the per-subresource 2D extent to fully cover the mip;
            // origin.z and copySize.depthOrArrayLayers may be any in-bounds values.
            if (origin.x != 0 || origin.y != 0 ||
                copySize.width != mip.width || copySize.height != mip.height)
                return false;
        }
        // Promote to uint64 before summing so that pathological inputs (e.g. a
        // signed -1 reinterpreted as 0xFFFFFFFF, or origin near UINT32_MAX) do
        // not silently wrap and bypass the bounds check.
        uint64_t endX = static_cast<uint64_t>(origin.x) + static_cast<uint64_t>(copySize.width);
        uint64_t endY = static_cast<uint64_t>(origin.y) + static_cast<uint64_t>(copySize.height);
        uint64_t endZ = static_cast<uint64_t>(origin.z) + static_cast<uint64_t>(copySize.depthOrArrayLayers);
        if (endX > mip.width)
            return false;
        if (endY > mip.height)
            return false;
        if (tex->dimension == WGPUTextureDimension_3D)
        {
            if (endZ > mip.depthOrArrayLayers)
                return false;
        }
        else
        {
            if (endZ > tex->size.depthOrArrayLayers)
                return false;
        }
        if (blockW > 1 || blockH > 1)
        {
            if (origin.x % blockW != 0 || origin.y % blockH != 0)
                return false;
            if (endX != mip.width && (copySize.width % blockW) != 0)
                return false;
            if (endY != mip.height && (copySize.height % blockH) != 0)
                return false;
        }
        return true;
    }

    // Vulkan forbids direct vkCmdCopyImage2 when a compressed copy hits an unaligned
    // edge with different remainders on src and dst (VUID-VkCopyImageInfo2-srcImage-01728 /
    // dstImage-01732). Stage through a tightly-packed GPU scratch buffer in that case.
    bool RecordVulkanStagedCompressedT2T(WGPUCommandEncoder enc,
                                         WGPUTexelCopyTextureInfo const *src,
                                         WGPUTexelCopyTextureInfo const *dst,
                                         WGPUExtent3D const *copySize,
                                         uint32_t srcCopyW,
                                         uint32_t srcCopyH,
                                         uint32_t dstCopyW,
                                         uint32_t dstCopyH,
                                         vk::ImageAspectFlags srcAspect,
                                         vk::ImageAspectFlags dstAspect,
                                         uint32_t blockW,
                                         uint32_t blockH)
    {
        const uint32_t footprint = pwgpu::TexelBlockCopyFootprint(src->texture->format, src->aspect);
        if (footprint == 0)
            return false;

        const uint32_t widthInBlocks = (copySize->width + blockW - 1) / blockW;
        const uint32_t heightInBlocks = (copySize->height + blockH - 1) / blockH;
        const uint64_t scratchBytes =
            static_cast<uint64_t>(widthInBlocks) * heightInBlocks *
            copySize->depthOrArrayLayers * footprint;
        if (scratchBytes == 0)
            return true;

        pe::Buffer *scratch = nullptr;
        try
        {
            scratch = pe::Buffer::Create({
                .size = static_cast<size_t>(scratchBytes),
                .usage = PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "wgpu_vk_t2t_compressed_scratch",
            });
        }
        catch (...)
        {
            return false;
        }
        if (!scratch)
            return false;

        enc->retained.nativeBuffers.push_back(scratch);

        const bool src3D = (src->texture->dimension == WGPUTextureDimension_3D);
        const bool dst3D = (dst->texture->dimension == WGPUTextureDimension_3D);
        const uint32_t srcBaseLayer = src3D ? 0u : src->origin.z;
        const uint32_t srcLayerCount = src3D ? 1u : copySize->depthOrArrayLayers;
        const uint32_t dstBaseLayer = dst3D ? 0u : dst->origin.z;
        const uint32_t dstLayerCount = dst3D ? 1u : copySize->depthOrArrayLayers;

        std::vector<pe::ImageBarrierInfo> barriers(2);
        barriers[0].image = src->texture->image;
        barriers[0].stageFlags = PE_STAGE_TRANSFER;
        barriers[0].accessMask = PE_ACCESS_TRANSFER_READ;
        barriers[0].layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barriers[0].baseMipLevel = src->mipLevel;
        barriers[0].mipLevels = 1;
        barriers[0].baseArrayLayer = srcBaseLayer;
        barriers[0].arrayLayers = srcLayerCount;

        barriers[1].image = dst->texture->image;
        barriers[1].stageFlags = PE_STAGE_TRANSFER;
        barriers[1].accessMask = PE_ACCESS_TRANSFER_WRITE;
        barriers[1].layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[1].baseMipLevel = dst->mipLevel;
        barriers[1].mipLevels = 1;
        barriers[1].baseArrayLayer = dstBaseLayer;
        barriers[1].arrayLayers = dstLayerCount;
        enc->cmd->ImageBarriers(barriers);

        pe::BufferBarrierInfo scratchWrite{};
        scratchWrite.buffer = scratch;
        scratchWrite.stageMask = PE_STAGE_TRANSFER;
        scratchWrite.accessMask = PE_ACCESS_TRANSFER_WRITE;
        enc->cmd->BufferBarrier(scratchWrite);

        vk::BufferImageCopy2 srcRegion{};
        srcRegion.imageSubresource.aspectMask = srcAspect;
        srcRegion.imageSubresource.mipLevel = src->mipLevel;
        srcRegion.imageSubresource.baseArrayLayer = srcBaseLayer;
        srcRegion.imageSubresource.layerCount = srcLayerCount;
        srcRegion.imageOffset = vk::Offset3D{
            static_cast<int32_t>(src->origin.x),
            static_cast<int32_t>(src->origin.y),
            src3D ? static_cast<int32_t>(src->origin.z) : 0};
        srcRegion.imageExtent = vk::Extent3D{
            srcCopyW,
            srcCopyH,
            src3D ? copySize->depthOrArrayLayers : 1};

        vk::CopyImageToBufferInfo2 t2bInfo{};
        t2bInfo.srcImage = pe::GetVulkanImage(src->texture->image);
        t2bInfo.srcImageLayout = vk::ImageLayout::eTransferSrcOptimal;
        t2bInfo.dstBuffer = pe::GetVulkanBuffer(scratch);
        t2bInfo.regionCount = 1;
        t2bInfo.pRegions = &srcRegion;

        pwgpu::FlushPendingBarriers(enc->cmd);
        pe::GetVulkanCommandBuffer(enc->cmd).copyImageToBuffer2(t2bInfo);

        pe::BufferBarrierInfo scratchRead{};
        scratchRead.buffer = scratch;
        scratchRead.stageMask = PE_STAGE_TRANSFER;
        scratchRead.accessMask = PE_ACCESS_TRANSFER_READ;
        enc->cmd->BufferBarrier(scratchRead);

        vk::BufferImageCopy2 dstRegion{};
        dstRegion.imageSubresource.aspectMask = dstAspect;
        dstRegion.imageSubresource.mipLevel = dst->mipLevel;
        dstRegion.imageSubresource.baseArrayLayer = dstBaseLayer;
        dstRegion.imageSubresource.layerCount = dstLayerCount;
        dstRegion.imageOffset = vk::Offset3D{
            static_cast<int32_t>(dst->origin.x),
            static_cast<int32_t>(dst->origin.y),
            dst3D ? static_cast<int32_t>(dst->origin.z) : 0};
        dstRegion.imageExtent = vk::Extent3D{
            dstCopyW,
            dstCopyH,
            dst3D ? copySize->depthOrArrayLayers : 1};

        vk::CopyBufferToImageInfo2 b2tInfo{};
        b2tInfo.srcBuffer = pe::GetVulkanBuffer(scratch);
        b2tInfo.dstImage = pe::GetVulkanImage(dst->texture->image);
        b2tInfo.dstImageLayout = vk::ImageLayout::eTransferDstOptimal;
        b2tInfo.regionCount = 1;
        b2tInfo.pRegions = &dstRegion;

        pwgpu::FlushPendingBarriers(enc->cmd);
        pe::GetVulkanCommandBuffer(enc->cmd).copyBufferToImage2(b2tInfo);
        return true;
    }
} // namespace

namespace pwgpu
{
    // Mirrors W3C "validating linear texture data" (§7.3.2) and CTS
    // dataBytesForCopyOrOverestimate. Layout-parameter validity (bytesPerRow
    // present when required, rowsPerImage >= heightInBlocks when provided) is
    // checked even for zero-volume copies: the spec does not short-circuit on
    // a zero-sized extent. Overflow is caught by using uint64 throughout and
    // rejecting multiplications whose 128-bit product wouldn't fit.
    bool ValidateBufferCopyLayout(uint64_t bufferSize, uint64_t offset,
                                  uint32_t bytesPerRow, uint32_t rowsPerImage,
                                  const WGPUExtent3D &copySize,
                                  uint32_t footprint, uint32_t blockW, uint32_t blockH)
    {
        if (footprint == 0)
            return false;

        uint32_t widthInBlocks = (copySize.width + blockW - 1) / blockW;
        uint32_t heightInBlocks = (copySize.height + blockH - 1) / blockH;
        uint32_t copyDepth = copySize.depthOrArrayLayers;
        uint64_t bytesInLastRow = static_cast<uint64_t>(widthInBlocks) * footprint;
        bool bprProvided = (bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED);
        bool rpiProvided = (rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED);

        // If bytesPerRow is required (heightInBlocks > 1 OR depth > 1), it must be provided.
        if ((heightInBlocks > 1 || copyDepth > 1) && !bprProvided)
            return false;
        // If rowsPerImage is required (depth > 1), it must be provided.
        if (copyDepth > 1 && !rpiProvided)
            return false;
        // When provided, bytesPerRow must be >= bytesInLastRow.
        if (bprProvided && static_cast<uint64_t>(bytesPerRow) < bytesInLastRow)
            return false;
        // When provided, rowsPerImage must be >= heightInBlocks.
        if (rpiProvided && rowsPerImage < heightInBlocks)
            return false;

        // Offset alone must fit in the buffer even for empty copies.
        if (offset > bufferSize)
            return false;

        // Compute requiredBytesInCopy, detecting overflow.
        auto mulCheck = [](uint64_t a, uint64_t b, uint64_t &out) -> bool
        {
            if (a != 0 && b > (UINT64_MAX / a))
                return false;
            out = a * b;
            return true;
        };
        auto addCheck = [](uint64_t a, uint64_t b, uint64_t &out) -> bool
        {
            if (b > UINT64_MAX - a)
                return false;
            out = a + b;
            return true;
        };

        uint64_t bpr = bprProvided ? static_cast<uint64_t>(bytesPerRow) : bytesInLastRow;
        uint64_t rpi = rpiProvided ? static_cast<uint64_t>(rowsPerImage) : static_cast<uint64_t>(heightInBlocks);

        uint64_t requiredBytesInCopy = 0;
        if (copyDepth > 1)
        {
            uint64_t bytesPerImage = 0;
            if (!mulCheck(bpr, rpi, bytesPerImage))
                return false;
            uint64_t add = 0;
            if (!mulCheck(bytesPerImage, static_cast<uint64_t>(copyDepth - 1), add))
                return false;
            if (!addCheck(requiredBytesInCopy, add, requiredBytesInCopy))
                return false;
        }
        if (copyDepth > 0)
        {
            if (heightInBlocks > 1)
            {
                uint64_t add = 0;
                if (!mulCheck(bpr, static_cast<uint64_t>(heightInBlocks - 1), add))
                    return false;
                if (!addCheck(requiredBytesInCopy, add, requiredBytesInCopy))
                    return false;
            }
            if (heightInBlocks > 0)
            {
                if (!addCheck(requiredBytesInCopy, bytesInLastRow, requiredBytesInCopy))
                    return false;
            }
        }

        uint64_t required = 0;
        if (!addCheck(offset, requiredBytesInCopy, required))
            return false;
        return required <= bufferSize;
    }
} // namespace pwgpu

namespace
{
    using pwgpu::ValidateBufferCopyLayout;

    bool IsDSCopyAspectMethodSupported(WGPUTextureFormat fmt, WGPUTextureAspect aspect, bool isT2B)
    {
        bool hasD = pwgpu::HasDepthAspect(fmt);
        bool hasS = pwgpu::HasStencilAspect(fmt);
        if (!hasD && !hasS)
            return true;
        auto depth = (aspect == WGPUTextureAspect_DepthOnly);
        auto sten = (aspect == WGPUTextureAspect_StencilOnly);
        switch (fmt)
        {
        case WGPUTextureFormat_Stencil8:
            return sten || aspect == WGPUTextureAspect_All;
        case WGPUTextureFormat_Depth16Unorm:
            return depth || aspect == WGPUTextureAspect_All;
        case WGPUTextureFormat_Depth32Float:
            return isT2B && (depth || aspect == WGPUTextureAspect_All);
        case WGPUTextureFormat_Depth24Plus:
            return false;
        case WGPUTextureFormat_Depth24PlusStencil8:
            return sten;
        case WGPUTextureFormat_Depth32FloatStencil8:
            return isT2B ? (depth || sten) : sten;
        default:
            return true;
        }
    }

    bool ValidateDSFullMipForCopy(WGPUCommandEncoder enc, const WGPUTextureImpl *tex, uint32_t mipLevel,
                                  const WGPUOrigin3D &origin, const WGPUExtent3D &copySize,
                                  const char *apiName, const char *sideName)
    {
        if (!tex)
            return true;
        if (!(pwgpu::HasDepthAspect(tex->format) || pwgpu::HasStencilAspect(tex->format)))
            return true;
        // W3C: depth-or-stencil copies require the per-subresource 2D extent to fully cover
        // the mip. Layers/depth slices are independent subresources — origin.z and
        // copySize.depthOrArrayLayers may be any in-bounds values (one or many layers).
        if (mipLevel < tex->mipLevelCount)
        {
            WGPUExtent3D mip = MipExtent(tex, mipLevel);
            if (origin.x == 0 && origin.y == 0 &&
                copySize.width == mip.width && copySize.height == mip.height)
                return true;
        }
        std::string msg = std::string(apiName) + ": " + sideName +
                          " depth-or-stencil copy must span the entire 2D extent of the mip "
                          "(origin.x==origin.y==0, copySize.width==mipWidth, copySize.height==mipHeight)";
        ReportEncoderValidation(enc, msg.c_str());
        return false;
    }

    bool ValidateDSCopyAspect(WGPUCommandEncoder enc, WGPUTextureFormat fmt, WGPUTextureAspect aspect,
                              bool isT2B, const char *apiName, const char *sideName)
    {
        if (IsDSCopyAspectMethodSupported(fmt, aspect, isT2B))
            return true;
        std::string msg = std::string(apiName) + ": " + sideName +
                          " aspect is not valid for the depth-or-stencil format in this copy direction";
        ReportEncoderValidation(enc, msg.c_str());
        return false;
    }

    bool ValidateT2TDepthStencilAspects(WGPUCommandEncoder enc,
                                        WGPUTextureFormat srcFmt, WGPUTextureAspect srcAspect,
                                        WGPUTextureFormat dstFmt, WGPUTextureAspect dstAspect,
                                        const char *apiName)
    {
        bool srcDS = pwgpu::HasDepthAspect(srcFmt) || pwgpu::HasStencilAspect(srcFmt);
        bool dstDS = pwgpu::HasDepthAspect(dstFmt) || pwgpu::HasStencilAspect(dstFmt);
        if (!srcDS && !dstDS)
            return true;
        auto refersToAllAspects = [](WGPUTextureFormat f, WGPUTextureAspect a) -> bool
        {
            if (!pwgpu::AspectPresentInFormat(a, f))
                return false;
            vk::ImageAspectFlags full = pwgpu::ToVkAspect(WGPUTextureAspect_All, f);
            return pwgpu::ToVkAspect(a, f) == full;
        };
        if (!refersToAllAspects(srcFmt, srcAspect) || !refersToAllAspects(dstFmt, dstAspect))
        {
            std::string msg = std::string(apiName) +
                              ": depth-or-stencil copyTextureToTexture requires source and "
                              "destination aspect to refer to all aspects of the format";
            ReportEncoderValidation(enc, msg.c_str());
            return false;
        }
        return true;
    }

    bool ValidateCopyOffsetAlignment(uint64_t offset, WGPUTextureFormat fmt, WGPUTextureAspect aspect)
    {
        if (pwgpu::HasDepthAspect(fmt) || pwgpu::HasStencilAspect(fmt))
            return (offset % 4) == 0;
        uint32_t footprint = pwgpu::TexelBlockCopyFootprint(fmt, aspect);
        if (footprint == 0)
            return true;
        return (offset % footprint) == 0;
    }
} // namespace

extern "C"
{

    void wgpuCommandEncoderAddRef(WGPUCommandEncoder enc)
    {
        if (enc)
            enc->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuCommandEncoderRelease(WGPUCommandEncoder enc)
    {
        if (!enc)
            return;
        if (enc->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            enc->retained.ReleaseAll();
            if (enc->cmd)
            {
                enc->cmd->End();
                enc->cmd->Return();
                enc->cmd = nullptr;
            }
            for (auto &seg : enc->segments)
            {
                if (seg.kind == WGPUCommandSegment::Kind::CommandBuffer && seg.cmd)
                {
                    seg.cmd->Return();
                    seg.cmd = nullptr;
                }

                DestroyQueryOpContinuations(seg.queryOps);
            }

            enc->segments.clear();
            DestroyQueryOpContinuations(enc->activeQueryOps);
            enc->activeQueryOps.clear();
            delete enc;
        }
    }

    WGPURenderPassEncoder wgpuCommandEncoderBeginRenderPass(WGPUCommandEncoder enc,
                                                            WGPURenderPassDescriptor const *descriptor)
    {
        if (!enc)
            return nullptr;
        if (enc->finished)
        {
            pwgpu::FireSyncValidation(enc->device, "beginRenderPass: encoder is already finished");
            auto *rpe = new WGPURenderPassEncoderImpl();
            rpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            rpe->device = enc->device;
            rpe->invalid = true;
            rpe->wasOpened = false;
            return rpe;
        }
        if (enc->hasOpenPass)
        {
            ReportEncoderValidation(enc, "beginRenderPass: a pass is already open on this encoder");
            enc->invalid = true;
            auto *rpe = new WGPURenderPassEncoderImpl();
            rpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            rpe->device = enc->device;
            rpe->invalid = true;
            rpe->wasOpened = false;
            return rpe;
        }
        if (!enc->cmd)
        {
            // Encoder was created invalid (error already reported); hand back an
            // invalid pass that records nothing.
            enc->invalid = true;
            auto *rpe = new WGPURenderPassEncoderImpl();
            rpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            rpe->device = enc->device;
            rpe->invalid = true;
            enc->hasOpenPass = true;
            return rpe;
        }
        if (!descriptor)
        {
            ReportEncoderValidation(enc, "beginRenderPass: descriptor is null");
            enc->invalid = true;
            auto *rpe = new WGPURenderPassEncoderImpl();
            rpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            rpe->device = enc->device;
            rpe->invalid = true;
            return rpe;
        }

        auto makeInvalidPass = [&](const char *msg = "beginRenderPass: invalid descriptor") -> WGPURenderPassEncoder
        {
            ReportEncoderValidation(enc, msg);
            enc->invalid = true;
            auto *rpe = new WGPURenderPassEncoderImpl();
            rpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            rpe->device = enc->device;
            rpe->invalid = true;
            enc->hasOpenPass = true;
            return rpe;
        };

        // Destroyed-resource error must defer to queue.submit() per spec; parent encoder stays valid.
        auto makeDeferredPass = [&](WGPUTextureViewImpl *retainView) -> WGPURenderPassEncoder
        {
            if (retainView)
            {
                retainView->refCount.fetch_add(1, std::memory_order_relaxed);
                enc->retained.textureViews.push_back(retainView);
            }
            auto *rpe = new WGPURenderPassEncoderImpl();
            rpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            rpe->device = enc->device;
            rpe->invalid = true;
            rpe->deferredResourceError = true;
            enc->hasOpenPass = true;
            return rpe;
        };

        size_t colorCount = descriptor->colorAttachmentCount;
        const bool dx12Backend =
            enc->device && enc->device->rhi
                ? enc->device->rhi->GetApi() == PE_GRAPHICS_API_DX12
                : pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12;
        uint32_t maxColorAttachments = enc->device ? enc->device->limits.maxColorAttachments : 8;
        if (colorCount > maxColorAttachments)
        {
            ReportEncoderValidation(enc,
                                    "beginRenderPass: colorAttachmentCount exceeds maxColorAttachments");
            enc->invalid = true;
            auto *rpe = new WGPURenderPassEncoderImpl();
            rpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            rpe->device = enc->device;
            rpe->invalid = true;
            return rpe;
        }

        if (enc->device && colorCount > 0)
        {
            std::vector<WGPUTextureFormat> fmts;
            fmts.reserve(colorCount);
            for (size_t i = 0; i < colorCount; ++i)
            {
                auto &ca = descriptor->colorAttachments[i];
                fmts.push_back(ca.view ? ca.view->format : WGPUTextureFormat_Undefined);
            }
            uint32_t bps = pwgpu::ComputeBytesPerSampleFromFormats(fmts.data(), fmts.size());
            if (bps > enc->device->limits.maxColorAttachmentBytesPerSample)
            {
                ReportEncoderValidation(enc,
                                        "beginRenderPass: attachments exceed maxColorAttachmentBytesPerSample");
                enc->invalid = true;
                auto *rpe = new WGPURenderPassEncoderImpl();
                rpe->parent = enc;
                wgpuCommandEncoderAddRef(enc);
                rpe->device = enc->device;
                rpe->invalid = true;
                return rpe;
            }
        }

        bool hasAnyColorAttachment = false;
        for (size_t i = 0; i < colorCount; i++)
        {
            if (descriptor->colorAttachments[i].view != nullptr)
            {
                hasAnyColorAttachment = true;
                break;
            }
        }
        if (!hasAnyColorAttachment && !descriptor->depthStencilAttachment)
            return makeInvalidPass("no attachments provided");

        uint32_t attachW = 0, attachH = 0;
        uint32_t commonSampleCount = 0;

        for (size_t i = 0; i < colorCount; i++)
        {
            auto &ca = descriptor->colorAttachments[i];
            if (!ca.view)
                continue;

            auto *view = ca.view;
            if (!view->texture || view->texture->invalid)
                return makeInvalidPass("view has no texture or view is invalid");
            if (view->texture->destroyed)
                return makeDeferredPass(view);
            const bool dx12Deferred3DAttachmentView =
                dx12Backend && view->dimension == WGPUTextureViewDimension_3D;
            if (!dx12Deferred3DAttachmentView && !pwgpu::RenderAttachmentImageView(view))
                return makeInvalidPass("view is invalid");
            if (view->texture->device != enc->device)
            {
                ReportEncoderValidation(enc,
                                        "beginRenderPass: attachment texture belongs to a different device");
                enc->invalid = true;
            }
            {
                const bool tier1View =
                    enc->device &&
                    wgpuDeviceHasFeature(enc->device, WGPUFeatureName_TextureFormatsTier1) ==
                        WGPU_TRUE;
                if (pwgpu::IsDepthStencilFormat(view->format) ||
                    (!pwgpu::IsRenderableFormat(view->format) &&
                     !(tier1View && pwgpu::IsRenderableFormatTier1(view->format))))
                    return makeInvalidPass("not renderable format");
            }
            if (!(view->usage & WGPUTextureUsage_RenderAttachment))
            {
                ReportEncoderValidation(enc,
                                        "beginRenderPass: attachment view usage must include RenderAttachment");
                enc->invalid = true;
            }
            if (view->hasNonIdentitySwizzle)
                return makeInvalidPass("beginRenderPass: attachment view swizzle must be rgba");
            if (view->mipLevelCount != 1 || view->arrayLayerCount != 1)
                return makeInvalidPass("mip/layer count != 1");

            if (attachW == 0)
            {
                attachW = view->renderExtent.width;
                attachH = view->renderExtent.height;
            }
            else if (view->renderExtent.width != attachW || view->renderExtent.height != attachH)
                return makeInvalidPass(
                    "beginRenderPass: color attachment renderExtent must match across attachments");

            uint32_t sc = view->texture->sampleCount;
            if (commonSampleCount == 0)
                commonSampleCount = sc;
            else if (sc != commonSampleCount)
                return makeInvalidPass(
                    "beginRenderPass: all attachments must have equal sampleCount");

            if (view->dimension == WGPUTextureViewDimension_3D)
            {
                if (ca.depthSlice == WGPU_DEPTH_SLICE_UNDEFINED)
                    return makeInvalidPass(
                        "beginRenderPass: depthSlice must be provided for 3d attachment view");
                uint32_t mipDepth =
                    std::max(view->texture->size.depthOrArrayLayers >> view->baseMipLevel, 1u);
                if (ca.depthSlice >= mipDepth)
                    return makeInvalidPass(
                        "beginRenderPass: depthSlice must be < depth of attachment mip level");
            }
            else
            {
                if (ca.depthSlice != WGPU_DEPTH_SLICE_UNDEFINED)
                    return makeInvalidPass(
                        "beginRenderPass: depthSlice must not be provided for non-3d attachment view");
            }

            if (ca.resolveTarget)
            {
                auto *rt = ca.resolveTarget;
                if (!rt->texture || !pwgpu::RenderAttachmentImageView(rt) || rt->texture->invalid)
                    return makeInvalidPass("beginRenderPass: resolveTarget is invalid");
                if (rt->texture->device != enc->device)
                {
                    ReportEncoderValidation(
                        enc, "beginRenderPass: resolveTarget belongs to a different device");
                    enc->invalid = true;
                }
                if (rt->texture->destroyed)
                    return makeDeferredPass(rt);
                if (view->texture->sampleCount <= 1)
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget requires multisampled source view");
                if (rt->texture->sampleCount != 1)
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget texture sampleCount must be 1");
                if (rt->usage & WGPUTextureUsage_TransientAttachment)
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget must not be a TRANSIENT_ATTACHMENT view");
                if (rt->format != view->format)
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget format must equal source view format");
                if (rt->texture->format != view->texture->format)
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget texture format must equal source texture format");
                {
                    const bool tier1Rs =
                        enc->device && wgpuDeviceHasFeature(
                                           enc->device, WGPUFeatureName_TextureFormatsTier1) ==
                                           WGPU_TRUE;
                    if (!pwgpu::SupportsResolve(view->format) &&
                        !(tier1Rs && pwgpu::SupportsResolveTier1(view->format)))
                        return makeInvalidPass(
                            "beginRenderPass: resolveTarget format does not support resolve");
                }
                if (rt->renderExtent.width != view->renderExtent.width ||
                    rt->renderExtent.height != view->renderExtent.height)
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget extent must match source view extent");
                if (!(rt->usage & WGPUTextureUsage_RenderAttachment))
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget usage must include RenderAttachment");
                if (rt->hasNonIdentitySwizzle)
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget swizzle must be rgba");
                if (rt->dimension == WGPUTextureViewDimension_3D)
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget must be a non-3d texture view");
                if (rt->mipLevelCount != 1 || rt->arrayLayerCount != 1)
                    return makeInvalidPass(
                        "beginRenderPass: resolveTarget mipLevelCount and arrayLayerCount must be 1");
            }

            if (ca.loadOp != WGPULoadOp_Clear && ca.loadOp != WGPULoadOp_Load)
                return makeInvalidPass("beginRenderPass: colorAttachment.loadOp must be clear or load");
            if (ca.storeOp != WGPUStoreOp_Store && ca.storeOp != WGPUStoreOp_Discard)
                return makeInvalidPass(
                    "beginRenderPass: colorAttachment.storeOp must be store or discard");

            // A transient attachment's contents exist only inside the pass.
            const bool transient = (view->usage & WGPUTextureUsage_TransientAttachment) != 0;
            if (transient && (ca.loadOp != WGPULoadOp_Clear || ca.storeOp != WGPUStoreOp_Discard))
                return makeInvalidPass(
                    "beginRenderPass: a TRANSIENT_ATTACHMENT color attachment must clear and discard");
        }

        // Color attachments must not alias; 3D compares depthSlice, 2D compares layer ranges.
        for (size_t i = 0; i < colorCount; i++)
        {
            auto &a = descriptor->colorAttachments[i];
            if (!a.view)
                continue;
            for (size_t j = i + 1; j < colorCount; j++)
            {
                auto &b = descriptor->colorAttachments[j];
                if (!b.view)
                    continue;
                if (a.view->texture != b.view->texture)
                    continue;
                if (a.view->baseMipLevel != b.view->baseMipLevel)
                    continue;
                if (a.view->dimension == WGPUTextureViewDimension_3D &&
                    b.view->dimension == WGPUTextureViewDimension_3D)
                {
                    if (a.depthSlice == b.depthSlice)
                        return makeInvalidPass(
                            "beginRenderPass: color attachments must not alias (equal 3d depthSlice)");
                }
                else
                {
                    uint32_t aEnd = a.view->baseArrayLayer + a.view->arrayLayerCount;
                    uint32_t bEnd = b.view->baseArrayLayer + b.view->arrayLayerCount;
                    if (!(aEnd <= b.view->baseArrayLayer || bEnd <= a.view->baseArrayLayer))
                        return makeInvalidPass(
                            "beginRenderPass: color attachments must not alias (overlapping array layers)");
                }
            }
        }

        auto *dsa = descriptor->depthStencilAttachment;
        if (dsa)
        {
            if (!dsa->view || !dsa->view->texture)
                return makeInvalidPass(
                    "beginRenderPass: depthStencilAttachment.view is invalid");
            if (dsa->view->texture->destroyed)
                return makeDeferredPass(dsa->view);
            if (!pwgpu::RenderAttachmentImageView(dsa->view) || dsa->view->texture->invalid)
                return makeInvalidPass(
                    "beginRenderPass: depthStencilAttachment.view is invalid");

            auto *dsView = dsa->view;
            if (dsView->texture->device != enc->device)
            {
                ReportEncoderValidation(
                    enc,
                    "beginRenderPass: depthStencilAttachment belongs to a different device");
                enc->invalid = true;
            }
            if (!pwgpu::IsDepthStencilFormat(dsView->format))
                return makeInvalidPass(
                    "beginRenderPass: depthStencilAttachment.view format must be depth-stencil");
            if (!(dsView->usage & WGPUTextureUsage_RenderAttachment))
                return makeInvalidPass(
                    "beginRenderPass: depthStencilAttachment.view usage must include RenderAttachment");
            if (dsView->hasNonIdentitySwizzle)
                return makeInvalidPass(
                    "beginRenderPass: depthStencilAttachment.view swizzle must be rgba");
            if (dsView->mipLevelCount != 1 || dsView->arrayLayerCount != 1)
                return makeInvalidPass(
                    "beginRenderPass: depthStencilAttachment.view mipLevelCount and arrayLayerCount must be 1");
            if (dsView->dimension == WGPUTextureViewDimension_3D)
                return makeInvalidPass(
                    "beginRenderPass: depthStencilAttachment.view dimension must not be 3d");

            if (attachW == 0)
            {
                attachW = dsView->renderExtent.width;
                attachH = dsView->renderExtent.height;
            }
            else if (dsView->renderExtent.width != attachW || dsView->renderExtent.height != attachH)
                return makeInvalidPass(
                    "beginRenderPass: depthStencilAttachment extent must match color attachment extent");

            uint32_t sc = dsView->texture->sampleCount;
            if (commonSampleCount == 0)
                commonSampleCount = sc;
            else if (sc != commonSampleCount)
                return makeInvalidPass(
                    "beginRenderPass: depthStencilAttachment sampleCount must equal color attachment sampleCount");

            bool hasDepth = pwgpu::HasDepthAspect(dsView->format);
            bool hasStencil = pwgpu::HasStencilAspect(dsView->format);

            if (dsView->usage & WGPUTextureUsage_TransientAttachment)
            {
                const bool depthKept = hasDepth && (dsa->depthLoadOp != WGPULoadOp_Clear ||
                                                    dsa->depthStoreOp != WGPUStoreOp_Discard);
                const bool stencilKept = hasStencil && (dsa->stencilLoadOp != WGPULoadOp_Clear ||
                                                        dsa->stencilStoreOp != WGPUStoreOp_Discard);
                if (depthKept || stencilKept)
                    return makeInvalidPass(
                        "beginRenderPass: a TRANSIENT_ATTACHMENT depth-stencil attachment must clear and discard "
                        "each aspect");
            }

            if (hasDepth && !dsa->depthReadOnly)
            {
                if (dsa->depthLoadOp != WGPULoadOp_Clear && dsa->depthLoadOp != WGPULoadOp_Load)
                {
                    ReportEncoderValidation(enc,
                                            "beginRenderPass: depthLoadOp must be provided when format has a depth aspect and depthReadOnly is false");
                    enc->invalid = true;
                }
                if (dsa->depthStoreOp != WGPUStoreOp_Store && dsa->depthStoreOp != WGPUStoreOp_Discard)
                {
                    ReportEncoderValidation(enc,
                                            "beginRenderPass: depthStoreOp must be provided when format has a depth aspect and depthReadOnly is false");
                    enc->invalid = true;
                }
            }
            else
            {
                // No depth aspect or depthReadOnly==true: depthLoadOp/depthStoreOp must not be provided.
                if (dsa->depthLoadOp != WGPULoadOp_Undefined || dsa->depthStoreOp != WGPUStoreOp_Undefined)
                {
                    ReportEncoderValidation(enc,
                                            "beginRenderPass: depthLoadOp/depthStoreOp must not be provided when format has no depth aspect or depthReadOnly is true");
                    enc->invalid = true;
                }
            }
            // If depthLoadOp==clear, depthClearValue must be in [0,1]. NaN (JS undefined sentinel) fails.
            if (hasDepth && dsa->depthLoadOp == WGPULoadOp_Clear &&
                !(dsa->depthClearValue >= 0.0f && dsa->depthClearValue <= 1.0f))
                return makeInvalidPass(
                    "beginRenderPass: depthClearValue must be in [0.0, 1.0] when depthLoadOp is clear");

            if (hasStencil && !dsa->stencilReadOnly)
            {
                if (dsa->stencilLoadOp != WGPULoadOp_Clear && dsa->stencilLoadOp != WGPULoadOp_Load)
                {
                    ReportEncoderValidation(enc,
                                            "beginRenderPass: stencilLoadOp must be provided when format has a stencil aspect and stencilReadOnly is false");
                    enc->invalid = true;
                }
                if (dsa->stencilStoreOp != WGPUStoreOp_Store && dsa->stencilStoreOp != WGPUStoreOp_Discard)
                {
                    ReportEncoderValidation(enc,
                                            "beginRenderPass: stencilStoreOp must be provided when format has a stencil aspect and stencilReadOnly is false");
                    enc->invalid = true;
                }
            }
            else
            {
                if (dsa->stencilLoadOp != WGPULoadOp_Undefined || dsa->stencilStoreOp != WGPUStoreOp_Undefined)
                {
                    ReportEncoderValidation(enc,
                                            "beginRenderPass: stencilLoadOp/stencilStoreOp must not be provided when format has no stencil aspect or stencilReadOnly is true");
                    enc->invalid = true;
                }
            }
        }

        if (descriptor->occlusionQuerySet)
        {
            auto *oqs = descriptor->occlusionQuerySet;
            if (oqs->device != enc->device)
                return makeInvalidPass("beginRenderPass: occlusionQuerySet belongs to a different device");
            if (oqs->invalid || oqs->backendQueryPool == 0)
                return makeInvalidPass("beginRenderPass: occlusionQuerySet is invalid");
            if (oqs->type != WGPUQueryType_Occlusion)
                return makeInvalidPass("beginRenderPass: occlusionQuerySet.type must be occlusion");
        }

        if (descriptor->timestampWrites)
        {
            auto *tw = descriptor->timestampWrites;
            std::string tsErr = ValidatePassTimestampWrites(enc->device,
                                                            tw->querySet,
                                                            tw->beginningOfPassWriteIndex,
                                                            tw->endOfPassWriteIndex,
                                                            PassBeginKind::Render);
            if (!tsErr.empty())
                return makeInvalidPass(tsErr.c_str());
        }

        auto *rpe = new WGPURenderPassEncoderImpl();
        rpe->cmd = enc->cmd;
        rpe->parent = enc;
        wgpuCommandEncoderAddRef(enc);
        rpe->device = enc->device;
        rpe->attachmentWidth = attachW;
        rpe->attachmentHeight = attachH;
        if (descriptor->label.data)
            rpe->label = pwgpu::ToString(descriptor->label);

        if (dsa)
        {
            rpe->depthReadOnly = dsa->depthReadOnly;
            rpe->stencilReadOnly = dsa->stencilReadOnly;
            rpe->depthStencilFormat = dsa->view->format;
        }

        rpe->sampleCount = commonSampleCount ? commonSampleCount : 1;
        rpe->colorFormats.reserve(colorCount);
        for (size_t i = 0; i < colorCount; i++)
        {
            auto &ca = descriptor->colorAttachments[i];
            rpe->colorFormats.push_back(ca.view ? ca.view->format : WGPUTextureFormat_Undefined);
        }

        for (const WGPUChainedStruct *c = descriptor->nextInChain; c; c = c->next)
        {
            if (c->sType == WGPUSType_RenderPassMaxDrawCount)
            {
                rpe->maxDrawCount = reinterpret_cast<const WGPURenderPassMaxDrawCount *>(c)->maxDrawCount;
                break;
            }
        }

        if (descriptor->occlusionQuerySet)
        {
            rpe->occlusionQuerySet = descriptor->occlusionQuerySet;
            wgpuQuerySetAddRef(descriptor->occlusionQuerySet);
            // Do not reset here: createQuerySet host-resets the pool when hostQueryReset
            // is available, and §23.6 requires unmodified slots to retain values across submissions.
        }

        if (descriptor->timestampWrites)
        {
            auto *tw = descriptor->timestampWrites;
            rpe->timestampQuerySet = tw->querySet;
            wgpuQuerySetAddRef(tw->querySet);

            // Per VUID-vkCmdWriteTimestamp2-None-03864, each query must be unavailable
            // before a write. Host-reset at createQuerySet (when hostQueryReset is available)
            // only covers first-frame; subsequent frames reuse the same slots and must reset between uses.
            // Reset both slots here (outside any render pass) before the begin-write.
            if (tw->beginningOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED &&
                tw->beginningOfPassWriteIndex < tw->querySet->count &&
                tw->querySet->backendQueryPool != 0)
            {
                if (pwgpu::ResetWebGPUQuerySet(enc->cmd, tw->querySet,
                                               tw->beginningOfPassWriteIndex, 1))
                    enc->RecordQueryReset(tw->querySet, tw->beginningOfPassWriteIndex, 1);
            }
            if (tw->endOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED &&
                tw->endOfPassWriteIndex < tw->querySet->count &&
                tw->querySet->backendQueryPool != 0)
            {
                if (pwgpu::ResetWebGPUQuerySet(enc->cmd, tw->querySet,
                                               tw->endOfPassWriteIndex, 1))
                    enc->RecordQueryReset(tw->querySet, tw->endOfPassWriteIndex, 1);
            }

            if (tw->beginningOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED &&
                tw->beginningOfPassWriteIndex < tw->querySet->count)
            {
                rpe->beginTimestampIndex = tw->beginningOfPassWriteIndex;
                if (pwgpu::WriteWebGPUTimestamp(enc->cmd, tw->querySet,
                                                tw->beginningOfPassWriteIndex))
                    enc->RecordQueryWrite(tw->querySet, tw->beginningOfPassWriteIndex);
            }
            if (tw->endOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED &&
                tw->endOfPassWriteIndex < tw->querySet->count)
                rpe->endTimestampIndex = tw->endOfPassWriteIndex;
        }

        std::vector<WGPURenderPassAttachmentInfo> colorAttachments;
        std::vector<pe::ImageBarrierInfo> barriers;
        colorAttachments.reserve(colorCount);

        for (size_t i = 0; i < colorCount; i++)
        {
            auto &ca = descriptor->colorAttachments[i];
            if (!ca.view)
            {
                WGPURenderPassAttachmentInfo nullAtt{};
                colorAttachments.push_back(nullAtt);
                continue;
            }

            auto *view = ca.view;

            // For 3D views, create a temporary native view targeting the specific depthSlice.
            // Vulkan dynamic rendering requires a 2D view; DX12 uses a TEXTURE3D RTV
            // with FirstWSlice set to the WebGPU depthSlice.
            vk::ImageView attachmentImageView{};
            if (!dx12Backend)
                attachmentImageView = pe::GetVulkanImageView(view->view);
            pe::ImageView *sliceView = nullptr;
            pe::ImageView *attachmentCoreView = nullptr;
            uint32_t barrierBaseLayer = view->baseArrayLayer;

            if (view->dimension == WGPUTextureViewDimension_3D &&
                ca.depthSlice != WGPU_DEPTH_SLICE_UNDEFINED)
            {
                if (dx12Backend)
                {
#if defined(PE_WIN32)
                    sliceView = CreateDx12ColorAttachmentSliceView(view, ca.depthSlice, i);
                    if (sliceView)
                    {
                        attachmentCoreView = sliceView;
                        rpe->ownedSliceViews.push_back(sliceView);
                    }
#endif
                }
                else
                {
                    vk::ImageViewCreateInfo sliceIvci{};
                    sliceIvci.image = pe::GetVulkanImage(view->texture->image);
                    sliceIvci.viewType = vk::ImageViewType::e2D;
                    sliceIvci.format = static_cast<vk::Format>(pwgpu::ToVkFormat(view->format));
                    sliceIvci.subresourceRange.aspectMask = vk::ImageAspectFlagBits::eColor;
                    sliceIvci.subresourceRange.baseMipLevel = view->baseMipLevel;
                    sliceIvci.subresourceRange.levelCount = 1;
                    sliceIvci.subresourceRange.baseArrayLayer = ca.depthSlice;
                    sliceIvci.subresourceRange.layerCount = 1;

                    try
                    {
                        sliceView = pe::VulkanImageViewImpl::Create(view->texture->image, sliceIvci, "wgpu_3d_slice");
                    }
                    catch (...)
                    {
                        PE_WARN("[WebGPU] beginRenderPass: failed to create 2D slice view for 3D attachment %zu", i);
                    }

                    if (sliceView)
                    {
                        attachmentImageView = pe::GetVulkanImageView(sliceView);
                        rpe->ownedSliceViews.push_back(sliceView);
                    }
                }
                // Core 3D images have arrayLayers=1; barriers stay at layer 0.
                if (!sliceView)
                    return makeInvalidPass(
                        "beginRenderPass: failed to create 3d depthSlice attachment view");
            }

            pe::ImageBarrierInfo barrier{};
            barrier.image = view->texture->image;
            barrier.stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT;
            barrier.accessMask = PE_ACCESS_COLOR_ATTACHMENT_WRITE | PE_ACCESS_COLOR_ATTACHMENT_READ;
            barrier.layout = PE_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            barrier.baseMipLevel = view->baseMipLevel;
            barrier.mipLevels = 1;
            barrier.baseArrayLayer = barrierBaseLayer;
            barrier.arrayLayers = 1;
            barriers.push_back(barrier);

            view->refCount.fetch_add(1, std::memory_order_relaxed);
            rpe->retainedViews.push_back(view);

            {
                std::string err;
                if (view->dimension == WGPUTextureViewDimension_3D)
                {
                    pwgpu::SubresourceKey key{};
                    key.texture = view->texture;
                    key.aspect = static_cast<uint32_t>(WGPUTextureAspect_All);
                    key.mip = view->baseMipLevel;
                    key.layer = ca.depthSlice;
                    if (!rpe->usageScope.AddSubresource(key, pwgpu::SubresourceUsageKind::Attachment, err))
                        rpe->usageScopeValid = false;
                }
                else
                {
                    if (!rpe->usageScope.AddView(view, pwgpu::SubresourceUsageKind::Attachment, err))
                        rpe->usageScopeValid = false;
                }
            }

            WGPURenderPassAttachmentInfo att{};
            att.textureView = view;
            att.attachmentView = attachmentCoreView;
            if (!dx12Backend)
                att.imageView = PeToBackendHandle(static_cast<VkImageView>(attachmentImageView));
            att.imageLayout = PE_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            att.loadOp = (ca.loadOp == WGPULoadOp_Clear) ? PE_LOAD_OP_CLEAR : PE_LOAD_OP_LOAD;
            att.storeOp = (ca.storeOp == WGPUStoreOp_Store)
                              ? WGPURenderPassAttachmentStoreOp::Store
                              : WGPURenderPassAttachmentStoreOp::DontCare;

            if (ca.loadOp == WGPULoadOp_Clear)
            {
                att.hasClearColor = true;
                att.clearColorFormat = view->format;
                att.clearColor = ca.clearValue;
            }

            if (ca.resolveTarget)
            {
                auto *rt = ca.resolveTarget;

                pe::ImageBarrierInfo resolveBarrier{};
                resolveBarrier.image = rt->texture->image;
                resolveBarrier.stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT;
                resolveBarrier.accessMask = PE_ACCESS_COLOR_ATTACHMENT_WRITE;
                resolveBarrier.layout = PE_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                resolveBarrier.baseMipLevel = rt->baseMipLevel;
                resolveBarrier.mipLevels = 1;
                resolveBarrier.baseArrayLayer = rt->baseArrayLayer;
                resolveBarrier.arrayLayers = rt->arrayLayerCount;
                barriers.push_back(resolveBarrier);

                rt->refCount.fetch_add(1, std::memory_order_relaxed);
                rpe->retainedViews.push_back(rt);

                // Vulkan averages every non-integer format; integer ones take sample 0.
                const pwgpu::ColorSampleType sampleType = pwgpu::GetColorFormatSampleType(view->format);
                att.resolveAverage = sampleType != pwgpu::ColorSampleType::Uint &&
                                     sampleType != pwgpu::ColorSampleType::Sint;
                att.resolveTextureView = rt;
                if (!dx12Backend)
                    att.resolveImageView =
                        PeToBackendHandle(static_cast<VkImageView>(pe::GetVulkanImageView(rt->view)));
                att.resolveImageLayout = PE_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            }

            colorAttachments.push_back(att);
        }

        WGPURenderPassAttachmentInfo depthAtt{};
        WGPURenderPassAttachmentInfo stencilAtt{};
        bool hasDepthAttachment = false;
        bool hasStencilAttachment = false;
        if (dsa)
        {
            auto *dsView = dsa->view;
            bool hasDepth = pwgpu::HasDepthAspect(dsView->format);
            bool hasStencil = pwgpu::HasStencilAspect(dsView->format);

            PeImageLayout dsBarrierLayout = (dsa->depthReadOnly && dsa->stencilReadOnly)
                                                ? PE_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                            : (dsa->depthReadOnly && hasStencil)
                                                ? PE_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
                                            : (dsa->stencilReadOnly && hasDepth)
                                                ? PE_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL
                                                : PE_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

            if (hasDepth && !hasStencil)
                dsBarrierLayout = dsa->depthReadOnly ? PE_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL
                                                     : PE_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            else if (hasStencil && !hasDepth)
                dsBarrierLayout = dsa->stencilReadOnly ? PE_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL
                                                       : PE_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;

            pe::ImageBarrierInfo dsBarrier{};
            dsBarrier.image = dsView->texture->image;
            dsBarrier.stageFlags = PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS;
            dsBarrier.accessMask = PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ;
            if (!dsa->depthReadOnly)
                dsBarrier.accessMask |= PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE;
            if (!dsa->stencilReadOnly)
                dsBarrier.accessMask |= PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE;
            dsBarrier.layout = dsBarrierLayout;
            dsBarrier.baseMipLevel = dsView->baseMipLevel;
            dsBarrier.mipLevels = 1;
            dsBarrier.baseArrayLayer = dsView->baseArrayLayer;
            dsBarrier.arrayLayers = dsView->arrayLayerCount;
            barriers.push_back(dsBarrier);

            dsView->refCount.fetch_add(1, std::memory_order_relaxed);
            rpe->retainedViews.push_back(dsView);

            {
                auto addAspect = [&](WGPUTextureAspect aspect, bool readOnly)
                {
                    pwgpu::SubresourceKey key{};
                    key.texture = dsView->texture;
                    key.aspect = static_cast<uint32_t>(aspect);
                    auto kind = readOnly ? pwgpu::SubresourceUsageKind::AttachmentReadOnly
                                         : pwgpu::SubresourceUsageKind::Attachment;
                    const uint32_t mipEnd = dsView->baseMipLevel + dsView->mipLevelCount;
                    const uint32_t layerEnd = dsView->baseArrayLayer + dsView->arrayLayerCount;
                    for (uint32_t m = dsView->baseMipLevel; m < mipEnd; ++m)
                    {
                        for (uint32_t l = dsView->baseArrayLayer; l < layerEnd; ++l)
                        {
                            key.mip = m;
                            key.layer = l;
                            std::string err;
                            if (!rpe->usageScope.AddSubresource(key, kind, err))
                                rpe->usageScopeValid = false;
                        }
                    }
                };
                if (hasDepth)
                    addAspect(WGPUTextureAspect_DepthOnly, dsa->depthReadOnly);
                if (hasStencil)
                    addAspect(WGPUTextureAspect_StencilOnly, dsa->stencilReadOnly);
            }

            if (hasDepth)
            {
                hasDepthAttachment = true;
                depthAtt.textureView = dsView;
                if (!dx12Backend)
                    depthAtt.imageView =
                        PeToBackendHandle(static_cast<VkImageView>(pe::GetVulkanImageView(dsView->view)));
                depthAtt.imageLayout = dsBarrierLayout;

                if (!dsa->depthReadOnly)
                {
                    depthAtt.loadOp = (dsa->depthLoadOp == WGPULoadOp_Clear) ? PE_LOAD_OP_CLEAR : PE_LOAD_OP_LOAD;
                    depthAtt.storeOp = (dsa->depthStoreOp == WGPUStoreOp_Store)
                                           ? WGPURenderPassAttachmentStoreOp::Store
                                           : WGPURenderPassAttachmentStoreOp::DontCare;
                }
                else
                {
                    depthAtt.loadOp = PE_LOAD_OP_LOAD;
                    depthAtt.storeOp = WGPURenderPassAttachmentStoreOp::None;
                }

                if (dsa->depthLoadOp == WGPULoadOp_Clear)
                {
                    depthAtt.hasClearDepth = true;
                    depthAtt.clearDepth = dsa->depthClearValue;
                }
            }

            if (hasStencil)
            {
                hasStencilAttachment = true;
                stencilAtt.textureView = dsView;
                if (!dx12Backend)
                    stencilAtt.imageView =
                        PeToBackendHandle(static_cast<VkImageView>(pe::GetVulkanImageView(dsView->view)));
                stencilAtt.imageLayout = dsBarrierLayout;

                if (!dsa->stencilReadOnly)
                {
                    stencilAtt.loadOp = (dsa->stencilLoadOp == WGPULoadOp_Clear) ? PE_LOAD_OP_CLEAR : PE_LOAD_OP_LOAD;
                    stencilAtt.storeOp = (dsa->stencilStoreOp == WGPUStoreOp_Store)
                                             ? WGPURenderPassAttachmentStoreOp::Store
                                             : WGPURenderPassAttachmentStoreOp::DontCare;
                }
                else
                {
                    stencilAtt.loadOp = PE_LOAD_OP_LOAD;
                    stencilAtt.storeOp = WGPURenderPassAttachmentStoreOp::None;
                }

                if (dsa->stencilLoadOp == WGPULoadOp_Clear)
                {
                    stencilAtt.hasClearStencil = true;
                    stencilAtt.clearStencil = dsa->stencilClearValue;
                }
            }
        }

        // §23.x lazy initialization: any attachment with loadOp=Load whose subresource
        // is currently uninitialized must be cleared before the pass reads it. Convert
        // those slots from Load to Clear(0) — clear color stays whatever color we set,
        // because the barrier transitions are unchanged and the pass overwrites anyway.
        // Per-attachment, also mark post-pass state at JS-call time: storeOp=Store marks
        // initialized; storeOp=Discard marks uninitialized; readOnly DS marks initialized.
        for (size_t i = 0; i < colorCount; i++)
        {
            auto &ca = descriptor->colorAttachments[i];
            if (!ca.view || !ca.view->texture || !ca.view->texture->image)
                continue;
            auto *view = ca.view;
            // A 3D subresource is the whole mip level (one tracking entry at layer 0),
            // matching createTexture's MarkRangeUninitialized keying.
            const bool is3D = view->dimension == WGPUTextureViewDimension_3D;
            uint32_t baseLayer = is3D ? 0u : view->baseArrayLayer;
            uint32_t layerCount = is3D ? 1u : view->arrayLayerCount;
            std::vector<uint8_t> aspects = {pwgpu::kAspectColor};

            const bool uninitialized =
                pwgpu::RangeHasAnyUninitialized(view->texture, view->baseMipLevel, 1,
                                                baseLayer, layerCount, aspects);
            if (is3D && uninitialized)
            {
                // Rendering touches one depth slice; the other slices of the mip must
                // still read zero, so clear the whole mip before the pass opens.
                pwgpu::LazyInitViewRangeOnEncoder(enc->cmd, view->texture, view->baseMipLevel, 1,
                                                  0, 1, aspects);
            }
            // Pre-pass: convert loadOp=Load to Clear(0) when subresource is uninitialized
            // so the discard-then-load test pattern reads zero per spec.
            else if (ca.loadOp == WGPULoadOp_Load && uninitialized)
            {
                colorAttachments[i].loadOp = PE_LOAD_OP_CLEAR;
                colorAttachments[i].hasClearColor = true;
                colorAttachments[i].clearColorFormat = view->format;
                colorAttachments[i].clearColor = WGPUColor{0.0, 0.0, 0.0, 0.0};
            }

            // Post-pass: storeOp=Store leaves the subresource initialized (rendering
            // wrote it). storeOp=Discard semantically marks it uninitialized so the
            // next read (sample/copy/load) lazy-clears to zero.
            if (ca.storeOp == WGPUStoreOp_Store)
                pwgpu::MarkRangeInitialized(view->texture, view->baseMipLevel, 1,
                                            baseLayer, layerCount, aspects);
            else if (ca.storeOp == WGPUStoreOp_Discard)
                pwgpu::MarkRangeUninitialized(view->texture, view->baseMipLevel, 1,
                                              baseLayer, layerCount, aspects);

            // The resolve writes the whole target subresource whatever the storeOp,
            // so a later read must not lazy-clear it.
            if (ca.resolveTarget && ca.resolveTarget->texture)
            {
                auto *rt = ca.resolveTarget;
                pwgpu::MarkRangeInitialized(rt->texture, rt->baseMipLevel, 1,
                                            rt->baseArrayLayer, rt->arrayLayerCount, aspects);
            }
        }

        if (dsa && dsa->view && dsa->view->texture && dsa->view->texture->image)
        {
            auto *dsView = dsa->view;
            const bool hasDepth = pwgpu::HasDepthAspect(dsView->format);
            const bool hasStencil = pwgpu::HasStencilAspect(dsView->format);
            std::vector<uint8_t> dAspect = {pwgpu::kAspectDepth};
            std::vector<uint8_t> sAspect = {pwgpu::kAspectStencil};
            uint32_t bL = dsView->baseArrayLayer;
            uint32_t lC = dsView->arrayLayerCount;
            uint32_t bM = dsView->baseMipLevel;
            uint32_t mC = dsView->mipLevelCount;

            // A read-only aspect keeps loadOp=Load, so an uninitialized one is zeroed on
            // the encoder before the pass instead of through a Clear load op.
            if (hasDepth && dsa->depthReadOnly)
                pwgpu::LazyInitViewRangeOnEncoder(enc->cmd, dsView->texture, bM, mC, bL, lC, dAspect);
            if (hasStencil && dsa->stencilReadOnly)
                pwgpu::LazyInitViewRangeOnEncoder(enc->cmd, dsView->texture, bM, mC, bL, lC, sAspect);

            if (hasDepth)
            {
                if (!dsa->depthReadOnly && dsa->depthLoadOp == WGPULoadOp_Load &&
                    pwgpu::RangeHasAnyUninitialized(dsView->texture, bM, mC, bL, lC, dAspect))
                {
                    depthAtt.loadOp = PE_LOAD_OP_CLEAR;
                    depthAtt.hasClearDepth = true;
                    depthAtt.clearDepth = 0.0f;
                }
                if (dsa->depthReadOnly ||
                    (dsa->depthStoreOp == WGPUStoreOp_Store && dsa->depthLoadOp != WGPULoadOp_Undefined))
                    pwgpu::MarkRangeInitialized(dsView->texture, bM, mC, bL, lC, dAspect);
                else if (dsa->depthStoreOp == WGPUStoreOp_Discard)
                    pwgpu::MarkRangeUninitialized(dsView->texture, bM, mC, bL, lC, dAspect);
            }
            if (hasStencil)
            {
                if (!dsa->stencilReadOnly && dsa->stencilLoadOp == WGPULoadOp_Load &&
                    pwgpu::RangeHasAnyUninitialized(dsView->texture, bM, mC, bL, lC, sAspect))
                {
                    stencilAtt.loadOp = PE_LOAD_OP_CLEAR;
                    stencilAtt.hasClearStencil = true;
                    stencilAtt.clearStencil = 0u;
                }
                if (dsa->stencilReadOnly ||
                    (dsa->stencilStoreOp == WGPUStoreOp_Store && dsa->stencilLoadOp != WGPULoadOp_Undefined))
                    pwgpu::MarkRangeInitialized(dsView->texture, bM, mC, bL, lC, sAspect);
                else if (dsa->stencilStoreOp == WGPUStoreOp_Discard)
                    pwgpu::MarkRangeUninitialized(dsView->texture, bM, mC, bL, lC, sAspect);
            }
        }

        // Attachment barriers are deferred: they fire together with bind-group
        // barriers just before beginRendering, so the whole pass's layout
        // transitions collapse into one vkCmdPipelineBarrier2 call.
        rpe->deferredAttachmentBarriers = std::move(barriers);

        // Dynamic state persists across native pass boundaries; WebGPU §14 resets at pass start.
        // These commands are valid outside dynamic-rendering scope, so set defaults now — user
        // set* commands issued before the first draw will then override correctly.
        enc->cmd->SetViewport(0.0f, 0.0f, static_cast<float>(attachW),
                              static_cast<float>(attachH));
        enc->cmd->SetScissor(0, 0, attachW, attachH);

        const float zeroBlend[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        enc->cmd->SetBlendConstants(zeroBlend);
        enc->cmd->SetStencilReference(0);

        // Defer beginRendering so bind-group barriers can be emitted outside
        // the Vulkan dynamic-rendering scope on first draw-scope command.
        rpe->deferredColorAttachments = std::move(colorAttachments);
        rpe->deferredDepthAtt = depthAtt;
        rpe->deferredStencilAtt = stencilAtt;
        rpe->deferredHasDepth = hasDepthAttachment;
        rpe->deferredHasStencil = hasStencilAttachment;
        rpe->deferredRenderWidth = attachW;
        rpe->deferredRenderHeight = attachH;

        enc->hasOpenPass = true;
        return rpe;
    }

    WGPUComputePassEncoder wgpuCommandEncoderBeginComputePass(WGPUCommandEncoder enc,
                                                              WGPUComputePassDescriptor const *descriptor)
    {
        if (!enc)
            return nullptr;
        if (enc->finished)
        {
            pwgpu::FireSyncValidation(enc->device, "beginComputePass: encoder is already finished");
            auto *cpe = new WGPUComputePassEncoderImpl();
            cpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            cpe->device = enc->device;
            cpe->invalid = true;
            cpe->wasOpened = false;
            return cpe;
        }
        if (enc->hasOpenPass)
        {
            ReportEncoderValidation(enc, "beginComputePass: a pass is already open on this encoder");
            enc->invalid = true;
            auto *cpe = new WGPUComputePassEncoderImpl();
            cpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            cpe->device = enc->device;
            cpe->invalid = true;
            cpe->wasOpened = false;
            return cpe;
        }
        if (!enc->cmd)
        {
            enc->invalid = true;
            auto *cpe = new WGPUComputePassEncoderImpl();
            cpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            cpe->device = enc->device;
            cpe->invalid = true;
            enc->hasOpenPass = true;
            return cpe;
        }
        auto makeInvalidComputePass = [&](const char *msg) -> WGPUComputePassEncoder
        {
            ReportEncoderValidation(enc, msg);
            enc->invalid = true;
            auto *cpe = new WGPUComputePassEncoderImpl();
            cpe->parent = enc;
            wgpuCommandEncoderAddRef(enc);
            cpe->device = enc->device;
            cpe->invalid = true;
            enc->hasOpenPass = true;
            return cpe;
        };

        if (descriptor && descriptor->timestampWrites)
        {
            auto *tw = descriptor->timestampWrites;
            std::string tsErr = ValidatePassTimestampWrites(enc->device,
                                                            tw->querySet,
                                                            tw->beginningOfPassWriteIndex,
                                                            tw->endOfPassWriteIndex,
                                                            PassBeginKind::Compute);
            if (!tsErr.empty())
                return makeInvalidComputePass(tsErr.c_str());
        }

        auto *cpe = new WGPUComputePassEncoderImpl();
        cpe->cmd = enc->cmd;
        cpe->parent = enc;
        wgpuCommandEncoderAddRef(enc);
        cpe->device = enc->device;
        if (descriptor)
        {
            if (descriptor->label.data)
                cpe->label = pwgpu::ToString(descriptor->label);

            if (descriptor->timestampWrites)
            {
                auto *tw = descriptor->timestampWrites;
                cpe->timestampQuerySet = tw->querySet;
                wgpuQuerySetAddRef(tw->querySet);

                // Per VUID-vkCmdWriteTimestamp2-None-03864: each slot must be
                // unavailable before write. Reset reused slots here.
                if (tw->beginningOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED &&
                    tw->beginningOfPassWriteIndex < tw->querySet->count &&
                    tw->querySet->backendQueryPool != 0)
                {
                    if (pwgpu::ResetWebGPUQuerySet(enc->cmd, tw->querySet,
                                                   tw->beginningOfPassWriteIndex, 1))
                        enc->RecordQueryReset(tw->querySet, tw->beginningOfPassWriteIndex, 1);
                }
                if (tw->endOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED &&
                    tw->endOfPassWriteIndex < tw->querySet->count &&
                    tw->querySet->backendQueryPool != 0)
                {
                    if (pwgpu::ResetWebGPUQuerySet(enc->cmd, tw->querySet,
                                                   tw->endOfPassWriteIndex, 1))
                        enc->RecordQueryReset(tw->querySet, tw->endOfPassWriteIndex, 1);
                }

                if (tw->beginningOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED &&
                    tw->beginningOfPassWriteIndex < tw->querySet->count)
                {
                    cpe->beginTimestampIndex = tw->beginningOfPassWriteIndex;
                    if (pwgpu::WriteWebGPUTimestamp(enc->cmd, tw->querySet,
                                                    tw->beginningOfPassWriteIndex))
                        enc->RecordQueryWrite(tw->querySet, tw->beginningOfPassWriteIndex);
                }
                if (tw->endOfPassWriteIndex != WGPU_QUERY_SET_INDEX_UNDEFINED &&
                    tw->endOfPassWriteIndex < tw->querySet->count)
                    cpe->endTimestampIndex = tw->endOfPassWriteIndex;
            }
        }
        enc->hasOpenPass = true;
        return cpe;
    }

    WGPUCommandBuffer wgpuCommandEncoderFinish(WGPUCommandEncoder enc, WGPUCommandBufferDescriptor const *descriptor)
    {
        if (!enc)
            return nullptr;
        if (enc->finished)
        {
            if (enc->device)
                enc->device->reportError(WGPUErrorType_Validation,
                                         pwgpu::ToStringView("CommandEncoder.finish(): encoder is already finished"));
            return nullptr;
        }
        if (enc->hasOpenPass)
        {
            if (enc->deferredErrorMessage.empty())
                enc->deferredErrorMessage = "CommandEncoder.finish(): a pass is still open";
            enc->invalid = true;
        }
        if (enc->debugGroupDepth != 0)
        {
            if (enc->deferredErrorMessage.empty())
                enc->deferredErrorMessage = "CommandEncoder.finish(): debug group stack is not empty";
            enc->invalid = true;
        }
        enc->finished = true;

        if (enc->cmd)
        {
            enc->cmd->End();

            WGPUCommandSegment finalSeg{};
            finalSeg.kind = WGPUCommandSegment::Kind::CommandBuffer;
            finalSeg.cmd = enc->cmd;
            finalSeg.queryOps = std::move(enc->activeQueryOps);
            enc->activeQueryOps.clear();
            enc->segments.push_back(std::move(finalSeg));
            enc->cmd = nullptr;
        }

        auto *cb = new WGPUCommandBufferImpl();
        cb->device = enc->device;
        cb->segments = std::move(enc->segments);
        enc->segments.clear();
        cb->invalid = enc->invalid;
        cb->deferredResourceError = enc->deferredResourceError;

        cb->retained.MergeFrom(enc->retained);

        if (descriptor && descriptor->label.data)
            cb->label = pwgpu::ToString(descriptor->label);

        if (enc->invalid && enc->device)
        {
            const std::string &msg = enc->deferredErrorMessage.empty()
                                         ? std::string("CommandEncoder.finish(): encoder is invalid")
                                         : enc->deferredErrorMessage;
            enc->device->reportError(enc->deferredErrorType, pwgpu::ToStringView(msg.c_str()));
        }
        return cb;
    }

    void wgpuCommandEncoderCopyBufferToBuffer(WGPUCommandEncoder enc,
                                              WGPUBuffer src, uint64_t srcOffset,
                                              WGPUBuffer dst, uint64_t dstOffset,
                                              uint64_t size)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderCopyBufferToBuffer"))
            return;

        auto fail = [&](const char *msg)
        {
            std::string full = std::string("copyBufferToBuffer: ") + msg;
            ReportEncoderValidation(enc, full.c_str());
            enc->invalid = true;
        };
        auto deferToSubmit = [&]()
        { enc->deferredResourceError = true; };

        if (!src || !dst)
        {
            fail("src or dst buffer is null");
            return;
        }
        if (src->invalid || dst->invalid)
        {
            fail("src or dst buffer is invalid");
            return;
        }
        if (src->internalState == BufferInternalState::Destroyed ||
            dst->internalState == BufferInternalState::Destroyed)
        {
            // Destroyed resources defer to queue.submit() per W3C §3.3.
            deferToSubmit();
            return;
        }
        if (src->device != enc->device || dst->device != enc->device)
        {
            fail("src/dst buffer belongs to a different device");
            return;
        }
        if (src == dst)
        {
            fail("src and dst must be different buffers");
            return;
        }
        if (!(src->usage & WGPUBufferUsage_CopySrc))
        {
            fail("src usage must include COPY_SRC");
            return;
        }
        if (!(dst->usage & WGPUBufferUsage_CopyDst))
        {
            fail("dst usage must include COPY_DST");
            return;
        }
        if (srcOffset > src->size || dstOffset > dst->size)
        {
            fail("offset exceeds buffer size");
            return;
        }

        uint64_t copySize = size;
        if (copySize == WGPU_WHOLE_SIZE)
            copySize = src->size - srcOffset;

        if (srcOffset % 4 != 0 || dstOffset % 4 != 0 || copySize % 4 != 0)
        {
            fail("offsets and size must be multiples of 4");
            return;
        }
        if (copySize > src->size - srcOffset ||
            copySize > dst->size - dstOffset)
        {
            fail("copy range out of bounds");
            return;
        }
        if (!src->peBuffer || !dst->peBuffer)
        {
            enc->retained.UseBuffer(src);
            enc->retained.UseBuffer(dst);
            return;
        }

        pe::MemoryBarrierInfo mb{};
        mb.srcStageMask = PE_STAGE_ALL_COMMANDS;
        mb.srcAccessMask = PE_ACCESS_MEMORY_WRITE;
        mb.dstStageMask = PE_STAGE_TRANSFER;
        mb.dstAccessMask = PE_ACCESS_TRANSFER_READ | PE_ACCESS_TRANSFER_WRITE;
        enc->cmd->MemoryBarrier(mb);

        enc->cmd->CopyBuffer(src->peBuffer, dst->peBuffer, static_cast<size_t>(copySize),
                             static_cast<size_t>(srcOffset), static_cast<size_t>(dstOffset));

        // Record the transfer accesses so the next barrier against these buffers
        // sources from {Copy, TransferRead/Write}. Without this, a subsequent
        // render/compute pass read inherits stale src state and skips the RAW
        // barrier that flushes this copy's write.
        {
            pe::BufferTrackInfo &srcTrack = src->peBuffer->GetTrackInfo();
            srcTrack.stageMask = PE_STAGE_COPY;
            srcTrack.accessMask = PE_ACCESS_TRANSFER_READ;
            pe::BufferTrackInfo &dstTrack = dst->peBuffer->GetTrackInfo();
            dstTrack.stageMask = PE_STAGE_COPY;
            dstTrack.accessMask = PE_ACCESS_TRANSFER_WRITE;
        }

        enc->retained.UseBuffer(src);
        enc->retained.UseBuffer(dst);
    }

    void wgpuCommandEncoderClearBuffer(WGPUCommandEncoder enc,
                                       WGPUBuffer buffer,
                                       uint64_t offset,
                                       uint64_t size)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderClearBuffer"))
            return;
        auto fail = [&](const char *msg)
        {
            std::string full = std::string("clearBuffer: ") + msg;
            ReportEncoderValidation(enc, full.c_str());
            enc->invalid = true;
        };
        auto deferToSubmit = [&]()
        { enc->deferredResourceError = true; };
        if (!buffer)
        {
            fail("buffer is null");
            return;
        }
        if (buffer->invalid)
        {
            fail("buffer is invalid");
            return;
        }
        if (buffer->internalState == BufferInternalState::Destroyed)
        {
            // Destroyed resources defer to queue.submit() per W3C §3.3.
            deferToSubmit();
            return;
        }
        if (buffer->device != enc->device)
        {
            fail("buffer belongs to a different device");
            return;
        }
        if (!(buffer->usage & WGPUBufferUsage_CopyDst))
        {
            fail("buffer usage must include COPY_DST");
            return;
        }

        if (offset % 4 != 0)
        {
            fail("offset must be a multiple of 4");
            return;
        }

        uint64_t clearSize = size;
        if (clearSize == WGPU_WHOLE_SIZE)
        {
            if (offset > buffer->size)
            {
                fail("offset exceeds buffer size");
                return;
            }
            clearSize = buffer->size - offset;
        }

        if (clearSize % 4 != 0)
        {
            fail("size must be a multiple of 4");
            return;
        }
        if (clearSize > buffer->size || offset > buffer->size - clearSize)
        {
            fail("range out of bounds");
            return;
        }

        if (buffer->internalState == BufferInternalState::Destroyed || !buffer->peBuffer)
        {
            enc->retained.UseBuffer(buffer);
            return;
        }

        if (clearSize == 0)
        {
            enc->retained.UseBuffer(buffer);
            return;
        }

        enc->cmd->FillBuffer(buffer->peBuffer, static_cast<size_t>(offset),
                             static_cast<size_t>(clearSize), 0);
        enc->retained.UseBuffer(buffer);
    }

    void wgpuCommandEncoderCopyBufferToTexture(WGPUCommandEncoder enc,
                                               WGPUTexelCopyBufferInfo const *src,
                                               WGPUTexelCopyTextureInfo const *dst,
                                               WGPUExtent3D const *copySize)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderCopyBufferToTexture"))
            return;
        auto fail = [&](const char *msg)
        {
            std::string full = std::string("copyBufferToTexture: ") + msg;
            ReportEncoderValidation(enc, full.c_str());
            enc->invalid = true;
        };
        auto deferToSubmit = [&]()
        { enc->deferredResourceError = true; };
        if (!src || !src->buffer || !copySize || !dst || !dst->texture)
        {
            fail("null descriptor or missing src/dst");
            return;
        }
        if (src->buffer->invalid)
        {
            fail("src buffer is invalid");
            return;
        }
        if (dst->texture->invalid)
        {
            fail("dst texture is invalid");
            return;
        }
        if (src->buffer->internalState == BufferInternalState::Destroyed)
        {
            // Destroyed resources defer to queue.submit() per W3C §3.3.
            deferToSubmit();
            return;
        }
        if (dst->texture->destroyed)
        {
            // Destroyed resources defer to queue.submit() per W3C §3.3.
            deferToSubmit();
            return;
        }
        if (src->buffer->device != enc->device || dst->texture->device != enc->device)
        {
            fail("src/dst belongs to a different device");
            return;
        }
        if (!dst->texture->image || !src->buffer->peBuffer)
        {
            enc->retained.UseBuffer(src->buffer);
            enc->retained.UseTexture(dst->texture);
            return;
        }
        if (!(src->buffer->usage & WGPUBufferUsage_CopySrc))
        {
            fail("src buffer usage must include COPY_SRC");
            return;
        }
        if (!(dst->texture->usage & WGPUTextureUsage_CopyDst))
        {
            fail("dst texture usage must include COPY_DST");
            return;
        }

        {
            uint32_t bpr = src->layout.bytesPerRow;
            uint32_t bw, bh;
            pwgpu::GetTexelBlockSize(dst->texture->format, bw, bh);
            uint32_t heightInBlocks = (copySize->height + bh - 1) / bh;
            uint32_t d = copySize->depthOrArrayLayers;
            bool bprRequired = (heightInBlocks > 1) || (d > 1);
            if (bpr == WGPU_COPY_STRIDE_UNDEFINED)
            {
                if (bprRequired)
                {
                    fail("bytesPerRow is required but not provided");
                    return;
                }
            }
            else if (bpr % 256 != 0)
            {
                fail("bytesPerRow must be a multiple of 256");
                return;
            }
        }
        if (!ValidateCopyOffsetAlignment(src->layout.offset, dst->texture->format, dst->aspect))
        {
            fail("layout.offset alignment is invalid for the texture format");
            return;
        }
        if (!ValidateDSCopyAspect(enc, dst->texture->format, dst->aspect, false,
                                  "wgpuCommandEncoderCopyBufferToTexture", "destination"))
        {
            fail("dst aspect is not valid for depth/stencil copy");
            return;
        }
        if (dst->texture->sampleCount > 1)
        {
            fail("dst texture must be single-sampled");
            return;
        }
        if (!ValidateDSFullMipForCopy(enc, dst->texture, dst->mipLevel, dst->origin, *copySize,
                                      "wgpuCommandEncoderCopyBufferToTexture", "destination"))
        {
            fail("dst DS copy must span the entire mip");
            return;
        }
        if (!ValidateTextureCopyRange(dst->texture, dst->mipLevel, dst->origin, *copySize))
        {
            fail("dst copy range out of bounds");
            return;
        }

        WGPUTextureAspect aspect = dst->aspect;
        vk::ImageAspectFlags vkAspect = AspectForCopy(aspect, dst->texture->format);

        uint32_t blockW, blockH;
        pwgpu::GetTexelBlockSize(dst->texture->format, blockW, blockH);
        uint32_t footprint = pwgpu::TexelBlockCopyFootprint(dst->texture->format, aspect);

        if (!ValidateBufferCopyLayout(src->buffer->size, src->layout.offset,
                                      src->layout.bytesPerRow, src->layout.rowsPerImage,
                                      *copySize, footprint, blockW, blockH))
        {
            fail("src buffer layout out of bounds");
            return;
        }

        if (copySize->width == 0 || copySize->height == 0 || copySize->depthOrArrayLayers == 0)
        {
            enc->retained.UseBuffer(src->buffer);
            enc->retained.UseTexture(dst->texture);
            return;
        }

        vk::BufferImageCopy2 region{};
        region.bufferOffset = src->layout.offset;
        region.bufferRowLength = (footprint > 0 && src->layout.bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED)
                                     ? (src->layout.bytesPerRow / footprint) * blockW
                                     : 0;
        region.bufferImageHeight = (src->layout.rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED)
                                       ? src->layout.rowsPerImage * blockH
                                       : 0;
        region.imageSubresource.aspectMask = vkAspect;
        region.imageSubresource.mipLevel = dst->mipLevel;
        region.imageSubresource.baseArrayLayer = (dst->texture->dimension == WGPUTextureDimension_3D) ? 0 : dst->origin.z;
        region.imageSubresource.layerCount = (dst->texture->dimension == WGPUTextureDimension_3D) ? 1 : copySize->depthOrArrayLayers;
        // Clamp to logical mip bounds for unaligned/small compressed mips where physical
        // copySize exceeds logical mip extent (VUID-VkCopyBufferToImageInfo2-imageOffset-00200).
        const WGPUExtent3D dstMip = MipExtent(dst->texture, dst->mipLevel);
        const uint32_t copyExtentW = std::min(copySize->width, dstMip.width - dst->origin.x);
        const uint32_t copyExtentH = std::min(copySize->height, dstMip.height - dst->origin.y);
        region.imageOffset = vk::Offset3D{static_cast<int32_t>(dst->origin.x), static_cast<int32_t>(dst->origin.y),
                                          (dst->texture->dimension == WGPUTextureDimension_3D) ? static_cast<int32_t>(dst->origin.z) : 0};
        region.imageExtent = vk::Extent3D{copyExtentW, copyExtentH,
                                          (dst->texture->dimension == WGPUTextureDimension_3D) ? copySize->depthOrArrayLayers : 1};

        // §23.x lazy initialization: partial writes to an uninitialized subresource must
        // first zero-clear it so unwritten texels read as zero. Full-coverage writes
        // skip the clear because the copy itself overwrites everything.
        const bool dstFullCoverage = CopyWritesWholeLayers(dst->texture, dst->mipLevel, dst->origin, *copySize);
        auto dstAspects = pwgpu::AspectsForView(dst->texture->format, dst->aspect);
        const uint32_t dstBaseLayer = (dst->texture->dimension == WGPUTextureDimension_3D) ? 0u : dst->origin.z;
        const uint32_t dstLayerCount = (dst->texture->dimension == WGPUTextureDimension_3D) ? 1u : copySize->depthOrArrayLayers;
        if (!dstFullCoverage &&
            pwgpu::RangeHasAnyUninitialized(dst->texture, dst->mipLevel, 1, dstBaseLayer, dstLayerCount, dstAspects))
        {
            pwgpu::LazyInitViewRangeOnEncoder(enc->cmd, dst->texture, dst->mipLevel, 1,
                                              dstBaseLayer, dstLayerCount, dstAspects);
        }

        const bool dx12Backend =
            enc->device && enc->device->rhi
                ? enc->device->rhi->GetApi() == PE_GRAPHICS_API_DX12
                : pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12;
        if (dx12Backend)
        {
#if defined(PE_WIN32)
            if (!RecordDx12CopyBufferToTexture(enc, src, dst, copySize, blockW, blockH, footprint))
            {
                fail("DX12 copyBufferToTexture failed for this texture format/aspect");
                return;
            }
#else
            fail("DX12 backend is unavailable on this platform");
            return;
#endif
        }
        else
        {
            pe::MemoryBarrierInfo mb{};
            mb.srcStageMask = PE_STAGE_ALL_COMMANDS;
            mb.srcAccessMask = PE_ACCESS_MEMORY_WRITE;
            mb.dstStageMask = PE_STAGE_TRANSFER;
            mb.dstAccessMask = PE_ACCESS_TRANSFER_READ | PE_ACCESS_TRANSFER_WRITE;
            enc->cmd->MemoryBarrier(mb);

            pe::ImageBarrierInfo barrier{};
            barrier.image = dst->texture->image;
            barrier.stageFlags = PE_STAGE_TRANSFER;
            barrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
            barrier.layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.baseMipLevel = dst->mipLevel;
            barrier.mipLevels = 1;
            barrier.baseArrayLayer = region.imageSubresource.baseArrayLayer;
            barrier.arrayLayers = region.imageSubresource.layerCount;
            enc->cmd->ImageBarrier(barrier);

            vk::CopyBufferToImageInfo2 copyInfo{};
            copyInfo.srcBuffer = pe::GetVulkanBuffer(src->buffer->peBuffer);
            copyInfo.dstImage = pe::GetVulkanImage(dst->texture->image);
            copyInfo.dstImageLayout = vk::ImageLayout::eTransferDstOptimal;

            // Depth and stencil blocks are one texel, so a layer is rows of bufferRowLength texels.
            const uint64_t rowTexels = region.bufferRowLength ? region.bufferRowLength : copySize->width;
            const uint64_t layerRows = region.bufferImageHeight ? region.bufferImageHeight : copySize->height;
            const std::vector<vk::BufferImageCopy2> regions =
                pwgpu::SplitDepthStencilLayers(region, rowTexels * footprint * layerRows);
            copyInfo.regionCount = static_cast<uint32_t>(regions.size());
            copyInfo.pRegions = regions.data();

            pwgpu::FlushPendingBarriers(enc->cmd);
            pe::GetVulkanCommandBuffer(enc->cmd).copyBufferToImage2(copyInfo);
        }

        // §23.x: post-copy the touched (mip, [baseLayer..baseLayer+layerCount)) range is
        // fully initialized — full-coverage writes overwrite it; partial writes follow a
        // lazy-clear that zeroed the rest.
        pwgpu::MarkRangeInitialized(dst->texture, dst->mipLevel, 1,
                                    dstBaseLayer, dstLayerCount, dstAspects);

        if (src->buffer)
            enc->retained.UseBuffer(src->buffer);
        if (dst->texture)
            enc->retained.UseTexture(dst->texture);
    }

    void wgpuCommandEncoderCopyTextureToBuffer(WGPUCommandEncoder enc,
                                               WGPUTexelCopyTextureInfo const *src,
                                               WGPUTexelCopyBufferInfo const *dst,
                                               WGPUExtent3D const *copySize)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderCopyTextureToBuffer"))
            return;
        auto fail = [&](const char *msg)
        {
            std::string full = std::string("copyTextureToBuffer: ") + msg;
            ReportEncoderValidation(enc, full.c_str());
            enc->invalid = true;
        };
        auto deferToSubmit = [&]()
        { enc->deferredResourceError = true; };
        if (!src || !src->texture || !copySize || !dst || !dst->buffer)
        {
            fail("null descriptor or missing src/dst");
            return;
        }
        if (src->texture->invalid)
        {
            fail("src texture is invalid");
            return;
        }
        if (dst->buffer->invalid)
        {
            fail("dst buffer is invalid");
            return;
        }
        if (src->texture->destroyed)
        {
            // Destroyed resources defer to queue.submit() per W3C §3.3.
            deferToSubmit();
            return;
        }
        if (dst->buffer->internalState == BufferInternalState::Destroyed)
        {
            // Destroyed resources defer to queue.submit() per W3C §3.3.
            deferToSubmit();
            return;
        }
        if (src->texture->device != enc->device || dst->buffer->device != enc->device)
        {
            fail("src/dst belongs to a different device");
            return;
        }
        if (!src->texture->image || !dst->buffer->peBuffer)
        {
            enc->retained.UseBuffer(dst->buffer);
            enc->retained.UseTexture(src->texture);
            return;
        }
        if (!(src->texture->usage & WGPUTextureUsage_CopySrc))
        {
            fail("src texture usage must include COPY_SRC");
            return;
        }
        if (!(dst->buffer->usage & WGPUBufferUsage_CopyDst))
        {
            fail("dst buffer usage must include COPY_DST");
            return;
        }

        {
            uint32_t bpr = dst->layout.bytesPerRow;
            uint32_t bw, bh;
            pwgpu::GetTexelBlockSize(src->texture->format, bw, bh);
            uint32_t heightInBlocks = (copySize->height + bh - 1) / bh;
            uint32_t d = copySize->depthOrArrayLayers;
            bool bprRequired = (heightInBlocks > 1) || (d > 1);
            if (bpr == WGPU_COPY_STRIDE_UNDEFINED)
            {
                if (bprRequired)
                {
                    fail("bytesPerRow is required but not provided");
                    return;
                }
            }
            else if (bpr % 256 != 0)
            {
                fail("bytesPerRow must be a multiple of 256");
                return;
            }
        }
        if (!ValidateCopyOffsetAlignment(dst->layout.offset, src->texture->format, src->aspect))
        {
            fail("layout.offset alignment is invalid for the texture format");
            return;
        }
        if (!ValidateDSCopyAspect(enc, src->texture->format, src->aspect, true,
                                  "wgpuCommandEncoderCopyTextureToBuffer", "source"))
        {
            fail("src aspect is not valid for depth/stencil copy");
            return;
        }
        if (src->texture->sampleCount > 1)
        {
            fail("src texture must be single-sampled");
            return;
        }

        if (!ValidateDSFullMipForCopy(enc, src->texture, src->mipLevel, src->origin, *copySize,
                                      "wgpuCommandEncoderCopyTextureToBuffer", "source"))
        {
            fail("src DS copy must span the entire mip");
            return;
        }
        if (!ValidateTextureCopyRange(src->texture, src->mipLevel, src->origin, *copySize))
        {
            fail("src copy range out of bounds");
            return;
        }

        vk::ImageAspectFlags vkAspect = AspectForCopy(src->aspect, src->texture->format);

        uint32_t blockW, blockH;
        pwgpu::GetTexelBlockSize(src->texture->format, blockW, blockH);
        uint32_t footprint = pwgpu::TexelBlockCopyFootprint(src->texture->format, src->aspect);

        if (!ValidateBufferCopyLayout(dst->buffer->size, dst->layout.offset,
                                      dst->layout.bytesPerRow, dst->layout.rowsPerImage,
                                      *copySize, footprint, blockW, blockH))
        {
            fail("dst buffer layout out of bounds");
            return;
        }

        if (copySize->width == 0 || copySize->height == 0 || copySize->depthOrArrayLayers == 0)
        {
            enc->retained.UseBuffer(dst->buffer);
            enc->retained.UseTexture(src->texture);
            return;
        }

        // §23.x: lazy-init any uninitialized source subresources before reading via copy.
        {
            uint32_t srcBaseLayer =
                (src->texture->dimension == WGPUTextureDimension_3D) ? 0u : src->origin.z;
            uint32_t srcLayerCount =
                (src->texture->dimension == WGPUTextureDimension_3D) ? 1u : copySize->depthOrArrayLayers;
            auto srcAspects = pwgpu::AspectsForView(src->texture->format, src->aspect);
            pwgpu::LazyInitViewRangeOnEncoder(enc->cmd, src->texture, src->mipLevel, 1,
                                              srcBaseLayer, srcLayerCount, srcAspects);
        }

        vk::BufferImageCopy2 region{};
        region.bufferOffset = dst->layout.offset;
        region.bufferRowLength = (footprint > 0 && dst->layout.bytesPerRow != WGPU_COPY_STRIDE_UNDEFINED)
                                     ? (dst->layout.bytesPerRow / footprint) * blockW
                                     : 0;
        region.bufferImageHeight = (dst->layout.rowsPerImage != WGPU_COPY_STRIDE_UNDEFINED)
                                       ? dst->layout.rowsPerImage * blockH
                                       : 0;
        region.imageSubresource.aspectMask = vkAspect;
        region.imageSubresource.mipLevel = src->mipLevel;
        region.imageSubresource.baseArrayLayer = (src->texture->dimension == WGPUTextureDimension_3D) ? 0 : src->origin.z;
        region.imageSubresource.layerCount = (src->texture->dimension == WGPUTextureDimension_3D) ? 1 : copySize->depthOrArrayLayers;
        // Clamp to logical mip bounds for unaligned/small compressed mips where physical
        // copySize exceeds logical mip extent (VUID-VkCopyImageToBufferInfo2-imageOffset-00197).
        const WGPUExtent3D srcMip = MipExtent(src->texture, src->mipLevel);
        const uint32_t copyExtentW = std::min(copySize->width, srcMip.width - src->origin.x);
        const uint32_t copyExtentH = std::min(copySize->height, srcMip.height - src->origin.y);
        region.imageOffset = vk::Offset3D{static_cast<int32_t>(src->origin.x), static_cast<int32_t>(src->origin.y),
                                          (src->texture->dimension == WGPUTextureDimension_3D) ? static_cast<int32_t>(src->origin.z) : 0};
        region.imageExtent = vk::Extent3D{copyExtentW, copyExtentH,
                                          (src->texture->dimension == WGPUTextureDimension_3D) ? copySize->depthOrArrayLayers : 1};

        const bool dx12Backend =
            enc->device && enc->device->rhi
                ? enc->device->rhi->GetApi() == PE_GRAPHICS_API_DX12
                : pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12;
        if (dx12Backend)
        {
#if defined(PE_WIN32)
            if (!RecordDx12CopyTextureToBuffer(enc, src, dst, copySize, blockW, blockH, footprint))
            {
                fail("DX12 copyTextureToBuffer failed for this texture format/aspect");
                return;
            }
#else
            fail("DX12 backend is unavailable on this platform");
            return;
#endif
        }
        else
        {
            pe::ImageBarrierInfo imgBarrier{};
            imgBarrier.image = src->texture->image;
            imgBarrier.stageFlags = PE_STAGE_TRANSFER;
            imgBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
            imgBarrier.layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            imgBarrier.baseMipLevel = src->mipLevel;
            imgBarrier.mipLevels = 1;
            imgBarrier.baseArrayLayer = region.imageSubresource.baseArrayLayer;
            imgBarrier.arrayLayers = region.imageSubresource.layerCount;
            enc->cmd->ImageBarrier(imgBarrier);

            pe::BufferBarrierInfo bufBarrier{};
            bufBarrier.buffer = dst->buffer->peBuffer;
            bufBarrier.stageMask = PE_STAGE_TRANSFER;
            bufBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
            enc->cmd->BufferBarrier(bufBarrier);

            vk::CopyImageToBufferInfo2 copyInfo{};
            copyInfo.srcImage = pe::GetVulkanImage(src->texture->image);
            copyInfo.srcImageLayout = vk::ImageLayout::eTransferSrcOptimal;
            copyInfo.dstBuffer = pe::GetVulkanBuffer(dst->buffer->peBuffer);
            copyInfo.regionCount = 1;
            copyInfo.pRegions = &region;

            pwgpu::FlushPendingBarriers(enc->cmd);
            pe::GetVulkanCommandBuffer(enc->cmd).copyImageToBuffer2(copyInfo);
        }
        if (dst->buffer)
            enc->retained.UseBuffer(dst->buffer);
        if (src->texture)
            enc->retained.UseTexture(src->texture);
    }

    void wgpuCommandEncoderCopyTextureToTexture(WGPUCommandEncoder enc,
                                                WGPUTexelCopyTextureInfo const *src,
                                                WGPUTexelCopyTextureInfo const *dst,
                                                WGPUExtent3D const *copySize)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderCopyTextureToTexture"))
            return;
        auto fail = [&](const char *msg)
        {
            std::string full = std::string("copyTextureToTexture: ") + msg;
            ReportEncoderValidation(enc, full.c_str());
            enc->invalid = true;
        };
        auto deferToSubmit = [&]()
        { enc->deferredResourceError = true; };
        if (!src || !src->texture || !dst || !dst->texture || !copySize)
        {
            fail("null descriptor or missing src/dst");
            return;
        }
        if (src->texture->invalid || dst->texture->invalid)
        {
            fail("src or dst texture is invalid");
            return;
        }
        if (src->texture->destroyed || dst->texture->destroyed)
        {
            // Destroyed resources defer to queue.submit() per W3C §3.3.
            deferToSubmit();
            return;
        }
        if (src->texture->device != enc->device || dst->texture->device != enc->device)
        {
            fail("src/dst belongs to a different device");
            return;
        }
        if (!src->texture->image || !dst->texture->image)
        {
            enc->retained.UseTexture(src->texture);
            enc->retained.UseTexture(dst->texture);
            return;
        }
        if (!(src->texture->usage & WGPUTextureUsage_CopySrc))
        {
            fail("src texture usage must include COPY_SRC");
            return;
        }
        if (!(dst->texture->usage & WGPUTextureUsage_CopyDst))
        {
            fail("dst texture usage must include COPY_DST");
            return;
        }

        if (src->texture->sampleCount != dst->texture->sampleCount)
        {
            fail("sampleCount mismatch between src and dst");
            return;
        }
        if (src->texture->dimension != dst->texture->dimension)
        {
            fail("dimension mismatch between src and dst");
            return;
        }

        if (pwgpu::HasDepthAspect(src->texture->format) || pwgpu::HasStencilAspect(src->texture->format) ||
            pwgpu::HasDepthAspect(dst->texture->format) || pwgpu::HasStencilAspect(dst->texture->format))
        {
            if (src->texture->format != dst->texture->format)
            {
                fail("depth/stencil copy requires identical formats");
                return;
            }
        }
        else if (!pwgpu::AreViewFormatCompatible(src->texture->format, dst->texture->format))
        {
            fail("src/dst formats are not view-compatible");
            return;
        }

        if (!ValidateT2TDepthStencilAspects(enc, src->texture->format, src->aspect,
                                            dst->texture->format, dst->aspect,
                                            "wgpuCommandEncoderCopyTextureToTexture"))
        {
            fail("src/dst aspects must cover all aspects of the format");
            return;
        }
        {
            auto selectsFullAspect = [](WGPUTextureAspect a, WGPUTextureFormat f) -> bool
            {
                vk::ImageAspectFlags full = pwgpu::ToVkAspect(WGPUTextureAspect_All, f);
                if (!pwgpu::AspectPresentInFormat(a, f))
                    return false;
                return pwgpu::ToVkAspect(a, f) == full;
            };
            if (!selectsFullAspect(src->aspect, src->texture->format) ||
                !selectsFullAspect(dst->aspect, dst->texture->format))
            {
                fail("src/dst aspect must select all aspects of the format");
                return;
            }
        }
        if (!ValidateDSFullMipForCopy(enc, src->texture, src->mipLevel, src->origin, *copySize,
                                      "wgpuCommandEncoderCopyTextureToTexture", "source"))
        {
            fail("src DS copy must span the entire mip");
            return;
        }
        if (!ValidateDSFullMipForCopy(enc, dst->texture, dst->mipLevel, dst->origin, *copySize,
                                      "wgpuCommandEncoderCopyTextureToTexture", "destination"))
        {
            fail("dst DS copy must span the entire mip");
            return;
        }

        if (src->texture->sampleCount > 1)
        {
            WGPUExtent3D smip = MipExtent(src->texture, src->mipLevel);
            WGPUExtent3D dmip = MipExtent(dst->texture, dst->mipLevel);
            if (src->origin.x != 0 || src->origin.y != 0 ||
                dst->origin.x != 0 || dst->origin.y != 0 ||
                copySize->width != smip.width || copySize->height != smip.height ||
                copySize->width != dmip.width || copySize->height != dmip.height)
            {
                fail("multisampled copy must span the entire mip");
                return;
            }
        }

        if (!ValidateTextureCopyRange(src->texture, src->mipLevel, src->origin, *copySize))
        {
            fail("src copy range out of bounds");
            return;
        }
        if (!ValidateTextureCopyRange(dst->texture, dst->mipLevel, dst->origin, *copySize))
        {
            fail("dst copy range out of bounds");
            return;
        }

        if (src->texture == dst->texture)
        {
            if (src->mipLevel == dst->mipLevel)
            {
                uint32_t srcLayer0 = (src->texture->dimension == WGPUTextureDimension_3D) ? 0u : src->origin.z;
                uint32_t dstLayer0 = (dst->texture->dimension == WGPUTextureDimension_3D) ? 0u : dst->origin.z;
                uint32_t layerCount = (src->texture->dimension == WGPUTextureDimension_3D) ? 1u : copySize->depthOrArrayLayers;
                uint32_t srcEnd = srcLayer0 + layerCount;
                uint32_t dstEnd = dstLayer0 + layerCount;
                bool disjoint = (srcEnd <= dstLayer0) || (dstEnd <= srcLayer0);
                if (!disjoint)
                {
                    fail("intra-texture copy subresources overlap");
                    return;
                }
            }
        }

        vk::ImageAspectFlags srcAspect = AspectForCopy(src->aspect, src->texture->format);
        vk::ImageAspectFlags dstAspect = AspectForCopy(dst->aspect, dst->texture->format);

        if (copySize->width == 0 || copySize->height == 0 || copySize->depthOrArrayLayers == 0)
        {
            enc->retained.UseTexture(src->texture);
            enc->retained.UseTexture(dst->texture);
            return;
        }

        bool src3D = (src->texture->dimension == WGPUTextureDimension_3D);
        bool dst3D = (dst->texture->dimension == WGPUTextureDimension_3D);

        // §23.x: lazy-init any uninitialized source subresources before reading via copy.
        {
            uint32_t srcBaseLayer = src3D ? 0u : src->origin.z;
            uint32_t srcLayerCount = src3D ? 1u : copySize->depthOrArrayLayers;
            auto srcAspects = pwgpu::AspectsForView(src->texture->format, src->aspect);
            pwgpu::LazyInitViewRangeOnEncoder(enc->cmd, src->texture, src->mipLevel, 1,
                                              srcBaseLayer, srcLayerCount, srcAspects);
        }

        // §23.x: dst-side lazy init for partial writes. Full-coverage overwrites skip the
        // clear; partial writes need a zero-clear first so unwritten texels read as zero.
        const uint32_t dstBaseLayer = dst3D ? 0u : dst->origin.z;
        const uint32_t dstLayerCount = dst3D ? 1u : copySize->depthOrArrayLayers;
        auto dstAspects = pwgpu::AspectsForView(dst->texture->format, dst->aspect);
        if (!CopyWritesWholeLayers(dst->texture, dst->mipLevel, dst->origin, *copySize) &&
            pwgpu::RangeHasAnyUninitialized(dst->texture, dst->mipLevel, 1, dstBaseLayer, dstLayerCount, dstAspects))
        {
            pwgpu::LazyInitViewRangeOnEncoder(enc->cmd, dst->texture, dst->mipLevel, 1,
                                              dstBaseLayer, dstLayerCount, dstAspects);
        }

        const bool dx12Backend =
            enc->device && enc->device->rhi
                ? enc->device->rhi->GetApi() == PE_GRAPHICS_API_DX12
                : pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12;
        if (dx12Backend)
        {
#if defined(PE_WIN32)
            if (!RecordDx12CopyTextureToTexture(enc, src, dst, copySize))
            {
                fail("DX12 copyTextureToTexture failed");
                return;
            }
#else
            fail("DX12 backend is unavailable on this platform");
            return;
#endif

            pwgpu::MarkRangeInitialized(dst->texture, dst->mipLevel, 1,
                                        dstBaseLayer, dstLayerCount, dstAspects);
            enc->retained.UseTexture(src->texture);
            enc->retained.UseTexture(dst->texture);
            return;
        }

        uint32_t blockW = 1;
        uint32_t blockH = 1;
        pwgpu::GetTexelBlockSize(src->texture->format, blockW, blockH);

        const WGPUExtent3D srcMip = MipExtent(src->texture, src->mipLevel);
        const WGPUExtent3D dstMip = MipExtent(dst->texture, dst->mipLevel);
        const uint32_t srcCopyW = std::min(copySize->width, srcMip.width - src->origin.x);
        const uint32_t srcCopyH = std::min(copySize->height, srcMip.height - src->origin.y);
        const uint32_t dstCopyW = std::min(copySize->width, dstMip.width - dst->origin.x);
        const uint32_t dstCopyH = std::min(copySize->height, dstMip.height - dst->origin.y);
        const uint32_t commonW = std::min(srcCopyW, dstCopyW);
        const uint32_t commonH = std::min(srcCopyH, dstCopyH);

        const bool srcExtentValid =
            (commonW % blockW == 0 || src->origin.x + commonW == srcMip.width) &&
            (commonH % blockH == 0 || src->origin.y + commonH == srcMip.height);
        const bool dstExtentValid =
            (commonW % blockW == 0 || dst->origin.x + commonW == dstMip.width) &&
            (commonH % blockH == 0 || dst->origin.y + commonH == dstMip.height);

        if ((blockW > 1 || blockH > 1) && (!srcExtentValid || !dstExtentValid))
        {
            if (!RecordVulkanStagedCompressedT2T(enc, src, dst, copySize,
                                                 srcCopyW, srcCopyH, dstCopyW, dstCopyH,
                                                 srcAspect, dstAspect, blockW, blockH))
            {
                fail("Vulkan staged compressed copyTextureToTexture failed");
                return;
            }

            pwgpu::MarkRangeInitialized(dst->texture, dst->mipLevel, 1,
                                        dstBaseLayer, dstLayerCount, dstAspects);
            enc->retained.UseTexture(src->texture);
            enc->retained.UseTexture(dst->texture);
            return;
        }

        vk::ImageCopy2 region{};
        region.srcSubresource.aspectMask = srcAspect;
        region.srcSubresource.mipLevel = src->mipLevel;
        region.srcSubresource.baseArrayLayer = src3D ? 0 : src->origin.z;
        region.srcSubresource.layerCount = src3D ? 1 : copySize->depthOrArrayLayers;
        region.srcOffset = vk::Offset3D{static_cast<int32_t>(src->origin.x), static_cast<int32_t>(src->origin.y),
                                        src3D ? static_cast<int32_t>(src->origin.z) : 0};
        region.dstSubresource.aspectMask = dstAspect;
        region.dstSubresource.mipLevel = dst->mipLevel;
        region.dstSubresource.baseArrayLayer = dst3D ? 0 : dst->origin.z;
        region.dstSubresource.layerCount = dst3D ? 1 : copySize->depthOrArrayLayers;
        region.dstOffset = vk::Offset3D{static_cast<int32_t>(dst->origin.x), static_cast<int32_t>(dst->origin.y),
                                        dst3D ? static_cast<int32_t>(dst->origin.z) : 0};
        region.extent = vk::Extent3D{commonW, commonH,
                                     (src3D || dst3D) ? copySize->depthOrArrayLayers : 1};

        std::vector<pe::ImageBarrierInfo> barriers(2);
        barriers[0].image = src->texture->image;
        barriers[0].stageFlags = PE_STAGE_TRANSFER;
        barriers[0].accessMask = PE_ACCESS_TRANSFER_READ;
        barriers[0].layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barriers[0].baseMipLevel = src->mipLevel;
        barriers[0].mipLevels = 1;
        barriers[0].baseArrayLayer = region.srcSubresource.baseArrayLayer;
        barriers[0].arrayLayers = region.srcSubresource.layerCount;

        barriers[1].image = dst->texture->image;
        barriers[1].stageFlags = PE_STAGE_TRANSFER;
        barriers[1].accessMask = PE_ACCESS_TRANSFER_WRITE;
        barriers[1].layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[1].baseMipLevel = dst->mipLevel;
        barriers[1].mipLevels = 1;
        barriers[1].baseArrayLayer = region.dstSubresource.baseArrayLayer;
        barriers[1].arrayLayers = region.dstSubresource.layerCount;

        enc->cmd->ImageBarriers(barriers);

        vk::CopyImageInfo2 copyInfo{};
        copyInfo.srcImage = pe::GetVulkanImage(src->texture->image);
        copyInfo.srcImageLayout = vk::ImageLayout::eTransferSrcOptimal;
        copyInfo.dstImage = pe::GetVulkanImage(dst->texture->image);
        copyInfo.dstImageLayout = vk::ImageLayout::eTransferDstOptimal;
        copyInfo.regionCount = 1;
        copyInfo.pRegions = &region;

        const std::vector<vk::ImageCopy2> regions = pwgpu::SplitDepthStencilLayers(region);
        copyInfo.regionCount = static_cast<uint32_t>(regions.size());
        copyInfo.pRegions = regions.data();

        pwgpu::FlushPendingBarriers(enc->cmd);
        pe::GetVulkanCommandBuffer(enc->cmd).copyImage2(copyInfo);

        // §23.x: dst (mip, [baseLayer..baseLayer+layerCount)) is fully initialized after
        // the copy — full coverage overwrites everything; partial writes were preceded by
        // a lazy-clear.
        pwgpu::MarkRangeInitialized(dst->texture, dst->mipLevel, 1,
                                    dstBaseLayer, dstLayerCount, dstAspects);

        if (src->texture)
            enc->retained.UseTexture(src->texture);
        if (dst->texture)
            enc->retained.UseTexture(dst->texture);
    }

    void wgpuCommandEncoderResolveQuerySet(WGPUCommandEncoder enc,
                                           WGPUQuerySet querySet,
                                           uint32_t firstQuery,
                                           uint32_t queryCount,
                                           WGPUBuffer dst,
                                           uint64_t dstOffset)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderResolveQuerySet"))
            return;

        auto deferToSubmit = [&]()
        { enc->deferredResourceError = true; };

        // Validate "invalid"/null/cross-device on both resources first so that
        // those validation errors take precedence over destroyed-deferral.
        if (!querySet || querySet->invalid || querySet->device != enc->device)
        {
            ReportEncoderValidation(enc, "resolveQuerySet: querySet is null/invalid/wrong-device");
            enc->invalid = true;
            return;
        }
        if (!dst || dst->invalid || dst->device != enc->device)
        {
            ReportEncoderValidation(enc, "resolveQuerySet: destination buffer is null/invalid/wrong-device");
            enc->invalid = true;
            return;
        }
        if (querySet->destroyed ||
            dst->internalState == BufferInternalState::Destroyed)
        {
            // Destroyed resources defer to queue.submit() per W3C §3.3.
            deferToSubmit();
            return;
        }
        if (!(dst->usage & WGPUBufferUsage_QueryResolve))
        {
            ReportEncoderValidation(enc, "resolveQuerySet: destination usage must include QUERY_RESOLVE");
            enc->invalid = true;
            return;
        }
        if (static_cast<uint64_t>(firstQuery) + static_cast<uint64_t>(queryCount) > querySet->count)
        {
            ReportEncoderValidation(enc, "resolveQuerySet: firstQuery+queryCount exceeds querySet.count");
            enc->invalid = true;
            return;
        }
        if (dstOffset % 256 != 0)
        {
            ReportEncoderValidation(enc, "resolveQuerySet: destinationOffset must be a multiple of 256");
            enc->invalid = true;
            return;
        }
        if (static_cast<uint64_t>(queryCount) * 8 > dst->size ||
            dstOffset > dst->size - static_cast<uint64_t>(queryCount) * 8)
        {
            ReportEncoderValidation(enc, "resolveQuerySet: resolve range exceeds destination buffer size");
            enc->invalid = true;
            return;
        }

        wgpuQuerySetAddRef(querySet);
        enc->retained.querySets.push_back(querySet);
        enc->retained.UseBuffer(dst);

        // Destroyed resources defer to queue.submit() per spec; zero-count resolves are no-ops.
        if (querySet->destroyed || querySet->backendQueryPool == 0 ||
            dst->internalState == BufferInternalState::Destroyed || !dst->peBuffer ||
            queryCount == 0)
            return;

        // Close any active debug groups on the current segment before splitting so each
        // underlying pe::CommandBuffer keeps a balanced debug-region stack.
        for (size_t i = 0; i < enc->debugGroupStack.size(); ++i)
            enc->cmd->EndDebugRegion();

        // Prepare dst state across the segment boundary so subsequent commands in the next
        // segment see dst in transfer-write / COPY_DEST after the deferred resolve executes.
        const bool dx12Backend =
            enc->device && enc->device->rhi
                ? enc->device->rhi->GetApi() == PE_GRAPHICS_API_DX12
                : pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12;
        if (dx12Backend)
        {
            pe::BufferBarrierInfo dstBarrier{};
            dstBarrier.buffer = dst->peBuffer;
            dstBarrier.stageMask = PE_STAGE_TRANSFER;
            dstBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
            enc->cmd->BufferBarrier(dstBarrier);
        }
        else
        {
            pe::BufferTrackInfo &trackInfo = dst->peBuffer->GetTrackInfo();
            trackInfo.stageMask = PE_STAGE_TRANSFER;
            trackInfo.accessMask = PE_ACCESS_TRANSFER_WRITE;
        }

        // End the current command buffer segment and enqueue a DeferredResolve segment so
        // wgpuQueueSubmit resolves against exact submit-timeline query availability.
        enc->cmd->End();

        WGPUCommandSegment cmdSeg{};
        cmdSeg.kind = WGPUCommandSegment::Kind::CommandBuffer;
        cmdSeg.cmd = enc->cmd;
        cmdSeg.queryOps = std::move(enc->activeQueryOps);
        enc->activeQueryOps.clear();
        enc->segments.push_back(std::move(cmdSeg));
        enc->cmd = nullptr;

        WGPUCommandSegment resolveSeg{};
        resolveSeg.kind = WGPUCommandSegment::Kind::DeferredResolve;
        resolveSeg.querySet = querySet;
        resolveSeg.firstQuery = firstQuery;
        resolveSeg.queryCount = queryCount;
        resolveSeg.dst = dst;
        resolveSeg.dstOffset = dstOffset;
        enc->segments.push_back(std::move(resolveSeg));

        if (enc->device && enc->device->peQueue)
        {
            pe::CommandBuffer *nextCmd = enc->device->peQueue->AcquireCommandBuffer();
            nextCmd->Begin();
            for (const std::string &groupLabel : enc->debugGroupStack)
                nextCmd->BeginDebugRegion(groupLabel);
            enc->cmd = nextCmd;
        }
    }

    void wgpuCommandEncoderWriteTimestamp(WGPUCommandEncoder enc, WGPUQuerySet querySet, uint32_t queryIndex)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderWriteTimestamp"))
            return;
        if (!enc->device || wgpuDeviceHasFeature(enc->device, WGPUFeatureName_TimestampQuery) != WGPU_TRUE)
        {
            ReportEncoderValidation(enc, "writeTimestamp: timestamp-query feature is not enabled");
            enc->invalid = true;
            return;
        }
        if (!querySet || querySet->invalid || querySet->device != enc->device ||
            querySet->type != WGPUQueryType_Timestamp)
        {
            ReportEncoderValidation(enc, "writeTimestamp: querySet is null/invalid/not-timestamp/wrong-device");
            enc->invalid = true;
            return;
        }
        if (querySet->destroyed)
        {
            ReportEncoderValidation(enc, "writeTimestamp: querySet is destroyed");
            enc->invalid = true;
            return;
        }
        if (queryIndex >= querySet->count)
        {
            ReportEncoderValidation(enc, "writeTimestamp: queryIndex exceeds querySet.count");
            enc->invalid = true;
            return;
        }

        wgpuQuerySetAddRef(querySet);
        enc->retained.querySets.push_back(querySet);

        if (querySet->destroyed || querySet->backendQueryPool == 0)
            return;

        // Per VUID-vkCmdWriteTimestamp2-None-03864: reset the slot before reuse.
        if (pwgpu::ResetWebGPUQuerySet(enc->cmd, querySet, queryIndex, 1))
            enc->RecordQueryReset(querySet, queryIndex, 1);
        if (pwgpu::WriteWebGPUTimestamp(enc->cmd, querySet, queryIndex))
            enc->RecordQueryWrite(querySet, queryIndex);
    }

    void wgpuCommandEncoderInsertDebugMarker(WGPUCommandEncoder enc, WGPUStringView markerLabel)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderInsertDebugMarker"))
            return;
        enc->cmd->InsertDebugLabel(pwgpu::ToString(markerLabel));
    }

    void wgpuCommandEncoderPushDebugGroup(WGPUCommandEncoder enc, WGPUStringView groupLabel)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderPushDebugGroup"))
            return;

        std::string label = pwgpu::ToString(groupLabel);
        enc->debugGroupDepth++;
        enc->debugGroupStack.push_back(label);
        enc->cmd->BeginDebugRegion(label);
    }

    void wgpuCommandEncoderPopDebugGroup(WGPUCommandEncoder enc)
    {
        if (!EncoderOpen(enc, "wgpuCommandEncoderPopDebugGroup"))
            return;
        if (enc->debugGroupDepth == 0)
        {
            ReportEncoderValidation(enc, "popDebugGroup: debug group stack is empty");
            enc->invalid = true;
            return;
        }
        enc->debugGroupDepth--;
        if (!enc->debugGroupStack.empty())
            enc->debugGroupStack.pop_back();
        enc->cmd->EndDebugRegion();
    }

    void wgpuCommandEncoderSetLabel(WGPUCommandEncoder enc, WGPUStringView label)
    {
        if (enc)
            enc->label = pwgpu::ToString(label);
    }

    void wgpuCommandBufferAddRef(WGPUCommandBuffer cb)
    {
        if (cb)
            cb->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuCommandBufferRelease(WGPUCommandBuffer cb)
    {
        if (!cb)
            return;
        if (cb->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            cb->retained.ReleaseAll();
            if (!cb->submitted)
            {
                cb->ReturnUnsubmittedCommandBuffers();
            }
            else
            {
                for (auto &seg : cb->segments)
                    DestroyQueryOpContinuations(seg.queryOps);
            }

            delete cb;
        }
    }

    void wgpuCommandBufferSetLabel(WGPUCommandBuffer cb, WGPUStringView label)
    {
        if (cb)
            cb->label = pwgpu::ToString(label);
    }

} // extern "C"
