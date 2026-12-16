#include "ExternalTexture.h"
#include "Device.h"
#include "Texture.h"
#include "Utils.h"

namespace
{
    bool IsBindableExternalTextureFormat(WGPUTextureFormat format)
    {
        return format == WGPUTextureFormat_RGBA8Unorm ||
               format == WGPUTextureFormat_BGRA8Unorm ||
               format == WGPUTextureFormat_RGBA16Float;
    }
} // namespace

extern "C"
{

    void wgpuExternalTextureAddRef(WGPUExternalTexture et)
    {
        if (et)
            et->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuExternalTextureRelease(WGPUExternalTexture et)
    {
        if (!et)
            return;

        if (et->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            if (et->view)
                wgpuTextureViewRelease(et->view);

            WGPUDeviceImpl *dev = et->device;
            delete et;
            if (dev)
                pwgpu::ReleaseDevice(dev);
        }
    }

    void wgpuExternalTextureSetLabel(WGPUExternalTexture et, WGPUStringView label)
    {
        if (et)
            et->label = pwgpu::ToString(label);
    }

    PWGPU_API WGPUExternalTexture wgpuPhasmaDeviceImportExternalTexture(
        WGPUDevice device,
        WGPUTextureView view,
        WGPUStringView label)
    {
        auto *et = new WGPUExternalTextureImpl();
        et->label = pwgpu::ToString(label);

        if (!device)
        {
            et->invalid = true;
            return et;
        }

        pwgpu::RetainDevice(device);
        et->device = device;

        auto fail = [&](const char *msg) -> WGPUExternalTexture
        {
            if (msg)
            {
                std::string what = std::string("PhasmaWebGPU: importExternalTexture: ") + msg;
                device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(what));
            }
            et->invalid = true;
            return et;
        };

        if (device->destroyed)
            return fail("device is destroyed");

        if (!view)
            return fail("textureView is null");

        if (!view->texture)
            return fail("textureView has no backing texture");

        if (view->texture->invalid)
            return fail("textureView backing texture is invalid");

        if (view->texture->device != device)
            return fail("textureView device mismatch");

        if (view->texture->destroyed)
            return fail("textureView backing texture is destroyed");

        if ((view->usage & WGPUTextureUsage_TextureBinding) == 0)
            return fail("textureView missing TEXTURE_BINDING usage");

        if (!pwgpu::TextureBindingImageView(view))
            return fail("textureView is invalid or missing native TEXTURE_BINDING view");

        if (view->dimension != WGPUTextureViewDimension_2D)
            return fail("textureView dimension must be 2d");

        if (view->mipLevelCount != 1)
            return fail("textureView must have mipLevelCount = 1");

        if (view->texture->sampleCount != 1)
            return fail("textureView texture sampleCount must be 1");

        if (!IsBindableExternalTextureFormat(view->format))
            return fail("textureView format must be rgba8unorm, bgra8unorm, or rgba16float");

        wgpuTextureViewAddRef(view);
        et->view = view;
        return et;
    }

    PWGPU_API void wgpuPhasmaExternalTextureExpire(WGPUExternalTexture externalTexture)
    {
        if (externalTexture)
            externalTexture->expired = true;
    }

    PWGPU_API void wgpuPhasmaExternalTextureRefresh(WGPUExternalTexture externalTexture)
    {
        if (externalTexture && !externalTexture->invalid)
            externalTexture->expired = false;
    }

} // extern "C"
