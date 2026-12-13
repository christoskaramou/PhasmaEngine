#include "Buffer.h"
#include "Device.h"
#include "Instance.h"
#include "Utils.h"
#include "API/Command.h"
#include "API/Queue.h"
#include "API/Semaphore.h"

namespace
{
    bool ResolveRange(uint64_t bufferSize, size_t offset, size_t size, uint64_t &outSize)
    {
        if (offset > bufferSize)
            return false;
        if (size == WGPU_WHOLE_MAP_SIZE)
            outSize = bufferSize - offset;
        else
            outSize = size;
        return true;
    }

    void ReportBufferValidationError(WGPUBuffer buffer, const char *what)
    {
        if (!buffer || !buffer->device)
            return;
        std::string msg = std::string("wgpuBuffer: ") + what;
        buffer->device->reportError(WGPUErrorType_Validation, pwgpu::ToStringView(msg));
    }

    void FireMapCallback(const WGPUBufferMapCallbackInfo &info,
                         WGPUMapAsyncStatus status,
                         const char *message)
    {
        if (!info.callback)
            return;
        info.callback(status,
                      message ? pwgpu::ToStringView(message) : WGPUStringView{nullptr, 0},
                      info.userdata1,
                      info.userdata2);
    }

    void UploadMappedAtCreationData(WGPUBuffer buffer, std::vector<uint8_t> data)
    {
        if (!buffer || data.empty() || !buffer->peBuffer || !buffer->device ||
            !buffer->device->queue || !buffer->device->queue->peQueue)
            return;

        WGPUQueueImpl *queue = buffer->device->queue;
        queue->RecyclePendingSubmits();

        // WebGPU entry points are treated as single-threaded per device here; only the
        // pending-submit list is shared with completion/recycle work.
        pe::CommandBuffer *cmd = queue->peQueue->AcquireCommandBuffer();
        cmd->Begin();
        cmd->CopyBufferStaged(buffer->peBuffer,
                              data.data(),
                              data.size(),
                              0);

        pe::MemoryBarrierInfo uploadBarrier{};
        uploadBarrier.srcStageMask = PE_STAGE_TRANSFER;
        uploadBarrier.srcAccessMask = PE_ACCESS_TRANSFER_WRITE;
        uploadBarrier.dstStageMask = PE_STAGE_ALL_COMMANDS;
        uploadBarrier.dstAccessMask = PE_ACCESS_MEMORY_READ | PE_ACCESS_MEMORY_WRITE;
        cmd->MemoryBarrier(uploadBarrier);

        pe::BufferTrackInfo &trackInfo = buffer->peBuffer->GetTrackInfo();
        trackInfo.stageMask = PE_STAGE_ALL_COMMANDS;
        trackInfo.accessMask = PE_ACCESS_MEMORY_READ | PE_ACCESS_MEMORY_WRITE;

        cmd->End();
        queue->peQueue->Submit(1, &cmd, nullptr, nullptr);

        const uint64_t serial = queue->peQueue->GetSubmissionCount();
        {
            std::lock_guard<std::mutex> lock(queue->pendingMutex);
            queue->pendingSubmits.push_back({cmd, serial});
        }
        queue->lastSubmissionSerial.store(serial, std::memory_order_release);
        buffer->lastUsageSerial.store(serial, std::memory_order_release);
    }
} // namespace

