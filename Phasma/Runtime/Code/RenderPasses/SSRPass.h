#pragma once

namespace pe
{
    class Image;
    class Buffer;
    class CommandBuffer;

    class SSRPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;

    private:
        struct BoundEnvironment
        {
            Image *cube = nullptr;
            Image *lut = nullptr;
            Image *ao = nullptr;
        };

        bool BindEnvironment(uint32_t frame);

        mat4 m_reflectionInput[4];
        std::vector<Buffer *> m_reflectionUBs;
        Image *m_viewportRT = nullptr;
        Image *m_normalRT = nullptr;
        Image *m_depth = nullptr;
        Image *m_srmRT = nullptr;
        Image *m_albedoRT = nullptr;
        Image *m_transparencyRT = nullptr;
        Image *m_frameImage = nullptr;
        Image *m_aoRT = nullptr;
        std::vector<BoundEnvironment> m_boundEnvironment; // per frame slot
        bool m_environmentBound = false;
    };
} // namespace pe
