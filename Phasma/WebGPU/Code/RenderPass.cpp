#include "RenderPass.h"
#include "CommandEncoder.h"
#include "RenderPipeline.h"
#include "PipelineBinding.h"
#include "PipelineLayout.h"
#include "BindGroup.h"
#include "Buffer.h"
#include "Texture.h"
#include "RenderBundle.h"
#include "QuerySet.h"
#include "QueryCommands.h"
#include "Device.h"
#include "FormatInfo.h"
#include "Utils.h"
#include "API/QueryPool.h"
#include "API/RHI.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/VulkanCommandBufferImpl.h"
#if defined(PE_WIN32)
#include "API/DX12/Dx12CommandBufferImpl.h"
#include "API/DX12/Dx12ImageViewImpl.h"
#include "API/DX12/Dx12RhiImpl.h"
#endif

#include <cmath>

extern "C" void wgpuRenderPipelineAddRef(WGPURenderPipeline);
extern "C" void wgpuRenderPipelineRelease(WGPURenderPipeline);
extern "C" void wgpuBindGroupAddRef(WGPUBindGroup);
extern "C" void wgpuBindGroupRelease(WGPUBindGroup);
extern "C" void wgpuTextureViewRelease(WGPUTextureView);
extern "C" void wgpuQuerySetRelease(WGPUQuerySet);
extern "C" void wgpuRenderBundleAddRef(WGPURenderBundle);
extern "C" void wgpuRenderBundleRelease(WGPURenderBundle);

namespace
{
    constexpr uint32_t kStencilReferenceMask = 0xffu;

    // §13.7: encoder errors fire at finish() (first wins, bubbled by pass.end).
    void ReportPassValidation(WGPURenderPassEncoder rpe, const char *msg)
    {
        if (!rpe)
            return;
        if (rpe->deferredErrorMessage.empty())
            rpe->deferredErrorMessage = msg ? msg : "";
    }

    void FailPassWithError(WGPURenderPassEncoder rpe,
                           WGPUErrorType type,
                           const char *message)
    {
        if (!rpe)
            return;

        const WGPUErrorType resolvedType =
            type != WGPUErrorType_NoError ? type : WGPUErrorType_OutOfMemory;
        const char *resolvedMessage =
            message ? message : "RenderPassEncoder: backend resource allocation failed";

        rpe->invalid = true;
        if (!rpe->parent)
        {
            if (rpe->device)
                rpe->device->reportError(resolvedType, pwgpu::ToStringView(resolvedMessage));

            return;
        }

        rpe->parent->invalid = true;
        if (rpe->parent->deferredErrorMessage.empty())
        {
            rpe->parent->deferredErrorType = resolvedType;
            rpe->parent->deferredErrorMessage = resolvedMessage;
        }
    }

    void FailPassFromBindingCache(WGPURenderPassEncoder rpe,
                                  const pwgpu::WebGPUBindingCache &cache)
    {
        if (!rpe || rpe->invalid)
            return;

        FailPassWithError(rpe, cache.failureErrorType, cache.failureErrorMessage);
    }

    void BindStoredVertexBuffers(WGPURenderPassEncoder rpe)
    {
        if (!rpe || !rpe->cmd || !rpe->pipeline)
            return;

        for (uint32_t slot = 0; slot < rpe->boundVertexBuffers.size(); ++slot)
        {
            if (slot >= rpe->pipeline->vertexBufferLayouts.size() ||
                !rpe->pipeline->vertexBufferLayouts[slot].used)
                continue;

            const VertexBufferBinding &binding = rpe->boundVertexBuffers[slot];
            if (!binding.bound || !binding.buffer || !binding.buffer->peBuffer)
                continue;

            const uint32_t stride =
                static_cast<uint32_t>(rpe->pipeline->vertexBufferLayouts[slot].arrayStride);
            pwgpu::BindWebGPUVertexBuffer(
                rpe->cmd,
                binding.buffer->peBuffer,
                static_cast<size_t>(binding.offset),
                slot,
                1,
                &rpe->bindingCache,
                stride,
                binding.size);
        }
    }

    bool ValidateBindGroupCompat(WGPURenderPassEncoder rpe)
    {
        if (!rpe || !rpe->pipeline || !rpe->pipeline->layout)
            return true;
        auto &bgls = rpe->pipeline->layout->bindGroupLayouts;
        for (size_t i = 0; i < bgls.size(); ++i)
        {
            auto *plBgl = bgls[i];
            if (!plBgl)
                continue;
            // §10.2.7: empty default/explicit BGLs are treated as "null" and
            // ignored when checking setBindGroup() compatibility.
            if (plBgl->entries.empty())
                continue;
            if (i >= rpe->currentBindGroups.size())
            {
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                              "render pass: bind group at index %zu required by pipeline "
                              "layout is not set",
                              i);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return false;
            }
            auto *bg = rpe->currentBindGroups[i];
            if (!bg || bg->invalid || !bg->layout)
            {
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                              "render pass: bind group at index %zu required by pipeline "
                              "layout is null or invalid",
                              i);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return false;
            }
            if (!BglGroupEquivalent(bg->layout, plBgl))
            {
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                              "render pass: bind group at index %zu is not group-equivalent "
                              "with the pipeline layout",
                              i);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return false;
            }
        }

        for (const pwgpu::ShaderMinBufferBinding &req : rpe->pipeline->shaderMinBufferSizes)
        {
            if (req.minSize == 0)
                continue;

            if (req.group >= rpe->currentBindGroups.size())
            {
                char buf[192];
                std::snprintf(buf, sizeof(buf),
                              "render pass: bind group %u required for shader buffer binding %u "
                              "is not set",
                              req.group, req.binding);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return false;
            }

            WGPUBindGroupImpl *bg = rpe->currentBindGroups[req.group];
            if (!bg || bg->invalid)
            {
                char buf[192];
                std::snprintf(buf, sizeof(buf),
                              "render pass: bind group %u required for shader buffer binding %u "
                              "is null or invalid",
                              req.group, req.binding);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return false;
            }

            auto it = bg->boundBufferSizes.find(req.binding);
            if (it == bg->boundBufferSizes.end() || it->second < req.minSize)
            {
                const uint64_t actual = (it == bg->boundBufferSizes.end()) ? 0 : it->second;
                char buf[224];
                std::snprintf(buf, sizeof(buf),
                              "render pass: buffer at group %u binding %u size (%llu) is smaller "
                              "than shader minimum binding size (%llu)",
                              req.group, req.binding,
                              static_cast<unsigned long long>(actual),
                              static_cast<unsigned long long>(req.minSize));
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return false;
            }
        }

        return true;
    }

    bool ValidateIndexedDrawState(const WGPURenderPipelineImpl *pipeline,
                                  const WGPUBufferImpl *indexBuffer,
                                  WGPUIndexFormat indexFormat,
                                  const char *&outError)
    {
        if (!indexBuffer || indexFormat == WGPUIndexFormat_Undefined)
        {
            outError = "indexed draw: no index buffer is set";
            return false;
        }

        const bool isStrip =
            pipeline->primitiveTopology == WGPUPrimitiveTopology_LineStrip ||
            pipeline->primitiveTopology == WGPUPrimitiveTopology_TriangleStrip;
        if (isStrip &&
            (pipeline->stripIndexFormat == WGPUIndexFormat_Undefined ||
             pipeline->stripIndexFormat != indexFormat))
        {
            outError = "indexed draw: pipeline stripIndexFormat does not match bound index buffer format";
            return false;
        }

        return true;
    }

    bool PassOpen(WGPURenderPassEncoder rpe, const char *apiName)
    {
        if (!rpe)
            return false;
        if (rpe->ended)
        {
            // Pass is already ended → no future end()/finish() will surface a
            // deferred message. Fire directly so the test's pushErrorScope
            // wrapping the post-end call captures it.
            if (rpe->device)
            {
                std::string msg = std::string(apiName) + ": render pass encoder is already ended";
                rpe->device->reportError(WGPUErrorType_Validation,
                                         pwgpu::ToStringView(msg.c_str()));
            }
            return false;
        }
        if (rpe->parent && rpe->parent->finished)
        {
            if (rpe->device)
            {
                std::string msg = std::string(apiName) + ": parent command encoder is already finished";
                rpe->device->reportError(WGPUErrorType_Validation,
                                         pwgpu::ToStringView(msg.c_str()));
            }
            return false;
        }
        if (rpe->invalid)
            return false;
        return true;
    }

    void CollectBindGroupBarriers(WGPURenderPassEncoder rpe,
                                  std::vector<pe::ImageBarrierInfo> &imageBarriers,
                                  std::vector<pe::BufferBarrierInfo> &bufferBarriers);

    vk::AttachmentLoadOp ToVkLoadOp(PeLoadOp op)
    {
        switch (op)
        {
        case PE_LOAD_OP_CLEAR:
            return vk::AttachmentLoadOp::eClear;
        case PE_LOAD_OP_LOAD:
            return vk::AttachmentLoadOp::eLoad;
        case PE_LOAD_OP_DONT_CARE:
        default:
            return vk::AttachmentLoadOp::eDontCare;
        }
    }

    vk::AttachmentStoreOp ToVkStoreOp(WGPURenderPassAttachmentStoreOp op)
    {
        switch (op)
        {
        case WGPURenderPassAttachmentStoreOp::Store:
            return vk::AttachmentStoreOp::eStore;
        case WGPURenderPassAttachmentStoreOp::None:
            return vk::AttachmentStoreOp::eNone;
        case WGPURenderPassAttachmentStoreOp::DontCare:
        default:
            return vk::AttachmentStoreOp::eDontCare;
        }
    }

    void SetColorClearValueForFormat(vk::ClearColorValue &dst, WGPUTextureFormat format,
                                     const WGPUColor &src)
    {
        switch (pwgpu::GetColorFormatSampleType(format))
        {
        case pwgpu::ColorSampleType::Uint:
            dst.uint32[0] = static_cast<uint32_t>(src.r);
            dst.uint32[1] = static_cast<uint32_t>(src.g);
            dst.uint32[2] = static_cast<uint32_t>(src.b);
            dst.uint32[3] = static_cast<uint32_t>(src.a);
            break;
        case pwgpu::ColorSampleType::Sint:
            dst.int32[0] = static_cast<int32_t>(src.r);
            dst.int32[1] = static_cast<int32_t>(src.g);
            dst.int32[2] = static_cast<int32_t>(src.b);
            dst.int32[3] = static_cast<int32_t>(src.a);
            break;
        default:
            dst.float32[0] = static_cast<float>(src.r);
            dst.float32[1] = static_cast<float>(src.g);
            dst.float32[2] = static_cast<float>(src.b);
            dst.float32[3] = static_cast<float>(src.a);
            break;
        }
    }

    vk::RenderingAttachmentInfo ToVkRenderingAttachment(const WGPURenderPassAttachmentInfo &src)
    {
        vk::RenderingAttachmentInfo dst{};
        dst.imageView = vk::ImageView{PeFromBackendHandle<VkImageView>(src.imageView)};
        dst.imageLayout = pe::ToVkImageLayout(src.imageLayout);
        dst.loadOp = ToVkLoadOp(src.loadOp);
        dst.storeOp = ToVkStoreOp(src.storeOp);
        if (src.resolveImageView != 0)
        {
            dst.resolveMode = src.resolveAverage ? vk::ResolveModeFlagBits::eAverage
                                                 : vk::ResolveModeFlagBits::eSampleZero;
            dst.resolveImageView = vk::ImageView{PeFromBackendHandle<VkImageView>(src.resolveImageView)};
            dst.resolveImageLayout = pe::ToVkImageLayout(src.resolveImageLayout);
        }
        if (src.hasClearColor)
            SetColorClearValueForFormat(dst.clearValue.color, src.clearColorFormat, src.clearColor);
        if (src.hasClearDepth)
            dst.clearValue.depthStencil.depth = src.clearDepth;
        if (src.hasClearStencil)
            dst.clearValue.depthStencil.stencil = src.clearStencil;
        return dst;
    }

    void AdjustRenderingAttachmentForScope(vk::RenderingAttachmentInfo &attachment,
                                           bool reopen,
                                           bool preserveAfterScope)
    {
        if (reopen)
            attachment.loadOp = vk::AttachmentLoadOp::eLoad;
        // eNone marks a read-only attachment and must stay eNone.
        if (preserveAfterScope && attachment.storeOp == vk::AttachmentStoreOp::eDontCare)
            attachment.storeOp = vk::AttachmentStoreOp::eStore;
    }

    // Vulkan dynamic rendering forbids barriers and query-pool resets inside the
    // scope, so mid-pass bind-group barriers / occlusion resets end it; the next
    // draw-scope command reopens with loadOp=Load. On DX12 we unbind RTV/DSV
    // cleanly without clearing bound pipeline/vertex/index state so mid-pass
    // lazy-init and barriers execute outside active render target bindings.
    void SuspendRendering(WGPURenderPassEncoder rpe)
    {
        if (!rpe || !rpe->renderingActive)
            return;

        if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12)
        {
#if defined(PE_WIN32)
            pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(rpe->cmd);
            dxCmd->FlushBarriers();
            dxCmd->Get()->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
            rpe->renderingActive = false;
            rpe->renderingActiveUsesSecondaryContents = false;
#endif
            return;
        }

        pe::GetVulkanCommandBuffer(rpe->cmd).endRendering();
        rpe->renderingActive = false;
        rpe->renderingActiveUsesSecondaryContents = false;
    }

