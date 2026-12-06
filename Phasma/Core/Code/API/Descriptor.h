#pragma once

#include "API/RHITypes.h"
#include "Base/PhasmaExport.h"

namespace pe
{
    PE_API uint64_t NextDescriptorResourceId();

    class AccelerationStructure;
    class Buffer;
    class ImageView;
    class Sampler;

    struct DescriptorPoolSize
    {
        PeBindingType type = PE_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        uint32_t descriptorCount = 0;
    };

    struct DescriptorPoolDesc
    {
        std::vector<DescriptorPoolSize> sizes{};
        uint32_t maxSets = 1;
        bool updateAfterBind = true;
    };

    class DescriptorPool : public NoCopy
    {
    public:
        struct Impl;

        static DescriptorPool *Create(const DescriptorPoolDesc &desc, const std::string &name);
        static DescriptorPool *Create(const std::vector<DescriptorPoolSize> &sizes,
                                      const std::string &name,
                                      uint32_t maxSets = 1,
                                      bool updateAfterBind = true);
        static void Destroy(DescriptorPool *&pool);
        static std::vector<DescriptorPool *> GetHandles();

        const DescriptorPoolDesc &GetDesc() const { return m_desc; }
        const std::string &GetName() const { return m_name; }

    private:
        friend struct VulkanDescriptorPoolImpl;
        friend struct Dx12DescriptorPoolImpl;
        friend struct WebGpuDescriptorPoolImpl;

        DescriptorPool(const DescriptorPoolDesc &desc, const std::string &name);
        ~DescriptorPool();

        Impl *m_impl{};
        DescriptorPoolDesc m_desc{};
        std::string m_name{};
    };

    struct DescriptorBindingInfo
    {
        uint32_t binding = (uint32_t)-1;
        uint32_t count = 1;
        uint32_t dxRegister = (uint32_t)-1;
        uint32_t dxSpace = 0;
        PeImageLayout imageLayout = PE_IMAGE_LAYOUT_UNDEFINED;
        PeBindingType type = PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        uint32_t structuredStride = 0;
        bool bindless = false;
        std::string name{};
        WebGpuBindingFacts webgpu{};
    };

    struct DescriptorUpdateInfo
    {
        uint32_t binding = (uint32_t)-1;
        std::vector<Buffer *> buffers{};
        std::vector<uint64_t> offsets{};
        std::vector<uint64_t> ranges{}; // range of the buffers in bytes to use
        std::vector<ImageView *> views{};
        std::vector<Sampler *> samplers{}; // if type == CombinedImageSampler, these are the samplers for each view
        std::vector<AccelerationStructure *> accelerationStructures{};
    };

    class DescriptorLayout : public NoCopy
    {
    public:
        struct Impl;

        static DescriptorLayout *Create(const std::vector<DescriptorBindingInfo> &bindingInfos,
                                        PeShaderStageFlags stage,
                                        const std::string &name,
                                        bool pushDescriptor = false);
        static void Destroy(DescriptorLayout *&layout);
        static std::vector<DescriptorLayout *> GetHandles();

        uint32_t GetVariableCount() const { return m_variableCount; }
        bool IsPushDescriptor() const { return m_pushDescriptor; }
        PeShaderStageFlags GetStage() const { return m_stage; }
        const std::vector<DescriptorBindingInfo> &GetBindingInfos() const { return m_bindingInfos; }
        const std::string &GetName() const { return m_name; }

