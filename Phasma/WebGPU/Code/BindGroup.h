#pragma once

#include <webgpu/webgpu.h>
#include "API/Descriptor.h"
#include "UsageTracker.h"

namespace pe
{
    class CommandBuffer;
}

struct WGPUDeviceImpl;
struct WGPUTextureViewImpl;
struct WGPUSamplerImpl;
struct WGPUExternalTextureImpl;

struct WGPUBindGroupLayoutEntryResolved
{
    uint32_t binding = 0;
    WGPUShaderStage visibility = WGPUShaderStage_None;

    WGPUBufferBindingLayout buffer{};
    WGPUSamplerBindingLayout sampler{};
    WGPUTextureBindingLayout texture{};
    WGPUStorageTextureBindingLayout storageTexture{};
    bool hasExternalTexture = false;
};

struct WGPUBindGroupLayoutImpl
{
    std::atomic<uint32_t> refCount{1};
    std::string label;
    WGPUDeviceImpl *device = nullptr;

    pe::DescriptorLayout *layout = nullptr;
    std::vector<pe::DescriptorBindingInfo> bindingInfos;
    PeShaderStageFlags stage = {};
    PeBackendHandle descriptorBufferLayout = 0;
    uint64_t descriptorBufferLayoutSize = 0;
    std::vector<uint64_t> descriptorBufferBindingOffsets;

    std::vector<WGPUBindGroupLayoutEntryResolved> entries;
    uint32_t dynamicOffsetCount = 0;
    bool invalid = false;
    void *exclusivePipeline = nullptr;
};

struct WGPUBindGroupTextureUse
{
    WGPUTextureViewImpl *view = nullptr;
    pwgpu::SubresourceUsageKind kind = pwgpu::SubresourceUsageKind::None;
};

struct WGPUBindGroupBufferUse
{
    WGPUBufferImpl *buffer = nullptr;
    pwgpu::BufferUsageKind kind = pwgpu::BufferUsageKind::None;
};

struct WGPUBindGroupImpl
{
    std::atomic<uint32_t> refCount{1};
    std::string label;
    WGPUDeviceImpl *device = nullptr;

    pe::Descriptor *descriptor = nullptr;
    WGPUBindGroupLayoutImpl *layout = nullptr;
    uint64_t descriptorBufferOffset = 0;
    uint64_t descriptorBufferSize = 0;
    bool descriptorBufferValid = false;
    std::atomic<uint64_t> lastUsageSerial{0};
    bool invalid = false;
    bool invalidFromDestroyedResource = false; // §3.3 — defer to queue.submit

    // textureUses / bufferUses / retainedSamplers / retainedExternalTextures each hold
    // a reference on the bound object, released in wgpuBindGroupRelease.
    std::vector<WGPUBindGroupTextureUse> textureUses;
    std::vector<WGPUBindGroupBufferUse> bufferUses;
    std::vector<WGPUSamplerImpl *> retainedSamplers;
    std::vector<WGPUExternalTextureImpl *> retainedExternalTextures;

    struct DynamicBinding
    {
        uint32_t binding = 0;
        WGPUBufferImpl *buffer = nullptr;
        uint64_t baseOffset = 0;
        uint64_t bindingSize = 0;
    };
    std::vector<DynamicBinding> dynamicBindings;
    std::unordered_map<uint32_t, uint64_t> boundBufferSizes;

    // Immutable binding record used on DX12 so shader-visible descriptors can be
    // materialized lazily on bind and evicted once idle (PhasmaCore's DX12 heap
    // reserves up to 1,028 slots per UAV descriptor table).
    struct Dx12DescriptorEntry
    {
        enum class Kind : uint8_t
        {
            Buffer,
            Sampler,
            SampledTextureView,
            StorageTextureView,
        };

        Kind kind = Kind::Buffer;
        uint32_t binding = 0;
        WGPUBufferImpl *buffer = nullptr;
        uint64_t offset = 0;
        uint64_t size = 0;
        WGPUSamplerImpl *sampler = nullptr;
        WGPUTextureViewImpl *textureView = nullptr;
    };
    std::vector<Dx12DescriptorEntry> dx12Entries;
    std::atomic<uint32_t> activeRecordedCount{0};
};

bool BglGroupEquivalent(const WGPUBindGroupLayoutImpl *a, const WGPUBindGroupLayoutImpl *b);

// True while a texture the group binds still has uninitialized subresources.
bool BindGroupHasUninitializedTextures(const WGPUBindGroupImpl *bg);

// Clears those subresources to zero into cmd, which must be outside a rendering scope.
void LazyInitBindGroupTextures(pe::CommandBuffer *cmd, const WGPUBindGroupImpl *bg);

bool BindGroupHasDx12SliceShadows(const WGPUBindGroupImpl *bg);
void SyncBindGroupDx12SliceShadows(pe::CommandBuffer *cmd, const WGPUBindGroupImpl *bg);

bool HasBindGroupDescriptor(const WGPUBindGroupImpl *bg);
pe::Descriptor *EnsureWebGPUBindGroupDescriptor(WGPUBindGroupImpl *bg,
                                                bool *outAllocationFailed = nullptr);
void EvictIdleDx12BindGroupDescriptors(WGPUDeviceImpl *device, const WGPUBindGroupImpl *keep = nullptr);
void RetainRecordedBindGroup(WGPUBindGroupImpl *bg);
void ReleaseRecordedBindGroup(WGPUBindGroupImpl *bg);
