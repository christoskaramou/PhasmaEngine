#include "Scene/Scene.h"
#include "API/Vulkan/AccelerationStructure.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "API/Vulkan/RHI_Vulkan.h"
#include "API/Vertex.h"
#include "Scene/OpenPBRMaterial.h"

#include <algorithm>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#if defined(PE_WIN32)
#include "API/DX12/Dx12AccelerationStructure.h"
#undef MemoryBarrier
#endif

namespace pe
{
    namespace
    {
        bool SupportsSceneRayTracing()
        {
            const PeGraphicsApi api = RHII.GetApi();
            return RHII.GetCaps().rayTracing &&
                   (api == PE_GRAPHICS_API_VULKAN || api == PE_GRAPHICS_API_DX12);
        }

        // The opacity class a BLAS bakes in: opaque geometry never runs an any-hit shader.
        bool RtTransparent(RenderType type)
        {
            return type == RenderType::AlphaCut || type == RenderType::AlphaBlend || type == RenderType::Transmission;
        }

        // A MaterialX mesh's hit group, visibility or forward, is 1 + its module's shape group in the hit set; everything
        // else uses the legacy group 0.
        uint32_t RTHitGroup(const Mesh &mesh, const OpenPBRHitSet &set)
        {
            if (set.modules.empty() || !(MeshUsesOpenPBR(mesh) || MeshUsesOpenPBRForward(mesh)))
                return 0;

            return set.HitGroup(mesh.materialInstance->gpuOpenPBRModule);
        }

        bool IsVulkanSceneRayTracing()
        {
            return RHII.GetApi() == PE_GRAPHICS_API_VULKAN;
        }

        bool IsDx12SceneRayTracing()
        {
            return RHII.GetApi() == PE_GRAPHICS_API_DX12;
        }

        uint64_t GetSceneRtScratchAlignment()
        {
#if defined(PE_VULKAN)
            if (IsVulkanSceneRayTracing())
            {
                vk::PhysicalDeviceAccelerationStructurePropertiesKHR asProps{};
                vk::PhysicalDeviceProperties2 props{};
                props.pNext = &asProps;
                VulkanRhi::Gpu().getProperties2(&props);
                return asProps.minAccelerationStructureScratchOffsetAlignment;
            }
#endif

#if defined(PE_WIN32)
            if (IsDx12SceneRayTracing())
                return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
#endif

            return 256;
        }

        void FillVulkanTransform(vk::TransformMatrixKHR &transformMatrix, const mat4 &t)
        {
            transformMatrix.matrix[0][0] = t[0][0];
            transformMatrix.matrix[0][1] = t[1][0];
            transformMatrix.matrix[0][2] = t[2][0];
            transformMatrix.matrix[0][3] = t[3][0];
            transformMatrix.matrix[1][0] = t[0][1];
            transformMatrix.matrix[1][1] = t[1][1];
            transformMatrix.matrix[1][2] = t[2][1];
            transformMatrix.matrix[1][3] = t[3][1];
            transformMatrix.matrix[2][0] = t[0][2];
            transformMatrix.matrix[2][1] = t[1][2];
            transformMatrix.matrix[2][2] = t[2][2];
            transformMatrix.matrix[2][3] = t[3][2];
        }

#if defined(PE_WIN32)
        void FillDx12Transform(float (&transform)[3][4], const mat4 &t)
        {
            transform[0][0] = t[0][0];
            transform[0][1] = t[1][0];
            transform[0][2] = t[2][0];
            transform[0][3] = t[3][0];
            transform[1][0] = t[0][1];
            transform[1][1] = t[1][1];
            transform[1][2] = t[2][1];
            transform[1][3] = t[3][1];
            transform[2][0] = t[0][2];
            transform[2][1] = t[1][2];
            transform[2][2] = t[2][2];
            transform[2][3] = t[3][2];
        }
#endif

        void WriteDisabledVulkanInstance(vk::AccelerationStructureInstanceKHR &instance,
                                         uint32_t customIndex,
                                         uint64_t blasAddress)
        {
            vk::TransformMatrixKHR transformMatrix{};
            FillVulkanTransform(transformMatrix, mat4(1.0f));
            instance.transform = transformMatrix;
            instance.instanceCustomIndex = customIndex;
            instance.mask = 0x00;
            instance.instanceShaderBindingTableRecordOffset = 0;
            instance.flags = static_cast<VkGeometryInstanceFlagBitsKHR>(
                vk::GeometryInstanceFlagBitsKHR::eTriangleFacingCullDisable);
            instance.accelerationStructureReference = blasAddress;
        }

#if defined(PE_WIN32)
        void WriteDisabledDx12Instance(D3D12_RAYTRACING_INSTANCE_DESC &instance,
                                       UINT instanceId,
                                       uint64_t blasAddress)
        {
            FillDx12Transform(instance.Transform, mat4(1.0f));
            instance.InstanceID = instanceId;
            instance.InstanceMask = 0x00;
            instance.InstanceContributionToHitGroupIndex = 0;
            instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            instance.AccelerationStructure = blasAddress;
        }
#endif

        constexpr uint32_t kMinClusterProxyTriangles = 512u;
        constexpr float kRootClusterErrorThreshold = 1e30f;

        enum class BlasProxyKind
        {
            Base,
            ClusterRoot,
            LodFallback,
        };

        struct BlasIndexSlice
        {
            uint64_t indexByteOffset = 0;
            uint32_t indexCount = 0;
            BlasProxyKind kind = BlasProxyKind::Base;
        };

        struct BlasProxyContext
        {
            bool clustersEnabled = false;
            const ClusterStreamingManager *streaming = nullptr;
            uint32_t uploadedOrdinaryIndexCount = 0;
            uint32_t indicesCount = 0;
            std::span<const GeometryClusterGPU> clusters;
            std::span<const ClusterPageRefGPU> pageRefs;
            std::span<const uint8_t> streamedClusterVertices;
        };

