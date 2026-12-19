#pragma once
#include "GUI/Widget.h"
#include "Scene/SelectionManager.h"

namespace pe
{
    class Properties : public Widget
    {
    public:
        Properties() : Widget("Properties") {}
        void Update() override;
        bool IsPinned() const { return m_pin.active; }

    private:
        // Inspector "pin" (lock): when active, the panel keeps showing this captured selection even as the
        // global selection changes — until unpinned or the pinned node is deleted.
        struct PinnedSelection
        {
            bool active = false;
            SelectionType type = SelectionType::Node;
            NodeId *node = nullptr;
            LightType lightType = LightType::Directional;
            int lightIndex = -1;
            int emitterIndex = -1;
            int cameraIndex = -1;
        };
        PinnedSelection m_pin;

        char m_componentFilter[64] = {};

        NodeId *m_scriptCheckNode = nullptr;
        std::string m_scriptCheckPath;
        double m_scriptCheckTime = -1.0;
        bool m_scriptMissing = false;
    };
} // namespace pe
