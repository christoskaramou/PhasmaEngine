#pragma once

#include <string>

namespace pe
{
    struct SettingsFocusRequest
    {
        std::string section; // "Rendering", "Atmosphere", "Debug & Overlays", "Simulation & Physics", "Navigation", "Pipeline"
        std::string key;     // e.g. "render_scale", "preferred_present_mode", "atmosphere", "fog", "time_scale", "physics_rate", "render_mode", "hdr", "exposure_ev", "ssao", "gtao", "ssr", "taa", "fxaa", etc.
        bool active = false;
    };

    // Draws the scene-owned settings (render scale, present mode, lighting, atmosphere, debug overlays,
    // simulation, navigation) under collapsible sections. The render path, passes and post-process
    // defaults are the pipeline's (PipelineControls.h). Returns true if any serializable value changed.
    bool DrawSceneSettingsControls(SettingsFocusRequest *focus = nullptr,
                                   const char *filter = nullptr,
                                   bool *anyVisible = nullptr);
} // namespace pe
