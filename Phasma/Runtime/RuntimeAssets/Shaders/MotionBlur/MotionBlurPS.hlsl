#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

struct PushConstants
{
    float oneOverDelta;
    float strength;
    int samples;
    float blend; // volume blend factor (0..1): lerp the blurred result back toward the sharp input
    float4x4 skyReprojection;
    float2 jitter; // uv offset of the depth and velocity targets; the TAA resolve removed it from the colour
};

[[vk::push_constant]] ConstantBuffer<PushConstants> pc;

TexSamplerDecl(0, 0, frameTex)
TexSamplerDecl(1, 0, depthTex)
TexSamplerDecl(2, 0, velocityTex)
[[vk::binding(3, 0)]] Texture2D<float4> motionTiles;

static const float REFERENCE_FRAME_TIME = 1.0 / 60.0; // the blur keeps its 60 fps length at any frame rate
static const int TILE_SIZE = 64;                      // MotionTilesCS.hlsl
static const int TILE_SEARCH_SAMPLES = 16;            // MotionBlurPass.cpp builds the tiles from this sample count up
static const int TILE_SEARCH_RADIUS = 1;              // a wider search costs a quarter of the pass, even in a still scene
static const float MAX_BLUR_SCREENS = 0.05;           // longest blur, in screen widths

// Set once per pixel in mainPS.
static float2 texelSize;  // display texel, the grid of frameTex
static float2 depthTexel; // render texel, the grid of depthTex and velocityTex
static float2 uvMin;
static float2 uvMax;
static float shutterScale; // motion of one frame -> motion of the exposure

float2 ClampRender(float2 uv)
{
    return clamp(uv, 0.5f * depthTexel, 1.0f - 0.5f * depthTexel);
}

float SceneDepth(float2 uv)
{
    return DepthAt(depthTex, sampler_depthTex, ClampRender(uv + pc.jitter));
}

float3 SceneColor(float2 uv)
{
    return frameTex.SampleLevel(sampler_frameTex, uv, 0).rgb;
}

float PixelLength(float2 motion)
{
    return length(motion * shutterScale / texelSize);
}

// Shorten a motion whose blur would outrun the tile search: it would end in a hard edge at a tile boundary.
// ponytail: past 2560 render pixels across, the search is the shorter limit. Bigger tiles there would lift it.
float2 LimitMotion(float2 motion)
{
    const float pixels = PixelLength(motion);
    const float searchedScreens = 2.0f * float(TILE_SEARCH_RADIUS * TILE_SIZE) * depthTexel.x;
    const float maxPixels = min(MAX_BLUR_SCREENS, searchedScreens) / texelSize.x;
    return pixels > maxPixels ? motion * (maxPixels / pixels) : motion;
}

// Motion of the surface at uv over one frame, in uv.
float2 MotionAt(float2 uv)
{
    return LimitMotion(velocityTex.SampleLevel(sampler_velocityTex, ClampRender(uv + pc.jitter), 0).xy * 0.5f);
}

float2 RenderTexelCentre(float2 uv)
{
    return (floor((uv + pc.jitter) / depthTexel) + 0.5f) * depthTexel - pc.jitter;
}

float2 ClampDisplay(float2 uv)
{
    return clamp(uv, uvMin, uvMax);
}

bool OutsideScreen(float2 uv)
{
    return any(uv <= 0.0f) || any(uv >= 1.0f);
}

// Reverse Z: a larger depth is nearer.
bool IsNearer(float candidateDepth, float depth)
{
    return candidateDepth > depth * 1.02f;
}

float2 Perpendicular(float2 v)
{
    return float2(-v.y, v.x);
}

bool IsTransverse(float2 v, float2 axis)
{
    return abs(dot(v, axis)) < abs(dot(v, Perpendicular(axis)));
}

