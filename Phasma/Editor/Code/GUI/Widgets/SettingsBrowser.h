#pragma once

#include "GUI/Widget.h"
#include "GUI/Widgets/SceneSettingsControls.h"
#include "Project/ProjectSelection.h"

namespace pe
{
    class SettingsBrowser : public Widget
    {
    public:
        SettingsBrowser() : Widget("Settings") { m_open = false; }

        void OpenTo(const std::string &group, const std::string &section = {}, const std::string &key = {});
        void Update() override;

    private:
        enum class Group : int
        {
            Editor = 0,
            Project = 1,
            Scene = 2,
            Developer = 3
        };

        bool MatchesFilter(const char *text) const;
        void RefreshProjectInfo();
        void DrawCategoryList(bool horizontal);
        void DrawEditorPane();
        void DrawProjectPane();
        void DrawScenePane();
        void DrawDeveloperPane();

        Group m_activeGroup = Group::Editor;
        SettingsFocusRequest m_focus{};
        char m_filter[128] = {};
        bool m_focusWindow = false;
        bool m_popupWasOpen = false;
        bool m_projectInfoLoaded = false;
        ProjectSelection m_projectSelection{};
        std::string m_runtimeStartupScene;
        bool m_runtimeAudioMuted = false;
    };
} // namespace pe
