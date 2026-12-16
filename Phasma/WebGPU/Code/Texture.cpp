#include "Texture.h"
#include "Device.h"
#include "Utils.h"
#include "FormatMap.h"
#include "API/Buffer.h"
#include "API/Queue.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/VulkanCommandBufferImpl.h"
#include "API/RHI.h"
#include "API/Semaphore.h"
#include "API/Command.h"
#include "API/StagingManager.h"
#if defined(PE_WIN32)
#include "API/DX12/Dx12CommandBufferImpl.h"
#include "API/DX12/Dx12ImageImpl.h"
#include "API/DX12/Dx12ImageViewImpl.h"
#include "API/DX12/Dx12RhiImpl.h"
#include "API/DX12/Dx12Translate.h"
#endif

namespace pwgpu
{
    void DestroyNativeViewResources(WGPUTextureViewImpl *view);

    // §23.x lazy initialization key packing.
    static uint64_t MakeSubresourceKey(uint32_t mip, uint32_t layer, uint8_t aspect)
    {
        return (static_cast<uint64_t>(aspect) << 56) |
               (static_cast<uint64_t>(mip & 0xFFFFFFu) << 32) |
               static_cast<uint64_t>(layer);
    }

    // Aspects relevant to a subresource for a given format. For depth-stencil formats we
    // track depth and stencil aspects independently because storeOp/loadOp + render-pass
    // depthReadOnly/stencilReadOnly can diverge between aspects.
    std::vector<uint8_t> AspectsForView(WGPUTextureFormat fmt, WGPUTextureAspect viewAspect)
    {
        std::vector<uint8_t> out;
        const bool hasD = HasDepthAspect(fmt);
        const bool hasS = HasStencilAspect(fmt);
        if (!hasD && !hasS)
        {
            out.push_back(kAspectColor);
            return out;
        }
        switch (viewAspect)
        {
        case WGPUTextureAspect_DepthOnly:
            if (hasD)
                out.push_back(kAspectDepth);
            break;
        case WGPUTextureAspect_StencilOnly:
            if (hasS)
                out.push_back(kAspectStencil);
            break;
        case WGPUTextureAspect_All:
        default:
            if (hasD)
                out.push_back(kAspectDepth);
            if (hasS)
                out.push_back(kAspectStencil);
            break;
        }
        return out;
    }

    bool IsSubresourceInitialized(WGPUTextureImpl *tex, uint32_t mip, uint32_t layer, uint8_t aspect)
    {
        if (!tex)
            return true;
        std::lock_guard<std::mutex> lk(tex->stateMutex);
        return tex->uninitializedSubresources.find(MakeSubresourceKey(mip, layer, aspect)) ==
               tex->uninitializedSubresources.end();
    }

    void MarkSubresourceInitialized(WGPUTextureImpl *tex, uint32_t mip, uint32_t layer, uint8_t aspect)
    {
        if (!tex)
            return;
        std::lock_guard<std::mutex> lk(tex->stateMutex);
        tex->uninitializedSubresources.erase(MakeSubresourceKey(mip, layer, aspect));
    }

    void MarkSubresourceUninitialized(WGPUTextureImpl *tex, uint32_t mip, uint32_t layer, uint8_t aspect)
    {
        if (!tex)
            return;
        std::lock_guard<std::mutex> lk(tex->stateMutex);
        tex->uninitializedSubresources.insert(MakeSubresourceKey(mip, layer, aspect));
    }

    // Range helpers — iterate every (mip,layer,aspect) tuple covered by a view.
    void MarkRangeInitialized(WGPUTextureImpl *tex, uint32_t baseMip, uint32_t mipCount,
                              uint32_t baseLayer, uint32_t layerCount,
                              const std::vector<uint8_t> &aspects)
    {
        if (!tex)
            return;
        std::lock_guard<std::mutex> lk(tex->stateMutex);
        for (uint32_t m = baseMip; m < baseMip + mipCount; ++m)
            for (uint32_t l = baseLayer; l < baseLayer + layerCount; ++l)
                for (uint8_t a : aspects)
                    tex->uninitializedSubresources.erase(MakeSubresourceKey(m, l, a));
    }

    void MarkRangeUninitialized(WGPUTextureImpl *tex, uint32_t baseMip, uint32_t mipCount,
                                uint32_t baseLayer, uint32_t layerCount,
                                const std::vector<uint8_t> &aspects)
    {
        if (!tex)
            return;
        std::lock_guard<std::mutex> lk(tex->stateMutex);
        for (uint32_t m = baseMip; m < baseMip + mipCount; ++m)
            for (uint32_t l = baseLayer; l < baseLayer + layerCount; ++l)
                for (uint8_t a : aspects)
                    tex->uninitializedSubresources.insert(MakeSubresourceKey(m, l, a));
    }

    bool RangeHasAnyUninitialized(WGPUTextureImpl *tex,
                                  uint32_t baseMip, uint32_t mipCount,
                                  uint32_t baseLayer, uint32_t layerCount,
                                  const std::vector<uint8_t> &aspects)
    {
        if (!tex)
            return false;
        std::lock_guard<std::mutex> lk(tex->stateMutex);
        for (uint8_t a : aspects)
            for (uint32_t m = baseMip; m < baseMip + mipCount; ++m)
                for (uint32_t l = baseLayer; l < baseLayer + layerCount; ++l)
                    if (tex->uninitializedSubresources.count(MakeSubresourceKey(m, l, a)))
                        return true;
        return false;
    }

    static uint32_t MipExtent(uint32_t base, uint32_t mip)
    {
        return std::max(1u, base >> mip);
    }

    static PeImageViewType ToPeImageViewType(WGPUTextureViewDimension dimension)
    {
        switch (dimension)
        {
        case WGPUTextureViewDimension_1D:
            return PE_IMAGE_VIEW_TYPE_1D;
        case WGPUTextureViewDimension_2D:
            return PE_IMAGE_VIEW_TYPE_2D;
        case WGPUTextureViewDimension_2DArray:
            return PE_IMAGE_VIEW_TYPE_2D_ARRAY;
        case WGPUTextureViewDimension_Cube:
            return PE_IMAGE_VIEW_TYPE_CUBE;
        case WGPUTextureViewDimension_CubeArray:
            return PE_IMAGE_VIEW_TYPE_CUBE_ARRAY;
        case WGPUTextureViewDimension_3D:
            return PE_IMAGE_VIEW_TYPE_3D;
        default:
            return PE_IMAGE_VIEW_TYPE_2D;
        }
    }

    static PeImageAspectFlags ToPeAspectMask(WGPUTextureFormat format, WGPUTextureAspect aspect)
    {
        if (!HasDepthAspect(format) && !HasStencilAspect(format))
            return PE_IMAGE_ASPECT_COLOR;

        PeImageAspectFlags mask = PE_IMAGE_ASPECT_NONE;
        if (aspect == WGPUTextureAspect_DepthOnly || aspect == WGPUTextureAspect_All)
        {
            if (HasDepthAspect(format))
                mask |= PE_IMAGE_ASPECT_DEPTH;
        }
        if (aspect == WGPUTextureAspect_StencilOnly || aspect == WGPUTextureAspect_All)
        {
            if (HasStencilAspect(format))
                mask |= PE_IMAGE_ASPECT_STENCIL;
        }
        return mask;
    }

    static ::PeFormat ToPeTextureViewFormat(WGPUTextureImpl *texture, WGPUTextureFormat format)
    {
        if (!texture || !texture->image || format == texture->format)
            return PE_FORMAT_UNDEFINED;

        const bool combinedDepthStencil =
            HasDepthAspect(texture->format) && HasStencilAspect(texture->format);
        if (combinedDepthStencil || texture->format == WGPUTextureFormat_Stencil8)
            return PE_FORMAT_UNDEFINED;

        VkFormat vkFormat = ToVkFormat(format);
        if (texture->device)
        {
            vkFormat = ResolveVkTextureFormat(format,
                                              texture->device->resolvedDepth24Plus,
                                              texture->device->resolvedDepth24PlusStencil8,
                                              texture->device->resolvedStencil8);
        }

        ::PeFormat peFormat = pe::FromVkFormat(static_cast<vk::Format>(vkFormat));
        return peFormat == texture->image->GetFormat() ? PE_FORMAT_UNDEFINED : peFormat;
    }

#if defined(PE_WIN32)
    static PeComponentSwizzle ToPeComponentSwizzle(WGPUComponentSwizzle s)
    {
        switch (s)
        {
        case WGPUComponentSwizzle_Zero:
            return PE_COMPONENT_SWIZZLE_ZERO;
        case WGPUComponentSwizzle_One:
            return PE_COMPONENT_SWIZZLE_ONE;
        case WGPUComponentSwizzle_R:
            return PE_COMPONENT_SWIZZLE_R;
        case WGPUComponentSwizzle_G:
            return PE_COMPONENT_SWIZZLE_G;
        case WGPUComponentSwizzle_B:
            return PE_COMPONENT_SWIZZLE_B;
        case WGPUComponentSwizzle_A:
            return PE_COMPONENT_SWIZZLE_A;
        default:
            return PE_COMPONENT_SWIZZLE_IDENTITY;
        }
    }

    static D3D12_SRV_DIMENSION ToDx12SrvDimension(PeImageViewType type, bool multisampled)
    {
        if (multisampled)
        {
            switch (type)
            {
            case PE_IMAGE_VIEW_TYPE_2D_ARRAY:
            case PE_IMAGE_VIEW_TYPE_CUBE_ARRAY:
                return D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
            case PE_IMAGE_VIEW_TYPE_2D:
            case PE_IMAGE_VIEW_TYPE_CUBE:
            default:
                return D3D12_SRV_DIMENSION_TEXTURE2DMS;
            }
        }

        switch (type)
        {
        case PE_IMAGE_VIEW_TYPE_1D:
            return D3D12_SRV_DIMENSION_TEXTURE1D;
        case PE_IMAGE_VIEW_TYPE_1D_ARRAY:
            return D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
        case PE_IMAGE_VIEW_TYPE_2D:
            return D3D12_SRV_DIMENSION_TEXTURE2D;
        case PE_IMAGE_VIEW_TYPE_2D_ARRAY:
            return D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        case PE_IMAGE_VIEW_TYPE_3D:
            return D3D12_SRV_DIMENSION_TEXTURE3D;
        case PE_IMAGE_VIEW_TYPE_CUBE:
            return D3D12_SRV_DIMENSION_TEXTURECUBE;
        case PE_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            return D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
        default:
            return D3D12_SRV_DIMENSION_TEXTURE2D;
        }
    }

