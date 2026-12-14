#ifndef STRUCTURES_H_
#define STRUCTURES_H_

// ------------ Push constants -------------
struct PushConstants_DepthPass
{
    uint jointsCount;
    float padding0;
    float padding1;
    float padding2;
    // Common/Cutaway.hlsl's PeCutaway, flat: push constants hold no nested struct on every backend.
    float4 cutawayA;
    float4 cutawayB;
    float4 cutawayParams;
};

struct PushConstants_OpenPBRMask
{
    uint jointsCount;
    uint verticesOffset;
    uint moduleIndex;
    uint shape; // the module's slot in its shape group (GetOpenPBRShapeSlot)
    float4 cameraPosition;
#ifdef PE_MASK_SHADOW
    float4x4 lightViewProjection;
#else
    float4 cutawayA;
    float4 cutawayB;
    float4 cutawayParams;
    float4 padding;
#endif
};

struct PushConstants_f2
{
    float2 values;
};

struct PushConstants_MotionBlur
{
    float oneOverDelta;
    float strength;
    int samples;
    float blend; // volume blend factor (0..1): lerp the blurred result back toward the sharp input
    float4x4 skyReprojection;
};

struct PushConstants_Shadows
{
    float4x4 vp;
    uint jointsCount;
};

struct PushConstants_AABB
{
    float2 projJitter;
    uint meshDataOffset;
    uint color;
};

struct PushConstants_Grid
{
    float2 projJitter;
    float2 padding;
};

struct PushConstants_ProbeGizmos
{
    float2 projJitter;
    float2 invDisplaySize;
    uint mode;    // 0: world probes (ProbeVolume.hlsl), 1: screen probes (ScreenProbePass)
    uint tilesX;  // screen probe images' width
    float radius; // world probes: fraction of the cascade spacing; screen probes: fraction of the view distance
    float padding;
};

struct PushConstants_SelectionOutline
{
    float4 color;
    // x/y = mask texel size, z = solid thickness px, w = inner fade px.
    float4 params0;
    // x = outer fade px, y/z/w unused.
    float4 params1;
};

struct PushConstants_Additive
{
    float4 baseColorFactor;
    float4 emissiveFactor;
    uint meshDataOffset;
    uint baseColorTexIdx;
    uint linearColor;
    uint pad0;
};

struct PushConstants_Bloom
{
    float range;
    float strength;
};

struct PushConstants_Bloom_Combine
{
    float strength;
    float blend; // volume blend factor (0..1): scales the bloom contribution added to the scene
};

struct PushConstants_ColorGrading
{
    float4 lift;
    float4 gamma;
    float4 gain;
    float saturation;
    float contrast;
    float intensity;
    float blend;    // volume blend factor (0..1): lerp the graded result back toward the input
    float use_mask; // 1 = scale effect strength per pixel by the Mask texture's red channel
    // Scalar tail pad (not float3: scalars pack identically under DX cbuffer and SPIR-V rules).
    float pad0;
    float pad1;
    float pad2;
};

#ifdef SHADOWMAP_CASCADES
struct PushConstants_Lighting
{
    uint num_point_lights;
    uint num_spot_lights;
    uint num_area_lights;
    uint shadow_tint; // dword 3: ShadowPass drew Transmission casters into the tint maps this frame
    float2 framebufferSize;
    uint passType;
    float4 max_cascade_dist;
    float4 cascade_texel_size_world;
    float shadow_distance;
    float shadow_fade_distance;
    float shadow_normal_bias;
    float shadow_filter_radius;
    uint shadow_debug_mode;
#ifdef PE_OPENPBR_SHADE
    uint vertices_offset; // material pass 2 only: Scene::GetVerticesOffset()
    uint env_samples;     // dword 22: OpenPBR filtered importance samples
    uint module_index;    // dword 23: the runtime OpenPBR module this dispatch shades
    uint bins_count;      // dword 24: byte offset of the module's tile count in pe_bins (MaterialClassify)
    uint bins_tiles;      // dword 25: byte offset of the module's tiles in pe_bins
    uint shape;           // dword 26: the module's slot in its shape group (GetOpenPBRShapeSlot)
#endif
#ifdef PE_OPENPBR_FORWARD
    uint env_samples; // dword 21: OpenPBR filtered importance samples
    uint jointsCount; // dword 22: GBufferVS's joint count (OpenPBRForwardPass)
    uint shape;       // dword 23: the module's slot in its shape group; also keeps the jitters 8-byte aligned
    float2 projJitter;     // dwords 24-25: TAA jitter, removed from the velocity as GBufferPS does
    float2 prevProjJitter; // dwords 26-27: last frame's
    uint depth_only;       // dword 28: 1 for the depth draw before each shading draw, 2 for depth of field only
#endif
};
#endif

