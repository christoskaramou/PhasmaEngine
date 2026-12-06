#include "API/Descriptor_Internal.h"
#include "API/Buffer.h"
#include "API/Image.h"
#include "API/ImageView.h"
#include "API/RHI.h"
#include "API/Sampler.h"
#if defined(PE_VULKAN)
#include "API/Vulkan/VulkanDescriptorImpl.h"
#endif
#if defined(PE_WIN32)
#include "API/DX12/Dx12DescriptorImpl.h"
#endif
#if defined(PE_WEB)
#include "API/WebGPU/WebGpuDescriptorImpl.h"
#endif

namespace pe
{
    uint64_t NextDescriptorResourceId()
    {
        static std::atomic<uint64_t> s_nextId{1};
        return s_nextId.fetch_add(1, std::memory_order_relaxed);
    }

    DescriptorPool::Impl *CreateDescriptorPoolImpl(DescriptorPool *owner, const DescriptorPoolDesc &desc)
    {
        switch (RHII.GetApi())
        {
#if defined(PE_VULKAN)
        case PE_GRAPHICS_API_VULKAN:
            return new VulkanDescriptorPoolImpl(owner, desc);
#endif
#if defined(PE_WIN32)
        case PE_GRAPHICS_API_DX12:
            return new Dx12DescriptorPoolImpl(owner, desc);
#endif
#if defined(PE_WEB)
        case PE_GRAPHICS_API_WEBGPU:
            return new WebGpuDescriptorPoolImpl();
#endif
        default:
            PE_ERROR("CreateDescriptorPoolImpl: unsupported graphics api %u", static_cast<uint32_t>(RHII.GetApi()));
            return nullptr;
        }
    }

    DescriptorLayout::Impl *CreateDescriptorLayoutImpl(DescriptorLayout *owner)
    {
        switch (RHII.GetApi())
        {
#if defined(PE_VULKAN)
        case PE_GRAPHICS_API_VULKAN:
            return new VulkanDescriptorLayoutImpl(owner);
#endif
#if defined(PE_WIN32)
        case PE_GRAPHICS_API_DX12:
            return new Dx12DescriptorLayoutImpl(owner);
#endif
#if defined(PE_WEB)
        case PE_GRAPHICS_API_WEBGPU:
            return new WebGpuDescriptorLayoutImpl(owner);
#endif
        default:
            PE_ERROR("CreateDescriptorLayoutImpl: unsupported graphics api %u", static_cast<uint32_t>(RHII.GetApi()));
            return nullptr;
        }
    }

    Descriptor::Impl *CreateDescriptorImpl(Descriptor *owner)
    {
        switch (RHII.GetApi())
        {
#if defined(PE_VULKAN)
        case PE_GRAPHICS_API_VULKAN:
            return new VulkanDescriptorImpl(owner);
#endif
#if defined(PE_WIN32)
        case PE_GRAPHICS_API_DX12:
            return new Dx12DescriptorImpl(owner);
#endif
#if defined(PE_WEB)
        case PE_GRAPHICS_API_WEBGPU:
            return new WebGpuDescriptorImpl(owner);
#endif
        default:
            PE_ERROR("CreateDescriptorImpl: unsupported graphics api %u", static_cast<uint32_t>(RHII.GetApi()));
            return nullptr;
        }
    }

    namespace
    {
        int32_t GetBindingIndex(uint32_t binding, const std::vector<DescriptorBindingInfo> &bindingInfos)
        {
            for (int32_t i = 0; i < bindingInfos.size(); i++)
            {
                if (bindingInfos[i].binding == binding)
                    return i;
            }
            PE_WARN("[Descriptor] Binding %u not found", binding);
            return -1;
        }

        bool IsUpdateAfterBindCompatible(PeBindingType type)
        {
            return type != PE_DESCRIPTOR_TYPE_INPUT_ATTACHMENT &&
                   type != PE_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC &&
                   type != PE_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        }

        bool HasDescriptorUpdate(const DescriptorUpdateInfo &info)
        {
            return !info.views.empty() ||
                   !info.buffers.empty() ||
                   !info.samplers.empty() ||
                   !info.accelerationStructures.empty();
        }

        bool IsImageBindingType(PeBindingType type)
        {
            return type == PE_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                   type == PE_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                   type == PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                   type == PE_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        }

        bool IsBufferBindingType(PeBindingType type)
        {
            return type == PE_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                   type == PE_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                   type == PE_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                   type == PE_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
                   type == PE_DESCRIPTOR_TYPE_STRUCTURED_BUFFER ||
                   type == PE_DESCRIPTOR_TYPE_BYTE_ADDRESS_BUFFER;
        }

        bool IsSamplerBindingType(PeBindingType type)
        {
            return type == PE_DESCRIPTOR_TYPE_SAMPLER ||
                   type == PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        }

        bool IsAccelerationStructureBindingType(PeBindingType type)
        {
            return type == PE_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE;
        }

        int32_t ResolveBindingIndex(uint32_t binding,
                                    const std::vector<DescriptorBindingInfo> &bindingInfos,
                                    bool (*isExpectedType)(PeBindingType),
                                    const char *expectedKind)
        {
            const int32_t bindingIndex = GetBindingIndex(binding, bindingInfos);
            if (bindingIndex == -1)
                return -1;

            if (!isExpectedType(bindingInfos[bindingIndex].type))
            {
                PE_WARN("[Descriptor] Type mismatch: Binding %u is not %s type!", binding, expectedKind);
                return -1;
            }

            return bindingIndex;
        }

