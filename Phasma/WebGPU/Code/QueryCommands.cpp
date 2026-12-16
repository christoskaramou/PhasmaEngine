#include "QueryCommands.h"

#include "Buffer.h"
#include "Device.h"
#include "QuerySet.h"
#include "Utils.h"

#include "API/Buffer.h"
#include "API/Command.h"
#include "API/QueryPool.h"
#include "API/RHI.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vulkan/VulkanBufferImpl.h"
#include "API/Vulkan/VulkanCommandBufferImpl.h"
#if defined(PE_WIN32)
#include "API/DX12/Dx12CommandBufferImpl.h"
#endif

namespace pwgpu
{
    namespace
    {
        QueryBackendResult QueryInternalError(std::string message)
        {
            QueryBackendResult result;
            result.errorType = WGPUErrorType_Internal;
            result.message = std::move(message);
            return result;
        }

        PeGraphicsApi DeviceApi(WGPUDeviceImpl *device)
        {
            return (device && device->rhi) ? device->rhi->GetApi() : pe::GetRHI().GetApi();
        }

        PeGraphicsApi QuerySetApi(WGPUQuerySetImpl *querySet)
        {
            return querySet ? DeviceApi(querySet->device) : pe::GetRHI().GetApi();
        }

        bool BackendUnsupported(const char *operation, PeGraphicsApi api)
        {
            PE_ERROR("[WebGPU] query %s has no %s backend path yet",
                     operation, PeGraphicsApiName(api));
            return false;
        }

        PeQueryType ToPeQueryType(WGPUQueryType type)
        {
            return type == WGPUQueryType_Timestamp ? PE_QUERY_TYPE_TIMESTAMP : PE_QUERY_TYPE_OCCLUSION;
        }

        bool QueryIndexInRange(uint32_t queryIndex, uint32_t firstQuery, uint32_t queryCount)
        {
            const uint64_t idx = queryIndex;
            const uint64_t rangeBegin = firstQuery;
            const uint64_t rangeEnd = rangeBegin + queryCount;
            return idx >= rangeBegin && idx < rangeEnd;
        }

