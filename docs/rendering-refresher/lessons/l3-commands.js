// Chapter 3 Lesson Guide: Command Pools, Buffers & Recording
window.PE_LESSONS = window.PE_LESSONS || {};

window.PE_LESSONS['m3-commands'] = {
  intro: 'GPUs do not execute C++ function calls one by one — CPU threads record packets of GPU instructions into Command Buffers backed by per-thread Command Pools, then ship them down the Queue. Here is how PhasmaEngine records passes, caches state, handles dynamic rendering, emulates FillBuffer on DX12, and drives GPU indirect draws.',
  labId: 'barrier',
  liveLabs: ['cpp-barrier-uav', 'cpp-staging-bucketing'],
  pages: [
    {
      title: 'Page 1 — Per-Thread Command Pools, Recording Lifecycle & Cleanup',
      subtitle: 'How CPU threads allocate, reset, record, submit, and safely recycle CommandBuffers',
      image: 'assets/command-queue-conveyor.png',
      imageCaption: 'Isolated per-thread Command Pools feed recorded Command Buffers through Queue::Submit into the GPU Command Processor.',
      why: 'In OpenGL/DX11, one global immediate context locked every draw call onto one CPU thread. Vulkan and DX12 expose raw linear command arenas (`VkCommandPool` / `ID3D12CommandAllocator`) so multiple CPU threads can record commands in parallel — at the strict cost that two threads must NEVER touch the same pool simultaneously, and you must NEVER reset a command buffer still executing on the GPU.',
      sections: [
        {
          heading: '1. Per-Thread `CommandPool` Acquisition & Thread Ownership Checks',
          prose: 'When any thread calls `queue->AcquireCommandBuffer(flags)`, `Queue` looks up `m_commandPools[std::this_thread::get_id()]`, finds or creates a pool matching `flags | PE_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER`, and pops a recycled `CommandBuffer*` from `cp->m_freeCmdStack` (or allocates a new one). `VulkanCommandBufferImpl::Begin()` and `End()` assert `m_threadId == std::this_thread::get_id()` so cross-thread misuse fails loudly immediately.',
          bullets: [
            '**One-Shot Utility Pattern**: `AcquireCommandBuffer()` → `Begin()` → record copies + barriers → `End()` → `queue->Submit(...)` → **`cmd->Wait()`** → **`cmd->Return()`**. Calling `Return()` before `Wait()` lets the next caller reset a command buffer still in flight on the GPU!',
            '**Abandoned Recording Safety (`m_afterWaitCallbacks`)**: `CopyBufferStaged` attaches a callback (`StagingManager::SetUnused`) to the `CommandBuffer`. Normally `cmd->Wait()` runs it. If a recording is abandoned without ever submitting/waiting, `Reset()` and `~CommandBuffer()` call `m_afterWaitCallbacks.ReverseInvoke()` so pinned staging buffers never leak forever!',
            '**Trailing Barrier Flush (`End()`)**: PE queues barriers into `m_pending*Barriers` and flushes them in a single batched `vkCmdPipelineBarrier2` before draws/copies. `VulkanCommandBufferImpl::End()` MUST call `FlushBarriers()` right before `m_apiHandle.end()`, otherwise a trailing swapchain `PE_IMAGE_LAYOUT_PRESENT_SRC` transition would be silently dropped!'
          ],
          pseudocode: `// A one-shot GPU upload in PE (e.g. RHI.cpp, SceneRendererCore.cpp):
cmd = queue->AcquireCommandBuffer()  // thread's own CommandPool!
cmd->Begin()                         // Reset() + BeginDebugRegion(m_name)
  cmd->CopyBufferStaged(dst, data, size, 0)  // attaches SetUnused to m_afterWaitCallbacks
  cmd->BufferBarrier(dst -> READ)            // queued in pending batch
cmd->End()                           // EndDebugRegion() + FlushBarriers() + vkEndCommandBuffer
queue->Submit(1, &cmd, nullptr, nullptr)
cmd->Wait()                          // waits timeline -> runs m_afterWaitCallbacks!
cmd->Return()                        // returns cmd to thread's free stack`,
          realCode: `// Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp:60-82
void VulkanCommandBufferImpl::End() {
    PE_ERROR_IF(!m_owner->m_recording, "CommandBuffer::End: CommandBuffer is not in recording state!");
    PE_ERROR_IF(m_owner->m_threadId != std::this_thread::get_id(), "CommandBuffer::End: CommandBuffer is used in a different thread!");
    FlushBarriers();
    m_apiHandle.end();
    m_owner->m_recording = false;
}
void VulkanCommandBufferImpl::Reset() {
    m_owner->ClearBoundGraphicsState();
    // ...
    if (!m_owner->m_afterWaitCallbacks.IsEmpty()) {
        m_owner->m_afterWaitCallbacks.ReverseInvoke();
        m_owner->m_afterWaitCallbacks.Clear();
    }
    // ...
}`,
          refs: [
            { file: 'Phasma/Core/Code/API/Queue.cpp', symbol: 'Queue::AcquireCommandBuffer', line: 162 },
            { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'Begin / End / Reset', line: 47 },
            { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'CommandBuffer::Begin / End', line: 77 }
          ]
        }
      ]
    },
    {
      title: 'Page 2 — Render Passes, Dynamic Rendering, Push Constants & Indirect Draws',
      subtitle: 'How PE records passes across Vulkan, DX12, and WebGPU — plus DX12’s clever FillBuffer trick',
      why: 'Recording a pass involves subtle backend differences: classic Vulkan needed cached `VkRenderPass` + `VkFramebuffer` objects, modern Vulkan 1.3 and DX12 bind attachments directly, WebGPU forbids copying inside a compute/render pass encoder, and DX12 lacks `vkCmdFillBuffer`.',
      sections: [
        {
          heading: '1. Dynamic Rendering vs Cached `RenderPass` / `Framebuffer` & ImGui State Invalidation',
          prose: 'When `dynamic_rendering` is active (`VK_KHR_dynamic_rendering`), `BeginPass` feeds `vk::RenderingAttachmentInfo` straight to `vkCmdBeginRendering` (matching DX12 `OMSetRenderTargets`). When off, PE caches two distinct objects in `Command.cpp`:',
          bullets: [
            '**`GetRenderPass` (Schema)**: Hashes ONLY attachment formats, MSAA sample counts, and load/store ops (independent of concrete `ImageView*` pointers).',
            '**`GetFramebuffer` (Concrete Bindings)**: Hashes `RenderPass*` + each concrete `ImageView*` pointer — which is why PE calls `CommandBuffer::ClearFramebufferCache()` when the RTV of an image is recreated and when `ChangePresentMode` rebuilds the swapchain!',
            '**`ClearColors` vs `PE_LOAD_OP_CLEAR`**: `ClearColors` runs *outside* a render pass (`TRANSFER_DST_OPTIMAL` + `vkCmdClearColorImage`); inside a pass, always prefer `PE_LOAD_OP_CLEAR` (free fast-clear on modern & mobile tile GPUs!).',
            '**Middleware State Invalidation**: Because ImGui records raw Vulkan commands between PE passes (clobbering `VK_EXT_descriptor_heap` push data), `BeginPass` resets `m_heapStateOwner = UINT32_MAX` to guarantee clean state re-pushing.'
          ],
          refs: [
            { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'GetRenderPass / GetFramebuffer', line: 157 },
            { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'ClearColors', line: 150 }
          ]
        },
        {
          heading: '2. Backend Quirks PE Solves Centrally (`FillBuffer`, `PushConstants`, Compute/RT RootSig, WebGPU)',
          prose: 'Four concrete cross-API details every graphics engineer should have at their fingertips:',
          compareTable: {
            headers: ['Feature', 'Vulkan', 'DirectX 12', 'WebGPU'],
            rows: [
              ['`PushConstantsBlock<128>`', '`vkCmdPushConstants` (4-byte aligned, 128 B min spec), or `vkCmdPushDataEXT` for descriptor-heap pipelines', '`Set{Graphics,Compute}Root32BitConstants(DX12_ROOT_CONSTANTS_INDEX, numDwords, data, 0)` — sizes are in **32-bit DWORDs** (at most 32 = 128 B), and `SetConstantAt` offsets are DWORD slots too (`offset * 4` bytes)!', 'Emulated via dynamic UBO ring uploaded in `UploadPush()`'],
              ['`FillBuffer(buf, 0 or 1)`', 'Native `vkCmdFillBuffer`', 'No native fill! `RHI::GetDx12FillSource(0/1)` keeps persistent 256 KB VRAM buffers in `COPY_SOURCE` → pure GPU `CopyBufferRegion`!', 'Buffer copy / clear'],
              ['Ray Tracing Root Bind Point', '`VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR`', 'Uses the **COMPUTE** root signature (`UsesComputeRootSignature` = Compute OR RayTracing)!', 'N/A'],
              ['`PE_LOAD_OP_DONT_CARE` & Pass Encoders', 'Supported natively (`VK_ATTACHMENT_LOAD_OP_DONT_CARE`)', 'No load op in PE\'s path: it records clears + `OMSetRenderTargets`, so `DONT_CARE` just skips the clear', 'No `DontCare` (mapped to `Clear`, the cheapest defined start); `Encoder()` auto-closes any open `ComputePassEncoder` before copies!']
            ]
          },
          refs: [
            { file: 'Phasma/Core/Code/API/RHI.cpp', symbol: 'RHI::GetDx12FillSource', line: 2926 },
            { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'UsesComputeRootSignature / IndirectRangeFits', line: 37 },
            { file: 'Phasma/Core/Code/API/WebGPU/WebGpuCommandBufferImpl.cpp', symbol: 'ToLoadOp / Encoder', line: 32 }
          ]
        },
        {
          heading: '3. GPU-Driven Drawing: `DrawIndexedIndirect` vs `DrawIndexedIndirectCount`',
          prose: 'In `DrawIndexedIndirect`, the CPU must know `drawCount` up front (so culled objects still waste empty 0-instance draw slots). With `DrawIndexedIndirectCount`, PE’s compute culler compacts ONLY surviving meshes into `indirectBuffer` and atomically increments a GPU counter in `countBuffer` (`InterlockedAdd`) — the GPU command processor reads the exact count straight from VRAM with zero CPU readback!',
          warning: 'AI-Code Red Flag: AI validates indirect buffer bounds as `offset + drawCount * stride <= bufSize` (overflow-prone AND rejects valid tightly-sized buffers when `stride > cmdSize`). PE’s `IndirectRangeFits` safely checks `(commandCount - 1) * commandStride + requiredSize <= bufferSize - offset` with an overflow guard!'
        }
      ]
    }
  ]
};