        inline static size_t CalculateHash(const std::vector<DescriptorBindingInfo> &bindingInfos,
                                           PeShaderStageFlags stage,
                                           bool pushDescriptor = false)
        {
            Hash hash;
            hash.Combine(stage);
            hash.Combine(pushDescriptor);
            for (size_t i = 0; i < bindingInfos.size(); i++)
            {
                const DescriptorBindingInfo &info = bindingInfos[i];
                hash.Combine(info.binding);
                hash.Combine(info.count);
                hash.Combine(info.dxRegister);
                hash.Combine(info.dxSpace);
                hash.Combine(static_cast<uint32_t>(info.imageLayout));
                hash.Combine(static_cast<uint32_t>(info.type));
                hash.Combine(info.structuredStride);
                hash.Combine(info.bindless);
                hash.Combine(info.webgpu.buffer);
                hash.Combine(info.webgpu.sampleType);
                hash.Combine(info.webgpu.viewDimension);
                hash.Combine(info.webgpu.storageFormat);
                hash.Combine(info.webgpu.storageAccess);
                hash.Combine(info.webgpu.sampler);
                hash.Combine(info.webgpu.multisampled);
            }

            return hash;
        }

        inline static DescriptorLayout *GetOrCreate(const std::vector<DescriptorBindingInfo> &bindingInfos,
                                                    PeShaderStageFlags stage,
                                                    bool pushDescriptor = false)
        {
            static size_t count = 0;
            size_t hash = DescriptorLayout::CalculateHash(bindingInfos, stage, pushDescriptor);
            std::lock_guard<std::mutex> lock(s_layoutMutex);
            auto it = DescriptorLayout::s_descriptorLayouts.find(hash);
            if (it == DescriptorLayout::s_descriptorLayouts.end())
            {
                DescriptorLayout *layout = DescriptorLayout::Create(bindingInfos, stage, "Descriptor_layout_" + std::to_string(count), pushDescriptor);
                DescriptorLayout::s_descriptorLayouts[hash] = layout;
                return layout;
            }
            else
            {
                return it->second;
            }
        }

        inline static void ClearCache()
        {
            std::lock_guard<std::mutex> lock(s_layoutMutex);
            for (auto &[hash, layout] : s_descriptorLayouts)
                DescriptorLayout::Destroy(layout);
            s_descriptorLayouts.clear();
        }

    private:
        friend struct VulkanDescriptorLayoutImpl;
        friend struct Dx12DescriptorLayoutImpl;
        friend struct WebGpuDescriptorLayoutImpl;

        DescriptorLayout(const std::vector<DescriptorBindingInfo> &bindingInfos,
                         PeShaderStageFlags stage,
                         const std::string &name,
                         bool pushDescriptor);
        ~DescriptorLayout();

        inline static std::mutex s_layoutMutex{};
        inline static std::unordered_map<size_t, DescriptorLayout *> s_descriptorLayouts{};

        Impl *m_impl{};
        std::vector<DescriptorBindingInfo> m_bindingInfos{};
        PeShaderStageFlags m_stage{};
        std::string m_name{};
        uint32_t m_variableCount{};
        bool m_pushDescriptor{};
        bool m_allowUpdateAfterBind{};
    };

    class DescriptorLayoutBuilder
    {
    public:
        DescriptorLayoutBuilder &AddBinding(uint32_t binding,
                                            PeBindingType type,
                                            uint32_t count = 1,
                                            PeImageLayout imageLayout = PE_IMAGE_LAYOUT_UNDEFINED,
                                            bool bindless = false,
                                            const std::string &name = "");
        DescriptorLayoutBuilder &SetStage(PeShaderStageFlags stage);
        DescriptorLayoutBuilder &SetPushDescriptor(bool pushDescriptor);
        DescriptorLayoutBuilder &SetName(const std::string &name);

        DescriptorLayout *Build() const;
        const std::vector<DescriptorBindingInfo> &GetBindings() const { return m_bindingInfos; }

    private:
        std::vector<DescriptorBindingInfo> m_bindingInfos{};
        PeShaderStageFlags m_stage = PE_SHADER_STAGE_ALL;
        bool m_pushDescriptor = false;
        std::string m_name = "Descriptor_layout";
    };

    class Descriptor : public NoCopy
    {
    public:
        struct Impl;

