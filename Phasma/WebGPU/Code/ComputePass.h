#pragma once

#include <webgpu/webgpu.h>
#include "API/Command.h"
#include "PipelineBinding.h"
#include "UsageTracker.h"

struct WGPUCommandEncoderImpl;
struct WGPUDeviceImpl;
struct WGPUComputePipelineImpl;
struct WGPUQuerySetImpl;
struct WGPUBindGroupImpl;

struct WGPUComputePassEncoderImpl
{
    std::atomic<uint32_t> refCount{1};
    std::string label;
    pe::CommandBuffer *cmd = nullptr;
    WGPUCommandEncoderImpl *parent = nullptr;
    WGPUDeviceImpl *device = nullptr;
    bool ended = false;
    bool invalid = false;
    bool wasOpened = true;
    std::string deferredErrorMessage;
    WGPUErrorType deferredErrorType = WGPUErrorType_Validation;
    bool deferredResourceError = false; // §3.3 destroyed resource — fires at submit

    WGPUComputePipelineImpl *pipeline = nullptr;
    uint32_t debugGroupDepth = 0;

    WGPUQuerySetImpl *timestampQuerySet = nullptr;
    uint32_t beginTimestampIndex = UINT32_MAX;
    uint32_t endTimestampIndex = UINT32_MAX;

    std::vector<WGPUComputePipelineImpl *> retainedPipelines;
    std::vector<WGPUBindGroupImpl *> retainedBindGroups;
    std::vector<WGPUBufferImpl *> usedBuffers;

    std::vector<WGPUBindGroupImpl *> currentBindGroups;
    std::vector<std::vector<uint32_t>> currentDynamicOffsets;
    pwgpu::WebGPUBindingCache bindingCache;
    pwgpu::WebGPUImmediates immediates;
    bool usageScopeValid = true;
};

namespace pwgpu
{
    // Releases the dispatchWorkgroupsIndirect validation pipeline (ReleaseDevice, after the queue is idle).
    void DestroyIndirectDispatchValidation(WGPUDeviceImpl *device);
} // namespace pwgpu