        // Accumulates Vulkan occlusion-query continuation pools into dst[slot] when a render
        // pass had to split an active occlusion query around mid-pass barriers or validation.
        // Uses 32-bit uint2 carry addition over two storage buffers (no Int64 or BDA required).
        // Built offline from:
        //
        //     [[vk::binding(0, 0)]] RWByteAddressBuffer dst;
        //     [[vk::binding(1, 0)]] ByteAddressBuffer src;
        //
        //     struct Params
        //     {
        //         uint dstByteOffset;
        //         uint count;
        //     };
        //     [[vk::push_constant]] Params params;
        //
        //     [numthreads(1, 1, 1)]
        //     void main()
        //     {
        //         uint2 total = dst.Load2(params.dstByteOffset);
        //         for (uint i = 0u; i < params.count; ++i)
        //         {
        //             const uint2 add = src.Load2(i * 8u);
        //             const uint lo = total.x + add.x;
        //             const uint carry = (lo < total.x) ? 1u : 0u;
        //             total = uint2(lo, total.y + add.y + carry);
        //         }
        //         dst.Store2(params.dstByteOffset, total);
        //     }
        //
        // with dxc -T cs_6_0 -E main -spirv -fspv-target-env=vulkan1.2 -O3 (Vulkan SDK 1.4.350.0).
        // clang-format off
        constexpr uint32_t kQueryAccumulateSpirv[] = {
            0x07230203, 0x00010500, 0x000e0000, 0x0000003e, 0x00000000, 0x00020011, 0x00000001, 0x0003000e,
            0x00000000, 0x00000001, 0x0008000f, 0x00000005, 0x00000001, 0x6e69616d, 0x00000000, 0x00000002,
            0x00000003, 0x00000004, 0x00060010, 0x00000001, 0x00000011, 0x00000001, 0x00000001, 0x00000001,
            0x00030003, 0x00000005, 0x00000258, 0x00090005, 0x00000005, 0x65707974, 0x4257522e, 0x41657479,
            0x65726464, 0x75427373, 0x72656666, 0x00000000, 0x00030005, 0x00000002, 0x00747364, 0x00080005,
            0x00000006, 0x65707974, 0x7479422e, 0x64644165, 0x73736572, 0x66667542, 0x00007265, 0x00030005,
            0x00000003, 0x00637273, 0x00090005, 0x00000007, 0x65707974, 0x7375502e, 0x6e6f4368, 0x6e617473,
            0x61502e74, 0x736d6172, 0x00000000, 0x00070006, 0x00000007, 0x00000000, 0x42747364, 0x4f657479,
            0x65736666, 0x00000074, 0x00050006, 0x00000007, 0x00000001, 0x6e756f63, 0x00000074, 0x00040005,
            0x00000004, 0x61726170, 0x0000736d, 0x00040005, 0x00000001, 0x6e69616d, 0x00000000, 0x00040047,
            0x00000002, 0x00000022, 0x00000000, 0x00040047, 0x00000002, 0x00000021, 0x00000000, 0x00040047,
            0x00000003, 0x00000022, 0x00000000, 0x00040047, 0x00000003, 0x00000021, 0x00000001, 0x00040047,
            0x00000008, 0x00000006, 0x00000004, 0x00050048, 0x00000005, 0x00000000, 0x00000023, 0x00000000,
            0x00030047, 0x00000005, 0x00000002, 0x00050048, 0x00000006, 0x00000000, 0x00000023, 0x00000000,
            0x00040048, 0x00000006, 0x00000000, 0x00000018, 0x00030047, 0x00000006, 0x00000002, 0x00050048,
            0x00000007, 0x00000000, 0x00000023, 0x00000000, 0x00050048, 0x00000007, 0x00000001, 0x00000023,
            0x00000004, 0x00030047, 0x00000007, 0x00000002, 0x00040015, 0x00000009, 0x00000020, 0x00000001,
            0x0004002b, 0x00000009, 0x0000000a, 0x00000000, 0x00040015, 0x0000000b, 0x00000020, 0x00000000,
            0x0004002b, 0x0000000b, 0x0000000c, 0x00000002, 0x0004002b, 0x0000000b, 0x0000000d, 0x00000000,
            0x0004002b, 0x0000000b, 0x0000000e, 0x00000001, 0x0004002b, 0x00000009, 0x0000000f, 0x00000001,
            0x0004002b, 0x0000000b, 0x00000010, 0x00000008, 0x0003001d, 0x00000008, 0x0000000b, 0x0003001e,
            0x00000005, 0x00000008, 0x00040020, 0x00000011, 0x0000000c, 0x00000005, 0x0003001e, 0x00000006,
            0x00000008, 0x00040020, 0x00000012, 0x0000000c, 0x00000006, 0x0004001e, 0x00000007, 0x0000000b,
            0x0000000b, 0x00040020, 0x00000013, 0x00000009, 0x00000007, 0x00020013, 0x00000014, 0x00030021,
            0x00000015, 0x00000014, 0x00040017, 0x00000016, 0x0000000b, 0x00000002, 0x00040020, 0x00000017,
            0x00000009, 0x0000000b, 0x00040020, 0x00000018, 0x0000000c, 0x0000000b, 0x00020014, 0x00000019,
            0x0004003b, 0x00000011, 0x00000002, 0x0000000c, 0x0004003b, 0x00000012, 0x00000003, 0x0000000c,
            0x0004003b, 0x00000013, 0x00000004, 0x00000009, 0x00050036, 0x00000014, 0x00000001, 0x00000000,
            0x00000015, 0x000200f8, 0x0000001a, 0x00050041, 0x00000017, 0x0000001b, 0x00000004, 0x0000000a,
            0x0004003d, 0x0000000b, 0x0000001c, 0x0000001b, 0x000500c2, 0x0000000b, 0x0000001d, 0x0000001c,
            0x0000000c, 0x00060041, 0x00000018, 0x0000001e, 0x00000002, 0x0000000d, 0x0000001d, 0x0004003d,
            0x0000000b, 0x0000001f, 0x0000001e, 0x00050080, 0x0000000b, 0x00000020, 0x0000001d, 0x0000000e,
            0x00060041, 0x00000018, 0x00000021, 0x00000002, 0x0000000d, 0x00000020, 0x0004003d, 0x0000000b,
            0x00000022, 0x00000021, 0x00050050, 0x00000016, 0x00000023, 0x0000001f, 0x00000022, 0x000200f9,
            0x00000024, 0x000200f8, 0x00000024, 0x000700f5, 0x00000016, 0x00000025, 0x00000023, 0x0000001a,
            0x00000026, 0x00000027, 0x000700f5, 0x0000000b, 0x00000028, 0x0000000d, 0x0000001a, 0x00000029,
            0x00000027, 0x00050041, 0x00000017, 0x0000002a, 0x00000004, 0x0000000f, 0x0004003d, 0x0000000b,
            0x0000002b, 0x0000002a, 0x000500b0, 0x00000019, 0x0000002c, 0x00000028, 0x0000002b, 0x000400f6,
            0x0000002d, 0x00000027, 0x00000000, 0x000400fa, 0x0000002c, 0x00000027, 0x0000002d, 0x000200f8,
            0x00000027, 0x00050084, 0x0000000b, 0x0000002e, 0x00000028, 0x00000010, 0x000500c2, 0x0000000b,
            0x0000002f, 0x0000002e, 0x0000000c, 0x00060041, 0x00000018, 0x00000030, 0x00000003, 0x0000000d,
            0x0000002f, 0x0004003d, 0x0000000b, 0x00000031, 0x00000030, 0x00050080, 0x0000000b, 0x00000032,
            0x0000002f, 0x0000000e, 0x00060041, 0x00000018, 0x00000033, 0x00000003, 0x0000000d, 0x00000032,
            0x0004003d, 0x0000000b, 0x00000034, 0x00000033, 0x00050051, 0x0000000b, 0x00000035, 0x00000025,
            0x00000000, 0x00050080, 0x0000000b, 0x00000036, 0x00000035, 0x00000031, 0x000500b0, 0x00000019,
            0x00000037, 0x00000036, 0x00000035, 0x000600a9, 0x0000000b, 0x00000038, 0x00000037, 0x0000000e,
            0x0000000d, 0x00050051, 0x0000000b, 0x00000039, 0x00000025, 0x00000001, 0x00050080, 0x0000000b,
            0x0000003a, 0x00000039, 0x00000034, 0x00050080, 0x0000000b, 0x0000003b, 0x0000003a, 0x00000038,
            0x00050050, 0x00000016, 0x00000026, 0x00000036, 0x0000003b, 0x00050080, 0x0000000b, 0x00000029,
            0x00000028, 0x0000000e, 0x000200f9, 0x00000024, 0x000200f8, 0x0000002d, 0x00050051, 0x0000000b,
            0x0000003c, 0x00000025, 0x00000000, 0x0003003e, 0x0000001e, 0x0000003c, 0x00050051, 0x0000000b,
            0x0000003d, 0x00000025, 0x00000001, 0x0003003e, 0x00000021, 0x0000003d, 0x000100fd, 0x00010038,
        };
        // clang-format on

