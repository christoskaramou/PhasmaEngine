// Chapter 7 Lesson Guide: PE Frame Pipeline, Modern Techniques & Real Bug Postmortems
window.PE_LESSONS = window.PE_LESSONS || {};

window.PE_LESSONS['m7-pe-pipeline'] = {
  intro: 'Now everything comes together: walk step-by-step through a complete frame of PhasmaEngine’s `SceneRenderGraph` — from 2-phase Hi-Z occlusion culling and Reversed-Z depth prepass to Deferred + Forward+ tiled lighting, Cutaway dither, Lua/C++ pipeline scripts, and 4 real PhasmaEngine production bug postmortems.',
  labId: 'rg',
  liveLabs: ['scene-rendergraph-order', 'scene-shadow-bias', 'scene-pipeline-overlay', 'scene-srgb-lod', 'cpp-descriptor-rebind'],
  pages: [
    {
      title: 'Page 1 — Anatomy of a PhasmaEngine Frame (`SceneRenderGraph`)',
      subtitle: 'Two-phase Hi-Z occlusion culling, Reversed-Z, Deferred + Forward+ tiled lighting, and post-processing order',
      image: 'assets/frame-pipeline-strip.png',
      imageCaption: 'One frame flowing through PhasmaEngine: Reversed-Z Depth → G-Buffer Normals → Forward+ 16×16 Light Tiles → Lighting/GI → Tonemapped Beauty.',
      why: 'Modern real-time rendering is an assembly line where every pass relies on exact outputs, formats, depth-test rules, and sub-pixel jitter conventions of earlier passes. Understanding WHY each pass sits at its exact `order` in `kSceneRenderGraphPasses` makes debugging visual glitches dramatically faster.',
      sections: [
        {
          heading: '1. Geometry, Two-Phase Hi-Z Culling & Reversed-Z (`order 50 → 310`)',
          prose: 'PhasmaEngine avoids shading hidden pixels AND avoids 1-frame occlusion pop-in using **Two-Phase Hi-Z GPU Culling** paired with **Reversed-Z** (`near = 1.0, far = 0.0`, `PE_COMPARE_OP_GREATER_OR_EQUAL`, `depth_bias_slope = -6.2`):',
          bullets: [
            '**`Culling` (50)**: Frustum + LOD selection compute pass (`CullingCS`, using camera distance to the **nearest point on the world AABB**, NOT the AABB center — otherwise standing near the rim of a 64 m floor drops the floor under your feet to coarse LOD1!); **`Shadow` (100)** renders the cascade shadow maps, and its `ShadowCullCS` picks LODs the same way.',
            '**`CullPhase1` (180) → `Depth` (200)**: Frustum-culls the objects that were **visible last frame** (the persistent per-draw visibility flag) into set A, which the depth prepass draws into `depthStencil`. PE’s **Cutaway** capsule 4×4 screen-fixed dither `discard` runs ONLY in `Depth` / `DepthLate` — so `GBufferOpaque` (`EQUAL`) follows automatically while `ShadowPass` keeps full intact wall shadows!',
            '**`DepthPyramid` (250) → `CullPhase2` (260) → `DepthLate` (270)**: Builds the **current frame’s** Hi-Z pyramid from set A’s depth, tests every frustum-visible object against it (updating the visibility flag for next frame), emits only the newly disoccluded objects as set B, and `DepthLate` draws set B with `PE_LOAD_OP_LOAD` — so objects that just came into view are not a frame late!',
            '**`GBufferOpaque` (300)**: Shades set A + set B with an EQUAL depth test (`"depthCompareOp": "equal"`, `"depthWriteEnable": false` in `standard_pbr.pass`) against the complete depth buffer (zero overdraw!) and computes `prevBoneTransform` from last frame’s joint palette so moving skinned limbs write accurate velocity vectors (preventing TAA ghosting!).'
          ],
          refs: [
            { file: 'Phasma/Runtime/Code/Render/SceneRenderGraph.cpp', symbol: 'kSceneRenderGraphPasses', line: 67 },
            { file: 'Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl', symbol: 'prevBoneTransform', line: 131 }
          ]
        },
        {
          heading: '2. Lighting Columns, Forward+ Tiling, Post-Process & Pipeline Scripts (`order 400 → 2300`)',
          prose: 'After the G-Buffer is populated, PE runs parallel-barrier columns and carefully ordered HDR→LDR post-processing:',
          bullets: [
            '**Same-Column Batched Barriers**: `SSAO` & `GTAO` share `order = 400`; `ForwardPlusLightCulling` & `VirtualShadowMap` share `order = 450`.',
            '**Forward+ in PE**: Bins point & spot lights into **16×16 screen tiles** for the **deferred** `LightOpaque`/`LightTransparent` passes (PE has no forward-lit opaque path!). If a tile exceeds `FORWARD_PLUS_MAX_LIGHTS_PER_TILE`, an **overflow bit** falls back to the full light loop in `LightingPS.hlsl` so dense lights never clip into ugly 16×16 dark squares!',
            '**Exact Ordering Matters**: `LinesPass` (`806`) runs AFTER `RayTracing` (`800`) and `OpenPBRForward` (`805`) so lines in front of glass draw over it; `SelectionOutline` (`1250`) runs BEFORE `TAA` (`1300`) so TAA de-jitters the outline with the scene; `Tonemap` (`2150`) samples HDR directly without a scratch copy; `CreateFSSampledImage(source)` inherits scaled extent/format from `source` so `render_scale != 1.0` never fails image-copy validation.',
            '**Zero-Lua-Per-Frame Pipeline Scripts**: `local p = exposed(pipeline.base())` inherits all defaults + `exposed_when` UI nesting; `init()` calls `render_graph.add_fullscreen_pass{...}` which records natively in C++ (`FullscreenPasses.cpp`) every frame!'
          ],
          refs: [
            { file: 'docs/wiki/architecture/rendering.md', symbol: 'Scene Pipeline Script', line: 11 },
            { file: 'Phasma/Runtime/RuntimeAssets/Scripts/Pipeline/default_pipeline.lua', symbol: 'exposed', line: 7 }
          ]
        }
      ]
    },
    {
      title: 'Page 2 — 4 Real PhasmaEngine Bug Postmortems (Learn From Real Scars)',
      subtitle: 'DX12 EQUAL depth speckling, PE_DRAW_ID binding 1, stale lights_storage_buffer DEVICE_HUNG, and measurement vs myth',
      image: 'assets/depth-equal-speckle.png',
      imageCaption: 'Real PE Postmortem #1: DX12 skinned-mesh black speckling caused by non-associative float matrix order vs EQUAL depth prepass.',
      why: 'Reading textbooks teaches clean theory; reading real production postmortems teaches you how Vulkan, DX12, and compilers ACTUALLY fail in the wild — and builds your instinct for catching plausible-looking AI bugs in code review.',
      sections: [
        {
          heading: 'Postmortem #1 — DX12 `EQUAL` Depth-Test Black Speckling (2026-09-29)',
          prose: 'Animated skinned meshes showed black speckles on DX12 while static meshes and Vulkan were spotless. Cause: `GBufferOpaque` depth-tests `EQUAL` against `DepthPass`. `DepthVS` computed `p * ((J * M) * VP)`, while `GBufferVS` computed `p * (J * (M * VP))`. Because IEEE-754 float math is non-associative, a non-identity bone matrix `J` made the two clip positions round apart, and skinned pixels failed `EQUAL` in speckles on DX12! Static meshes (`J = identity`) matched exactly, hiding the bug. Fix: `GBufferVS` uses `DepthVS`’s order and both clip positions are `precise`.',
          realCode: `// Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl:160-162
// DepthVS's exact maths, precise: this pass depth-tests EQUAL against the depth prepass, and a skinned mesh
// multiplied in another order (J*(M*VP)) rounded apart from it and failed the test in speckles on DX12.
precise float4 positionCS = mul(inPos, mul(worldTransform, GetViewProjection()));`,
          refs: [
            { file: 'Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl', symbol: 'precise float4 positionCS', line: 162 },
            { file: 'docs/wiki/architecture/rendering.md', symbol: 'DX12 EQUAL speckle postmortem', line: 79 }
          ]
        },
        {
          heading: 'Postmortem #2, #3 & #4 — Validation Traps, DX12 TDRs & Profiling Discipline',
          prose: 'Three more real PE findings every engineer should remember:',
          bullets: [
            '**#2 — Missing `PE_DRAW_ID` Binding 1 (`VUID-vkCmdDrawIndexed-None-04007`)**: When `VS_INPUT_Depth` / `VS_INPUT_Gbuffer` added the per-instance `PE_DRAW_ID` stream at binding 1, `LinesPass.cpp` (whose `LinesVS` takes `VS_INPUT_Depth` but ignores the ID) skipped `Scene::BindDrawIdBuffer`. `VUID-vkCmdDrawIndexed-None-04007` requires every vertex input binding used by an input variable declared in the vertex shader’s entry-point interface to have a buffer bound — even if the shader never reads it!',
            '**#3 — Stale `lights_storage_buffer` → DX12 `DEVICE_HUNG`**: When the enabled lights outgrew the 1 KB buffer, `Scene::UpdateLights` destroyed it and created `lights_storage_buffer` again at twice the size the lights needed. `LightOpaquePass` / `LightTransparentPass` / `RayTracingPass` didn’t rebind it (they now remember the bound buffer per frame in `m_boundLightStorage`). **Vulkan tolerated the stale binding; DX12 hung the GPU within seconds!**',
            '**#4 — Measure Before Assuming (`skinned_instancing` & Skinned LODs)**: `skinned_instancing` cut 1,024 identical instances down to 32 commands — yet RTX 4080 SUPER GPU time stayed flat (`3.224 ms` vs `3.221 ms` on Vulkan) because batching does not reduce animation evaluation, vertex skinning or pixel work. Meanwhile, Skinned LODs convert bone influences into **dense weights over a <=16-bone palette** because numerical bone indices are categorical IDs, never continuous numbers!'
          ],
          refs: [
            { file: 'docs/wiki/architecture/rendering.md', symbol: 'Skinned Mesh LODs (dense bone weights)', line: 41 }
          ]
        }
      ]
    }
  ]
};
