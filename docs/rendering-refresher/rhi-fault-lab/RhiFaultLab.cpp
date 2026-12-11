// PhasmaRhiRefresherLab — Isolated, opt-in C++ RHI & Synchronization Lab for PhasmaEngine
// Build (default OFF in root CMake):
//   cmake -B build-ninja -DPE_BUILD_RHI_REFRESHER_LAB=ON
//   cmake --build build-ninja --config Release --target PhasmaRhiRefresherLab
// Run examples:
//   build-ninja\Release\PhasmaRhiRefresherLab.exe --api vulkan --lab rendergraph-hazard --mode fault
//   build-ninja\Release\PhasmaRhiRefresherLab.exe --api dx12   --lab staging-bucketing  --mode ok
//   build-ninja\Release\PhasmaRhiRefresherLab.exe --api vulkan --lab all                --mode ok

#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/GraphicsApiSelection.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Semaphore.h"
#include "API/StagingManager.h"
#include "Base/EventSystem.h"
#include "Base/Log.h"

#include <SDL.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace pe;

namespace
{
    enum class LabOutcome
    {
        Pass = 0,
        Fail = 1,
        Unverified = 2
    };

    void PrintBanner(const char *title, bool faultMode)
    {
        std::printf("\n====================================================================\n");
        std::printf("[RhiFaultLab] %s | mode=%s | api=%s | gpu=%s\n",
                    title,
                    faultMode ? "FAULT" : "OK",
                    PeGraphicsApiName(RHII.GetApi()),
                    RHII.GetGpuName().c_str());
        std::printf("====================================================================\n");
    }

    // ------------------------------------------------------------------------
    // Lab 1: RenderGraph::Compile Hazard & Column Collision Detector
    // ------------------------------------------------------------------------
    int RunRenderGraphHazardLab(bool faultMode)
    {
        PrintBanner("Lab 1: RenderGraph::Compile Hazard & Column Collision", faultMode);

        Image *depth = Image::Create({
            .width = 64,
            .height = 64,
            .format = PE_FORMAT_D32_SFLOAT,
            .usage = PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED,
            .name = "LabDepth",
        });
        Image *gbuf = Image::Create({
            .width = 64,
            .height = 64,
            .format = PE_FORMAT_R8G8B8A8_UNORM,
            .usage = PE_IMAGE_USAGE_COLOR_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED,
            .name = "LabGBuffer",
        });
        Buffer *cullBuf = Buffer::Create({
            .size = 1024,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_INDIRECT_BUFFER,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = "LabCullDrawList",
        });

        RenderGraph rg;
        const uint32_t cullOrder = 50;
        const uint32_t depthOrder = faultMode ? 40 : 200; // FAULT: moves Depth BEFORE Culling!
        const uint32_t gbufOrder = faultMode ? 40 : 300;  // FAULT: merges GBuffer into Depth's column!

        rg.AddPass(
            1, cullOrder, "LabCulling", []()
            { return true; },
            [](CommandBuffer *) {},
            [&](RGBuilder &b)
            { b.WriteBuffer(cullBuf); });

        rg.AddPass(
            2, depthOrder, "LabDepth", []()
            { return true; },
            [](CommandBuffer *) {},
            [&](RGBuilder &b)
            {
                b.ReadBuffer(cullBuf);
                b.OutputDepth(depth, false);
            });

        rg.AddPass(
            3, gbufOrder, "LabGBufferOpaque", []()
            { return true; },
            [](CommandBuffer *) {},
            [&](RGBuilder &b)
            {
                b.ReadBuffer(cullBuf);
                b.OutputDepth(depth, /*loads=*/true);
                b.OutputColor(gbuf, false);
            });

        rg.Compile(true);
        const auto &problems = rg.GetProblems();
        std::printf("  RenderGraph::Compile() reported %zu problem(s):\n", problems.size());
        for (const auto &p : problems)
            std::printf("    - [pass %u] %s\n", static_cast<unsigned>(p.pass), p.text.c_str());

        bool hasDepthReadBeforeWrite = false;
        bool hasGBufReadBeforeWrite = false;
        bool hasSameColumnConflict = false;
        for (const auto &p : problems)
        {
            if (p.pass == 2 && p.resource == cullBuf && p.text.find("before any pass writes it") != std::string::npos)
                hasDepthReadBeforeWrite = true;
            if (p.pass == 3 && p.resource == cullBuf && p.text.find("before any pass writes it") != std::string::npos)
                hasGBufReadBeforeWrite = true;
            if (p.pass == 3 && p.resource == depth && p.text.find("in one column") != std::string::npos)
                hasSameColumnConflict = true;
        }

        const bool okPassed = !faultMode && problems.empty();
        const bool faultPassed = faultMode && hasDepthReadBeforeWrite && hasGBufReadBeforeWrite && hasSameColumnConflict;
        if (!faultMode && !problems.empty())
            std::printf("  UNEXPECTED: OK mode reported problems!\n");
        if (faultMode && !faultPassed)
        {
            std::printf("  UNEXPECTED: FAULT mode missing expected diagnostic(s): depthReadBeforeWrite=%s, gbufReadBeforeWrite=%s, sameColumnDepthConflict=%s\n",
                        hasDepthReadBeforeWrite ? "yes" : "no",
                        hasGBufReadBeforeWrite ? "yes" : "no",
                        hasSameColumnConflict ? "yes" : "no");
        }
        else if (faultMode)
        {
            std::printf("  Verified all 3 expected diagnostics (LabDepth/LabGBufferOpaque read-before-write on LabCullDrawList + same-column conflict on LabDepth).\n");
        }

        Buffer::Destroy(cullBuf);
        Image::Destroy(gbuf);
        Image::Destroy(depth);
        return (okPassed || faultPassed) ? 0 : 1;
    }

