// Module 2: Device, Queues, Surface, Swapchain & Frame Loop
window.PE_MODULES.push({
  id: 'm2-device-swapchain',
  title: 'Device, Queues, Swapchain & Frame Loop',
  shortTitle: 'Device & Swapchain',
  summary: 'API selection, GPU capability probing, Vulkan vs DX12 vs WebGPU swapchains, present pacing (VK_KHR_present_wait2 / DXGI waitable object), queue thread-safety, and PhasmaEngine’s frame loop.',
  focusTags: ['Vulkan', 'DX12', 'WebGPU', 'Swapchain', 'Queue', 'Frame Loop'],
  questions: [
    {
      id: 'm2-q1',
      type: 'order',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Sync', 'Pipeline'],
      prompt: 'Put PhasmaEngine’s per-frame render & present lifecycle (`SceneFrameResources.cpp`) in the exact order it executes for frame slot `frame = RHII.GetFrameIndex()`.',
      items: [
        'Wait for previous submission on cmds[frame] (`WaitPreviousSceneFrameCommand`), then `FlushDeletionQueue(frame)` & `StagingManager::RemoveUnused()`',
        'Acquire swapchain image: `imageIndex = swapchain->AquireNextImage(acquireSemaphores[frame])`',
        'Record frame commands (`RenderGraph::Execute(cmd)` + `BlitToSwapchain`)',
        'Submit to main queue waiting on `acquireSemaphores[frame]` and signaling `submitSemaphores[imageIndex]` + monotonic `m_submissionsSemaphore`',
        'Present `imageIndex` on swapchain waiting on `submitSemaphores[imageIndex]`'
      ],
      explanation: 'Waiting on `cmds[frame]` FIRST guarantees the CPU does not overwrite command buffers, per-frame descriptors, or deferred deletions still in flight from frame `N - swapchainCount`. Only then do we acquire an image with `acquireSemaphores[frame]`, record, submit (signaling `submitSemaphores[imageIndex]`), and present.',
      pseudocode: `frame = frameCounter % swapchainCount
1. Wait(cmds[frame]) -> FlushDeletionQueue(frame) -> Staging.RemoveUnused()
2. imgIdx = Swapchain.AquireNextImage(signal: acquireSem[frame])
3. Record(cmds[frame], imgIdx)
4. Queue.Submit(cmds[frame], wait: acquireSem[frame], signal: submitSem[imgIdx] & timeline++)
5. Queue.Present(imgIdx, wait: submitSem[imgIdx])`,
      realCode: `// Phasma/Runtime/Code/Render/SceneFrameResources.cpp:27-30, 57-80
const uint32_t frame = RHII.GetFrameIndex();
WaitSceneFrameCommand(cmds[frame]);
RHII.FlushDeletionQueue(frame);
RHII.GetStagingManager()->RemoveUnused();
// ...
Semaphore *acquireSemaphore = acquireSemaphores[frame];
// ...
imageIndex = swapchain->AquireNextImage(acquireSemaphore);
// ...
frameCmd = recordFrame(imageIndex);
// ...
Semaphore *submitSemaphore = submitSemaphores[imageIndex];
// ...
queue->Submit(1, &frameCmd, acquireSemaphore, submitSemaphore);
// ...
queue->Present(swapchain, imageIndex, submitSemaphore);`,
      refs: [
        { file: 'Phasma/Runtime/Code/Render/SceneFrameResources.cpp', symbol: 'WaitPreviousSceneFrameCommand', line: 22 },
        { file: 'Phasma/Runtime/Code/Render/SceneFrameResources.cpp', symbol: 'SubmitAndPresentSceneFrame', line: 45 }
      ],
      labLink: 'swimlane',
      aiTrap: 'AI frequently calls `FlushDeletionQueue` BEFORE waiting on the previous frame’s fence, destroying buffers while the GPU is still drawing frame N-2.'
    },
    {
      id: 'm2-q2',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'Sync'],
      prompt: 'Why does `pe::Queue` hold a `std::mutex m_submitMutex` locked across `Queue::Submit`, `Queue::Present`, and `Queue::WaitIdle`?',
      options: [
        'Because GPU shaders cannot run concurrently on a graphics queue.',
        'Vulkan requires host access to a `VkQueue` (`vkQueueSubmit`/`vkQueuePresentKHR`) to be externally synchronized (D3D12 serializes concurrent submissions itself), AND locking `m_submitMutex` around `++m_submission` keeps the monotonic timeline counter in exact lockstep with actual GPU submission order when background loader threads submit to the same queue!',
        'Only because SDL2 requires a mutex around `Present`.',
        'Because `std::atomic_uint64_t` cannot be incremented without a mutex.'
      ],
      answer: 1,
      explanation: 'Even if `m_submission` is atomic, doing `val = ++m_submission;` OUTSIDE the submit lock creates a classic race: Thread A gets `val=5`, Thread B gets `val=6`, Thread B enters `vkQueueSubmit` FIRST and signals `6`, and then Thread A submits `5` (which Vulkan forbids: a timeline signal value must be greater than the current value of the semaphore, VUID-VkSubmitInfo-pSignalSemaphores-03242). Holding `m_submitMutex` around both `++m_submission` and `m_impl->Submit(...)` guarantees strict monotonic submission order.',
      pseudocode: `// WITHOUT mutex around (++counter + Submit):
//   Thread A: val = 5  (preempted!)
//   Thread B: val = 6 -> vkQueueSubmit(signal 6)  // GPU reaches 6!
//   Thread A: vkQueueSubmit(signal 5)             // ILLEGAL! Timeline cannot go backwards!
// WITH m_submitMutex:
//   lock(m_submitMutex) { val = ++m_submission; impl->Submit(..., val); }`,
      realCode: `// Phasma/Core/Code/API/Queue.cpp:121-128
void Queue::Submit(uint32_t commandBuffersCount, CommandBuffer *const *commandBuffers, Semaphore *wait, Semaphore *signal) {
    // Externally synchronize queue host-access; also keeps the assigned timeline value in lockstep
    // with the actual vkQueueSubmit order (a worker-thread cook/load submits to this same queue).
    std::lock_guard<std::mutex> lock(m_submitMutex);
    const uint64_t value = ++m_submission;
    m_impl->Submit(commandBuffersCount, commandBuffers, wait, signal, m_submissionsSemaphore, value);
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Queue.cpp', symbol: 'Queue::Submit', line: 121 },
        { file: 'Phasma/Core/Code/API/Queue.h', symbol: 'Queue::m_submitMutex', line: 74 }
      ],
      liveLab: 'cpp-timeline-deletion',
      aiTrap: 'AI thinks making `m_submission` a `std::atomic` makes multi-threaded `Queue::Submit` thread-safe — forgetting both Vulkan’s external-sync rule on `VkQueue` and the timeline ordering inversion between `++counter` and `vkQueueSubmit`!'
    },
    {
      id: 'm2-q3',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'Swapchain'],
      prompt: 'In `VulkanQueueImpl::Present`, why does PhasmaEngine deliberately treat `vk::Result::eSuboptimalKHR` as benign success instead of immediately throwing `SwapchainOutOfDateError` to recreate the swapchain?',
      options: [
        'Because `eSuboptimalKHR` means the GPU has hung.',
        'Because PE creates swapchains with `preTransform = eIdentity` instead of `currentTransform` (so Android’s compositor handles panel rotation); some drivers then report `VK_SUBOPTIMAL_KHR` on every single present, so treating it as out-of-date would rebuild the swapchain every frame!',
        'Because Vulkan forbids recreating a swapchain after `eSuboptimalKHR`.',
        'Because `eSuboptimalKHR` only happens on NVIDIA desktop GPUs.'
      ],
      answer: 1,
      explanation: 'On rotated mobile panels (e.g., landscape app on a portrait display), `currentTransform` is `ROTATE_90`. If you pass `eIdentity` so you don’t have to pre-rotate projection matrices and blits, the compositor rotates for you and legally returns `VK_SUBOPTIMAL_KHR` on every present. Only `VK_ERROR_OUT_OF_DATE_KHR` (actual size/surface invalidation) should force a rebuild.',
      pseudocode: `res = vkQueuePresentKHR(queue, &presentInfo)
if res == VK_ERROR_OUT_OF_DATE_KHR:
    throw SwapchainOutOfDateError -> EventSystem::PushEvent(EventType::Resize) -> recreate swapchain
// VK_SUBOPTIMAL_KHR is a success code; with preTransform=IDENTITY some drivers return it on every present. Do NOT rebuild every frame.`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanQueueImpl.cpp:209-218
auto result = m_apiHandle.presentKHR(pi);
// VK_SUBOPTIMAL_KHR is a success code (vulkan.hpp returns it, does not throw). We
// deliberately create the swapchain with preTransform=IDENTITY instead of currentTransform
// (see VulkanSwapchainImpl) so the compositor handles Android panel rotation; some drivers
// then report every present as suboptimal. That is expected and benign here — treating it
// as out-of-date would rebuild the swapchain every frame. Only a genuine
// VK_ERROR_OUT_OF_DATE_KHR (the surface actually changed size) rebuilds, via the frame
// loop's SwapchainOutOfDateError handler.
if (result != vk::Result::eSuccess && result != vk::Result::eSuboptimalKHR)
    PE_ERROR("[Queue] Failed to present swapchain image!");`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanQueueImpl.cpp', symbol: 'VulkanQueueImpl::Present', line: 176 },
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanSwapchainImpl.cpp', symbol: 'VulkanSwapchainImpl (chosenTransform)', line: 54 }
      ],
      aiTrap: 'Every AI Vulkan tutorial writes `if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) RecreateSwapchain();` — on Android with `preTransform = IDENTITY`, that rebuilds the swapchain every single frame!'
    },
    {
      id: 'm2-q4',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'Swapchain'],
      prompt: 'Look at `Dx12SwapchainImpl.cpp` when creating a DXGI swapchain (`DXGI_SWAP_EFFECT_FLIP_DISCARD`). Why does PE enable `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` ONLY when NOT using `PE_PRESENT_MODE_IMMEDIATE` (tearing)?',
      options: [
        'Because `FLIP_DISCARD` does not support tearing.',
        'Because the waitable object (with `SetMaximumFrameLatency(1)`) is PE\'s FIFO pacing gate, while IMMEDIATE (`Present(0, DXGI_PRESENT_ALLOW_TEARING)`) is meant to run uncapped, so it skips that wait; any other requested mode falls back to FIFO with the waitable object.',
        'Because `IDXGISwapChain3` only exists in Immediate mode.',
        'Because Windows forbids `ALLOW_TEARING` in windowed mode.'
      ],
      answer: 1,
      explanation: 'In DX12 flip-model swapchains (`DXGI_SWAP_EFFECT_FLIP_DISCARD`), PE pairs `PE_PRESENT_MODE_FIFO` with `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` limited to one queued frame (`SetMaximumFrameLatency(1)`), so the CPU does not queue frames ahead of the display. Whenever `SupportsAllowTearing()` is true PE creates the swapchain with `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`, so `PE_PRESENT_MODE_IMMEDIATE` can present with sync interval `0` and `DXGI_PRESENT_ALLOW_TEARING`. PE always disables Alt+Enter (`DXGI_MWA_NO_ALT_ENTER`) because the engine drives present mode itself.',
      pseudocode: `useImmediate = (requested == IMMEDIATE) && SupportsAllowTearing()
useWaitable  = !useImmediate  // FIFO paced via waitable object
sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD
sc.Flags = (allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0) | (useWaitable ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0)
factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER)`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12SwapchainImpl.cpp:47-50, 72-82
m_allowTearing = rhi->SupportsAllowTearing();
const bool useImmediate = m_owner->m_presentMode == PE_PRESENT_MODE_IMMEDIATE && m_allowTearing;
const bool useFrameLatencyWaitableObject = !useImmediate;
m_owner->m_presentMode = useImmediate ? PE_PRESENT_MODE_IMMEDIATE : PE_PRESENT_MODE_FIFO;
// ...
sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
// ...
sc.Flags = (m_allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0) |
           (useFrameLatencyWaitableObject ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0);
// ...
factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12SwapchainImpl.cpp', symbol: 'Dx12SwapchainImpl', line: 33 }
      ],
      aiTrap: 'AI frequently passes `DXGI_PRESENT_ALLOW_TEARING` with `SyncInterval = 1` (invalid!) or uses legacy `DXGI_SWAP_EFFECT_DISCARD` (which is illegal on D3D12 — D3D12 requires `DXGI_SWAP_EFFECT_FLIP_DISCARD` or `DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL`).'
    },
    {
      id: 'm2-q5',
      type: 'mcq',
      difficulty: 'core',
      tags: ['WebGPU', 'Swapchain'],
      prompt: 'Look at `WebGpuQueueImpl::Present` in PhasmaEngine — its function body is completely empty! Why does PE NOT call `wgpuSurfacePresent` in the browser WebGPU backend?',
      options: [
        'Because WebGPU cannot render to a canvas.',
        'Because in browser WebGPU (Emscripten/JSPI), the browser compositor presents the canvas automatically when the `requestAnimationFrame` callback yields (`PeAwaitAnimationFrame`); calling `wgpuSurfacePresent` aborts!',
        'Because WebGPU presents inside `wgpuQueueSubmit` automatically on desktop and web.',
        'Because `Swapchain::Present` already calls `wgpuSurfacePresent`.'
      ],
      answer: 1,
      explanation: 'WebGPU in the browser has no explicit swapchain present call — the browser compositor latches the configured canvas texture when JavaScript returns control to the event loop (`requestAnimationFrame`). PE suspends the main loop via Emscripten JSPI (`EM_ASYNC_JS` `PeAwaitAnimationFrame`), so `WebGpuQueueImpl::Present` is intentionally a no-op.',
      pseudocode: `// Browser WebGPU frame end:
wgpuQueueSubmit(queue, 1, &cmdBuffer);
// NO wgpuSurfacePresent()!
PeAwaitAnimationFrame(); // yields via JSPI -> browser composites canvas!`,
      realCode: `// Phasma/Core/Code/API/WebGPU/WebGpuQueueImpl.cpp:60-63
void WebGpuQueueImpl::Present(Swapchain *, uint32_t, Semaphore *)
{
    // The browser presents the canvas when the frame callback returns (decision 4); wgpuSurfacePresent aborts.
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/WebGPU/WebGpuQueueImpl.cpp', symbol: 'WebGpuQueueImpl::Present', line: 60 },
        { file: 'Phasma/Runtime/Code/Runtime/PlayerHost.cpp', symbol: 'PeAwaitAnimationFrame', line: 51 }
      ],
      aiTrap: 'AI ports native Dawn/wgpu-native code to Emscripten WebGPU and leaves `wgpuSurfacePresent()` in place, immediately aborting the browser player on frame 1.'
    },
    {
      id: 'm2-q6',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'Swapchain'],
      prompt: 'In `VulkanSwapchainImpl.cpp`, why does PE check `if (capabilities.currentExtent.width != UINT32_MAX)` before clamping `surface->GetActualExtent()` to `[minImageExtent, maxImageExtent]`?',
      options: [
        '`UINT32_MAX` indicates the window is minimized (0×0).',
        'Per the Vulkan spec, `currentExtent` is the surface size, or the special value `0xFFFFFFFF` meaning the swapchain extent decides it; PE uses `currentExtent` whenever it is defined and only chooses its own clamped extent when it equals `UINT32_MAX` (e.g. Wayland).',
        'Because `minImageExtent` is always 0 on Windows.',
        'Because `UINT32_MAX` enables HDR swapchains.'
      ],
      answer: 1,
      explanation: 'Vulkan’s `VkSurfaceCapabilitiesKHR::currentExtent` uses the sentinel `0xFFFFFFFF` (`UINT32_MAX`) to mean "the surface size will be determined by the swapchain extent you specify." On Windows/X11/Android it is defined and PE uses it as-is (the PE source notes that on Android `minImageExtent`/`maxImageExtent` can still allow a range, but the image size must match the surface size SDL reports); on Wayland it is `UINT32_MAX` and PE clamps its extent between `minImageExtent` and `maxImageExtent`.',
      pseudocode: `if caps.currentExtent.width != UINT32_MAX:
    extent = caps.currentExtent            // Win32 / X11 / Android
else:
    extent = clamp(windowSize, caps.min, caps.max)  // Wayland`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanSwapchainImpl.cpp:31-44
if (capabilities.currentExtent.width != UINT32_MAX) {
    chosenExtent = capabilities.currentExtent;
} else {
    const Rect2Du &actualExtent = surface->GetActualExtent();
    chosenExtent.width = std::clamp(actualExtent.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
    chosenExtent.height = std::clamp(actualExtent.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanSwapchainImpl.cpp', symbol: 'VulkanSwapchainImpl', line: 20 }
      ],
      aiTrap: 'AI passes `SDL_GetWindowSize` blindly into `imageExtent` (breaking HiDPI Retina/Wayland where drawable pixels != logical window coordinates) or crashes with 0×0 extent on Win32 minimize.'
    },
    {
      id: 'm2-q7',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'Swapchain'],
      prompt: 'Why does `VulkanSwapchainImpl` choose `desiredImageCount = 2` on desktop, `3` on Android, and `minImageCount + 1` on Mesa Dozen (Vulkan-over-D3D12)?',
      options: [
        'Vulkan forbids `minImageCount == 2` on Android.',
        'Desktop `2` avoids NVIDIA `IMMEDIATE` burst-throttle stalls in `vkAcquireNextImageKHR`; Android FIFO benefits from triple-buffering (`3`) so acquire is less likely to stall when a frame overshoots VSync; Mesa Dozen (Vulkan over D3D12 on WSLg) has been fragile with two images, so it keeps one image of slack above the driver minimum.',
        'More swapchain images always reduce input latency.',
        'Because `RHI::GetFrameIndex()` only works for 2 or 3 images.'
      ],
      answer: 1,
      explanation: 'Swapchain image count is a latency-vs-throughput tradeoff with real driver quirks! Triple buffering reduces VSync hitching on mobile FIFO (`PE_ANDROID`), while 2 images on desktop avoids NVIDIA’s `IMMEDIATE` acquire burst-throttling (PE’s DX12 swapchain itself asks for 3 backbuffers). And always clamp `desiredImageCount` against `[minImageCount, maxImageCount]` (remembering `maxImageCount == 0` means "unlimited"!).',
      pseudocode: `desired = ANDROID ? 3 : (Dozen ? caps.minImageCount + 1 : 2)
desired = max(desired, caps.minImageCount)
if caps.maxImageCount > 0: desired = min(desired, caps.maxImageCount)`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanSwapchainImpl.cpp:83-91
#if defined(PE_ANDROID)
uint32_t desiredImageCount = 3u;
#else
uint32_t desiredImageCount = RHII.UsesDozenVulkan() ? capabilities.minImageCount + 1u : 2u;
#endif
if (desiredImageCount < capabilities.minImageCount) desiredImageCount = capabilities.minImageCount;
if (capabilities.maxImageCount > 0 && desiredImageCount > capabilities.maxImageCount) desiredImageCount = capabilities.maxImageCount;`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanSwapchainImpl.cpp', symbol: 'VulkanSwapchainImpl (desiredImageCount)', line: 84 }
      ],
      aiTrap: 'AI writes `std::min(desired, caps.maxImageCount)` WITHOUT checking `caps.maxImageCount > 0`! A surface may report `maxImageCount == 0` ("no upper limit"), which clamps `minImageCount` to `0`, an invalid `vkCreateSwapchainKHR` argument (it must be at least the surface\'s `minImageCount`)!'
    },
    {
      id: 'm2-q8',
      type: 'api-match',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'WebGPU', 'Swapchain'],
      prompt: 'Match each Swapchain & Pacing primitive to its exact backend API.',
      leftLabel: 'Concept',
      rightLabel: 'Backend API Mechanism',
      pairs: [
        { left: 'Vulkan FIFO frame-latency pacing', right: 'VK_KHR_present_wait2 + VkPresentId2KHR (else VK_KHR_present_wait + VkPresentIdKHR) chained on VkPresentInfoKHR' },
        { left: 'DX12 FIFO frame-latency pacing', right: 'DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT + IDXGISwapChain3' },
        { left: 'Vulkan acquire next backbuffer', right: 'vkAcquireNextImageKHR (signals binary acquireSemaphore)' },
        { left: 'DX12 query active backbuffer index', right: 'IDXGISwapChain3::GetCurrentBackBufferIndex()' }
      ],
      explanation: 'Notice a huge conceptual difference: Vulkan’s `vkAcquireNextImageKHR` can block and asynchronously signals a GPU binary semaphore when the image is actually safe to draw into; DX12’s `GetCurrentBackBufferIndex()` is instantaneous and synchronous, relying on the swapchain waitable object and your per-frame `ID3D12Fence` for pacing.',
      pseudocode: `Vulkan: vkAcquireNextImageKHR(..., signal: acquireSem) -> returns imgIdx
DX12:   WaitForSingleObject(waitableObj) -> imgIdx = swapchain->GetCurrentBackBufferIndex()
WebGPU: wgpuSurfaceGetCurrentTexture(surface, &tex) -> browser owns presentation`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanSwapchainImpl.cpp', symbol: 'VulkanSwapchainImpl (presentWait2)', line: 119 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12SwapchainImpl.cpp', symbol: 'GetCurrentBackBufferIndex', line: 97 }
      ],
      labLink: 'swimlane',
      aiTrap: 'AI often assumes DX12 needs an acquire semaphore like Vulkan or tries to wait on a binary Vulkan semaphore from the CPU (impossible — binary semaphores are GPU-only!).'
    },
    {
      id: 'm2-q9',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12'],
      prompt: 'Look at the initial tracked layout of the swapchain images (`"Swapchain_image_" + std::to_string(i)`) created in `VulkanSwapchainImpl` vs `Dx12SwapchainImpl`. What subtle difference exists between the two?',
      options: [
        'Both start in `PE_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`.',
        'Vulkan initializes swapchain images to `PE_IMAGE_LAYOUT_UNDEFINED` (Vulkan spec: newly created swapchain images have undefined layout), whereas DX12 initializes them to `PE_IMAGE_LAYOUT_PRESENT_SRC` (`D3D12_RESOURCE_STATE_PRESENT` / `COMMON`).',
        'DX12 initializes swapchain images to `TRANSFER_DST`.',
        'Vulkan initializes swapchain images to `PRESENT_SRC`.'
      ],
      answer: 1,
      explanation: 'In Vulkan, freshly returned `vkGetSwapchainImagesKHR` images start in `VK_IMAGE_LAYOUT_UNDEFINED` (you MUST transition from `UNDEFINED` before first render/present). In DX12, backbuffers retrieved from `IDXGISwapChain::GetBuffer` start in `D3D12_RESOURCE_STATE_COMMON` (identical bit value `0` to `D3D12_RESOURCE_STATE_PRESENT`). Tracking the wrong initial state triggers instant barrier validation errors on frame 0!',
      pseudocode: `Vulkan initial swapchain layout: VK_IMAGE_LAYOUT_UNDEFINED
DX12   initial swapchain state:  D3D12_RESOURCE_STATE_PRESENT (== COMMON == 0)`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanSwapchainImpl.cpp:165
info.layout = PE_IMAGE_LAYOUT_UNDEFINED;
// Phasma/Core/Code/API/DX12/Dx12SwapchainImpl.cpp:152
info.layout = PE_IMAGE_LAYOUT_PRESENT_SRC;`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanSwapchainImpl.cpp', symbol: 'initial info.layout', line: 165 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12SwapchainImpl.cpp', symbol: 'initial info.layout', line: 152 }
      ],
      aiTrap: 'AI sets initial Vulkan swapchain layout to `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` on frame 0, immediately triggering a Vulkan validation error (VUID-VkImageMemoryBarrier-oldLayout-01197: `oldLayout` must be `VK_IMAGE_LAYOUT_UNDEFINED` or the current layout).'
    },
    {
      id: 'm2-q10',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'C++'],
      prompt: 'In `GraphicsApiSelection.h` / `GraphicsApiSelection.cpp`, what is the precedence order PhasmaEngine uses to choose the graphics API (`Vulkan` / `DX12` / `WebGPU`)?',
      options: [
        'Runtime config JSON overrides CLI flags.',
        'Command-line flag (`--api`) > Environment variable (`PHASMA_API`) > Runtime config (`phasma_settings.json`) > Built-in default (`Vulkan` desktop / `WebGPU` web).',
        'Environment variable always wins over CLI flags.',
        'It is hardcoded at CMake configure time.'
      ],
      answer: 1,
      explanation: 'Explicit user invocation (`--api dx12`) always wins over the `PHASMA_API` environment variable, which wins over `phasma_settings.json` (`graphics_api` / `api`), which falls back to built-in defaults (`Vulkan` on desktop, `WebGPU` on web). Note that `--shader-compiler` uses CLI > `phasma_settings.json` > `dxc` (no env var). This lets CI, pool tests, and debugging sessions override settings without mutating config files.',
      pseudocode: `Graphics API:    CLI (--api) > Env (PHASMA_API) > phasma_settings.json > Built-in Default
Shader Compiler: CLI (--shader-compiler) > phasma_settings.json > dxc`,
      realCode: `// Phasma/Core/Code/API/GraphicsApiSelection.h:8-14
enum class GraphicsApiSelectionSource : uint8_t {
    CommandLine,
    Environment,
    RuntimeConfig,
    BuiltInDefault
};`,
      refs: [
        { file: 'Phasma/Core/Code/API/GraphicsApiSelection.h', symbol: 'GraphicsApiSelectionSource', line: 8 }
      ],
      aiTrap: 'AI often parses `phasma_settings.json` AFTER CLI flags and accidentally overwrites `--api dx12` with whatever was saved in the config file.'
    },
    {
      id: 'm2-q11',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'C++'],
      prompt: 'How does PhasmaEngine’s `FrameTimer::EndFrame` cap unfocused background windows to 30 FPS without spinning the CPU or causing catch-up frame bursts after a debugger pause?',
      options: [
        'It busy-loops `while (now < deadline) {}` for sub-microsecond accuracy.',
        'It sleeps using a Windows high-resolution waitable timer (falling back to stdlib wait), advances the deadline by a fixed period on a steady clock, resets missed deadlines after long stalls (no catch-up burst), and lifts the cap whenever any SDL window in the process is focused.',
        'It calls `vkDeviceWaitIdle()` every 33 ms.',
        'It changes the swapchain present mode to `FIFO` every time focus is lost.'
      ],
      answer: 1,
      explanation: 'Busy-spinning burns 100% of a CPU core in the background; `Sleep(33)` drifts and accumulates error. A steady-clock fixed-period deadline with a high-res waitable timer sleeps with zero CPU spin, avoids drift, and resets the deadline after stalls so you never get a flurry of fast catch-up frames.',
      pseudocode: `if SDL_GetKeyboardFocus() || targetFps == 0 || !m_backgroundCap:
    m_nextFrame = {}; return                       // focused or cap off: no wait
if now < m_nextFrame:
    wait on high-resolution waitable timer (else sleep_until)  // zero CPU spin
m_nextFrame += frameDuration                       // fixed period, no drift
if m_nextFrame <= now: m_nextFrame = now + frameDuration  // reset after stall -> no catch-up burst!`,
      realCode: `// Phasma/Core/Code/Base/Timer.cpp:104, 117-134
if (SDL_GetKeyboardFocus() || targetFps == 0 || !m_backgroundCap)
// ...
if (Clock::now() < m_nextFrame)
{
#if defined(PE_WIN32)
    static std::unique_ptr<void, decltype(&CloseHandle)> timer(
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE), &CloseHandle);
    // ...
    if (!timer || !SetWaitableTimer(timer.get(), &dueTime, 0, nullptr, nullptr, FALSE) ||
        WaitForSingleObject(timer.get(), INFINITE) != WAIT_OBJECT_0)
#endif
        std::this_thread::sleep_until(m_nextFrame);
}
// Carry the deadline forward so late wake-ups do not accumulate.
m_nextFrame += frameDuration;
const auto afterWait = Clock::now();
if (m_nextFrame <= afterWait)
    m_nextFrame = afterWait + frameDuration;`,
      refs: [
        { file: 'Phasma/Core/Code/Base/Timer.cpp', symbol: 'FrameTimer::EndFrame', line: 101 },
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Background Frame Pacing', line: 31 }
      ],
      aiTrap: 'AI writes `std::this_thread::sleep_for(33ms - frameTime)` which ignores Windows default 15.6 ms timer granularity, OR uses `deadline += period` without clamping after a breakpoint stall.'
    },
    {
      id: 'm2-q12',
      type: 'code-audit',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'Swapchain', 'AI-Trap'],
      prompt: 'An AI generated this frame loop handler for `SwapchainOutOfDateError` and `PresentWaitTimeoutError`. Click the buggy line(s) and pick why it breaks PE’s runtime.',
      codeLines: [
        'try {',
        '    uint32_t img = swapchain->AquireNextImage(acquireSem[frame]);',
        '    cmds[frame] = recordFrame(img);',
        '    queue->Submit(1, &cmds[frame], acquireSem[frame], submitSem[frame]);',
        '    queue->Present(swapchain, img, submitSem[frame]);',
        '} catch (const PresentWaitTimeoutError &) {',
        '    EventSystem::PushEvent(EventType::Resize);',
        '} catch (const SwapchainOutOfDateError &) {',
        '    EventSystem::PushEvent(EventType::Resize);',
        '}'
      ],
      bugLines: [4, 5],
      options: [
        'Lines 4–5 index `submitSem` by `[frame]` instead of `[img]` (acquired swapchain imageIndex)! Because Present has no CPU fence, reusing `submitSem[frame]` while the display engine still holds it causes a Vulkan validation/sync hazard.',
        'Line 2 should index `acquireSem` by `[img]` instead of `[frame]`.',
        'Line 9 must call `exit(1)` on `SwapchainOutOfDateError`.',
        'Line 3 cannot return a `CommandBuffer*`.'
      ],
      answer: 0,
      explanation: 'Bonus catch too: `PresentWaitTimeoutError` on a newly created DX12 swapchain should just skip submission and retry after pumping window events (not force a resize!). The headline sync bug on lines 4–5 is indexing `submitSem` by `[frame]` instead of `[img]` (`imageIndex`). `acquireSem` MUST be `[frame]`; `submitSem` MUST be `[imageIndex]`!',
      pseudocode: `acquireSem = acquireSemaphores[frame]       // safe: waited on cmds[frame]
imgIdx     = swapchain->AquireNextImage(acquireSem)
submitSem  = submitSemaphores[imgIdx]       // safe: imgIdx was just re-acquired from display!`,
      realCode: `// Phasma/Runtime/Code/Render/SceneFrameResources.cpp:57-80
Semaphore *acquireSemaphore = acquireSemaphores[frame];
// ...
imageIndex = swapchain->AquireNextImage(acquireSemaphore);
// ...
Semaphore *submitSemaphore = submitSemaphores[imageIndex];
// ...
queue->Submit(1, &frameCmd, acquireSemaphore, submitSemaphore);
// ...
queue->Present(swapchain, imageIndex, submitSemaphore);`,
      refs: [
        { file: 'Phasma/Runtime/Code/Render/SceneFrameResources.cpp', symbol: 'SubmitAndPresentSceneFrame', line: 45 }
      ],
      labLink: 'swimlane',
      aiTrap: 'This is arguably the #1 most common AI Vulkan bug on the internet — even Khronos had to publish an official validation guide specifically warning against indexing render-finished/present semaphores by `currentFrame`!'
    },
    {
      id: 'm2-q13',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'C++'],
      prompt: 'In `RHI.h`, why does `GpuFeatureSupport` expose `preciseOcclusionQuery` (always true on DX12), `binaryOcclusionQuery` (DX12 only; VK has none), and `queryPoolHostReset` (VK `hostQueryReset`; DX12 n/a)?',
      options: [
        'Because PE forbids occlusion queries on Vulkan.',
        'Because real multi-API RHIs cannot pretend Vulkan, DX12, and WebGPU have identical feature sets — capability flags let callers adapt cleanly instead of assuming every backend implements identical query semantics.',
        'Because DX12 does not support timestamp queries.',
        'Because WebGPU requires `hostQueryReset`.'
      ],
      answer: 1,
      explanation: 'Where the common ground between Vulkan, DX12, and WebGPU leaks, PE models the gap explicitly in `RHI::Caps` and `GpuFeatureSupport` (plus notes in `Command.h` like `ResetQueryPool` being a no-op on DX12 and DX12 resolving fixed 8-byte results only). That prevents silent backend divergence.',
      pseudocode: `// Query pool portability rules in PE:
// Vulkan: MUST ResetQueryPool (or hostQueryReset) before first use & reuse
// DX12:   ResetQueryPool is a no-op; resolves fixed 8-byte results; has D3D12_QUERY_TYPE_BINARY_OCCLUSION`,
      realCode: `// Phasma/Core/Code/API/RHI.h:103-107
bool timestampQuery = false;
bool occlusionQuery = false;        // boolean/sample-count occlusion queries supported
bool preciseOcclusionQuery = false; // exact sample counts (VK occlusionQueryPrecise; always true on DX12)
bool binaryOcclusionQuery = false;  // distinct 0/1 occlusion query type (DX12 only; VK has none)
bool queryPoolHostReset = false;    // query pools can be reset on the host (VK hostQueryReset; DX12 n/a)`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'GpuFeatureSupport', line: 97 },
        { file: 'Phasma/Core/Code/API/Command.h', symbol: 'ResetQueryPool / ResolveQueryPool', line: 163 }
      ],
      aiTrap: 'AI writes Vulkan query code that forgets `vkCmdResetQueryPool` (hangs/validation error on Vulkan) because it tested on DX12 first where query heaps need no reset!'
    },
    {
      id: 'm2-q14',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'C++'],
      prompt: 'In `RHI.cpp`, PE initializes `VULKAN_HPP_DEFAULT_DISPATCHER` three times: first with `vkGetInstanceProcAddr`, then with `m_instance`, and finally with `m_device`. Why do all three stages exist in Vulkan?',
      options: [
        'It is a redundant workaround for an old driver bug.',
        'Vulkan resolves function pointers in three scopes: global commands (`vkCreateInstance`), instance-level commands (`vkEnumeratePhysicalDevices`, surface/debug extensions), and device-level commands (`vkCmdDraw`, `vkQueueSubmit`) which bypass the loader trampoline once loaded with `vkGetDeviceProcAddr`!',
        'Only `m_device` is actually needed; the first two are no-ops.',
        'Because `vulkan.hpp` resets the dispatcher on every frame.'
      ],
      answer: 1,
      explanation: 'Vulkan’s loader architecture splits entry points by scope: (1) Global before instance creation, (2) Instance-level after `vkCreateInstance`, and (3) Device-level after `vkCreateDevice`. Calling `vkCmd*` through an instance-loaded pointer forces the Vulkan loader through a per-call dispatch trampoline; loading via `vkGetDeviceProcAddr` (`init(m_device)`) skips that trampoline and goes to the first enabled layer or straight to the driver.',
      pseudocode: `1. DISPATCHER.init(vkGetInstanceProcAddr)  // vkCreateInstance, vkEnumerateInstanceExtensionProperties
2. DISPATCHER.init(instance)               // vkCreateDevice, surface/debug ext
3. DISPATCHER.init(device)                 // direct ICD pointers for vkCmdDraw, vkQueueSubmit!`,
      realCode: `// Phasma/Core/Code/API/RHI.cpp:1535, 1641, 2388
VULKAN_HPP_DEFAULT_DISPATCHER.init(vkGetInstanceProcAddr);
// ...
VULKAN_HPP_DEFAULT_DISPATCHER.init(vk->m_instance);
// ...
VULKAN_HPP_DEFAULT_DISPATCHER.init(vk->m_device);`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.cpp', symbol: 'VULKAN_HPP_DEFAULT_DISPATCHER.init', line: 1535 }
      ],
      aiTrap: 'AI forgets the 3rd `init(device)` call when using `VULKAN_HPP_DISPATCH_LOADER_DYNAMIC` — nothing crashes, because `init(instance)` already filled device commands such as `vkCmdPipelineBarrier2` through `vkGetInstanceProcAddr`, but every `vkCmd*` call keeps paying the loader trampoline.'
    },
    {
      id: 'm2-q15',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'C++'],
      prompt: 'When `RHI.cpp` loads optional GPU telemetry libraries (`nvml.dll` / Level Zero) on Windows, why does it call `LoadLibraryExA(..., LOAD_LIBRARY_SEARCH_SYSTEM32)` instead of `LoadLibraryA`?',
      options: [
        '`LoadLibraryA` is deprecated and fails on Windows 11.',
        'Security (DLL hijacking defense): `LOAD_LIBRARY_SEARCH_SYSTEM32` ensures only the system-installed driver DLL is loaded, never an untrusted DLL planted in the current working directory, beside the exe, or on `PATH`.',
        'Because NVML only exports ANSI symbols in System32.',
        'To speed up Vulkan shader compilation.'
      ],
      answer: 1,
      explanation: 'Standard `LoadLibraryA("nvml.dll")` searches the exe directory, current working directory, and `PATH` — classic DLL-planting vulnerability. Restricting optional system driver probes (`nvml.dll` and `ze_loader.dll` in `RHI.cpp`, `d3d12.dll` in `imgui_impl_dx12.cpp`) to `LOAD_LIBRARY_SEARCH_SYSTEM32` eliminates search-order hijacking while preserving clean fallback when absent.',
      pseudocode: `HMODULE h = LoadLibraryExA("nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
// Never probes CWD or PATH!`,
      realCode: `// Phasma/Core/Code/API/RHI.cpp:810, 893
dll = LoadLibraryExA("nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
// ...
so = LoadLibraryExA("ze_loader.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Windows Optional Library Loading', line: 5 }
      ],
      aiTrap: 'AI almost always generates bare `LoadLibraryA("foo.dll")` for optional GPU/profiler hooks, introducing DLL search-order hijacking findings in security audits.'
    }
  ]
});