        void ResetUpdateInfo(DescriptorUpdateInfo &info, uint32_t binding, bool keepViews, bool keepSamplers)
        {
            info.binding = binding;
            info.buffers.clear();
            info.offsets.clear();
            info.ranges.clear();
            info.accelerationStructures.clear();

            if (!keepViews)
                info.views.clear();

            if (!keepSamplers)
                info.samplers.clear();
        }

        void ClearUpdateInfo(DescriptorUpdateInfo &info)
        {
            ResetUpdateInfo(info, static_cast<uint32_t>(-1), false, false);
        }

        uint64_t ResourceId(const Buffer *buffer)
        {
            return buffer ? buffer->GetUniqueId() : 0;
        }

        uint64_t ResourceId(const ImageView *view)
        {
            return view ? view->GetUniqueId() : 0;
        }

        uint64_t ResourceId(const Sampler *sampler)
        {
            return sampler ? sampler->GetUniqueId() : 0;
        }

        template <class T>
        bool MatchesResourceIds(const std::vector<uint64_t> &boundIds, const std::vector<T *> &updatePtrs)
        {
            if (updatePtrs.empty())
                return true;

            if (boundIds.size() != updatePtrs.size())
                return false;

            for (size_t i = 0; i < updatePtrs.size(); ++i)
            {
                if (boundIds[i] != ResourceId(updatePtrs[i]))
                    return false;
            }

            return true;
        }

        void ResolveCombinedSamplers(DescriptorUpdateInfo &update)
        {
            if (update.views.empty())
                return;

            if (update.samplers.size() > update.views.size())
                update.samplers.resize(update.views.size());
            else if (update.samplers.size() < update.views.size())
                update.samplers.resize(update.views.size(), nullptr);

            for (size_t i = 0; i < update.views.size(); ++i)
            {
                if (update.samplers[i])
                    continue;

                ImageView *view = update.views[i];
                if (view && view->GetParent())
                    update.samplers[i] = view->GetParent()->GetSampler();
            }
        }

        void TrimTrailingNullSamplers(std::vector<Sampler *> &samplers)
        {
            while (!samplers.empty() && !samplers.back())
                samplers.pop_back();
        }

        void StoreTrailingPendingSamplers(std::vector<Sampler *> &pendingSamplers,
                                          const std::vector<Sampler *> &samplers,
                                          size_t startIndex)
        {
            if (samplers.size() <= startIndex)
                return;

            if (pendingSamplers.size() < samplers.size())
                pendingSamplers.resize(samplers.size(), nullptr);

            std::copy(samplers.begin() + startIndex, samplers.end(), pendingSamplers.begin() + startIndex);
        }

        bool PrepareCombinedImageSamplerUpdate(DescriptorUpdateInfo &update,
                                               const DescriptorUpdateInfo &bound,
                                               std::vector<Sampler *> &pendingSamplers)
        {
            if (update.views.empty() && !update.samplers.empty())
            {
                // Vulkan descriptor sets and DX12 skip sampler-only writes on combined bindings; pair only the
                // supplied sampler prefix with its corresponding views so untouched tail views are not replayed.
                const size_t count = std::min(update.samplers.size(), bound.views.size());

                // Clear slots paired with bound views now, and preserve pending samplers past the supplied prefix.
                const size_t clearCount = std::min(count, pendingSamplers.size());
                for (size_t i = 0; i < clearCount; ++i)
                    pendingSamplers[i] = nullptr;

                StoreTrailingPendingSamplers(pendingSamplers, update.samplers, count);
                TrimTrailingNullSamplers(pendingSamplers);

                if (count == 0)
                    return false;

                update.views.assign(bound.views.begin(), bound.views.begin() + count);
                update.samplers.resize(count);
            }
            else if (!update.views.empty())
            {
                if (update.samplers.size() > update.views.size() && bound.views.size() > update.views.size())
                {
                    const size_t pairedCount = std::min(update.samplers.size(), bound.views.size());
                    update.views.insert(update.views.end(),
                                        bound.views.begin() + update.views.size(),
                                        bound.views.begin() + pairedCount);
                }

                const size_t writeCount = update.views.size();
                if (update.samplers.size() > writeCount)
                {
                    StoreTrailingPendingSamplers(pendingSamplers, update.samplers, writeCount);
                    update.samplers.resize(writeCount);
                }
                else if (update.samplers.size() < writeCount)
                {
                    update.samplers.resize(writeCount, nullptr);
                }

                const size_t pendingCount = std::min(writeCount, pendingSamplers.size());
                for (size_t i = 0; i < pendingCount; ++i)
                {
                    if (!update.samplers[i])
                        update.samplers[i] = pendingSamplers[i];

                    pendingSamplers[i] = nullptr;
                }

                TrimTrailingNullSamplers(pendingSamplers);
            }

            ResolveCombinedSamplers(update);
            return true;
        }

        bool MatchesBufferSignature(const std::vector<uint64_t> &boundIds,
                                    const std::vector<uint64_t> &boundOffsets,
                                    const std::vector<uint64_t> &boundRanges,
                                    const DescriptorUpdateInfo &update)
        {
            if (update.buffers.empty())
                return true;

            const size_t count = update.buffers.size();
            if (boundIds.size() != count || boundOffsets.size() != count || boundRanges.size() != count)
                return false;

            for (size_t i = 0; i < count; ++i)
            {
                const uint64_t offset = i < update.offsets.size() ? update.offsets[i] : 0;
                const uint64_t range = i < update.ranges.size() ? update.ranges[i] : 0;
                if (boundIds[i] != ResourceId(update.buffers[i]) ||
                    boundOffsets[i] != offset ||
                    boundRanges[i] != range)
                {
                    return false;
                }
            }

            return true;
        }

