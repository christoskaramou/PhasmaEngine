// Module 5: Memory, Buffers, Images, ReBAR & StagingManager
window.PE_MODULES.push({
  id: 'm5-memory-staging',
  title: 'Memory, Buffers, Images & Staging',
  shortTitle: 'Memory & Staging',
  summary: 'VMA vs D3D12MA heaps, ReBAR / D3D12_HEAP_TYPE_GPU_UPLOAD quirks, StagingManager power-of-two bucketing & retain budgets, Image subresource tracking, mutableFormat sRGB views, and texture pitch alignment.',
  focusTags: ['Memory', 'Vulkan', 'DX12', 'ReBAR', 'Staging', 'Images'],
  questions: [
    {
      id: 'm5-q1',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'Memory', 'ReBAR'],
      prompt: 'Inspect the hardware memory highway below and look at `Dx12BufferImpl.cpp::InitialStateForHeap`. When creating a ReBAR buffer (`PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE` → `D3D12_HEAP_TYPE_GPU_UPLOAD`), what MUST its initial `D3D12_RESOURCE_STATES` be, and how does that differ from a normal system-RAM `D3D12_HEAP_TYPE_UPLOAD` heap?',
      image: 'assets/memory-lanes.png',
      imageCaption: 'CPU DDR RAM (UPLOAD) vs ReBAR Aperture (GPU_UPLOAD) vs VRAM (DEFAULT)',
      options: [
        'Both `UPLOAD` and `GPU_UPLOAD` must start in `D3D12_RESOURCE_STATE_GENERIC_READ`.',
        '`UPLOAD` MUST start in `D3D12_RESOURCE_STATE_GENERIC_READ`, whereas `GPU_UPLOAD` (ReBAR VRAM) MUST start in `D3D12_RESOURCE_STATE_COMMON` (and promotes on first GPU access) — AND unlike `UPLOAD`, `GPU_UPLOAD` legally allows `D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS`!',
        '`GPU_UPLOAD` must start in `D3D12_RESOURCE_STATE_COPY_DEST`.',
        '`UPLOAD` starts in `COMMON` and `GPU_UPLOAD` starts in `GENERIC_READ`.'
      ],
      answer: 1,
      explanation: 'A classic DX12 ReBAR trap! System-RAM `UPLOAD` heaps are permanently locked to `GENERIC_READ` and CANNOT carry `ALLOW_UNORDERED_ACCESS`. `D3D12_HEAP_TYPE_GPU_UPLOAD` (CPU-writable VRAM via Resizable BAR) lives in VRAM: PE creates it in `D3D12_RESOURCE_STATE_COMMON` (the source comment: GPU upload heaps must be created in COMMON, not GENERIC_READ) and permits `ALLOW_UNORDERED_ACCESS` so storage buffers can still be bound as UAVs if needed.',
      pseudocode: `DX12 Heap Rules:
  DEFAULT:    initial=COMMON,       UAV=ALLOWED (VRAM)
  GPU_UPLOAD: initial=COMMON (!),   UAV=ALLOWED (ReBAR VRAM; fallback to UPLOAD if unsupported)
  UPLOAD:     initial=GENERIC_READ, UAV=FORBIDDEN (System RAM over PCIe)
  READBACK:   initial=COPY_DEST,    UAV=FORBIDDEN (Cached System RAM)`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp:46-53, 72-76
case D3D12_HEAP_TYPE_UPLOAD:
    return D3D12_RESOURCE_STATE_GENERIC_READ;
case D3D12_HEAP_TYPE_READBACK:
    return D3D12_RESOURCE_STATE_COPY_DEST;
case D3D12_HEAP_TYPE_GPU_UPLOAD:
    // GPU upload heaps must be created in COMMON (not GENERIC_READ); the buffer
    // implicitly promotes to the read state the GPU needs on first access.
    return D3D12_RESOURCE_STATE_COMMON;
// ...
if (NeedsUnorderedAccess(usage) &&
    (heapType == D3D12_HEAP_TYPE_DEFAULT || heapType == D3D12_HEAP_TYPE_GPU_UPLOAD))
{
    flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp', symbol: 'InitialStateForHeap / ToD3D12ResourceFlags', line: 39 }
      ],
      labLink: 'memory',
      liveLab: 'cpp-memory-rebar',
      aiTrap: 'AI adds `D3D12_HEAP_TYPE_GPU_UPLOAD` by swapping only the heap enum while leaving `InitialState = D3D12_RESOURCE_STATE_GENERIC_READ`, although GPU upload heaps must be created in `D3D12_RESOURCE_STATE_COMMON`.'
    },
    {
      id: 'm5-q2',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'Memory', 'Staging'],
      prompt: 'Read `StagingManager.cpp`! Why did PhasmaEngine add BOTH **power-of-two size bucketing (256 B floor)** AND a **128 MB retain budget (`kRetainBudget`)** in `StagingManager::Allocate` / `RemoveUnused` — even though Vulkan looked fine without them?',
      options: [
        'Because Vulkan forbids staging buffers smaller than 256 bytes.',
        'Because irregular streaming uploads (e.g. voxel chunks: 8.7 KB, 11.9 KB) fragmented exact-fit reuse and per-frame teardown forced DX12 into expensive D3D12MA / OS heap allocations (`Buffer::Create`) on every burst, spiking frames — Vulkan’s cheap VMA sub-allocation hid the problem!',
        'Because DX12 upload buffers must be powers of two in size.',
        'Because `StagingManager` keeps buffers permanently mapped until 128 MB is full, then crashes.'
      ],
      answer: 1,
      explanation: 'Two awesome systems-engineering lessons in one file! (1) Without power-of-two bucketing, a freed 8.7 KB buffer cannot satisfy an 8.8 KB request, so streaming bursts endlessly create new buffers; bucketing collapses all 8–16 KB requests onto a single 16 KB class. (2) Without the 128 MB retain budget, freeing idle staging buffers every frame caused DX12 to thrash OS heap creation on every voxel streaming burst. And `CopyBufferStaged` still only copies the exact real request byte count, never the bucket slack!',
      pseudocode: `Allocate(size):
  bucket = nextPowerOf2(max(256, size))
  if free buffer >= bucket exists (best-fit): reuse it! (0 GPU allocs!)
  else: create persistently mapped UPLOAD buffer of size=bucket

RemoveUnused():
  if totalStagingBytes <= 128 MB: keep warm pool alive!
  else: destroy unused buffers whose delaySerial (submit + 5) has passed`,
      realCode: `// Phasma/Core/Code/API/StagingManager.cpp:32-48, 77-86
size_t bucket = 256;
while (bucket < size)
    bucket <<= 1;
// ...
constexpr size_t kRetainBudget = 128ull * 1024 * 1024;
// ...
if (total <= kRetainBudget)
    return;`,
      refs: [
        { file: 'Phasma/Core/Code/API/StagingManager.cpp', symbol: 'StagingManager::Allocate / RemoveUnused', line: 22 }
      ],
      liveLab: 'cpp-staging-bucketing',
      aiTrap: 'AI writes a naive staging manager that creates+destroys a brand new `UPLOAD` buffer for every copy or uses exact-byte free-list matching — looks okay on a tiny Vulkan triangle test, then causes frame spikes on DX12 during real streaming.'
    },
    {
      id: 'm5-q3',
      type: 'code-audit',
      difficulty: 'deep',
      tags: ['DX12', 'Memory', 'AI-Trap'],
      prompt: 'Audit this AI-written DX12 `Map()` helper for an `UPLOAD` / `GPU_UPLOAD` buffer. Click the buggy/suboptimal line(s) and pick why it hurts DX12 performance or triggers debug-layer warnings.',
      codeLines: [
        'void *Dx12Buffer::Map() {',
        '    if (m_mapped) return m_mapped;',
        '    D3D12_RANGE readRange{ 0, m_size }; // tell DX12 we might read the whole buffer',
        '    HRESULT hr = m_resource->Map(0, &readRange, &m_mapped);',
        '    return m_mapped;',
        '}'
      ],
      bugLines: [3],
      options: [
        'Line 3 passes `{0, m_size}` as the CPU read range on a write-only `UPLOAD`/`GPU_UPLOAD` heap! You must pass an empty `D3D12_RANGE{0, 0}` (`Begin == End`) to promise DX12 the CPU will NOT perform slow uncached/write-combined readbacks from upload memory.',
        'Line 4 passes subresource `0`, which is invalid for buffers.',
        'Line 2 should call `Unmap()` before returning `m_mapped`.',
        'Line 4 must pass `nullptr` for `m_mapped`.'
      ],
      answer: 0,
      explanation: 'In DX12, `pReadRange` in `ID3D12Resource::Map(0, pReadRange, &ptr)` specifies what byte range the CPU intends to *read*. Passing `nullptr` means "CPU might read the entire resource"; passing `{0, 0}` (`End <= Begin`) promises "CPU will NOT read this buffer" — essential for write-combined `UPLOAD` and `GPU_UPLOAD` heaps! Conversely, for `READBACK` heaps you pass `nullptr` (or the actual range to read).',
      pseudocode: `if heapType == UPLOAD || heapType == GPU_UPLOAD:
    D3D12_RANGE emptyRead{0, 0};  // promise NO CPU reads!
    resource->Map(0, &emptyRead, &ptr);
else (READBACK):
    resource->Map(0, nullptr, &ptr);`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp:153-158
D3D12_RANGE readRange{};
// Upload heaps (system-memory UPLOAD and VRAM GPU_UPLOAD) are write-only from the CPU;
// pass an empty read range so the runtime never assumes a (slow, uncached) CPU read-back.
D3D12_RANGE *range =
    (m_heapType == D3D12_HEAP_TYPE_UPLOAD || m_heapType == D3D12_HEAP_TYPE_GPU_UPLOAD) ? &readRange : nullptr;
HRESULT hr = m_resource->Map(0, range, &m_mapped);`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp', symbol: 'Dx12BufferImpl::Map', line: 148 }
      ],
      labLink: 'memory',
      aiTrap: 'AI almost always writes `resource->Map(0, nullptr, &ptr)` for upload heaps — causing DX12 debug-layer performance warnings and potential cache-invalidation overhead on write-combined memory.'
    },
    {
      id: 'm5-q4',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'Memory'],
      prompt: 'Look at `VulkanBufferImpl.cpp`: for `PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT` (readback) and `VulkanDescriptorHeapUsage` buffers, PE sets `allocationCreateInfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;`. What happens in Vulkan if you write to or read from a `HOST_VISIBLE` buffer that is NOT `HOST_COHERENT` without explicit flush/invalidate?',
      options: [
        'Nothing — Vulkan guarantees automatic CPU/GPU cache coherence on all GPUs.',
        'The CPU and GPU caches are NOT automatically synchronized: writes require `vmaFlushAllocation` (`vkFlushMappedMemoryRanges`) before GPU submission, and GPU writes require `vmaInvalidateAllocation` (`vkInvalidateMappedMemoryRanges`) before CPU readback, or you read stale CPU cache lines!',
        'Non-coherent memory cannot be mapped at all.',
        '`HOST_COHERENT` disables GPU L2 caching.'
      ],
      answer: 1,
      explanation: 'On discrete desktop GPUs, `HOST_VISIBLE` memory is usually also `HOST_COHERENT`, which hides bugs — until you run on mobile/Android or integrated GPUs where non-coherent cached memory exists! Forgetting `vmaFlushAllocation` / `vmaInvalidateAllocation` (or requiring `HOST_COHERENT` where explicit flush isn’t called) causes baffling stale-data bugs on mobile. Notice `Dx12BufferImpl::Flush` is a no-op because DX12 upload/readback heaps are always CPU-coherent.',
      pseudocode: `Vulkan HOST_VISIBLE (non-coherent):
  CPU write -> vmaFlushAllocation() -> Queue::Submit
  GPU write -> Wait() -> vmaInvalidateAllocation() -> CPU read
Vulkan HOST_COHERENT / DX12 UPLOAD & READBACK:
  No manual flush/invalidate needed (still need Queue::Submit / Fence wait for ordering!).`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp:99-101, 135-138
if ((desc.usage & VulkanDescriptorHeapUsage) ||
    desc.memoryUsage == PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT)
    allocationCreateInfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
...
void VulkanBufferImpl::Flush(size_t size, size_t offset) const {
    PE_CHECK(vmaFlushAllocation(VulkanRhi::Allocator(), m_allocation, offset, size));
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp', symbol: 'VulkanBufferImpl / Flush', line: 135 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp', symbol: 'Dx12BufferImpl::Flush', line: 175 }
      ],
      aiTrap: 'AI assumes all `HOST_VISIBLE` Vulkan memory is coherent because it worked on their desktop NVIDIA card — then Android readbacks return stale data.'
    },
    {
      id: 'm5-q5',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Images'],
      prompt: 'Look at `Image.h` (`m_mutableFormat`, `GetSrgbSRV()`, `CanSampleAsSrgb()`). Why must a colour texture (e.g. `PE_FORMAT_R8G8B8A8_UNORM`) be created with `mutableFormat = true` if you want to sample it through an sRGB-decoding view (`R8G8B8A8_SRGB`) while still allowing linear/storage writes through its base view?',
      options: [
        'Because `mutableFormat` enables mipmap generation.',
        'Because Vulkan (`VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT`) and DX12 (typeless resource `DXGI_FORMAT_R8G8B8A8_TYPELESS`) forbid creating an `ImageView` whose format differs from the base `Image` format unless the image was declared mutable/typeless at creation time!',
        'Because sRGB textures use 16 bits per channel.',
        'Because normal maps must always be sampled as sRGB.'
      ],
      answer: 1,
      explanation: 'Hardware sRGB views automatically decode `pow(c, ~2.2)` during texture filtering (BEFORE bilinear interpolation, which is mathematically superior to doing `pow()` in the shader!). Remember Panel 4 of our artifact guide: forgetting sRGB decode on albedo textures makes the entire scene look washed-out and milky, while mistakenly applying sRGB decode to normal/roughness maps corrupts lighting math. Creating colour images with `mutableFormat` lets compute/RTV passes write `UNORM` while lighting passes sample `GetSrgbSRV()`!',
      pseudocode: `ImageDesc { format = R8G8B8A8_UNORM, mutableFormat = true }
  Vulkan: VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT
  DX12:   DXGI_FORMAT_R8G8B8A8_TYPELESS -> SRV as DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, UAV/RTV as DXGI_FORMAT_R8G8B8A8_UNORM`,
      realCode: `// Phasma/Core/Code/API/Image.h:29, 102-106
bool mutableFormat = false;     // view created with format that differs from desc.format
// ...
// The view that decodes sRGB on sampling (colour textures in a linear-colour scene); the same as GetSRV for
// formats with no sRGB twin.
ImageView *GetSrgbSRV();
// Whether GetSrgbSRV returns a decoding view (a colour format created with mutableFormat).
bool CanSampleAsSrgb() const;`,
      refs: [
        { file: 'Phasma/Core/Code/API/Image.h', symbol: 'Image::GetSrgbSRV / mutableFormat', line: 104 }
      ],
      liveLab: 'scene-srgb-lod',
      aiTrap: 'AI creates a `DXGI_FORMAT_R8G8B8A8_UNORM_SRGB` texture WITH `ALLOW_UNORDERED_ACCESS` (illegal in DX12 — UAVs cannot be sRGB!) instead of using a `TYPELESS` resource with separate `SRGB` SRV and `UNORM` UAV views.'
    },
    {
      id: 'm5-q6',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Images'],
      prompt: 'Why does `pe::Image` store its tracked barrier state as a 2D vector `std::vector<std::vector<ImageTrackInfo>> m_trackInfos` indexed by `[layer][mip]` instead of a single `ImageTrackInfo` per `Image`?',
      options: [
        'Because `std::vector` cannot store a single struct.',
        'Because a barrier can target a single mip level or array layer (`ImageBarrierInfo::baseMipLevel` / `mipLevels` / `baseArrayLayer` / `arrayLayers`), so DIFFERENT mip levels or array layers of one image can be in DIFFERENT layouts/states at the same time (e.g., in a blit-built mip chain mip `i` is in `TRANSFER_SRC_OPTIMAL` while mip `i+1` is in `TRANSFER_DST_OPTIMAL`)!',
        'Only because Vulkan requires 2D vectors.',
        'Because each pixel has its own `ImageTrackInfo`.'
      ],
      answer: 1,
      explanation: 'In a blit-built mip chain, mip `0` is `TRANSFER_SRC_OPTIMAL` while mip `1` is `TRANSFER_DST_OPTIMAL`. In PE, `CopyToBuffer` barriers one mip and `CopyDataToImageStaged` barriers one layer range (Vulkan: `VulkanImageImpl.cpp`), leaving the other subresources in whatever state they had. Tracking per-subresource `[layer][mip]` prevents layout-mismatch corruption across mip/array transitions!',
      pseudocode: `Blit-built mip chain (generic Vulkan pattern):
  mip 0: TRANSFER_DST -> TRANSFER_SRC
  mip 1: UNDEFINED    -> TRANSFER_DST  (blit 0 -> 1!)
  mip 1: TRANSFER_DST -> TRANSFER_SRC
  mip 2: UNDEFINED    -> TRANSFER_DST  (blit 1 -> 2!)
// Every [layer][mip] needs independent layout/stage/access tracking!`,
      realCode: `// Phasma/Core/Code/API/Image.h:90-92, 197
const ImageTrackInfo &GetCurrentInfo(uint32_t layer = 0, uint32_t mip = 0) { return m_trackInfos[layer][mip]; }
void SetCurrentInfo(const ImageTrackInfo &info, uint32_t layer = 0, uint32_t mip = 0) { m_trackInfos[layer][mip] = info; }
// ...
std::vector<std::vector<ImageTrackInfo>> m_trackInfos{};`,
      refs: [
        { file: 'Phasma/Core/Code/API/Image.h', symbol: 'Image::m_trackInfos', line: 90 }
      ],
      aiTrap: 'AI tracks ONE `currentLayout` per `Texture` — the moment you generate mipmaps or build a Hi-Z depth pyramid, half the mips get left in `TRANSFER_DST` / `UAV` while the tracker thinks the whole texture is `SHADER_READ_ONLY`!'
    },
    {
      id: 'm5-q7',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Memory', 'ReBAR', 'Pipeline'],
      prompt: 'In PhasmaEngine’s real-world profiling of 1,000 animated skinned enemies (`docs/wiki/architecture/rendering.md`, "Joint Palette Uploads"), the joint palette storage buffer uses `PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE` (ReBAR). What turned out to be the ACTUAL bottleneck — matrix math or PCIe bytes written — and what optimization cut palette time from 0.60 ms to 0.24 ms?',
      options: [
        'CPU `glm::mat4` multiplication was the bottleneck; SIMD cut it in half.',
        'PCIe write bandwidth (bytes written to ReBAR VRAM) was the bottleneck — splitting a rig’s parts across separate mesh nodes duplicated the same pose palette per part; combining a rig’s parts onto ONE node with `mesh_refs` wrote one shared palette instead of three copies!',
        'Vulkan descriptor updates were the bottleneck.',
        'Switching from ReBAR to `GPU_TO_CPU` made it faster.'
      ],
      answer: 1,
      explanation: 'A phenomenal real hardware insight from PE’s own benchmarks! Write-combined ReBAR writes travel over PCIe into VRAM. A probe that skipped two thirds of the writes cut the scope from `0.63` to `0.24 ms`, whereas more CPU chunks changed nothing. Putting all parts of a skinned character on one node with `mesh_refs` meant every part read the node’s one palette (`meshDataOffset`) instead of uploading 3 identical copies of the pose every frame!',
      pseudocode: `// BAD: 3 separate child nodes under one rig -> uploads 3x identical joint palettes over PCIe!
// GOOD: 1 node with mesh_refs = [body, armor, weapon] -> 1 pose, 1 ReBAR palette write, 1 bounds pass!`,
      realCode: `// docs/wiki/architecture/rendering.md:61
// The palette is bound by bytes written, not by matrix math: the storage buffer is
// CPU_TO_GPU_PERSISTENT_DEVICE (ReBAR), ...
// ... Put a skinned rig's parts on one node with mesh_refs instead: every mesh of a node reads
// the node's palette (meshDataOffset), so the node gets one pose, one palette and one bounds pass.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Joint Palette Uploads', line: 55 }
      ],
      labLink: 'memory',
      aiTrap: 'AI optimizes ReBAR uploads by adding more threads or complex lock-free queues when the actual ceiling is PCIe write bandwidth — and worse, AI often reads back from a write-combined ReBAR pointer (`buf[i] += x`), which is far slower than sequential write-only streaming!'
    },
    {
      id: 'm5-q8',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Memory'],
      prompt: 'Why do both `VulkanBufferImpl` (`VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT`) and `Dx12BufferImpl` (`D3D12MA::ALLOCATION_FLAG_COMMITTED`) provide a `PE_MEMORY_USAGE_GPU_ONLY_DEDICATED` option separate from normal sub-allocated `PE_MEMORY_USAGE_GPU_ONLY`?',
      options: [
        'Because `VMA` and `D3D12MA` cannot allocate buffers larger than 1 MB without it.',
        'Most small/medium buffers should be sub-allocated inside large memory blocks (fast, and stays under driver allocation limits like Vulkan’s `maxMemoryAllocationCount`, which is only guaranteed to be at least 4096), while a dedicated/committed allocation gives a resource its own memory block that is released as soon as the resource is freed.',
        'Because dedicated allocations are CPU-mappable.',
        'Because DX12 forbids placed resources for buffers.'
      ],
      answer: 1,
      explanation: 'Vulkan drivers cap the number of live `vkAllocateMemory` allocations (`maxMemoryAllocationCount`, often 4,096!), and DX12 `CreateCommittedResource` has significant kernel overhead — that is why VMA and D3D12MA sub-allocate small/medium resources from shared blocks. In PE, `PE_MEMORY_USAGE_GPU_ONLY_DEDICATED` is used for acceleration-structure buffers (`AccelerationStructure.cpp`) and is the default for the scene’s per-frame buffer rings (`EnsureBufferRing` in `SceneBuffers.cpp`).',
      pseudocode: `Most buffers -> PE_MEMORY_USAGE_GPU_ONLY (sub-allocated by VMA / D3D12MA)
AS buffers, scene buffer rings -> PE_MEMORY_USAGE_GPU_ONLY_DEDICATED (VMA dedicated / D3D12MA committed)`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp:63-64
case PE_MEMORY_USAGE_GPU_ONLY_DEDICATED:
    return VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
// Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp:108-109
if (desc.memoryUsage == PE_MEMORY_USAGE_GPU_ONLY_DEDICATED)
    allocationDesc.Flags = D3D12MA::ALLOCATION_FLAG_COMMITTED;`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp', symbol: 'ToVmaCreateFlags', line: 57 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp', symbol: 'Dx12BufferImpl', line: 98 }
      ],
      aiTrap: 'AI calls raw `vkAllocateMemory` per buffer/texture (failing with `VK_ERROR_TOO_MANY_OBJECTS` once the allocation count passes `maxMemoryAllocationCount`!) or `CreateCommittedResource` in hot loops.'
    },
    {
      id: 'm5-q9',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'Vulkan', 'Memory'],
      prompt: 'Look at `Dx12BufferImpl.cpp:112` and `InitialStateForHeap`: what TWO strict DX12 rules apply to Ray Tracing Acceleration Structure storage buffers (`PE_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_KHR`)?',
      options: [
        'They must be in an `UPLOAD` heap and start in `GENERIC_READ`.',
        'They MUST live in a `D3D12_HEAP_TYPE_DEFAULT` heap, MUST be created in initial state `D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE` (and never transitioned away from it!), and MUST have `ALLOW_UNORDERED_ACCESS`.',
        'They must live in a `READBACK` heap.',
        'They can transition freely between `D3D12_RESOURCE_STATE_COPY_DEST` and `D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER`.'
      ],
      answer: 1,
      explanation: 'In DirectX Raytracing (DXR), an acceleration structure buffer’s state is **immutably** `D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE` for its entire lifetime — attempting to transition it with a normal transition barrier is a DX12 validation error! Notice `PushBufferTransition` in `Dx12CommandBufferImpl.cpp` (line 219) explicitly returns early if `before == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE` (instead, UAV barriers synchronize BLAS/TLAS builds!).',
      pseudocode: `DXR AS Buffer:
  Heap:  DEFAULT (asserted!)
  Flags: ALLOW_UNORDERED_ACCESS
  State: RAYTRACING_ACCELERATION_STRUCTURE (permanent! Never emit TRANSITION barrier — use UAV barrier!)`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp:41-42, 112-113