        bool CollectRootClusterSlices(const BlasProxyContext &ctx,
                                      const Mesh &mesh,
                                      std::vector<std::pair<uint64_t, uint32_t>> &outSlices)
        {
            if (mesh.clusterOffset > ctx.clusters.size() ||
                mesh.clusterCount > ctx.clusters.size() - mesh.clusterOffset)
            {
                return false;
            }

            const bool streamingActive = ctx.streaming && ctx.streaming->IsActive();
            const std::vector<uint32_t> *gpuPageTable =
                streamingActive ? &ctx.streaming->GetGpuPageTable() : nullptr;
            const uint32_t pageCount = streamingActive ? ctx.streaming->GetPageCount() : 0u;

            outSlices.clear();

            for (uint32_t k = 0; k < mesh.clusterCount; ++k)
            {
                const uint32_t clusterIdx = mesh.clusterOffset + k;
                const GeometryClusterGPU &cluster = ctx.clusters[clusterIdx];
                if (cluster.coarserError < kRootClusterErrorThreshold)
                    continue;

                if (cluster.indexCount == 0u || (cluster.indexCount % 3u) != 0u)
                    return false;

                uint64_t uintOffset = 0;
                if (streamingActive)
                {
                    if (clusterIdx >= ctx.pageRefs.size())
                        return false;

                    const uint32_t pageId = ctx.pageRefs[clusterIdx].myPageId;
                    if (pageId >= pageCount || !gpuPageTable || pageId >= gpuPageTable->size())
                        return false;

                    const uint32_t physicalSlot = (*gpuPageTable)[pageId];
                    if (physicalSlot == kClusterPageInvalid)
                        return false;

                    uintOffset = static_cast<uint64_t>(ctx.uploadedOrdinaryIndexCount) +
                                 static_cast<uint64_t>(physicalSlot) * kClusterPageIndices +
                                 static_cast<uint64_t>(cluster.firstIndex);
                }
                else
                {
                    uintOffset = static_cast<uint64_t>(ctx.uploadedOrdinaryIndexCount) +
                                 static_cast<uint64_t>(cluster.firstIndex);
                }

                if (uintOffset > ctx.indicesCount || cluster.indexCount > ctx.indicesCount - uintOffset)
                    return false;

                outSlices.emplace_back(uintOffset * sizeof(uint32_t), cluster.indexCount);
            }

            return !outSlices.empty();
        }

        bool TryResolveRootClusterSlice(const BlasProxyContext &ctx,
                                        const Mesh &mesh,
                                        std::vector<std::pair<uint64_t, uint32_t>> &scratchSlices,
                                        BlasIndexSlice &outSlice)
        {
            if (!CollectRootClusterSlices(ctx, mesh, scratchSlices))
                return false;

            std::sort(scratchSlices.begin(),
                      scratchSlices.end(),
                      [](const std::pair<uint64_t, uint32_t> &a, const std::pair<uint64_t, uint32_t> &b)
                      {
                          return a.first < b.first;
                      });

            const uint64_t startByteOffset = scratchSlices[0].first;
            uint64_t totalIndices = 0;

            for (const auto &[sliceByteOffset, sliceCount] : scratchSlices)
            {
                if (sliceByteOffset != startByteOffset + totalIndices * sizeof(uint32_t))
                    return false;

                totalIndices += sliceCount;
            }

            const bool validTotal = totalIndices > 0 &&
                                    totalIndices < mesh.indexCount &&
                                    (totalIndices % 3u) == 0u &&
                                    startByteOffset <= UINT32_MAX;
            if (!validTotal)
                return false;

            outSlice = {
                .indexByteOffset = startByteOffset,
                .indexCount = static_cast<uint32_t>(totalIndices),
                .kind = BlasProxyKind::ClusterRoot,
            };

            return true;
        }

        bool TryResolveCoarsestLodSlice(const BlasProxyContext &ctx, const Mesh &mesh, BlasIndexSlice &outSlice)
        {
            if (mesh.lodCount <= 1u || mesh.lodCount > Mesh::kMaxLods)
                return false;

            const uint32_t coarsestLod = mesh.lodCount - 1u;
            const uint32_t lodIndexOffset = mesh.lodIndexOffset[coarsestLod];
            const uint32_t lodIndexCount = mesh.lodIndexCount[coarsestLod];
            const uint64_t lodByteOffset = static_cast<uint64_t>(lodIndexOffset) * sizeof(uint32_t);
            const bool validRange = lodIndexCount > 0u &&
                                    (lodIndexCount % 3u) == 0u &&
                                    lodIndexCount < mesh.indexCount &&
                                    lodIndexOffset <= ctx.uploadedOrdinaryIndexCount &&
                                    lodIndexCount <= ctx.uploadedOrdinaryIndexCount - lodIndexOffset &&
                                    lodByteOffset <= UINT32_MAX;
            if (!validRange)
                return false;

            outSlice = {
                .indexByteOffset = lodByteOffset,
                .indexCount = lodIndexCount,
                .kind = BlasProxyKind::LodFallback,
            };

            return true;
        }

        BlasIndexSlice ResolveBlasIndexSlice(const BlasProxyContext &ctx,
                                             int meshIndex,
                                             const Mesh &mesh,
                                             std::vector<std::pair<uint64_t, uint32_t>> &scratchSlices)
        {
            const BlasIndexSlice base{
                .indexByteOffset = static_cast<uint64_t>(mesh.indexOffset) * sizeof(uint32_t),
                .indexCount = mesh.indexCount,
                .kind = BlasProxyKind::Base,
            };

            const bool terrainMesh = mesh.material && mesh.material->terrain;
            const bool proxyRenderType = mesh.renderType == RenderType::Opaque ||
                                         mesh.renderType == RenderType::AlphaCut ||
                                         mesh.renderType == RenderType::AlphaBlend;
            const bool eligibleProxyMesh = ctx.clustersEnabled &&
                                           mesh.live &&
                                           !mesh.skinned &&
                                           proxyRenderType &&
                                           !terrainMesh &&
                                           (mesh.indexCount / 3u) >= kMinClusterProxyTriangles;
            if (!eligibleProxyMesh)
                return base;

            BlasIndexSlice proxy{};
            const bool streamedVertices = meshIndex >= 0 &&
                                          static_cast<size_t>(meshIndex) < ctx.streamedClusterVertices.size() &&
                                          ctx.streamedClusterVertices[static_cast<size_t>(meshIndex)] != 0u;
            const bool clusterProxyRenderType = mesh.renderType == RenderType::Opaque ||
                                                mesh.renderType == RenderType::AlphaCut;
            if (!streamedVertices &&
                clusterProxyRenderType &&
                mesh.clusterCount > 0u &&
                TryResolveRootClusterSlice(ctx, mesh, scratchSlices, proxy))
            {
                return proxy;
            }

            // ponytail: RTCommon.hlsl::GetIndices reads one contiguous indexOffset slice in m_buffer; when
            // a mesh has non-contiguous root clusters or no cluster hierarchy (e.g. large AlphaBlend foliage),
            // fall back to its coarsest discrete LOD in m_buffer (upgrade: pack non-contiguous root indices).
            if (TryResolveCoarsestLodSlice(ctx, mesh, proxy))
                return proxy;

            return base;
        }
    } // namespace

    size_t Scene::RTInstanceDescSize() const
    {
        if (IsVulkanSceneRayTracing())
            return sizeof(vk::AccelerationStructureInstanceKHR);
#if defined(PE_WIN32)
        if (IsDx12SceneRayTracing())
            return sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
#endif
        return sizeof(vk::AccelerationStructureInstanceKHR);
    }

    Buffer *Scene::CreateRTInstanceBuffer(const std::string &name) const
    {
        return Buffer::Create({
            .size = std::max<size_t>(1, m_rtInstanceCount) * RTInstanceDescSize(),
            .usage = PE_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_KHR |
                     PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS |
                     PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
            .name = name,
        });
    }