// The maximum velocity represents a tile, not just the winning lane.
float2 NeighborMotion(float2 uv, float depth, float2 axis, out float2 alternate)
{
    uint width, height;
    velocityTex.GetDimensions(width, height);
    float2 resolution = float2(width, height);
    float2 pixel = (uv + pc.jitter) * resolution;
    int2 tile = int2(pixel) / TILE_SIZE;
    int2 last = (int2(width, height) - 1) / TILE_SIZE;
    float2 best[2] = {float2(0.0f, 0.0f), float2(0.0f, 0.0f)};
    float2 bestScore = 0.0f;
    const int lanes = 2;
    const int slots = (2 * TILE_SEARCH_RADIUS + 1) * lanes;
    for (int y = -TILE_SEARCH_RADIUS; y <= TILE_SEARCH_RADIUS; ++y)
    {
        for (int slot = 0; slot < slots; ++slot)
        {
            int lane = slot % lanes;
            int2 at = tile + int2(slot / lanes - TILE_SEARCH_RADIUS, y);
            if (any(at < 0) || any(at > last))
                continue;

            int2 address = int2(at.x * lanes + lane, at.y);
            float4 candidate = motionTiles.Load(int3(address, 0));
            if (PixelLength(candidate.xy) <= 1.0f)
                continue;

            candidate.xy = LimitMotion(candidate.xy);
            float2 sweep = candidate.xy * shutterScale / texelSize;
            float speed2 = dot(sweep, sweep);
            if (speed2 <= bestScore[lane])
                continue;

            if (abs(dot(sweep, axis)) > abs(dot(sweep, Perpendicular(axis))))
                continue;

            // Bound the swept tile in velocity pixels. The gather checks actual tap depth and motion.
            float2 delta = abs(pixel - (float2(at) * 64.0 + 32.0));
            float2 reach = 32.0 + abs(candidate.xy * shutterScale) * resolution * 0.5;

            // RGBA16F preserves local pixel offsets exactly, unlike high-resolution UVs.
            candidate.zw = (float2(at) * 64.0 + candidate.zw + 0.5) / resolution - pc.jitter;
            if (any(delta > reach) || !IsNearer(SceneDepth(candidate.zw), depth))
                continue;

            // Prefer a crossing trajectory over a faster, distant perpendicular flow.
            float2 separation = (candidate.zw - uv) / texelSize;
            float phase = clamp(dot(separation, sweep) / speed2, -0.5, 0.5);
            float2 miss = separation - sweep * phase;
            float score = speed2 / (1.0 + dot(miss, miss) / 4096.0);
            if (score <= bestScore[lane])
                continue;

            bestScore[lane] = score;
            best[lane] = candidate.xy;
        }
    }

    int winner = bestScore.y > bestScore.x ? 1 : 0;
    alternate = best[1 - winner];
    return best[winner];
}

// A nearer object can enter the exposure perpendicular to the centre trajectory.
// The tile only nominates an axis. Confirm each hit against the actual surface flow.
float4 CrossingCoverage(float2 uv,
                        float depth,
                        float2 crossing,
                        float2 edge)
{
    float4 layer = 0.0f;
    int count = 2 * min(clamp(pc.samples, 1, 32), int(ceil(length(crossing / texelSize) * 0.5f)));
    float stepSize = 1.0f / count;
    for (int j = 0; j < count; ++j)
    {
        float t = (float(j) + 0.5f) * stepSize - 0.5f;
        float2 pos = uv + crossing * t;
        if (OutsideScreen(pos))
            continue;

        float2 cell = RenderTexelCentre(pos);
        float coverage = 1.0f;
        if (!IsNearer(SceneDepth(cell), depth))
        {
            if (all(edge == 0.0f))
                continue;

            // The outer half of the bilinear pixel footprint integrates to 1/8
            // on the adjacent texel. Only follow the confirmed crossing edge.
            cell += edge;
            if (OutsideScreen(cell))
                continue;

            if (!IsNearer(SceneDepth(cell), depth))
                continue;

            pos += edge;
            coverage = 0.125f;
        }

        float2 motion = MotionAt(cell) * shutterScale;
        float2 miss = (crossing - motion) * t / texelSize;
        if (dot(miss, miss) > 0.25f)
            continue;

        float4 color = frameTex.SampleLevel(sampler_frameTex, pos, 0);
        if (color.a >= 0.001f)
            layer += float4(color.rgb, 1.0f) * coverage * (1.0f - abs(t) * 2.0f);
    }

    return layer * (2.0f * stepSize);
}

bool TouchesCrossing(float2 cell, float2 side, float depth, float2 direction)
{
    float2 neighbor = cell + side;
    if (!IsNearer(SceneDepth(neighbor), depth))
    {
        neighbor = cell - side;
        if (!IsNearer(SceneDepth(neighbor), depth))
            return false;
    }

    return IsTransverse(MotionAt(neighbor) / depthTexel, direction);
}

