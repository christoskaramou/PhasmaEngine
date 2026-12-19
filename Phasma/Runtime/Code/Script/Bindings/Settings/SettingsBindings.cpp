#include "Script/Bindings/Settings/SettingsBindings.h"
#include "Script/ScriptSystem.h"
#include "Script/ScriptRuntimeHooks.h"
#include "API/RHI.h"
#include "API/Surface.h"
#include "Base/EventSystem.h"
#include "ECS/Context.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRenderTargets.h"
#include "RenderPasses/RayTracingPass.h"
#include "RenderPasses/ShadowPass.h"
#include "Runtime/RuntimeHost.h"
#include "UI/RuntimeUi.h"

#include <limits>

namespace pe
{
    static const std::unordered_map<std::string_view, bool SceneSettings::*> s_boolSettings = {
        {"shadows", &SceneSettings::shadows},
        {"virtual_shadow_maps", &SceneSettings::virtual_shadow_maps},
        {"ssao", &SceneSettings::ssao},
        {"gtao", &SceneSettings::gtao},
        {"gtao_multi_bounce", &SceneSettings::gtao_multi_bounce},
        {"gtao_bent_normals", &SceneSettings::gtao_bent_normals},
        {"forward_plus", &SceneSettings::forward_plus},
        {"fxaa", &SceneSettings::fxaa},
        {"taa", &SceneSettings::taa},
        {"taa_full_neighborhood", &SceneSettings::taa_full_neighborhood},
        {"taa_bicubic_history", &SceneSettings::taa_bicubic_history},
        {"taa_variance_clip", &SceneSettings::taa_variance_clip},
        {"taa_filtered_current", &SceneSettings::taa_filtered_current},
        {"ssr", &SceneSettings::ssr},
        {"auto_exposure", &SceneSettings::auto_exposure},
        {"dof", &SceneSettings::dof},
        {"bloom", &SceneSettings::bloom},
        {"motion_blur", &SceneSettings::motion_blur},
        {"tonemapping", &SceneSettings::tonemapping},
        {"color_grading", &SceneSettings::color_grading},
        {"IBL", &SceneSettings::IBL},
        {"cas_sharpening", &SceneSettings::cas_sharpening},
        {"draw_grid", &SceneSettings::draw_grid},
        {"draw_aabbs", &SceneSettings::draw_aabbs},
        {"frustum_culling", &SceneSettings::frustum_culling},
        {"occlusion_culling", &SceneSettings::occlusion_culling},
        {"skinned_instancing", &SceneSettings::skinned_instancing},
        {"cull_offscreen_animation", &SceneSettings::cull_offscreen_animation},
        {"shadow_fixed_bounds", &SceneSettings::shadow_fixed_bounds},
        {"lod_enabled", &SceneSettings::lod_enabled},
        {"global_illumination", &SceneSettings::global_illumination},
        {"gi_traced_visibility", &SceneSettings::gi_traced_visibility},
        {"rt_reflections_without_gi", &SceneSettings::rt_reflections_without_gi},
        {"rt_reflections", &SceneSettings::rt_reflections},
        {"hdr", &SceneSettings::hdr},
        {"linear_color", &SceneSettings::linear_color},
        {"openpbr", &SceneSettings::openpbr},
        {"openpbr_debug", &SceneSettings::openpbr_debug},
        {"cluster_geometry", &SceneSettings::cluster_geometry},
        {"cluster_streaming", &SceneSettings::cluster_streaming},
        {"cluster_direct_shading", &SceneSettings::cluster_direct_shading},
        {"cluster_mesh_shaders", &SceneSettings::cluster_mesh_shaders},
        {"randomize_lights", &SceneSettings::randomize_lights},
        {"physical_point_falloff", &SceneSettings::physical_point_falloff},
        {"use_Disney_PBR", &SceneSettings::use_Disney_PBR},
        {"freeze_frustum_culling", &SceneSettings::freeze_frustum_culling},
        {"aabbs_depth_aware", &SceneSettings::aabbs_depth_aware},
        {"selection_outline", &SceneSettings::selection_outline},
        {"dynamic_rendering", &SceneSettings::dynamic_rendering},
        {"atmosphere", &SceneSettings::atmosphere},
        {"clouds", &SceneSettings::clouds},
        {"shafts", &SceneSettings::shafts},
        {"fog", &SceneSettings::fog},
    };

