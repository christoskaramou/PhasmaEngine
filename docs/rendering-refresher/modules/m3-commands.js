// Module 3: Command Pools, Command Buffers, Recording, State & Indirect Draws
window.PE_MODULES.push({
  id: 'm3-commands',
  title: 'Command Pools, Buffers & Recording',
  shortTitle: 'Commands & Recording',
  summary: 'Per-thread command pools, recording lifecycles, abandoned-recording cleanup, state caching, dynamic rendering vs render passes/framebuffers, push constants, FillBuffer, indirect draws, and WebGPU encoders.',
  focusTags: ['Vulkan', 'DX12', 'WebGPU', 'CommandBuffer', 'DynamicRendering', 'Indirect'],
  questions: [
    {
      id: 'm3-q1',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'C++'],
      prompt: 'Look at `Queue::AcquireCommandBuffer()` in `Queue.cpp`: why does `Queue` maintain `std::unordered_map<std::thread::id, std::vector<CommandPool *>> m_commandPools` instead of allocating every thread’s `CommandBuffer` from one shared `CommandPool`?',
      options: [
        'Because `VkCommandPool` has a hard limit of 1 command buffer.',
        'Because in both Vulkan (`VkCommandPool`) and DX12 (`ID3D12CommandAllocator`), command pools/allocators are NOT thread-safe for concurrent recording/resetting — each recording thread must own its own pool, and `VulkanCommandBufferImpl::Begin/End` even asserts `m_threadId == std::this_thread::get_id()`!',
        'Because `std::stack` cannot be shared across threads even with a mutex.',
        'Because DX12 requires one queue per thread.'
      ],
      answer: 1,
      explanation: 'A `VkCommandPool` / `ID3D12CommandAllocator` is essentially a linear arena allocator backing GPU command-stream memory. Two threads writing commands into the same pool simultaneously would corrupt the arena. Keying pools by `std::thread::id` lets worker threads (e.g., asset loaders, texture cookers) acquire, record, and return command buffers safely without stalling the render thread’s pool.',
      pseudocode: `AcquireCommandBuffer(flags):
  tid = this_thread::get_id()
  pool = first pool in m_commandPools[tid] with flags | PE_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER, else CommandPool::Create(...)
  return pool->m_freeCmdStack.empty() ? CommandBuffer::Create(pool, ...) : pop pool->m_freeCmdStack`,
      realCode: `// Phasma/Core/Code/API/Queue.cpp:166-196
std::thread::id threadId = std::this_thread::get_id();
auto it = m_commandPools.find(threadId);
// ...
flags |= PE_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER;
// ...
if (!cp) { cp = CommandPool::Create(this, flags, "CommandPool_" + m_name); commandPools.push_back(cp); }
// ...
if (stack.empty()) return CommandBuffer::Create(cp, "CommandBuffer_" + m_name);`,
      refs: [
        { file: 'Phasma/Core/Code/API/Queue.cpp', symbol: 'Queue::AcquireCommandBuffer', line: 162 },
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'VulkanCommandBufferImpl::Begin', line: 47 }
      ],
      aiTrap: 'AI routinely creates a single global `VkCommandPool` and calls `vkBeginCommandBuffer` from a background asset-loading thread while the main thread records the frame — instant Vulkan validation crash / UB.'
    },
    {
      id: 'm3-q2',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'C++'],
      prompt: 'Why does `VulkanCommandBufferImpl::Reset()` (and `CommandBuffer::~CommandBuffer()`) invoke `m_afterWaitCallbacks.ReverseInvoke()` if callbacks are still pending?',
      options: [
        'To re-submit the previous frame’s draw calls.',
        'Because if a recording was abandoned without `Submit` + `Wait` (e.g., early return, exception, pool teardown), the GPU never used the resources pinned by those callbacks (like `StagingAllocation`s or refcounts) — firing them in reverse order prevents permanently leaking those pinned staging buffers!',
        'Because Vulkan requires callbacks to run before `vkResetCommandBuffer`.',
        'To sort GPU timer scopes alphabetically.'
      ],
      answer: 1,
      explanation: 'When `CopyBufferStaged` borrows a staging buffer from `StagingManager`, it registers `StagingManager::SetUnused(alloc)` on the `CommandBuffer` with `AddAfterWaitCallback`. Normally `cmd->Wait()` fires it once the GPU finishes the copy. If that `CommandBuffer` is abandoned and reset or destroyed without ever being waited on, failing to drain `m_afterWaitCallbacks` would leak the staging buffer as `used > 0` forever!',
      pseudocode: `// Normal path:  Record(CopyBufferStaged -> push callback) -> Submit -> Wait() [runs callbacks] -> Reset()
// Abandoned path: Record(CopyBufferStaged -> push callback) -> (aborted!) -> Reset() / ~Cmd()
//   -> must STILL run pending callbacks so StagingAllocation objects are returned!`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp:78-82
if (!m_owner->m_afterWaitCallbacks.IsEmpty()) {
    m_owner->m_afterWaitCallbacks.ReverseInvoke();
    m_owner->m_afterWaitCallbacks.Clear();
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'VulkanCommandBufferImpl::Reset', line: 70 },
        { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'CommandBuffer::~CommandBuffer', line: 54 }
      ],
      liveLab: 'cpp-staging-bucketing',
      aiTrap: 'AI attaches cleanup callbacks only to `Wait()` — one early-out or validation-failure drop silently leaks staging buffers until VRAM runs out.'
    },
    {
      id: 'm3-q3',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Pipeline'],
      prompt: 'Compare Vulkan `RenderPass` + `Framebuffer` caching (`CommandBuffer::GetRenderPass` / `GetFramebuffer`) vs Dynamic Rendering (`VK_KHR_dynamic_rendering` / `vkCmdBeginRendering`). What key difference does `Command.cpp` hash for `RenderPass` vs `Framebuffer`?',
      options: [
        '`RenderPass` hashes the exact `ImageView*` pointers; `Framebuffer` hashes only formats and load/store ops.',
        '`RenderPass` hashes attachment formats, sample counts, and load/store ops (image-pointer agnostic); `Framebuffer` hashes the `RenderPass*` plus the exact `ImageView*` pointers. Dynamic Rendering eliminates both cached objects entirely!',
        'Both hash the swapchain present mode.',
        'Dynamic Rendering still requires creating a `VkFramebuffer` per pass.'
      ],
      answer: 1,
      explanation: 'In classic Vulkan, a `VkRenderPass` describes the *schema* (formats, MSAA samples, load/store ops), while a `VkFramebuffer` binds *concrete `VkImageView` handles* to that schema (which is why PE calls `CommandBuffer::ClearFramebufferCache()` when the RTV of an image is recreated and when `ChangePresentMode` rebuilds the swapchain!). `VK_KHR_dynamic_rendering` (and DX12’s `OMSetRenderTargets`) lets you pass `VkRenderingAttachmentInfo` directly in `BeginPass`, skipping `VkRenderPass` + `VkFramebuffer` creation altogether.',
      pseudocode: `Classic Vulkan:
  RenderPass  = cache[hash(format, samples, loadOp, storeOp)]
  Framebuffer = cache[hash(renderPassPtr, imageViewPtrs...)]  // must clear on resize!
Dynamic Rendering (VK 1.3) / DX12:
  BeginRendering(attachments directly) -> no RenderPass or Framebuffer objects!`,
      realCode: `// Phasma/Core/Code/API/Command.cpp:157-170, 191-211
RenderPass *CommandBuffer::GetRenderPass(uint32_t count, Attachment *attachments)
// ...
hash.Combine(static_cast<uint32_t>(attachment.image->GetFormat()));
hash.Combine(static_cast<uint32_t>(attachment.image->GetSamples()));
hash.Combine(static_cast<uint32_t>(attachment.loadOp));
hash.Combine(static_cast<uint32_t>(attachment.storeOp));
hash.Combine(static_cast<uint32_t>(attachment.stencilLoadOp));
hash.Combine(static_cast<uint32_t>(attachment.stencilStoreOp));
// ...
Framebuffer *CommandBuffer::GetFramebuffer(RenderPass *renderPass, uint32_t count, Attachment *attachments)
// ...
hash.Combine(reinterpret_cast<std::intptr_t>(renderPass));
// ...
hash.Combine(reinterpret_cast<std::intptr_t>(view));`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'CommandBuffer::GetRenderPass / GetFramebuffer', line: 157 },
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'VulkanCommandBufferImpl::BeginPass (m_dynamicPass)', line: 217 }
      ],
      aiTrap: 'AI forgets to clear cached `VkFramebuffer`s when recreating render targets on resize — the next frame either hashes an old `ImageView*` (destroyed handle!) or leaks thousands of dead framebuffers.'
    },
    {
      id: 'm3-q4',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'Vulkan'],
      prompt: 'Vulkan has a native `vkCmdFillBuffer(commandBuffer, dstBuffer, dstOffset, size, data)` command, while DirectX 12 does NOT have a direct equivalent on `ID3D12GraphicsCommandList`. How does PhasmaEngine implement `CommandBuffer::FillBuffer` for `0` and `1` on DX12 without a slow CPU staging round-trip?',
      options: [
        'It maps the GPU_ONLY buffer from the CPU and calls `memset`.',
        '`RHI::GetDx12FillSource(value)` lazily creates a persistent 256 KB `PE_MEMORY_USAGE_GPU_ONLY` buffer pre-filled with `0` or `1`, publishes it permanently in `COPY_SOURCE` state, and DX12 `FillBuffer` executes a pure GPU-to-GPU `CopyBufferRegion` from it!',
        'It dispatches a compute shader for every 4-byte fill.',
        'It throws an unsupported error on DX12.'
      ],
      answer: 1,
      explanation: 'Look at `RHI::GetDx12FillSource` in `RHI.cpp:2926` — pure engineering elegance! Because DX12 has no `vkCmdFillBuffer` (and `ClearUnorderedAccessViewUint` requires a shader-visible + non-shader-visible UAV pair + UAV state), PE keeps two tiny 256 KB GPU-resident source buffers (`Dx12FillZeroSrc`, `Dx12FillOneSrc`) published in `D3D12_RESOURCE_STATE_COPY_SOURCE`. Concurrent callers copy from them via `CopyBufferRegion` on the read-only fast path without mutating `m_state`!',
      pseudocode: `Vulkan: vkCmdFillBuffer(cmd, dst, offset, size, value)
DX12:   src = RHII.GetDx12FillSource(value) // 256KB PE_MEMORY_USAGE_GPU_ONLY in COPY_SOURCE
        cmdList->CopyBufferRegion(dst, offset, src, 0, chunk) // in chunks of up to 256 KB: pure VRAM copy, zero staging!`,
      realCode: `// Phasma/Core/Code/API/RHI.cpp:2926-2958
Buffer *RHI::GetDx12FillSource(uint32_t value) {
    if (GetApi() != PE_GRAPHICS_API_DX12 || value > 1u) return nullptr;
    // ...
    // Publish in COPY_SOURCE so concurrent FillBuffer callers hit the read-only fast path without mutating m_state.
    // ...
    barrier.stageMask = PE_STAGE_TRANSFER;
    barrier.accessMask = PE_ACCESS_TRANSFER_READ;
    cmd->BufferBarrier(barrier);
    // ...
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.cpp', symbol: 'RHI::GetDx12FillSource', line: 2926 }
      ],
      liveLab: 'cpp-barrier-uav',
      aiTrap: 'AI trying to emulate `vkCmdFillBuffer` on DX12 either allocates a fresh staging buffer every frame (killing frame time on DX12!) or tries `ClearUnorderedAccessViewUint` on a buffer created without `D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS`.'
    },
    {
      id: 'm3-q5',
      type: 'mcq',
      difficulty: 'core',
      tags: ['WebGPU', 'Vulkan', 'DX12'],
      prompt: 'Look at `WebGpuCommandBufferImpl.cpp` (`ToLoadOp` and `Encoder()`). What are TWO strict architectural differences between WebGPU’s command encoder model and Vulkan/DX12?',
      options: [
        'WebGPU supports nested render passes inside compute passes, and supports `LOAD_OP_DONT_CARE`.',
        'WebGPU has NO `WGPULoadOp_DontCare` (PE maps `PE_LOAD_OP_DONT_CARE` to `WGPULoadOp_Clear`), AND copy/render operations cannot execute while a `WGPUComputePassEncoder` is open (`Encoder()` must auto-close any open compute pass first, and errors if a render pass is active)!',
        'WebGPU requires manual `vkCmdPipelineBarrier` before every draw.',
        'WebGPU encoders are reusable across frames without calling `wgpuDeviceCreateCommandEncoder`.'
      ],
      answer: 1,
      explanation: 'WebGPU enforces strict pass-encoder exclusivity: a `WGPUCommandEncoder` can only have ONE active sub-encoder (`WGPURenderPassEncoder` OR `WGPUComputePassEncoder`) at a time, and buffer/texture copies can only be recorded directly on the outer `WGPUCommandEncoder` (outside any pass). Also, a WebGPU load op is only `Load` or `Clear` (no `DontCare`), so PE maps every load op other than `PE_LOAD_OP_LOAD` to `WGPULoadOp_Clear`, which its source calls the cheapest defined start.',
      pseudocode: `WebGPU Encoder State Machine:
  CommandEncoder (copies allowed)
   ├── BeginRenderPass -> RenderPassEncoder (draws ONLY; copies forbidden!) -> End
   └── BeginComputePass -> ComputePassEncoder (dispatches ONLY; must End before copy/render!) -> End
  Finish() -> immutable WGPUCommandBuffer (one-shot, released after submit)`,
      realCode: `// Phasma/Core/Code/API/WebGPU/WebGpuCommandBufferImpl.cpp:31-35, 148-154
