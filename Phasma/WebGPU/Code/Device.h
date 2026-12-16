#pragma once

#include <webgpu/webgpu.h>
#include "ErrorScope.h"
#include "Utils.h"
#include "WGPULimits.h"
#include "API/RHITypes.h"
#include "API/Semaphore.h"
#include "API/Vulkan/VulkanHeaders.h"

namespace pe
{
    class RHI;
    class Queue;
    class Buffer;
} // namespace pe

struct WGPUDeviceImpl;
struct WGPUTextureImpl;
struct WGPUBufferImpl;

namespace pe
{
    class Semaphore;
    class CommandBuffer;
    class ImageView;
} // namespace pe

// A submitted command buffer awaiting GPU completion before it can be recycled.
struct WGPUPendingSubmit
{
    WGPUPendingSubmit() = default;
    WGPUPendingSubmit(pe::CommandBuffer *submittedCmd, uint64_t submittedSerial)
        : cmd(submittedCmd), serial(submittedSerial)
    {
    }

    pe::CommandBuffer *cmd = nullptr;
    uint64_t serial = 0; // Submission serial this cmd was submitted at.
    std::vector<pe::ImageView *> nativeImageViews;
    std::vector<pe::Buffer *> nativeBuffers;
};

struct WGPUQueueImpl
{
    std::atomic<uint32_t> refCount{1};
    std::string label;
    WGPUDeviceImpl *device = nullptr;

    pe::Queue *peQueue = nullptr;

    // Last submission serial submitted to this queue.
    // Used by Queue-timeline futures to know what serial to wait on.
    std::atomic<uint64_t> lastSubmissionSerial{0};

    // Command buffers awaiting GPU completion before recycling.
    std::mutex pendingMutex;
    std::vector<WGPUPendingSubmit> pendingSubmits;

    // Convenience: returns the timeline semaphore from peQueue (may be null).
    pe::Semaphore *GetSemaphore() const;

    // Recycle any command buffers whose GPU work has finished.
    void RecyclePendingSubmits();
};

struct WGPUInstanceImpl;

struct WGPUDescriptorBufferState
{
    struct FreeSlice
    {
        uint64_t offset = 0;
        uint64_t size = 0;
    };

    bool supported = false;
    bool enabled = false;
    bool robustBufferAccess = false;
    uint64_t descriptorBufferOffsetAlignment = 1;
    size_t samplerDescriptorSize = 0;
    size_t combinedImageSamplerDescriptorSize = 0;
    size_t sampledImageDescriptorSize = 0;
    size_t storageImageDescriptorSize = 0;
    size_t uniformBufferDescriptorSize = 0;
    size_t robustUniformBufferDescriptorSize = 0;
    size_t storageBufferDescriptorSize = 0;
    size_t robustStorageBufferDescriptorSize = 0;

    pe::Buffer *buffer = nullptr;
    uint64_t bufferSize = 0;
    uint64_t cursor = 0;
    std::vector<FreeSlice> freeSlices;
    std::mutex mutex;
};

struct WGPUDeviceImpl
{
    std::atomic<uint32_t> refCount{1};         // every holder: the application and child objects
    std::atomic<uint32_t> externalRefCount{1}; // the application's handles only
    std::string label;

    WGPUInstanceImpl *instance = nullptr;
    WGPUQueueImpl *queue = nullptr;

    pe::RHI *rhi = nullptr;
    pe::Queue *peQueue = nullptr;

    std::vector<WGPUFeatureName> features;
    WGPULimits limits{};
    VkFormat resolvedDepth24Plus = VK_FORMAT_D32_SFLOAT;
    VkFormat resolvedDepth24PlusStencil8 = VK_FORMAT_D32_SFLOAT_S8_UINT;
    VkFormat resolvedStencil8 = VK_FORMAT_S8_UINT;
    bool supportsDepthClamp = false;
    bool supportsDepthClipEnable = false;
    WGPUDescriptorBufferState descriptorBuffer;

    // dispatchWorkgroupsIndirect / drawIndirect validation, Vulkan query accumulation, and DX12 null RTV.
    PeBackendHandle indirectValidationLayout = 0;
    PeBackendHandle indirectValidationPipeline = 0;
    pe::Buffer *indirectDrawScratch = nullptr;
    vk::DescriptorPool indirectDrawPool{};
    vk::DescriptorSet indirectDrawSet{};
    PeBackendHandle indirectDrawValidationLayout = 0;
    PeBackendHandle indirectDrawValidationPipeline = 0;
    PeBackendHandle queryAccumulateSetLayout = 0;
    PeBackendHandle queryAccumulateLayout = 0;
    PeBackendHandle queryAccumulatePipeline = 0;
    PeBackendHandle dx12DispatchIndirectSignature = 0;
    PeBackendHandle dx12DrawIndirectSignature = 0;
    PeBackendHandle dx12DrawIndexedIndirectSignature = 0;
    PeBackendHandle dx12IndirectValidationRootSig = 0;
    PeBackendHandle dx12IndirectValidationPso = 0;
    PeBackendHandle dx12IndirectDrawValidationRootSig = 0;
    PeBackendHandle dx12IndirectDrawValidationPso = 0;
    PeBackendHandle dx12NullRtvHeap = 0;
    uint64_t dx12NullRtvHandle = 0;
    std::mutex indirectValidationMutex;

