#pragma once

#include "Phasma/MCP/Tool.h"

namespace pe
{
    class GUI;
    class EditorToolRuntime;

    struct EditorToolCatalogContext
    {
        std::string projectRoot;
        GUI *gui = nullptr;
        EditorToolRuntime *runtime = nullptr;
        std::function<void(const std::string &message)> onFeatureRequest;
    };

    std::filesystem::path GetEditorRepoRootFromAssets();
    std::vector<pmcp::ToolDefinition> BuildEditorToolDefinitions(const EditorToolCatalogContext &context);
} // namespace pe