    static UINT ToDx12ShaderComponentMapping(WGPUComponentSwizzle s,
                                             bool stencilInG,
                                             bool depthOnly)
    {
        if (stencilInG)
        {
            switch (s)
            {
            case WGPUComponentSwizzle_R:
                return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1;
            case WGPUComponentSwizzle_G:
            case WGPUComponentSwizzle_B:
            case WGPUComponentSwizzle_Zero:
                return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
            case WGPUComponentSwizzle_A:
            case WGPUComponentSwizzle_One:
                return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
            default:
                return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
            }
        }

        if (depthOnly)
        {
            switch (s)
            {
            case WGPUComponentSwizzle_R:
                return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0;
            case WGPUComponentSwizzle_G:
            case WGPUComponentSwizzle_B:
            case WGPUComponentSwizzle_Zero:
                return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
            case WGPUComponentSwizzle_A:
            case WGPUComponentSwizzle_One:
                return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
            default:
                return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
            }
        }

        switch (s)
        {
        case WGPUComponentSwizzle_R:
            return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0;
        case WGPUComponentSwizzle_G:
            return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1;
        case WGPUComponentSwizzle_B:
            return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2;
        case WGPUComponentSwizzle_A:
            return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3;
        case WGPUComponentSwizzle_Zero:
            return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
        case WGPUComponentSwizzle_One:
            return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
        default:
            return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0;
        }
    }

    static void FillCustomDx12SrvDesc(D3D12_SHADER_RESOURCE_VIEW_DESC &srv,
                                      const pe::ImageViewDesc &ivDesc,
                                      DXGI_FORMAT srvFormat,
                                      UINT planeSlice,
                                      UINT componentMapping,
                                      bool multisampled)
    {
        srv.Format = srvFormat;
        srv.Shader4ComponentMapping = componentMapping;
        srv.ViewDimension = ToDx12SrvDimension(ivDesc.viewType, multisampled);

        switch (srv.ViewDimension)
        {
        case D3D12_SRV_DIMENSION_TEXTURE1D:
            srv.Texture1D.MostDetailedMip = ivDesc.baseMipLevel;
            srv.Texture1D.MipLevels = ivDesc.levelCount;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
            srv.Texture1DArray.MostDetailedMip = ivDesc.baseMipLevel;
            srv.Texture1DArray.MipLevels = ivDesc.levelCount;
            srv.Texture1DArray.FirstArraySlice = ivDesc.baseArrayLayer;
            srv.Texture1DArray.ArraySize = ivDesc.layerCount;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2D:
            srv.Texture2D.MostDetailedMip = ivDesc.baseMipLevel;
            srv.Texture2D.MipLevels = ivDesc.levelCount;
            srv.Texture2D.PlaneSlice = planeSlice;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            srv.Texture2DArray.MostDetailedMip = ivDesc.baseMipLevel;
            srv.Texture2DArray.MipLevels = ivDesc.levelCount;
            srv.Texture2DArray.FirstArraySlice = ivDesc.baseArrayLayer;
            srv.Texture2DArray.ArraySize = ivDesc.layerCount;
            srv.Texture2DArray.PlaneSlice = planeSlice;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMS:
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
            srv.Texture2DMSArray.FirstArraySlice = ivDesc.baseArrayLayer;
            srv.Texture2DMSArray.ArraySize = ivDesc.layerCount;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE3D:
            srv.Texture3D.MostDetailedMip = ivDesc.baseMipLevel;
            srv.Texture3D.MipLevels = ivDesc.levelCount;
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE:
            srv.TextureCube.MostDetailedMip = ivDesc.baseMipLevel;
            srv.TextureCube.MipLevels = ivDesc.levelCount;
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
            srv.TextureCubeArray.MostDetailedMip = ivDesc.baseMipLevel;
            srv.TextureCubeArray.MipLevels = ivDesc.levelCount;
            srv.TextureCubeArray.First2DArrayFace = ivDesc.baseArrayLayer;
            srv.TextureCubeArray.NumCubes = ivDesc.layerCount / 6;
            break;
        default:
            break;
        }
    }

    static pe::Image *CreateDx12SliceShadowImage(WGPUTextureImpl *texture,
                                                 const WGPUTextureViewDescriptor &resolved,
                                                 const std::string &viewName)
    {
        if (!texture || !texture->image || resolved.arrayLayerCount == 0)
            return nullptr;

        pe::ImageDesc shadowDesc{};
        shadowDesc.width = std::max(1u, texture->size.width >> resolved.baseMipLevel);
        shadowDesc.height = std::max(1u, texture->size.height >> resolved.baseMipLevel);
        shadowDesc.depth = 1;
        shadowDesc.mipLevels = resolved.mipLevelCount;

        // DX12 may require a block-aligned top level. Prefix hidden mips instead of
        // rounding the visible extent: doubling preserves both axes at the SRV base.
        if (IsBCFormat(texture->format))
        {
            while (shadowDesc.width % 4 || shadowDesc.height % 4)
            {
                shadowDesc.width *= 2;
                shadowDesc.height *= 2;
                ++shadowDesc.mipLevels;
            }
        }

        shadowDesc.arrayLayers = resolved.arrayLayerCount;
        shadowDesc.cubeCompatible = (resolved.arrayLayerCount == 6u);
        shadowDesc.format = texture->image->GetFormat();
        shadowDesc.samples = texture->image->GetSamples();
        shadowDesc.imageType = PE_IMAGE_TYPE_2D;
        shadowDesc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_TRANSFER_DST;
        if (HasDepthAspect(texture->format) || HasStencilAspect(texture->format))
        {
            shadowDesc.usage |= PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT;
            shadowDesc.clearColor = vec4(0.0f, 0.0f, 0.0f, 0.0f);
        }

        if (!texture->viewFormats.empty())
            shadowDesc.mutableFormat = true;

        shadowDesc.name = viewName + "_dx12_slice_shadow";

        try
        {
            return pe::Image::Create(shadowDesc);
        }
        catch (...)
        {
            return nullptr;
        }
    }

    static pe::ImageView *CreateDx12TextureView(WGPUTextureImpl *texture,
                                                const WGPUTextureViewDescriptor &resolved,
                                                const WGPUTextureComponentSwizzle &swizzle,
                                                pe::Dx12ImageViewKind kind,
                                                const std::string &name,
                                                pe::Image *targetImageOverride = nullptr)
    {
        pe::Image *targetImage = targetImageOverride ? targetImageOverride : texture->image;
        const bool usingSliceShadow = (targetImageOverride != nullptr);

        pe::ImageViewDesc ivDesc{};
        ivDesc.viewType = pwgpu::ToPeImageViewType(resolved.dimension);
        // D3D12 TEXTURE2D / TEXTURE1D RTV and DSV descriptors have no FirstArraySlice
        // field, so single-layer 2D/1D attachment views into arrayed textures promote to
        // array-view dimensions to target baseArrayLayer > 0. TEXTURE2D and TEXTURECUBE
        // SRVs also lack a first-array-slice field and cannot promote to array SRV
        // dimensions (D3D12 forbids binding an array SRV to a non-array HLSL register),
        // so wgpuTextureCreateView backs them with a per-view shadow image synced before
        // dispatch/draw.
        if ((kind == pe::Dx12ImageViewKind::Rtv || kind == pe::Dx12ImageViewKind::Dsv) &&
            targetImage &&
            (resolved.baseArrayLayer > 0 || targetImage->GetArrayLayers() > 1))
        {
            if (ivDesc.viewType == PE_IMAGE_VIEW_TYPE_2D)
                ivDesc.viewType = PE_IMAGE_VIEW_TYPE_2D_ARRAY;
            else if (ivDesc.viewType == PE_IMAGE_VIEW_TYPE_1D)
                ivDesc.viewType = PE_IMAGE_VIEW_TYPE_1D_ARRAY;
        }
        ivDesc.format = pwgpu::ToPeTextureViewFormat(texture, resolved.format);
        ivDesc.aspectMask = pwgpu::ToPeAspectMask(resolved.format, resolved.aspect);
        ivDesc.baseMipLevel = usingSliceShadow
                                  ? targetImage->GetMipLevels() - resolved.mipLevelCount
                                  : resolved.baseMipLevel;
        ivDesc.levelCount = resolved.mipLevelCount;
        ivDesc.baseArrayLayer = usingSliceShadow ? 0u : resolved.baseArrayLayer;
        ivDesc.layerCount = resolved.arrayLayerCount;
        ivDesc.swizzleR = ToPeComponentSwizzle(swizzle.r);
        ivDesc.swizzleG = ToPeComponentSwizzle(swizzle.g);
        ivDesc.swizzleB = ToPeComponentSwizzle(swizzle.b);
        ivDesc.swizzleA = ToPeComponentSwizzle(swizzle.a);

        pe::ImageView *iv = pe::Dx12ImageViewImpl::Create(targetImage, ivDesc, kind, name);
        if (!iv || kind != pe::Dx12ImageViewKind::Srv)
            return iv;

        auto resolveComp = [](WGPUComponentSwizzle s, WGPUComponentSwizzle identityComp)
        {
            return (s == WGPUComponentSwizzle_Undefined) ? identityComp : s;
        };

        const WGPUComponentSwizzle cR = resolveComp(swizzle.r, WGPUComponentSwizzle_R);
        const WGPUComponentSwizzle cG = resolveComp(swizzle.g, WGPUComponentSwizzle_G);
        const WGPUComponentSwizzle cB = resolveComp(swizzle.b, WGPUComponentSwizzle_B);
        const WGPUComponentSwizzle cA = resolveComp(swizzle.a, WGPUComponentSwizzle_A);
        const bool isStencilOnly = (ivDesc.aspectMask == PE_IMAGE_ASPECT_STENCIL);
        const bool hasCustomSwizzle =
            cR != WGPUComponentSwizzle_R ||
            cG != WGPUComponentSwizzle_G ||
            cB != WGPUComponentSwizzle_B ||
            cA != WGPUComponentSwizzle_A;

        if (!isStencilOnly && !hasCustomSwizzle)
            return iv;

        const auto *dxImg = pe::Dx12ImageImpl::From(targetImage);
        ID3D12Device *d3dDevice = pe::GetDx12Device();
        if (!dxImg || !dxImg->GetResource() || !d3dDevice)
            return iv;

        const DXGI_FORMAT baseFmt =
            (ivDesc.format == PE_FORMAT_UNDEFINED)
                ? dxImg->GetViewFormat()
                : pe_dx12::Format(ivDesc.format);

        DXGI_FORMAT srvFormat = pe_dx12::DepthToSRVFormat(baseFmt);
        UINT planeSlice = 0;
        bool stencilInG = false;

        if (isStencilOnly)
        {
            if (baseFmt == DXGI_FORMAT_D24_UNORM_S8_UINT)
            {
                srvFormat = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
                planeSlice = 1;
                stencilInG = true;
            }
            else if (baseFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
            {
                srvFormat = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
                planeSlice = 1;
                stencilInG = true;
            }
        }

        const bool depthOnly =
            !stencilInG && HasDepthAspect(resolved.format) &&
            resolved.aspect != WGPUTextureAspect_StencilOnly;
        const UINT componentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
            ToDx12ShaderComponentMapping(cR, stencilInG, depthOnly),
            ToDx12ShaderComponentMapping(cG, stencilInG, depthOnly),
            ToDx12ShaderComponentMapping(cB, stencilInG, depthOnly),
            ToDx12ShaderComponentMapping(cA, stencilInG, depthOnly));

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        FillCustomDx12SrvDesc(srv,
                              ivDesc,
                              srvFormat,
                              planeSlice,
                              componentMapping,
                              targetImage->GetSamples() != PE_SAMPLE_COUNT_1);

        d3dDevice->CreateShaderResourceView(dxImg->GetResource(),
                                            &srv,
                                            pe::Dx12ImageViewImpl::From(iv)->GetCpuHandle());
        return iv;
    }
#endif