#if defined(PE_WIN32)
    // ponytail: D3D12 ClearRenderTargetView takes FLOAT[4] even for integer RTVs,
    // so 32-bit integer clear values above 2^24 lose precision in float conversion.
    // Upgrade path: fullscreen integer-clear shader for R32Uint/R32Sint attachments.
    void FillDx12ColorClear(float outColor[4], const WGPURenderPassAttachmentInfo &att)
    {
        auto convertChannel = [&](double v) -> float
        {
            switch (pwgpu::GetColorFormatSampleType(att.clearColorFormat))
            {
            case pwgpu::ColorSampleType::Uint:
                return v < 0.0 ? 0.0f : static_cast<float>(std::trunc(v));
            case pwgpu::ColorSampleType::Sint:
                return static_cast<float>(std::trunc(v));
            default:
                return static_cast<float>(v);
            }
        };

        outColor[0] = convertChannel(att.clearColor.r);
        outColor[1] = convertChannel(att.clearColor.g);
        outColor[2] = convertChannel(att.clearColor.b);
        outColor[3] = convertChannel(att.clearColor.a);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE EnsureDx12NullRtvHandle(WGPUDeviceImpl *device)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE zero{};
        if (!device || !device->rhi)
            return zero;

        std::lock_guard<std::mutex> lock(device->indirectValidationMutex);
        if (device->dx12NullRtvHandle != 0)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE handle{};
            handle.ptr = static_cast<SIZE_T>(device->dx12NullRtvHandle);
            return handle;
        }

        auto *dx12 = static_cast<pe::Dx12RhiImpl *>(device->rhi->GetImpl());
        ID3D12Device *d3dDevice = dx12 ? dx12->GetDevice() : nullptr;
        if (!d3dDevice)
            return zero;

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.NumDescriptors = 1;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

        ID3D12DescriptorHeap *heap = nullptr;
        if (FAILED(d3dDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))) || !heap)
            return zero;

        const D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_RENDER_TARGET_VIEW_DESC nullDesc{};
        nullDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nullDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        d3dDevice->CreateRenderTargetView(nullptr, &nullDesc, handle);

        device->dx12NullRtvHeap = PeToBackendHandle(heap);
        device->dx12NullRtvHandle = static_cast<uint64_t>(handle.ptr);
        return handle;
    }