// A receding foreground can hide a section of the gathered surface. Only reconstruct
// from the exposed end of its sweep if the recovered flow reaches this pixel in time.
void ResolveCrossingTap(float2 cell, float tapDepth, float minDepth, float2 direction, float2 normal,
                        bool exposed, bool borrow, float2 velocity, float offset, float4 sharp,
                        inout float2 sweep, inout float4 color, inout float4 revealed)
{
    float2 surface = RenderTexelCentre(cell);
    float2 motion = MotionAt(surface) * shutterScale;
    float2 local = motion / texelSize;
    if (!IsTransverse(local, direction))
    {
        // An incoming borrowed tap may straddle a transverse edge. Trust its texel only
        // if that surface reaches the display pixel at this shutter time.
        float2 delta = (motion - velocity) * offset / texelSize;
        bool incoming = borrow && offset > 0.0f && dot(local, direction) > 0.0f;
        bool reaches = incoming && dot(delta, delta) <= 0.25f;

        // Reverse Z: a nearer contribution raises filtered depth. A farther one
        // is the edge of the moving cap itself, not a hidden source.
        float ownerDepth = SceneDepth(surface);
        bool straddles = reaches && ownerDepth > minDepth && tapDepth > ownerDepth;

        float2 stepUV = normal * sign(dot(sweep, normal)) * depthTexel;
        float2 neighbor = surface - stepUV;
        if (straddles || IsNearer(SceneDepth(neighbor), tapDepth))
        {
            sweep = local;

            // The receding owner can still contain the transverse cap in reconstructed colour.
            if (borrow && offset < 0.0f)
            {
                float2 inside = ClampDisplay(surface + stepUV * 2.0f);
                if (abs(SceneDepth(inside) - ownerDepth) <= ownerDepth * 0.02f)
                    surface = inside;
            }

            color = frameTex.SampleLevel(sampler_frameTex, surface, 0);

            // Scaled reconstruction already mixes adjacent render texels. Only restore uncovered
            // receiver weight when the display and motion samples share a grid.
            if (straddles && all(depthTexel == texelSize))
            {
                float gap = saturate(dot(abs(cell - surface) / texelSize, abs(normal)));
                color.rgb = lerp(color.rgb, sharp.rgb, gap);
            }
        }

        return;
    }

    // Four bisections resolve 1/16 of a half shutter without a linear depth walk.
    float low = 0.0f;
    float high = 1.0f;
    float2 cap = motion * 0.5f;

    // Outside the crossing, a reverse sweep can reveal the stationary background.
    float2 endpoint = cell - sweep * texelSize * 0.5f;
    bool reverseCap = exposed && offset < 0.0f && all(saturate(endpoint) == endpoint);
    float endDepth = reverseCap ? SceneDepth(endpoint) : minDepth;
    reverseCap = endDepth < minDepth;
    if (reverseCap)
    {
        cap = -cap;
        tapDepth = SceneDepth(surface);
    }

    for (int k = 0; k < 4; ++k)
    {
        float mid = (low + high) * 0.5f;
        float2 at = RenderTexelCentre(surface + cap * mid);
        if (OutsideScreen(at))
        {
            high = mid;
            continue;
        }

        if (SceneDepth(at) < tapDepth * 0.98f)
            high = mid;
        else
            low = mid;
    }

    // A receding borrowed sample can still filter the occluder at the boundary.
    // Keep the reveal at least a quarter sweep from the tap while it straddles the cap.
    float inset = 0.0625f;
    if (borrow && offset < 0.0f)
        inset = max(inset, 0.25f - high);

    float2 reveal = surface + cap * (high + inset);
    if (high == 1.0f || OutsideScreen(reveal))
        return;

    float2 centre = RenderTexelCentre(reveal);
    float behind = SceneDepth(centre);
    if (reverseCap)
    {
        if (behind < minDepth && abs(endDepth - behind) <= behind * 0.02f)
        {
            float2 back = MotionAt(centre) * shutterScale;
            if (length(back / texelSize) <= 1.0f)
            {
                // Remaining integral of the triangular half-shutter. Keep the cap's rejection footprint.
                float remaining = 1.0f - high;
                float weight = remaining * remaining * (1.0f - abs(offset) * 2.0f);
                // Approximate half a rejected neighbour, weighted by the same exposed fraction.
                weight *= 1.0f + 0.5f * remaining * remaining;
                float3 uncovered = SceneColor(reveal);
                revealed = float4(uncovered, 1.0f) * weight;
            }
        }

        return;
    }

    if (behind <= minDepth || behind >= tapDepth * 0.98f)
        return;

    float2 flow = MotionAt(centre) * shutterScale;
    float2 error = (flow - velocity) * offset / texelSize;
    if (dot(error, error) > 0.25f || dot(flow, velocity) <= 0.0f)
        return;

    sweep = flow / texelSize;
    color = frameTex.SampleLevel(sampler_frameTex, reveal, 0);
    color.rgb = lerp(color.rgb, sharp.rgb, smoothstep(0.0f, 1.0f, high));
}