    static uint64_t SubresourceTightByteSize(WGPUTextureImpl *tex, uint32_t mip)
    {
        uint32_t blockW = 1;
        uint32_t blockH = 1;
        GetTexelBlockSize(tex->format, blockW, blockH);
        const uint32_t footprint = TexelBlockCopyFootprint(tex->format);
        const uint32_t mipW = MipExtent(tex->size.width, mip);
        const uint32_t mipH = MipExtent(tex->size.height, mip);
        const uint32_t mipD = (tex->dimension == WGPUTextureDimension_3D)
                                  ? MipExtent(tex->size.depthOrArrayLayers, mip)
                                  : 1u;
        const uint64_t blocksX = (static_cast<uint64_t>(mipW) + blockW - 1u) / blockW;
        const uint64_t blocksY = (static_cast<uint64_t>(mipH) + blockH - 1u) / blockH;
        return blocksX * blocksY * mipD * footprint;
    }

    static bool RecordCompressedZeroCopy(pe::CommandBuffer *cmd, WGPUTextureImpl *tex,
                                         const std::vector<std::pair<uint32_t, uint32_t>> &mipLayerPairs,
                                         PeImageAspectFlags aspectMask)
    {
        if (!pwgpu::IsCompressedFormat(tex->format) ||
            aspectMask != PE_IMAGE_ASPECT_COLOR)
            return false;

        if (mipLayerPairs.empty())
            return true;

        // Vulkan forbids vkCmdClearColorImage on compressed images, so zeroing happens via
        // copyBufferToImage from a host-visible buffer of zeros. Sizing that buffer to the
        // sum of all touched subresources scales with the full mip chain. Allocate exactly
        // the largest single subresource instead and replay it via bufferOffset=0 for every
        // region — the GPU reads the same zero range N times. Worst-case host memory drops
        // from O(mip0 * 4/3) to O(mip0), and StagingManager::Allocate failure now affects
        // only the largest subresource's footprint.
        vk::DeviceSize maxBytes = 0;
        for (const auto &p : mipLayerPairs)
        {
            const vk::DeviceSize bytes = static_cast<vk::DeviceSize>(SubresourceTightByteSize(tex, p.first));
            if (bytes > maxBytes)
                maxBytes = bytes;
        }
        if (maxBytes == 0)
            return true;

        pe::StagingAllocation alloc =
            pe::GetRHI().GetStagingManager()->Allocate(static_cast<size_t>(maxBytes));
        std::memset(alloc.data, 0, static_cast<size_t>(maxBytes));
        alloc.buffer->Flush(static_cast<size_t>(maxBytes), 0);

        std::vector<vk::BufferImageCopy2> regions;
        regions.reserve(mipLayerPairs.size());
        for (const auto &p : mipLayerPairs)
        {
            const uint32_t mip = p.first;
            const uint32_t mipW = MipExtent(tex->size.width, mip);
            const uint32_t mipH = MipExtent(tex->size.height, mip);
            const uint32_t mipD = (tex->dimension == WGPUTextureDimension_3D)
                                      ? MipExtent(tex->size.depthOrArrayLayers, mip)
                                      : 1u;

            vk::BufferImageCopy2 region{};
            region.bufferOffset = 0;
            region.bufferRowLength = 0;
            region.bufferImageHeight = 0;
            region.imageSubresource.aspectMask = vk::ImageAspectFlagBits::eColor;
            region.imageSubresource.mipLevel = mip;
            region.imageSubresource.baseArrayLayer =
                (tex->dimension == WGPUTextureDimension_3D) ? 0u : p.second;
            region.imageSubresource.layerCount = 1;
            region.imageOffset = vk::Offset3D{0, 0, 0};
            region.imageExtent = vk::Extent3D{mipW, mipH, mipD};
            regions.push_back(region);
        }

        vk::CopyBufferToImageInfo2 copyInfo{};
        copyInfo.srcBuffer = pe::GetVulkanBuffer(alloc.buffer);
        copyInfo.dstImage = pe::GetVulkanImage(tex->image);
        copyInfo.dstImageLayout = vk::ImageLayout::eTransferDstOptimal;
        copyInfo.regionCount = static_cast<uint32_t>(regions.size());
        copyInfo.pRegions = regions.data();
        pwgpu::FlushPendingBarriers(cmd);
        pe::GetVulkanCommandBuffer(cmd).copyBufferToImage2(copyInfo);

        cmd->AddAfterWaitCallback([alloc = std::move(alloc)]() mutable
                                  { pe::GetRHI().GetStagingManager()->SetUnused(alloc); });
        return true;
    }

#if defined(PE_WIN32)
    static void RecordDx12AttachmentZeroClear(pe::CommandBuffer *cmd,
                                              WGPUTextureImpl *tex,
                                              const std::vector<std::pair<uint32_t, uint32_t>> &mipLayerPairs,
                                              PeImageAspectFlags aspectMask,
                                              bool isDepthStencil)
    {
        auto *dxCmd = pe::Dx12CommandBufferImpl::From(cmd);
        ID3D12GraphicsCommandList *cmdList = dxCmd ? dxCmd->Get() : nullptr;
        if (!cmdList)
            return;

        D3D12_CLEAR_FLAGS dsvFlags = static_cast<D3D12_CLEAR_FLAGS>(0);
        if (isDepthStencil)
        {
            if ((aspectMask & PE_IMAGE_ASPECT_DEPTH) != 0 && HasDepthAspect(tex->format))
                dsvFlags |= D3D12_CLEAR_FLAG_DEPTH;
            if ((aspectMask & PE_IMAGE_ASPECT_STENCIL) != 0 && HasStencilAspect(tex->format))
                dsvFlags |= D3D12_CLEAR_FLAG_STENCIL;
            if (dsvFlags == 0)
                return;
        }

        pe::ImageBarrierInfo barrier{};
        barrier.image = tex->image;
        if (isDepthStencil)
        {
            barrier.layout = PE_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            barrier.stageFlags = PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS;
            barrier.accessMask = PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE;
        }
        else
        {
            barrier.layout = PE_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
            barrier.stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT;
            barrier.accessMask = PE_ACCESS_COLOR_ATTACHMENT_WRITE;
        }
        cmd->ImageBarrier(barrier);
        dxCmd->FlushBarriers();

        std::vector<std::pair<uint32_t, uint32_t>> pairs = mipLayerPairs;
        std::sort(pairs.begin(), pairs.end());
        pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());

        static constexpr float kZeroColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        const pe::Dx12ImageViewKind kind =
            isDepthStencil ? pe::Dx12ImageViewKind::Dsv : pe::Dx12ImageViewKind::Rtv;