#endif

    void OpenDx12RenderingIfNeeded(WGPURenderPassEncoder rpe)
    {
#if defined(PE_WIN32)
        if (!rpe)
            return;

        const bool isReopen = rpe->renderingScopeWasOpened;

        std::vector<pe::ImageBarrierInfo> attachmentBarriers;
        attachmentBarriers.reserve(rpe->deferredColorAttachments.size() + 1);

        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandles[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        bool rtvValid[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        uint32_t rtvCount = 0;
        const size_t colorCount = std::min<size_t>(rpe->deferredColorAttachments.size(),
                                                   D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);

        for (size_t i = 0; i < colorCount; ++i)
        {
            const auto &info = rpe->deferredColorAttachments[i];
            if (!info.textureView || !info.textureView->texture ||
                !info.textureView->texture->image)
                continue;

            pe::ImageView *view = info.attachmentView
                                      ? info.attachmentView
                                      : pwgpu::RenderAttachmentImageView(info.textureView);
            if (!view)
                continue;

            pe::ImageBarrierInfo barrier{};
            barrier.image = info.textureView->texture->image;
            barrier.layout = PE_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
            barrier.stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT;
            barrier.accessMask = (!isReopen && info.loadOp == PE_LOAD_OP_CLEAR)
                                     ? PE_ACCESS_COLOR_ATTACHMENT_WRITE
                                     : (PE_ACCESS_COLOR_ATTACHMENT_READ | PE_ACCESS_COLOR_ATTACHMENT_WRITE);
            barrier.baseMipLevel = info.textureView->baseMipLevel;
            barrier.mipLevels = 1;
            barrier.baseArrayLayer =
                info.textureView->dimension == WGPUTextureViewDimension_3D ? 0u : info.textureView->baseArrayLayer;
            barrier.arrayLayers = 1;
            attachmentBarriers.push_back(barrier);

            rtvHandles[i] = pe::Dx12ImageViewImpl::From(view)->GetCpuHandle();
            rtvValid[i] = true;
            rtvCount = static_cast<uint32_t>(i + 1);
        }

        // D3D12 requires a valid null RTV descriptor in every sparse gap before rtvCount.
        D3D12_CPU_DESCRIPTOR_HANDLE nullRtv{};
        for (uint32_t i = 0; i < rtvCount; ++i)
        {
            if (rtvValid[i])
                continue;

            if (nullRtv.ptr == 0)
                nullRtv = EnsureDx12NullRtvHandle(rpe->device);

            rtvHandles[i] = nullRtv;
        }

        const WGPURenderPassAttachmentInfo *dsInfo = nullptr;
        if (rpe->deferredHasDepth)
            dsInfo = &rpe->deferredDepthAtt;
        else if (rpe->deferredHasStencil)
            dsInfo = &rpe->deferredStencilAtt;

        D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle{};
        bool hasDsv = false;
        if (dsInfo && dsInfo->textureView && dsInfo->textureView->texture &&
            dsInfo->textureView->texture->image)
        {
            pe::ImageView *view = pwgpu::RenderAttachmentImageView(dsInfo->textureView);
            if (view)
            {
                // Dx12ImageViewImpl creates writable DSVs (D3D12_DSV_FLAG_NONE), so D3D12
                // expects DEPTH_WRITE state while bound via OMSetRenderTargets.
                pe::ImageBarrierInfo barrier{};
                barrier.image = dsInfo->textureView->texture->image;
                barrier.layout = PE_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                barrier.stageFlags = PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS;
                barrier.accessMask =
                    PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ | PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE;
                barrier.baseMipLevel = dsInfo->textureView->baseMipLevel;
                barrier.mipLevels = 1;
                barrier.baseArrayLayer = dsInfo->textureView->baseArrayLayer;
                barrier.arrayLayers = dsInfo->textureView->arrayLayerCount;
                attachmentBarriers.push_back(barrier);

                dsvHandle = pe::Dx12ImageViewImpl::From(view)->GetCpuHandle();
                hasDsv = true;
            }
        }

        if (!attachmentBarriers.empty())
            rpe->cmd->ImageBarriers(attachmentBarriers);

        pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(rpe->cmd);
        dxCmd->FlushBarriers();

        ID3D12GraphicsCommandList *list = dxCmd->Get();
        list->OMSetRenderTargets(rtvCount,
                                 rtvCount > 0 ? rtvHandles : nullptr,
                                 FALSE,
                                 hasDsv ? &dsvHandle : nullptr);

        if (!isReopen)
        {
            for (size_t i = 0; i < colorCount; ++i)
            {
                const auto &info = rpe->deferredColorAttachments[i];
                if (!rtvValid[i] || info.loadOp != PE_LOAD_OP_CLEAR)
                    continue;

                float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                if (info.hasClearColor)
                    FillDx12ColorClear(clearColor, info);
                list->ClearRenderTargetView(rtvHandles[i], clearColor, 0, nullptr);
            }

            if (hasDsv)
            {
                D3D12_CLEAR_FLAGS flags = static_cast<D3D12_CLEAR_FLAGS>(0);
                if (rpe->deferredHasDepth && rpe->deferredDepthAtt.loadOp == PE_LOAD_OP_CLEAR)
                    flags |= D3D12_CLEAR_FLAG_DEPTH;
                if (rpe->deferredHasStencil && rpe->deferredStencilAtt.loadOp == PE_LOAD_OP_CLEAR)
                    flags |= D3D12_CLEAR_FLAG_STENCIL;

                if (flags != 0)
                {
                    const float depth = rpe->deferredDepthAtt.hasClearDepth
                                            ? rpe->deferredDepthAtt.clearDepth
                                            : 0.0f;
                    const UINT8 stencil = rpe->deferredStencilAtt.hasClearStencil
                                              ? static_cast<UINT8>(rpe->deferredStencilAtt.clearStencil & 0xffu)
                                              : 0u;
                    list->ClearDepthStencilView(dsvHandle, flags, depth, stencil, 0, nullptr);
                }
            }
        }

        rpe->renderingActive = true;
        rpe->renderingActiveUsesSecondaryContents = false;
        rpe->renderingScopeWasOpened = true;
#else
        (void)rpe;
#endif
    }

#if defined(PE_WIN32)
    // Dx12CommandBufferImpl tracks resource states whole-resource. Mid-pass
    // lazy-init or slice-shadow sync on a sibling layer of an active attachment
    // transitions the parent resource away from RENDER_TARGET/DEPTH_WRITE, so
    // restore active RTV/DSV states before subsequent draws.
    void RestoreDx12ActiveAttachmentStates(WGPURenderPassEncoder rpe)
    {
        if (!rpe ||
            !rpe->cmd ||
            !rpe->renderingActive ||
            pe::GetRHI().GetApi() != PE_GRAPHICS_API_DX12)
        {
            return;
        }

        std::vector<pe::ImageBarrierInfo> attachmentBarriers;
        attachmentBarriers.reserve(rpe->deferredColorAttachments.size() + 1);

        const size_t colorCount = std::min<size_t>(rpe->deferredColorAttachments.size(),
                                                   D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
        for (size_t i = 0; i < colorCount; ++i)
        {
            const auto &info = rpe->deferredColorAttachments[i];
            if (!info.textureView ||
                !info.textureView->texture ||
                !info.textureView->texture->image)
            {
                continue;
            }

            pe::ImageView *view = info.attachmentView
                                      ? info.attachmentView
                                      : pwgpu::RenderAttachmentImageView(info.textureView);
            if (!view)
                continue;

            pe::ImageBarrierInfo barrier{};
            barrier.image = info.textureView->texture->image;
            barrier.layout = PE_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            barrier.stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT;
            barrier.accessMask =
                PE_ACCESS_COLOR_ATTACHMENT_READ | PE_ACCESS_COLOR_ATTACHMENT_WRITE;
            barrier.baseMipLevel = info.textureView->baseMipLevel;
            barrier.mipLevels = 1;
            barrier.baseArrayLayer =
                info.textureView->dimension == WGPUTextureViewDimension_3D
                    ? 0u
                    : info.textureView->baseArrayLayer;
            barrier.arrayLayers = 1;
            attachmentBarriers.push_back(barrier);
        }

        const WGPURenderPassAttachmentInfo *dsInfo = nullptr;
        if (rpe->deferredHasDepth)
            dsInfo = &rpe->deferredDepthAtt;
        else if (rpe->deferredHasStencil)
            dsInfo = &rpe->deferredStencilAtt;

        if (dsInfo &&
            dsInfo->textureView &&
            dsInfo->textureView->texture &&
            dsInfo->textureView->texture->image &&
            pwgpu::RenderAttachmentImageView(dsInfo->textureView))
        {
            pe::ImageBarrierInfo barrier{};
            barrier.image = dsInfo->textureView->texture->image;
            barrier.layout = PE_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            barrier.stageFlags = PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS;
            barrier.accessMask =
                PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ |
                PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE;
            barrier.baseMipLevel = dsInfo->textureView->baseMipLevel;
            barrier.mipLevels = 1;
            barrier.baseArrayLayer = dsInfo->textureView->baseArrayLayer;
            barrier.arrayLayers = dsInfo->textureView->arrayLayerCount;
            attachmentBarriers.push_back(barrier);
        }

        if (attachmentBarriers.empty())
            return;

        rpe->cmd->ImageBarriers(attachmentBarriers);
        pe::Dx12CommandBufferImpl::From(rpe->cmd)->FlushBarriers();
    }
#endif

    // DX12 binds no resolve attachments, so each resolveTarget is filled after the pass ends.
    void ResolveDx12Attachments(WGPURenderPassEncoder rpe)
    {
#if defined(PE_WIN32)
        for (const auto &info : rpe->deferredColorAttachments)
        {
            const WGPUTextureViewImpl *target = info.resolveTextureView;
            if (!target || !info.textureView)
                continue;

            // ponytail: core Dx12CommandBufferImpl::ResolveImage uses ResolveSubresource
            // (average-only; D3D12 has no native sample-0 resolve mode, and base WebGPU
            // forbids resolving integer formats). Upgrade path: sample-0 shader if integer
            // resolve extensions are ever enabled.
            if (!info.resolveAverage)
            {
                PE_WARN("[WebGPU] DX12 integer sample-0 resolve is not supported by ResolveSubresource");
                continue;
            }

            pe::Dx12CommandBufferImpl::From(rpe->cmd)->ResolveImage(info.textureView->texture->image,
                                                                    info.textureView->baseArrayLayer,
                                                                    target->texture->image,
                                                                    target->baseMipLevel,
                                                                    target->baseArrayLayer);
        }
#else
        (void)rpe;
#endif
    }

    // Deferred beginRendering: Vulkan dynamic rendering forbids image layout
    // transitions inside the rendering scope. By deferring beginRendering until
    // the first draw-scope command, we merge attachment barriers and bind-group
    // barriers into a single vkCmdPipelineBarrier2 emitted just before
    // beginRendering — the lazy-barrier pattern used in PhasmaCore.
    void OpenRenderingIfNeeded(WGPURenderPassEncoder rpe, bool secondaryContents = false)
    {
        if (!rpe || rpe->renderingActive)
            return;

        if (!rpe->bindGroupBarriersEmitted)
        {
            std::vector<pe::ImageBarrierInfo> imageBarriers =
                std::move(rpe->deferredAttachmentBarriers);
            std::vector<pe::BufferBarrierInfo> bufferBarriers;
            CollectBindGroupBarriers(rpe, imageBarriers, bufferBarriers);

            if (!bufferBarriers.empty())
                rpe->cmd->BufferBarriers(bufferBarriers);
            if (!imageBarriers.empty())
                rpe->cmd->ImageBarriers(imageBarriers);

            rpe->bindGroupBarriersEmitted = true;
        }

        if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12)
        {
            OpenDx12RenderingIfNeeded(rpe);
            return;
        }

        // ponytail: whether this scope is the last one is unknown at beginRendering
        // (a later setBindGroup/beginOcclusionQuery may suspend it), so storeOp
        // Discard is always upgraded to Store. Free on desktop; costs tile
        // write-back on tilers. Upgrade path: record the pass, replay with the
        // real storeOp on the final scope.
        constexpr bool preserveAfterScope = true;
        std::vector<vk::RenderingAttachmentInfo> colorAttachments;
        colorAttachments.reserve(rpe->deferredColorAttachments.size());
        for (const auto &attachment : rpe->deferredColorAttachments)
        {
            colorAttachments.push_back(ToVkRenderingAttachment(attachment));
            AdjustRenderingAttachmentForScope(colorAttachments.back(),
                                              rpe->renderingScopeWasOpened,
                                              preserveAfterScope);
        }

        vk::RenderingAttachmentInfo depthAttachment{};
        if (rpe->deferredHasDepth)
        {
            depthAttachment = ToVkRenderingAttachment(rpe->deferredDepthAtt);
            AdjustRenderingAttachmentForScope(depthAttachment,
                                              rpe->renderingScopeWasOpened,
                                              preserveAfterScope);
        }
        vk::RenderingAttachmentInfo stencilAttachment{};
        if (rpe->deferredHasStencil)
        {
            stencilAttachment = ToVkRenderingAttachment(rpe->deferredStencilAtt);
            AdjustRenderingAttachmentForScope(stencilAttachment,
                                              rpe->renderingScopeWasOpened,
                                              preserveAfterScope);
        }

        vk::RenderingInfo renderingInfo{};
        if (secondaryContents)
            renderingInfo.flags |= vk::RenderingFlagBits::eContentsSecondaryCommandBuffers;
        renderingInfo.renderArea = vk::Rect2D{{0, 0},
                                              {rpe->deferredRenderWidth, rpe->deferredRenderHeight}};
        renderingInfo.layerCount = 1;
        renderingInfo.colorAttachmentCount =
            static_cast<uint32_t>(colorAttachments.size());
        renderingInfo.pColorAttachments = colorAttachments.data();
        if (rpe->deferredHasDepth)
            renderingInfo.pDepthAttachment = &depthAttachment;
        if (rpe->deferredHasStencil)
            renderingInfo.pStencilAttachment = &stencilAttachment;

        pwgpu::FlushPendingBarriers(rpe->cmd);

        if (rpe->renderingScopeWasOpened)
        {
            vk::MemoryBarrier2 attachDep{};
            attachDep.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                                     vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                     vk::PipelineStageFlagBits2::eLateFragmentTests;
            attachDep.srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite |
                                      vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
            attachDep.dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                                     vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                     vk::PipelineStageFlagBits2::eLateFragmentTests;
            attachDep.dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                      vk::AccessFlagBits2::eColorAttachmentWrite |
                                      vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                      vk::AccessFlagBits2::eDepthStencilAttachmentWrite;

            vk::DependencyInfo dep{};
            dep.memoryBarrierCount = 1;
            dep.pMemoryBarriers = &attachDep;
            pe::GetVulkanCommandBuffer(rpe->cmd).pipelineBarrier2(dep);
        }

        pe::GetVulkanCommandBuffer(rpe->cmd).beginRendering(renderingInfo);
        rpe->renderingActive = true;
        rpe->renderingActiveUsesSecondaryContents = secondaryContents;
        rpe->renderingScopeWasOpened = true;
    }

    void SuspendRenderPassCallback(void *userData)
    {
        auto *rpe = static_cast<WGPURenderPassEncoder>(userData);
        if (rpe &&
            rpe->occlusionQueryActive &&
            !rpe->occlusionQueryPaused &&
            rpe->activeOcclusionPool &&
            rpe->activeOcclusionPoolSlot != UINT32_MAX)
        {
            rpe->cmd->EndQuery(rpe->activeOcclusionPool, rpe->activeOcclusionPoolSlot);
            rpe->occlusionQueryPaused = true;
        }

        SuspendRendering(rpe);
    }

    bool ResumeRenderPassCallback(void *userData)
    {
        auto *rpe = static_cast<WGPURenderPassEncoder>(userData);
        if (!rpe)
            return false;

        if (rpe->occlusionQueryActive && rpe->occlusionQueryPaused)
        {
            pe::QueryPoolDesc desc{};
            desc.type = PE_QUERY_TYPE_OCCLUSION;
            desc.count = 1;
            desc.name = "WebGPUOcclusionContinuation";

            pe::QueryPool *contPool = nullptr;
            try
            {
                contPool = pe::QueryPool::Create(desc);
            }
            catch (...)
            {
                contPool = nullptr;
            }

            if (!contPool)
            {
                FailPassWithError(rpe,
                                  WGPUErrorType_OutOfMemory,
                                  "Vulkan occlusion query continuation pool allocation failed");
                return false;
            }

            if (!rpe->parent || !rpe->occlusionQuerySet)
            {
                pe::QueryPool::Destroy(contPool);
                FailPassWithError(rpe,
                                  WGPUErrorType_Internal,
                                  "Vulkan render pass missing parent or occlusion query set");
                return false;
            }

            rpe->cmd->ResetQueryPool(contPool, 0, 1);
            rpe->parent->RecordQueryContinuation(rpe->occlusionQuerySet,
                                                 rpe->activeOcclusionIndex,
                                                 contPool);

            OpenRenderingIfNeeded(rpe, false);
            rpe->cmd->BeginQuery(contPool, 0);
            rpe->activeOcclusionPool = contPool;
            rpe->activeOcclusionPoolSlot = 0;
            rpe->occlusionQueryPaused = false;
            return true;
        }

        OpenRenderingIfNeeded(rpe, false);
        return true;
    }

    void ConfigureRenderPassIndirectCallbacks(WGPURenderPassEncoder rpe,
                                              pwgpu::WebGPUBindingCache &cache)
    {
        cache.suspendRenderPass = &SuspendRenderPassCallback;
        cache.resumeRenderPass = &ResumeRenderPassCallback;
        cache.renderPassUserData = rpe;
    }

    bool RenderingActive(WGPURenderPassEncoder rpe, const char *apiName)
    {
        if (!PassOpen(rpe, apiName))
            return false;
        return true;
    }

    bool LayoutsEqual(const std::vector<WGPUTextureFormat> &a, WGPUTextureFormat aDsFormat, uint32_t aSc,
                      const std::vector<WGPUTextureFormat> &b, WGPUTextureFormat bDsFormat, uint32_t bSc)
    {
        if (aDsFormat != bDsFormat || aSc != bSc)
            return false;
        size_t aLen = a.size(), bLen = b.size();
        while (aLen > 0 && a[aLen - 1] == WGPUTextureFormat_Undefined)
            --aLen;
        while (bLen > 0 && b[bLen - 1] == WGPUTextureFormat_Undefined)
            --bLen;
        if (aLen != bLen)
            return false;
        for (size_t i = 0; i < aLen; i++)
        {
            if (a[i] != b[i])
                return false;
        }
        return true;
    }

    PeBarrierAccess BufferAccessForUsage(pwgpu::BufferUsageKind kind)
    {
        switch (kind)
        {
        case pwgpu::BufferUsageKind::Constant:
            return PE_ACCESS_UNIFORM_READ;
        case pwgpu::BufferUsageKind::StorageRead:
            return PE_ACCESS_SHADER_STORAGE_READ;
        case pwgpu::BufferUsageKind::Storage:
            return PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
        default:
            return PE_ACCESS_NONE;
        }
    }

    PeBarrierAccess TextureAccessForUsage(pwgpu::SubresourceUsageKind kind)
    {
        switch (kind)
        {
        case pwgpu::SubresourceUsageKind::Sampled:
            return PE_ACCESS_SHADER_SAMPLED_READ;
        case pwgpu::SubresourceUsageKind::ReadOnlyStorage:
            return PE_ACCESS_SHADER_STORAGE_READ;
        case pwgpu::SubresourceUsageKind::WriteOnlyStorage:
            return PE_ACCESS_SHADER_STORAGE_WRITE;
        case pwgpu::SubresourceUsageKind::ReadWriteStorage:
            return PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
        default:
            return PE_ACCESS_NONE;
        }
    }

    PeImageLayout TextureLayoutForUsage(pwgpu::SubresourceUsageKind kind)
    {
        return kind == pwgpu::SubresourceUsageKind::Sampled
                   ? PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                   : PE_IMAGE_LAYOUT_GENERAL;
    }

    void AppendBufferUsageBarrier(WGPUBufferImpl *buffer, uint8_t mask,
                                  std::vector<pe::BufferBarrierInfo> &bufferBarriers)
    {
        if (!buffer || !buffer->peBuffer)
            return;

        pe::BufferBarrierInfo barrier{};
        barrier.buffer = buffer->peBuffer;

        if (mask & static_cast<uint8_t>(pwgpu::BufferUsageKind::Storage))
        {
            barrier.stageMask |= PE_STAGE_ALL_GRAPHICS;
            barrier.accessMask |= PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
        }
        if (mask & static_cast<uint8_t>(pwgpu::BufferUsageKind::StorageRead))
        {
            barrier.stageMask |= PE_STAGE_ALL_GRAPHICS;
            barrier.accessMask |= PE_ACCESS_SHADER_STORAGE_READ;
        }
        if (mask & static_cast<uint8_t>(pwgpu::BufferUsageKind::Constant))
        {
            barrier.stageMask |= PE_STAGE_ALL_GRAPHICS;
            barrier.accessMask |= PE_ACCESS_UNIFORM_READ;
        }
        if (mask & static_cast<uint8_t>(pwgpu::BufferUsageKind::Input))
        {
            if (buffer->usage & WGPUBufferUsage_Indirect)
            {
                barrier.stageMask |= PE_STAGE_DRAW_INDIRECT;
                barrier.accessMask |= PE_ACCESS_INDIRECT_COMMAND_READ;
            }
            if (buffer->usage & WGPUBufferUsage_Index)
            {
                barrier.stageMask |= PE_STAGE_INDEX_INPUT;
                barrier.accessMask |= PE_ACCESS_INDEX_READ;
            }
            if (buffer->usage & WGPUBufferUsage_Vertex)
            {
                barrier.stageMask |= PE_STAGE_VERTEX_ATTRIBUTE_INPUT;
                barrier.accessMask |= PE_ACCESS_VERTEX_ATTRIBUTE_READ;
            }
        }

        if (barrier.stageMask && barrier.accessMask)
            bufferBarriers.push_back(barrier);
    }

    void AppendUsageScopeBarriers(const pwgpu::UsageScope &scope,
                                  std::vector<pe::ImageBarrierInfo> &imageBarriers,
                                  std::vector<pe::BufferBarrierInfo> &bufferBarriers)
    {
        for (const auto &entry : scope.map)
        {
            const auto &key = entry.first;
            auto *texture = key.texture;
            if (!texture || !texture->image)
                continue;

            const PeBarrierAccess access = TextureAccessForUsage(entry.second);
            if (!access)
                continue;

            pe::ImageBarrierInfo barrier{};
            barrier.image = texture->image;
            barrier.stageFlags = PE_STAGE_ALL_GRAPHICS;
            barrier.accessMask = access;
            barrier.layout = TextureLayoutForUsage(entry.second);
            barrier.baseMipLevel = key.mip;
            barrier.mipLevels = 1;
            barrier.baseArrayLayer =
                (texture->dimension == WGPUTextureDimension_3D) ? 0u : key.layer;
            barrier.arrayLayers = 1;
            imageBarriers.push_back(barrier);
        }

        for (const auto &entry : scope.bufferMap)
            AppendBufferUsageBarrier(entry.first, entry.second, bufferBarriers);
    }

    void AppendBindGroupBarriers(WGPUBindGroupImpl *bg,
                                 std::vector<pe::ImageBarrierInfo> &imageBarriers,
                                 std::vector<pe::BufferBarrierInfo> &bufferBarriers)
    {
        for (const auto &use : bg->textureUses)
        {
            if (!use.view || !use.view->texture || !use.view->texture->image)
                continue;
            if (use.kind == pwgpu::SubresourceUsageKind::Sampled &&
                pwgpu::TextureViewNeedsDx12SliceShadowSync(use.view))
                continue;

            pe::ImageBarrierInfo barrier{};
            barrier.image = use.view->texture->image;
            barrier.stageFlags = PE_STAGE_ALL_GRAPHICS;
            barrier.accessMask = TextureAccessForUsage(use.kind);
            barrier.layout = TextureLayoutForUsage(use.kind);
            barrier.baseMipLevel = use.view->baseMipLevel;
            barrier.mipLevels = use.view->mipLevelCount;
            barrier.baseArrayLayer = use.view->baseArrayLayer;
            barrier.arrayLayers = use.view->arrayLayerCount;
            imageBarriers.push_back(barrier);
        }

        for (const auto &use : bg->bufferUses)
        {
            if (!use.buffer || !use.buffer->peBuffer)
                continue;

            pe::BufferBarrierInfo barrier{};
            barrier.buffer = use.buffer->peBuffer;
            barrier.stageMask = PE_STAGE_ALL_GRAPHICS;
            barrier.accessMask = BufferAccessForUsage(use.kind);
            bufferBarriers.push_back(barrier);
        }
    }

    // Mirrors the skip rules of the backend barrier recorders (same state, or
    // read-after-read) against the resource track info they update, so a
    // rebinding that needs no barrier does not suspend the rendering scope.
    bool BindGroupNeedsBarriers(WGPUBindGroupImpl *bg)
    {
        for (const auto &use : bg->textureUses)
        {
            if (!use.view || !use.view->texture || !use.view->texture->image)
                continue;
            if (use.kind == pwgpu::SubresourceUsageKind::Sampled &&
                pwgpu::TextureViewNeedsDx12SliceShadowSync(use.view))
                continue;
            pe::Image *image = use.view->texture->image;
            const PeImageLayout layout = TextureLayoutForUsage(use.kind);
            const PeAccessFlags access = TextureAccessForUsage(use.kind);
            const bool is3D = use.view->texture->dimension == WGPUTextureDimension_3D;
            const uint32_t baseLayer = is3D ? 0u : use.view->baseArrayLayer;
            const uint32_t layerCount = is3D ? 1u : use.view->arrayLayerCount;
            for (uint32_t layer = baseLayer; layer < baseLayer + layerCount; ++layer)
            {
                for (uint32_t mip = use.view->baseMipLevel;
                     mip < use.view->baseMipLevel + use.view->mipLevelCount; ++mip)
                {
                    const pe::ImageTrackInfo &cur = image->GetCurrentInfo(layer, mip);
                    const bool sameState = cur.layout == layout &&
                                           cur.stageFlags == PE_STAGE_ALL_GRAPHICS &&
                                           cur.accessMask == access;
                    if (!(sameState && IsReadOnlyAccess(access)))
                        return true;
                }
            }
        }
        for (const auto &use : bg->bufferUses)
        {
            if (!use.buffer || !use.buffer->peBuffer)
                continue;
            const pe::BufferTrackInfo &cur = use.buffer->peBuffer->GetTrackInfo();
            const PeAccessFlags access = BufferAccessForUsage(use.kind);
            const bool sameState = cur.stageMask == PE_STAGE_ALL_GRAPHICS &&
                                   cur.accessMask == access;
            if (!(sameState && IsReadOnlyAccess(access)))
                return true;
        }
        return false;
    }

    bool UsageScopeNeedsBarriers(const pwgpu::UsageScope &scope)
    {
        for (const auto &entry : scope.map)
        {
            const auto &key = entry.first;
            auto *texture = key.texture;
            if (!texture || !texture->image)
                continue;

            const PeBarrierAccess access = TextureAccessForUsage(entry.second);
            if (!access)
                continue;

            const PeImageLayout layout = TextureLayoutForUsage(entry.second);
            const uint32_t layer =
                (texture->dimension == WGPUTextureDimension_3D) ? 0u : key.layer;
            const pe::ImageTrackInfo &cur = texture->image->GetCurrentInfo(layer, key.mip);
            const bool sameState = cur.layout == layout &&
                                   cur.stageFlags == PE_STAGE_ALL_GRAPHICS &&
                                   cur.accessMask == access;
            if (!(sameState && IsReadOnlyAccess(access)))
                return true;
        }

        std::vector<pe::BufferBarrierInfo> barriers;
        for (const auto &entry : scope.bufferMap)
        {
            barriers.clear();
            AppendBufferUsageBarrier(entry.first, entry.second, barriers);
            for (const auto &barrier : barriers)
            {
                const pe::BufferTrackInfo &cur = barrier.buffer->GetTrackInfo();
                const bool sameState = cur.stageMask == barrier.stageMask &&
                                       cur.accessMask == barrier.accessMask;
                if (!(sameState && IsReadOnlyAccess(barrier.accessMask)))
                    return true;
            }
        }

        return false;
    }

    // Vertex, index and indirect buffers are read outside bind groups, so each use
    // records its own barrier: pending until the scope opens, or by suspending it.
    bool EmitInputBufferBarrier(WGPURenderPassEncoder rpe, WGPUBuffer buffer)
    {
        if (!rpe || !rpe->cmd)
            return true;

        std::vector<pe::BufferBarrierInfo> barriers;
        AppendBufferUsageBarrier(buffer, static_cast<uint8_t>(pwgpu::BufferUsageKind::Input), barriers);
        if (barriers.empty())
            return true;

        // Input access is read-only, so an unchanged state needs no barrier.
        const pe::BufferTrackInfo &cur = buffer->peBuffer->GetTrackInfo();
        const bool sameState = cur.stageMask == barriers[0].stageMask &&
                               cur.accessMask == barriers[0].accessMask;
        if (sameState)
            return true;

#if defined(PE_WIN32)
        if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12)
        {
            rpe->cmd->BufferBarriers(barriers);
            pe::Dx12CommandBufferImpl::From(rpe->cmd)->FlushBarriers();
            return true;
        }
#endif

        if (rpe->occlusionQueryActive)
        {
            SuspendRenderPassCallback(rpe);
            rpe->cmd->BufferBarriers(barriers);
            if (!ResumeRenderPassCallback(rpe))
                return false;

            return true;
        }

        SuspendRendering(rpe);
        rpe->cmd->BufferBarriers(barriers);
        return true;
    }

    void CollectBindGroupBarriers(WGPURenderPassEncoder rpe,
                                  std::vector<pe::ImageBarrierInfo> &imageBarriers,
                                  std::vector<pe::BufferBarrierInfo> &bufferBarriers)
    {
        if (!rpe)
            return;

        for (size_t i = 0; i < rpe->currentBindGroups.size(); ++i)
        {
            WGPUBindGroupImpl *bg = rpe->currentBindGroups[i];
            if (!bg || bg->invalid)
                continue;

            // Still outside the rendering scope: zero what the pass would read uninitialized.
            LazyInitBindGroupTextures(rpe->cmd, bg);
            SyncBindGroupDx12SliceShadows(rpe->cmd, bg);
            AppendBindGroupBarriers(bg, imageBarriers, bufferBarriers);
        }
    }

    bool EmitBindGroupBarriersIfNeeded(pe::CommandBuffer *cmd, WGPUBindGroupImpl *bg)
    {
        if (!BindGroupNeedsBarriers(bg))
            return false;

        std::vector<pe::ImageBarrierInfo> imageBarriers;
        std::vector<pe::BufferBarrierInfo> bufferBarriers;
        AppendBindGroupBarriers(bg, imageBarriers, bufferBarriers);

        if (!bufferBarriers.empty())
            cmd->BufferBarriers(bufferBarriers);

        if (!imageBarriers.empty())
            cmd->ImageBarriers(imageBarriers);

        return !bufferBarriers.empty() || !imageBarriers.empty();
    }

    // Groups bound (or becoming active on a pipeline switch) after the rendering
    // scope opened missed the deferred barrier batch; lazy-init and emit their
    // barriers now. On Vulkan, active occlusion queries are paused across the
    // scope break and resumed via continuation pools.
    bool PrepareMidPassBindGroup(WGPURenderPassEncoder rpe, WGPUBindGroupImpl *bg)
    {
        if (!rpe || !rpe->bindGroupBarriersEmitted || !bg || bg->invalid)
            return true;

        const bool hasSliceShadows = BindGroupHasDx12SliceShadows(bg);
        const bool groupNeedsWork = BindGroupNeedsBarriers(bg) ||
                                    BindGroupHasUninitializedTextures(bg) ||
                                    hasSliceShadows;
        if (!groupNeedsWork)
            return true;

#if defined(PE_WIN32)
        if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12)
        {
            LazyInitBindGroupTextures(rpe->cmd, bg);

            if (hasSliceShadows)
                SyncBindGroupDx12SliceShadows(rpe->cmd, bg);

            if (EmitBindGroupBarriersIfNeeded(rpe->cmd, bg))
                pe::Dx12CommandBufferImpl::From(rpe->cmd)->FlushBarriers();

            if (rpe->renderingActive)
                RestoreDx12ActiveAttachmentStates(rpe);

            return true;
        }
#endif

        if (rpe->occlusionQueryActive)
            SuspendRenderPassCallback(rpe);
        else
            SuspendRendering(rpe);

        LazyInitBindGroupTextures(rpe->cmd, bg);
        EmitBindGroupBarriersIfNeeded(rpe->cmd, bg);

        if (rpe->occlusionQueryActive && !ResumeRenderPassCallback(rpe))
            return false;

        return true;
    }