        bool MatchesBindingSignature(bool valid,
                                     const std::vector<uint64_t> &bufferIds,
                                     const std::vector<uint64_t> &offsets,
                                     const std::vector<uint64_t> &ranges,
                                     const std::vector<uint64_t> &viewIds,
                                     const std::vector<uint64_t> &samplerIds,
                                     const DescriptorUpdateInfo &update)
        {
            if (!valid)
                return false;

            if (!MatchesBufferSignature(bufferIds, offsets, ranges, update))
                return false;

            if (!MatchesResourceIds(viewIds, update.views))
                return false;

            return MatchesResourceIds(samplerIds, update.samplers);
        }

        void UpdateBindingSignature(bool &valid,
                                    std::vector<uint64_t> &bufferIds,
                                    std::vector<uint64_t> &offsets,
                                    std::vector<uint64_t> &ranges,
                                    std::vector<uint64_t> &viewIds,
                                    std::vector<uint64_t> &samplerIds,
                                    const DescriptorUpdateInfo &update)
        {
            if (!update.accelerationStructures.empty())
            {
                valid = false;
                bufferIds.clear();
                offsets.clear();
                ranges.clear();
                viewIds.clear();
                samplerIds.clear();
                return;
            }

            valid = true;

            if (!update.views.empty())
            {
                const size_t count = update.views.size();
                viewIds.resize(count);
                for (size_t i = 0; i < count; ++i)
                    viewIds[i] = ResourceId(update.views[i]);
            }

            if (!update.samplers.empty())
            {
                const size_t count = update.samplers.size();
                samplerIds.resize(count);
                for (size_t i = 0; i < count; ++i)
                    samplerIds[i] = ResourceId(update.samplers[i]);
            }

            if (!update.buffers.empty())
            {
                const size_t count = update.buffers.size();
                bufferIds.resize(count);
                offsets.resize(count);
                ranges.resize(count);
                for (size_t i = 0; i < count; ++i)
                {
                    bufferIds[i] = ResourceId(update.buffers[i]);
                    offsets[i] = i < update.offsets.size() ? update.offsets[i] : 0;
                    ranges[i] = i < update.ranges.size() ? update.ranges[i] : 0;
                }
            }
        }

        template <class T>
        void MergeDescriptorValues(std::vector<T> &bound, const std::vector<T> &update, size_t count)
        {
            if (bound.size() < count)
                bound.resize(count);

            const size_t copied = std::min(update.size(), count);
            std::copy_n(update.begin(), copied, bound.begin());
            std::fill(bound.begin() + copied, bound.begin() + count, T{});
        }

        void NormalizeBufferValues(std::vector<uint64_t> &dst,
                                   const std::vector<uint64_t> &src,
                                   size_t targetCount)
        {
            dst.reserve(targetCount);

            const size_t copied = std::min(src.size(), targetCount);
            dst.assign(src.begin(), src.begin() + copied);
            dst.resize(targetCount, 0);
        }

        size_t LimitEntryCount(size_t valueCount,
                               uint32_t maxCount,
                               const char *kind,
                               const std::string &descriptorName,
                               uint32_t binding)
        {
            if (valueCount <= maxCount)
                return valueCount;

            PE_WARN("[Descriptor] Truncating %s for '%s' binding %u from %zu to %u entries",
                    kind,
                    descriptorName.c_str(),
                    binding,
                    valueCount,
                    maxCount);

            return maxCount;
        }

        template <class T>
        void AssignLimitedValues(std::vector<T> &dst,
                                 std::span<const T> values,
                                 uint32_t maxCount,
                                 const char *kind,
                                 const std::string &descriptorName,
                                 uint32_t binding)
        {
            const size_t count = LimitEntryCount(values.size(), maxCount, kind, descriptorName, binding);
            dst.assign(values.begin(), values.begin() + count);
        }

        struct CombinedUpdateBackup
        {
            size_t index = 0;
            std::vector<ImageView *> views{};
            std::vector<Sampler *> samplers{};
            std::vector<Sampler *> pendingSamplers{};
        };

        void RestoreCombinedBackups(std::vector<CombinedUpdateBackup> &backups,
                                    std::vector<DescriptorUpdateInfo> &updateInfos,
                                    std::vector<std::vector<Sampler *>> &pendingSamplers)
        {
            for (CombinedUpdateBackup &backup : backups)
            {
                updateInfos[backup.index].views = std::move(backup.views);
                updateInfos[backup.index].samplers = std::move(backup.samplers);
                pendingSamplers[backup.index] = std::move(backup.pendingSamplers);
            }
        }

        void ApplyImageViewsUpdate(DescriptorUpdateInfo &info,
                                   const DescriptorBindingInfo &bindingInfo,
                                   uint32_t capacity,
                                   const std::string &descriptorName,
                                   uint32_t binding,
                                   std::span<ImageView *const> views,
                                   std::span<Sampler *const> samplers)
        {
            const bool isCombined = bindingInfo.type == PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            const bool preserveSamplers =
                isCombined && !views.empty() && info.views.empty() && !info.samplers.empty();

            ResetUpdateInfo(info, binding, false, preserveSamplers);
            AssignLimitedValues(info.views, views, capacity, "image views", descriptorName, binding);

            if (!preserveSamplers)
            {
                AssignLimitedValues(info.samplers, samplers, capacity, "samplers", descriptorName, binding);
                return;
            }

            const size_t count = LimitEntryCount(samplers.size(), capacity, "samplers", descriptorName, binding);
            if (info.samplers.size() < count)
                info.samplers.resize(count, nullptr);

            for (size_t i = 0; i < count; ++i)
            {
                if (samplers[i])
                    info.samplers[i] = samplers[i];
            }
        }