// WebGPU has no "don't care" load: clearing is the cheapest defined start.
WGPULoadOp ToLoadOp(PeLoadOp op) {
    return op == PE_LOAD_OP_LOAD ? WGPULoadOp_Load : WGPULoadOp_Clear;
}
WGPUCommandEncoder WebGpuCommandBufferImpl::Encoder(const char *what) {
    PE_ERROR_IF(!m_encoder, "WebGpuCommandBufferImpl: %s outside a recording", what);
    PE_ERROR_IF(m_renderPass, "WebGpuCommandBufferImpl: %s inside a render pass", what);
    EndComputePass();
    return m_encoder;
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/WebGPU/WebGpuCommandBufferImpl.cpp', symbol: 'ToLoadOp / Encoder', line: 32 }
      ],
      aiTrap: 'AI ports Vulkan compute code that interleaves `Dispatch` and `CopyBuffer` freely into WebGPU without ending the compute pass encoder — instantly failing WebGPU validation.'
    },
    {
      id: 'm3-q6',
      type: 'code-audit',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'C++', 'AI-Trap'],
      prompt: 'Audit this AI-generated `IndirectRangeFits` check meant to validate `DrawIndexedIndirect(buf, offset, drawCount, stride)` before calling DX12 `ExecuteIndirect` / Vulkan `vkCmdDrawIndexedIndirect`. Click the buggy line(s)!',
      codeLines: [
        'bool IndirectRangeFits(size_t bufSize, size_t offset, uint32_t drawCount, uint32_t stride, uint32_t cmdSize) {',
        '    if (offset > bufSize) return false;',
        '    if (drawCount == 0) return true;',
        '    size_t required = drawCount * stride;',
        '    return offset + required <= bufSize;',
        '}'
      ],
      bugLines: [4, 5],
      options: [
        'Two subtle bugs: (1) `drawCount * stride` can overflow `size_t`/32-bit math AND `offset + required` can wrap around; (2) when `stride > cmdSize`, the last element only needs `cmdSize` bytes (not a full trailing `stride`), so exact required bytes are `(drawCount - 1) * stride + cmdSize` compared against `bufSize - offset`!',
        'Line 3 should return `false` when `drawCount == 0`.',
        'Line 2 should use `>=` instead of `>`.',
        'Indirect draw commands always have `stride == 16`.'
      ],
      answer: 0,
      explanation: 'Compare this with PE’s real `IndirectRangeFits` in `Dx12CommandBufferImpl.cpp:67`! PE checks `available = bufferSize - offset` (no addition overflow), guards `(commandCount - 1) * commandStride` against multiplication overflow, and computes `(commandCount - 1) * commandStride + requiredSize` because the final indirect struct doesn’t require padding after its last field.',
      pseudocode: `available = bufferSize - offset
// Guard multiplication overflow BEFORE multiplying!
requiredBytes = (drawCount - 1) * stride + requiredSize
return requiredBytes <= available`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp:67-82
bool IndirectRangeFits(size_t bufferSize, size_t offset, uint32_t drawCount, uint32_t stride, uint32_t requiredSize)
// ...
const size_t available = bufferSize - offset;
const size_t commandCount = static_cast<size_t>(drawCount);
const size_t commandStride = static_cast<size_t>(stride);
if (commandCount > 1 && commandStride > (std::numeric_limits<size_t>::max() - requiredSize) / (commandCount - 1))
    return false;