extern "C"
{

    void wgpuBufferAddRef(WGPUBuffer buffer)
    {
        if (buffer)
            buffer->refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void wgpuBufferRelease(WGPUBuffer buffer)
    {
        if (!buffer)
            return;
        if (buffer->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            if (buffer->peBuffer &&
                buffer->internalState != BufferInternalState::Destroyed)
            {
                pe::Buffer *native = buffer->peBuffer;
                const bool unmap = buffer->hostVisible;
                pwgpu::DeferDestroy(buffer->device, [native, unmap]() mutable
                                    {
                                        if (unmap)
                                            native->Unmap();
                                        pe::Buffer::Destroy(native); });
            }
            WGPUDevice dev = buffer->device;
            if (dev)
            {
                std::lock_guard<std::mutex> lock(dev->trackedBuffersMutex);
                dev->trackedBuffers.erase(buffer);
            }
            delete buffer;
            if (dev)
                pwgpu::ReleaseDevice(dev);
        }
    }

    void wgpuBufferDestroy(WGPUBuffer buffer)
    {
        if (!buffer)
            return;

        WGPUBufferMapCallbackInfo pendingCallback{};
        bool hadPending = false;
        pe::Buffer *native = nullptr;
        bool unmapNative = false;
        {
            std::lock_guard<std::mutex> lock(buffer->stateMutex);
            if (buffer->internalState == BufferInternalState::Destroyed)
                return;

            buffer->internalState = BufferInternalState::Destroyed;

            if (buffer->mapState == WGPUBufferMapState_Pending)
            {
                pendingCallback = buffer->pendingCallback;
                hadPending = true;
                buffer->pendingCallback = {};
                buffer->pendingOffset = 0;
                buffer->pendingSize = 0;
                buffer->pendingMode = WGPUMapMode_None;
                ++buffer->mapGeneration;
                buffer->mapState = WGPUBufferMapState_Unmapped;
                buffer->mappedSubRanges.clear();
            }
            else if (buffer->mapState == WGPUBufferMapState_Mapped)
            {
                buffer->mapState = WGPUBufferMapState_Unmapped;
                buffer->mappedOffset = 0;
                buffer->mappedSize = 0;
                buffer->mappedMode = WGPUMapMode_None;
                buffer->mappedSubRanges.clear();
            }

            buffer->shadowData.clear();
            buffer->shadowData.shrink_to_fit();

            native = buffer->peBuffer;
            buffer->peBuffer = nullptr;
            unmapNative = buffer->hostVisible;
        }

        if (native)
        {
            pwgpu::DeferDestroy(buffer->device, [native, unmapNative]() mutable
                                {
                                    if (unmapNative)
                                        native->Unmap();
                                    pe::Buffer::Destroy(native); });
        }

        if (hadPending)
            FireMapCallback(pendingCallback, WGPUMapAsyncStatus_Aborted, "Buffer destroyed");
    }

    uint64_t wgpuBufferGetSize(WGPUBuffer buffer)
    {
        return buffer ? buffer->size : 0;
    }

    WGPUBufferUsage wgpuBufferGetUsage(WGPUBuffer buffer)
    {
        return buffer ? buffer->usage : WGPUBufferUsage_None;
    }

    WGPUBufferMapState wgpuBufferGetMapState(WGPUBuffer buffer)
    {
        if (!buffer)
            return WGPUBufferMapState_Unmapped;
        std::lock_guard<std::mutex> lock(buffer->stateMutex);
        return buffer->mapState;
    }

    void *wgpuBufferGetMappedRange(WGPUBuffer buffer, size_t offset, size_t size)
    {
        if (!buffer)
            return nullptr;

        const char *errorText = nullptr;
        void *result = nullptr;
        {
            std::lock_guard<std::mutex> lock(buffer->stateMutex);
            uint64_t rangeSize = 0;

            if (buffer->mapState != WGPUBufferMapState_Mapped)
                errorText = "getMappedRange called on an unmapped buffer";
            else if (!ResolveRange(buffer->size, offset, size, rangeSize))
                errorText = "getMappedRange offset exceeds buffer size";
            else if ((offset % 8) != 0)
                errorText = "getMappedRange offset must be a multiple of 8";
            else if ((rangeSize % 4) != 0)
                errorText = "getMappedRange size must be a multiple of 4";
            else if (offset < buffer->mappedOffset ||
                     offset > buffer->mappedOffset + buffer->mappedSize ||
                     rangeSize > buffer->mappedOffset + buffer->mappedSize - offset)
                errorText = "getMappedRange range is outside the mapped region";
            else
            {
                // Check overlap with previously returned sub-ranges
                bool overlaps = false;
                for (const auto &r : buffer->mappedSubRanges)
                {
                    if (offset < r.second && offset + rangeSize > r.first)
                    {
                        overlaps = true;
                        break;
                    }
                }
                if (overlaps)
                    errorText = "getMappedRange overlaps a previously returned range";
                else
                {
                    // A zero-length range still needs a non-null pointer (device-local
                    // buffers have no host memory and no shadow data at size 0).
                    static uint8_t s_emptyMappedRange[1];
                    uint8_t *data = nullptr;
                    if (buffer->peBuffer)
                        data = static_cast<uint8_t *>(buffer->peBuffer->Data());
                    if (!data && !buffer->shadowData.empty())
                        data = buffer->shadowData.data();
                    if (!data && rangeSize == 0)
                        data = s_emptyMappedRange;
                    result = data ? data + offset : nullptr;
                    if (result)
                        buffer->mappedSubRanges.push_back({offset, offset + rangeSize});
                }
            }
        }

        // Per spec, getMappedRange surfaces failures as a synchronous throw in the
        // binding (null return) rather than a device-scope validation error.
        (void)errorText;
        return result;
    }

    void const *wgpuBufferGetConstMappedRange(WGPUBuffer buffer, size_t offset, size_t size)
    {
        return wgpuBufferGetMappedRange(buffer, offset, size);
    }

    WGPUStatus wgpuBufferReadMappedRange(WGPUBuffer buffer, size_t offset, void *data, size_t size)
    {
        if (!buffer || !data)
            return WGPUStatus_Error;

        const char *errorText = nullptr;
        WGPUStatus status = WGPUStatus_Error;
        {
            std::lock_guard<std::mutex> lock(buffer->stateMutex);
            if (buffer->mapState != WGPUBufferMapState_Mapped)
            { /* status stays Error, no device-scope report needed */
            }
            else if ((buffer->mappedMode & WGPUMapMode_Read) == 0)
                errorText = "readMappedRange requires MAP_READ mapping";
            else if ((offset % 8) != 0 || (size % 4) != 0)
            { /* alignment error — silent */
            }
            else if (offset < buffer->mappedOffset ||
                     offset > buffer->mappedOffset + buffer->mappedSize ||
                     size > buffer->mappedOffset + buffer->mappedSize - offset)
            { /* range error — silent */
            }
            else
            {
                const uint8_t *src = buffer->peBuffer
                                         ? static_cast<const uint8_t *>(buffer->peBuffer->Data())
                                         : nullptr;
                if (!src && !buffer->shadowData.empty())
                    src = buffer->shadowData.data();
                if (src)
                {
                    std::memcpy(data, src + offset, size);
                    status = WGPUStatus_Success;
                }
            }
        }

        if (errorText)
            ReportBufferValidationError(buffer, errorText);
        return status;
    }

    WGPUStatus wgpuBufferWriteMappedRange(WGPUBuffer buffer, size_t offset, void const *data, size_t size)
    {
        if (!buffer || !data)
            return WGPUStatus_Error;

        const char *errorText = nullptr;
        WGPUStatus status = WGPUStatus_Error;
        {
            std::lock_guard<std::mutex> lock(buffer->stateMutex);
            if (buffer->mapState != WGPUBufferMapState_Mapped)
            { /* status stays Error, no device-scope report needed */
            }
            else if ((buffer->mappedMode & WGPUMapMode_Write) == 0)
                errorText = "writeMappedRange requires MAP_WRITE mapping";
            else if ((offset % 8) != 0 || (size % 4) != 0)
            { /* alignment error — silent */
            }
            else if (offset < buffer->mappedOffset ||
                     offset > buffer->mappedOffset + buffer->mappedSize ||
                     size > buffer->mappedOffset + buffer->mappedSize - offset)
            { /* range error — silent */
            }
            else
            {
                uint8_t *dst = buffer->peBuffer
                                   ? static_cast<uint8_t *>(buffer->peBuffer->Data())
                                   : nullptr;
                if (!dst && !buffer->shadowData.empty())
                    dst = buffer->shadowData.data();
                if (dst)
                {
                    std::memcpy(dst + offset, data, size);
                    status = WGPUStatus_Success;
                }
            }
        }

        if (errorText)
            ReportBufferValidationError(buffer, errorText);
        return status;
    }

    WGPUFuture wgpuBufferMapAsync(WGPUBuffer buffer,
                                  WGPUMapMode mode,
                                  size_t offset,
                                  size_t size,
                                  WGPUBufferMapCallbackInfo callbackInfo)
    {
        WGPUInstanceImpl *inst = (buffer && buffer->device) ? buffer->device->instance : nullptr;

        std::shared_ptr<WGPUBufferImpl> bufferLifeGuard;
        if (buffer)
        {
            wgpuBufferAddRef(buffer);
            bufferLifeGuard = std::shared_ptr<WGPUBufferImpl>(
                buffer, [](WGPUBufferImpl *b)
                { wgpuBufferRelease(b); });
        }

        auto trackMapErrorDeferred = [&](const char *msg) -> WGPUFuture
        {
            if (!inst || !callbackInfo.callback)
                return inst ? inst->futures.NextId() : WGPUFuture{0};
            auto cb = callbackInfo.callback;
            auto u1 = callbackInfo.userdata1;
            auto u2 = callbackInfo.userdata2;
            std::string captured(msg);
            WGPUCallbackMode deferredMode = callbackInfo.mode;
            if (deferredMode == WGPUCallbackMode_AllowSpontaneous)
                deferredMode = WGPUCallbackMode_AllowProcessEvents;
            return inst->futures.TrackEvent(
                deferredMode,
                [cb, u1, u2, captured, bufferLifeGuard]()
                {
                    WGPUStringView sv{captured.c_str(), captured.size()};
                    cb(WGPUMapAsyncStatus_Error, sv, u1, u2);
                });
        };

        if (!buffer)
            return trackMapErrorDeferred("Null buffer");

        uint64_t rangeSize = 0;
        const bool rangeOk = ResolveRange(buffer->size, offset, size, rangeSize);

        // Per WebGPU spec §5.2 GPUBuffer.mapAsync content-timeline steps:
        //   1. If this.mapState is not "unmapped": early-reject path —
        //      generate a validation error and return a rejected promise
        //      WITHOUT changing mapState.
        //   2. Otherwise, set [[pending_map]] to p (mapState becomes
        //      "pending") synchronously, then issue the device-timeline
        //      validation steps. Even if validation fails, the spec
        //      requires mapState to have transitioned to "pending"
        //      before being reset to "unmapped" via the map failure steps.
        bool earlyReject = false;
        bool deviceLost = false;
        const char *earlyRejectMsg = nullptr;
        const char *validationError = nullptr;
        uint64_t mapGen = 0;
        {
            std::lock_guard<std::mutex> lock(buffer->stateMutex);

            if (buffer->mapState != WGPUBufferMapState_Unmapped)
            {
                earlyReject = true;
                earlyRejectMsg = "mapAsync called while a prior map is pending or active";
            }
            else
            {
                // Per WebGPU spec GPUBuffer.mapAsync device-timeline validation steps:
                // check device validity FIRST (before buffer validity or destroyed state).
                // A lost/destroyed device aborts without generating a validation error.
                if (buffer->device && buffer->device->destroyed)
                    deviceLost = true;
                else if (buffer->invalid)
                    validationError = "mapAsync on invalid buffer";
                else if (buffer->internalState != BufferInternalState::Available)
                    validationError = "mapAsync requires internal state 'available'";
                else if (!rangeOk)
                    validationError = "mapAsync offset exceeds buffer size";
                else if ((offset % 8) != 0)
                    validationError = "mapAsync offset must be a multiple of 8";
                else if ((rangeSize % 4) != 0)
                    validationError = "mapAsync size must be a multiple of 4";
                else if (rangeSize > buffer->size - offset)
                    validationError = "mapAsync range out of bounds";
                else if (mode == WGPUMapMode_None ||
                         (mode & ~(WGPUMapMode_Read | WGPUMapMode_Write)) != 0)
                    validationError = "mapAsync mode must be exactly READ or WRITE";
                else if ((mode & WGPUMapMode_Read) && (mode & WGPUMapMode_Write))
                    validationError = "mapAsync mode must not combine READ and WRITE";
                else if ((mode & WGPUMapMode_Read) &&
                         (buffer->usage & WGPUBufferUsage_MapRead) == 0)
                    validationError = "mapAsync READ requires MAP_READ usage";
                else if ((mode & WGPUMapMode_Write) &&
                         (buffer->usage & WGPUBufferUsage_MapWrite) == 0)
                    validationError = "mapAsync WRITE requires MAP_WRITE usage";

                buffer->mapState = WGPUBufferMapState_Pending;
                if (!deviceLost && !validationError)
                    buffer->internalState = BufferInternalState::Unavailable;
                mapGen = ++buffer->mapGeneration;
                buffer->pendingCallback = callbackInfo;
                buffer->pendingOffset = offset;
                buffer->pendingSize = rangeSize;
                buffer->pendingMode = mode;
            }
        }

        if (earlyReject)
        {
            ReportBufferValidationError(buffer, earlyRejectMsg);
            return trackMapErrorDeferred(earlyRejectMsg);
        }

        if (deviceLost)
        {
            if (!inst || !callbackInfo.callback)
            {
                std::lock_guard<std::mutex> lock(buffer->stateMutex);
                if (buffer->mapState == WGPUBufferMapState_Pending &&
                    buffer->mapGeneration == mapGen)
                {
                    buffer->mapState = WGPUBufferMapState_Unmapped;
                    buffer->pendingCallback = {};
                    buffer->pendingOffset = 0;
                    buffer->pendingSize = 0;
                    buffer->pendingMode = WGPUMapMode_None;
                }
                return inst ? inst->futures.NextId() : WGPUFuture{0};
            }

            auto cb = callbackInfo.callback;
            auto u1 = callbackInfo.userdata1;
            auto u2 = callbackInfo.userdata2;
            WGPUCallbackMode deferredMode = callbackInfo.mode;
            if (deferredMode == WGPUCallbackMode_AllowSpontaneous)
                deferredMode = WGPUCallbackMode_AllowProcessEvents;
            return inst->futures.TrackEvent(
                deferredMode,
                [cb, u1, u2, bufferLifeGuard, mapGen]()
                {
                    WGPUBufferImpl *buf = bufferLifeGuard.get();
                    bool fireCallback = false;
                    {
                        std::lock_guard<std::mutex> lock(buf->stateMutex);
                        if (buf->mapState == WGPUBufferMapState_Pending &&
                            buf->mapGeneration == mapGen)
                        {
                            buf->mapState = WGPUBufferMapState_Unmapped;
                            buf->pendingCallback = {};
                            buf->pendingOffset = 0;
                            buf->pendingSize = 0;
                            buf->pendingMode = WGPUMapMode_None;
                            fireCallback = true;
                        }
                    }
                    if (!fireCallback)
                        return;
                    cb(WGPUMapAsyncStatus_Aborted,
                       pwgpu::ToStringView("Device was lost"),
                       u1,
                       u2);
                });
        }

        if (validationError)
        {
            // Validation failed on the device timeline. Per the spec map
            // failure steps, transition mapState back to Unmapped, generate
            // a validation error, and reject the future.
            ReportBufferValidationError(buffer, validationError);

            if (!inst || !callbackInfo.callback)
            {
                std::lock_guard<std::mutex> lock(buffer->stateMutex);
                if (buffer->mapState == WGPUBufferMapState_Pending &&
                    buffer->mapGeneration == mapGen)
                {
                    buffer->mapState = WGPUBufferMapState_Unmapped;
                    buffer->pendingCallback = {};
                    buffer->pendingOffset = 0;
                    buffer->pendingSize = 0;
                    buffer->pendingMode = WGPUMapMode_None;
                }
                return inst ? inst->futures.NextId() : WGPUFuture{0};
            }

            auto cb = callbackInfo.callback;
            auto u1 = callbackInfo.userdata1;
            auto u2 = callbackInfo.userdata2;
            std::string captured(validationError);
            WGPUCallbackMode deferredMode = callbackInfo.mode;
            if (deferredMode == WGPUCallbackMode_AllowSpontaneous)
                deferredMode = WGPUCallbackMode_AllowProcessEvents;
            return inst->futures.TrackEvent(
                deferredMode,
                [cb, u1, u2, captured, bufferLifeGuard, mapGen]()
                {
                    WGPUBufferImpl *buf = bufferLifeGuard.get();
                    bool fireCallback = false;
                    {
                        std::lock_guard<std::mutex> lock(buf->stateMutex);
                        // Only transition Pending -> Unmapped and fire the
                        // user's callback if this future still owns the
                        // pending map (generation match). unmap()/destroy()
                        // may have already cleared the pending state and
                        // synchronously delivered an Aborted callback —
                        // firing again here would invoke the JS callback
                        // twice on the same mapAsync() promise and corrupt
                        // the binding.
                        if (buf->mapState == WGPUBufferMapState_Pending &&
                            buf->mapGeneration == mapGen)
                        {
                            buf->mapState = WGPUBufferMapState_Unmapped;
                            buf->pendingCallback = {};
                            buf->pendingOffset = 0;
                            buf->pendingSize = 0;
                            buf->pendingMode = WGPUMapMode_None;
                            fireCallback = true;
                        }
                    }
                    if (!fireCallback)
                        return;
                    WGPUStringView sv{captured.c_str(), captured.size()};
                    cb(WGPUMapAsyncStatus_Error, sv, u1, u2);
                });
        }

        if (!inst)
        {
            std::lock_guard<std::mutex> lock(buffer->stateMutex);
            if (buffer->mapState == WGPUBufferMapState_Pending &&
                buffer->mapGeneration == mapGen)
            {
                if (buffer->internalState == BufferInternalState::Destroyed ||
                    (buffer->device && buffer->device->destroyed))
                {
                    buffer->mapState = WGPUBufferMapState_Unmapped;
                }
                else
                {
                    buffer->mapState = WGPUBufferMapState_Mapped;
                    buffer->mappedOffset = buffer->pendingOffset;
                    buffer->mappedSize = buffer->pendingSize;
                    buffer->mappedMode = buffer->pendingMode;
                }
                buffer->pendingCallback = {};
                buffer->pendingOffset = 0;
                buffer->pendingSize = 0;
                buffer->pendingMode = WGPUMapMode_None;
            }
            return WGPUFuture{0};
        }

        auto cb = callbackInfo.callback;
        auto u1 = callbackInfo.userdata1;
        auto u2 = callbackInfo.userdata2;
        WGPUQueueImpl *q = buffer->device ? buffer->device->queue : nullptr;
        uint64_t serial = buffer->lastUsageSerial.load(std::memory_order_acquire);

        WGPUCallbackMode successMode = callbackInfo.mode;
        if (successMode == WGPUCallbackMode_AllowSpontaneous)
            successMode = WGPUCallbackMode_AllowProcessEvents;

        return inst->futures.TrackEvent(
            successMode,
            [cb, u1, u2, bufferLifeGuard, mapGen]()
            {
                WGPUBufferImpl *buf = bufferLifeGuard.get();
                WGPUMapAsyncStatus status = WGPUMapAsyncStatus_Error;
                const char *message = nullptr;
                {
                    std::lock_guard<std::mutex> lock(buf->stateMutex);
                    if (buf->mapState != WGPUBufferMapState_Pending ||
                        buf->mapGeneration != mapGen)
                    {
                        return;
                    }

                    if (buf->internalState == BufferInternalState::Destroyed ||
                        (buf->device && buf->device->destroyed))
                    {
                        buf->mapState = WGPUBufferMapState_Unmapped;
                        buf->pendingCallback = {};
                        buf->pendingOffset = 0;
                        buf->pendingSize = 0;
                        buf->pendingMode = WGPUMapMode_None;
                        status = WGPUMapAsyncStatus_Aborted;
                        message = (buf->device && buf->device->destroyed)
                                      ? "Device was lost"
                                      : "Buffer was destroyed before map completed";
                    }
                    else
                    {
                        buf->mapState = WGPUBufferMapState_Mapped;
                        buf->mappedOffset = buf->pendingOffset;
                        buf->mappedSize = buf->pendingSize;
                        buf->mappedMode = buf->pendingMode;
                        buf->pendingCallback = {};
                        buf->pendingOffset = 0;
                        buf->pendingSize = 0;
                        buf->pendingMode = WGPUMapMode_None;
                        status = WGPUMapAsyncStatus_Success;
                    }
                }
                if (cb)
                    cb(status, pwgpu::ToStringView(message), u1, u2);
            },
            q, serial);
    }

    void wgpuBufferUnmap(WGPUBuffer buffer)
    {
        if (!buffer)
            return;

        WGPUBufferMapCallbackInfo pendingCallback{};
        bool hadPending = false;
        bool shouldFlush = false;
        std::vector<uint8_t> mappedAtCreationUpload;
        {
            std::lock_guard<std::mutex> lock(buffer->stateMutex);

            if (buffer->mapState == WGPUBufferMapState_Pending)
            {
                pendingCallback = buffer->pendingCallback;
                hadPending = true;
                buffer->pendingCallback = {};
                buffer->pendingOffset = 0;
                buffer->pendingSize = 0;
                buffer->pendingMode = WGPUMapMode_None;
                ++buffer->mapGeneration;
                buffer->mapState = WGPUBufferMapState_Unmapped;
                buffer->mappedSubRanges.clear();
            }
            else if (buffer->mapState == WGPUBufferMapState_Mapped)
            {
                const bool destroyedOrLost =
                    buffer->internalState == BufferInternalState::Destroyed ||
                    (buffer->device && buffer->device->destroyed);
                if (!destroyedOrLost &&
                    (buffer->mappedMode & WGPUMapMode_Write) &&
                    buffer->peBuffer)
                {
                    if (buffer->hostVisible)
                        shouldFlush = true;
                    else if (!buffer->shadowData.empty())
                        mappedAtCreationUpload = std::move(buffer->shadowData);
                }
                else
                {
                    buffer->shadowData.clear();
                }
                buffer->mapState = WGPUBufferMapState_Unmapped;
                buffer->mappedOffset = 0;
                buffer->mappedSize = 0;
                buffer->mappedMode = WGPUMapMode_None;
                buffer->mappedSubRanges.clear();
            }
            else
            {
                return;
            }

            if (shouldFlush)
                buffer->peBuffer->Flush();

            if (!buffer->invalid &&
                buffer->internalState != BufferInternalState::Destroyed)
                buffer->internalState = BufferInternalState::Available;
        }

        if (!mappedAtCreationUpload.empty())
            UploadMappedAtCreationData(buffer, std::move(mappedAtCreationUpload));

        if (hadPending)
            FireMapCallback(pendingCallback, WGPUMapAsyncStatus_Aborted, "Buffer unmapped");
    }

    void wgpuBufferSetLabel(WGPUBuffer buffer, WGPUStringView label)
    {
        if (buffer)
            buffer->label = pwgpu::ToString(label);
    }

} // extern "C"
