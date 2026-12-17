#pragma once

namespace pe
{
    class Image;
    class CommandBuffer;
    class PassInfo;
    void DrawDisplayOutput(std::shared_ptr<PassInfo> &pipeline, CommandBuffer *cmd,
                           Image *source, Image *target, float peakNits);

    // Tonemap pass
    class TonemapPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void DeclareOutputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;

        bool HasMeter() const { return m_meter != nullptr; }
        const std::string &MeterFailure() const { return m_failure; }
        Image *GetResolvedImage() const { return m_resolvedImage; }

    private:
        friend class Renderer;

        struct Meter;
        void CreateMeter(Image *input);
        void RetireMeter();
        bool MeterScene(CommandBuffer *cmd);

        std::shared_ptr<Meter> m_meter;
        std::string m_failure;
        size_t m_revision = 0;

        Image *m_sceneColor = nullptr;
        Image *m_resolvedImage = nullptr;
        Image *m_displayRT = nullptr;
        bool m_usesHdr = false;
    };
} // namespace pe
