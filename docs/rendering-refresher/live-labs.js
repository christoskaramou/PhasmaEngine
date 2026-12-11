// Live Runnable PhasmaEngine Labs Registry (4 Scene Pairs + 6 Opt-In C++ RHI Fault Labs)
window.PE_REPO_ROOT = (function () {
  try {
    const override = typeof localStorage !== 'undefined' && localStorage.getItem('pe_repo_root_override');
    if (override) return override.replace(/\\/g, '/').replace(/\/+$/, '');
  } catch { /* ignore */ }
  try {
    if (typeof window !== 'undefined' && window.location && window.location.protocol === 'file:') {
      let decoded = decodeURIComponent(window.location.pathname || '');
      // Strip leading slash on Windows drive paths like /C:/Users/...
      if (/^\/[A-Za-z]:\//.test(decoded)) decoded = decoded.slice(1);
      const marker = '/docs/rendering-refresher/';
      const idx = decoded.lastIndexOf(marker);
      if (idx > 0) return decoded.slice(0, idx);
    }
  } catch { /* ignore */ }
  return 'C:/Users/Christos/repos/PhasmaEngine';
})();

window.PE_VSCODE_URL = function (relPath, line) {
  const clean = String(relPath).replace(/\\/g, '/').replace(/^\/+/, '');
  const root = String(window.PE_REPO_ROOT).replace(/\\/g, '/').replace(/\/+$/, '');
  return `vscode://file/${root}/${clean}${line ? ':' + line : ''}`;
};

window.PE_LIVE_LABS = {
  scenes: [
    {
      id: 'scene-rendergraph-order',
      title: 'Scene Lab 1: Saved Pass Order Check (OK vs Depth / GBuffer Before Culling)',
      category: 'PE Scene + RenderGraph::Compile',
      what: 'The same scene twice. The fault scene saves render_pass_orders { Depth: 40, GBufferOpaque: 30 }, which puts both passes ahead of Culling (order 50), the pass that writes the culling counters buffer GBufferOpaque reads. On load, SceneRendererCore asks RenderGraph::NewProblems whether the saved order adds problems the default order does not have; if it does, the saved order is dropped and the default order is used.',
      okFile: 'docs/rendering-refresher/pe-labs/Assets/Scenes/01_rendergraph_ok.pescene',
      faultFile: 'docs/rendering-refresher/pe-labs/Assets/Scenes/01_rendergraph_fault.pescene',
      okCmd: 'python docs/rendering-refresher/pe-labs/run_scene_lab.py 01_rendergraph_ok --api vulkan',
      faultCmd: 'python docs/rendering-refresher/pe-labs/run_scene_lab.py 01_rendergraph_fault --api vulkan',
      observe: 'The picture is the same in both scenes, because the engine falls back to the default order. The difference is one line in PhasmaEngine.log, in the fault scene only: [WARN] [Pipeline] Saved pass order is not valid (GBufferOpaque reads buffer \'culling_counters_1\' before any pass writes it); rendering with the default order. Only the first new problem is printed. Verified live 2026-12-10 on Vulkan.',
      refs: [
        { file: 'Phasma/Runtime/Code/Render/SceneRendererCore.cpp', symbol: 'Saved pass order fallback (PE_WARN)', line: 803 },
        { file: 'Phasma/Core/Code/API/RenderGraph.cpp', symbol: 'RenderGraph::NewProblems', line: 521 },
        { file: 'Phasma/Runtime/Code/Render/SceneRenderGraph.cpp', symbol: 'kSceneRenderGraphPasses', line: 67 }
      ]
    },
    {
      id: 'scene-shadow-bias',
      title: 'Scene Lab 2: Reversed-Z Shadow Slope Bias (OK vs Acne Fault, Vulkan)',
      category: 'PE Scene + Reversed-Z Depth Bias',
      what: 'Two scenes that differ in one number: the slope term of depth_bias, which ShadowPass copies into depthBiasSlopeFactor. OK uses PE\'s default [0.0, 0.0, -6.2]; the fault scene uses [0.0, 0.0, 2.0]. PE renders depth reversed (near = 1, far = 0), so the bias that pushes shadow depth away from the light is negative. A positive slope bias pulls the stored depth toward the light and surfaces start shadowing themselves.',
      okFile: 'docs/rendering-refresher/pe-labs/Assets/Scenes/02_shadow_bias_ok.pescene',
      faultFile: 'docs/rendering-refresher/pe-labs/Assets/Scenes/02_shadow_bias_fault.pescene',
      okCmd: 'python docs/rendering-refresher/pe-labs/run_scene_lab.py 02_shadow_bias_ok --api vulkan',
      faultCmd: 'python docs/rendering-refresher/pe-labs/run_scene_lab.py 02_shadow_bias_fault --api vulkan',
      observe: 'Vulkan, verified live 2026-12-10: the OK scene has clean lit surfaces; the fault scene shows dark acne streaks across the lit side of the sphere and the torus. Cast shadows on the ground look the same in both. DX12 note: on the same build this scene drew no cascade shadows at all on DX12 (the Shadow pass ran, the lighting showed only ambient occlusion), so there is nothing to compare there. Run this lab on Vulkan.',
      refs: [
        { file: 'Phasma/Runtime/Code/RenderPasses/ShadowPass.cpp', symbol: 'depthBiasSlopeFactor = depth_bias[2]', line: 343 },
        { file: 'Phasma/Runtime/RuntimeAssets/Scripts/Pipeline/default_pipeline.lua', symbol: 'depth_bias_slope', line: 40 }
      ]
    },
    {
      id: 'scene-pipeline-overlay',
      title: 'Scene Lab 3: Custom Pipeline Script & Fullscreen Pass Ordering',
      category: 'Lua Pipeline Script + HLSL Fullscreen Pass',
      what: 'A Lua pipeline script extends pipeline.base() and adds a native fullscreen pass (LabDepthNormalViz.hlsl) with render_graph.add_fullscreen_pass. The pass samples the depth target (binding 0) and the G-buffer normal target (binding 1) and alpha-blends a diagnostic over the viewport. The OK script places it at order 1240, after the G-buffer and lighting and before TAA (1300). The fault script places it at order 205, before GBufferOpaque (300), and adds a declared render_graph.add_pass{ order = 205, reads = {"normal"}, writes = {"viewport"} } so the graph can see the dependency: add_fullscreen_pass itself declares no reads or writes.',
      okFile: 'docs/rendering-refresher/pe-labs/Assets/Scripts/Pipeline/lab_overlay_ok.lua',
      faultFile: 'docs/rendering-refresher/pe-labs/Assets/Scripts/Pipeline/lab_overlay_fault.lua',
      okCmd: 'python docs/rendering-refresher/pe-labs/run_scene_lab.py 03_pipeline_overlay_ok --api vulkan',
      faultCmd: 'python docs/rendering-refresher/pe-labs/run_scene_lab.py 03_pipeline_overlay_fault --api vulkan',
      observe: 'OK (verified live 2026-12-10 on Vulkan and DX12): left half shows reversed-Z depth, right half shows the normal target as stored (world normal * 0.5 + 0.5), aligned with the scene on both backends. Fault (Vulkan): the overlay is gone, because LightOpaque writes the viewport after order 205, and PhasmaEngine.log shows three warnings: [RenderGraph] LabNormalReadHazard_DECL reads image \'normal\' before any pass writes it; [RenderGraph] LabNormalReadHazard_DECL loads image \'viewport\' before LightOpaque writes it; [RenderGraph] LabDepthNormalViz_FAULT shares a column with LabNormalReadHazard_DECL; script passes run alone.',
      refs: [
        { file: 'Phasma/Runtime/Code/Render/FullscreenPasses.cpp', symbol: 'AddFullscreenPass', line: 99 },
        { file: 'Phasma/Core/Code/API/RenderGraph.cpp', symbol: 'RenderGraph::Compile', line: 132 },
        { file: 'Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferPS.hlsl', symbol: 'output.normal = normalWS * 0.5 + 0.5', line: 118 },
        { file: 'docs/rendering-refresher/pe-labs/Assets/Shaders/Labs/LabDepthNormalViz.hlsl', symbol: 'mainPS', line: 34 }
      ]
    },
    {
      id: 'scene-srgb-lod',
      title: 'Scene Lab 4: LOD Bias (Real) + Missing sRGB Decode (Simulated)',
      category: 'Shader Gamma Math + Culling / LOD',
      what: 'Two separate things. (1) Real engine behaviour: the fault scene sets lod_bias to 8.0 (OK: 1.0). CullingCS multiplies the camera distance by lodBias before comparing it with the LOD switch distances, so every mesh picks a coarser LOD. (2) A simulation: the fullscreen pass LabSrgbLinearCompare.hlsl does not sample any scene texture. It shades a constant albedo with the real G-buffer normal and, on the right half in fault mode, applies pow(x, 1/2.2) to that albedo to imitate what a colour texture looks like when its sRGB bytes are used without decoding.',
      okFile: 'docs/rendering-refresher/pe-labs/Assets/Scenes/04_srgb_lod_ok.pescene',
      faultFile: 'docs/rendering-refresher/pe-labs/Assets/Scenes/04_srgb_lod_fault.pescene',
      okCmd: 'python docs/rendering-refresher/pe-labs/run_scene_lab.py 04_srgb_lod_ok --api vulkan',
      faultCmd: 'python docs/rendering-refresher/pe-labs/run_scene_lab.py 04_srgb_lod_fault --api vulkan',
      observe: 'Verified live 2026-12-10 on Vulkan. LOD: the sphere and torus are smooth in the OK scene and visibly faceted in the fault scene. Colour: in the fault scene the overlay on the right of the divider is lighter and flatter than on the left; in the OK scene both halves match. The colour half is an illustration only; PE\'s real decode path is Image::GetSrgbSRV.',
      refs: [
        { file: 'Phasma/Runtime/RuntimeAssets/Shaders/Compute/CullingCS.hlsl', symbol: 'lodDist = distance * lodBias * lodMeshBias', line: 187 },
        { file: 'Phasma/Core/Code/API/Image.h', symbol: 'Image::GetSrgbSRV', line: 104 },
        { file: 'docs/rendering-refresher/pe-labs/Assets/Shaders/Labs/LabSrgbLinearCompare.hlsl', symbol: 'mainPS', line: 33 }
      ]
    }
  ],
  cppLabs: [
    {
      id: 'cpp-rendergraph-hazard',
      title: 'C++ Lab 1: Live RenderGraph::Compile Hazard & Column Collision Detector',
      labArg: 'rendergraph-hazard',
      what: 'Constructs a real pe::RenderGraph with real GPU Images and Buffers on Vulkan or DX12, then compiles a valid graph (ok) vs a graph with read-before-write + same-column writer collision (fault) and prints every RenderGraph::Problem.',
      okCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api vulkan --lab rendergraph-hazard --mode ok',
      faultCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api vulkan --lab rendergraph-hazard --mode fault',
      observe: 'OK reports 0 RenderGraph problems. FAULT logs real [RenderGraph] warnings for both read-before-writer and same-column shared-resource write conflicts.',
      refs: [
        { file: 'docs/rendering-refresher/rhi-fault-lab/RhiFaultLab.cpp', symbol: 'RunRenderGraphHazardLab', line: 55 },
        { file: 'Phasma/Core/Code/API/RenderGraph.cpp', symbol: 'RenderGraph::Compile', line: 132 }
      ]
    },
    {
      id: 'cpp-barrier-uav',
      title: 'C++ Lab 2: Compute / Transfer Buffer Barrier & State Tracking',
      labArg: 'barrier-uav',
      what: 'Runs FillBuffer then CopyBuffer into a readback buffer on a GPU_ONLY buffer. OK mode records the TRANSFER_WRITE -> TRANSFER_READ BufferBarrier between them; fault mode leaves it out. On Vulkan that is a read-after-write hazard, because PE\'s Vulkan CopyBuffer only flushes barriers that were queued. On DX12 nothing breaks: PE\'s DX12 CopyBuffer transitions the source to COPY_SOURCE itself.',
      okCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api vulkan --lab barrier-uav --mode ok',
      faultCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api vulkan --lab barrier-uav --mode fault',
      observe: 'PE_VULKAN_VALIDATION=1 turns on core validation only, which does not report this. Also set VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true before running the Vulkan fault command. Verified live 2026-12-10 (RTX 4080 SUPER, Vulkan SDK 1.4.350): fault mode then logs SYNC-HAZARD-READ-AFTER-WRITE: vkCmdCopyBuffer2 reads VkBuffer [LabGpuData], which was previously written by vkCmdFillBuffer, and the lab prints [FAULT / Vulkan VERIFIED]; OK mode logs no validation error. Without sync validation the fault run ends UNVERIFIED (exit code 3), because the readback usually still comes back correct.',
      refs: [
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp', symbol: 'Buffer_Barrier_Vulkan', line: 187 },
        { file: 'Phasma/Core/Code/API/DX12/Dx12CommandBufferImpl.cpp', symbol: 'PushBufferTransition', line: 211 }
      ]
    },
    {
      id: 'cpp-staging-bucketing',
      title: 'C++ Lab 3: StagingManager Power-of-Two Bucketing & After-Wait Reuse',
      labArg: 'staging-bucketing',
      what: 'Streams irregular buffer upload sizes (8.7 KB, 11.9 KB, 15.1 KB) like PE’s voxel streamer. In ok mode, StagingManager buckets to 16 KB, reuses zero-create buffers after cmd->Wait() runs m_afterWaitCallbacks; in fault mode, shows allocation explosion when commands are not waited/returned before streaming bursts.',
      okCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api dx12 --lab staging-bucketing --mode ok',
      faultCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api dx12 --lab staging-bucketing --mode fault',
      observe: 'Compare total StagingManager::GetAllocations().size() between ok (converges immediately via 2^n bucketing) and fault (keeps allocating fresh upload buffers).',
      refs: [
        { file: 'Phasma/Core/Code/API/StagingManager.cpp', symbol: 'StagingManager::Allocate', line: 22 },
        { file: 'Phasma/Core/Code/API/StagingManager.cpp', symbol: 'StagingManager::RemoveUnused', line: 69 }
      ]
    },
    {
      id: 'cpp-memory-rebar',
      title: 'C++ Lab 4: ReBAR (GPU_UPLOAD) vs UPLOAD Heaps & Alignment Math',
      labArg: 'memory-rebar',
      what: 'Allocates all 4 PeMemoryUsage classes (GPU_ONLY, CPU_TO_GPU_PERSISTENT, CPU_TO_GPU_PERSISTENT_DEVICE ReBAR request, GPU_TO_CPU_PERSISTENT), copies distinct byte patterns from BOTH the ordinary upload buffer (0x11) and the ReBAR-requested buffer (0x3F) through GPU_ONLY into READBACK with explicit barriers, verifies both slices, and inspects AlignUniform / AlignStorage / AlignTextureRowPitch.',
      okCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api dx12 --lab memory-rebar --mode ok',
      faultCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api vulkan --lab memory-rebar --mode fault',
      observe: 'Prints the device limits (minUniformBufferOffsetAlignment, minStorageBufferOffsetAlignment) and verifies both GPU round trips (uploadRoundTrip, rebarRoundTrip). CPU_TO_GPU_PERSISTENT_DEVICE is a request: DX12 falls back to an UPLOAD heap when GPU upload heaps are unsupported. Fault mode prints RHI::Align(50, 48) = 64 (the bitmask Align only works for power-of-two alignments; the exact multiple is 96) and the row pitch a 400-byte texture row needs: 512 on DX12, 400 on Vulkan.',
      refs: [
        { file: 'Phasma/Core/Code/API/DX12/Dx12BufferImpl.cpp', symbol: 'ToD3D12HeapType / InitialStateForHeap', line: 11 },
        { file: 'Phasma/Core/Code/API/Vulkan/VulkanBufferImpl.cpp', symbol: 'ToVmaCreateFlags', line: 57 }
      ]
    },
    {
      id: 'cpp-timeline-deletion',
      title: 'C++ Lab 5: Timeline Semaphore Monotonic Sync & DeletionQueue',
      labArg: 'timeline-deletion',
      what: 'Submits real GPU work to Queue, inspects m_submissionsSemaphore->GetValue(), queues GPU resources onto RHI::AddToDeletionQueue with SetDeferDestroy(true), and flushes only after cmd->Wait() (ok) vs logging why immediate destruction while in-flight is a UAF hazard (fault).',
      okCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api vulkan --lab timeline-deletion --mode ok',
      faultCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api dx12 --lab timeline-deletion --mode fault',
      observe: 'Watch submission counter increment monotonically on both Vulkan timeline semaphores and DX12 ID3D12Fence, and verify deferred destruction fires cleanly on FlushDeletionQueue.',
      refs: [
        { file: 'Phasma/Core/Code/API/Queue.cpp', symbol: 'Queue::Submit', line: 121 },
        { file: 'Phasma/Core/Code/API/RHI.cpp', symbol: 'RHI::AddToDeletionQueue / SetDeferDestroy', line: 2967 }
      ]
    },
    {
      id: 'cpp-descriptor-rebind',
      title: 'C++ Lab 6: Buffer Replacement & Stale Descriptor ID Audit (DX12 DEVICE_HUNG Repro Model)',
      labArg: 'descriptor-rebind',
      what: 'Creates a real RHI Descriptor, binds a 1 KB storage buffer (SetBuffer + Update), destroys and recreates it at 2 KB, and checks Buffer::GetUniqueId(). OK detects the ID change and refreshes the real Descriptor (SetBuffer + Update); FAULT deliberately skips rebinding (without submitting the stale handle to the GPU) to demonstrate the stale binding state that caused DX12 DEVICE_HUNG.',
      okCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api dx12 --lab descriptor-rebind --mode ok',
      faultCmd: 'build-ninja\\Release\\PhasmaRhiRefresherLab.exe --api dx12 --lab descriptor-rebind --mode fault',
      observe: 'Notice how Buffer::GetUniqueId() (NextDescriptorResourceId) catches pointer-reuse ABA bugs even if the allocator reuses the exact same heap address!',
      refs: [
        { file: 'Phasma/Core/Code/API/Buffer.h', symbol: 'Buffer::GetUniqueId', line: 58 },
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Forward+ Light Culling (lights_storage_buffer)', line: 91 }
      ]
    }
  ]
};