const size_t requiredBytes = (commandCount - 1) * commandStride + requiredSize;
return requiredBytes <= available;`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'IndirectRangeFits', line: 67 }
      ],
      aiTrap: 'AI writes `offset + count * stride <= size` everywhere — both integer-overflow vulnerable AND subtly rejects valid tightly-sized buffers when `stride > sizeof(DrawCmd)`.'
    },
    {
      id: 'm3-q7',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'CommandBuffer'],
      prompt: 'What is the practical difference between `DrawIndexedIndirect` and `DrawIndexedIndirectCount` (used heavily by PE’s GPU culling passes)?',
      options: [
        '`DrawIndexedIndirectCount` runs on the CPU.',
        'With `DrawIndexedIndirect`, the CPU must know the exact `drawCount` at record time (so culled objects still emit 0-instance dummy commands); with `DrawIndexedIndirectCount`, a GPU compute pass compacts only visible draws and writes the actual count into `countBuffer`, and the GPU reads `min(countBuffer, maxDrawCount)` directly!',
        '`DrawIndexedIndirectCount` does not support index buffers.',
        '`DrawIndexedIndirect` cannot be used with instancing.'
      ],
      answer: 1,
      explanation: 'In GPU-driven rendering (`CullingPass`, `CullPhase1`, `CullPhase2`), the CPU does not know how many meshes survived frustum/Hi-Z culling. Instead of forcing a CPU readback stall, the compute culler atomically appends surviving draws into `indirectBuffer` and increments a counter in `countBuffer`. `vkCmdDrawIndexedIndirectCount` / DX12 `ExecuteIndirect(..., pCountBuffer, ...)` executes only the exact surviving count on the GPU.',
      pseudocode: `Compute Culler:
  if visible(mesh):
      slot = InterlockedAdd(countBuf[0], 1)
      indirectBuf[slot] = { indexCount, 1, firstIndex, vertexOffset, meshId }
