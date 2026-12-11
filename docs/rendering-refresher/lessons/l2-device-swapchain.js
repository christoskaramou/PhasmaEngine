// Chapter 2 Lesson Guide: Device, Queues, Swapchain & Frame Loop
window.PE_LESSONS = window.PE_LESSONS || {};

window.PE_LESSONS['m2-device-swapchain'] = {
  intro: 'Learn how PhasmaEngine boots Vulkan, DirectX 12, or WebGPU, how swapchains hand backbuffers between your GPU and the OS compositor, why `Queue::Submit` MUST lock a mutex even with an atomic counter, and how the 5-step frame loop keeps 2–3 frames in flight without racing.',
  labId: 'swimlane',
  liveLabs: ['cpp-timeline-deletion'],
  pages: [
    {
      title: 'Page 1 — Booting the GPU: API Selection, Loader Dispatch & Swapchains',
      subtitle: 'How Vulkan, DX12, and WebGPU initialize devices and connect to a window surface',
      image: 'assets/rhi-bridge-cutaway.png',
      imageCaption: 'Each backend resolves hardware capabilities, swapchain pacing, and presentation differently under the same PE RHI.',
      why: 'Swapchains are where your engine touches the OS window manager (Windows DWM, Wayland, Android SurfaceFlinger, or a browser canvas). Every platform has different rules for image counts, initial layouts, rotation transforms, tearing, and present pacing — getting one wrong causes frame-1 validation crashes or stuttering every frame.',
      sections: [
        {
          heading: '1. Startup Precedence, 3-Stage Vulkan Loader & Safe System DLL Loading',
          prose: 'At startup, `GraphicsApiSelection.h` resolves the graphics API (`--api vulkan|dx12`) in strict priority: **CLI flag (`--api`) > Environment Variable (`PHASMA_API`) > `phasma_settings.json` (`graphics_api` / `api`) > Built-in Default** (`Vulkan` desktop / `WebGPU` web). The shader compiler (`--shader-compiler dxc|slang`) resolves **CLI flag > `phasma_settings.json` (`shader_compiler`) > Built-in Default (`dxc`)** (no env var).',
          bullets: [
            '**Vulkan 3-Stage Dynamic Dispatcher**: `VULKAN_HPP_DEFAULT_DISPATCHER.init()` runs 3 times: (1) `vkGetInstanceProcAddr` for global calls, (2) `m_instance` for instance/surface extensions, and (3) `m_device` so hot `vkCmd*` / `vkQueueSubmit` calls use `vkGetDeviceProcAddr` pointers that skip the loader trampoline (they go to the first enabled layer or straight to the driver).',
            '**Security (`LOAD_LIBRARY_SEARCH_SYSTEM32`)**: Optional telemetry DLLs (`nvml.dll`, Level Zero) are loaded strictly from `System32` via `LoadLibraryExA` so an untrusted DLL planted in the working directory or `PATH` is never hijacked.',
            '**Swapchain Extent Rule (`UINT32_MAX`)**: In Vulkan, `currentExtent` is the surface size, or the special value `0xFFFFFFFF` meaning the swapchain extent decides it. If `capabilities.currentExtent.width != UINT32_MAX`, PE uses that exact pixel extent; only when it equals `UINT32_MAX` (e.g. Wayland) does PE clamp the window extent to `[minImageExtent, maxImageExtent]`.'
          ],
          refs: [
            { file: 'Phasma/Core/Code/API/GraphicsApiSelection.h', symbol: 'GraphicsApiSelectionSource', line: 8 },
            { file: 'Phasma/Core/Code/API/RHI.cpp', symbol: 'VULKAN_HPP_DEFAULT_DISPATCHER.init', line: 1535 },
            { file: 'Phasma/Core/Code/API/Vulkan/VulkanSwapchainImpl.cpp', symbol: 'chosenExtent', line: 30 }
          ]
        },
        {
          heading: '2. Swapchain Side-by-Side: Vulkan vs DX12 vs WebGPU',
          prose: 'Compare the exact swapchain rules PE navigates across all three backends:',
          compareTable: {
            headers: ['Property', 'Vulkan (`VulkanSwapchainImpl`)', 'DirectX 12 (`Dx12SwapchainImpl`)', 'WebGPU (`WebGpuSwapchainImpl` / `WebGpuQueueImpl`)'],
            rows: [
              ['Swap Model / Count', 'Desktop `2`, Android `3` (FIFO slack), Mesa Dozen `min+1`; clamp `maxImageCount > 0`!', '`DXGI_SWAP_EFFECT_FLIP_DISCARD`, `bbCount >= 2`, `DXGI_MWA_NO_ALT_ENTER`', 'Browser canvas surface (`wgpuSurfaceGetCurrentTexture`)'],
              ['Initial Image State', '`PE_IMAGE_LAYOUT_UNDEFINED` (MUST transition before first use!)', '`PE_IMAGE_LAYOUT_PRESENT_SRC` (`D3D12_RESOURCE_STATE_PRESENT == COMMON`)', 'Managed automatically by browser'],
              ['Acquire Next Image', '`vkAcquireNextImageKHR` (async! signals binary `acquireSemaphores[frame]`)', '`IDXGISwapChain3::GetCurrentBackBufferIndex()` (instant synchronous index)', '`wgpuSurfaceGetCurrentTexture`'],
              ['FIFO Latency Pacing', '`VK_KHR_present_wait2` + `VkPresentId2KHR`, else `VK_KHR_present_wait` + `VkPresentIdKHR`', '`DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` (disabled when `IMMEDIATE` tearing!)', 'Yields via JSPI `requestAnimationFrame` (`PeAwaitAnimationFrame`)'],
              ['Present Call Quirks', '`VK_SUBOPTIMAL_KHR` treated as benign success (Android `preTransform=IDENTITY`)!', '`Present(syncInterval, flags)`: `0` + `DXGI_PRESENT_ALLOW_TEARING` for IMMEDIATE, else `1` + `0`', '**Empty no-op!** Browser presents on frame callback return (`wgpuSurfacePresent` aborts!).']
            ]
          },
          warning: 'AI-Code Red Flag: Almost every AI Vulkan tutorial rebuilds the swapchain on `VK_SUBOPTIMAL_KHR` (causing an infinite rebuild loop on Android with `preTransform = IDENTITY`), OR calls `std::min(count, caps.maxImageCount)` without checking `maxImageCount > 0` (setting count to 0!).'
        }
      ]
    },
    {
      title: 'Page 2 — The Frame-in-Flight Loop, Queue Thread-Safety & Background Pacing',
      subtitle: 'How CPU, GPU Queue, and Display overlap cleanly — and the #1 Vulkan semaphore indexing trap',
      why: 'If the CPU waits for the GPU to finish every single frame before starting the next (`WaitDeviceIdle`), CPU and GPU sit idle half the time. Keeping `N` frames in flight (`N = swapchainCount`) pipelines CPU recording of Frame `k` with GPU execution of Frame `k-1` — but every shared resource (command buffers, per-frame descriptors, semaphores, deletion queues) must be ring-buffered and synchronized with surgical precision.',
      sections: [
        {
          heading: '1. The 5-Step Frame Loop (`SceneFrameResources.cpp`)',
          prose: 'Walk through the exact lifecycle of every rendered frame in PhasmaEngine (`frame = m_frameCounter % swapchainCount`):',
          pseudocode: `frame = RHII.GetFrameIndex() // 0, 1, 0, 1, ...

1. WAIT PREVIOUS SLOT:
   WaitSceneFrameCommand(cmds[frame])   // CPU waits on Queue's monotonic timeline semaphore
   RHII.FlushDeletionQueue(frame)       // NOW safe to free resources retired when this slot was last used!
   RHII.GetStagingManager()->RemoveUnused()

2. ACQUIRE SWAPCHAIN IMAGE:
   acquireSem = acquireSemaphores[frame]              // <-- indexed by FRAME-IN-FLIGHT!
   imageIndex = swapchain->AquireNextImage(acquireSem)

3. RECORD COMMAND BUFFER:
   frameCmd = recordFrame(imageIndex)                 // RenderGraph::Execute + BlitToSwapchain

4. SUBMIT TO MAIN QUEUE:
   submitSem = submitSemaphores[imageIndex]           // <-- indexed by IMAGE INDEX, NOT frame!
   queue->Submit(1, &frameCmd, acquireSem, submitSem) // also signals timeline = ++m_submission

5. PRESENT:
   queue->Present(swapchain, imageIndex, submitSem)   // waits on submitSem[imageIndex]`,
          realCode: `// Phasma/Runtime/Code/Render/SceneFrameResources.cpp:55-80
const uint32_t frame = RHII.GetFrameIndex();
Semaphore *acquireSemaphore = acquireSemaphores[frame];
// ...
uint32_t imageIndex = 0;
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
            { file: 'Phasma/Runtime/Code/Render/SceneFrameResources.cpp', symbol: 'WaitPreviousSceneFrameCommand / SubmitAndPresentSceneFrame', line: 22 }
          ],
          warning: 'WHY `submitSemaphores[imageIndex]` and NOT `[frame]`? Because `vkQueuePresentKHR` has NO CPU fence! The display compositor holds `submitSemaphore` until that exact swapchain image is re-acquired later. With 3 swapchain images and 2 frames in flight, `frame` wraps around while the display is still presenting `submitSemaphores[frame]` — triggering `VUID-vkQueueSubmit-pSignalSemaphores-00067`! Try Interactive Lab 1 to watch this hazard light up live.'
        },
        {
          heading: '2. Why `Queue::Submit` Locks `m_submitMutex` Around `++m_submission`',
          prose: 'Background asset/cooking threads submit uploads to the SAME `Queue` as the render thread. Even though `m_submission` is `std::atomic_uint64_t`, incrementing it OUTSIDE the lock causes a subtle timeline inversion: Thread A grabs `5` and gets preempted; Thread B grabs `6` and calls `vkQueueSubmit(signal 6)`; then Thread A submits `signal 5` — illegal because a timeline semaphore can NEVER move backward! Holding `m_submitMutex` satisfies BOTH Vulkan\'s external synchronization rule for `VkQueue` (D3D12 serializes concurrent `ExecuteCommandLists` calls itself) AND monotonic timeline ordering on every backend.',
          bullets: [
            '**Background Frame Pacing (`FrameTimer::EndFrame`)**: All 6 PE windowed apps cap unfocused windows to 30 FPS by default via a Windows high-resolution waitable timer on a steady-clock deadline (zero CPU spin; resets missed deadlines after debugger stalls so there’s no catch-up burst; lifts automatically when any SDL window in the process gains focus).'
          ],
          realCode: `// Phasma/Core/Code/API/Queue.cpp:121-128
void Queue::Submit(uint32_t commandBuffersCount, CommandBuffer *const *commandBuffers, Semaphore *wait, Semaphore *signal) {
    // ...
    std::lock_guard<std::mutex> lock(m_submitMutex);
    const uint64_t value = ++m_submission;
    m_impl->Submit(commandBuffersCount, commandBuffers, wait, signal, m_submissionsSemaphore, value);
}`,
          refs: [
            { file: 'Phasma/Core/Code/API/Queue.cpp', symbol: 'Queue::Submit', line: 121 },
            { file: 'docs/wiki/architecture/rendering.md', symbol: 'Background Frame Pacing', line: 31 }
          ]
        }
      ]
    }
  ]
};