    std::string adapterVendor;
    std::string adapterArchitecture;
    std::string adapterDeviceName;
    std::string adapterDescription;
    WGPUAdapterType adapterType = WGPUAdapterType_Unknown;
    WGPUBackendType adapterBackend = WGPUBackendType_Vulkan;
    uint32_t adapterVendorID = 0;
    uint32_t adapterDeviceID = 0;
    uint32_t adapterSubgroupMinSize = 4;
    uint32_t adapterSubgroupMaxSize = 128;
    uint32_t adapterMaxComputeWorkgroupSubgroups = 0;

    std::vector<pwgpu::ErrorScope> errorScopeStack;
    std::mutex errorScopeMutex;
    WGPUUncapturedErrorCallbackInfo uncapturedErrorCallbackInfo{};
    WGPUDeviceLostCallbackInfo deviceLostCallbackInfo{};
    bool destroyed = false;
    bool suppressReportError = false;

    // Tracked child buffers; destroy() walks this to unmap / mark them destroyed.
    std::unordered_set<WGPUBufferImpl *> trackedBuffers;
    std::mutex trackedBuffersMutex;

    // Lost future: one shared_future handed out to every wgpuDeviceGetLostFuture
    // call; fulfilled in wgpuDeviceDestroy.
    std::promise<void> lostPromise;
    std::shared_future<void> lostFuture;

    struct PendingTextureDeletion
    {
        WGPUTextureImpl *tex;
        uint64_t serial;
    };
    struct PendingDescriptorBufferSlice
    {
        uint64_t offset = 0;
        uint64_t size = 0;
        uint64_t serial = 0;
    };
    struct PendingVulkanCommandPoolDeletion
    {
        PeBackendHandle commandPool = 0;
        uint64_t serial = 0;
    };
    struct PendingDeleter
    {
        uint64_t serial = 0;
        std::function<void()> fn;
    };
    std::vector<PendingTextureDeletion> pendingTextureDeletions;
    std::vector<PendingDescriptorBufferSlice> pendingDescriptorBufferSlices;
    std::vector<PendingVulkanCommandPoolDeletion> pendingVulkanCommandPoolDeletions;
    std::vector<PendingDeleter> pendingDeleters;
    std::mutex pendingResourceDeletionsMutex;

    std::mutex dx12BindGroupsMutex;
    std::unordered_set<WGPUBindGroupImpl *> dx12MaterializedBindGroups;
    std::atomic<uint64_t> dx12EvictionEpoch{1};
    uint64_t dx12LastFailedEvictionEpoch = 0;

    WGPUDeviceImpl() : lostFuture(lostPromise.get_future().share()) {}

    void reportError(WGPUErrorType type, WGPUStringView message);
    void ReclaimCompletedDeferredResources();
    // Runs fn once every submission recorded so far has completed on the GPU
    // (immediately when nothing is in flight). Native objects a submitted command
    // buffer may still reference go through here instead of a direct Destroy.
    void DeferDestroy(std::function<void()> fn);
};

namespace pwgpu
{
    // Fires a Validation error directly through device->reportError, bypassing the
    // deferredErrorMessage mechanism. Use ONLY for "no-future-fire-path" cases where
    // no later finish() will surface a deferred message — e.g. a call on an already-
    // finished encoder, or .end() on a phantom pass returned by a failed begin*Pass().
    // See W3C §13.7.
    inline void FireSyncValidation(WGPUDeviceImpl *device, const char *message)
    {
        if (!device || !message)
            return;

        device->reportError(WGPUErrorType_Validation, ToStringView(message));
    }

    inline bool IsQueueSerialPending(WGPUDeviceImpl *device, uint64_t serial)
    {
        if (serial == 0 || !device || !device->queue)
            return false;
        pe::Semaphore *sem = device->queue->GetSemaphore();
        return sem && sem->GetValue() < serial;
    }

    inline void DeferDestroy(WGPUDeviceImpl *device, std::function<void()> fn)
    {
        if (device)
            device->DeferDestroy(std::move(fn));
        else if (fn)
            fn();
    }

    // Child objects hold internal references: they keep the device's memory alive but never keep it from
    // being destroyed when the application releases its last handle (webgpu.h Ownership, "Releasing a Device").
    inline void RetainDevice(WGPUDeviceImpl *device)
    {
        if (device)
            device->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void ReleaseDevice(WGPUDeviceImpl *device);
} // namespace pwgpu