        for (const auto &p : pairs)
        {
            pe::ImageViewDesc ivDesc{};
            ivDesc.format = PE_FORMAT_UNDEFINED;
            ivDesc.aspectMask = aspectMask;
            ivDesc.baseMipLevel = p.first;
            ivDesc.levelCount = 1;

            if (tex->dimension == WGPUTextureDimension_1D)
            {
                ivDesc.viewType = PE_IMAGE_VIEW_TYPE_1D;
                ivDesc.baseArrayLayer = 0;
                ivDesc.layerCount = 1;
            }
            else if (tex->dimension == WGPUTextureDimension_3D)
            {
                ivDesc.viewType = PE_IMAGE_VIEW_TYPE_3D;
                ivDesc.baseArrayLayer = 0;
                ivDesc.layerCount = MipExtent(tex->size.depthOrArrayLayers, p.first);
            }
            else if (tex->image->GetArrayLayers() > 1)
            {
                ivDesc.viewType = PE_IMAGE_VIEW_TYPE_2D_ARRAY;
                ivDesc.baseArrayLayer = p.second;
                ivDesc.layerCount = 1;
            }
            else
            {
                ivDesc.viewType = PE_IMAGE_VIEW_TYPE_2D;
                ivDesc.baseArrayLayer = 0;
                ivDesc.layerCount = 1;
            }

            pe::ImageView *tmpView =
                pe::Dx12ImageViewImpl::Create(tex->image, ivDesc, kind, "wgpu_zero_init");
            if (!tmpView)
                continue;

            const D3D12_CPU_DESCRIPTOR_HANDLE handle =
                pe::Dx12ImageViewImpl::From(tmpView)->GetCpuHandle();
            if (isDepthStencil)
                cmdList->ClearDepthStencilView(handle, dsvFlags, 0.0f, 0u, 0, nullptr);
            else
                cmdList->ClearRenderTargetView(handle, kZeroColor, 0, nullptr);

            cmd->AddAfterWaitCallback([tmpView]() mutable
                                      { pe::ImageView::Destroy(tmpView); });
        }
    }

    static bool RecordDx12ZeroCopy(pe::CommandBuffer *cmd, WGPUTextureImpl *tex,
                                   const std::vector<std::pair<uint32_t, uint32_t>> &mipLayerPairs,
                                   PeImageAspectFlags aspectMask)
    {
        if (aspectMask != PE_IMAGE_ASPECT_COLOR || tex->sampleCount != 1)
            return false;

        std::vector<std::pair<uint32_t, uint32_t>> pairs = mipLayerPairs;
        std::sort(pairs.begin(), pairs.end());
        pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());

        size_t i = 0;
        while (i < pairs.size())
        {
            const uint32_t mip = pairs[i].first;
            const uint32_t firstLayer = pairs[i].second;
            uint32_t layerCount = 1;
            while (i + layerCount < pairs.size() &&
                   pairs[i + layerCount].first == mip &&
                   pairs[i + layerCount].second == firstLayer + layerCount)
            {
                ++layerCount;
            }

            const uint64_t bytesPerSubresource = SubresourceTightByteSize(tex, mip);
            if (bytesPerSubresource > 0)
            {
                std::vector<uint8_t> zeros(static_cast<size_t>(bytesPerSubresource) * layerCount, 0);
                cmd->CopyDataToImageStaged(tex->image, zeros.data(), zeros.size(),
                                           firstLayer, layerCount, mip);
            }

            i += layerCount;
        }

        return true;
    }

    static bool RecordDx12DepthStencilZeroCopy(pe::CommandBuffer *cmd,
                                               WGPUTextureImpl *tex,
                                               const std::vector<std::pair<uint32_t, uint32_t>> &mipLayerPairs,
                                               PeImageAspectFlags aspectMask)
    {
        auto *dxCmd = pe::Dx12CommandBufferImpl::From(cmd);
        auto *dxImg = pe::Dx12ImageImpl::From(tex->image);
        ID3D12GraphicsCommandList *cmdList = dxCmd ? dxCmd->Get() : nullptr;
        if (!cmdList || !dxImg || !dxImg->GetResource() || tex->sampleCount != 1)
            return false;

        struct PlaneSpec
        {
            UINT planeSlice = 0;
            DXGI_FORMAT footprintFormat = DXGI_FORMAT_UNKNOWN;
            uint32_t bytesPerTexel = 0;
        };

        const DXGI_FORMAT viewFmt = dxImg->GetViewFormat();
        std::vector<PlaneSpec> planes;

        if ((aspectMask & PE_IMAGE_ASPECT_DEPTH) != 0 && HasDepthAspect(tex->format))
        {
            if (viewFmt == DXGI_FORMAT_D16_UNORM)
                planes.push_back({0u, DXGI_FORMAT_R16_UNORM, 2u});
            else if (viewFmt == DXGI_FORMAT_D32_FLOAT || viewFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
                planes.push_back({0u, DXGI_FORMAT_R32_FLOAT, 4u});
            else
                return false;
        }

        if ((aspectMask & PE_IMAGE_ASPECT_STENCIL) != 0 && HasStencilAspect(tex->format))
        {
            if (viewFmt == DXGI_FORMAT_D24_UNORM_S8_UINT || viewFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
                planes.push_back({1u, DXGI_FORMAT_R8_UINT, 1u});
            else
                return false;
        }

        if (planes.empty())
            return true;

        std::vector<std::pair<uint32_t, uint32_t>> pairs = mipLayerPairs;
        std::sort(pairs.begin(), pairs.end());
        pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());

        uint64_t maxBytes = 0;
        for (const PlaneSpec &plane : planes)
        {
            for (const auto &p : pairs)
            {
                const uint32_t mipW = MipExtent(tex->size.width, p.first);
                const uint32_t mipH = MipExtent(tex->size.height, p.first);
                const uint64_t rowBytes = static_cast<uint64_t>(mipW) * plane.bytesPerTexel;
                const uint64_t rowPitch =
                    (rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1ull) &
                    ~(static_cast<uint64_t>(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) - 1ull);
                const uint64_t sliceBytes =
                    (mipH > 1 ? static_cast<uint64_t>(mipH - 1) * rowPitch : 0ull) + rowBytes;
                maxBytes = std::max(maxBytes, std::max(sliceBytes, rowPitch));
            }
        }
        if (maxBytes == 0)
            return true;

        pe::Buffer *zeroBuf = nullptr;
        try
        {
            zeroBuf = pe::Buffer::Create({
                .size = static_cast<size_t>(maxBytes),
                .usage = PE_BUFFER_USAGE_TRANSFER_SRC,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "wgpu_dx12_ds_zero_init",
            });
        }
        catch (...)
        {
            return false;
        }
        if (!zeroBuf)
            return false;

        zeroBuf->Map();
        zeroBuf->Zero();
        zeroBuf->Flush();
        zeroBuf->Unmap();

        pe::ImageBarrierInfo dstBarrier{};
        dstBarrier.image = tex->image;
        dstBarrier.stageFlags = PE_STAGE_TRANSFER;
        dstBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
        dstBarrier.layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        cmd->ImageBarrier(dstBarrier);
        dxCmd->FlushBarriers();

        ID3D12Resource *zeroRes = pe::GetDx12BufferResource(zeroBuf);
        const UINT mipLevels = tex->image->GetMipLevels();
        const UINT arrayLayers = tex->image->GetArrayLayers();

        for (const PlaneSpec &plane : planes)
        {
            for (const auto &p : pairs)
            {
                const uint32_t mipW = MipExtent(tex->size.width, p.first);
                const uint32_t mipH = MipExtent(tex->size.height, p.first);
                const uint64_t rowBytes = static_cast<uint64_t>(mipW) * plane.bytesPerTexel;
                const uint64_t rowPitch =
                    (rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1ull) &
                    ~(static_cast<uint64_t>(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) - 1ull);

                D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                srcLoc.pResource = zeroRes;
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcLoc.PlacedFootprint.Offset = 0;
                srcLoc.PlacedFootprint.Footprint.Format = plane.footprintFormat;
                srcLoc.PlacedFootprint.Footprint.Width = mipW;
                srcLoc.PlacedFootprint.Footprint.Height = mipH;
                srcLoc.PlacedFootprint.Footprint.Depth = 1;
                srcLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(rowPitch);

                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource = dxImg->GetResource();
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex =
                    p.first + p.second * mipLevels + plane.planeSlice * mipLevels * arrayLayers;

                cmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            }
        }

        cmd->AddAfterWaitCallback([zeroBuf]() mutable
                                  { pe::Buffer::Destroy(zeroBuf); });
        return true;
    }
#endif

    // Records zeroing covering only the explicitly enumerated (mip, layer) subresources
    // for a single aspect. Clear commands handle ordinary formats; compressed color
    // images use zero-buffer copies because Vulkan forbids clearing compressed images.
    void RecordZeroInitTextureSubresources(pe::CommandBuffer *cmd, WGPUTextureImpl *tex,
                                           const std::vector<std::pair<uint32_t, uint32_t>> &mipLayerPairs,
                                           PeImageAspectFlags aspectMask)
    {
        if (!cmd || !tex || !tex->image || mipLayerPairs.empty())
            return;

#if defined(PE_WIN32)
        if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12)
        {
            if ((aspectMask & (PE_IMAGE_ASPECT_DEPTH | PE_IMAGE_ASPECT_STENCIL)) != 0)
            {
                auto *dxImg = pe::Dx12ImageImpl::From(tex->image);
                const bool hasAllowDepthStencil =
                    dxImg && dxImg->GetResource() &&
                    (dxImg->GetResource()->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
                if (hasAllowDepthStencil)
                {
                    RecordDx12AttachmentZeroClear(cmd, tex, mipLayerPairs, aspectMask, true);
                }
                else if (!RecordDx12DepthStencilZeroCopy(cmd, tex, mipLayerPairs, aspectMask))
                {
                    PE_WARN("[WebGPU] DX12 zero-init unavailable for depth/stencil texture '%s' without ALLOW_DEPTH_STENCIL",
                            tex->label.c_str());
                }
            }
            else if ((aspectMask & PE_IMAGE_ASPECT_COLOR) != 0 &&
                     (tex->image->GetUsage() & PE_IMAGE_USAGE_COLOR_ATTACHMENT) != 0)
            {
                RecordDx12AttachmentZeroClear(cmd, tex, mipLayerPairs, aspectMask, false);
            }
            else
            {
                RecordDx12ZeroCopy(cmd, tex, mipLayerPairs, aspectMask);
            }
            return;
        }
#endif

        vk::ImageAspectFlags vkAspectMask{};
        if (aspectMask & PE_IMAGE_ASPECT_COLOR)
            vkAspectMask |= vk::ImageAspectFlagBits::eColor;
        if (aspectMask & PE_IMAGE_ASPECT_DEPTH)
            vkAspectMask |= vk::ImageAspectFlagBits::eDepth;
        if (aspectMask & PE_IMAGE_ASPECT_STENCIL)
            vkAspectMask |= vk::ImageAspectFlagBits::eStencil;

        // stencil8 without S8_UINT lives in a combined depth-stencil VkFormat whose depth aspect is unused. Intel's
        // UHD 770 Vulkan driver can crash in a stencil-only vkCmdClearDepthStencilImage of such an image, and
        // clearing the unused depth too is harmless, so both aspects are cleared.
        const bool combinedStencil8 = tex->format == WGPUTextureFormat_Stencil8 && tex->device &&
                                      tex->device->resolvedStencil8 != VK_FORMAT_S8_UINT;
        if (combinedStencil8)
            vkAspectMask |= vk::ImageAspectFlagBits::eDepth;

        // Compute bounding box for the layout transition. A layout transition on
        // already-initialized neighbors is safe (data is preserved); only the actual zero
        // operations below are data-destructive, and they list exact subresources.
        uint32_t minMip = UINT32_MAX, maxMip = 0, minLayer = UINT32_MAX, maxLayer = 0;
        for (const auto &p : mipLayerPairs)
        {
            minMip = std::min(minMip, p.first);
            maxMip = std::max(maxMip, p.first);
            minLayer = std::min(minLayer, p.second);
            maxLayer = std::max(maxLayer, p.second);
        }

        pe::ImageBarrierInfo toTransfer{};
        toTransfer.image = tex->image;
        toTransfer.layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toTransfer.stageFlags = PE_STAGE_TRANSFER;
        toTransfer.accessMask = PE_ACCESS_TRANSFER_WRITE;
        toTransfer.baseMipLevel = minMip;
        toTransfer.mipLevels = maxMip - minMip + 1;
        toTransfer.baseArrayLayer = minLayer;
        toTransfer.arrayLayers = maxLayer - minLayer + 1;
        cmd->ImageBarrier(toTransfer);

        if (RecordCompressedZeroCopy(cmd, tex, mipLayerPairs, aspectMask))
            return;

        std::vector<vk::ImageSubresourceRange> ranges;
        ranges.reserve(mipLayerPairs.size());
        for (const auto &p : mipLayerPairs)
        {
            vk::ImageSubresourceRange r{};
            r.aspectMask = vkAspectMask;
            r.baseMipLevel = p.first;
            r.levelCount = 1;
            r.baseArrayLayer = p.second;
            r.layerCount = 1;
            ranges.push_back(r);
        }

        pwgpu::FlushPendingBarriers(cmd);
        if (IsDepthStencilFormat(tex->format))
        {
            vk::ClearDepthStencilValue dsValue{0.0f, 0u};
            pe::GetVulkanCommandBuffer(cmd).clearDepthStencilImage(pe::GetVulkanImage(tex->image),
                                                                   vk::ImageLayout::eTransferDstOptimal,
                                                                   &dsValue,
                                                                   static_cast<uint32_t>(ranges.size()),
                                                                   ranges.data());
        }
        else
        {
            vk::ClearColorValue colorValue{};
            colorValue.float32[0] = 0.0f;
            colorValue.float32[1] = 0.0f;
            colorValue.float32[2] = 0.0f;
            colorValue.float32[3] = 0.0f;
            pe::GetVulkanCommandBuffer(cmd).clearColorImage(pe::GetVulkanImage(tex->image),
                                                            vk::ImageLayout::eTransferDstOptimal,
                                                            &colorValue,
                                                            static_cast<uint32_t>(ranges.size()),
                                                            ranges.data());
        }
    }

    // Lazy-clear any uninitialized subresource within a view's range, recording into the
    // encoder's command buffer. Marks them initialized afterwards. Returns true iff any
    // clear was emitted (caller may want to know whether to insert a follow-up barrier).
    //
    // The clear mask for zeroing `pairs` of aspect `a`; the caller holds tex->stateMutex. Intel's UHD 770
    // Vulkan driver crashes in a later vkCmdClearDepthStencilImage once images that had only one aspect of a
    // combined depth-stencil format cleared are destroyed, so when the other aspect of every pair is
    // uninitialized too (its contents cannot be observed) it is zeroed in the same clear and marked initialized.
    // ponytail: a single-aspect clear remains when the other aspect already holds data; a render-pass clear
    // would avoid that one as well.
    static PeImageAspectFlags ZeroInitAspectMask(WGPUTextureImpl *tex, uint8_t a,
                                                 const std::vector<std::pair<uint32_t, uint32_t>> &pairs)
    {
        if (a != kAspectDepth && a != kAspectStencil)
            return PE_IMAGE_ASPECT_COLOR;

        const PeImageAspectFlags single = a == kAspectDepth ? PE_IMAGE_ASPECT_DEPTH : PE_IMAGE_ASPECT_STENCIL;
        const bool combined = pwgpu::HasDepthAspect(tex->format) && pwgpu::HasStencilAspect(tex->format);
        if (!combined)
            return single;

        const uint8_t other = a == kAspectDepth ? kAspectStencil : kAspectDepth;
        for (const auto &p : pairs)
        {
            if (!tex->uninitializedSubresources.count(MakeSubresourceKey(p.first, p.second, other)))
                return single;
        }

        for (const auto &p : pairs)
            tex->uninitializedSubresources.erase(MakeSubresourceKey(p.first, p.second, other));

        return PE_IMAGE_ASPECT_DEPTH | PE_IMAGE_ASPECT_STENCIL;
    }

    // Only the individual (mip, layer) subresources that are currently tracked as
    // uninitialized are cleared; untouched subresources in the same bounding range
    // keep their data. Previously this function issued a fused clear over the full
    // range, which destroyed canary data written by the user into subresources that
    // happened to share a view with a storeOp=Discard'd sibling. That over-clear
    // accounted for the bulk of the Sample/CopyToBuffer/CopyToTexture failures in
    // `webgpu:api,operation,resource_init,*` when `mipLevelCount>1` and
    // `uninitializeMethod="StoreOpClear"` (~148 subcase fails).
    bool LazyInitViewRangeOnEncoder(pe::CommandBuffer *cmd, WGPUTextureImpl *tex,
                                    uint32_t baseMip, uint32_t mipCount,
                                    uint32_t baseLayer, uint32_t layerCount,
                                    const std::vector<uint8_t> &aspects)
    {
        if (!cmd || !tex || !tex->image)
            return false;

        bool emittedAny = false;
        std::vector<std::pair<uint32_t, uint32_t>> toClear;
        {
            std::lock_guard<std::mutex> lk(tex->stateMutex);
            for (uint8_t a : aspects)
            {
                toClear.clear();
                for (uint32_t m = baseMip; m < baseMip + mipCount; ++m)
                    for (uint32_t l = baseLayer; l < baseLayer + layerCount; ++l)
                        if (tex->uninitializedSubresources.count(MakeSubresourceKey(m, l, a)))
                            toClear.emplace_back(m, l);
                if (toClear.empty())
                    continue;

                RecordZeroInitTextureSubresources(cmd, tex, toClear, ZeroInitAspectMask(tex, a, toClear));
                emittedAny = true;

                for (const auto &p : toClear)
                    tex->uninitializedSubresources.erase(MakeSubresourceKey(p.first, p.second, a));
            }
        }
        return emittedAny;
    }

    // Eager clear via a fresh command-buffer submission (used from createView when there
    // is no encoder context). Mirrors the buffer/texture eager-init pattern in Device.cpp.
    // Clears only the specific (mip, layer) subresources currently flagged uninitialized,
    // leaving all other subresources in the view's bounding range untouched so canary
    // data written by the user to initialized siblings survives.
    void LazyInitViewRangeViaQueue(WGPUTextureImpl *tex,
                                   uint32_t baseMip, uint32_t mipCount,
                                   uint32_t baseLayer, uint32_t layerCount,
                                   const std::vector<uint8_t> &aspects)
    {
        if (!tex || !tex->image || !tex->device || !tex->device->queue ||
            !tex->device->queue->peQueue)
            return;

        // Under a single lock: snapshot exact (aspect -> list of (mip,layer)) pairs that
        // need clearing, then mark them initialized so concurrent lookups see the state
        // change immediately. The GPU work itself doesn't need the lock held.
        std::vector<std::pair<PeImageAspectFlags, std::vector<std::pair<uint32_t, uint32_t>>>> work;
        {
            std::lock_guard<std::mutex> lk(tex->stateMutex);
            for (uint8_t a : aspects)
            {
                std::vector<std::pair<uint32_t, uint32_t>> pairs;
                for (uint32_t m = baseMip; m < baseMip + mipCount; ++m)
                    for (uint32_t l = baseLayer; l < baseLayer + layerCount; ++l)
                        if (tex->uninitializedSubresources.count(MakeSubresourceKey(m, l, a)))
                            pairs.emplace_back(m, l);
                if (pairs.empty())
                    continue;
                for (const auto &p : pairs)
                    tex->uninitializedSubresources.erase(MakeSubresourceKey(p.first, p.second, a));

                const PeImageAspectFlags aspectMask = ZeroInitAspectMask(tex, a, pairs);
                work.emplace_back(aspectMask, std::move(pairs));
            }
            if (work.empty())
                return;
        }

        WGPUQueueImpl *q = tex->device->queue;
        q->RecyclePendingSubmits();
        pe::CommandBuffer *cmd = q->peQueue->AcquireCommandBuffer();
        cmd->Begin();
        for (const auto &entry : work)
            RecordZeroInitTextureSubresources(cmd, tex, entry.second, entry.first);
        cmd->End();
        q->peQueue->Submit(1, &cmd, nullptr, nullptr);
        const uint64_t serial = q->peQueue->GetSubmissionCount();
        {
            std::lock_guard<std::mutex> lock(q->pendingMutex);
            q->pendingSubmits.push_back({cmd, serial});
        }
        q->lastSubmissionSerial.store(serial, std::memory_order_release);
        tex->lastUsageSerial.store(serial, std::memory_order_release);
    }

    pe::ImageView *TextureBindingImageView(WGPUTextureViewImpl *view)
    {
        if (!view)
            return nullptr;
        if (view->textureBindingView || view->storageBindingView || view->renderAttachmentView)
            return view->textureBindingView;
        return view->view;
    }

    pe::ImageView *StorageBindingImageView(WGPUTextureViewImpl *view)
    {
        if (!view)
            return nullptr;
        if (view->textureBindingView || view->storageBindingView || view->renderAttachmentView)
            return view->storageBindingView;
        return view->view;
    }

    pe::ImageView *RenderAttachmentImageView(WGPUTextureViewImpl *view)
    {
        if (!view)
            return nullptr;
        if (view->textureBindingView || view->storageBindingView || view->renderAttachmentView)
            return view->renderAttachmentView;
        return view->view;
    }

    bool HasNativeImageView(WGPUTextureViewImpl *view)
    {
        return view && (view->view || view->textureBindingView ||
                        view->storageBindingView || view->renderAttachmentView);
    }

    void DestroyNativeViewResources(WGPUTextureViewImpl *view)
    {
        if (!view)
            return;

        pe::ImageView *destroyed[4]{};
        uint32_t destroyedCount = 0;
        auto destroyOne = [&](pe::ImageView *&nativeView)
        {
            if (!nativeView)
                return;
            for (uint32_t i = 0; i < destroyedCount; ++i)
            {
                if (destroyed[i] == nativeView)
                {
                    nativeView = nullptr;
                    return;
                }
            }

            pe::ImageView *toDestroy = nativeView;
            destroyed[destroyedCount++] = toDestroy;
            pe::ImageView::Destroy(toDestroy);
            nativeView = nullptr;
        };

        destroyOne(view->view);
        destroyOne(view->textureBindingView);
        destroyOne(view->storageBindingView);
        destroyOne(view->renderAttachmentView);

        if (view->dx12SliceShadowImage)
        {
            pe::Image::Destroy(view->dx12SliceShadowImage);
            view->dx12SliceShadowImage = nullptr;
        }
    }

    bool TextureViewNeedsDx12SliceShadowSync(const WGPUTextureViewImpl *view)
    {
        return view &&
               view->dx12SliceShadowImage &&
               view->texture &&
               !view->texture->destroyed &&
               view->texture->image;
    }

    void SyncDx12TextureViewSliceShadow(pe::CommandBuffer *cmd, const WGPUTextureViewImpl *view)
    {
#if defined(PE_WIN32)
        if (!cmd ||
            pe::GetRHI().GetApi() != PE_GRAPHICS_API_DX12 ||
            !TextureViewNeedsDx12SliceShadowSync(view))
            return;

        pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(cmd);
        ID3D12GraphicsCommandList *list = dxCmd ? dxCmd->Get() : nullptr;
        pe::Dx12ImageImpl *srcImg = pe::Dx12ImageImpl::From(view->texture->image);
        pe::Dx12ImageImpl *dstImg = pe::Dx12ImageImpl::From(view->dx12SliceShadowImage);
        if (!list || !srcImg || !srcImg->GetResource() || !dstImg || !dstImg->GetResource())
            return;

        const DXGI_FORMAT srcViewFmt = srcImg->GetViewFormat();
        const bool hasTwoPlanes =
            srcViewFmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
            srcViewFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        const bool copyPlane0 =
            !hasTwoPlanes ||
            (view->aspect != WGPUTextureAspect_StencilOnly &&
             view->texture->format != WGPUTextureFormat_Stencil8);
        const bool copyPlane1 =
            hasTwoPlanes &&
            HasStencilAspect(view->texture->format) &&
            view->aspect != WGPUTextureAspect_DepthOnly;
        if (!copyPlane0 && !copyPlane1)
            return;

        const uint32_t layerCount = std::min(view->arrayLayerCount,
                                             view->dx12SliceShadowImage->GetArrayLayers());
        if (layerCount == 0)
            return;

        LazyInitViewRangeOnEncoder(cmd,
                                   view->texture,
                                   view->baseMipLevel,
                                   view->mipLevelCount,
                                   view->baseArrayLayer,
                                   layerCount,
                                   AspectsForView(view->texture->format, view->aspect));

        pe::ImageBarrierInfo srcToCopy{};
        srcToCopy.image = view->texture->image;
        srcToCopy.layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        srcToCopy.stageFlags = PE_STAGE_TRANSFER;
        srcToCopy.accessMask = PE_ACCESS_TRANSFER_READ;
        srcToCopy.baseMipLevel = view->baseMipLevel;
        srcToCopy.mipLevels = view->mipLevelCount;
        srcToCopy.baseArrayLayer = view->baseArrayLayer;
        srcToCopy.arrayLayers = layerCount;

        const UINT dstBaseMip = view->dx12SliceShadowImage->GetMipLevels() - view->mipLevelCount;
        pe::ImageBarrierInfo dstToCopy{};
        dstToCopy.image = view->dx12SliceShadowImage;
        dstToCopy.layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        dstToCopy.stageFlags = PE_STAGE_TRANSFER;
        dstToCopy.accessMask = PE_ACCESS_TRANSFER_WRITE;
        dstToCopy.baseMipLevel = dstBaseMip;
        dstToCopy.mipLevels = view->mipLevelCount;
        dstToCopy.baseArrayLayer = 0;
        dstToCopy.arrayLayers = layerCount;

        cmd->ImageBarrier(srcToCopy);
        cmd->ImageBarrier(dstToCopy);
        dxCmd->FlushBarriers();

        const UINT srcMipLevels = view->texture->image->GetMipLevels();
        const UINT srcArrayLayers = view->texture->image->GetArrayLayers();
        const UINT dstMipLevels = view->dx12SliceShadowImage->GetMipLevels();
        const UINT dstArrayLayers = view->dx12SliceShadowImage->GetArrayLayers();

        auto copyPlane = [&](UINT plane)
        {
            for (uint32_t layer = 0; layer < layerCount; ++layer)
            {
                const UINT srcLayer = view->baseArrayLayer + layer;
                const UINT dstLayer = layer;

                for (uint32_t m = 0; m < view->mipLevelCount; ++m)
                {
                    const UINT mip = view->baseMipLevel + m;

                    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                    srcLoc.pResource = srcImg->GetResource();
                    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    srcLoc.SubresourceIndex =
                        mip +
                        srcLayer * srcMipLevels +
                        plane * srcMipLevels * srcArrayLayers;

                    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                    dstLoc.pResource = dstImg->GetResource();
                    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    dstLoc.SubresourceIndex =
                        dstBaseMip + m +
                        dstLayer * dstMipLevels +
                        plane * dstMipLevels * dstArrayLayers;

                    list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
                }
            }
        };

        if (copyPlane0)
            copyPlane(0u);
        if (copyPlane1)
            copyPlane(1u);

        pe::ImageBarrierInfo dstToRead{};
        dstToRead.image = view->dx12SliceShadowImage;
        dstToRead.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dstToRead.stageFlags = PE_STAGE_ALL_COMMANDS;
        dstToRead.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
        dstToRead.baseMipLevel = dstBaseMip;
        dstToRead.mipLevels = view->mipLevelCount;
        dstToRead.baseArrayLayer = 0;
        dstToRead.arrayLayers = layerCount;

        pe::ImageBarrierInfo srcToRead{};
        srcToRead.image = view->texture->image;
        srcToRead.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        srcToRead.stageFlags = PE_STAGE_ALL_COMMANDS;
        srcToRead.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
        srcToRead.baseMipLevel = view->baseMipLevel;
        srcToRead.mipLevels = view->mipLevelCount;
        srcToRead.baseArrayLayer = view->baseArrayLayer;
        srcToRead.arrayLayers = layerCount;

        cmd->ImageBarrier(dstToRead);
        cmd->ImageBarrier(srcToRead);
        dxCmd->FlushBarriers();
#else
        (void)cmd;
        (void)view;
#endif
    }
} // namespace pwgpu