// The surface a pixel shows, its motion and the nearer surface beside it.
struct Receiver
{
    float2 uv;
    float2 depthUv; // its render texel: depth and motion must come from one surface
    float depth;    // 0 is the sky
    float2 velocity;

    float foregroundDepth; // 0 without a nearer neighbour
    float2 backgroundUv;   // stationary surface behind that neighbour, or uv
    float2 edge;           // offset to a neighbour that crosses the receiver's path

    bool axialCrossing; // the neighbour recedes along its own path
    float2 capSample;   // the first texel it uncovers
    float capWeight;

    bool borrow; // integrates the motion of a nearer surface that sweeps over it
    bool endcap; // sits at the actual end of that sweep
    float2 alternate; // the second candidate motion
};

// The tap layout along the exposure, in display pixels unless it says uv.
struct Path
{
    float2 velocity; // uv
    float lengthPixels;
    float2 direction;
    float2 normal;
    float2 side;   // uv, one render texel along the normal
    float2 along;  // uv, footprint of one tap
    float2 across; // uv
    int taps;
    bool wideGather;       // taps are more than a pixel apart
    bool silhouette;       // a farther surface touches the receiver's side
    bool checkFootprint;   // a crossing was nominated but never covers the pixel
    bool borrowedCrossing; // the alternate motion crosses the borrowed one
};

struct Exposure
{
    float4 sum;
    float4 previousBackground;
    int skipTap;
    bool foregroundHit;
};

// A crossing occluder must not redirect the centre surface along its own path.
void SeparateFromForeground(inout Receiver receiver, float2 nearestUv, float nearest, int sampleBudget)
{
    const float2 velocity = receiver.velocity;
    const float2 own = MotionAt(receiver.depthUv);
    const float2 delta = nearestUv - receiver.depthUv;
    receiver.foregroundDepth = nearest;

    if (sampleBudget >= TILE_SEARCH_SAMPLES && PixelLength(own) <= 1.0f)
        receiver.backgroundUv = ClampDisplay(receiver.depthUv - delta);

    // A reconstructed pixel can still contain the static foreground. Keep its
    // depth with its flow so a tile behind it cannot replace that coverage.
    const bool upscaled = any(depthTexel > texelSize);
    if (upscaled && PixelLength(velocity) <= 1.0f)
    {
        // A trailing edge moving into the occluder must still integrate its own shutter.
        if (dot(own, delta) < 0.0f && PixelLength(own) > 1.0f)
            receiver.velocity = own;
        else
            receiver.depth = nearest;

        return;
    }

    if (!IsTransverse(own, velocity))
        return;

    // Keep the centre path behind a receding cap. At the advancing cap, dilation
    // still covers the incoming surface; compositing it again would double its rim.
    // Only a transverse neighbour supplies the extra edge footprint.
    const float2 flow = normalize(velocity / depthTexel);
    const float2 axial = round(flow * dot(delta / depthTexel, flow));
    const float2 cap = ClampDisplay(receiver.depthUv + axial * depthTexel);
    if (!IsNearer(SceneDepth(cap), receiver.depth))
    {
        receiver.edge = delta;
        receiver.velocity = own;
        return;
    }

    const bool recedes = dot(delta, velocity) < 0.0f;
    if (recedes && sampleBudget >= TILE_SEARCH_SAMPLES && PixelLength(own) > float(sampleBudget))
    {
        // Blend the exposed half of the shutter toward the first uncovered texel.
        receiver.axialCrossing = true;
        receiver.capSample = ClampDisplay(receiver.uv + flow * depthTexel);
        receiver.capWeight = saturate(0.5f - dot((receiver.uv - receiver.depthUv) / depthTexel, flow));
        receiver.velocity = own;
    }
}