    // ------------------------------------------------------------------------
    // Lab 2: Transfer / FillBuffer Barrier & State Tracking
    // ------------------------------------------------------------------------
    LabOutcome RunBarrierUavLab(bool faultMode)
    {
        PrintBanner("Lab 2: Transfer / FillBuffer Barrier & GPU Readback", faultMode);

        constexpr size_t kCount = 64;
        constexpr size_t kBytes = kCount * sizeof(uint32_t);

        Buffer *gpuBuf = Buffer::Create({
            .size = kBytes,
            .usage = PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_STORAGE_BUFFER,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = "LabGpuData",
        });
        Buffer *readback = Buffer::Create({
            .size = kBytes,
            .usage = PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT,
            .name = "LabReadback",
        });

        bool capturingLogs = false;
        bool sawExpectedRawHazard = false;
        bool sawUnexpectedValidationError = false;
        pe::Log::Attach([&](const std::string &msg, pe::LogType type)
                        {
            if (!capturingLogs)
                return;
            const bool isWarnOrErr = (type == pe::LogType::Error || type == pe::LogType::Warn);
            if (!isWarnOrErr)
                return;
            // Match only the specific Vulkan sync-validation read-after-write hazard for this FillBuffer -> CopyBuffer lab!
            const bool mentionsRawSync =
                msg.find("SYNC-HAZARD-READ-AFTER-WRITE") != std::string::npos ||
                (msg.find("SYNC-HAZARD") != std::string::npos && msg.find("READ_AFTER_WRITE") != std::string::npos);
            const bool mentionsLabOp =
                msg.find("LabGpuData") != std::string::npos ||
                msg.find("vkCmdCopyBuffer") != std::string::npos ||
                msg.find("vkCmdFillBuffer") != std::string::npos;
            if (mentionsRawSync && mentionsLabOp)
                sawExpectedRawHazard = true;
            else if (type == pe::LogType::Error && msg.find("VALIDATION:") != std::string::npos)
                sawUnexpectedValidationError = true; });
        capturingLogs = true;

        Queue *queue = RHII.GetMainQueue();
        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();

        // FillBuffer exercises vkCmdFillBuffer on Vulkan and GetDx12FillSource CopyBufferRegion on DX12!
        cmd->FillBuffer(gpuBuf, 0, kBytes, 1u);

        const bool isVulkan = (RHII.GetApi() == PE_GRAPHICS_API_VULKAN);
        if (!faultMode)
        {
            BufferBarrierInfo barrier{};
            barrier.buffer = gpuBuf;
            barrier.stageMask = PE_STAGE_TRANSFER;
            barrier.accessMask = PE_ACCESS_TRANSFER_READ;
            cmd->BufferBarrier(barrier);
            std::printf("  [OK] Emitted explicit TRANSFER_WRITE -> TRANSFER_READ BufferBarrier before CopyBuffer.\n");
        }
        else if (isVulkan)
        {
            std::printf("  [FAULT / Vulkan] Skipped explicit BufferBarrier between vkCmdFillBuffer (WRITE) and vkCmdCopyBuffer (READ)!\n");
            std::printf("                   Vulkan CopyBuffer only flushes queued barriers — this is a TRANSFER_WRITE -> TRANSFER_READ RAW hazard.\n");
        }
        else
        {
            std::printf("  [NOTE / DX12] Omitted explicit BufferBarrier, BUT PE's Dx12CommandBufferImpl::CopyBuffer automatically\n");
            std::printf("                transitions the source buffer to D3D12_RESOURCE_STATE_COPY_SOURCE and flushes before CopyBufferRegion!\n");
            std::printf("                Re-run with --api vulkan, PE_VULKAN_VALIDATION=1 and VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true to see the hazard reported.\n");
        }

        cmd->CopyBuffer(gpuBuf, readback, kBytes, 0, 0);
        // Device-to-host memory dependency (TRANSFER_WRITE -> HOST / MEMORY_READ) required by Vulkan
        // in BOTH modes so FAULT isolates only the deliberately omitted FillBuffer -> CopyBuffer barrier!
        BufferBarrierInfo hostReadBarrier{};
        hostReadBarrier.buffer = readback;
        hostReadBarrier.stageMask = PE_STAGE_HOST;
        hostReadBarrier.accessMask = PE_ACCESS_MEMORY_READ;
        hostReadBarrier.queueFamilyIndex = readback->GetTrackInfo().queueFamilyIndex;
        cmd->BufferBarrier(hostReadBarrier);
        cmd->End();

        queue->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        cmd->Return();
        capturingLogs = false;
        pe::Log::ClearCallbacks();

        readback->Map();
        const auto *vals = static_cast<const uint32_t *>(readback->Data());
        bool allOnes = true;
        for (size_t i = 0; i < kCount; ++i)
        {
            if (vals[i] != 1u)
            {
                allOnes = false;
                break;
            }
        }
        if (faultMode && isVulkan)
        {
            std::printf("  Readback observation: first=%u last=%u allOnes=%s (unexpectedValidationError=%s)\n",
                        vals[0], vals[kCount - 1], allOnes ? "true" : "false",
                        sawUnexpectedValidationError ? "true" : "false");
            if (sawUnexpectedValidationError)
                std::printf("  [FAULT / Vulkan FAIL] Encountered unexpected Vulkan validation error(s) unrelated to the intended RAW barrier hazard.\n");
            else if (sawExpectedRawHazard)
                std::printf("  [FAULT / Vulkan VERIFIED] Captured Vulkan SYNC-HAZARD-READ-AFTER-WRITE diagnostic for LabGpuData/CopyBuffer.\n");
            else if (!allOnes)
                std::printf("  [FAULT / Vulkan VERIFIED] Observed stale/corrupted GPU readback without the explicit barrier.\n");
            else
                std::printf("  [FAULT / Vulkan UNVERIFIED] Readback was incidentally allOnes=true and no SYNC-HAZARD-READ-AFTER-WRITE diagnostic was captured (set PE_VULKAN_VALIDATION=1 and VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true to capture it; PE turns on core validation only).\n");
        }
        else
        {
            std::printf("  Readback check: first=%u last=%u allOnes=%s (unexpectedValidationError=%s)\n",
                        vals[0], vals[kCount - 1], allOnes ? "true" : "false",
                        sawUnexpectedValidationError ? "true" : "false");
        }
        readback->Unmap();

        Buffer::Destroy(readback);
        Buffer::Destroy(gpuBuf);
        if (!faultMode)
            return (allOnes && !sawExpectedRawHazard && !sawUnexpectedValidationError) ? LabOutcome::Pass : LabOutcome::Fail;
        if (isVulkan)
        {
            if (sawUnexpectedValidationError)
                return LabOutcome::Fail;
            return (sawExpectedRawHazard || !allOnes) ? LabOutcome::Pass : LabOutcome::Unverified;
        }
        return (allOnes && !sawUnexpectedValidationError) ? LabOutcome::Pass : LabOutcome::Fail;
    }

