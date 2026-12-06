#pragma once

#include "API/RHITypes.h"

#undef MemoryBarrier

namespace pe
{
    class RenderPass;
    class Framebuffer;
    class Pipeline;
    class Compute;
    class Buffer;
    class Image;
    class ImageView;
    class Sampler;
    class Descriptor;
    class Semaphore;
    class Queue;
    class PassInfo;
    class Event;
    class CommandPool;
    class QueryPool;
    struct ImageBarrierInfo;
    struct BufferBarrierInfo;

    template <class T>
    inline uint32_t GetUboDataOffset(T offset)
    {
        static_assert(std::is_integral_v<T>, "T must be integral");

        // THe UBO data buffer is using mat4 chunks, so we need to align the offset as such
        // tbuffer UBO { float4x4 data[MAX_DATA_SIZE]; };
        return static_cast<uint32_t>(offset >> 6);
    }

    struct Attachment
    {
        Image *image = nullptr;
        ImageView *view = nullptr;
        PeLoadOp loadOp = PE_LOAD_OP_CLEAR;
        PeStoreOp storeOp = PE_STORE_OP_STORE;
        PeLoadOp stencilLoadOp = PE_LOAD_OP_DONT_CARE;
        PeStoreOp stencilStoreOp = PE_STORE_OP_DONT_CARE;
    };

    struct PushDescriptorInfo
    {
        PeBindingType type = PE_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        uint32_t binding = (uint32_t)-1;

        std::vector<Buffer *> buffers{};
        std::vector<size_t> offsets{};
        std::vector<size_t> ranges{}; // range of the buffers in bytes to use

        PeImageLayout imageLayout = PE_IMAGE_LAYOUT_UNDEFINED;
        std::vector<ImageView *> views{};
        std::vector<Sampler *> samplers{}; // if type == CombinedImageSampler, these are the samplers for each view
    };

    struct MemoryBarrierInfo
    {
        PeBarrierSync srcStageMask = PE_STAGE_NONE;
        PeBarrierAccess srcAccessMask = PE_ACCESS_NONE;
        PeBarrierSync dstStageMask = PE_STAGE_NONE;
        PeBarrierAccess dstAccessMask = PE_ACCESS_NONE;
    };

    template <uint16_t N>
    class PushConstantsBlock
    {
        static_assert(N % 4 == 0, "N must be a multiple of 4 bytes");

    public:
        // offset for every 4 bytes count (minimum alignment), thus for floats, uint32_t, etc.
        template <class T>
        void Set(uint16_t offset, const T &value)
        {
            uint16_t offsetBytes = offset * 4;
            PE_ERROR_IF(offsetBytes + sizeof(T) > N, "PushConstants buffer overflow");
            memcpy(&m_data[offsetBytes], &value, sizeof(T));
        }
        void Reset() { memset(m_data, 0, N); }
        const void *Data() const { return m_data; }

    private:
        uint8_t m_data[N];
    };

    class CommandBuffer : public PeHandle<CommandBuffer, PeBackendHandle>
    {
    public:
        struct Impl;

        CommandBuffer(CommandPool *commandPool, const std::string &name);
        ~CommandBuffer();