        struct QueryAccumulateParams
        {
            uint32_t dstByteOffset = 0;
            uint32_t count = 0;
        };
        static_assert(sizeof(QueryAccumulateParams) == 8);

        void DestroyVulkanDescriptorPools(std::vector<PeBackendHandle> &pools)
        {
            if (pools.empty())
                return;

            vk::Device vkDevice = pe::VulkanRhi::Device();
            for (PeBackendHandle pool : pools)
            {
                if (pool)
                {
                    vkDevice.destroyDescriptorPool(vk::DescriptorPool{
                        PeFromBackendHandle<VkDescriptorPool>(pool)});
                }
            }

            pools.clear();
        }

        bool EnsureVulkanQueryAccumulatePipeline(WGPUDeviceImpl *device)
        {
            if (!device)
                return false;

            std::lock_guard<std::mutex> lock(device->indirectValidationMutex);
            if (device->queryAccumulatePipeline)
                return true;

            vk::Device vkDevice = pe::VulkanRhi::Device();
            vk::DescriptorSetLayout setLayout{};
            vk::PipelineLayout layout{};
            vk::ShaderModule module{};
            try
            {
                vk::DescriptorSetLayoutBinding bindings[2]{};
                bindings[0].binding = 0;
                bindings[0].descriptorType = vk::DescriptorType::eStorageBuffer;
                bindings[0].descriptorCount = 1;
                bindings[0].stageFlags = vk::ShaderStageFlagBits::eCompute;

                bindings[1].binding = 1;
                bindings[1].descriptorType = vk::DescriptorType::eStorageBuffer;
                bindings[1].descriptorCount = 1;
                bindings[1].stageFlags = vk::ShaderStageFlagBits::eCompute;

                vk::DescriptorSetLayoutCreateInfo setLayoutInfo{};
                setLayoutInfo.bindingCount = 2;
                setLayoutInfo.pBindings = bindings;
                setLayout = vkDevice.createDescriptorSetLayout(setLayoutInfo);

                const vk::PushConstantRange range{
                    vk::ShaderStageFlagBits::eCompute, 0, sizeof(QueryAccumulateParams)};
                vk::PipelineLayoutCreateInfo layoutInfo{};
                layoutInfo.setLayoutCount = 1;
                layoutInfo.pSetLayouts = &setLayout;
                layoutInfo.pushConstantRangeCount = 1;
                layoutInfo.pPushConstantRanges = &range;
                layout = vkDevice.createPipelineLayout(layoutInfo);

                vk::ShaderModuleCreateInfo moduleInfo{};
                moduleInfo.codeSize = sizeof(kQueryAccumulateSpirv);
                moduleInfo.pCode = kQueryAccumulateSpirv;
                module = vkDevice.createShaderModule(moduleInfo);

                vk::ComputePipelineCreateInfo pipelineInfo{};
                pipelineInfo.stage.stage = vk::ShaderStageFlagBits::eCompute;
                pipelineInfo.stage.module = module;
                pipelineInfo.stage.pName = "main";
                pipelineInfo.layout = layout;
                const auto pipelineRes = vkDevice.createComputePipeline(nullptr, pipelineInfo);
                if (pipelineRes.result != vk::Result::eSuccess || !pipelineRes.value)
                {
                    vkDevice.destroyShaderModule(module);
                    vkDevice.destroyPipelineLayout(layout);
                    vkDevice.destroyDescriptorSetLayout(setLayout);
                    return false;
                }

                vkDevice.destroyShaderModule(module);
                device->queryAccumulateSetLayout =
                    PeToBackendHandle(static_cast<VkDescriptorSetLayout>(setLayout));
                device->queryAccumulateLayout =
                    PeToBackendHandle(static_cast<VkPipelineLayout>(layout));
                device->queryAccumulatePipeline =
                    PeToBackendHandle(static_cast<VkPipeline>(pipelineRes.value));
                return true;
            }
            catch (...)
            {
                if (module)
                    vkDevice.destroyShaderModule(module);

                if (layout)
                    vkDevice.destroyPipelineLayout(layout);

                if (setLayout)
                    vkDevice.destroyDescriptorSetLayout(setLayout);

                return false;
            }
        }