    void Scene::RetireTLASUpdateInstanceBuffers()
    {
        for (Buffer *&buffer : m_tlasUpdateInstanceBuffers)
        {
            if (!buffer)
                continue;
            RHII.AddToDeletionQueue([b = buffer]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });
            buffer = nullptr;
        }
        m_tlasUpdateInstanceBuffers.clear();
    }

    void Scene::SetRTHitModules(const OpenPBRHitSet &set)
    {
        if (set == m_rtHitModules)
            return;

        m_rtHitModules = set;
        m_tlasMasksDirty = true;
    }

    void Scene::SetOpenPBRForwardRaster(bool active, bool traceTransmission)
    {
        if (active == m_openpbrForwardRaster && traceTransmission == m_openpbrTraceTransmission)
            return;

        m_openpbrForwardRaster = active;
        m_openpbrTraceTransmission = traceTransmission;
        m_tlasMasksDirty = true;
    }

    bool Scene::WriteRTInstances(Buffer *buffer)
    {
        if (!buffer || m_rtInstances.empty())
            return false;

        m_hasHybridInstances = false;
        auto *fallbackBlas = m_rtInstances.front().blas;

        buffer->Map();
        std::memset(buffer->Data(), 0, std::min(buffer->Size(), m_rtInstances.size() * RTInstanceDescSize()));
        auto *vkInstances = IsVulkanSceneRayTracing()
                                ? static_cast<vk::AccelerationStructureInstanceKHR *>(buffer->Data())
                                : nullptr;
#if defined(PE_WIN32)
        auto *dxInstances = IsDx12SceneRayTracing()
                                ? static_cast<D3D12_RAYTRACING_INSTANCE_DESC *>(buffer->Data())
                                : nullptr;
#endif

        for (size_t i = 0; i < m_rtInstances.size(); i++)
        {
            const RtInstanceRecord &record = m_rtInstances[i];
            if (record.meshIndex < 0 || record.meshIndex >= static_cast<int>(m_meshes.size()) ||
                record.nodeIndex >= GetNodeCount())
            {
                if (vkInstances)
                    WriteDisabledVulkanInstance(vkInstances[i], static_cast<uint32_t>(i),
                                                fallbackBlas->GetDeviceAddress());
#if defined(PE_WIN32)
                if (dxInstances)
                    WriteDisabledDx12Instance(dxInstances[i], static_cast<UINT>(i),
                                              fallbackBlas->GetDeviceAddress());
#endif
                continue;
            }

            const Mesh &mesh = m_meshes[record.meshIndex];
            const bool isTransparent = RtTransparent(mesh.renderType);
            const mat4 identity(1.0f);
            const mat4 &t = record.deformedOffset ? identity : m_nodeRuntime[record.nodeIndex].gpuData.worldMatrix;
            // set_visible(false) keeps the instance (no rebuild); mask 0 makes every ray skip it.
            const bool hidden = m_nodeRuntime[record.nodeIndex].gpuData.renderVisible == 0u;
            const bool tracedGlass = m_openpbrTraceTransmission && mesh.renderType == RenderType::Transmission;
            const bool forwardRaster = m_openpbrForwardRaster && MeshUsesOpenPBRForward(mesh) && !tracedGlass;
            const uint32_t visibleMask = forwardRaster ? 0x02u : (isTransparent ? 0x80u : 0x01u);
            const uint32_t mask = hidden ? 0x00u : visibleMask;
            m_hasHybridInstances |= (mask & 0x80u) != 0;
            const uint32_t hitGroup = RTHitGroup(mesh, m_rtHitModules);

            if (vkInstances)
            {
                vk::TransformMatrixKHR transformMatrix{};
                FillVulkanTransform(transformMatrix, t);
                vkInstances[i].transform = transformMatrix;
                vkInstances[i].instanceCustomIndex = static_cast<uint32_t>(i);
                vkInstances[i].mask = mask;
                vkInstances[i].instanceShaderBindingTableRecordOffset = hitGroup;
                vkInstances[i].flags = static_cast<VkGeometryInstanceFlagBitsKHR>(
                    vk::GeometryInstanceFlagBitsKHR::eTriangleFacingCullDisable);
                vkInstances[i].accelerationStructureReference = record.blas->GetDeviceAddress();
            }
#if defined(PE_WIN32)
            if (dxInstances)
            {
                FillDx12Transform(dxInstances[i].Transform, t);
                dxInstances[i].InstanceID = static_cast<UINT>(i);
                dxInstances[i].InstanceMask = mask;
                dxInstances[i].InstanceContributionToHitGroupIndex = hitGroup;
                dxInstances[i].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
                dxInstances[i].AccelerationStructure = record.blas->GetDeviceAddress();
            }
#endif
        }

        buffer->Flush();
        buffer->Unmap();
        return true;
    }

    void Scene::BuildAllBLASes(CommandBuffer *cmd)
    {
        if (!SupportsSceneRayTracing())
            return;

        // Cleanup old BLAS resources
        RetireSkinBlases();
        for (auto *blas : m_blases)
            RHII.AddToDeletionQueue([blas]()
                                    { AccelerationStructure *b = blas; AccelerationStructure::Destroy(b); });
        m_blases.clear();
        m_blasByMesh.clear();
        m_blasTransparent.clear();

        RHII.AddToDeletionQueue([b = m_blasMergedBuffer]()
                                { Buffer *buf = b; Buffer::Destroy(buf); });
        m_blasMergedBuffer = nullptr;

        RHII.AddToDeletionQueue([b = m_scratchBuffer]()
                                { Buffer *buf = b; Buffer::Destroy(buf); });
        m_scratchBuffer = nullptr;

        if (!GetBuffer())
            return;
        if (m_meshCount == 0)
            return;

        uint64_t bufferAddress = GetBuffer()->GetDeviceAddress();

        // --- Pass 1: Calculate BLAS sizes ---
        static constexpr uint64_t kBlasBufferAlignment = 256;
        uint64_t totalBlasSize = 0;
        uint64_t maxScratchSize = 0;

        struct BlasBuildReq
        {
            vk::AccelerationStructureGeometryKHR geometry;
            vk::AccelerationStructureBuildRangeInfoKHR range;
            vk::AccelerationStructureBuildSizesInfoKHR sizeInfo;
#if defined(PE_WIN32)
            Dx12RtTriangleGeometry dxGeometry;
#endif
            uint64_t resultSize = 0;
            int meshIndex;
            AccelerationStructure *createdBlas = nullptr;
        };
        std::vector<BlasBuildReq> buildReqs;
        buildReqs.reserve(m_meshes.size());

        static constexpr PeAccelerationStructureBuildFlags kBlasFlags =
            PE_ACCELERATION_STRUCTURE_BUILD_PREFER_FAST_TRACE;

        bool hasSkeleton = GetMaxJointCount() > 0;

        // Sprite quads never enter the TLAS (BuildTLASFromInstances skips the sprite mesh slot), so
        // their private per-sprite geometry gets no BLAS either: 2000 sprites otherwise cost 2000
        // BLAS builds on every geometry upload.
        std::vector<bool> spriteMesh(m_meshes.size(), false);
        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            const NodeSpriteComponent *sprite = m_nodeComponentCache[i].sprite;
            if (!sprite)
                continue;
            const auto &refs = m_nodeComponentCache[i].meshRefs->meshRefs;
            if (sprite->meshSlot >= 0 && sprite->meshSlot < static_cast<int>(refs.size()) &&
                IsValidMeshIndex(refs[sprite->meshSlot]))
                spriteMesh[refs[sprite->meshSlot]] = true;
        }

        // Meshes over the same vertex/resolved-index ranges with the same opacity class (shared
        // primitive geometry) get one BLAS; the duplicates alias it in m_blasByMesh after the build loop.
        std::map<std::tuple<uint32_t, uint32_t, uint64_t, uint32_t, bool>, int> firstMeshByGeometry;
        std::vector<std::pair<int, int>> blasAliases; // (duplicate mesh, first mesh)

        const BlasProxyContext proxyCtx{
            .clustersEnabled = m_clustersEnabled,
            .streaming = m_clusterStreaming.get(),
            .uploadedOrdinaryIndexCount = m_uploadedOrdinaryIndexCount,
            .indicesCount = m_indicesCount,
            .clusters = m_clusterStore,
            .pageRefs = m_clusterPageRefStore,
            .streamedClusterVertices = m_meshClusterStreamedVertices,
        };
        std::vector<std::pair<uint64_t, uint32_t>> scratchSlices;
        uint64_t totalBaseTris = 0;
        uint64_t totalProxyTris = 0;
        size_t clusterProxyCount = 0;
        size_t lodFallbackCount = 0;

        for (int meshIndex = 0; meshIndex < static_cast<int>(m_meshes.size()); meshIndex++)
        {
            const Mesh &mesh = m_meshes[meshIndex];
            if (!mesh.live || mesh.indexCount == 0 || mesh.renderType == RenderType::Lines ||
                mesh.renderType == RenderType::SpriteOutline || mesh.renderType == RenderType::Additive ||
                mesh.renderType == RenderType::UnlitAlpha || spriteMesh[meshIndex])
                continue;
            if (hasSkeleton && mesh.skinned)
                continue;

            BlasBuildReq req{};
            req.meshIndex = meshIndex;

            const BlasIndexSlice slice = ResolveBlasIndexSlice(proxyCtx, meshIndex, mesh, scratchSlices);
            const bool isTransparent = RtTransparent(mesh.renderType);
            const auto geometryKey = std::make_tuple(mesh.vertexOffset,
                                                     mesh.vertexCount,
                                                     slice.indexByteOffset,
                                                     slice.indexCount,
                                                     isTransparent);
            if (auto [firstIt, inserted] = firstMeshByGeometry.emplace(geometryKey, meshIndex); !inserted)
            {
                blasAliases.emplace_back(meshIndex, firstIt->second);
                continue;
            }

            totalBaseTris += mesh.indexCount / 3u;
            totalProxyTris += slice.indexCount / 3u;
            if (slice.kind == BlasProxyKind::ClusterRoot)
                ++clusterProxyCount;
            else if (slice.kind == BlasProxyKind::LodFallback)
                ++lodFallbackCount;

#if defined(PE_VULKAN)
            if (IsVulkanSceneRayTracing())
            {
                req.geometry.geometryType = vk::GeometryTypeKHR::eTriangles;
                req.geometry.geometry.triangles.vertexFormat = vk::Format::eR32G32B32Sfloat;
                req.geometry.geometry.triangles.vertexData.deviceAddress =
                    bufferAddress + m_verticesOffset + mesh.vertexOffset * sizeof(Vertex);
                req.geometry.geometry.triangles.vertexStride = sizeof(Vertex);
                req.geometry.geometry.triangles.maxVertex = mesh.vertexCount ? mesh.vertexCount - 1 : 0;
                req.geometry.geometry.triangles.indexType = vk::IndexType::eUint32;
                req.geometry.geometry.triangles.indexData.deviceAddress = bufferAddress + slice.indexByteOffset;
                req.geometry.flags = isTransparent
                                         ? vk::GeometryFlagBitsKHR::eNoDuplicateAnyHitInvocation
                                         : vk::GeometryFlagBitsKHR::eOpaque;

                req.range.primitiveCount = slice.indexCount / 3u;
                req.range.primitiveOffset = 0;
                req.range.firstVertex = 0;
                req.range.transformOffset = 0;

                req.sizeInfo = GetVulkanAccelerationStructureBuildSizes(
                    {req.geometry},
                    {req.range.primitiveCount},
                    vk::AccelerationStructureTypeKHR::eBottomLevel,
                    kBlasFlags,
                    vk::AccelerationStructureBuildTypeKHR::eDevice);

                req.resultSize = req.sizeInfo.accelerationStructureSize;
                maxScratchSize = std::max<uint64_t>(maxScratchSize, req.sizeInfo.buildScratchSize);
            }
#endif

#if defined(PE_WIN32)
            if (IsDx12SceneRayTracing())
            {
                req.dxGeometry.vertexAddress = bufferAddress + m_verticesOffset + mesh.vertexOffset * sizeof(Vertex);
                req.dxGeometry.vertexCount = mesh.vertexCount;
                req.dxGeometry.vertexStride = sizeof(Vertex);
                req.dxGeometry.vertexFormat = PE_FORMAT_R32G32B32_SFLOAT;
                req.dxGeometry.indexAddress = bufferAddress + slice.indexByteOffset;
                req.dxGeometry.indexCount = slice.indexCount;
                req.dxGeometry.indexType = PE_INDEX_TYPE_UINT32;
                req.dxGeometry.opaque = !isTransparent;

                Dx12RtPrebuildInfo sizeInfo = GetDx12BlasPrebuildInfo({req.dxGeometry}, kBlasFlags);
                req.resultSize = sizeInfo.resultDataMaxSize;
                maxScratchSize = std::max<uint64_t>(maxScratchSize, sizeInfo.buildScratchSize);
            }
#endif

            PE_ERROR_IF(req.resultSize == 0, "Scene::BuildAllBLASes: mesh %d produced zero BLAS size", meshIndex);
            totalBlasSize = RHII.Align(totalBlasSize, kBlasBufferAlignment) + req.resultSize;
            buildReqs.push_back(req);
        }

        if (buildReqs.empty())
            return;

        const uint64_t scratchAlign = GetSceneRtScratchAlignment();

        m_blasMergedBuffer = Buffer::Create({
            .size = RHII.Align(totalBlasSize, kBlasBufferAlignment),
            .usage = PE_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_KHR | PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "BLAS_Merged_Buffer",
        });

        m_scratchBuffer = Buffer::Create({
            .size = RHII.Align(maxScratchSize, scratchAlign),
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "AS_Scratch_Buffer",
        });

        // --- Pass 2: Build BLASes ---
        MemoryBarrierInfo barrier{};
        barrier.srcStageMask = PE_STAGE_TRANSFER;
        barrier.srcAccessMask = PE_ACCESS_TRANSFER_WRITE;
        barrier.dstStageMask = PE_STAGE_ACCELERATION_STRUCTURE_BUILD_KHR |
                               PE_STAGE_TRANSFER;
        barrier.dstAccessMask = PE_ACCESS_ACCELERATION_STRUCTURE_READ_KHR |
                                PE_ACCESS_SHADER_READ | PE_ACCESS_TRANSFER_READ;
        cmd->MemoryBarrier(barrier);

