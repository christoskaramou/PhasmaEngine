#pragma once

#include <vector>
#include <webgpu/webgpu.h>
#include "API/RHITypes.h"

namespace pe
{
    class Buffer;
    class CommandBuffer;
    class QueryPool;
} // namespace pe

struct WGPUBufferImpl;
struct WGPUDeviceImpl;
struct WGPUQuerySetImpl;

namespace pwgpu
{
    struct QueryBackendResult
    {
        pe::QueryPool *backendQueryPool = nullptr;
        WGPUErrorType errorType = WGPUErrorType_Internal;
        std::string message;

        bool Succeeded() const { return backendQueryPool != nullptr; }
    };

    QueryBackendResult CreateWebGPUQuerySetBackend(WGPUDeviceImpl *device,
                                                   WGPUQueryType type,
                                                   uint32_t count);
    bool ResetWebGPUQuerySet(pe::CommandBuffer *cmd,
                             WGPUQuerySetImpl *querySet,
                             uint32_t firstQuery,
                             uint32_t queryCount);
    bool BeginWebGPUOcclusionQuery(pe::CommandBuffer *cmd,
                                   WGPUQuerySetImpl *querySet,
                                   uint32_t queryIndex);
    bool EndWebGPUOcclusionQuery(pe::CommandBuffer *cmd,
                                 WGPUQuerySetImpl *querySet,
                                 uint32_t queryIndex);
    bool WriteWebGPUTimestamp(pe::CommandBuffer *cmd,
                              WGPUQuerySetImpl *querySet,
                              uint32_t queryIndex);
    void MarkWebGPUQueryRangeReset(WGPUQuerySetImpl *querySet,
                                   uint32_t firstQuery,
                                   uint32_t queryCount,
                                   std::vector<pe::QueryPool *> *outRetiredPools = nullptr);
    void AppendWebGPUQueryContinuations(WGPUQuerySetImpl *querySet,
                                        uint32_t queryIndex,
                                        std::vector<pe::QueryPool *> &pools);
    void MarkWebGPUQueryWritten(WGPUQuerySetImpl *querySet,
                                uint32_t queryIndex);
    bool ResolveWebGPUQuerySet(pe::CommandBuffer *cmd,
                               WGPUQuerySetImpl *querySet,
                               uint32_t firstQuery,
                               uint32_t queryCount,
                               WGPUBufferImpl *dst,
                               uint64_t dstOffset,
                               std::vector<pe::Buffer *> *outScratchBuffers = nullptr,
                               std::vector<PeBackendHandle> *outDescriptorPools = nullptr,
                               bool *outErrorReported = nullptr);
} // namespace pwgpu
