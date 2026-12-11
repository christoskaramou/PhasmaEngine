-- Scene Lab 3 (OK): Extends pipeline.base() and registers a native fullscreen diagnostic pass at order 1240
-- (AFTER GBufferOpaque 300 and BEFORE TAA 1300 so TAA de-jitters it cleanly).
local p = exposed(pipeline.base())
p.split_x = 0.5
p.overlay_alpha = 0.65

function init()
    render_graph.add_fullscreen_pass{
        name = "LabDepthNormalViz_OK",
        shader = "Shaders/Labs/LabDepthNormalViz.hlsl",
        order = 1240,
        params = {p.split_x, p.overlay_alpha, 0.0, 0.0}
    }
    pe_log("[RefresherLab] Loaded lab_overlay_ok.lua (order=1240, pre-TAA, valid G-Buffer Normal read)")
end
