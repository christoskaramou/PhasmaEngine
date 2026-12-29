#include "SceneSettingsControls.h"
#include "API/Image.h"
#include "API/RHI.h"
#include "API/Swapchain.h"
#include "Render/SceneRendererHost.h"
#include "API/Surface.h"
#include "GUI/Helpers.h"
#include "GUI/IconsFontAwesome.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "GUI/GUIState.h"
#include "Systems/NavigationSystem.h"
#include "Systems/PhysicsSystem.h"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace pe
{
    static bool DrawRenderResolution(float &scale)
    {
        const Scene *scene = GetActiveScene();
        const uint32_t generation = scene ? scene->GetGeneration() : 0;
        const int frame = ImGui::GetFrameCount();
        static const Scene *owner = nullptr;
        static uint32_t version = 0;
        static int lastFrame = -2;
        static float committed = 0.f;
        static float pending = 0.f;

        // Two panels may draw this in one frame; only a skipped frame drops the pending value.
        const bool switched = owner != scene || version != generation || frame - lastFrame > 1;
        if (switched || committed != scale)
            pending = scale;

        owner = scene;
        version = generation;
        lastFrame = frame;
        committed = scale;

        ImGui::PushID(scene);
        ImGui::PushID(static_cast<int>(generation));
        ImGui::TextUnformatted("Render Resolution (%)");
        float percent = pending * 100.f;
        ImGui::SetNextItemWidth(-1.f);
        if (ImGui::DragFloat("##resolution", &percent, 1.f, kMinRenderScale * 100.f,
                             kMaxRenderScale * 100.f, "%.2f%%", ImGuiSliderFlags_AlwaysClamp))
            pending = ClampRenderScale(percent / 100.f);

        ui::ItemTooltip("Scale both dimensions of the internal image, not the window. Lower values render fewer pixels.");
        auto *host = GetActiveSceneRendererHost();
        auto *target = host ? host->GetViewportRT() : nullptr;
        if (target)
            ImGui::TextWrapped("Active: %u x %u", target->GetWidth(), target->GetHeight());
        else
            ImGui::TextDisabled("No active render target");

        if (pending != scale)
        {
            ImGui::TextWrapped("Pending: %u x %u", ScaledRenderDimension(RHII.GetWidthf(), pending),
                               ScaledRenderDimension(RHII.GetHeightf(), pending));
        }

        ImGui::BeginDisabled(pending == scale);
        const bool apply = ImGui::Button("Apply");
        if (apply)
            scale = pending;

        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
            pending = scale;

        ImGui::EndDisabled();
        ImGui::PopID();
        ImGui::PopID();
        return apply;
    }

    struct PresentModeInfo
    {
        const char *label;
        const char *behavior;
    };

    static PresentModeInfo DescribePresentMode(PePresentMode mode)
    {
        switch (mode)
        {
        case PE_PRESENT_MODE_FIFO:
            return {"VSync (FIFO)", "Show queued frames in order at refresh. No tearing."};
        case PE_PRESENT_MODE_MAILBOX:
            return {"Latest frame (Mailbox)", "Show the newest queued frame at refresh. Older waiting frames are replaced."};
        case PE_PRESENT_MODE_FIFO_RELAXED:
            return {"Adaptive VSync (FIFO Relaxed)", "Wait for refresh unless a frame is late. Late frames may tear."};
        case PE_PRESENT_MODE_IMMEDIATE:
            return {"VSync off (Immediate)", "Present without waiting for refresh. Tearing is possible."};
        default:
            return {"Unknown", "Presentation behavior unavailable."};
        }
    }

    static bool DrawPresentMode(PePresentMode &preferred)
    {
        const auto *swapchain = RHII.GetSwapchain();
        const auto active = swapchain ? swapchain->GetPresentMode() : RHII.GetSurface()->GetPresentMode();
        const auto info = DescribePresentMode(active);
        bool changed = false;
        ImGui::TextUnformatted("Present Mode");
        ImGui::SetNextItemWidth(-1.f);
        if (ImGui::BeginCombo("##present", info.label))
        {
            for (const auto mode : RHII.GetSurface()->GetSupportedPresentModes())
            {
                const auto option = DescribePresentMode(mode);
                const bool selected = mode == preferred;
                if (ImGui::Selectable(option.label, selected) && (!selected || mode != active))
                {
                    preferred = mode;
                    EventSystem::PushEvent(EventType::PresentMode);
                    changed = true;
                }

                ui::ItemTooltip(option.behavior);
                if (selected)
                    ImGui::SetItemDefaultFocus();
            }

            ImGui::EndCombo();
        }

        ImGui::TextWrapped("%s", info.behavior);
        if (preferred != active)
            ImGui::TextWrapped("Requested: %s. Active: %s.", DescribePresentMode(preferred).label, info.label);

        return changed;
    }

    namespace
    {
        const SceneSettings &DefaultSceneSettings()
        {
            static const SceneSettings defaults{};
            return defaults;
        }

        bool DrawSectionResetButton(const char *label, bool isDefault, const char *tooltip)
        {
            ImGui::BeginDisabled(isDefault);
            const bool clicked = ImGui::SmallButton(label);
            ImGui::EndDisabled();
            ui::ItemTooltip(tooltip, ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);
            return clicked;
        }

        std::string_view SectionForSceneSettingKey(std::string_view key)
        {
            if (key == "render_scale" || key == "preferred_present_mode")
                return "Rendering";

            if (key == "atmosphere" || key == "atmosphere_quality" || key == "atmosphere_steps" ||
                key == "clouds" || key == "clouds_quality" || key == "clouds_steps" || key == "cloud_coverage" ||
                key == "shafts" || key == "shafts_quality" || key == "shafts_steps" ||
                key == "fog" || key == "fog_density" || key == "fog_start")
            {
                return "Atmosphere";
            }

            if (key == "freeze_frustum_culling" || key == "draw_aabbs" || key == "aabbs_depth_aware" ||
                key == "selection_outline" || key == "selection_outline_color" ||
                key == "selection_outline_thickness" || key == "selection_outline_inner_fade" ||
                key == "selection_outline_outer_fade")
            {
                return "Debug & Overlays";
            }

            if (key == "time_scale" || key == "physics_rate" || key == "physics_layers")
                return "Simulation & Physics";

            if (key == "navigation" || key == "nav_agent_radius" || key == "nav_agent_height" ||
                key == "nav_agent_climb" || key == "nav_agent_slope" ||
                key == "nav_cell_size" || key == "nav_cell_height" || key == "nav_bake")
            {
                return "Navigation";
            }

            return {};
        }

        std::string_view ResolveEffectiveSceneSettingKey(std::string_view key, const SceneSettings &gs)
        {
            if ((key == "atmosphere_quality" || key == "atmosphere_steps") && !gs.atmosphere)
                return "atmosphere";

            if (key == "atmosphere_steps" && gs.atmosphere_quality != static_cast<int>(QualityTier::Custom))
                return "atmosphere_quality";

            if ((key == "clouds_quality" || key == "clouds_steps" || key == "cloud_coverage") && !gs.clouds)
                return "clouds";

            if (key == "clouds_steps" && gs.clouds_quality != static_cast<int>(QualityTier::Custom))
                return "clouds_quality";

            if ((key == "shafts_quality" || key == "shafts_steps") && !gs.shafts)
                return "shafts";

            if (key == "shafts_steps" && gs.shafts_quality != static_cast<int>(QualityTier::Custom))
                return "shafts_quality";

            if ((key == "fog_density" || key == "fog_start") && !gs.fog)
                return "fog";

            if (key == "aabbs_depth_aware" && !gs.draw_aabbs)
                return "draw_aabbs";

            if ((key == "selection_outline_color" || key == "selection_outline_thickness" ||
                 key == "selection_outline_inner_fade" || key == "selection_outline_outer_fade") &&
                !gs.selection_outline)
            {
                return "selection_outline";
            }

            return key;
        }

        void DrawFocusHighlightRect(double remainingSeconds)
        {
            const float alpha = std::clamp(static_cast<float>(remainingSeconds / 0.4), 0.0f, 1.0f);
            ImVec4 color = ImGui::GetStyleColorVec4(ImGuiCol_NavHighlight);
            color.w *= alpha;

            const ImVec2 pad(2.0f, 2.0f);
            const ImVec2 min = ImGui::GetItemRectMin();
            const ImVec2 max = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddRect(ImVec2(min.x - pad.x, min.y - pad.y),
                                                ImVec2(max.x + pad.x, max.y + pad.y),
                                                ImGui::GetColorU32(color),
                                                ImGui::GetStyle().FrameRounding,
                                                0,
                                                2.0f);
        }

        void ApplySceneSettingFocus(SettingsFocusRequest *focus,
                                    std::string_view itemKey,
                                    std::string_view effectiveKey)
        {
            static std::string s_highlightKey;
            static double s_highlightUntil = 0.0;

            const double now = ImGui::GetTime();
            if (focus && focus->active && !effectiveKey.empty() && effectiveKey == itemKey)
            {
                ImGui::SetScrollHereY(0.25f);
                s_highlightKey = std::string(itemKey);
                s_highlightUntil = now + 1.2;
                focus->active = false;
            }

            if (now < s_highlightUntil && s_highlightKey == itemKey)
                DrawFocusHighlightRect(s_highlightUntil - now);
        }

        bool ShouldOpenSection(const SettingsFocusRequest *focus,
                               std::string_view sectionName,
                               std::string_view effectiveKeySection)
        {
            if (!focus || !focus->active)
                return false;

            return focus->section == sectionName || effectiveKeySection == sectionName;
        }

        bool SectionMatchesFilter(const char *filter, std::string_view keywords)
        {
            if (!filter || filter[0] == '\0')
                return true;

            const std::string_view query(filter);
            if (query.size() > keywords.size())
                return false;

            auto eq = [](char a, char b)
            {
                return std::tolower(static_cast<unsigned char>(a)) ==
                       std::tolower(static_cast<unsigned char>(b));
            };

            return std::search(keywords.begin(), keywords.end(), query.begin(), query.end(), eq) != keywords.end();
        }
    } // namespace

    bool DrawSceneSettingsControls(SettingsFocusRequest *focus, const char *filter, bool *anyVisible)
    {
        auto &gSettings = Settings::Get<SceneSettings>();
        const SceneSettings &defaults = DefaultSceneSettings();
        bool changed = false;
        bool shownAny = false;

        auto Track = [&changed](bool c)
        {
            changed = changed || c;
            return c;
        };

        const std::string_view effectiveKey =
            (focus && focus->active && !focus->key.empty())
                ? ResolveEffectiveSceneSettingKey(focus->key, gSettings)
                : std::string_view{};
        const std::string_view effectiveKeySection =
            !effectiveKey.empty() ? SectionForSceneSettingKey(effectiveKey) : std::string_view{};

        const bool showRendering =
            ShouldOpenSection(focus, "Rendering", effectiveKeySection) ||
            SectionMatchesFilter(filter,
                                 "Rendering Render Resolution Scale Present Mode Frame Sync VSync FIFO Mailbox Immediate");
        if (showRendering)
        {
            shownAny = true;
            if (ShouldOpenSection(focus, "Rendering", effectiveKeySection))
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            const bool renderingOpen = ImGui::CollapsingHeader("Rendering", ImGuiTreeNodeFlags_DefaultOpen);
            ui::ItemTooltip("Internal render resolution scale and swapchain present mode.");
            if (focus && focus->active && focus->section == "Rendering" && focus->key.empty())
                ApplySceneSettingFocus(focus, "section:Rendering", "section:Rendering");
            else
                ApplySceneSettingFocus(nullptr, "section:Rendering", {});

            if (renderingOpen)
            {
                ImGui::BeginGroup();
                Track(DrawRenderResolution(gSettings.render_scale));
                ImGui::EndGroup();
                ApplySceneSettingFocus(focus, "render_scale", effectiveKey);

                ImGui::Separator();

                ImGui::BeginGroup();
                Track(DrawPresentMode(gSettings.preferred_present_mode));
                ImGui::EndGroup();
                ApplySceneSettingFocus(focus, "preferred_present_mode", effectiveKey);

                const bool renderingIsDefault =
                    gSettings.render_scale == defaults.render_scale &&
                    gSettings.preferred_present_mode == defaults.preferred_present_mode;
                if (DrawSectionResetButton("Reset##rendering",
                                           renderingIsDefault,
                                           "Reset Render Resolution and Present Mode to defaults."))
                {
                    const bool modeChanged = gSettings.preferred_present_mode != defaults.preferred_present_mode;
                    gSettings.render_scale = defaults.render_scale;
                    gSettings.preferred_present_mode = defaults.preferred_present_mode;
                    if (modeChanged)
                        EventSystem::PushEvent(EventType::PresentMode);

                    changed = true;
                }
            }
        }

        const bool showAtmosphere =
            ShouldOpenSection(focus, "Atmosphere", effectiveKeySection) ||
            SectionMatchesFilter(filter,
                                 "Atmosphere Quality Steps Clouds Coverage Shafts God Rays Distance Haze Fog Density Start");
        if (showAtmosphere)
        {
            shownAny = true;
            if (ShouldOpenSection(focus, "Atmosphere", effectiveKeySection))
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            const bool atmosphereOpen = ImGui::CollapsingHeader("Atmosphere");
            ui::ItemTooltip("Distance haze and atmospheric blending settings.");
            if (focus && focus->active && focus->section == "Atmosphere" && focus->key.empty())
                ApplySceneSettingFocus(focus, "section:Atmosphere", "section:Atmosphere");
            else
                ApplySceneSettingFocus(nullptr, "section:Atmosphere", {});

            if (atmosphereOpen)
            {
                Track(ImGui::Checkbox("Atmosphere##atmosphere_enabled", &gSettings.atmosphere));
                ApplySceneSettingFocus(focus, "atmosphere", effectiveKey);
                if (gSettings.atmosphere)
                {
                    Track(ImGui::Combo("Quality##atmosphere", &gSettings.atmosphere_quality,
                                       "Low\0Medium\0High\0Ultra\0Custom\0"));
                    ApplySceneSettingFocus(focus, "atmosphere_quality", effectiveKey);
                    if (gSettings.atmosphere_quality == static_cast<int>(QualityTier::Custom))
                    {
                        Track(ImGui::SliderInt("Steps##atmosphere",
                                               &gSettings.atmosphere_steps,
                                               1,
                                               32,
                                               "%d",
                                               ImGuiSliderFlags_AlwaysClamp));
                        ApplySceneSettingFocus(focus, "atmosphere_steps", effectiveKey);
                    }
                }

                Track(ImGui::Checkbox("Clouds", &gSettings.clouds));
                ApplySceneSettingFocus(focus, "clouds", effectiveKey);
                if (gSettings.clouds)
                {
                    Track(ImGui::Combo("Quality##clouds", &gSettings.clouds_quality,
                                       "Low\0Medium\0High\0Ultra\0Custom\0"));
                    ApplySceneSettingFocus(focus, "clouds_quality", effectiveKey);
                    if (gSettings.clouds_quality == static_cast<int>(QualityTier::Custom))
                    {
                        Track(ImGui::SliderInt("Steps##clouds",
                                               &gSettings.clouds_steps,
                                               1,
                                               32,
                                               "%d",
                                               ImGuiSliderFlags_AlwaysClamp));
                        ApplySceneSettingFocus(focus, "clouds_steps", effectiveKey);
                    }

                    Track(ImGui::SliderFloat("Coverage",
                                             &gSettings.cloud_coverage,
                                             0.f,
                                             1.f,
                                             "%.2f",
                                             ImGuiSliderFlags_AlwaysClamp));
                    ApplySceneSettingFocus(focus, "cloud_coverage", effectiveKey);
                }

                Track(ImGui::Checkbox("Shafts", &gSettings.shafts));
                ApplySceneSettingFocus(focus, "shafts", effectiveKey);
                if (gSettings.shafts)
                {
                    Track(ImGui::Combo("Quality##shafts", &gSettings.shafts_quality,
                                       "Low\0Medium\0High\0Ultra\0Custom\0"));
                    ApplySceneSettingFocus(focus, "shafts_quality", effectiveKey);
                    if (gSettings.shafts_quality == static_cast<int>(QualityTier::Custom))
                    {
                        Track(ImGui::SliderInt("Steps##shafts",
                                               &gSettings.shafts_steps,
                                               1,
                                               32,
                                               "%d",
                                               ImGuiSliderFlags_AlwaysClamp));
                        ApplySceneSettingFocus(focus, "shafts_steps", effectiveKey);
                    }
                }

                Track(ImGui::Checkbox("Distance Haze", &gSettings.fog));
                ui::ItemTooltip("Exponential fog toward the skybox color past the start distance. Softens the horizon "
                                "and masks far voxel LOD transitions.");
                ApplySceneSettingFocus(focus, "fog", effectiveKey);
                if (gSettings.fog && gSettings.atmosphere)
                    ImGui::TextWrapped("Note: Distance Haze is suppressed while Atmosphere is enabled.");

                if (gSettings.fog)
                {
                    const ui::ChildValues nested;
                    Track(ImGui::DragFloat(ui::LabelLeft("Density##Fog"),
                                           &gSettings.fog_density,
                                           0.0005f,
                                           0.0f,
                                           0.1f,
                                           "%.4f /m",
                                           ImGuiSliderFlags_AlwaysClamp));
                    ui::ItemTooltip("Exponential falloff rate per world unit past the start distance.");
                    ApplySceneSettingFocus(focus, "fog_density", effectiveKey);

                    Track(ImGui::DragFloat(ui::LabelLeft("Start##Fog"),
                                           &gSettings.fog_start,
                                           1.0f,
                                           0.0f,
                                           100000.0f,
                                           "%.1f m",
                                           ImGuiSliderFlags_AlwaysClamp));
                    ui::ItemTooltip("World-unit distance where the haze begins.");
                    ApplySceneSettingFocus(focus, "fog_start", effectiveKey);
                }

                const bool atmosphereIsDefault =
                    gSettings.atmosphere == defaults.atmosphere &&
                    gSettings.atmosphere_quality == defaults.atmosphere_quality &&
                    gSettings.atmosphere_steps == defaults.atmosphere_steps &&
                    gSettings.clouds == defaults.clouds &&
                    gSettings.clouds_quality == defaults.clouds_quality &&
                    gSettings.clouds_steps == defaults.clouds_steps &&
                    gSettings.cloud_coverage == defaults.cloud_coverage &&
                    gSettings.shafts == defaults.shafts &&
                    gSettings.shafts_quality == defaults.shafts_quality &&
                    gSettings.shafts_steps == defaults.shafts_steps &&
                    gSettings.fog == defaults.fog &&
                    gSettings.fog_density == defaults.fog_density &&
                    gSettings.fog_start == defaults.fog_start;
                if (DrawSectionResetButton("Reset##atmosphere",
                                           atmosphereIsDefault,
                                           "Reset Atmosphere, Clouds, Shafts, and Distance Haze settings to defaults."))
                {
                    gSettings.atmosphere = defaults.atmosphere;
                    gSettings.atmosphere_quality = defaults.atmosphere_quality;
                    gSettings.atmosphere_steps = defaults.atmosphere_steps;
                    gSettings.clouds = defaults.clouds;
                    gSettings.clouds_quality = defaults.clouds_quality;
                    gSettings.clouds_steps = defaults.clouds_steps;
                    gSettings.cloud_coverage = defaults.cloud_coverage;
                    gSettings.shafts = defaults.shafts;
                    gSettings.shafts_quality = defaults.shafts_quality;
                    gSettings.shafts_steps = defaults.shafts_steps;
                    gSettings.fog = defaults.fog;
                    gSettings.fog_density = defaults.fog_density;
                    gSettings.fog_start = defaults.fog_start;
                    changed = true;
                }
            }
        }

        const bool showDebug =
            ShouldOpenSection(focus, "Debug & Overlays", effectiveKeySection) ||
            SectionMatchesFilter(filter,
                                 "Debug Overlays Freeze Frustum Culling Camera Draw AABBs Depth Aware Selection Outline Color Thickness Inner Outer Fade");
        if (showDebug)
        {
            shownAny = true;
            if (ShouldOpenSection(focus, "Debug & Overlays", effectiveKeySection))
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            const bool debugOpen = ImGui::CollapsingHeader("Debug & Overlays");
            ui::ItemTooltip("Viewport diagnostic overlays, frozen culling inspection, and selection outline style.");
            if (focus && focus->active && focus->section == "Debug & Overlays" && focus->key.empty())
                ApplySceneSettingFocus(focus, "section:Debug & Overlays", "section:Debug & Overlays");
            else
                ApplySceneSettingFocus(nullptr, "section:Debug & Overlays", {});

            if (debugOpen)
            {
                Track(ImGui::Checkbox("Freeze Culling Camera", &gSettings.freeze_frustum_culling));
                ui::ItemTooltip("Freeze the culling camera to inspect culling behavior.");
                ApplySceneSettingFocus(focus, "freeze_frustum_culling", effectiveKey);

                Track(ImGui::Checkbox("Draw AABBs", &gSettings.draw_aabbs));
                ui::ItemTooltip("Draw debug axis-aligned bounding boxes for scene nodes.");
                ApplySceneSettingFocus(focus, "draw_aabbs", effectiveKey);
                if (gSettings.draw_aabbs)
                {
                    const ui::ChildValues nested;
                    Track(ImGui::Checkbox("Depth Aware", &gSettings.aabbs_depth_aware));
                    ui::ItemTooltip("Depth-test debug AABBs against the scene.");
                    ApplySceneSettingFocus(focus, "aabbs_depth_aware", effectiveKey);
                }

                Track(ImGui::Checkbox("Selection Outline", &gSettings.selection_outline));
                ui::ItemTooltip("Draw a screen-space outline around selected scene nodes.");
                ApplySceneSettingFocus(focus, "selection_outline", effectiveKey);
                if (gSettings.selection_outline)
                {
                    const ui::ChildValues nested;
                    float outlineColor[4] = {
                        gSettings.selection_outline_color_r,
                        gSettings.selection_outline_color_g,
                        gSettings.selection_outline_color_b,
                        gSettings.selection_outline_color_a,
                    };
                    Track(ImGui::ColorEdit4(ui::LabelLeft("Color##SelectionOutline", 11.f), outlineColor));
                    gSettings.selection_outline_color_r = outlineColor[0];
                    gSettings.selection_outline_color_g = outlineColor[1];
                    gSettings.selection_outline_color_b = outlineColor[2];
                    gSettings.selection_outline_color_a = outlineColor[3];
                    ui::ItemTooltip("Tint and opacity for selected-object outlines.");
                    ApplySceneSettingFocus(focus, "selection_outline_color", effectiveKey);

                    Track(ImGui::SliderFloat(ui::LabelLeft("Thickness##SelectionOutline", 11.f),
                                             &gSettings.selection_outline_thickness,
                                             0.0f,
                                             32.0f,
                                             "%.1f px",
                                             ImGuiSliderFlags_AlwaysClamp));
                    ui::ItemTooltip("Solid outer outline width in pixels.");
                    ApplySceneSettingFocus(focus, "selection_outline_thickness", effectiveKey);

                    Track(ImGui::SliderFloat(ui::LabelLeft("Inner Fade##SelectionOutline", 11.f),
                                             &gSettings.selection_outline_inner_fade,
                                             0.0f,
                                             32.0f,
                                             "%.1f px",
                                             ImGuiSliderFlags_AlwaysClamp));
                    ui::ItemTooltip("Distance the outline fades inward over the selected object.");
                    ApplySceneSettingFocus(focus, "selection_outline_inner_fade", effectiveKey);

                    Track(ImGui::SliderFloat(ui::LabelLeft("Outer Fade##SelectionOutline", 11.f),
                                             &gSettings.selection_outline_outer_fade,
                                             0.0f,
                                             32.0f,
                                             "%.1f px",
                                             ImGuiSliderFlags_AlwaysClamp));
                    ui::ItemTooltip("Distance the outline fades outward from the selected object.");
                    ApplySceneSettingFocus(focus, "selection_outline_outer_fade", effectiveKey);
                }

                const bool debugIsDefault =
                    gSettings.freeze_frustum_culling == defaults.freeze_frustum_culling &&
                    gSettings.draw_aabbs == defaults.draw_aabbs &&
                    gSettings.aabbs_depth_aware == defaults.aabbs_depth_aware &&
                    gSettings.selection_outline == defaults.selection_outline &&
                    gSettings.selection_outline_color_r == defaults.selection_outline_color_r &&
                    gSettings.selection_outline_color_g == defaults.selection_outline_color_g &&
                    gSettings.selection_outline_color_b == defaults.selection_outline_color_b &&
                    gSettings.selection_outline_color_a == defaults.selection_outline_color_a &&
                    gSettings.selection_outline_thickness == defaults.selection_outline_thickness &&
                    gSettings.selection_outline_inner_fade == defaults.selection_outline_inner_fade &&
                    gSettings.selection_outline_outer_fade == defaults.selection_outline_outer_fade;
                if (DrawSectionResetButton("Reset##debug_overlays",
                                           debugIsDefault,
                                           "Reset Debug & Overlays settings to defaults."))
                {
                    gSettings.freeze_frustum_culling = defaults.freeze_frustum_culling;
                    gSettings.draw_aabbs = defaults.draw_aabbs;
                    gSettings.aabbs_depth_aware = defaults.aabbs_depth_aware;
                    gSettings.selection_outline = defaults.selection_outline;
                    gSettings.selection_outline_color_r = defaults.selection_outline_color_r;
                    gSettings.selection_outline_color_g = defaults.selection_outline_color_g;
                    gSettings.selection_outline_color_b = defaults.selection_outline_color_b;
                    gSettings.selection_outline_color_a = defaults.selection_outline_color_a;
                    gSettings.selection_outline_thickness = defaults.selection_outline_thickness;
                    gSettings.selection_outline_inner_fade = defaults.selection_outline_inner_fade;
                    gSettings.selection_outline_outer_fade = defaults.selection_outline_outer_fade;
                    changed = true;
                }
            }
        }

        const bool showSimulation =
            ShouldOpenSection(focus, "Simulation & Physics", effectiveKeySection) ||
            SectionMatchesFilter(filter,
                                 "Simulation Physics Time Scale Rate Hz Layers Collision Matrix");
        if (showSimulation)
        {
            shownAny = true;
            if (ShouldOpenSection(focus, "Simulation & Physics", effectiveKeySection))
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            const bool simOpen = ImGui::CollapsingHeader("Simulation & Physics");
            ui::ItemTooltip("Simulation time scale, fixed 3D physics tick rate, and layer collision matrix.");
            if (focus && focus->active && focus->section == "Simulation & Physics" && focus->key.empty())
                ApplySceneSettingFocus(focus, "section:Simulation & Physics", "section:Simulation & Physics");
            else
                ApplySceneSettingFocus(nullptr, "section:Simulation & Physics", {});

            if (simOpen)
            {
                Track(ImGui::DragFloat(ui::LabelLeft("Time Scale"),
                                       &gSettings.time_scale,
                                       0.05f,
                                       0.0f,
                                       10.0f,
                                       "%.2fx",
                                       ImGuiSliderFlags_AlwaysClamp));
                ui::ItemTooltip("Scale simulation time used by editor-updated systems.");
                ApplySceneSettingFocus(focus, "time_scale", effectiveKey);

                static constexpr uint32_t kPhysicsRateMin = 10;
                static constexpr uint32_t kPhysicsRateMax = 240;
                Track(ImGui::SliderScalar(ui::LabelLeft("Physics Rate", 11.f),
                                          ImGuiDataType_U32,
                                          &gSettings.physics_rate,
                                          &kPhysicsRateMin,
                                          &kPhysicsRateMax,
                                          "%u Hz",
                                          ImGuiSliderFlags_AlwaysClamp));
                ui::ItemTooltip("Fixed 3D physics steps per second. Higher is smoother and more accurate for fast bodies, and costs more CPU.");
                ApplySceneSettingFocus(focus, "physics_rate", effectiveKey);

                const bool simIsDefault =
                    gSettings.time_scale == defaults.time_scale &&
                    gSettings.physics_rate == defaults.physics_rate;
                if (DrawSectionResetButton("Reset##simulation_physics",
                                           simIsDefault,
                                           "Reset Time Scale and Physics Rate to defaults. Physics layers are not modified."))
                {
                    gSettings.time_scale = defaults.time_scale;
                    gSettings.physics_rate = defaults.physics_rate;
                    changed = true;
                }

                const bool layersOpen = ImGui::TreeNode("Physics Layers");
                ui::ItemTooltip("Name the 3D physics layers and tick which pairs collide. Unticked pairs pass through each "
                                "other and trigger no overlap events. Bodies pick their layer in the Physics component.");
                ApplySceneSettingFocus(focus, "physics_layers", effectiveKey);
                if (layersOpen)
                {
                    auto &names = gSettings.physics_layer_names;
                    auto &ignore = gSettings.physics_layer_ignore;
                    uint32_t used[SceneSettings::kPhysicsLayerCount];
                    int count = 0;
                    for (uint32_t i = 0; i < SceneSettings::kPhysicsLayerCount; ++i)
                    {
                        if (i == 0 || !names[i].empty())
                            used[count++] = i;
                    }
                    uint32_t removeLayer = 0; // set by a row's remove button; applied after the table

                    // Rows are layers (name editable), columns the same layers under angled headers; the lower triangle
                    // shows each pair once.
                    if (ImGui::BeginTable("##physics_layers", count + 1, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV))
                    {
                        ImGui::TableSetupColumn("##layer", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 8.0f);
                        for (int c = 0; c < count; ++c)
                            ImGui::TableSetupColumn(names[used[c]].c_str(), ImGuiTableColumnFlags_AngledHeader | ImGuiTableColumnFlags_WidthFixed);
                        ImGui::TableAngledHeadersRow();
                        for (int r = 0; r < count; ++r)
                        {
                            const uint32_t i = used[r];
                            ImGui::PushID(static_cast<int>(i));
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();
                            const float removeSize = ImGui::GetFrameHeight();
                            const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
                            ImGui::SetNextItemWidth(i == 0 ? -FLT_MIN : -(removeSize + gap));
                            char name[64];
                            snprintf(name, sizeof(name), "%s", names[i].c_str());
                            // A name never goes empty here: an empty name drops the row, mid-edit included.
                            if (ImGui::InputText("##name", name, sizeof(name), i == 0 ? ImGuiInputTextFlags_ReadOnly : 0) && name[0])
                            {
                                names[i] = name;
                                changed = true;
                            }
                            if (i != 0)
                            {
                                ImGui::SameLine(0.0f, gap);
                                if (ui::CenteredIconButton("##remove", ICON_FA_MINUS, ImVec2(removeSize, removeSize)))
                                    removeLayer = i;
                                ui::ItemTooltip("Remove this layer. Bodies on it in this scene move to Default.");
                            }
                            for (int c = 0; c <= r; ++c)
                            {
                                ImGui::TableNextColumn();
                                const uint32_t j = used[c];
                                bool collide = (((ignore[i] >> j) | (ignore[j] >> i)) & 1u) == 0;
                                ImGui::PushID(static_cast<int>(j));
                                if (Track(ImGui::Checkbox("##collide", &collide)))
                                {
                                    const uint32_t bitI = 1u << i;
                                    const uint32_t bitJ = 1u << j;
                                    ignore[i] = collide ? ignore[i] & ~bitJ : ignore[i] | bitJ;
                                    ignore[j] = collide ? ignore[j] & ~bitI : ignore[j] | bitI;
                                }
                                ui::ItemTooltip("Do these two layers collide?");
                                ImGui::PopID();
                            }
                            ImGui::PopID();
                        }
                        ImGui::EndTable();
                    }
                    if (removeLayer != 0)
                    {
                        // Free the slot completely, so a later Add Layer reuses it with no old pairs or bodies attached.
                        names[removeLayer].clear();
                        ignore[removeLayer] = 0;
                        for (uint32_t &bits : ignore)
                            bits &= ~(1u << removeLayer);
#ifdef PE_PHYSICS
                        PhysicsSystem *physics = GetGlobalSystem<PhysicsSystem>();
                        Scene *scene = GetActiveScene();
                        for (uint32_t n = 0; physics && scene && n < scene->GetNodeCount(); ++n)
                        {
                            NodeId *node = scene->GetNodeId(n);
                            if (!(scene->GetComponentFlags(node) & Component_Physics))
                                continue;
                            if (const PhysicsBodyDesc *desc = physics->GetBodyDesc(node); desc && desc->layer == removeLayer)
                                physics->SetBodyLayer(node, 0);
                        }
#endif
                        changed = true;
                    }
                    if (count < static_cast<int>(SceneSettings::kPhysicsLayerCount) && ImGui::Button("Add Layer"))
                    {
                        for (uint32_t i = 1; i < SceneSettings::kPhysicsLayerCount; ++i)
                        {
                            if (names[i].empty())
                            {
                                names[i] = "Layer " + std::to_string(i);
                                changed = true;
                                break;
                            }
                        }
                    }
                    ui::ItemTooltip("Name the next free layer (up to 32). Rename it in its row.");
                    ImGui::TreePop();
                }
            }
        }

        // The Animator shows scene settings without a navigation system: no section there.
        auto *nav = HasGlobalSystem<NavigationSystem>() ? GetGlobalSystem<NavigationSystem>() : nullptr;
        const bool showNavigation =
            nav &&
            (ShouldOpenSection(focus, "Navigation", effectiveKeySection) ||
             SectionMatchesFilter(filter,
                                  "Navigation NavMesh Agent Radius Height Max Climb Slope Cell Size Bake Show"));
        if (showNavigation)
        {
            shownAny = true;
            if (ShouldOpenSection(focus, "Navigation", effectiveKeySection))
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            const bool navOpen = ImGui::CollapsingHeader("Navigation");
            ui::ItemTooltip("Bake a navigation mesh from the scene's static physics colliders, for nav.find_path and agents. "
                            "The agent size decides how close to walls and how high a step the mesh allows.");
            if (focus && focus->active &&
                ((focus->section == "Navigation" && focus->key.empty()) || effectiveKey == "navigation"))
            {
                ApplySceneSettingFocus(focus, "navigation", "navigation");
            }
            else
            {
                ApplySceneSettingFocus(nullptr, "navigation", {});
            }

            if (navOpen)
            {
                Track(ImGui::DragFloat(ui::LabelLeft("Agent Radius"),
                                       &gSettings.nav_agent_radius,
                                       0.01f,
                                       0.05f,
                                       5.0f,
                                       "%.2f m",
                                       ImGuiSliderFlags_AlwaysClamp));
                ui::ItemTooltip("Walls and props are kept this far from the mesh edge.");
                ApplySceneSettingFocus(focus, "nav_agent_radius", effectiveKey);

                Track(ImGui::DragFloat(ui::LabelLeft("Agent Height"),
                                       &gSettings.nav_agent_height,
                                       0.01f,
                                       0.1f,
                                       10.0f,
                                       "%.2f m",
                                       ImGuiSliderFlags_AlwaysClamp));
                ui::ItemTooltip("Ceilings lower than this block the way.");
                ApplySceneSettingFocus(focus, "nav_agent_height", effectiveKey);

                Track(ImGui::DragFloat(ui::LabelLeft("Max Climb"),
                                       &gSettings.nav_agent_climb,
                                       0.01f,
                                       0.0f,
                                       5.0f,
                                       "%.2f m",
                                       ImGuiSliderFlags_AlwaysClamp));
                ui::ItemTooltip("Steps up to this height are walkable.");
                ApplySceneSettingFocus(focus, "nav_agent_climb", effectiveKey);

                Track(ImGui::DragFloat(ui::LabelLeft("Max Slope"),
                                       &gSettings.nav_agent_slope,
                                       0.5f,
                                       0.0f,
                                       89.0f,
                                       "%.0f deg",
                                       ImGuiSliderFlags_AlwaysClamp));
                ui::ItemTooltip("Maximum walkable surface incline in degrees; steeper slopes are excluded from the NavMesh.");
                ApplySceneSettingFocus(focus, "nav_agent_slope", effectiveKey);

                Track(ImGui::DragFloat(ui::LabelLeft("Cell Size"),
                                       &gSettings.nav_cell_size,
                                       0.005f,
                                       0.05f,
                                       2.0f,
                                       "%.3f m",
                                       ImGuiSliderFlags_AlwaysClamp));
                ui::ItemTooltip("Horizontal voxel size: smaller follows edges more closely and bakes slower.");
                ApplySceneSettingFocus(focus, "nav_cell_size", effectiveKey);

                Track(ImGui::DragFloat(ui::LabelLeft("Cell Height"),
                                       &gSettings.nav_cell_height,
                                       0.005f,
                                       0.02f,
                                       1.0f,
                                       "%.3f m",
                                       ImGuiSliderFlags_AlwaysClamp));
                ui::ItemTooltip("Vertical voxel height: smaller captures fine step heights and slopes more accurately at higher bake cost.");
                ApplySceneSettingFocus(focus, "nav_cell_height", effectiveKey);

                const bool navIsDefault =
                    gSettings.nav_agent_radius == defaults.nav_agent_radius &&
                    gSettings.nav_agent_height == defaults.nav_agent_height &&
                    gSettings.nav_agent_climb == defaults.nav_agent_climb &&
                    gSettings.nav_agent_slope == defaults.nav_agent_slope &&
                    gSettings.nav_cell_size == defaults.nav_cell_size &&
                    gSettings.nav_cell_height == defaults.nav_cell_height;
                if (DrawSectionResetButton("Reset##navigation",
                                           navIsDefault,
                                           "Reset Navigation bake parameters to defaults."))
                {
                    gSettings.nav_agent_radius = defaults.nav_agent_radius;
                    gSettings.nav_agent_height = defaults.nav_agent_height;
                    gSettings.nav_agent_climb = defaults.nav_agent_climb;
                    gSettings.nav_agent_slope = defaults.nav_agent_slope;
                    gSettings.nav_cell_size = defaults.nav_cell_size;
                    gSettings.nav_cell_height = defaults.nav_cell_height;
                    changed = true;
                }

                static std::string bakeError;
                if (ImGui::Button("Bake"))
                {
                    bakeError.clear();
                    if (nav->Bake(NavigationSystem::SceneSettingsForBake(), bakeError))
                        GUIState::s_useNavMeshGizmos = true;
                    else
                        ImGui::OpenPopup("Bake failed");
                }
                ui::ItemTooltip("Bake now (held in memory; bake again after moving colliders, or from Lua with nav.bake()).");
                ApplySceneSettingFocus(focus, "nav_bake", effectiveKey);

                if (ImGui::BeginPopup("Bake failed"))
                {
                    ImGui::Text("Bake failed: %s", bakeError.c_str());
                    ImGui::EndPopup();
                }

                const auto *mesh = nav->Mesh();
                if (mesh)
                {
                    const auto &stats = mesh->Stats();
                    ImGui::TextWrapped("Active mesh: %d polygons, baked in %.0f ms", stats.polygons, stats.bakeMs);
                }
                else
                {
                    ImGui::TextWrapped("No navigation mesh baked for this scene.");
                }

                ImGui::BeginDisabled(!mesh);
                ImGui::Checkbox("Show NavMesh", &GUIState::s_useNavMeshGizmos);
                ui::ItemTooltip("Draw the baked navigation mesh polygons as a viewport overlay.");
                ImGui::EndDisabled();
            }
        }

        if (anyVisible)
            *anyVisible = shownAny;

        return changed;
    }
} // namespace pe
