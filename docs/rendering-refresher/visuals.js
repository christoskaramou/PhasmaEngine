// Interactive Visual Labs for PhasmaEngine Rendering & RHI Refresher
// Zero UML: hardware timelines, memory highways, pipeline waterfalls, binding x-rays, and live RenderGraph diagnostics.

window.PE_VISUAL_LABS = (function () {
  const state = {
    activeLab: 'swimlane',
    swimStep: 3,
    swimBugMode: false,
    memKey: 'PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE',
    barrierScenario: 'cull_to_indirect',
    barrierChoice: 'correct',
    xrayGroup: 'push',
    rgSelected: 'GBufferOpaque',
    rgMoveTest: 'none'
  };

  function esc(str) {
    return String(str)
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;');
  }

  // ---------- LAB 1: FRAME-IN-FLIGHT & SEMAPHORE SWIMLANE ----------
  const SWIM_STEPS = [
    {
      title: 'Step 1 — WaitPreviousSceneFrameCommand(cmds)',
      code: 'const uint32_t frame = RHII.GetFrameIndex(); // m_frameCounter % swapchainCount\nWaitSceneFrameCommand(cmds[frame]); // waits on Queue::m_submissionsSemaphore\nRHII.FlushDeletionQueue(frame);\nRHII.GetStagingManager()->RemoveUnused();',
      desc: 'CPU waits on the monotonic timeline semaphore (Vulkan timeline / DX12 ID3D12Fence) for the previous submission that used slot [frame]. Once the GPU finishes that submission, cmds[frame] is returned to its pool (cmd->Return()), the deferred deletors queued in m_deletionQueues[frame] run (RHI::FlushDeletionQueue), and StagingManager::RemoveUnused trims idle staging buffers once the pool is over its 128 MB retain budget.',
      highlight: 'wait'
    },
    {
      title: 'Step 2 — AcquireNextImage(acquireSemaphores[frame])',
      code: 'Semaphore *acquireSemaphore = acquireSemaphores[frame]; // indexed by FRAME-IN-FLIGHT!\nuint32_t imageIndex = swapchain->AquireNextImage(acquireSemaphore);',
      desc: 'Because we have not learned which swapchain imageIndex the presentation engine will hand us yet, the acquire semaphore MUST be indexed by [frame] (frame-in-flight). We know acquireSemaphores[frame] is safe to reuse because Step 1 waited for frame N-k to finish executing on the GPU.',
      highlight: 'acquire'
    },
    {
      title: 'Step 3 — Record Frame & Queue::Submit',
      code: 'frameCmd = recordFrame(imageIndex); // RenderGraph::Execute(cmd) + BlitToSwapchain\n// Vulkan acquire wait masks (DX12 passes PE_STAGE_NONE):\n// Editor (RendererSystem.cpp:94): COLOR_ATTACHMENT_OUTPUT | COMPUTE_SHADER | RAY_TRACING_SHADER_KHR | TRANSFER\n// Player (RuntimeSceneRenderer.cpp:101): PE_STAGE_ALL_COMMANDS\nSemaphore *submitSemaphore = submitSemaphores[imageIndex]; // indexed by IMAGE INDEX!\nqueue->Submit(1, &frameCmd, acquireSemaphore, submitSemaphore);',
      desc: 'Queue::Submit locks m_submitMutex, increments atomic m_submission, waits on acquireSemaphore at the host’s acquireStageFlags before the first GPU stage that touches the swapchain image, executes frameCmd, and signals BOTH submitSemaphore (binary, for Present) and m_submissionsSemaphore at value m_submission (timeline, at BottomOfPipe). Why not wait only at COLOR_ATTACHMENT_OUTPUT? Because BlitToSwapchain writes the swapchain image in TRANSFER (and passes may access it via compute/RT/color)—the acquire wait mask MUST cover the earliest stage that touches the swapchain image, so Editor waits at COLOR_ATTACHMENT_OUTPUT | COMPUTE_SHADER | RAY_TRACING_SHADER_KHR | TRANSFER and Player waits at ALL_COMMANDS on Vulkan (DX12 uses PE_STAGE_NONE).',
      highlight: 'submit'
    },
    {
      title: 'Step 4 — Queue::Present(swapchain, imageIndex, submitSemaphore)',
      code: 'queue->Present(swapchain, imageIndex, submitSemaphore);',
      desc: 'Present waits on submitSemaphores[imageIndex]. Why indexed by imageIndex instead of frame? Because vkQueuePresentKHR has NO CPU fence—the presentation engine only guarantees submitSemaphore is idle again once that exact swapchain imageIndex is re-acquired later! Indexing by [frame] causes a Vulkan validation hazard when swapchain images return out-of-order or with 3 images + 2 frames in flight.',
      highlight: 'present'
    }
  ];

  function renderSwimlaneLab() {
    const step = SWIM_STEPS[state.swimStep];
    const bug = state.swimBugMode;
    const hl = step.highlight;

    const svg = `
      <svg viewBox="0 0 920 300" width="100%" style="min-width:740px;display:block">
        <defs>
          <marker id="arrCyan" viewBox="0 0 10 10" refX="8" refY="5" markerWidth="6" markerHeight="6" orient="auto-start-reverse">
            <path d="M 0 1 L 10 5 L 0 9 z" fill="#38bdf8"/>
          </marker>
          <marker id="arrRed" viewBox="0 0 10 10" refX="8" refY="5" markerWidth="6" markerHeight="6" orient="auto-start-reverse">
            <path d="M 0 1 L 10 5 L 0 9 z" fill="#f87171"/>
          </marker>
          <marker id="arrEm" viewBox="0 0 10 10" refX="8" refY="5" markerWidth="6" markerHeight="6" orient="auto-start-reverse">
            <path d="M 0 1 L 10 5 L 0 9 z" fill="#34d399"/>
          </marker>
          <marker id="arrAmb" viewBox="0 0 10 10" refX="8" refY="5" markerWidth="6" markerHeight="6" orient="auto-start-reverse">
            <path d="M 0 1 L 10 5 L 0 9 z" fill="#fbbf24"/>
          </marker>
        </defs>

        <!-- Swimlane backgrounds -->
        <rect x="8" y="16" width="904" height="76" rx="10" fill="#101829" stroke="#243047"/>
        <rect x="8" y="106" width="904" height="76" rx="10" fill="#101829" stroke="#243047"/>
        <rect x="8" y="196" width="904" height="84" rx="10" fill="#101829" stroke="#243047"/>

        <!-- Lane Labels -->
        <text x="22" y="48" fill="#38bdf8" font-size="12" font-weight="700" font-family="monospace">CPU RENDER THREAD</text>
        <text x="22" y="66" fill="#64748b" font-size="10.5" font-family="monospace">SceneFrameResources.cpp</text>

        <text x="22" y="138" fill="#34d399" font-size="12" font-weight="700" font-family="monospace">GPU MAIN QUEUE</text>
        <text x="22" y="156" fill="#64748b" font-size="10.5" font-family="monospace">++m_submission</text>

        <text x="22" y="228" fill="#a78bfa" font-size="12" font-weight="700" font-family="monospace">SWAPCHAIN / DISPLAY</text>
        <text x="22" y="246" fill="#64748b" font-size="10.5" font-family="monospace">Present Engine (Img 0, 1)</text>

        <!-- CPU Blocks -->
        <g opacity="${hl === 'wait' ? '1' : '0.55'}">
          <rect x="200" y="28" width="158" height="50" rx="8" fill="${hl === 'wait' ? '#164e63' : '#162033'}" stroke="${hl === 'wait' ? '#38bdf8' : '#334155'}" stroke-width="${hl === 'wait' ? 2 : 1}"/>
          <text x="212" y="49" fill="#fff" font-size="11.5" font-weight="700" font-family="monospace">1. Wait(sub=N-k)</text>
          <text x="212" y="66" fill="#94a3b8" font-size="10" font-family="monospace">FlushDeletionQueue[f]</text>
        </g>

        <g opacity="${hl === 'acquire' ? '1' : '0.55'}">
          <rect x="372" y="28" width="160" height="50" rx="8" fill="${hl === 'acquire' ? '#164e63' : '#162033'}" stroke="${hl === 'acquire' ? '#38bdf8' : '#334155'}" stroke-width="${hl === 'acquire' ? 2 : 1}"/>
          <text x="384" y="49" fill="#fff" font-size="11.5" font-weight="700" font-family="monospace">2. AquireNextImage</text>
          <text x="384" y="66" fill="#fbbf24" font-size="10" font-family="monospace">sig acquireSem[frame]</text>
        </g>

        <g opacity="${hl === 'submit' ? '1' : '0.55'}">
          <rect x="546" y="28" width="174" height="50" rx="8" fill="${hl === 'submit' ? '#164e63' : '#162033'}" stroke="${hl === 'submit' ? '#38bdf8' : '#334155'}" stroke-width="${hl === 'submit' ? 2 : 1}"/>
          <text x="558" y="49" fill="#fff" font-size="11.5" font-weight="700" font-family="monospace">3. Record + Submit</text>
          <text x="558" y="66" fill="#34d399" font-size="10" font-family="monospace">m_submission = N</text>
        </g>

        <g opacity="${hl === 'present' ? '1' : '0.55'}">
          <rect x="734" y="28" width="164" height="50" rx="8" fill="${hl === 'present' ? (bug ? '#450a0a' : '#2e1065') : '#162033'}" stroke="${hl === 'present' ? (bug ? '#f87171' : '#a78bfa') : '#334155'}" stroke-width="${hl === 'present' ? 2 : 1}"/>
          <text x="746" y="49" fill="#fff" font-size="11.5" font-weight="700" font-family="monospace">4. Queue::Present</text>
          <text x="746" y="66" fill="${bug ? '#fca5a5' : '#c4b5fd'}" font-size="10" font-family="monospace">${bug ? 'wait submitSem[frame]!' : 'wait submitSem[imgIdx]'}</text>
        </g>

        <!-- GPU Queue Blocks -->
        <rect x="200" y="120" width="142" height="46" rx="8" fill="#132a24" stroke="#34d399" opacity="0.7"/>
        <text x="212" y="140" fill="#a7f3d0" font-size="11" font-weight="700" font-family="monospace">Frame N-k GPU</text>
        <text x="212" y="156" fill="#6ee7b7" font-size="10" font-family="monospace">signals timeline=N-k</text>

        <rect x="572" y="120" width="218" height="46" rx="8" fill="#132a24" stroke="#34d399" stroke-width="${hl === 'submit' ? 2 : 1}"/>
        <text x="584" y="140" fill="#fff" font-size="11.5" font-weight="700" font-family="monospace">Frame N RenderGraph GPU</text>
        <text x="584" y="156" fill="#6ee7b7" font-size="10" font-family="monospace">signals submitSem + timeline=N</text>

        <!-- Display Present Blocks -->
        <rect x="372" y="212" width="155" height="52" rx="8" fill="#1e1b4b" stroke="#818cf8" opacity="0.85"/>
        <text x="384" y="233" fill="#e0e7ff" font-size="11" font-weight="700" font-family="monospace">Hands back imgIdx</text>
        <text x="384" y="250" fill="#a5b4fc" font-size="10" font-family="monospace">signals acquireSem[f]</text>

        <rect x="734" y="212" width="164" height="52" rx="8" fill="${bug ? '#450a0a' : '#1e1b4b'}" stroke="${bug ? '#f87171' : '#a78bfa'}" stroke-width="${bug ? 2 : 1}"/>
        <text x="746" y="233" fill="#fff" font-size="11" font-weight="700" font-family="monospace">${bug ? 'HAZARD: Still In Use!' : 'Scanout imgIdx'}</text>
        <text x="746" y="250" fill="${bug ? '#fca5a5' : '#c4b5fd'}" font-size="10" font-family="monospace">${bug ? 'pSignalSemaphores-00067' : 'safe until imgIdx re-acq'}</text>

        <!-- Arrows -->
        <line x1="274" y1="120" x2="274" y2="82" stroke="#34d399" stroke-width="2" stroke-dasharray="4 3" marker-end="url(#arrEm)"/>
        <line x1="452" y1="212" x2="452" y2="82" stroke="#fbbf24" stroke-width="2" marker-end="url(#arrAmb)"/>
        <line x1="632" y1="78" x2="632" y2="118" stroke="#38bdf8" stroke-width="2" marker-end="url(#arrCyan)"/>
        <line x1="752" y1="166" x2="778" y2="210" stroke="${bug ? '#f87171' : '#34d399'}" stroke-width="2.2" marker-end="url(#${bug ? 'arrRed' : 'arrEm'})"/>
      </svg>
    `;

    return `
      <div class="lab-panel">
        <h2>Lab 1: Frame-in-Flight &amp; Semaphore Swimlane</h2>
        <p class="lab-sub">Step through PhasmaEngine's exact frame lifecycle in <code>SceneFrameResources.cpp</code> and toggle the most common AI-generated Vulkan synchronization bug.</p>
        <div class="lab-controls">
          ${SWIM_STEPS.map((s, idx) => `<button class="btn small ${state.swimStep === idx ? 'primary' : ''}" data-swim-step="${idx}">Step ${idx + 1}</button>`).join('')}
          <button class="btn small ${bug ? 'amber' : ''}" id="toggleSwimBugBtn">${bug ? '⚠ Bug Active: submitSem[frame] (Click to Fix)' : 'Simulate AI Bug: submitSem[frame]'}</button>
        </div>
        <div class="lab-svg-wrap">${svg}</div>
        <div class="lab-callout ${bug ? 'danger' : ''}">
          <strong>${esc(step.title)}</strong>
          <pre class="q-code" style="margin:10px 0">${esc(step.code)}</pre>
          <div>${bug
            ? '<strong>WHY THIS BREAKS (REAL VULKAN VALIDATION ERROR):</strong> With 3 swapchain images and 2 frames-in-flight (or out-of-order acquire), CPU frame slot <code>frame</code> can finish GPU rendering and wrap around while the display compositor is <em>still holding</em> <code>submitSemaphores[frame]</code> from a previous present! Signaling that semaphore again in <code>vkQueueSubmit</code> triggers <code>VUID-vkQueueSubmit-pSignalSemaphores-00067</code>. PhasmaEngine avoids this by indexing <code>acquireSemaphores[frame]</code> and <code>submitSemaphores[imageIndex]</code>.'
            : esc(step.desc)}</div>
        </div>
      </div>
    `;
  }

  // ---------- LAB 2: GPU MEMORY HIGHWAY & REBAR EXPLORER ----------
  const MEM_PROFILES = {
    PE_MEMORY_USAGE_GPU_ONLY: {
      label: 'GPU_ONLY',
      vk: 'VMA_MEMORY_USAGE_AUTO (flags=0) → DEVICE_LOCAL VRAM',
      dx12: 'D3D12_HEAP_TYPE_DEFAULT | Initial state: D3D12_RESOURCE_STATE_COMMON',
      uav: 'Legal (ALLOW_UNORDERED_ACCESS)',
      map: 'Not CPU-mappable. Upload via StagingManager + CopyBufferStaged.',
      path: 'VRAM ↔ GPU L2 (Fastest GPU bandwidth: ~500–1000+ GB/s)',
      peUse: 'GPU-only buffers such as the cluster geometry buffers (ClusterGeometry, ClusterBvhNodes), the Downsampler storage buffers and Dx12FillZeroSrc. Acceleration-structure buffers use GPU_ONLY_DEDICATED instead (still a DEFAULT heap on DX12).'
    },
    PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT: {
      label: 'CPU_TO_GPU_PERSISTENT',
      vk: 'VMA_MEMORY_USAGE_AUTO + HOST_ACCESS_SEQUENTIAL_WRITE | MAPPED (identical VMA flags to ReBAR variant; VMA chooses host-visible or ReBAR heap)',
      dx12: 'D3D12_HEAP_TYPE_UPLOAD (explicit system RAM) | Initial state: D3D12_RESOURCE_STATE_GENERIC_READ',
      uav: 'ILLEGAL on DX12 UPLOAD heap (system memory cannot be UAV!)',
      map: 'Persistently mapped. DX12 passes empty D3D12_RANGE{0,0} to Map() to promise no slow uncached CPU reads.',
      path: 'DX12: CPU → DDR System RAM → PCIe read on GPU access (~16–64 GB/s) | Vulkan: VMA-selected host-visible placement (may use ReBAR if exposed)',
      peUse: 'StagingManager upload buffers (StagingBuffer) and lights_storage_buffer.'
    },
    PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE: {
      label: 'CPU_TO_GPU_PERSISTENT_DEVICE (ReBAR)',
      vk: 'Same VMA flags as CPU_TO_GPU_PERSISTENT (VMA_MEMORY_USAGE_AUTO + HOST_ACCESS_SEQUENTIAL_WRITE | MAPPED); VMA selects DEVICE_LOCAL | HOST_VISIBLE when available, else host-visible RAM',
      dx12: 'D3D12_HEAP_TYPE_GPU_UPLOAD (explicit ReBAR heap; falls back to UPLOAD if unsupported) | Initial state MUST be COMMON (not GENERIC_READ!)',
      uav: 'Legal on DX12 GPU_UPLOAD (it lives in VRAM!)',
      map: 'Persistently mapped write-combined aperture when placed in ReBAR. CPU writes sequentially (never read back from CPU!).',
      path: 'DX12 GPU_UPLOAD (and Vulkan when VMA picks ReBAR): CPU → PCIe Write-Combine → VRAM directly, GPU reads at VRAM speed',
      peUse: 'CPU-written buffers the GPU reads every frame: the per-node matrix table read by the culling / depth / G-buffer passes, and the skinned joint palettes written by Scene::UpdateUniformData. Remember PE wiki finding: ReBAR writes are bound by bytes written over PCIe, NOT matrix math!'
    },
    PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT: {
      label: 'GPU_TO_CPU_PERSISTENT',
      vk: 'HOST_ACCESS_RANDOM | MAPPED + requiredFlags: HOST_COHERENT',
      dx12: 'D3D12_HEAP_TYPE_READBACK | Initial state: D3D12_RESOURCE_STATE_COPY_DEST',
      uav: 'ILLEGAL on DX12 READBACK heap',
      map: 'Persistently mapped cached system RAM for fast CPU reads after GPU copies into it.',
      path: 'GPU → CopyBuffer/CopyTextureRegion → PCIe → Cached System RAM → CPU',
      peUse: 'DX12 GPU-timer (timestamp) readback (Dx12GpuTimerImpl) and the VSM / cluster page-request readbacks (VsmPageRequestsReadback_N, ClusterPageRequestsReadback_N).'
    }
  };

  function renderMemoryLab() {
    const p = MEM_PROFILES[state.memKey];
    return `
      <div class="lab-panel">
        <h2>Lab 2: GPU Memory Highway &amp; ReBAR Explorer</h2>
        <p class="lab-sub">Pick a <code>PeMemoryUsage</code> tier to inspect its exact hardware path, Vulkan VMA flags (<code>VulkanBufferImpl.cpp</code>), and DX12 heap rules (<code>Dx12BufferImpl.cpp</code>).</p>
        <div class="q-image-box" data-zoom-src="assets/memory-lanes.png" data-zoom-cap="CPU RAM, PCIe Interconnect, ReBAR / GPU_UPLOAD Aperture, and GPU VRAM / L2 Cache">
          <img src="assets/memory-lanes.png" alt="Graphics memory architecture cutaway" />
          <div class="q-image-caption">Click to zoom hardware cutaway — compare UPLOAD (DDR via PCIe), ReBAR / GPU_UPLOAD (direct CPU-write into VRAM), and DEFAULT (VRAM-only).</div>
        </div>
        <div class="lab-controls">
          ${Object.keys(MEM_PROFILES).map(k => `<button class="btn small ${state.memKey === k ? 'primary' : ''}" data-mem-key="${k}">${MEM_PROFILES[k].label}</button>`).join('')}
        </div>
        <div class="lab-callout">
          <div style="display:grid;grid-template-columns:repeat(auto-fit,minmax(260px,1fr));gap:12px;">
            <div><strong style="color:#38bdf8">Vulkan (VMA)</strong><br/><code>${esc(p.vk)}</code></div>
            <div><strong style="color:#a78bfa">DX12 (D3D12MA)</strong><br/><code>${esc(p.dx12)}</code></div>
            <div><strong style="color:#34d399">Hardware Data Path</strong><br/>${esc(p.path)}</div>
            <div><strong style="color:#fbbf24">UAV / Mapping Rules</strong><br/>${esc(p.uav)}<br/><span style="color:#94a3b8">${esc(p.map)}</span></div>
          </div>
          <div style="margin-top:12px;padding-top:10px;border-top:1px solid #243047">
            <strong>Where PhasmaEngine uses this:</strong> ${esc(p.peUse)}
          </div>
        </div>
      </div>
    `;
  }

  // ---------- LAB 3: GPU PIPELINE WATERFALL & BARRIER SANDBOX ----------
  const BARRIER_SCENARIOS = {
    cull_to_indirect: {
      name: 'CullingCS (Compute Write) → DrawIndexedIndirectCount (Indirect + Vertex Read)',
      producerStage: 'COMPUTE',
      consumerStages: ['DRAW_INDIRECT', 'VERTEX_INPUT'],
      choices: [
        {
          id: 'correct',
          label: 'VK: COMPUTE/SHADER_WRITE → DRAW_INDIRECT/INDIRECT_COMMAND_READ (+ VERTEX_INPUT for PE_DRAW_ID) | DX12: UAV → INDIRECT_ARGUMENT',
          ok: true,
          msg: 'CORRECT! Indirect draw arguments are read by the Command Processor at DRAW_INDIRECT (not VERTEX_SHADER!), and PE’s per-draw instance-ID buffer (draw_instance_ids_N, read through the PE_DRAW_ID vertex input) is read at VERTEX_INPUT. In DX12, transitioning from UNORDERED_ACCESS to INDIRECT_ARGUMENT (or VERTEX_AND_CONSTANT_BUFFER) flushes L2/caches and orders the command processor.'
        },
        {
          id: 'wrong_stage',
          label: 'VK: COMPUTE/SHADER_WRITE → VERTEX_SHADER/SHADER_READ | DX12: UAV → ALL_SHADER_RESOURCE',
          ok: false,
          msg: 'HAZARD (RAW Race)! DrawIndexedIndirect reads the command buffer in the DRAW_INDIRECT stage BEFORE VERTEX_SHADER even starts. Blocking only VERTEX_SHADER lets the GPU command processor fetch stale/zero draw counts from the previous frame!'
        },
        {
          id: 'no_barrier',
          label: 'No barrier needed — same queue executes commands in FIFO order',
          ok: false,
          msg: 'CLASSIC AI MYTH! Under the Vulkan Synchronization Specification, queue submission order alone defines NEITHER an execution order NOR a memory dependency. Modern GPUs overlap compute waves and graphics command fetches freely, and L1/L2 caches do not auto-invalidate between writes and indirect reads without an explicit execution + memory barrier.'
        }
      ]
    },
    shadow_to_light: {
      name: 'ShadowPass (Depth Write) → LightOpaquePass (Fragment Sample)',
      producerStage: 'LATE_Z',
      consumerStages: ['FRAGMENT'],
      choices: [
        {
          id: 'correct',
          label: 'VK: EARLY|LATE_FRAGMENT_TESTS / DEPTH_STENCIL_ATTACHMENT_WRITE → FRAGMENT_SHADER / SHADER_SAMPLED_READ (layout → SHADER_READ_ONLY_OPTIMAL) | DX12: DEPTH_WRITE → PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE',
          ok: true,
          msg: 'CORRECT! Depth writes can complete in LATE_FRAGMENT_TESTS (especially with alpha-cut discard). Transitioning layout to SHADER_READ_ONLY_OPTIMAL also decompresses hardware Hi-Z/depth metadata if the GPU requires it before texture sampling.'
        },
        {
          id: 'wrong_layout',
          label: 'VK: Execution barrier only (no access mask / layout stays DEPTH_STENCIL_ATTACHMENT_OPTIMAL)',
          ok: false,
          msg: 'HAZARD! Without an access mask (DEPTH_STENCIL_ATTACHMENT_WRITE → SHADER_SAMPLED_READ) caches are NOT flushed/invalidated, and sampling a depth target still in attachment-optimal layout violates Vulkan spec and can read compressed garbage on AMD/NVIDIA/tile GPUs!'
        },
        {
          id: 'wrong_src',
          label: 'VK: COLOR_ATTACHMENT_OUTPUT → FRAGMENT_SHADER',
          ok: false,
          msg: 'WRONG PRODUCER STAGE! ShadowPass writes a depth-only attachment — depth writes happen in EARLY_FRAGMENT_TESTS / LATE_FRAGMENT_TESTS, never COLOR_ATTACHMENT_OUTPUT. Waiting on COLOR_ATTACHMENT_OUTPUT does not wait for depth writes!'
        }
      ]
    },
    uav_to_uav: {
      name: 'DepthPyramidPass Mip N (Compute Write) → Mip N+1 (Compute Read+Write)',
      producerStage: 'COMPUTE',
      consumerStages: ['COMPUTE'],
      choices: [
        {
          id: 'correct',
          label: 'VK: COMPUTE_SHADER/SHADER_WRITE → COMPUTE_SHADER/SHADER_READ memory barrier (layout stays GENERAL) | DX12: D3D12_RESOURCE_BARRIER_TYPE_UAV',
          ok: true,
          msg: 'CORRECT! Even though the resource stays in GENERAL (Vulkan) / UNORDERED_ACCESS (DX12) with NO layout change, two back-to-back compute dispatches writing and reading the same UAV require a UAV barrier (DX12) or Compute→Compute memory barrier (Vulkan) so mip N finishes writing and flushes caches before mip N+1 reads it.'
        },
        {
          id: 'skip_same_state',
          label: 'Skip barrier because stateBefore == stateAfter (both are UAV / GENERAL)',
          ok: false,
          msg: 'CLASSIC BUG! Deduplicating read→read same-state transitions is legal (PE does this in VulkanBufferImpl / Dx12CommandBufferImpl), but WRITE→READ or WRITE→WRITE in UAV/GENERAL state MUST emit a UAV / memory barrier! Look at CoalescePendingTransition in Dx12CommandBufferImpl.cpp — it explicitly stops coalescing across UAV barriers. DepthPyramidPass records a compute SHADER_WRITE → SHADER_READ memory barrier between mips, which DX12 turns into a global UAV barrier.'
        }
      ]
    }
  };

  function renderBarrierLab() {
    const sc = BARRIER_SCENARIOS[state.barrierScenario];
    const picked = sc.choices.find(c => c.id === state.barrierChoice) || sc.choices[0];
    const stages = ['DRAW_INDIRECT', 'VERTEX_INPUT', 'VERTEX', 'EARLY_Z', 'FRAGMENT', 'LATE_Z', 'COLOR_OUT', 'COMPUTE'];

    const svg = `
      <svg viewBox="0 0 900 130" width="100%" style="min-width:700px;display:block">
        ${stages.map((st, idx) => {
          const x = 14 + idx * 110;
          const isProd = sc.producerStage === st;
          const isCons = sc.consumerStages.includes(st);
          const fill = isProd ? '#134e4a' : (isCons ? (picked.ok ? '#1e3a8a' : '#7f1d1d') : '#111827');
          const stroke = isProd ? '#34d399' : (isCons ? (picked.ok ? '#38bdf8' : '#f87171') : '#243047');
          return `
            <rect x="${x}" y="24" width="98" height="58" rx="8" fill="${fill}" stroke="${stroke}" stroke-width="${isProd || isCons ? 2 : 1}"/>
            <text x="${x + 49}" y="50" text-anchor="middle" fill="#fff" font-size="10.5" font-weight="700" font-family="monospace">${st}</text>
            <text x="${x + 49}" y="68" text-anchor="middle" fill="${isProd ? '#6ee7b7' : (isCons ? '#fde68a' : '#64748b')}" font-size="9.5" font-family="monospace">${isProd ? 'PRODUCER' : (isCons ? 'CONSUMER' : 'idle')}</text>
            ${idx < stages.length - 1 ? `<line x1="${x + 98}" y1="53" x2="${x + 110}" y2="53" stroke="#334155" stroke-width="2"/>` : ''}
          `;
        }).join('')}
        <text x="14" y="112" fill="${picked.ok ? '#34d399' : '#f87171'}" font-size="12" font-weight="700" font-family="monospace">
          ${picked.ok ? '✓ EXECUTION + MEMORY VISIBILITY CLOSED (No GPU race)' : '✕ HAZARD OPEN: Consumer stage can overlap or read stale cache!'}
        </text>
      </svg>
    `;

    return `
      <div class="lab-panel">
        <h2>Lab 3: GPU Pipeline Stage &amp; Barrier Hazard Sandbox</h2>
        <p class="lab-sub">Pick a real PhasmaEngine producer → consumer handoff, then test barrier choices against the GPU hardware pipeline stages.</p>
        <div class="lab-controls">
          ${Object.entries(BARRIER_SCENARIOS).map(([k, v]) => `<button class="btn small ${state.barrierScenario === k ? 'primary' : ''}" data-b-scen="${k}">${esc(v.name.split('→')[0].trim())} → ...</button>`).join('')}
        </div>
        <div style="font-weight:700;color:#fff;margin-bottom:10px">${esc(sc.name)}</div>
        <div class="lab-svg-wrap">${svg}</div>
        <div class="options-list" style="margin-bottom:14px">
          ${sc.choices.map(c => `
            <button class="option-btn ${state.barrierChoice === c.id ? (c.ok ? 'correct' : 'wrong') : ''}" data-b-choice="${c.id}">
              <span class="option-key">${c.ok ? '★' : '?'}</span>
              <span class="option-text">${esc(c.label)}</span>
            </button>
          `).join('')}
        </div>
        <div class="lab-callout ${picked.ok ? 'ok' : 'danger'}">${esc(picked.msg)}</div>
      </div>
    `;
  }

  // ---------- LAB 4: CROSS-API BINDING & ROOT SIGNATURE X-RAY ----------
  const XRAY_DETAILS = {
    push: 'Push Constants / Root Constants (128 bytes max in PushConstantsBlock<128>): Vulkan uses vkCmdPushConstants (or VK_EXT_descriptor_heap push data at bytes 0..127); DX12 uses Root Parameter 0 = 32×32-bit constants at (b0, space0), which is why Dx12CbvBaseRegister(0) shifts regular CBVs in space 0 to start at b1!; WebGPU has NO native push constants, so WebGpuRhiImpl emulates them with a dynamic uniform ring buffer uploaded in UploadPush().',
    sets: 'Per-Space Resource Tables (Spaces 0..3): Vulkan allocates VkDescriptorSets (or heap offsets in VulkanDescriptorHeap pushed at VulkanHeapSetPushOffset = 128); DX12 binds one shared Dx12RootSignature where each space (0..3) has a CBV/SRV/UAV table (CBVs @ offset 0 — 512, or 511 from b1 in space 0 — 512 SRV @ 512, 512 UAV @ 1024) + a 512-entry Sampler table, all marked DESCRIPTORS_VOLATILE; WebGPU maps each set to a WGPUBindGroup (max 4 bind groups guaranteed!).',
    bindless: 'Bindless Scene Texture Table (pe_textures): Vulkan uses an unbounded sampled-image array with DESCRIPTOR_UPDATE_AFTER_BIND (or 3/4 of VulkanDescriptorHeap via VulkanHeapTextureBudget()); DX12 uses Root Parameter 9 (DX12_TEXTURE_TABLE_ROOT_INDEX) = unbounded SRV range in space 100 plus SM 6.6 DIRECTLY_INDEXED heap flags; WebGPU has NO unbounded bindless arrays and guarantees only 16 sampled textures per stage (ParticleManager::LoadTexture caps web at 15 + 1 scene depth!).'
  };

  function renderXrayLab() {
    const g = state.xrayGroup;
    return `
      <div class="lab-panel">
        <h2>Lab 4: Cross-API Shader Binding &amp; Root Signature X-Ray</h2>
        <p class="lab-sub">Click any binding tier below to compare how PhasmaEngine maps the exact same HLSL shader across Vulkan, DX12 (<code>Dx12RootSignature.cpp</code>), and WebGPU.</p>
        <div class="lab-controls">
          <button class="btn small ${g === 'push' ? 'primary' : ''}" data-xray="push">1. Push / Root Constants (128 B)</button>
          <button class="btn small ${g === 'sets' ? 'primary' : ''}" data-xray="sets">2. Spaces 0..3 (CBV / SRV / UAV / Sampler)</button>
          <button class="btn small ${g === 'bindless' ? 'primary' : ''}" data-xray="bindless">3. Bindless Texture Table (space 100)</button>
        </div>
        <div class="xray-grid">
          <div class="xray-col">
            <h4 style="color:#38bdf8">Vulkan (Sets + VK_EXT_descriptor_heap)</h4>
            <div class="xray-slot ${g === 'push' ? 'active' : ''}" data-xray="push">Push Constants: 128 B (0..127)<br/>vkCmdPushConstants / PushVulkanHeapData</div>
            <div class="xray-slot ${g === 'sets' ? 'active' : ''}" data-xray="sets">Descriptor Sets 0..3 (per-frame m_descriptorsPF)<br/>Heap mode: set data (tableAddress) pushed from offset 128</div>
            <div class="xray-slot ${g === 'bindless' ? 'active' : ''}" data-xray="bindless">Unbounded Texture2D[] + UPDATE_AFTER_BIND<br/>RHI::GetTextureTable(frame) shared across passes</div>
          </div>
          <div class="xray-col">
            <h4 style="color:#a78bfa">DX12 (Shared Dx12RootSignature v1.1)</h4>
            <div class="xray-slot ${g === 'push' ? 'active' : ''}" data-xray="push">Root Param 0: 32×32-bit Root Constants<br/>register(b0, space0) → CBVs in space0 start at b1!</div>
            <div class="xray-slot ${g === 'sets' ? 'active' : ''}" data-xray="sets">Root Params 1..8: 4 Spaces × (ResTable + SampTable)<br/>CBV[0..511] | SRV[512..1023] | UAV[1024..1535]</div>
            <div class="xray-slot ${g === 'bindless' ? 'active' : ''}" data-xray="bindless">Root Param 9: Unbounded SRV (UINT_MAX) space100<br/>+ CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED</div>
          </div>
          <div class="xray-col">
            <h4 style="color:#34d399">WebGPU (WgslBridge + BindGroups)</h4>
            <div class="xray-slot ${g === 'push' ? 'active' : ''} warn" data-xray="push">Emulated Push Constants!<br/>Dynamic Uniform Buffer uploaded in UploadPush()</div>
            <div class="xray-slot ${g === 'sets' ? 'active' : ''}" data-xray="sets">WGPUBindGroup 0..3 (SpvToWgsl reflected)<br/>Strict layout match with WebGpuBindingFacts</div>
            <div class="xray-slot ${g === 'bindless' ? 'active' : ''} warn" data-xray="bindless">NO Unbounded Bindless Arrays!<br/>Guaranteed cap: 16 sampled textures / stage</div>
          </div>
        </div>
        <div class="lab-callout" style="margin-top:14px">${esc(XRAY_DETAILS[g])}</div>
      </div>
    `;
  }

  // ---------- LAB 5: PE SCENERENDERGRAPH PASS STRIP ----------
  const RG_PASSES = [
    { id: 'Culling', ord: 50, writes: ['culling_counters_N'], reads: [], note: 'GPU frustum culling compute pass (CullingCS) that fills the frustum draw lists and picks each mesh LOD from distance * lod_bias; declares their counters buffer with WriteBuffer. With voxel occlusion it also reads last frame’s voxel Hi-Z as cross-frame history.' },
    { id: 'OpenPBRSkinning', ord: 90, writes: ['OpenPBR_skinning_N'], reads: [], note: 'Compute skinning for OpenPBR meshes; declares its per-frame output buffer with WriteBuffer.' },
    { id: 'Shadow', ord: 100, writes: ['ShadowMap_0..3'], reads: ['OpenPBR_skinning_N'], note: 'Shadow depth maps (ShadowMap_<index>, declared with OutputDepth), plus optional tint colour targets.' },
    { id: 'CullPhase1', ord: 180, writes: ['occ_countersA_N'], reads: [], note: 'Occlusion phase 1 (only with occlusion_culling on): frustum cull of the objects that were visible last frame, producing draw set A.' },
    { id: 'Depth', ord: 200, writes: ['depthStencil'], reads: ['culling_counters_N', 'OpenPBR_skinning_N'], note: 'Depth prepass: clears depthStencil; DepthPS discards Cutaway capsule pixels. Under occlusion culling it reads set A (occ_countersA_N) instead of culling_counters_N.' },
    { id: 'DepthPyramid', ord: 250, writes: ['depthPyramid'], reads: ['depthStencil'], note: 'Builds this frame’s Hi-Z mip pyramid from depthStencil in compute (ReadCompute on depth, WriteCompute on the pyramid).' },
    { id: 'CullPhase2', ord: 260, writes: ['occ_countersB_N'], reads: ['depthPyramid'], note: 'Occlusion phase 2 (pass id OcclusionCulling): tests frustum-visible objects against this frame’s pyramid and emits the newly visible ones as draw set B.' },
    { id: 'DepthLate', ord: 270, writes: ['depthStencil'], reads: ['depthStencil', 'occ_countersB_N', 'OpenPBR_skinning_N'], note: 'Draws set B into depthStencil with attachment LOAD, so set A’s depth is kept; the LOAD orders it after Depth.' },
    { id: 'GBufferOpaque', ord: 300, writes: ['normal', 'albedo', 'srm', 'velocity', 'emissive', 'transparency', 'depthStencil'], reads: ['depthStencil', 'culling_counters_N', 'OpenPBR_skinning_N', 'occ_countersA_N', 'occ_countersB_N'], note: 'Opaque G-buffer: loads depthStencil (attachment LOAD) and draws the frustum set, or sets A and B under occlusion culling. Depth compare is equal with depth writes off (surface variant of PassInfo/standard_pbr.pass).' },
    { id: 'SSAO', ord: 400, writes: ['ssao'], reads: ['normal', 'depthStencil'], note: 'Column 400 with GTAO — RenderGraph issues their input barriers as one batch. Runs only when ssao is on and gtao is off.' },
    { id: 'GTAO', ord: 400, writes: ['gtao'], reads: ['normal', 'depthStencil'], note: 'Column 400 with SSAO; runs when the post-process profile enables gtao (the two never run together).' },
    { id: 'ForwardPlusLightCulling', ord: 450, writes: ['forward_plus_tile_light_data_N'], reads: [], note: 'Column 450 with VirtualShadowMap. Bins lights into 16×16-pixel screen tiles (TileSize = 16) and declares the tile buffer with WriteBuffer.' },
    { id: 'VirtualShadowMap', ord: 450, writes: ['VSM physical atlas', 'VSM page-table buffer'], reads: ['depthStencil', 'OpenPBR_skinning_N'], note: 'Column 450 with ForwardPlusLightCulling. Renders into its physical depth atlas (OutputDepth) and writes its page-table buffer.' },
    { id: 'GlobalIllumination', ord: 460, writes: ['GI probe images', 'GI history images'], reads: ['GI history images'], note: 'Probe GI: ray-traces and updates its radiance / irradiance / distance images, reading its own history images (last frame’s copies).' },
    { id: 'LightOpaque', ord: 500, writes: ['viewport'], reads: ['depthStencil', 'normal', 'albedo', 'srm', 'emissive', 'transparency', 'ssao', 'gtao', 'forward_plus_tile_light_data_N', 'ShadowMap_0..3', 'VSM physical atlas', 'VSM page-table buffer', 'GI history images'], note: 'Deferred lighting into viewport (attachment CLEAR). Reads the G-buffer, the active AO target (ssao or gtao), the Forward+ tile buffer, the shadow maps and, when active, the VSM and GI probe history.' },
    { id: 'TAA', ord: 1300, writes: ['hdrDisplay'], reads: ['viewport', 'velocity', 'TAA history image'], note: 'Temporal AA in compute: reads viewport, velocity and its history image, writes hdrDisplay (display when HDR is off; TAA_Resolved when CAS sharpening is on without HDR). Runs AFTER SelectionOutline (1250).' },
    { id: 'BloomBF', ord: 1700, writes: ['brightFilter'], reads: ['hdrDisplay'], note: 'Bloom bright filter. BloomH (1800) blurs brightFilter into gaussianBlurHorizontal, then BloomV (1900) renders into hdrDisplay with attachment LOAD.' },
    { id: 'Tonemap', ord: 2150, writes: ['display'], reads: ['hdrDisplay'], note: 'HDR → display tonemapping. With HDR on it samples hdrDisplay directly; without HDR it copies the scene colour and samples the copy.' },
    { id: 'FXAA', ord: 2170, writes: ['display'], reads: [], note: 'Post-tonemap anti-aliasing; declares only its colour attachment (display with HDR on, viewport otherwise).' },
    { id: 'ColorGrading', ord: 2180, writes: ['display'], reads: [], note: 'Final colour grading; declares only its colour attachment, display.' }
  ];

  const ILLEGAL_MOVES = {
    none: { ok: true, msg: 'Default kSceneRenderGraphPasses order: RenderGraph::Compile reports no problems. Equal-order passes (400, 450) batch their input barriers together.' },
    depth_before_cull: { ok: false, msg: 'Moving Depth (200) to 40, before Culling (50): Depth reads the frustum counters buffer before any pass writes it, so Compile() reports "Depth reads buffer \'culling_counters_<frame>\' before any pass writes it" (occlusion culling off; with skinned OpenPBR meshes the OpenPBR_skinning buffer may be named first). A saved order that adds a problem is rejected: SceneRendererCore logs "[Pipeline] Saved pass order is not valid (<first new problem>); rendering with the default order" and renders with the default order.' },
    gbuf_before_depth: { ok: false, msg: 'Moving GBufferOpaque (300) to 190, before Depth (200): GBufferOpaque loads depthStencil (attachment LOAD) and Depth writes it later, so Compile() reports "GBufferOpaque loads image \'depthStencil\' before Depth writes it" (with occlusion culling or the visibility buffer on, another problem may be reported first). The saved order is rejected and the frame renders with the default order.' },
    same_col_conflict: { ok: false, msg: 'Giving DepthPyramid order 200 puts it in Depth’s column. A column issues its input barriers once up front, so Compile() reports "DepthPyramid and Depth share \'depthStencil\' in one column, and one of them writes it".' }
  };

  function renderRgLab() {
    const sel = RG_PASSES.find(p => p.id === state.rgSelected) || RG_PASSES[8];
    const producers = new Set();
    const consumers = new Set();
    const siblings = new Set();

    RG_PASSES.forEach(p => {
      if (p.id === sel.id) return;
      if (p.ord === sel.ord) siblings.add(p.id);
      if (p.ord < sel.ord && p.writes.some(w => sel.reads.includes(w))) producers.add(p.id);
      if (p.ord > sel.ord && sel.writes.some(w => p.reads.includes(w))) consumers.add(p.id);
    });

    const moveRes = ILLEGAL_MOVES[state.rgMoveTest];

    return `
      <div class="lab-panel">
        <h2>Lab 5: PhasmaEngine SceneRenderGraph Pass Strip</h2>
        <p class="lab-sub">Click any pass (a subset of <code>kSceneRenderGraphPasses</code> in <code>SceneRenderGraph.cpp</code>; reads/writes as declared to <code>RGBuilder</code>) to highlight its <span style="color:#34d399">upstream producers</span>, <span style="color:#fbbf24">downstream consumers</span>, and <span style="color:#a78bfa">same-column siblings</span>.</p>
        <div class="q-image-box" data-zoom-src="assets/frame-pipeline-strip.png" data-zoom-cap="Real-time frame breakdown: Reversed-Z Depth → G-Buffer Normals → Forward+ 16x16 Light Tiles → Direct Lighting & GI → Tonemapped Beauty">
          <img src="assets/frame-pipeline-strip.png" alt="5-stage rendering pipeline visual strip" />
          <div class="q-image-caption">Visual progression of a frame through PE's passes (click to zoom).</div>
        </div>
        <div class="rg-strip">
          ${RG_PASSES.map(p => {
            let cls = '';
            if (p.id === sel.id) cls = 'selected';
            else if (producers.has(p.id)) cls = 'producer';
            else if (consumers.has(p.id)) cls = 'consumer';
            else if (siblings.has(p.id)) cls = 'sibling';
            return `<button class="rg-pass-chip ${cls}" data-rg-pass="${p.id}"><span class="rg-ord">order ${p.ord}</span>${esc(p.id)}</button>`;
          }).join('')}
        </div>
        <div class="lab-callout" style="margin-bottom:12px">
          <strong>${esc(sel.id)} (order ${sel.ord})</strong> — ${esc(sel.note)}<br/>
          <span style="color:#34d399;font-family:monospace">Reads: ${sel.reads.length ? sel.reads.join(', ') : 'none / scene buffers'}</span> &nbsp;|&nbsp;
          <span style="color:#fbbf24;font-family:monospace">Writes: ${sel.writes.join(', ')}</span>
        </div>
        <div class="lab-controls">
          <span style="font-size:12.5px;color:#94a3b8;font-weight:600">Test RenderGraph::Compile():</span>
          <button class="btn small ${state.rgMoveTest === 'none' ? 'primary' : ''}" data-rg-move="none">Valid Default Order</button>
          <button class="btn small ${state.rgMoveTest === 'depth_before_cull' ? 'amber' : ''}" data-rg-move="depth_before_cull">Move Depth Before Culling</button>
          <button class="btn small ${state.rgMoveTest === 'gbuf_before_depth' ? 'amber' : ''}" data-rg-move="gbuf_before_depth">Move GBuffer Before Depth</button>
          <button class="btn small ${state.rgMoveTest === 'same_col_conflict' ? 'amber' : ''}" data-rg-move="same_col_conflict">Merge Depth + DepthPyramid Column</button>
        </div>
        <div class="lab-callout ${moveRes.ok ? 'ok' : 'danger'}">${esc(moveRes.msg)}</div>
      </div>
    `;
  }

  function render(container) {
    const tabs = [
      { id: 'swimlane', label: '1. Frame & Semaphore Swimlane' },
      { id: 'memory', label: '2. Memory & ReBAR Highway' },
      { id: 'barrier', label: '3. Pipeline Barrier Sandbox' },
      { id: 'xray', label: '4. Cross-API Binding X-Ray' },
      { id: 'rg', label: '5. PE SceneRenderGraph Strip' }
    ];

    let body = '';
    if (state.activeLab === 'swimlane') body = renderSwimlaneLab();
    else if (state.activeLab === 'memory') body = renderMemoryLab();
    else if (state.activeLab === 'barrier') body = renderBarrierLab();
    else if (state.activeLab === 'xray') body = renderXrayLab();
    else if (state.activeLab === 'rg') body = renderRgLab();

    container.innerHTML = `
      <div class="lab-tabs">
        ${tabs.map(t => `<button class="lab-tab ${state.activeLab === t.id ? 'active' : ''}" data-lab-tab="${t.id}">${t.label}</button>`).join('')}
      </div>
      ${body}
    `;

    // Bind events
    container.querySelectorAll('[data-lab-tab]').forEach(btn => {
      btn.addEventListener('click', () => { state.activeLab = btn.dataset.labTab; render(container); });
    });
    container.querySelectorAll('[data-swim-step]').forEach(btn => {
      btn.addEventListener('click', () => { state.swimStep = Number(btn.dataset.swimStep); render(container); });
    });
    const bugBtn = container.querySelector('#toggleSwimBugBtn');
    if (bugBtn) bugBtn.addEventListener('click', () => { state.swimBugMode = !state.swimBugMode; render(container); });

    container.querySelectorAll('[data-mem-key]').forEach(btn => {
      btn.addEventListener('click', () => { state.memKey = btn.dataset.memKey; render(container); });
    });
    container.querySelectorAll('[data-b-scen]').forEach(btn => {
      btn.addEventListener('click', () => {
        state.barrierScenario = btn.dataset.bScen;
        state.barrierChoice = 'correct';
        render(container);
      });
    });
    container.querySelectorAll('[data-b-choice]').forEach(btn => {
      btn.addEventListener('click', () => { state.barrierChoice = btn.dataset.bChoice; render(container); });
    });
    container.querySelectorAll('[data-xray]').forEach(el => {
      el.addEventListener('click', () => { state.xrayGroup = el.dataset.xray; render(container); });
    });
    container.querySelectorAll('[data-rg-pass]').forEach(btn => {
      btn.addEventListener('click', () => { state.rgSelected = btn.dataset.rgPass; render(container); });
    });
    container.querySelectorAll('[data-rg-move]').forEach(btn => {
      btn.addEventListener('click', () => { state.rgMoveTest = btn.dataset.rgMove; render(container); });
    });
  }

  function openLab(labId) {
    state.activeLab = labId;
  }

  return { render, openLab };
})();