    // ------------------------------------------------------------------------
    // Lab 3: StagingManager Power-of-Two Bucketing & After-Wait Reuse
    // ------------------------------------------------------------------------
    int RunStagingBucketingLab(bool faultMode)
    {
        PrintBanner("Lab 3: StagingManager Power-of-Two Bucketing & Reuse", faultMode);

        StagingManager *sm = RHII.GetStagingManager();
        const size_t initialCount = sm->GetAllocations().size();

        // Irregular voxel-like upload sizes: all fall inside the 16 KB (16384 B) power-of-two bucket!
        constexpr size_t kBucketBytes = 16384;
        const size_t sizes[] = {8700, 11900, 15100, 9400, 14200};
        // Non-overlapping slice per upload so FAULT mode isolates staging allocation growth with zero overlapping-write Vulkan sync hazards!
        Buffer *dst = Buffer::Create({
            .size = kBucketBytes * std::size(sizes),
            .usage = PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_STORAGE_BUFFER,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = "LabVoxelChunk",
        });

        Queue *queue = RHII.GetMainQueue();
        std::vector<uint8_t> payload(kBucketBytes, 0xAB);
        std::vector<CommandBuffer *> leakedPending;

        for (size_t i = 0; i < std::size(sizes); ++i)
        {
            CommandBuffer *cmd = queue->AcquireCommandBuffer();
            cmd->Begin();
            cmd->CopyBufferStaged(dst, payload.data(), sizes[i], i * kBucketBytes);
            cmd->End();
            queue->Submit(1, &cmd, nullptr, nullptr);

            if (!faultMode)
            {
                // OK: waiting fires m_afterWaitCallbacks -> StagingManager::SetUnused -> next burst reuses the 16 KB bucket!
                cmd->Wait();
                cmd->Return();
            }
            else
            {
                // FAULT: holding all commands un-waited forces StagingManager to allocate a brand-new 16 KB buffer every time!
                leakedPending.push_back(cmd);
            }
        }

        const size_t peakCount = sm->GetAllocations().size();
        const size_t delta = peakCount >= initialCount ? (peakCount - initialCount) : 0;
        size_t activeUsed = 0;
        for (const auto &alloc : sm->GetAllocations())
        {
            if (alloc.used > 0)
                ++activeUsed;
        }
        const bool okReuse = (!faultMode && delta <= 1 && activeUsed == 0);
        const bool faultExpanded = (faultMode && activeUsed >= std::size(sizes));
        std::printf("  Staging allocations: before=%zu, after 5 irregular uploads (8.7..15.1 KB)=%zu (delta=+%zu, activeInUse=%zu)\n",
                    initialCount, peakCount, delta, activeUsed);
        if (!faultMode)
            std::printf("  [%s] Power-of-two bucketing + afterWaitCallback reuse collapsed 5 different sizes onto delta=+%zu (expected <=1, activeInUse=0)!\n",
                        okReuse ? "OK" : "FAIL", delta);
        else
            std::printf("  [%s] Without draining/waiting, 5 concurrent uploads held %zu active in-use staging allocations (expected >=%zu)!\n",
                        faultExpanded ? "FAULT" : "FAIL", activeUsed, std::size(sizes));

        // Clean up any held fault-mode commands cleanly before exit
        for (CommandBuffer *cmd : leakedPending)
        {
            cmd->Wait();
            cmd->Return();
        }
        Buffer::Destroy(dst);
        return (okReuse || faultExpanded) ? 0 : 1;
    }

