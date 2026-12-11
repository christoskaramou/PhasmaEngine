// Module 4: Synchronization, Barriers, Hazards & RenderGraph Columns
window.PE_MODULES.push({
  id: 'm4-sync-rendergraph',
  title: 'Synchronization, Barriers & RenderGraph',
  shortTitle: 'Sync & RenderGraph',
  summary: 'Timeline semaphores vs ID3D12Fence, Win32 thread_local wait events, VK_KHR_synchronization2, barrier batching & UAV coalescing rules, DX12/Dozen present-stage quirks, and RenderGraph::Compile hazard checks.',
  focusTags: ['Sync', 'Vulkan', 'DX12', 'RenderGraph', 'Barriers', 'AI-Trap'],
  questions: [
    {
      id: 'm4-q1',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'Sync', 'C++'],
      prompt: 'Look at `Dx12WaitFence` in `Dx12SemaphoreImpl.cpp`: why does it allocate a `thread_local ThreadFenceEvent` (one Win32 `HANDLE` per waiting thread) AND loop `while (fence->GetCompletedValue() < value)` instead of sharing one global auto-reset event on `Dx12SemaphoreImpl`?',
      options: [
        'Because `CreateEvent` fails if called on the main thread.',
        'Because with a shared auto-reset Win32 event, a waiter registered for fence value `5` waking up steals the signal or wakes a waiter waiting for value `10`; a per-thread event + re-checking `GetCompletedValue() < value` after every wake guarantees no lost or premature wakeups (and `UINT64_MAX` on device removal exits cleanly)!',
        'Because `ID3D12Fence::SetEventOnCompletion` only works once per process.',
        'Because Win32 events cannot be waited on with `INFINITE`.'
      ],
      answer: 1,
      explanation: 'Multi-threaded waiting on a single `ID3D12Fence` is a notorious Win32/DX12 pitfall! If Thread A registers `SetEventOnCompletion(5, sharedEvt)` and Thread B registers `SetEventOnCompletion(10, sharedEvt)`, when the GPU hits `5`, `sharedEvt` signals and can wake Thread B early! Using a `thread_local` auto-reset event plus a `while (fence->GetCompletedValue() < value)` loop makes multi-threaded fence waits 100% airtight. And bonus DX12 trivia: after `DXGI_ERROR_DEVICE_REMOVED`, `GetCompletedValue()` returns `UINT64_MAX`, so the loop terminates instead of deadlocking forever!',
      pseudocode: `Dx12WaitFence(fence, targetValue, timeoutMs):
  thread_local HANDLE evt = CreateEvent(autoReset)
  while fence->GetCompletedValue() < targetValue:   // note: returns UINT64_MAX on TDR -> exits!
      fence->SetEventOnCompletion(targetValue, evt)
      if WaitForSingleObject(evt, timeoutMs) != WAIT_OBJECT_0:
          return fence->GetCompletedValue() >= targetValue
  return true`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12SemaphoreImpl.cpp:33-53
// One event per waiting thread: a shared auto-reset event lets a lower fence value wake a
// waiter registered for a higher one. Re-check after every wake so a stale registration
// (timed-out wait) can only cost a spurious loop iteration, never an early return.
// GetCompletedValue() reports UINT64_MAX after device removal, which ends the wait.
thread_local ThreadFenceEvent event;
// ...
while (fence->GetCompletedValue() < value)
{
    HRESULT hr = fence->SetEventOnCompletion(value, event.handle);
    // ...
    if (WaitForSingleObject(event.handle, timeoutMs) != WAIT_OBJECT_0)
        return fence->GetCompletedValue() >= value;
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12SemaphoreImpl.cpp', symbol: 'Dx12WaitFence', line: 33 }
      ],
      liveLab: 'cpp-timeline-deletion',
      aiTrap: 'Almost every AI DX12 fence wrapper stores ONE `HANDLE m_fenceEvent` as a member of the Fence class and does `if (GetCompletedValue() < val) { SetEventOnCompletion(...); WaitForSingleObject(...); }` (an `if`, not `while`, on a shared event) — subtly breaking under multi-threaded waits or timed-out retries!'
    },
    {
      id: 'm4-q2',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Sync'],
      prompt: 'Inspect the 4-panel visual artifact guide below. Which panel is caused by omitting a **UAV / Compute-to-Fragment memory barrier** between a compute shader writing a storage buffer/image and a pixel shader reading it?',
      image: 'assets/barrier-hazards.png',
      imageCaption: 'GPU Artifact Field Guide: 4 classic rendering bugs caused by synchronization, occlusion, and format errors',
      options: [
        'Panel 1 (Top-Left): Corrupted rainbow/black tile blocks from reading partially written / un-flushed compute output.',
        'Panel 2 (Top-Right): Shadow striping from reading depth before shadow writes complete.',
        'Panel 3 (Bottom-Left): Missing stone pillar from stale Hi-Z occlusion culling.',
        'Panel 4 (Bottom-Right): Washed-out milky scene from missing sRGB decode view.'
      ],
      answer: 0,
      explanation: 'Recognizing GPU failure modes visually saves hours in RenderDoc/PIX! Panel 1 shows classic compute-to-fragment RAW race corruption (blocky/rainbow tile artifacts where compute warps haven’t flushed L2 or finished writing when pixel warps read the tile list/UAV). Panel 2 shows shadow depth RAW race; Panel 3 shows stale Hi-Z false occlusion; Panel 4 shows linear-vs-sRGB gamma mismatch.',
      pseudocode: `Compute Pass writes UAV (e.g., Forward+ tile buffer / GI texture)
--> MUST emit Memory/Buffer/Image Barrier:
    VK:   VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT / VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
       -> VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT / VK_ACCESS_2_SHADER_READ_BIT
    DX12: D3D12_RESOURCE_STATE_UNORDERED_ACCESS -> D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
Pixel Pass reads resource cleanly!`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp', symbol: 'Buffer_Barrier_Vulkan', line: 187 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'ToD3D12BufferState', line: 110 }
      ],
      labLink: 'barrier',
      liveLab: 'cpp-barrier-uav',
      aiTrap: 'AI assumes "both passes are on the same graphics queue so they run sequentially" — on modern GPUs, compute dispatches and fragment waves overlap aggressively and L1/L2 caches require explicit barrier flushes.'
    },
    {
      id: 'm4-q3',
      type: 'code-audit',
      difficulty: 'boss',
      tags: ['DX12', 'Sync', 'AI-Trap'],
      prompt: 'Look at this AI-written DX12 barrier coalescer meant to merge consecutive transitions on the same resource inside a batch. Click the buggy line(s) that would silently break Compute→Compute UAV synchronization!',
      codeLines: [
        'bool CoalesceTransition(std::vector<D3D12_RESOURCE_BARRIER> &batch, ID3D12Resource *res, D3D12_RESOURCE_STATES after) {',
        '    for (auto it = batch.rbegin(); it != batch.rend(); ++it) {',
        '        if (it->Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) continue;',
        '        if (it->Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && it->Transition.pResource == res) {',
        '            it->Transition.StateAfter = after;',
        '            return true;',
        '        }',
        '    }',
        '    return false;',
        '}'
      ],
      bugLines: [3],
      options: [
        'Line 3 uses `continue;` instead of `return false;` when encountering a `D3D12_RESOURCE_BARRIER_TYPE_UAV` for that resource (or global `pResource == nullptr`)! Crossing a UAV barrier merges a transition from BEFORE the UAV barrier with one AFTER it, violating barrier ordering!',
        'Line 2 should iterate forward with `begin()` instead of `rbegin()`.',
        'Line 5 cannot mutate `StateAfter`.',
        'Line 4 must also check `StateBefore != after`.'
      ],
      answer: 0,
      explanation: 'Look at PE’s exact implementation in `Dx12CommandBufferImpl.cpp:186-188`: when walking backward through the pending barrier batch, if it hits a `D3D12_RESOURCE_BARRIER_TYPE_UAV` targeting `resource` (or `pResource == nullptr`, which is a global UAV barrier!), it MUST `return false;` immediately and NEVER coalesce transitions across it! Also note: if coalescing produces `StateBefore == StateAfter`, PE erases the redundant no-op transition (because DX12 validation forbids `StateBefore == StateAfter`!).',
      pseudocode: `for rb in reverse(batch):
  if rb.Type == UAV && (rb.UAV.pResource == null || rb.UAV.pResource == res):
      return false  // HARD STOP! Never merge across a UAV sync point!
  if rb.Type == TRANSITION && rb.pResource == res:
      rb.StateAfter = after
      if rb.StateBefore == rb.StateAfter: batch.erase(rb)  // DX12 forbids no-op transitions!
      return true`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp:183-206
for (auto it = batch.rbegin(); it != batch.rend(); ++it)
{
    D3D12_RESOURCE_BARRIER &rb = *it;
    if (rb.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV &&
        (!rb.UAV.pResource || rb.UAV.pResource == resource))
        return false;
    // ...
    rb.Transition.StateAfter = after;
    if (rb.Transition.StateBefore == rb.Transition.StateAfter)
    {
        auto eraseIt = it.base();
        --eraseIt;
        batch.erase(eraseIt);
    }
    // ...
    return true;
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'CoalescePendingTransition', line: 174 }
      ],
      labLink: 'barrier',
      aiTrap: 'AI barrier batchers either forget that DX12 rejects `StateBefore == StateAfter` transitions (validation error!) OR blindly coalesce past UAV barriers.'
    },
    {
      id: 'm4-q4',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'Sync'],
      prompt: 'In `VulkanBufferImpl.cpp` (`Buffer_Barrier_Vulkan`), PE skips emitting a barrier when `requestRead && previousRead && sameState`. Why is skipping **Write → Write** or **Write → Read** when `sameState` is true (e.g. `PE_STAGE_COMPUTE_SHADER / PE_ACCESS_SHADER_STORAGE_WRITE` → `PE_STAGE_COMPUTE_SHADER / PE_ACCESS_SHADER_STORAGE_WRITE`) CATASTROPHIC?',
      options: [
        'It is actually fine to skip Write→Write if the stage is the same.',
        'Because Read→Read has no data hazard, whereas Write→Write (WAW) and Write→Read (RAW) within the SAME stage/access (like compute mip N writing a UAV before compute mip N+1 reads/writes it) still require an execution + memory barrier to order waves and flush/invalidate L1/L2 caches!',
        'Because Vulkan forbids two compute shaders from using the same buffer.',
        'Because `sameState` only applies to images, not buffers.'
      ],
      answer: 1,
      explanation: 'Always classify hazards: **RAR** (Read-After-Read) = safe to skip if no layout/state change. **RAW** (Read-After-Write), **WAW** (Write-After-Write), and **WAR** (Write-After-Read) = NEVER safe to skip just because `srcStage == dstStage`! Look at `Buffer_Barrier_Vulkan`: it explicitly checks `requestRead && previousRead && sameState` so writes are NEVER elided.',
      pseudocode: `RAR (Read -> Read, same layout/state): SAFE TO SKIP!
RAW (Write -> Read): MUST EMIT MEMORY BARRIER (flush + invalidate)!
WAW (Write -> Write): MUST EMIT MEMORY BARRIER (prevent out-of-order overwrite)!
WAR (Read -> Write): MUST EMIT EXECUTION BARRIER (finish read before overwrite)!`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp:195-201
bool requestRead = IsReadOnlyAccess(info.accessMask);
bool previousRead = IsReadOnlyAccess(trackInfo.accessMask);
bool sameState = trackInfo.stageMask == info.stageMask &&
                 trackInfo.accessMask == info.accessMask &&
                 trackInfo.queueFamilyIndex == info.queueFamilyIndex;