        void ApplySamplersUpdate(DescriptorUpdateInfo &info,
                                 const DescriptorBindingInfo &bindingInfo,
                                 uint32_t capacity,
                                 const std::string &descriptorName,
                                 uint32_t binding,
                                 std::span<Sampler *const> samplers)
        {
            const bool keepViews = bindingInfo.type == PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;

            ResetUpdateInfo(info, binding, keepViews, false);
            AssignLimitedValues(info.samplers, samplers, capacity, "samplers", descriptorName, binding);
        }
    } // namespace

    DescriptorPool *DescriptorPool::Create(const DescriptorPoolDesc &desc, const std::string &name)
    {
        DescriptorPool *pool = new DescriptorPool(desc, name);
#if defined(PE_TRACK_RESOURCES)
        PeTracker::Track(typeid(DescriptorPool), reinterpret_cast<void *>(pool));
#if !defined(PE_TRACK_RESOURCES_NOSPAM)
        PE_INFO("Object DescriptorPool created (Handle: %p)", reinterpret_cast<void *>(pool));
#endif
#endif
        return pool;
    }

    DescriptorPool *DescriptorPool::Create(const std::vector<DescriptorPoolSize> &sizes,
                                           const std::string &name,
                                           uint32_t maxSets,
                                           bool updateAfterBind)
    {
        DescriptorPoolDesc desc{};
        desc.sizes = sizes;
        desc.maxSets = maxSets;
        desc.updateAfterBind = updateAfterBind;
        return Create(desc, name);
    }

    void DescriptorPool::Destroy(DescriptorPool *&pool)
    {
        if (pool)
        {
#if defined(PE_TRACK_RESOURCES) && !defined(PE_TRACK_RESOURCES_NOSPAM)
            PE_INFO("Object DescriptorPool destroyed (Handle: %p)", reinterpret_cast<void *>(pool));
#endif
            delete pool;
#if defined(PE_TRACK_RESOURCES)
            PeTracker::Untrack(typeid(DescriptorPool), reinterpret_cast<void *>(pool));
#endif
            pool = nullptr;
        }
    }

    std::vector<DescriptorPool *> DescriptorPool::GetHandles()
    {
#if defined(PE_TRACK_RESOURCES)
        auto ptrs = PeTracker::GetHandles(typeid(DescriptorPool));
        std::vector<DescriptorPool *> out;
        out.reserve(ptrs.size());
        for (void *p : ptrs)
            out.push_back(static_cast<DescriptorPool *>(p));
        return out;
#else
        return {};
#endif
    }

    DescriptorPool::DescriptorPool(const DescriptorPoolDesc &desc, const std::string &name)
        : m_desc{desc}, m_name{name}
    {
        m_impl = CreateDescriptorPoolImpl(this, desc);
    }

    DescriptorPool::~DescriptorPool()
    {
        delete m_impl;
    }

    DescriptorLayout *DescriptorLayout::Create(const std::vector<DescriptorBindingInfo> &bindingInfos,
                                               PeShaderStageFlags stage,
                                               const std::string &name,
                                               bool pushDescriptor)
    {
        DescriptorLayout *layout = new DescriptorLayout(bindingInfos, stage, name, pushDescriptor);
#if defined(PE_TRACK_RESOURCES)
        PeTracker::Track(typeid(DescriptorLayout), reinterpret_cast<void *>(layout));
#if !defined(PE_TRACK_RESOURCES_NOSPAM)
        PE_INFO("Object DescriptorLayout created (Handle: %p)", reinterpret_cast<void *>(layout));
#endif
#endif
        return layout;
    }

    void DescriptorLayout::Destroy(DescriptorLayout *&layout)
    {
        if (layout)
        {
#if defined(PE_TRACK_RESOURCES) && !defined(PE_TRACK_RESOURCES_NOSPAM)
            PE_INFO("Object DescriptorLayout destroyed (Handle: %p)", reinterpret_cast<void *>(layout));
#endif
            delete layout;
#if defined(PE_TRACK_RESOURCES)
            PeTracker::Untrack(typeid(DescriptorLayout), reinterpret_cast<void *>(layout));
#endif
            layout = nullptr;
        }
    }

    std::vector<DescriptorLayout *> DescriptorLayout::GetHandles()
    {
#if defined(PE_TRACK_RESOURCES)
        auto ptrs = PeTracker::GetHandles(typeid(DescriptorLayout));
        std::vector<DescriptorLayout *> out;
        out.reserve(ptrs.size());
        for (void *p : ptrs)
            out.push_back(static_cast<DescriptorLayout *>(p));
        return out;
#else
        return {};
#endif
    }

    DescriptorLayout::DescriptorLayout(const std::vector<DescriptorBindingInfo> &bindingInfos,
                                       PeShaderStageFlags stage,
                                       const std::string &name,
                                       bool pushDescriptor)
        : m_bindingInfos{bindingInfos},
          m_stage{stage},
          m_name{name},
          m_variableCount{1},
          m_pushDescriptor{pushDescriptor},
          m_allowUpdateAfterBind{true}
    {
        for (int i = 0; i < m_bindingInfos.size(); i++)
        {
            if (!IsUpdateAfterBindCompatible(m_bindingInfos[i].type))
            {
                m_allowUpdateAfterBind = false;
                break;
            }
        }

        for (int i = 0; i < m_bindingInfos.size(); i++)
        {
            if (m_bindingInfos[i].bindless)
            {
                // Note: As for now, it can be only one unbound array in a descriptor set and it must be the last binding
                // Vulkan limitation?
                PE_ERROR_IF(i != m_bindingInfos.size() - 1, "DescriptorLayout: An unbound array must be the last binding");
                m_variableCount = m_bindingInfos[i].count;
            }
        }

        m_impl = CreateDescriptorLayoutImpl(this);
    }

