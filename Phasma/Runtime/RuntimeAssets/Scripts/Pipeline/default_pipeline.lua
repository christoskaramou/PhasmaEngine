-- The engine's default render pipeline (Scene Settings > Pipeline). Each value is the scene setting of the same
-- name: the Pipeline panel shows and edits it, a loaded scene keeps its own saved values, and the literals here
-- apply when this script is picked for a scene. A built-in pass runs when its switch is on and the render path
-- needs it. A project pipeline script starts from these with pipeline.base() and adds its own passes from init()
-- with render_graph.add_fullscreen_pass / render_graph.add_pass. exposed_when nests a value under the switch it
-- needs; the Pipeline panel hides it while that switch is off.
exposed {
    -- Culling and geometry
    frustum_culling = true,
    occlusion_culling = false,
    occlusion_culling_bias = 0.002,
    skinned_instancing = false,
    cluster_geometry = false,
    cluster_error_pixels = 1.0,
    cluster_streaming = false,
    cluster_page_pool_mb = 128,
    cluster_debug_mode = 0,
    lod_enabled = true,
    lod_count = 4,
    lod_bias = 1.0,
    lod_distance_1 = 30.0,
    lod_distance_2 = 90.0,
    lod_distance_3 = 250.0,

    -- Shadows
    shadows = true,
    virtual_shadow_maps = false,
    shadow_map_size = 2048,
    vsm_quality = 4, -- 8/16/32/64 new static pages per frame or Custom
    vsm_page_budget = 64,
    num_cascades = 4,
    shadow_distance = 250.0,
    shadow_cascade_lambda = 0.85,
    shadow_normal_bias = 1.5,
    shadow_fade_fraction = 0.15,
    shadow_filter_radius = 0.75,
    sun_angular_diameter = 0.53,
    shadow_lod_bias = 1.0,
    shadow_debug_mode = 0,
    depth_bias_constant = 0.0,
    depth_bias_clamp = 0.0,
    depth_bias_slope = -6.2,

    -- Lighting
    use_Disney_PBR = true,
    physical_point_falloff = false,
    forward_plus = true,
    IBL = true,
    IBL_intensity = 1.0,
    openpbr_env_quality = 4,
    openpbr_env_samples = 8,
    atmosphere = false,
    atmosphere_quality = 2,
    atmosphere_steps = 12,
    clouds = false,
    clouds_quality = 2,
    clouds_steps = 12,
    cloud_coverage = 0.48,
    shafts = false,
    shafts_quality = 2,
    shafts_steps = 12,
    global_illumination = false,
    screen_probes_quality = 2,
    screen_probe_spacing = 16,
    gi_probe_spacing = 2.0,
    gi_intensity = 1.0,
    gi_hysteresis = 0.999,
    gi_traced_visibility = true,
    rt_reflections = true,
    rt_reflections_without_gi = false,
    rt_reflections_quality = 2,
    rt_reflections_max_distance = 10000.0,
    rt_reflections_samples = 9,
    ssao = true,
    ssao_radius = 0.5,
    ssao_bias = 0.025,
    ssao_intensity = 0.5,
    ssao_power = 1.0,
    ssao_quality = 2, -- 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom (ssao_samples)
    ssao_samples = 16,
    gtao = false,
    gtao_radius = 0.5,
    gtao_falloff = 0.615,
    gtao_intensity = 1.0,
    gtao_power = 1.5,
    gtao_quality = 2, -- 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom (gtao_slices, gtao_steps)
    gtao_slices = 3,
    gtao_steps = 3,
    gtao_multi_bounce = true,
    gtao_bent_normals = true,
    ssr = false,
    ssr_quality = 2, -- Low 14, Medium 22, High 30, Ultra 48, Custom below
    ssr_max_steps = 30,
    ssr_thickness = 0.001, -- coefficient of (1 + scale): absolute view depth or orthographic half-height

    -- Post-process (the default profile; post-process zones override it)
    taa = true,
    taa_quality = 2, -- 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom (the four taa_* switches below)
    taa_full_neighborhood = true,
    taa_bicubic_history = true,
    taa_variance_clip = true,
    taa_filtered_current = false,
    upsample_quality = 2, -- used while TAA is off: 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom (upsample_filter)
    upsample_filter = 2,
    cas_sharpening = true,
    cas_sharpness = 0.5,
    fxaa = false,
    fxaa_quality = 2, -- 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom (the two fxaa_* values below)
    fxaa_search_steps = 8,
    fxaa_subpixel = 0.75,
    tonemapping = false,
    exposure_ev = 0.0,
    auto_exposure = false,
    auto_exposure_quality = 2,
    auto_exposure_stride = 2,
    auto_exposure_low_percent = 5,
    auto_exposure_high_percent = 95,
    auto_exposure_min_ev = -8,
    auto_exposure_max_ev = 8,
    auto_exposure_brighten = 1,
    auto_exposure_darken = 3,
    bloom = false,
    bloom_strength = 1.0,
    bloom_range = 1.0,
    bloom_quality = 2, -- 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom (bloom_levels)
    bloom_levels = 4,
    dof = false,
    dof_blur_range = 32.0,
    dof_quality = 2, -- 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom (dof_samples)
    dof_samples = 160,
    motion_blur = true,
    motion_blur_strength = 1.0,
    motion_blur_quality = 2, -- 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom (motion_blur_samples)
    motion_blur_samples = 16,
    color_grading = false,
    color_grading_lift_r = 0.0,
    color_grading_lift_g = 0.0,
    color_grading_lift_b = 0.0,
    color_grading_gamma_r = 1.0,
    color_grading_gamma_g = 1.0,
    color_grading_gamma_b = 1.0,
    color_grading_gain_r = 1.0,
    color_grading_gain_g = 1.0,
    color_grading_gain_b = 1.0,
    color_grading_saturation = 1.0,
    color_grading_contrast = 1.0,
    color_grading_intensity = 1.0,
    color_grading_mask = "",
    color_grading_lut = "",
    color_grading_lut_blend = 1.0,

    -- G-buffer formats ("" = the engine's)
    normal_format = "",
    velocity_format = "",
}

local function under(switch, names)
    local when = {}
    for _, name in ipairs(names) do
        when[name] = switch
    end
    exposed_when(when)
end
under("occlusion_culling", {"occlusion_culling_bias"})
under("cluster_geometry", {"cluster_error_pixels", "cluster_streaming", "cluster_page_pool_mb", "cluster_debug_mode"})
under("lod_enabled", {"lod_count", "lod_bias", "lod_distance_1", "lod_distance_2", "lod_distance_3"})
under("virtual_shadow_maps", {"vsm_quality", "vsm_page_budget"})
under("shadows", {"virtual_shadow_maps", "shadow_map_size", "num_cascades", "shadow_distance", "shadow_cascade_lambda",
                  "shadow_normal_bias", "shadow_fade_fraction", "shadow_filter_radius", "sun_angular_diameter",
                  "shadow_lod_bias", "shadow_debug_mode", "depth_bias_constant", "depth_bias_clamp", "depth_bias_slope"})
under("IBL", {"IBL_intensity"})
under("atmosphere", {"atmosphere_quality", "atmosphere_steps"})
under("clouds", {"clouds_quality", "clouds_steps", "cloud_coverage"})
under("shafts", {"shafts_quality", "shafts_steps"})
under("global_illumination", {
                              "gi_probe_spacing", "gi_intensity", "gi_hysteresis", "gi_traced_visibility"})
under("rt_reflections", {"rt_reflections_without_gi", "rt_reflections_quality", "rt_reflections_max_distance", "rt_reflections_samples"})
under("ssao", {"ssao_radius", "ssao_bias", "ssao_intensity", "ssao_power", "ssao_quality", "ssao_samples"})
under("gtao", {"gtao_radius", "gtao_falloff", "gtao_intensity", "gtao_power", "gtao_quality", "gtao_slices", "gtao_steps",
               "gtao_multi_bounce", "gtao_bent_normals"})
under("taa", {"taa_quality", "taa_full_neighborhood", "taa_bicubic_history", "taa_variance_clip", "taa_filtered_current"})
under("cas_sharpening", {"cas_sharpness"}) -- sharpening runs after TAA or the spatial upscale
under("ssr", {"ssr_quality", "ssr_max_steps", "ssr_thickness"})
under("auto_exposure", {"auto_exposure_quality", "auto_exposure_stride",
                        "auto_exposure_low_percent", "auto_exposure_high_percent",
                        "auto_exposure_min_ev", "auto_exposure_max_ev",
                        "auto_exposure_brighten", "auto_exposure_darken"})
under("fxaa", {"fxaa_quality", "fxaa_search_steps", "fxaa_subpixel"})
under("bloom", {"bloom_strength", "bloom_range", "bloom_quality", "bloom_levels"})
under("dof", {"dof_blur_range", "dof_quality", "dof_samples"})
under("motion_blur", {"motion_blur_strength", "motion_blur_quality", "motion_blur_samples"})
under("color_grading", {"color_grading_lift_r", "color_grading_lift_g", "color_grading_lift_b", "color_grading_gamma_r",
                        "color_grading_gamma_g", "color_grading_gamma_b", "color_grading_gain_r", "color_grading_gain_g",
                        "color_grading_gain_b", "color_grading_saturation", "color_grading_contrast",
                        "color_grading_intensity", "color_grading_mask", "color_grading_lut", "color_grading_lut_blend"})