Graphics Pass:
  DrawIndexedIndirectCount(indirectBuf, 0, countBuf, 0, maxDrawCount, stride)`,
      realCode: `// Phasma/Core/Code/API/Command.h:133
void DrawIndexedIndirectCount(Buffer *indirectBuffer, size_t offset,
                              Buffer *countBuffer, size_t countBufferOffset,
                              uint32_t maxDrawCount,
                              uint32_t stride = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.h', symbol: 'CommandBuffer::DrawIndexedIndirectCount', line: 133 }
      ],
      labLink: 'barrier',
      aiTrap: 'AI often forgets to zero `countBuffer` (`FillBuffer(..., 0)`) + emit a transfer→compute barrier before the culler dispatches, causing draw counts to accumulate across frames until `maxDrawCount` overflows!'
    },
    {
      id: 'm3-q8',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'C++'],
      prompt: 'Look at `VulkanCommandBufferImpl::BeginPass`: why does line 215 explicitly set `m_heapStateOwner = UINT32_MAX;` right at the start of every pass?',
      options: [
        'To reset the swapchain image index.',
        'Because external raw Vulkan code recorded between PE passes (such as ImGui’s Vulkan backend) binds native `VkDescriptorSet`s, which invalidates `VK_EXT_descriptor_heap` push data — resetting `m_heapStateOwner` forces PE to re-push heap state cleanly instead of trusting a stale cache!',
        'To disable dynamic rendering.',
        'Because Vulkan requires clearing heap offsets before `vkCmdBeginRenderPass`.'
      ],
      answer: 1,
      explanation: 'Command-buffer state caching is a huge perf win, UNTIL third-party middleware (like ImGui) records raw Vulkan/DX12 commands directly on the underlying command buffer behind your RHI’s back! Invalidating cached bind state (`m_heapStateOwner = UINT32_MAX` at every `BeginPass`; `ClearBoundGraphicsState()` on `Reset()`) prevents invisible state corruption when mixing engine passes and ImGui.',
      pseudocode: `// ImGui records raw vkCmdBindDescriptorSets() -> invalidates VK_EXT_descriptor_heap push data!
// Next PE BeginPass(): m_heapStateOwner = UINT32_MAX -> forces clean re-push!`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp:214-215
// Raw Vulkan recorded around passes (ImGui) binds native descriptor sets, which invalidate heap push data.
m_heapStateOwner = UINT32_MAX;`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'VulkanCommandBufferImpl::BeginPass', line: 209 }
      ],
      aiTrap: 'AI caches bound pipelines/descriptor heaps inside a `CommandBuffer` wrapper and forgets that ImGui / debug overlay hooks mutate the raw `VkCommandBuffer` / `ID3D12GraphicsCommandList` state underneath.'
    },
    {
      id: 'm3-q9',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'C++'],
      prompt: 'In `Command.h`, `PushConstantsBlock<128>::Set(uint16_t offset, const T &value)` multiplies `offset * 4`. Why are `SetConstantAt(offset, val)` offsets measured in 32-bit (4-byte) units rather than raw bytes?',
      options: [
        'Because GPUs cannot address 1-byte aligned push constants; Vulkan requires 4-byte alignment for `vkCmdPushConstants` and DX12 `SetGraphicsRoot32BitConstants` natively counts 32-bit DWORD values!',
        'Because `float` is 2 bytes on modern GPUs.',
        'Because C++ `memcpy` only copies multiples of 4.',
        'Because push constants are capped at 32 bytes total.'
      ],
      answer: 0,
      explanation: 'Both Vulkan (`offset` and `size` must be multiples of 4; guaranteed minimum max size = 128 bytes = 32 DWORDs) and DX12 (`SetGraphicsRoot32BitConstants(RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues)`) operate in 32-bit words. Using 32-bit slot offsets (`0..31` for 128 bytes) guarantees 4-byte alignment by construction and maps 1:1 to DX12 root constants.',
      pseudocode: `PushConstantsBlock<128> (32 x 32-bit slots):
  SetConstantAt(0, float4) -> bytes [0..15]   (slots 0..3)
  SetConstantAt(4, uint32) -> bytes [16..19]  (slot 4)
  Vulkan: vkCmdPushConstants(cmd, layout, stages, 0, size, data)
  DX12:   m_cmdList->SetGraphicsRoot32BitConstants(DX12_ROOT_CONSTANTS_INDEX /*0*/, numDwords /*<= 32*/, data, 0)`,
      realCode: `// Phasma/Core/Code/API/Command.h:75-82