    static const std::unordered_map<std::string_view, float SceneSettings::*> s_floatSettings = {
        {"render_scale", &SceneSettings::render_scale},
        {"selection_outline_color_r", &SceneSettings::selection_outline_color_r},
        {"selection_outline_color_g", &SceneSettings::selection_outline_color_g},
        {"selection_outline_color_b", &SceneSettings::selection_outline_color_b},
        {"selection_outline_color_a", &SceneSettings::selection_outline_color_a},
        {"selection_outline_thickness", &SceneSettings::selection_outline_thickness},
        {"selection_outline_inner_fade", &SceneSettings::selection_outline_inner_fade},
        {"selection_outline_outer_fade", &SceneSettings::selection_outline_outer_fade},
        {"ssao_radius", &SceneSettings::ssao_radius},
        {"ssao_bias", &SceneSettings::ssao_bias},
        {"ssao_intensity", &SceneSettings::ssao_intensity},
        {"ssao_power", &SceneSettings::ssao_power},
        {"gtao_radius", &SceneSettings::gtao_radius},
        {"gtao_falloff", &SceneSettings::gtao_falloff},
        {"gtao_intensity", &SceneSettings::gtao_intensity},
        {"gtao_power", &SceneSettings::gtao_power},
        {"occlusion_culling_bias", &SceneSettings::occlusion_culling_bias},
        {"lod_bias", &SceneSettings::lod_bias},
        {"gi_probe_spacing", &SceneSettings::gi_probe_spacing},
        {"gi_intensity", &SceneSettings::gi_intensity},
        {"rt_reflections_max_distance", &SceneSettings::rt_reflections_max_distance},
        {"gi_hysteresis", &SceneSettings::gi_hysteresis},
        {"cluster_error_pixels", &SceneSettings::cluster_error_pixels},
        {"shadow_lod_bias", &SceneSettings::shadow_lod_bias},
        {"cas_sharpness", &SceneSettings::cas_sharpness},
        {"fxaa_subpixel", &SceneSettings::fxaa_subpixel},
        {"ssr_thickness", &SceneSettings::ssr_thickness},
        {"dof_blur_range", &SceneSettings::dof_blur_range},
        {"bloom_strength", &SceneSettings::bloom_strength},
        {"bloom_range", &SceneSettings::bloom_range},
        {"motion_blur_strength", &SceneSettings::motion_blur_strength},
        {"exposure_ev", &SceneSettings::exposure_ev},
        {"auto_exposure_low_percent", &SceneSettings::auto_exposure_low_percent},
        {"auto_exposure_high_percent", &SceneSettings::auto_exposure_high_percent},
        {"auto_exposure_min_ev", &SceneSettings::auto_exposure_min_ev},
        {"auto_exposure_max_ev", &SceneSettings::auto_exposure_max_ev},
        {"auto_exposure_brighten", &SceneSettings::auto_exposure_brighten},
        {"auto_exposure_darken", &SceneSettings::auto_exposure_darken},
        {"color_grading_lift_r", &SceneSettings::color_grading_lift_r},
        {"color_grading_lift_g", &SceneSettings::color_grading_lift_g},
        {"color_grading_lift_b", &SceneSettings::color_grading_lift_b},
        {"color_grading_gamma_r", &SceneSettings::color_grading_gamma_r},
        {"color_grading_gamma_g", &SceneSettings::color_grading_gamma_g},
        {"color_grading_gamma_b", &SceneSettings::color_grading_gamma_b},
        {"color_grading_gain_r", &SceneSettings::color_grading_gain_r},
        {"color_grading_gain_g", &SceneSettings::color_grading_gain_g},
        {"color_grading_gain_b", &SceneSettings::color_grading_gain_b},
        {"color_grading_saturation", &SceneSettings::color_grading_saturation},
        {"color_grading_contrast", &SceneSettings::color_grading_contrast},
        {"color_grading_intensity", &SceneSettings::color_grading_intensity},
        {"color_grading_lut_blend", &SceneSettings::color_grading_lut_blend},
        {"IBL_intensity", &SceneSettings::IBL_intensity},
        {"time_scale", &SceneSettings::time_scale},
        {"shadow_distance", &SceneSettings::shadow_distance},
        {"shadow_cascade_lambda", &SceneSettings::shadow_cascade_lambda},
        {"shadow_normal_bias", &SceneSettings::shadow_normal_bias},
        {"shadow_fade_fraction", &SceneSettings::shadow_fade_fraction},
        {"shadow_bounds_x", &SceneSettings::shadow_bounds_x},
        {"shadow_bounds_y", &SceneSettings::shadow_bounds_y},
        {"shadow_bounds_z", &SceneSettings::shadow_bounds_z},
        {"shadow_bounds_radius", &SceneSettings::shadow_bounds_radius},
        {"shadow_filter_radius", &SceneSettings::shadow_filter_radius},
        {"sun_angular_diameter", &SceneSettings::sun_angular_diameter},
        {"cloud_coverage", &SceneSettings::cloud_coverage},
        {"fog_density", &SceneSettings::fog_density},
        {"fog_start", &SceneSettings::fog_start},
        {"nav_agent_radius", &SceneSettings::nav_agent_radius},
        {"nav_agent_height", &SceneSettings::nav_agent_height},
        {"nav_agent_climb", &SceneSettings::nav_agent_climb},
        {"nav_agent_slope", &SceneSettings::nav_agent_slope},
        {"nav_cell_size", &SceneSettings::nav_cell_size},
        {"nav_cell_height", &SceneSettings::nav_cell_height},
    };