        bool AllocateQueryAccumulateDescriptors(WGPUDeviceImpl *device,
                                                pe::Buffer *dstBuffer,
                                                uint64_t dstOffset,
                                                uint64_t dstRange,
                                                pe::Buffer *srcBuffer,
                                                uint64_t srcOffset,
                                                uint64_t srcRange,
                                                vk::DescriptorPool &outPool,
                                                vk::DescriptorSet &outSet)
        {
            vk::Device vkDevice = pe::VulkanRhi::Device();
            vk::DescriptorPool descPool{};
            try
            {
                const vk::DescriptorPoolSize poolSize{vk::DescriptorType::eStorageBuffer, 2};
                vk::DescriptorPoolCreateInfo poolInfo{};
                poolInfo.maxSets = 1;
                poolInfo.poolSizeCount = 1;
                poolInfo.pPoolSizes = &poolSize;
                descPool = vkDevice.createDescriptorPool(poolInfo);

                const vk::DescriptorSetLayout setLayout{
                    PeFromBackendHandle<VkDescriptorSetLayout>(device->queryAccumulateSetLayout)};
                vk::DescriptorSetAllocateInfo allocInfo{};
                allocInfo.descriptorPool = descPool;
                allocInfo.descriptorSetCount = 1;
                allocInfo.pSetLayouts = &setLayout;
                const vk::DescriptorSet descSet = vkDevice.allocateDescriptorSets(allocInfo)[0];

                vk::DescriptorBufferInfo dstInfo{};
                dstInfo.buffer = pe::GetVulkanBuffer(dstBuffer);
                dstInfo.offset = dstOffset;
                dstInfo.range = dstRange;

                vk::DescriptorBufferInfo srcInfo{};
                srcInfo.buffer = pe::GetVulkanBuffer(srcBuffer);
                srcInfo.offset = srcOffset;
                srcInfo.range = srcRange;

                vk::WriteDescriptorSet writes[2]{};
                writes[0].dstSet = descSet;
                writes[0].dstBinding = 0;
                writes[0].descriptorCount = 1;
                writes[0].descriptorType = vk::DescriptorType::eStorageBuffer;
                writes[0].pBufferInfo = &dstInfo;

                writes[1].dstSet = descSet;
                writes[1].dstBinding = 1;
                writes[1].descriptorCount = 1;
                writes[1].descriptorType = vk::DescriptorType::eStorageBuffer;
                writes[1].pBufferInfo = &srcInfo;

                vkDevice.updateDescriptorSets(2, writes, 0, nullptr);

                outPool = descPool;
                outSet = descSet;
                return true;
            }
            catch (...)
            {
                if (descPool)
                    vkDevice.destroyDescriptorPool(descPool);

                return false;
            }
        }

