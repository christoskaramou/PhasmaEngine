// Chapter 4 Lesson Guide: Synchronization, Barriers & RenderGraph
window.PE_LESSONS = window.PE_LESSONS || {};

window.PE_LESSONS['m4-sync-rendergraph'] = {
  intro: 'GPU synchronization is where rusty engineers and AI code break most often. Modern GPUs overlap compute dispatches, vertex fetches, and pixel shading aggressively across independent caches — without explicit execution + memory barriers, you get rainbow tile corruption, flickering shadows, or silent DX12 hangs. Here is the complete mental model + how PE’s RenderGraph guards it.',
  labId: 'barrier',
  liveLabs: ['cpp-rendergraph-hazard', 'cpp-barrier-uav', 'scene-rendergraph-order'],
  pages: [
    {
      title: 'Page 1 — How GPU Barriers & Hazards Actually Work (Visual Field Guide)',
      subtitle: 'Execution vs Memory barriers, RAW/WAW/WAR/RAR rules, Sync2 vs DX12 Resource States, and UAV coalescing',
      image: 'assets/barrier-hazards.png',
      imageCaption: 'Recognize GPU synchronization & format bugs on sight: (1) missing compute→fragment UAV barrier, (2) shadow RAW race, (3) stale Hi-Z, (4) missing sRGB decode.',
      why: 'In Vulkan and DX12, queue submission order alone does NOT guarantee execution order or memory visibility between commands — modern GPUs overlap compute, vertex, and pixel work freely across independent L1/L2 caches and hardware image compression metadata! Every barrier answers two questions: (1) WHEN must producer finish before consumer starts (Execution: srcStage → dstStage)? (2) WHAT dirty caches must be flushed and invalidated (Memory: srcAccess → dstAccess + layout/state)?',
      sections: [
        {
          heading: '1. The 4 Hazard Rules (Why You Can Skip RAR, NEVER WAW or RAW!)',
          prose: 'When tracking resource state inside a `CommandBuffer`, knowing which barriers are safe to elide separates a fast, sound engine from a race-condition minefield:',
          compareTable: {
            headers: ['Transition Kind', 'Example', 'Safe to Skip if Same State?', 'Why'],
            rows: [
              ['**RAR** (Read → Read)', 'Fragment samples albedo, next pass also samples albedo', '**YES** (if layout/state unchanged)', 'No caches are dirty! `VulkanBufferImpl` skips when `requestRead && previousRead && sameState`. In DX12, read-only states can even bit-OR (`D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER`)!'],
              ['**RAW** (Write → Read)', '`CullingCS` writes indirect buffer → `DrawIndexedIndirectCount` reads it', '**NEVER!**', 'Must wait for the compute stage (`PE_STAGE_COMPUTE_SHADER`) to finish AND make its writes visible before the indirect-argument fetch (`PE_STAGE_DRAW_INDIRECT`) reads!'],
              ['**WAW** (Write → Write)', 'Dispatch A writes a UAV → dispatch B writes the same UAV', '**NEVER!**', 'Even though BOTH are `GENERAL` / `UNORDERED_ACCESS`, you MUST emit a Vulkan Compute→Compute memory barrier or DX12 `D3D12_RESOURCE_BARRIER_TYPE_UAV`!'],
              ['**WAR** (Read → Write)', 'Previous pass reads G-Buffer → next pass overwrites it', '**NEVER!** (needs execution sync)', 'Must finish reading before overwriting (and layout/state transition if changing usage).']
            ]
          },
          warning: 'AI-Code Red Flag: AI writes `if (currentState == nextState) return;` in barrier wrappers — silently deleting EVERY Compute→Compute UAV barrier! Look at `CoalescePendingTransition` in `Dx12CommandBufferImpl.cpp`: PE walks pending barriers backward and explicitly stops (`return false`) the instant it hits a `D3D12_RESOURCE_BARRIER_TYPE_UAV` (and erases coalesced no-ops where `StateBefore == StateAfter`, which DX12 forbids!).'
        },
        {
          heading: '2. Stage & Access Pitfalls Caught in PE’s Live Code',
          prose: 'Four real hardware details baked directly into PhasmaEngine’s RHI:',
          bullets: [
            '**Depth Writes Need BOTH `PE_STAGE_EARLY_FRAGMENT_TESTS | PE_STAGE_LATE_FRAGMENT_TESTS`**: Whenever a shader uses `discard` (alpha-cut foliage, PE Cutaway dither) or `SV_Depth`, depth commits in **Late-Z**! `RGBuilder::OutputDepth` always sets both flags.',
            '**Attachment `PE_LOAD_OP_LOAD` Dirties Writes**: A pass loading an attachment (`DepthLate` on `depthStencil`, `BloomV` on `hdrDisplay`) still *writes* to it during rendering — `CommandBuffer::FixupLoadOpAttachmentWriteAccess()` updates the tracked `accessMask` to `PE_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE` or `PE_ACCESS_COLOR_ATTACHMENT_WRITE` so the next consumer flushes caches!',
            '**DX12 / Dozen Present Quirk (`NormalizeImageBarrierForBackend`)**: Vulkan `sync2` accepts `dstStageMask = VK_PIPELINE_STAGE_2_NONE` on a transition to `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR`, but DX12 and Mesa Dozen reject `PE_STAGE_NONE` on present transitions, so `Command.cpp` normalizes it to `PE_STAGE_ALL_COMMANDS` at the shared choke point.',
            '**Split Events (`CommandBuffer::SetEvent / WaitEvent`)**: Unlike a single-point barrier that stalls immediately, a Vulkan `VkEvent` marks producer completion early (`SetEvent`), lets unrelated passes overlap in the middle, and stalls only right before the consumer (`WaitEvent`).'
          ],
          refs: [
            { file: 'Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp', symbol: 'Buffer_Barrier_Vulkan', line: 187 },
            { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'CoalescePendingTransition / PushBufferTransition', line: 174 },
            { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'NormalizeImageBarrierForBackend / FixupLoadOpAttachmentWriteAccess', line: 26 }
          ]
        }
      ]
    },
    {
      title: 'Page 2 — Timeline Semaphores vs ID3D12Fence & PE’s RenderGraph Columns',
      subtitle: 'How PE unifies CPU↔GPU sync across Vulkan & DX12, and how RenderGraph::Compile catches ordering bugs',
      why: 'Classic Vulkan needed two separate primitives (binary `VkSemaphore` for GPU↔GPU and `VkFence` for GPU→CPU). Vulkan 1.2 Timeline Semaphores unified them into a single monotonic 64-bit counter — which maps 1:1 to DX12’s `ID3D12Fence`! Above the RHI, PE’s `RenderGraph` validates every pass’s reads/writes so reordering passes can’t silently corrupt frames.',
      sections: [
        {
          heading: '1. Timeline Semaphores (`VulkanSemaphoreImpl`) ↔ `ID3D12Fence` (`Dx12SemaphoreImpl`)',
          prose: 'Every `pe::Queue` owns ONE monotonic timeline semaphore `m_submissionsSemaphore`. Every `Queue::Submit` increments `m_submission` and signals `m_submissionsSemaphore` at `eBottomOfPipe` (Vulkan) / `queue->Signal(fence, value)` (DX12). Both backends cache `m_lastCompleted` so redundant waits for `value <= m_lastCompleted` skip OS/driver calls cleanly.',
          bullets: [
            '**Multi-Threaded Win32 `Dx12WaitFence` Trick**: A shared auto-reset Win32 `HANDLE` breaks when Thread A waits for fence `5` and Thread B waits for `10` (completion at `5` can wake Thread B early!). `Dx12SemaphoreImpl.cpp` allocates a `thread_local ThreadFenceEvent` and loops `while (fence->GetCompletedValue() < value)` — which also terminates cleanly if the GPU crashes because `GetCompletedValue()` returns `UINT64_MAX` on device removal!',
            '**Legacy Vulkan `vkQueueSubmit` Parallel Array Rule**: When `sync2 == false`, `VkTimelineSemaphoreSubmitInfo`’s value array MUST match the exact length of `pSignalSemaphores` — binary semaphores get dummy `0` entries alongside the timeline’s `submissionValue`!'
          ],
          realCode: `// Phasma/Core/Code/API/DX12/Dx12SemaphoreImpl.cpp:38-51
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
            { file: 'Phasma/Core/Code/API/DX12/Dx12SemaphoreImpl.cpp', symbol: 'Dx12WaitFence', line: 33 },
            { file: 'Phasma/Core/Code/API/Vulkan/VulkanQueueImpl.cpp', symbol: 'VulkanQueueImpl::Submit (sync2 & legacy)', line: 49 }
          ]
        },
        {
          heading: '2. How `RenderGraph::Compile()` Columns & Hazard Checks Work',
          prose: 'PE’s `RenderGraph` sorts passes by `(order, pass.id)` — it does NOT silently reorder broken graphs. Instead, passes sharing the exact same `order` form a **column**: `Execute` issues all input barriers for the column in ONE deduplicated batch, then records them in `pass.id` order. Among the problems `Compile()` flags:',
          bullets: [
            '**Read before writer**: Reading an image/buffer before any earlier pass wrote it (unless `crossFrameHistory = true`, which flips the rule: it MUST run BEFORE this frame’s writer overwrites it!).',
            '**Same-column resource conflict**: Two passes with the same `order` sharing a resource that either one writes (illegal because column input barriers fire once up front!).',
            '**Read+Write feedback loop**: A pass sampling an image it simultaneously renders into.',
            '**Crucial PE Caveat**: `RGBuilder::ReadBuffer` / `WriteBuffer` are **ordering/validation declarations ONLY** (no GPU barrier emitted — passes still record their own `cmd->BufferBarrier(...)`!), and `DeclareInputs` must resolve `GetActiveScene()` rather than `m_scene` because `Compile()` runs outside command recording when `m_scene` may be cleared!'
          ],
          refs: [
            { file: 'Phasma/Core/Code/API/RenderGraph.h', symbol: 'RGBuilder / RenderGraph', line: 22 },
            { file: 'Phasma/Core/Code/API/RenderGraph.cpp', symbol: 'RenderGraph::Compile', line: 132 }
          ]
        }
      ]
    }
  ]
};