    DescriptorLayout::~DescriptorLayout()
    {
        delete m_impl;
    }

    DescriptorLayoutBuilder &DescriptorLayoutBuilder::AddBinding(uint32_t binding,
                                                                 PeBindingType type,
                                                                 uint32_t count,
                                                                 PeImageLayout imageLayout,
                                                                 bool bindless,
                                                                 const std::string &name)
    {
        DescriptorBindingInfo info{};
        info.binding = binding;
        info.dxRegister = binding;
        info.dxSpace = 0;
        info.count = count;
        info.type = type;
        info.imageLayout = imageLayout;
        info.bindless = bindless;
        info.name = name;
        m_bindingInfos.push_back(info);
        return *this;
    }

    DescriptorLayoutBuilder &DescriptorLayoutBuilder::SetStage(PeShaderStageFlags stage)
    {
        m_stage = stage;
        return *this;
    }

    DescriptorLayoutBuilder &DescriptorLayoutBuilder::SetPushDescriptor(bool pushDescriptor)
    {
        m_pushDescriptor = pushDescriptor;
        return *this;
    }

    DescriptorLayoutBuilder &DescriptorLayoutBuilder::SetName(const std::string &name)
    {
        m_name = name;
        return *this;
    }

    DescriptorLayout *DescriptorLayoutBuilder::Build() const
    {
        return DescriptorLayout::Create(m_bindingInfos, m_stage, m_name, m_pushDescriptor);
    }

    Descriptor *Descriptor::Create(const std::vector<DescriptorBindingInfo> &bindingInfos,
                                   PeShaderStageFlags stage,
                                   bool pushDescriptor,
                                   const std::string &name)
    {
        Descriptor *descriptor = new Descriptor(bindingInfos, stage, pushDescriptor, name);
#if defined(PE_TRACK_RESOURCES)
        PeTracker::Track(typeid(Descriptor), reinterpret_cast<void *>(descriptor));
#if !defined(PE_TRACK_RESOURCES_NOSPAM)
        PE_INFO("Object Descriptor created (Handle: %p)", reinterpret_cast<void *>(descriptor));
#endif
#endif
        return descriptor;
    }

    void Descriptor::Destroy(Descriptor *&descriptor)
    {
        if (descriptor && descriptor->m_shared)
        {
            descriptor = nullptr;
            return;
        }

        if (descriptor)
        {
#if defined(PE_TRACK_RESOURCES) && !defined(PE_TRACK_RESOURCES_NOSPAM)
            PE_INFO("Object Descriptor destroyed (Handle: %p)", reinterpret_cast<void *>(descriptor));
#endif
            delete descriptor;
#if defined(PE_TRACK_RESOURCES)
            PeTracker::Untrack(typeid(Descriptor), reinterpret_cast<void *>(descriptor));
#endif
            descriptor = nullptr;
        }
    }

    std::vector<Descriptor *> Descriptor::GetHandles()
    {
#if defined(PE_TRACK_RESOURCES)
        auto ptrs = PeTracker::GetHandles(typeid(Descriptor));
        std::vector<Descriptor *> out;
        out.reserve(ptrs.size());
        for (void *p : ptrs)
            out.push_back(static_cast<Descriptor *>(p));
        return out;
#else
        return {};
#endif
    }

    namespace
    {
        // Bindless arrays start small and grow together when a scene needs more textures.
        struct BindlessRegistry
        {
            std::mutex mutex;
            std::unordered_set<Descriptor *> descriptors;
            uint32_t capacity = 256;
        };

        // Never destroyed, so descriptors released during static destruction still find it.
        BindlessRegistry &Bindless()
        {
            static auto *registry = new BindlessRegistry();
            return *registry;
        }

        // Only the scene texture array (any set that ends with pe_textures) grows; other bindless arrays keep their size.
        bool HasSceneTextureArray(const std::vector<DescriptorBindingInfo> &bindingInfos)
        {
            return !bindingInfos.empty() &&
                   bindingInfos.back().bindless &&
                   bindingInfos.back().name == PE_TEXTURE_TABLE_NAME;
        }
    } // namespace

    uint32_t Descriptor::GetBindlessCapacity()
    {
        BindlessRegistry &registry = Bindless();
        std::lock_guard<std::mutex> lock(registry.mutex);
        return registry.capacity;
    }

    size_t Descriptor::GetBindlessArrayCount()
    {
        BindlessRegistry &registry = Bindless();
        std::lock_guard<std::mutex> lock(registry.mutex);
        return registry.descriptors.size();
    }

    bool Descriptor::ResizeBindless(uint32_t capacity)
    {
        BindlessRegistry &registry = Bindless();
        std::lock_guard<std::mutex> lock(registry.mutex);
        // Grow only: bound resources were truncated to the current capacity, so a smaller one has nothing to drop.
        if (capacity <= registry.capacity)
            return true;

        // No rollback: arrays that grew before a failure keep their size, and every array still holds the old capacity.
        for (Descriptor *descriptor : registry.descriptors)
        {
            const uint32_t target = std::min(capacity, descriptor->m_bindingInfos.back().count);
            if (!descriptor->SetVariableCount(target))
                return false;
        }

        registry.capacity = capacity;
        return true;
    }