Receiver FindReceiver(float2 uv, int sampleBudget)
{
    Receiver receiver;
    receiver.uv = uv;
    receiver.depthUv = RenderTexelCentre(uv);
    receiver.depth = SceneDepth(receiver.depthUv);
    receiver.velocity = 0.0f;
    receiver.foregroundDepth = 0.0f;
    receiver.backgroundUv = uv;
    receiver.edge = 0.0f;
    receiver.axialCrossing = false;
    receiver.capSample = uv;
    receiver.capWeight = 0.0f;
    receiver.borrow = false;
    receiver.endcap = false;
    receiver.alternate = 0.0f;

    if (receiver.depth == 0.0f)
    {
        const float2 ndc = UvToNdc(uv);
        const float4 previous = mul(float4(ndc, 0.0f, 1.0f), pc.skyReprojection);
        if (previous.w > FLT_EPSILON)
            receiver.velocity = LimitMotion((previous.xy / previous.w - ndc) * 0.5f);

        return receiver;
    }

    float2 nearestUv;
    const float nearest = DilateDepth3X3_UV(depthTex, sampler_depthTex, receiver.depthUv + pc.jitter, nearestUv);
    nearestUv -= pc.jitter;
    receiver.velocity = MotionAt(nearestUv);
    if (IsNearer(nearest, receiver.depth))
        SeparateFromForeground(receiver, nearestUv, nearest, sampleBudget);

    return receiver;
}

// Preserve the actual end of a sweep when a faster tile winner moves across it.
bool IsSweepEnd(Receiver receiver, float2 candidate)
{
    const float2 velocity = receiver.velocity;
    const float2 at = ClampDisplay(receiver.depthUv + normalize(velocity / depthTexel) * depthTexel);
    if (!IsNearer(SceneDepth(at), receiver.depth) || dot(MotionAt(at), velocity) <= 0.0f)
        return false;

    if (!IsTransverse(candidate, velocity))
        return true;

    // A receding cap can itself be behind a second, transverse sweep.
    // Confirm that sweep against the cap, not the more distant background.
    const float4 closer = CrossingCoverage(receiver.uv, receiver.foregroundDepth, candidate * shutterScale, 0.0f);
    return closer.a == 0.0f;
}

// The first exposed row may already use a dilated cap. Look one texel
// beyond it on the alternate path before choosing a distant tile winner.
bool AlternateIsAdjacent(Receiver receiver, float2 alternate)
{
    if (all(alternate == 0.0f))
        return false;

    const float2 axis = normalize(alternate / depthTexel);
    const float2 at = ClampDisplay(receiver.depthUv + round(axis * 2.0f) * depthTexel);
    return IsNearer(SceneDepth(at), receiver.depth) && PixelLength(MotionAt(at) - alternate) <= 1.0f;
}

// A nearly still pixel takes the motion of a nearer surface that sweeps over it during the exposure.
void BorrowNeighborMotion(inout Receiver receiver, int sampleBudget)
{
    const bool still = sampleBudget >= TILE_SEARCH_SAMPLES && PixelLength(receiver.velocity) <= 1.0f;
    const bool besideForeground = any(receiver.backgroundUv != receiver.uv);
    if (!still && !besideForeground)
        return;

    float2 alternate;
    float2 candidate = NeighborMotion(receiver.uv, receiver.depth, 0.0f, alternate);

    receiver.endcap = !still && IsSweepEnd(receiver, candidate);
    receiver.borrow = still || receiver.endcap || IsTransverse(candidate, receiver.velocity);
    receiver.alternate = alternate;

    if (receiver.endcap)
    {
        const float2 axis = normalize(receiver.velocity / depthTexel);
        receiver.backgroundUv = ClampDisplay(receiver.depthUv - axis * depthTexel * 1.5f);
    }
    else if (still && AlternateIsAdjacent(receiver, alternate))
    {
        receiver.velocity = alternate;
        receiver.alternate = candidate;
    }
    else if (receiver.borrow)
    {
        receiver.velocity = candidate;
    }
}

// Integrate the whole exposure. Each tap filters the footprint between taps, so a thin
// silhouette contributes even when its texel falls between two widely spaced midpoints.
Path PlanPath(Receiver receiver, int sampleBudget)
{
    Path path;
    path.velocity = receiver.velocity * shutterScale;
    path.lengthPixels = length(path.velocity / texelSize);
    path.direction = (path.velocity / texelSize) / path.lengthPixels;
    path.normal = Perpendicular(path.direction);
    path.side = path.normal * depthTexel;

    const int samples = int(ceil(min(path.lengthPixels, float(sampleBudget))));
    path.wideGather = !receiver.borrow && path.lengthPixels > float(samples);
    path.checkFootprint = false;
    path.borrowedCrossing = receiver.borrow && IsTransverse(receiver.alternate / texelSize, path.direction);

    // At a moving silhouette integrate both transverse halves of the display pixel.
    // Pair opposite shutter times so coverage does not change with frame parity.
    path.silhouette = false;
    if (path.wideGather && receiver.depth > 0.0f && (samples & 1) == 0)
    {
        const float left = SceneDepth(ClampDisplay(receiver.depthUv - path.side));
        const float right = SceneDepth(ClampDisplay(receiver.depthUv + path.side));
        path.silhouette = min(left, right) < receiver.depth * 0.98f;
    }

    // Resolve thin foreground hits between sparse midpoints on both sides of the sweep.
    const bool paired = receiver.borrow || (path.silhouette && sampleBudget >= TILE_SEARCH_SAMPLES);
    path.taps = paired ? 2 * min(sampleBudget, int(ceil(path.lengthPixels * 0.5f))) : samples;
    path.along = path.direction * max(1.0f, path.lengthPixels / path.taps) * texelSize;
    path.across = path.normal * texelSize;
    return path;
}

