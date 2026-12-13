#include "ComputePipeline.h"
#include "PipelineCreation.h"
#include "PipelineLayout.h"
#include "BindGroup.h"
#include "Device.h"
#include "Utils.h"

extern "C"
{

    void wgpuComputePipelineAddRef(WGPUComputePipeline cp)
    {
        if (cp)
            cp->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuComputePipelineRelease(WGPUComputePipeline cp)
    {
        if (!cp)
            return;
        if (cp->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            if (cp->device && cp->device->rhi && cp->backendPipeline != 0)
            {
                WGPUDeviceImpl *dev = cp->device;
                const PeBackendHandle backend = cp->backendPipeline;
                dev->DeferDestroy([dev, backend]()
                                  { pwgpu::DestroyWebGPUPipelineBackend(dev, backend); });
            }
            if (cp->layout)
                wgpuPipelineLayoutRelease(cp->layout);
            WGPUDeviceImpl *dev = cp->device;
            delete cp;
            if (dev)
                pwgpu::ReleaseDevice(dev);
        }
    }

    WGPUBindGroupLayout wgpuComputePipelineGetBindGroupLayout(WGPUComputePipeline cp, uint32_t groupIndex)
    {
        if (!cp)
            return nullptr;

        WGPUDeviceImpl *device = cp->device;

        auto makeBgl = [&](bool invalid) -> WGPUBindGroupLayout
        {
            auto *bgl = new WGPUBindGroupLayoutImpl();
            bgl->device = device;
            bgl->invalid = invalid;
            pwgpu::RetainDevice(device);
            return bgl;
        };

        if (cp->invalid || !cp->layout)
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

        if (groupIndex >= cp->layout->bindGroupLayouts.size() || !cp->layout->bindGroupLayouts[groupIndex])
            return makeBgl(false);

        WGPUBindGroupLayout bgl = cp->layout->bindGroupLayouts[groupIndex];
        wgpuBindGroupLayoutAddRef(bgl);
        return bgl;
    }

    void wgpuComputePipelineSetLabel(WGPUComputePipeline cp, WGPUStringView label)
    {
        if (cp)
            cp->label = pwgpu::ToString(label);
    }

} // extern "C"
