#pragma once

#include "API/RHITypes.h"

namespace pe
{
    class RenderPass;
    class Descriptor;
    class Shader;
    class Buffer;

    struct PE_API BlendState : PeBlendAttachmentState
    {
        constexpr BlendState() = default;
        constexpr BlendState(
            bool blendEnable,
            PeBlendFactor srcColorBlendFactor,
            PeBlendFactor dstColorBlendFactor,
            PeBlendOp colorBlendOp,
            PeBlendFactor srcAlphaBlendFactor,
            PeBlendFactor dstAlphaBlendFactor,
            PeBlendOp alphaBlendOp,
            PeColorComponentFlags colorWriteMask)
            : PeBlendAttachmentState{
                  blendEnable,
                  srcColorBlendFactor,
                  dstColorBlendFactor,
                  colorBlendOp,
                  srcAlphaBlendFactor,
                  dstAlphaBlendFactor,
                  alphaBlendOp,
                  colorWriteMask}
        {
        }

        static const BlendState Default;
        static const BlendState AdditiveColor;
        static const BlendState AdditiveAlpha;
        static const BlendState TransparencyBlend;
        static const BlendState ParticlesBlend;
    };

    struct PassVariant
    {
        std::string vertexShader;
        std::string fragmentShader;

        std::string cullMode;
        std::string depthCompareOp;
        bool depthWriteEnable = true;
        bool depthTestEnable = true;
        bool blendEnable = false;

        std::string topology;
        std::string polygonMode;
        float lineWidth = 1.0f;

        bool stencilTestEnable = false;
        std::string stencilFailOp;
        std::string stencilPassOp;
        std::string stencilDepthFailOp;
        std::string stencilCompareOp;
        uint32_t stencilCompareMask = 0xFFu;
        uint32_t stencilWriteMask = 0xFFu;
        uint32_t stencilReference = 0u;

        std::vector<std::string> colorBlendAttachments;
        std::vector<std::string> dynamicStates;
        std::vector<std::string> colorFormats;
        std::string depthFormat;

        std::string materialBufferName;
        std::string materialAnnotation;

        bool HasShaders() const { return !vertexShader.empty() || !fragmentShader.empty(); }
    };

    struct HitGroup
    {
        Shader *closestHit = nullptr;
        Shader *anyHit = nullptr;
        Shader *intersection = nullptr;
    };

    struct Acceleration
    {
        Shader *rayGen = nullptr;
        std::vector<Shader *> miss;
        std::vector<HitGroup> hitGroups;
        uint32_t maxRecursionDepth = 1;
    };

    class PassInfo : public Hashable, public NoCopy
    {
    public:
        PassInfo();
        ~PassInfo();

        void Apply(const PassVariant &variant);
        void DestroyShaders();
        void Update();
        // Adopts reflected descriptors, hash, shaders, and pipeline state; caller manages any prior shaders on *this.
        void Adopt(PassInfo &&other);
        size_t GetDescriptorFrameCount() const { return m_descriptorsPF.size(); }
        const std::vector<Descriptor *> &GetDescriptors(uint32_t frame) const { return m_descriptorsPF[frame]; }
        uint64_t GetDescriptorsGeneration() const { return m_descriptorsGeneration; }
        std::vector<std::vector<Descriptor *>> TakeDescriptors();
        void RestoreDescriptors(std::vector<std::vector<Descriptor *>> &&descriptorsPF);

        Shader *pVertShader;
        Shader *pTaskShader;
        Shader *pMeshShader;
        Shader *pFragShader;
        Shader *pCompShader;
        PeTopology topology;
        PePolygonMode polygonMode;
        PeCullMode cullMode;
        float lineWidth;
        bool blendEnable;
        std::vector<BlendState> colorBlendAttachments;
        std::vector<PeDynamicState> dynamicStates;
        std::vector<::PeFormat> colorFormats;
        ::PeFormat depthFormat;
        bool depthBiasEnable;
        float depthBiasConstantFactor;
        float depthBiasClamp;
        float depthBiasSlopeFactor;
        bool depthWriteEnable;
        bool depthTestEnable;
        PeCompareOp depthCompareOp;
        bool stencilTestEnable;
        PeStencilOp stencilFailOp;
        PeStencilOp stencilPassOp;
        PeStencilOp stencilDepthFailOp;
        PeCompareOp stencilCompareOp;
        uint32_t stencilCompareMask;
        uint32_t stencilWriteMask;
        uint32_t stencilReference;
        Acceleration acceleration;
        std::string name;

    private:
        friend class CommandBuffer;
        friend class Pipeline;
        friend class Shader;
        friend struct VulkanCommandBufferImpl;
        friend struct VulkanPipelineImpl;
        friend struct Dx12CommandBufferImpl;
        friend struct Dx12PipelineImpl;
        friend struct WebGpuPipelineImpl;

        void ReflectDescriptors();
        void UpdateHash() override;

        uint64_t m_descriptorsGeneration{0};
        std::vector<PeShaderStageFlags> m_pushConstantStages;
        std::vector<uint32_t> m_pushConstantOffsets;
        std::vector<uint32_t> m_pushConstantSizes;
        std::vector<std::vector<Descriptor *>> m_descriptorsPF;
    };

    class Pipeline : public NoCopy
    {
    public:
        enum class Type : uint8_t
        {
            Graphics,
            Compute,
            RayTracing,
        };

        struct Impl;

        static Pipeline *Create(RenderPass *renderPass, PassInfo &info);
        static void Destroy(Pipeline *&pipeline);
        static std::vector<Pipeline *> GetHandles();

        Pipeline(RenderPass *renderPass, PassInfo &info);
        ~Pipeline();

        PassInfo &GetInfo() { return m_info; }
        const PassInfo &GetInfo() const { return m_info; }
        Type GetType() const { return m_type; }
        const std::vector<PeShaderStageFlags> &GetPushConstantStages() const { return m_pushConstantStages; }
        const std::vector<uint32_t> &GetPushConstantOffsets() const { return m_pushConstantOffsets; }
        const std::vector<uint32_t> &GetPushConstantSizes() const { return m_pushConstantSizes; }

    private:
        friend class CommandBuffer;
        friend struct VulkanCommandBufferImpl;
        friend struct VulkanPipelineImpl;
        friend struct Dx12PipelineImpl;
        friend struct WebGpuPipelineImpl;

        Impl *m_impl{};
        PassInfo &m_info;
        Type m_type{Type::Graphics};
        std::vector<PeShaderStageFlags> m_pushConstantStages{};
        std::vector<uint32_t> m_pushConstantOffsets{};
        std::vector<uint32_t> m_pushConstantSizes{};
    };
} // namespace pe