// offset for every 4 bytes count (minimum alignment), thus for floats, uint32_t, etc.
template <class T>
void Set(uint16_t offset, const T &value) {
    uint16_t offsetBytes = offset * 4;
    PE_ERROR_IF(offsetBytes + sizeof(T) > N, "PushConstants buffer overflow");
    memcpy(&m_data[offsetBytes], &value, sizeof(T));
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.h', symbol: 'PushConstantsBlock::Set', line: 77 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12RootSignature.cpp', symbol: 'DX12_ROOT_CONSTANTS_INDEX', line: 13 }
      ],
      labLink: 'xray',
      aiTrap: 'AI mixes up byte offsets vs 32-bit DWORD offsets when calling DX12 `SetGraphicsRoot32BitConstants` — passing `sizeof(PushStruct)` instead of `sizeof(PushStruct) / 4` overwrites 4× too much root data or fails validation!'
    },
    {
      id: 'm3-q10',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'CommandBuffer'],
      prompt: 'Look at `VulkanCommandBufferImpl::ClearColors` vs `BeginPass(..., PE_LOAD_OP_CLEAR)`: why does `ClearColors` transition the image to `PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL` and call `vkCmdClearColorImage`, instead of clearing inside a render pass?',
      options: [
        '`vkCmdClearColorImage` is faster than `LOAD_OP_CLEAR` on tile GPUs.',
        '`vkCmdClearColorImage` is a clear command (graphics or compute queue) executed OUTSIDE a render pass (PE transitions to `PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL` with `PE_ACCESS_TRANSFER_WRITE` access first), useful for clearing images before compute/copy passes without starting a graphics render pass.',
        'Because `PE_LOAD_OP_CLEAR` only works on depth targets.',
        'Because `vkCmdClearColorImage` works inside `vkCmdBeginRenderPass`.'
      ],
      answer: 1,
      explanation: 'In Vulkan, `vkCmdClearColorImage` is ONLY valid *outside* a render pass and requires `VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL` (or `VK_IMAGE_LAYOUT_GENERAL` / `VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR`). Inside a render pass you use `VK_ATTACHMENT_LOAD_OP_CLEAR` (which is dramatically cheaper on mobile tile-based GPUs because it clears tile SRAM directly without touching DRAM!). Notice PE explicitly flushes barriers (`Image::Barriers` + `FlushBarriers()`) right before `clearColorImage`.',
      pseudocode: `Outside RenderPass: transition -> TRANSFER_DST_OPTIMAL -> vkCmdClearColorImage(...)
Inside RenderPass:  Attachment.loadOp = PE_LOAD_OP_CLEAR  (free fast-clear on TBDR/modern GPUs!)`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp:150-176
FillTransferDstBarriers(images, barriers);
Image::Barriers(m_owner, barriers);
FlushBarriers();
// ...
m_apiHandle.clearColorImage(pe::GetVulkanImage(image), vk::ImageLayout::eTransferDstOptimal, &clearValue, 1, &range);`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'VulkanCommandBufferImpl::ClearColors', line: 150 }
      ],
      aiTrap: 'AI calls `vkCmdClearColorImage` inside an active render pass (strictly forbidden by Vulkan spec — use `vkCmdClearAttachments` or `VK_ATTACHMENT_LOAD_OP_CLEAR` instead!) or forgets to transition the image to `TRANSFER_DST_OPTIMAL` first.'
    },
    {
      id: 'm3-q11',
      type: 'api-match',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'WebGPU', 'CommandBuffer'],
      prompt: 'Match each PhasmaEngine `CommandBuffer` operation to its exact backend API call.',
      leftLabel: 'PhasmaEngine RHI Call',
      rightLabel: 'Native Backend Call',
      pairs: [
        { left: 'CommandBuffer::Begin() [Vulkan]', right: 'vkBeginCommandBuffer(..., VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT)' },
        { left: 'CommandBuffer::End() [WebGPU]', right: 'wgpuCommandEncoderFinish(m_encoder, nullptr) -> WGPUCommandBuffer' },
        { left: 'Queue::Submit() [DX12]', right: 'ID3D12CommandQueue::ExecuteCommandLists(count, lists.data())' },
        { left: 'CommandBuffer::BeginDebugRegion() [DX12]', right: 'ID3D12GraphicsCommandList::BeginEvent / EndEvent (named in PIX and DRED breadcrumbs)' }
      ],
      explanation: 'Every neutral `CommandBuffer` method translates directly into the native command-stream primitive of each backend, while keeping debug regions (`BeginDebugRegion`/`EndDebugRegion`) wired into Vulkan debug utils, DX12 PIX/DRED breadcrumbs, and WebGPU `wgpuCommandEncoderPushDebugGroup`/`wgpuCommandEncoderPopDebugGroup`.',
      pseudocode: `PE CommandBuffer -> Vulkan: vkBeginCommandBuffer / vkEndCommandBuffer / vkQueueSubmit2 (or vkQueueSubmit)
                 -> DX12:   ID3D12GraphicsCommandList::Reset / Close / ExecuteCommandLists
                 -> WebGPU: wgpuDeviceCreateCommandEncoder / Finish / wgpuQueueSubmit`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'Begin / End', line: 47 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12QueueImpl.cpp', symbol: 'Dx12QueueImpl::Submit', line: 33 },
        { file: 'Phasma/Core/Code/API/WebGPU/WebGpuCommandBufferImpl.cpp', symbol: 'End', line: 131 }
      ],
      aiTrap: 'AI forgets that DX12 `ID3D12GraphicsCommandList` starts OPEN after creation (so calling `Reset()` without `Close()` first fails) or forgets to pop debug groups before `wgpuCommandEncoderFinish`.'
    },
    {
      id: 'm3-q12',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'CommandBuffer'],
      prompt: 'Look at `Dx12CommandBufferImpl.cpp`: why does `UsesComputeRootSignature(pipeline)` return `true` for BOTH `Pipeline::Type::Compute` AND `Pipeline::Type::RayTracing`?',
      options: [
        'Because DX12 ray tracing cannot use root signatures.',
        'Because in DirectX 12 (`ID3D12GraphicsCommandList4::DispatchRays`), DXR global root signatures and descriptor tables are bound through the COMPUTE bind point (`SetComputeRootSignature` / `SetComputeRootDescriptorTable` / `SetComputeRoot32BitConstants`), never the graphics bind point!',
        'Because PE emulates ray tracing with compute shaders on DX12.',
        'Because DX12 only has compute pipelines.'
      ],
      answer: 1,
      explanation: 'In DX12, Graphics (`SetGraphicsRoot*`) and Compute (`SetComputeRoot*`) are separate root-argument slots on the command list. DirectX Raytracing (`DispatchRays`) shares the **Compute** root signature bind point! Binding root constants or descriptor tables with `SetGraphicsRoot*` before `DispatchRays` leaves the raytracing shaders reading unbound/garbage descriptors.',
      pseudocode: `if pipeline.type == Compute || pipeline.type == RayTracing:
    cmdList->SetComputeRootSignature(rootSig)
    cmdList->SetComputeRootDescriptorTable(...)
    cmdList->SetComputeRoot32BitConstants(...)
