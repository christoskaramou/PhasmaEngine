-- Scene Lab 4 (OK): Linear reference + balanced LOD settings
local p = exposed(pipeline.base())
p.split_x = 0.5
p.overlay_alpha = 0.55

function init()
    render_graph.add_fullscreen_pass{
        name = "LabSrgbCompare_OK",
        shader = "Shaders/Labs/LabSrgbLinearCompare.hlsl",
        order = 1240,
        params = {p.split_x, 0.0, p.overlay_alpha, 0.0}
    }
    pe_log("[RefresherLab] Loaded lab_srgb_ok.lua (reference linear shading)")
end