#if defined(PE_WIN32)
    void PrepareDx12BundleResources(WGPURenderPassEncoder rpe, WGPURenderBundleImpl *bundle)
    {
        if (!rpe || !rpe->cmd || !bundle)
            return;

        std::vector<pe::ImageBarrierInfo> dx12ImageBarriers;
        std::vector<pe::BufferBarrierInfo> dx12BufferBarriers;
        bool touchedTextureState = false;

        for (auto *bg : bundle->retainedBindGroups)
        {
            if (!bg || bg->invalid)
                continue;

            if (BindGroupHasUninitializedTextures(bg))
                touchedTextureState = true;

            LazyInitBindGroupTextures(rpe->cmd, bg);

            if (BindGroupHasDx12SliceShadows(bg))
            {
                SyncBindGroupDx12SliceShadows(rpe->cmd, bg);
                touchedTextureState = true;
            }

            if (BindGroupNeedsBarriers(bg))
                AppendBindGroupBarriers(bg, dx12ImageBarriers, dx12BufferBarriers);
        }

        if (!dx12BufferBarriers.empty() || UsageScopeNeedsBarriers(bundle->usageScope))
        {
            for (const auto &entry : bundle->usageScope.bufferMap)
            {
                if (entry.second & static_cast<uint8_t>(pwgpu::BufferUsageKind::Input))
                    AppendBufferUsageBarrier(entry.first, entry.second, dx12BufferBarriers);
            }
        }

        if (!dx12BufferBarriers.empty())
            rpe->cmd->BufferBarriers(dx12BufferBarriers);

        if (!dx12ImageBarriers.empty())
            rpe->cmd->ImageBarriers(dx12ImageBarriers);

        if (!dx12BufferBarriers.empty() || !dx12ImageBarriers.empty())
            pe::Dx12CommandBufferImpl::From(rpe->cmd)->FlushBarriers();

        if (rpe->renderingActive && (touchedTextureState || !dx12ImageBarriers.empty()))
            RestoreDx12ActiveAttachmentStates(rpe);
    }
#endif
} // namespace

