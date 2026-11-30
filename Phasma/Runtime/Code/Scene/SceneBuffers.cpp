#include "Scene/Scene.h"
#include "Scene/HingeField.h"
#include "Scene/Material.h"
#include "Scene/OpenPBRMaterial.h"
#include "Scene/MaterialReflection.h"
#include "Scene/MeshConstants.h"
#include "Scene/ModelAsset.h"
#include "Scene/PassInfoAsset.h"
#include "Scene/SceneRuntimeHooks.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "API/Sampler.h"
#include "API/Vertex.h"
#include "Render/SceneRenderTargets.h"

#include <cstring>

namespace pe
{
    // Base colour (0) and emissive (4) hold colour: a linear-colour scene samples them through the sRGB view.
    static ImageView *MaterialSlotView(Image *image, int slot)
    {
        return (slot == 0 || slot == 4) && SceneUsesLinearColor() ? image->GetSrgbSRV() : image->GetSRV();
    }

    static bool IsRasterIndirectMesh(const Mesh &mesh)
    {
        return mesh.renderType != RenderType::Lines &&
               mesh.renderType != RenderType::SpriteOutline &&
               mesh.renderType != RenderType::Additive &&
               mesh.renderType != RenderType::UnlitAlpha;
    }

    static bool IsOpenPBRSkinningMesh(const Mesh &mesh, const NodeGpuData &node)
    {
        const bool opaque = mesh.renderType == RenderType::Opaque || mesh.renderType == RenderType::AlphaCut;
        return mesh.skinned && opaque && mesh.vertexCount > 0 && node.jointCount > 0;
    }

    static bool OpenPBRRecordsChanged(const Scene &scene)
    {
        for (uint32_t i = 0; i < scene.GetNodeCount(); ++i)
        {
            const NodeId *node = scene.GetNodeId(i);
            if (!scene.IsNodeHierarchyEnabled(node) || scene.GetNodeRuntime(node).gpuPending)
                continue;

            for (int meshIndex : scene.GetMeshRefs(node))
            {
                if (!scene.IsValidMeshIndex(meshIndex))
                    continue;

                const Mesh &mesh = scene.GetMesh(meshIndex);
                const MaterialInstance *instance = mesh.materialInstance;
                if (!instance || mesh.indexCount == 0)
                    continue;

                if (!MeshUsesOpenPBR(mesh) && !MeshUsesOpenPBRForward(mesh))
                {
                    if (instance->gpuOpenPBRModule != UINT32_MAX)
                        return true;

                    continue;
                }

                const OpenPBRModule &module = *GetOpenPBRSource(*instance).module;
                if (instance->gpuOpenPBRModule != module.index ||
                    instance->gpuByteSize != kOpenPBRInputsOffset + module.layout.byteSize ||
                    instance->gpuByteOffset == UINT32_MAX)
                {
                    return true;
                }
            }
        }

        return false;
    }

    // Keep a GPU buffer across instance rebuilds while it still fits; otherwise retire it through the
    // deletion queue and create one at the requested size. Steady-state spawns allocate nothing.
    static Buffer *EnsureBuffer(Buffer *buffer, const BufferDesc &desc)
    {
        if (buffer && buffer->Size() >= desc.size)
            return buffer;
        if (buffer)
            RHII.AddToDeletionQueue([b = buffer]()
                                    { Buffer *old = b; Buffer::Destroy(old); });
        return Buffer::Create(desc);
    }

    // One buffer per swapchain image: rebuilt on an image-count change, else each element is kept
    // while it fits.
    static void EnsureBufferRing(std::vector<Buffer *> &ring, uint32_t count, const std::string &name, size_t size,
                                 PeBufferUsageFlags usage, PeMemoryUsage memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED)
    {
        if (ring.size() != count)
        {
            for (Buffer *buffer : ring)
                if (buffer)
                    RHII.AddToDeletionQueue([b = buffer]()
                                            { Buffer *old = b; Buffer::Destroy(old); });
            ring.assign(count, nullptr);
        }
        for (uint32_t i = 0; i < count; ++i)
            ring[i] = EnsureBuffer(ring[i], {.size = size, .usage = usage, .memoryUsage = memoryUsage, .name = name + std::to_string(i)});
    }

    static size_t RoundUpPow2(size_t value)
    {
        size_t p = 1;
        while (p < value)
            p <<= 1;
        return p;
    }

    // A node counts as selected when it, or any ancestor, is selected. Selection is otherwise a
    // strict per-node test, so selecting a model root outlined nothing and selecting a parent whose
    // detail meshes hang off child nodes outlined only the parent's own mesh.
    bool Scene::IsSelectedInHierarchy(const NodeId *node) const
    {
        for (const NodeId *n = node; n; n = GetParent(n))
        {
            if (IsSceneNodeSelected(n))
                return true;
        }
        return false;
    }

    bool Scene::HasSelectedRenderableMeshes() const
    {
        if (m_meshSelectionClean || !HasSceneSelection())
            return false;

        return !SceneUsesWebProfile() || !m_webDraws[4].empty();
    }

    void Scene::UpdateMeshSelectionFlags()
    {
        // Bucket 4 is the mask's list of per-instance slots, refreshed together with the native selection flags.
        auto &webSelected = m_webDraws[4];
        webSelected.clear();
        if (!m_meshConstants || m_meshCount == 0)
        {
            m_meshSelectionClean = true;
            return;
        }

        const bool hasSelection = HasSceneSelection();
        if (m_meshSelectionClean && !hasSelection)
            return;

        // In-place rewrite of the editorFlags field for every mesh, in the SAME iteration order
        // CreateMeshConstants uses (so per-mesh offsets line up). Lets selection changes reach the
        // GPU selected bucket each frame without a full geometry rebuild. Vulkan reads m_meshConstants
        // directly; DX12 reads the m_meshConstantsDevice mirror, republished below when selection changes.
        size_t offset = 0;
        uint32_t meshOrdinal = 0;
        uint64_t selectionSignature = 0; // XOR of a per-ordinal hash for each SELECTED mesh
        const bool web = hasSelection && SceneUsesWebProfile();
        bool anySelected = false;
        m_meshConstants->Map();

        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            const auto &node = m_nodeRuntime[i];
            if (node.gpuPending || !IsNodeHierarchyEnabled(m_nodeIds[i]))
                continue;

            const auto &refs = m_nodeComponentCache[i].meshRefs->meshRefs;
            const bool selected = hasSelection && !refs.empty() && IsSelectedInHierarchy(m_nodeIds[i]);
            for (size_t ref = 0; ref < refs.size(); ref++)
            {
                const int meshIdx = refs[ref];
                if (!IsValidMeshIndex(meshIdx))
                    continue;

                const Mesh &mesh = m_meshes[meshIdx];
                if (!IsRasterIndirectMesh(mesh) || mesh.indexCount == 0)
                    continue;

                uint32_t flags = 0;
                if (selected)
                {
                    anySelected = true;
                    flags |= 1u;

                    // Terrain isn't drawn on the web. The cull writes all other raster instances at their own slots.
                    if (web && node.gpuData.renderVisible && !(mesh.material && mesh.material->terrain) &&
                        ref < node.meshRefIndirect.size())
                    {
                        const uint32_t slot = node.meshRefIndirect[ref];
                        if (slot != UINT32_MAX)
                            webSelected.push_back({slot, nullptr, 0.f});
                    }

                    // splitmix64 of the ordinal. XOR-accumulating distinct terms flips the signature
                    // whenever any single mesh's selected state toggles (no collision on add/remove).
                    uint64_t h = meshOrdinal + 1u;
                    h ^= h >> 30;
                    h *= 0xbf58476d1ce4e5b9ull;
                    h ^= h >> 27;
                    h *= 0x94d049bb133111ebull;
                    h ^= h >> 31;
                    selectionSignature ^= h;
                }
                if (mesh.material && mesh.material->doubleSided)
                    flags |= 2u;
                if (mesh.material && !mesh.material->castShadows)
                    flags |= 256u; // no shadow (ShadowsVS PeSkipsShadowCaster)
                if (mesh.material && mesh.material->cutaway)
                    flags |= 512u; // the cutaway opens it (Common/Cutaway.hlsl)
                if (mesh.material && mesh.material->terrain)
                    flags |= 16u; // dedicated terrain triplanar pipeline (cull bucket 8)
                if (MeshUsesOpenPBR(mesh))
                    flags |= 32u; // MaterialX material: the material passes shade its visibility pixels
                if (MeshUsesOpenPBRForward(mesh))
                    flags |= 128u; // MaterialX alpha-blend/transmission: the forward pass shades it while OpenPBR is on
                if (IsOpenPBRSkinningMesh(mesh, m_nodeRuntime[i].gpuData))
                    flags |= 64u;

                BufferRange range{};
                range.data = &flags;
                range.offset = offset + offsetof(Mesh_Constants, editorFlags);
                range.size = sizeof(flags);
                m_meshConstants->Copy(1, &range, true);

                offset += sizeof(Mesh_Constants);
                ++meshOrdinal;
            }
        }

        m_meshConstants->Flush(offset, 0);
        m_meshConstants->Unmap();
        m_meshSelectionClean = !anySelected;

