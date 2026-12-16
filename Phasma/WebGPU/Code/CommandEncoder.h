#pragma once

#include <webgpu/webgpu.h>
#include "API/Command.h"

struct WGPUDeviceImpl;

struct WGPURenderPipelineImpl;
struct WGPUComputePipelineImpl;
struct WGPUBindGroupImpl;
struct WGPUQuerySetImpl;
struct WGPUTextureViewImpl;
struct WGPURenderBundleImpl;

struct WGPUBufferImpl;
struct WGPUTextureImpl;

namespace pe
{
    class Buffer;
    class ImageView;
    class QueryPool;
} // namespace pe

struct RetainedResources
{
    std::vector<WGPURenderPipelineImpl *> renderPipelines;
    std::vector<WGPUComputePipelineImpl *> computePipelines;
    std::vector<WGPUBindGroupImpl *> bindGroups;
    std::vector<WGPUQuerySetImpl *> querySets;
    std::vector<WGPUTextureViewImpl *> textureViews;
    std::vector<WGPURenderBundleImpl *> renderBundles;
    std::vector<WGPUBufferImpl *> usedBuffers;   // buffers touched by this command encoder
    std::vector<WGPUTextureImpl *> usedTextures; // textures touched by this command encoder
    std::vector<pe::ImageView *> nativeImageViews;
    std::vector<pe::Buffer *> nativeBuffers; // layer-owned scratch the commands read (indirect dispatch arguments)

    void UseBuffer(WGPUBufferImpl *buffer)
    {
        wgpuBufferAddRef(buffer);
        usedBuffers.push_back(buffer);
    }
    void UseTexture(WGPUTextureImpl *texture)
    {
        wgpuTextureAddRef(texture);
        usedTextures.push_back(texture);
    }
    void MergeFrom(RetainedResources &other);
    void ReleaseAll();
};

struct WGPUQueryOp
{
    enum class Kind : uint8_t
    {
        Reset,
        Write,
        AppendContinuation,
    };

    Kind kind = Kind::Write;
    WGPUQuerySetImpl *querySet = nullptr;
    uint32_t firstQuery = 0; // queryIndex for Write / AppendContinuation
    uint32_t queryCount = 1; // 1 for Write / AppendContinuation
    std::vector<pe::QueryPool *> continuationPools;
};

struct WGPUCommandSegment
{
    enum class Kind : uint8_t
    {
        CommandBuffer,
        DeferredResolve,
    };

    Kind kind = Kind::CommandBuffer;
    pe::CommandBuffer *cmd = nullptr;
    std::vector<WGPUQueryOp> queryOps;

    // Populated when kind == DeferredResolve; resources are retained in RetainedResources.
    WGPUQuerySetImpl *querySet = nullptr;
    uint32_t firstQuery = 0;
    uint32_t queryCount = 0;
    WGPUBufferImpl *dst = nullptr;
    uint64_t dstOffset = 0;
};

struct WGPUCommandBufferImpl
{
    std::atomic<uint32_t> refCount{1};
    std::string label;
    WGPUDeviceImpl *device = nullptr;
    std::vector<WGPUCommandSegment> segments;
    bool submitted = false;
    bool invalid = false;
    bool deferredResourceError = false; // §3.3 destroyed resource — fires at submit

    RetainedResources retained;

    void ReturnUnsubmittedCommandBuffers();
};

struct WGPUCommandEncoderImpl
{
    std::atomic<uint32_t> refCount{1};
    std::string label;
    WGPUDeviceImpl *device = nullptr;
    pe::CommandBuffer *cmd = nullptr;
    std::vector<WGPUQueryOp> activeQueryOps;
    std::vector<WGPUCommandSegment> segments;
    bool finished = false;
    bool hasOpenPass = false;
    bool invalid = false;
    uint32_t debugGroupDepth = 0;
    std::vector<std::string> debugGroupStack;
    RetainedResources retained;
    std::string deferredErrorMessage;
    WGPUErrorType deferredErrorType = WGPUErrorType_Validation;
    bool deferredResourceError = false; // §3.3 destroyed resource — fires at submit

    void RecordQueryReset(WGPUQuerySetImpl *querySet, uint32_t firstQuery, uint32_t queryCount)
    {
        if (!querySet || queryCount == 0)
            return;

        WGPUQueryOp op{};
        op.kind = WGPUQueryOp::Kind::Reset;
        op.querySet = querySet;
        op.firstQuery = firstQuery;
        op.queryCount = queryCount;
        activeQueryOps.push_back(op);
    }

    void RecordQueryWrite(WGPUQuerySetImpl *querySet, uint32_t queryIndex)
    {
        if (!querySet)
            return;

        WGPUQueryOp op{};
        op.kind = WGPUQueryOp::Kind::Write;
        op.querySet = querySet;
        op.firstQuery = queryIndex;
        op.queryCount = 1;
        activeQueryOps.push_back(op);
    }

    void RecordQueryContinuation(WGPUQuerySetImpl *querySet, uint32_t queryIndex, pe::QueryPool *pool)
    {
        if (!querySet || !pool)
            return;

        if (!activeQueryOps.empty())
        {
            WGPUQueryOp &last = activeQueryOps.back();
            const bool sameTarget =
                last.kind == WGPUQueryOp::Kind::AppendContinuation &&
                last.querySet == querySet &&
                last.firstQuery == queryIndex;
            if (sameTarget)
            {
                last.continuationPools.push_back(pool);
                return;
            }
        }

        WGPUQueryOp op{};
        op.kind = WGPUQueryOp::Kind::AppendContinuation;
        op.querySet = querySet;
        op.firstQuery = queryIndex;
        op.queryCount = 1;
        op.continuationPools.push_back(pool);
        activeQueryOps.push_back(std::move(op));
    }
};

namespace pwgpu
{
    // §23.x: layout parameters and offset + requiredBytesInCopy vs. bufferSize,
    // overflow-safe. Shared by the encoder copies and queue.writeTexture.
    bool ValidateBufferCopyLayout(uint64_t bufferSize, uint64_t offset,
                                  uint32_t bytesPerRow, uint32_t rowsPerImage,
                                  const WGPUExtent3D &copySize,
                                  uint32_t footprint, uint32_t blockW, uint32_t blockH);
} // namespace pwgpu
