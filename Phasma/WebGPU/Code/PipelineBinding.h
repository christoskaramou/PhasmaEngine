#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include <webgpu/webgpu.h>

#include "API/RHITypes.h"

namespace pe
{
    class Buffer;
    class CommandBuffer;
} // namespace pe

struct WGPUBindGroupImpl;
struct WGPUComputePipelineImpl;
struct WGPUDeviceImpl;
struct WGPUPipelineLayoutImpl;
struct WGPURenderPipelineImpl;

namespace pwgpu
{
    enum class PipelineBindingPoint
    {
        Render,
        Compute
    };

    struct ShaderMinBufferBinding
    {
        uint32_t group = 0;
        uint32_t binding = 0;
        uint64_t minSize = 0;
    };

    struct WebGPUBindGroupCacheEntry
    {
        WGPUPipelineLayoutImpl *layout = nullptr;
        WGPUBindGroupImpl *group = nullptr;
        std::vector<uint32_t> dynamicOffsets;
    };

    struct WebGPUVertexBufferCacheEntry
    {
        pe::Buffer *buffer = nullptr;
        size_t offset = 0;
        uint32_t bindingCount = 0;
    };

    struct WebGPUBindingCache
    {
        WGPURenderPipelineImpl *renderPipeline = nullptr;
        WGPUComputePipelineImpl *computePipeline = nullptr;
        bool descriptorBufferBound = false;
        bool hasDescriptorBufferModel = false;
        bool descriptorBufferModel = false;
        std::vector<WebGPUBindGroupCacheEntry> renderBindGroups;
        std::vector<WebGPUBindGroupCacheEntry> computeBindGroups;
        std::vector<WebGPUVertexBufferCacheEntry> vertexBuffers;
        pe::Buffer *indexBuffer = nullptr;
        size_t indexBufferOffset = 0;
        PeIndexType indexBufferType = PE_INDEX_TYPE_UINT32;
        std::vector<pe::Buffer *> *retainedNativeBuffers = nullptr;
        void (*suspendRenderPass)(void *userData) = nullptr;
        bool (*resumeRenderPass)(void *userData) = nullptr;
        void *renderPassUserData = nullptr;
        std::array<uint8_t, 64> lastRenderImmediates{};
        uint32_t lastRenderImmediatesSize = 0;
        bool allocationFailed = false;
        WGPUErrorType failureErrorType = WGPUErrorType_NoError;
        const char *failureErrorMessage = nullptr;
    };

    // GPUBindingCommandsMixin's [[immediate_data]] and [[immediate_slots_set]].
    struct WebGPUImmediates
    {
        // The maxImmediateSize exposed (the WebGPU default); one slotsSet bit per 4 bytes.
        static constexpr uint32_t kMaxSize = 64;

        std::array<uint8_t, kMaxSize> data{};
        uint64_t slotsSet = 0;

        // The device-timeline steps of setImmediates. Returns false when the call must invalidate the encoder.
        bool Set(uint32_t maxImmediateSize, uint32_t offset, const void *bytes, size_t size)
        {
            const uint32_t limit = maxImmediateSize < kMaxSize ? maxImmediateSize : kMaxSize;
            const bool aligned = offset % 4 == 0 && size % 4 == 0;
            if (!aligned || offset > limit || size > limit - offset)
                return false;

            if (size == 0)
                return true;

            if (!bytes)
                return false;

            std::memcpy(data.data() + offset, bytes, size);
            for (size_t slot = offset / 4; slot < (offset + size) / 4; ++slot)
                slotsSet |= 1ull << slot;

            return true;
        }

        // "Validate immediate data": every slot the pipeline's shaders read has been set.
        bool Covers(uint64_t pipelineSlots) const { return (slotsSet & pipelineSlots) == pipelineSlots; }
    };

    // Records the immediate data a layout declares, before a draw or dispatch (nothing for a layout without any).
    void PushWebGPUImmediates(pe::CommandBuffer *cmd,
                              const WGPUPipelineLayoutImpl *layout,
                              const WebGPUImmediates &immediates,
                              bool isCompute);

    void PushWebGPUImmediates(pe::CommandBuffer *cmd,
                              const WGPUPipelineLayoutImpl *layout,
                              const WebGPUImmediates &immediates,
                              bool isCompute,
                              WebGPUBindingCache *cache);

    bool BindWebGPURenderPipeline(pe::CommandBuffer *cmd,
                                  WGPURenderPipelineImpl *pipeline,
                                  WebGPUBindingCache *cache = nullptr);
    bool BindWebGPUComputePipeline(pe::CommandBuffer *cmd,
                                   WGPUComputePipelineImpl *pipeline,
                                   WebGPUBindingCache *cache = nullptr);
    bool BindWebGPUBindGroup(pe::CommandBuffer *cmd,
                             PipelineBindingPoint point,
                             WGPUPipelineLayoutImpl *layout,
                             uint32_t groupIndex,
                             WGPUBindGroupImpl *group,
                             size_t dynamicOffsetCount,
                             const uint32_t *dynamicOffsets,
                             WebGPUBindingCache *cache = nullptr);
    bool DispatchWebGPUCompute(pe::CommandBuffer *cmd, uint32_t x, uint32_t y, uint32_t z);
    bool BindWebGPUVertexBuffer(pe::CommandBuffer *cmd,
                                pe::Buffer *buffer,
                                size_t offset,
                                uint32_t firstBinding,
                                uint32_t bindingCount,
                                WebGPUBindingCache *cache = nullptr,
                                uint32_t stride = 0,
                                uint64_t size = UINT64_MAX);
    bool BindWebGPUIndexBuffer(pe::CommandBuffer *cmd,
                               pe::Buffer *buffer,
                               size_t offset,
                               PeIndexType indexType,
                               WebGPUBindingCache *cache = nullptr);
    void DrawWebGPU(pe::CommandBuffer *cmd,
                    uint32_t vertexCount,
                    uint32_t instanceCount,
                    uint32_t firstVertex,
                    uint32_t firstInstance);
    void DrawIndexedWebGPU(pe::CommandBuffer *cmd,
                           uint32_t indexCount,
                           uint32_t instanceCount,
                           uint32_t firstIndex,
                           int32_t vertexOffset,
                           uint32_t firstInstance);
    bool DrawIndirectWebGPU(WGPUDeviceImpl *device,
                            pe::CommandBuffer *cmd,
                            pe::Buffer *indirectBuffer,
                            uint64_t offset,
                            std::vector<pe::Buffer *> *retainedNativeBuffers,
                            WebGPUBindingCache *cache = nullptr);
    bool DrawIndexedIndirectWebGPU(WGPUDeviceImpl *device,
                                   pe::CommandBuffer *cmd,
                                   pe::Buffer *indirectBuffer,
                                   uint64_t offset,
                                   std::vector<pe::Buffer *> *retainedNativeBuffers,
                                   WebGPUBindingCache *cache = nullptr);
    bool RebindWebGPUCompatibleBindGroups(
        pe::CommandBuffer *cmd,
        PipelineBindingPoint point,
        WGPUPipelineLayoutImpl *layout,
        const std::vector<WGPUBindGroupImpl *> &currentBindGroups,
        const std::vector<std::vector<uint32_t>> *currentDynamicOffsets = nullptr,
        WebGPUBindingCache *cache = nullptr);
} // namespace pwgpu