// Composite a surface that crosses the receiver's own, faster path.
float4 GatherCrossing(Receiver receiver, inout Path path, int sampleBudget)
{
    if (!path.wideGather || sampleBudget < TILE_SEARCH_SAMPLES || receiver.depth <= 0.0f)
        return 0.0f;

    float2 unused;
    const float2 crossing = NeighborMotion(receiver.uv, receiver.depth, path.direction, unused) * shutterScale;
    if (all(crossing == 0.0f))
        return 0.0f;

    const float4 layer = CrossingCoverage(receiver.uv, receiver.depth, crossing, receiver.edge);
    path.checkFootprint = !receiver.axialCrossing && layer.a == 0.0f;
    return layer;
}

// Test the trajectory at this shutter time, not the transverse footprint offset.
float2 TapCell(Receiver receiver, Path path, float2 sampleUV, float halfPixel)
{
    if (receiver.axialCrossing)
    {
        const float2 cell = RenderTexelCentre(sampleUV);
        const bool upscaled = any(depthTexel > texelSize);
        return upscaled ? ClampDisplay(cell + (receiver.capSample - receiver.uv)) : cell;
    }

    return receiver.borrow ? ClampDisplay(sampleUV + path.side * halfPixel) : sampleUV;
}

// A receding hit can pass depth but still filter a nearer transverse cap.
// Keep its shutter weight; take colour from the matching side only.
void RemoveCapFromColor(Path path, float2 cell, float tapDepth, float tolerance, inout float4 sampleColor)
{
    const float left = SceneDepth(ClampDisplay(cell - path.side));
    const float right = SceneDepth(ClampDisplay(cell + path.side));
    if (!IsNearer(max(left, right), tapDepth) || abs(min(left, right) - tapDepth) > tolerance)
        return;

    const float2 away = left > right ? path.side : -path.side;
    const float2 inside = ClampDisplay(RenderTexelCentre(cell) + away * 2.0f);
    if (abs(SceneDepth(inside) - tapDepth) <= tolerance)
        sampleColor.rgb = SceneColor(inside);
}

// A nearer tap counts only if its surface sweeps across the receiver during the exposure.
bool ForegroundReaches(Receiver receiver, Path path, float2 cell, float2 sampleUV, float offset, float tapDepth,
                       float tolerance, bool crossingExposed, float4 sharp, int tapIndex,
                       inout float4 sampleColor, inout Exposure exposure)
{
    float2 sweep = MotionAt(cell) * shutterScale / texelSize;

    // Outside the crossing, only the receding half can uncover a hidden source.
    const bool recover = receiver.borrow || crossingExposed || (path.checkFootprint && offset < 0.0f);
    const bool crossingTap = abs(dot(sweep, path.normal)) > 1.0f;
    float4 revealed = 0.0f;
    if (recover && crossingTap)
    {
        const float minDepth = receiver.depth * (receiver.borrow ? 1.02f : 0.98f);
        ResolveCrossingTap(cell, tapDepth, minDepth, path.direction, path.normal, path.checkFootprint, receiver.borrow,
                           path.velocity, offset, sharp, sweep, sampleColor, revealed);
        if (sampleColor.a < 0.001f)
            return false;
    }

    // A diagonal foreground trajectory can project far enough along the gather
    // axis without ever crossing this pixel during the shutter interval.
    const float2 separation = (receiver.uv - sampleUV) / texelSize;
    const float phase = clamp(dot(separation, sweep) / max(dot(sweep, sweep), FLT_EPSILON), -0.5f, 0.5f);
    const float2 miss = separation - sweep * phase;
    if (dot(miss, miss) > 0.25f)
    {
        // A wide colour footprint can pick up the crossing foreground even
        // when the adjacent depth samples land on the moving background.
        const float crossSpeed = abs(dot(sweep, path.normal));
        if (path.wideGather && crossSpeed > max(1.0f, abs(dot(sweep, path.direction))))
        {
            exposure.sum -= exposure.previousBackground;
            exposure.sum += revealed;
            exposure.skipTap = tapIndex + 1;
        }

        return false;
    }

    const bool receding = path.borrowedCrossing && offset < 0.0f && !crossingTap;
    if (receding && dot(sweep, path.direction) > 0.0f)
        RemoveCapFromColor(path, cell, tapDepth, tolerance, sampleColor);

    return true;
}