    static const std::unordered_map<std::string_view, int SceneSettings::*> s_intSettings = {
        {"openpbr_env_quality", &SceneSettings::openpbr_env_quality},
        {"openpbr_env_samples", &SceneSettings::openpbr_env_samples},
        {"motion_blur_samples", &SceneSettings::motion_blur_samples},
        {"taa_quality", &SceneSettings::taa_quality},
        {"fxaa_quality", &SceneSettings::fxaa_quality},
        {"vsm_quality", &SceneSettings::vsm_quality},
        {"atmosphere_quality", &SceneSettings::atmosphere_quality},
        {"clouds_quality", &SceneSettings::clouds_quality},
        {"shafts_quality", &SceneSettings::shafts_quality},
        {"atmosphere_steps", &SceneSettings::atmosphere_steps},
        {"clouds_steps", &SceneSettings::clouds_steps},
        {"shafts_steps", &SceneSettings::shafts_steps},
        {"ssr_quality", &SceneSettings::ssr_quality},
        {"auto_exposure_quality", &SceneSettings::auto_exposure_quality},
        {"auto_exposure_stride", &SceneSettings::auto_exposure_stride},
        {"fxaa_search_steps", &SceneSettings::fxaa_search_steps},
        {"ssr_max_steps", &SceneSettings::ssr_max_steps},
        {"upsample_quality", &SceneSettings::upsample_quality},
        {"upsample_filter", &SceneSettings::upsample_filter},
        {"ssao_samples", &SceneSettings::ssao_samples},
        {"gtao_slices", &SceneSettings::gtao_slices},
        {"gtao_steps", &SceneSettings::gtao_steps},
        {"ssao_quality", &SceneSettings::ssao_quality},
        {"screen_probes_quality", &SceneSettings::screen_probes_quality},
        {"screen_probe_spacing", &SceneSettings::screen_probe_spacing},
        {"rt_reflections_quality", &SceneSettings::rt_reflections_quality},
        {"rt_reflections_samples", &SceneSettings::rt_reflections_samples},
        {"gtao_quality", &SceneSettings::gtao_quality},
        {"dof_quality", &SceneSettings::dof_quality},
        {"dof_samples", &SceneSettings::dof_samples},
        {"bloom_quality", &SceneSettings::bloom_quality},
        {"bloom_levels", &SceneSettings::bloom_levels},
        {"motion_blur_quality", &SceneSettings::motion_blur_quality},
        {"shadow_debug_mode", &SceneSettings::shadow_debug_mode},
        {"cluster_debug_mode", &SceneSettings::cluster_debug_mode},
    };

