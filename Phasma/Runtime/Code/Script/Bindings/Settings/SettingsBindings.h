#pragma once

#include "API/RHITypes.h"
#include "Base/Settings.h"

namespace pe
{
    struct PostProcessProfile;
    void SelectCustomForLuaCount(PostProcessProfile &profile, std::string_view name);

    struct PipelineSettingsSnapshot
    {
        std::vector<std::pair<bool SceneSettings::*, bool>> bools;
        std::vector<std::pair<float SceneSettings::*, float>> floats;
        std::vector<std::pair<int SceneSettings::*, int>> ints;
        std::vector<std::pair<uint32_t SceneSettings::*, uint32_t>> uint32s;
        std::array<float, 3> lodDistances{};
        std::array<float, 3> depthBias{};
        std::string normalFormat;
        std::string velocityFormat;
        std::string colorGradingMask;
        std::string colorGradingLut;
        RenderMode renderMode = RenderMode::Hybrid;
        RenderMode requestedRenderMode = RenderMode::Hybrid;
        PePresentMode preferredPresentMode = PE_PRESENT_MODE_FIFO;
        std::unordered_map<std::string, uint32_t> renderPassOrders;
        std::string pipelineScript;
        std::map<std::string, std::variant<bool, double, std::string>> pipelineValues;
        bool hasUiReference = false;
        float uiReferenceWidth = 0.0f;
        float uiReferenceHeight = 0.0f;
        std::optional<uint32_t> pendingCascadeCount;
    };

    [[nodiscard]] PipelineSettingsSnapshot CapturePipelineSettingsSnapshot();
    void RestorePipelineSettingsSnapshot(const PipelineSettingsSnapshot &snapshot);

    // Lua settings.get / settings.set on the bool and number keys, a bool as 0 or 1 (the native script view);
    // false for any other key or a non-finite value. render_scale is clamped like rhi.set_render_scale.
    // ui_reference_width / ui_reference_height reach RuntimeUiSystem::SetReferenceSurface (0 = off).
    // Also lod_distance_1..3 and depth_bias_constant / _clamp / _slope, one array element each.
    [[nodiscard]] bool GetSceneSettingNumber(std::string_view name, double &value);
    bool SetSceneSettingNumber(std::string_view name, double value);
    // normal_format, velocity_format, color_grading_mask; nullptr for any other name.
    [[nodiscard]] std::string *SceneSettingString(std::string_view name);
    // rhi.change_present_mode: a surface without the mode falls back; returns the mode in effect (none without
    // a surface).
    std::optional<PePresentMode> RequestPresentModeChange(PePresentMode mode);
    // engine.get_window_mode / set_window_mode tokens: "windowed", "borderless", "fullscreen". Setting is false in
    // the editor (the window is the tool), for an unknown token or without a window, and a no-op on Android.
    [[nodiscard]] const char *GetWindowModeToken();
    bool SetWindowModeToken(std::string_view mode);
    // engine.get_window_size: the window in pixels, 0 x 0 without one.
    void GetWindowSize(int &width, int &height);
} // namespace pe