else:
    cmdList->SetGraphicsRootSignature(rootSig)
    ...`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp:37-40
bool UsesComputeRootSignature(const Pipeline *pipeline) {
    return IsComputePipeline(pipeline) || IsRayTracingPipeline(pipeline);
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'UsesComputeRootSignature', line: 37 }
      ],
      aiTrap: 'AI calls `SetGraphicsRootDescriptorTable` before `DispatchRays` because it treats ray tracing as a rendering pass — resulting in black output or DX12 device removal.'
    },
    {
      id: 'm3-q13',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'C++'],
      prompt: 'Why does `CommandBuffer::Begin()` open a neutral outer debug region (`BeginDebugRegion(m_name)`) and `CommandBuffer::End()` close it before `m_impl->End()`?',
      options: [
        'Because Vulkan requires at least one debug label per command buffer.',
        'It drives the per-frame outer `GpuTimer` (depth 0) that `ProfilerWidget` reads, ensuring every individual render pass timer sits at depth >= 1 (and also brackets the full command buffer cleanly in RenderDoc/PIX).',
        'To flush pipeline barriers automatically.',
        'Because `m_impl->End()` does not close debug regions on WebGPU.'
      ],
      answer: 1,
      explanation: 'In `Command.cpp:87-90`, the outer `BeginDebugRegion(m_name)` creates the root frame GPU timer scope so every pass sits cleanly nested underneath it (`depth >= 1`) in PE’s GPU profiler table, and the same region names the whole command buffer in RenderDoc and PIX captures.',
      pseudocode: `CommandBuffer::Begin():
  m_impl->Begin()
  BeginDebugRegion(m_name)   // depth 0 frame timer
