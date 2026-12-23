#include "../Common/Structures.hlsl"

[[vk::push_constant]] ConstantBuffer<PerFrameData_Particle> pc;
[[vk::binding(0, 0)]] StructuredBuffer<Particle> particles;
[[vk::binding(1, 0)]] StructuredBuffer<ParticleEmitter> emitters;
[[vk::binding(2, 0)]] StructuredBuffer<uint> drawableIndices;

static const uint DRAW_COMPACTED = 0xffffffffu;

// ParticleEmitter::orientation; 0 faces the camera.
static const uint ORIENTATION_HORIZONTAL = 1u; // flat on XZ
static const uint ORIENTATION_VERTICAL = 2u;   // upright, turns around Y to the camera
static const uint ORIENTATION_VELOCITY = 3u;   // along the velocity, turned to the camera

struct ParticleDepthOutput
{
    float4 pos : SV_POSITION;
    float4 color : COLOR0;
    float2 uv : TEXCOORD0;
    nointerpolation float textureIndex : TEXCOORD1;
    float2 uv2 : TEXCOORD2;
    float blendFactor : TEXCOORD3;
    nointerpolation float4 depthParameters : TEXCOORD4;
    nointerpolation float2 depthJitter : TEXCOORD5;
};

// Half-size edges of the quad, in units of the particle size.
struct QuadAxes
{
    float3 right;
    float3 up;
};

float3 TowardCamera(float3 position)
{
    // Every orthographic view ray is parallel (ParticlePass marks that projection with a negative width).
    if (pc.cameraPosition.w < 0.0)
        return cross(pc.cameraRight.xyz, pc.cameraUp.xyz);

    return pc.cameraPosition.xyz - position;
}

// The horizontal edge that turns a quad standing on `up` to the camera.
float3 FacingRight(float3 up, float3 position)
{
    float3 right = cross(up, TowardCamera(position));
    float rightLength = length(right);

    // Looking straight along `up` leaves no such edge.
    return rightLength > 1e-6 ? right / rightLength : pc.cameraRight.xyz;
}

QuadAxes OrientedAxes(uint orientation, float3 velocity, float3 center)
{
    QuadAxes axes;
    axes.right = pc.cameraRight.xyz;
    axes.up = pc.cameraUp.xyz;

    if (orientation == ORIENTATION_HORIZONTAL)
    {
        axes.right = float3(1.0, 0.0, 0.0);
        axes.up = float3(0.0, 0.0, 1.0);
    }
    else if (orientation == ORIENTATION_VERTICAL)
    {
        axes.up = float3(0.0, 1.0, 0.0);
        axes.right = FacingRight(axes.up, center);
    }
    else if (orientation == ORIENTATION_VELOCITY && length(velocity) > 0.001)
    {
        axes.up = normalize(velocity);
        axes.right = FacingRight(axes.up, center);
    }

    return axes;
}

// A stretched burst stays camera-facing, even when its velocity points into the camera.
QuadAxes StretchAlongVelocity(QuadAxes axes, float3 velocity, float size, float stretch)
{
    float2 projected = float2(dot(velocity, pc.cameraRight.xyz), dot(velocity, pc.cameraUp.xyz));
    float projectedSpeed = length(projected);
    if (projectedSpeed <= 0.001)
        return axes;

    float2 axis = projected / projectedSpeed;
    float fullLength = clamp(length(velocity) * stretch, 2.0 * size, 16.0 * size);
    axes.right = pc.cameraRight.xyz * axis.y - pc.cameraUp.xyz * axis.x;
    axes.up = (pc.cameraRight.xyz * axis.x + pc.cameraUp.xyz * axis.y) * (fullLength / (2.0 * size));
    return axes;
}

float2 FlipbookUV(float2 uv, uint frame, uint rows, uint cols)
{
    return (uv + float2(frame % cols, frame / cols)) / float2(cols, rows);
}

ParticleDepthOutput mainVS(uint vertexID : SV_VertexID)
{
    ParticleDepthOutput output;
    output.pos = float4(0.0, 0.0, 0.0, 1.0);
    output.color = float4(0.0, 0.0, 0.0, 0.0);
    output.uv = float2(0.0, 0.0);
    output.uv2 = float2(0.0, 0.0);
    output.blendFactor = 0.0;
    output.textureIndex = 0.0;
    output.depthParameters = float4(pc.cameraPosition.w, pc.cameraUp.w, pc.cameraRight.w, 0.0);
    output.depthJitter = asfloat(pc.padding);

    uint quad = vertexID / 6u;
    uint particleIndex;
    if (pc.firstParticle == DRAW_COMPACTED)
        particleIndex = drawableIndices[quad];
    else
        particleIndex = pc.firstParticle + quad;

    Particle p = particles[particleIndex];
    float3 center = p.position.xyz;
    float3 velocity = p.velocity.xyz;
    float remainingLife = p.position.w;
    float size = p.velocity.w;
    uint emitterIndex = (uint)p.extra.x;
    if (remainingLife <= 0.0 || p.color.a <= 0.0 || size <= 0.0 || emitterIndex >= pc.emitterCount)
        return output;

    ParticleEmitter emitter = emitters[emitterIndex];
    QuadAxes axes = OrientedAxes(emitter.orientation, velocity, center);
    if (emitter.velocity.w > 0.0)
        axes = StretchAlongVelocity(axes, velocity, size, emitter.velocity.w);

    // Two triangles over corners 0 1 2 and 2 1 3: bit 0 is right, bit 1 is up.
    uint vertex = vertexID % 6u;
    uint cornerIndex = vertex < 3u ? vertex : (vertex == 3u ? 2u : (vertex == 4u ? 1u : 3u));
    float2 corner = float2(cornerIndex & 1u, cornerIndex >> 1u);
    float2 offset = corner * 2.0 - 1.0;
    float3 position = center + (axes.right * offset.x + axes.up * offset.y) * size;

    output.uv = float2(1.0 - corner.x, corner.y);
    output.uv2 = output.uv;

    uint rows = (uint)max(emitter.animation.x, 1.0);
    uint cols = (uint)max(emitter.animation.y, 1.0);
    uint frameCount = rows * cols;
    if (frameCount > 1u)
    {
        float maxLife = max(p.extra.y, 0.0001);
        float timeAlive = max(maxLife - remainingLife, 0.0);
        float loopsPerSecond = emitter.animation.z;
        float framePosition = timeAlive * loopsPerSecond * float(frameCount);
        uint frame = (uint)framePosition % frameCount;

        output.uv2 = FlipbookUV(output.uv, (frame + 1u) % frameCount, rows, cols);
        output.uv = FlipbookUV(output.uv, frame, rows, cols);

        bool interpolate = emitter.animation.w > 0.0;
        output.blendFactor = interpolate ? frac(framePosition) : 0.0;
    }

    output.pos = ApplyViewportYConvention(mul(float4(position, 1.0), pc.viewProjection));
    output.color = p.color;
    output.textureIndex = float(emitter.textureIndex);
    return output;
}