// A tap on the receiver or behind it is visible only where the receiver itself moves away. Reject opposing flows.
bool BackgroundIsExposed(Receiver receiver, float2 cell, float tapDepth, float tolerance, float distancePixels)
{
    if (tapDepth < receiver.depth - tolerance && receiver.depth > 0.0f)
    {
        const float2 own = MotionAt(receiver.depthUv);
        return dot(own, receiver.velocity) > 0.0f && PixelLength(own) * 0.5f + 0.5f >= distancePixels;
    }

    return tapDepth <= 0.0f || dot(MotionAt(cell), receiver.velocity) >= 0.0f;
}

// A wide colour tap can straddle the crossing even when its centre misses. Returns the tap's
// coverage: 0 rejects spill outside the confirmed foreground exposure.
float RemoveCrossingSpill(Receiver receiver, Path path, float2 cell, float offset, float tapDepth, float tolerance,
                          inout float4 sampleColor)
{
    // Classify the receding side at its owner, not a filtered mix of cap and receiver.
    if (offset < 0.0f)
        cell = RenderTexelCentre(cell);

    if (!TouchesCrossing(cell, path.side, receiver.depth, path.direction))
        return 1.0f;

    if (offset >= 0.0f)
        return 0.0f;

    // The first exposed row still filters the cap. Move beyond that footprint.
    const float2 neighbor = ClampDisplay(cell + path.side);
    const float2 away = IsNearer(SceneDepth(neighbor), receiver.depth) ? -path.side : path.side;
    const float2 reveal = ClampDisplay(cell + away * 2.0f);
    const float backDepth = SceneDepth(reveal);
    const float2 back = MotionAt(reveal) * shutterScale;
    float coverage = 1.0f;
    if (backDepth >= receiver.depth - tolerance)
    {
        // Only restore the exposed half when the same moving surface
        // continues to the end of the shutter, not across a silhouette.
        if (abs(backDepth - tapDepth) > tolerance || length((back - path.velocity) / texelSize) > 1.0f)
            return 0.0f;

        const float2 end = ClampDisplay(receiver.uv - path.velocity * 0.5f + away * 2.0f);
        if (abs(SceneDepth(end) - backDepth) > tolerance)
            return 0.0f;

        coverage = 0.5f;
    }
    else if (length(back / texelSize) > 1.0f)
    {
        return 0.0f;
    }

    sampleColor.rgb = SceneColor(reveal);
    return coverage;
}

void GatherTap(Receiver receiver, Path path, int tapIndex, float4 sharp, float3 background, bool crossingExposed,
               inout Exposure exposure)
{
    const float offset = (float(tapIndex) + 0.5f) / path.taps - 0.5f;
    const float halfPixel = (tapIndex & 1) == 0 ? -0.5f : 0.5f;
    const float2 sampleUV = ClampDisplay(receiver.uv + path.velocity * offset);
    const float2 cell = TapCell(receiver, path, sampleUV, halfPixel);
    const float2 colorUV = path.silhouette ? sampleUV + path.across * (halfPixel * 0.5f) : cell;
    float4 sampleColor = frameTex.SampleGrad(sampler_frameTex, colorUV, path.along, path.across);

    // Skip nearly transparent samples
    const bool transparent = sampleColor.a < 0.001f;
    const float tapDepth = SceneDepth(cell);
    const float tolerance = max(receiver.depth, tapDepth) * 0.02f;
    const bool foreground = tapDepth > receiver.depth + tolerance;

    bool visible = !transparent;
    if (visible && foreground)
        visible = ForegroundReaches(receiver, path, cell, sampleUV, offset, tapDepth, tolerance, crossingExposed, sharp,
                                    tapIndex, sampleColor, exposure);
    else if (visible)
        visible = tapIndex != exposure.skipTap &&
                  BackgroundIsExposed(receiver, cell, tapDepth, tolerance, abs(offset) * path.lengthPixels);

    exposure.previousBackground = 0.0f;
    if (!visible)
        return;

    float coverage = 1.0f;
    if (path.checkFootprint && !foreground)
        coverage = RemoveCrossingSpill(receiver, path, cell, offset, tapDepth, tolerance, sampleColor);

    if (coverage == 0.0f)
        return;

    if (receiver.borrow && !foreground)
        sampleColor.rgb = background;

    const float tent = 1.0f - abs(offset) * 2.0f;
    const float4 tap = float4(sampleColor.rgb, 1.0f) * (tent * coverage);
    exposure.sum += tap;
    if (foreground)
        exposure.foregroundHit = true;
    else
        exposure.previousBackground = tap;
}