if (requestRead && previousRead && sameState)
    return;`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp', symbol: 'Buffer_Barrier_Vulkan', line: 187 }
      ],
      labLink: 'barrier',
      liveLab: 'cpp-barrier-uav',
      aiTrap: 'AI writes `if (currentState == newState) return;` in RHI barrier wrappers — that one line silently deletes EVERY compute-to-compute UAV barrier (where both before & after are `UNORDERED_ACCESS` / `GENERAL`)!'
    },
    {
      id: 'm4-q5',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'Sync'],
      prompt: 'Look at `Dx12CommandBufferImpl.cpp::PushBufferTransition`: when a `DEFAULT` buffer is already in a read-only state like `D3D12_RESOURCE_STATE_INDEX_BUFFER` and a new barrier requests another read-only state like `D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER`, what does PE do?',
      options: [
        'It throws an error because a buffer can only have one state bit.',
        'It OR-combines the read-only states (`after = before | requested`) so the buffer can be read simultaneously in both roles without bouncing transitions back and forth!',
        'It transitions through `D3D12_RESOURCE_STATE_COMMON` first.',
        'It ignores the second request.'
      ],
      answer: 1,
      explanation: 'In DX12 legacy resource barriers, **write states** (the `D3D12_RESOURCE_STATE_` values like `COPY_DEST`, `UNORDERED_ACCESS`, `RENDER_TARGET`, `DEPTH_WRITE`) are mutually exclusive and cannot be combined with any other bit. **Read-only states** (`VERTEX_AND_CONSTANT_BUFFER`, `INDEX_BUFFER`, `NON_PIXEL_SHADER_RESOURCE`, `PIXEL_SHADER_RESOURCE`, `INDIRECT_ARGUMENT`, `COPY_SOURCE`) CAN be bit-OR’d together! Notice PE’s `IsReadOnlyBufferState()` guard and `after = before | requested` — super handy when one arena buffer holds vertices, indices, and SRV data simultaneously.',
      pseudocode: `if IsReadOnly(before) && IsReadOnly(requested) && before != COMMON && requested != COMMON:
    after = before | requested  // e.g. INDEX_BUFFER | VERTEX_AND_CONSTANT_BUFFER!`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp:223-229
