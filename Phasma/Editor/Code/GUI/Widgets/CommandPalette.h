#pragma once
#include "GUI/Widget.h"
#include "Scene/SceneNodeHandle.h"

struct ImGuiInputTextCallbackData;

namespace pe
{
    // Ctrl+P: editor actions and current scene objects.
    class CommandPalette : public Widget
    {
    public:
        CommandPalette() : Widget("Command Palette") { m_open = false; }
        void Open();
        void Update() override;

    private:
        struct Entry
        {
            std::string id;
            std::string label;
            std::string category;
            std::string detail;
            std::string argsJson = "{}";
            std::string haystack;
            SceneNodeHandle object;
            bool toggle = false;
            bool enabled = true;
            bool hasChecked = false;
            bool checked = false;
        };

        void Refresh();
        void AddObjects();
        void Filter();
        bool Available(const Entry &entry) const;
        void DrawRow(int index, bool &run);
        void Run(const Entry &entry);
        void DrawResults(bool &run);
        static int InputCallback(ImGuiInputTextCallbackData *data);

        std::vector<Entry> m_entries;
        std::vector<int> m_matches;
        const Scene *m_scene = nullptr;
        uint32_t m_generation = 0;
        uint32_t m_nodeCount = 0;
        char m_query[128] = {};
        int m_cursor = 0;
        bool m_assetsTruncated = false;
        bool m_cursorMoved = false;
        bool m_justOpened = false;
    };
} // namespace pe