struct PushConstants_GBuffer
{
    uint jointsCount;
    float terrainTexScale; // metres per triplanar tile for the terrain pass (0 elsewhere, unused)
    float2 projJitter;
    float2 prevProjJitter;
    uint passType;
    uint linearColor; // linear_color: decode authored colours, store albedo sRGB-encoded
    uint openpbrForward; // transparent pass: skip MaterialX meshes the forward pass shades (OpenPBR effective)
};

struct PushConstants_RayTracing
{
    uint num_point_lights;
    uint num_spot_lights;
    uint num_area_lights;
    uint jointsCount;
};

struct Mesh_Constants
{
    float alphaCut;
    float baseColorAlpha;
    uint meshDataOffset;
    uint textureMask;
    uint materialId;
    int meshImageIndex[5];
    uint materialByteOffset;
    uint editorFlags; // 128: MaterialX alpha-blend/transmission mesh (PE_EDITOR_FLAG_MATERIALX_FORWARD); 256: no shadow; 512: cutaway; 1024: base-color has zero alpha; 2048: quantized cluster vertices
    uint renderType;
    float aabbMinX;
    float aabbMinY;
    float aabbMinZ;
    float aabbMaxX;
    float aabbMaxY;
    float aabbMaxZ;
    // Discrete LOD index ranges (byte-identical to the CPU Mesh_Constants in MeshConstants.h).
    uint lodCount;
    uint lodIndexOffset[4];
    uint lodIndexCount[4];
    uint lodShift;       // per-mesh additive LOD level offset (see Mesh::lodShift)
    uint lodMeshEnabled; // 0 = this mesh ignores LOD (always full detail)
    float lodMeshBias;   // per-mesh camera-distance multiplier (see Mesh::lodBias)
    uint clusterBvhRootOffset;
    uint clusterBvhRootCount;
    int clusterVertexDelta;
    float wpoAmplitude;
    float wpoFrequency;
    float wpoSpeed;
    uint wpoMode;
};

struct MaterialGpuData
{
    float4 baseColorFactor;
    float4 emissiveTransmission; // .xyz = emissive, .w = transmissionFactor
    float4 pbrParams;            // .x = metallic, .y = roughness, .z = alphaCutoff, .w = occlusionStrength
    float4 transmissionVolume;   // .x = thicknessFactor, .y = attenuationDistance, .z = ior, .w = raw uint OpenPBR module index (runtime byte record only)
    float4 attenuationColor;     // .xyz = attenuationColor, .w = nightEmissive
    float4 shadowTransmittance;  // .rgb = light a sun shadow keeps through one surface of a Transmission mesh
};

// -----------------------------------------

// ------------ Vertex structs -------------
static const uint SPRITE_FRAME_BLEND_MARKER = 0x53505254u; // "SPRT"

struct VS_INPUT_Position
{
    float3 position : POSITION;
};

struct VS_INPUT_Depth
{
    float3 position : POSITION;
    float2 uv : TEXCOORD0;
    uint4 joints : BLENDINDICES;
    float4 weights : BLENDWEIGHT;
    uint id : PE_DRAW_ID;
#ifdef VISIBILITY
    uint vertexId : SV_VertexID;
#endif
};

struct VS_INPUT_Gbuffer
{
    float3 position : POSITION;
    float2 texCoord : TEXCOORD;
    float3 normal : NORMAL;
    float4 tangent : TANGENT;
    float4 color : COLOR;
    uint4 joints : BLENDINDICES;
    float4 weights : BLENDWEIGHT;
    uint id : PE_DRAW_ID;
#ifdef PE_DEFORMED_VERTEX
    uint vertexId : SV_VertexID;
#endif
};