    static const std::unordered_map<std::string_view, uint32_t SceneSettings::*> s_uint32Settings = {
        {"vsm_page_budget", &SceneSettings::vsm_page_budget},
        {"shadow_map_size", &SceneSettings::shadow_map_size},
        {"num_cascades", &SceneSettings::num_cascades},
        {"lod_count", &SceneSettings::lod_count},
        {"cluster_page_pool_mb", &SceneSettings::cluster_page_pool_mb},
        {"physics_rate", &SceneSettings::physics_rate},
    };

    static const std::unordered_map<std::string_view, RenderMode> s_renderModeMap = {
        {"raster", RenderMode::Raster},
        {"hybrid", RenderMode::Hybrid},
        {"ray_tracing", RenderMode::RayTracing},
        {"path_tracing", RenderMode::PathTracing},
        {"live_path_tracing", RenderMode::LivePathTracing},
    };

    // ui_reference_width / ui_reference_height: the runtime UI's reference surface (RuntimeUiSystem::SetReferenceSurface).
    static bool UiReferenceSetting(std::string_view name, const double *set, double &value)
    {
        const bool isWidth = name == "ui_reference_width";
        RuntimeUiSystem *ui = GetActiveRuntimeUi();
        if ((!isWidth && name != "ui_reference_height") || !ui)
            return false;
        float w = 0.0f, h = 0.0f;
        ui->GetReferenceSurface(w, h);
        if (set)
        {
            (isWidth ? w : h) = static_cast<float>(*set);
            ui->SetReferenceSurface(w, h);
        }
        value = isWidth ? w : h;
        return true;
    }

    static uint32_t MaxShadowCascades()
    {
        uint32_t maxCascades = kWebMaxShadowCascades;
        if (RHII.GetImpl() && SceneUsesWebProfile())
        {
            const uint32_t sampled = RHII.GetGpuLimits().maxSampledTexturesPerShaderStage;
            const uint32_t cascades = sampled > 12 ? (sampled - 10) / 2 : 1u;
            maxCascades = std::min(cascades, kWebMaxShadowCascades);
        }

        return maxCascades;
    }

    static uint32_t MaxShadowMapSize()
    {
        constexpr uint32_t kMaxDesktopShadowMapSize = 8192u;
        uint32_t max2D = kMaxDesktopShadowMapSize;
        if (RHII.GetImpl() && RHII.GetGpuLimits().maxTextureDimension2D > 0u)
            max2D = std::min(max2D, RHII.GetGpuLimits().maxTextureDimension2D);

        if (RHII.GetImpl() && SceneUsesWebProfile())
            max2D = std::min(max2D, kWebShadowMapSizes.back());

        return std::max(1u, max2D);
    }

    // The array settings, one number per element (lod_distances, depth_bias).
    static float *ArraySetting(SceneSettings &gs, std::string_view name)
    {
        if (name == "lod_distance_1" || name == "lod_distance_2" || name == "lod_distance_3")
            return &gs.lod_distances[name.back() - '1'];
        if (name == "depth_bias_constant")
            return &gs.depth_bias[0];
        if (name == "depth_bias_clamp")
            return &gs.depth_bias[1];
        if (name == "depth_bias_slope")
            return &gs.depth_bias[2];
        return nullptr;
    }

    std::string *SceneSettingString(std::string_view name)
    {
        auto &gs = Settings::Get<SceneSettings>();
        if (name == "normal_format")
            return &gs.normal_format;
        if (name == "velocity_format")
            return &gs.velocity_format;
        if (name == "color_grading_mask")
            return &gs.color_grading_mask;
        if (name == "color_grading_lut")
            return &gs.color_grading_lut;
        return nullptr;
    }