        static Descriptor *Create(const std::vector<DescriptorBindingInfo> &bindingInfos,
                                  PeShaderStageFlags stage,
                                  bool pushDescriptor,
                                  const std::string &name);
        static void Destroy(Descriptor *&descriptor);
        static std::vector<Descriptor *> GetHandles();

        void SetImageViews(uint32_t binding,
                           const std::vector<ImageView *> &views,
                           const std::vector<Sampler *> &samplers = {});
        void SetImageView(uint32_t binding, ImageView *view, Sampler *sampler = nullptr);
        void SetBuffers(uint32_t binding,
                        const std::vector<Buffer *> &buffers,
                        const std::vector<uint64_t> &offsets = {},
                        const std::vector<uint64_t> &ranges = {});
        void SetBuffer(uint32_t binding, Buffer *buffer, uint64_t offset = 0, uint64_t range = 0);
        void SetSamplers(uint32_t binding, const std::vector<Sampler *> &samplers);
        void SetSampler(uint32_t binding, Sampler *sampler);
        void SetAccelerationStructure(uint32_t binding, AccelerationStructure *tlas);
        void Update();
        DescriptorPool *GetPool() const { return m_pool; }
        DescriptorLayout *GetLayout() const { return m_layout; }
        PeShaderStageFlags GetStage() const { return m_stage; }
        bool HasBinding(uint32_t binding) const;
        const std::vector<DescriptorUpdateInfo> &GetBoundResources() const { return m_boundResources; }
        const std::vector<DescriptorBindingInfo> &GetBindingInfos() const { return m_bindingInfos; }

        // A bindless (last) binding holds GetVariableCount() descriptors, up to its declared count.
        uint32_t GetVariableCount() const { return m_variableCount; }
        uint32_t GetBindingCapacity(size_t bindingIndex) const;
        // Owned by the RHI and shared by every pass that binds it; Destroy leaves it alone.
        bool IsShared() const { return m_shared; }
        // A set whose only binding is the scene texture array (PE_TEXTURE_TABLE_NAME).
        bool IsTextureTable() const;

        static uint32_t GetBindlessCapacity();
        static size_t GetBindlessArrayCount();
        // Resizes every live bindless array to the given capacity; false keeps the previous one.
        static bool ResizeBindless(uint32_t capacity);

    private:
        friend class RHI;
        friend struct VulkanDescriptorImpl;
        friend struct Dx12DescriptorImpl;
        friend struct WebGpuDescriptorImpl;

        struct BoundSignature
        {
            bool valid = false;
            std::vector<uint64_t> bufferIds{};
            std::vector<uint64_t> offsets{};
            std::vector<uint64_t> ranges{};
            std::vector<uint64_t> viewIds{};
            std::vector<uint64_t> samplerIds{};
        };

        Descriptor(const std::vector<DescriptorBindingInfo> &bindingInfos,
                   PeShaderStageFlags stage,
                   bool pushDescriptor,
                   const std::string &name);
        ~Descriptor();

        DescriptorPool *CreatePool() const;
        void CreateBackend();
        bool SetVariableCount(uint32_t count);
        static bool MatchesBoundSignature(const BoundSignature &sig, const DescriptorUpdateInfo &update);
        static void UpdateBoundSignature(BoundSignature &sig, const DescriptorUpdateInfo &update);

        Impl *m_impl{};
        DescriptorPool *m_pool{};
        DescriptorLayout *m_layout{};
        uint32_t m_variableCount = 1;
        bool m_shared = false;
        std::vector<DescriptorBindingInfo> m_bindingInfos{};
        std::vector<DescriptorUpdateInfo> m_updateInfos{}; // for partial updates
        std::vector<DescriptorUpdateInfo> m_boundResources{};
        std::vector<BoundSignature> m_boundSignatures{};
        std::vector<std::vector<Sampler *>> m_pendingSamplers{};
        bool m_pushDescriptor{};
        std::vector<uint32_t> m_dynamicOffsets{};
        PeShaderStageFlags m_stage{};
        std::string m_name{};
    };

} // namespace pe