float4 ApplyViewportYConvention(float4 position)
{
#if defined(PE_DX12)
    position.y = -position.y;
#endif
    return position;
}

struct VS_OUTPUT_Position
{
    float4 position : SV_POSITION;
};

struct VS_OUTPUT_Position_Uv
{
    float2 uv : TEXCOORD0;
#ifdef PE_SHADOW_TINT
    nointerpolation float3 transmittance : TEXCOORD2;
#endif
    float4 position : SV_POSITION;
};

struct VS_OUTPUT_Position_Uv_ID
{
    float2 uv : TEXCOORD0;
    float alphaFactor : TEXCOORD1;
    nointerpolation uint id : TEXCOORD2;
    float2 nextUv : TEXCOORD3;
    float spriteBlend : TEXCOORD4;
#ifdef VISIBILITY
    nointerpolation uint vertexId : TEXCOORD5;
    nointerpolation uint visEligible : TEXCOORD6;
#endif
    float4 position : SV_POSITION;
};

struct VS_OUTPUT_OpenPBRMask
{
    float4 position : SV_POSITION;
    float3 worldPosition : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float4 tangent : TEXCOORD2;
    float4 color : COLOR0;
    float2 uv : TEXCOORD3;
    float2 nextUv : TEXCOORD4;
    nointerpolation float spriteBlend : TEXCOORD5;
    nointerpolation uint id : TEXCOORD6;
    nointerpolation uint vertexId : TEXCOORD7;
    nointerpolation uint maskEligible : TEXCOORD8;
};

struct VS_OUTPUT_Gbuffer
{
    float2 uv : TEXCOORD0;
    float3 normal : NORMAL;
    float4 tangent : TEXCOORD4;
    float4 color : COLOR;
    float4 positionCS : POSITION0;
    float4 prevPositionCS : POSITION1;
    float4 positionWS : POSITION2;
    nointerpolation uint id : TEXCOORD5;
    float2 nextUv : TEXCOORD6;
    float spriteBlend : TEXCOORD7;
#if defined(PE_DEFORMED_VERTEX) || defined(GBUFFER_GENERATED_MASK)
    nointerpolation uint maskEligible : TEXCOORD8;
#endif
#ifdef PE_OPENPBR_FORWARD
    nointerpolation float2 uvVertex : TEXCOORD9; // per-vertex UVs for the forward pass's UV-winding tangent sign
#endif
    float4 position : SV_POSITION;
};

struct VS_OUTPUT_AABB
{
    float4 color : TEXCOORD0;
    float4 position : SV_POSITION;
};
// -----------------------------------------

// ------------- Pixel structs -------------
struct PS_INPUT_Gbuffer
{
    float2 uv : TEXCOORD0;
    float3 normal : NORMAL;
    float4 tangent : TEXCOORD4;
    float4 color : COLOR;
    float4 positionCS : POSITION0;
    float4 prevPositionCS : POSITION1;
    float4 positionWS : POSITION2;
    nointerpolation uint id : TEXCOORD5;
    float2 nextUv : TEXCOORD6;
    float spriteBlend : TEXCOORD7;
#if defined(PE_DEFORMED_VERTEX) || defined(GBUFFER_GENERATED_MASK)
    nointerpolation uint maskEligible : TEXCOORD8;
#endif
};

struct PS_INPUT_Position_Uv
{
    float2 uv : TEXCOORD0;
    float4 position : SV_POSITION;
};

struct PS_INPUT_Position_Uv_ID
{
    float2 uv : TEXCOORD0;
    float alphaFactor : TEXCOORD1;
    nointerpolation uint id : TEXCOORD2;
    float2 nextUv : TEXCOORD3;
    float spriteBlend : TEXCOORD4;
#ifdef VISIBILITY
    nointerpolation uint vertexId : TEXCOORD5;
    nointerpolation uint visEligible : TEXCOORD6;
#endif
    float4 position : SV_POSITION;
};

struct PS_INPUT_UV
{
    float2 uv : TEXCOORD0;
};

struct PS_INPUT_Color
{
    float4 color : TEXCOORD0;
};

