// Chapter 1 Lesson Guide: RHI Abstraction & C++ Plumbing
window.PE_LESSONS = window.PE_LESSONS || {};

window.PE_LESSONS['m1-rhi-cpp'] = {
  intro: 'Before touching a single triangle or barrier, you need to see how PhasmaEngine keeps Vulkan, DirectX 12, and WebGPU behind one C++ API without paying virtual-call overhead on every draw, leaking GPU handles while frames are in flight, or breaking across DLL boundaries.',
  labId: 'swimlane',
  liveLabs: ['cpp-timeline-deletion', 'cpp-descriptor-rebind'],
  pages: [
    {
      title: 'Page 1 — How PhasmaEngine Abstracts 3 Graphics APIs Without Slowing Down',
      subtitle: 'Opaque Impl bridges, runtime dispatch, mirrored hot metadata, and handle erasure',
      image: 'assets/rhi-bridge-cutaway.png',
      imageCaption: 'One neutral PhasmaEngine RHI surface splits cleanly into Vulkan, DirectX 12, and WebGPU conduits.',
      why: 'Game code and render passes (DepthPass, GbufferOpaquePass, LightOpaquePass) must NOT include <vulkan/vulkan.hpp>, <d3d12.h>, or <webgpu/webgpu.h> — otherwise every edit recompiles the whole engine, Windows headers pollute macros (like MemoryBarrier!), and adding a backend forces rewriting every render pass. At the same time, making every tiny getter like Buffer::Size() a virtual call adds pointer chases inside tight draw loops.',
      sections: [
        {
          heading: '1. The Opaque `struct Impl` Bridge + Mirrored Hot Fields',
          prose: 'Every neutral RHI class (`RHI`, `Buffer`, `Image`, `CommandBuffer`, `Queue`, `Semaphore`, `Descriptor`, `Pipeline`, `Swapchain`) follows the exact same C++ pattern: public headers forward-declare `struct Impl;` and hold `Impl *m_impl;`. The concrete virtual interface lives in a private `*_Internal.h` header, implemented by `Vulkan*Impl`, `Dx12*Impl`, and `WebGpu*Impl` chosen at runtime from `RHII.GetApi()`.',
          bullets: [
            'Cold or backend-specific work (`Map()`, `CopyBuffer()`, `BeginPass()`, `Submit()`) crosses `m_impl->...`.',
            'Hot read-only or frequently polled fields (`Buffer::m_size`, `m_data`, `Image::m_width`, `m_height`, `m_format`) are **mirrored directly on the outer wrapper** so inline getters cost zero indirection.',
            'Raw backend handles are stored as a uniform `uintptr_t` (`PeBackendHandle`) via `detail::ToUintPtr(v)`, which uses a C++20 `requires { typename T::CType; }` branch to safely unwrap `vulkan.hpp` strong-handle wrappers (`vk::Queue` → `VkQueue` → `uintptr_t`).'
          ],
          pseudocode: `// Public header (Buffer.h) — ZERO <vulkan.h> or <d3d12.h> included!
class Buffer : public NoCopy {
    struct Impl;          // defined privately in Buffer_Internal.h
    Impl*  m_impl;        // runtime VulkanBufferImpl / Dx12BufferImpl / WebGpuBufferImpl
    size_t m_size;        // mirrored inline -> Buffer::Size() is a 1-instruction load!
    void*  m_data;        // mirrored mapped ptr -> nullptr when unmapped
    const uint64_t m_uniqueId = NextDescriptorResourceId();
};`,
          realCode: `// Phasma/Core/Code/API/Buffer.h:80-86
Impl *m_impl;
size_t m_size; // mirrored to avoid Impl hop on hot getters
void *m_data;  // mirrored mapped pointer (nullptr when unmapped)
PeBufferUsageFlags m_usage;
PeMemoryUsage m_memoryUsage;
std::string m_name;
const uint64_t m_uniqueId = NextDescriptorResourceId();`,
          refs: [
            { file: 'Phasma/Core/Code/API/Buffer.h', symbol: 'class Buffer', line: 38 },
            { file: 'Phasma/Core/Code/API/Image.h', symbol: 'class Image', line: 63 },
            { file: 'Phasma/Core/Code/Base/Base.h', symbol: 'pe::detail::ToUintPtr', line: 9 }
          ]
        },
        {
          heading: '2. Where the Common Ground Leaks — Explicit `RHI::Caps` & `#undef MemoryBarrier`',
          prose: 'A good RHI does NOT pretend Vulkan, DX12, and WebGPU have identical hardware features. Instead, `RHI::Caps`, `GpuLimits`, and `GpuFeatureSupport` expose real capability flags (`sync2`, `dynamicRendering`, `bufferDeviceAddress`, `binaryOcclusionQuery`, `queryPoolHostReset`, `maxSampledTexturesPerShaderStage`) so callers adapt honestly rather than crashing on another backend.',
          bullets: [
            'Windows `<windows.h>` defines `#define MemoryBarrier __faststorefence`, which silently breaks `CommandBuffer::MemoryBarrier(...)` unless `#undef MemoryBarrier` appears right after includes (`Command.h:5`).',
            'Most GPU wrappers inherit `NoCopy`, either directly (`Buffer`, `Pipeline`, `Swapchain`) or through `PeHandle` (`CommandBuffer`, `Queue`, `Semaphore`), and global `RHI` inherits `NoCopy, NoMove` (`Image` derives from `Resource` instead), because shallow-copying a raw GPU handle causes an instant double-destroy when the temporary dies.'
          ],
          warning: 'AI-Code Red Flag: AI frequently writes `class MyBuffer { ~MyBuffer() { vkDestroyBuffer(...); } };` WITHOUT deleting copy/move operations. The first time you put `MyBuffer` in a `std::vector`, a temporary destroys the live GPU buffer!'
        }
      ]
    },
    {
      title: 'Page 2 — GPU Resource Lifetimes, Deferred Deletion & ABA Identity',
      subtitle: 'Why you cannot just `delete` a GPU buffer, how DeletionQueue works, and why raw pointers lie',
      why: 'The CPU runs 1–2 frames AHEAD of the GPU. If the CPU destroys a `Buffer`, `Image`, or `Pipeline` today while Frame N-1 is still executing on the GPU, the GPU reads freed VRAM and triggers Vulkan validation errors or a DX12 `DEVICE_HUNG` (TDR). Even worse, if the C++ heap allocator immediately hands the freed address to a brand-new `Buffer`, pointer-based descriptor caches think nothing changed!',
      sections: [
        {
          heading: '1. `DeletionQueue` + `thread_local SetDeferDestroy(bool)`',
          prose: 'PhasmaEngine allocates one `DeletionQueue` (a mutex-guarded `std::deque<std::function<void()>>`) per swapchain image (`m_deletionQueues` is sized to `GetSwapchainImageCount()`). When `RHI::SetDeferDestroy(true)` is active on the calling thread, `Image::Destroy` and `Buffer::Destroy` do NOT free the resource immediately — they push the destructor lambda into `m_deletionQueues[m_frameCounter % N]`. In the frame loop a slot\'s queue is flushed by `WaitPreviousSceneFrameCommand`, right AFTER it waits for the command buffer that last used that frame slot; all queues are also flushed when the swapchain is recreated and at shutdown.',
          bullets: [
            'Look at the subtle shutdown guard in `RHI::DefersDestroy()`: `return t_deferDestroy && !m_deletionQueues.empty();`. Without `&& !m_deletionQueues.empty()`, shutdown would call `AddToDeletionQueue` on an empty queue, which executes the deletor immediately — calling `Destroy()` recursively until stack overflow!',
            '`m_frameCounter` and `m_swapchainImageCount` are `std::atomic<uint32_t>` so background loader threads can safely call `AddToDeletionQueue` and build `PassInfo`s while the main thread advances frames or recreates the swapchain.'
          ],
          pseudocode: `// Safe mid-frame recreation:
RHII.SetDeferDestroy(true);
Image::Destroy(oldImg);             // pushed to m_deletionQueues[m_frameCounter % N]
newImg = Image::Create(...);        // guaranteed distinct address while oldImg is still alive!
RHII.SetDeferDestroy(false);

// When this frame slot comes round again (WaitPreviousSceneFrameCommand):
WaitSceneFrameCommand(cmds[frame]);
RHII.FlushDeletionQueue(frame);     // NOW oldImg is safely destroyed!`,
          realCode: `// Phasma/Core/Code/API/RHI.cpp:2967-2997
void RHI::AddToDeletionQueue(std::function<void()> &&deletor) {
    if (m_deletionQueues.empty()) { deletor(); return; }
    m_deletionQueues[m_frameCounter % m_deletionQueues.size()]->Push(std::move(deletor));
}
// ...
// Without queues AddToDeletionQueue runs the deletor at once, which would defer again.
bool RHI::DefersDestroy() const {
    return t_deferDestroy && !m_deletionQueues.empty();
}`,
          refs: [
            { file: 'Phasma/Core/Code/API/RHI.cpp', symbol: 'RHI::AddToDeletionQueue / DefersDestroy', line: 2967 },
            { file: 'Phasma/Runtime/Code/Render/SceneFrameResources.cpp', symbol: 'WaitPreviousSceneFrameCommand', line: 22 }
          ]
        },
        {
          heading: '2. Defeating Pointer-Reuse (ABA) Bugs with `Buffer::GetUniqueId()`',
          prose: 'Even with normal `Destroy` + `Create`, a heap allocator can hand a freshly freed block straight back to the next allocation of the same size (the C++ lab `descriptor-rebind` prints both addresses so you can check this on your machine). If a cache checks `if (boundPtr == currentPtr) return;`, pointer reuse fools it into skipping `Descriptor::Update()`, leaving a dead GPU virtual address bound!',
          bullets: [
            '`Buffer` stamps every instance with `const uint64_t m_uniqueId = NextDescriptorResourceId();` — a monotonic 64-bit ID that NEVER repeats even when heap addresses repeat.',
            'Remember: **pointers identify memory locations, NOT object lifetimes**.'
          ],
          warning: 'What the `descriptor-rebind` lab in PhasmaRhiRefresherLab does: it destroys a 1 KB `Buffer`, creates a 2 KB `Buffer`, and prints both addresses (`sameAddr=YES (ABA POINTER REUSE!)` when the heap hands back the same block) next to both unique IDs (`idChanged=YES`). The address may repeat; `GetUniqueId()` never does.'
        }
      ]
    },
    {
      title: 'Page 3 — C++ Infrastructure That Keeps the Renderer Fast & Safe',
      subtitle: 'Alignment bitmath, DLL-stable FNV-1a TypeIDs, OrderedMap stability, thread_local scratch, and ParallelFor',
      why: 'Half of real-world rendering bugs are pure C++ engineering mistakes: wrong GPU byte alignment, broken type IDs across DLLs, per-pass heap allocation churn, iterator invalidation, or unsynchronized parallel uniform writes.',
      sections: [
        {
          heading: '1. Hardware Alignment Bitmath (`RHI::Align`) & UBO Matrix Shifts',
          prose: 'GPUs enforce strict power-of-two byte alignments on UBO offsets (on Vulkan the device\'s `minUniformBufferOffsetAlignment`; 256 B on DX12, `D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT`), SSBO offsets (Vulkan `minStorageBufferOffsetAlignment`; 16 B on DX12, `D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT`), and texture upload row pitches (256 B on DX12 `D3D12_TEXTURE_DATA_PITCH_ALIGNMENT` and on WebGPU). PE rounds up using `(size + (A - 1)) & ~(A - 1)` — which is branchless and fast, **provided `A` is a power of two**!',
          compareTable: {
            headers: ['Helper in PE', 'Formula / Rule', 'Why It Matters on Real GPUs'],
            rows: [
              ['`RHI::Align(size, A)`', '`(size + A - 1) & ~(A - 1)`', 'Power-of-two `A` ONLY! Non-Po2 (e.g. 48) silently gives wrong math — use `((size+A-1)/A)*A` for non-Po2.'],
              ['`RHI::AlignUniform(sz)`', 'Aligns to `minUniformBufferOffsetAlignment`', 'Vulkan = the device limit; DX12 = 256 B (`AlignUniform(300)` is 320 on a Vulkan device reporting 64 B vs 512 on DX12!).'],
              ['`RHI::AlignTextureRowPitch(b)`', 'Aligns to `m_textureDataPitchAlignment`', 'DX12 mandates 256 B row pitch on `CopyTextureRegion`; 100×100 RGBA8 (400 B/row) MUST pad to 512 B!'],
              ['`GetUboDataOffset(byteOff)`', '`byteOff >> 6` (divide by 64)', 'Converts byte offset into `float4x4` element index (`sizeof(mat4) == 64 == 2^6`).']
            ]
          },
          refs: [
            { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'RHI::Align / AlignTextureRowPitch', line: 235 },
            { file: 'Phasma/Core/Code/API/Command.h', symbol: 'GetUboDataOffset', line: 28 }
          ]
        },
        {
          heading: '2. DLL-Stable Type IDs, `OrderedMap`, `thread_local` Scratch & Parallel Uploads',
          prose: 'Four small C++ choices in `Base.h` and `Core` prevent whole classes of bugs:',
          bullets: [
            '**DLL-Stable `ID::GetTypeID<T>()`**: A header-inline `static size_t id = counter++` duplicates across `PhasmaEditor.exe` and hot-reloaded game DLLs! PE computes a `constexpr` 64-bit FNV-1a hash of `__FUNCSIG__` / `__PRETTY_FUNCTION__` (stripping MSVC `class `/`struct `) so every DLL gets identical compile-time IDs.',
            '**`OrderedMap<Key, Value>`**: Stores values in `std::list<Value>` and maps keys to `std::list` iterators — unlike `std::vector`, `std::list` NEVER invalidates iterators on growth, while keeping deterministic pass iteration order.',
            '**`thread_local` Scratch Vectors (`BeginPass`)**: Reuses heap capacity across every pass (zero per-pass `malloc`) while remaining 100% race-free across multi-threaded recording (unlike plain `static`).',
            '**`ThreadPool::ParallelFor` Skinned Joint Uploads**: `ParallelFor(skins.size(), 64, 8, prepare)` only adds pool workers at `>=128` skinned-node jobs (at least 64 jobs per worker, at most 8 threads including the caller), runs ONLY AFTER the previous frame’s fence completes, writes disjoint byte ranges per node, and joins all workers BEFORE `Queue::Submit`.'
          ],
          refs: [
            { file: 'Phasma/Core/Code/Base/Base.h', symbol: 'ID::GetTypeID', line: 107 },
            { file: 'Phasma/Core/Code/API/Vulkan/VulkanCommandBufferImpl.cpp', symbol: 'thread_local attachmentBarriers', line: 224 }
          ]
        }
      ]
    }
  ]
};