void TeardownTextureGpuResources(WGPUTextureImpl *texture)
{
    {
        std::lock_guard<std::mutex> lock(texture->childViewsMutex);
        for (auto *cv : texture->childViews)
        {
            pwgpu::DestroyNativeViewResources(cv);
        }
        texture->childViews.clear();
    }
    if (texture->image && !texture->isSwapchain)
    {
        pe::Image::Destroy(texture->image);
        texture->image = nullptr;
    }
}

extern "C"
{

    void wgpuTextureAddRef(WGPUTexture texture)
    {
        if (texture)
            texture->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuTextureRelease(WGPUTexture texture)
    {
        if (!texture)
            return;
        if (texture->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            if (texture->image && !texture->destroyed && !texture->isSwapchain)
            {
                pe::Image *image = texture->image;
                texture->image = nullptr;
                pwgpu::DeferDestroy(texture->device, [image]() mutable
                                    { pe::Image::Destroy(image); });
            }
            if (texture->device)
                pwgpu::ReleaseDevice(texture->device);
            delete texture;
        }
    }

    void wgpuTextureDestroy(WGPUTexture texture)
    {
        if (!texture || texture->destroyed)
            return;
        texture->destroyed = true;

        const uint64_t lastUsage = texture->lastUsageSerial.load(std::memory_order_acquire);
        if (lastUsage == 0 || !texture->device || !texture->device->queue)
        {
            TeardownTextureGpuResources(texture);
            return;
        }

        WGPUQueueImpl *queue = texture->device->queue;
        pe::Semaphore *sem = queue->GetSemaphore();
        const uint64_t completed = sem ? sem->GetValue() : 0;

        if (lastUsage <= completed)
        {
            TeardownTextureGpuResources(texture);
        }
        else
        {
            wgpuTextureAddRef(texture);
            std::lock_guard<std::mutex> lock(texture->device->pendingResourceDeletionsMutex);
            texture->device->pendingTextureDeletions.push_back({texture, lastUsage});
        }
    }

    WGPUTextureView wgpuTextureCreateView(WGPUTexture texture, WGPUTextureViewDescriptor const *descriptor)
    {
        if (!texture)
            return nullptr;

        auto reportValidation = [&](const char *what) -> WGPUTextureView
        {
            if (what && texture->device)
            {
                std::string msg = std::string("wgpuTextureCreateView: ") + what;
                texture->device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
            }
            auto *bad = new WGPUTextureViewImpl();
            wgpuTextureAddRef(texture);
            bad->texture = texture;
            if (descriptor && descriptor->label.data)
                bad->label = pwgpu::ToString(descriptor->label);
            return bad;
        };

        if (descriptor &&
            !pwgpu::ValidateChainedStruct(
                texture->device, descriptor->nextInChain,
                {WGPUSType_TextureComponentSwizzleDescriptor},
                "wgpuTextureCreateView", "WGPUTextureViewDescriptor"))
            return reportValidation(nullptr);

        if (texture->invalid)
            return reportValidation("texture is invalid");

        // A destroyed texture still gets a validated view with its resolved descriptor, which
        // createBindGroup checks; only the native views are skipped, and any use is reported at
        // queue.submit() (§3.3).
        const bool destroyed = texture->destroyed;

        WGPUTextureViewDescriptor resolved{};
        resolved.format = WGPUTextureFormat_Undefined;
        resolved.dimension = WGPUTextureViewDimension_Undefined;
        resolved.baseMipLevel = 0;
        resolved.mipLevelCount = WGPU_MIP_LEVEL_COUNT_UNDEFINED;
        resolved.baseArrayLayer = 0;
        resolved.arrayLayerCount = WGPU_ARRAY_LAYER_COUNT_UNDEFINED;
        resolved.aspect = WGPUTextureAspect_Undefined;
        resolved.usage = WGPUTextureUsage_None;
        if (descriptor)
            resolved = *descriptor;

        if (resolved.aspect == WGPUTextureAspect_Undefined)
            resolved.aspect = WGPUTextureAspect_All;

        if (resolved.format == WGPUTextureFormat_Undefined)
        {
            if (resolved.aspect != WGPUTextureAspect_All)
            {
                WGPUTextureFormat aspectFmt = pwgpu::ResolveAspectFormat(texture->format, resolved.aspect);
                resolved.format = (aspectFmt != WGPUTextureFormat_Undefined) ? aspectFmt : texture->format;
            }
            else
            {
                resolved.format = texture->format;
            }
        }

        // Early range checks before resolving defaults to prevent unsigned wraparound.
        if (resolved.baseMipLevel >= texture->mipLevelCount)
            return reportValidation("baseMipLevel is out of range");

        const uint32_t textureArrayLayers = (texture->dimension == WGPUTextureDimension_2D)
                                                ? texture->size.depthOrArrayLayers
                                                : 1u;

        if (resolved.baseArrayLayer >= textureArrayLayers)
            return reportValidation("baseArrayLayer is out of range");

        if (resolved.mipLevelCount == WGPU_MIP_LEVEL_COUNT_UNDEFINED)
            resolved.mipLevelCount = texture->mipLevelCount - resolved.baseMipLevel;

        if (resolved.dimension == WGPUTextureViewDimension_Undefined)
        {
            switch (texture->dimension)
            {
            case WGPUTextureDimension_1D:
                resolved.dimension = WGPUTextureViewDimension_1D;
                break;
            case WGPUTextureDimension_2D:
                resolved.dimension = (texture->size.depthOrArrayLayers == 1)
                                         ? WGPUTextureViewDimension_2D
                                         : WGPUTextureViewDimension_2DArray;
                break;
            case WGPUTextureDimension_3D:
                resolved.dimension = WGPUTextureViewDimension_3D;
                break;
            default:
                resolved.dimension = WGPUTextureViewDimension_2D;
                break;
            }
        }

        if (resolved.arrayLayerCount == WGPU_ARRAY_LAYER_COUNT_UNDEFINED)
        {
            switch (resolved.dimension)
            {
            case WGPUTextureViewDimension_1D:
            case WGPUTextureViewDimension_2D:
            case WGPUTextureViewDimension_3D:
                resolved.arrayLayerCount = 1;
                break;
            case WGPUTextureViewDimension_Cube:
                resolved.arrayLayerCount = 6;
                break;
            case WGPUTextureViewDimension_2DArray:
            case WGPUTextureViewDimension_CubeArray:
                resolved.arrayLayerCount = textureArrayLayers - resolved.baseArrayLayer;
                break;
            default:
                resolved.arrayLayerCount = 1;
                break;
            }
        }

        if (resolved.usage == WGPUTextureUsage_None)
            resolved.usage = texture->usage;

        if (!pwgpu::AspectPresentInFormat(resolved.aspect, texture->format))
            return reportValidation("aspect not present in texture format");

        if (resolved.aspect == WGPUTextureAspect_All)
        {
            bool fmtOk = (resolved.format == texture->format);
            if (!fmtOk)
            {
                for (auto vf : texture->viewFormats)
                {
                    if (vf == resolved.format)
                    {
                        fmtOk = true;
                        break;
                    }
                }
            }
            if (!fmtOk)
                return reportValidation("view format must equal texture format or be in viewFormats");
        }
        else
        {
            WGPUTextureFormat expected = pwgpu::ResolveAspectFormat(texture->format, resolved.aspect);
            if (expected != WGPUTextureFormat_Undefined && resolved.format != expected)
                return reportValidation("view format must equal the resolved aspect format");
        }

        WGPUTextureUsage viewUsage = static_cast<WGPUTextureUsage>(resolved.usage);
        if ((viewUsage & ~texture->usage) != 0)
            return reportValidation("view usage must be a subset of texture usage");

        if ((texture->usage & WGPUTextureUsage_TransientAttachment) && viewUsage != texture->usage)
            return reportValidation("a view of a TRANSIENT_ATTACHMENT texture must have the texture's usage");

        const bool tier1 =
            texture->device &&
            wgpuDeviceHasFeature(texture->device, WGPUFeatureName_TextureFormatsTier1) == WGPU_TRUE;
        if (viewUsage & WGPUTextureUsage_RenderAttachment)
        {
            if (!pwgpu::IsRenderableFormat(resolved.format) &&
                !(tier1 && pwgpu::IsRenderableFormatTier1(resolved.format)))
                return reportValidation("RENDER_ATTACHMENT requires a renderable view format");
            if (resolved.format == WGPUTextureFormat_RG11B10Ufloat &&
                wgpuDeviceHasFeature(texture->device,
                                     WGPUFeatureName_RG11B10UfloatRenderable) != WGPU_TRUE)
                return reportValidation(
                    "RG11B10Ufloat + RENDER_ATTACHMENT requires RG11B10UfloatRenderable feature");
        }
        if (viewUsage & WGPUTextureUsage_StorageBinding)
        {
            if (!pwgpu::SupportsStorageBinding(resolved.format) &&
                !(tier1 && pwgpu::SupportsStorageBindingTier1(resolved.format)))
                return reportValidation("STORAGE_BINDING requires a storage-capable view format");
            if (resolved.format == WGPUTextureFormat_BGRA8Unorm &&
                wgpuDeviceHasFeature(texture->device,
                                     WGPUFeatureName_BGRA8UnormStorage) != WGPU_TRUE)
                return reportValidation(
                    "BGRA8Unorm + STORAGE_BINDING requires BGRA8UnormStorage feature");
        }

        if (resolved.mipLevelCount == 0)
            return reportValidation("mipLevelCount must be > 0");
        if (uint64_t(resolved.baseMipLevel) + resolved.mipLevelCount > texture->mipLevelCount)
            return reportValidation("baseMipLevel + mipLevelCount exceeds texture mipLevelCount");

        if (resolved.arrayLayerCount == 0)
            return reportValidation("arrayLayerCount must be > 0");
        if (uint64_t(resolved.baseArrayLayer) + resolved.arrayLayerCount > textureArrayLayers)
            return reportValidation("baseArrayLayer + arrayLayerCount exceeds texture array layers");

        if (texture->sampleCount > 1 && resolved.dimension != WGPUTextureViewDimension_2D)
            return reportValidation("multisampled texture view dimension must be 2d");

        const WGPUTextureComponentSwizzleDescriptor *swizzleExt =
            pwgpu::FindChained<WGPUTextureComponentSwizzleDescriptor>(
                resolved.nextInChain, WGPUSType_TextureComponentSwizzleDescriptor);
        WGPUComponentSwizzle sR = WGPUComponentSwizzle_R;
        WGPUComponentSwizzle sG = WGPUComponentSwizzle_G;
        WGPUComponentSwizzle sB = WGPUComponentSwizzle_B;
        WGPUComponentSwizzle sA = WGPUComponentSwizzle_A;
        auto isIdentitySwizzle = [&]()
        {
            return sR == WGPUComponentSwizzle_R && sG == WGPUComponentSwizzle_G &&
                   sB == WGPUComponentSwizzle_B && sA == WGPUComponentSwizzle_A;
        };
        if (swizzleExt)
        {
            auto resolveSwizzle = [](WGPUComponentSwizzle v, WGPUComponentSwizzle identity)
            {
                return (v == WGPUComponentSwizzle_Undefined) ? identity : v;
            };
            sR = resolveSwizzle(swizzleExt->swizzle.r, WGPUComponentSwizzle_R);
            sG = resolveSwizzle(swizzleExt->swizzle.g, WGPUComponentSwizzle_G);
            sB = resolveSwizzle(swizzleExt->swizzle.b, WGPUComponentSwizzle_B);
            sA = resolveSwizzle(swizzleExt->swizzle.a, WGPUComponentSwizzle_A);

            const bool isIdentity = isIdentitySwizzle();
            const bool featureEnabled =
                texture->device &&
                wgpuDeviceHasFeature(texture->device,
                                     WGPUFeatureName_TextureComponentSwizzle) == WGPU_TRUE;
            if (!isIdentity && !featureEnabled)
                return reportValidation(
                    "non-identity swizzle requires the texture-component-swizzle feature");
        }

        switch (resolved.dimension)
        {
        case WGPUTextureViewDimension_1D:
            if (texture->dimension != WGPUTextureDimension_1D)
                return reportValidation("1d view requires 1d texture");
            if (resolved.arrayLayerCount != 1)
                return reportValidation("1d view arrayLayerCount must be 1");
            break;
        case WGPUTextureViewDimension_2D:
            if (texture->dimension != WGPUTextureDimension_2D)
                return reportValidation("2d view requires 2d texture");
            if (resolved.arrayLayerCount != 1)
                return reportValidation("2d view arrayLayerCount must be 1");
            break;
        case WGPUTextureViewDimension_2DArray:
            if (texture->dimension != WGPUTextureDimension_2D)
                return reportValidation("2d-array view requires 2d texture");
            break;
        case WGPUTextureViewDimension_Cube:
            if (texture->dimension != WGPUTextureDimension_2D)
                return reportValidation("cube view requires 2d texture");
            if (resolved.arrayLayerCount != 6)
                return reportValidation("cube view arrayLayerCount must be 6");
            if (texture->size.width != texture->size.height)
                return reportValidation("cube view requires square texture");
            break;
        case WGPUTextureViewDimension_CubeArray:
            if (texture->dimension != WGPUTextureDimension_2D)
                return reportValidation("cube-array view requires 2d texture");
            if (resolved.arrayLayerCount % 6 != 0)
                return reportValidation("cube-array view arrayLayerCount must be a multiple of 6");
            if (texture->size.width != texture->size.height)
                return reportValidation("cube-array view requires square texture");
            if (!texture->device ||
                wgpuDeviceHasFeature(texture->device,
                                     WGPUFeatureName_CoreFeaturesAndLimits) != WGPU_TRUE)
                return reportValidation(
                    "cube-array view requires the core-features-and-limits feature");
            break;
        case WGPUTextureViewDimension_3D:
            if (texture->dimension != WGPUTextureDimension_3D)
                return reportValidation("3d view requires 3d texture");
            if (resolved.arrayLayerCount != 1)
                return reportValidation("3d view arrayLayerCount must be 1");
            break;
        default:
            break;
        }

        // §23.x: ensure any uninitialized subresources covered by this view become zero
        // before the view is observable. Eager-init at create-time covers fresh textures;
        // this path catches subresources that were marked uninitialized by storeOp=Discard.
        // Skips RENDER_ATTACHMENT-only views (the next render pass with loadOp=Load will
        // do its own pre-pass clear) and STORAGE_BINDING-only views (compute writes
        // overwrite contents anyway).
        if (texture->image &&
            !destroyed &&
            (viewUsage & WGPUTextureUsage_RenderAttachment) == 0 &&
            (viewUsage & (WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopySrc)) != 0)
        {
            auto aspects = pwgpu::AspectsForView(texture->format, resolved.aspect);
            pwgpu::LazyInitViewRangeViaQueue(texture,
                                             resolved.baseMipLevel, resolved.mipLevelCount,
                                             resolved.baseArrayLayer, resolved.arrayLayerCount,
                                             aspects);
        }

        auto *view = new WGPUTextureViewImpl();
        wgpuTextureAddRef(texture);
        view->texture = texture;
        view->format = resolved.format;
        view->dimension = resolved.dimension;
        view->usage = viewUsage;
        view->baseMipLevel = resolved.baseMipLevel;
        view->mipLevelCount = resolved.mipLevelCount;
        view->baseArrayLayer = resolved.baseArrayLayer;
        view->arrayLayerCount = resolved.arrayLayerCount;
        view->aspect = resolved.aspect;
        view->swizzle = {sR, sG, sB, sA};
        view->hasNonIdentitySwizzle = !isIdentitySwizzle();
        if (descriptor && descriptor->label.data)
            view->label = pwgpu::ToString(descriptor->label);

        if (viewUsage & WGPUTextureUsage_RenderAttachment)
        {
            uint32_t mipW = std::max(1u, texture->size.width >> resolved.baseMipLevel);
            uint32_t mipH = std::max(1u, texture->size.height >> resolved.baseMipLevel);
            view->renderExtent = {mipW, mipH, 1};
        }

        // Vulkan rejects vkCreateImageView on an image whose usage has no view-usable bits
        // (e.g. a copy-only WebGPU texture). The WebGPU view object is still legal — it just
        // can't be bound to anything — so skip the native view creation in that case.
        constexpr WGPUTextureUsage kVkViewableUsages =
            WGPUTextureUsage_TextureBinding | WGPUTextureUsage_StorageBinding |
            WGPUTextureUsage_RenderAttachment;
        if (texture->image && !destroyed && (viewUsage & kVkViewableUsages) != 0)
        {
            const std::string viewName = view->label.empty()
                                             ? (texture->label + "_view")
                                             : view->label;
#if defined(PE_WIN32)
            if (pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12)
            {
                const bool isArrayed2dSlice =
                    resolved.dimension == WGPUTextureViewDimension_2D &&
                    texture->image->GetArrayLayers() > 1;
                const bool isArrayedCubeSlice =
                    resolved.dimension == WGPUTextureViewDimension_Cube &&
                    texture->image->GetArrayLayers() > 6;
                const bool needsSliceShadow =
                    (viewUsage & WGPUTextureUsage_TextureBinding) != 0 &&
                    resolved.baseArrayLayer > 0 &&
                    (isArrayed2dSlice || isArrayedCubeSlice);

                if (needsSliceShadow)
                {
                    view->dx12SliceShadowImage = pwgpu::CreateDx12SliceShadowImage(
                        texture, resolved, viewName);
                    if (!view->dx12SliceShadowImage)
                    {
                        if (texture->device)
                        {
                            texture->device->reportError(
                                WGPUErrorType_OutOfMemory,
                                pwgpu::ToStringView(
                                    "wgpuTextureCreateView: DX12 slice shadow image allocation failed"));
                        }
                        return view;
                    }
                }

                bool nativeCreationFailed = false;
                auto createNative = [&](pe::ImageView *&slot,
                                        pe::Dx12ImageViewKind kind,
                                        const char *suffix,
                                        pe::Image *targetImageOverride = nullptr)
                {
                    try
                    {
                        slot = pwgpu::CreateDx12TextureView(texture,
                                                            resolved,
                                                            view->swizzle,
                                                            kind,
                                                            viewName + suffix,
                                                            targetImageOverride);
                        if (!slot)
                            nativeCreationFailed = true;
                        if (!view->view)
                            view->view = slot;
                    }
                    catch (...)
                    {
                        slot = nullptr;
                        nativeCreationFailed = true;
                    }
                };

                if (viewUsage & WGPUTextureUsage_TextureBinding)
                {
                    createNative(view->textureBindingView,
                                 pe::Dx12ImageViewKind::Srv,
                                 "_srv",
                                 view->dx12SliceShadowImage);
                }
                if (viewUsage & WGPUTextureUsage_StorageBinding)
                    createNative(view->storageBindingView, pe::Dx12ImageViewKind::Uav, "_uav");
                if (viewUsage & WGPUTextureUsage_RenderAttachment)
                {
                    // A 3D color attachment view needs the render pass depthSlice
                    // before DX12 can create the RTV; beginRenderPass owns that slice view.
                    if (resolved.dimension != WGPUTextureViewDimension_3D)
                    {
                        createNative(view->renderAttachmentView,
                                     pwgpu::IsDepthStencilFormat(resolved.format)
                                         ? pe::Dx12ImageViewKind::Dsv
                                         : pe::Dx12ImageViewKind::Rtv,
                                     "_attachment");
                    }
                }

                if (nativeCreationFailed)
                {
                    pwgpu::DestroyNativeViewResources(view);
                }
            }
            else
#endif
            {
                VkFormat vkFmt;
                // Combined depth-stencil VkImages aren't created with MUTABLE_FORMAT_BIT,
                // so an aspect-only view (e.g. depth24plus over depth24plus-stencil8)
                // must keep the image's format; aspectMask alone selects the plane.
                const bool combinedDS =
                    pwgpu::HasDepthAspect(texture->format) && pwgpu::HasStencilAspect(texture->format);
                if (resolved.format == texture->format || combinedDS)
                    vkFmt = static_cast<VkFormat>(pe::ToVkFormat(texture->image->GetFormat()));
                else
                    vkFmt = pwgpu::ToVkFormat(resolved.format);
                vk::ImageViewType vkViewType = vk::ImageViewType::e2D;
                switch (resolved.dimension)
                {
                case WGPUTextureViewDimension_1D:
                    vkViewType = vk::ImageViewType::e1D;
                    break;
                case WGPUTextureViewDimension_2D:
                    vkViewType = vk::ImageViewType::e2D;
                    break;
                case WGPUTextureViewDimension_2DArray:
                    vkViewType = vk::ImageViewType::e2DArray;
                    break;
                case WGPUTextureViewDimension_Cube:
                    vkViewType = vk::ImageViewType::eCube;
                    break;
                case WGPUTextureViewDimension_CubeArray:
                    vkViewType = vk::ImageViewType::eCubeArray;
                    break;
                case WGPUTextureViewDimension_3D:
                    vkViewType = vk::ImageViewType::e3D;
                    break;
                default:
                    break;
                }

                vk::ImageViewCreateInfo ivci{};
                ivci.image = pe::GetVulkanImage(texture->image);
                ivci.viewType = vkViewType;
                ivci.format = static_cast<vk::Format>(vkFmt);
                ivci.subresourceRange.aspectMask = pwgpu::ToVkAspect(resolved.aspect, resolved.format);
                ivci.subresourceRange.baseMipLevel = resolved.baseMipLevel;
                ivci.subresourceRange.levelCount = resolved.mipLevelCount;
                ivci.subresourceRange.baseArrayLayer = resolved.baseArrayLayer;
                ivci.subresourceRange.layerCount = resolved.arrayLayerCount;

                auto toVkSwizzle = [](WGPUComponentSwizzle s, vk::ComponentSwizzle identity)
                {
                    switch (s)
                    {
                    case WGPUComponentSwizzle_Zero:
                        return vk::ComponentSwizzle::eZero;
                    case WGPUComponentSwizzle_One:
                        return vk::ComponentSwizzle::eOne;
                    case WGPUComponentSwizzle_R:
                        return vk::ComponentSwizzle::eR;
                    case WGPUComponentSwizzle_G:
                        return vk::ComponentSwizzle::eG;
                    case WGPUComponentSwizzle_B:
                        return vk::ComponentSwizzle::eB;
                    case WGPUComponentSwizzle_A:
                        return vk::ComponentSwizzle::eA;
                    default:
                        return identity;
                    }
                };
                ivci.components.r = toVkSwizzle(sR, vk::ComponentSwizzle::eR);
                ivci.components.g = toVkSwizzle(sG, vk::ComponentSwizzle::eG);
                ivci.components.b = toVkSwizzle(sB, vk::ComponentSwizzle::eB);
                ivci.components.a = toVkSwizzle(sA, vk::ComponentSwizzle::eA);

                // A depth texel is (D, 0, 0, 1). The Intel UHD 770 driver feeds a G, B or A source to the
                // depth comparison as 0 instead of applying the swizzle to the comparison result, so those
                // sources are spelled as the constants they are. An identity view stays identity, which
                // Vulkan requires of an attachment view.
                const bool depthView =
                    pwgpu::HasDepthAspect(resolved.format) &&
                    resolved.aspect != WGPUTextureAspect_StencilOnly;
                if (depthView && view->hasNonIdentitySwizzle)
                {
                    auto toDepthConstant = [](vk::ComponentSwizzle s)
                    {
                        if (s == vk::ComponentSwizzle::eG || s == vk::ComponentSwizzle::eB)
                            return vk::ComponentSwizzle::eZero;

                        if (s == vk::ComponentSwizzle::eA)
                            return vk::ComponentSwizzle::eOne;

                        return s;
                    };
                    ivci.components.r = toDepthConstant(ivci.components.r);
                    ivci.components.g = toDepthConstant(ivci.components.g);
                    ivci.components.b = toDepthConstant(ivci.components.b);
                    ivci.components.a = toDepthConstant(ivci.components.a);
                }

                try
                {
                    view->view = pe::VulkanImageViewImpl::Create(texture->image, ivci, viewName);
                    view->textureBindingView = view->view;
                    view->storageBindingView = view->view;
                    view->renderAttachmentView = view->view;
                }
                catch (...)
                {
                    view->view = nullptr;
                }
            }

            bool deferredNativeView = false;
#if defined(PE_WIN32)
            deferredNativeView = pe::GetRHI().GetApi() == PE_GRAPHICS_API_DX12 &&
                                 resolved.dimension == WGPUTextureViewDimension_3D &&
                                 (viewUsage & WGPUTextureUsage_RenderAttachment) != 0;
#endif
            if (!deferredNativeView && !pwgpu::HasNativeImageView(view) && texture->device)
            {
                texture->device->reportError(
                    WGPUErrorType_Validation,
                    pwgpu::ToStringView("wgpuTextureCreateView: native image view creation failed"));
            }
        }

        if (pwgpu::HasNativeImageView(view))
        {
            std::lock_guard<std::mutex> lock(texture->childViewsMutex);
            texture->childViews.push_back(view);
        }

        return view;
    }

    uint32_t wgpuTextureGetWidth(WGPUTexture texture)
    {
        return texture ? texture->size.width : 0;
    }
    uint32_t wgpuTextureGetHeight(WGPUTexture texture)
    {
        return texture ? texture->size.height : 0;
    }
    uint32_t wgpuTextureGetDepthOrArrayLayers(WGPUTexture texture)
    {
        return texture ? texture->size.depthOrArrayLayers : 0;
    }
    uint32_t wgpuTextureGetMipLevelCount(WGPUTexture texture)
    {
        return texture ? texture->mipLevelCount : 0;
    }
    uint32_t wgpuTextureGetSampleCount(WGPUTexture texture)
    {
        return texture ? texture->sampleCount : 0;
    }
    WGPUTextureFormat wgpuTextureGetFormat(WGPUTexture texture)
    {
        return texture ? texture->format : WGPUTextureFormat_Undefined;
    }
    WGPUTextureDimension wgpuTextureGetDimension(WGPUTexture texture)
    {
        return texture ? texture->dimension : WGPUTextureDimension_2D;
    }
    WGPUTextureUsage wgpuTextureGetUsage(WGPUTexture texture)
    {
        return texture ? texture->usage : WGPUTextureUsage_None;
    }

    WGPUTextureViewDimension wgpuTextureGetTextureBindingViewDimension(WGPUTexture texture)
    {
        if (!texture)
            return WGPUTextureViewDimension_Undefined;
        return texture->textureBindingViewDimension;
    }

    void wgpuTextureSetLabel(WGPUTexture texture, WGPUStringView label)
    {
        if (texture)
            texture->label = pwgpu::ToString(label);
    }

    void wgpuTextureViewAddRef(WGPUTextureView view)
    {
        if (view)
            view->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuTextureViewRelease(WGPUTextureView view)
    {
        if (!view)
            return;
        if (view->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            WGPUTextureImpl *texture = view->texture;
            if (texture)
            {
                std::lock_guard<std::mutex> lock(texture->childViewsMutex);
                auto &cv = texture->childViews;
                cv.erase(std::remove(cv.begin(), cv.end(), view), cv.end());
            }
            // Submitted command buffers and descriptor sets may still reference the
            // native views and any DX12 slice shadow image; the texture stays alive
            // until they are destroyed.
            pwgpu::DeferDestroy(texture ? texture->device : nullptr, [view, texture]()
                                {
                                    pwgpu::DestroyNativeViewResources(view);
                                    if (texture)
                                        wgpuTextureRelease(texture);
                                    delete view; });
        }
    }

    void wgpuTextureViewSetLabel(WGPUTextureView view, WGPUStringView label)
    {
        if (view)
            view->label = pwgpu::ToString(label);
    }

} // extern "C"
