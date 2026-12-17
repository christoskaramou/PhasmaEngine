#include "PipelineControls.h"
#include "API/RHI.h"
#include "GUI/Helpers.h"
#include "Render/SceneRenderGraph.h"
#include "RenderPasses/LightPass.h"
#include "RenderPasses/RayTracingPass.h"

namespace pe
{
    namespace
    {
        // Shadows and Forward+ change the lighting passes' bindings.
        void UpdateLightingDescriptorSets()
        {
            if (auto *pass = GetGlobalComponent<LightOpaquePass>())
                pass->UpdateDescriptorSets();
            if (auto *pass = GetGlobalComponent<LightTransparentPass>())
                pass->UpdateDescriptorSets();
            if (auto *pass = GetGlobalComponent<RayTracingPass>())
                pass->UpdateDescriptorSets();
        }

        std::vector<std::string> FindPipelineScripts()
        {
            std::vector<std::string> paths;
            std::error_code ec;
            const std::filesystem::path root(Path::Assets);
            for (auto it = std::filesystem::recursive_directory_iterator(root / "Scripts" / "Pipeline", std::filesystem::directory_options::skip_permission_denied, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            {
                if (it->path().extension() == ".lua")
                    paths.push_back(it->path().lexically_relative(root).generic_string());
            }
            std::sort(paths.begin(), paths.end());
            return paths;
        }

        bool DrawPipelineScriptPicker(ScriptSystem &ss)
        {
            auto &gs = Settings::Get<SceneSettings>();
            static std::vector<std::string> s_scripts;
            constexpr const char *kDefault = "Engine default";
            bool changed = false;
            if (ImGui::BeginCombo(ui::LabelLeft("Pipeline Script", 11.f), gs.pipeline_script.empty() ? kDefault : gs.pipeline_script.c_str()))
            {
                if (ImGui::IsWindowAppearing())
                {
                    s_scripts = FindPipelineScripts();
                    for (const std::string &name : ss.ListCppPipelineScripts())
                        s_scripts.push_back("cpp:" + name);
                }
                std::string picked = gs.pipeline_script;
                if (ImGui::Selectable(kDefault, gs.pipeline_script.empty()))
                    picked.clear();
                ui::ItemTooltip(ScriptSystem::kDefaultPipelineScript);
                for (const std::string &path : s_scripts)
                {
                    if (ImGui::Selectable(path.c_str(), path == gs.pipeline_script))
                        picked = path;
                    ui::ItemTooltip("Switch to this pipeline script and apply its exposed defaults.");
                }
                ImGui::EndCombo();
                if (picked != gs.pipeline_script)
                {
                    gs.pipeline_script = picked;
                    ss.ReloadPipelineScript();
                    UpdateLightingDescriptorSets();
                    changed = true;
                }
            }
            ui::ItemTooltip("The script that sets up this scene's passes: a .lua under Scripts/Pipeline, or a C++ pipeline script "
                            "(cpp:) from the game module. Picking one applies its values.");
            return changed;
        }

        struct SettingTooltipEntry
        {
            std::string_view key;
            const char *hint;
        };

        constexpr SettingTooltipEntry kPipelineSettingTooltips[] = {
            // Culling and geometry
            {"frustum_culling", "Skip meshes and clusters outside the active camera or shadow frustum on the GPU."},
            {"occlusion_culling", "Two-phase Hi-Z occlusion culling: skips objects hidden behind nearer opaque geometry."},
            {"occlusion_culling_bias", "Depth bias added during Hi-Z occlusion tests to avoid false culling at grazing silhouettes."},
            {"skinned_instancing", "Batch multiple animated instances sharing a skeleton into instanced draws."},
            {"cluster_geometry", "Nanite-style cluster LOD: GPU BVH traversal, split HW/SW visibility-buffer rasterization, and shadow cluster culling for static opaque meshes."},
            {"cluster_error_pixels", "Maximum allowed geometric error in screen pixels before a cluster refines to finer detail (lower = sharper, higher = faster)."},
            {"cluster_streaming", "Stream 64 KiB cluster index pages asynchronously from cooked .pemesh files into a fixed-size GPU page pool."},
            {"cluster_page_pool_mb", "VRAM budget in MiB for the streamed cluster index page pool (clamped 1 to 1024 MiB)."},
            {"cluster_debug_mode", "Live Nanite cluster debug view: Off, Triangles (per-triangle + wireframe), Clusters (per-meshlet), HW vs SW Raster (Blue=HW, Green=SW), Triangle Density (pixel area heat map), or Streaming Pages (pool slot + coarse fallback)."},
            {"lod_enabled", "Switch non-clustered meshes to coarser LOD levels at distance."},
            {"lod_count", "Maximum number of generated mesh LOD levels to use (1 to 4)."},
            {"lod_bias", "Multiplier on LOD switch distances (>1 keeps high detail farther away, <1 drops sooner)."},
            {"lod_distance_1", "World-unit distance from nearest mesh AABB point where LOD 1 activates."},
            {"lod_distance_2", "World-unit distance from nearest mesh AABB point where LOD 2 activates."},
            {"lod_distance_3", "World-unit distance from nearest mesh AABB point where LOD 3 activates."},

            // Shadows
            {"shadows", "Enable directional sun shadow mapping (cascaded shadow maps or virtual shadow maps)."},
            {"virtual_shadow_maps", "Cached Virtual Shadow Maps (6 clipmaps, 8192x8192 virtual, 2048x2048 physical atlas). Only renders dirty pages; falls back to CSM when OpenPBR, transmission, or hinge shadows are active."},
            {"vsm_quality", "New static pages per frame: 8 / 16 / 32 / 64 / Custom."},
            {"vsm_page_budget", "Maximum new static virtual shadow pages rendered per frame (1-64)."},
            {"shadow_map_size", "Resolution in pixels of each cascaded shadow map texture (e.g. 1024, 2048, 4096)."},
            {"num_cascades", "Number of directional shadow cascades splitting the camera view frustum (1 to 4)."},
            {"shadow_distance", "Maximum world-unit distance from the camera that receives directional shadows."},
            {"shadow_cascade_lambda", "Split distribution between linear (0.0) and logarithmic (1.0) cascade spacing."},
            {"shadow_normal_bias", "Offset shadow receivers along their surface normal (in shadow texels) to suppress shadow acne."},
            {"shadow_fade_fraction", "Fraction of the farthest shadow distance over which shadows fade out smoothly."},
            {"shadow_filter_radius", "Directional shadow radius in texels. Above 2, conventional shadows search for blockers to vary softness."},
            {"sun_angular_diameter", "Apparent angular diameter of the sun in degrees used for soft shadow penumbra estimation."},
            {"shadow_lod_bias", "Cluster/mesh LOD error multiplier for shadow casters (>1 renders coarser shadow geometry for speed)."},
            {"shadow_debug_mode", "Shadow debug overlay: Off, Cascades / VSM Clipmaps (with page grid), Raw Shadow Visibility, or VSM Page Grid & Residency (physical atlas slots + coarse fallback)."},
            {"depth_bias_constant", "Constant raster depth bias applied while rendering shadow maps."},
            {"depth_bias_clamp", "Maximum clamp applied to shadow depth bias (0 = unclamped)."},
            {"depth_bias_slope", "Slope-scaled raster depth bias applied while rendering shadow maps to reduce grazing acne."},

            // Lighting
            {"use_Disney_PBR", "Use Disney diffuse + GGX specular BRDF instead of simplified Lambert + Schlick."},
            {"physical_point_falloff", "Use physically based inverse-square attenuation (1/d^2) for point, spot, and area lights instead of softened 1/(d^2 + 1)."},
            {"forward_plus", "Tiled light culling for local point, spot, and area lights before shading."},
            {"IBL", "Image-based ambient lighting and reflections sampled from the active sky environment."},
            {"IBL_intensity", "Multiplier on sky image-based lighting contribution."},
            {"global_illumination", "Hardware ray-traced diffuse GI and screen-space probe bounce lighting (requires RT support; forces HDR)."},
            {"openpbr_env_quality", "OpenPBR environment samples per lobe: 2, 4, 8, 16 or Custom (1-512)."},
            {"screen_probes_quality", "Screen probe spacing in render pixels: Low 32, Medium 24, High 16, Ultra 8. Custom: spacing below. World probe rays: Low 96, Medium 160, otherwise 256."},
            {"screen_probe_spacing", "Custom tier only: 8 to 32 render pixels, rounded to the nearest multiple of 8 (ties up)."},
            {"gi_probe_spacing", "World-unit spacing between irradiance probes in the GI volume."},
            {"gi_intensity", "Multiplier on indirect global illumination bounce radiance."},
            {"gi_hysteresis", "Temporal blend weight for GI probe history (higher = smoother and less noise, slower to react to light changes)."},
            {"gi_traced_visibility", "Trace shadow rays during GI probe updates for accurate indirect occlusion."},
            {"rt_reflections", "Traced reflections replace SSR when GI or standalone tracing is enabled. Off: SSR, if enabled, and sky/cubemap specular."},
            {"rt_reflections_without_gi", "Allow reflection probes and traced specular without diffuse GI."},
            {"rt_reflections_quality", "GI reflection distance (world units) / spatial taps: Low 50/5, Medium 250/7, High 10000/9, "
                                       "Ultra 10000/17. Custom uses the values below. At most one reflection ray per eligible pixel."},
            {"rt_reflections_max_distance", "Custom tier only: maximum trace distance in world units (1 to 10000)."},
            {"rt_reflections_samples", "Custom tier only: spatial resolve taps including the centre (1 to 17), not rays."},
            {"ssao", "Screen-Space Ambient Occlusion (FFX CACAO) for contact darkening in crevices (superseded when GTAO is on)."},
            {"ssao_radius", "World-space sampling radius for SSAO occlusion checks."},
            {"ssao_bias", "Angle/depth threshold that ignores shallow surface variations to prevent SSAO self-occlusion."},
            {"ssao_intensity", "Strength multiplier applied to SSAO darkening."},
            {"ssao_power", "Contrast exponent shaping the SSAO falloff curve."},
            {"ssao_quality", "SSAO samples per pixel. Low 8, Medium 12, High 16, Ultra 32. Custom: the sample count below."},
            {"ssao_samples", "Custom tier only: sample count per pixel for SSAO (higher = cleaner, higher GPU cost)."},
            {"gtao", "Ground Truth Ambient Occlusion (supersedes SSAO when enabled)."},
            {"gtao_radius", "World-space horizon search radius for GTAO."},
            {"gtao_falloff", "Distance falloff curve controlling how quickly distant occluders fade out."},
            {"gtao_intensity", "Strength multiplier applied to GTAO darkening."},
            {"gtao_power", "Contrast exponent shaping the GTAO occlusion curve."},
            {"gtao_quality", "GTAO slices x steps per pixel. Low 1x2, Medium 2x2, High 3x3, Ultra 8x4. Custom: the two values below."},
            {"gtao_slices", "Custom tier only: number of directional horizon slices sampled per pixel in GTAO."},
            {"gtao_steps", "Custom tier only: number of raymarch steps along each GTAO horizon slice."},
            {"gtao_multi_bounce", "Approximate colored multi-bounce inter-reflections using surface albedo (Jimenez et al.)."},
            {"gtao_bent_normals", "Use the unoccluded horizon direction to steer diffuse IBL and specular occlusion."},
            {"ssr", "Screen-Space Reflections for glossy surfaces (disabled automatically when GI's ray-traced reflections are on)."},
            {"ssr_quality", "Maximum march steps: Low 14, Medium 22, High 30, Ultra 48 (stochastic GGX with TAA). Custom uses the step limit below."},
            {"ssr_max_steps", "Custom only: 5 to 64 march steps. Ray angle determines the budget from 5 to this maximum."},
            {"ssr_thickness", "All tiers: hit tolerance = coefficient (0.0001 to 0.01) times (1 + scale). "
                              "Scale is absolute view depth in perspective or half the view height in orthographic projection."},

            // Post-process
            {"taa", "Temporal Anti-Aliasing: jitters the camera and blends history frames to smooth jagged edges and shimmer."},
            {"taa_quality", "TAA work per pixel. Low: 5-tap cross, bilinear history. Medium: 3x3 colour neighbourhood, bicubic history. "
                            "High: adds variance clipping. Ultra: adds filtered reconstruction of the current frame. Custom: the four switches below."},
            {"taa_full_neighborhood", "Custom tier only: sample 3x3 colours and check depth at the centre and four corners. "
                                      "When off, both use the centre and four axial neighbours."},
            {"taa_bicubic_history", "Custom tier only: Catmull-Rom history sampling (sharper in motion) instead of bilinear."},
            {"taa_variance_clip", "Custom tier only: clip history to the neighbourhood's mean and deviation (less ghosting)."},
            {"taa_filtered_current", "Custom tier only: Gaussian reconstruction of the current frame (smoother edges, slightly softer)."},
            {"upsample_quality", "Spatial upscale from render resolution to the output, used while TAA is off (a plain copy when the sizes match). "
                                 "Low: bilinear. Medium: Catmull-Rom. High: Lanczos-2. Ultra: edge-adaptive (stretches the filter along edges). "
                                 "Medium and up clamp to the nearest texels so edges do not ring. Custom: the filter below."},
            {"upsample_filter", "Custom tier only: 0 bilinear, 1 Catmull-Rom, 2 Lanczos-2, 3 edge-adaptive."},
            {"cas_sharpening", "Robust Contrast Adaptive Sharpening, run once on the final image after TAA or the spatial upscale. "
                               "Limited so edges cannot overshoot into halos, and eased off on isolated noisy pixels."},
            {"cas_sharpness", "Sharpening strength for CAS (0 = none, 1 = maximum)."},
            {"fxaa", "Fast Approximate Anti-Aliasing. Stacks with TAA when both are on (no automatic disable): with an LDR scene "
                     "it smooths the render-resolution image before TAA, with HDR it runs on the final image after tonemapping "
                     "and sharpening, which softens the sharpening. Most scenes want one or the other."},
            {"fxaa_quality", "FXAA work per pixel. Low: the original single-pass blur. Medium, High, Ultra: walk each edge 4, 8 or 12 "
                             "taps to find its ends, with sub-pixel smoothing 0.5, 0.75 or 1. Custom: the two values below."},
            {"fxaa_search_steps", "Custom tier only: edge-search taps each way (0 = the Low tier's single-pass blur, up to 12)."},
            {"fxaa_subpixel", "Custom tier only: smoothing of features smaller than a pixel (0 keeps them sharp, 1 smooths fully)."},
            {"tonemapping", "Apply ACES filmic tone mapping when converting scene color to display range."},
            {"exposure_ev", "Manual exposure in stops (0 = unchanged, +1 doubles the brightness), applied before tone mapping. "
                            "Takes effect whenever the Tonemap pass runs: with HDR, or with Tonemapping on."},
            {"auto_exposure", "Meter scene luminance toward 18% gray when HDR or Tonemapping runs. Manual EV adds compensation."},
            {"auto_exposure_quality", "Sample every 8/4/2/1 pixels on each axis for Low/Medium/High/Ultra. Custom uses stride."},
            {"auto_exposure_stride", "Custom only: spacing between samples on each axis (1 to 16 pixels)."},
            {"auto_exposure_low_percent", "Ignore luminance below this percentile (0 to 99%)."},
            {"auto_exposure_high_percent", "Ignore luminance above this percentile (at least one point above Low, up to 100%)."},
            {"auto_exposure_min_ev", "Lowest automatic exposure in stops (-16 to +16 EV), before compensation."},
            {"auto_exposure_max_ev", "Highest automatic exposure in stops (Minimum to +16 EV), before compensation."},
            {"auto_exposure_brighten", "Exposure increase in dark scenes (0.01 to 20 EV/s)."},
            {"auto_exposure_darken", "Exposure decrease in bright scenes (0.01 to 20 EV/s)."},
            {"bloom", "Bright-pass glow halo around high-luminance highlights and emissive surfaces."},
            {"bloom_strength", "Intensity multiplier of the bloom glow added to the final image."},
            {"bloom_range", "Spread/radius scale of the bloom blur kernel."},
            {"bloom_quality", "Glow levels rendered and blended. Low 2, Medium 3, High and Ultra 4 (the widest levels are skipped "
                              "and the last one kept takes their weight). Custom: the level count below."},
            {"bloom_levels", "Custom tier only: glow levels, 2 to 4."},
            {"dof", "Physically based Depth of Field driven by the active camera's Lens (f-stop, focus distance, sensor height)."},
            {"dof_blur_range", "Maximum circle-of-confusion blur radius in pixels for Depth of Field."},
            {"dof_quality", "Outer gather taps per pixel (same blur size, fewer taps = noisier). Low 48, Medium 96, High 160, "
                            "Ultra 256. Custom: the tap count below."},
            {"dof_samples", "Custom tier only: outer gather taps per pixel, 16 to 256."},
            {"motion_blur", "Per-pixel directional blur along screen-space velocity vectors."},
            {"motion_blur_strength", "Scale factor on motion-blur smear length."},
            {"motion_blur_quality", "Taps along each pixel's velocity. Low 6, Medium 10, High 16, Ultra 24. Custom: the sample count below."},
            {"motion_blur_samples", "Custom tier only: number of taps along each pixel's velocity vector (higher = smoother blur, higher GPU cost)."},
            {"color_grading", "Lift/Gamma/Gain color wheels plus saturation, contrast, and optional strength mask."},
            {"color_grading_lift_r", "Shadow (dark-tone) red channel offset."},
            {"color_grading_lift_g", "Shadow (dark-tone) green channel offset."},
            {"color_grading_lift_b", "Shadow (dark-tone) blue channel offset."},
            {"color_grading_gamma_r", "Midtone red channel power adjustment."},
            {"color_grading_gamma_g", "Midtone green channel power adjustment."},
            {"color_grading_gamma_b", "Midtone blue channel power adjustment."},
            {"color_grading_gain_r", "Highlight (bright-tone) red channel multiplier."},
            {"color_grading_gain_g", "Highlight (bright-tone) green channel multiplier."},
            {"color_grading_gain_b", "Highlight (bright-tone) blue channel multiplier."},
            {"color_grading_saturation", "Overall color saturation multiplier (0 = grayscale, 1 = neutral)."},
            {"color_grading_contrast", "Midtone contrast multiplier (1 = neutral)."},
            {"color_grading_intensity", "Blend weight between the ungraded image (0) and full color grading (1)."},
            {"color_grading_mask", "Optional Assets-relative grayscale texture modulating color grading strength across the screen."},

            // G-buffer formats
            {"normal_format", "Override G-buffer normal render target format (empty = engine default)."},
            {"velocity_format", "Override G-buffer velocity render target format (empty = engine default)."},
        };
    } // namespace

    namespace
    {
        // Indexed by QualityTier (Settings.h).
        constexpr const char *kQualityTierNames[] = {"Low", "Medium", "High", "Ultra", "Custom"};

        bool DrawDebugModeCombo(const char *label,
                                const sol::object &value,
                                const char *const *items,
                                int count,
                                int &outSelected)
        {
            const int current = value.is<double>() ? static_cast<int>(value.as<double>()) : 0;
            outSelected = std::clamp(current, 0, count - 1);
            return ImGui::Combo(ui::LabelLeft(label, 11.f), &outSelected, items, count);
        }
    } // namespace

    const char *PipelineSettingTooltip(std::string_view name)
    {
        for (const SettingTooltipEntry &entry : kPipelineSettingTooltips)
        {
            if (entry.key == name)
                return entry.hint;
        }

        return nullptr;
    }

    bool DrawExposedValues(const std::vector<ExposedVar> &vars, lua_State *L,
                           const std::function<sol::object(const ExposedVar &)> &get,
                           const std::function<void(const ExposedVar &, const sol::object &)> &set,
                           const char *tooltip,
                           const std::function<const char *(const ExposedVar &)> &varTooltip)
    {
        // A value nests under the bool value its exposed_when names; anything else is a root.
        std::unordered_map<std::string, std::vector<const ExposedVar *>> children;
        std::vector<const ExposedVar *> roots;
        for (const ExposedVar &var : vars)
        {
            const bool nested = !var.shownWhen.empty() && std::any_of(vars.begin(), vars.end(), [&](const ExposedVar &v)
                                                                      { return v.name == var.shownWhen && v.type == ExposedVar::Type::Bool; });
            (nested ? children[var.shownWhen] : roots).push_back(&var);
        }
        bool changed = false;
        std::function<void(const ExposedVar &)> draw = [&](const ExposedVar &var)
        {
            const auto sibling = [&](std::string_view key, double fallback)
            {
                for (const auto &candidate : vars)
                {
                    if (candidate.name != key)
                        continue;

                    const auto field = get(candidate);
                    if (field.is<double>() && std::isfinite(field.as<double>()))
                        return field.as<double>();

                    break;
                }

                return fallback;
            };

            if (var.name == "vsm_page_budget" && sibling("vsm_quality", 4.0) != 4.0)
                return;

            if (var.name == "auto_exposure_stride" && sibling("auto_exposure_quality", 4.0) != 4.0)
                return;

            if (var.name == "openpbr_env_samples" && sibling("openpbr_env_quality", 4.0) != 4.0)
                return;

            if (var.name == "atmosphere_steps" || var.name == "clouds_steps" || var.name == "shafts_steps")
            {
                if (sibling(var.name.substr(0, var.name.size() - 6) + "_quality", 4.0) != 4.0)
                    return;
            }

            const sol::object value = get(var);
            const std::string label = ui::ExposedLabel(var.name);
            sol::object edited;
            bool open = false;
            ImGui::PushID(var.name.c_str());
            switch (var.type)
            {
            case ExposedVar::Type::Bool:
            {
                bool flag = value.is<bool>() && value.as<bool>();
                if (ImGui::Checkbox(label.c_str(), &flag))
                    edited = sol::make_object(L, flag);
                open = flag;
                break;
            }
            case ExposedVar::Type::Number:
            {
                if (var.name == "cluster_debug_mode")
                {
                    static constexpr const char *kClusterDebugModes[] = {
                        "Off",
                        "Triangles",
                        "Clusters",
                        "HW vs SW Raster",
                        "Triangle Density (LOD)",
                        "Streaming Pages",
                    };
                    int selected = 0;

                    if (DrawDebugModeCombo(label.c_str(),
                                           value,
                                           kClusterDebugModes,
                                           IM_ARRAYSIZE(kClusterDebugModes),
                                           selected))
                        edited = sol::make_object(L, static_cast<double>(selected));
                }
                else if (var.name == "shadow_debug_mode")
                {
                    static constexpr const char *kShadowDebugModes[] = {
                        "Off",
                        "Cascades / VSM Clipmaps",
                        "Raw Shadow",
                        "VSM Page Grid & Residency",
                    };
                    int selected = 0;

                    if (DrawDebugModeCombo(label.c_str(),
                                           value,
                                           kShadowDebugModes,
                                           IM_ARRAYSIZE(kShadowDebugModes),
                                           selected))
                        edited = sol::make_object(L, static_cast<double>(selected));
                }
                else if (var.name == "ssr_quality" || var.name == "auto_exposure_quality")
                {
                    const double number = value.is<double>() ? value.as<double>() : 2.0;
                    const bool valid = number >= 0 && number <= 4 && std::trunc(number) == number;
                    int tier = valid ? static_cast<int>(number) : 2;
                    if (ImGui::Combo(ui::LabelLeft(label.c_str(), 11.f), &tier, kQualityTierNames,
                                     IM_ARRAYSIZE(kQualityTierNames)))
                        edited = sol::make_object(L, static_cast<double>(tier));
                }
                else if (var.name == "vsm_page_budget")
                {
                    const double number = value.is<double>() ? value.as<double>() : 64.0;
                    int pages = std::isfinite(number) ? static_cast<int>(std::clamp(number, 1.0, 64.0)) : 64;
                    if (ImGui::SliderInt(ui::LabelLeft(label.c_str()), &pages, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp))
                        edited = sol::make_object(L, static_cast<double>(pages));
                }
                else if (var.name == "auto_exposure_stride")
                {
                    const double number = value.is<double>() ? value.as<double>() : 2.0;
                    int stride = std::isfinite(number) ? static_cast<int>(std::clamp(number, 1.0, 16.0)) : 2;
                    if (ImGui::SliderInt(ui::LabelLeft(label.c_str()), &stride, 1, 16, "%d px", ImGuiSliderFlags_AlwaysClamp))
                        edited = sol::make_object(L, static_cast<double>(stride));
                }
                else if (var.name.starts_with("auto_exposure_"))
                {
                    float low = 0.01f;
                    float high = 20.f;
                    const char *format = "%.2f EV/s";
                    if (var.name.ends_with("_percent"))
                    {
                        const bool upper = var.name == "auto_exposure_high_percent";
                        const double lower = upper ? sibling("auto_exposure_low_percent", 5.0) : 0.0;
                        low = upper ? static_cast<float>(std::clamp(lower, 0.0, 99.0)) + 1.f : 0.f;
                        high = upper ? 100.f : 99.f;
                        format = "%.2f %%";
                    }
                    else if (var.name.ends_with("_ev"))
                    {
                        const bool upper = var.name == "auto_exposure_max_ev";
                        const double lower = upper ? sibling("auto_exposure_min_ev", -8.0) : -16.0;
                        low = static_cast<float>(std::clamp(lower, -16.0, 16.0));
                        high = 16.f;
                        format = "%.2f EV";
                    }

                    const double n = value.is<double>() ? value.as<double>() : low;
                    float v = std::isfinite(n) ? static_cast<float>(std::clamp(n, double(low), double(high))) : low;
                    const auto flags = ImGuiSliderFlags_AlwaysClamp;
                    if (ImGui::SliderFloat(ui::LabelLeft(label.c_str()), &v, low, high, format, flags))
                        edited = sol::make_object(L, static_cast<double>(v));
                }
                else if (var.name == "ssr_max_steps")
                {
                    const double number = value.is<double>() ? value.as<double>() : 30.0;
                    int steps = std::isfinite(number) ? static_cast<int>(std::clamp(number, 5.0, 64.0)) : 30;
                    if (ImGui::SliderInt(ui::LabelLeft(label.c_str()), &steps, 5, 64, "%d", ImGuiSliderFlags_AlwaysClamp))
                        edited = sol::make_object(L, static_cast<double>(steps));
                }
                else if (var.name == "ssr_thickness")
                {
                    const double number = value.is<double>() ? value.as<double>() : 0.001;
                    float thickness = std::isfinite(number) ? static_cast<float>(std::clamp(number, 0.0001, 0.01)) : 0.001f;
                    if (ImGui::SliderFloat(ui::LabelLeft(label.c_str()), &thickness, 0.0001f, 0.01f,
                                           "%.5f", ImGuiSliderFlags_AlwaysClamp))
                        edited = sol::make_object(L, static_cast<double>(thickness));
                }
                else if (var.name.ends_with("_quality"))
                {
                    int selected = 0;

                    if (DrawDebugModeCombo(label.c_str(),
                                           value,
                                           kQualityTierNames,
                                           IM_ARRAYSIZE(kQualityTierNames),
                                           selected))
                        edited = sol::make_object(L, static_cast<double>(selected));
                }
                else
                {
                    double number = value.is<double>() ? value.as<double>() : 0.0;
                    const float speed = static_cast<float>(0.01 * std::max(1.0, std::abs(number)));
                    if (ImGui::DragScalar(ui::LabelLeft(label.c_str()), ImGuiDataType_Double, &number, speed, nullptr, nullptr, "%.4g"))
                        edited = sol::make_object(L, number);
                }
                break;
            }
            case ExposedVar::Type::String:
            {
                char buffer[256];
                std::snprintf(buffer, sizeof(buffer), "%s", value.is<std::string>() ? value.as<std::string>().c_str() : "");
                if (ImGui::InputText(ui::LabelLeft(label.c_str(), 11.f), buffer, sizeof(buffer)))
                    edited = sol::make_object(L, std::string(buffer));
                break;
            }
            }
            const char *resolvedTooltip = varTooltip ? varTooltip(var) : nullptr;
            if (!resolvedTooltip)
                resolvedTooltip = tooltip;
            if (resolvedTooltip)
                ui::ItemTooltip(resolvedTooltip);
            ImGui::PopID();
            if (edited.valid())
            {
                set(var, edited);
                changed = true;
            }
            if (const auto it = children.find(var.name); open && it != children.end())
            {
                const ui::ChildValues nested;
                for (const ExposedVar *child : it->second)
                    draw(*child);
            }
        };
        for (const ExposedVar *root : roots)
            draw(*root);
        return changed;
    }

    bool DrawPipelineRenderPathControls()
    {
        auto &gs = Settings::Get<SceneSettings>();
        bool changed = false;

#if !defined(PE_WEB) // the web has no ray tracing
        {
            const char *rtModeNames[] = {"Raster", "Hybrid", "Ray Tracing", "Path Tracing", "Live Path Tracing"};
            const bool rtSupported = RHII.GetCaps().rayTracing;
            const int currentMode = static_cast<int>(ClampRenderModeToRayTracingSupport(gs.render_mode, rtSupported));
            const bool fallback = gs.requested_render_mode != gs.render_mode;
            const char *preview = fallback && !rtSupported ? "Raster (fallback)" : rtModeNames[currentMode];
            if (ImGui::BeginCombo(ui::LabelLeft("Render Mode", 11.f), preview))
            {
                const int modeCount = rtSupported ? IM_ARRAYSIZE(rtModeNames) : 1;
                for (int i = 0; i < modeCount; ++i)
                {
                    const auto mode = static_cast<RenderMode>(i);
                    const bool selected = mode == gs.requested_render_mode;
                    if (ImGui::Selectable(rtModeNames[i], selected) && !selected)
                    {
                        changed = true;
                        EventSystem::PushEvent(EventType::SetRenderMode, mode);
                    }
                }

                ImGui::EndCombo();
            }
            ui::ItemTooltip("Path Tracing accumulates samples while the scene and camera are still.\n"
                            "Live Path Tracing denoises each frame and reuses samples during motion.");
        }
#endif

        changed |= ImGui::Checkbox("HDR Scene Color", &gs.hdr);
        ui::ItemTooltip("Preserve bright lighting for tone mapping and scene bloom before the HUD. Uses more GPU memory; GI enables this automatically.");
        changed |= ImGui::Checkbox("Linear Color", &gs.linear_color);
        ui::ItemTooltip("Decode sRGB colour textures and colours before lighting and encode the image once at the end, as Unreal does. Forces HDR scene color and changes how the scene looks.");

#if !defined(PE_WEB) // OpenPBR is desktop only
        changed |= ImGui::Checkbox("OpenPBR", &gs.openpbr);
        ui::ItemTooltip("Shade MaterialX OpenPBR Surface materials via the desktop visibility buffer and compute material passes.");
        changed |= ImGui::Checkbox("OpenPBR debug view", &gs.openpbr_debug);
        ui::ItemTooltip("Write OpenPBR visibility-buffer reconstruction diagnostic codes to the visibility_debug target.");
#endif

        bool dynamicRendering = gs.dynamic_rendering;
        ImGui::BeginDisabled(!RHII.GetCaps().dynamicRendering);
        if (ImGui::Checkbox("Dynamic Rendering", &dynamicRendering))
        {
            changed = true;
            EventSystem::PushEvent(EventType::DynamicRendering, dynamicRendering);
        }
        ImGui::EndDisabled();
        ui::ItemTooltip("Toggle Vulkan dynamic rendering path when supported.");
        return changed;
    }

    static void DrawRenderQualityReport()
    {
        if (!ImGui::TreeNode("Render quality: requested -> effective"))
            return;

        ImGui::TextWrapped("Based on the latest pass schedule, not GPU timings.");
        const auto report = GetRenderQualityReport();
        if (report.empty())
            ImGui::TextWrapped("No render quality data available.");

        for (const auto &status : report)
        {
            ImGui::TextWrapped("%s: %s -> %s", status.feature.c_str(), status.requested.c_str(), status.effective.c_str());
            if (!status.reason.empty())
                ImGui::TextWrapped("Reason: %s", status.reason.c_str());

            if (!status.detail.empty())
                ImGui::TextWrapped("%s", status.detail.c_str());
        }

        ImGui::TreePop();
    }

    bool DrawPipelineControls()
    {
        bool changed = DrawPipelineRenderPathControls();
        DrawRenderQualityReport();

        if (!HasGlobalSystem<ScriptSystem>()) // the Animator runs no scripts
            return changed;
        ScriptSystem *ss = GetGlobalSystem<ScriptSystem>();
        changed |= DrawPipelineScriptPicker(*ss);

        const std::vector<ExposedVar> *values = ss->GetPipelineValues();
        if (!values)
        {
            ImGui::TextDisabled("The pipeline script did not load; the console has the error.");
            return changed;
        }
        ImGui::SeparatorText("Values");
        changed |= DrawExposedValues(
            *values,
            ss->GetLua().lua_state(),
            [ss](const ExposedVar &var)
            { return ss->GetPipelineValue(var); },
            [ss](const ExposedVar &var, const sol::object &value)
            {
                ss->SetPipelineValue(var, value);
                if (var.name == "shadows" || var.name == "forward_plus")
                    UpdateLightingDescriptorSets();
            },
            "Custom value exposed by the active pipeline script.",
            [](const ExposedVar &var)
            { return PipelineSettingTooltip(var.name); });
        return changed;
    }
} // namespace pe
