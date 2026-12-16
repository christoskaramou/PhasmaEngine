#include "Surface.h"
#include "Device.h"
#include "Texture.h"
#include "Adapter.h"
#include "FormatMap.h"
#include "Utils.h"
#include "API/Queue.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Swapchain.h"
#include "API/Vulkan/VulkanImageImpl.h"

extern "C" void wgpuTextureRelease(WGPUTexture);

namespace
{
    WGPUPresentMode PePresentModeToWGPU(PePresentMode mode)
    {
        switch (mode)
        {
        case PE_PRESENT_MODE_IMMEDIATE:
            return WGPUPresentMode_Immediate;
        case PE_PRESENT_MODE_MAILBOX:
            return WGPUPresentMode_Mailbox;
        case PE_PRESENT_MODE_FIFO:
            return WGPUPresentMode_Fifo;
        case PE_PRESENT_MODE_FIFO_RELAXED:
            return WGPUPresentMode_FifoRelaxed;
        default:
            return WGPUPresentMode_Fifo;
        }
    }

    PePresentMode WGPUPresentModeToPe(WGPUPresentMode mode)
    {
        switch (mode)
        {
        case WGPUPresentMode_Immediate:
            return PE_PRESENT_MODE_IMMEDIATE;
        case WGPUPresentMode_Mailbox:
            return PE_PRESENT_MODE_MAILBOX;
        case WGPUPresentMode_FifoRelaxed:
            return PE_PRESENT_MODE_FIFO_RELAXED;
        default:
            return PE_PRESENT_MODE_FIFO;
        }
    }

    void ExpireCurrentTexture(WGPUSurfaceImpl *surface)
    {
        if (surface->currentTexture)
        {
            wgpuTextureDestroy(surface->currentTexture);
            wgpuTextureRelease(surface->currentTexture);
            surface->currentTexture = nullptr;
        }
        surface->currentImageIndex = UINT32_MAX;
    }

    // RebuildSwapchain()/RecreateSurface() destroy and recreate the pe objects.
    void RefreshNativeSurface(WGPUSurfaceImpl *surface)
    {
        if (!surface || surface->ownsNativeSurface || !surface->rhi)
            return;

        surface->surface = surface->rhi->GetSurface();
        if (surface->swapchain != surface->rhi->GetSwapchain())
        {
            ExpireCurrentTexture(surface);
            surface->needsSwapchainRebuild = false;
            surface->swapchain = surface->rhi->GetSwapchain();
        }
    }

    void ReclaimAndReleaseDevice(WGPUSurfaceImpl *surface)
    {
        if (!surface || !surface->device)
            return;

        if (surface->rhi)
            surface->rhi->WaitDeviceIdle();

        surface->device->ReclaimCompletedDeferredResources();
        pwgpu::ReleaseDevice(surface->device);
        surface->device = nullptr;
    }

    void RebuildOwnedSwapchain(WGPUSurfaceImpl *surface,
                               const WGPUSurfaceConfiguration *config,
                               bool isVulkan)
    {
        if (!surface->surface || !surface->surface->IsPresentable())
            return;

        surface->rhi->WaitDeviceIdle();
        if (surface->device)
            surface->device->ReclaimCompletedDeferredResources();

        pe::Swapchain::Destroy(surface->swapchain);
        delete surface->acquireSemaphore;
        surface->acquireSemaphore = isVulkan ? new pe::Semaphore(false, "wgpu_acquire") : nullptr;

        surface->surface->SetActualExtent({0, 0, config->width, config->height});
        surface->surface->SetPresentMode(WGPUPresentModeToPe(config->presentMode));

        pe::SwapchainDesc scDesc{};
        scDesc.window = surface->foreignWindow;
        scDesc.surface = surface->surface;
        scDesc.width = config->width;
        scDesc.height = config->height;
        scDesc.presentMode = surface->surface->GetPresentMode();
        scDesc.backbufferCount = 2;
        scDesc.name = surface->label.empty() ? "wgpu_hwnd_swapchain" : surface->label;

        try
        {
            surface->swapchain = pe::Swapchain::Create(scDesc);
            surface->needsSwapchainRebuild = !surface->swapchain;
        }
        catch (const std::exception &e)
        {
            PE_WARN("[WebGPU] RebuildSwapchain: pe::Swapchain::Create failed: %s", e.what());
            surface->swapchain = nullptr;
        }
        catch (...)
        {
            PE_WARN("[WebGPU] RebuildSwapchain: pe::Swapchain::Create failed with unknown exception");
            surface->swapchain = nullptr;
        }
    }