if (before != D3D12_RESOURCE_STATE_COMMON &&
    requested != D3D12_RESOURCE_STATE_COMMON &&
    IsReadOnlyBufferState(before) &&
    IsReadOnlyBufferState(requested)) {
    after = before | requested;
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'IsReadOnlyBufferState / PushBufferTransition', line: 95 }
      ],
      aiTrap: 'AI tries to OR `D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_GENERIC_READ` (strictly illegal in DX12 — write states cannot combine with read states!) OR forgets to combine read states when a mega-buffer is bound as both vertex buffer and SRV.'
    },
    {
      id: 'm4-q6',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'Sync'],
      prompt: 'Look at `NormalizeImageBarrierForBackend` in `Command.cpp`: why does PE rewrite `stageFlags = PE_STAGE_NONE` to `PE_STAGE_ALL_COMMANDS` when transitioning to `PE_IMAGE_LAYOUT_PRESENT_SRC` on DX12 or Mesa Dozen (Vulkan-over-D3D12)?',
      options: [
        'Because `PE_STAGE_NONE` is invalid in Vulkan `sync2` for present transitions.',
        'In Vulkan `sync2`, transitioning to `PRESENT_SRC_KHR` with `dstStageMask = NONE, dstAccessMask = NONE` is actually ideal (the semaphore in `vkQueuePresentKHR` handles visibility), but DX12 and Mesa Dozen reject `PE_STAGE_NONE` on present transitions, so PE normalizes it centrally at the `CommandBuffer` choke point!',
        'Because `PRESENT_SRC` is a compute stage on DX12.',
        'Because `PE_STAGE_ALL_COMMANDS` disables synchronization.'
      ],
      answer: 1,
      explanation: 'In pure Vulkan `VK_KHR_synchronization2`, `dstStageMask = VK_PIPELINE_STAGE_2_NONE` on a present transition avoids stalling any subsequent queue work (since `vkQueuePresentKHR` waits on the submit semaphore anyway). Fixing the DX12/Dozen quirk once in `NormalizeImageBarrierForBackend` keeps callers backend-agnostic!',
      pseudocode: `if layout == PE_IMAGE_LAYOUT_PRESENT_SRC && stageFlags == PE_STAGE_NONE
   && (RHII.GetApi() == PE_GRAPHICS_API_DX12 || RHII.UsesDozenVulkan()):
    stageFlags = PE_STAGE_ALL_COMMANDS`,
      realCode: `// Phasma/Core/Code/API/Command.cpp:26-37
if (normalized.layout == PE_IMAGE_LAYOUT_PRESENT_SRC &&
    normalized.stageFlags == PE_STAGE_NONE &&
    (RHII.GetApi() == PE_GRAPHICS_API_DX12 || RHII.UsesDozenVulkan())) {
    // DX12 and Dozen reject PE_STAGE_NONE on present transitions.
    normalized.stageFlags = PE_STAGE_ALL_COMMANDS;
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'NormalizeImageBarrierForBackend', line: 26 }
      ],
      aiTrap: 'AI puts `NONE` on every present transition without testing DX12 or the Dozen translation layer, both of which reject `PE_STAGE_NONE` there.'
    },
    {
      id: 'm4-q7',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'RenderGraph', 'Sync'],
      prompt: 'In `RenderGraph.cpp`, what happens when two passes are given the **exact same `order` number** (for example, `ForwardPlusLightCulling` and `VirtualShadowMap` both have `order = 450`)?',
      options: [
        '`RenderGraph::Compile` throws a fatal duplicate-order error.',
        'They form a **column**: `RenderGraph::Execute` issues all their input barriers together as ONE deduplicated batch, then records the passes in `pass.id` order — AND `Compile` flags a problem if two passes in the same column touch a shared resource that either one writes!',
        'They execute on separate CPU threads automatically.',
        'Only the second pass runs.'
      ],
      answer: 1,
      explanation: 'Columns let independent passes (like `SSAO`/`GTAO` at `400`, or `ForwardPlusLightCulling`/`VirtualShadowMap` at `450`) share a single batched pipeline barrier instead of paying back-to-back GPU sync bubbles! Because all input barriers for the column fire UP FRONT before any pass in the column runs, two passes in the same column MUST NOT have a producer→consumer dependency on each other.',
      pseudocode: `Column (all passes with equal order, e.g. 450):
  1. Deduplicate & emit ALL column input barriers as ONE batch!
  2. Record Pass A (pass.id order)
  3. Record Pass B (pass.id order)
