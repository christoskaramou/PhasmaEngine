-- Scene Lab 3 (FAULT):
-- 1) Places LabDepthNormalViz_FAULT at order 205 (BEFORE GBufferOpaque 300!).
--    Note: render_graph.add_fullscreen_pass does NOT declare RG reads/writes (undeclared hazard!).
-- 2) Also adds a declared render_graph.add_pass at order 205 with reads = {"normal"}, writes = {"viewport"}
--    so RenderGraph::Compile explicitly detects and logs the [RenderGraph] read-before-writer warning!
local p = exposed(pipeline.base())
p.split_x = 0.5
p.overlay_alpha = 0.65

function init()
    render_graph.add_fullscreen_pass{
        name = "LabDepthNormalViz_FAULT",
        shader = "Shaders/Labs/LabDepthNormalViz.hlsl",
        order = 205,
        params = {p.split_x, p.overlay_alpha, 1.0, 0.0}
    }
    render_graph.add_pass{
        name = "LabNormalReadHazard_DECL",
        order = 205,
        reads = {"normal"},
        writes = {"viewport"},
        fn = function(cmd) end
    }
    pe_log("[RefresherLab] Loaded lab_overlay_fault.lua (order=205 BEFORE GBufferOpaque 300 -> LabNormalReadHazard_DECL triggers [RenderGraph] warning!)")
end