    // ------------------------------------------------------------------------
    // Lab 4: All 4 Memory Classes, ReBAR Request GPU Copy & Alignment Math
    // ------------------------------------------------------------------------
    int RunMemoryRebarLab(bool faultMode)
    {
        PrintBanner("Lab 4: 4 Memory Classes, ReBAR Request Copy & Alignment Math", faultMode);

        const auto &limits = RHII.GetGpuLimits();
        std::printf("  Device limits: minUBOAlign=%u, minSSBOAlign=%u, AlignUniform(300)=%zu, AlignTextureRowPitch(400)=%zu\n",
                    limits.minUniformBufferOffsetAlignment,
                    limits.minStorageBufferOffsetAlignment,
                    RHII.AlignUniform(300),
                    RHII.AlignTextureRowPitch(400));

        constexpr size_t kCopyBytes = 256;
        const size_t bufBytes = RHII.AlignStorage(4096);
        const bool hasBda = RHII.GetCaps().bufferDeviceAddress;

        // Allocate all 4 PeMemoryUsage classes:
        Buffer *gpuOnly = Buffer::Create({
            .size = bufBytes,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = "LabGpuOnly",
        });
        Buffer *uploadPersist = Buffer::Create({
            .size = bufBytes,
            .usage = PE_BUFFER_USAGE_TRANSFER_SRC,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT,
            .name = "LabUploadPersistent",
        });
        PeBufferUsageFlags rebarUsage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_SRC;
        if (hasBda)
            rebarUsage |= PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS;
        Buffer *rebarReq = Buffer::Create({
            .size = bufBytes,
            .usage = rebarUsage,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE,
            .name = "LabRebarRequestedPalette",
        });
        Buffer *readback = Buffer::Create({
            .size = bufBytes,
            .usage = PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT,
            .name = "LabReadbackPersistent",
        });

        uploadPersist->Map();
        std::memset(uploadPersist->Data(), 0x11, kCopyBytes);
        uploadPersist->Flush(kCopyBytes, 0);

        rebarReq->Map();
        std::memset(rebarReq->Data(), 0x3F, kCopyBytes);
        rebarReq->Flush(kCopyBytes, 0);

        // Copy BOTH uploadPersist (0x11 -> [0..256)) and rebarReq (0x3F -> [256..512)) through gpuOnly -> readback
        // with explicit transfer and host-readback barriers to verify GPU round-trip across all 4 memory classes!
        Queue *queue = RHII.GetMainQueue();
        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        cmd->CopyBuffer(uploadPersist, gpuOnly, kCopyBytes, 0, 0);
        cmd->CopyBuffer(rebarReq, gpuOnly, kCopyBytes, 0, kCopyBytes);
        BufferBarrierInfo toRead{};
        toRead.buffer = gpuOnly;
        toRead.stageMask = PE_STAGE_TRANSFER;
        toRead.accessMask = PE_ACCESS_TRANSFER_READ;
        cmd->BufferBarrier(toRead);
        cmd->CopyBuffer(gpuOnly, readback, kCopyBytes * 2, 0, 0);
        // Make transfer write visible to host readback (required by Vulkan memory model even with HOST_COHERENT).
        BufferBarrierInfo toHost{};
        toHost.buffer = readback;
        toHost.stageMask = PE_STAGE_HOST;
        toHost.accessMask = PE_ACCESS_MEMORY_READ;
        toHost.queueFamilyIndex = readback->GetTrackInfo().queueFamilyIndex;
        cmd->BufferBarrier(toHost);
        cmd->End();
        queue->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        cmd->Return();

        readback->Map();
        const auto *rb = static_cast<const uint8_t *>(readback->Data());
        bool uploadCopyValid = true;
        bool rebarCopyValid = true;
        for (size_t i = 0; i < kCopyBytes; ++i)
        {
            if (rb[i] != 0x11)
                uploadCopyValid = false;
            if (rb[kCopyBytes + i] != 0x3F)
                rebarCopyValid = false;
        }
        const bool copyValid = uploadCopyValid && rebarCopyValid;
        std::printf("  Allocated 4 memory tiers (GPU_ONLY, CPU_TO_GPU_PERSISTENT, CPU_TO_GPU_PERSISTENT_DEVICE [ReBAR request; falls back to UPLOAD if unsupported], GPU_TO_CPU_PERSISTENT).\n");
        if (hasBda)
        {
            std::printf("  ReBAR-requested buffer '%s': size=%zu, mapped=%p, deviceAddr=0x%llX | uploadRoundTrip=%s, rebarRoundTrip=%s\n",
                        rebarReq->GetName().c_str(),
                        rebarReq->Size(),
                        rebarReq->Data(),
                        static_cast<unsigned long long>(rebarReq->GetDeviceAddress()),
                        uploadCopyValid ? "true" : "false",
                        rebarCopyValid ? "true" : "false");
        }
        else
        {
            std::printf("  ReBAR-requested buffer '%s': size=%zu, mapped=%p, deviceAddr=n/a (bufferDeviceAddress unsupported) | uploadRoundTrip=%s, rebarRoundTrip=%s\n",
                        rebarReq->GetName().c_str(),
                        rebarReq->Size(),
                        rebarReq->Data(),
                        uploadCopyValid ? "true" : "false",
                        rebarCopyValid ? "true" : "false");
        }

        bool alignFaultShown = true;
        if (faultMode)
        {
            // Demonstrate non-power-of-two trap in bitmask Align()!
            const size_t bad = RHII.Align(50, 48);
            const size_t exact = ((50 + 48 - 1) / 48) * 48;
            alignFaultShown = bad != exact;
            std::printf("  [FAULT DEMO] RHI::Align(50, 48) with non-Po2 alignment returns %zu (WRONG! exact multiple is %zu).\n",
                        bad, exact);

            const size_t rowPitch = RHII.AlignTextureRowPitch(400);
            if (rowPitch != 400)
            {
                std::printf("  [FAULT DEMO] 100x100 RGBA8 rows are 400 bytes, but this backend needs a row pitch of %zu; "
                            "an unpadded upload shears the image.\n",
                            rowPitch);
            }
            else
            {
                std::printf("  [FAULT DEMO] 100x100 RGBA8 rows are 400 bytes and this backend takes them tightly packed "
                            "(AlignTextureRowPitch(400)=400); the padding trap is DX12-only.\n");
            }
        }

        readback->Unmap();
        rebarReq->Unmap();
        uploadPersist->Unmap();
        Buffer::Destroy(readback);
        Buffer::Destroy(rebarReq);
        Buffer::Destroy(uploadPersist);
        Buffer::Destroy(gpuOnly);
        return copyValid && alignFaultShown ? 0 : 1;
    }