Compile() check: ERROR if A and B share a resource & either writes it!`,
      realCode: `// Phasma/Core/Code/API/RenderGraph.h:66-67, 87-88
// Passes with equal order form a column: they must not depend on each other, so the graph
// issues their input barriers as one batch and records them in pass-id order.
// Found by Compile: a read with no earlier writer, two passes of one column sharing a resource that
// one of them writes, or a pass sampling an image it renders into.`,
      refs: [
        { file: 'Phasma/Core/Code/API/RenderGraph.h', symbol: 'RenderGraph::Pass / Problem', line: 68 },
        { file: 'Phasma/Core/Code/API/RenderGraph.cpp', symbol: 'RenderGraph::Compile', line: 132 }
      ],
      labLink: 'rg',
      liveLab: 'cpp-rendergraph-hazard',
      aiTrap: 'AI assigns two dependent passes (like `Depth` and `DepthPyramid`) the same sort order assuming "they run in registration order anyway" — missing that batched column barriers fire BEFORE `Depth` writes!'
    },
    {
      id: 'm4-q8',
      type: 'multi-select',
      difficulty: 'deep',
      tags: ['RenderGraph', 'Sync'],
      prompt: 'Which of the following statements about PhasmaEngine’s `RenderGraph` (`RenderGraph.h` / `RenderGraph.cpp` / `rendering.md`) are TRUE?',
      options: [
        '`RGBuilder::ReadBuffer` / `WriteBuffer` record ordering for `Compile()` hazard checks ONLY — they emit NO GPU buffer barriers (passes record their own explicit buffer barriers).',
        'A pass declaring `ReadCompute(img, /*crossFrameHistory=*/true)` is allowed to read last frame’s image BEFORE this frame’s writer overwrites it, and `Compile()` flags a problem if a writer ran EARLIER in the same frame.',
        'An attachment declared with `OutputColor(img, /*loads=*/true)` or `OutputDepth(img, /*loads=*/true)` orders the pass after an earlier writer without emitting an extra barrier.',
        '`RenderGraph::Compile` automatically re-orders broken passes to fix dependency bugs without logging warnings.'
      ],
      answers: [0, 1, 2],
      explanation: 'PE’s `RenderGraph` sorts by `(order, id)` — it does NOT silently invent arbitrary topological reorders! Instead, `Compile()` validates dependencies (images, `ReadBuffer`/`WriteBuffer`, attachment `loads`, `crossFrameHistory`, same-column conflicts, sampling own render target), logs `[RenderGraph]` warnings, and `SceneRendererCore` falls back to the default pass order if saved custom orders introduce problems.',
      pseudocode: `RGBuilder::ReadBuffer / WriteBuffer -> validation ordering ONLY (pass owns GPU barrier)
RGBuilder::ReadCompute(img, crossFrameHistory=true) -> must run BEFORE this frame's writer!
RGBuilder::OutputDepth(img, loads=true) -> orders after earlier writer (e.g. DepthLate after Depth)`,
      realCode: `// Phasma/Core/Code/API/RenderGraph.h:42-46
// Ordering only: no barrier is issued (passes record their own buffer barriers). Lets the
// graph see GPU buffer hand-offs (cull draw lists, Forward+ tiles, particles) when it
// checks that every read has an earlier writer.
void ReadBuffer(Buffer *buffer);
void WriteBuffer(Buffer *buffer);`,
      refs: [
        { file: 'Phasma/Core/Code/API/RenderGraph.h', symbol: 'RGBuilder', line: 22 },
        { file: 'Phasma/Core/Code/API/RenderGraph.cpp', symbol: 'RenderGraph::Compile', line: 132 }
      ],
      labLink: 'rg',
      liveLab: 'scene-rendergraph-order',
      aiTrap: 'AI assumes calling `RGBuilder::ReadBuffer(buf)` automatically emits a DX12/Vulkan buffer barrier — leaving a real GPU RAW hazard when the pass skips `cmd->BufferBarrier(...)`!'
    },
    {
      id: 'm4-q9',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'Sync'],
      prompt: 'Look at `VulkanQueueImpl::Submit`: why does PE signal the queue’s monotonic `m_submissionsSemaphore` with `stageMask = vk::PipelineStageFlagBits2::eBottomOfPipe` (under `VK_KHR_synchronization2`)?',
      options: [
        'So the CPU wakes up before the fragment shader finishes.',
        '`eBottomOfPipe` (or `eAllCommands`) ensures the timeline semaphore value is NOT signaled until ALL commands in that submission (graphics, compute, transfer, depth/color writes) have completely finished executing on the GPU — so once a CPU wait for that value returns (`CommandBuffer::Wait()`), the command buffer can be reused and deferred deletions (`RHI::FlushDeletionQueue`) can run safely!',
        'Because `eBottomOfPipe` is the only stage legal on a timeline semaphore.',
        'Because `eTopOfPipe` waits longer than `eBottomOfPipe`.'
      ],
      answer: 1,
      explanation: 'A signal semaphore’s `stageMask` defines which prior work must complete before the semaphore signals. Using `eBottomOfPipe` / `eAllCommands` guarantees that when CPU `Wait(submissionValue)` returns, EVERY stage of every command buffer in that submit is done — safe to reset command buffers, free staging buffers, and run `DeletionQueue::Flush()`.',
      pseudocode: `signalInfo.semaphore = m_submissionsSemaphore
signalInfo.stageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT
signalInfo.value     = submissionValue // CPU Wait(submissionValue) == full submit complete!`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanQueueImpl.cpp:81-88
if (submissionsSemaphore) {
    vk::SemaphoreSubmitInfo info{};
    info.semaphore = GetVulkanSemaphore(submissionsSemaphore);
    info.stageMask = vk::PipelineStageFlagBits2::eBottomOfPipe;
    info.value = submissionValue;
    signalSemaphoreSubmitInfos.push_back(info);
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanQueueImpl.cpp', symbol: 'VulkanQueueImpl::Submit', line: 49 }
      ],
      labLink: 'swimlane',
      aiTrap: 'AI puts `VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT` on a signal semaphore thinking "top means everything" — `TOP_OF_PIPE` signals BEFORE any work runs, causing instant use-after-free when the CPU resets the command buffer!'
    },
    {
      id: 'm4-q10',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'Sync'],
      prompt: 'When `RHII.GetCaps().sync2` is `false` (legacy Vulkan `vkQueueSubmit`), look at lines 156–163 of `VulkanQueueImpl.cpp`. Why does PE push dummy `0` values into `waitValues` / `signalValues` for binary semaphores alongside the real `submissionValue` for the timeline semaphore?',
      options: [
        'Because binary semaphores use timeline value `0` to reset.',
        'Because the Vulkan spec requires `VkTimelineSemaphoreSubmitInfo::signalSemaphoreValueCount` to equal `VkSubmitInfo::signalSemaphoreCount` whenever any element of `pSignalSemaphores` is a timeline semaphore (VUID-VkSubmitInfo-pNext-03241) — binary semaphore slots must still occupy matching indices (their value is ignored)!',
        'To avoid `std::vector` resizing.',
        'Because legacy Vulkan requires at least 2 semaphores per submit.'
      ],
      answer: 1,
      explanation: 'Classic Vulkan legacy `pNext` gotcha! `VkTimelineSemaphoreSubmitInfo` is a parallel array indexed identically to `VkSubmitInfo::pSignalSemaphores`. If you have 1 binary semaphore (`submitSem`) + 1 timeline semaphore (`m_submissionsSemaphore`), `signalValues` MUST have 2 entries: `[0, submissionValue]`. With `VK_KHR_synchronization2` (`vkQueueSubmit2`), each `VkSemaphoreSubmitInfo` carries its own `.value` field cleanly!',
      pseudocode: `Legacy vkQueueSubmit with [binarySem, timelineSem]:
  pSignalSemaphores    = [binarySem, timelineSem]
  pSignalSemaphoreValues = [0 (ignored), submissionValue]  // MUST match length!`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanQueueImpl.cpp:134-144, 156-163