... passes record at depth >= 1 ...
CommandBuffer::End():
  EndDebugRegion()           // closes depth 0 timer BEFORE backend End()!
  m_impl->End()`,
      realCode: `// Phasma/Core/Code/API/Command.cpp:87-90
// Neutral outer debug-region wrap: drives the per-frame GpuTimer that
// ProfilerWidget reads, and gives every per-pass timer a depth >= 1
// (the GPU/Table widget hides depth==0 entries).
BeginDebugRegion(m_name);`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'CommandBuffer::Begin / End', line: 77 }
      ],
      aiTrap: 'AI places `EndDebugRegion()` AFTER `vkEndCommandBuffer()` / `cmdList->Close()` — recording any command (even a debug label or timestamp!) after ending a command buffer is an immediate API error.'
    },
    {
      id: 'm3-q14',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'CommandBuffer'],
      prompt: 'When `CommandBuffer::End()` runs on Vulkan (`VulkanCommandBufferImpl::End`), why MUST it call `FlushBarriers()` right before `m_apiHandle.end()`?',
      options: [
        'Because `vkEndCommandBuffer` automatically inserts barriers.',
        'Because PE batches `BufferBarrier`, `ImageBarrier`, and `MemoryBarrier` into `m_pending*Barriers` vectors to emit a single `vkCmdPipelineBarrier2` — if the last operation in a command buffer is a trailing transition (like transitioning the swapchain image to `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR`), failing to flush before `end()` would drop that final barrier completely!',
        'Because `FlushBarriers` destroys the command pool.',
        'To wait for the GPU on the CPU before `vkEndCommandBuffer`.'
      ],
      answer: 1,
      explanation: 'Deferred barrier batching coalesces back-to-back barriers into one `vkCmdPipelineBarrier2` (huge driver & GPU win), flushing right before any draw/dispatch/copy/pass. The one place no subsequent command follows is the END of the command buffer — e.g., transitioning the swapchain backbuffer to `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR`! Flushing in `End()` guarantees trailing barriers are never lost.',
      pseudocode: `// Trailing swapchain transition at end of frame:
cmd->ImageBarrier(swapchainImg -> PE_IMAGE_LAYOUT_PRESENT_SRC)  // queued in m_pendingImageBarriers
cmd->End():
  FlushBarriers()  // MUST emit vkCmdPipelineBarrier2 here!
  vkEndCommandBuffer()`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp:60-68
void VulkanCommandBufferImpl::End() {
    PE_ERROR_IF(!m_owner->m_recording, "CommandBuffer::End: CommandBuffer is not in recording state!");
    PE_ERROR_IF(m_owner->m_threadId != std::this_thread::get_id(), "CommandBuffer::End: CommandBuffer is used in a different thread!");
    FlushBarriers();
    m_apiHandle.end();
    m_owner->m_recording = false;
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'VulkanCommandBufferImpl::End / FlushBarriers', line: 60 }
      ],
      labLink: 'barrier',
      aiTrap: 'AI barrier-batching implementations often forget `FlushBarriers()` inside `End()` — causing the swapchain image to arrive at `vkQueuePresentKHR` still in `VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL` or `VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`!'
    },
    {
      id: 'm3-q15',
      type: 'order',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'CommandBuffer'],
      prompt: 'Order the exact steps PhasmaEngine uses for a one-shot synchronous GPU utility submission (like `SceneRendererCore::ReloadSkyFromSettings` or `RHI::GetDx12FillSource`).',
      items: [
        '`CommandBuffer *cmd = queue->AcquireCommandBuffer();`',
        '`cmd->Begin();` (resets command buffer & starts recording)',
        'Record upload/copy + explicit `BufferBarrier` / `ImageBarrier` to final read state',
        '`cmd->End();` (flushes trailing barriers & closes command buffer)',
        '`queue->Submit(1, &cmd, nullptr, nullptr);` (signals timeline counter `m_submission`)',
        '`cmd->Wait();` then `cmd->Return();` (waits on `cmd->m_submission`, runs `m_afterWaitCallbacks`, pushes back to pool free stack)'
      ],
      explanation: 'This exact 6-step pattern appears across PE (`RHI.cpp`, `SceneRendererCore.cpp`, the WebGPU test `RhiDraw.cpp`). Crucially, `cmd->Wait()` MUST run BEFORE `cmd->Return()`, otherwise another caller could acquire and `Reset()` `cmd` while the GPU is still executing it — and `cmd->Wait()` is what safely fires `m_afterWaitCallbacks` to recycle staging buffers!',
      pseudocode: `cmd = queue->AcquireCommandBuffer()
cmd->Begin()
  // record copies + barriers
cmd->End()
queue->Submit(1, &cmd, nullptr, nullptr)
cmd->Wait()    // waits on monotonic timeline value; fires m_afterWaitCallbacks
cmd->Return()  // safe to return to thread's CommandPool free stack`,
      realCode: `// Phasma/Core/Code/API/RHI.cpp:2949-2963
CommandBuffer *cmd = m_mainQueue->AcquireCommandBuffer();
cmd->Begin();
cmd->CopyBufferStaged(src, pattern.data(), kSize, 0);
// ...
cmd->BufferBarrier(barrier);
// ...
cmd->End();
m_mainQueue->Submit(1, &cmd, nullptr, nullptr);
cmd->Wait();
cmd->Return();`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.cpp', symbol: 'RHI::GetDx12FillSource', line: 2926 },
        { file: 'Phasma/Runtime/Code/Render/SceneRendererCore.cpp', symbol: 'ReloadSkyFromSettings', line: 157 }
      ],
      liveLab: 'cpp-timeline-deletion',
      aiTrap: 'AI often calls `cmd->Return()` right after `queue->Submit()` without `cmd->Wait()` — the very next upload re-acquires the same `CommandBuffer` and calls `vkResetCommandBuffer` while it is still pending on the GPU!'
    }
  ]
});