    // The RHI creates no swapchain for a WebGPU-owned window and a live one never follows the
    // window size or present mode; mirrors RuntimeSceneRenderer::Resize.
    void RebuildSwapchain(WGPUSurfaceImpl *surface, const WGPUSurfaceConfiguration *config)
    {
        pe::RHI *rhi = surface->rhi;
        if (!rhi)
            return;

        const bool isVulkan = rhi->GetApi() == PE_GRAPHICS_API_VULKAN;
        if (surface->ownsNativeSurface)
        {
            RebuildOwnedSwapchain(surface, config, isVulkan);
            return;
        }

        pe::Surface *native = rhi->GetSurface();
        if (!native || !native->IsPresentable())
            return;

        rhi->WaitDeviceIdle();
        if (surface->device)
            surface->device->ReclaimCompletedDeferredResources();

        pe::Swapchain *old = rhi->GetSwapchain();
        pe::Swapchain::Destroy(old);
        delete surface->acquireSemaphore;
        surface->acquireSemaphore = isVulkan ? new pe::Semaphore(false, "wgpu_acquire") : nullptr;

        native->SetActualExtent({0, 0, config->width, config->height});
        native->SetPresentMode(WGPUPresentModeToPe(config->presentMode));
        rhi->CreateSwapchain(native);
        RefreshNativeSurface(surface);
        surface->needsSwapchainRebuild = !surface->swapchain;
    }
} // namespace