#if defined(PE_WIN32)
        if (IsDx12SceneRayTracing())
        {
            BufferBarrierInfo geometryBarrier{};
            geometryBarrier.buffer = GetBuffer();
            geometryBarrier.stageMask = PE_STAGE_ACCELERATION_STRUCTURE_BUILD_KHR;
            geometryBarrier.accessMask = PE_ACCESS_ACCELERATION_STRUCTURE_READ_KHR;
            cmd->BufferBarrier(geometryBarrier);

            BufferBarrierInfo scratchBarrier{};
            scratchBarrier.buffer = m_scratchBuffer;
            scratchBarrier.stageMask = PE_STAGE_ACCELERATION_STRUCTURE_BUILD_KHR;
            scratchBarrier.accessMask = PE_ACCESS_SHADER_WRITE | PE_ACCESS_SHADER_STORAGE_WRITE;
            cmd->BufferBarrier(scratchBarrier);
        }
#endif

        uint64_t currentOffset = 0;
        for (auto &req : buildReqs)
        {
            currentOffset = RHII.Align(currentOffset, kBlasBufferAlignment);

            std::string name = "BLAS_mesh" + std::to_string(req.meshIndex);
            req.createdBlas = new AccelerationStructure(name, m_blasMergedBuffer, currentOffset);
#if defined(PE_VULKAN)
            if (IsVulkanSceneRayTracing())
            {
                BuildVulkanBLAS(req.createdBlas, cmd, {req.geometry}, {req.range}, {req.range.primitiveCount},
                                kBlasFlags, m_scratchBuffer->GetDeviceAddress());
            }
#endif
#if defined(PE_WIN32)
            else if (IsDx12SceneRayTracing())
            {
                BuildDx12BLAS(req.createdBlas, cmd, {req.dxGeometry}, kBlasFlags, m_scratchBuffer->GetDeviceAddress());
            }
#endif
            m_blases.push_back(req.createdBlas);
            m_blasByMesh[req.meshIndex] = req.createdBlas;
            m_blasTransparent[req.meshIndex] = RtTransparent(m_meshes[req.meshIndex].renderType);

            currentOffset += req.resultSize;
        }
        for (const auto &[duplicate, first] : blasAliases)
        {
            m_blasByMesh[duplicate] = m_blasByMesh[first];
            m_blasTransparent[duplicate] = m_blasTransparent[first];
        }

        if (proxyCtx.clustersEnabled)
        {
            PE_INFO("Scene::BuildAllBLASes: %zu BLASes (%zu cluster-proxy, %zu lod-proxy), %llu -> %llu tris",
                    buildReqs.size(),
                    clusterProxyCount,
                    lodFallbackCount,
                    static_cast<unsigned long long>(totalBaseTris),
                    static_cast<unsigned long long>(totalProxyTris));
        }
    }

    // A render-type change can move a mesh out of the opacity class its BLAS was built in (Lua set_render_type, the
    // MaterialX transmission switch); its any-hit only runs, or stops running, once the BLASes are rebuilt.
    bool Scene::BlasOpacityStale() const
    {
        for (const auto &[meshIndex, transparent] : m_blasTransparent)
        {
            if (IsValidMeshIndex(meshIndex) && RtTransparent(m_meshes[meshIndex].renderType) != transparent)
                return true;
        }

        return false;
    }

    void Scene::AliasOrDirtyBlas(int meshIndex, int sourceMeshIndex)
    {
        if (!RHII.GetCaps().rayTracing || meshIndex < 0)
            return;
        // A geometry-sharing copy traces through the source mesh's BLAS as long as both sit in the
        // same opacity class (the BLAS bakes opaque vs any-hit); otherwise fall back to a full rebuild.
        auto blasIt = m_blasByMesh.find(sourceMeshIndex);
        if (blasIt != m_blasByMesh.end() && IsValidMeshIndex(sourceMeshIndex) &&
            RtTransparent(m_meshes[sourceMeshIndex].renderType) == RtTransparent(m_meshes[meshIndex].renderType))
        {
            m_blasByMesh[meshIndex] = blasIt->second;
            m_blasTransparent[meshIndex] = m_blasTransparent[sourceMeshIndex];
        }
        else
            m_blasDirty = true;
    }

    namespace
    {
        constexpr PeAccelerationStructureBuildFlags kSkinFlags =
            PE_ACCELERATION_STRUCTURE_BUILD_ALLOW_UPDATE | PE_ACCELERATION_STRUCTURE_BUILD_PREFER_FAST_TRACE;

        struct SkinTriangles
        {
            uint64_t vertices;
            uint32_t stride;
            uint64_t indices;
            const Mesh &mesh;

#if defined(PE_VULKAN)
            vk::AccelerationStructureGeometryKHR Vulkan() const
            {
                vk::AccelerationStructureGeometryKHR geometry{};
                geometry.geometryType = vk::GeometryTypeKHR::eTriangles;
                geometry.flags = RtTransparent(mesh.renderType)
                                     ? vk::GeometryFlagBitsKHR::eNoDuplicateAnyHitInvocation
                                     : vk::GeometryFlagBitsKHR::eOpaque;
                auto &triangles = geometry.geometry.triangles;
                triangles.vertexFormat = vk::Format::eR32G32B32Sfloat;
                triangles.vertexData.deviceAddress = vertices;
                triangles.vertexStride = stride;
                triangles.maxVertex = mesh.vertexCount - 1;
                triangles.indexType = vk::IndexType::eUint32;
                triangles.indexData.deviceAddress = indices;
                return geometry;
            }
#endif
#if defined(PE_WIN32)
            Dx12RtTriangleGeometry Dx12() const
            {
                Dx12RtTriangleGeometry geometry{};
                geometry.vertexAddress = vertices;
                geometry.vertexCount = mesh.vertexCount;
                geometry.vertexStride = stride;
                geometry.vertexFormat = PE_FORMAT_R32G32B32_SFLOAT;
                geometry.indexAddress = indices;
                geometry.indexCount = mesh.indexCount;
                geometry.indexType = PE_INDEX_TYPE_UINT32;
                geometry.opaque = !RtTransparent(mesh.renderType);
                return geometry;
            }
#endif

            uint64_t Size(uint64_t &scratch) const
            {
#if defined(PE_VULKAN)
                if (IsVulkanSceneRayTracing())
                {
                    const auto sizes = GetVulkanAccelerationStructureBuildSizes(
                        {Vulkan()}, {mesh.indexCount / 3u}, vk::AccelerationStructureTypeKHR::eBottomLevel,
                        kSkinFlags, vk::AccelerationStructureBuildTypeKHR::eDevice);
                    scratch = std::max<uint64_t>({scratch, sizes.buildScratchSize, sizes.updateScratchSize});
                    return sizes.accelerationStructureSize;
                }
#endif
#if defined(PE_WIN32)
                if (IsDx12SceneRayTracing())
                {
                    const auto sizes = GetDx12BlasPrebuildInfo({Dx12()}, kSkinFlags);
                    scratch = std::max<uint64_t>({scratch, sizes.buildScratchSize, sizes.updateScratchSize});
                    return sizes.resultDataMaxSize;
                }
#endif
                return 0;
            }

            void Record(AccelerationStructure *blas, CommandBuffer *cmd, bool update, uint64_t scratch) const
            {
#if defined(PE_VULKAN)
                if (IsVulkanSceneRayTracing())
                {
                    vk::AccelerationStructureBuildRangeInfoKHR range{};
                    range.primitiveCount = mesh.indexCount / 3u;
                    if (update)
                        UpdateVulkanBLAS(blas, cmd, Vulkan(), range.primitiveCount, kSkinFlags, scratch);
                    else
                        BuildVulkanBLAS(blas, cmd, {Vulkan()}, {range}, {range.primitiveCount}, kSkinFlags, scratch);
                }
#endif
#if defined(PE_WIN32)
                if (IsDx12SceneRayTracing())
                {
                    if (update)
                        UpdateDx12BLAS(blas, cmd, Dx12(), kSkinFlags, scratch);
                    else
                        BuildDx12BLAS(blas, cmd, {Dx12()}, kSkinFlags, scratch);
                }
#endif
            }
        };
    } // namespace

    void Scene::RetireSkinBlases()
    {
        for (auto &skin : m_skinBlases)
        {
            RHII.AddToDeletionQueue([blas = skin.blas]() mutable
                                    { AccelerationStructure::Destroy(blas); });
        }
        m_skinBlases.clear();

        if (m_skinBlasBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_skinBlasBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_skinBlasBuffer = nullptr;
        }
        m_skinScratchSize = 0;
    }

    bool Scene::PrepareSkinBlases()
    {
        if (m_skinBlases.empty() && !m_openpbrSkinningJobCount)
            return false;

        std::vector<SkinBlas> skins;
        bool reuse = true;
        for (uint32_t i = 0; i < m_rtInstanceCount; ++i)
        {
            const auto &record = m_rtInstances[i];
            if (!record.deformedOffset)
                continue;

            const bool transparent = RtTransparent(m_meshes[record.meshIndex].renderType);
            const size_t slot = skins.size();
            if (slot >= m_skinBlases.size() || m_skinBlases[slot].mesh != record.meshIndex ||
                m_skinBlases[slot].transparent != transparent)
            {
                reuse = false;
            }
            skins.push_back({i, record.meshIndex, transparent, 0, nullptr});
        }

        if (reuse && skins.size() == m_skinBlases.size())
        {
            for (size_t i = 0; i < skins.size(); ++i)
            {
                m_skinBlases[i].instance = skins[i].instance;
                m_rtInstances[skins[i].instance].blas = m_skinBlases[i].blas;
            }
            return false;
        }

        RetireSkinBlases();
        if (skins.empty())
            return false;

        m_skinBlases = std::move(skins);
        AllocateSkinBlases();
        return true;
    }

    void Scene::AllocateSkinBlases()
    {
        uint64_t bytes = 0;
        for (auto &skin : m_skinBlases)
        {
            const auto &mesh = m_meshes[skin.mesh];
            PE_ERROR_IF(mesh.indexCount % 3 || uint64_t(mesh.indexOffset) + mesh.indexCount > m_indicesCount,
                        "Invalid RT skin triangle range");
            const uint64_t base = GetBuffer()->GetDeviceAddress();
            const uint64_t vertices = base + m_verticesOffset + mesh.vertexOffset * sizeof(Vertex);
            const SkinTriangles triangles{vertices, sizeof(Vertex), base + mesh.indexOffset * sizeof(uint32_t), mesh};
            const uint64_t size = triangles.Size(m_skinScratchSize);
            PE_ERROR_IF(!size, "Invalid RT skin BLAS size");
            skin.offset = RHII.Align(bytes, 256);
            bytes = skin.offset + size;
        }

        m_skinBlasBuffer = Buffer::Create({
            .size = RHII.Align(bytes, 256),
            .usage = PE_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_KHR | PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "Skin_BLAS_Buffer",
        });

        for (auto &skin : m_skinBlases)
        {
            skin.blas = new AccelerationStructure("Skin_BLAS", m_skinBlasBuffer, skin.offset);
            m_rtInstances[skin.instance].blas = skin.blas;
        }
    }

    void Scene::RecordSkinBlases(CommandBuffer *cmd, Buffer *pose)
    {
        const auto build = PE_STAGE_ACCELERATION_STRUCTURE_BUILD_KHR;
        MemoryBarrierInfo barrier{};
        barrier.srcStageMask = build | PE_STAGE_RAY_TRACING_SHADER_KHR | PE_STAGE_COMPUTE_SHADER | PE_STAGE_TRANSFER;
        barrier.srcAccessMask = PE_ACCESS_ACCELERATION_STRUCTURE_READ_KHR | PE_ACCESS_ACCELERATION_STRUCTURE_WRITE_KHR |
                                PE_ACCESS_SHADER_WRITE | PE_ACCESS_TRANSFER_WRITE;
        barrier.dstStageMask = build | PE_STAGE_RAY_TRACING_SHADER_KHR;
        barrier.dstAccessMask = PE_ACCESS_ACCELERATION_STRUCTURE_READ_KHR | PE_ACCESS_ACCELERATION_STRUCTURE_WRITE_KHR |
                                PE_ACCESS_SHADER_READ;
        cmd->MemoryBarrier(barrier);

        BufferBarrierInfo input{};
        input.stageMask = build | PE_STAGE_RAY_TRACING_SHADER_KHR;
        input.accessMask = PE_ACCESS_SHADER_READ;
        input.buffer = GetBuffer();
        cmd->BufferBarrier(input);
        if (pose)
        {
            input.buffer = pose;
            cmd->BufferBarrier(input);
        }

#if defined(PE_WIN32)
        if (IsDx12SceneRayTracing())
        {
            BufferBarrierInfo scratch{};
            scratch.buffer = m_scratchBuffer;
            scratch.stageMask = build;
            scratch.accessMask = PE_ACCESS_SHADER_WRITE | PE_ACCESS_SHADER_STORAGE_WRITE;
            cmd->BufferBarrier(scratch);
        }
#endif

        // Structural builds need valid BLAS addresses before skinning runs. The first trace
        // (including probes) always refits these bounds from this frame's world positions.
        const uint64_t base = GetBuffer()->GetDeviceAddress();
        for (const auto &skin : m_skinBlases)
        {
            const auto &record = m_rtInstances[skin.instance];
            const Mesh &mesh = m_meshes[skin.mesh];
            const uint64_t vertices = pose ? pose->GetDeviceAddress() + record.deformedOffset + 32u
                                           : base + m_verticesOffset + mesh.vertexOffset * sizeof(Vertex);
            const uint32_t stride = pose ? 80u : sizeof(Vertex);
            SkinTriangles triangles{vertices, stride, base + mesh.indexOffset * sizeof(uint32_t), mesh};
            triangles.Record(skin.blas, cmd, pose != nullptr, m_refitScratchAddress);

            if (pose)
            {
                barrier.srcStageMask = build;
                barrier.srcAccessMask = PE_ACCESS_ACCELERATION_STRUCTURE_WRITE_KHR;
                cmd->MemoryBarrier(barrier);
            }
        }
    }

    void Scene::BuildTLASFromInstances(CommandBuffer *cmd)
    {
        if (!SupportsSceneRayTracing())
            return;
        m_giInputVersion++;

        // Cleanup old TLAS resources (keep BLAS — caller manages those)
        RHII.AddToDeletionQueue([t = m_tlas]()
                                { AccelerationStructure *as = t; AccelerationStructure::Destroy(as); });
        RHII.AddToDeletionQueue([b = m_instanceBuffer]()
                                { Buffer *buf = b; Buffer::Destroy(buf); });
        // Built with the TLAS below: an empty scene keeps none.
        RHII.AddToDeletionQueue([b = m_meshInfoBuffer]()
                                { Buffer *buf = b; Buffer::Destroy(buf); });
        m_tlas = nullptr;
        m_instanceBuffer = nullptr;
        m_meshInfoBuffer = nullptr;
        RetireTLASUpdateInstanceBuffers();
        m_rtInstances.clear();

        // --- Collect instances ---
        m_rtInstances.reserve(m_meshCount);

        m_tlasRefitFrame = UINT32_MAX;

        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            if (m_nodeRuntime[i].gpuPending || !IsNodeHierarchyEnabled(m_nodeIds[i]))
                continue;

            const auto &refs = m_nodeComponentCache[i].meshRefs->meshRefs;
            for (uint32_t slot = 0; slot < static_cast<uint32_t>(refs.size()); slot++)
            {
                int meshIdx = refs[slot];
                if (!IsValidMeshIndex(meshIdx))
                    continue;

                const auto &draws = m_nodeRuntime[i].meshRefIndirect;
                if (slot >= draws.size() || draws[slot] == UINT32_MAX)
                    continue;

                const auto *sprite = m_nodeComponentCache[i].sprite;
                if (sprite && sprite->meshSlot == static_cast<int>(slot))
                    continue;

                const uint32_t draw = draws[slot];
                const Mesh &mesh = m_meshes[meshIdx];
                if (mesh.skinned && m_nodeRuntime[i].gpuData.jointCount && mesh.vertexCount)
                {
                    const size_t header = (static_cast<size_t>(draw) + 1) * 4;
                    const auto &metadata = m_openpbrSkinningMetadata;
                    PE_ERROR_IF(metadata.empty() || draw >= metadata[0] || header + 2 >= metadata.size(),
                                "Missing RT skin draw %u", draw);
                    const uint32_t offset = metadata[header + 2];
                    const uint64_t end = offset + 80ull * mesh.vertexCount;
                    const bool wrongRange = metadata[header] != mesh.vertexOffset || metadata[header + 1] != mesh.vertexCount;
                    PE_ERROR_IF(wrongRange || offset < metadata.size() * sizeof(uint32_t) || end > m_openpbrSkinningBufferBytes,
                                "Invalid RT skin vertex range for draw %u", draw);
                    m_rtInstances.push_back({meshIdx, draw, i, slot, offset});
                }
                else if (auto it = m_blasByMesh.find(meshIdx); it != m_blasByMesh.end())
                {
                    m_rtInstances.push_back({meshIdx, draw, i, slot, 0, it->second});
                }
            }
        }

        m_rtInstanceCount = static_cast<uint32_t>(m_rtInstances.size());

        // Reset per-node RT instance index tracking
        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            auto &rt = m_nodeRuntime[i];
            const auto &refs = m_nodeComponentCache[i].meshRefs->meshRefs;
            rt.rtInstanceIndices.assign(refs.size(), -1);
        }

        const bool buildSkins = PrepareSkinBlases();
        if (!m_rtInstanceCount)
            return;

        // --- Build TLAS size info ---
        static constexpr PeAccelerationStructureBuildFlags kTlasFlags =
            PE_ACCELERATION_STRUCTURE_BUILD_PREFER_FAST_TRACE;

        uint64_t tlasScratch = 0;