extern "C"
{

    void wgpuRenderPassEncoderAddRef(WGPURenderPassEncoder rpe)
    {
        if (rpe)
            rpe->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuRenderPassEncoderRelease(WGPURenderPassEncoder rpe)
    {
        if (!rpe)
            return;
        if (rpe->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            for (auto *p : rpe->retainedPipelines)
                wgpuRenderPipelineRelease(p);
            for (auto *bg : rpe->retainedBindGroups)
                ReleaseRecordedBindGroup(bg);
            for (auto *rb : rpe->retainedBundles)
                wgpuRenderBundleRelease(rb);
            for (auto *v : rpe->retainedViews)
                wgpuTextureViewRelease(v);
            for (auto *buf : rpe->usedBuffers)
                wgpuBufferRelease(buf);
            for (auto *sv : rpe->ownedSliceViews)
                pe::ImageView::Destroy(sv);
            if (rpe->timestampQuerySet)
                wgpuQuerySetRelease(rpe->timestampQuerySet);
            if (rpe->occlusionQuerySet)
                wgpuQuerySetRelease(rpe->occlusionQuerySet);
            if (rpe->parent)
                wgpuCommandEncoderRelease(rpe->parent);
            delete rpe;
        }
    }

    void wgpuRenderPassEncoderSetPipeline(WGPURenderPassEncoder rpe, WGPURenderPipeline pipeline)
    {
        if (!PassOpen(rpe, "wgpuRenderPassEncoderSetPipeline"))
            return;
        if (!pipeline || pipeline->invalid || pipeline->backendPipeline == 0)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetPipeline: pipeline is null or invalid");
            rpe->invalid = true;
            return;
        }

        if (pipeline->device != rpe->device)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetPipeline: pipeline was created by a "
                                 "different device than the render pass encoder");
            rpe->invalid = true;
            return;
        }
        if (!LayoutsEqual(rpe->colorFormats, rpe->depthStencilFormat, rpe->sampleCount,
                          pipeline->colorFormats, pipeline->depthStencilFormat, pipeline->sampleCount))
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetPipeline: pipeline render targets layout "
                                 "does not match render pass layout "
                                 "(colorFormats/depthStencilFormat/sampleCount mismatch)");
            rpe->invalid = true;
            return;
        }
        if (pipeline->writesDepth && rpe->depthReadOnly)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetPipeline: pipeline writesDepth is true "
                                 "but render pass depthReadOnly is true");
            rpe->invalid = true;
            return;
        }
        if (pipeline->writesStencil && rpe->stencilReadOnly)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetPipeline: pipeline writesStencil is true "
                                 "but render pass stencilReadOnly is true");
            rpe->invalid = true;
            return;
        }

        rpe->pipeline = pipeline;
        rpe->bindingStateInvalidated = false;

        wgpuRenderPipelineAddRef(pipeline);
        rpe->retainedPipelines.push_back(pipeline);

        if (!pwgpu::BindWebGPURenderPipeline(rpe->cmd, pipeline, &rpe->bindingCache))
        {
            rpe->invalid = true;
            return;
        }

        if (rpe->bindGroupBarriersEmitted && pipeline->layout)
        {
            const auto &bgls = pipeline->layout->bindGroupLayouts;
            for (size_t i = 0; i < rpe->currentBindGroups.size() && i < bgls.size(); ++i)
            {
                if (!bgls[i])
                    continue;

                WGPUBindGroupImpl *bg = rpe->currentBindGroups[i];
                if (!bg || bg->invalid)
                    continue;

                if (BglGroupEquivalent(bg->layout, bgls[i]) && !PrepareMidPassBindGroup(rpe, bg))
                    return;
            }
        }

        if (pipeline->layout &&
            !pwgpu::RebindWebGPUCompatibleBindGroups(
                rpe->cmd, pwgpu::PipelineBindingPoint::Render,
                pipeline->layout, rpe->currentBindGroups, &rpe->currentDynamicOffsets,
                &rpe->bindingCache))
        {
            FailPassFromBindingCache(rpe, rpe->bindingCache);
            return;
        }

        BindStoredVertexBuffers(rpe);
    }

    void wgpuRenderPassEncoderSetBindGroup(WGPURenderPassEncoder rpe, uint32_t groupIndex,
                                           WGPUBindGroup group,
                                           size_t dynamicOffsetCount, uint32_t const *dynamicOffsets)
    {
        if (!PassOpen(rpe, "wgpuRenderPassEncoderSetBindGroup"))
            return;

        if (rpe->device && groupIndex >= rpe->device->limits.maxBindGroups)
        {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "wgpuRenderPassEncoderSetBindGroup: index (%u) must be < "
                          "maxBindGroups (%u)",
                          groupIndex, rpe->device->limits.maxBindGroups);
            ReportPassValidation(rpe, buf);
            rpe->invalid = true;
            return;
        }

        if (group)
        {
            if (group->device != rpe->device)
            {
                ReportPassValidation(rpe,
                                     "wgpuRenderPassEncoderSetBindGroup: bindGroup is not valid "
                                     "to use with this encoder (cross-device)");
                rpe->invalid = true;
                return;
            }
            if (group->invalid)
            {
                if (group->invalidFromDestroyedResource)
                {
                    // §3.3: defer to queue.submit, don't fire at finish.
                    rpe->deferredResourceError = true;
                }
                else
                {
                    ReportPassValidation(
                        rpe,
                        "wgpuRenderPassEncoderSetBindGroup: bindGroup is not valid "
                        "to use with this encoder (invalid bindGroup)");
                    rpe->invalid = true;
                }
                return;
            }
        }

        if (group)
        {
            for (auto &use : group->textureUses)
            {
                std::string err;
                if (!rpe->usageScope.AddView(use.view, use.kind, err))
                    rpe->usageScopeValid = false;
            }
            for (auto &use : group->bufferUses)
            {
                std::string err;
                if (!rpe->usageScope.AddBuffer(use.buffer, use.kind, err))
                    rpe->usageScopeValid = false;
            }
            RetainRecordedBindGroup(group);
            rpe->retainedBindGroups.push_back(group);
        }

        if (rpe->device && groupIndex < rpe->device->limits.maxBindGroups)
        {
            if (rpe->currentBindGroups.size() <= groupIndex)
                rpe->currentBindGroups.resize(groupIndex + 1, nullptr);
            rpe->currentBindGroups[groupIndex] = group;
            if (rpe->currentDynamicOffsets.size() <= groupIndex)
                rpe->currentDynamicOffsets.resize(groupIndex + 1);
            if (dynamicOffsetCount > 0 && dynamicOffsets)
                rpe->currentDynamicOffsets[groupIndex].assign(
                    dynamicOffsets, dynamicOffsets + dynamicOffsetCount);
            else
                rpe->currentDynamicOffsets[groupIndex].clear();
        }

        if (group && group->layout)
        {
            if (static_cast<uint32_t>(dynamicOffsetCount) != group->layout->dynamicOffsetCount)
            {
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                              "wgpuRenderPassEncoderSetBindGroup: dynamicOffsetCount (%zu) does not match "
                              "bind group layout dynamicOffsetCount (%u)",
                              dynamicOffsetCount, group->layout->dynamicOffsetCount);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return;
            }
            if (dynamicOffsetCount > 0 && !dynamicOffsets)
            {
                ReportPassValidation(rpe,
                                     "wgpuRenderPassEncoderSetBindGroup: dynamicOffsets is null but "
                                     "dynamicOffsetCount > 0");
                rpe->invalid = true;
                return;
            }
            if (rpe->device && dynamicOffsetCount > 0 && dynamicOffsets)
            {
                std::vector<const WGPUBindGroupLayoutEntryResolved *> dynLayoutEntries;
                for (auto &e : group->layout->entries)
                    if (e.buffer.hasDynamicOffset)
                        dynLayoutEntries.push_back(&e);
                std::sort(dynLayoutEntries.begin(), dynLayoutEntries.end(),
                          [](auto *a, auto *b)
                          { return a->binding < b->binding; });
                for (uint32_t i = 0; i < dynamicOffsetCount && i < dynLayoutEntries.size() &&
                                     i < group->dynamicBindings.size();
                     ++i)
                {
                    uint32_t offset = dynamicOffsets[i];
                    auto &dyn = group->dynamicBindings[i];
                    bool isUniform = dynLayoutEntries[i]->buffer.type == WGPUBufferBindingType_Uniform;
                    uint32_t align = isUniform ? rpe->device->limits.minUniformBufferOffsetAlignment
                                               : rpe->device->limits.minStorageBufferOffsetAlignment;
                    if (align > 0 && offset % align != 0)
                    {
                        char buf[192];
                        std::snprintf(buf, sizeof(buf),
                                      "wgpuRenderPassEncoderSetBindGroup: dynamicOffsets[%u]=%u is not a "
                                      "multiple of %s (%u) for binding %u",
                                      i, offset,
                                      isUniform ? "minUniformBufferOffsetAlignment"
                                                : "minStorageBufferOffsetAlignment",
                                      align, dynLayoutEntries[i]->binding);
                        ReportPassValidation(rpe, buf);
                        rpe->invalid = true;
                        return;
                    }
                    if (dyn.buffer)
                    {
                        uint64_t bufSize = dyn.buffer->size;
                        uint64_t effOffset = dyn.baseOffset + static_cast<uint64_t>(offset);
                        if (effOffset > bufSize || dyn.bindingSize > bufSize - effOffset)
                        {
                            char buf[224];
                            std::snprintf(buf, sizeof(buf),
                                          "wgpuRenderPassEncoderSetBindGroup: dynamicOffsets[%u]=%u "
                                          "exceeds buffer bounds for binding %u "
                                          "(baseOffset=%llu, bindingSize=%llu, bufferSize=%llu)",
                                          i, offset, dyn.binding,
                                          (unsigned long long)dyn.baseOffset,
                                          (unsigned long long)dyn.bindingSize,
                                          (unsigned long long)bufSize);
                            ReportPassValidation(rpe, buf);
                            rpe->invalid = true;
                            return;
                        }
                    }
                }
            }
        }

        if (!PrepareMidPassBindGroup(rpe, group))
            return;

        if (!rpe->pipeline || !rpe->pipeline->layout)
            return;

        if (!HasBindGroupDescriptor(group))
            return;

        auto &bgls = rpe->pipeline->layout->bindGroupLayouts;
        if (groupIndex >= bgls.size() || !bgls[groupIndex])
            return;
        if (!BglGroupEquivalent(group->layout, bgls[groupIndex]))
            return;

        pwgpu::BindWebGPUBindGroup(rpe->cmd, pwgpu::PipelineBindingPoint::Render,
                                   rpe->pipeline->layout, groupIndex, group,
                                   dynamicOffsetCount, dynamicOffsets, &rpe->bindingCache);
        if (rpe->bindingCache.allocationFailed)
            FailPassFromBindingCache(rpe, rpe->bindingCache);
    }

    void wgpuRenderPassEncoderSetVertexBuffer(WGPURenderPassEncoder rpe, uint32_t slot,
                                              WGPUBuffer buffer, uint64_t offset, uint64_t size)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderSetVertexBuffer"))
            return;

        if (rpe->device && slot >= rpe->device->limits.maxVertexBuffers)
        {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "wgpuRenderPassEncoderSetVertexBuffer: slot (%u) must be < "
                          "maxVertexBuffers (%u)",
                          slot, rpe->device->limits.maxVertexBuffers);
            ReportPassValidation(rpe, buf);
            rpe->invalid = true;
            return;
        }
        if (offset % 4u != 0u)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetVertexBuffer: offset must be a "
                                 "multiple of 4");
            rpe->invalid = true;
            return;
        }
        uint64_t bufferSize = buffer ? buffer->size : 0u;
        if (size == WGPU_WHOLE_SIZE)
            size = (offset > bufferSize) ? 0u : (bufferSize - offset);
        if (offset > bufferSize || size > bufferSize - offset)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetVertexBuffer: offset + size "
                                 "exceeds buffer size");
            rpe->invalid = true;
            return;
        }

        if (!buffer)
        {
            if (slot < rpe->boundVertexBuffers.size())
                rpe->boundVertexBuffers[slot] = {};
            return;
        }

        if (buffer->device != rpe->device || buffer->invalid)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetVertexBuffer: buffer is not valid "
                                 "to use with this encoder (cross-device or invalid buffer)");
            rpe->invalid = true;
            return;
        }
        if (!(buffer->usage & WGPUBufferUsage_Vertex))
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetVertexBuffer: buffer usage must "
                                 "contain VERTEX");
            rpe->invalid = true;
            return;
        }

        if (rpe->boundVertexBuffers.size() <= slot)
            rpe->boundVertexBuffers.resize(slot + 1);
        rpe->boundVertexBuffers[slot].bound = true;
        rpe->boundVertexBuffers[slot].buffer = buffer;
        rpe->boundVertexBuffers[slot].offset = offset;
        rpe->boundVertexBuffers[slot].size = size;

        {
            std::string err;
            if (!rpe->usageScope.AddBuffer(buffer, pwgpu::BufferUsageKind::Input, err))
                rpe->usageScopeValid = false;
        }

        // Destroyed buffer defers to queue.submit() per spec.
        if (buffer->internalState == BufferInternalState::Destroyed || !buffer->peBuffer)
        {
            wgpuBufferAddRef(buffer);
            rpe->usedBuffers.push_back(buffer);
            return;
        }

        if (!EmitInputBufferBarrier(rpe, buffer))
            return;

        if (rpe->pipeline &&
            slot < rpe->pipeline->vertexBufferLayouts.size() &&
            rpe->pipeline->vertexBufferLayouts[slot].used)
        {
            const uint32_t stride =
                static_cast<uint32_t>(rpe->pipeline->vertexBufferLayouts[slot].arrayStride);
            pwgpu::BindWebGPUVertexBuffer(
                rpe->cmd,
                buffer->peBuffer,
                static_cast<size_t>(offset),
                slot,
                1,
                &rpe->bindingCache,
                stride,
                size);
        }
        wgpuBufferAddRef(buffer);
        rpe->usedBuffers.push_back(buffer);
    }

    void wgpuRenderPassEncoderSetIndexBuffer(WGPURenderPassEncoder rpe, WGPUBuffer buffer,
                                             WGPUIndexFormat format, uint64_t offset, uint64_t size)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderSetIndexBuffer"))
            return;

        if (!buffer)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetIndexBuffer: buffer is null");
            rpe->invalid = true;
            return;
        }
        if (buffer->device != rpe->device || buffer->invalid)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetIndexBuffer: buffer is not valid "
                                 "to use with this encoder (cross-device or invalid buffer)");
            rpe->invalid = true;
            return;
        }
        if (!(buffer->usage & WGPUBufferUsage_Index))
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetIndexBuffer: buffer usage must "
                                 "contain INDEX");
            rpe->invalid = true;
            return;
        }
        if (format != WGPUIndexFormat_Uint16 && format != WGPUIndexFormat_Uint32)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetIndexBuffer: indexFormat must be "
                                 "Uint16 or Uint32");
            rpe->invalid = true;
            return;
        }
        uint32_t indexSize = (format == WGPUIndexFormat_Uint16) ? 2u : 4u;
        if (offset % indexSize != 0u)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetIndexBuffer: offset must be a "
                                 "multiple of indexFormat byte size");
            rpe->invalid = true;
            return;
        }
        uint64_t boundSize = size;
        if (boundSize == WGPU_WHOLE_SIZE)
            boundSize = (offset > buffer->size) ? 0u : (buffer->size - offset);
        if (offset > buffer->size || boundSize > buffer->size - offset)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderSetIndexBuffer: offset + size "
                                 "exceeds buffer size");
            rpe->invalid = true;
            return;
        }

        rpe->indexBuffer = buffer;
        rpe->indexFormat = format;
        rpe->indexBufferSize = boundSize;

        {
            std::string err;
            if (!rpe->usageScope.AddBuffer(buffer, pwgpu::BufferUsageKind::Input, err))
                rpe->usageScopeValid = false;
        }

        if (buffer->internalState == BufferInternalState::Destroyed || !buffer->peBuffer)
        {
            wgpuBufferAddRef(buffer);
            rpe->usedBuffers.push_back(buffer);
            return;
        }

        if (!EmitInputBufferBarrier(rpe, buffer))
            return;

        pwgpu::BindWebGPUIndexBuffer(
            rpe->cmd, buffer->peBuffer, static_cast<size_t>(offset), pwgpu::ToPeIndexType(format),
            &rpe->bindingCache);
        wgpuBufferAddRef(buffer);
        rpe->usedBuffers.push_back(buffer);
    }

    void wgpuRenderPassEncoderSetImmediates(WGPURenderPassEncoder rpe, uint32_t offset, void const *data, size_t size)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderSetImmediates"))
            return;

        if (!rpe->immediates.Set(rpe->device->limits.maxImmediateSize, offset, data, size))
        {
            ReportPassValidation(rpe, "setImmediates: the range must be 4-byte aligned and within maxImmediateSize");
            rpe->invalid = true;
        }
    }

    // "Validate immediate data" for a draw, then records the data. False (and an invalid pass) when a slot the
    // pipeline's shaders read is unset.
    static bool ApplyImmediates(WGPURenderPassEncoder rpe)
    {
        if (!rpe->immediates.Covers(rpe->pipeline->immediateSlots))
        {
            ReportPassValidation(rpe, "draw: immediate data the pipeline reads has not been set");
            rpe->invalid = true;
            return false;
        }

        pwgpu::PushWebGPUImmediates(
            rpe->cmd, rpe->pipeline->layout, rpe->immediates, false, &rpe->bindingCache);
        return true;
    }

    void wgpuRenderPassEncoderDraw(WGPURenderPassEncoder rpe, uint32_t vertexCount,
                                   uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderDraw"))
            return;
        if (!rpe->pipeline || rpe->bindingStateInvalidated)
        {
            ReportPassValidation(rpe, "draw: no render pipeline is set");
            rpe->invalid = true;
            return;
        }
        if (!ValidateBindGroupCompat(rpe) || !ApplyImmediates(rpe))
            return;
        if (!ValidateDrawVertexState(rpe->pipeline->vertexBufferLayouts, rpe->boundVertexBuffers,
                                     firstVertex, vertexCount, firstInstance, instanceCount, false))
        {
            rpe->invalid = true;
            return;
        }
        rpe->drawCount++;
        OpenRenderingIfNeeded(rpe);
        pwgpu::DrawWebGPU(rpe->cmd, vertexCount, instanceCount, firstVertex, firstInstance);
    }

    void wgpuRenderPassEncoderDrawIndexed(WGPURenderPassEncoder rpe, uint32_t indexCount,
                                          uint32_t instanceCount, uint32_t firstIndex,
                                          int32_t baseVertex, uint32_t firstInstance)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderDrawIndexed"))
            return;

        if (!rpe->pipeline || rpe->bindingStateInvalidated)
        {
            ReportPassValidation(rpe, "draw: no render pipeline is set");
            rpe->invalid = true;
            return;
        }

        const char *indexErr = nullptr;
        if (!ValidateIndexedDrawState(rpe->pipeline, rpe->indexBuffer, rpe->indexFormat, indexErr))
        {
            ReportPassValidation(rpe, indexErr);
            rpe->invalid = true;
            return;
        }

        uint32_t indexSize = (rpe->indexFormat == WGPUIndexFormat_Uint16) ? 2u : 4u;
        uint64_t maxIndices = rpe->indexBufferSize / indexSize;
        uint64_t requiredEnd = static_cast<uint64_t>(firstIndex) + static_cast<uint64_t>(indexCount);
        if (requiredEnd > maxIndices)
        {
            rpe->invalid = true;
            return;
        }

        if (!ValidateBindGroupCompat(rpe) || !ApplyImmediates(rpe))
            return;
        if (!ValidateDrawVertexState(rpe->pipeline->vertexBufferLayouts, rpe->boundVertexBuffers,
                                     0, 0, firstInstance, instanceCount, true))
        {
            rpe->invalid = true;
            return;
        }
        rpe->drawCount++;
        OpenRenderingIfNeeded(rpe);
        pwgpu::DrawIndexedWebGPU(
            rpe->cmd, indexCount, instanceCount, firstIndex, baseVertex, firstInstance);
    }

    void wgpuRenderPassEncoderDrawIndirect(WGPURenderPassEncoder rpe, WGPUBuffer buffer, uint64_t offset)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderDrawIndirect"))
            return;

        if (!buffer)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderDrawIndirect: indirectBuffer is null");
            rpe->invalid = true;
            return;
        }
        if (buffer->device != rpe->device)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderDrawIndirect: indirectBuffer was created by a "
                                 "different device than the render pass encoder");
            rpe->invalid = true;
            return;
        }
        if (buffer->invalid)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderDrawIndirect: indirectBuffer is invalid");
            rpe->invalid = true;
            return;
        }
        if (!(buffer->usage & WGPUBufferUsage_Indirect))
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderDrawIndirect: indirectBuffer.usage does not "
                                 "contain INDIRECT");
            rpe->invalid = true;
            return;
        }
        if (offset % 4u != 0u)
        {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "wgpuRenderPassEncoderDrawIndirect: indirectOffset (%llu) is not a multiple of 4",
                          (unsigned long long)offset);
            ReportPassValidation(rpe, buf);
            rpe->invalid = true;
            return;
        }
        constexpr uint64_t kDrawArgsSize = PE_DRAW_INDIRECT_COMMAND_SIZE;
        if (offset > buffer->size || kDrawArgsSize > buffer->size - offset)
        {
            char buf[224];
            std::snprintf(buf, sizeof(buf),
                          "wgpuRenderPassEncoderDrawIndirect: indirectOffset (%llu) + "
                          "sizeof(indirect draw parameters) (%llu) exceeds indirectBuffer.size (%llu)",
                          (unsigned long long)offset, (unsigned long long)kDrawArgsSize,
                          (unsigned long long)buffer->size);
            ReportPassValidation(rpe, buf);
            rpe->invalid = true;
            return;
        }

        {
            std::string err;
            if (!rpe->usageScope.AddBuffer(buffer, pwgpu::BufferUsageKind::Input, err))
                rpe->usageScopeValid = false;
        }

        if (!rpe->pipeline || rpe->bindingStateInvalidated)
        {
            ReportPassValidation(rpe, "draw: no render pipeline is set");
            rpe->invalid = true;
            return;
        }
        if (!ValidateBindGroupCompat(rpe) || !ApplyImmediates(rpe))
            return;
        if (!ValidateDrawBindPresence(rpe->pipeline->vertexBufferLayouts, rpe->boundVertexBuffers))
        {
            rpe->invalid = true;
            return;
        }
        if (buffer->internalState == BufferInternalState::Destroyed || !buffer->peBuffer)
        {
            wgpuBufferAddRef(buffer);
            rpe->usedBuffers.push_back(buffer);
            return;
        }

        rpe->drawCount++;
        if (!EmitInputBufferBarrier(rpe, buffer))
            return;

        OpenRenderingIfNeeded(rpe);
        ConfigureRenderPassIndirectCallbacks(rpe, rpe->bindingCache);
        if (!pwgpu::DrawIndirectWebGPU(
                rpe->device, rpe->cmd, buffer->peBuffer, offset,
                rpe->parent ? &rpe->parent->retained.nativeBuffers : nullptr,
                &rpe->bindingCache))
        {
            FailPassFromBindingCache(rpe, rpe->bindingCache);
            return;
        }
        wgpuBufferAddRef(buffer);
        rpe->usedBuffers.push_back(buffer);
    }

    void wgpuRenderPassEncoderDrawIndexedIndirect(WGPURenderPassEncoder rpe, WGPUBuffer buffer, uint64_t offset)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderDrawIndexedIndirect"))
            return;

        if (!buffer)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderDrawIndexedIndirect: indirectBuffer is null");
            rpe->invalid = true;
            return;
        }
        if (buffer->device != rpe->device)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderDrawIndexedIndirect: indirectBuffer was created "
                                 "by a different device than the render pass encoder");
            rpe->invalid = true;
            return;
        }
        if (buffer->invalid)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderDrawIndexedIndirect: indirectBuffer is invalid");
            rpe->invalid = true;
            return;
        }
        if (!(buffer->usage & WGPUBufferUsage_Indirect))
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderDrawIndexedIndirect: indirectBuffer.usage does "
                                 "not contain INDIRECT");
            rpe->invalid = true;
            return;
        }
        if (offset % 4u != 0u)
        {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "wgpuRenderPassEncoderDrawIndexedIndirect: indirectOffset (%llu) is not a "
                          "multiple of 4",
                          (unsigned long long)offset);
            ReportPassValidation(rpe, buf);
            rpe->invalid = true;
            return;
        }
        constexpr uint64_t kDrawArgsSize = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        if (offset > buffer->size || kDrawArgsSize > buffer->size - offset)
        {
            char buf[224];
            std::snprintf(buf, sizeof(buf),
                          "wgpuRenderPassEncoderDrawIndexedIndirect: indirectOffset (%llu) + "
                          "sizeof(indirect drawIndexed parameters) (%llu) exceeds indirectBuffer.size "
                          "(%llu)",
                          (unsigned long long)offset, (unsigned long long)kDrawArgsSize,
                          (unsigned long long)buffer->size);
            ReportPassValidation(rpe, buf);
            rpe->invalid = true;
            return;
        }

        {
            std::string err;
            if (!rpe->usageScope.AddBuffer(buffer, pwgpu::BufferUsageKind::Input, err))
                rpe->usageScopeValid = false;
        }

        if (!rpe->pipeline || rpe->bindingStateInvalidated)
        {
            ReportPassValidation(rpe, "draw: no render pipeline is set");
            rpe->invalid = true;
            return;
        }

        const char *indexErr = nullptr;
        if (!ValidateIndexedDrawState(rpe->pipeline, rpe->indexBuffer, rpe->indexFormat, indexErr))
        {
            ReportPassValidation(rpe, indexErr);
            rpe->invalid = true;
            return;
        }

        if (!ValidateBindGroupCompat(rpe) || !ApplyImmediates(rpe))
            return;
        if (!ValidateDrawBindPresence(rpe->pipeline->vertexBufferLayouts, rpe->boundVertexBuffers))
        {
            rpe->invalid = true;
            return;
        }
        if (buffer->internalState == BufferInternalState::Destroyed || !buffer->peBuffer)
        {
            wgpuBufferAddRef(buffer);
            rpe->usedBuffers.push_back(buffer);
            return;
        }

        rpe->drawCount++;
        if (!EmitInputBufferBarrier(rpe, buffer))
            return;

        OpenRenderingIfNeeded(rpe);
        ConfigureRenderPassIndirectCallbacks(rpe, rpe->bindingCache);
        if (!pwgpu::DrawIndexedIndirectWebGPU(
                rpe->device, rpe->cmd, buffer->peBuffer, offset,
                rpe->parent ? &rpe->parent->retained.nativeBuffers : nullptr,
                &rpe->bindingCache))
        {
            FailPassFromBindingCache(rpe, rpe->bindingCache);
            return;
        }
        wgpuBufferAddRef(buffer);
        rpe->usedBuffers.push_back(buffer);
    }

    void wgpuRenderPassEncoderSetViewport(WGPURenderPassEncoder rpe,
                                          float x, float y, float width, float height,
                                          float minDepth, float maxDepth)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderSetViewport"))
            return;

        // §17.2.2: maxViewportRange = maxTextureDimension2D * 2.
        const float maxDim = rpe->device ? static_cast<float>(rpe->device->limits.maxTextureDimension2D) : 0.0f;
        const float maxRange = maxDim * 2.0f;
        if (!(width >= 0.0f && width <= maxDim) || !(height >= 0.0f && height <= maxDim) ||
            !(x >= -maxRange) || !(y >= -maxRange) ||
            !(x + width <= maxRange - 1.0f) || !(y + height <= maxRange - 1.0f) ||
            !(minDepth >= 0.0f && minDepth <= 1.0f) ||
            !(maxDepth >= 0.0f && maxDepth <= 1.0f) ||
            !(minDepth <= maxDepth))
        {
            rpe->invalid = true;
            return;
        }

        rpe->cmd->SetViewport(x, y, width, height, minDepth, maxDepth);
        rpe->dynamicStateChanged = true;
    }

    void wgpuRenderPassEncoderSetScissorRect(WGPURenderPassEncoder rpe,
                                             uint32_t x, uint32_t y, uint32_t width, uint32_t height)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderSetScissorRect"))
            return;

        if (x > rpe->attachmentWidth || width > rpe->attachmentWidth - x ||
            y > rpe->attachmentHeight || height > rpe->attachmentHeight - y)
        {
            rpe->invalid = true;
            return;
        }

        rpe->cmd->SetScissor(static_cast<int32_t>(x), static_cast<int32_t>(y), width, height);
        rpe->dynamicStateChanged = true;
    }

    void wgpuRenderPassEncoderSetBlendConstant(WGPURenderPassEncoder rpe, WGPUColor const *color)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderSetBlendConstant"))
            return;
        if (!color)
            return;

        float constants[4] = {static_cast<float>(color->r), static_cast<float>(color->g),
                              static_cast<float>(color->b), static_cast<float>(color->a)};
        rpe->cmd->SetBlendConstants(constants);
        rpe->dynamicStateChanged = true;
    }

    void wgpuRenderPassEncoderSetStencilReference(WGPURenderPassEncoder rpe, uint32_t reference)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderSetStencilReference"))
            return;

        rpe->cmd->SetStencilReference(reference & kStencilReferenceMask);
        rpe->dynamicStateChanged = true;
    }

    void wgpuRenderPassEncoderBeginOcclusionQuery(WGPURenderPassEncoder rpe, uint32_t queryIndex)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderBeginOcclusionQuery"))
            return;

        if (!rpe->occlusionQuerySet)
        {
            rpe->invalid = true;
            return;
        }
        if (rpe->occlusionQueryActive)
        {
            rpe->invalid = true;
            return;
        }
        if (queryIndex >= rpe->occlusionQuerySet->count)
        {
            rpe->invalid = true;
            return;
        }
        if (rpe->usedOcclusionIndices.count(queryIndex) != 0)
        {
            rpe->invalid = true;
            return;
        }

        rpe->occlusionQueryActive = true;
        rpe->activeOcclusionIndex = queryIndex;
        rpe->activeOcclusionPool = nullptr;
        rpe->activeOcclusionPoolSlot = UINT32_MAX;
        rpe->occlusionQueryPaused = false;
        rpe->usedOcclusionIndices.insert(queryIndex);

        // Reset only this query slot before reuse so slots written by earlier passes or
        // submissions remain intact. Vulkan forbids vkCmdResetQueryPool inside dynamic
        // rendering, so suspend the scope first; DX12 has no reset command.
        if (rpe->occlusionQuerySet->backendQueryPool != 0)
        {
            if (pe::GetRHI().GetApi() != PE_GRAPHICS_API_DX12)
                SuspendRendering(rpe);

            if (pwgpu::ResetWebGPUQuerySet(rpe->cmd, rpe->occlusionQuerySet, queryIndex, 1) &&
                rpe->parent)
                rpe->parent->RecordQueryReset(rpe->occlusionQuerySet, queryIndex, 1);
        }

        OpenRenderingIfNeeded(rpe);
        if (rpe->occlusionQuerySet->backendQueryPool != 0 &&
            pwgpu::BeginWebGPUOcclusionQuery(rpe->cmd, rpe->occlusionQuerySet, queryIndex))
        {
            rpe->activeOcclusionPool = rpe->occlusionQuerySet->backendQueryPool;
            rpe->activeOcclusionPoolSlot = queryIndex;
            rpe->occlusionQueryPaused = false;

            if (rpe->parent)
                rpe->parent->RecordQueryWrite(rpe->occlusionQuerySet, queryIndex);
        }
    }

    void wgpuRenderPassEncoderEndOcclusionQuery(WGPURenderPassEncoder rpe)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderEndOcclusionQuery"))
            return;

        if (!rpe->occlusionQueryActive)
        {
            rpe->invalid = true;
            return;
        }

        pe::QueryPool *activePool = rpe->activeOcclusionPool;
        const uint32_t activeSlot = rpe->activeOcclusionPoolSlot;
        const bool wasPaused = rpe->occlusionQueryPaused;

        rpe->occlusionQueryActive = false;
        rpe->activeOcclusionIndex = UINT32_MAX;
        rpe->activeOcclusionPool = nullptr;
        rpe->activeOcclusionPoolSlot = UINT32_MAX;
        rpe->occlusionQueryPaused = false;

        if (!wasPaused && activePool && activeSlot != UINT32_MAX)
            rpe->cmd->EndQuery(activePool, activeSlot);
    }

    void wgpuRenderPassEncoderExecuteBundles(WGPURenderPassEncoder rpe,
                                             size_t bundleCount, WGPURenderBundle const *bundles)
    {
        if (!RenderingActive(rpe, "wgpuRenderPassEncoderExecuteBundles"))
            return;
        if (bundleCount == 0)
            return;
        if (!bundles)
        {
            ReportPassValidation(rpe,
                                 "wgpuRenderPassEncoderExecuteBundles: bundles is null but bundleCount > 0");
            rpe->invalid = true;
            return;
        }

        for (size_t i = 0; i < bundleCount; i++)
        {
            auto *bundle = bundles[i];
            if (!bundle || bundle->invalid)
            {
                if (bundle && !bundle->deferredErrorMessage.empty() &&
                    rpe->deferredErrorMessage.empty())
                    rpe->deferredErrorMessage = bundle->deferredErrorMessage;
                char buf[128];
                std::snprintf(buf, sizeof(buf),
                              "wgpuRenderPassEncoderExecuteBundles: bundle[%zu] is invalid", i);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return;
            }
            if (bundle->device != rpe->device)
            {
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                              "wgpuRenderPassEncoderExecuteBundles: bundle[%zu] was created by a "
                              "different device than the render pass encoder",
                              i);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return;
            }

            if (!LayoutsEqual(rpe->colorFormats, rpe->depthStencilFormat, rpe->sampleCount,
                              bundle->colorFormats, bundle->depthStencilFormat, bundle->sampleCount))
            {
                char buf[224];
                std::snprintf(buf, sizeof(buf),
                              "wgpuRenderPassEncoderExecuteBundles: bundle[%zu] layout does not match "
                              "render pass layout (colorFormats/depthStencilFormat/sampleCount mismatch)",
                              i);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return;
            }

            if (rpe->depthReadOnly && !bundle->depthReadOnly)
            {
                char buf[224];
                std::snprintf(buf, sizeof(buf),
                              "wgpuRenderPassEncoderExecuteBundles: bundle[%zu] depthReadOnly is false "
                              "but render pass depthReadOnly is true",
                              i);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return;
            }

            if (rpe->stencilReadOnly && !bundle->stencilReadOnly)
            {
                char buf[224];
                std::snprintf(buf, sizeof(buf),
                              "wgpuRenderPassEncoderExecuteBundles: bundle[%zu] stencilReadOnly is false "
                              "but render pass stencilReadOnly is true",
                              i);
                ReportPassValidation(rpe, buf);
                rpe->invalid = true;
                return;
            }
        }

        // ponytail: a native bundle bakes the default viewport/scissor/blend/stencil
        // state, so any dynamic-state change replays bundles inline; key the native
        // cache on that state if inline replay shows up in profiles.
        bool canUseVulkanNativeBundles = pe::GetRHI().GetApi() == PE_GRAPHICS_API_VULKAN &&
                                         !rpe->renderingActive && !rpe->dynamicStateChanged;
        if (canUseVulkanNativeBundles)
        {
            for (size_t i = 0; i < bundleCount; ++i)
            {
                if (!pwgpu::EnsureVulkanNativeRenderBundle(
                        bundles[i], rpe->deferredRenderWidth, rpe->deferredRenderHeight,
                        rpe->colorFormats, rpe->depthStencilFormat, rpe->sampleCount))
                {
                    canUseVulkanNativeBundles = false;
                    break;
                }
            }
        }

        bool vulkanBundleNeedsPrep = false;
        if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_VULKAN && rpe->renderingActive)
        {
            for (size_t i = 0; i < bundleCount && !vulkanBundleNeedsPrep; ++i)
            {
                auto *bundle = bundles[i];
                if (!bundle)
                    continue;

                if (UsageScopeNeedsBarriers(bundle->usageScope))
                {
                    vulkanBundleNeedsPrep = true;
                    break;
                }

                for (auto *bg : bundle->retainedBindGroups)
                {
                    if (!bg || bg->invalid)
                        continue;

                    if (BindGroupHasUninitializedTextures(bg) || BindGroupNeedsBarriers(bg))
                    {
                        vulkanBundleNeedsPrep = true;
                        break;
                    }
                }
            }
        }

        if (vulkanBundleNeedsPrep)
            SuspendRenderPassCallback(rpe);