    PipelineSettingsSnapshot CapturePipelineSettingsSnapshot()
    {
        const auto &gs = Settings::Get<SceneSettings>();
        PipelineSettingsSnapshot snapshot;

        snapshot.bools.reserve(s_boolSettings.size());
        for (const auto &[name, member] : s_boolSettings)
            snapshot.bools.emplace_back(member, gs.*member);

        snapshot.floats.reserve(s_floatSettings.size());
        for (const auto &[name, member] : s_floatSettings)
            snapshot.floats.emplace_back(member, gs.*member);

        snapshot.ints.reserve(s_intSettings.size());
        for (const auto &[name, member] : s_intSettings)
            snapshot.ints.emplace_back(member, gs.*member);

        snapshot.uint32s.reserve(s_uint32Settings.size());
        for (const auto &[name, member] : s_uint32Settings)
            snapshot.uint32s.emplace_back(member, gs.*member);

        snapshot.lodDistances = gs.lod_distances;
        snapshot.depthBias = gs.depth_bias;
        snapshot.normalFormat = gs.normal_format;
        snapshot.velocityFormat = gs.velocity_format;
        snapshot.colorGradingMask = gs.color_grading_mask;
        snapshot.colorGradingLut = gs.color_grading_lut;
        snapshot.renderMode = gs.render_mode;
        snapshot.requestedRenderMode = gs.requested_render_mode;
        snapshot.preferredPresentMode = gs.preferred_present_mode;
        snapshot.renderPassOrders = gs.render_pass_orders;
        snapshot.pipelineScript = gs.pipeline_script;
        snapshot.pipelineValues = gs.pipeline_values;

        if (const RuntimeUiSystem *ui = GetActiveRuntimeUi())
        {
            snapshot.hasUiReference = true;
            ui->GetReferenceSurface(snapshot.uiReferenceWidth, snapshot.uiReferenceHeight);
        }

        snapshot.pendingCascadeCount = ShadowPass::GetRequestedCascadeCount();
        return snapshot;
    }

    void RestorePipelineSettingsSnapshot(const PipelineSettingsSnapshot &snapshot)
    {
        auto &gs = Settings::Get<SceneSettings>();

        for (const auto &[member, value] : snapshot.bools)
            gs.*member = value;

        for (const auto &[member, value] : snapshot.floats)
            gs.*member = value;

        for (const auto &[member, value] : snapshot.ints)
            gs.*member = value;

        for (const auto &[member, value] : snapshot.uint32s)
            gs.*member = value;

        gs.lod_distances = snapshot.lodDistances;
        gs.depth_bias = snapshot.depthBias;
        gs.normal_format = snapshot.normalFormat;
        gs.velocity_format = snapshot.velocityFormat;
        gs.color_grading_mask = snapshot.colorGradingMask;
        gs.color_grading_lut = snapshot.colorGradingLut;
        gs.render_mode = snapshot.renderMode;
        gs.requested_render_mode = snapshot.requestedRenderMode;
        const bool presentModeChanged = gs.preferred_present_mode != snapshot.preferredPresentMode;
        gs.preferred_present_mode = snapshot.preferredPresentMode;
        gs.pipeline_script = snapshot.pipelineScript;
        gs.pipeline_values = snapshot.pipelineValues;

        if (presentModeChanged)
        {
            if (Surface *surface = RHII.GetSurface())
            {
                surface->SetPresentMode(snapshot.preferredPresentMode);
                EventSystem::PushEvent(EventType::PresentMode);
            }
        }

        if (gs.render_pass_orders != snapshot.renderPassOrders)
        {
            gs.render_pass_orders = snapshot.renderPassOrders;
            ++gs.render_pass_orders_revision;
        }

        if (snapshot.hasUiReference)
        {
            if (RuntimeUiSystem *ui = GetActiveRuntimeUi())
            {
                float currentWidth = 0.0f;
                float currentHeight = 0.0f;
                ui->GetReferenceSurface(currentWidth, currentHeight);
                if (currentWidth != snapshot.uiReferenceWidth || currentHeight != snapshot.uiReferenceHeight)
                    ui->SetReferenceSurface(snapshot.uiReferenceWidth, snapshot.uiReferenceHeight);
            }
        }

        ShadowPass::RestoreRequestedCascadeCount(snapshot.pendingCascadeCount);
    }

