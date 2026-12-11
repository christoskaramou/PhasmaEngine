-- Scene Lab 4 (FAULT): Right half simulates missing sRGB decode (milky washed-out gamma) + aggressive LOD shift
local p = exposed(pipeline.base())
p.split_x = 0.5
p.overlay_alpha = 0.55

function init()
    render_graph.add_fullscreen_pass{
        name = "LabSrgbCompare_FAULT",
        shader = "Shaders/Labs/LabSrgbLinearCompare.hlsl",
        order = 1240,
        params = {p.split_x, 1.0, p.overlay_alpha, 0.0}
    }
    pe_log("[RefresherLab] Loaded lab_srgb_fault.lua (right half simulates missing sRGB decode!)")
end