        bool AccumulateVulkanQueryContinuations(pe::CommandBuffer *cmd,
                                                WGPUQuerySetImpl *querySet,
                                                uint32_t queryIndex,
                                                WGPUBufferImpl *dst,
                                                uint64_t slotOffset,
                                                const std::vector<pe::QueryPool *> &contPools,
                                                std::vector<pe::Buffer *> &scratchBuffers,
                                                std::vector<PeBackendHandle> &scratchDescPools,
                                                bool *outErrorReported)
        {
            const bool slotInBounds =
                slotOffset <= dst->size &&
                (dst->size - slotOffset) >= sizeof(uint64_t) &&
                slotOffset <= dst->peBuffer->Size() &&
                (dst->peBuffer->Size() - slotOffset) >= sizeof(uint64_t);
            const bool countFits =
                !contPools.empty() && contPools.size() <= (UINT32_MAX / sizeof(uint64_t));
            if (!slotInBounds || !countFits ||
                !EnsureVulkanQueryAccumulatePipeline(querySet->device))
            {
                if (querySet->device)
                {
                    querySet->device->reportError(
                        WGPUErrorType_Internal,
                        ToStringView(
                            "resolveQuerySet: Vulkan query accumulation pipeline unavailable"));
                    if (outErrorReported)
                        *outErrorReported = true;
                }

                return false;
            }

            constexpr uint64_t kContBaseOffset = 256u;
            const uint64_t contBytes = static_cast<uint64_t>(contPools.size()) * sizeof(uint64_t);
            const uint64_t scratchBytes = kContBaseOffset + contBytes;
            const PeBufferUsageFlags scratchUsage =
                PE_BUFFER_USAGE_TRANSFER_DST |
                PE_BUFFER_USAGE_TRANSFER_SRC |
                PE_BUFFER_USAGE_STORAGE_BUFFER;

            pe::Buffer *scratch = nullptr;
            try
            {
                scratch = pe::Buffer::Create({
                    .size = scratchBytes,
                    .usage = scratchUsage,
                    .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                    .name = "wgpu_vk_query_accum_scratch",
                });
            }
            catch (...)
            {
                scratch = nullptr;
            }

            if (!scratch)
            {
                if (querySet->device)
                {
                    querySet->device->reportError(
                        WGPUErrorType_OutOfMemory,
                        ToStringView(
                            "resolveQuerySet: failed to allocate Vulkan query accumulation scratch buffer"));
                    if (outErrorReported)
                        *outErrorReported = true;
                }

                return false;
            }

            scratchBuffers.push_back(scratch);

            vk::DescriptorPool descPool{};
            vk::DescriptorSet descSet{};
            if (!AllocateQueryAccumulateDescriptors(querySet->device,
                                                    scratch,
                                                    0,
                                                    sizeof(uint64_t),
                                                    scratch,
                                                    kContBaseOffset,
                                                    contBytes,
                                                    descPool,
                                                    descSet))
            {
                if (querySet->device)
                {
                    querySet->device->reportError(
                        WGPUErrorType_OutOfMemory,
                        ToStringView(
                            "resolveQuerySet: failed to allocate Vulkan query accumulation descriptors"));
                    if (outErrorReported)
                        *outErrorReported = true;
                }

                return false;
            }

            scratchDescPools.push_back(
                PeToBackendHandle(static_cast<VkDescriptorPool>(descPool)));

            cmd->ResolveQueryPool(querySet->backendQueryPool,
                                  queryIndex,
                                  1,
                                  scratch,
                                  0,
                                  sizeof(uint64_t),
                                  PE_QUERY_RESULT_64_BIT | PE_QUERY_RESULT_WAIT);

            for (size_t k = 0; k < contPools.size(); ++k)
            {
                const uint64_t contOffset =
                    kContBaseOffset + static_cast<uint64_t>(k) * sizeof(uint64_t);
                cmd->ResolveQueryPool(contPools[k],
                                      0,
                                      1,
                                      scratch,
                                      contOffset,
                                      sizeof(uint64_t),
                                      PE_QUERY_RESULT_64_BIT | PE_QUERY_RESULT_WAIT);
            }

            vk::CommandBuffer vkCmd = pe::GetVulkanCommandBuffer(cmd);

            vk::MemoryBarrier2 copyToCompute{};
            copyToCompute.srcStageMask = vk::PipelineStageFlagBits2::eCopy;
            copyToCompute.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
            copyToCompute.dstStageMask = vk::PipelineStageFlagBits2::eComputeShader;
            copyToCompute.dstAccessMask =
                vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
            vk::DependencyInfo preComputeDep{};
            preComputeDep.memoryBarrierCount = 1;
            preComputeDep.pMemoryBarriers = &copyToCompute;
            vkCmd.pipelineBarrier2(preComputeDep);

            QueryAccumulateParams params{};
            params.dstByteOffset = 0u;
            params.count = static_cast<uint32_t>(contPools.size());

            const vk::PipelineLayout accumLayout{
                PeFromBackendHandle<VkPipelineLayout>(querySet->device->queryAccumulateLayout)};
            const vk::Pipeline accumPipeline{
                PeFromBackendHandle<VkPipeline>(querySet->device->queryAccumulatePipeline)};
            vkCmd.bindPipeline(vk::PipelineBindPoint::eCompute, accumPipeline);
            vkCmd.bindDescriptorSets(
                vk::PipelineBindPoint::eCompute, accumLayout, 0, 1, &descSet, 0, nullptr);
            vkCmd.pushConstants(
                accumLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(params), &params);
            vkCmd.dispatch(1, 1, 1);

            vk::MemoryBarrier2 computeToCopy{};
            computeToCopy.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader;
            computeToCopy.srcAccessMask = vk::AccessFlagBits2::eShaderWrite;
            computeToCopy.dstStageMask = vk::PipelineStageFlagBits2::eCopy;
            computeToCopy.dstAccessMask = vk::AccessFlagBits2::eTransferRead;
            vk::DependencyInfo postComputeDep{};
            postComputeDep.memoryBarrierCount = 1;
            postComputeDep.pMemoryBarriers = &computeToCopy;
            vkCmd.pipelineBarrier2(postComputeDep);

            vk::BufferCopy copyRegion{};
            copyRegion.srcOffset = 0;
            copyRegion.dstOffset = slotOffset;
            copyRegion.size = sizeof(uint64_t);
            vkCmd.copyBuffer(pe::GetVulkanBuffer(scratch),
                             pe::GetVulkanBuffer(dst->peBuffer),
                             1,
                             &copyRegion);

            vk::MemoryBarrier2 copyToAll{};
            copyToAll.srcStageMask = vk::PipelineStageFlagBits2::eCopy;
            copyToAll.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
            copyToAll.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
            copyToAll.dstAccessMask =
                vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
            vk::DependencyInfo postCopyDep{};
            postCopyDep.memoryBarrierCount = 1;
            postCopyDep.pMemoryBarriers = &copyToAll;
            vkCmd.pipelineBarrier2(postCopyDep);

            return true;
        }
    } // namespace

