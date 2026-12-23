#pragma once

namespace pe
{
    class Image;
    class Buffer;
    class CommandBuffer;

    struct AtmosphereData;

    class AtmospherePass : public IRenderPassComponent
    {
    public:
        static int StepCount(int tier, int custom);

        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;

        std::vector<PassInfo *> GetPassInfos() noexcept override
        {
            return {m_passInfo.get(), m_scatter.get()};
        }

    private:
        // How far last frame's sky lookup can stand in for this one's (Sky.hlsl's controls.w).
        enum class HistoryUse
        {
            None = 0,
            SameView = 1,
            Reproject = 2,
        };

        AtmosphereData ResolveFrame(bool hasSunDepth) const;
        HistoryUse AdvanceHistory(const AtmosphereData &data);
        void DrawSky(CommandBuffer *cmd);

        std::shared_ptr<PassInfo> m_scatter = std::make_shared<PassInfo>();
        std::vector<Buffer *> m_uniforms;
        Image *m_viewportRT = nullptr;
        Image *m_frameImage = nullptr;
        Image *m_depth = nullptr;
        Image *m_atlas = nullptr;
        Image *m_history = nullptr;
        vec3 m_position{};
        vec3 m_front{};
        vec4 m_sun{};
        vec4 m_budgets{};
        float m_coverage = 0.f;
        uint32_t m_generation = 0;
        mat4 m_previous{0.f};
        uint64_t m_frame = 0;
        bool m_valid = false;
    };
} // namespace pe