    // ------------------------------------------------------------------------
    // Lab 5: Timeline Semaphore Monotonic Counter & DeletionQueue
    // ------------------------------------------------------------------------
    int RunTimelineDeletionLab(bool faultMode)
    {
        PrintBanner("Lab 5: Timeline Semaphore Sync & Deferred DeletionQueue", faultMode);

        Queue *queue = RHII.GetMainQueue();
        Semaphore *timeline = queue->GetSubmissionsSemaphore();
        const uint64_t beforeVal = timeline->GetValue();

        Buffer *temp = Buffer::Create({
            .size = 512,
            .usage = PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = "LabDeferredBuf",
        });
        const uint64_t oldId = temp->GetUniqueId();

        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        cmd->FillBuffer(temp, 0, 512, 0u);
        cmd->End();
        queue->Submit(1, &cmd, nullptr, nullptr);
        const uint64_t submitted = queue->GetSubmissionCount();

        if (!faultMode)
        {
            // Safe deferred destroy: queue deletor + observable marker for current frame slot, wait GPU, then flush!
            bool deferredMarkerRan = false;
            RHII.SetDeferDestroy(true);
            Buffer::Destroy(temp);
            RHII.AddToDeletionQueue([&]()
                                    { deferredMarkerRan = true; });
            RHII.SetDeferDestroy(false);

            const bool deferredBeforeFlush = !deferredMarkerRan;
            cmd->Wait();
            cmd->Return();
            const uint64_t afterVal = timeline->GetValue();
            const bool timelineOk = (afterVal >= submitted) && (afterVal > beforeVal);

            RHII.FlushDeletionQueue(RHII.GetFrameIndex());
            const bool ranOnFlush = deferredMarkerRan;

            std::printf("  [OK] Timeline semaphore advanced %llu -> %llu (submitted=%llu, timelineOk=%s); buffer id=%llu deferredBeforeFlush=%s, ranOnFlush=%s.\n",
                        static_cast<unsigned long long>(beforeVal),
                        static_cast<unsigned long long>(afterVal),
                        static_cast<unsigned long long>(submitted),
                        timelineOk ? "true" : "false",
                        static_cast<unsigned long long>(oldId),
                        deferredBeforeFlush ? "true" : "false",
                        ranOnFlush ? "true" : "false");
            return (timelineOk && deferredBeforeFlush && ranOnFlush) ? 0 : 1;
        }
        else
        {
            std::printf("  [FAULT] Note why calling Buffer::Destroy(temp) with SetDeferDestroy(false) BEFORE cmd->Wait() is illegal:\n");
            std::printf("          GPU submission %llu is still executing FillBuffer on buffer id=%llu! Waiting cleanly now so we don't crash driver...\n",
                        static_cast<unsigned long long>(submitted),
                        static_cast<unsigned long long>(oldId));
            cmd->Wait();
            cmd->Return();
            const uint64_t afterVal = timeline->GetValue();
            const bool timelineOk = (afterVal >= submitted) && (afterVal > beforeVal);
            Buffer::Destroy(temp);
            std::printf("  [FAULT] Verified timeline semaphore advanced %llu -> %llu (submitted=%llu, timelineOk=%s) before safe cleanup.\n",
                        static_cast<unsigned long long>(beforeVal),
                        static_cast<unsigned long long>(afterVal),
                        static_cast<unsigned long long>(submitted),
                        timelineOk ? "true" : "false");
            return timelineOk ? 0 : 1;
        }
    }

