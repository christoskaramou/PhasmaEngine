#include <string_view>
#include <webgpu/webgpu.h>
#include "Utils.h"

namespace
{

    struct ProcEntry
    {
        const char *name;
        WGPUProc proc;
    };

    // Sorted alphabetically — verified at compile time below (binary search).
#define PWGPU_PROC_LIST(X)                              \
    X(wgpuAdapterAddRef)                                \
    X(wgpuAdapterGetFeatures)                           \
    X(wgpuAdapterGetInfo)                               \
    X(wgpuAdapterGetLimits)                             \
    X(wgpuAdapterHasFeature)                            \
    X(wgpuAdapterInfoFreeMembers)                       \
    X(wgpuAdapterRelease)                               \
    X(wgpuAdapterRequestDevice)                         \
    X(wgpuBindGroupAddRef)                              \
    X(wgpuBindGroupLayoutAddRef)                        \
    X(wgpuBindGroupLayoutRelease)                       \
    X(wgpuBindGroupLayoutSetLabel)                      \
    X(wgpuBindGroupRelease)                             \
    X(wgpuBindGroupSetLabel)                            \
    X(wgpuBufferAddRef)                                 \
    X(wgpuBufferDestroy)                                \
    X(wgpuBufferGetConstMappedRange)                    \
    X(wgpuBufferGetMapState)                            \
    X(wgpuBufferGetMappedRange)                         \
    X(wgpuBufferGetSize)                                \
    X(wgpuBufferGetUsage)                               \
    X(wgpuBufferMapAsync)                               \
    X(wgpuBufferReadMappedRange)                        \
    X(wgpuBufferRelease)                                \
    X(wgpuBufferSetLabel)                               \
    X(wgpuBufferUnmap)                                  \
    X(wgpuBufferWriteMappedRange)                       \
    X(wgpuCommandBufferAddRef)                          \
    X(wgpuCommandBufferRelease)                         \
    X(wgpuCommandBufferSetLabel)                        \
    X(wgpuCommandEncoderAddRef)                         \
    X(wgpuCommandEncoderBeginComputePass)               \
    X(wgpuCommandEncoderBeginRenderPass)                \
    X(wgpuCommandEncoderClearBuffer)                    \
    X(wgpuCommandEncoderCopyBufferToBuffer)             \
    X(wgpuCommandEncoderCopyBufferToTexture)            \
    X(wgpuCommandEncoderCopyTextureToBuffer)            \
    X(wgpuCommandEncoderCopyTextureToTexture)           \
    X(wgpuCommandEncoderFinish)                         \
    X(wgpuCommandEncoderInsertDebugMarker)              \
    X(wgpuCommandEncoderPopDebugGroup)                  \
    X(wgpuCommandEncoderPushDebugGroup)                 \
    X(wgpuCommandEncoderRelease)                        \
    X(wgpuCommandEncoderResolveQuerySet)                \
    X(wgpuCommandEncoderSetLabel)                       \
    X(wgpuCommandEncoderWriteTimestamp)                 \
    X(wgpuComputePassEncoderAddRef)                     \
    X(wgpuComputePassEncoderDispatchWorkgroups)         \
    X(wgpuComputePassEncoderDispatchWorkgroupsIndirect) \
    X(wgpuComputePassEncoderEnd)                        \
    X(wgpuComputePassEncoderInsertDebugMarker)          \
    X(wgpuComputePassEncoderPopDebugGroup)              \
    X(wgpuComputePassEncoderPushDebugGroup)             \
    X(wgpuComputePassEncoderRelease)                    \
    X(wgpuComputePassEncoderSetBindGroup)               \
    X(wgpuComputePassEncoderSetImmediates)              \
    X(wgpuComputePassEncoderSetLabel)                   \
    X(wgpuComputePassEncoderSetPipeline)                \
    X(wgpuComputePipelineAddRef)                        \
    X(wgpuComputePipelineGetBindGroupLayout)            \
    X(wgpuComputePipelineRelease)                       \
    X(wgpuComputePipelineSetLabel)                      \
    X(wgpuCreateInstance)                               \
    X(wgpuDeviceAddRef)                                 \
    X(wgpuDeviceCreateBindGroup)                        \
    X(wgpuDeviceCreateBindGroupLayout)                  \
    X(wgpuDeviceCreateBuffer)                           \
    X(wgpuDeviceCreateCommandEncoder)                   \
    X(wgpuDeviceCreateComputePipeline)                  \
    X(wgpuDeviceCreateComputePipelineAsync)             \
    X(wgpuDeviceCreatePipelineLayout)                   \
    X(wgpuDeviceCreateQuerySet)                         \
    X(wgpuDeviceCreateRenderBundleEncoder)              \
    X(wgpuDeviceCreateRenderPipeline)                   \
    X(wgpuDeviceCreateRenderPipelineAsync)              \
    X(wgpuDeviceCreateSampler)                          \
    X(wgpuDeviceCreateShaderModule)                     \
    X(wgpuDeviceCreateTexture)                          \
    X(wgpuDeviceDestroy)                                \
    X(wgpuDeviceGetAdapterInfo)                         \
    X(wgpuDeviceGetFeatures)                            \
    X(wgpuDeviceGetLimits)                              \
    X(wgpuDeviceGetLostFuture)                          \
    X(wgpuDeviceGetQueue)                               \
    X(wgpuDeviceHasFeature)                             \
    X(wgpuDevicePopErrorScope)                          \
    X(wgpuDevicePushErrorScope)                         \
    X(wgpuDeviceRelease)                                \
    X(wgpuDeviceSetLabel)                               \
    X(wgpuExternalTextureAddRef)                        \
    X(wgpuExternalTextureRelease)                       \
    X(wgpuExternalTextureSetLabel)                      \
    X(wgpuGetInstanceFeatures)                          \
    X(wgpuGetInstanceLimits)                            \
    X(wgpuGetProcAddress)                               \
    X(wgpuHasInstanceFeature)                           \
    X(wgpuInstanceAddRef)                               \
    X(wgpuInstanceCreateSurface)                        \
    X(wgpuInstanceGetWGSLLanguageFeatures)              \
    X(wgpuInstanceHasWGSLLanguageFeature)               \
    X(wgpuInstanceProcessEvents)                        \
    X(wgpuInstanceRelease)                              \
    X(wgpuInstanceRequestAdapter)                       \
    X(wgpuInstanceWaitAny)                              \
    X(wgpuPipelineLayoutAddRef)                         \
    X(wgpuPipelineLayoutRelease)                        \
    X(wgpuPipelineLayoutSetLabel)                       \
    X(wgpuQuerySetAddRef)                               \
    X(wgpuQuerySetDestroy)                              \
    X(wgpuQuerySetGetCount)                             \
    X(wgpuQuerySetGetType)                              \
    X(wgpuQuerySetRelease)                              \
    X(wgpuQuerySetSetLabel)                             \
    X(wgpuQueueAddRef)                                  \
    X(wgpuQueueOnSubmittedWorkDone)                     \
    X(wgpuQueueRelease)                                 \
    X(wgpuQueueSetLabel)                                \
    X(wgpuQueueSubmit)                                  \
    X(wgpuQueueWriteBuffer)                             \
    X(wgpuQueueWriteTexture)                            \
    X(wgpuRenderBundleAddRef)                           \
    X(wgpuRenderBundleEncoderAddRef)                    \
    X(wgpuRenderBundleEncoderDraw)                      \
    X(wgpuRenderBundleEncoderDrawIndexed)               \
    X(wgpuRenderBundleEncoderDrawIndexedIndirect)       \
    X(wgpuRenderBundleEncoderDrawIndirect)              \
    X(wgpuRenderBundleEncoderFinish)                    \
    X(wgpuRenderBundleEncoderInsertDebugMarker)         \
    X(wgpuRenderBundleEncoderPopDebugGroup)             \
    X(wgpuRenderBundleEncoderPushDebugGroup)            \
    X(wgpuRenderBundleEncoderRelease)                   \
    X(wgpuRenderBundleEncoderSetBindGroup)              \
    X(wgpuRenderBundleEncoderSetImmediates)             \
    X(wgpuRenderBundleEncoderSetIndexBuffer)            \
    X(wgpuRenderBundleEncoderSetLabel)                  \
    X(wgpuRenderBundleEncoderSetPipeline)               \
    X(wgpuRenderBundleEncoderSetVertexBuffer)           \
    X(wgpuRenderBundleRelease)                          \
    X(wgpuRenderBundleSetLabel)                         \
    X(wgpuRenderPassEncoderAddRef)                      \
    X(wgpuRenderPassEncoderBeginOcclusionQuery)         \
    X(wgpuRenderPassEncoderDraw)                        \
    X(wgpuRenderPassEncoderDrawIndexed)                 \
    X(wgpuRenderPassEncoderDrawIndexedIndirect)         \
    X(wgpuRenderPassEncoderDrawIndirect)                \
    X(wgpuRenderPassEncoderEnd)                         \
    X(wgpuRenderPassEncoderEndOcclusionQuery)           \
    X(wgpuRenderPassEncoderExecuteBundles)              \
    X(wgpuRenderPassEncoderInsertDebugMarker)           \
    X(wgpuRenderPassEncoderPopDebugGroup)               \
    X(wgpuRenderPassEncoderPushDebugGroup)              \
    X(wgpuRenderPassEncoderRelease)                     \
    X(wgpuRenderPassEncoderSetBindGroup)                \
    X(wgpuRenderPassEncoderSetBlendConstant)            \
    X(wgpuRenderPassEncoderSetImmediates)               \
    X(wgpuRenderPassEncoderSetIndexBuffer)              \
    X(wgpuRenderPassEncoderSetLabel)                    \
    X(wgpuRenderPassEncoderSetPipeline)                 \
    X(wgpuRenderPassEncoderSetScissorRect)              \
    X(wgpuRenderPassEncoderSetStencilReference)         \
    X(wgpuRenderPassEncoderSetVertexBuffer)             \
    X(wgpuRenderPassEncoderSetViewport)                 \
    X(wgpuRenderPipelineAddRef)                         \
    X(wgpuRenderPipelineGetBindGroupLayout)             \
    X(wgpuRenderPipelineRelease)                        \
    X(wgpuRenderPipelineSetLabel)                       \
    X(wgpuSamplerAddRef)                                \
    X(wgpuSamplerRelease)                               \
    X(wgpuSamplerSetLabel)                              \
    X(wgpuShaderModuleAddRef)                           \
    X(wgpuShaderModuleGetCompilationInfo)               \
    X(wgpuShaderModuleRelease)                          \
    X(wgpuShaderModuleSetLabel)                         \
    X(wgpuSupportedFeaturesFreeMembers)                 \
    X(wgpuSupportedInstanceFeaturesFreeMembers)         \
    X(wgpuSupportedWGSLLanguageFeaturesFreeMembers)     \
    X(wgpuSurfaceAddRef)                                \
    X(wgpuSurfaceCapabilitiesFreeMembers)               \
    X(wgpuSurfaceConfigure)                             \
    X(wgpuSurfaceGetCapabilities)                       \
    X(wgpuSurfaceGetCurrentTexture)                     \
    X(wgpuSurfacePresent)                               \
    X(wgpuSurfaceRelease)                               \
    X(wgpuSurfaceSetLabel)                              \
    X(wgpuSurfaceUnconfigure)                           \
    X(wgpuTextureAddRef)                                \
    X(wgpuTextureCreateView)                            \
    X(wgpuTextureDestroy)                               \
    X(wgpuTextureGetDepthOrArrayLayers)                 \
    X(wgpuTextureGetDimension)                          \
    X(wgpuTextureGetFormat)                             \
    X(wgpuTextureGetHeight)                             \
    X(wgpuTextureGetMipLevelCount)                      \
    X(wgpuTextureGetSampleCount)                        \
    X(wgpuTextureGetTextureBindingViewDimension)        \
    X(wgpuTextureGetUsage)                              \
    X(wgpuTextureGetWidth)                              \
    X(wgpuTextureRelease)                               \
    X(wgpuTextureSetLabel)                              \
    X(wgpuTextureViewAddRef)                            \
    X(wgpuTextureViewRelease)                           \
    X(wgpuTextureViewSetLabel)