if (signal)
{
    signalSemaphores.push_back(GetVulkanSemaphore(signal));
    signalValues.push_back(0);
}

if (submissionsSemaphore)
{
    signalSemaphores.push_back(GetVulkanSemaphore(submissionsSemaphore));
    signalValues.push_back(submissionValue);
}
// ...
vk::TimelineSemaphoreSubmitInfo timelineInfo{};
// ...
timelineInfo.signalSemaphoreValueCount = static_cast<uint32_t>(signalValues.size());
timelineInfo.pSignalSemaphoreValues = signalValues.data();

vk::SubmitInfo si{};
si.pNext = (!waitValues.empty() || !signalValues.empty()) ? &timelineInfo : nullptr;`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanQueueImpl.cpp', symbol: 'VulkanQueueImpl::Submit (legacy path)', line: 49 }
      ],
      aiTrap: 'AI puts ONLY `[submissionValue]` (length 1) into `VkTimelineSemaphoreSubmitInfo` when submitting 1 binary + 1 timeline semaphore — which fails Vulkan validation (VUID-VkSubmitInfo-pNext-03241: `signalSemaphoreValueCount` must equal `signalSemaphoreCount`).'
    },
    {
      id: 'm4-q11',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'Sync'],
      prompt: 'Look at `CommandBuffer::FixupLoadOpAttachmentWriteAccess()` in `Command.cpp:113`. Why does PE overwrite the tracked `accessMask` of an attachment with `PE_LOAD_OP_LOAD` to `PE_ACCESS_COLOR_ATTACHMENT_WRITE` or `PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE`?',
      options: [
        'Because `PE_LOAD_OP_LOAD` clears the attachment.',
        'Because a pass that LOADs an attachment (e.g., `DepthLate` loading `depthStencil`, or `BloomV` loading `hdrDisplay`) also WRITES into it during the pass — updating tracked `accessMask` to `*_WRITE` ensures the NEXT pass’s barrier knows caches are dirty and must flush writes before reading!',
        'Because Vulkan forbids reading an attachment with `PE_LOAD_OP_LOAD`.',
        'Because `LOAD_OP_LOAD` only exists on WebGPU.'
      ],
      answer: 1,
      explanation: 'Suppose Pass 1 renders `depthStencil`, Pass 2 reads it as a texture, or Pass 2 starts with `LOAD_OP_LOAD` (which only required READ access going in) and then writes new pixels/depth during the pass. If the image’s tracked `accessMask` stayed READ-only after Pass 2 ended, Pass 3’s barrier optimization could think the image was never modified and skip flushing! Fixing up the tracked `accessMask` to `*_WRITE` keeps subsequent barriers sound.',
      pseudocode: `// Pass starts with LOAD_OP_LOAD on depth/color target -> pass writes new pixels!
