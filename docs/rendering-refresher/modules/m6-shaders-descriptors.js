// Module 6: Shaders, Reflection, Descriptors, Root Signatures & PSOs
window.PE_MODULES.push({
  id: 'm6-shaders-descriptors',
  title: 'Shaders, Reflection, Descriptors & PSOs',
  shortTitle: 'Shaders & Descriptors',
  summary: 'DXC vs Slang compilation & SPIR-V patching, SPIRV-Cross reflection, the shared DX12 root signature & descriptor heaps, Vulkan Sets vs VK_EXT_descriptor_heap, WebGPU 16-texture limits, and PSO caching/hot-reload.',
  focusTags: ['Shaders', 'Vulkan', 'DX12', 'WebGPU', 'RootSignature', 'Slang', 'AI-Trap'],
  questions: [
    {
      id: 'm6-q1',
      type: 'mcq',
      difficulty: 'boss',
      tags: ['Shaders', 'Vulkan', 'DX12'],
      prompt: 'Look at `SlangCompiler.cpp:156` (`RestoreDroppedInputs`)! Why did compiling PE’s HLSL vertex shaders with `slangc` break shadow casters until PE patched the emitted SPIR-V?',
      options: [
        'Slang cannot compile matrix multiplications.',
        'At optimization levels above `-O0`, Slang dead-code-eliminates unused vertex inputs (unlike DXC’s `-fspv-preserve-interface`); since PE’s `Reflection::GetVertexAttributes` computes vertex buffer byte offsets from the shader’s reflected inputs, dropping an unused `uv` in `ShadowsVS` shifted every subsequent attribute (`joints`, `weights`, `PE_DRAW_ID`) to the WRONG byte offset!',
        'Slang swaps row-major and column-major matrices automatically.',
        'Slang only outputs WGSL, not SPIR-V.'
      ],
      answer: 1,
      explanation: 'What an extraordinary real compiler-vs-reflection pitfall! `ShadowsVS` takes `VS_INPUT_Depth` `{ position, uv, joints, weights, id }` and never reads `uv`, so Slang leaves `uv` out of the SPIR-V entry-point interface. When `Reflection::GetVertexAttributes` walks the surviving inputs (`offset += input.size`), `joints` and `weights` land 8 bytes too early, and shadow casters read joints, weights and draw IDs from the wrong bytes! PE’s `RestoreDroppedInputs` reads Slang’s reflection JSON and re-declares the dropped inputs at their original locations.',
      pseudocode: `VS_INPUT_Depth binding 0: [position:12B | uv:8B | joints:16B | weights:16B]  (PE_DRAW_ID on binding 1)
ShadowsVS ignores uv -> Slang leaves uv out of the SPIR-V!
Reflection::GetVertexAttributes lays offsets out from the surviving inputs:
  position@0, joints@12 (WRONG! real joints are @20!), weights@28 (WRONG! real @36)
PE Fix: RestoreDroppedInputs() declares each dropped input again at its location!`,
      realCode: `// Phasma/Core/Code/API/SlangCompiler.cpp:156-159
// Slang leaves an unused vertex input out of the module (only -O0 keeps it); DXC keeps it
// (-fspv-preserve-interface). Reflection::GetVertexAttributes lays a vertex buffer out from the shader's
// inputs, so a dropped one shifts every later attribute: ShadowsVS ignores its uv, and shadow casters read
// joints, weights and draw IDs from the wrong bytes. Declare each dropped input again at its location.`,
      refs: [
        { file: 'Phasma/Core/Code/API/SlangCompiler.cpp', symbol: 'RestoreDroppedInputs', line: 160 }
      ],
      aiTrap: 'AI derives `VkVertexInputAttributeDescription` offsets purely from SPIR-V reflection assuming every declared input survives optimization — the moment you switch compilers or optimize a depth/shadow shader, unused attributes vanish and silently corrupt every offset after them!'
    },
    {
      id: 'm6-q2',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'Shaders'],
      prompt: 'Inspect `Dx12RootSignature.h` & `Dx12RootSignature.cpp`! Why does `Dx12CbvBaseRegister(uint32_t space)` return `1u` for `space == 0` and `0u` for spaces `1..3`?',
      options: [
        'Because DX12 forbids `b0` in space 0.',
        'Because Root Parameter 0 (`DX12_ROOT_CONSTANTS_INDEX`) claims `register(b0, space0)` for the 32×32-bit (128-byte) push/root constants — so regular CBV descriptor tables in space 0 MUST start at `b1` (with `512 - 1 = 511` descriptors) to avoid colliding with the root constants!',
        'Because `b0` in space 0 is reserved for the swapchain.',
        'Because HLSL indices start at 1 in space 0.'
      ],
      answer: 1,
      explanation: 'Look at `Dx12RootSignature.cpp:13-31`! PhasmaEngine uses ONE unified Root Signature v1.1 for all pipelines: Root Param 0 = 32 inline 32-bit Root Constants at `(b0, space0)` (128 bytes, matching `PushConstantsBlock<128>`). Because `b0, space0` is already bound directly as root constants, the space-0 CBV descriptor table begins at `BaseShaderRegister = 1` (`b1..b511`), while spaces 1..3 start at `b0`.',
      pseudocode: `Dx12RootSignature (10 Root Parameters total):
  [0]     32x32-bit Root Constants at (b0, space0)  <-- 128 B push constants!
  [1..8]  For space s in 0..3:
            [Dx12CbvSrvUavRootIndex(s)]: CBV[b<cbvBase>..b511] @0 | SRV[t0..t511] @512 | UAV[u0..u511] @1024
            [Dx12SamplerRootIndex(s)]:   Sampler[s0..s511] @0
            (cbvBase = Dx12CbvBaseRegister(s) = (s == 0 ? 1 : 0) so space0 CBVs don't collide with b0!)
  [9]     Unbounded SRV[t0..UINT_MAX] in space100   <-- bindless scene textures!`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12RootSignature.h:19-22
inline uint32_t Dx12CbvBaseRegister(uint32_t space) {
    return space == 0 ? 1u : 0u;
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12RootSignature.h', symbol: 'Dx12CbvBaseRegister', line: 19 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12RootSignature.cpp', symbol: 'Dx12RootSignature', line: 7 }
      ],
      labLink: 'xray',
      aiTrap: 'AI maps both push constants AND descriptor set 0 binding 0 to `(b0, space0)` in a DX12 root signature — immediately failing `D3D12SerializeVersionedRootSignature` with overlapping register range errors!'
    },
    {
      id: 'm6-q3',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['DX12', 'Shaders'],
      prompt: 'Look at `Dx12RootSignature.cpp:30, 38, 46, 60, 75`: why does PE set `D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE` on its descriptor tables, AND why does line 91–92 set `D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED`?',
      options: [
        '`DESCRIPTORS_VOLATILE` disables descriptor caching on the CPU.',
        'In Root Signature v1.1, descriptors are static by default (written before the table is set during recording and unchanged until the command list finishes executing); `D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE` restores the 1.0 rule that descriptors may change after recording, until the command list is submitted (similar to Vulkan’s `VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT`), while the two `*_HEAP_DIRECTLY_INDEXED` root-signature flags allow SM 6.6 `ResourceDescriptorHeap[]` / `SamplerDescriptorHeap[]` direct indexing!',
        '`DESCRIPTORS_VOLATILE` allows binding NULL root signatures.',
        'Those flags are only required for ray tracing.'
      ],
      answer: 1,
      explanation: 'In D3D12 Root Signature 1.1, a range with `D3D12_DESCRIPTOR_RANGE_FLAG_NONE` has static descriptors: they must be written before the descriptor table is set on the command list and must not change until that command list has finished executing, which lets the driver optimise (for example by promoting them to root descriptors, which have no buffer bounds checks). Marking ranges `D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE` allows descriptors to change after recording, up until the command list is submitted, as in Root Signature 1.0; Vulkan’s closest equivalent is `VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT`.',
      pseudocode: `Root Signature v1.1 flags:
  D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE                -> descriptors may change after recording, until submission
  D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED -> enables SM 6.6 ResourceDescriptorHeap[idx]
  D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED     -> enables SM 6.6 SamplerDescriptorHeap[idx]`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12RootSignature.cpp:72-92
textureRange.NumDescriptors = UINT_MAX;
textureRange.BaseShaderRegister = 0;
textureRange.RegisterSpace = PE_TEXTURE_TABLE_DX_SPACE;
textureRange.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
// ...
desc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                      D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                      D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12RootSignature.cpp', symbol: 'textureRange', line: 70 }
      ],
      labLink: 'xray',
      aiTrap: 'AI writes Root Signature 1.1 ranges with `Flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE` and then rewrites a bindless descriptor after the table was set and before the command list has finished executing — breaking the static-descriptor promise the driver is allowed to optimise on!'
    },
    {
      id: 'm6-q4',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'Shaders'],
      prompt: 'Look at `VulkanDescriptorHeap.h:76-91` (`VK_EXT_descriptor_heap`). Notice the comment: `// Push data has no bind point, unlike descriptor sets and push constants; each bind point keeps its last values.` What does that mean when a command buffer switches between Graphics and Compute pipelines in descriptor-heap mode?',
      options: [
        'Graphics and Compute automatically share the exact same push constants.',
        'Unlike classic `vkCmdBindDescriptorSets(bindPoint, ...)` where Graphics and Compute have independent bound state on the command buffer, `VK_EXT_descriptor_heap` push data (`PushVulkanHeapData`) is a single flat push buffer shared across bind points — so PE tracks a `VulkanHeapBindState` per bind point (`m_heapStates`) and re-pushes it whenever `m_heapStateOwner` switches!',
        'Compute shaders cannot use `VulkanDescriptorHeap`.',
        'Descriptor heaps ignore push constants.'
      ],
      answer: 1,
      explanation: 'In classic Vulkan, binding a Compute descriptor set does NOT clobber your Graphics descriptor sets because Vulkan keeps separate state per bind point (`VK_PIPELINE_BIND_POINT_GRAPHICS`, `VK_PIPELINE_BIND_POINT_COMPUTE`, `VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR`). With `VK_EXT_descriptor_heap`, push data (`[0..127]` = user push constants, `[128..]` = `VulkanHeapSetData` table addresses & offsets) has NO bind point! So PE caches a `VulkanHeapBindState` per bind point and calls `PushVulkanHeapState` whenever another bind point takes over the push data (`ClaimHeapState` / `BindDescriptors`).',
      pseudocode: `VK_EXT_descriptor_heap push buffer layout:
  bytes [0..127]   -> user push constants (PushConstantsBlock<128>)
  bytes [128..]    -> VulkanHeapSetData[] { uint64 tableAddress, uint32 resourceOffset }
// No hardware bind point -> PE tracks m_heapStates[bindPoint] & m_heapStateOwner!`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanDescriptorHeap.h:76-91
constexpr uint32_t VulkanHeapSetPushOffset = 128;
struct VulkanHeapSetData { uint64_t tableAddress{}; uint32_t resourceOffset{}; uint32_t padding{}; };
// Push data has no bind point, unlike descriptor sets and push constants; each bind point keeps its last values.
struct VulkanHeapBindState {
    std::vector<VulkanHeapSetData> sets;
    std::array<uint8_t, VulkanHeapSetPushOffset> constants{};
    uint32_t constantsSize{};
};`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanDescriptorHeap.h', symbol: 'VulkanHeapBindState', line: 86 }
      ],
      labLink: 'xray',
      aiTrap: 'AI mixes `vkCmdPushDataEXT` across compute and graphics passes without re-pushing the previous bind point’s state — causing the next graphics draw to read the compute pass’s push constants and descriptor table pointers!'
    },
    {
      id: 'm6-q5',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Shaders'],
      prompt: 'Look at `VulkanDescriptorImpl.cpp:28-31`: `PE_DESCRIPTOR_TYPE_STORAGE_BUFFER`, `PE_DESCRIPTOR_TYPE_STRUCTURED_BUFFER`, and `PE_DESCRIPTOR_TYPE_BYTE_ADDRESS_BUFFER` ALL map to `vk::DescriptorType::eStorageBuffer`. Why does PE’s neutral `PeBindingType` still distinguish them?',
      options: [
        'Purely for debug string printing.',
        'Because DX12 (and WebGPU) DO split Read-Only buffers (`SRV` `t#` / `StructuredBuffer` with `structuredStride` vs raw `ByteAddressBuffer`) from Read-Write buffers (`UAV` `u#` / `RWStructuredBuffer` / `RWByteAddressBuffer`) at the descriptor layer, even though Vulkan lumps all of them into `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`!',
        'Because Vulkan does not support `ByteAddressBuffer`.',
        'Because `StructuredBuffer` maps to `eUniformBuffer` in Vulkan.'
      ],
      answer: 1,
      explanation: 'A classic RHI common-ground leak! In Vulkan, `StructuredBuffer<T>` (RO), `RWStructuredBuffer<T>` (RW), `ByteAddressBuffer` (RO), and `RWByteAddressBuffer` (RW) are all `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`. In DX12, RO uses an **SRV** (`t#`, `D3D12_SHADER_RESOURCE_VIEW_DESC`, needing `StructureByteStride` or `D3D12_BUFFER_SRV_FLAG_RAW`), while RW uses a **UAV** (`u#`, `D3D12_UNORDERED_ACCESS_VIEW_DESC`) — and in WebGPU, `read-only-storage` vs `storage` are distinct bind group layout entries! Notice `DescriptorBindingInfo::structuredStride` carries that exact DX12 stride.',
      pseudocode: `HLSL Buffer Type            | Vulkan Descriptor   | DX12 Descriptor (View)
----------------------------+---------------------+-------------------------------
StructuredBuffer<T>         | eStorageBuffer      | SRV (t#, StructureByteStride=sizeof(T))
RWStructuredBuffer<T>       | eStorageBuffer      | UAV (u#, StructureByteStride=sizeof(T))
ByteAddressBuffer           | eStorageBuffer      | SRV (t#, D3D12_BUFFER_SRV_FLAG_RAW, DXGI_FORMAT_R32_TYPELESS)
RWByteAddressBuffer         | eStorageBuffer      | UAV (u#, D3D12_BUFFER_UAV_FLAG_RAW, DXGI_FORMAT_R32_TYPELESS)`,
      realCode: `// Phasma/Core/Code/API/Vulkan/VulkanDescriptorImpl.cpp:28-31
case PE_DESCRIPTOR_TYPE_STORAGE_BUFFER:
case PE_DESCRIPTOR_TYPE_STRUCTURED_BUFFER: // Vulkan does not split RO from RW at the descriptor layer
case PE_DESCRIPTOR_TYPE_BYTE_ADDRESS_BUFFER:
    return vk::DescriptorType::eStorageBuffer;`,
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanDescriptorImpl.cpp', symbol: 'ToVkDescriptorType', line: 12 },
        { file: 'Phasma/Core/Code/API/Descriptor.h', symbol: 'DescriptorBindingInfo', line: 57 }
      ],
      labLink: 'xray',
      aiTrap: 'AI builds a Vulkan-first RHI with only `STORAGE_BUFFER` and no `structuredStride` or RO/RW split — then hits a brick wall when porting to DX12 or WebGPU!'
    },
    {
      id: 'm6-q6',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['WebGPU', 'DX12', 'Shaders'],
      prompt: 'Read `docs/wiki/architecture/rendering.md:99` about `ParticleManager::LoadTexture`: why does it cap particle textures at 16 (and 15 under the WebGPU profile, falling back to texture 0 on a 16th)?',
      options: [
        'Because `ParticlePS` only supports 16 particles total.',
        'Because `ParticlePS` binds `textures[16]` with the scene depth at binding `16` — a 17th would index past the table on DX12 and overwrite the depth descriptor; and under WebGPU, the spec guarantees only **16 sampled textures per shader stage** (`15` particle textures + `1` scene depth = `16`)!',
        'Because PNG files cannot have more than 16 layers.',
        'Because Vulkan caps sampled textures at 16.'
      ],
      answer: 1,
      explanation: 'Real cross-API hardware limits! WebGPU’s guaranteed minimum `maxSampledTexturesPerShaderStage` is **16** (and WebGPU has no unbounded bindless arrays). If `ParticlePS` binds 16 particle textures PLUS 1 depth texture = 17 sampled textures, WebGPU pipeline creation fails outright — and on DX12 writing slot 16 into a 16-entry table clobbers the adjacent depth descriptor!',
      pseudocode: `WebGPU guaranteed limit: maxSampledTexturesPerShaderStage = 16
  15 particle textures + 1 scene depth = 16  (SAFE!)
  16 particle textures + 1 scene depth = 17  (EXCEEDS WebGPU limit!)
Desktop ParticlePS table: textures[0..15], depth @ binding 16 (17th overwrites depth!)`,
      realCode: `// docs/wiki/architecture/rendering.md:99
// ParticleManager::LoadTexture refuses a 17th particle texture; under the web profile a 16th falls
// back to texture 0 with a warning, because 15 separate bindings plus the scene depth fill WebGPU's
// guaranteed 16 sampled textures.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'ParticleManager::LoadTexture', line: 99 },
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'GpuLimits::maxSampledTexturesPerShaderStage', line: 47 }
      ],
      labLink: 'xray',
      aiTrap: 'AI writes shaders with 20 separate `Texture2D` bindings or unbounded `Texture2D tex[]` without checking `GpuLimits` — works on desktop Vulkan/DX12 and completely fails on WebGPU!'
    },
    {
      id: 'm6-q7',
      type: 'code-audit',
      difficulty: 'deep',
      tags: ['DX12', 'Shaders', 'AI-Trap'],
      prompt: 'Look at `GBufferVS.hlsl:27-39`! An AI refactored the `#ifdef PE_OPENPBR_FORWARD` block and reused the exact same variable names (`data` and `constants`) in BOTH branches with different `[[vk::binding(...)]]` numbers. Click the buggy line(s) and pick why DX12 reflection breaks!',
      codeLines: [
        '#ifdef PE_OPENPBR_FORWARD',
        '[[vk::binding(16, 0)]] ByteAddressBuffer data;',
        '[[vk::binding(17, 0)]] StructuredBuffer<Mesh_Constants> constants;',
        '#else',
        '[[vk::binding(0, 0)]] ByteAddressBuffer data;',
        '[[vk::binding(1, 0)]] StructuredBuffer<Mesh_Constants> constants;',
        '#endif'
      ],
      bugLines: [2, 3],
      options: [
        'Lines 2–3 reuse the exact same HLSL resource names (`data`, `constants`) as the `#else` branch! Because PE’s DX12 backend parses `[[vk::binding]]` by resource name from the UNPREPROCESSED source (where both branches appear), the two bindings collide — PE solves this by giving the `#ifdef` branch distinct names (`pe_frameData`, `pe_constants`) and `#define`-ing `data`/`constants` to them!',
        'Line 2 uses binding 16, which is illegal in Vulkan.',
        'Line 5 cannot use `ByteAddressBuffer` in a vertex shader.',
        'HLSL does not support `#ifdef` around resource declarations.'
      ],
      answer: 0,
      explanation: 'Look straight at `GBufferVS.hlsl:28-34`! That real comment explains why `pe_frameData` / `pe_constants` exist with `#define data pe_frameData`: DX12 DXIL reflection reports `t#`/`b#` registers, and PE correlates `[[vk::binding(binding, set)]]` annotations from source by resource name! Giving each branch unique resource names avoids ambiguous binding lookup.',
      pseudocode: `// PE pattern in GBufferVS.hlsl:
#ifdef PE_OPENPBR_FORWARD
  [[vk::binding(16, 0)]] ByteAddressBuffer pe_frameData;
  #define data pe_frameData
#else
  [[vk::binding(0, 0)]]  ByteAddressBuffer data;
#endif`,
      realCode: `// Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl:28-34
// OpenPBRForwardPass: material pass 2's lighting push constants and set-0 layout (MaterialForwardHead.slang). Own names:
// the DX12 backend reads [[vk::binding]] by resource name from the unpreprocessed source, where both branches appear.
[[vk::push_constant]] PushConstants_Lighting pc;
[[vk::binding(16, 0)]] ByteAddressBuffer pe_frameData;
[[vk::binding(17, 0)]] StructuredBuffer<Mesh_Constants> pe_constants;
#define data pe_frameData
#define constants pe_constants`,
      refs: [
        { file: 'Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl', symbol: 'PE_OPENPBR_FORWARD bindings', line: 27 }
      ],
      aiTrap: 'AI "cleans up" `pe_frameData` / `pe_constants` back to plain `data` / `constants` in both branches — DX12’s name-keyed `[[vk::binding]]` map (`ExtractSourceBindings`) then keeps only one binding per name and silently binds the wrong slot, while Vulkan (which reflects SPIR-V directly) keeps working!'
    },
    {
      id: 'm6-q8',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Shaders'],
      prompt: 'Look at `PassInfo` in `Pipeline.h:158`: why does `PassInfo` store `std::vector<std::vector<Descriptor *>> m_descriptorsPF` (a vector of descriptor sets **Per Frame-in-flight**, sized to `RHII.GetSwapchainImageCount()`) instead of a single `std::vector<Descriptor *>`?',
      options: [
        'Because Vulkan forbids reusing a descriptor set across two frames.',
        'Because while Frame 0 is still executing on the GPU, Frame 1 on the CPU may update per-frame uniform/storage buffers or swap render targets — updating a descriptor set still in use by an in-flight command buffer is a GPU data race / Vulkan validation error unless each frame-in-flight owns its own descriptor set!',
        'Because DX12 only allows 1 descriptor per frame.',
        'Because `PassInfo` creates one pipeline per frame.'
      ],
      answer: 1,
      explanation: 'Even with `VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT`, modifying a descriptor binding that an in-flight draw is *actively reading* causes a GPU race! Giving each frame-in-flight (`0..swapchainCount-1`) its own `Descriptor*` set (`GetDescriptors(frame)`) ensures Frame 1 writes only to Frame 1’s descriptor set after Frame 1’s previous GPU work has finished.',
      pseudocode: `m_descriptorsPF[0] -> used by Frame 0 (safe to update only after Wait(cmds[0]))
m_descriptorsPF[1] -> used by Frame 1 (safe to update only after Wait(cmds[1]))`,
      realCode: `// Phasma/Core/Code/API/Pipeline.cpp:129
m_descriptorsPF.resize(RHII.GetSwapchainImageCount(), std::vector<Descriptor *>{});`,
      refs: [
        { file: 'Phasma/Core/Code/API/Pipeline.h', symbol: 'PassInfo::m_descriptorsPF', line: 158 },
        { file: 'Phasma/Core/Code/API/Pipeline.cpp', symbol: 'PassInfo::PassInfo', line: 129 }
      ],
      aiTrap: 'AI allocates a single `VkDescriptorSet` per render pass and calls `vkUpdateDescriptorSets` every frame before `vkCmdDraw` — triggering `VUID-vkUpdateDescriptorSets-None-03047` (a set whose bindings lack `VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT` / `VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT` must not be updated while a pending command buffer uses it)!'
    },
    {
      id: 'm6-q9',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Shaders'],
      prompt: 'During live shader hot-reload, why does `CommandBuffer::RetirePipelines(const PassInfo &info)` hand old cached `Pipeline*` objects to `DeletionQueue` instead of calling `delete pipeline` immediately?',
      options: [
        'Because `vkDestroyPipeline` cannot be called on the main thread.',
        'Because previously submitted frames-in-flight on the GPU may still be executing draw calls that reference that old `VkPipeline` / `ID3D12PipelineState` — retiring it through the deletion queue keeps it alive until those frames finish!',
        'Because `Pipeline` has a private destructor.',
        'Because pipelines must be saved to disk before deletion.'
      ],
      answer: 1,
      explanation: 'Just like buffers and images, a `VkPipeline` or `ID3D12PipelineState` is referenced by in-flight GPU commands! `RetirePipelines` evicts the old entries from `CommandBuffer::s_pipelines` so the next frame compiles & binds the new shader, while deferring destruction of the old pipeline until the GPU finishes any pending draws using it.',
      pseudocode: `On Shader Hot-Reload:
  1. Recompile Shader -> update PassInfo hash
  2. CommandBuffer::RetirePipelines(info) -> erase from s_pipelines, push Destroy() to DeletionQueue!
  3. Next frame misses s_pipelines cache -> builds fresh PSO cleanly!`,
      realCode: `// Phasma/Core/Code/API/Command.h:193-194
// Drops the cached pipelines built from info; frames in flight keep them until the deletion queue runs.
static void RetirePipelines(const PassInfo &info);`,
      refs: [
        { file: 'Phasma/Core/Code/API/Command.h', symbol: 'CommandBuffer::RetirePipelines', line: 194 }
      ],
      aiTrap: 'AI destroys the old `VkPipeline` immediately on shader reload without `vkDeviceWaitIdle` or a deletion queue — violating `VUID-vkDestroyPipeline-pipeline-00765` (all submitted commands that refer to the pipeline must have completed execution), which is undefined behaviour and can end in `VK_ERROR_DEVICE_LOST`!'
    },
    {
      id: 'm6-q10',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'Shaders'],
      prompt: 'Look at `Descriptor.h:239-242` and `RHI.h:267-272` (`GetTextureTable(frame)`, `IsShared()`, `IsTextureTable()`). Why does PhasmaEngine make the bindless scene texture array (`pe_textures`) a **single RHI-owned shared `Descriptor*` per frame** rather than letting every `PassInfo` allocate its own full-size bindless descriptor set?',
      options: [
        'Because Vulkan only allows 1 descriptor set per process.',
        'Because duplicating a huge bindless texture array across dozens of passes/materials wastes descriptor-pool / descriptor-heap budget (`bindlessBudget`) and forces O(passes × textures) descriptor writes whenever a new texture loads; sharing ONE `RHI::GetTextureTable(frame)` means every pass whose `pe_textures` set holds nothing else binds it at zero extra memory and updates happen ONCE per frame slot!',
        'Because DX12 cannot bind two descriptor tables.',
        'Because `Descriptor::Destroy` leaks non-shared descriptors.'
      ],
      answer: 1,
      explanation: 'In PE, the depth, G-buffer and material passes (`DepthPS`, `VisibilityPS`, `GBufferPS`, `ObjectIdPS`, the MaterialX `MaterialShade`/`MaterialMask`/`MaterialThin`/`VisibilityDebug` heads) declare `pe_textures` alone in its set, and `PassInfo::ReflectDescriptors` swaps that set for `RHI::GetTextureTable(frame)`. Making `m_textureTables[frame]` a shared RHI-owned descriptor (`m_shared = true`, so `Descriptor::Destroy` leaves it alone) means one copy of the array per frame in flight instead of one per pass, and `Scene::UpdateImageViews` writes each frame’s table once. Ray tracing (`RTCommon.hlsl`, set 0 binding 12) mixes the array with other bindings, so it keeps its own copy.',
      pseudocode: `RHI::m_textureTables[frame] (1 shared bindless descriptor per frame in flight)
  ├── Bound by Depth / DepthLate / GBuffer / ObjectId / VisibilityDebug / MaterialShade (set 2)
  ├── Bound by MaterialMask / MaterialThin (set 1)
  └── NOT RayTracingPass: pe_textures shares its set 0 with other bindings -> own copy
// When a new texture loads -> Scene::UpdateImageViews writes each frame's table ONCE, not once per pass!`,
      realCode: `// Phasma/Core/Code/API/RHI.h:267-272
// Scene textures for one frame in flight, bound by every pass whose pe_textures set holds nothing else.
Descriptor *GetTextureTable(uint32_t frame);
bool ReserveBindlessTextures(uint32_t count);`,
      refs: [
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'RHI::GetTextureTable', line: 268 },
        { file: 'Phasma/Core/Code/API/Descriptor.h', symbol: 'Descriptor::IsShared', line: 240 }
      ],
      labLink: 'xray',
      aiTrap: 'AI allocates a separate full-size bindless texture array inside every render pass and material — multiplying descriptor-heap use by the number of passes and frames in flight, and rewriting every copy whenever a texture loads!'
    },
    {
      id: 'm6-q11',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'Shaders'],
      prompt: 'Look at `DescriptorLayout::CalculateHash` in `Descriptor.h:100-128`. Notice it hashes `info.webgpu.*` facts (`sampleType`, `viewDimension`, `storageFormat`, `storageAccess`, `multisampled`) in addition to `binding`, `count`, `type`, `dxRegister`, and `dxSpace`. Why does WebGPU need those extra fields in the layout hash when Vulkan does not?',
      options: [
        'Because WebGPU does not have binding numbers.',
        'Because in Vulkan, `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE` works for 2D, 3D, Cube, Depth, Float, Uint, or MSAA textures interchangeably in a `VkDescriptorSetLayout`, whereas WebGPU’s `WGPUBindGroupLayoutEntry` bakes `texture.sampleType` (float/unfilterable-float/depth/uint), `viewDimension` (2d/cube/3d), `multisampled`, and `storageTexture.format` directly into the `WGPUBindGroupLayout`!',
        'Because WebGPU hashes shader source text inside `DescriptorLayout`.',
        'Because Vulkan ignores `DescriptorLayout::CalculateHash`.'
      ],
      answer: 1,
      explanation: 'Another huge cross-API insight! If two shaders both have `binding 0 = SampledImage`, Vulkan can share ONE `VkDescriptorSetLayout` even if Shader A samples a `Texture2D<float4>` and Shader B samples a `TextureCube` or `Texture2D<uint>`. In WebGPU, those two `WGPUBindGroupLayout`s are INCOMPATIBLE! Hashing `WebGpuBindingFacts` prevents `DescriptorLayout::GetOrCreate` from returning a mismatched cached layout.',
      pseudocode: `Vulkan DescriptorSetLayout: { binding=0, type=SAMPLED_IMAGE }  // works for 2D, Cube, Depth, Uint!
WebGPU BindGroupLayout:     { binding=0, sampleType=depth, viewDimension=2d-array, multisampled=false }
// Different sampleType or viewDimension => MUST be a distinct cached DescriptorLayout!`,
      realCode: `// Phasma/Core/Code/API/Descriptor.h:118-124
hash.Combine(info.webgpu.buffer);
hash.Combine(info.webgpu.sampleType);
hash.Combine(info.webgpu.viewDimension);
hash.Combine(info.webgpu.storageFormat);
hash.Combine(info.webgpu.storageAccess);
hash.Combine(info.webgpu.sampler);
hash.Combine(info.webgpu.multisampled);`,
      refs: [
        { file: 'Phasma/Core/Code/API/Descriptor.h', symbol: 'DescriptorLayout::CalculateHash', line: 100 }
      ],
      labLink: 'xray',
      aiTrap: 'AI caches `WGPUBindGroupLayout` keyed only by `(binding, type)` like Vulkan — then fails WebGPU validation whenever a depth texture (`unfilterable-float`/`depth`) hits a layout cached from a color texture (`float`)!'
    },
    {
      id: 'm6-q12',
      type: 'mcq',
      difficulty: 'core',
      tags: ['DX12', 'Shaders'],
      prompt: 'Look at `Dx12DescriptorHeap.h`: why does `Dx12DescriptorHeap` track BOTH `D3D12_CPU_DESCRIPTOR_HANDLE m_cpuStart` and `D3D12_GPU_DESCRIPTOR_HANDLE m_gpuStart` (guarded by `m_shaderVisible`), and why does `Dx12SwapchainImpl` create its RTV heap with `D3D12_DESCRIPTOR_HEAP_FLAG_NONE` (non-shader-visible)?',
      options: [
        'Because DX12 RTVs are always shader-visible.',
        'In DX12, ONLY `CBV_SRV_UAV` and `SAMPLER` heaps can be `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE` (giving them a GPU handle for `SetGraphicsRootDescriptorTable`), while `RTV` and `DSV` heaps MUST be CPU-only (`D3D12_DESCRIPTOR_HEAP_FLAG_NONE`, used by `OMSetRenderTargets`) — and CPU staging heaps (`D3D12_DESCRIPTOR_HEAP_FLAG_NONE`) are used to create descriptors that are copied via `CopyDescriptorsSimple` into shader-visible heaps!',
        'Because `m_gpuStart` is only used on integrated GPUs.',
        'Because `D3D12_DESCRIPTOR_HEAP_FLAG_NONE` disables descriptors.'
      ],
      answer: 1,
      explanation: 'In DX12 there are 4 heap types: `CBV_SRV_UAV`, `SAMPLER`, `RTV`, `DSV`. Only `CBV_SRV_UAV` and `SAMPLER` heaps can be `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE` (and a command list can bind at most ONE shader-visible CBV_SRV_UAV heap + ONE shader-visible SAMPLER heap at a time via `SetDescriptorHeaps`!). Creating an `RTV` or `DSV` heap with `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE` is a debug-layer error, and `GetGPUDescriptorHandleForHeapStart()` on a non-shader-visible heap returns a null handle!',
      pseudocode: `DX12 Descriptor Heap Types:
  RTV / DSV       -> D3D12_DESCRIPTOR_HEAP_FLAG_NONE (CPU handle only -> OMSetRenderTargets)
  CBV_SRV_UAV     -> Staging (D3D12_DESCRIPTOR_HEAP_FLAG_NONE, CPU) OR Shader-Visible (D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, CPU+GPU)
  SAMPLER         -> Max 2,048 entries in a Shader-Visible Sampler Heap!`,
      realCode: `// Phasma/Core/Code/API/DX12/Dx12SwapchainImpl.cpp:102-105
D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
rtvHeapDesc.NumDescriptors = bbCount;
rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;`,
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12DescriptorHeap.h', symbol: 'Dx12DescriptorHeap', line: 8 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12SwapchainImpl.cpp', symbol: 'rtvHeapDesc', line: 102 }
      ],
      aiTrap: 'AI calls `SetDescriptorHeaps` before every draw call (changing descriptor heaps can incur a pipeline flush on some hardware!) or passes `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE` on an RTV/DSV heap.'
    },
    {
      id: 'm6-q13',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Shaders', 'C++'],
      prompt: 'Look at `Shader.h:48-54`: why does `Shader::Create` throw `ShaderVariantMissingError` on the WebGPU/browser build instead of invoking DXC or `slangc` at runtime?',
      options: [
        'Because WebGPU uses GLSL instead of HLSL.',
        'Because browsers do not ship a runtime HLSL/Slang compiler (the `PE_RUNTIME_SHADER_COMPILER` define is off on Emscripten); shaders are pre-baked offline into SPIR-V/WGSL, and throwing `ShaderVariantMissingError` lets an optional render pass catch it gracefully instead of aborting the whole browser page!',
        'Because C++ exceptions are disabled on Emscripten.',
        'Because `ShaderCache` deletes missing shaders.'
      ],
      answer: 1,
      explanation: 'Notice `CMakeLists.txt:70-79`: the Emscripten build sets `PE_RUNTIME_SHADER_COMPILER_DEFAULT OFF` (so `PE_ENABLE_RUNTIME_SHADER_COMPILER` defaults off and `PE_RUNTIME_SHADER_COMPILER` is not defined) and adds `-fwasm-exceptions`; the browser reads shaders baked on desktop (`tools/bake_web_shaders.py`). Throwing a typed `ShaderVariantMissingError` lets optional passes degrade gracefully instead of crashing the entire WASM app.',
      pseudocode: `Desktop: HLSL/.slang -> DXC or slangc (runtime, content-hashed ShaderCache) -> SPIR-V / DXIL
Browser: Pre-baked SPIR-V -> SpvToWgsl / baked WGSL; missing variant -> throws ShaderVariantMissingError`,
      realCode: `// Phasma/Core/Code/API/Shader.h:48-54
// The browser compiles no shaders: Shader::Create throws this for a module the page's bake lacks,
// so a caller that can do without it (a render pass) can catch it instead of aborting the page.
class ShaderVariantMissingError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};`,
      refs: [
        { file: 'Phasma/Core/Code/API/Shader.h', symbol: 'ShaderVariantMissingError', line: 50 },
        { file: 'CMakeLists.txt', symbol: 'PE_WEB Emscripten config', line: 70 }
      ],
      aiTrap: 'AI assumes runtime shader compilation exists on every platform — breaking Android/Web/console builds where DXC/slangc cannot run at runtime.'
    },
    {
      id: 'm6-q14',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Shaders', 'C++'],
      prompt: 'Look at `ShaderCache::ParseShader` mentioned in `docs/wiki/architecture/rendering.md:53`. Why did PE replace regex-based `#include` scanning with a direct grammar parser, and what is `ShaderCache`’s invalidation rule?',
      options: [
        'Regex cannot match quoted strings in C++.',
        'Running `std::regex` on every shader source line added cost to every material/pass rebuild; a direct quoted-include parser expands `#include`s recursively to produce byte-identical text, and `ShaderCache` hashes the expanded source + defines + compiler choice (`DXC`/`Slang`) so any header or define edit invalidates the cache!',
        'ShaderCache only caches shaders for 1 frame.',
        'ShaderCache ignores `#include` files.'
      ],
      answer: 1,
      explanation: 'In C++, `std::regex` is known to be slow, and this ran on every line of every shader source. Expanding `#include`s directly and hashing the *expanded* source text + entry point + local/global defines + stage + graphics API + compiler choice (DXC vs Slang) means a header edit changes the key (editing `Common.hlsl` recompiles every shader that includes it!).',
      pseudocode: `// ShaderCache::Init (ShaderCache.cpp) + Shader::Create (Shader.cpp)
key = hash(expanded source, entry point,
           GetGlobalDefinesHash() + local defines + stage,
           graphics API (+ SPIR-V target on Vulkan),
           "slang-compiler" when Shader::UsesSlang(path))`,
      realCode: `// docs/wiki/architecture/rendering.md:53
// ShaderCache::ParseShader recognizes the existing quoted-include grammar directly rather than
// invoking a regex on every source line. Recursive expansion and content-based cache invalidation
// remain unchanged; 64 runtime HLSL sources produce byte-identical expanded text.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Material Rebuilds', line: 51 },
        { file: 'Phasma/Core/Code/API/Shader.h', symbol: 'ShaderCompiler', line: 39 }
      ],
      aiTrap: 'AI keys shader disk caches only by the top-level `.hlsl` filename + mtime — so editing an `#include`d header like `Structures.hlsl` silently serves stale SPIR-V/DXIL with mismatched struct layouts!'
    },
    {
      id: 'm6-q15',
      type: 'api-match',
      difficulty: 'core',
      tags: ['Vulkan', 'DX12', 'WebGPU', 'Shaders'],
      prompt: 'Match each PhasmaEngine shader/pipeline concept to its cross-API reality.',
      leftLabel: 'PE Shader / Binding Feature',
      rightLabel: 'Cross-API Implementation',
      pairs: [
        { left: 'Shader bytecode target', right: 'Vulkan: SPIR-V | DX12: DXIL | WebGPU: WGSL (via SpvToWgsl)' },
        { left: 'Shader compilation backend', right: 'DXC (default) or `slangc` (`--shader-compiler slang`; `.slang` always uses `slangc`)' },
        { left: 'Push constants (`PushConstantsBlock<128>`)', right: 'VK: `vkCmdPushConstants` | DX12: Root Param 0 (32 DWORDs `b0,space0`) | WebGPU: dynamic UBO ring' },
        { left: 'Pipeline disk cache (`SavePipelineCache`)', right: 'Vulkan: async worker saves `VkPipelineCache` to disk | DX12: none kept' }
      ],
      explanation: 'Knowing the exact artifact format and binding path on each backend lets you debug cross-API shader bugs in minutes instead of guessing.',
      pseudocode: `HLSL/.slang -> DXC / slangc
  ├── Vulkan -> SPIR-V -> SPIRV-Cross reflection -> VkPipeline (+ disk VkPipelineCache)
  ├── DX12   -> DXIL   -> ID3D12ShaderReflection -> ID3D12PipelineState + shared Dx12RootSignature
  └── WebGPU -> SPIR-V -> SpvToWgsl -> WGSL -> WGPURenderPipeline / WGPUComputePipeline`,
      refs: [
        { file: 'Phasma/Core/Code/API/Shader.h', symbol: 'Shader::UsesSlang', line: 69 },
        { file: 'Phasma/Core/Code/API/RHI.h', symbol: 'RHI::SavePipelineCache', line: 228 }
      ],
      labLink: 'xray',
      aiTrap: 'AI assumes DX12 compiles SPIR-V natively or that WebGPU accepts HLSL/push-constants directly.'
    },
    {
      id: 'm6-q16',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'Shaders'],
      prompt: 'Look at `Pipeline.cpp:31-44` (`DestroyShaderSlot` inside `PassInfo::DestroyShaders()`). Why does it maintain a `std::vector<Shader *> destroyed` deduplication list while destroying shaders on a `PassInfo`?',
      options: [
        'To sort shaders alphabetically before destroying them.',
        'Because a single `PassInfo` can hold the SAME `Shader*` in more than one of its slots (`pCompShader`, `pVertShader`, `pTaskShader`, `pMeshShader`, `pFragShader`, `acceleration.rayGen`, `miss`, and each `HitGroup`’s `closestHit` / `anyHit` / `intersection`) — deduplicating prevents double-freeing the same `Shader*`!',
        'Because Vulkan requires destroying fragment shaders before vertex shaders.',
        'To leak shaders intentionally on shutdown.'
      ],
      answer: 1,
      explanation: 'Defensive C++ ownership hygiene! In ray-tracing pipelines in general, several hit groups can reuse one shader (e.g., a common alpha-test any-hit shader), which in a `PassInfo` means the same `Shader*` in several slots. Calling `Shader::Destroy` blindly on each slot would double-free the pointer on slot 2. Recording destroyed pointers in a tiny local vector guarantees every unique `Shader*` is destroyed exactly once and every slot is nulled out.',
      pseudocode: `DestroyShaderSlot(Shader*& slot, vector<Shader*>& destroyed):
  if !slot: return
  if slot in destroyed: slot = nullptr; return   // already freed -> prevent double-free!
  destroyed.push_back(slot)
  Shader::Destroy(slot)`,
      realCode: `// Phasma/Core/Code/API/Pipeline.cpp:31-44
void DestroyShaderSlot(Shader *&shader, std::vector<Shader *> &destroyed) {
    if (!shader) return;
    if (std::find(destroyed.begin(), destroyed.end(), shader) != destroyed.end()) {
        shader = nullptr;
        return;
    }
    destroyed.push_back(shader);
    Shader::Destroy(shader);
}`,
      refs: [
        { file: 'Phasma/Core/Code/API/Pipeline.cpp', symbol: 'DestroyShaderSlot', line: 31 }
      ],
      aiTrap: 'AI writes raw `delete hitGroup.closestHit; delete hitGroup.anyHit;` in a loop over ray-tracing hit groups — instant heap corruption the first time two hit groups share an `anyHit` shader!'
    }
  ]
});