extern "C"
{

    void wgpuSurfaceAddRef(WGPUSurface surface)
    {
        if (surface)
            surface->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuSurfaceRelease(WGPUSurface surface)
    {
        if (!surface)
            return;

        if (surface->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            if (surface->ownsSwapchain && surface->swapchain && surface->rhi)
                surface->rhi->WaitDeviceIdle();

            ExpireCurrentTexture(surface);

            if (!surface->ownsSwapchain && surface->needsSwapchainRebuild)
            {
                RefreshNativeSurface(surface);
                if (surface->needsSwapchainRebuild)
                    RebuildSwapchain(surface, &surface->configuration);
            }

            if (surface->device)
                surface->device->ReclaimCompletedDeferredResources();

            if (surface->ownsSwapchain && surface->swapchain)
                pe::Swapchain::Destroy(surface->swapchain);

            delete surface->acquireSemaphore;

            if (surface->ownsNativeSurface)
            {
                pe::Surface::Destroy(surface->surface);
                if (surface->foreignWindow)
                {
                    SDL_DestroyWindow(surface->foreignWindow);
                    surface->foreignWindow = nullptr;
                }
            }

            if (surface->device)
                pwgpu::ReleaseDevice(surface->device);

            delete surface;
        }
    }

    void wgpuSurfaceConfigure(WGPUSurface surface, WGPUSurfaceConfiguration const *config)
    {
        if (!surface || !config)
            return;

        if (!config->device)
        {
            PE_WARN("[WebGPU] wgpuSurfaceConfigure: device is required");
            return;
        }

        if (config->format == WGPUTextureFormat_Undefined)
        {
            PE_WARN("[WebGPU] wgpuSurfaceConfigure: format must not be Undefined");
            return;
        }

        if (config->usage == WGPUTextureUsage_None)
        {
            PE_WARN("[WebGPU] wgpuSurfaceConfigure: usage must not be None");
            return;
        }

        if (config->width == 0 || config->height == 0)
        {
            PE_WARN("[WebGPU] wgpuSurfaceConfigure: width and height must be > 0");
            return;
        }

        RefreshNativeSurface(surface);
        if (surface->surface)
        {
            WGPUTextureFormat nativeFmt = pwgpu::FromVkFormat(static_cast<VkFormat>(pe::ToVkFormat(surface->surface->GetFormat())));
            if (nativeFmt != WGPUTextureFormat_Undefined && config->format != nativeFmt)
            {
                PE_WARN("[WebGPU] wgpuSurfaceConfigure: requested format does not match native surface format");
                return;
            }
        }

        ExpireCurrentTexture(surface);

        if (surface->device != config->device)
        {
            ReclaimAndReleaseDevice(surface);
            surface->device = config->device;
            pwgpu::RetainDevice(config->device);
        }

        if (surface->surface && surface->rhi)
        {
            const WGPUSurfaceConfiguration &prev = surface->configuration;
            const bool resized = prev.width != config->width || prev.height != config->height;
            const bool rebuild = surface->needsSwapchainRebuild || !surface->swapchain || resized;
            if (rebuild || prev.presentMode != config->presentMode)
                RebuildSwapchain(surface, config);
        }

        const bool isVulkan = surface->rhi && surface->rhi->GetApi() == PE_GRAPHICS_API_VULKAN;
        if (isVulkan && surface->swapchain && !surface->acquireSemaphore)
            surface->acquireSemaphore = new pe::Semaphore(false, "wgpu_acquire");

        surface->configuration = *config;
        surface->configured = true;
    }

    void wgpuSurfaceUnconfigure(WGPUSurface surface)
    {
        if (!surface)
            return;

        ExpireCurrentTexture(surface);
        ReclaimAndReleaseDevice(surface);
        surface->configured = false;
    }

    WGPUStatus wgpuSurfaceGetCapabilities(WGPUSurface surface, WGPUAdapter adapter,
                                          WGPUSurfaceCapabilities *capabilities)
    {
        if (!capabilities || capabilities->nextInChain != nullptr)
            return WGPUStatus_Error;
        if (!surface || !adapter)
            return WGPUStatus_Error;

        RefreshNativeSurface(surface);

        std::vector<WGPUPresentMode> presentModes;

        if (surface->surface)
        {
            auto peModes = surface->surface->GetSupportedPresentModes();
            for (auto &m : peModes)
            {
                WGPUPresentMode wm = PePresentModeToWGPU(m);
                bool dup = false;
                for (auto &existing : presentModes)
                {
                    if (existing == wm)
                    {
                        dup = true;
                        break;
                    }
                }
                if (!dup)
                    presentModes.push_back(wm);
            }
        }

        if (presentModes.empty())
            presentModes.push_back(WGPUPresentMode_Fifo);

        std::vector<WGPUTextureFormat> formats;

        if (surface->surface)
        {
            WGPUTextureFormat surfFmt = pwgpu::FromVkFormat(static_cast<VkFormat>(pe::ToVkFormat(surface->surface->GetFormat())));
            if (surfFmt != WGPUTextureFormat_Undefined)
                formats.push_back(surfFmt);
        }

        if (formats.empty())
        {
            formats.push_back(WGPUTextureFormat_BGRA8Unorm);
            formats.push_back(WGPUTextureFormat_RGBA8Unorm);
        }

        auto *fmtArr = new WGPUTextureFormat[formats.size()];
        std::memcpy(fmtArr, formats.data(), formats.size() * sizeof(WGPUTextureFormat));

        auto *pmArr = new WGPUPresentMode[presentModes.size()];
        std::memcpy(pmArr, presentModes.data(), presentModes.size() * sizeof(WGPUPresentMode));

        auto *amArr = new WGPUCompositeAlphaMode[1];
        amArr[0] = WGPUCompositeAlphaMode_Opaque;

        capabilities->usages =
            WGPUTextureUsage_RenderAttachment |
            WGPUTextureUsage_CopySrc |
            WGPUTextureUsage_CopyDst;
        capabilities->formatCount = formats.size();
        capabilities->formats = fmtArr;
        capabilities->presentModeCount = presentModes.size();
        capabilities->presentModes = pmArr;
        capabilities->alphaModeCount = 1;
        capabilities->alphaModes = amArr;

        return WGPUStatus_Success;
    }

    void wgpuSurfaceGetCurrentTexture(WGPUSurface surface, WGPUSurfaceTexture *surfaceTexture)
    {
        if (!surfaceTexture)
            return;

        surfaceTexture->texture = nullptr;

        if (!surface || !surface->configured)
        {
            surfaceTexture->texture = nullptr;
            surfaceTexture->status = WGPUSurfaceGetCurrentTextureStatus_Error;
            return;
        }

        RefreshNativeSurface(surface);
        const bool isVulkan = surface->rhi && surface->rhi->GetApi() == PE_GRAPHICS_API_VULKAN;
        if (isVulkan && surface->swapchain && !surface->acquireSemaphore)
            surface->acquireSemaphore = new pe::Semaphore(false, "wgpu_acquire");
        if (!surface->swapchain || (isVulkan && !surface->acquireSemaphore))
        {
            surfaceTexture->texture = nullptr;
            surfaceTexture->status = WGPUSurfaceGetCurrentTextureStatus_Error;
            return;
        }

        if (surface->currentTexture)
        {
            surface->currentTexture->refCount.fetch_add(1, std::memory_order_relaxed);
            surfaceTexture->texture = surface->currentTexture;
            surfaceTexture->status = WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal;
            return;
        }

        if (surface->needsSwapchainRebuild)
        {
            surfaceTexture->status = WGPUSurfaceGetCurrentTextureStatus_Outdated;
            return;
        }

        uint32_t imageIndex = 0;
        try
        {
            if (!surface->swapchain->WaitForNextFrame())
            {
                surfaceTexture->status = WGPUSurfaceGetCurrentTextureStatus_Timeout;
                return;
            }
            imageIndex = surface->swapchain->AquireNextImage(isVulkan ? surface->acquireSemaphore : nullptr);
            // Expiring the WebGPU texture cannot return an acquired Vulkan image.
            surface->needsSwapchainRebuild = isVulkan;
        }
        catch (const pe::PresentWaitTimeoutError &)
        {
            surfaceTexture->status = WGPUSurfaceGetCurrentTextureStatus_Timeout;
            return;
        }
        catch (const pe::SwapchainOutOfDateError &)
        {
            surface->needsSwapchainRebuild = true;
            surfaceTexture->status = WGPUSurfaceGetCurrentTextureStatus_Outdated;
            return;
        }
        pe::Image *swapImage = surface->swapchain->GetImage(imageIndex);
        if (!swapImage)
        {
            surfaceTexture->texture = nullptr;
            surfaceTexture->status = WGPUSurfaceGetCurrentTextureStatus_Error;
            return;
        }

        if (surface->device && surface->device->peQueue)
        {
            pe::CommandBuffer *syncCmd = surface->device->peQueue->AcquireCommandBuffer();
            syncCmd->Begin();

            pe::ImageBarrierInfo barrier{};
            barrier.image = swapImage;
            barrier.layout = PE_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            barrier.stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT;
            barrier.accessMask = PE_ACCESS_COLOR_ATTACHMENT_WRITE;
            barrier.baseMipLevel = 0;
            barrier.mipLevels = 1;
            barrier.baseArrayLayer = 0;
            barrier.arrayLayers = 1;
            syncCmd->ImageBarrier(barrier);

            syncCmd->End();

            pe::Semaphore *waitSemaphore = nullptr;
            if (isVulkan && surface->acquireSemaphore)
            {
                surface->acquireSemaphore->SetStageFlags(PE_STAGE_COLOR_ATTACHMENT_OUTPUT);
                waitSemaphore = surface->acquireSemaphore;
            }

            surface->device->peQueue->Submit(1, &syncCmd, waitSemaphore, nullptr);
            syncCmd->Wait();
            syncCmd->Return();
        }

        uint32_t texWidth = surface->swapchain->GetWidth();
        uint32_t texHeight = surface->swapchain->GetHeight();
        if ((texWidth == 0 || texHeight == 0) && surface->surface)
        {
            pe::Rect2Du extent = surface->surface->GetActualExtent();
            if (texWidth == 0)
                texWidth = extent.width;
            if (texHeight == 0)
                texHeight = extent.height;
        }

        auto *tex = new WGPUTextureImpl();
        tex->isSwapchain = true;
        tex->image = swapImage;
        tex->device = surface->device;
        if (tex->device)
            pwgpu::RetainDevice(tex->device);
        tex->format = surface->configuration.format;
        tex->usage = static_cast<WGPUTextureUsage>(surface->configuration.usage);
        tex->dimension = WGPUTextureDimension_2D;
        tex->size = {texWidth, texHeight, 1};
        tex->mipLevelCount = 1;
        tex->sampleCount = 1;

        surface->currentImageIndex = imageIndex;

        tex->refCount.fetch_add(1, std::memory_order_relaxed);
        surface->currentTexture = tex;

        surfaceTexture->texture = tex;
        surfaceTexture->status = WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal;
    }

    WGPUStatus wgpuSurfacePresent(WGPUSurface surface)
    {
        if (!surface)
            return WGPUStatus_Error;

        if (!surface->configured)
        {
            PE_WARN("[WebGPU] wgpuSurfacePresent: surface is not configured");
            return WGPUStatus_Error;
        }

        RefreshNativeSurface(surface);
        if (!surface->currentTexture || surface->currentImageIndex == UINT32_MAX)
        {
            PE_WARN("[WebGPU] wgpuSurfacePresent: no current texture (call getCurrentTexture first)");
            return WGPUStatus_Error;
        }

        if (surface->device && surface->device->peQueue && surface->swapchain)
        {
            pe::Image *swapImage =
                surface->swapchain->GetImage(surface->currentImageIndex);
            if (swapImage)
            {
                pe::CommandBuffer *cmd = surface->device->peQueue->AcquireCommandBuffer();
                cmd->Begin();

                pe::ImageBarrierInfo barrier{};
                barrier.image = swapImage;
                barrier.layout = PE_IMAGE_LAYOUT_PRESENT_SRC;
                barrier.stageFlags = PE_STAGE_BOTTOM_OF_PIPE;
                barrier.accessMask = PE_ACCESS_NONE;
                barrier.baseMipLevel = 0;
                barrier.mipLevels = 1;
                barrier.baseArrayLayer = 0;
                barrier.arrayLayers = 1;
                cmd->ImageBarrier(barrier);

                cmd->End();
                surface->device->peQueue->Submit(1, &cmd, nullptr, nullptr);
                cmd->Wait();
                cmd->Return();
            }

            try
            {
                surface->device->peQueue->Present(
                    surface->swapchain, surface->currentImageIndex, nullptr);
                surface->needsSwapchainRebuild = false;
            }
            catch (const pe::SwapchainOutOfDateError &)
            {
                surface->needsSwapchainRebuild = true;
                ExpireCurrentTexture(surface);
                return WGPUStatus_Error;
            }
        }

        ExpireCurrentTexture(surface);

        return WGPUStatus_Success;
    }

    void wgpuSurfaceSetLabel(WGPUSurface surface, WGPUStringView label)
    {
        if (surface)
            surface->label = pwgpu::ToString(label);
    }

} // extern "C"
