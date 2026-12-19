#pragma once

struct ImFont;

namespace pe
{
    enum class AssetPreviewType
    {
        None,
        ModelAsset,
        Script,
        Shader,
        Image,
        SpriteSheet,
        Sprite
    };

    enum class GUIStyle
    {
        Classic, // Original PhasmaEngine style
        Dark,    // ImGui Dark style
        Light,   // ImGui Light style
        Modern,  // Modern Dark theme
        Unity,   // Unity-inspired dark theme
        Unreal   // Unreal Engine-inspired dark theme
    };

    struct AssetPreviewState
    {
        AssetPreviewType type = AssetPreviewType::None;
        std::string label{};
        std::string fullPath{};
    };

    class GUIState
    {
    public:
        static AssetPreviewState s_assetPreview;
        static std::atomic_bool s_modelLoading;

        // SceneView State
        static void *s_viewportTextureId;
        static bool s_sceneViewFloating;
        static bool s_sceneViewRedockQueued;
        static bool s_sceneViewFocused;
        static bool s_hierarchyFocused;
        static Image *s_sceneViewImage;
        static bool s_sceneViewImageRectValid;
        static float s_sceneViewImageMinX;
        static float s_sceneViewImageMinY;
        static float s_sceneViewImageAbsMinX;
        static float s_sceneViewImageAbsMinY;
        static float s_sceneViewImageWidth;
        static float s_sceneViewImageHeight;
        static float s_sceneViewPanelAspect; // viewport panel width / height, 0 until drawn
        static bool s_useTransformGizmo;
        static bool s_useLightGizmos;
        static bool s_useCameraGizmos;
        static bool s_useColliderGizmos;  // every physics collider; the selected node's always shows
        static bool s_useNavMeshGizmos;   // the baked navigation mesh's polygon edges
        static bool s_useProbeGridGizmos; // GI world probe dots and cascade bounds, seen through geometry
        static bool s_useAudioGizmos;     // audio source icons; the selected source's min/max distance
        static bool s_useEmitterGizmos;   // particle emitter icons; the selected one's spawn radius and velocity
        static bool s_usePhysics2DGizmos; // 2D physics shapes in the XY plane
        static bool s_useOrientationGizmo;
        // Play Mode State
        static bool s_playMode;
        static bool s_isPaused;

        // GUI Style
        static GUIStyle s_guiStyle;
        static bool s_compactDensity;

        // Style-specific fonts
        static ImFont *s_fontClassic;
        static ImFont *s_fontUnity;
        static ImFont *s_fontUnreal;
        static ImFont *s_fontModern;
        static ImFont *s_fontDark;
        static ImFont *s_fontLight;

        static void OpenExternalPath(const std::string &absPath);
        static void UpdateAssetPreview(AssetPreviewType type, const std::string &label, const std::string &fullPath);
        static float GetSceneViewAspectRatio(float fallbackAspect);
    };
} // namespace pe