        void Begin();
        void End();
        void Reset();
        void BlitImage(Image *src, Image *dst, const ImageBlit &region, PeFilter filter);
        void ClearColors(std::vector<Image *> images);
        void ClearDepthStencils(std::vector<Image *> images);
        void BeginPass(uint32_t count,
                       Attachment *attachments,
                       const std::string &name,
                       bool skipDynamicPass = false);
        void EndPass();
        void BindPipeline(PassInfo &passInfo, bool bindDescriptors = true);
        void BindVertexBuffer(Buffer *buffer, size_t offset, uint32_t firstBinding = 0, uint32_t bindingCount = 1);
        void BindIndexBuffer(Buffer *buffer, size_t offset, PeIndexType indexType = PE_INDEX_TYPE_UINT32);
        void BindDescriptors(uint32_t count, Descriptor *const *descriptors);
        void PushDescriptor(uint32_t set, const std::vector<PushDescriptorInfo> &info);
        void SetViewport(float x, float y, float width, float height, float minDepth = 0.0f, float maxDepth = 1.0f);
        void SetScissor(int x, int y, uint32_t width, uint32_t height);
        void SetBlendConstants(const float constants[4]);
        void SetStencilReference(uint32_t reference);
        void SetLineWidth(float width);
        void SetDepthBias(float constantFactor, float clamp, float slopeFactor);
        void SetDepthTestEnable(uint32_t enable);
        void SetDepthWriteEnable(uint32_t enable);
        void Dispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);
        void DispatchIndirect(Buffer *indirectBuffer, size_t offset); // three uint32 group counts at offset
        template <class T>
        void SetConstantAt(uint16_t offset, const T &value) { m_pushConstants.Set(offset, value); }
        template <class T>
        void SetConstants(const T &value) { m_pushConstants.Set(0, value); }
        void PushConstants();
        void Draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
        void DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance);
        void DrawIndirect(Buffer *indirectBuffer, size_t offset, uint32_t drawCount, uint32_t stride = PE_DRAW_INDIRECT_COMMAND_SIZE);
        void DrawIndexedIndirect(Buffer *indirectBuffer, size_t offset, uint32_t drawCount, uint32_t stride = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
        void DrawIndexedIndirectCount(Buffer *indirectBuffer, size_t offset, Buffer *countBuffer, size_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
        void DrawMeshTasks(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);
        void DrawMeshTasksIndirect(Buffer *indirectBuffer, size_t offset, uint32_t drawCount, uint32_t stride = 12u);
        void FillBuffer(Buffer *buffer, size_t offset, size_t size, uint32_t data);
        void TraceRays(uint32_t width, uint32_t height, uint32_t depth);
        // BuildAccelerationStructures lives in Vulkan/AccelerationStructure.h as a
        // Vulkan-private free function. The neutral CommandBuffer does not expose RT.
        void BufferBarrier(const BufferBarrierInfo &info);
        void BufferBarriers(const std::vector<BufferBarrierInfo> &infos);
        void ImageBarrier(const ImageBarrierInfo &info);
        void ImageBarriers(const std::vector<ImageBarrierInfo> &infos);
        void MemoryBarrier(const MemoryBarrierInfo &info);
        void MemoryBarriers(const std::vector<MemoryBarrierInfo> &infos);
        void CopyBuffer(Buffer *src, Buffer *dst, const size_t size, size_t srcOffset, size_t dstOffset);
        void CopyBufferStaged(Buffer *buffer, void *data, size_t size, size_t dstOffset);
        void CopyDataToImageStaged(Image *image,
                                   void *data,
                                   size_t size,
                                   uint32_t baseArrayLayer = 0,
                                   uint32_t layerCount = 0,
                                   uint32_t mipLevel = 0);
        void CopyImage(Image *src, Image *dst);
        void CopyImageToBuffer(Image *src, Buffer *dst, uint32_t mipLevel = 0, uint32_t baseArrayLayer = 0, uint32_t layerCount = 1);
        void GenerateMipMaps(Image *image);

        // GPU queries (occlusion / timestamp). A pool must be reset before first use and
        // before reuse on Vulkan (ResetQueryPool is a no-op on DX12; VulkanQueryPool host-resets
        // at creation when supported). Bracket draws with Begin/EndQuery; record a timestamp with
        // WriteTimestamp; copy results with ResolveQueryPool — the destination buffer must already
        // be in a transfer-write state (caller-managed). DX12 resolves fixed 8-byte results only.
        void ResetQueryPool(QueryPool *pool, uint32_t firstQuery, uint32_t queryCount);
        void BeginQuery(QueryPool *pool, uint32_t queryIndex, PeQueryControlFlags flags = PE_QUERY_CONTROL_NONE);
        void EndQuery(QueryPool *pool, uint32_t queryIndex);
        void WriteTimestamp(QueryPool *pool, uint32_t queryIndex);
        void ResolveQueryPool(QueryPool *pool, uint32_t firstQuery, uint32_t queryCount,
                              Buffer *dst, uint64_t dstOffset,
                              uint64_t stride = sizeof(uint64_t),
                              PeQueryResultFlags flags = PE_QUERY_RESULT_64_BIT);
        void SetEvent(Image *image,
                      PeImageLayout srcLayout, PeImageLayout dstLayout,
                      PeBarrierSync srcStage, PeBarrierSync dstStage,
                      PeBarrierAccess srcAccess, PeBarrierAccess dstAccess);
        void WaitEvent();
        void ResetEvent(PeBarrierSync resetStage);
        bool IsRecording() const { return m_recording; }
        void BeginDebugRegion(const std::string &name);
        void InsertDebugLabel(const std::string &name);
        void EndDebugRegion();
        uint32_t GetFamilyId() const;
        Queue *GetQueue() const;
        void SetSubmission(uint64_t submission) { m_submission = submission; }
        void Wait();
        void Return();
        CommandPool *GetCommandPool() const { return m_commandPool; }
        void AddAfterWaitCallback(Delegate<>::FunctionType &&func);

        // Resourses functionality
        static RenderPass *GetRenderPass(uint32_t count, Attachment *attachments);
        static Framebuffer *GetFramebuffer(RenderPass *renderPass, uint32_t count, Attachment *attachments);
        static Pipeline *GetPipeline(RenderPass *renderPass, PassInfo &info);
        // Drops the cached pipelines built from info; frames in flight keep them until the deletion queue runs.
        static void RetirePipelines(const PassInfo &info);
        static void ClearFramebufferCache();
        static void ClearCache();

    private:
        friend class Queue;
        friend struct VulkanCommandBufferImpl;
        friend struct Dx12CommandBufferImpl;
        friend struct WebGpuCommandBufferImpl;

        void ClearBoundGraphicsState()
        {
            m_attachmentCount = 0;
            m_attachments = nullptr;
            m_renderPass = nullptr;
            m_framebuffer = nullptr;
            m_dynamicPass = false;
            m_boundPipeline = nullptr;
            m_boundVertexBuffer = nullptr;
            m_boundVertexBufferOffset = -1;
            m_boundVertexBufferFirstBinding = 0xFFFFFFFFu;
            m_boundVertexBufferBindingCount = 0xFFFFFFFFu;
            m_boundIndexBuffer = nullptr;
            m_boundIndexBufferOffset = -1;
            m_boundIndexBufferType = PE_INDEX_TYPE_UINT32;
        }
        void FixupLoadOpAttachmentWriteAccess();

        // Resources (shared by every recording thread; guarded by s_cacheMutex)
        inline static std::mutex s_cacheMutex{};
        inline static std::unordered_map<size_t, RenderPass *> s_renderPasses{};
        inline static std::unordered_map<size_t, Framebuffer *> s_framebuffers{};
        inline static std::unordered_map<size_t, Pipeline *> s_pipelines{};

        Impl *m_impl{};
        std::mutex m_WaitMutex{};
        size_t m_id;
        CommandPool *m_commandPool;
        Event *m_event;
        uint64_t m_submission;
        bool m_recording = false;
        std::string m_name;
        Delegate<> m_afterWaitCallbacks;
        uint32_t m_attachmentCount;
        Attachment *m_attachments;
        RenderPass *m_renderPass;
        Framebuffer *m_framebuffer;
        Pipeline *m_boundPipeline;
        Buffer *m_boundVertexBuffer;
        size_t m_boundVertexBufferOffset;
        uint32_t m_boundVertexBufferFirstBinding;
        uint32_t m_boundVertexBufferBindingCount;
        Buffer *m_boundIndexBuffer;
        size_t m_boundIndexBufferOffset;
        PeIndexType m_boundIndexBufferType;
        PushConstantsBlock<128> m_pushConstants{};
        bool m_dynamicPass = false;
        std::thread::id m_threadId; // the thread that created this command buffer, used for synchronization

#if PE_DEBUG_MODE
        friend class Debug;

        uint32_t m_gpuTimerInfosCount = 0;
        std::vector<GpuTimerInfo> m_gpuTimerInfos{};
        std::stack<size_t> m_gpuTimerIdsStack{};
#ifdef PE_TRACY
        std::vector<void *> m_tracyGpuScopes;
#endif
#endif
    };
} // namespace pe
