// One group shades one 8x8-pixel tile. Stage 1 evaluates the graph inputs quad-mapped over the tile's four 4x4-pixel
// quadrants (each pixel's 2x2 quad on its own triangle, as their derivatives need); stage 2 runs MaterialX's BSDF once
// per pixel on what stage 1 left in groupshared.
groupshared PeSurfaceInputs gs_inputs[64];
groupshared float gs_curvature[64];
groupshared uint gs_valid[64];

// The pixel's visibility sample when a MaterialX draw of this dispatch's module covers it.
bool PeShadedPixel(uint2 pixel, uint2 size, out uint4 vis)
{
    vis = uint4(0u, 0u, 0u, 0u);
    if (any(pixel >= size))
        return false;

    vis = pe_visibility[pixel];
    if (vis.x == 0u)
        return false;

    const Mesh_Constants mc = pe_constants[vis.x - 1u];
    const bool clusterDebugOverlay = (pc.shadow_debug_mode & 0x100u) != 0u;
    if (clusterDebugOverlay &&
        mc.clusterBvhRootCount != 0u &&
        (mc.renderType == 1u || mc.renderType == 2u) &&
        (mc.editorFlags & 20u) == 0u)
    {
        return false;
    }

    return PeMatchesModule(pe_materialBytes, mc, pc.module_index);
}

// The surface point at `at`'s centre on the pixel's own triangle, with the per-pixel state the generated code reads.
PeSurfacePoint PeBeginPixel(uint4 vis, uint2 pixel, uint2 at, uint2 size)
{
    const PeTriangle tri = PeLoadTriangle(pe_geometry,
                                          pe_clusterPositions,
                                          pe_clusterAttributes,
                                          pe_frameData,
                                          pe_deformed,
                                          pe_constants,
                                          pc.vertices_offset,
                                          vis);
    PeSurfacePoint sp = PeSurfaceAt(tri, float2(at) + 0.5, float2(size));
    PeBendLimbNormal(tri, pe_view_direction(sp.P), sp);

    pe_P = sp.P;
    pe_N = sp.N;
    pe_shadingN = sp.N;
    pe_pixel = pixel;
    pe_ssao = 1.0;
    pe_bentNormal = sp.N;
    pe_hasBentNormal = false;

    if (cb_ssao != 0u)
    {
        const float4 aoSample = SampleAO(Ssao, sampler_Ssao, (float2(pixel) + 0.5) / float2(size));
        if ((cb_ssao & 2u) != 0u)
        {
            pe_ssao = aoSample.a;
            if ((cb_ssao & 8u) != 0u)
            {
                const float3 rawBent = aoSample.rgb * 2.0 - 1.0;
                if (dot(rawBent, rawBent) > 1e-6)
                {
                    pe_bentNormal = normalize(rawBent);
                    pe_hasBentNormal = true;
                }
            }
        }
        else
        {
            pe_ssao = aoSample.r;
        }
    }

    if ((cb_ssao & 4u) != 0u)
    {
        // MaterialThinMain.slang always stores sRGB-encoded albedo; decode to MaterialX linear space unconditionally.
        const float3 matAlbedo = SrgbToLinear(Albedo.Load(int3(pixel, 0)).rgb);
        pe_ssaoDiffuse = GTAOMultiBounce(pe_ssao, matAlbedo);
    }
    else
    {
        pe_ssaoDiffuse = pe_ssao.xxx;
    }

    const float4 metRoughSample = MetRough.Load(int3(pixel, 0));
    pe_occlusion = metRoughSample.x;
    pe_roughness = metRoughSample.y;

    pe_fill_vertex_data(pc.shape, sp); // stage 2's BSDF reads vd
    return sp;
}

// Stage 1: a quadrant's 16 pixels are the group's 2x2 thread quads; the lane at the pixel itself keeps the results.
void PeEvaluateTile(uint2 tile, uint2 local, uint2 size)
{
    for (uint quadrant = 0u; quadrant < 4u; ++quadrant)
    {
        const uint2 tid = tile * 16u + uint2(quadrant & 1u, quadrant >> 1u) * 8u + local.xy;
        const uint2 pixel = tid >> 1;
        const uint2 lane = tid & 1u;
        const uint slot = (pixel.y & 7u) * 8u + (pixel.x & 7u);
        const bool writer = all(lane == (pixel & 1u));

        uint4 vis;
        const bool shaded = PeShadedPixel(pixel, size, vis); // quad-uniform
        if (shaded)
        {
            const PeSurfacePoint sp = PeBeginPixel(vis, pixel, (pixel & ~1u) + lane, size);
            const uint offset = pe_constants[vis.x - 1u].materialByteOffset + PE_OPENPBR_INPUTS_OFFSET;
            const PeSurfaceInputs p = pe_material_inputs(pc.shape, pe_materialBytes, offset, sp, sp.nextUv, sp.spriteBlend);

            // MaterialX's subsurface curvature (pe_curvature), on the normal mx_subsurface_bsdf passes it (mtlx_codegen.py
            // check_shade_once_curvature pins that).
            const float3 V = pe_view_direction(sp.P);
            const float3 N = mx_forward_facing_normal(p.geometry_normal, V);
            const float curvature = length(pe_fwidth(N)) / length(pe_fwidth(sp.P));

            if (writer)
            {
                gs_inputs[slot] = p;
                gs_curvature[slot] = curvature;
            }
        }

        if (writer)
            gs_valid[slot] = shaded ? 1u : 0u;
    }
}

[numthreads(8, 8, 1)]
[DerivativeGroupQuad]
void mainCS(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    uint2 tile;
    if (!PeBinTile(pe_bins, pc.bins_count, pc.bins_tiles, group.y * PE_BIN_ROW_TILES + group.x, tile))
        return;

    if ((pc.shadow_debug_mode & 0xFFu) != 0u) // shadow debug views stay LightingPS's
        return;

    uint2 size;
    pe_visibility.GetDimensions(size.x, size.y);

    PeEvaluateTile(tile, local.xy, size);
    GroupMemoryBarrierWithGroupSync();

    // Stage 2: thread i shades pixel i of the tile.
    if (gs_valid[index] == 0u)
        return;

    const uint2 pixel = tile * 8u + local.xy;
    const PeSurfacePoint sp = PeBeginPixel(pe_visibility[pixel], pixel, pixel, size);
    const float3 rawShadingN = gs_inputs[index].geometry_normal;
    pe_shadingN = dot(rawShadingN, rawShadingN) > 1e-6 ? normalize(rawShadingN) : sp.N;
    pe_shade_curvature = gs_curvature[index];
    float3 color = pe_shade_inputs(gs_inputs[index]).rgb;

    if (cb_fogDensity > 0.0f) // LightingPS's distance haze, toward the blurred sky behind the pixel
    {
        const float3 V = normalize(cb_camPos.xyz - sp.P);
        const float fogAmount = 1.0f - exp(-max(length(sp.P - cb_camPos.xyz) - cb_fogStart, 0.0f) * cb_fogDensity);
        color = lerp(color, pe_fogCube.SampleLevel(sampler_pe_fogCube, -V, 2.0f).xyz, fogAmount);
    }

    // MaterialX's colour is scene-linear. Under linear_color the frame stays linear until Tonemap encodes it; otherwise the
    // whole frame is display-referred, so encode here to look as MaterialX's own renderer shows it.
    if (cb_linearColor == 0)
        color = LinearToSrgb(color);

    if (!any(isnan(color)) && !any(isinf(color)))
        pe_viewportOut[pixel] = float4(color, 1.0);
}