// The surface seen where the borrowed foreground does not cover the pixel.
float3 BorrowedBackground(Receiver receiver, float3 sharp)
{
    if (!receiver.endcap)
        return sharp;

    const float backDepth = SceneDepth(receiver.backgroundUv);
    const bool behindForeground = backDepth > 0.0f && backDepth < receiver.foregroundDepth * 0.98f;
    return behindForeground ? SceneColor(receiver.backgroundUv) : sharp;
}

// A rejected borrowed tap exposes the stationary background. Renormalizing just the
// surviving taps would amplify a thin moving edge into the missing shutter interval.
void FillMissingExposure(Receiver receiver, Path path, float3 background, inout Exposure exposure)
{
    const bool dilated = path.checkFootprint && any(receiver.backgroundUv != receiver.uv);
    if (!receiver.borrow && !dilated)
        return;

    float3 uncovered = background;
    if (dilated && abs(SceneDepth(receiver.backgroundUv) - receiver.depth) <= receiver.depth * 0.02f)
        uncovered = SceneColor(lerp(receiver.uv, receiver.backgroundUv, 0.5f));

    const float missing = max(0.0f, float(path.taps) * 0.5f - exposure.sum.a);
    exposure.sum += float4(uncovered, 1.0f) * missing;
}

float3 IntegrateExposure(Receiver receiver, Path path, float4 sharp, int sampleBudget)
{
    float4 layer = GatherCrossing(receiver, path, sampleBudget);
    const float3 background = BorrowedBackground(receiver, sharp.rgb);

    Exposure exposure;
    exposure.sum = 0.0f;
    exposure.previousBackground = 0.0f;
    exposure.skipTap = -1;
    exposure.foregroundHit = false;
    for (int i = 0; i < path.taps; ++i)
        GatherTap(receiver, path, i, sharp, background, layer.a > 0.0f, exposure);

    FillMissingExposure(receiver, path, background, exposure);
    float3 blurred = exposure.sum.a > 0.0f ? exposure.sum.rgb / exposure.sum.a : sharp.rgb;
    if (receiver.axialCrossing)
        blurred = lerp(blurred, SceneColor(receiver.capSample), 0.5f * smoothstep(0.0f, 1.0f, receiver.capWeight));

    // A tile winner can miss the pixel entirely. Try the other axis only for an
    // unoccupied shutter; never overlay two estimates of the same foreground.
    const bool unoccupied = receiver.borrow && !receiver.endcap && !exposure.foregroundHit;
    if (unoccupied && receiver.depth > 0.0f && any(receiver.alternate != 0.0f))
        layer = CrossingCoverage(receiver.uv, receiver.depth, receiver.alternate * shutterScale, 0.0f);

    return blurred * (1.0f - layer.a) + layer.rgb;
}

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    texelSize = TexelSize(0, frameTex);
    depthTexel = TexelSize(0, depthTex);
    uvMin = texelSize * 0.5f;
    uvMax = 1.0f - uvMin;
    shutterScale = REFERENCE_FRAME_TIME * pc.oneOverDelta * pc.strength;

    PS_OUTPUT_Color output;
    const float4 sharp = frameTex.SampleLevel(sampler_frameTex, ClampDisplay(input.uv), 0);
    output.color = sharp;

    const int sampleBudget = clamp(pc.samples, 1, 32);
    Receiver receiver = FindReceiver(input.uv, sampleBudget);
    BorrowNeighborMotion(receiver, sampleBudget);

    // A bit test, not isfinite: WGSL has no isnan or isinf. An all-ones exponent is an infinity or a NaN.
    const float lengthPixels = PixelLength(receiver.velocity);
    const bool finite = (asuint(lengthPixels) & 0x7F800000u) != 0x7F800000u;
    if (!finite || lengthPixels <= 1.0f)
        return output;

    const Path path = PlanPath(receiver, sampleBudget);
    const float3 blurred = IntegrateExposure(receiver, path, sharp, sampleBudget);
    output.color.rgb = lerp(sharp.rgb, blurred, saturate(pc.blend));
    return output;
}