// FixupLoadOpAttachmentWriteAccess():
//   tracked.accessMask = hasDepth ? PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE : PE_ACCESS_COLOR_ATTACHMENT_WRITE
// -> Next consumer sees dirty WRITE and flushes caches!`,
      realCode: `// Phasma/Core/Code/API/Command.cpp:113-127
void CommandBuffer::FixupLoadOpAttachmentWriteAccess() {
    for (uint32_t i = 0; i < m_attachmentCount; ++i) {
        const Attachment &att = m_attachments[i];
        if (att.loadOp != PE_LOAD_OP_LOAD || !att.image) continue;
        ImageTrackInfo info = att.image->GetCurrentInfo(0, 0);
        info.accessMask = PeFormatHasDepthOrStencil(att.image->GetFormat())
                              ? PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE
                              : PE_ACCESS_COLOR_ATTACHMENT_WRITE;
        att.image->SetCurrentInfo(info, 0, 0);
    }
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'CommandBuffer::FixupLoadOpAttachmentWriteAccess', line: 113 }
      ],
      aiTrap: 'AI tracks only the barrier state entering a pass, forgetting that `LOAD_OP_LOAD` + rendering dirties the attachment with writes — causing subsequent passes to elide their barrier!'
    },
    {
      id: 'm4-q12',
      type: 'api-match',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Sync'],
      prompt: 'Match each PhasmaEngine / Vulkan synchronization concept to its DirectX 12 counterpart in PE.',
      leftLabel: 'PE / Vulkan Sync Primitive',
      rightLabel: 'DX12 Implementation in PE',
      pairs: [
        { left: 'Timeline Semaphore (`Semaphore(true)`)', right: '`ID3D12Fence` (monotonic 64-bit counter with `ID3D12CommandQueue::Signal` / `ID3D12CommandQueue::Wait` / `SetEventOnCompletion`)' },
        { left: '`PE_IMAGE_LAYOUT_GENERAL` + `PE_ACCESS_SHADER_STORAGE_WRITE`', right: '`D3D12_RESOURCE_STATE_UNORDERED_ACCESS`' },
        { left: '`PE_ACCESS_INDIRECT_COMMAND_READ`', right: '`D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT`' },
        { left: 'Compute Write → Compute Read (same `GENERAL` layout)', right: '`D3D12_RESOURCE_BARRIER_TYPE_UAV`' }
      ],
      explanation: 'Notice how cleanly `ID3D12Fence` maps to Vulkan timeline semaphores — in fact, `Dx12SemaphoreImpl` backs BOTH timeline and binary PE `Semaphore`s with `ID3D12Fence`, tracking queue-internal monotonic increments for binary pairs!',
      pseudocode: `Vulkan Timeline Semaphore <--> DX12 ID3D12Fence
