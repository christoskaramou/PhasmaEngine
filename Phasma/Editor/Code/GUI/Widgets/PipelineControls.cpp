#include "PipelineControls.h"
#include "API/RHI.h"
#include "GUI/Helpers.h"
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
            if (ImGui::BeginCombo(ui::LabelAbove("Pipeline Script"), gs.pipeline_script.empty() ? kDefault : gs.pipeline_script.c_str()))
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
            {"shadow_map_size", "Resolution in pixels of each cascaded shadow map texture (e.g. 1024, 2048, 4096)."},
            {"num_cascades", "Number of directional shadow cascades splitting the camera view frustum (1 to 4)."},
            {"shadow_distance", "Maximum world-unit distance from the camera that receives directional shadows."},
            {"shadow_cascade_lambda", "Split distribution between linear (0.0) and logarithmic (1.0) cascade spacing."},
            {"shadow_normal_bias", "Offset shadow receivers along their surface normal (in shadow texels) to suppress shadow acne."},
            {"shadow_fade_fraction", "Fraction of the farthest shadow distance over which shadows fade out smoothly."},
            {"shadow_filter_radius", "PCF filter kernel radius in shadow texels for softer directional shadow edges."},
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
            {"gi_probe_spacing", "World-unit spacing between irradiance probes in the GI volume."},
            {"gi_intensity", "Multiplier on indirect global illumination bounce radiance."},
            {"gi_hysteresis", "Temporal blend weight for GI probe history (higher = smoother and less noise, slower to react to light changes)."},
            {"gi_traced_visibility", "Trace shadow rays during GI probe updates for accurate indirect occlusion."},
            {"ssao", "Screen-Space Ambient Occlusion (FFX CACAO) for contact darkening in crevices (superseded when GTAO is on)."},
            {"ssao_radius", "World-space sampling radius for SSAO occlusion checks."},
            {"ssao_bias", "Angle/depth threshold that ignores shallow surface variations to prevent SSAO self-occlusion."},
            {"ssao_intensity", "Strength multiplier applied to SSAO darkening."},
            {"ssao_power", "Contrast exponent shaping the SSAO falloff curve."},
            {"ssao_samples", "Sample count per pixel for SSAO (higher = cleaner, higher GPU cost)."},
            {"gtao", "Ground Truth Ambient Occlusion (supersedes SSAO when enabled)."},
            {"gtao_radius", "World-space horizon search radius for GTAO."},
            {"gtao_falloff", "Distance falloff curve controlling how quickly distant occluders fade out."},
            {"gtao_intensity", "Strength multiplier applied to GTAO darkening."},
            {"gtao_power", "Contrast exponent shaping the GTAO occlusion curve."},
            {"gtao_slices", "Number of directional horizon slices sampled per pixel in GTAO."},
            {"gtao_steps", "Number of raymarch steps along each GTAO horizon slice."},
            {"gtao_multi_bounce", "Approximate colored multi-bounce inter-reflections using surface albedo (Jimenez et al.)."},
            {"gtao_bent_normals", "Use the unoccluded horizon direction to steer diffuse IBL and specular occlusion."},
            {"ssr", "Screen-Space Reflections for glossy surfaces (disabled automatically when RT GI reflections are active)."},

            // Post-process
            {"taa", "Temporal Anti-Aliasing: jitters the camera and blends history frames to smooth jagged edges and shimmer."},
            {"cas_sharpening", "AMD Contrast Adaptive Sharpening run after TAA to restore crisp texture detail."},
            {"cas_sharpness", "Sharpening strength for CAS (0 = none, 1 = maximum)."},
            {"fxaa", "Fast Approximate Anti-Aliasing post-process pass on the display image."},
            {"tonemapping", "Apply ACES filmic tone mapping when converting scene color to display range."},
            {"bloom", "Bright-pass glow halo around high-luminance highlights and emissive surfaces."},
            {"bloom_strength", "Intensity multiplier of the bloom glow added to the final image."},
            {"bloom_range", "Spread/radius scale of the bloom blur kernel."},
            {"dof", "Physically based Depth of Field driven by the active camera's Lens (f-stop, focus distance, sensor height)."},
            {"dof_blur_range", "Maximum circle-of-confusion blur radius in pixels for Depth of Field."},
            {"motion_blur", "Per-pixel directional blur along screen-space velocity vectors."},
            {"motion_blur_strength", "Scale factor on motion-blur smear length."},
            {"motion_blur_samples", "Number of taps along each pixel's velocity vector (higher = smoother blur, higher GPU cost)."},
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
        bool DrawDebugModeCombo(const char *label,
                                const sol::object &value,
                                const char *const *items,
                                int count,
                                int &outSelected)
        {
            const int current = value.is<double>() ? static_cast<int>(value.as<double>()) : 0;
            outSelected = std::clamp(current, 0, count - 1);
            return ImGui::Combo(ui::LabelAbove(label), &outSelected, items, count);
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
                else
                {
                    double number = value.is<double>() ? value.as<double>() : 0.0;
                    const float speed = static_cast<float>(0.01 * std::max(1.0, std::abs(number)));
                    if (ImGui::DragScalar(ui::LabelAbove(label.c_str()), ImGuiDataType_Double, &number, speed, nullptr, nullptr, "%.4g"))
                        edited = sol::make_object(L, number);
                }
                break;
            }
            case ExposedVar::Type::String:
            {
                char buffer[256];
                std::snprintf(buffer, sizeof(buffer), "%s", value.is<std::string>() ? value.as<std::string>().c_str() : "");
                if (ImGui::InputText(ui::LabelAbove(label.c_str()), buffer, sizeof(buffer)))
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
                ImGui::Indent(16.0f);
                for (const ExposedVar *child : it->second)
                    draw(*child);
                ImGui::Unindent(16.0f);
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
            const char *rtModeNames[] = {"Raster", "Hybrid", "Ray Tracing"};
            const bool rtSupported = RHII.GetCaps().rayTracing;
            int currentMode = static_cast<int>(ClampRenderModeToRayTracingSupport(gs.render_mode, rtSupported));
            const int modeCount = rtSupported ? 3 : 1;
            if (ImGui::Combo(ui::LabelAbove("Render Mode"), &currentMode, rtModeNames, modeCount) &&
                currentMode != static_cast<int>(gs.render_mode))
            {
                changed = true;
                EventSystem::PushEvent(EventType::SetRenderMode, static_cast<RenderMode>(currentMode));
            }
            ui::ItemTooltip("Switch between raster, hybrid, and full ray-tracing render paths.");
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

    bool DrawPipelineControls()
    {
        bool changed = DrawPipelineRenderPathControls();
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
