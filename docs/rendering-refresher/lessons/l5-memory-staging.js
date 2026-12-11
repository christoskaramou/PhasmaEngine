// Chapter 5 Lesson Guide: Memory, Buffers, Images, ReBAR & StagingManager
window.PE_LESSONS = window.PE_LESSONS || {};

window.PE_LESSONS['m5-memory-staging'] = {
  intro: 'Where bytes physically live — CPU DDR RAM, PCIe write-combined ReBAR aperture, or GPU VRAM — dictates both performance and which API calls are even legal. This chapter explains VMA vs D3D12MA heaps, ReBAR (`GPU_UPLOAD`), why PE’s StagingManager uses power-of-two bucketing, and how PE tracks image subresources & sRGB views.',
  labId: 'memory',
  liveLabs: ['cpp-memory-rebar', 'cpp-staging-bucketing', 'scene-srgb-lod'],
  pages: [
    {
      title: 'Page 1 — The Hardware Memory Highway: VRAM, UPLOAD, ReBAR & Readback',
      subtitle: 'Physical memory tiers, VMA vs D3D12MA heaps, coherence, and DX12’s GPU_UPLOAD rules',
      image: 'assets/memory-lanes.png',
      imageCaption: 'CPU DDR (UPLOAD) crosses PCIe on every GPU read; ReBAR (GPU_UPLOAD) lets the CPU stream writes directly into VRAM; DEFAULT stays 100% inside VRAM.',
      why: 'Discrete GPUs have ~500–1000+ GB/s VRAM bandwidth, while the PCIe bus between CPU RAM and GPU is only ~16–64 GB/s. Picking the wrong memory tier makes GPU shaders stall waiting on PCIe reads, or makes DX12 resource creation fail.',
      sections: [
        {
          heading: '1. `PeMemoryUsage` Tiers Across Vulkan (VMA) & DX12 (D3D12MA)',
          prose: 'Both VMA and D3D12MA sub-allocate small/medium resources out of large memory blocks (staying under Vulkan’s `maxMemoryAllocationCount`, which is only guaranteed to be at least 4,096, and avoiding DX12’s slow `CreateCommittedResource` kernel calls). `GPU_ONLY_DEDICATED` (`VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT` / `D3D12MA::ALLOCATION_FLAG_COMMITTED`) gives a buffer its own allocation instead; PE uses it for acceleration-structure buffers (`AccelerationStructure.cpp`) and as the default for the scene’s per-frame buffer rings (`EnsureBufferRing` in `SceneBuffers.cpp`).',
          compareTable: {
            headers: ['PE Memory Tier', 'Vulkan (VMA)', 'DX12 (D3D12MA)', 'UAV Legal? & Key Rules'],
            rows: [
              ['`GPU_ONLY`', '`VMA_MEMORY_USAGE_AUTO` (flags=0) → `DEVICE_LOCAL`', '`D3D12_HEAP_TYPE_DEFAULT` (init: `COMMON`)', '**YES**. Fastest VRAM. Upload via `StagingManager`. RT AS buffers MUST be `DEFAULT` + permanent `D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE` state!'],
              ['`CPU_TO_GPU_PERSISTENT`', '`VMA_MEMORY_USAGE_AUTO` + `VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT` (same VMA flags as ReBAR variant; VMA picks host-visible or ReBAR heap)', '`D3D12_HEAP_TYPE_UPLOAD` (explicit system RAM, init: `GENERIC_READ`)', '**NO UAV on DX12!** Pass empty `D3D12_RANGE{0,0}` to `Map()` to promise no slow CPU readbacks.'],
              ['`CPU_TO_GPU_PERSISTENT_DEVICE` (ReBAR)', 'Same VMA flags (`VMA_MEMORY_USAGE_AUTO` + `VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT`); VMA selects `DEVICE_LOCAL | HOST_VISIBLE` when exposed, else host-visible RAM', '`D3D12_HEAP_TYPE_GPU_UPLOAD` (explicit ReBAR heap, fallback `UPLOAD`), init **MUST be `COMMON`**!', '**YES on DX12 `GPU_UPLOAD`!** Explicit heap split is DX12-side; on Vulkan both map to identical VMA flags so the allocator chooses placement. Bound by PCIe bytes written!'],
              ['`GPU_TO_CPU_PERSISTENT`', '`VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT` + required `VK_MEMORY_PROPERTY_HOST_COHERENT_BIT`', '`D3D12_HEAP_TYPE_READBACK` (init: `COPY_DEST`)', '**NO UAV**. Cached CPU RAM for readbacks; PE uses it for the DX12 GPU-timer readback and the VSM / cluster page-request readbacks.']
            ]
          },
          refs: [
            { file: 'Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp', symbol: 'ToVmaCreateFlags', line: 57 },
            { file: 'Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp', symbol: 'ToD3D12HeapType / InitialStateForHeap / Map', line: 11 }
          ]
        },
        {
          heading: '2. Real PE War Stories: ReBAR Bytes Written, Coherence & WebGPU Shadow Buffers',
          prose: 'Three subtle hardware truths verified directly in PE’s source and benchmarks:',
          bullets: [
            '**ReBAR Is Bound by Bytes Written, Not Matrix Math**: On 1,000 animated enemies, skinned joint palettes sit in `CPU_TO_GPU_PERSISTENT_DEVICE`. Splitting a character’s parts across 3 separate nodes uploaded 3 identical copies of the pose over PCIe; merging parts onto 1 node with `mesh_refs` cut palette time from **0.60 ms → 0.24 ms**!',
            '**Vulkan `HOST_COHERENT` vs Non-Coherent**: Desktop GPUs usually make `HOST_VISIBLE` memory coherent, hiding missing `vmaFlushAllocation` / `vmaInvalidateAllocation` calls until mobile/Android reads stale cache lines! PE requires `VK_MEMORY_PROPERTY_HOST_COHERENT_BIT` on readback & descriptor-heap buffers.',
            '**WebGPU Cannot Map Buffers While GPU Uses Them**: PE’s WebGPU backend keeps CPU shadow memory on host-visible buffers; `Flush()` uploads its range with `wgpuQueueWriteBuffer` and merges touching ranges so `Unmap()` uploads only the gaps (rule 1 in `RhiBufferRules.cpp`), and `WebGpuQueueImpl::Submit` uploads every still-mapped referenced buffer whole right before `wgpuQueueSubmit` (rule 2)!',
            '**VRAM Budget Telemetry (`RHI::GpuMemorySnapshot`)**: Tracks `app` (our VMA/D3D12MA bytes) separately from `used` (all OS apps via `VK_EXT_memory_budget`) and `budget` so you spot Windows WDDM silent VRAM eviction before FPS collapses.'
          ],
          refs: [
            { file: 'docs/wiki/architecture/rendering.md', symbol: 'Joint Palette Uploads', line: 55 },
            { file: 'Phasma/Core/Code/API/WebGPU/WebGpuQueueImpl.cpp', symbol: 'UploadReferencedBuffers', line: 28 }
          ]
        }
      ]
    },
    {
      title: 'Page 2 — `StagingManager` Streaming & `Image` Views, Subresources & sRGB',
      subtitle: 'How PE eliminated DX12 streaming frame spikes and tracks per-mip image state cleanly',
      why: 'Upload staging buffers and texture layouts are two of the biggest hidden sources of DX12 frame hitches and subtle visual bugs (washed-out textures, sheared non-Po2 icons, broken mipmaps).',
      sections: [
        {
          heading: '1. `StagingManager`: Power-of-Two Bucketing + 128 MB Retain Budget',
          prose: 'When streaming chunks (like voxel uploads of 8.7 KB, 11.9 KB, …), an exact-size free list fragments immediately because a freed 8.7 KB buffer cannot fit an 11.9 KB upload. And freeing idle staging buffers every frame forced DX12 into expensive D3D12MA / OS heap resource allocations (`Buffer::Create` on DX12) — a spike Vulkan’s cheap VMA sub-allocator completely hid!',
          bullets: [
            '**Po2 Bucketing (256 B floor)**: `StagingManager::Allocate(size)` rounds `size` up to the next power of two (8.7 KB and 11.9 KB both land in ONE shared `16 KB` class!). `CopyBufferStaged` still only copies the exact real request byte count.',
            '**128 MB Retain Budget + `kDeleteDelay = 5`**: `RemoveUnused()` keeps every warm staging buffer while the pool totals 128 MB or less (zero GPU creates during steady streaming). Above that it destroys unused buffers whose `delaySerial` (submission count at release + 5) has passed, until the pool is back under budget, so one-off large uploads such as textures are still reclaimed.',
            '**`Buffer::GetDeviceAddress()` Rule**: In `VulkanBufferImpl`, whenever `UsesVulkanDescriptorHeap()` is active, UBO/SSBO buffers automatically gain `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT` so raw 64-bit GPU virtual addresses can be written into the descriptor heap.'
          ],
          realCode: `// Phasma/Core/Code/API/StagingManager.cpp:32-48, 77-85
size_t bucket = 256;
while (bucket < size)
    bucket <<= 1;
...
constexpr size_t kRetainBudget = 128ull * 1024 * 1024;
// ...
if (total <= kRetainBudget)
    return;`,
          refs: [
            { file: 'Phasma/Core/Code/API/StagingManager.cpp', symbol: 'StagingManager::Allocate / RemoveUnused', line: 22 }
          ]
        },
        {
          heading: '2. `Image` Subresource Tracking, `RTV/SRV/UAV` Views & `mutableFormat` sRGB',
          prose: 'Three `pe::Image` design choices prevent classic texture bugs:',
          bullets: [
            '**Per-Subresource `[layer][mip]` Tracking (`m_trackInfos`)**: A barrier can target a single mip or array layer (`ImageBarrierInfo` carries `baseMipLevel`/`mipLevels` and `baseArrayLayer`/`arrayLayers`; `CopyToBuffer` moves one mip, `CopyDataToImageStaged` one layer range), so one image can hold different layouts at once. In a blit-built mip chain, for example, mip `i` is in `TRANSFER_SRC_OPTIMAL` while mip `i+1` is in `TRANSFER_DST_OPTIMAL`. Tracking one single layout per `Image` breaks that immediately!',
            '**`mutableFormat` + `GetSrgbSRV()`**: Colour textures stored in `PE_FORMAT_R8G8B8A8_UNORM` must be created with `mutableFormat = true` (PE’s texture loaders set it for every format with an sRGB twin; Vulkan adds `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT`, DX12 creates the typeless resource, e.g. `DXGI_FORMAT_R8G8B8A8_TYPELESS`) so lighting shaders can sample hardware-decoded sRGB (`GetSrgbSRV()`, decoding BEFORE bilinear filtering!) while compute/RTV passes can still write linear `UNORM` (DX12 forbids UAVs on sRGB formats!).',
            '**`MarkZeroAlphaUnknown()` Invalidation**: Any GPU write (`BeginPass` color attachment, `ClearColors`, `BlitImage`) invalidates the cached CPU `m_hasZeroAlpha` flag at the `CommandBuffer` choke point.',
            '**Texture Row Pitch (`AlignTextureRowPitch`)**: On DX12, every uploaded image row MUST be padded to a multiple of `256` bytes (`100×100 RGBA8` = `400 B` row → pad to `512 B` stride!).'
          ],
          refs: [
            { file: 'Phasma/Core/Code/API/Image.h', symbol: 'Image::GetSrgbSRV / m_trackInfos / CreateUAV', line: 90 },
            { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'MarkZeroAlphaUnknown', line: 137 }
          ]
        }
      ]
    }
  ]
};