        // DX12: the cull pass reads m_meshConstantsDevice (a GPU-cached mirror), so the host writes
        // above are invisible to it — without this the selected bucket keeps whatever was baked at the
        // last geometry rebuild, so the outline stays on the previously selected mesh. Republish the
        // mirror ONLY when the selected set changed: this runs every frame and a per-frame device
        // copy+wait would stall the cull hot path.
        // mirror ONLY when the selected set changed, and through the frame command buffer
        // (RecordPendingInstanceUploads) rather than a Submit+Wait on the cull hot path.
        if (m_meshConstantsDevice && offset > 0 && selectionSignature != m_meshSelectionMirrorSignature)
        {
            m_meshSelectionMirrorSignature = selectionSignature;
            m_pendingMeshConstantsMirror = true;
            m_meshConstantsMirrorBegin = 0;
            m_meshConstantsMirrorEnd = SIZE_MAX;
        }
    }

    void Scene::UploadBuffers(CommandBuffer *cmd)
    {
        UpdateClusterGeometry();
        // Geometry and painted weights may have changed since the previous upload.
        for (auto &runtime : m_meshRuntimes)
            runtime.skinBounds.joints.clear();
        for (NodeId *node : m_nodeIds)
            if (NodeHasSkinnedMesh(node))
                MarkNodeDirty(node);
        DestroyBuffers();
        CreateGeometryBuffer();
        CopyIndices(cmd);
        CopyVertices(cmd);
        CreateStorageBuffers();
        MarkUniformsDirty();
        CreateIndirectBuffers(cmd);

        // Primitive-only scenes never load a model, so nothing has created the fallback textures that material
        // sets bind for empty slots yet.
        ModelAsset::GetDefaultResources(cmd);
        UpdateImageViews();
        CreateMaterialTable();
        CreateMeshConstants(cmd);
        RecordPendingInstanceUploads(cmd);

        MemoryBarrierInfo geometryUploadBarrier{};
        geometryUploadBarrier.srcStageMask = PE_STAGE_TRANSFER;
        geometryUploadBarrier.srcAccessMask = PE_ACCESS_TRANSFER_WRITE;
        geometryUploadBarrier.dstStageMask = PE_STAGE_VERTEX_INPUT;
        geometryUploadBarrier.dstAccessMask = PE_ACCESS_INDEX_READ | PE_ACCESS_VERTEX_ATTRIBUTE_READ;
        cmd->MemoryBarrier(geometryUploadBarrier);

        // Geometry buffer was recreated — existing BLAS handles are invalid.
        // Mark dirty so FlushPendingGpuWork rebuilds acceleration structures.
        if (RHII.GetCaps().rayTracing)
            m_blasDirty = true;
    }

    void Scene::CreateGeometryBuffer()
    {
        m_meshCount = 0;
        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            if (m_nodeRuntime[i].gpuPending || !IsNodeHierarchyEnabled(m_nodeIds[i]))
                continue;
            for (int meshIdx : m_nodeComponentCache[i].meshRefs->meshRefs)
            {
                if (IsValidMeshIndex(meshIdx) &&
                    m_meshes[meshIdx].indexCount > 0 &&
                    IsRasterIndirectMesh(m_meshes[meshIdx]))
                {
                    m_meshCount++;
                }
            }
        }

        PE_ERROR_IF(m_indexStore.size() + m_clusterIndexStore.size() > UINT32_MAX, "Scene index capacity overflow");
        m_indicesCount = static_cast<uint32_t>(m_indexStore.size() + m_clusterIndexStore.size());
        m_verticesCount = static_cast<uint32_t>(m_vertexStore.size());
        m_positionsCount = static_cast<uint32_t>(m_positionUvStore.size());
        m_aabbVerticesCount = static_cast<uint32_t>(m_aabbVertexStore.size());

        m_aabbIndicesOffset = m_indicesCount * sizeof(uint32_t);
        m_verticesOffset = m_aabbIndicesOffset + s_aabbIndices.size() * sizeof(uint32_t);
        m_positionsOffset = m_verticesOffset + m_verticesCount * sizeof(Vertex);
        m_aabbVerticesOffset = m_positionsOffset + m_positionsCount * sizeof(PositionUvVertex);

        // TRANSFER_SRC: GeometryArena::ReserveArenaCapacity copies the existing geometry out of this
        // buffer into a larger one when it reserves arena headroom (SceneBuffers.cpp ReserveArenaCapacity).
        PeBufferUsageFlags geometryUsage = PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC |
                                           PE_BUFFER_USAGE_INDEX_BUFFER | PE_BUFFER_USAGE_VERTEX_BUFFER |
                                           PE_BUFFER_USAGE_STORAGE_BUFFER;
        if (RHII.GetCaps().rayTracing)
            geometryUsage |= PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS |
                             PE_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_KHR;

        m_buffer = Buffer::Create({
            .size = m_aabbVerticesOffset + sizeof(AabbVertex) * m_aabbVerticesCount,
            .usage = geometryUsage,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "combined_Geometry_buffer",
        });
    }

    void Scene::BindDrawIdBuffer(CommandBuffer *cmd) const
    {
        Buffer *ids = m_drawInstanceIds[RHII.GetFrameIndex()];
        PE_ERROR_IF(!ids, "Scene draw-ID buffer is not initialized");
        cmd->BindVertexBuffer(ids, 0, 1, 1);
    }

    void Scene::CopyIndices(CommandBuffer *cmd)
    {
        m_clusterBuffer = EnsureBuffer(m_clusterBuffer, {
                                                            .size = std::max(sizeof(GeometryClusterGPU), m_clusterStore.size() * sizeof(GeometryClusterGPU)),
                                                            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                                            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                                            .name = "ClusterGeometry",
                                                        });
        if (!m_clusterStore.empty())
        {
            auto clusters = m_clusterStore;
            for (auto &cluster : clusters)
                cluster.firstIndex += static_cast<uint32_t>(m_indexStore.size());
            cmd->CopyBufferStaged(m_clusterBuffer, clusters.data(), clusters.size() * sizeof(GeometryClusterGPU), 0);
            BufferBarrierInfo barrier{};
            barrier.buffer = m_clusterBuffer;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            cmd->BufferBarrier(barrier);
        }
        if (m_indicesCount > 0)
        {
            if (!m_indexStore.empty())
                cmd->CopyBufferStaged(m_buffer, m_indexStore.data(), m_indexStore.size() * sizeof(uint32_t), 0);
            if (!m_clusterIndexStore.empty())
                cmd->CopyBufferStaged(m_buffer, m_clusterIndexStore.data(), m_clusterIndexStore.size() * sizeof(uint32_t), m_indexStore.size() * sizeof(uint32_t));

            BufferBarrierInfo indexBarrierInfo{};
            indexBarrierInfo.buffer = m_buffer;
            indexBarrierInfo.stageMask = PE_STAGE_VERTEX_INPUT;
            indexBarrierInfo.accessMask = PE_ACCESS_INDEX_READ;
            indexBarrierInfo.size = m_indicesCount * sizeof(uint32_t);
            indexBarrierInfo.offset = 0;
            cmd->BufferBarrier(indexBarrierInfo);
        }

        cmd->CopyBufferStaged(m_buffer, s_aabbIndices.data(), s_aabbIndices.size() * sizeof(uint32_t), m_aabbIndicesOffset);

        if (s_aabbIndices.size() > 0)
        {
            BufferBarrierInfo aabbIndexBarrierInfo{};
            aabbIndexBarrierInfo.buffer = m_buffer;
            aabbIndexBarrierInfo.stageMask = PE_STAGE_VERTEX_INPUT;
            aabbIndexBarrierInfo.accessMask = PE_ACCESS_INDEX_READ;
            aabbIndexBarrierInfo.size = s_aabbIndices.size() * sizeof(uint32_t);
            aabbIndexBarrierInfo.offset = m_aabbIndicesOffset;
            cmd->BufferBarrier(aabbIndexBarrierInfo);
        }
    }

    void Scene::CopyVertices(CommandBuffer *cmd)
    {
        auto &gSettings = Settings::Get<SceneSettings>();
        auto &progress = gSettings.loading.current;
        auto &total = gSettings.loading.total;

        total = m_verticesCount + m_positionsCount + m_aabbVerticesCount;
        progress = 0;
        gSettings.loading.SetName("Uploading to GPU");

        if (m_verticesCount > 0)
        {
            cmd->CopyBufferStaged(m_buffer, m_vertexStore.data(), m_verticesCount * sizeof(Vertex), m_verticesOffset);
            progress += m_verticesCount;

            BufferBarrierInfo vertexBarrierInfo{};
            vertexBarrierInfo.buffer = m_buffer;
            vertexBarrierInfo.stageMask = PE_STAGE_VERTEX_INPUT;
            vertexBarrierInfo.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ;
            vertexBarrierInfo.size = m_verticesCount * sizeof(Vertex);
            vertexBarrierInfo.offset = m_verticesOffset;
            cmd->BufferBarrier(vertexBarrierInfo);
        }

        if (m_positionsCount > 0)
        {
            cmd->CopyBufferStaged(m_buffer, m_positionUvStore.data(), m_positionsCount * sizeof(PositionUvVertex), m_positionsOffset);
            progress += m_positionsCount;

            BufferBarrierInfo posVertexBarrierInfo{};
            posVertexBarrierInfo.buffer = m_buffer;
            posVertexBarrierInfo.stageMask = PE_STAGE_VERTEX_INPUT;
            posVertexBarrierInfo.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ;
            posVertexBarrierInfo.size = m_positionsCount * sizeof(PositionUvVertex);
            posVertexBarrierInfo.offset = m_positionsOffset;
            cmd->BufferBarrier(posVertexBarrierInfo);
        }

        if (m_aabbVerticesCount > 0)
        {
            cmd->CopyBufferStaged(m_buffer, m_aabbVertexStore.data(), m_aabbVerticesCount * sizeof(AabbVertex), m_aabbVerticesOffset);
            progress += m_aabbVerticesCount;

            BufferBarrierInfo aabbVertexBarrierInfo{};
            aabbVertexBarrierInfo.buffer = m_buffer;
            aabbVertexBarrierInfo.stageMask = PE_STAGE_VERTEX_INPUT;
            aabbVertexBarrierInfo.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ;
            aabbVertexBarrierInfo.size = m_aabbVerticesCount * sizeof(AabbVertex);
            aabbVertexBarrierInfo.offset = m_aabbVerticesOffset;
            cmd->BufferBarrier(aabbVertexBarrierInfo);
        }
    }

    void Scene::CreateStorageBuffers()
    {
        PE_PROFILE_SCOPE("Scene Storage Buffers");
        size_t storageSize = sizeof(PerFrameData);
        const int maxJointCount = GetMaxJointCount();

        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            m_nodeRuntime[i].hasUniformData = false;
            m_nodeRuntime[i].dataOffset = static_cast<size_t>(-1);
            m_nodeRuntime[i].gpuData.skinBoundsOffset = 0u;
            m_nodeRuntime[i].gpuData.jointCount = 0u;

            if (m_nodeRuntime[i].gpuPending || !IsNodeHierarchyEnabled(m_nodeIds[i]))
                continue;

            bool hasDrawable = false;
            for (int mr : m_nodeComponentCache[i].meshRefs->meshRefs)
            {
                if (IsValidMeshIndex(mr) && m_meshes[mr].indexCount > 0)
                {
                    hasDrawable = true;
                    break;
                }
            }
            if (!hasDrawable)
                continue;

            m_nodeRuntime[i].hasUniformData = true;
            m_nodeRuntime[i].dataOffset = storageSize;
            const bool skinned = NodeHasSkinnedMesh(m_nodeIds[i]);
            int jointCount = skinned ? GetJointCountForNode(m_nodeIds[i]) : 0;
            if (jointCount <= 0 && skinned)
                jointCount = maxJointCount;
            // The current pose, then the previous frame's (skinned motion vectors).
            m_nodeRuntime[i].gpuData.jointCount = static_cast<uint32_t>(std::max(jointCount, 0));
            size_t nodeDataSize = sizeof(NodeGpuData) + 2 * jointCount * sizeof(mat4);
            if (jointCount > 0)
            {
                m_nodeRuntime[i].gpuData.skinBoundsOffset = static_cast<uint32_t>(storageSize + nodeDataSize);
                nodeDataSize += sizeof(m_nodeRuntime[i].skinBoundsGpu);
            }
            storageSize += nodeDataSize;
        }

        if (m_storagesDevice.size() != m_storages.size())
            m_storagesDevice.resize(m_storages.size(), nullptr);

        const PeBufferUsageFlags storageUsage =
            PE_BUFFER_USAGE_STORAGE_BUFFER |
            (RHII.GetApi() == PE_GRAPHICS_API_DX12 ? PE_BUFFER_USAGE_TRANSFER_SRC : PE_BUFFER_USAGE_NONE);
        const bool useStorageDeviceMirror = RHII.GetApi() == PE_GRAPHICS_API_DX12;

        // Pow2 headroom so spawns that still fit reuse the ring in place: UpdateUniformData only ever
        // writes the current frame's copy, so no in-flight frame sees a half-written table.
        const size_t allocSize = RoundUpPow2(storageSize);
        for (uint32_t i = 0; i < m_storages.size(); i++)
        {
            // Per-node matrix table is CPU-written every frame and read by the GPU culling/depth/
            // GBuffer passes. Keep it device-local (ReBAR / DX12 GPU upload heap) so the culling
            // pass reads matrices from VRAM instead of paying a cold per-frame PCIe read of all N
            // matrices (the DX12 CullingPass cost driver vs Vulkan, which already lands it in BAR).
            const BufferDesc storageDesc{
                .size = allocSize,
                .usage = storageUsage,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE,
                .name = "storage_Geometry_buffer_" + std::to_string(i),
            };
            m_storages[i] = EnsureBuffer(m_storages[i], storageDesc);

            if (useStorageDeviceMirror)
            {
                // UploadDynamicUniforms copies the whole ring slot, so the mirror matches the source size.
                const BufferDesc mirrorDesc{
                    .size = m_storages[i]->Size(),
                    .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                    .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                    .name = "storageDevice_Geometry_buffer_" + std::to_string(i),
                };
                m_storagesDevice[i] = EnsureBuffer(m_storagesDevice[i], mirrorDesc);
            }
        }
    }

    void Scene::MarkUniformsDirty()
    {
        for (uint32_t i = 0; i < GetNodeCount(); i++)
            m_nodeRuntime[i].dirtyUniforms = 0xFF;
    }

    void Scene::CreateIndirectBuffers(CommandBuffer *cmd)
    {
        PE_PROFILE_SCOPE("Scene Indirect Buffers");
        m_openpbrSkinningMetadata.clear();
        m_openpbrSkinningJobCount = 0;
        m_openpbrSkinningJobsOffset = 0;
        m_openpbrSkinningVertexBytes = 0;
        m_openpbrSkinningBufferBytes = 0;
        uint32_t indirectCount = 0;
        std::vector<PeDrawIndexedIndirectCommand> &indirectCommands = m_pendingIndirectCommands;
        indirectCommands.clear();
        indirectCommands.reserve(m_meshCount);
        uint64_t drawCapacity = 0;

        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            const auto &refs = m_nodeComponentCache[i].meshRefs->meshRefs;
            m_nodeRuntime[i].meshRefIndirect.assign(refs.size(), UINT32_MAX);

            if (m_nodeRuntime[i].gpuPending || !IsNodeHierarchyEnabled(m_nodeIds[i]))
                continue;

            for (uint32_t slot = 0; slot < static_cast<uint32_t>(refs.size()); slot++)
            {
                int meshIdx = refs[slot];
                if (!IsValidMeshIndex(meshIdx))
                    continue;

                const Mesh &mesh = m_meshes[meshIdx];
                if (mesh.indexCount == 0 || !IsRasterIndirectMesh(mesh))
                    continue;

                m_nodeRuntime[i].meshRefIndirect[slot] = indirectCount;

                PeDrawIndexedIndirectCommand indirectCommand{};
                indirectCommand.indexCount = mesh.indexCount;
                indirectCommand.instanceCount = 1;
                indirectCommand.firstIndex = mesh.indexOffset;
                indirectCommand.vertexOffset = mesh.vertexOffset;
                indirectCommand.firstInstance = indirectCount;
                indirectCommands.push_back(indirectCommand);

                AddOpenPBRSkinningDraw(indirectCount, i, mesh);

                indirectCount++;
                drawCapacity += std::max(1u, mesh.clusterCount);
            }
        }

        PE_ERROR_IF(indirectCount != m_meshCount, "Scene::UploadBuffers: Indirect count mismatch!");

        FinishOpenPBRSkinningMetadata();

        m_indirectCapacity = 1;
        PE_ERROR_IF(drawCapacity > (1u << 29), "Cluster draw capacity exceeds the resident buffer limit");
        while (m_indirectCapacity < std::max<uint64_t>(1u, drawCapacity))
            m_indirectCapacity <<= 1;

        // Every buffer below is kept while it still fits (EnsureBuffer), so an instance-only rebuild
        // allocates nothing in the steady state. GPU content (indirect commands, visibility seed) is
        // recorded by RecordPendingInstanceUploads: with the caller's drained cmd on the geometry path,
        // else at the front of the next frame's command buffer.
        const uint32_t swapCount = RHII.GetSwapchainImageCount();
        const size_t indirectBytes = static_cast<size_t>(m_indirectCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        const PeBufferUsageFlags indirectUsage =
            PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST;
        const PeBufferUsageFlags counterUsage =
            PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST;

        // TRANSFER_SRC: ReserveArenaCapacity copies the existing draws out of this buffer when it
        // regrows for arena headroom (Vulkan validates copy-source usage; DX12 does not).
        const BufferDesc indirectAllDesc{
            .size = indirectBytes,
            .usage = PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_STORAGE_BUFFER |
                     PE_BUFFER_USAGE_VERTEX_BUFFER |
                     PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "indirect_Geometry_buffer_all",
        };
        m_indirectAll = EnsureBuffer(m_indirectAll, indirectAllDesc);
        m_pendingIndirectUpload = true;

        EnsureBufferRing(m_cullingCountersBuffers, swapCount, "culling_counters_",
                         10 * sizeof(uint32_t), counterUsage); // 9 buckets + instance-ID allocator
        CreateDrawInstanceBuffers();

        // LOD params UBO (CullingCS binding 16): refilled each frame from SceneSettings in UpdateLodUniforms.
        if (m_lodUniforms.size() != swapCount)
        {
            for (Buffer *buffer : m_lodUniforms)
                if (buffer)
                    RHII.AddToDeletionQueue([b = buffer]()
                                            { Buffer *old = b; Buffer::Destroy(old); });
            m_lodUniforms.assign(swapCount, nullptr);
        }
        for (uint32_t i = 0; i < swapCount; ++i)
        {
            if (m_lodUniforms[i])
                continue;
            m_lodUniforms[i] = Buffer::Create({
                .size = RHII.AlignUniform(sizeof(LodUBOData)),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "lod_params_uniform_" + std::to_string(i),
            });
            m_lodUniforms[i]->Map();
            m_lodUniforms[i]->Zero();
            m_lodUniforms[i]->Flush();
            m_lodUniforms[i]->Unmap();
        }

        EnsureBufferRing(m_indirectOpaqueSS, swapCount, "indirect_OpaqueSS_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectAlphaCutSS, swapCount, "indirect_AlphaCutSS_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectOpaqueDS, swapCount, "indirect_OpaqueDS_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectAlphaCutDS, swapCount, "indirect_AlphaCutDS_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectAlphaBlend, swapCount, "indirect_AlphaBlend_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectTransmission, swapCount, "indirect_Transmission_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectSelected, swapCount, "indirect_Selected_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectVoxels, swapCount, "indirect_Voxels_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectTerrain, swapCount, "indirect_Terrain_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowIndirectRegular, swapCount, "shadow_indirect_regular_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowIndirectVoxels, swapCount, "shadow_indirect_voxels_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowIndirectMask, swapCount, "shadow_indirect_mask_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowIndirectTint, swapCount, "shadow_indirect_tint_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowCullCounters, swapCount, "shadow_cull_counters_", 5 * sizeof(uint32_t), counterUsage);

        const size_t sortKeyBytes = static_cast<size_t>(m_indirectCapacity) * sizeof(float);
        EnsureBufferRing(m_sortKeysAlphaBlend, swapCount, "sortKeys_AlphaBlend_", sortKeyBytes,
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST);
        EnsureBufferRing(m_sortKeysTransmission, swapCount, "sortKeys_Transmission_", sortKeyBytes,
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST);

        // --- Two-phase Hi-Z occlusion (opaque-only A/B indirect sets + per-set counters + a
        // persistent per-draw visibility flag). Re-seeded on every draw-index rebuild (draw indices
        // are reassigned here, so stale bits are invalid).
        EnsureBufferRing(m_occCountersA, swapCount, "occ_countersA_", 10 * sizeof(uint32_t), counterUsage);
        EnsureBufferRing(m_occCountersB, swapCount, "occ_countersB_", 10 * sizeof(uint32_t), counterUsage);
        EnsureBufferRing(m_occOpaqueSSA, swapCount, "occ_OpaqueSSA_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_occAlphaCutSSA, swapCount, "occ_AlphaCutSSA_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_occOpaqueDSA, swapCount, "occ_OpaqueDSA_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_occAlphaCutDSA, swapCount, "occ_AlphaCutDSA_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_occOpaqueSSB, swapCount, "occ_OpaqueSSB_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_occAlphaCutSSB, swapCount, "occ_AlphaCutSSB_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_occOpaqueDSB, swapCount, "occ_OpaqueDSB_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_occAlphaCutDSB, swapCount, "occ_AlphaCutDSB_", indirectBytes, indirectUsage);

        // TRANSFER_SRC: ReserveArenaCapacity copies the live visibility bits out when it regrows.
        const BufferDesc visibilityDesc{
            .size = static_cast<size_t>(m_indirectCapacity) * sizeof(uint32_t),
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "occ_visibility",
        };
        m_visibility = EnsureBuffer(m_visibility, visibilityDesc);
        m_pendingVisibilitySeed = true;
        (void)cmd; // GPU copies are recorded by the caller through RecordPendingInstanceUploads
    }

    void Scene::AddOpenPBRSkinningDraw(uint32_t draw, uint32_t node, const Mesh &mesh)
    {
        if (!IsOpenPBRSkinningMesh(mesh, m_nodeRuntime[node].gpuData))
            return;

        PE_ERROR_IF(mesh.vertexOffset > m_vertexStore.size() ||
                        mesh.vertexCount > m_vertexStore.size() - mesh.vertexOffset,
                    "OpenPBR skinning source vertices exceed the geometry store");
        const uint64_t headerWords = (static_cast<uint64_t>(m_meshCount) + 1u) * 4u;
        const uint64_t vertexBytes = static_cast<uint64_t>(mesh.vertexCount) * 80u;
        const uint64_t chunks = (static_cast<uint64_t>(mesh.vertexCount) + 63u) / 64u;
        const uint64_t metadataWords = headerWords + (m_openpbrSkinningJobCount + chunks) * 2u;
        const uint64_t sourceEnd = (static_cast<uint64_t>(mesh.vertexOffset) + mesh.vertexCount) * sizeof(Vertex);
        const bool validDraw = draw < m_meshCount;
        const bool fitsMetadata = metadataWords <= UINT32_MAX / sizeof(uint32_t);
        const bool fitsVertices = vertexBytes <= UINT32_MAX - m_openpbrSkinningVertexBytes;
        PE_ERROR_IF(!validDraw || !fitsMetadata || !fitsVertices,
                    "OpenPBR skinning buffer exceeds uint32 addressing");
        PE_ERROR_IF(m_verticesOffset > UINT32_MAX || sourceEnd > UINT32_MAX - m_verticesOffset,
                    "OpenPBR skinning source exceeds uint32 addressing");

        if (m_openpbrSkinningMetadata.empty())
        {
            m_openpbrSkinningMetadata.resize(static_cast<size_t>(headerWords), 0u);
            m_openpbrSkinningJobsOffset = static_cast<uint32_t>(headerWords * sizeof(uint32_t));
        }

        const size_t header = (static_cast<size_t>(draw) + 1u) * 4u;
        m_openpbrSkinningMetadata[header] = mesh.vertexOffset;
        m_openpbrSkinningMetadata[header + 1u] = mesh.vertexCount;
        m_openpbrSkinningMetadata[header + 2u] = m_openpbrSkinningVertexBytes;
        for (uint32_t first = 0; first < mesh.vertexCount; first += std::min(mesh.vertexCount - first, 64u))
        {
            m_openpbrSkinningMetadata.push_back(draw);
            m_openpbrSkinningMetadata.push_back(first);
            m_openpbrSkinningJobCount++;
        }
        m_openpbrSkinningVertexBytes += static_cast<uint32_t>(vertexBytes);
    }

    void Scene::FinishOpenPBRSkinningMetadata()
    {
        if (m_openpbrSkinningMetadata.empty())
        {
            DestroyOpenPBRSkinningBuffers();
            return;
        }

        m_openpbrSkinningMetadata.resize((m_openpbrSkinningMetadata.size() + 3u) & ~size_t(3u), 0u);
        const uint64_t metadataBytes = m_openpbrSkinningMetadata.size() * sizeof(uint32_t);
        PE_ERROR_IF(metadataBytes > UINT32_MAX - m_openpbrSkinningVertexBytes,
                    "OpenPBR skinning metadata exceeds uint32 addressing");
        const size_t jobs = GetOpenPBRSkinningJobsOffset() / sizeof(uint32_t);
        for (uint32_t job = 0; job < m_openpbrSkinningJobCount; ++job)
        {
            if (m_openpbrSkinningMetadata[jobs + job * 2u + 1u] != 0u)
                continue;

            const size_t draw = m_openpbrSkinningMetadata[jobs + job * 2u];
            m_openpbrSkinningMetadata[(draw + 1u) * 4u + 2u] += static_cast<uint32_t>(metadataBytes);
        }
        m_openpbrSkinningMetadata[0] = m_meshCount;
        m_openpbrSkinningBufferBytes = static_cast<uint32_t>(metadataBytes) + m_openpbrSkinningVertexBytes;
        m_openpbrSkinningUploaded.assign(m_openpbrSkinningBuffers.size(), false);
        SyncOpenPBRSkinningBuffers();
    }

    void Scene::DestroyOpenPBRSkinningBuffers()
    {
        for (Buffer *buffer : m_openpbrSkinningBuffers)
        {
            if (buffer)
            {
                RHII.AddToDeletionQueue([buffer]() mutable
                                        { Buffer::Destroy(buffer); });
            }
        }
        m_openpbrSkinningBuffers.clear();
        m_openpbrSkinningUploaded.clear();
    }

    void Scene::SyncOpenPBRSkinningBuffers()
    {
        if (!SceneUsesOpenPBR() || m_openpbrSkinningJobCount == 0)
        {
            DestroyOpenPBRSkinningBuffers();
            return;
        }

        const uint32_t count = RHII.GetSwapchainImageCount();
        if (m_openpbrSkinningBuffers.size() == count && !m_openpbrSkinningBuffers.empty() &&
            m_openpbrSkinningBuffers.front()->Size() >= m_openpbrSkinningBufferBytes)
        {
            return;
        }

        // Pow2 headroom: spawning skins regrows the ring in steps, not on every structural upload.
        const size_t bytes = std::min<size_t>(RoundUpPow2(m_openpbrSkinningBufferBytes), UINT32_MAX);
        EnsureBufferRing(m_openpbrSkinningBuffers, count, "OpenPBR_skinning_", bytes,
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST);
        m_openpbrSkinningUploaded.assign(count, false);
    }

    void Scene::UploadOpenPBRSkinningMetadata(CommandBuffer *cmd)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        Buffer *buffer = GetOpenPBRSkinningBuffer(frame);
        if (!buffer || m_openpbrSkinningUploaded[frame])
            return;

        cmd->CopyBufferStaged(buffer, m_openpbrSkinningMetadata.data(),
                              m_openpbrSkinningMetadata.size() * sizeof(uint32_t), 0);
        m_openpbrSkinningUploaded[frame] = true;
    }

    void Scene::CreateDrawInstanceBuffers()
    {
        // Identity IDs serve unbatched draws; frustum, Hi-Z A/B and shadows each own one segment.
        PE_ERROR_IF(m_indirectCapacity > UINT32_MAX / 5u, "Scene instance-ID capacity overflow");
        EnsureBufferRing(m_drawInstanceIds, RHII.GetSwapchainImageCount(), "draw_instance_ids_",
                         static_cast<size_t>(m_indirectCapacity) * 5u * sizeof(uint32_t),
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_VERTEX_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST);
        m_pendingDrawInstanceUpload = true;
    }

    HingeField *Scene::EnsureHingeField()
    {
        if (!m_hingeField)
            m_hingeField = new HingeField();
        return m_hingeField;
    }

    void Scene::RecordPendingInstanceUploads(CommandBuffer *cmd)
    {
        if (m_hingeField)
            m_hingeField->RecordUploads(cmd);

        if (!cmd || (!m_pendingIndirectUpload && !m_pendingVisibilitySeed && !m_pendingMeshConstantsMirror && !m_pendingDrawInstanceUpload))
            return;

        // The rewritten buffers may still be read by the previous frame's cull/draws on this queue:
        // order the copies after everything already submitted. (DX12's legacy path turns this into a
        // global UAV barrier and its staged copies transition their destination.)
        MemoryBarrierInfo before{};
        before.srcStageMask = PE_STAGE_ALL_COMMANDS;
        before.srcAccessMask = PE_ACCESS_MEMORY_READ | PE_ACCESS_MEMORY_WRITE;
        before.dstStageMask = PE_STAGE_TRANSFER;
        before.dstAccessMask = PE_ACCESS_TRANSFER_WRITE;
        cmd->MemoryBarrier(before);

        if (m_pendingIndirectUpload && m_indirectAll && !m_pendingIndirectCommands.empty())
        {
            const size_t bytes = m_pendingIndirectCommands.size() * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
            cmd->CopyBufferStaged(m_indirectAll, m_pendingIndirectCommands.data(), bytes, 0);
            BufferBarrierInfo barrier{};
            barrier.buffer = m_indirectAll;
            barrier.stageMask = PE_STAGE_DRAW_INDIRECT | PE_STAGE_COMPUTE_SHADER;
            barrier.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ;
            barrier.size = bytes;
            barrier.offset = 0;
            cmd->BufferBarrier(barrier);
        }

        if (m_pendingDrawInstanceUpload)
        {
            std::vector<uint32_t> ids(m_indirectCapacity);
            for (uint32_t i = 0; i < m_indirectCapacity; ++i)
                ids[i] = i;
            for (Buffer *buffer : m_drawInstanceIds)
            {
                cmd->CopyBufferStaged(buffer, ids.data(), ids.size() * sizeof(uint32_t), 0);
                BufferBarrierInfo barrier{};
                barrier.buffer = buffer;
                barrier.stageMask = PE_STAGE_VERTEX_INPUT;
                barrier.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ;
                barrier.size = buffer->Size();
                cmd->BufferBarrier(barrier);
            }
        }

        if (m_pendingVisibilitySeed && m_visibility)
        {
            // Seed to 1 so the first frame after a rebuild draws everything in phase 1 (full pyramid)
            // and phase 2 finds nothing new.
            const size_t bytes = static_cast<size_t>(m_indirectCapacity) * sizeof(uint32_t);
            cmd->FillBuffer(m_visibility, 0, bytes, 1u);
            BufferBarrierInfo barrier{};
            barrier.buffer = m_visibility;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
            barrier.size = bytes;
            barrier.offset = 0;
            cmd->BufferBarrier(barrier);
        }

        if (m_pendingMeshConstantsMirror && m_meshConstants && m_meshConstantsDevice)
        {
            // DX12: publish the CPU-written constants into the GPU-cached DEFAULT mirror the cull/depth/
            // GBuffer passes read instead of the slow GPU_UPLOAD heap. Only the dirty span is copied.
            const size_t bytes = std::min(m_meshConstants->Size(), m_meshConstantsDevice->Size());
            const size_t begin = std::min(m_meshConstantsMirrorBegin, bytes);
            const size_t end = std::min(m_meshConstantsMirrorEnd, bytes);
            if (end > begin)
                cmd->CopyBuffer(m_meshConstants, m_meshConstantsDevice, end - begin, begin, begin);
            BufferBarrierInfo barrier{};
            barrier.buffer = m_meshConstantsDevice;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            barrier.offset = 0;
            barrier.size = bytes;
            cmd->BufferBarrier(barrier);
            m_meshConstantsDevice->GetTrackInfo() = barrier;
        }

        m_pendingDrawInstanceUpload = false;
        m_pendingIndirectUpload = false;
        m_pendingVisibilitySeed = false;
        m_pendingMeshConstantsMirror = false;
        m_meshConstantsMirrorBegin = SIZE_MAX;
        m_meshConstantsMirrorEnd = 0;
        m_pendingIndirectCommands.clear();
    }

    static void AddOpenPBRViews(std::unordered_set<ImageView *> &views, Image *image)
    {
        views.insert(image->GetSRV());
        if (SceneUsesLinearColor() && image->CanSampleAsSrgb())
            views.insert(image->GetSrgbSRV());
    }

    bool Scene::CanUseOpenPBRImages(const OpenPBRMaterialSource &source, std::string &error) const
    {
        if (source.textures.empty())
            return true;

        std::unordered_set<ImageView *> views(m_imageViews.begin(), m_imageViews.end());
        for (const auto &image : m_imageStore)
            AddOpenPBRViews(views, image.get());

        auto addSource = [&](const OpenPBRMaterialSource &material)
        {
            for (const auto &[identity, texture] : material.textures)
                AddOpenPBRViews(views, texture.image.get());
        };

        for (uint32_t ni = 0; ni < GetNodeCount(); ++ni)
        {
            for (int meshIndex : GetMeshRefs(GetNodeId(ni)))
            {
                if (!IsValidMeshIndex(meshIndex))
                    continue;

                const Mesh &mesh = GetMesh(meshIndex);
                if (MeshUsesOpenPBR(mesh) || MeshUsesOpenPBRForward(mesh))
                    addSource(GetOpenPBRSource(*mesh.materialInstance));
            }
        }

        addSource(source);
        const uint32_t maximum = RHII.GetCaps().maxBindlessTextures;
        if (views.size() <= maximum)
            return true;

        error = "[OpenPBR] " + source.path + ": image-view table would exceed the device limit of " +
                std::to_string(maximum) +
                " bindless textures";
        return false;
    }

    void Scene::CreateOpenPBRSamplers()
    {
        if (!m_openpbrSamplers.empty())
            return;

        const PeSamplerAddressMode modes[] = {
            PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            PE_SAMPLER_ADDRESS_MODE_REPEAT,
            PE_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT};
        for (PeSamplerAddressMode u : modes)
        {
            for (PeSamplerAddressMode v : modes)
            {
                for (uint32_t filter = 0; filter < 2; ++filter)
                {
                    SamplerDesc desc = GetDefaultSampler()->GetDesc();
                    desc.addressModeU = u;
                    desc.addressModeV = v;
                    if (filter == 0)
                    {
                        desc.magFilter = PE_FILTER_NEAREST;
                        desc.minFilter = PE_FILTER_NEAREST;
                        desc.mipmapMode = PE_SAMPLER_MIPMAP_MODE_NEAREST;
                        desc.anisotropyEnable = false;
                    }

                    Sampler *sampler = Sampler::Create(desc, "OpenPBR_sampler_" + std::to_string(m_openpbrSamplers.size()));
                    m_ownedOpenpbrSamplers.emplace_back(sampler, [](Sampler *resident)
                                                        { RHII.AddToDeletionQueue([resident]
                                                                                  {
                            Sampler *retired = resident;
                            Sampler::Destroy(retired); }); });
                    m_openpbrSamplers.push_back(sampler);
                }
            }
        }
    }

    void Scene::CollectOpenPBRImages()
    {
        std::unordered_map<const OpenPBRMaterialSource *, bool> checked;
        for (uint32_t ni = 0; ni < GetNodeCount(); ++ni)
        {
            for (int meshIndex : GetMeshRefs(GetNodeId(ni)))
            {
                if (!IsValidMeshIndex(meshIndex))
                    continue;

                const Mesh &mesh = GetMesh(meshIndex);
                if (!MeshUsesOpenPBR(mesh) && !MeshUsesOpenPBRForward(mesh))
                    continue;

                MaterialInstance &instance = *mesh.materialInstance;
                const OpenPBRMaterialSource &source = GetOpenPBRSource(instance);
                auto [it, inserted] = checked.try_emplace(&source, true);
                if (inserted)
                {
                    std::string error;
                    it->second = CanUseOpenPBRImages(source, error);
                    if (!it->second)
                        PE_WARN("%s", error.c_str());
                }

                if (!it->second)
                {
                    instance.SetOpenPBR(false);
                    continue;
                }

                for (const auto &[identity, texture] : source.textures)
                {
                    const auto resident = std::find_if(m_imageStore.begin(), m_imageStore.end(), [&](const auto &image)
                                                       { return image.get() == texture.image.get(); });
                    if (resident == m_imageStore.end())
                        m_imageStore.push_back(texture.image);
                }

                if (!source.textures.empty())
                    CreateOpenPBRSamplers();
            }
        }
    }

    void Scene::UpdateImageViews()
    {
        PE_PROFILE_SCOPE("Scene Image Views");
        CollectOpenPBRImages();
        BuildImageViewTable(UINT32_MAX);

        // Without bindless (the web profile), meshes bind their own material textures instead of indexing a table.
        if (RHII.GetCaps().maxBindlessTextures == 0)
        {
            UpdateMaterialSets();
            m_geometryVersion++;
            return;
        }

        // Bindless arrays grow with the scene; past the device or heap limit, the extra textures sample white.
        const uint32_t count = static_cast<uint32_t>(m_imageViews.size());
        if (!RHII.ReserveBindlessTextures(count))
        {
            const uint32_t capacity = RHII.GetBindlessTextureCapacity();
            PE_WARN("[Scene] %u textures exceed the %u-entry texture table; the rest sample the default white texture",
                    count,
                    capacity);
            BuildImageViewTable(capacity);
        }

        for (uint32_t frame = 0; frame < RHII.GetSwapchainImageCount(); ++frame)
        {
            Descriptor *table = RHII.GetTextureTable(frame);
            table->SetImageViews(0, m_imageViews);
            table->Update();
        }

        m_geometryVersion++;
    }

    void Scene::UpdateMaterialSets()
    {
        // The views behind the old sets may be gone after a rebuild, so start over. WebGPU keeps a released bind
        // group alive while recorded commands still use it.
        DestroyMaterialSets();
        for (MeshRuntime &runtime : m_meshRuntimes)
            runtime.materialSet = MaterialSetFor(runtime);

        PE_INFO("[Scene] %zu meshes share %zu material bind groups", m_meshRuntimes.size(), m_materialSets.size());
    }

    Descriptor *Scene::MaterialSetFor(const MeshRuntime &runtime)
    {
        // Empty slots get a default texture; GBufferPS samples only the slots its texture mask marks.
        const auto &defaults = ModelAsset::GetDefaultResources();
        std::array<ImageView *, 5> views{};
        for (uint32_t k = 0; k < 5; ++k)
        {
            const uint32_t index = runtime.imageViewIndices[k];
            const bool bound = index < m_imageViews.size();
            Image *fallback = k == static_cast<uint32_t>(TextureType::Normal) ? defaults.normal : defaults.white;
            PE_ERROR_IF(!bound && !fallback, "Scene::MaterialSetFor: default textures not created yet");
            views[k] = bound ? m_imageViews[index] : fallback->GetSRV();
        }

        auto [it, inserted] = m_materialSets.try_emplace(views, nullptr);
        if (!inserted)
            return it->second;

        // Set 2, bindings 0-4: the five material textures every web pass that binds the material set declares.
        std::vector<DescriptorBindingInfo> bindings(5);
        for (uint32_t k = 0; k < 5; ++k)
        {
            bindings[k].binding = k;
            bindings[k].type = PE_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            bindings[k].imageLayout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            bindings[k].name = "pe_material_texture_" + std::to_string(k);
        }

        const std::string name = "Scene_material_set_" + std::to_string(m_materialSets.size() - 1);
        Descriptor *set = Descriptor::Create(bindings, PE_SHADER_STAGE_FRAGMENT, false, name);
        for (uint32_t k = 0; k < 5; ++k)
            set->SetImageView(k, views[k]);

        set->Update();
        it->second = set;
        return set;
    }

    void Scene::DestroyMaterialSets()
    {
        for (auto &[views, set] : m_materialSets)
            Descriptor::Destroy(set);

        m_materialSets.clear();
        for (MeshRuntime &runtime : m_meshRuntimes)
            runtime.materialSet = nullptr;
    }

    void Scene::BuildImageViewTable(uint32_t limit)
    {
        m_imageViews.clear();
        m_imageViews.reserve(m_imageStore.size());
        m_imageViewIndices.clear();

        const auto &defaults = ModelAsset::GetDefaultResources();
        // Keyed by view: an image sampled both as colour and as data gets one table entry per view. Past the limit,
        // new views share entry 0, the white view a limited table inserts first.
        auto indexOf = [&](ImageView *view)
        {
            if (!view)
                view = defaults.white->GetSRV();

            auto [it, inserted] = m_imageViewIndices.try_emplace(view, static_cast<uint32_t>(m_imageViews.size()));
            if (!inserted)
                return it->second;

            if (m_imageViews.size() < limit)
                m_imageViews.push_back(view);
            else
                it->second = 0;

            return it->second;
        };

        if (limit != UINT32_MAX)
            indexOf(nullptr);

        for (const ResourceHandle<Image> &image : m_imageStore)
        {
            PE_ERROR_IF(!image->GetSRV(), "UpdateImageViews: image '%s' has no SRV", image->GetName().c_str());
            indexOf(image->GetSRV());
            // TryBindCachedTexture looks colour slots up by their sRGB view in a linear scene.
            if (SceneUsesLinearColor() && image->CanSampleAsSrgb())
                indexOf(image->GetSrgbSRV());
        }

        // Disabled pooled rigs can re-enable without a texture rebuild, so keep their cached
        // imageViewIndices stable across rebuilds.
        for (uint32_t ni = 0; ni < GetNodeCount(); ni++)
        {
            for (int meshIndex : m_nodeComponentCache[ni].meshRefs->meshRefs)
            {
                if (!IsValidMeshIndex(meshIndex))
                    continue;

                const Mesh &mesh = m_meshes[meshIndex];
                MeshRuntime &rt = m_meshRuntimes[meshIndex];

                for (int k = 0; k < 5; k++)
                {
                    Image *image = nullptr;
                    if (mesh.materialInstance)
                        image = mesh.materialInstance->GetTexture(k);
                    else if (mesh.material)
                        image = mesh.material->textures[k].get();
                    bool isDefault = (image == defaults.black || image == defaults.white || image == defaults.normal);

                    if (image && !isDefault)
                    {
                        ImageView *view = MaterialSlotView(image, k);
                        PE_ERROR_IF(!view, "UpdateImageViews: image '%s' has no SRV", image->GetName().c_str());
                        rt.imageViewIndices[k] = indexOf(view);
                    }
                    else
                    {
                        rt.imageViewIndices[k] = 0xFFFFFFFF;
                    }
                }

                Material *mat = mesh.material;
                if (mat)
                {
                    mat->namedTextureIndices.clear();
                    for (const auto &[name, imgHandle] : mat->namedTextures)
                    {
                        Image *image = imgHandle.get();
                        if (!image)
                        {
                            mat->namedTextureIndices[name] = 0xFFFFFFFF;
                            continue;
                        }

                        PE_ERROR_IF(!image->GetSRV(), "UpdateImageViews: named texture '%s' has no SRV", name.c_str());
                        mat->namedTextureIndices[name] = indexOf(image->GetSRV());
                    }
                    MaterialInstance *inst = mesh.materialInstance;
                    if (inst)
                    {
                        inst->namedTextureIndices = mat->namedTextureIndices;
                        for (const auto &[name, imgHandle] : inst->GetNamedTextureOverrides())
                        {
                            Image *image = imgHandle.get();
                            if (!image)
                            {
                                inst->namedTextureIndices[name] = 0xFFFFFFFF;
                                continue;
                            }

                            PE_ERROR_IF(!image->GetSRV(), "UpdateImageViews: instance named texture '%s' has no SRV", name.c_str());
                            inst->namedTextureIndices[name] = indexOf(image->GetSRV());
                        }
                    }
                }
            }
        }
    }

    void Scene::CreateMaterialTable()
    {
        PE_PROFILE_SCOPE("Scene Material Table");
        auto deferDestroy = [](Buffer *&buffer)
        {
            if (!buffer)
                return;
            RHII.AddToDeletionQueue([b = buffer]()
                                    { Buffer *old = b; Buffer::Destroy(old); });
            buffer = nullptr;
        };

        deferDestroy(m_materialTable);

        std::vector<MaterialGpuData> tableData;
        {
            PE_PROFILE_SCOPE("Scene Material GPU Packing");
            for (auto &mat : m_ownedMaterials)
            {
                mat->gpuIndex = 0xFFFFFFFF;
                mat->gpuByteOffset = 0xFFFFFFFF;
            }
            for (auto *model : m_models)
            {
                for (auto &mat : model->GetOwnedMaterials())
                {
                    mat->gpuIndex = 0xFFFFFFFF;
                    mat->gpuByteOffset = 0xFFFFFFFF;
                }
            }

            for (uint32_t i = 0; i < GetNodeCount(); i++)
            {
                if (!IsNodeHierarchyEnabled(m_nodeIds[i]))
                    continue;

                for (int meshIdx : m_nodeComponentCache[i].meshRefs->meshRefs)
                {
                    if (!IsValidMeshIndex(meshIdx))
                        continue;

                    Mesh &mesh = m_meshes[meshIdx];
                    if (mesh.indexCount == 0)
                        continue;

                    MeshRuntime &meshRt = m_meshRuntimes[meshIdx];

                    if (mesh.materialInstance)
                    {
                        meshRt.materialGpuIndex = static_cast<uint32_t>(tableData.size());
                        tableData.push_back(mesh.materialInstance->BuildGpuData());
                    }
                    else if (mesh.material)
                    {
                        if (mesh.material->gpuIndex == 0xFFFFFFFF)
                        {
                            mesh.material->gpuIndex = static_cast<uint32_t>(tableData.size());
                            tableData.push_back(mesh.material->BuildGpuData());
                        }
                        meshRt.materialGpuIndex = mesh.material->gpuIndex;
                    }
                }
            }

            if (tableData.empty())
            {
                MaterialGpuData defaultMat{};
                defaultMat.baseColorFactor = vec4(1.f);
                defaultMat.emissiveTransmission = vec4(0.f);
                defaultMat.pbrParams = vec4(0.f, 1.f, 0.5f, 1.f);
                tableData.push_back(defaultMat);
            }

            m_materialTable = Buffer::Create({
                .size = tableData.size() * sizeof(MaterialGpuData),
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "Scene_materialTable",
            });

            m_materialTable->Map();
            BufferRange range{};
            range.data = tableData.data();
            range.offset = 0;
            range.size = tableData.size() * sizeof(MaterialGpuData);
            m_materialTable->Copy(1, &range, true);
            m_materialTable->Flush(range.size, 0);
            m_materialTable->Unmap();
        }

        deferDestroy(m_materialByteBuffer);
        m_materialByteBufferUsed = 0;

        struct ByteEntry
        {
            uint32_t *offsetDst;
            uint32_t *sizeDst;
            std::vector<uint8_t> data;
            const Material *material;
            const MaterialInstance *instance;
            const MaterialLayout *layout;
        };
        std::vector<ByteEntry> byteEntries;
        uint32_t totalBytes = 0;

        std::unordered_map<const PassInfoAsset *, MaterialLayout> layoutCache;
        {
            PE_PROFILE_SCOPE("Scene Material Byte Packing");
            m_openpbrModules.clear();
            m_openpbrMaskModules.clear();
            m_openpbrForwardModules.clear();

            for (uint32_t i = 0; i < GetNodeCount(); i++)
                for (int meshIdx : m_nodeComponentCache[i].meshRefs->meshRefs)
                    if (IsValidMeshIndex(meshIdx) && m_meshes[meshIdx].materialInstance)
                    {
                        m_meshes[meshIdx].materialInstance->gpuByteOffset = 0xFFFFFFFF;
                        m_meshes[meshIdx].materialInstance->gpuByteSize = 0;
                        m_meshes[meshIdx].materialInstance->gpuOpenPBRModule = UINT32_MAX;
                    }

            for (uint32_t i = 0; i < GetNodeCount(); i++)
            {
                if (!IsNodeHierarchyEnabled(m_nodeIds[i]))
                    continue;

                for (int meshIdx : m_nodeComponentCache[i].meshRefs->meshRefs)
                {
                    if (!IsValidMeshIndex(meshIdx))
                        continue;
                    Mesh &mesh = m_meshes[meshIdx];
                    if (mesh.indexCount == 0 || !mesh.material)
                        continue;

                    const bool visibility = MeshUsesOpenPBR(mesh);
                    const bool forward = MeshUsesOpenPBRForward(mesh);
                    // Legacy record + OpenPBR inputs, per instance (before the standard_pbr pass packing).
                    if (visibility || forward)
                    {
                        MaterialInstance *inst = mesh.materialInstance;
                        const uint32_t module = GetOpenPBRSource(*inst).module->index;
                        if (mesh.renderType == RenderType::AlphaCut &&
                            std::find(m_openpbrMaskModules.begin(), m_openpbrMaskModules.end(), module) ==
                                m_openpbrMaskModules.end())
                        {
                            // A shared instance can be packed first by an opaque mesh.
                            m_openpbrMaskModules.push_back(module);
                        }

                        // The material passes take visibility modules, the forward pass its own; RT hit groups take
                        // both (SceneRendererCore::SyncRTHitModules).
                        std::vector<uint32_t> &modules = visibility ? m_openpbrModules : m_openpbrForwardModules;
                        if (std::find(modules.begin(), modules.end(), module) == modules.end())
                            modules.push_back(module);

                        if (inst->gpuByteOffset != 0xFFFFFFFF)
                            continue;

                        inst->gpuByteOffset = 0; // gathered; final offsets follow byte packing
                        inst->gpuOpenPBRModule = module;

                        byteEntries.push_back({&inst->gpuByteOffset, &inst->gpuByteSize, {}, mesh.material, inst, nullptr});
                        continue;
                    }

                    if (!mesh.material->passInfoAsset)
                        continue;

                    Material *mat = mesh.material;
                    const PassInfoAsset *pass = mat->passInfoAsset.get();

                    auto cacheIt = layoutCache.find(pass);
                    if (cacheIt == layoutCache.end())
                    {
                        PE_PROFILE_SCOPE("Scene Material Reflection");
                        cacheIt = layoutCache.emplace(pass, ReflectMaterialLayout(*pass)).first;
                    }
                    const MaterialLayout &layout = cacheIt->second;

                    // Retain the per-material layout until shader content/defines change.
                    if (!mat->cachedLayout.valid || mat->cachedLayout.sourceHash != layout.sourceHash)
                        mat->cachedLayout = layout;

                    if (!layout.valid || layout.structMembers.empty())
                        continue;

                    if (mesh.materialInstance)
                    {
                        MaterialInstance *inst = mesh.materialInstance;
                        if (inst->gpuByteOffset != 0xFFFFFFFF)
                            continue;

                        inst->gpuByteOffset = 0; // gathered; final offsets follow byte packing
                        byteEntries.push_back({&inst->gpuByteOffset, &inst->gpuByteSize, {}, mat, inst, &layout});
                    }
                    else
                    {
                        if (mat->gpuByteOffset != 0xFFFFFFFF)
                            continue;

                        mat->gpuByteOffset = 0;
                        byteEntries.push_back({&mat->gpuByteOffset, &mat->gpuByteSize, {}, mat, nullptr, &layout});
                    }
                }
            }
            // Parameter and texture-index reads are immutable here. Workers produce
            // private byte arrays; offsets and GPU buffers are published only after joining.
            auto pack = [&byteEntries, &imageViewIndices = m_imageViewIndices](size_t begin, size_t end)
            {
                for (size_t i = begin; i < end; ++i)
                {
                    auto &entry = byteEntries[i];

                    if (!entry.layout) // MaterialX instance
                    {
                        entry.data = BuildOpenPBRBytes(*entry.instance, imageViewIndices);
                        continue;
                    }

                    const auto &layout = *entry.layout;
                    entry.data = entry.instance ? entry.instance->BuildByteAddressData(layout.structMembers, layout.textureSlots, layout.totalByteSize)
                                                : entry.material->BuildByteAddressData(layout.structMembers, layout.textureSlots, layout.totalByteSize);
                }
            };
            if (!byteEntries.empty())
            {
                PE_PROFILE_SCOPE("Scene Material Byte Evaluation");
                const size_t chunks = std::min({size_t(4), size_t(std::max(1u, std::thread::hardware_concurrency())),
                                                std::max(size_t(1), byteEntries.size() / 128)});
                std::vector<std::shared_future<void>> tasks;
                tasks.reserve(chunks - 1);
                try
                {
                    for (size_t chunk = 1; chunk < chunks; ++chunk)
                        tasks.push_back(ThreadPool::Update.Enqueue(pack, byteEntries.size() * chunk / chunks,
                                                                   byteEntries.size() * (chunk + 1) / chunks));
                    pack(0, byteEntries.size() / chunks);
                }
                catch (...)
                {
                    for (auto &task : tasks)
                        task.wait();
                    throw;
                }
                for (auto &task : tasks)
                    task.wait();
                for (auto &task : tasks)
                    task.get();
            }
            for (auto &entry : byteEntries)
            {
                *entry.sizeDst = static_cast<uint32_t>(entry.data.size());
                *entry.offsetDst = entry.data.empty() ? 0xFFFFFFFF : totalBytes;
                const uint64_t next = uint64_t(totalBytes) + ((uint64_t(*entry.sizeDst) + 3u) & ~uint64_t(3u));
                PE_ERROR_IF(next > UINT32_MAX, "[OpenPBR] material byte buffer exceeds uint32 offsets");

                totalBytes = static_cast<uint32_t>(next);
            }
        }

        // A mesh can change module (or two can swap) with the hit-module list unchanged, or become a forward mesh while
        // that list is empty: rewrite the TLAS hit-group offsets and masks.
        if (!m_rtHitModules.modules.empty() || m_openpbrForwardRaster)
            m_tlasMasksDirty = true;

        PE_PROFILE_SCOPE("Scene Material Byte Upload");
        if (totalBytes == 0)
            totalBytes = 4;

        m_materialByteBuffer = Buffer::Create({
            .size = totalBytes,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
            .name = "Scene_materialByteBuffer",
        });

        if (!byteEntries.empty())
        {
            m_materialByteBuffer->Map();
            for (const auto &entry : byteEntries)
            {
                if (entry.data.empty())
                    continue;
                BufferRange br{};
                br.data = const_cast<uint8_t *>(entry.data.data());
                br.offset = *entry.offsetDst;
                br.size = entry.data.size();
                m_materialByteBuffer->Copy(1, &br, true);
            }
            m_materialByteBuffer->Flush();
            m_materialByteBuffer->Unmap();
        }
        m_materialByteBufferUsed = totalBytes;
    }

    bool Scene::UpdateDirtyMaterials()
    {
        if (!m_materialTable)
        {
            m_materialDirty = false;
            return false;
        }

        if (m_texturesDirty)
        {
            m_materialDirty = true;
            return true;
        }

        if (OpenPBRRecordsChanged(*this))
            UpdateTextures();

        bool anyDirty = false;
        bool pendingDirty = false;

        auto uploadMaterialGpuData = [&](uint32_t gpuIndex, MaterialGpuData data)
        {
            if (gpuIndex == 0xFFFFFFFF)
                return;

            m_materialTable->Map();
            BufferRange range{};
            range.data = &data;
            range.offset = gpuIndex * sizeof(MaterialGpuData);
            range.size = sizeof(MaterialGpuData);
            m_materialTable->Copy(1, &range, true);
            m_materialTable->Flush(range.size, range.offset);
            m_materialTable->Unmap();
            anyDirty = true;
        };

        auto updateIfDirty = [&](Material *mat)
        {
            if (!mat->dirty || mat->gpuIndex == 0xFFFFFFFF)
                return;

            uploadMaterialGpuData(mat->gpuIndex, mat->BuildGpuData());
            // Don't clear dirty here — collectByteIfDirty still needs it
        };

        bool meshConstantsMapped = false;
        auto uploadMeshAlpha = [&](uint32_t nodeIndex, int meshIndex, uint32_t indirectSlot)
        {
            if (!m_meshConstants || indirectSlot == UINT32_MAX || indirectSlot >= m_meshCount)
                return;

            Mesh_Constants constants = ComputeMeshConstants(nodeIndex, meshIndex);
            BufferRange range{};
            range.data = &constants;
            range.offset = static_cast<size_t>(indirectSlot) * sizeof(Mesh_Constants);
            // Scalar material edits also affect depth coverage; preserve the remaining draw constants.
            range.size = offsetof(Mesh_Constants, meshDataOffset);
            if (!meshConstantsMapped)
            {
                m_meshConstants->Map();
                meshConstantsMapped = true;
            }

            const auto *mapped = static_cast<const uint8_t *>(m_meshConstants->Data());
            if (std::memcmp(mapped + range.offset, &constants, range.size) == 0)
                return;

            m_meshConstants->Copy(1, &range, true);
            m_meshConstants->Flush(range.size, range.offset);

            if (m_meshConstantsDevice)
            {
                m_pendingMeshConstantsMirror = true;
                m_meshConstantsMirrorBegin = std::min(m_meshConstantsMirrorBegin, range.offset);
                m_meshConstantsMirrorEnd = std::max(m_meshConstantsMirrorEnd, range.offset + range.size);
            }
            anyDirty = true;
        };

        for (auto &mat : m_ownedMaterials)
            updateIfDirty(mat.get());
        for (auto *model : m_models)
            for (auto &mat : model->GetOwnedMaterials())
                updateIfDirty(mat.get());

        for (uint32_t ni = 0; ni < GetNodeCount(); ni++)
        {
            if (!IsNodeHierarchyEnabled(m_nodeIds[ni]))
                continue;

            if (m_nodeRuntime[ni].gpuPending)
            {
                pendingDirty = true;
                continue;
            }

            const auto &meshRefs = m_nodeComponentCache[ni].meshRefs->meshRefs;
            for (uint32_t refSlot = 0; refSlot < meshRefs.size(); ++refSlot)
            {
                const int meshIdx = meshRefs[refSlot];
                if (!IsValidMeshIndex(meshIdx))
                    continue;

                Mesh &mesh = m_meshes[meshIdx];
                MaterialInstance *inst = mesh.materialInstance;
                Material *parent = inst ? inst->GetParent() : mesh.material;
                const bool instanceDirty = inst && inst->dirty;
                const bool parentDirty = parent && parent->dirty;
                if (!instanceDirty && !parentDirty)
                    continue;

                if (mesh.indexCount > 0 && IsRasterIndirectMesh(mesh))
                    uploadMeshAlpha(ni, meshIdx, GetMeshRefIndirectSlot(m_nodeIds[ni], refSlot));

                if (!inst)
                    continue;

                const uint32_t materialGpuIndex = m_meshRuntimes[meshIdx].materialGpuIndex;
                if (materialGpuIndex == 0xFFFFFFFF)
                {
                    pendingDirty = true;
                    continue;
                }

                uploadMaterialGpuData(materialGpuIndex, inst->BuildGpuData());
            }
        }

        if (meshConstantsMapped)
            m_meshConstants->Unmap();

        struct ByteDirtyEntry
        {
            uint32_t offset;
            bool *dirtyFlag;
            std::vector<uint8_t> data;
        };
        std::vector<ByteDirtyEntry> byteDirtyEntries;

        auto collectByteIfDirty = [&](Material *mat)
        {
            if (!mat->dirty)
                return;

            // Standard PBR materials only need the structured material table upload above.
            if (!mat->passInfoAsset)
            {
                mat->dirty = false;
                return;
            }
            if (mat->gpuByteOffset == 0xFFFFFFFF || !mat->cachedLayout.valid)
            {
                pendingDirty = true;
                return;
            }
            if (mat->cachedLayout.structMembers.empty())
            {
                mat->dirty = false;
                return;
            }

            std::vector<uint8_t> byteData = mat->BuildByteAddressData(
                mat->cachedLayout.structMembers, mat->cachedLayout.textureSlots, mat->cachedLayout.totalByteSize);
            if (byteData.empty())
            {
                mat->dirty = false;
                return;
            }

            byteDirtyEntries.push_back({mat->gpuByteOffset, &mat->dirty, std::move(byteData)});
        };

        for (auto &mat : m_ownedMaterials)
            collectByteIfDirty(mat.get());
        for (auto *model : m_models)
            for (auto &mat : model->GetOwnedMaterials())
                collectByteIfDirty(mat.get());

        for (uint32_t ni = 0; ni < GetNodeCount(); ni++)
        {
            if (!IsNodeHierarchyEnabled(m_nodeIds[ni]))
                continue;

            if (m_nodeRuntime[ni].gpuPending)
            {
                pendingDirty = true;
                continue;
            }

            for (int meshIdx : m_nodeComponentCache[ni].meshRefs->meshRefs)
            {
                if (!IsValidMeshIndex(meshIdx))
                    continue;
                Mesh &mesh = m_meshes[meshIdx];
                MaterialInstance *inst = mesh.materialInstance;
                if (!inst || !inst->dirty)
                    continue;

                Material *parent = inst->GetParent();
                if (!parent)
                {
                    inst->dirty = false;
                    continue;
                }

                if (MeshUsesOpenPBR(mesh) || MeshUsesOpenPBRForward(mesh))
                {
                    if (inst->gpuByteOffset == 0xFFFFFFFF)
                    {
                        pendingDirty = true; // the full rebuild that use_openpbr requested packs it
                        continue;
                    }

                    std::vector<uint8_t> byteData = BuildOpenPBRBytes(*inst, m_imageViewIndices);
                    const bool sameLayout = inst->gpuOpenPBRModule == GetOpenPBRSource(*inst).module->index &&
                                            byteData.size() == inst->gpuByteSize;
                    const bool inBounds = inst->gpuByteOffset <= m_materialByteBufferUsed &&
                                          byteData.size() <= m_materialByteBufferUsed - inst->gpuByteOffset;
                    if (!sameLayout || !inBounds)
                    {
                        m_texturesDirty = true;
                        pendingDirty = true;
                        continue;
                    }

                    byteDirtyEntries.push_back({inst->gpuByteOffset, &inst->dirty, std::move(byteData)});
                    continue;
                }

                // Standard PBR instances only need the structured material table upload above.
                if (!parent->passInfoAsset)
                {
                    inst->dirty = false;
                    continue;
                }
                if (inst->gpuByteOffset == 0xFFFFFFFF || !parent->cachedLayout.valid)
                {
                    pendingDirty = true;
                    continue;
                }
                if (parent->cachedLayout.structMembers.empty())
                {
                    inst->dirty = false;
                    continue;
                }

                std::vector<uint8_t> byteData = inst->BuildByteAddressData(
                    parent->cachedLayout.structMembers, parent->cachedLayout.textureSlots, parent->cachedLayout.totalByteSize);
                if (byteData.empty())
                {
                    inst->dirty = false;
                    continue;
                }

                byteDirtyEntries.push_back({inst->gpuByteOffset, &inst->dirty, std::move(byteData)});
            }
        }

        if (!byteDirtyEntries.empty() && m_materialByteBuffer)
        {
            m_materialByteBuffer->Map();
            for (auto &entry : byteDirtyEntries)
            {
                BufferRange br{};
                br.data = const_cast<uint8_t *>(entry.data.data());
                br.offset = entry.offset;
                br.size = entry.data.size();
                m_materialByteBuffer->Copy(1, &br, true);
                *entry.dirtyFlag = false;
            }
            m_materialByteBuffer->Flush(m_materialByteBufferUsed, 0);
            m_materialByteBuffer->Unmap();
            anyDirty = true;
        }
        else if (!byteDirtyEntries.empty())
        {
            pendingDirty = true;
        }

        if (anyDirty)
            m_geometryVersion++;

        m_materialDirty = pendingDirty;
        return pendingDirty;
    }

    void Scene::CreateMeshConstants(CommandBuffer *cmd)
    {
        PE_PROFILE_SCOPE("Scene Mesh Constants");
        // Defer the old buffers' destruction: UploadBuffers can be driven OUTSIDE the render loop's
        // WaitAllFramesCommands guard (e.g. VoxelWorld::Create -> FlushPendingGpuWork), so an immediate
        // Buffer::Destroy here would free meshConstants while a prior frame's command buffer (GBuffer /
        // Depth / SelectionOutline bind it) is still in flight -> VUID-vkDestroyBuffer-buffer-00922. The
        // deletion queue frees only after the owning frame's fence signals (matches ReserveArenaCapacity).
        if (m_meshConstants)
            RHII.AddToDeletionQueue([b = m_meshConstants]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });
        if (m_meshConstantsDevice)
            RHII.AddToDeletionQueue([b = m_meshConstantsDevice]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });
        const size_t meshConstantsCapacity = std::max<size_t>(1, m_meshCount);
        const size_t meshConstantsSize = meshConstantsCapacity * sizeof(Mesh_Constants);
        const bool useMeshConstantsMirror = RHII.GetApi() == PE_GRAPHICS_API_DX12;
        m_meshConstants = Buffer::Create({
            .size = meshConstantsSize,
            // TRANSFER_SRC: copy source for the DX12 device mirror below AND for ReserveArenaCapacity's
            // regrow copy (Vulkan validates copy-source usage, so it must be set on both backends).
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
            // CPU-written on geometry rebuild, read by the GPU culling/depth/GBuffer passes. On DX12
            // this is only the staging source — the GPU reads the cached DEFAULT m_meshConstantsDevice
            // mirror instead, because uncached GPU_UPLOAD reads dominate the cull pass (~0.6 ms @ 50k).
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE,
            .name = "Scene_meshConstants",
        });

        if (useMeshConstantsMirror)
        {
            m_meshConstantsDevice = Buffer::Create({
                .size = meshConstantsSize,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "Scene_meshConstantsDevice",
            });
        }

        size_t offset = 0;
        m_hasTransparentMeshes = false;
        m_hasAlphaBlendMeshes = false;
        m_hasTransmissionMeshes = false;
        m_hasLinesMeshes = false;
        m_hasAdditiveMeshes = false;
        m_hasUnlitAlphaMeshes = false;
        m_alphaBlendMeshCount = 0;
        m_transmissionMeshCount = 0;
        m_meshConstants->Map();
        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            if (m_nodeRuntime[i].gpuPending || !IsNodeHierarchyEnabled(m_nodeIds[i]))
                continue;

            for (int meshIdx : m_nodeComponentCache[i].meshRefs->meshRefs)
            {
                if (!IsValidMeshIndex(meshIdx))
                    continue;

                const Mesh &mesh = m_meshes[meshIdx];
                if (mesh.indexCount == 0)
                    continue;

                if (mesh.renderType == RenderType::Lines || mesh.renderType == RenderType::SpriteOutline)
                {
                    m_hasLinesMeshes = true;
                    continue;
                }
                else if (mesh.renderType == RenderType::Additive)
                {
                    m_hasAdditiveMeshes = true;
                    continue;
                }
                else if (mesh.renderType == RenderType::UnlitAlpha)
                {
                    m_hasUnlitAlphaMeshes = true;
                    continue;
                }
                else if (mesh.renderType == RenderType::AlphaBlend)
                {
                    m_hasAlphaBlendMeshes = true;
                    m_alphaBlendMeshCount++;
                }
                else if (mesh.renderType == RenderType::Transmission)
                {
                    m_hasTransmissionMeshes = true;
                    m_transmissionMeshCount++;
                }
                m_hasTransparentMeshes = m_hasAlphaBlendMeshes || m_hasTransmissionMeshes;

                Mesh_Constants constants = ComputeMeshConstants(i, meshIdx);

                BufferRange range{};
                range.data = &constants;
                range.offset = offset;
                range.size = sizeof(Mesh_Constants);
                m_meshConstants->Copy(1, &range, true);

                offset += sizeof(Mesh_Constants);
            }
        }
        m_meshConstants->Flush(offset, 0);
        m_meshConstants->Unmap();

        // DX12: the GPU-cached DEFAULT mirror is republished by RecordPendingInstanceUploads (with the
        // caller's cmd on the geometry path, else at the front of the next frame's command buffer).
        // The mirror is a fresh buffer here, so in-flight frames keep reading the previous one.
        (void)cmd;
        if (m_meshConstantsDevice)
        {
            // Fresh GPU memory: publish all of it. UpdateMeshSelectionFlags, which also republishes the whole mirror,
            // runs only with selection_outline on; otherwise the passes read uninitialized constants and can hang the GPU.
            m_pendingMeshConstantsMirror = true;
            m_meshConstantsMirrorBegin = 0;
            m_meshConstantsMirrorEnd = SIZE_MAX;
        }
        // The mirror was just recreated; force UpdateMeshSelectionFlags to republish the selection next
        // frame regardless of whether the selected set changed (ComputeMeshConstants doesn't bake it).
        m_meshSelectionMirrorSignature = ~0ull;
        m_meshSelectionClean = false;
        m_pendingTextureMeshUploads.clear();
    }

    void Scene::DestroyBuffers()
    {
        DestroyOpenPBRSkinningBuffers();
        m_openpbrSkinningMetadata.clear();
        m_openpbrSkinningJobCount = 0;
        m_openpbrSkinningJobsOffset = 0;
        m_pendingDrawInstanceUpload = false;
        m_pendingIndirectUpload = false;
        m_pendingVisibilitySeed = false;
        m_pendingMeshConstantsMirror = false;
        m_meshConstantsMirrorBegin = SIZE_MAX;
        m_meshConstantsMirrorEnd = 0;
        m_pendingIndirectCommands.clear();

        if (m_buffer)
        {
            RHII.AddToDeletionQueue([b = m_buffer]()
                                    { Buffer* buf = b; Buffer::Destroy(buf); });
            m_buffer = nullptr;
        }

        if (m_clusterBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_clusterBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_clusterBuffer = nullptr;
        }
        for (auto &storage : m_storages)
        {
            if (storage)
            {
                RHII.AddToDeletionQueue([b = storage]()
                                        { Buffer* buf = b; Buffer::Destroy(buf); });
                storage = nullptr;
            }
        }

        for (auto &storageDevice : m_storagesDevice)
        {
            if (storageDevice)
            {
                RHII.AddToDeletionQueue([b = storageDevice]()
                                        { Buffer* buf = b; Buffer::Destroy(buf); });
                storageDevice = nullptr;
            }
        }

        auto destroyBufferVec = [](std::vector<Buffer *> &vec)
        {
            for (auto &buf : vec)
            {
                if (buf)
                {
                    RHII.AddToDeletionQueue([b = buf]()
                                            { Buffer *fb = b; Buffer::Destroy(fb); });
                    buf = nullptr;
                }
            }
        };

        destroyBufferVec(m_drawInstanceIds);
        destroyBufferVec(m_cullingCountersBuffers);
        destroyBufferVec(m_lodUniforms);
        destroyBufferVec(m_indirectOpaqueSS);
        destroyBufferVec(m_indirectAlphaCutSS);
        destroyBufferVec(m_indirectOpaqueDS);
        destroyBufferVec(m_indirectAlphaCutDS);
        destroyBufferVec(m_indirectAlphaBlend);
        destroyBufferVec(m_indirectTransmission);
        destroyBufferVec(m_indirectSelected);
        destroyBufferVec(m_indirectVoxels);
        destroyBufferVec(m_indirectTerrain);
        destroyBufferVec(m_shadowIndirectRegular);
        destroyBufferVec(m_shadowIndirectVoxels);
        destroyBufferVec(m_shadowIndirectMask);
        destroyBufferVec(m_shadowIndirectTint);
        destroyBufferVec(m_shadowCullCounters);
        destroyBufferVec(m_sortKeysAlphaBlend);
        destroyBufferVec(m_sortKeysTransmission);

        // Two-phase Hi-Z occlusion A/B sets + counters + persistent visibility.
        destroyBufferVec(m_occCountersA);
        destroyBufferVec(m_occCountersB);
        destroyBufferVec(m_occOpaqueSSA);
        destroyBufferVec(m_occAlphaCutSSA);
        destroyBufferVec(m_occOpaqueDSA);
        destroyBufferVec(m_occAlphaCutDSA);
        destroyBufferVec(m_occOpaqueSSB);
        destroyBufferVec(m_occAlphaCutSSB);
        destroyBufferVec(m_occOpaqueDSB);
        destroyBufferVec(m_occAlphaCutDSB);
        if (m_visibility)
        {
            RHII.AddToDeletionQueue([b = m_visibility]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });
            m_visibility = nullptr;
        }

        if (m_indirectAll)
        {
            RHII.AddToDeletionQueue([b = m_indirectAll]()
                                    { Buffer* buf = b; Buffer::Destroy(buf); });
            m_indirectAll = nullptr;
        }

        if (m_materialTable)
        {
            RHII.AddToDeletionQueue([b = m_materialTable]()
                                    { Buffer* buf = b; Buffer::Destroy(buf); });
            m_materialTable = nullptr;
        }

        if (m_materialByteBuffer)
        {
            RHII.AddToDeletionQueue([b = m_materialByteBuffer]()
                                    { Buffer* buf = b; Buffer::Destroy(buf); });
            m_materialByteBuffer = nullptr;
            m_materialByteBufferUsed = 0;
        }

        // The combined geometry buffer (and the voxel-arena tail living inside it) was just destroyed.
        // Clear the arena bookkeeping so nothing writes into the dead region before the voxel world
        // re-reserves it: AddArenaMesh's capacity guard now bails, and HasArenaVoxels() goes false so
        // the voxel teardown skips its arena flush. Fixes "CopyBufferStaged: dst range overflow" on a
        // geometry reload (e.g. play-stop / snapshot restore) while voxels were live. ReserveArenaCapacity
        // re-publishes these after its own regrow, so the grow-and-preserve path is unaffected.
        // The dedicated voxel buffers die with the arena (geometry teardown / rebuild). HasArenaVoxels()
        // goes false here so no draw binds them after this; ReserveArenaCapacity re-creates them.
        if (m_voxelVertexBuf)
            RHII.AddToDeletionQueue([b = m_voxelVertexBuf]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });
        if (m_voxelIndexBuf)
            RHII.AddToDeletionQueue([b = m_voxelIndexBuf]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });
        m_voxelVertexBuf = nullptr;
        m_voxelIndexBuf = nullptr;

        m_arenaSlots.clear();
        m_arenaFreeSlots.clear();
        m_arenaSlotBase = 0;
        m_arenaVertexBase = 0;
        m_arenaVertexCapacity = 0;
        m_arenaVertexUsed = 0;
        m_arenaIdxByteBase = 0;
        m_arenaIdxCapacity = 0;
        m_arenaIdxUsed = 0;
    }
    void Scene::RebuildRasterInstances(CommandBuffer *cmd)
    {
        // Instance-only rebuild: buffers that still fit are rewritten in place and the GPU copies go
        // through RecordPendingInstanceUploads (now, when the caller passes a drained cmd; otherwise
        // at the front of the next frame's command buffer, with no Submit+Wait). Only the host-visible
        // mesh-constants / material buffers are recreated, so in-flight frames keep their old copies.
        m_meshCount = 0;
        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            if (m_nodeRuntime[i].gpuPending || !IsNodeHierarchyEnabled(m_nodeIds[i]))
                continue;
            for (int meshIdx : m_nodeComponentCache[i].meshRefs->meshRefs)
            {
                if (IsValidMeshIndex(meshIdx) &&
                    m_meshes[meshIdx].indexCount > 0 &&
                    IsRasterIndirectMesh(m_meshes[meshIdx]))
                {
                    m_meshCount++;
                }
            }
        }

        CreateStorageBuffers();
        MarkUniformsDirty();
        CreateIndirectBuffers(cmd);
        UpdateImageViews();
        CreateMaterialTable();
        CreateMeshConstants(cmd);
        if (cmd)
            RecordPendingInstanceUploads(cmd);
    }

    int Scene::ReserveArenaCapacity(uint32_t vtxHeadroomBytes, uint32_t idxHeadroomBytes,
                                    uint32_t posUvHeadroomBytes, uint32_t extraDrawCapacity)
    {
        if (!m_buffer)
            return -1;
        (void)posUvHeadroomBytes; // voxel verts are packed (single 8 B stream) — no separate posUv stream

        // Voxel arena geometry lives in DEDICATED voxel-owned buffers, NOT the shared m_buffer. This
        // leaves m_buffer + the regular-mesh dual-stream layout untouched, removes the fragile re-lay-out
        // path (the home of the spike's "invisible voxel" bugs), and lets voxel geometry be packed/grown
        // independently. Verts are packed (8 B); the same buffer feeds the voxel GBuffer draw and the
        // voxel shadow draw (each VS unpacks what it needs). Indices get their own voxel buffer too, so
        // the arena never reshapes m_buffer.
        const size_t vtxStride = sizeof(VoxelVertex);
        const size_t idxStride = sizeof(uint16_t);
        const uint32_t arenaVertCap = static_cast<uint32_t>(vtxHeadroomBytes / vtxStride);
        const uint32_t arenaIdxCap = static_cast<uint32_t>((idxHeadroomBytes + idxStride - 1) / idxStride);

        Queue *q = RHII.GetMainQueue();
        q->WaitIdle();

        // Free any prior voxel buffers (a re-Init) through the deletion queue.
        if (m_voxelVertexBuf)
            RHII.AddToDeletionQueue([b = m_voxelVertexBuf]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });
        if (m_voxelIndexBuf)
            RHII.AddToDeletionQueue([b = m_voxelIndexBuf]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });

        // TRANSFER_SRC so GrowArenaVoxelCapacity can copy the live geometry into a larger buffer.
        m_voxelVertexBuf = Buffer::Create({
            .size = std::max<size_t>(vtxStride, static_cast<size_t>(arenaVertCap) * vtxStride),
            .usage = PE_BUFFER_USAGE_VERTEX_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "voxel_vertex_buffer",
        });
        m_voxelIndexBuf = Buffer::Create({
            .size = std::max<size_t>(idxStride, static_cast<size_t>(arenaIdxCap) * idxStride),
            .usage = PE_BUFFER_USAGE_INDEX_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "voxel_index_buffer",
        });

        // Arena bookkeeping: offsets are base-0 into the dedicated voxel buffers.
        m_arenaVertexBase = 0;                // first arena vertex index (packed voxel stream)
        m_arenaVertexCapacity = arenaVertCap; // in vertices
        m_arenaVertexUsed = 0;
        m_arenaIdxByteBase = 0; // base-0 into the voxel index buffer
        m_arenaIdxCapacity = static_cast<size_t>(arenaIdxCap) * idxStride;
        m_arenaIdxUsed = 0;
        // Arena meshes occupy the TAIL slots [m_arenaSlotBase, m_meshCount). Regular meshes never
        // move (and MUST NOT trigger a geometry-dirty rebuild after this point — that destroys the
        // arena). The CPU shadow grows/shrinks with AddArenaMesh/RemoveArenaMesh.
        m_arenaSlotBase = m_meshCount;
        m_arenaSlots.clear();
        m_arenaFreeSlots.clear();

        if (extraDrawCapacity > 0)
        {
            const uint32_t needed = m_meshCount + extraDrawCapacity;
            uint32_t newCap = std::max(1u, m_indirectCapacity);
            while (newCap < needed)
                newCap <<= 1;

            // m_indirectAll is m_indirectCapacity-sized by CreateIndirectBuffers and kept across
            // instance rebuilds while it fits, so regrow it only when newCap does not fit. Mesh
            // constants below are still EXACT-sized to m_meshCount and use the same size guard.
            if (!m_indirectAll ||
                static_cast<uint64_t>(m_indirectAll->Size()) < uint64_t(newCap) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE)
            {
                Buffer *newIndAll = Buffer::Create({
                    .size = newCap * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
                    .usage = PE_BUFFER_USAGE_INDIRECT_BUFFER |
                             PE_BUFFER_USAGE_STORAGE_BUFFER |
                             PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
                    .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
                    .name = "indirect_Geometry_buffer_all",
                });
                if (m_indirectAll && m_meshCount > 0)
                {
                    CommandBuffer *c = q->AcquireCommandBuffer();
                    c->Begin();
                    c->CopyBuffer(m_indirectAll, newIndAll,
                                  m_meshCount * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, 0, 0);
                    c->End();
                    q->Submit(1, &c, nullptr, nullptr);
                    c->Wait();
                    c->Return();
                }
                RHII.AddToDeletionQueue(
                    [b = m_indirectAll]()
                    { Buffer *buf = b; Buffer::Destroy(buf); });
                m_indirectAll = newIndAll;
            }

            if (newCap > m_indirectCapacity)
            {
                const uint32_t swapCount = static_cast<uint32_t>(m_indirectOpaqueSS.size());

                // Lambda: grow a per-swapchain-image indirect buffer vector (capacity-scaled)
                auto growIndirectVec = [&](std::vector<Buffer *> &vec, const std::string &name,
                                           PeBufferUsageFlags usage, size_t elementSize)
                {
                    for (uint32_t i = 0; i < swapCount; ++i)
                    {
                        Buffer *nb = Buffer::Create({
                            .size = newCap * elementSize,
                            .usage = usage,
                            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
                            .name = name + std::to_string(i),
                        });
                        RHII.AddToDeletionQueue(
                            [b = vec[i]]()
                            { Buffer *buf = b; Buffer::Destroy(buf); });
                        vec[i] = nb;
                    }
                };

                const PeBufferUsageFlags indFlags = PE_BUFFER_USAGE_INDIRECT_BUFFER |
                                                    PE_BUFFER_USAGE_STORAGE_BUFFER |
                                                    PE_BUFFER_USAGE_TRANSFER_DST;
                const PeBufferUsageFlags sortFlags =
                    PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST;

                growIndirectVec(m_indirectOpaqueSS, "indirect_OpaqueSS_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_indirectAlphaCutSS, "indirect_AlphaCutSS_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_indirectOpaqueDS, "indirect_OpaqueDS_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_indirectAlphaCutDS, "indirect_AlphaCutDS_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_indirectAlphaBlend, "indirect_AlphaBlend_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_indirectTransmission, "indirect_Transmission_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_indirectSelected, "indirect_Selected_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_indirectVoxels, "indirect_Voxels_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_indirectTerrain, "indirect_Terrain_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_shadowIndirectRegular, "shadow_indirect_regular_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_shadowIndirectVoxels, "shadow_indirect_voxels_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_shadowIndirectMask, "shadow_indirect_mask_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_shadowIndirectTint, "shadow_indirect_tint_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_sortKeysAlphaBlend, "sortKeys_AlphaBlend_", sortFlags,
                                sizeof(float));
                growIndirectVec(m_sortKeysTransmission, "sortKeys_Transmission_", sortFlags,
                                sizeof(float));
                growIndirectVec(m_occOpaqueSSA, "occ_OpaqueSSA_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_occAlphaCutSSA, "occ_AlphaCutSSA_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_occOpaqueDSA, "occ_OpaqueDSA_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_occAlphaCutDSA, "occ_AlphaCutDSA_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_occOpaqueSSB, "occ_OpaqueSSB_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_occAlphaCutSSB, "occ_AlphaCutSSB_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_occOpaqueDSB, "occ_OpaqueDSB_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
                growIndirectVec(m_occAlphaCutDSB, "occ_AlphaCutDSB_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);

                // Grow visibility buffer (copy existing bits, fill remainder with 1)
                {
                    Buffer *newVis = Buffer::Create({
                        .size = newCap * sizeof(uint32_t),
                        .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                        .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
                        .name = "occ_visibility",
                    });
                    CommandBuffer *c = q->AcquireCommandBuffer();
                    c->Begin();
                    if (m_visibility && m_meshCount > 0)
                        c->CopyBuffer(m_visibility, newVis, m_meshCount * sizeof(uint32_t), 0, 0);
                    if (newCap > m_meshCount)
                        c->FillBuffer(newVis, m_meshCount * sizeof(uint32_t),
                                      (newCap - m_meshCount) * sizeof(uint32_t), 1u);
                    c->End();
                    q->Submit(1, &c, nullptr, nullptr);
                    c->Wait();
                    c->Return();
                    RHII.AddToDeletionQueue(
                        [b = m_visibility]()
                        { Buffer *buf = b; Buffer::Destroy(buf); });
                    m_visibility = newVis;
                }

                m_indirectCapacity = newCap;
                CreateDrawInstanceBuffers();
            }

            // Grow mesh constants (+ DX12 device mirror) to newCap whenever they do not fit. They are
            // created EXACT-sized to m_meshCount by CreateMeshConstants, not m_indirectCapacity-padded,
            // so an append at slot m_meshCount overruns them unless they are regrown here even when
            // newCap == m_indirectCapacity.
            if (m_meshConstants && static_cast<uint32_t>(m_meshConstants->Size() / sizeof(Mesh_Constants)) < newCap)
            {
                const size_t newMcSize = newCap * sizeof(Mesh_Constants);
                const bool useMcMirror = RHII.GetApi() == PE_GRAPHICS_API_DX12;
                Buffer *newMc = Buffer::Create({
                    .size = newMcSize,
                    .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST |
                             (useMcMirror ? PE_BUFFER_USAGE_TRANSFER_SRC : PE_BUFFER_USAGE_NONE),
                    .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE,
                    .name = "Scene_meshConstants",
                });
                if (m_meshConstants && m_meshCount > 0 && RHII.GetApi() == PE_GRAPHICS_API_WEBGPU)
                {
                    // A host-visible WebGPU buffer is uploaded from its CPU shadow, which a GPU copy into it would
                    // bypass (and the backend refuses), so the old contents move shadow to shadow.
                    m_meshConstants->Map();
                    BufferRange previous{m_meshConstants->Data(), m_meshCount * sizeof(Mesh_Constants), 0};
                    newMc->Copy(1, &previous, true);
                }
                else if (m_meshConstants && m_meshCount > 0)
                {
                    CommandBuffer *c = q->AcquireCommandBuffer();
                    c->Begin();
                    c->CopyBuffer(m_meshConstants, newMc, m_meshCount * sizeof(Mesh_Constants), 0, 0);
                    c->End();
                    q->Submit(1, &c, nullptr, nullptr);
                    c->Wait();
                    c->Return();
                }
                RHII.AddToDeletionQueue(
                    [b = m_meshConstants]()
                    { Buffer *buf = b; Buffer::Destroy(buf); });
                m_meshConstants = newMc;

                if (useMcMirror)
                {
                    Buffer *newMcDev = Buffer::Create({
                        .size = newMcSize,
                        .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                        .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                        .name = "Scene_meshConstantsDevice",
                    });
                    if (m_meshConstantsDevice && m_meshCount > 0)
                    {
                        CommandBuffer *c = q->AcquireCommandBuffer();
                        c->Begin();
                        c->CopyBuffer(m_meshConstantsDevice, newMcDev,
                                      m_meshCount * sizeof(Mesh_Constants), 0, 0);
                        c->End();
                        q->Submit(1, &c, nullptr, nullptr);
                        c->Wait();
                        c->Return();
                    }
                    RHII.AddToDeletionQueue([b = m_meshConstantsDevice]()
                                            { Buffer *buf = b; Buffer::Destroy(buf); });
                    m_meshConstantsDevice = newMcDev;
                }
            }
        }

        // The arena buffer already contains all scene geometry (copied from the pre-Reserve
        // buffer).  Clear the dirty flag so that the next FlushPendingGpuWork does NOT call
        // UploadBuffers / CreateGeometryBuffer, which would replace m_buffer with a smaller
        // buffer sized only for the CPU-side mesh list, invalidating the arena extension.
        m_geometryDirty = false;

        // Bump the geometry version so every geoVersion-gated consumer (notably the GBuffer texture
        // descriptor set 1, which binds MeshConstants/materialTable/materialByteBuffer/imageViews)
        // re-points to the buffers this reservation just RECREATED. Without this the GBuffer VS/PS
        // keep reading the freed old m_meshConstants/m_materialTable.
        m_geometryVersion++;

        // This reservation REALLOCATED m_buffer. The BLASes hold raw device addresses into m_buffer
        // (SceneRayTracing.cpp), so after the realloc they point at the freed old buffer: latent UB
        // where RT traversal reads stale memory and can page-fault once that buffer is fence-freed.
        // Mark BLAS dirty so the RT-flush rebuilds them against the relaid-out buffer before the next
        // RT dispatch. Safe under the arena invariant above: that rebuild only reads m_meshes geometry,
        // it never recreates m_buffer. (m_blasDirty already drives a full BLAS+TLAS rebuild.)
        if (RHII.GetCaps().rayTracing)
            m_blasDirty = true;

        return 0;
    }

    bool Scene::GrowArenaVoxelCapacity(CommandBuffer *cmd, uint32_t newVtxCapVertices, size_t newIdxCapBytes)
    {
        if (!cmd || !m_voxelVertexBuf || !m_voxelIndexBuf)
            return false;

        const size_t vtxStride = sizeof(VoxelVertex);
        const bool growVtx = newVtxCapVertices > m_arenaVertexCapacity;
        const bool growIdx = newIdxCapBytes > m_arenaIdxCapacity;
        if (!growVtx && !growIdx)
            return false;

        // Grow without a GPU drain: the live-geometry copy is recorded into the caller's frame voxel cmd
        // (submitted on the main queue before the cull dispatch, like the streamed AddArenaMesh copies).
        // In-flight frames keep reading the OLD buffers — those stay alive and are freed fence-deferred via
        // the deletion queue. The transfer->transfer barrier orders this copy before the same frame's
        // section uploads, which may target reused holes inside the copied region; FlushArenaBarriers then
        // makes the whole buffer visible to the vertex-input stage.
        auto orderCopyBeforeUploads = [&](Buffer *nb, size_t bytes)
        {
            BufferBarrierInfo b{};
            b.buffer = nb;
            b.stageMask = PE_STAGE_TRANSFER;
            b.accessMask = PE_ACCESS_TRANSFER_WRITE;
            b.offset = 0;
            b.size = bytes;
            cmd->BufferBarrier(b);
        };

        if (growVtx)
        {
            const size_t oldBytes = static_cast<size_t>(m_arenaVertexCapacity) * vtxStride;
            Buffer *nb = Buffer::Create({
                .size = static_cast<size_t>(newVtxCapVertices) * vtxStride,
                .usage = PE_BUFFER_USAGE_VERTEX_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
                .name = "voxel_vertex_buffer",
            });
            if (oldBytes > 0)
            {
                cmd->CopyBuffer(m_voxelVertexBuf, nb, oldBytes, 0, 0);
                orderCopyBeforeUploads(nb, oldBytes);
            }
            RHII.AddToDeletionQueue([b = m_voxelVertexBuf]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });
            m_voxelVertexBuf = nb;
            m_arenaVertexCapacity = newVtxCapVertices;
        }
        if (growIdx)
        {
            const size_t oldBytes = m_arenaIdxCapacity;
            Buffer *nb = Buffer::Create({
                .size = newIdxCapBytes,
                .usage = PE_BUFFER_USAGE_INDEX_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
                .name = "voxel_index_buffer",
            });
            if (oldBytes > 0)
            {
                cmd->CopyBuffer(m_voxelIndexBuf, nb, oldBytes, 0, 0);
                orderCopyBeforeUploads(nb, oldBytes);
            }
            RHII.AddToDeletionQueue([b = m_voxelIndexBuf]()
                                    { Buffer *buf = b; Buffer::Destroy(buf); });
            m_voxelIndexBuf = nb;
            m_arenaIdxCapacity = newIdxCapBytes;
        }

        return true;
    }

    int Scene::AddArenaMesh(uint32_t vertexIndex, size_t idxByteOffset,
                            const std::vector<VoxelVertex> &verts,
                            const std::vector<uint16_t> &indices, const AABB &localBox,
                            uint32_t reuseDataOffset, const MeshRuntime &runtimeForImages,
                            bool transparent, CommandBuffer *externalCmd)
    {
        if (!m_buffer || !m_indirectAll || !m_meshConstants || !m_visibility)
            return -1;
        if (!m_voxelVertexBuf || !m_voxelIndexBuf)
            return -1;

        const uint32_t vertCount = static_cast<uint32_t>(verts.size());

        const size_t vtxBytes = verts.size() * sizeof(VoxelVertex);
        const size_t idxBytes = indices.size() * sizeof(uint16_t);

        // Placement is supplied by the GeometryArena's free lists (NOT a bump pointer — ranges are
        // reused after Release). Validate it lands inside the reserved arena region.
        if (vertexIndex < m_arenaVertexBase ||
            static_cast<size_t>(vertexIndex - m_arenaVertexBase) + vertCount > m_arenaVertexCapacity)
        {
            PE_WARN("Scene::AddArenaMesh: vertex placement out of arena range (vtxIdx=%u count=%u base=%u cap=%u)",
                    vertexIndex, vertCount, m_arenaVertexBase, m_arenaVertexCapacity);
            return -1;
        }
        if (idxByteOffset < m_arenaIdxByteBase ||
            (idxByteOffset - m_arenaIdxByteBase) + idxBytes > m_arenaIdxCapacity)
        {
            PE_WARN("Scene::AddArenaMesh: index placement out of arena range (off=%zu bytes=%zu base=%zu cap=%zu)",
                    idxByteOffset, idxBytes, m_arenaIdxByteBase, m_arenaIdxCapacity);
            return -1;
        }
        // Reuse a tombstoned slot (returned to the pool only after the retire delay, so no in-flight
        // frame still reads its Mesh_Constants) before growing into a fresh slot. Fresh slots are bounded
        // by the indirect capacity; reused slots are already within it.
        const bool reuseSlot = !m_arenaFreeSlots.empty();
        if (!reuseSlot && m_meshCount >= m_indirectCapacity)
        {
            PE_WARN("Scene::AddArenaMesh: indirect capacity exceeded (meshCount=%u cap=%u)",
                    m_meshCount, m_indirectCapacity);
            return -1;
        }

        int idx;
        if (reuseSlot)
        {
            // Reuse the LOWEST free slot so live slots stay packed at the bottom and freed slots collect
            // at the top, where FreeArenaSlot trims them off m_meshCount — keeping GetMeshCount() (which
            // sizes the per-frame cull + indirect draw recording, a DX12 hot path) at the live working set
            // instead of the all-time streaming peak.
            size_t minI = 0;
            for (size_t i = 1; i < m_arenaFreeSlots.size(); ++i)
                if (m_arenaFreeSlots[i] < m_arenaFreeSlots[minI])
                    minI = i;
            idx = static_cast<int>(m_arenaFreeSlots[minI]);
            m_arenaFreeSlots[minI] = m_arenaFreeSlots.back();
            m_arenaFreeSlots.pop_back();
        }
        else
        {
            idx = static_cast<int>(m_meshCount);
        }
        Queue *q = RHII.GetMainQueue();

        // Base-0 byte offsets into the dedicated voxel buffers. The shared vertex index keeps the GBuffer
        // Vertex stream and the shadow PositionUvVertex stream aligned: arena vertex k lives at index k in
        // BOTH voxel buffers, so one vertexOffset is valid for the voxel GBuffer draw and the voxel
        // shadow draw alike.
        const size_t vtxByteOff = static_cast<size_t>(vertexIndex) * sizeof(VoxelVertex);

        // Voxel index buffer is bound at byte 0 as UINT16 -> firstIndex = byteOff/2. vertexOffset = the
        // packed voxel vertex index (the same vertexOffset drives the GBuffer and shadow voxel draws).
        const uint32_t firstIndex = static_cast<uint32_t>(idxByteOffset / sizeof(uint16_t));
        const int32_t vertexOffset = static_cast<int32_t>(vertexIndex);

        PeDrawIndexedIndirectCommand drawCmd{};
        drawCmd.indexCount = static_cast<uint32_t>(indices.size());
        drawCmd.instanceCount = 1;
        drawCmd.firstIndex = firstIndex;
        drawCmd.vertexOffset = vertexOffset;
        drawCmd.firstInstance = static_cast<uint32_t>(idx);

        // Record the geometry/indirect/visibility GPU work. When externalCmd is supplied these copies
        // ride the caller's frame upload buffer (submitted on the main queue BEFORE the cull dispatch),
        // and per-section barriers are skipped in favour of one coarse whole-buffer barrier per frame
        // (FlushArenaBarriers): the reads all happen later in the render passes, so a few whole-buffer
        // barriers are equivalent to N per-copy ones and avoid the per-section barrier churn. The
        // standalone path Submit+Waits each section, so it barriers inline.
        const bool inlineBarriers = (externalCmd == nullptr);
        auto recordGeometry = [&](CommandBuffer *cmd)
        {
            cmd->CopyBufferStaged(m_voxelVertexBuf, const_cast<VoxelVertex *>(verts.data()), vtxBytes, vtxByteOff);
            cmd->CopyBufferStaged(m_voxelIndexBuf, const_cast<uint16_t *>(indices.data()), idxBytes, idxByteOffset);
            cmd->CopyBufferStaged(m_indirectAll, &drawCmd, PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
                                  static_cast<size_t>(idx) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
            cmd->FillBuffer(m_visibility, static_cast<size_t>(idx) * sizeof(uint32_t), sizeof(uint32_t), 1u);
            if (inlineBarriers)
            {
                BufferBarrierInfo b{};
                b.buffer = m_voxelVertexBuf;
                b.stageMask = PE_STAGE_VERTEX_INPUT;
                b.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ;
                b.offset = vtxByteOff;
                b.size = vtxBytes;
                cmd->BufferBarrier(b);
                b.buffer = m_voxelIndexBuf;
                b.accessMask = PE_ACCESS_INDEX_READ;
                b.offset = idxByteOffset;
                b.size = idxBytes;
                cmd->BufferBarrier(b);
                b.buffer = m_indirectAll;
                b.stageMask = PE_STAGE_DRAW_INDIRECT | PE_STAGE_COMPUTE_SHADER;
                b.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ;
                b.offset = static_cast<size_t>(idx) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
                b.size = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
                cmd->BufferBarrier(b);
                b.buffer = m_visibility;
                b.stageMask = PE_STAGE_COMPUTE_SHADER;
                b.accessMask = PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
                b.offset = static_cast<size_t>(idx) * sizeof(uint32_t);
                b.size = sizeof(uint32_t);
                cmd->BufferBarrier(b);
            }
        };

        if (externalCmd)
        {
            recordGeometry(externalCmd);
        }
        else
        {
            CommandBuffer *cmd = q->AcquireCommandBuffer();
            cmd->Begin();
            recordGeometry(cmd);
            cmd->End();
            q->Submit(1, &cmd, nullptr, nullptr);
            cmd->Wait();
            cmd->Return();
        }

        // Write mesh constants (CPU-mapped buffer; immediate host write).
        const size_t mcOffset = static_cast<size_t>(idx) * sizeof(Mesh_Constants);
        {
            Mesh_Constants mc{};
            mc.alphaCut = 0.0f;
            mc.baseColorAlpha = 1.0f;
            mc.meshDataOffset = reuseDataOffset;
            mc.textureMask = 0u;
            mc.materialId = runtimeForImages.materialGpuIndex;
            for (int k = 0; k < 5; ++k)
                mc.meshImageIndex[k] = runtimeForImages.imageViewIndices[k];
            mc.materialByteOffset = 0xFFFFFFFF;
            // bit2 (0x4) = voxel (cull routes to the voxel bucket / skips standard buckets); bit3 (0x8) =
            // transparent voxel (cull keeps it OUT of the opaque voxel bucket — drawn by the transparent pass).
            mc.editorFlags = transparent ? 0xCu : 0x4u;
            mc.renderType = static_cast<uint32_t>(RenderType::Opaque);
            mc.aabbMinX = localBox.min.x;
            mc.aabbMinY = localBox.min.y;
            mc.aabbMinZ = localBox.min.z;
            mc.aabbMaxX = localBox.max.x;
            mc.aabbMaxY = localBox.max.y;
            mc.aabbMaxZ = localBox.max.z;

            m_meshConstants->Map();
            BufferRange range{};
            range.data = &mc;
            range.offset = mcOffset;
            range.size = sizeof(Mesh_Constants);
            m_meshConstants->Copy(1, &range, true);
            m_meshConstants->Flush(sizeof(Mesh_Constants), mcOffset);
            m_meshConstants->Unmap();
        }

        // DX12: publish the new entry into the GPU-cached DEFAULT mirror (the shaders read the mirror,
        // not the staging buffer). Recorded into externalCmd so it is ordered on the queue before the
        // frame's cull dispatch; otherwise one-shot.
        if (m_meshConstantsDevice)
        {
            auto recordMirror = [&](CommandBuffer *cmd)
            {
                cmd->CopyBuffer(m_meshConstants, m_meshConstantsDevice, sizeof(Mesh_Constants),
                                mcOffset, mcOffset);
                if (inlineBarriers)
                {
                    BufferBarrierInfo barrier{};
                    barrier.buffer = m_meshConstantsDevice;
                    barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER;
                    barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
                    barrier.offset = mcOffset;
                    barrier.size = sizeof(Mesh_Constants);
                    cmd->BufferBarrier(barrier);
                    m_meshConstantsDevice->GetTrackInfo() = barrier;
                }
            };

            if (externalCmd)
            {
                recordMirror(externalCmd);
            }
            else
            {
                CommandBuffer *cmd2 = q->AcquireCommandBuffer();
                cmd2->Begin();
                recordMirror(cmd2);
                cmd2->End();
                q->Submit(1, &cmd2, nullptr, nullptr);
                cmd2->Wait();
                cmd2->Return();
            }
        }

        // CPU shadow (parallel to slots [m_arenaSlotBase, m_meshCount)). A reused slot writes in place;
        // a fresh slot appends (relIdx == m_arenaSlots.size()) and bumps the high-water m_meshCount.
        ArenaSlot slot{};
        slot.indexCount = drawCmd.indexCount;
        slot.firstIndex = firstIndex;
        slot.vertexOffset = vertexOffset;
        slot.idxByteOffset = idxByteOffset;
        slot.idxBytes = idxBytes;
        slot.vertexCount = vertCount;
        slot.transparent = transparent;
        if (reuseSlot)
        {
            m_arenaSlots[static_cast<uint32_t>(idx) - m_arenaSlotBase] = slot;
        }
        else
        {
            m_arenaSlots.push_back(slot);
            ++m_meshCount;
        }

        m_arenaVertexUsed += vertCount;
        m_arenaIdxUsed += idxBytes;
        // New mesh-constants entry published — re-point geoVersion-gated descriptor sets.
        m_geometryVersion++;
        return idx;
    }

    int Scene::RemoveArenaMesh(int idx, CommandBuffer *externalCmd)
    {
        if (!m_indirectAll || !m_visibility || !m_meshConstants)
            return -1;
        if (idx < static_cast<int>(m_arenaSlotBase) || static_cast<uint32_t>(idx) >= m_meshCount)
        {
            PE_WARN("[Arena] RemoveArenaMesh: idx=%d out of arena range [%u, %u)", idx, m_arenaSlotBase, m_meshCount);
            return -1;
        }

        const uint32_t relIdx = static_cast<uint32_t>(idx) - m_arenaSlotBase;
        const ArenaSlot removed = m_arenaSlots[relIdx]; // copy: cleared below

        // Streaming (externalCmd) batches barriers per frame via FlushArenaBarriers; the standalone path
        // Submit+Waits and barriers inline. See AddArenaMesh for the coarse-barrier rationale.
        const bool inlineBarriers = (externalCmd == nullptr);
        Queue *q = RHII.GetMainQueue();
        auto record = [&](CommandBuffer *cmd)
        {
            // Tombstone the slot in place: zero its indirect draw + visibility so the cull and GBuffer
            // emit nothing, and neuter its index bytes so any stale two-phase-occlusion filtered draw
            // (the filtered buffer is NOT cleared per-frame) degenerates to a no-op. We deliberately do
            // NOT swap-remove/relocate: relocation CPU-rewrites the slot's Mesh_Constants — including the
            // AABB origin the voxel VS adds to every vertex for world position — while in-flight frames
            // still read it (Vulkan reads the host-mapped buffer directly; there is no device mirror),
            // which flung garbage triangles at the streaming front. The slot is reused later via the free
            // pool (FreeArenaSlot, after the GeometryArena retire delay), so its constants are overwritten
            // only once no in-flight frame can still reference it.
            PeDrawIndexedIndirectCommand deadDraw{}; // all-zero: indexCount/instanceCount = 0
            cmd->CopyBufferStaged(m_indirectAll, &deadDraw, PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
                                  static_cast<size_t>(idx) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
            cmd->FillBuffer(m_visibility, static_cast<size_t>(idx) * sizeof(uint32_t), sizeof(uint32_t), 0u);
            if (removed.idxBytes > 0)
                cmd->FillBuffer(m_voxelIndexBuf, removed.idxByteOffset, removed.idxBytes, 0u);

            if (inlineBarriers)
            {
                BufferBarrierInfo b{};
                b.buffer = m_indirectAll;
                b.stageMask = PE_STAGE_DRAW_INDIRECT | PE_STAGE_COMPUTE_SHADER;
                b.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ;
                b.offset = static_cast<size_t>(idx) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
                b.size = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
                cmd->BufferBarrier(b);
                b.buffer = m_visibility;
                b.stageMask = PE_STAGE_COMPUTE_SHADER;
                b.accessMask = PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
                b.offset = static_cast<size_t>(idx) * sizeof(uint32_t);
                b.size = sizeof(uint32_t);
                cmd->BufferBarrier(b);
                if (removed.idxBytes > 0)
                {
                    b.buffer = m_voxelIndexBuf;
                    b.stageMask = PE_STAGE_VERTEX_INPUT;
                    b.accessMask = PE_ACCESS_INDEX_READ;
                    b.offset = removed.idxByteOffset;
                    b.size = removed.idxBytes;
                    cmd->BufferBarrier(b);
                }
            }
        };

        if (externalCmd)
        {
            record(externalCmd);
        }
        else
        {
            CommandBuffer *cmd = q->AcquireCommandBuffer();
            cmd->Begin();
            record(cmd);
            cmd->End();
            q->Submit(1, &cmd, nullptr, nullptr);
            cmd->Wait();
            cmd->Return();
        }

        // CPU shadow: mark the slot dead in place. m_meshCount stays as the high-water dispatch count
        // (dead slots dispatch a degenerate draw); the slot returns to the reuse pool via FreeArenaSlot.
        m_arenaSlots[relIdx] = ArenaSlot{};
        m_arenaVertexUsed -= removed.vertexCount;
        m_arenaIdxUsed -= removed.idxBytes;
        m_geometryVersion++;
        return -1;
    }

    void Scene::FreeArenaSlot(int idx)
    {
        if (idx < static_cast<int>(m_arenaSlotBase) || static_cast<uint32_t>(idx) >= m_meshCount)
            return;
        m_arenaFreeSlots.push_back(static_cast<uint32_t>(idx));

        // Trim the trailing run of free slots so GetMeshCount() (the per-frame cull + indirect draw count,
        // which dominates DX12 streaming cost) tracks the live working set, not the all-time peak. Only
        // FREE slots (dead + past the retire delay) are trimmed, so the count never drops below a slot an
        // in-flight frame still references.
        bool trimmed = true;
        while (trimmed && m_meshCount > m_arenaSlotBase)
        {
            trimmed = false;
            const uint32_t top = m_meshCount - 1;
            for (size_t i = 0; i < m_arenaFreeSlots.size(); ++i)
            {
                if (m_arenaFreeSlots[i] == top)
                {
                    m_arenaFreeSlots[i] = m_arenaFreeSlots.back();
                    m_arenaFreeSlots.pop_back();
                    m_arenaSlots.pop_back();
                    --m_meshCount;
                    trimmed = true;
                    break;
                }
            }
        }
    }

    std::vector<Scene::OpenPBRForwardDraw> Scene::GetOpenPBRForwardDraws(const vec3 &cameraPosition) const
    {
        std::vector<OpenPBRForwardDraw> draws;
        if (m_openpbrForwardModules.empty())
            return draws;

        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            const NodeRuntime &rt = m_nodeRuntime[i];
            const bool drawn = !rt.gpuPending && IsNodeHierarchyEnabled(m_nodeIds[i]) && rt.gpuData.renderVisible != 0u;
            if (!drawn)
                continue;

            const auto &refs = m_nodeComponentCache[i].meshRefs->meshRefs;
            for (uint32_t slot = 0; slot < static_cast<uint32_t>(refs.size()); slot++)
            {
                const int meshIdx = refs[slot];
                const bool indirect = slot < rt.meshRefIndirect.size() && rt.meshRefIndirect[slot] != UINT32_MAX;
                if (!IsValidMeshIndex(meshIdx) || !indirect)
                    continue;

                const Mesh &mesh = m_meshes[meshIdx];
                if (mesh.indexCount == 0 || !MeshUsesOpenPBRForward(mesh))
                    continue;

                // Hybrid traces Transmission meshes (SetOpenPBRForwardRaster): shaded here too, they would cover the trace,
                // so the forward pass only gives depth of field their depth.
                const bool dofOnly = m_openpbrTraceTransmission && mesh.renderType == RenderType::Transmission;

                const uint32_t module = mesh.materialInstance->gpuOpenPBRModule;
                if (module == UINT32_MAX) // not packed yet: the byte rebuild that follows the assignment packs it
                    continue;

                const vec3 localCentre = (mesh.boundingBox.min + mesh.boundingBox.max) * 0.5f;
                const vec3 centre = vec3(rt.gpuData.worldMatrix * vec4(localCentre, 1.0f));
                draws.push_back({module,
                                 rt.meshRefIndirect[slot],
                                 mesh.indexCount,
                                 mesh.indexOffset,
                                 static_cast<int32_t>(mesh.vertexOffset),
                                 length(centre - cameraPosition),
                                 dofOnly});
            }
        }

        std::sort(draws.begin(),
                  draws.end(),
                  [](const OpenPBRForwardDraw &a, const OpenPBRForwardDraw &b)
                  {
                      return a.distance > b.distance;
                  });
        return draws;
    }

    std::vector<Scene::VoxelTransparentDraw> Scene::GetVoxelTransparentDraws() const
    {
        // Transparent (water) arena slots are tombstoned to indexCount=0 on release and never relocate
        // while live, so the CPU shadow is the authoritative draw list — no GPU readback. slot index =
        // m_arenaSlotBase + i is the firstInstance the voxel VS reads for its origin/transform.
        std::vector<VoxelTransparentDraw> draws;
        for (size_t i = 0; i < m_arenaSlots.size(); ++i)
        {
            const ArenaSlot &s = m_arenaSlots[i];
            if (!s.transparent || s.indexCount == 0)
                continue;
            draws.push_back({s.indexCount, s.firstIndex, s.vertexOffset,
                             m_arenaSlotBase + static_cast<uint32_t>(i)});
        }
        return draws;
    }

    void Scene::FlushArenaBarriers(CommandBuffer *cmd)
    {
        // One coarse whole-buffer barrier per arena buffer, emitted once per frame after all of the
        // frame's AddArenaMesh/RemoveArenaMesh copies (which skip their own per-section barriers on the
        // streamed path). A few whole-buffer barriers are equivalent for correctness to N per-section
        // ones — the reads all happen later, in the render frame's passes — and avoid the per-section
        // barrier churn on a heavily-streamed frame.
        if (!cmd)
            return;
        auto whole = [&](Buffer *b, uint32_t stage, uint32_t access)
        {
            if (!b)
                return;
            BufferBarrierInfo bi{};
            bi.buffer = b;
            bi.stageMask = stage;
            bi.accessMask = access;
            bi.offset = 0;
            bi.size = b->Size();
            cmd->BufferBarrier(bi);
        };
        whole(m_voxelVertexBuf, PE_STAGE_VERTEX_INPUT, PE_ACCESS_VERTEX_ATTRIBUTE_READ);
        whole(m_voxelIndexBuf, PE_STAGE_VERTEX_INPUT, PE_ACCESS_INDEX_READ);
        whole(m_indirectAll, PE_STAGE_DRAW_INDIRECT | PE_STAGE_COMPUTE_SHADER,
              PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ);
        whole(m_visibility, PE_STAGE_COMPUTE_SHADER,
              PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE);
        if (m_meshConstantsDevice)
        {
            whole(m_meshConstantsDevice, PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER,
                  PE_ACCESS_SHADER_STORAGE_READ);
            BufferBarrierInfo bi{};
            bi.buffer = m_meshConstantsDevice;
            bi.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER;
            bi.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            bi.offset = 0;
            bi.size = m_meshConstantsDevice->Size();
            m_meshConstantsDevice->GetTrackInfo() = bi;
        }
    }

    Mesh_Constants Scene::ComputeMeshConstants(uint32_t nodeIndex, int meshIndex) const
    {
        const Mesh &mesh = m_meshes[meshIndex];
        const MeshRuntime &meshRt = m_meshRuntimes[meshIndex];

        float alphaCut = 0.0f;
        float baseColorAlpha = 1.0f;
        uint32_t texMask = 0u;
        if (mesh.materialInstance)
        {
            alphaCut = (mesh.renderType == RenderType::AlphaCut) ? mesh.materialInstance->GetAlphaCutoff() : 0.0f;
            baseColorAlpha = mesh.materialInstance->GetBaseColorFactor().a;
            texMask = mesh.materialInstance->GetTextureMask();
        }
        else if (mesh.material)
        {
            const Material *mat = mesh.material;
            alphaCut = (mesh.renderType == RenderType::AlphaCut) ? mat->alphaCutoff : 0.0f;
            baseColorAlpha = mat->baseColorFactor.a;
            texMask = mat->textureMask;
        }

        Mesh_Constants constants{};
        constants.alphaCut = alphaCut;
        constants.baseColorAlpha = baseColorAlpha;
        constants.meshDataOffset = static_cast<uint32_t>(m_nodeRuntime[nodeIndex].dataOffset);
        constants.textureMask = texMask;
        constants.materialId = meshRt.materialGpuIndex;
        for (int k = 0; k < 5; k++)
            constants.meshImageIndex[k] = meshRt.imageViewIndices[k];
        if (mesh.materialInstance && mesh.materialInstance->gpuByteOffset != 0xFFFFFFFF)
            constants.materialByteOffset = mesh.materialInstance->gpuByteOffset;
        else if (mesh.material && mesh.material->gpuByteOffset != 0xFFFFFFFF)
            constants.materialByteOffset = mesh.material->gpuByteOffset;
        else
            constants.materialByteOffset = 0xFFFFFFFF;

        uint32_t flags = 0;
        if (IsSelectedInHierarchy(m_nodeIds[nodeIndex]))
            flags |= 1u;
        if (mesh.material && mesh.material->doubleSided)
            flags |= 2u;
        if (mesh.material && !mesh.material->castShadows)
            flags |= 256u; // no shadow (ShadowsVS PeSkipsShadowCaster)
        if (mesh.material && mesh.material->cutaway)
            flags |= 512u; // the cutaway opens it (Common/Cutaway.hlsl)
        if (mesh.material && mesh.material->terrain)
            flags |= 16u; // dedicated terrain triplanar pipeline (cull bucket 8)
        if (MeshUsesOpenPBR(mesh))
            flags |= 32u; // MaterialX material: the material passes shade its visibility pixels
        if (MeshUsesOpenPBRForward(mesh))
            flags |= 128u; // MaterialX alpha-blend/transmission: the forward pass shades it while OpenPBR is on
        if (IsOpenPBRSkinningMesh(mesh, m_nodeRuntime[nodeIndex].gpuData))
            flags |= 64u; // draw-local pre-deformation when the visibility renderer is active
        constants.editorFlags = flags;
        constants.renderType = static_cast<uint32_t>(mesh.renderType);

        constants.aabbMinX = mesh.boundingBox.min.x;
        constants.aabbMinY = mesh.boundingBox.min.y;
        constants.aabbMinZ = mesh.boundingBox.min.z;
        constants.aabbMaxX = mesh.boundingBox.max.x;
        constants.aabbMaxY = mesh.boundingBox.max.y;
        constants.aabbMaxZ = mesh.boundingBox.max.z;

        constants.lodCount = mesh.lodCount;
        for (uint32_t l = 0; l < Mesh::kMaxLods; ++l)
        {
            constants.lodIndexOffset[l] = mesh.lodIndexOffset[l];
            constants.lodIndexCount[l] = mesh.lodIndexCount[l];
        }
        constants.lodShift = mesh.lodShift;
        constants.lodMeshEnabled = mesh.lodEnabled ? 1u : 0u;
        constants.lodMeshBias = mesh.lodBias;
        constants.clusterOffset = mesh.clusterOffset;
        constants.clusterCount = mesh.clusterCount;
        return constants;
    }

    bool Scene::TryBindCachedTexture(int meshIndex, int textureSlot, const ResourceHandle<Image> &imageHandle)
    {
        Image *image = imageHandle.get();
        if (!IsValidMeshIndex(meshIndex) || textureSlot < 0 || textureSlot >= 5 || !image)
            return false;

        uint32_t imageViewIndex = 0xFFFFFFFF;
        const auto &defaults = ModelAsset::GetDefaultResources();
        const bool isDefault = image == defaults.black || image == defaults.white || image == defaults.normal;
        if (!isDefault)
        {
            // m_imageViews stores raw views, so keep every descriptor-table image alive with the scene.
            if (std::find_if(m_imageStore.begin(), m_imageStore.end(),
                             [&](const ResourceHandle<Image> &resident)
                             { return resident.get() == image; }) == m_imageStore.end())
                m_imageStore.push_back(imageHandle);

            const auto it = m_imageViewIndices.find(MaterialSlotView(image, textureSlot));
            if (it == m_imageViewIndices.end())
                return false;
            imageViewIndex = it->second;
        }

        MeshRuntime &runtime = m_meshRuntimes[meshIndex];
        if (runtime.imageViewIndices[textureSlot] == imageViewIndex)
            return true;

        runtime.imageViewIndices[textureSlot] = imageViewIndex;
        if (RHII.GetCaps().maxBindlessTextures == 0)
            runtime.materialSet = MaterialSetFor(runtime);

        if (std::find(m_pendingTextureMeshUploads.begin(), m_pendingTextureMeshUploads.end(), meshIndex) ==
            m_pendingTextureMeshUploads.end())
            m_pendingTextureMeshUploads.push_back(meshIndex);
        return true;
    }

    void Scene::RecordPendingTextureUploads(CommandBuffer *cmd)
    {
        if (m_pendingTextureMeshUploads.empty() || !cmd || !m_meshConstants)
            return;

        PE_PROFILE_SCOPE("Texture Mesh Uploads");
        size_t firstOffset = SIZE_MAX;
        size_t lastOffset = 0;
        m_meshConstants->Map();

        for (uint32_t nodeIndex = 0; nodeIndex < GetNodeCount(); ++nodeIndex)
        {
            NodeId *node = m_nodeIds[nodeIndex];
            if (m_nodeRuntime[nodeIndex].gpuPending || !IsNodeHierarchyEnabled(node))
                continue;

            const auto &meshRefs = m_nodeComponentCache[nodeIndex].meshRefs->meshRefs;
            for (uint32_t refSlot = 0; refSlot < meshRefs.size(); ++refSlot)
            {
                const int meshIndex = meshRefs[refSlot];
                if (std::find(m_pendingTextureMeshUploads.begin(), m_pendingTextureMeshUploads.end(), meshIndex) ==
                    m_pendingTextureMeshUploads.end())
                    continue;
                if (!IsValidMeshIndex(meshIndex) || m_meshes[meshIndex].indexCount == 0 ||
                    !IsRasterIndirectMesh(m_meshes[meshIndex]))
                    continue;

                const uint32_t indirectSlot = GetMeshRefIndirectSlot(node, refSlot);
                if (indirectSlot == UINT32_MAX || indirectSlot >= m_meshCount)
                    continue;

                Mesh_Constants constants = ComputeMeshConstants(nodeIndex, meshIndex);
                const size_t offset = static_cast<size_t>(indirectSlot) * sizeof(Mesh_Constants);
                BufferRange range{};
                range.data = &constants;
                range.offset = offset;
                range.size = sizeof(Mesh_Constants);
                m_meshConstants->Copy(1, &range, true);

                if (m_meshConstantsDevice)
                    cmd->CopyBuffer(m_meshConstants, m_meshConstantsDevice, sizeof(Mesh_Constants), offset, offset);
                firstOffset = std::min(firstOffset, offset);
                lastOffset = std::max(lastOffset, offset + sizeof(Mesh_Constants));
            }
        }

        if (firstOffset != SIZE_MAX)
            m_meshConstants->Flush(lastOffset - firstOffset, firstOffset);
        m_meshConstants->Unmap();

        if (m_meshConstantsDevice && firstOffset != SIZE_MAX)
        {
            BufferBarrierInfo barrier{};
            barrier.buffer = m_meshConstantsDevice;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            barrier.offset = firstOffset;
            barrier.size = lastOffset - firstOffset;
            cmd->BufferBarrier(barrier);
            m_meshConstantsDevice->GetTrackInfo() = barrier;
        }
        m_pendingTextureMeshUploads.clear();
    }

    uint32_t Scene::GetMeshRefIndirectSlot(const NodeId *node, uint32_t refSlot) const
    {
        if (!node)
            return UINT32_MAX;
        ValidateNodeId(node);
        const auto &slots = m_nodeRuntime[node->index].meshRefIndirect;
        return refSlot < slots.size() ? slots[refSlot] : UINT32_MAX;
    }

    bool Scene::UpdateStreamedMesh(NodeId *node, uint32_t refSlot, int meshIndex,
                                   uint32_t vertexCopyCount, uint32_t indexCopyCount, CommandBuffer *cmd)
    {
        if (!cmd || !m_buffer || !m_indirectAll || !m_meshConstants || !IsValidMeshIndex(meshIndex))
            return false;
        const uint32_t slot = GetMeshRefIndirectSlot(node, refSlot);
        if (slot == UINT32_MAX || slot >= m_meshCount)
            return false;
        const Mesh &mesh = m_meshes[meshIndex];

        // The mesh's reserved ranges must sit inside the GPU buffer laid out at the last rebuild —
        // store data appended after that rebuild has no GPU backing yet and can't be streamed into.
        if (static_cast<size_t>(mesh.vertexOffset) + vertexCopyCount > m_verticesCount ||
            static_cast<size_t>(mesh.positionsOffset) + vertexCopyCount > m_positionsCount ||
            static_cast<size_t>(mesh.indexOffset) + indexCopyCount > m_indicesCount ||
            mesh.aabbVertexOffset + 8 > m_aabbVerticesCount)
        {
            PE_WARN("Scene::UpdateStreamedMesh: mesh %d ranges outside the uploaded geometry buffer", meshIndex);
            return false;
        }

        BufferBarrierInfo b{};
        b.buffer = m_buffer;
        b.stageMask = PE_STAGE_VERTEX_INPUT;
        if (vertexCopyCount > 0)
        {
            if (mesh.skinned)
            {
                m_meshRuntimes[meshIndex].skinBounds.joints.clear();
                MarkNodeDirty(node);
            }
            const size_t vOff = m_verticesOffset + static_cast<size_t>(mesh.vertexOffset) * sizeof(Vertex);
            cmd->CopyBufferStaged(m_buffer, m_vertexStore.data() + mesh.vertexOffset,
                                  static_cast<size_t>(vertexCopyCount) * sizeof(Vertex), vOff);
            b.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ;
            b.offset = vOff;
            b.size = static_cast<size_t>(vertexCopyCount) * sizeof(Vertex);
            cmd->BufferBarrier(b);

            // Depth-prepass/shadows bind the PositionUvVertex stream at the same vertex index.
            const size_t pOff =
                m_positionsOffset + static_cast<size_t>(mesh.positionsOffset) * sizeof(PositionUvVertex);
            cmd->CopyBufferStaged(m_buffer, m_positionUvStore.data() + mesh.positionsOffset,
                                  static_cast<size_t>(vertexCopyCount) * sizeof(PositionUvVertex), pOff);
            b.offset = pOff;
            b.size = static_cast<size_t>(vertexCopyCount) * sizeof(PositionUvVertex);
            cmd->BufferBarrier(b);
        }
        if (indexCopyCount > 0)
        {
            const size_t iOff = static_cast<size_t>(mesh.indexOffset) * sizeof(uint32_t);
            cmd->CopyBufferStaged(m_buffer, m_indexStore.data() + mesh.indexOffset,
                                  static_cast<size_t>(indexCopyCount) * sizeof(uint32_t), iOff);
            b.accessMask = PE_ACCESS_INDEX_READ;
            b.offset = iOff;
            b.size = static_cast<size_t>(indexCopyCount) * sizeof(uint32_t);
            cmd->BufferBarrier(b);
        }
        // 8 AABB corner vertices (Hi-Z occluder proxy / debug AABB draw).
        const size_t aOff = m_aabbVerticesOffset + mesh.aabbVertexOffset * sizeof(AabbVertex);
        cmd->CopyBufferStaged(m_buffer, m_aabbVertexStore.data() + mesh.aabbVertexOffset,
                              8 * sizeof(AabbVertex), aOff);
        b.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ;
        b.offset = aOff;
        b.size = 8 * sizeof(AabbVertex);
        cmd->BufferBarrier(b);

        // Indirect draw template: live indexCount (the budget tail is never drawn). LOD-enabled meshes
        // get firstIndex/indexCount overridden by the cull from Mesh_Constants anyway.
        PeDrawIndexedIndirectCommand drawCmd{};
        drawCmd.indexCount = mesh.indexCount;
        drawCmd.instanceCount = 1;
        drawCmd.firstIndex = mesh.indexOffset;
        drawCmd.vertexOffset = static_cast<int32_t>(mesh.vertexOffset);
        drawCmd.firstInstance = slot;
        cmd->CopyBufferStaged(m_indirectAll, &drawCmd, PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
                              static_cast<size_t>(slot) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE);
        b.buffer = m_indirectAll;
        b.stageMask = PE_STAGE_DRAW_INDIRECT | PE_STAGE_COMPUTE_SHADER;
        b.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ;
        b.offset = static_cast<size_t>(slot) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        b.size = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        cmd->BufferBarrier(b);

        // Mesh_Constants (host-mapped write + DX12 device mirror), the AddArenaMesh pattern.
        Mesh_Constants mc = ComputeMeshConstants(node->index, meshIndex);
        const size_t mcOffset = static_cast<size_t>(slot) * sizeof(Mesh_Constants);
        m_meshConstants->Map();
        BufferRange range{};
        range.data = &mc;
        range.offset = mcOffset;
        range.size = sizeof(Mesh_Constants);
        m_meshConstants->Copy(1, &range, true);
        m_meshConstants->Flush(sizeof(Mesh_Constants), mcOffset);
        m_meshConstants->Unmap();
        if (m_meshConstantsDevice)
        {
            cmd->CopyBuffer(m_meshConstants, m_meshConstantsDevice, sizeof(Mesh_Constants), mcOffset, mcOffset);
            BufferBarrierInfo mb{};
            mb.buffer = m_meshConstantsDevice;
            mb.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER;
            mb.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            mb.offset = mcOffset;
            mb.size = sizeof(Mesh_Constants);
            cmd->BufferBarrier(mb);
            m_meshConstantsDevice->GetTrackInfo() = mb;
        }
        return true;
    }

} // namespace pe