    bool Descriptor::IsTextureTable() const
    {
        return m_bindingInfos.size() == 1 &&
               m_bindingInfos[0].bindless &&
               m_bindingInfos[0].type == PE_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
               m_bindingInfos[0].name == PE_TEXTURE_TABLE_NAME;
    }

    uint32_t Descriptor::GetBindingCapacity(size_t bindingIndex) const
    {
        const DescriptorBindingInfo &info = m_bindingInfos[bindingIndex];
        return info.bindless ? m_variableCount : info.count;
    }

    DescriptorPool *Descriptor::CreatePool() const
    {
        // Get the count per descriptor type
        std::unordered_map<PeBindingType, uint32_t> typeCounts{};
        for (size_t i = 0; i < m_bindingInfos.size(); i++)
            typeCounts[m_bindingInfos[i].type] += GetBindingCapacity(i);

        std::vector<DescriptorPoolSize> poolSizes;
        poolSizes.reserve(typeCounts.size());
        for (auto const &[type, count] : typeCounts)
            poolSizes.push_back({type, count});

        bool allowUpdateAfterBindPool = true;
        for (const auto &binding : m_bindingInfos)
        {
            if (!IsUpdateAfterBindCompatible(binding.type))
            {
                allowUpdateAfterBindPool = false;
                break;
            }
        }

        return DescriptorPool::Create(poolSizes, m_name + "_pool", 1, allowUpdateAfterBindPool);
    }

    bool Descriptor::SetVariableCount(uint32_t count)
    {
        if (count == m_variableCount)
            return true;

        const uint32_t previousCount = m_variableCount;
        DescriptorPool *previousPool = m_pool;
        Impl *previousImpl = m_impl;
        // The new descriptor starts empty: its records may name resources freed since they were written (a scene
        // switch, a disabled pass), and the native set path replays records as it allocates. Every owner rewrites
        // after a resize, which only Scene::UpdateImageViews requests before it bumps the geometry version.
        std::vector<DescriptorUpdateInfo> previousResources = m_boundResources;
        for (size_t i = 0; i < m_boundResources.size(); ++i)
            m_boundResources[i] = DescriptorUpdateInfo{.binding = m_bindingInfos[i].binding};

        std::vector<BoundSignature> previousSignatures = m_boundSignatures;
        for (BoundSignature &sig : m_boundSignatures)
            sig = {};

        std::vector<std::vector<Sampler *>> previousPendingSamplers = m_pendingSamplers;
        for (std::vector<Sampler *> &pending : m_pendingSamplers)
            pending.clear();

        m_variableCount = count;
        try
        {
            m_pool = CreatePool();
            m_impl = CreateDescriptorImpl(this);
        }
        catch (const std::exception &error)
        {
            PE_WARN("[Descriptor] '%s' cannot hold %u bindless entries: %s", m_name.c_str(), count, error.what());
            if (m_pool != previousPool)
                DescriptorPool::Destroy(m_pool);

            m_pool = previousPool;
            m_impl = previousImpl;
            m_variableCount = previousCount;
            m_boundResources = std::move(previousResources);
            m_boundSignatures = std::move(previousSignatures);
            m_pendingSamplers = std::move(previousPendingSamplers);
            return false;
        }

        // In-flight frames may still read the previous descriptors.
        auto retire = [previousImpl, previousPool]() mutable
        {
            delete previousImpl;
            DescriptorPool::Destroy(previousPool);
        };
        RHII.AddToDeletionQueue(std::move(retire));
        return true;
    }

    bool Descriptor::HasBinding(uint32_t binding) const
    {
        for (const DescriptorBindingInfo &bindingInfo : m_bindingInfos)
        {
            if (bindingInfo.binding == binding)
                return true;
        }
        return false;
    }

    Descriptor::Descriptor(const std::vector<DescriptorBindingInfo> &bindingInfos,
                           PeShaderStageFlags stage,
                           bool pushDescriptor,
                           const std::string &name)
        : m_pushDescriptor{pushDescriptor},
          m_bindingInfos{bindingInfos},
          m_updateInfos(bindingInfos.size()),
          m_boundResources(bindingInfos.size()),
          m_boundSignatures(bindingInfos.size()),
          m_pendingSamplers(bindingInfos.size()),
          m_stage{stage},
          m_name{name},
          m_dynamicOffsets{}
    {
        std::sort(m_bindingInfos.begin(), m_bindingInfos.end(), [](const DescriptorBindingInfo &a, const DescriptorBindingInfo &b)
                  { return a.binding < b.binding; });
        for (DescriptorBindingInfo &bindingInfo : m_bindingInfos)
        {
            if (bindingInfo.dxRegister == static_cast<uint32_t>(-1))
                bindingInfo.dxRegister = bindingInfo.binding;
        }

        m_layout = DescriptorLayout::GetOrCreate(m_bindingInfos, m_stage, m_pushDescriptor);
        if (!HasSceneTextureArray(m_bindingInfos))
        {
            if (!m_bindingInfos.empty() && m_bindingInfos.back().bindless)
                m_variableCount = m_bindingInfos.back().count;

            CreateBackend();
            return;
        }

        // Registered under the same lock that reads the capacity, so a concurrent resize cannot miss it.
        BindlessRegistry &registry = Bindless();
        std::lock_guard<std::mutex> lock(registry.mutex);
        m_variableCount = std::min(m_bindingInfos.back().count, registry.capacity);
        CreateBackend();
        registry.descriptors.insert(this);
    }

