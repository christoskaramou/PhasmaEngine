// Module 7: PE Frame Pipeline, Modern Techniques & Real Bug Postmortems
window.PE_MODULES.push({
  id: 'm7-pe-pipeline',
  title: 'PE Render Pipeline & Real Bug Postmortems',
  shortTitle: 'PE Pipeline & Bugs',
  summary: 'Two-phase Hi-Z GPU culling, Reversed-Z, Deferred + Forward+ tiled lighting, VSM/CSM shadows, Lua/C++ pipeline scripts, Cutaway capsule dither, and real PhasmaEngine production bug postmortems.',
  focusTags: ['Pipeline', 'DX12', 'Vulkan', 'AI-Trap', 'Hi-Z', 'Forward+'],
  questions: [
    {
      id: 'm7-q1',
      type: 'mcq',
      difficulty: 'boss',
      tags: ['DX12', 'Shaders', 'Pipeline', 'AI-Trap'],
      prompt: 'Look closely at the split-screen DX12 viewport below — a real PhasmaEngine bug whose cause was found on 2026-09-29! Skinned meshes suffered black pixel speckling on DX12 while static meshes and Vulkan looked completely clean. What was the EXACT root cause and fix?',
      image: 'assets/depth-equal-speckle.png',
      imageCaption: 'Real PE Postmortem: DX12 G-Buffer EQUAL depth-test black speckling on skinned meshes vs fixed precise clip math',
      options: [
        'DX12 used 16-bit depth (`D16_UNORM`) instead of `D32_FLOAT`.',
        'The G-Buffer pass depth-tests `EQUAL` against the depth prepass; `GBufferVS` multiplied `p * (J * (M * VP))` while `DepthVS` multiplied `p * ((J * M) * VP)`. Floating-point multiplication is NOT associative, so with non-identity bone matrices `J` the two clip positions rounded apart and skinned pixels failed `EQUAL` in speckles on DX12! Fix: match `DepthVS`’s exact order (`mul(inPos, mul(worldTransform, VP))`) AND mark `precise float4 positionCS`!',
        'The depth prepass forgot to clear the stencil buffer.',
        'The pixel shader discarded pixels with metallic > 0.5.'
      ],
      answer: 1,
      explanation: 'One of the greatest real-world GPU precision postmortems! When a G-Buffer pass depth-tests EQUAL against a depth prepass (`"depthCompareOp": "equal"`, `"depthWriteEnable": false` in `standard_pbr.pass`), clip-space `Z` MUST be bit-for-bit identical between `DepthVS` and `GBufferVS`. Because IEEE-754 float math is non-associative (and a compiler or driver may contract multiply-adds into FMAs differently in each shader!), `GBufferVS.hlsl:162` matches `DepthVS`’s exact multiplication order AND qualifies `precise float4 positionCS` (preventing unsafe compiler reassociation!). Static meshes had `J = identity`, which hid the bug on static scenes!',
      pseudocode: `// BROKEN (fails EQUAL depth test on skinned meshes in DX12!):
float4 clip = mul(inPos, mul(boneTransform, mul(GetMeshMatrix(id), GetViewProjection()))); // p*(J*(M*VP))

// FIXED (matches DepthVS bit-for-bit):
float4x4 worldTransform = mul(boneTransform, GetMeshMatrix(id));
precise float4 positionCS = mul(inPos, mul(worldTransform, GetViewProjection())); // p*((J*M)*VP) + precise!`,
      realCode: `// Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl:160-162
// DepthVS's exact maths, precise: this pass depth-tests EQUAL against the depth prepass, and a skinned mesh
// multiplied in another order (J*(M*VP)) rounded apart from it and failed the test in speckles on DX12.
precise float4 positionCS = mul(inPos, mul(worldTransform, GetViewProjection()));`,
      refs: [
        { file: 'Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl', symbol: 'precise float4 positionCS', line: 162 },
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Skinned Indirect Instancing (DX12 EQUAL speckle)', line: 79 }
      ],
      aiTrap: 'AI casually "optimizes" `mul(inPos, mul(mul(J, M), VP))` into `mul(mul(mul(inPos, J), M), VP)` in one shader without touching the prepass — introducing Z-speckling on skinned meshes wherever the two shaders round apart (in PE’s case, on DX12)!'
    },
    {
      id: 'm7-q2',
      type: 'order',
      difficulty: 'deep',
      tags: ['Pipeline', 'Hi-Z', 'Sync'],
      prompt: 'Arrange PhasmaEngine’s **Two-Phase Hi-Z GPU Occlusion Culling** passes (`SceneRenderGraph.cpp`) in their exact execution order.',
      items: [
        '`CullPhase1` (order 180): frustum-culls the objects that were **visible last frame** (the persistent per-draw visibility flag), emitting set A',
        '`Depth` (order 200): renders depth prepass for set A into `depthStencil`',
        '`DepthPyramid` (order 250): builds **current frame’s** Hi-Z depth mip pyramid from set A’s depth',
        '`CullPhase2` / `OcclusionCulling` (order 260): tests every frustum-visible object against the current pyramid, updates the visibility flag for next frame, and emits only the newly disoccluded objects as set B',
        '`DepthLate` (order 270): loads `depthStencil` (`PE_LOAD_OP_LOAD`) and renders depth for set B, so newly visible objects appear this frame',
        '`GBufferOpaque` (order 300): shades set A + set B with an EQUAL depth test against the complete depth buffer'
      ],
      explanation: 'Why TWO phases instead of one? Culling with only last frame’s results causes 1-frame pop-in ("missing pillar" in Panel 3 of our artifact guide!) whenever the camera turns quickly or an occluder moves out of the way. In PE, phase 1 draws what was visible last frame, the pyramid is built from that depth, and phase 2 tests every frustum-visible object against the *current* frame’s `DepthPyramid` and draws the newly disoccluded ones in `DepthLate`. Objects occluded in both phases land in neither set, so the depth prepass skips them too — all on the GPU!',
      pseudocode: `Phase 1 (last frame's visibility flags + frustum) -> Depth draws set A -> DepthPyramid builds THIS frame's Hi-Z
Phase 2 (this frame's Hi-Z on every frustum-visible object) -> newly disoccluded set B -> DepthLate (LOAD depth)
GBufferOpaque -> draws set A + set B with EQUAL depth test (no shading overdraw)`,
      realCode: `// Phasma/Runtime/Code/Render/SceneRenderGraph.cpp:71-76
{SceneRenderGraphPassId::CullPhase1, 180, "CullPhase1", &SceneRenderGraphPassComponents::cullPhase1},
{SceneRenderGraphPassId::Depth, 200, "Depth", &SceneRenderGraphPassComponents::depth},
{SceneRenderGraphPassId::DepthPyramid, 250, "DepthPyramid", &SceneRenderGraphPassComponents::depthPyramid},
{SceneRenderGraphPassId::OcclusionCulling, 260, "CullPhase2", &SceneRenderGraphPassComponents::occlusionCulling},
{SceneRenderGraphPassId::DepthLate, 270, "DepthLate", &SceneRenderGraphPassComponents::depthLate},
{SceneRenderGraphPassId::GBufferOpaque, 300, "GBufferOpaque", &SceneRenderGraphPassComponents::gbufferOpaque},`,
      refs: [
        { file: 'Phasma/Runtime/Code/Render/SceneRenderGraph.cpp', symbol: 'kSceneRenderGraphPasses', line: 67 }
      ],
      labLink: 'rg',
      aiTrap: 'AI builds single-phase Hi-Z occlusion culling against last frame’s depth pyramid without a Phase 2 recovery pass — causing ugly 1-frame geometry popping whenever the camera pans fast past corners!'
    },
    {
      id: 'm7-q3',
      type: 'code-audit',
      difficulty: 'boss',
      tags: ['DX12', 'Vulkan', 'Pipeline', 'AI-Trap'],
      prompt: 'This AI-written light-pass descriptor update mirrors a REAL PhasmaEngine bug (fixed 2026-10-04)! `Scene::UpdateLights` destroys a frame’s `lights_storage_buffer` and creates a larger one when the enabled lights outgrow it. Click the buggy line(s) that leave the destroyed buffer bound — the mistake that hung the GPU on DX12 (`DEVICE_HUNG`) while Vulkan tolerated it!',
      codeLines: [
        'void MyLightPass::UpdateDescriptorSets(uint32_t frame) {',
        '    if (!m_dirty && !m_ssaoChanged && !m_shadowsChanged) return;',
        '    Buffer *lightBuf = scene->GetLightStorage(frame);',
        '    m_descriptor[frame]->SetBuffer(3, lightBuf);',
        '    m_descriptor[frame]->Update();',
        '    m_dirty = false;',
        '}'
      ],
      bugLines: [2],
      options: [
        'Line 2 skips updating whenever the `m_dirty`/SSAO/shadow flags didn’t flip — it NEVER checks whether `scene->GetLightStorage(frame)` returned a different buffer (PE’s fix: `m_boundLightStorage[frame] != scene->GetLightStorage(frame)`)! So after `Scene::UpdateLights` replaces `lights_storage_buffer` with a larger one, the pass keeps a destroyed buffer bound in its descriptor set → in PE’s case, DX12 `DEVICE_HUNG`!',
        'Line 4 binds to slot 3 instead of slot 0.',
        'Line 5 should not call `Update()` every time.',
        'Line 3 should pass `frame + 1`.'
      ],
      answer: 0,
      explanation: 'Look at `docs/wiki/architecture/rendering.md:91-95`! `lights_storage_buffer` starts at 1 KB (roughly 16–20 point lights) and is *replaced* (a new buffer at twice the size the lights need, the old one destroyed) when the enabled lights outgrow it. `ForwardPlusLightCullingPass` rebound it, while `LightOpaquePass`, `LightTransparentPass`, and `RayTracingPass` didn’t — Vulkan tolerated the stale binding, while DX12 hung the GPU (`DEVICE_HUNG`) in the opaque lighting draw within seconds! They now remember the bound buffer per frame (`m_boundLightStorage`) and rebind when it moves.',
      pseudocode: `// LightPass.cpp (LightOpaquePass), simplified
Buffer *cur = scene->GetLightStorage(frame);
const bool lightStorageMoved = frame >= m_boundLightStorage.size() || m_boundLightStorage[frame] != cur;
if (lightStorageMoved) {
    set->SetBuffer(10, cur);   // light storage binding in the lighting set
    set->Update();
    m_boundLightStorage[frame] = cur;
}`,
      realCode: `// docs/wiki/architecture/rendering.md:91-95
// Scene::UpdateLights destroys a frame's lights_storage_buffer and creates one twice as large...
// LightOpaquePass, LightTransparentPass and RayTracingPass did not [rebind]...
// Vulkan tolerated the stale binding. DX12 hung the GPU (DEVICE_HUNG) in the opaque lighting draw.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Forward+ Light Culling (lights_storage_buffer)', line: 91 },
        { file: 'Phasma/Runtime/Code/RenderPasses/LightPass.h', symbol: 'LightOpaquePass::m_boundLightStorage', line: 255 }
      ],
      liveLab: 'cpp-descriptor-rebind',
      aiTrap: 'AI assumes "if it works on Vulkan without crashing, my descriptor lifetime is fine" — in PE the same stale descriptor that Vulkan tolerated hung the GPU on DX12 (`DEVICE_HUNG`)!'
    },
    {
      id: 'm7-q4',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Vulkan', 'DX12', 'Pipeline'],
      prompt: 'Real PE Bug Postmortem (2026-10-12): `LinesPass.cpp` drew lines and sprite outlines with vertex shaders taking `VS_INPUT_Depth`, and triggered Vulkan validation error `VUID-vkCmdDrawIndexed-None-04007`! Why?',
      options: [
        'Because `LinesPass` used `PE_TOPOLOGY_LINE_LIST` instead of triangles.',
        'Because `VS_INPUT_Depth` / `VS_INPUT_Gbuffer` declares the `PE_DRAW_ID` per-instance vertex semantic at **vertex binding 1**; Vulkan requires every vertex input binding used by an input variable declared in the vertex shader’s entry-point interface to have a buffer bound before `vkCmdDrawIndexed`, even if the shader never reads the value — so EVERY pass using those inputs MUST call `Scene::BindDrawIdBuffer`!',
        'Because `LinesPass` forgot to bind an index buffer.',
        'Because `PE_DRAW_ID` only exists on DX12.'
      ],
      answer: 1,
      explanation: 'In Vulkan, `VUID-vkCmdDrawIndexed-None-04007` says: "All vertex input bindings accessed via vertex input variables declared in the vertex shader entry point’s interface must have either valid or VK_NULL_HANDLE buffers bound" — declared counts, whether or not the shader code reads the value! Whenever a shared vertex input struct adds a second stream (like PE’s 4-byte `PE_DRAW_ID` stream at binding 1), EVERY pass sharing that input layout must bind binding 1 (`Scene::BindDrawIdBuffer`).',
      pseudocode: `VS_INPUT_Depth pipeline declares:
  binding 0: positions stream (position, uv, joints, weights)
  binding 1: per-instance PE_DRAW_ID (uint)
// LinesPass.cpp today, even though LinesVS ignores the ID:
cmd->BindVertexBuffer(scene->GetBuffer(), scene->GetPositionsOffset());
scene->BindDrawIdBuffer(cmd);   // MUST bind binding 1 or VUID-04007 fails!`,
      realCode: `// docs/wiki/architecture/rendering.md:73
// Every pass whose vertex shader takes VS_INPUT_Depth or VS_INPUT_Gbuffer must call
// Scene::BindDrawIdBuffer after binding vertices, even when the shader ignores the ID;
// LinesPass.cpp (lines and sprite outlines) skipped it and Vulkan validation reported VUID-vkCmdDrawIndexed-None-04007.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Skinned Indirect Instancing (PE_DRAW_ID)', line: 73 }
      ],
      aiTrap: 'AI adds a new per-instance vertex stream to a shared `VS_INPUT` struct and only binds it in the main G-Buffer pass — breaking debug overlays, selection outlines, and shadow passes that share the same vertex input layout!'
    },
    {
      id: 'm7-q5',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Pipeline', 'Forward+'],
      prompt: 'Inspect slice 3 of the 5-stage frame strip below and `docs/wiki/architecture/rendering.md:83-89`. How does PhasmaEngine’s `ForwardPlusLightCullingPass` handle a 16×16 screen tile that overlaps MORE point/spot lights than `FORWARD_PLUS_MAX_LIGHTS_PER_TILE`?',
      image: 'assets/frame-pipeline-strip.png',
      imageCaption: '5-stage PE frame strip: Reversed-Z Depth → G-Buffer → Forward+ 16×16 Light Tiles → Lighting/GI → Tonemapped Beauty',
      options: [
        'It silently drops any extra lights in that tile, creating sharp 16×16 square lighting cutouts.',
        'It sets a per-tile **overflow bit**, and `LightingPS.hlsl` falls back to looping over the full point or spot light list for that light class in that tile — preserving 100% visual correctness in extreme light-dense scenes while staying fast everywhere else!',
        'It doubles the tile size to 32×32 on the next frame.',
        'It switches the entire scene to ray tracing.'
      ],
      answer: 1,
      explanation: 'Notice TWO super important PE facts here! (1) In PE, "Forward+" actually means **tiled light culling for the deferred lighting passes** (`LightingPS.hlsl`, which consumes the 16×16 tile lists for point & spot lights while directional/area lights stay on full lists) — PE has no forward-lit opaque path! (2) Recording an overflow bit + falling back to the full light loop guarantees extreme light clusters never pop or clip into ugly 16×16 dark squares.',
      pseudocode: `ForwardPlusLightCullingCS (FORWARD_PLUS_TILE_SIZE 16):
  for each point / spot light whose sphere overlaps the tile:
      if slot < FORWARD_PLUS_MAX_LIGHTS_PER_TILE (128): append its index
      else: gs_overflowMask |= 1 (point) or 2 (spot)
  TileLightData[tile] = (pointCount, spotCount, gs_overflowMask, 0)

LightingPS:
  if (tileData.z & 1): loop all cb_numPointLights   // full loop, exact!
  else:                loop the tile's point list   // fast tiled path!
  (same for spots with bit 2)`,
      realCode: `// docs/wiki/architecture/rendering.md:85-87
// The compute pass bins point and spot lights into 16x16 screen-space tiles...
// If a tile reaches FORWARD_PLUS_MAX_LIGHTS_PER_TILE, the tile records an overflow bit
// and the pixel shader falls back to the original full point or spot loop for that light class.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Forward+ Light Culling', line: 83 },
        { file: 'Phasma/Runtime/Code/RenderPasses/ForwardPlusLightCullingPass.h', symbol: 'ForwardPlusLightCullingPass', line: 17 }
      ],
      labLink: 'rg',
      aiTrap: 'AI clamps `tileCount = min(tileCount, FORWARD_PLUS_MAX_LIGHTS_PER_TILE)` with no overflow fallback — causing hideous popping 16×16 dark tile squares whenever explosions or torches cluster together!'
    },
    {
      id: 'm7-q6',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Pipeline', 'Vulkan', 'DX12'],
      prompt: 'Look at `Pipeline.cpp:118` and `default_pipeline.lua:40`: PhasmaEngine uses **Reversed-Z** (`near = 1.0`, `far = 0.0`, `depthCompareOp = PE_COMPARE_OP_GREATER_OR_EQUAL`). Why is `depth_bias_slope = -6.2` NEGATIVE in `default_pipeline.lua` instead of positive, and why is Reversed-Z dramatically better than standard Z (`0..1`)?',
      options: [
        'Reversed-Z has worse precision near the camera but is faster to clear.',
        'Floating-point numbers have exponentially denser precision near `0.0`, which roughly cancels the `1/z` hyperbolic distribution of perspective projection, so with a float depth buffer (PE’s `depthStencil` is `D32_SFLOAT`) precision stays nearly even out to the far plane (far less Z-fighting)! And because greater depth = closer in Reversed-Z, pushing shadow depth *away* from the light to prevent shadow acne requires a NEGATIVE slope depth bias (`-6.2`)!',
        'Reversed-Z only works on Vulkan, not DX12.',
        'Negative `depth_bias_slope` pulls shadows closer to the light.'
      ],
      answer: 1,
      explanation: 'Standard Z (`0=near, 1=far`) wastes almost all IEEE-754 float exponent precision right next to the near plane, starving mid/far distances and causing severe Z-fighting. Mapping `near → 1.0, far → 0.0` (with `clearDepth = 0.0` and `GREATER_OR_EQUAL`) pairs float’s dense precision near `0.0` with the far plane’s compressed `1/z` range! Just remember to flip BOTH `depthCompareOp` AND the sign of your shadow `depth_bias_slope` (try Scene Lab 2 to see a positive slope bias of +2.0 cause acne streaks on Vulkan!).',
      pseudocode: `Standard Z:  near=0.0, far=1.0 | clear=1.0 | compare=PE_COMPARE_OP_LESS_OR_EQUAL    | shadow slope bias > 0
Reversed-Z:  near=1.0, far=0.0 | clear=0.0 | compare=PE_COMPARE_OP_GREATER_OR_EQUAL | shadow slope bias < 0 (-6.2)!`,
      realCode: `// Phasma/Core/Code/API/Pipeline.cpp:118
depthCompareOp{Settings::Get<SceneSettings>().reverse_depth ? PE_COMPARE_OP_GREATER_OR_EQUAL : PE_COMPARE_OP_LESS_OR_EQUAL}
// Phasma/Runtime/RuntimeAssets/Scripts/Pipeline/default_pipeline.lua:40
depth_bias_slope = -6.2,`,
      refs: [
        { file: 'Phasma/Core/Code/API/Pipeline.cpp', symbol: 'PassInfo::PassInfo (reverse_depth)', line: 118 },
        { file: 'Phasma/Runtime/RuntimeAssets/Scripts/Pipeline/default_pipeline.lua', symbol: 'depth_bias_slope', line: 40 }
      ],
      liveLab: 'scene-shadow-bias',
      aiTrap: 'AI enables Reversed-Z on the projection matrix, forgets to clear depth to `0.0f` (leaving `1.0f` so nothing passes `GREATER_OR_EQUAL`!), OR leaves positive `depth_bias_slope = +2.0` on shadows, causing shadow-acne streaks on curved lit surfaces!'
    },
    {
      id: 'm7-q7',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Pipeline', 'Shaders'],
      prompt: 'Look at `docs/wiki/architecture/rendering.md:49` ("LOD Selection Distance"). Why do `CullingCS` and `ShadowCullCS` compute LOD distance from the camera to the **nearest point on the mesh’s world AABB** rather than to the **AABB center**?',
      options: [
        'Because AABB center math requires a square root that GPUs cannot compute.',
        'Because for a huge mesh (like a 64 m arena floor), standing near its rim puts the camera ~32 m from the AABB center even though your feet are 0 m from the floor — center-distance drops the floor right under the player to coarse LOD1, tearing dark holes in the ground!',
        'Because nearest-point distance always picks LOD3.',
        'Because shadow maps cannot use AABB centers.'
      ],
      answer: 1,
      explanation: 'Classic game-engine geometry gotcha! `closestPoint = clamp(cameraPos, aabbMin, aabbMax); dist = length(cameraPos - closestPoint);`. For small props, closest-point ≈ center; for large floors, walls, or terrain tiles, the distance to the closest point is only the camera’s height above them while you stand on them, keeping LOD0 sharp under the camera!',
      pseudocode: `// BAD (breaks on big floors/walls!):
lodDist = distance(lodCam, (aabbMin + aabbMax) * 0.5)
// GOOD (CullingCS.hlsl SelectLod: distance to the nearest point of the AABB):
lodDist = distance(lodCam, clamp(lodCam, aabbMin, aabbMax)) * lodBias * constants.lodMeshBias`,
      realCode: `// docs/wiki/architecture/rendering.md:49
// CullingCS and ShadowCullCS pick a mesh's LOD from the camera's distance to the nearest point
// of its world AABB, not the AABB center... With the center, a big flat mesh dropped to a coarse
// LOD while the camera stood over it.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'LOD Selection Distance', line: 47 }
      ],
      liveLab: 'scene-srgb-lod',
      aiTrap: 'AI often implements LOD selection as `distance(cameraPos, mesh.boundingSphere.center)` — which looks fine on tiny cubes and breaks catastrophically on large architectural floors and cliffs!'
    },
    {
      id: 'm7-q8',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Pipeline', 'Shaders'],
      prompt: 'Look at `SceneRenderGraph.cpp:123-125`: why does `SelectionOutline` run at `order = 1250`, strictly BEFORE `TAA` (`order = 1300`)?',
      options: [
        'Because `TAA` clears the depth buffer.',
        'Because the camera projection is sub-pixel jittered for TAA — rendering `SelectionOutline` before TAA lets the temporal resolve de-jitter and anti-alias the outline together with the scene geometry instead of swimming/jittering relative to the selected mesh!',
        'Because `SelectionOutline` writes to the G-Buffer.',
        'Because `TAA` runs before lighting.'
      ],
      answer: 1,
      explanation: 'Sub-pixel TAA camera jitter affects every rasterized pass using the jittered projection matrix! Drawing a selection outline *after* TAA (using the jittered depth buffer or unjittered camera) makes the outline visibly vibrate against the resolved mesh edges. Placing it at `1250` before `TAA (1300)` lets TAA resolve both cleanly together.',
      pseudocode: `1250 SelectionOutline (uses jittered scene depth)
1300 TAA              (de-jitters scene + outline together!)
2150 Tonemap          (HDR -> Display LDR)
2170 FXAA             (post-tonemap AA, its own fxaa switch)`,
      realCode: `// Phasma/Runtime/Code/Render/SceneRenderGraph.cpp:123-125
// Before TAA (1300): the temporal resolve de-jitters the outline with the scene.
{SceneRenderGraphPassId::SelectionOutline, 1250, "SelectionOutline", &SceneRenderGraphPassComponents::selectionOutline},`,
      refs: [
        { file: 'Phasma/Runtime/Code/Render/SceneRenderGraph.cpp', symbol: 'SelectionOutline (1250)', line: 124 }
      ],
      labLink: 'rg',
      liveLab: 'scene-pipeline-overlay',
      aiTrap: 'AI appends custom silhouette/outline passes at the very end of the post-process chain (`order = 9999`), causing jittering outlines when TAA is enabled or mismatched depth scaling when `render_scale != 1.0`!'
    },
    {
      id: 'm7-q9',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Pipeline', 'Shaders'],
      prompt: 'Look at `GBufferVS.hlsl:130-134`! Why does `GBufferVS` compute `prevBoneTransform` using `GetPreviousJointMatrix(id, ...)` AND transform `prevWorldPos` by `prevWorldTransform` and `GetPreviousViewProjection()`?',
      options: [
        'To blend two animations smoothly.',
        'To write accurate per-pixel **screen-space velocity vectors** for animated skinned limbs! Without last frame’s bone pose (`prevBoneTransform`), a waving arm or running leg produces zero local motion vector relative to its root transform, causing heavy **TAA ghosting** and broken motion blur!',
        'To double-check `boneTransform` for floating-point errors.',
        'Because Vulkan requires two bone palettes per draw.'
      ],
      answer: 1,
      explanation: 'TAA and Motion Blur read the velocity target, which `GBufferPS` writes as `velocityNDC = previousNDC - currentNDC` (both jitter-corrected). If you only kept the previous mesh matrix (`GetMeshPreviousMatrix(id)`) and reused the *current* frame’s bone matrices for `prevPositionCS`, an animated character standing in place would have zero velocity on its swinging arms and legs — causing TAA to smear ghost trails behind every moving limb! PE stores both palettes: `GetPreviousJointMatrix` reads the previous one, right after the `GetJointCount(id)` current matrices that follow the node data.',
      pseudocode: `// GBufferVS.hlsl (non-WPO path)
positionCS     = mul(inPos, mul(worldTransform, GetViewProjection()))     // worldTransform = boneTransform * GetMeshMatrix(id)
prevPositionCS = mul(inPos, mul(prevBoneTransform, mul(GetMeshPreviousMatrix(id), GetPreviousViewProjection())))
// GBufferPS.hlsl
velocityNDC = previousNDC - currentNDC   // each = xy / w, minus that frame's jitter`,
      realCode: `// Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl:130-134
// Last frame's pose, so an animated limb's motion reaches the velocity buffer (TAA ghosted it).
prevBoneTransform = mul(GetPreviousJointMatrix(id, input.joints[0]), input.weights[0]) +
                    mul(GetPreviousJointMatrix(id, input.joints[1]), input.weights[1]) +
                    mul(GetPreviousJointMatrix(id, input.joints[2]), input.weights[2]) +
                    mul(GetPreviousJointMatrix(id, input.joints[3]), input.weights[3]);`,
      refs: [
        { file: 'Phasma/Runtime/RuntimeAssets/Shaders/Gbuffer/GBufferVS.hlsl', symbol: 'prevBoneTransform', line: 131 }
      ],
      aiTrap: 'AI computes `prevPos = prevWorldMat * currentSkinnedPos` (reusing current frame bones!) — producing subtle TAA ghosting halos on every animated character’s limbs.'
    },
    {
      id: 'm7-q10',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Pipeline', 'Shaders'],
      prompt: 'Look at PE’s **Cutaway** feature (`docs/wiki/architecture/rendering.md:21`, `Cutaway.hlsl`). When a wall mesh is marked `cutaway` in front of a character capsule, which pass actually performs the ordered 4×4 dither `discard`, and why do G-Buffer and Shadow maps automatically do the right thing afterward?',
      options: [
        'Only `TonemapPass` fades the wall out.',
        'ONLY the camera’s depth prepass (`DepthPass` / `DepthLatePass`) discards the cut pixels! Because `GBufferOpaque` depth-tests `EQUAL` against the prepass, G-Buffer automatically skips those exact dithered holes without touching `GBufferPS` — AND because `ShadowPass` is untouched, the cut-away wall still casts full intact shadows!',
        'The vertex shader deletes the triangles on the CPU.',
        'Shadow maps also discard the wall so light leaks through the hole.'
      ],
      answer: 1,
      explanation: 'Pure rendering-architecture craftsmanship! Putting the cutaway capsule projection + 4×4 screen-fixed dither `discard` ONLY in the camera’s `DepthPass`/`DepthLatePass` means: (1) `GBufferOpaque` (`EQUAL` depth test) and the visibility resolve automatically respect every dithered hole for free; (2) shadows keep the whole wall intact (no weird sunlight holes on the floor!); and (3) unmarked meshes pay only a single flag bit test (`editorFlags & 512`).',
      pseudocode: `DepthPS / VisibilityPS (DepthPass / DepthLatePass):
  if (constants[id].editorFlags & PE_EDITOR_FLAG_CUTAWAY)   // 512
      if PeCutawayHole(cut, pixel, PeCutawayCoverage(cut, pixel, depth)): discard;   // 4x4 ordered dither across the feather
GBufferOpaque (EQUAL depth test): automatically omits discarded pixels!
ShadowPass: untouched -> wall still casts full shadow!`,
      realCode: `// docs/wiki/architecture/rendering.md:21
// Only the camera's depth prepass is cut, so the visibility resolve and the G-buffer's EQUAL test
// follow, and shadow maps keep the whole mesh. Unmarked meshes pay one flag test.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Cutaway', line: 21 },
        { file: 'Phasma/Runtime/Code/RenderPasses/DepthPass.cpp', symbol: 'MakeDepthPassConstants', line: 73 }
      ],
      aiTrap: 'AI puts cutaway `discard` in the G-Buffer shader AFTER the depth prepass has already written the wall’s depth — leaving an invisible wall in the depth buffer that blocks the hero behind it!'
    },
    {
      id: 'm7-q11',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Pipeline', 'C++'],
      prompt: 'Look at `docs/wiki/architecture/rendering.md:41-45` ("Skinned Mesh LODs"). Why does `Scene::AddModel` convert each mesh section’s bone influences into **dense weights over a bone palette** (capped at 16 active bones per section) instead of passing raw numerical `boneIndex` integers as simplification attributes to `meshoptimizer`?',
      options: [
        'Because `meshoptimizer` only accepts 4 floats.',
        'Because bone indices are categorical IDs, NOT continuous numbers! Treating `boneIndex = 2` and `boneIndex = 10` as interpolatable numeric attributes makes the simplifier think bone 6 is "halfway between" bone 2 and bone 10; converting into dense weights per active bone lets the simplifier preserve real skinning weight continuity!',
        'Because GPUs only support 16 bones per skeleton.',
        'Because skinned meshes cannot have index buffers.'
      ],
      answer: 1,
      explanation: 'A brilliant mesh-processing insight! Bone index `6` is NOT the average of bone `2` (left hand) and bone `10` (right foot)! By mapping active bones in a section into a dense weight vector (up to 16 active bones per section, weight importance `0.1`), `meshopt_simplifyWithAttributes` correctly penalizes collapsing vertices driven by different bones. And because these are index-only LODs sharing the original vertex buffer, no extra vertex RAM or shader skinning changes are needed!',
      pseudocode: `WRONG: per-vertex attributes = [float(joints[0]), float(joints[1]), ...]   // interpolates IDs!
RIGHT (Scene/MeshLod.h): palette = up to 16 distinct joints of the section
       attributes[v * count + paletteSlot(joint)] += weight        // one dense weight per palette bone
       weights.assign(count, 0.1f)                                  // attribute importance
       -> meshopt_simplifyWithAttributes(...)`,
      realCode: `// docs/wiki/architecture/rendering.md:41
// Scene/MeshLod.h converts each mesh section's positive bone influences into dense weights over
// a stable bone palette; numerical bone indices are never simplification attributes. PE caps the
// skinning palette at 16 attributes, so sections using more than 16 active bones, invalid weights/joints,
// or no positive influences retain only LOD0.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Skinned Mesh LODs', line: 39 }
      ],
      aiTrap: 'AI passes `JOINTS_0` integers cast to `float` into `meshopt_simplifyWithAttributes`, producing mangled elbows and stretched limbs on LOD1+.'
    },
    {
      id: 'm7-q12',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Pipeline'],
      prompt: 'Look at `SceneRendererCore.cpp:82` (`CreateFSSampledImage`) and `docs/wiki/architecture/rendering.md:81`: when `render_scale < 1.0` (e.g. Standalone Quality scaling), what size/format does `CreateFSSampledImage(source)` give scratch post-process images, and why did copying a scaled display into a native-size scratch image previously fail validation?',
      options: [
        'All post-process passes always run at 4K.',
        '`CreateFSSampledImage(source)` inherits its exact width, height, and format from the actual `source` image (HDR for DOF/MotionBlur/SSR; scaled display format for ColorGrading/FXAA) — because PE’s `CommandBuffer::CopyImage` into that scratch image requires both images to be the same size (`VulkanImageImpl::CopyImage`: "Image sizes are different"; `Dx12ImageImpl::CopyImage`: "image shapes differ")!',
        '`TonemapPass` always copies HDR into an LDR scratch buffer before tonemapping.',
        'Render scale only affects the shadow map.'
      ],
      answer: 1,
      explanation: 'PE’s image copy checks the sizes on both backends (`PE_ERROR_IF` in `VulkanImageImpl::CopyImage` and `Dx12ImageImpl::CopyImage`), so copying a scaled `1920×1080` target into a native `2560×1440` scratch image fails that check immediately! Deriving each scratch target directly from its actual `source` image’s extent & format (and letting `TonemapPass` sample HDR directly without an extra copy) fixes live render-scale transitions across all post-process passes.',
      pseudocode: `// ColorGradingPass.cpp: scratch copy of its source
m_frameImage = rs->CreateFSSampledImage(m_displayRT);   // m_displayRT = "display"
// CreateSceneFSSampledImage (SceneRenderTargets.cpp):
  desc.format = source->GetFormat();   // HDR for DOF/MotionBlur ("hdrDisplay"), display format for ColorGrading
  desc.width  = source->GetWidth();    // follows render_scale!
  desc.height = source->GetHeight();`,
      realCode: `// docs/wiki/architecture/rendering.md:81
// CreateFSSampledImage(source) takes its size and format from the actual source: HDR for
// DOF/MotionBlur/SSR, display format for ColorGrading/FXAA... Tone mapping samples HDR directly.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Standalone Quality / CreateFSSampledImage', line: 81 },
        { file: 'Phasma/Runtime/Code/Render/SceneRendererCore.cpp', symbol: 'CreateFSSampledImage', line: 82 }
      ],
      aiTrap: 'AI sizes post-process scratch targets from `RHI::GetWidth()/GetHeight()` (swapchain size) instead of the actual input target size — breaking the moment `render_scale != 1.0` or editor viewport != window size!'
    },
    {
      id: 'm7-q13',
      type: 'mcq',
      difficulty: 'core',
      tags: ['Pipeline', 'C++'],
      prompt: 'Look at PE’s Scene Pipeline Script (`default_pipeline.lua` and `docs/wiki/architecture/rendering.md:11-23`). How does a game project extend PE’s default render pipeline in Lua WITHOUT copying all 80+ settings AND without running any Lua code per frame?',
      options: [
        'It must copy-paste `default_pipeline.lua` and implement an `on_frame()` Lua callback to issue draws.',
        'It starts from `local p = exposed(pipeline.base())` (inheriting all engine defaults and `exposed_when` UI nesting), overrides or adds its own values, and registers passes inside `init()` via `render_graph.add_fullscreen_pass{name, shader, order, params}` — which records **natively in C++** (`FullscreenPasses.cpp`) every frame with zero per-frame Lua overhead!',
        'Pipeline scripts only work in C++, not Lua.',
        'Pipeline scripts override `SceneSettings` by editing JSON on disk every frame.'
      ],
      answer: 1,
      explanation: 'Look how clean PE’s pipeline script design is (`pipeline_script.py` + `default_pipeline.lua`): `init()` runs only on scene load / value change, registering native C++ fullscreen passes (`FullscreenPasses.cpp`, shared with `cpp:<Type>` `PHASMA_PIPELINE_SCRIPT`s!). During actual rendering, zero Lua runs per frame!',
      pseudocode: `local p = exposed(pipeline.base())  -- inherits all engine settings + exposed_when UI nesting
p.tint = 0.25                       -- persists in SceneSettings::pipeline_values
function init()                     -- runs at load / param edit ONLY (zero Lua per frame!)
    render_graph.add_fullscreen_pass{
        name = "MyOverlay", shader = "Shaders/MyOverlay.hlsl", order = 1240,   -- a project's own shader
        params = {p.tint, 0, 0, 1}
    }
end`,
      realCode: `// .testpool/tests/pipeline_script.py:18-29
local p = exposed(pipeline.base())
p.tint = 0.25
function init()
    render_graph.add_fullscreen_pass{name = "PipeCheck Tint", shader = "Shaders/Test/FullscreenTest.hlsl", order = 2250,
                                     params = {p.tint, 0, 0, 0}}
// ...
end`,
      refs: [
        { file: 'Phasma/Runtime/RuntimeAssets/Scripts/Pipeline/default_pipeline.lua', symbol: 'exposed', line: 7 },
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Scene Pipeline Script', line: 11 }
      ],
      liveLab: 'scene-pipeline-overlay',
      aiTrap: 'AI hooks a `render()` callback in Lua every frame to bind shaders and push uniforms — adding scripting VM overhead to the render hot path instead of registering declarative native passes in `init()`.'
    },
    {
      id: 'm7-q14',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Pipeline', 'DX12', 'Vulkan'],
      prompt: 'Look at `docs/wiki/architecture/rendering.md:69-77` ("Skinned Indirect Instancing"). Enabling `skinned_instancing` reduced 1,024 identical skinned instances from 1,024 indirect commands down to **32 commands** (batches stop at wave boundaries), yet on an RTX 4080 SUPER GPU time stayed virtually identical (`3.224 ms` vs `3.221 ms`). Why?',
      options: [
        'Because `skinned_instancing` has a bug that disables GPU culling.',
        'Because reducing indirect command count only saves command-processor draw-launch overhead — it does NOT reduce animation evaluation, vertex skinning work, or pixel shading! When a workload is vertex/pixel-bound rather than draw-launch-bound, cutting command count alone barely moves total GPU time (which is why PE kept it opt-in and measured instead of guessing!).',
        'Because Vulkan ignores `instanceCount > 1`.',
        'Because 1,024 draws always take 3.2 ms on every GPU.'
      ],
      answer: 1,
      explanation: 'Essential GPU profiling wisdom! Always identify WHICH hardware unit is the bottleneck before assuming an optimization will improve FPS. Command-count reduction helps CPU submission or command-processor-bound micro-draws, NOT heavy skinned vertex + pixel shading. PE measured A/B with frozen poses on both Vulkan and DX12 and kept the option off by default rather than claiming a crowd-performance improvement from command reduction alone.',
      pseudocode: `1,024 skinned draws -> 32 instanced commands (32x fewer commands!)
BUT: total vertices skinned == same, total pixels shaded == same, animation work == same
Result: GPU time 3.224 ms -> 3.221 ms (pixel/vertex bound, NOT command-launch bound!)`,
      realCode: `// docs/wiki/architecture/rendering.md:75-77
// Profile the target scene before enabling it: batching reduces indirect command count, but does
// not reduce animation evaluation, vertex skinning or pixel work...
// A clean Release comparison on an RTX 4080 SUPER with 1,024 ... skinned instances at 2560x1369 found essentially
// unchanged GPU time: Vulkan 3.224 ms off / 3.221 ms on, DX12 3.174 ms off / 3.180 ms on.`,
      refs: [
        { file: 'docs/wiki/architecture/rendering.md', symbol: 'Skinned Indirect Instancing', line: 69 }
      ],
      aiTrap: 'AI enthusiastically proposes "batch/instance all draws for huge FPS gains!" without profiling whether the frame is actually draw-call bound vs pixel/bandwidth/vertex bound.'
    },
    {
      id: 'm7-q15',
      type: 'mcq',
      difficulty: 'deep',
      tags: ['Pipeline', 'DX12'],
      prompt: 'Look at `SceneRendererCore.cpp:130-142`: when toggling OpenPBR or the visibility buffer live, why does `SceneRendererCore::SyncOptionalRenderTargets` set `m_colorFormatChanged = true` (forcing full pipeline rebuilds, not just descriptor updates)?',
      options: [
        'Because `OpenPBR` changes the window width.',
        'Because enabling the visibility buffer or OpenPBR switches **shader variants** (the source comment: "The visibility target switches shader variants: Resize must rebuild pipelines, not only descriptors") — and shader bytecode is baked immutably into compiled graphics PSOs (`VkPipeline` / `ID3D12PipelineState`), so descriptors alone cannot swap it!',
        'Because `SceneRendererCore` cannot update descriptors without rebuilding pipelines.',
        'Because visibility buffers only work on WebGPU.'
      ],
      answer: 1,
      explanation: 'In both Vulkan and DX12, a Pipeline State Object (`PSO`) bakes shader bytecode, attachment formats (`colorFormats`, `depthFormat`), blend states, and depth compare ops immutably! Changing an attachment’s format (PE also sets `m_colorFormatChanged` when HDR is toggled, in `CreateRenderTargets`) or switching shader variants (OpenPBR, the visibility target) requires retiring/rebuilding PSOs (`m_colorFormatChanged = true`), whereas resizing an image of the SAME format only needs recreating the `Image`/`ImageView` + updating descriptors (and clearing classic `VkFramebuffer` cache).',
      pseudocode: `Resize (same format):      recreate Image/ImageView -> update Descriptors -> clear Framebuffer cache (keep PSOs!)
Format or #define change:  recreate Image/Shaders -> set m_colorFormatChanged=true -> rebuild PSOs!`,
      realCode: `// Phasma/Runtime/Code/Render/SceneRendererCore.cpp:130-142
// The visibility target switches shader variants: Resize must rebuild pipelines, not only descriptors.
if (m_openpbr != SceneUsesOpenPBR())
{
    SyncOpenPBREnvironment();
    m_openpbr = SceneUsesOpenPBR();
    m_colorFormatChanged = true;
}

if (m_visibilityBuffer != SceneUsesVisibilityBuffer())
{
    m_visibilityBuffer = SceneUsesVisibilityBuffer();
    m_colorFormatChanged = true;
}`,
      refs: [
        { file: 'Phasma/Runtime/Code/Render/SceneRendererCore.cpp', symbol: 'SceneRendererCore::SyncOptionalRenderTargets', line: 125 }
      ],
      aiTrap: 'AI switches a render target from `VK_FORMAT_R8G8B8A8_UNORM` to `VK_FORMAT_R16G16B16A16_SFLOAT` (HDR toggle) and only rebinds descriptors — causing Vulkan/DX12 validation errors because the cached PSO still expects the 8-bit format!'
    },
    {
      id: 'm7-q16',
      type: 'multi-select',
      difficulty: 'deep',
      tags: ['Pipeline', 'RenderGraph', 'Shaders'],
      prompt: 'Check ALL true statements about PhasmaEngine’s `SceneRenderGraph` and rendering architecture verified in live source:',
      options: [
        '`SSAO` and `GTAO` share `order = 400`, and `ForwardPlusLightCulling` and `VirtualShadowMap` share `order = 450` (same-column batched barriers).',
        '`LightOpaque` only declares reads on the shadow maps when `ShadowsActive` holds (`shadows` on, an active Scene Settings node, no virtual shadow maps — the same switches that enable `ShadowPass`), preventing `[RenderGraph]` read-before-writer warnings when shadows or the Scene Settings node are inactive.',
        '`LinesPass` runs at `order = 806` (AFTER `RayTracing` 800 and `OpenPBRForward` 805) so lines in front of glass draw over it while lines behind glass fail their depth test.',
        'PhasmaEngine uses a forward-lit opaque path when `forward_plus = true`.'
      ],
      answers: [0, 1, 2],
      explanation: 'Statement 4 is a deliberate trap straight from `docs/wiki/architecture/rendering.md:25`: `"Forward+" is tiled light culling for the deferred lighting passes; the engine has no forward-lit opaque path.` Statements 1, 2, and 3 can be read directly in `SceneRenderGraph.cpp` (the pass table and the Lines comment) and `LightPass.cpp` (`ShadowsActive`, `LightOpaquePass::DeclareInputs`)!',
      pseudocode: `PE RenderGraph facts:
  - Column 400: SSAO + GTAO | Column 450: ForwardPlusLightCulling + VirtualShadowMap
  - LightOpaquePass::DeclareInputs reads the shadow maps only when ShadowsActive held
  - LinesPass (806) runs after RayTracing (800) & OpenPBRForward (805)
  - "Forward+" in PE = 16x16 tiled light culling for DEFERRED LightPass!`,
      realCode: `// Phasma/Runtime/Code/Render/SceneRenderGraph.cpp:79-101
{SceneRenderGraphPassId::SSAO, 400, "SSAO", &SceneRenderGraphPassComponents::ssao},
{SceneRenderGraphPassId::GTAO, 400, "GTAO", &SceneRenderGraphPassComponents::gtao},
// ...
{SceneRenderGraphPassId::ForwardPlusLightCulling, 450, "ForwardPlusLightCulling",
 &SceneRenderGraphPassComponents::forwardPlusLightCulling},
{SceneRenderGraphPassId::VirtualShadowMap, 450, "VirtualShadowMap",
 &SceneRenderGraphPassComponents::virtualShadowMap},
// ...
{SceneRenderGraphPassId::OpenPBRForward, 805, "OpenPBRForward",
 &SceneRenderGraphPassComponents::openpbrForward},
// After Hybrid's transparent trace and the MaterialX forward pass, which both write glass over the viewport:
// a line in front of any glass draws over it, one behind it fails its depth (as behind legacy glass).
{SceneRenderGraphPassId::Lines, 806, "Lines", &SceneRenderGraphPassComponents::lines},
{SceneRenderGraphPassId::RayTracing, 800, "RayTracing", &SceneRenderGraphPassComponents::rayTracing},`,
      refs: [
        { file: 'Phasma/Runtime/Code/Render/SceneRenderGraph.cpp', symbol: 'kSceneRenderGraphPasses', line: 67 },
        { file: 'docs/wiki/architecture/rendering.md', symbol: '"Forward+" is tiled light culling (no forward-lit opaque path)', line: 25 }
      ],
      labLink: 'rg',
      aiTrap: 'AI reads `forward_plus = true` in settings and assumes the engine renders opaque meshes in a forward shading pass, writing broken shaders that try to sample lights directly in `GBufferPS`!'
    }
  ]
});