#if defined(PE_WIN32)
        const bool isDx12 = pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12;
        bool dx12PreppedBeforeOpen = false;
#endif
        if (!rpe->renderingActive)
        {
#if defined(PE_WIN32)
            if (isDx12)
            {
                for (size_t i = 0; i < bundleCount; ++i)
                    PrepareDx12BundleResources(rpe, bundles[i]);

                dx12PreppedBeforeOpen = true;
            }
            else
#endif
            {
                std::vector<pe::ImageBarrierInfo> bundleImageBarriers;
                std::vector<pe::BufferBarrierInfo> bundleBufferBarriers;
                for (size_t i = 0; i < bundleCount; i++)
                {
                    auto *bundle = bundles[i];
                    if (!bundle)
                        continue;

                    for (auto *bg : bundle->retainedBindGroups)
                    {
                        if (bg && !bg->invalid)
                            LazyInitBindGroupTextures(rpe->cmd, bg);
                    }

                    AppendUsageScopeBarriers(bundle->usageScope, bundleImageBarriers,
                                             bundleBufferBarriers);
                }
                if (!bundleBufferBarriers.empty())
                    rpe->cmd->BufferBarriers(bundleBufferBarriers);
                if (!bundleImageBarriers.empty())
                    rpe->cmd->ImageBarriers(bundleImageBarriers);
            }
        }

        if (vulkanBundleNeedsPrep)
        {
            if (!ResumeRenderPassCallback(rpe))
                return;
        }
        else
        {
            OpenRenderingIfNeeded(rpe, canUseVulkanNativeBundles);
        }
        std::vector<vk::CommandBuffer> nativeBundles;
        if (canUseVulkanNativeBundles)
            nativeBundles.reserve(bundleCount);

        for (size_t i = 0; i < bundleCount; i++)
        {
            auto *bundle = bundles[i];

            wgpuRenderBundleAddRef(bundle);
            rpe->retainedBundles.push_back(bundle);

            if (!bundle->usageScopeValid)
                rpe->usageScopeValid = false;
            if (bundle->deferredResourceError)
                rpe->deferredResourceError = true;
            std::string err;
            if (!rpe->usageScope.MergeFrom(bundle->usageScope, err))
                rpe->usageScopeValid = false;

            rpe->drawCount += bundle->drawCount;

            if (canUseVulkanNativeBundles)
            {
                nativeBundles.push_back(vk::CommandBuffer{
                    PeFromBackendHandle<VkCommandBuffer>(
                        bundle->vulkanSecondaryCommandBuffer)});
            }
            else
            {
                for (auto *bg : bundle->retainedBindGroups)
                {
                    RetainRecordedBindGroup(bg);
                    rpe->retainedBindGroups.push_back(bg);
                }

#if defined(PE_WIN32)
                if (isDx12 && !dx12PreppedBeforeOpen)
                    PrepareDx12BundleResources(rpe, bundle);
#endif

                pwgpu::WebGPUBindingCache bundleBindingCache;
                bundleBindingCache.retainedNativeBuffers =
                    rpe->parent ? &rpe->parent->retained.nativeBuffers : nullptr;
                ConfigureRenderPassIndirectCallbacks(rpe, bundleBindingCache);
                for (auto &command : bundle->commands)
                {
                    command(rpe->cmd, &bundleBindingCache);
                    if (bundleBindingCache.allocationFailed || rpe->invalid)
                        break;
                }

                if (bundleBindingCache.allocationFailed || rpe->invalid)
                {
                    FailPassFromBindingCache(rpe, bundleBindingCache);
                    break;
                }
            }
        }

        if (canUseVulkanNativeBundles && !nativeBundles.empty())
        {
            pe::GetVulkanCommandBuffer(rpe->cmd).executeCommands(
                static_cast<uint32_t>(nativeBundles.size()), nativeBundles.data());
            SuspendRendering(rpe);
        }

        rpe->pipeline = nullptr;
        rpe->immediates.slotsSet = 0;
        rpe->bindingStateInvalidated = true;
        rpe->bindingCache = {};
    }

    void wgpuRenderPassEncoderInsertDebugMarker(WGPURenderPassEncoder rpe, WGPUStringView label)
    {
        if (!PassOpen(rpe, "wgpuRenderPassEncoderInsertDebugMarker"))
            return;
        rpe->cmd->InsertDebugLabel(pwgpu::ToString(label));
    }

    void wgpuRenderPassEncoderPushDebugGroup(WGPURenderPassEncoder rpe, WGPUStringView groupLabel)
    {
        if (!PassOpen(rpe, "wgpuRenderPassEncoderPushDebugGroup"))
            return;
        rpe->debugGroupDepth++;
        rpe->cmd->BeginDebugRegion(pwgpu::ToString(groupLabel));
    }

    void wgpuRenderPassEncoderPopDebugGroup(WGPURenderPassEncoder rpe)
    {
        if (!PassOpen(rpe, "wgpuRenderPassEncoderPopDebugGroup"))
            return;
        if (rpe->debugGroupDepth == 0)
        {
            rpe->invalid = true;
            return;
        }
        rpe->debugGroupDepth--;
        rpe->cmd->EndDebugRegion();
    }

    void wgpuRenderPassEncoderEnd(WGPURenderPassEncoder rpe)
    {
        if (!rpe)
            return;
        if (rpe->ended)
        {
            pwgpu::FireSyncValidation(rpe->device, "RenderPassEncoder.end(): pass is already ended");
            return;
        }
        if (rpe->parent && rpe->parent->finished)
        {
            pwgpu::FireSyncValidation(rpe->device,
                                      "RenderPassEncoder.end(): parent command encoder is already finished");
            rpe->ended = true;
            return;
        }
        if (!rpe->wasOpened)
        {
            pwgpu::FireSyncValidation(rpe->device,
                                      "RenderPassEncoder.end(): pass was never opened (invalid begin)");
            if (rpe->parent)
                rpe->parent->invalid = true;
            rpe->ended = true;
            return;
        }

        if (rpe->drawCount > rpe->maxDrawCount)
            rpe->invalid = true;

        {
            const bool passInvalidForEncoder =
                (rpe->invalid && !rpe->deferredResourceError) ||
                !rpe->usageScopeValid || rpe->debugGroupDepth != 0 || rpe->occlusionQueryActive;
            if (passInvalidForEncoder && rpe->parent)
            {
                rpe->parent->invalid = true;
                if (rpe->parent->deferredErrorMessage.empty() && !rpe->deferredErrorMessage.empty())
                    rpe->parent->deferredErrorMessage = rpe->deferredErrorMessage;
            }
            if (rpe->deferredResourceError && rpe->parent)
                rpe->parent->deferredResourceError = true;
        }

        if (rpe->debugGroupDepth != 0)
            PE_WARN("[WebGPU] wgpuRenderPassEncoderEnd: %u debug group(s) still open", rpe->debugGroupDepth);

        if (rpe->occlusionQueryActive)
        {
            PE_WARN("[WebGPU] wgpuRenderPassEncoderEnd: auto-closing active occlusion query");
            if (rpe->cmd &&
                !rpe->occlusionQueryPaused &&
                rpe->activeOcclusionPool &&
                rpe->activeOcclusionPoolSlot != UINT32_MAX)
            {
                rpe->cmd->EndQuery(rpe->activeOcclusionPool, rpe->activeOcclusionPoolSlot);
            }

            rpe->occlusionQueryActive = false;
            rpe->activeOcclusionIndex = UINT32_MAX;
            rpe->activeOcclusionPool = nullptr;
            rpe->activeOcclusionPoolSlot = UINT32_MAX;
            rpe->occlusionQueryPaused = false;
        }

        // Empty/valid passes still need begin/endRendering so loadOp/storeOp fire.
        // Skip if the pass is invalid-for-encoder to avoid emitting work for
        // never-meant-to-execute passes.
        const bool skipGpuWork =
            rpe->deferredResourceError ||
            (rpe->invalid && !rpe->deferredResourceError) ||
            !rpe->usageScopeValid;
        if (!rpe->renderingActive && !rpe->renderingScopeWasOpened && !skipGpuWork)
            OpenRenderingIfNeeded(rpe);
        if (rpe->renderingActive)
        {
            if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12)
            {
#if defined(PE_WIN32)
                pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(rpe->cmd);
                dxCmd->FlushBarriers();
                dxCmd->Get()->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
#endif
            }
            else
            {
                pe::GetVulkanCommandBuffer(rpe->cmd).endRendering();
            }
            rpe->renderingActive = false;
            rpe->renderingActiveUsesSecondaryContents = false;
        }

        if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12 &&
            rpe->renderingScopeWasOpened && !skipGpuWork)
        {
            ResolveDx12Attachments(rpe);
        }

        if (rpe->timestampQuerySet && rpe->endTimestampIndex != UINT32_MAX &&
            rpe->endTimestampIndex < rpe->timestampQuerySet->count)
        {
            if (pwgpu::WriteWebGPUTimestamp(rpe->cmd, rpe->timestampQuerySet,
                                            rpe->endTimestampIndex) &&
                rpe->parent)
                rpe->parent->RecordQueryWrite(rpe->timestampQuerySet, rpe->endTimestampIndex);
        }

        if (rpe->parent)
        {
            rpe->parent->retained.renderPipelines.insert(
                rpe->parent->retained.renderPipelines.end(),
                rpe->retainedPipelines.begin(), rpe->retainedPipelines.end());
            rpe->retainedPipelines.clear();

            rpe->parent->retained.bindGroups.insert(
                rpe->parent->retained.bindGroups.end(),
                rpe->retainedBindGroups.begin(), rpe->retainedBindGroups.end());
            rpe->retainedBindGroups.clear();

            rpe->parent->retained.renderBundles.insert(
                rpe->parent->retained.renderBundles.end(),
                rpe->retainedBundles.begin(), rpe->retainedBundles.end());
            rpe->retainedBundles.clear();

            rpe->parent->retained.usedBuffers.insert(
                rpe->parent->retained.usedBuffers.end(),
                rpe->usedBuffers.begin(), rpe->usedBuffers.end());
            rpe->usedBuffers.clear();

            rpe->parent->retained.textureViews.insert(
                rpe->parent->retained.textureViews.end(),
                rpe->retainedViews.begin(), rpe->retainedViews.end());
            rpe->retainedViews.clear();

            rpe->parent->retained.nativeImageViews.insert(
                rpe->parent->retained.nativeImageViews.end(),
                rpe->ownedSliceViews.begin(), rpe->ownedSliceViews.end());
            rpe->ownedSliceViews.clear();

            if (rpe->timestampQuerySet)
            {
                rpe->parent->retained.querySets.push_back(rpe->timestampQuerySet);
                rpe->timestampQuerySet = nullptr;
            }

            if (rpe->occlusionQuerySet)
            {
                rpe->parent->retained.querySets.push_back(rpe->occlusionQuerySet);
                rpe->occlusionQuerySet = nullptr;
            }

            rpe->parent->hasOpenPass = false;
        }

        rpe->ended = true;
    }

    void wgpuRenderPassEncoderSetLabel(WGPURenderPassEncoder rpe, WGPUStringView label)
    {
        if (rpe)
            rpe->label = pwgpu::ToString(label);
    }

} // extern "C"