    void Descriptor::CreateBackend()
    {
        try
        {
            m_pool = CreatePool();
            m_impl = CreateDescriptorImpl(this);
        }
        catch (const std::exception &error)
        {
            // Backends throw without logging so a failed resize can fall back quietly; a new descriptor cannot.
            DescriptorPool::Destroy(m_pool);
            PE_ERROR("[Descriptor] '%s': %s", m_name.c_str(), error.what());
        }
    }

    Descriptor::~Descriptor()
    {
        if (HasSceneTextureArray(m_bindingInfos))
        {
            BindlessRegistry &registry = Bindless();
            std::lock_guard<std::mutex> lock(registry.mutex);
            registry.descriptors.erase(this);
        }

        delete m_impl;
        DescriptorPool::Destroy(m_pool);
    }

    void Descriptor::SetImageViews(uint32_t binding,
                                   const std::vector<ImageView *> &views,
                                   const std::vector<Sampler *> &samplers)
    {
        const int32_t bindingIndex = ResolveBindingIndex(binding, m_bindingInfos, IsImageBindingType, "an image");
        if (bindingIndex == -1)
            return;

        ApplyImageViewsUpdate(m_updateInfos[bindingIndex],
                              m_bindingInfos[bindingIndex],
                              GetBindingCapacity(bindingIndex),
                              m_name,
                              binding,
                              views,
                              samplers);
    }

    void Descriptor::SetImageView(uint32_t binding, ImageView *view, Sampler *sampler)
    {
        const int32_t bindingIndex = ResolveBindingIndex(binding, m_bindingInfos, IsImageBindingType, "an image");
        if (bindingIndex == -1)
            return;

        ImageView *const views[] = {view};
        Sampler *const samplers[] = {sampler};
        ApplyImageViewsUpdate(m_updateInfos[bindingIndex],
                              m_bindingInfos[bindingIndex],
                              GetBindingCapacity(bindingIndex),
                              m_name,
                              binding,
                              views,
                              samplers);
    }

    void Descriptor::SetBuffers(uint32_t binding,
                                const std::vector<Buffer *> &buffers,
                                const std::vector<uint64_t> &offsets,
                                const std::vector<uint64_t> &ranges)
    {
        const int32_t bindingIndex = ResolveBindingIndex(binding, m_bindingInfos, IsBufferBindingType, "a buffer");
        if (bindingIndex == -1)
            return;

        const uint32_t capacity = GetBindingCapacity(bindingIndex);
        if (buffers.size() > capacity)
        {
            PE_WARN("[Descriptor] Buffer count %zu exceeds capacity %u for '%s' binding %u",
                    buffers.size(),
                    capacity,
                    m_name.c_str(),
                    binding);
            return;
        }

        DescriptorUpdateInfo &info = m_updateInfos[bindingIndex];
        ClearUpdateInfo(info);
        info.binding = binding;
        info.buffers.assign(buffers.begin(), buffers.end());
        NormalizeBufferValues(info.offsets, offsets, info.buffers.size());
        NormalizeBufferValues(info.ranges, ranges, info.buffers.size());
    }

    void Descriptor::SetBuffer(uint32_t binding, Buffer *buffer, uint64_t offset, uint64_t range)
    {
        const int32_t bindingIndex = ResolveBindingIndex(binding, m_bindingInfos, IsBufferBindingType, "a buffer");
        if (bindingIndex == -1)
            return;

        DescriptorUpdateInfo &info = m_updateInfos[bindingIndex];
        ClearUpdateInfo(info);
        info.binding = binding;
        info.buffers.assign(1, buffer);
        info.offsets.assign(1, offset);
        info.ranges.assign(1, range);
    }

    void Descriptor::SetSamplers(uint32_t binding, const std::vector<Sampler *> &samplers)
    {
        const int32_t bindingIndex = ResolveBindingIndex(binding, m_bindingInfos, IsSamplerBindingType, "a sampler");
        if (bindingIndex == -1)
            return;

        ApplySamplersUpdate(m_updateInfos[bindingIndex],
                            m_bindingInfos[bindingIndex],
                            GetBindingCapacity(bindingIndex),
                            m_name,
                            binding,
                            samplers);
    }

    void Descriptor::SetSampler(uint32_t binding, Sampler *sampler)
    {
        const int32_t bindingIndex = ResolveBindingIndex(binding, m_bindingInfos, IsSamplerBindingType, "a sampler");
        if (bindingIndex == -1)
            return;

        Sampler *const samplers[] = {sampler};
        ApplySamplersUpdate(m_updateInfos[bindingIndex],
                            m_bindingInfos[bindingIndex],
                            GetBindingCapacity(bindingIndex),
                            m_name,
                            binding,
                            samplers);
    }

    void Descriptor::SetAccelerationStructure(uint32_t binding, AccelerationStructure *tlas)
    {
        const int32_t bindingIndex =
            ResolveBindingIndex(binding, m_bindingInfos, IsAccelerationStructureBindingType, "an acceleration structure");
        if (bindingIndex == -1)
            return;

        DescriptorUpdateInfo &info = m_updateInfos[bindingIndex];
        ClearUpdateInfo(info);
        info.binding = binding;
        info.accelerationStructures.assign(1, tlas);
    }

    bool Descriptor::MatchesBoundSignature(const BoundSignature &sig, const DescriptorUpdateInfo &update)
    {
        return MatchesBindingSignature(sig.valid,
                                       sig.bufferIds,
                                       sig.offsets,
                                       sig.ranges,
                                       sig.viewIds,
                                       sig.samplerIds,
                                       update);
    }

    void Descriptor::UpdateBoundSignature(BoundSignature &sig, const DescriptorUpdateInfo &update)
    {
        UpdateBindingSignature(sig.valid,
                               sig.bufferIds,
                               sig.offsets,
                               sig.ranges,
                               sig.viewIds,
                               sig.samplerIds,
                               update);
    }