Vulkan GENERAL + STORAGE_WRITE <--> DX12 UNORDERED_ACCESS
Vulkan Compute->Compute memory barrier <--> DX12 UAV Barrier`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12SemaphoreImpl.cpp', symbol: 'Dx12SemaphoreImpl', line: 55 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'ToD3D12ImageState', line: 152 }
      ],
      labLink: 'barrier',
      aiTrap: 'AI often maps `PE_IMAGE_LAYOUT_GENERAL` blindly to `D3D12_RESOURCE_STATE_COMMON` on DX12 — wrong! In Vulkan `GENERAL` is used for storage image UAVs (so DX12 needs `UNORDERED_ACCESS` when `SHADER_STORAGE_*` access is present).'
    },
    {
      id: 'm4-q13',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Sync'],
      prompt: 'In `VulkanSemaphoreImpl::Wait(value)` and `Dx12SemaphoreImpl::Wait(value)`, PE checks `if (value <= m_lastCompleted) return;` BEFORE calling the OS/driver wait API. Why is this monotonic cache safe and worthwhile?',
      options: [
        'It avoids a kernel/driver call (`vkWaitSemaphores` / `ID3D12Fence::GetCompletedValue` + `WaitForSingleObject`) whenever an earlier wait has already proven the monotonic counter reached at least `value`.',
        'Because semaphores reset to 0 after every wait.',
        'Because `vkWaitSemaphores` fails if `value` was already reached.',
        'Because timeline counters can decrease over time.'
      ],
      answer: 0,
      explanation: 'Timeline semaphores and `ID3D12Fence` counters are strictly monotonic (never decrease). Once we observe completion at `N`, any subsequent check for `<= N` is guaranteed already complete with zero driver/kernel overhead. In `Dx12SemaphoreImpl`, `m_lastCompleted` is `std::atomic<uint64_t>` with `memory_order_relaxed` — even a slightly stale lower read just falls through to `GetCompletedValue()` cleanly.',
      pseudocode: `if value <= m_lastCompleted: return   // fast-path: zero kernel/driver call!
wait for value   // Vulkan: vkWaitSemaphores; DX12: Dx12WaitFence
m_lastCompleted = value   // a lower store only costs an extra fence read later`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12SemaphoreImpl.cpp:80-85
// m_lastCompleted is a monotone-ish cache: a lower store only costs an extra fence read.
if (value <= m_lastCompleted.load(std::memory_order_relaxed))
    return;
if (Dx12WaitFence(m_fence.Get(), value, INFINITE))
    m_lastCompleted.store(value, std::memory_order_relaxed);`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12SemaphoreImpl.cpp', symbol: 'Dx12SemaphoreImpl::Wait', line: 76 },
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanSemaphoreImpl.cpp', symbol: 'VulkanSemaphoreImpl::Wait', line: 31 }
      ],
      aiTrap: 'AI tries this exact caching optimization on binary fences (`VkFence`) without realizing `vkResetFences` makes them non-monotonic — causing skipped waits on reused fences!'
    },
    {
      id: 'm4-q14',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['RenderGraph', 'Pipeline'],
      prompt: 'Read `docs/wiki/architecture/rendering.md` on `RenderGraph` buffer declarations: why must `Depth`, `DepthLate`, `GBufferOpaque`, and `SelectionOutline` resolve `GetActiveScene()` inside `DeclareInputs`/`DeclareOutputs` instead of reading their cached `m_scene` member?',
      options: [
        'Because `m_scene` is always null during rendering.',
        'Because `RenderGraph::Compile()` runs OUTSIDE command recording, and those passes clear `m_scene = nullptr` after recording — reading `m_scene` made their buffer reads invisible to `RenderGraph::Compile()` hazard checks!',
        'Because `GetActiveScene()` creates a new scene every frame.',
        'Because `RGBuilder::ReadBuffer` only accepts global pointers.'
      ],
      answer: 1,
      explanation: 'A subtle real-world PhasmaEngine bug caught on 2026-10-08! Because `RenderGraph::Compile` runs between frames (outside `Draw()`), passes that reset `m_scene = nullptr` after recording returned `nullptr` for their cull draw-list buffers during `Compile()`, blinding `RenderGraph::Compile` to moving `Depth` before `Culling`!',
      pseudocode: `// Inside IRenderPassComponent::DeclareInputs(RGBuilder &rg):
