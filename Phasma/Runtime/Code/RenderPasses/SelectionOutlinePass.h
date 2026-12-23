#pragma once

#include <memory>
#include <vector>

namespace pe
{
    class Image;
    class CommandBuffer;
    class PassInfo;
    class Scene;
    struct SceneSettings;

    // Screen-space selection outline (x-ray), two steps in one pass:
    //   1) draw the frustum-culled selected indirect bucket into an R8 mask,
    //   2) find the mask's edge and blend the outline over "viewport", before TAA so it is de-jittered with the scene.
    class SelectionOutlinePass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override { UpdateDescriptorSets(); }
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override
        {
            std::vector<PassInfo *> passInfos{m_passInfo.get()};
            if (m_passInfoMask)
                passInfos.push_back(m_passInfoMask.get());
            return passInfos;
        }

        void SetScene(Scene *scene) { m_scene = scene; }

    private:
        void DrawMask(CommandBuffer *cmd, Scene &scene);
        void CompositeOutline(CommandBuffer *cmd, const SceneSettings &gs);

        std::shared_ptr<PassInfo> m_passInfoMask;

        Image *m_colorRT = nullptr;
        Image *m_maskRT = nullptr;
        Scene *m_scene = nullptr;
    };
} // namespace pe