    void Descriptor::Update()
    {
        PE_PROFILE_COUNTER("Descriptor Update Calls", 1);
        PE_PROFILE_COUNTER("Descriptor Update Bindings", m_updateInfos.size());
        PE_PROFILE_SCOPE("Descriptor Update");

        bool anyChanged = false;
        uint64_t samplerOnlyMask = 0;
        std::vector<size_t> extraSamplerOnly{};
        std::vector<CombinedUpdateBackup> combinedBackups{};

        for (size_t i = 0; i < m_updateInfos.size(); ++i)
        {
            DescriptorUpdateInfo &update = m_updateInfos[i];
            const DescriptorBindingInfo &bindingInfo = m_bindingInfos[i];
            const bool isBindlessUpdate = bindingInfo.bindless && update.binding == bindingInfo.binding;

            if (!HasDescriptorUpdate(update) && !isBindlessUpdate)
            {
                ClearUpdateInfo(update);
                continue;
            }

            bool pushedBackup = false;
            if (bindingInfo.type == PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
            {
                const bool wasSamplerOnly = update.views.empty() && !update.samplers.empty();
                const bool needsBackup =
                    wasSamplerOnly || !m_pendingSamplers[i].empty() || update.samplers.size() > update.views.size();

                if (needsBackup)
                {
                    combinedBackups.push_back({i, update.views, update.samplers, m_pendingSamplers[i]});
                    pushedBackup = true;
                }

                if (!PrepareCombinedImageSamplerUpdate(update, m_boundResources[i], m_pendingSamplers[i]))
                {
                    if (pushedBackup)
                        combinedBackups.pop_back();

                    ClearUpdateInfo(update);
                    continue;
                }

                if (wasSamplerOnly)
                {
                    if (i < 64)
                        samplerOnlyMask |= (uint64_t{1} << i);
                    else
                        extraSamplerOnly.push_back(i);
                }
            }

            if (isBindlessUpdate || !update.accelerationStructures.empty())
            {
                anyChanged = true;
                continue;
            }

            const BoundSignature &sig = m_boundSignatures[i];
            if (MatchesBindingSignature(sig.valid,
                                        sig.bufferIds,
                                        sig.offsets,
                                        sig.ranges,
                                        sig.viewIds,
                                        sig.samplerIds,
                                        update))
            {
                if (pushedBackup)
                    combinedBackups.pop_back();

                ClearUpdateInfo(update);
                continue;
            }

            anyChanged = true;
        }

        if (!anyChanged)
            return;

        {
            PE_PROFILE_SCOPE("Descriptor Backend Update");
            try
            {
                m_impl->Update(m_bindingInfos, m_updateInfos);
            }
            catch (...)
            {
                RestoreCombinedBackups(combinedBackups, m_updateInfos, m_pendingSamplers);

                for (size_t i = 0; i < m_updateInfos.size(); ++i)
                {
                    const DescriptorUpdateInfo &update = m_updateInfos[i];
                    const DescriptorBindingInfo &bindingInfo = m_bindingInfos[i];
                    const bool isBindlessUpdate =
                        bindingInfo.bindless && update.binding == bindingInfo.binding;

                    if (HasDescriptorUpdate(update) || isBindlessUpdate)
                        m_boundSignatures[i] = {};
                }

                throw;
            }
        }

        {
            PE_PROFILE_SCOPE("Descriptor Store Bound Resources");
            for (size_t i = 0; i < m_updateInfos.size(); i++)
            {
                const auto &update = m_updateInfos[i];
                auto &bound = m_boundResources[i];
                BoundSignature &sig = m_boundSignatures[i];

                if (m_bindingInfos[i].bindless && update.binding == m_bindingInfos[i].binding)
                {
                    const bool isSamplerOnly =
                        i < 64 ? ((samplerOnlyMask & (uint64_t{1} << i)) != 0)
                               : (std::find(extraSamplerOnly.begin(), extraSamplerOnly.end(), i) !=
                                  extraSamplerOnly.end());

                    if (isSamplerOnly)
                    {
                        bound.binding = update.binding;
                        MergeDescriptorValues(bound.views, update.views, update.views.size());
                        MergeDescriptorValues(bound.samplers, update.samplers, update.samplers.size());
                        sig = {};
                    }
                    else
                    {
                        // A bindless array is always written whole, even empty, so entries past the new list must not linger.
                        bound = update;
                        sig = {};
                        if (update.views.empty())
                            m_pendingSamplers[i].clear();
                    }

                    continue;
                }

                if (!HasDescriptorUpdate(update))
                    continue;

                bound.binding = update.binding;

                MergeDescriptorValues(bound.views, update.views, update.views.size());
                MergeDescriptorValues(bound.samplers, update.samplers, update.samplers.size());
                MergeDescriptorValues(bound.buffers, update.buffers, update.buffers.size());
                MergeDescriptorValues(bound.offsets, update.offsets, update.buffers.size());
                MergeDescriptorValues(bound.ranges, update.ranges, update.buffers.size());
                MergeDescriptorValues(bound.accelerationStructures,
                                      update.accelerationStructures,
                                      update.accelerationStructures.size());

                UpdateBindingSignature(sig.valid,
                                       sig.bufferIds,
                                       sig.offsets,
                                       sig.ranges,
                                       sig.viewIds,
                                       sig.samplerIds,
                                       update);
            }
        }

        for (DescriptorUpdateInfo &update : m_updateInfos)
            ClearUpdateInfo(update);
    }
} // namespace pe
