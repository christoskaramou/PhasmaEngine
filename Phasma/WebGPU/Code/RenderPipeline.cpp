#include "RenderPipeline.h"
#include "PipelineCreation.h"
#include "PipelineLayout.h"
#include "BindGroup.h"
#include "Device.h"
#include "Utils.h"

extern "C"
{

    void wgpuRenderPipelineAddRef(WGPURenderPipeline rp)
    {
        if (rp)
            rp->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuRenderPipelineRelease(WGPURenderPipeline rp)
    {
        if (!rp)
            return;
        if (rp->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            if (rp->device && rp->device->rhi && rp->backendPipeline != 0)
            {
                WGPUDeviceImpl *dev = rp->device;
                const PeBackendHandle backend = rp->backendPipeline;
                dev->DeferDestroy([dev, backend]()
                                  { pwgpu::DestroyWebGPUPipelineBackend(dev, backend); });
            }
            if (rp->layout)
                wgpuPipelineLayoutRelease(rp->layout);
            WGPUDeviceImpl *dev = rp->device;
            delete rp;
            if (dev)
                pwgpu::ReleaseDevice(dev);
        }
    }

    WGPUBindGroupLayout wgpuRenderPipelineGetBindGroupLayout(WGPURenderPipeline rp, uint32_t groupIndex)
    {
        if (!rp)
            return nullptr;

        WGPUDeviceImpl *device = rp->device;

        auto makeBgl = [&](bool invalid) -> WGPUBindGroupLayout
        {
            auto *bgl = new WGPUBindGroupLayoutImpl();
            bgl->device = device;
            bgl->invalid = invalid;
            pwgpu::RetainDevice(device);
            return bgl;
        };

        if (rp->invalid || !rp->layout)
        {
            if (device)
            {
                device->reportError(WGPUErrorType_Validation,
                                    pwgpu::ToStringView("getBindGroupLayout: pipeline is invalid"));
            }
            return makeBgl(true);
        }

        if (device && groupIndex >= device->limits.maxBindGroups)
        {
            device->reportError(WGPUErrorType_Validation,
                                pwgpu::ToStringView("getBindGroupLayout: index out of bounds"));
            return makeBgl(true);
        }

        if (groupIndex >= rp->layout->bindGroupLayouts.size() || !rp->layout->bindGroupLayouts[groupIndex])
            return makeBgl(false);

        WGPUBindGroupLayout bgl = rp->layout->bindGroupLayouts[groupIndex];
        wgpuBindGroupLayoutAddRef(bgl);
        return bgl;
    }

    void wgpuRenderPipelineSetLabel(WGPURenderPipeline rp, WGPUStringView label)
    {
        if (rp)
            rp->label = pwgpu::ToString(label);
    }

} // extern "C"