#if defined(PE_VULKAN)
        if (IsVulkanSceneRayTracing())
        {
            vk::AccelerationStructureGeometryKHR tlasGeom{};
            tlasGeom.geometryType = vk::GeometryTypeKHR::eInstances;
            vk::AccelerationStructureGeometryInstancesDataKHR instData{};
            instData.arrayOfPointers = VK_FALSE;
            instData.data.deviceAddress = 0;
            tlasGeom.geometry.instances = instData;

            // Must include ALLOW_UPDATE here: UpdateTLASTransformations needs update scratch,
            // which can exceed build scratch on some hardware at high instance counts.
            auto tlasSizes = GetVulkanAccelerationStructureBuildSizes(
                {tlasGeom},
                {m_rtInstanceCount},
                vk::AccelerationStructureTypeKHR::eTopLevel,
                kTlasFlags | PE_ACCELERATION_STRUCTURE_BUILD_ALLOW_UPDATE,
                vk::AccelerationStructureBuildTypeKHR::eDevice);
            tlasScratch = std::max<uint64_t>(tlasSizes.buildScratchSize, tlasSizes.updateScratchSize);
        }
#endif
#if defined(PE_WIN32) // PE_WIN32 implies PE_VULKAN, so the else pairs with the Vulkan branch
        else if (IsDx12SceneRayTracing())
        {
            Dx12RtPrebuildInfo tlasSizes = GetDx12TlasPrebuildInfo(
                m_rtInstanceCount,
                kTlasFlags | PE_ACCELERATION_STRUCTURE_BUILD_ALLOW_UPDATE);
            tlasScratch = std::max<uint64_t>(tlasSizes.buildScratchSize, tlasSizes.updateScratchSize);
        }