if (IsAccelerationStructureStorage(usage))
    return D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
...
PE_ERROR_IF(IsAccelerationStructureStorage(desc.usage) && m_heapType != D3D12_HEAP_TYPE_DEFAULT,
            "Dx12BufferImpl: acceleration-structure storage buffers must use a default heap");`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp', symbol: 'InitialStateForHeap', line: 39 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'PushBufferTransition', line: 211 }
      ],
      aiTrap: 'AI inserts a `D3D12_RESOURCE_STATE_UNORDERED_ACCESS -> RAYTRACING_ACCELERATION_STRUCTURE` transition barrier after `BuildRaytracingAccelerationStructure` — immediately failing DX12 validation!'
    },
    {
      id: 'm5-q10',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['WebGPU', 'Memory'],
      prompt: 'Look at `RhiBufferRules.cpp` (PE’s WebGPU buffer test) and `WebGpuQueueImpl.cpp`: WebGPU cannot keep a GPU buffer mapped while the GPU executes commands. How does PE’s WebGPU backend uphold `Buffer::Map() / Flush() / Unmap()` and persistent CPU-to-GPU buffers?',
      options: [
        'It stalls the browser with `wgpuBufferMapAsync` on every draw call.',
        'Host-visible buffers keep a CPU shadow copy; `Flush()` uploads its range with `wgpuQueueWriteBuffer` and merges it into the flushed ranges, and `UploadReferencedBuffers()` uploads every still-mapped referenced buffer whole right before `wgpuQueueSubmit`, so the writes land on the queue timeline BEFORE that submit’s commands!',
        'WebGPU ignores `Buffer::Flush()` completely.',
        'WebGPU only supports `GPU_ONLY` buffers.'
      ],
      answer: 1,
      explanation: 'In WebGPU, a `WGPUBuffer` CANNOT be simultaneously mapped and used by the GPU! So PE’s WebGPU backend writes into CPU shadow memory, uploads each `Flush()` range at once and merges touching flushed ranges so `Unmap()` uploads only the gaps no flush covered (`RhiBufferRules.cpp` Rule 1), and calls `UploadReferencedBuffers()` inside `WebGpuQueueImpl::Submit` right before `wgpuQueueSubmit` (Rule 2: `wgpuQueueWriteBuffer` executes in queue timeline order BEFORE subsequent submitted command buffers!).',
      pseudocode: `WebGPU Host-Visible Buffer Model:
  Map -> returns CPU shadow memory (m_shadow)
  Flush(off, sz) -> wgpuQueueWriteBuffer(range) + merge into flushed ranges
  Unmap -> uploads only the gaps no Flush covered
  Queue::Submit -> impl->UploadReferencedBuffers() (still-mapped buffers, whole) -> wgpuQueueSubmit() // writes land BEFORE commands!`,
      realCode: `// Phasma/Core/Code/API/WebGPU/WebGpuQueueImpl.cpp:26-28
// Rule 2: writeBuffer lands on the queue timeline before this submit's commands.
WebGpuCommandBufferImpl *impl = WebGpuCommandBufferImpl::From(cmd);
impl->UploadReferencedBuffers();`,
      refs: [
        { file: 'Phasma/Core/Code/API/WebGPU/WebGpuQueueImpl.cpp', symbol: 'WebGpuQueueImpl::Submit', line: 9 },
        { file: 'Phasma/WebGPU/Tests/RhiBufferRules/RhiBufferRules.cpp', symbol: 'TestRule1', line: 102 }
      ],
      aiTrap: 'AI tries to leave a `WGPUBuffer` mapped with `WGPUBufferUsage_MapWrite` and submit it in a draw call — WebGPU immediately rejects any command buffer referencing a currently mapped buffer!'
    },
    {
      id: 'm5-q11',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Images'],
      prompt: 'Why does `CommandBuffer::BeginPass`, `BlitImage`, and `ClearColors` call `img->MarkZeroAlphaUnknown()`, and why does `Image` track `std::atomic<bool> m_hasZeroAlpha`?',
      options: [
        'To check if a texture failed to load from disk.',
        'Whether a base-colour texture contains zero-alpha pixels feeds a per-mesh draw flag (`PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA`, set in `SceneBuffers.cpp`) — and any GPU write (`BeginPass` color write, `BlitImage`, `ClearColors`, or write barrier) invalidates that cached CPU knowledge (`MarkZeroAlphaUnknown`, which conservatively sets it back to “may have zero alpha”) so stale alpha metadata is never trusted!',
        'Because Vulkan forbids alpha=0 in swapchain images.',
        'To compress PNG textures automatically.'
      ],
      answer: 1,
      explanation: 'Any time you cache a CPU-side property about GPU image contents (like `m_hasZeroAlpha`), EVERY GPU path that can modify the image (`BeginPass`, `ClearColors`, `BlitImage`, `InvalidateZeroAlphaForBarrier`) MUST invalidate it at the shared RHI choke point (`CommandBuffer`). Otherwise rendering into a formerly opaque render target would leave the cache lying!',
      pseudocode: `Image::m_hasZeroAlpha -> known at texture load time
Any GPU write (BeginPass color att / ClearColors / BlitImage / write barrier)
  -> img->MarkZeroAlphaUnknown()  // never trust stale CPU content cache!`,
      realCode: `// Phasma/Core/Code/API/Command.cpp:136-138, 243-250
if (dst) dst->MarkZeroAlphaUnknown();
...
if (img && !PeFormatHasDepthOrStencil(img->GetFormat()))
    img->MarkZeroAlphaUnknown();`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.cpp', symbol: 'CommandBuffer::BlitImage / BeginPass', line: 134 },
        { file: 'Phasma/Core/Code/API/Image.h', symbol: 'Image::HasZeroAlpha / MarkZeroAlphaUnknown', line: 112 }
      ],
      aiTrap: 'AI caches texture metadata on load and forgets that render-to-texture passes or blits overwrite the image later on the GPU.'
    },
    {
      id: 'm5-q12',
      type: 'api-match',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Images', 'Memory'],
      prompt: 'Match each PhasmaEngine image view / memory concept to its exact Vulkan and DX12 role.',
      leftLabel: 'PhasmaEngine Concept',
      rightLabel: 'Vulkan / DX12 Mapping',
      pairs: [
        { left: '`Image::GetRTV()`', right: 'Vulkan attachment `VkImageView` | DX12 `D3D12_CPU_DESCRIPTOR_HANDLE` in RTV or DSV heap' },
        { left: '`Image::GetSRV(mip)`', right: 'Vulkan sampled `VkImageView` | DX12 SRV (`Texture2D` read-only view)' },
        { left: '`Image::GetUAV(mip)`', right: 'Vulkan storage `VkImageView` (single mip) | DX12 UAV (`RWTexture2D` single mip)' },
        { left: '`RHI::AlignTextureRowPitch(rowBytes)`', right: 'Rounds staging texture row stride to `D3D12_TEXTURE_DATA_PITCH_ALIGNMENT` (256 B on DX12)' }
      ],
      explanation: 'Notice how PE borrows DX12’s super-clear view terminology (`RTV`, `SRV`, `UAV`) in `Image.h` (`CreateRTV`, `CreateSRV`, `CreateUAV`) because it cleanly separates render-target attachment views, shader-sampled read views, and per-mip compute storage write views across all three backends!',
      pseudocode: `Image Views:
  RTV -> Render Target / Depth-Stencil Attachment
  SRV -> Shader Resource View (mip = -1 for full chain, or single mip)
  UAV -> Unordered Access View (always single mip level for RWTexture2D writes!)`,
      refs: [
        { file: 'Phasma/Core/Code/API/Image.h', symbol: 'CreateRTV / CreateSRV / CreateUAV', line: 94 },
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'RHI::AlignTextureRowPitch', line: 239 }
      ],
      aiTrap: 'AI tries to write several mips through one storage image / UAV view — a DX12 UAV addresses ONE mip (`D3D12_TEX2D_UAV::MipSlice`), and PE creates one single-mip UAV per mip on Vulkan too (`VulkanImageImpl::CreateUAV` sets `levelCount = 1`)!'
    },
    {
      id: 'm5-q13',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Memory'],
      prompt: 'Look at `RHI::GpuMemorySnapshot` in `RHI.h:22-36`. Why does PE track BOTH `used` (all apps from `VK_EXT_memory_budget` / DXGI) AND `app` (our own VMA/D3D12MA committed bytes), computing `other = used - app`?',
      options: [
        'Because `VMA` reports bytes in kilobytes while `VK_EXT_memory_budget` reports megabytes.',
        'Because VRAM is shared with Windows DWM, browsers, and other games! Knowing `budget` (`min(heapBudget, heapSize)`) vs `app` vs `other` tells you whether an OOM/stutter is caused by YOUR engine leaking VRAM or another process squeezing the OS budget.',
        'Because `app` includes CPU RAM while `used` is VRAM only.',
        'Because GPUs reserve 50% of VRAM for shaders.'
      ],
      answer: 1,
      explanation: 'Real-world engine telemetry! When VRAM exceeds `heapBudget`, Windows WDDM silently pages your VRAM allocations out across PCIe into system RAM (causing sudden FPS collapses without crashing!). Separating `app` (VMA/D3D12MA), `other` (external apps), and `budget` lets the profiler immediately diagnose VRAM oversubscription.',
      pseudocode: `VRAM Telemetry:
  size   = physical VRAM heap size
  budget = min(OS heapBudget, size)   // safe ceiling before WDDM eviction!
  app    = our VMA/D3D12MA committed bytes
  other  = max(0, OS_used - app)`,
      realCode: `// Phasma/Core/Code/API/RHI.h:22-30
struct MemoryInfo {
    uint64_t used = 0;   // heapUsage (ALL apps) from VK_EXT_memory_budget
    uint64_t budget = 0; // min(heapBudget, heapSize)
    uint64_t size = 0;   // heap size
    uint64_t app = 0;    // OUR committed bytes (from VMA)
    uint64_t other = 0;  // used - app (clamped >= 0)
    uint32_t heaps = 0;
};`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'MemoryInfo / GpuMemorySnapshot', line: 22 }
      ],
      aiTrap: 'AI checks only total VRAM size (`16 GB`) and ignores `VK_EXT_memory_budget` / `IDXGIAdapter3::QueryVideoMemoryInfo` — blowing past the OS budget when a browser or editor already holds 6 GB.'
    },
    {
      id: 'm5-q14',
      type: 'code-audit',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'Memory', 'AI-Trap'],
      prompt: 'Audit this AI-written texture upload to a `CopyDataToImageStaged` staging buffer for a `100 × 100` `RGBA8` (`4 bytes/px`, `400 bytes/row`) texture on DX12. Click the buggy line(s)!',
      codeLines: [
        'void UploadTexture2D(Image *img, const uint8_t *pixels, uint32_t w, uint32_t h) {',
        '    size_t rowBytes = w * 4; // 400 bytes',
        '    auto staging = RHII.GetStagingManager()->Allocate(rowBytes * h);',
        '    memcpy(staging.data, pixels, rowBytes * h);',
        '    // DX12 PlacedFootprint.RowPitch = rowBytes; CopyTextureRegion(...)',
        '}'
      ],
      bugLines: [3, 4],
      options: [
        'Lines 3–4 tightly pack `400`-byte rows into the staging buffer without padding each row to `RHI::AlignTextureRowPitch(rowBytes)` (256-byte alignment → `512` bytes/row on DX12)! That violates `D3D12_TEXTURE_DATA_PITCH_ALIGNMENT` (256 B) and either fails DX12 validation or uploads diagonally sheared garbage.',
        'Line 2 multiplies `w * 4` instead of `w * 8`.',
        'Line 3 should pass `PE_MEMORY_USAGE_GPU_ONLY`.',
        'Line 4 cannot use `memcpy` on persistently mapped staging memory.'
      ],
      answer: 0,
      explanation: 'In Vulkan, `VkBufferImageCopy` allows tightly packed rows (`bufferRowLength = 0`). In DX12, `D3D12_PLACED_SUBRESOURCE_FOOTPRINT::Footprint.RowPitch` MUST be a multiple of `D3D12_TEXTURE_DATA_PITCH_ALIGNMENT` (`256` bytes)! So for a `100×100 RGBA8` image (`400 B` per row), you must allocate `AlignTextureRowPitch(400) * 100 = 512 * 100` bytes and copy row-by-row with a `512`-byte destination stride!',
      pseudocode: `rowBytes = width * bytesPerPixel            // 400 B
rowPitch = RHII.AlignTextureRowPitch(400)   // 512 B on DX12 (256 B aligned!)
alloc    = Staging.Allocate(rowPitch * height)
for y in 0..height-1:
    memcpy(alloc.data + y * rowPitch, pixels + y * rowBytes, rowBytes)`,
      realCode: `// Phasma/Core/Code/API/RHI.h:239
size_t AlignTextureRowPitch(size_t rowBytes) { return Align(rowBytes, m_textureDataPitchAlignment); }`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'RHI::AlignTextureRowPitch', line: 239 }
      ],
      liveLab: 'cpp-memory-rebar',
      aiTrap: 'AI tests with power-of-two textures like `256×256 RGBA8` (`1024 B/row`, accidentally a multiple of 256!) and never notices the missing row-pitch alignment until a `100×100` UI icon or non-Po2 sprite shears into diagonal stripes on DX12!'
    },
    {
      id: 'm5-q15',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Memory'],
      prompt: 'Look at `VulkanBufferImpl.cpp:49-53`: why does PE automatically OR `vk::BufferUsageFlagBits::eShaderDeviceAddress` onto every `UNIFORM_BUFFER` and `STORAGE_BUFFER` when `UsesVulkanDescriptorHeap()` is true?',
      options: [
        'Because `eShaderDeviceAddress` makes buffers CPU-mappable.',
        'Because `VK_EXT_descriptor_heap` (and `VK_EXT_descriptor_buffer`) descriptors write raw 64-bit GPU virtual addresses (`vkGetBufferDeviceAddress`) straight into the descriptor heap buffer instead of opaque `VkBuffer` handles — and Vulkan requires `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT` on any buffer whose device address is queried!',
        'Because uniform buffers cannot be bound without ray tracing enabled.',
        'Because VMA requires `eShaderDeviceAddress` for all allocations.'
      ],
      answer: 1,
      explanation: 'Modern GPU descriptors (`VK_EXT_descriptor_heap`, `VK_EXT_descriptor_buffer`, DX12 CBV/SRV) are literally raw bytes containing GPU virtual addresses (`VkDeviceAddress` / `D3D12_GPU_VIRTUAL_ADDRESS`) plus sizes/strides! In Vulkan, calling `vkGetBufferDeviceAddress` on a buffer created without `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT` is a validation error, so `VulkanBufferImpl` automatically adds the bit whenever descriptor heaps are active.',
      pseudocode: `if UsesVulkanDescriptorHeap() && (usage & (UBO | SSBO)):
    vkUsage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
// Now VulkanHeapDescriptor.cpp can write {GetDeviceAddress() + offset, size} (VkDeviceAddressRangeEXT) into the heap!`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp:49-53
if (UsesVulkanDescriptorHeap() &&
    (usage & (PE_BUFFER_USAGE_UNIFORM_BUFFER | PE_BUFFER_USAGE_STORAGE_BUFFER))) {
    vkUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp', symbol: 'ToVkBufferUsage', line: 14 },
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanDescriptorHeap.h', symbol: 'VulkanDescriptorHeap', line: 39 }
      ],
      labLink: 'xray',
      aiTrap: 'AI adds `vkGetBufferDeviceAddress` support for bindless/RT/descriptor-buffers and forgets BOTH the `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT` buffer flag AND `VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT` on the VMA allocator!'
    }
  ]
});
