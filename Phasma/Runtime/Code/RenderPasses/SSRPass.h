#pragma once

namespace pe
{
    class Descriptor;
    class Camera;
    class Scene;
    class Image;
    class Buffer;
    class CommandBuffer;

    class SSRPass : public IRenderPassComponent
    {
    public:
        static bool NeedsScreenBounce();

        std::vector<PassInfo *> GetPassInfos() noexcept override;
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

        void SetupGraphics(PassInfo &pass, bool ultra);
        void BindInputs(Descriptor *set, uint32_t frame);
        void AllocateUltra();
        void ReleaseUltra(bool defer);
        void BuildHierarchy(CommandBuffer *cmd);
        float BindUltra(uint32_t frame);
        bool AdvanceHistory();

        std::shared_ptr<PassInfo> m_ultraPass;
        std::shared_ptr<PassInfo> m_reducePass;
        Image *m_velocity = nullptr;
        Image *m_near4 = nullptr;
        Image *m_near16 = nullptr;
        Image *m_near64 = nullptr;
        Image *m_radiance[2]{};
        Image *m_surface[2]{};
        uint32_t m_write = 0;
        bool m_ultra = false;
        const Camera *m_camera = nullptr;
        const Scene *m_scene = nullptr;
        uint32_t m_generation = 0;
        uint64_t m_lastFrame = 0;
        vec3 m_front{};
        vec3 m_position{};
        mat4 m_projection{};
        mat4 m_view{1.f};
        mat4 m_reflectionInput[5];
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