#endif
        const uint64_t scratchAlign = GetSceneRtScratchAlignment();

        // Reallocate scratch buffer sized for TLAS (BLAS scratch was separate in BuildAllBLASes)
        RHII.AddToDeletionQueue([b = m_scratchBuffer]()
                                { Buffer *buf = b; Buffer::Destroy(buf); });
        m_scratchBuffer = Buffer::Create({
            .size = RHII.Align(std::max(tlasScratch, m_skinScratchSize), scratchAlign) + scratchAlign - 1,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "AS_Scratch_Buffer",
        });

        m_refitScratchAddress = RHII.Align(m_scratchBuffer->GetDeviceAddress(), scratchAlign);
        if (buildSkins)
            RecordSkinBlases(cmd, nullptr);

        // --- Build instance buffer ---
        m_instanceBuffer = CreateRTInstanceBuffer("TLAS_Instance_Buffer");
        for (size_t i = 0; i < m_rtInstances.size(); i++)
        {
            const RtInstanceRecord &record = m_rtInstances[i];
            m_nodeRuntime[record.nodeIndex].rtInstanceIndices[record.meshSlot] = static_cast<int>(i);
        }
        if (!WriteRTInstances(m_instanceBuffer))
            return;

        // --- Build TLAS ---
        m_tlas = AccelerationStructure::Create("TLAS", nullptr, 0);
        m_tlas->BuildTLAS(cmd, m_rtInstanceCount, m_instanceBuffer, kTlasFlags,
                          m_refitScratchAddress);

        // --- Build MeshInfoGPU Buffer ---
        struct MeshInfoGPU
        {
            uint32_t indexOffset;
            uint32_t vertexOffset;
            uint32_t deformedOffset;
            uint32_t renderType;
            uint32_t constantsIndex;
            int32_t textures[5];
        };

        m_meshInfoBuffer = Buffer::Create({
            .size = std::max((size_t)1, (size_t)m_rtInstanceCount) * sizeof(MeshInfoGPU),
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
            .name = "MeshInfo_Buffer",
        });

        m_meshInfoBuffer->Map();
        static_assert(sizeof(MeshInfoGPU) == 40);
        auto *meshInfosGPU = (MeshInfoGPU *)m_meshInfoBuffer->Data();

        const BlasProxyContext proxyCtx{
            .clustersEnabled = m_clustersEnabled,
            .streaming = m_clusterStreaming.get(),
            .uploadedOrdinaryIndexCount = m_uploadedOrdinaryIndexCount,
            .indicesCount = m_indicesCount,
            .clusters = m_clusterStore,
            .pageRefs = m_clusterPageRefStore,
            .streamedClusterVertices = m_meshClusterStreamedVertices,
        };
        std::vector<std::pair<uint64_t, uint32_t>> scratchSlices;

        for (size_t i = 0; i < m_rtInstances.size(); i++)
        {
            const RtInstanceRecord &record = m_rtInstances[i];
            auto &meshInfoGPU = meshInfosGPU[i];

            const Mesh &mesh = m_meshes[record.meshIndex];
            const MeshRuntime &meshRt = m_meshRuntimes[record.meshIndex];
            const BlasIndexSlice slice = ResolveBlasIndexSlice(proxyCtx, record.meshIndex, mesh, scratchSlices);

            meshInfoGPU.indexOffset = static_cast<uint32_t>(slice.indexByteOffset);
            meshInfoGPU.vertexOffset =
                static_cast<uint32_t>(m_verticesOffset) + mesh.vertexOffset * sizeof(Vertex);
            meshInfoGPU.deformedOffset = record.deformedOffset;
            meshInfoGPU.renderType = static_cast<uint32_t>(mesh.renderType);
            meshInfoGPU.constantsIndex = record.constantsIndex;

            for (int k = 0; k < 5; k++)
                meshInfoGPU.textures[k] = static_cast<int32_t>(meshRt.imageViewIndices[k]);
        }
        m_meshInfoBuffer->Flush();
        m_meshInfoBuffer->Unmap();
    }

    void Scene::BuildAccelerationStructures(CommandBuffer *cmd)
    {
        if (!SupportsSceneRayTracing())
            return;

        BuildAllBLASes(cmd);
        BuildTLASFromInstances(cmd);
    }

    void Scene::RebuildTLASOnly()
    {
        if (!SupportsSceneRayTracing())
            return;

        CommandBuffer *cmd = RHII.GetMainQueue()->AcquireCommandBuffer();
        cmd->Begin();

        MemoryBarrierInfo barrier{};
        barrier.srcStageMask = PE_STAGE_TRANSFER;
        barrier.srcAccessMask = PE_ACCESS_TRANSFER_WRITE;
        barrier.dstStageMask = PE_STAGE_ACCELERATION_STRUCTURE_BUILD_KHR;
        barrier.dstAccessMask = PE_ACCESS_ACCELERATION_STRUCTURE_READ_KHR;
        cmd->MemoryBarrier(barrier);

        BuildTLASFromInstances(cmd);

        cmd->End();
        RHII.GetMainQueue()->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        cmd->Return();
    }

    void Scene::UpdateTLASTransformations(CommandBuffer *cmd)
    {
        if (!SupportsSceneRayTracing())
            return;

        if (!m_tlas || !m_scratchBuffer || m_rtInstances.empty())
            return;

        if (m_skinBlases.empty() && m_nodesMoved.empty() && !m_tlasMasksDirty)
            return;

        // The GI probe pass and the hybrid ray-tracing pass both call this each frame: refit once.
        if (m_tlasRefitFrame == RHII.GetFrameCounter())
            return;

        // A camera or light move (no ray-traced geometry) lands in m_nodesMoved too, but must NOT trigger a
        // full instance-buffer rewrite + TLAS refit every frame. Only refit when a node that actually owns
        // RT instances moved — otherwise camera navigation pays an O(instances) CPU cost per frame for nothing.
        bool anyRtNodeMoved = false;
        for (NodeId *node : m_nodesMoved)
        {
            if (!node || node->index >= m_nodeIds.size() || m_nodeIds[node->index] != node)
                continue;
            for (int rtIdx : m_nodeRuntime[node->index].rtInstanceIndices)
            {
                if (rtIdx >= 0)
                {
                    anyRtNodeMoved = true;
                    break;
                }
            }
            if (anyRtNodeMoved)
                break;
        }
        if (m_skinBlases.empty() && !anyRtNodeMoved && !m_tlasMasksDirty)
            return;
        m_tlasRefitFrame = RHII.GetFrameCounter();
        // Dirty palettes invalidate probe history at upload, not on every stationary refit.
        if (anyRtNodeMoved || m_tlasMasksDirty)
            ++m_giInputVersion;
        m_tlasMasksDirty = false;

        const uint32_t frameCount = RHII.GetFrameSlotCount();
        if (frameCount == 0)
            return;

        if (m_tlasUpdateInstanceBuffers.size() != frameCount)
            m_tlasUpdateInstanceBuffers.resize(frameCount, nullptr);

        const uint32_t frame = RHII.GetFrameIndex();
        if (frame >= frameCount)
            return;

        Buffer *&instanceBuffer = m_tlasUpdateInstanceBuffers[frame];
        const size_t requiredSize = std::max<size_t>(1, m_rtInstanceCount) * RTInstanceDescSize();
        if (!instanceBuffer || instanceBuffer->Size() < requiredSize)
        {
            if (instanceBuffer)
                RHII.AddToDeletionQueue([b = instanceBuffer]()
                                        { Buffer *buf = b; Buffer::Destroy(buf); });
            instanceBuffer = CreateRTInstanceBuffer("TLAS_Update_Instance_Buffer_" + std::to_string(frame));
        }

        if (!WriteRTInstances(instanceBuffer))
            return;
        if (!m_skinBlases.empty())
        {
            Buffer *pose = GetOpenPBRSkinningBuffer(frame);
            PE_ERROR_IF(!pose || pose->Size() < m_openpbrSkinningBufferBytes, "Missing current RT skin buffer");
            RecordSkinBlases(cmd, pose);
        }

        m_tlas->UpdateTLAS(cmd, m_rtInstanceCount, instanceBuffer, m_refitScratchAddress);
    }
} // namespace pe