    bool GetSceneSettingNumber(std::string_view name, double &value)
    {
        if (UiReferenceSetting(name, nullptr, value))
            return true;
        auto &gs = Settings::Get<SceneSettings>();
        if (const float *element = ArraySetting(gs, name))
            value = *element;
        else if (const auto it = s_boolSettings.find(name); it != s_boolSettings.end())
            value = gs.*(it->second) ? 1.0 : 0.0;
        else if (const auto it = s_floatSettings.find(name); it != s_floatSettings.end())
            value = gs.*(it->second);
        else if (const auto it = s_uint32Settings.find(name); it != s_uint32Settings.end())
        {
            if (name == "num_cascades")
            {
                if (const std::optional<uint32_t> pending = ShadowPass::GetRequestedCascadeCount())
                {
                    value = *pending;
                    return true;
                }
            }

            value = gs.*(it->second);
        }
        else if (const auto it = s_intSettings.find(name); it != s_intSettings.end())
            value = gs.*(it->second);
        else
            return false;
        return true;
    }

    // Bulk pipeline restores use SetSceneSettingNumber directly so authored tiers win in either order.
    void SelectCustomForLuaCount(PostProcessProfile &profile, std::string_view name)
    {
        constexpr int custom = static_cast<int>(QualityTier::Custom);
        if (name == "ssao_samples")
            profile.ssao_quality = custom;
        else if (name == "gtao_slices" || name == "gtao_steps")
            profile.gtao_quality = custom;
        else if (name == "motion_blur_samples")
            profile.motion_blur_quality = custom;
    }

    bool SetSceneSettingNumber(std::string_view name, double value)
    {
        if (!std::isfinite(value))
            return false;

        const bool exposure = name == "exposure_ev" || name.starts_with("auto_exposure_");
        if ((name == "ssr_thickness" || exposure) && std::abs(value) > std::numeric_limits<float>::max())
            return false;

        if (double applied = 0.0; UiReferenceSetting(name, &value, applied))
            return true;

        auto &gs = Settings::Get<SceneSettings>();
        if (float *element = ArraySetting(gs, name))
        {
            *element = static_cast<float>(value);
        }
        else if (const auto it = s_boolSettings.find(name); it != s_boolSettings.end())
        {
            gs.*(it->second) = value != 0.0;
        }
        else if (const auto it = s_floatSettings.find(name); it != s_floatSettings.end())
        {
            const float floatVal = static_cast<float>(value);
            gs.*(it->second) = name == "render_scale" ? ClampRenderScale(floatVal) : floatVal;
        }
        else if (const auto it = s_uint32Settings.find(name); it != s_uint32Settings.end())
        {
            const double clamped = std::clamp(value,
                                              0.0,
                                              static_cast<double>(std::numeric_limits<uint32_t>::max()));
            uint32_t uintVal = static_cast<uint32_t>(clamped);
            if (name == "cluster_page_pool_mb")
                uintVal = std::clamp(uintVal, 1u, 1024u);
            else if (name == "vsm_page_budget")
                uintVal = std::clamp(uintVal, 1u, 64u);
            else if (name == "shadow_map_size")
                uintVal = std::clamp(uintVal, 1u, MaxShadowMapSize());
            else if (name == "num_cascades")
            {
                uintVal = std::clamp(uintVal, 1u, MaxShadowCascades());
                if (ShadowPass::RequestCascadeCount(uintVal))
                    return true;
            }

            gs.*(it->second) = uintVal;
        }
        else if (const auto it = s_intSettings.find(name); it != s_intSettings.end())
        {
            const double clamped = std::clamp(value,
                                              static_cast<double>(std::numeric_limits<int>::min()),
                                              static_cast<double>(std::numeric_limits<int>::max()));
            int intVal = static_cast<int>(clamped);
            if (name == "cluster_debug_mode")
                intVal = std::clamp(intVal, 0, 5);
            else if (name == "shadow_debug_mode")
                intVal = std::clamp(intVal, 0, 3);

            gs.*(it->second) = intVal;
        }
        else
        {
            return false;
        }

        return true;
    }

