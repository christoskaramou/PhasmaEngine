// Chapter 6 Lesson Guide: Shaders, Reflection, Descriptors, Root Signatures & PSOs
window.PE_LESSONS = window.PE_LESSONS || {};

window.PE_LESSONS['m6-shaders-descriptors'] = {
  intro: 'How does one HLSL shader file compile to SPIR-V, DXIL, and WGSL, reflect its own bindings and vertex layouts, and bind its scene textures across Vulkan descriptor sets, VK_EXT_descriptor_heap, DX12 root signatures, and WebGPU bind groups? This chapter lays the whole pipeline bare.',
  labId: 'xray',
  liveLabs: ['cpp-descriptor-rebind'],
  pages: [
    {
      title: 'Page 1 — Shader Compilation (DXC vs Slang), Reflection & Caching',
      subtitle: 'From HLSL/.slang source to SPIR-V, DXIL, and WGSL — plus the real Slang dropped-input bug',
      image: 'assets/shader-binding-desk.png',
      imageCaption: 'HLSL / Slang compiles into SPIR-V, DXIL, or WGSL, feeding three physical binding tiers on the GPU: 128 B Push Constants, Spaces 0..3 Tables, and the Bindless Wall.',
      why: 'Writing three separate shader languages (GLSL + HLSL + WGSL) triples maintenance cost. PhasmaEngine authors shaders in HLSL (and `.slang` for OpenPBR/MaterialX), compiles them via DXC (default) or `slangc` (`--shader-compiler slang`), reflects their inputs & bindings automatically, and translates SPIR-V → WGSL via `SpvToWgsl` for browser WebGPU.',
      sections: [
        {
          heading: '1. Compiler Pipeline, Content-Hashed `ShaderCache` & Browser Pre-Baking',
          prose: '`ShaderCache::ParseShader` recursively expands `#include "..."` using a direct quoted-include grammar (replacing slow `std::regex`) and hashes the **expanded source + entry point + local/global defines + stage + graphics API + compiler choice (DXC vs Slang)** so editing any shared header like `Structures.hlsl` automatically invalidates every dependent shader!',
          bullets: [
            '**Desktop vs Browser (`ShaderVariantMissingError`)**: Emscripten web builds disable `PE_RUNTIME_SHADER_COMPILER`; shaders are pre-baked offline, and `Shader::Create` throws `ShaderVariantMissingError` if a variant is absent so optional render passes degrade cleanly instead of crashing the page.',
            '**Real PE Compiler War Story — `SlangCompiler::RestoreDroppedInputs`**: Unlike DXC (`-fspv-preserve-interface`), `slangc` strips unused vertex inputs above `-O0`. Because `Reflection::GetVertexAttributes` computes vertex buffer byte offsets from the shader’s reflected inputs, dropping the unused 8-byte `uv` in `ShadowsVS` moved `joints` and `weights` 8 bytes back, so shadow casters read joints, weights and draw IDs from the wrong bytes! PE reads Slang’s reflection JSON and patches dropped inputs back into SPIR-V.',
            '**Real PE DX12 Preprocessor Quirk (`GBufferVS.hlsl:28`)**: Because PE’s DX12 backend looks up `[[vk::binding]]` by resource name from the *unpreprocessed* HLSL text, `#ifdef PE_OPENPBR_FORWARD` gives its alternate bindings unique names (`pe_frameData`, `pe_constants`) and `#define`s `data`/`constants` to them so the two branches never collide!'
          ],
          realCode: `// Phasma/Core/Code/API/SlangCompiler.cpp:156-159
// Slang leaves an unused vertex input out of the module (only -O0 keeps it); DXC keeps it
// (-fspv-preserve-interface). Reflection::GetVertexAttributes lays a vertex buffer out from
// the shader's inputs, so a dropped one shifts every later attribute...`,
          refs: [
            { file: 'Phasma/Core/Code/API/SlangCompiler.cpp', symbol: 'RestoreDroppedInputs', line: 160 },
            { file: 'Phasma/Core/Code/API/Shader.h', symbol: 'ShaderCompiler', line: 39 },
            { file: 'Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl', symbol: 'PE_OPENPBR_FORWARD bindings', line: 27 }
          ]
        }
      ]
    },
    {
      title: 'Page 2 — Descriptors, DX12 Mega Root Signature, `VK_EXT_descriptor_heap` & PSOs',
      subtitle: 'Mapping the 3 GPU binding tiers side-by-side across Vulkan, DX12, and WebGPU',
      why: 'Descriptors are the #1 place where Vulkan, DX12, and WebGPU diverge under the hood. Understanding how PE’s shared `Dx12RootSignature`, Vulkan’s `VK_EXT_descriptor_heap`, `RHI::GetTextureTable(frame)`, and per-frame `m_descriptorsPF` work lets you spot cross-API binding bugs instantly.',
      sections: [
        {
          heading: '1. The 3 Physical Binding Tiers Across All 3 APIs',
          prose: 'Look at the GPU Binding Architecture illustration on Page 1 and compare exact register & memory layouts:',
          compareTable: {
            headers: ['Tier', 'Vulkan (Sets + `VK_EXT_descriptor_heap`)', 'DX12 (`Dx12RootSignature` v1.1)', 'WebGPU (`WebGpuRhiImpl`)'],
            rows: [
              ['**Tier 1: Push / Root Constants (128 B)**', '`vkCmdPushConstants` / heap push bytes `[0..127]`', '**Root Param 0**: 32×32-bit inline constants at `(b0, space0)` → forces space-0 CBVs to start at **`b1`** (`Dx12CbvBaseRegister(0)==1`)!', 'No native push constants → dynamic uniform ring uploaded in `UploadPush()`'],
              ['**Tier 2: Per-Space Tables (Spaces 0..3)**', 'Per-frame `VkDescriptorSet`s (or `VulkanHeapSetData` pushed at offset `128`). NOTE: heap push data has **NO bind point**, so PE tracks `m_heapStates` per bind point!', '**Root Params 1..8**: per space 0..3, a CBV/SRV/UAV table at `Dx12CbvSrvUavRootIndex(space)` (512 CBV@0 (511 in space 0), 512 SRV@512, 512 UAV@1024) + a sampler table at `Dx12SamplerRootIndex(space)` (512), every range marked **`D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE`**!', '`WGPUBindGroup` 0..2 (group 3 is the push-constant ring, `kPushGroup`); `DescriptorLayout::CalculateHash` MUST hash `WebGpuBindingFacts` (`sampleType`, `viewDimension`, `multisampled`)!'],
              ['**Tier 3: Bindless Scene Textures**', '1 shared `RHI::GetTextureTable(frame)` per frame in flight (`VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT` when the device supports it; in descriptor-heap mode the count is capped by `VulkanHeapTextureBudget()`)', '**Root Param 9** (`DX12_TEXTURE_TABLE_ROOT_INDEX`): unbounded SRV (`UINT_MAX`) in **`space100`**; the root signature also sets `D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED` / `_SAMPLER_HEAP_DIRECTLY_INDEXED` (SM 6.6)!', '**NO unbounded bindless!** Guaranteed limit = **16 sampled textures/stage** (`ParticleManager` caps web at 15 + 1 depth!).']
            ]
          },
          refs: [
            { file: 'Phasma/Core/Code/API/DX12/Dx12RootSignature.cpp', symbol: 'Dx12RootSignature', line: 7 },
            { file: 'Phasma/Core/Code/API/Vulkan/VulkanDescriptorHeap.h', symbol: 'VulkanHeapBindState', line: 86 },
            { file: 'Phasma/Core/Code/API/Descriptor.h', symbol: 'DescriptorLayout::CalculateHash', line: 100 }
          ]
        },
        {
          heading: '2. Four Crucial Descriptor & PSO Invariants',
          prose: 'Keep these four rules pinned in your head whenever reviewing shader/pass code:',
          bullets: [
            '**RO vs RW Buffers**: Vulkan maps `PE_DESCRIPTOR_TYPE_STORAGE_BUFFER`, `PE_DESCRIPTOR_TYPE_STRUCTURED_BUFFER`, and `PE_DESCRIPTOR_TYPE_BYTE_ADDRESS_BUFFER` all to `eStorageBuffer`, while DX12 splits RO (`SRV t#` with `structuredStride` or `D3D12_BUFFER_SRV_FLAG_RAW`) from RW (`UAV u#`), and WebGPU splits `read-only-storage` from `storage`!',
            '**DX12 Descriptor Heaps**: `RTV` and `DSV` heaps MUST be CPU-only (`D3D12_DESCRIPTOR_HEAP_FLAG_NONE`); ONLY `CBV_SRV_UAV` and `SAMPLER` heaps can be `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE` (and avoid calling `SetDescriptorHeaps` per draw — changing heaps can incur a pipeline flush on some hardware!).',
            '**Per-Frame Descriptors (`PassInfo::m_descriptorsPF`)**: Sized to `GetSwapchainImageCount()` so Frame 1 never mutates a descriptor set while Frame 0 is actively reading it on the GPU.',
            '**Safe Hot-Reload (`RetirePipelines` + `DestroyShaderSlot`)**: Hot-reloading shaders retires old PSOs to `DeletionQueue` (never immediate `delete` while in flight!), and `PassInfo::DestroyShaders()` deduplicates a `Shader*` that sits in more than one slot so nothing is double-freed!'
          ],
          refs: [
            { file: 'Phasma/Core/Code/API/Vulkan/VulkanDescriptorImpl.cpp', symbol: 'ToVkDescriptorType', line: 12 },
            { file: 'Phasma/Core/Code/API/Pipeline.cpp', symbol: 'DestroyShaderSlot', line: 31 },
            { file: 'Phasma/Core/Code/API/Command.h', symbol: 'CommandBuffer::RetirePipelines', line: 194 }
          ]
        }
      ]
    }
  ]
};