    // ------------------------------------------------------------------------
    // Lab 6: Buffer Replacement & Stale Descriptor ID Audit (DX12 DEVICE_HUNG model)
    // ------------------------------------------------------------------------
    int RunDescriptorRebindLab(bool faultMode)
    {
        PrintBanner("Lab 6: Buffer Growth Replacement & UniqueId Stale-Descriptor Audit", faultMode);

        DescriptorBindingInfo bindingInfo{};
        bindingInfo.binding = 0;
        bindingInfo.count = 1;
        bindingInfo.dxRegister = 0;
        bindingInfo.dxSpace = 0;
        bindingInfo.type = PE_DESCRIPTOR_TYPE_BYTE_ADDRESS_BUFFER;
        bindingInfo.name = "lab_lights_storage";
        Descriptor *desc = Descriptor::Create({bindingInfo}, PE_SHADER_STAGE_COMPUTE, false, "LabLightsDescriptor");

        Buffer *lightStorage = Buffer::Create({
            .size = 1024,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT,
            .name = "LabLightsStorage_1KB",
        });
        const uint64_t boundId = lightStorage->GetUniqueId();
        const void *oldAddr = static_cast<const void *>(lightStorage);

        // Bind initial 1 KB buffer (explicit size range) into the real RHI Descriptor and commit Update()
        const uint64_t oldSize = lightStorage->Size();
        desc->SetBuffer(0, lightStorage, 0, oldSize);
        desc->Update();

        // Verify the initial committed binding while the 1 KB buffer is still live
        const auto &initBound = desc->GetBoundResources();
        const bool initialBoundOk = !initBound.empty() && !initBound[0].buffers.empty() &&
                                    initBound[0].buffers[0] == lightStorage &&
                                    initBound[0].buffers[0]->GetUniqueId() == boundId &&
                                    !initBound[0].ranges.empty() && initBound[0].ranges[0] == oldSize;

        // Simulate Scene::UpdateLights doubling capacity by destroying & recreating!
        Buffer::Destroy(lightStorage);
        lightStorage = Buffer::Create({
            .size = 2048,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT,
            .name = "LabLightsStorage_2KB",
        });
        const uint64_t newId = lightStorage->GetUniqueId();
        const uint64_t newSize = lightStorage->Size();
        const void *newAddr = static_cast<const void *>(lightStorage);

        std::printf("  Initial descriptor commit verified=%s (size=%llu)\n",
                    initialBoundOk ? "true" : "false",
                    static_cast<unsigned long long>(oldSize));
        std::printf("  Old buffer: addr=%p uniqueId=%llu size=%llu\n",
                    oldAddr, static_cast<unsigned long long>(boundId), static_cast<unsigned long long>(oldSize));
        std::printf("  New buffer: addr=%p uniqueId=%llu size=%llu (sameAddr=%s, idChanged=%s)\n",
                    newAddr,
                    static_cast<unsigned long long>(newId),
                    static_cast<unsigned long long>(newSize),
                    oldAddr == newAddr ? "YES (ABA POINTER REUSE!)" : "no",
                    boundId != newId ? "YES" : "no");

        bool descriptorRefreshed = false;
        bool descriptorStillStale = false;
        if (!faultMode)
        {
            if (boundId != newId)
            {
                desc->SetBuffer(0, lightStorage, 0, newSize);
                desc->Update();
                const auto &bound = desc->GetBoundResources();
                descriptorRefreshed = !bound.empty() && !bound[0].buffers.empty() &&
                                      bound[0].buffers[0] == lightStorage &&
                                      bound[0].buffers[0]->GetUniqueId() == newId &&
                                      !bound[0].ranges.empty() && bound[0].ranges[0] == newSize;
                std::printf("  [OK] Detected uniqueId change (%llu -> %llu) -> real Descriptor::SetBuffer() + Update() refreshed=%s (range=%llu)!\n",
                            static_cast<unsigned long long>(boundId),
                            static_cast<unsigned long long>(newId),
                            descriptorRefreshed ? "true" : "false",
                            static_cast<unsigned long long>(newSize));
            }
        }
        else
        {
            // Deliberately skip Descriptor::SetBuffer() / Update() (do NOT submit stale descriptor or dereference old pointer!)
            const auto &stale = desc->GetBoundResources();
            const void *recordedPtr = (!stale.empty() && !stale[0].buffers.empty())
                                          ? static_cast<const void *>(stale[0].buffers[0])
                                          : nullptr;
            const uint64_t recordedRange = (!stale.empty() && !stale[0].ranges.empty())
                                               ? stale[0].ranges[0]
                                               : 0;
            descriptorStillStale = (recordedPtr == oldAddr && recordedRange == oldSize && recordedRange != newSize);
            std::printf("  [FAULT] Skipped Descriptor::SetBuffer() + Update() after buffer replacement!\n");
            std::printf("          Real Descriptor still records old slot (addr=%p, range=%llu) while live buffer is id=%llu (size=%llu); staleVerified=%s.\n",
                        recordedPtr,
                        static_cast<unsigned long long>(recordedRange),
                        static_cast<unsigned long long>(newId),
                        static_cast<unsigned long long>(newSize),
                        descriptorStillStale ? "true" : "false");
            std::printf("          Submitting a draw/dispatch with this stale descriptor causes DX12 DEVICE_HUNG (TDR).\n");
        }

        Descriptor::Destroy(desc);
        Buffer::Destroy(lightStorage);
        if (!faultMode)
            return (initialBoundOk && boundId != newId && descriptorRefreshed) ? 0 : 1;
        return (initialBoundOk && boundId != newId && descriptorStillStale) ? 0 : 1;
    }
} // namespace