    std::optional<PePresentMode> RequestPresentModeChange(PePresentMode mode)
    {
        Surface *surface = RHII.GetSurface();
        if (!surface)
            return std::nullopt;

        surface->SetPresentMode(mode);
        const PePresentMode effective = surface->GetPresentMode();
        Settings::Get<SceneSettings>().preferred_present_mode = mode;
        EventSystem::PushEvent(EventType::PresentMode);
        return effective;
    }

    void GetWindowSize(int &width, int &height)
    {
        width = height = 0;
        if (SDL_Window *window = RHII.GetWindow())
            SDL_GetWindowSize(window, &width, &height);
    }

    const char *GetWindowModeToken()
    {
#if defined(PE_ANDROID)
        return "fullscreen";
#else
        SDL_Window *window = RHII.GetWindow();
        if (!window)
            return "windowed";
        const Uint32 flags = SDL_GetWindowFlags(window);
        if ((flags & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN_DESKTOP)
            return "borderless";
        if (flags & SDL_WINDOW_FULLSCREEN)
            return "fullscreen";
        return "windowed";
#endif
    }

    bool SetWindowModeToken(std::string_view mode)
    {
        Uint32 flags = 0;
        if (mode == "fullscreen")
            flags = SDL_WINDOW_FULLSCREEN;
        else if (mode == "borderless")
            flags = SDL_WINDOW_FULLSCREEN_DESKTOP;
        else if (mode != "windowed")
            return false;
#if defined(PE_ANDROID)
        return true;
#else
        // Fullscreen/borderless belong to the player; in the editor the
        // window is the tool, so a project script must not take it over.
        if (IsEditorHost())
            return false;
        SDL_Window *window = RHII.GetWindow();
        if (!window || IsNoActivateWindow(window))
            return false;
        SDL_SetWindowFullscreen(window, flags);
        if (flags == 0)
        {
            SDL_SetWindowBordered(window, SDL_TRUE);
            SDL_SetWindowResizable(window, SDL_TRUE);
        }
        return true;
#endif
    }

    static struct SettingsBindings
    {
        SettingsBindings()
        {
            ScriptSystem::AddBindings([](sol::state &lua)
                                      {
                sol::table settings_table = lua.create_named_table("settings");

                settings_table.set_function("get_render_quality", [](sol::this_state ts) -> sol::table {
                    sol::state_view lua(ts);
                    sol::table report = lua.create_table();
                    for (const auto &status : GetRenderQualityReport())
                    {
                        sol::table entry = lua.create_table();
                        entry["requested"] = status.requested;
                        entry["effective"] = status.effective;
                        entry["reason"] = status.reason;
                        entry["detail"] = status.detail;
                        report[status.feature] = entry;
                    }

                    return report;
                });

                settings_table.set_function("get", [](const std::string &name, sol::this_state ts) -> sol::object {
                    sol::state_view lua(ts);
                    auto &gs = Settings::Get<SceneSettings>();
                    auto bIt = s_boolSettings.find(std::string_view(name));
                    if (bIt != s_boolSettings.end())
                        return sol::make_object(lua, gs.*(bIt->second));
                    auto fIt = s_floatSettings.find(std::string_view(name));
                    if (fIt != s_floatSettings.end())
                        return sol::make_object(lua, gs.*(fIt->second));
                    auto uIt = s_uint32Settings.find(std::string_view(name));
                    if (uIt != s_uint32Settings.end())
                    {
                        if (name == "num_cascades")
                        {
                            if (const std::optional<uint32_t> pending = ShadowPass::GetRequestedCascadeCount())
                                return sol::make_object(lua, *pending);
                        }

                        return sol::make_object(lua, gs.*(uIt->second));
                    }
                    auto iIt = s_intSettings.find(std::string_view(name));
                    if (iIt != s_intSettings.end())
                        return sol::make_object(lua, gs.*(iIt->second));
                    if (name == "normal_format")
                        return sol::make_object(lua, gs.normal_format);
                    if (name == "velocity_format")
                        return sol::make_object(lua, gs.velocity_format);
                    if (name == "color_grading_mask")
                        return sol::make_object(lua, gs.color_grading_mask);
                    if (name == "color_grading_lut")
                        return sol::make_object(lua, gs.color_grading_lut);
                    PE_WARN("[Lua] settings.get: unknown setting '%s'", name.c_str());
                    return sol::nil;
                });

                settings_table.set_function("set", [](const std::string &name, sol::object value) {
                    auto &gs = Settings::Get<SceneSettings>();
                    if (value.is<bool>())
                    {
                        auto it = s_boolSettings.find(std::string_view(name));
                        if (it != s_boolSettings.end())
                        {
                            gs.*(it->second) = value.as<bool>();
                        }
                    }
                    else if (value.is<std::string>())
                    {
                        const std::string s = value.as<std::string>();
                        if (name == "normal_format")
                            gs.normal_format = s;
                        else if (name == "velocity_format")
                            gs.velocity_format = s;
                        else if (name == "color_grading_mask")
                            gs.color_grading_mask = s;
                        else if (name == "color_grading_lut")
                            gs.color_grading_lut = s;
                        else
                            PE_WARN("[Lua] settings.set: unknown string setting '%s'", name.c_str());
                    }
                    else if (value.is<float>() || value.is<double>())
                    {
                        if (SetSceneSettingNumber(name, value.as<double>()))
                            SelectCustomForLuaCount(gs, name);
                    }
                });

                settings_table.set_function("get_render_mode", [](void) -> std::string {
                    auto &gs = Settings::Get<SceneSettings>();
                    switch (gs.render_mode)
                    {
                    case RenderMode::Raster: return "raster";
                    case RenderMode::Hybrid: return "hybrid";
                    case RenderMode::RayTracing: return "ray_tracing";
                    case RenderMode::PathTracing: return "path_tracing";
                    case RenderMode::LivePathTracing: return "live_path_tracing";
                    default: return "hybrid";
                    }
                });

                settings_table.set_function("set_render_mode", [](const std::string &mode) {
                    auto it = s_renderModeMap.find(std::string_view(mode));
                    if (it != s_renderModeMap.end())
                        Settings::Get<SceneSettings>().SetRenderMode(it->second, RHII.GetCaps().rayTracing);
                });

                settings_table.set_function("get_path_tracing_samples", []() -> uint32_t {
                    if (!IsPathTracing(Settings::Get<SceneSettings>().render_mode))
                        return 0;

                    const auto *pass = GetGlobalComponent<RayTracingPass>();
                    return pass ? pass->GetPathSampleCount() : 0;
                });

                settings_table.set_function("is_ray_tracing_supported", []() -> bool {
                    return RHII.GetCaps().rayTracing;
                });

                settings_table.set_function("get_depth_bias", [](sol::this_state ts) -> sol::table {
                    sol::state_view lua(ts);
                    auto &gs = Settings::Get<SceneSettings>();
                    sol::table t = lua.create_table();
                    t[1] = gs.depth_bias[0];
                    t[2] = gs.depth_bias[1];
                    t[3] = gs.depth_bias[2];
                    return t;
                });

                settings_table.set_function("set_depth_bias", [](float a, float b, float c) {
                    auto &gs = Settings::Get<SceneSettings>();
                    gs.depth_bias = {a, b, c};
                });

                settings_table.set_function("get_lod_distances", [](sol::this_state ts) -> sol::table {
                    sol::state_view lua(ts);
                    auto &gs = Settings::Get<SceneSettings>();
                    sol::table t = lua.create_table();
                    t[1] = gs.lod_distances[0];
                    t[2] = gs.lod_distances[1];
                    t[3] = gs.lod_distances[2];
                    return t;
                });

                settings_table.set_function("set_lod_distances", [](float a, float b, float c) {
                    auto &gs = Settings::Get<SceneSettings>();
                    gs.lod_distances = {a, b, c};
                }); });
        }
    } s_settingsBindings;
} // namespace pe