//   Scene *scene = GetActiveScene();  // NOT m_scene (cleared after Draw!)
//   rg.ReadBuffer(scene->GetCullingCountersBuffer(RHII.GetFrameIndex()));`,
      realCode: `// docs/wiki/architecture/rendering.md:27
// Those declarations resolve GetActiveScene(), not the pass's m_scene: the graph compiles
// outside recording, and Depth, DepthLate, both G-buffer passes and SelectionOutline clear
// m_scene after recording, so until 2026-10-08 their buffer reads were invisible to the checks.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Columns and checks', line: 27 }
      ],
      liveLab: 'scene-rendergraph-order',
      aiTrap: 'AI writes pass `DeclareInputs` using per-frame transient pointers populated only inside `Draw()` — so the RenderGraph silently sees empty resource lists at compile time and validates nothing!'
    },
    {
      id: 'm4-q15',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'Sync'],
      prompt: 'What is the fundamental difference between a **Pipeline Barrier** (`vkCmdPipelineBarrier2`) and a **Vulkan Event** (`vkCmdSetEvent2` / `vkCmdWaitEvents2` — wrapped by `CommandBuffer::SetEvent` / `WaitEvent`)?',
      options: [
        'Events synchronize across different GPU queues; barriers only work on one queue.',
        'A pipeline barrier stalls at a single point in the command buffer, whereas a split Event (`SetEvent` early, `WaitEvent` later) lets independent GPU work recorded *between* `SetEvent` and `WaitEvent` overlap while waiting for the producer to finish!',
        'Events can synchronize CPU threads directly without semaphores.',
        'Barriers cannot transition image layouts, only events can.'
      ],
      answer: 1,
      explanation: 'A barrier says "stop consumer stage right here until producer stage finishes." Split events (and DX12 split barriers, `D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY`/`D3D12_RESOURCE_BARRIER_FLAG_END_ONLY`) say "`SetEvent` right after Pass A finishes -> record unrelated Pass B -> `WaitEvent` right before Pass C needs Pass A’s output," hiding GPU sync latency behind Pass B! Note that `Command.cpp:46` creates `m_event` only on Vulkan (`RHII.GetApi() == PE_GRAPHICS_API_VULKAN`).',
      pseudocode: `Pass A writes image X
cmd->SetEvent(X, ... -> SHADER_READ_ONLY_OPTIMAL)  // mark producer done
Pass B (unrelated work)                     // overlaps while Pass A drains!
cmd->WaitEvent()                            // wait ONLY right before Pass C!
Pass C samples image X`,
      realCode: `// Phasma/Core/Code/API/Command.h:171-176
void SetEvent(Image *image, PeImageLayout srcLayout, PeImageLayout dstLayout,
              PeBarrierSync srcStage, PeBarrierSync dstStage,
              PeBarrierAccess srcAccess, PeBarrierAccess dstAccess);
void WaitEvent();
void ResetEvent(PeBarrierSync resetStage);`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.h', symbol: 'SetEvent / WaitEvent', line: 171 },
        { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'CommandBuffer::CommandBuffer (m_event)', line: 46 }
      ],
      aiTrap: 'AI tries to use `VkEvent` across two different `VkQueue`s (illegal — cross-queue sync requires semaphores!) or forgets `vkCmdResetEvent` before reusing an event on the next frame.'
    },
    {
      id: 'm4-q16',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Sync'],
      prompt: 'Look at `RGBuilder::OutputDepth` in `RenderGraph.cpp:71`. Why does it set `stageFlags = PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS` (BOTH early and late) rather than just `EARLY_FRAGMENT_TESTS`?',
      options: [
        'Because `EARLY_FRAGMENT_TESTS` only runs on MSAA targets.',
        'Because whenever a pixel shader uses `discard` (like alpha-cut foliage or PE’s Cutaway capsule dither, which `discard`s in `DepthPS.hlsl`!) or writes `SV_Depth`, the GPU CANNOT commit depth in Early-Z — depth writes happen in `LATE_FRAGMENT_TESTS`! Waiting only on `EARLY_FRAGMENT_TESTS` would let the next pass read depth before Late-Z finishes!',
        'Because Vulkan requires both flags on color attachments too.',
        'Because `LATE_FRAGMENT_TESTS` runs before vertex shading.'
      ],
      answer: 1,
      explanation: 'Hardware Early-Z runs before the pixel shader ONLY when the shader does not `discard` or modify depth. As soon as a pass draws alpha-tested foliage or PE’s Cutaway dither (`DepthPS`), depth writes move to `LATE_FRAGMENT_TESTS`. Including BOTH `EARLY | LATE_FRAGMENT_TESTS` covers both opaque and alpha-tested depth writes cleanly.',
      pseudocode: `Opaque pixel -> depth written in EARLY_FRAGMENT_TESTS
Alpha-cut / discard / SV_Depth pixel -> depth written in LATE_FRAGMENT_TESTS
Therefore depth-write srcStage MUST include EARLY | LATE_FRAGMENT_TESTS!`,
      realCode: `// Phasma/Core/Code/API/RenderGraph.cpp:71-83
void RGBuilder::OutputDepth(Image *image, bool loads)
{
    if (!image)
        return;

    OutputInfo info{};
    info.image = image;
    info.finalLayout = PE_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
    info.stageFlags = PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS;
    info.accessMask = PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE;
    info.loads = loads;
    m_outputs.push_back(info);
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/RenderGraph.cpp', symbol: 'RGBuilder::OutputDepth', line: 71 }
      ],
      labLink: 'barrier',
      aiTrap: 'AI writes `srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT` on depth-prepass barriers — works on solid boxes, then randomly glitches on alpha-cut trees and foliage!'
    }
  ]
});
