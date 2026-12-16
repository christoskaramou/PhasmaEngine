#pragma once

#include <webgpu/webgpu.h>
#include "Export.h"
#include <atomic>
#include <string>

struct WGPUDeviceImpl;
struct WGPUTextureViewImpl;

struct WGPUExternalTextureImpl
{
    std::atomic<uint32_t> refCount{1};
    std::string label;
    WGPUDeviceImpl *device = nullptr;
    WGPUTextureViewImpl *view = nullptr;
    bool expired = false;
    bool invalid = false;
};

extern "C"
{
    PWGPU_API WGPUExternalTexture wgpuPhasmaDeviceImportExternalTexture(
        WGPUDevice device,
        WGPUTextureView view,
        WGPUStringView label);
    PWGPU_API void wgpuPhasmaExternalTextureExpire(WGPUExternalTexture externalTexture);
    PWGPU_API void wgpuPhasmaExternalTextureRefresh(WGPUExternalTexture externalTexture);
}