    QueryBackendResult CreateWebGPUQuerySetBackend(WGPUDeviceImpl *device,
                                                   WGPUQueryType type,
                                                   uint32_t count)
    {
        if (!device || count == 0)
            return QueryInternalError("createQuerySet: invalid backend creation descriptor");

        pe::QueryPoolDesc desc{};
        desc.type = ToPeQueryType(type);
        desc.count = count;
        desc.name = "WebGPUQuerySet";

        pe::QueryPool *pool = nullptr;
        try
        {
            pool = pe::QueryPool::Create(desc);
        }
        catch (...)
        {
            return QueryInternalError("createQuerySet: backend query pool creation failed");
        }
        if (!pool)
            return QueryInternalError("createQuerySet: backend query pool creation failed");

        QueryBackendResult result;
        result.backendQueryPool = pool;
        return result;
    }

    bool ResetWebGPUQuerySet(pe::CommandBuffer *cmd,
                             WGPUQuerySetImpl *querySet,
                             uint32_t firstQuery,
                             uint32_t queryCount)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool || queryCount == 0)
            return false;

        // Vulkan records vkCmdResetQueryPool; DX12 has no reset (slots are reused on
        // the next Begin/EndQuery). Both honored by the neutral CommandBuffer method.
        cmd->ResetQueryPool(querySet->backendQueryPool, firstQuery, queryCount);
        return true;
    }

    bool BeginWebGPUOcclusionQuery(pe::CommandBuffer *cmd,
                                   WGPUQuerySetImpl *querySet,
                                   uint32_t queryIndex)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool)
            return false;

        cmd->BeginQuery(querySet->backendQueryPool, queryIndex);
        return true;
    }

    bool EndWebGPUOcclusionQuery(pe::CommandBuffer *cmd,
                                 WGPUQuerySetImpl *querySet,
                                 uint32_t queryIndex)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool)
            return false;

        cmd->EndQuery(querySet->backendQueryPool, queryIndex);
        return true;
    }

    bool WriteWebGPUTimestamp(pe::CommandBuffer *cmd,
                              WGPUQuerySetImpl *querySet,
                              uint32_t queryIndex)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool)
            return false;

        cmd->WriteTimestamp(querySet->backendQueryPool, queryIndex);
        return true;
    }

    void MarkWebGPUQueryRangeReset(WGPUQuerySetImpl *querySet,
                                   uint32_t firstQuery,
                                   uint32_t queryCount,
                                   std::vector<pe::QueryPool *> *outRetiredPools)
    {
        if (!querySet || queryCount == 0)
            return;

        const uint64_t rangeBegin = firstQuery;
        const uint64_t rangeEnd = rangeBegin + queryCount;
        for (auto it = querySet->submittedIndices.begin(); it != querySet->submittedIndices.end();)
        {
            const uint64_t idx = *it;
            if (idx >= rangeBegin && idx < rangeEnd)
                it = querySet->submittedIndices.erase(it);
            else
                ++it;
        }

        std::vector<pe::QueryPool *> retired;
        for (auto it = querySet->vulkanContinuationPools.begin();
             it != querySet->vulkanContinuationPools.end();)
        {
            const uint64_t idx = it->first;
            if (idx >= rangeBegin && idx < rangeEnd)
            {
                std::vector<pe::QueryPool *> moved = std::move(it->second);
                it = querySet->vulkanContinuationPools.erase(it);

                for (pe::QueryPool *pool : moved)
                {
                    if (pool)
                        retired.push_back(pool);
                }
            }
            else
            {
                ++it;
            }
        }

        if (retired.empty())
            return;

        if (outRetiredPools)
        {
            outRetiredPools->insert(outRetiredPools->end(), retired.begin(), retired.end());
            return;
        }

        if (querySet->device && querySet->device->rhi)
        {
            pwgpu::DeferDestroy(querySet->device, [pools = std::move(retired)]() mutable
                                {
                                    for (pe::QueryPool *&pool : pools)
                                        pe::QueryPool::Destroy(pool); });
        }
    }

    void AppendWebGPUQueryContinuations(WGPUQuerySetImpl *querySet,
                                        uint32_t queryIndex,
                                        std::vector<pe::QueryPool *> &pools)
    {
        if (pools.empty())
            return;

        if (!querySet || querySet->destroyed)
        {
            std::vector<pe::QueryPool *> toDestroy;
            toDestroy.reserve(pools.size());
            for (pe::QueryPool *pool : pools)
            {
                if (pool)
                    toDestroy.push_back(pool);
            }

            pools.clear();

            if (toDestroy.empty())
                return;

            if (querySet && querySet->device && querySet->device->rhi)
            {
                pwgpu::DeferDestroy(querySet->device, [deferred = std::move(toDestroy)]() mutable
                                    {
                                        for (pe::QueryPool *&pool : deferred)
                                            pe::QueryPool::Destroy(pool); });
            }
            else
            {
                for (pe::QueryPool *&pool : toDestroy)
                    pe::QueryPool::Destroy(pool);
            }

            return;
        }

        std::vector<pe::QueryPool *> *dst = nullptr;
        for (pe::QueryPool *pool : pools)
        {
            if (!pool)
                continue;

            if (!dst)
            {
                dst = &querySet->vulkanContinuationPools[queryIndex];
                dst->reserve(dst->size() + pools.size());
            }

            dst->push_back(pool);
        }

        pools.clear();
    }

    void MarkWebGPUQueryWritten(WGPUQuerySetImpl *querySet,
                                uint32_t queryIndex)
    {
        if (!querySet)
            return;

        querySet->submittedIndices.insert(queryIndex);
    }

    bool ResolveWebGPUQuerySet(pe::CommandBuffer *cmd,
                               WGPUQuerySetImpl *querySet,
                               uint32_t firstQuery,
                               uint32_t queryCount,
                               WGPUBufferImpl *dst,
                               uint64_t dstOffset,
                               std::vector<pe::Buffer *> *outScratchBuffers,
                               std::vector<PeBackendHandle> *outDescriptorPools,
                               bool *outErrorReported)
    {
        if (!cmd || !querySet || !querySet->backendQueryPool ||
            !dst || !dst->peBuffer || queryCount == 0)
            return false;

        // WebGPU requires unbegun slots to resolve to zero; only submitted written indices
        // carry a real result. Zero-init the range, then copy just the written slots. The
        // native copy is issued through the neutral CommandBuffer::ResolveQueryPool; the
        // surrounding zero-fill + state handling stays backend-specific.
        const uint64_t totalBytes = static_cast<uint64_t>(queryCount) * sizeof(uint64_t);

        switch (QuerySetApi(querySet))
        {
        case PE_GRAPHICS_API_VULKAN:
        {
            pwgpu::FlushPendingBarriers(cmd);

            // Order any prior commands on dst (from earlier command segments) before zero-fill.
            vk::MemoryBarrier2 priorToFill{};
            priorToFill.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands;
            priorToFill.srcAccessMask =
                vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
            priorToFill.dstStageMask = vk::PipelineStageFlagBits2::eClear;
            priorToFill.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;
            vk::DependencyInfo preDep{};
            preDep.memoryBarrierCount = 1;
            preDep.pMemoryBarriers = &priorToFill;
            pe::GetVulkanCommandBuffer(cmd).pipelineBarrier2(preDep);

            pe::GetVulkanCommandBuffer(cmd).fillBuffer(
                pe::GetVulkanBuffer(dst->peBuffer), dstOffset, totalBytes, 0u);

            vk::MemoryBarrier2 fillToCopy{};
            fillToCopy.srcStageMask = vk::PipelineStageFlagBits2::eClear;
            fillToCopy.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
            fillToCopy.dstStageMask = vk::PipelineStageFlagBits2::eCopy;
            fillToCopy.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;

            vk::MemoryBarrier2 workToCopy{};
            workToCopy.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands;
            workToCopy.srcAccessMask = vk::AccessFlagBits2::eMemoryWrite;
            workToCopy.dstStageMask = vk::PipelineStageFlagBits2::eCopy;
            workToCopy.dstAccessMask =
                vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite;

            vk::MemoryBarrier2 mbs[2] = {fillToCopy, workToCopy};
            vk::DependencyInfo dep{};
            dep.memoryBarrierCount = 2;
            dep.pMemoryBarriers = mbs;
            pe::GetVulkanCommandBuffer(cmd).pipelineBarrier2(dep);

            std::vector<pe::Buffer *> scratchBuffers;
            std::vector<PeBackendHandle> scratchDescPools;
            for (uint32_t idx : querySet->submittedIndices)
            {
                if (!QueryIndexInRange(idx, firstQuery, queryCount))
                    continue;

                const uint64_t slotOffset =
                    dstOffset + static_cast<uint64_t>(idx - firstQuery) * sizeof(uint64_t);
                auto contIt = querySet->vulkanContinuationPools.find(idx);
                if (contIt == querySet->vulkanContinuationPools.end() || contIt->second.empty())
                {
                    cmd->ResolveQueryPool(querySet->backendQueryPool,
                                          idx,
                                          1,
                                          dst->peBuffer,
                                          slotOffset,
                                          sizeof(uint64_t),
                                          PE_QUERY_RESULT_64_BIT | PE_QUERY_RESULT_WAIT);
                    continue;
                }

                if (!AccumulateVulkanQueryContinuations(cmd,
                                                        querySet,
                                                        idx,
                                                        dst,
                                                        slotOffset,
                                                        contIt->second,
                                                        scratchBuffers,
                                                        scratchDescPools,
                                                        outErrorReported))
                {
                    for (pe::Buffer *&buf : scratchBuffers)
                    {
                        if (buf)
                            pe::Buffer::Destroy(buf);
                    }

                    DestroyVulkanDescriptorPools(scratchDescPools);
                    return false;
                }
            }

            if (!scratchBuffers.empty())
            {
                if (outScratchBuffers)
                {
                    outScratchBuffers->insert(outScratchBuffers->end(),
                                              scratchBuffers.begin(),
                                              scratchBuffers.end());
                }
                else
                {
                    cmd->AddAfterWaitCallback(
                        [bufs = std::move(scratchBuffers)]() mutable
                        {
                            for (pe::Buffer *&buf : bufs)
                            {
                                if (buf)
                                    pe::Buffer::Destroy(buf);
                            }
                        });
                }
            }

            if (!scratchDescPools.empty())
            {
                if (outDescriptorPools)
                {
                    outDescriptorPools->insert(outDescriptorPools->end(),
                                               scratchDescPools.begin(),
                                               scratchDescPools.end());
                }
                else
                {
                    cmd->AddAfterWaitCallback(
                        [pools = std::move(scratchDescPools)]() mutable
                        {
                            DestroyVulkanDescriptorPools(pools);
                        });
                }
            }

            return true;
        }
#if defined(PE_WIN32)
        case PE_GRAPHICS_API_DX12:
        {
            // wgpuCommandEncoderResolveQuerySet transitioned dst to COPY_DEST at the end of
            // the preceding segment, so dst is already in COPY_DEST at this point on the GPU
            // timeline. Avoid calling cmd->FillBuffer(dst) which would read a later segment's
            // CPU-tracked state and emit a mismatched transition; copy directly from the
            // engine's zero fill source instead.
            pe::Dx12CommandBufferImpl *dxCmd = pe::Dx12CommandBufferImpl::From(cmd);
            ID3D12GraphicsCommandList *list = dxCmd->Get();
            pe::Buffer *fillSrc = pe::GetRHI().GetDx12FillSource(0u);
            ID3D12Resource *dstRes = pe::GetDx12BufferResource(dst->peBuffer);
            if (fillSrc && fillSrc->Size() > 0 && dstRes && list)
            {
                pe::BufferBarrierInfo srcBarrier{};
                srcBarrier.buffer = fillSrc;
                srcBarrier.stageMask = PE_STAGE_TRANSFER;
                srcBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
                cmd->BufferBarrier(srcBarrier);
                dxCmd->FlushBarriers();

                ID3D12Resource *srcRes = pe::GetDx12BufferResource(fillSrc);
                const uint64_t chunkMax = fillSrc->Size();
                uint64_t remaining = totalBytes;
                uint64_t curOffset = dstOffset;
                while (remaining > 0)
                {
                    const uint64_t chunk = std::min(remaining, chunkMax);
                    list->CopyBufferRegion(dstRes, curOffset, srcRes, 0, chunk);
                    curOffset += chunk;
                    remaining -= chunk;
                }
            }
            else
            {
                cmd->FillBuffer(dst->peBuffer, static_cast<size_t>(dstOffset),
                                static_cast<size_t>(totalBytes), 0u);
            }

            for (uint32_t idx : querySet->submittedIndices)
            {
                if (!QueryIndexInRange(idx, firstQuery, queryCount))
                    continue;

                const uint64_t slotOffset =
                    dstOffset + static_cast<uint64_t>(idx - firstQuery) * sizeof(uint64_t);
                cmd->ResolveQueryPool(querySet->backendQueryPool, idx, 1,
                                      dst->peBuffer, slotOffset, sizeof(uint64_t),
                                      PE_QUERY_RESULT_64_BIT);
            }

            return true;
        }
#endif
        default:
            return BackendUnsupported("resolve", QuerySetApi(querySet));
        }
    }
} // namespace pwgpu