void pwgpu::DestroyDx12RenderPassResources(WGPUDeviceImpl *device)
{
    if (!device)
        return;

#if defined(PE_WIN32)
    if (device->dx12IndirectDrawValidationPso)
    {
        auto *pso =
            PeFromBackendHandle<ID3D12PipelineState *>(device->dx12IndirectDrawValidationPso);
        pso->Release();
        device->dx12IndirectDrawValidationPso = 0;
    }

    if (device->dx12IndirectDrawValidationRootSig)
    {
        auto *rootSig =
            PeFromBackendHandle<ID3D12RootSignature *>(device->dx12IndirectDrawValidationRootSig);
        rootSig->Release();
        device->dx12IndirectDrawValidationRootSig = 0;
    }

    if (device->dx12NullRtvHeap)
    {
        auto *heap = PeFromBackendHandle<ID3D12DescriptorHeap *>(device->dx12NullRtvHeap);
        heap->Release();
        device->dx12NullRtvHeap = 0;
        device->dx12NullRtvHandle = 0;
    }

    if (device->dx12DrawIndirectSignature)
    {
        auto *sig = PeFromBackendHandle<ID3D12CommandSignature *>(device->dx12DrawIndirectSignature);
        sig->Release();
        device->dx12DrawIndirectSignature = 0;
    }

    if (device->dx12DrawIndexedIndirectSignature)
    {
        auto *sig =
            PeFromBackendHandle<ID3D12CommandSignature *>(device->dx12DrawIndexedIndirectSignature);
        sig->Release();
        device->dx12DrawIndexedIndirectSignature = 0;
    }
#endif

    if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_VULKAN)
    {
        vk::Device vkDevice = pe::VulkanRhi::Device();
        if (device->indirectDrawValidationPipeline)
        {
            vkDevice.destroyPipeline(vk::Pipeline{
                PeFromBackendHandle<VkPipeline>(device->indirectDrawValidationPipeline)});
            device->indirectDrawValidationPipeline = 0;
        }

        if (device->indirectDrawValidationLayout)
        {
            vkDevice.destroyPipelineLayout(vk::PipelineLayout{
                PeFromBackendHandle<VkPipelineLayout>(device->indirectDrawValidationLayout)});
            device->indirectDrawValidationLayout = 0;
        }

        if (device->queryAccumulatePipeline)
        {
            vkDevice.destroyPipeline(vk::Pipeline{
                PeFromBackendHandle<VkPipeline>(device->queryAccumulatePipeline)});
            device->queryAccumulatePipeline = 0;
        }

        if (device->queryAccumulateLayout)
        {
            vkDevice.destroyPipelineLayout(vk::PipelineLayout{
                PeFromBackendHandle<VkPipelineLayout>(device->queryAccumulateLayout)});
            device->queryAccumulateLayout = 0;
        }

        if (device->queryAccumulateSetLayout)
        {
            vkDevice.destroyDescriptorSetLayout(vk::DescriptorSetLayout{
                PeFromBackendHandle<VkDescriptorSetLayout>(device->queryAccumulateSetLayout)});
            device->queryAccumulateSetLayout = 0;
        }
    }
}