// The transparent G-buffer passes alpha-blend every target, and WebGPU rejects a blend that reads source alpha from
// an output without one, so the web profile's velocity carries the alpha it blends with (as MaterialForwardMain's).
// ponytail: elsewhere velocity stays float2 and its blend alpha is undefined; use the float4 form there too if the
// transparent passes' velocity ever needs to be exact.
#ifdef PE_WEB_PROFILE
#define GBUFFER_VELOCITY_TYPE float4
#define GBufferVelocity(velocity, alpha) float4(velocity, 0.0, alpha)
#else
#define GBUFFER_VELOCITY_TYPE float2
#define GBufferVelocity(velocity, alpha) (velocity)
#endif

struct PS_OUTPUT_Gbuffer
{
    float4 normal : SV_TARGET0;
    float4 albedo : SV_TARGET1;
    float4 metRough : SV_TARGET2;
#ifdef GBUFFER_NO_VELOCITY
    float4 emissive : SV_TARGET3;
    float transparency : SV_TARGET4;
#ifdef GBUFFER_VISIBILITY
    uint4 visibility : SV_TARGET5;
#endif
#else
    GBUFFER_VELOCITY_TYPE velocity : SV_TARGET3;
    float4 emissive : SV_TARGET4;
    float transparency : SV_TARGET5;
#ifdef GBUFFER_VISIBILITY
    uint4 visibility : SV_TARGET6;
#endif
#endif
};

struct PS_OUTPUT_Color
{
    float4 color : SV_Target0;
};
// -----------------------------------------

// --------------- Lights ------------------
struct DirectionalLight
{
    float4 color; // .a is the intensity
    float4 position;
    float4 rotation; // quaternion
};

struct PointLight
{
    float4 color;    // .w = intensity
    float4 position; // .w = radius
};

struct SpotLight
{
    float4 color;    // .w = intensity
    float4 position; // .w = range
    float4 rotation; // quaternion
    float4 params;   // .x = angle, .y = falloff
};

struct AreaLight
{
    float4 color;    // .w = intensity
    float4 position; // .w = range
    float4 rotation; // quaternion
    float4 size;     // .x = width, .y = height
};
// -----------------------------------------
struct Particle
{
    float4 position; // w: life
    float4 velocity; // w: size
    float4 color;
    float4 extra; // x: textureIndex
};

struct ParticleEmitter
{
    float4 position;   // xyz: position
    float4 velocity;   // xyz: base velocity direction
    float4 colorStart; // rgba: start color
    float4 colorEnd;   // rgba: end color
    float4 sizeLife;   // x: sizeStart, y: sizeEnd, z: lifeMin, w: lifeMax
    float4 physics;    // x: spawnRate, y: spawnRadius, z: noiseStrength, w: drag
    float4 gravity;    // xyz: gravity vector
    float4 animation;  // x: rows, y: cols, z: speed (multi), w: unused
    uint textureIndex;
    uint count;
    uint offset;
    uint orientation; // 0: Billboard, 1: Horizontal, 2: Vertical, 3: Velocity
};

// -----------------------------------------
struct PushConstants_Particle
{
    float4 cameraPosition;
    float4 cameraForward;
    float deltaTime;
    uint particleCount;
    float totalTime;
    uint emitterCount;
};

struct PerFrameData_Particle
{
    float4x4 viewProjection;
    float4 cameraRight;
    float4 cameraUp;
    float4 cameraPosition;
    uint firstParticle;
    uint emitterCount;
    uint2 padding;
};

struct VS_OUTPUT_Particle
{
    float4 pos : SV_POSITION;
    float4 color : COLOR0;
    float2 uv : TEXCOORD0;
    nointerpolation float textureIndex : TEXCOORD1;
    float2 uv2 : TEXCOORD2;
    float blendFactor : TEXCOORD3;
};

struct PS_INPUT_Particle
{
    float4 pos : SV_POSITION;
    float4 color : COLOR0;
    float2 uv : TEXCOORD0;
    nointerpolation float textureIndex : TEXCOORD1;
    float2 uv2 : TEXCOORD2;
    float blendFactor : TEXCOORD3;
};

struct PS_OUTPUT_Particle
{
    float4 color : SV_Target0;
};

#endif // STRUCTURES_H_
