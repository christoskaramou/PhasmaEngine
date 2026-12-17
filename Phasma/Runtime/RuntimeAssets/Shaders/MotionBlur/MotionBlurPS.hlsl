#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

[[vk::push_constant]] PushConstants_MotionBlur pc;

TexSamplerDecl(0, 0, frameTex)
TexSamplerDecl(1, 0, depthTex)
TexSamplerDecl(2, 0, velocityTex)
[[vk::binding(3, 0)]] Texture2D<float4> motionTiles;

static const float const_frame_time = 1.0 / 60.0; // Keeps the effect consistent at 60 fps with different frame rates

// The maximum velocity represents a tile, not just the winning lane.
float2 NeighborMotion(float2 uv, float depth, float2 texelSize, float scale, float2 axis, out float2 alternate)
{
    uint width, height;
    velocityTex.GetDimensions(width, height);
    float2 resolution = float2(width, height);
    float2 pixel = uv * resolution;
    int2 tile = int2(pixel) / 64;
    int2 last = (int2(width, height) - 1) / 64;
    float2 best[2] = {float2(0.0f, 0.0f), float2(0.0f, 0.0f)};
    float2 bestScore = 0.0f;
    for (int y = -1; y <= 1; ++y)
    {
        for (int slot = 0; slot < 6; ++slot)
        {
            int2 at = tile + int2(slot / 2 - 1, y);
            if (any(at < 0) || any(at > last))
                continue;

            int2 address = int2(at.x * 2 + slot % 2, at.y);
            float4 candidate = motionTiles.Load(int3(address, 0));
            float2 sweep = candidate.xy * scale / texelSize;
            int lane = slot % 2;
            float speed2 = dot(sweep, sweep);
            if (speed2 <= max(1.0, bestScore[lane]))
                continue;

            if (abs(dot(sweep, axis)) > abs(dot(sweep, float2(-axis.y, axis.x))))
                continue;

            // Bound the swept tile in velocity pixels. The gather checks actual tap depth and motion.
            float2 delta = abs(pixel - (float2(at) * 64.0 + 32.0));
            float2 reach = 32.0 + abs(candidate.xy * scale) * resolution * 0.5;

            // RGBA16F preserves local pixel offsets exactly, unlike high-resolution UVs.
            candidate.zw = (float2(at) * 64.0 + candidate.zw + 0.5) / resolution;
            if (any(delta > reach) || DepthAt(depthTex, sampler_depthTex, candidate.zw) <= depth * 1.02)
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
                        float2 depthTexel,
                        float2 texelSize,
                        float scale,
                        float2 edge)
{
    float4 layer = 0.0f;
    int count = 2 * min(clamp(pc.samples, 1, 32), int(ceil(length(crossing / texelSize) * 0.5f)));
    float stepSize = 1.0f / count;
    for (int j = 0; j < count; ++j)
    {
        float t = (float(j) + 0.5f) * stepSize - 0.5f;
        float2 pos = uv + crossing * t;
        if (any(pos <= 0.0f) || any(pos >= 1.0f))
            continue;

        float2 cell = (floor(pos / depthTexel) + 0.5f) * depthTexel;
        float coverage = 1.0f;
        if (DepthAt(depthTex, sampler_depthTex, cell) <= depth * 1.02f)
        {
            if (all(edge == 0.0f))
                continue;

            // The outer half of the bilinear pixel footprint integrates to 1/8
            // on the adjacent texel. Only follow the confirmed crossing edge.
            cell += edge;
            if (any(cell <= 0.0f) || any(cell >= 1.0f))
                continue;

            if (DepthAt(depthTex, sampler_depthTex, cell) <= depth * 1.02f)
                continue;

            pos += edge;
            coverage = 0.125f;
        }

        float2 motion = velocityTex.SampleLevel(sampler_velocityTex, cell, 0).xy * (0.5f * scale);
        float2 miss = (crossing - motion) * t / texelSize;
        if (dot(miss, miss) > 0.25f)
            continue;

        float4 color = frameTex.SampleLevel(sampler_frameTex, pos, 0);
        if (color.a >= 0.001f)
            layer += float4(color.rgb, 1.0f) * coverage * (1.0f - abs(t) * 2.0f);
    }

    return layer * (2.0f * stepSize);
}

bool TouchesCrossing(float2 cell, float2 side, float depth, float2 direction, float2 depthTexel)
{
    float2 inset = 0.5f * depthTexel;
    float2 neighbor = clamp(cell + side, inset, 1.0f - inset);
    if (DepthAt(depthTex, sampler_depthTex, neighbor) <= depth * 1.02f)
    {
        neighbor = clamp(cell - side, inset, 1.0f - inset);
        if (DepthAt(depthTex, sampler_depthTex, neighbor) <= depth * 1.02f)
            return false;
    }

    float2 flow = velocityTex.SampleLevel(sampler_velocityTex, neighbor, 0).xy / depthTexel;
    return abs(dot(flow, float2(-direction.y, direction.x))) > abs(dot(flow, direction));
}

// A receding foreground can hide a section of the gathered surface. Only reconstruct
// from the exposed end of its sweep if the recovered flow reaches this pixel in time.
void ResolveCrossingTap(float2 cell, float2 depthTexel, float2 texelSize, float scale,
                        float tapDepth, float minDepth, float2 direction, float2 normal,
                        bool exposed, bool borrow, float2 velocity, float offset, float4 sharp,
                        inout float2 sweep, inout float4 color, inout float4 revealed)
{
    float2 surface = (floor(cell / depthTexel) + 0.5f) * depthTexel;
    float2 motion = velocityTex.SampleLevel(sampler_velocityTex, surface, 0).xy * (0.5f * scale);
    float2 local = motion / texelSize;
    if (abs(dot(local, normal)) <= abs(dot(local, direction)))
    {
        // An incoming borrowed tap may straddle a transverse edge. Trust its texel only
        // if that surface reaches the display pixel at this shutter time.
        float2 delta = (motion - velocity) * offset / texelSize;
        bool incoming = borrow && offset > 0.0f && dot(local, direction) > 0.0f;
        bool reaches = incoming && dot(delta, delta) <= 0.25f;

        // Reverse Z: a nearer contribution raises filtered depth. A farther one
        // is the edge of the moving cap itself, not a hidden source.
        float ownerDepth = DepthAt(depthTex, sampler_depthTex, surface);
        bool straddles = reaches && ownerDepth > minDepth && tapDepth > ownerDepth;

        float2 stepUV = normal * sign(dot(sweep, normal)) * depthTexel;
        float2 neighbor = surface - stepUV;
        float2 inset = 0.5f * depthTexel;
        float neighborDepth = DepthAt(depthTex, sampler_depthTex, clamp(neighbor, inset, 1.0f - inset));
        if (straddles || neighborDepth > tapDepth * 1.02f)
        {
            sweep = local;

            // The receding owner can still contain the transverse cap in reconstructed colour.
            if (borrow && offset < 0.0f)
            {
                float2 inside = clamp(surface + stepUV * 2.0f, inset, 1.0f - inset);
                if (abs(DepthAt(depthTex, sampler_depthTex, inside) - ownerDepth) <= ownerDepth * 0.02f)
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
    float endDepth = reverseCap ? DepthAt(depthTex, sampler_depthTex, endpoint) : minDepth;
    reverseCap = endDepth < minDepth;
    if (reverseCap)
    {
        cap = -cap;
        tapDepth = DepthAt(depthTex, sampler_depthTex, surface);
    }

    for (int k = 0; k < 4; ++k)
    {
        float mid = (low + high) * 0.5f;
        float2 at = (floor((surface + cap * mid) / depthTexel) + 0.5f) * depthTexel;
        if (any(at <= 0.0f) || any(at >= 1.0f))
        {
            high = mid;
            continue;
        }

        if (DepthAt(depthTex, sampler_depthTex, at) < tapDepth * 0.98f)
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
    if (high == 1.0f || any(reveal <= 0.0f) || any(reveal >= 1.0f))
        return;

    float2 centre = (floor(reveal / depthTexel) + 0.5f) * depthTexel;
    float behind = DepthAt(depthTex, sampler_depthTex, centre);
    if (reverseCap)
    {
        if (behind < minDepth && abs(endDepth - behind) <= behind * 0.02f)
        {
            float2 back = velocityTex.SampleLevel(sampler_velocityTex, centre, 0).xy * (0.5f * scale);
            if (length(back / texelSize) <= 1.0f)
            {
                // Remaining integral of the triangular half-shutter. Keep the cap's rejection footprint.
                float remaining = 1.0f - high;
                float weight = remaining * remaining * (1.0f - abs(offset) * 2.0f);
                // Approximate half a rejected neighbour, weighted by the same exposed fraction.
                weight *= 1.0f + 0.5f * remaining * remaining;
                float3 uncovered = frameTex.SampleLevel(sampler_frameTex, reveal, 0).rgb;
                revealed = float4(uncovered, 1.0f) * weight;
            }
        }

        return;
    }

    if (behind <= minDepth || behind >= tapDepth * 0.98f)
        return;

    float2 flow = velocityTex.SampleLevel(sampler_velocityTex, centre, 0).xy * (0.5f * scale);
    float2 error = (flow - velocity) * offset / texelSize;
    if (dot(error, error) > 0.25f || dot(flow, velocity) <= 0.0f)
        return;

    sweep = flow / texelSize;
    color = frameTex.SampleLevel(sampler_frameTex, reveal, 0);
    color.rgb = lerp(color.rgb, sharp.rgb, smoothstep(0.0f, 1.0f, high));
}

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    PS_OUTPUT_Color output;
    float2 texelSize = TexelSize(0, frameTex);
    float2 uvMin = texelSize * 0.5f;
    float2 uvMax = 1.0f - uvMin;
    float4 sharp = frameTex.SampleLevel(sampler_frameTex, clamp(input.uv, uvMin, uvMax), 0);
    output.color = sharp;

    const int sampleBudget = clamp(pc.samples, 1, 32);
    const float blend = saturate(pc.blend);
    if (sampleBudget == 1 || blend == 0.0f || pc.strength <= 0.0f)
        return output;

    // Keep the centre depth and velocity on the same surface when display and render sizes differ.
    const float2 depthTexel = TexelSize(0, depthTex);
    const float2 depthUv = (floor(input.uv / depthTexel) + 0.5f) * depthTexel;
    float depth = DepthAt(depthTex, sampler_depthTex, depthUv);
    const float scale = const_frame_time * pc.oneOverDelta * pc.strength;
    float2 capSample = input.uv;
    float capWeight = 0.0f;
    float2 backgroundUv = input.uv;
    float foregroundDepth = 0.0f;
    bool axialCrossing = false;
    float2 edge = 0.0f;
    float2 velocity;
    if (depth == 0.0f)
    {
        float2 ndc = UvToNdc(input.uv);
        float4 previous = mul(float4(ndc, 0.0f, 1.0f), pc.skyReprojection);
        if (previous.w <= FLT_EPSILON)
            return output;
        velocity = (previous.xy / previous.w - ndc) * 0.5f;
    }
    else
    {
        float2 uv;
        float nearest = DilateDepth3X3_UV(depthTex, sampler_depthTex, depthUv, uv);
        velocity = velocityTex.SampleLevel(sampler_velocityTex, uv, 0).xy * 0.5f;

        // A crossing occluder must not redirect the centre surface along its own path.
        if (nearest > depth * 1.02f)
        {
            foregroundDepth = nearest;
            float2 own = velocityTex.SampleLevel(sampler_velocityTex, depthUv, 0).xy * 0.5f;

            if (sampleBudget >= 16 && length(own * scale / texelSize) <= 1.0f)
                backgroundUv = clamp(depthUv + (depthUv - uv), uvMin, uvMax);

            // A reconstructed pixel can still contain the static foreground. Keep its
            // depth with its flow so a tile behind it cannot replace that coverage.
            if (any(depthTexel > texelSize) && length(velocity * scale / texelSize) <= 1.0f)
            {
                // A trailing edge moving into the occluder must still integrate its own shutter.
                if (dot(own, uv - depthUv) < 0.0f && length(own * scale / texelSize) > 1.0f)
                    velocity = own;
                else
                    depth = nearest;
            }
            else if (abs(dot(own, velocity)) < abs(dot(own, float2(-velocity.y, velocity.x))))
            {
                // Keep the centre path behind a receding cap. At the advancing cap, dilation
                // still covers the incoming surface; compositing it again would double its rim.
                // Only a transverse neighbour supplies the extra edge footprint.
                float2 flow = normalize(velocity / depthTexel);
                float2 delta = uv - depthUv;
                float2 axial = round(flow * dot(delta / depthTexel, flow));
                float2 cap = clamp(depthUv + axial * depthTexel, uvMin, uvMax);
                if (DepthAt(depthTex, sampler_depthTex, cap) <= depth * 1.02f)
                {
                    edge = delta;
                    velocity = own;
                }
                else if (dot(delta, velocity) < 0.0f && sampleBudget >= 16 &&
                         length(own * scale / texelSize) > float(sampleBudget))
                {
                    axialCrossing = true;

                    // Blend the exposed half of the shutter toward the first uncovered texel.
                    capSample = clamp(input.uv + flow * depthTexel, uvMin, uvMax);
                    capWeight = saturate(0.5f - dot((input.uv - depthUv) / depthTexel, flow));
                    velocity = own;
                }
            }
        }
    }

    float2 alternate = 0.0f;
    bool endcap = false;
    bool borrow = sampleBudget >= 16 && length(velocity * scale / texelSize) <= 1.0;
    if (borrow || any(backgroundUv != input.uv))
    {
        float2 candidate = NeighborMotion(input.uv, depth, texelSize, scale, 0.0f, alternate);

        // Preserve the actual end of a sweep when a faster tile winner moves across it.
        if (!borrow)
        {
            float2 axis = normalize(velocity / depthTexel);
            float2 at = clamp(depthUv + axis * depthTexel, uvMin, uvMax);
            float2 local = velocityTex.SampleLevel(sampler_velocityTex, at, 0).xy * 0.5f;
            endcap = DepthAt(depthTex, sampler_depthTex, at) > depth * 1.02f && dot(local, velocity) > 0.0f;
        }

        // A receding cap can itself be behind a second, transverse sweep.
        // Confirm that sweep against the cap, not the more distant background.
        if (endcap && abs(dot(candidate, velocity)) < abs(dot(candidate, float2(-velocity.y, velocity.x))))
        {
            float4 closer = CrossingCoverage(input.uv, foregroundDepth, candidate * scale,
                                             depthTexel, texelSize, scale, 0.0f);
            endcap = closer.a == 0.0f;
        }

        if (endcap)
        {
            backgroundUv = clamp(depthUv - normalize(velocity / depthTexel) * depthTexel * 1.5f, uvMin, uvMax);
            borrow = true;
        }
        else if (borrow || abs(dot(candidate, velocity)) < abs(dot(candidate, float2(-velocity.y, velocity.x))))
        {
            // The first exposed row may already use a dilated cap. Look one texel
            // beyond it on the alternate path before choosing a distant tile winner.
            if (borrow && any(alternate != 0.0f))
            {
                float2 axis = normalize(alternate / depthTexel);
                float2 at = clamp(depthUv + round(axis * 2.0f) * depthTexel, uvMin, uvMax);
                if (DepthAt(depthTex, sampler_depthTex, at) > depth * 1.02f)
                {
                    float2 local = velocityTex.SampleLevel(sampler_velocityTex, at, 0).xy * 0.5f;
                    if (length((local - alternate) * scale / texelSize) <= 1.0f)
                    {
                        float2 swap = candidate;
                        candidate = alternate;
                        alternate = swap;
                    }
                }
            }

            velocity = candidate;
            borrow = true;
        }
    }

    const float2 centreMotion = velocity;
    velocity       *= const_frame_time * pc.oneOverDelta;
    velocity       *= pc.strength;

    float lengthPixels = length(velocity / texelSize);
    // A bit test, not isfinite: WGSL has no isnan or isinf. An all-ones exponent is an infinity or a NaN.
    const bool finite = (asuint(lengthPixels) & 0x7F800000u) != 0x7F800000u;
    if (!finite || lengthPixels <= 1.0f)
        return output;

    // Integrate the whole exposure. Each tap filters the footprint between taps, so a thin
    // silhouette contributes even when its texel falls between two widely spaced midpoints.
    const int samples = int(ceil(min(lengthPixels, float(sampleBudget))));
    const float2 direction = (velocity / texelSize) / lengthPixels;
    const bool wideGather = !borrow && lengthPixels > float(samples);

    // At a moving silhouette integrate both transverse halves of the display pixel.
    // Pair opposite shutter times so coverage does not change with frame parity.
    float2 side = float2(-direction.y, direction.x) * depthTexel;
    bool silhouette = false;
    if (wideGather && depth > 0.0f && (samples & 1) == 0)
    {
        float left = DepthAt(depthTex, sampler_depthTex, clamp(depthUv - side, uvMin, uvMax));
        float right = DepthAt(depthTex, sampler_depthTex, clamp(depthUv + side, uvMin, uvMax));
        silhouette = min(left, right) < depth * 0.98f;
    }

    // Resolve thin foreground hits between sparse midpoints on both sides of the sweep.
    const bool paired = borrow || (silhouette && sampleBudget >= 16);
    const int taps = paired ? 2 * min(sampleBudget, int(ceil(lengthPixels * 0.5f))) : samples;
    const float inv_samples = 1.0f / taps;
    const float2 along = direction * max(1.0f, lengthPixels * inv_samples) * texelSize;
    const float2 across = float2(-direction.y, direction.x) * texelSize;

    float4 layer = 0.0f;
    bool checkFootprint = false;
    if (wideGather && sampleBudget >= 16 && depth > 0.0f)
    {
        float2 unused;
        float2 crossing = NeighborMotion(input.uv, depth, texelSize, scale, direction, unused) * scale;
        if (any(crossing != 0.0f))
        {
            layer = CrossingCoverage(input.uv, depth, crossing, depthTexel, texelSize, scale, edge);
            checkFootprint = !axialCrossing && layer.a == 0.0f;
        }
    }

    float4 background = sharp;
    if (endcap)
    {
        float backDepth = DepthAt(depthTex, sampler_depthTex, backgroundUv);
        if (backDepth > 0.0f && backDepth < foregroundDepth * 0.98f)
            background = frameTex.SampleLevel(sampler_frameTex, backgroundUv, 0);
    }

    float2 other = alternate / texelSize;
    bool transverse = abs(dot(other, direction)) < abs(dot(other, float2(-direction.y, direction.x)));
    bool borrowedCrossing = borrow && transverse;

    float4 sum = 0.0f;
    bool foregroundHit = false;
    float4 lastTap = 0.0f;
    int skipTap = -1;

    for (int i = 0; i < taps; ++i)
    {
        float offset = (float(i) + 0.5f) * inv_samples - 0.5f;
        float2 sampleUV = clamp(input.uv + velocity * offset, uvMin, uvMax);
        float halfPixel = (i & 1) == 0 ? -0.5f : 0.5f;

        // Test the trajectory at this shutter time, not the transverse footprint offset.
        float2 cell = borrow ? clamp(sampleUV + side * halfPixel, uvMin, uvMax) : sampleUV;

        if (axialCrossing)
        {
            cell = (floor(sampleUV / depthTexel) + 0.5f) * depthTexel;
            if (any(depthTexel > texelSize))
                cell = clamp(cell + (capSample - input.uv), uvMin, uvMax);
        }

        float2 colorUV = silhouette ? sampleUV + across * (halfPixel * 0.5f) : cell;
        float4 sampleColor = frameTex.SampleGrad(sampler_frameTex, colorUV, along, across);

        float4 previousBackground = lastTap;
        lastTap = 0.0f;

        // Skip nearly transparent samples
        if (sampleColor.a < 0.001f)
            continue;

        // Reverse Z: a nearer tap must sweep across us; a farther tap is only
        // visible where our own silhouette moves away. Reject opposing flows.
        const float tapDepth = DepthAt(depthTex, sampler_depthTex, cell);
        const float tolerance = max(depth, tapDepth) * 0.02f;
        const float distancePixels = abs(offset) * lengthPixels;
        if (tapDepth > depth + tolerance)
        {
            float2 tapMotion = velocityTex.SampleLevel(sampler_velocityTex, cell, 0).xy * 0.5f;
            float2 sweep = tapMotion * const_frame_time * pc.oneOverDelta * pc.strength / texelSize;

            float2 normal = float2(-direction.y, direction.x);
            // Outside the crossing, only the receding half can uncover a hidden source.
            bool recover = borrow || layer.a > 0.0f || (checkFootprint && offset < 0.0f);
            float4 revealed = 0.0f;
            bool crossingTap = abs(dot(sweep, normal)) > 1.0f;
            if (recover && crossingTap)
            {
                ResolveCrossingTap(cell, depthTexel, texelSize, scale, tapDepth, depth * (borrow ? 1.02f : 0.98f),
                                   direction, normal, checkFootprint, borrow, velocity, offset, sharp,
                                   sweep, sampleColor, revealed);
                if (sampleColor.a < 0.001f)
                    continue;
            }

            // A diagonal foreground trajectory can project far enough along the gather
            // axis without ever crossing this pixel during the shutter interval.
            float2 separation = (input.uv - sampleUV) / texelSize;

            float phase = clamp(dot(separation, sweep) / max(dot(sweep, sweep), FLT_EPSILON), -0.5f, 0.5f);
            float2 miss = separation - sweep * phase;
            if (dot(miss, miss) > 0.25f)
            {
                // A wide colour footprint can pick up the crossing foreground even
                // when the adjacent depth samples land on the moving background.
                float crossSpeed = abs(dot(sweep, float2(-direction.y, direction.x)));
                if (wideGather && crossSpeed > max(1.0f, abs(dot(sweep, direction))))
                {
                    sum -= previousBackground;
                    sum += revealed;
                    skipTap = i + 1;
                }

                continue;
            }

            // A receding hit can pass depth but still filter a nearer transverse cap.
            // Keep its shutter weight; take colour from the matching side only.
            bool receding = borrowedCrossing && offset < 0.0f && !crossingTap;
            if (receding && dot(sweep, direction) > 0.0f)
            {
                float2 owner = (floor(cell / depthTexel) + 0.5f) * depthTexel;
                float left = DepthAt(depthTex, sampler_depthTex, clamp(cell - side, uvMin, uvMax));
                float right = DepthAt(depthTex, sampler_depthTex, clamp(cell + side, uvMin, uvMax));
                if (max(left, right) > tapDepth * 1.02f && abs(min(left, right) - tapDepth) <= tolerance)
                {
                    float2 away = left > right ? side : -side;
                    float2 inside = clamp(owner + away * 2.0f, uvMin, uvMax);
                    if (abs(DepthAt(depthTex, sampler_depthTex, inside) - tapDepth) <= tolerance)
                        sampleColor = frameTex.SampleLevel(sampler_frameTex, inside, 0);
                }
            }
        }
        else if (i == skipTap)
        {
            continue;
        }
        else if (tapDepth < depth - tolerance && depth > 0.0f)
        {
            float2 own = velocityTex.SampleLevel(sampler_velocityTex, depthUv, 0).xy * 0.5f;
            if (dot(own, centreMotion) <= 0.0f || length(own * scale / texelSize) * 0.5 + 0.5 < distancePixels)
                continue;
        }
        else if (tapDepth > 0.0f && dot(velocityTex.SampleLevel(sampler_velocityTex, cell, 0).xy, centreMotion) < 0.0f)
        {
            continue;
        }

        float coverage = 1.0f;

        // A wide colour tap can straddle the crossing even when its centre misses.
        // Only reject spill outside the confirmed foreground exposure.
        if (checkFootprint && tapDepth <= depth + tolerance)
        {
            // Classify the receding side at its owner, not a filtered mix of cap and receiver.
            if (offset < 0.0f)
                cell = (floor(cell / depthTexel) + 0.5f) * depthTexel;

            if (TouchesCrossing(cell, side, depth, direction, depthTexel))
            {
                if (offset >= 0.0f)
                    continue;

                // The first exposed row still filters the cap. Move beyond that footprint.
                float2 neighbor = clamp(cell + side, uvMin, uvMax);
                float2 away = DepthAt(depthTex, sampler_depthTex, neighbor) > depth * 1.02f ? -side : side;
                float2 reveal = clamp(cell + away * 2.0f, uvMin, uvMax);
                float backDepth = DepthAt(depthTex, sampler_depthTex, reveal);

                float2 back = velocityTex.SampleLevel(sampler_velocityTex, reveal, 0).xy * (0.5f * scale);
                if (backDepth >= depth - tolerance)
                {
                    // Only restore the exposed half when the same moving surface
                    // continues to the end of the shutter, not across a silhouette.
                    if (abs(backDepth - tapDepth) > tolerance || length((back - velocity) / texelSize) > 1.0f)
                        continue;

                    float2 end = clamp(input.uv - velocity * 0.5f + away * 2.0f, uvMin, uvMax);
                    if (abs(DepthAt(depthTex, sampler_depthTex, end) - backDepth) > tolerance)
                        continue;

                    coverage = 0.5f;
                }
                else if (length(back / texelSize) > 1.0f)
                {
                    continue;
                }

                sampleColor = frameTex.SampleLevel(sampler_frameTex, reveal, 0);
            }
        }

        if (borrow && tapDepth <= depth + tolerance)
            sampleColor = background;

        // Tent filter weights
        float sampleWeight = 1.0f - abs(offset) * 2.0f;
        float4 tap = float4(sampleColor.rgb, 1.0f) * (sampleWeight * coverage);
        foregroundHit = foregroundHit || tapDepth > depth + tolerance;
        sum += tap;
        if (tapDepth <= depth + tolerance)
            lastTap = tap;
    }

    // A rejected borrowed tap exposes the stationary background. Renormalizing just the
    // surviving taps would amplify a thin moving edge into the missing shutter interval.
    bool dilated = checkFootprint && any(backgroundUv != input.uv);
    if (borrow || dilated)
    {
        float missing = max(0.0f, float(taps) * 0.5f - sum.a);
        float3 uncovered = background.rgb;
        if (dilated && abs(DepthAt(depthTex, sampler_depthTex, backgroundUv) - depth) <= depth * 0.02f)
        {
            float2 outerHalf = lerp(input.uv, backgroundUv, 0.5f);
            uncovered = frameTex.SampleLevel(sampler_frameTex, outerHalf, 0).rgb;
        }

        sum += float4(uncovered, 1.0f) * missing;
    }

    float3 blurred = sum.a > 0.0f ? sum.rgb / sum.a : sharp.rgb;

    if (axialCrossing)
    {
        float3 exposed = frameTex.SampleLevel(sampler_frameTex, capSample, 0).rgb;
        blurred = lerp(blurred, exposed, 0.5f * smoothstep(0.0f, 1.0f, capWeight));
    }

    // A tile winner can miss the pixel entirely. Try the other axis only for an
    // unoccupied shutter; never overlay two estimates of the same foreground.
    if (borrow && !endcap && !foregroundHit && depth > 0.0f && any(alternate != 0.0f))
    {
        layer = CrossingCoverage(input.uv, depth, alternate * scale, depthTexel, texelSize, scale, 0.0f);
    }

    blurred = blurred * (1.0f - layer.a) + layer.rgb;
    output.color.rgb = lerp(sharp.rgb, blurred, blend);
    return output;
}