    static constexpr const char *s_procNames[] = {
#define PWGPU_PROC_NAME(fn) #fn,
        PWGPU_PROC_LIST(PWGPU_PROC_NAME)
#undef PWGPU_PROC_NAME
    };

    constexpr bool AreProcsStrictlySorted()
    {
        for (size_t i = 1; i < sizeof(s_procNames) / sizeof(s_procNames[0]); ++i)
        {
            if (!(std::string_view(s_procNames[i - 1]) < std::string_view(s_procNames[i])))
                return false;
        }
        return true;
    }

    static_assert(AreProcsStrictlySorted(), "s_procs must be strictly sorted alphabetically");

    static const ProcEntry s_procs[] = {
#define PWGPU_PROC_ENTRY(fn) {#fn, reinterpret_cast<WGPUProc>(fn)},
        PWGPU_PROC_LIST(PWGPU_PROC_ENTRY)
#undef PWGPU_PROC_ENTRY
    };

#undef PWGPU_PROC_LIST

    static constexpr size_t s_procCount = sizeof(s_procs) / sizeof(s_procs[0]);

} // anonymous namespace

extern "C"
{

    WGPUProc wgpuGetProcAddress(WGPUStringView procName)
    {
        if (!procName.data)
            return nullptr;

        std::string name = pwgpu::ToString(procName);

        size_t lo = 0, hi = s_procCount;
        while (lo < hi)
        {
            size_t mid = lo + (hi - lo) / 2;
            int cmp = name.compare(s_procs[mid].name);
            if (cmp == 0)
                return s_procs[mid].proc;
            if (cmp < 0)
                hi = mid;
            else
                lo = mid + 1;
        }
        return nullptr;
    }

} // extern "C"