int main(int argc, char *argv[])
{
    pe::Log::Init();
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    const std::vector<std::string> validLabs = {
        "all",
        "rendergraph-hazard",
        "barrier-uav",
        "staging-bucketing",
        "memory-rebar",
        "timeline-deletion",
        "descriptor-rebind",
    };

    std::string lab = "all";
    std::string mode = "ok";
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--lab")
        {
            if (i + 1 >= argc)
            {
                std::fprintf(stderr, "Missing value for --lab\n");
                return 2;
            }
            lab = argv[++i];
        }
        else if (arg == "--mode")
        {
            if (i + 1 >= argc)
            {
                std::fprintf(stderr, "Missing value for --mode\n");
                return 2;
            }
            mode = argv[++i];
        }
    }

    const bool labValid = std::find(validLabs.begin(), validLabs.end(), lab) != validLabs.end();
    const bool modeValid = (mode == "ok" || mode == "fault");
    if (!labValid || !modeValid)
    {
        std::fprintf(stderr,
                     "Invalid CLI argument(s): --lab '%s', --mode '%s'\n"
                     "Valid --lab values: all, rendergraph-hazard, barrier-uav, staging-bucketing, memory-rebar, timeline-deletion, descriptor-rebind\n"
                     "Valid --mode values: ok, fault\n",
                     lab.c_str(),
                     mode.c_str());
        return 2;
    }
    const bool faultMode = (mode == "fault");

    const GraphicsApiSelection apiSelection = ResolveGraphicsApi(argc, argv, nullptr, false);
    if (!apiSelection.Succeeded())
    {
        std::fprintf(stderr, "%s\n", apiSelection.error.c_str());
        return 1;
    }
    const PeGraphicsApi api = apiSelection.api;

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) < 0)
    {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    uint32_t windowFlags = SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN;
    if (api == PE_GRAPHICS_API_DX12)
        windowFlags &= ~SDL_WINDOW_VULKAN;
    SDL_Window *window = SDL_CreateWindow("PhasmaRhiRefresherLab",
                                          SDL_WINDOWPOS_UNDEFINED,
                                          SDL_WINDOWPOS_UNDEFINED,
                                          64,
                                          64,
                                          windowFlags);
    if (!window)
    {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    EventSystem::Init();
    RHII.Init(window, api);
    RHII.InitSwapchain();

    int failures = 0;
    int unverified = 0;
    auto runInt = [&](const char *name, auto fn)
    {
        if (lab == "all" || lab == name)
            failures += fn(faultMode);
    };
    auto runOutcome = [&](const char *name, auto fn)
    {
        if (lab == "all" || lab == name)
        {
            const LabOutcome outcome = fn(faultMode);
            if (outcome == LabOutcome::Fail)
                ++failures;
            else if (outcome == LabOutcome::Unverified)
                ++unverified;
        }
    };

    runInt("rendergraph-hazard", RunRenderGraphHazardLab);
    runOutcome("barrier-uav", RunBarrierUavLab);
    runInt("staging-bucketing", RunStagingBucketingLab);
    runInt("memory-rebar", RunMemoryRebarLab);
    runInt("timeline-deletion", RunTimelineDeletionLab);
    runInt("descriptor-rebind", RunDescriptorRebindLab);

    RHII.WaitDeviceIdle();
    RHII.Destroy();
    SDL_DestroyWindow(window);
    SDL_Quit();

    const char *status = failures > 0 ? "FAIL" : (unverified > 0 ? "UNVERIFIED" : "PASS");
    std::printf("\n[RhiFaultLab] Finished (%s): %d failure(s), %d unverified\n",
                status, failures, unverified);
    if (failures > 0)
        return 1;
    if (unverified > 0)
        return 3; // Exit 3 distinguishes unverified fault-diagnostic runs from PASS (0) and FAIL (1)
    return 0;
}
