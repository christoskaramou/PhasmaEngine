#pragma once
#include "GUI/Widget.h"

namespace pe
{
    class Scene;
    struct NodeId;

    class Hierarchy : public Widget
    {
    public:
        Hierarchy();
        ~Hierarchy() override;
        void Init(GUI *gui) override;
        void Update() override;

        static void CreateEmptyNode(Scene &scene, NodeId *parent);
        static void DrawSceneSettingsButton(Scene &scene, GUI *gui);

    private:
        NodeId *m_lastSelectedNode = nullptr;

        // For auto-expansion
        NodeId *m_nodeToExpand = nullptr;
        std::unordered_set<NodeId *> m_nodesToExpand;
        bool m_scrollToSelection = false;

        char m_searchBuffer[128] = {};
    };
} // namespace pe
