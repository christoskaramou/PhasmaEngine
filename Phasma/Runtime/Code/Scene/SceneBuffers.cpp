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
#include "Camera/Camera.h"
#include "Render/SceneRenderTargets.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>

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

    // ponytail: Fixed active-per-frame GPU cluster/BVH queue ceilings (2M HW/SW draws, 1M BVH
    // nodes/leaves). Overflow clamps safely without OOB writes (ClusterCommon.hlsl); upgrade path
    // is multi-batch traversal/emit or a configurable CVar budget if scenes exceed 2M active draws.
    constexpr uint32_t kMaxClusterDrawCapacity = 2u << 20;
    constexpr uint32_t kMaxClusterNodeQueueCapacity = 1u << 20;
    constexpr uint32_t kMaxClusterLeafQueueCapacity = 1u << 20;
    constexpr uint32_t kMaxClusterSwQueueCapacity = 2u << 20;
    static_assert(kMaxClusterSwQueueCapacity <= 0x00FFFFFFu,
                  "SW queue cap must fit 24-bit phase-tagged drawId");

    constexpr uint32_t kBaseColorHasZeroAlpha = 1024u; // PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA

    static bool BaseColorHasZeroAlpha(const Mesh &mesh)
    {
        const int baseSlot = static_cast<int>(TextureType::BaseColor);
        Image *baseColorImage = nullptr;

        if (mesh.materialInstance)
            baseColorImage = mesh.materialInstance->GetTexture(baseSlot);
        else if (mesh.material)
            baseColorImage = mesh.material->textures[baseSlot].get();

        return baseColorImage && baseColorImage->HasZeroAlpha();
    }

    bool Scene::HasShadowTintCasters() const
    {
        // Visibility and material edits need not rebuild the indirect list. Match ShadowCullCS per instance.
        for (const auto &[node, index] : m_shadowTintCandidates)
        {
            if (!node.IsValid(*this) || !GetNodeRuntime(node.nodeId).gpuData.renderVisible || !IsValidMeshIndex(index))
                continue;

            const Mesh &mesh = m_meshes[index];
            if (mesh.material && !mesh.material->castShadows)
                continue;

            if (mesh.renderType == RenderType::Transmission)
                return true;

            if (mesh.renderType != RenderType::AlphaBlend)
                continue;

            // ShadowCoverage.hlsl: alphaCut is only populated for AlphaCut draws.
            float alpha = 1.f;
            if (mesh.materialInstance)
                alpha = mesh.materialInstance->GetBaseColorFactor().a;
            else if (mesh.material)
                alpha = mesh.material->baseColorFactor.a;

            if (alpha > 0.f && alpha < 1.f && !BaseColorHasZeroAlpha(mesh))
                return true;
        }

        return false;
    }

    bool Scene::RefreshClusterMeshShaderMode()
    {
        const bool requested = HasClusterGeometry() &&
                               RHII.GetCaps().meshShaders &&
                               Settings::Get<SceneSettings>().cluster_mesh_shaders;
        const bool enabled = requested &&
                             SceneUsesClusterVisBuffer() &&
                             (HasClusterMeshlets() || IsClusterStreamingActive());
        if (enabled == m_useClusterMeshShaders)
            return false;

        m_useClusterMeshShaders = enabled;
        return true;
    }

    static float MeshDisplacementScale(const Mesh &mesh)
    {
        return mesh.materialInstance
                   ? mesh.materialInstance->GetDisplacementScale()
                   : (mesh.material ? mesh.material->displacementScale : 0.0f);
    }

    float Scene::ClusterDisplacementPad(const Mesh &mesh, const NodeGpuData &node)
    {
        const bool opaque = mesh.renderType == RenderType::Opaque || mesh.renderType == RenderType::AlphaCut;
        const float radius = std::abs(MeshDisplacementScale(mesh));
        if (!opaque || !mesh.indexCount || !(radius > 1e-6f))
            return 0.f;

        if (IsOpenPBRSkinningMesh(mesh, node))
            return radius;

        // PeMatrixMaxScale: bound the largest singular value even under parent-induced shear.
        const vec3 a(node.worldMatrix[0]);
        const vec3 b(node.worldMatrix[1]);
        const vec3 c(node.worldMatrix[2]);
        const float ab = std::abs(glm::dot(a, b));
        const float ac = std::abs(glm::dot(a, c));
        const float bc = std::abs(glm::dot(b, c));
        const float stretch2 = std::max({glm::dot(a, a) + ab + ac, glm::dot(b, b) + ab + bc, glm::dot(c, c) + ac + bc});
        return radius * std::sqrt(stretch2);
    }

    static bool SupportsSubjectDepth(const Mesh &mesh)
    {
        return mesh.indexCount && (mesh.renderType == RenderType::Opaque || mesh.renderType == RenderType::AlphaCut);
    }

    bool Scene::SetCutawaySubject(NodeId *node, bool enabled)
    {
        if (!IsNodeAlive(node))
            return false;

        NodeRuntime &rt = GetNodeRuntime(node);
        bool found = false;
        for (int meshIndex : GetMeshRefs(node))
        {
            if (!IsValidMeshIndex(meshIndex))
                continue;

            const Mesh &mesh = m_meshes[meshIndex];
            if (SupportsSubjectDepth(mesh))
            {
                found = true;
                break;
            }
        }

        const bool subject = found && enabled;
        if (rt.cutawaySubject != subject)
        {
            rt.cutawaySubject = subject;
            SetMaterialDirty(); // batch changed instance flags into the next sparse mesh-constant upload
        }

        for (NodeId *child : GetChildren(node))
            found |= SetCutawaySubject(child, enabled);

        return found;
    }

    static uint32_t ComputeMeshEditorFlags(const Mesh &mesh,
                                           const NodeRuntime &node,
                                           bool selected,
                                           bool isSprite,
                                           bool streamedClusterVertices,
                                           bool useClusterMeshShaders)
    {
        uint32_t flags = 0u;

        if (selected)
            flags |= 1u;
        if (node.cutawaySubject && SupportsSubjectDepth(mesh))
            flags |= 32768u; // per-instance silhouette depth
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
        if (IsOpenPBRSkinningMesh(mesh, node.gpuData))
            flags |= 64u; // draw-local pre-deformation when the visibility renderer is active
        if (BaseColorHasZeroAlpha(mesh))
            flags |= kBaseColorHasZeroAlpha;
        // Indexed depth uses full vertices except for streamed pages. SW raster and reconstruction share its source.
        const bool packedResident = useClusterMeshShaders && mesh.clusterVertexOffset != 0xFFFFFFFFu;
        if ((packedResident || streamedClusterVertices) && !isSprite)
            flags |= 2048u; // PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES
        if (streamedClusterVertices && !isSprite)
            flags |= 8192u; // PE_EDITOR_FLAG_CLUSTER_STREAMED_VERTICES

        if (std::abs(MeshDisplacementScale(mesh)) > 1e-6f)
            flags |= 4096u; // PE_EDITOR_FLAG_DISPLACED

        const uint32_t wpoMode = mesh.materialInstance
                                     ? mesh.materialInstance->GetWpoMode()
                                     : (mesh.material ? mesh.material->wpoMode : 0u);
        const float wpoAmplitude = mesh.materialInstance
                                       ? mesh.materialInstance->GetWpoAmplitude()
                                       : (mesh.material ? mesh.material->wpoAmplitude : 0.0f);
        if (!isSprite && (flags & 64u) == 0u && wpoMode != 0u && std::abs(wpoAmplitude) > 1e-6f)
            flags |= 16384u; // PE_EDITOR_FLAG_WPO

        return flags;
    }

    static float MeshWpoWorldPad(const Mesh &mesh, const NodeGpuData &node, bool isSprite)
    {
        if (isSprite || IsOpenPBRSkinningMesh(mesh, node))
            return 0.0f;

        const uint32_t wpoMode = mesh.materialInstance
                                     ? mesh.materialInstance->GetWpoMode()
                                     : (mesh.material ? mesh.material->wpoMode : 0u);
        if (wpoMode == 0u)
            return 0.0f;

        const float amp = mesh.materialInstance
                              ? mesh.materialInstance->GetWpoAmplitude()
                              : (mesh.material ? mesh.material->wpoAmplitude : 0.0f);
        return (std::abs(amp) > 1e-6f) ? std::abs(amp) : 0.0f;
    }

    // Material edits can change the radius without changing a single Mesh_Constants bit.
    void Scene::RefreshClusterBounds(uint32_t nodeIndex)
    {
        NodeRuntime &rt = m_nodeRuntime[nodeIndex];
        const float previous = rt.gpuData.clusterDisplacementPad;
        const auto &refs = m_nodeComponentCache[nodeIndex].meshRefs->meshRefs;
        float maximum = 0.f;
        for (size_t i = 0; i < refs.size() && i < rt.meshRefIndirect.size(); ++i)
        {
            const uint32_t slot = rt.meshRefIndirect[i];
            if (slot == UINT32_MAX || !IsValidMeshIndex(refs[i]))
                continue;

            const Mesh &mesh = m_meshes[refs[i]];
            const float pad = mesh.clusterBvhRootCount ? ClusterDisplacementPad(mesh, rt.gpuData) : 0.f;
            maximum = std::max(maximum, pad);
            if (m_instanceBvh.IsEmpty() || (previous == 0.f && pad == 0.f))
                continue;

            const bool posed = mesh.skinned && rt.gpuData.skinBoundsOffset && rt.worldAABB.min.x <= rt.worldAABB.max.x;
            if (!posed && mesh.boundingBox.min.x > mesh.boundingBox.max.x)
                continue;

            const AABB box = posed ? rt.worldAABB : TransformAabb(mesh.boundingBox, rt.gpuData.worldMatrix);
            const bool sprite = m_nodeComponentCache[nodeIndex].sprite != nullptr;
            const vec3 margin(pad + MeshWpoWorldPad(mesh, rt.gpuData, sprite));
            m_instanceBvh.RefitInstance(slot, box.min - margin, box.max + margin);
        }

        if (maximum != previous)
        {
            rt.gpuData.clusterDisplacementPad = maximum;
            rt.dirtyUniforms = 0xFF;
            ++m_transformVersion;
        }
    }

    static bool OpenPBRRecordsChanged(const Scene &scene)
    {
        for (uint32_t i = 0; i < scene.GetNodeCount(); ++i)
        {
            const NodeId *node = scene.GetNodeId(i);
            bool changed = false;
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
                    changed |= instance->gpuOpenPBRModule != UINT32_MAX;
                    continue;
                }

                const OpenPBRModule &module = *GetOpenPBRSource(*instance).module;
                if (instance->gpuOpenPBRModule != module.index ||
                    instance->gpuByteSize != kOpenPBRInputsOffset + module.layout.byteSize ||
                    instance->gpuByteOffset == UINT32_MAX)
                {
                    changed = true;
                }
            }

            // This runs on every material edit: only a changed node pays for the walk up its parents.
            if (changed && scene.IsNodeHierarchyEnabled(node) && !scene.GetNodeRuntime(node).gpuPending)
                return true;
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

    // One buffer per frame slot: rebuilt on a slot-count change, else each element is kept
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

    void Scene::UpdateMeshSelectionFlags(bool forceRepublish)
    {
        // Bucket 4 is the mask's list of per-instance slots, refreshed together with the native selection flags.
        auto &webSelected = m_webDraws[4];
        webSelected.clear();
        if (!m_meshConstants || m_meshCount == 0)
        {
            m_meshSelectionClean = true;
            return;
        }

        const bool hasSelection = Settings::Get<SceneSettings>().selection_outline && HasSceneSelection();
        if (!forceRepublish && m_meshSelectionClean && !hasSelection)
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

                const bool isSprite = m_nodeComponentCache[i].sprite != nullptr;
                uint32_t flags = ComputeMeshEditorFlags(mesh,
                                                        node,
                                                        selected,
                                                        isSprite,
                                                        IsMeshClusterVertexStreamed(meshIdx),
                                                        m_useClusterMeshShaders);
                if (flags & kBaseColorHasZeroAlpha)
                    m_mayHaveAlphaCutCasters = true;

                if (selected)
                {
                    anySelected = true;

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
        if (forceRepublish && offset > 0)
            ++m_meshConstantsVersion;

        // DX12: the cull pass reads m_meshConstantsDevice (a GPU-cached mirror), so the host writes
        // above are invisible to it — without this the selected bucket keeps whatever was baked at the
        // last geometry rebuild, so the outline stays on the previously selected mesh. Republish the
        // mirror ONLY when the selected set changed: this runs every frame and a per-frame device
        // copy+wait would stall the cull hot path.
        // mirror ONLY when the selected set changed, and through the frame command buffer
        // (RecordPendingInstanceUploads) rather than a Submit+Wait on the cull hot path.
        if (m_meshConstantsDevice && offset > 0 && (forceRepublish || selectionSignature != m_meshSelectionMirrorSignature))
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
        geometryUploadBarrier.dstStageMask = PE_STAGE_VERTEX_INPUT | PE_STAGE_VERTEX_SHADER;
        geometryUploadBarrier.dstAccessMask =
            PE_ACCESS_INDEX_READ | PE_ACCESS_VERTEX_ATTRIBUTE_READ | PE_ACCESS_SHADER_READ;
        cmd->MemoryBarrier(geometryUploadBarrier);

        // Geometry buffer was recreated — existing BLAS handles and cached VSM pages are invalid.
        ++m_shadowFullInvalidationVersion;
        m_dirtyShadowBounds.clear();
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

        const size_t clusterIndexCount = (m_clusterStreaming && m_clusterStreaming->IsActive())
                                             ? static_cast<size_t>(m_clusterStreaming->GetPoolIndexCapacity())
                                             : m_clusterIndexStore.size();
        PE_ERROR_IF(m_indexStore.size() + clusterIndexCount > UINT32_MAX, "Scene index capacity overflow");
        m_uploadedOrdinaryIndexCount = static_cast<uint32_t>(m_indexStore.size());
        m_indicesCount = static_cast<uint32_t>(m_uploadedOrdinaryIndexCount + clusterIndexCount);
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
        const bool streamingActive = m_clusterStreaming && m_clusterStreaming->IsActive();
        const uint32_t swapCount = RHII.GetFrameSlotCount();

        m_clusterBuffer = EnsureBuffer(m_clusterBuffer, {
                                                            .size = std::max(sizeof(GeometryClusterGPU), m_clusterStore.size() * sizeof(GeometryClusterGPU)),
                                                            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                                            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                                            .name = "ClusterGeometry",
                                                        });
        if (!m_clusterStore.empty())
        {
            if (streamingActive)
            {
                cmd->CopyBufferStaged(m_clusterBuffer,
                                      m_clusterStore.data(),
                                      m_clusterStore.size() * sizeof(GeometryClusterGPU),
                                      0);
            }
            else
            {
                auto clusters = m_clusterStore;
                for (auto &cluster : clusters)
                    cluster.firstIndex += m_uploadedOrdinaryIndexCount;
                cmd->CopyBufferStaged(m_clusterBuffer, clusters.data(), clusters.size() * sizeof(GeometryClusterGPU), 0);
            }
            BufferBarrierInfo barrier{};
            barrier.buffer = m_clusterBuffer;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            cmd->BufferBarrier(barrier);
        }

        m_clusterBvhBuffer = EnsureBuffer(m_clusterBvhBuffer, {
                                                                  .size = std::max(sizeof(ClusterBvhNodeGPU), m_clusterBvhStore.size() * sizeof(ClusterBvhNodeGPU)),
                                                                  .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                                                  .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                                                  .name = "ClusterBvhNodes",
                                                              });
        if (!m_clusterBvhStore.empty())
        {
            cmd->CopyBufferStaged(m_clusterBvhBuffer,
                                  m_clusterBvhStore.data(),
                                  m_clusterBvhStore.size() * sizeof(ClusterBvhNodeGPU),
                                  0);
            BufferBarrierInfo barrier{};
            barrier.buffer = m_clusterBvhBuffer;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            cmd->BufferBarrier(barrier);
        }

        const size_t streamedVertexCount =
            streamingActive ? static_cast<size_t>(m_clusterStreaming->GetPoolVertexCapacity()) : 0u;
        const size_t totalClusterVertexCount =
            static_cast<size_t>(m_residentClusterVertexCount) + streamedVertexCount;

        m_clusterPositionBuffer = EnsureBuffer(m_clusterPositionBuffer, {
                                                                            .size = std::max(sizeof(ClusterPositionGPU), totalClusterVertexCount * sizeof(ClusterPositionGPU)),
                                                                            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                                                            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                                                            .name = "ClusterPositions",
                                                                        });
        m_clusterAttributeBuffer = EnsureBuffer(m_clusterAttributeBuffer, {
                                                                              .size = std::max(sizeof(ClusterAttributeGPU), totalClusterVertexCount * sizeof(ClusterAttributeGPU)),
                                                                              .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                                                              .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                                                              .name = "ClusterAttributes",
                                                                          });
        bool uploadedClusterPositions = false;
        bool uploadedClusterAttributes = false;
        if (!m_clusterPositionStore.empty())
        {
            cmd->CopyBufferStaged(m_clusterPositionBuffer,
                                  m_clusterPositionStore.data(),
                                  m_clusterPositionStore.size() * sizeof(ClusterPositionGPU),
                                  0);
            uploadedClusterPositions = true;
        }
        if (!m_clusterAttributeStore.empty())
        {
            cmd->CopyBufferStaged(m_clusterAttributeBuffer,
                                  m_clusterAttributeStore.data(),
                                  m_clusterAttributeStore.size() * sizeof(ClusterAttributeGPU),
                                  0);
            uploadedClusterAttributes = true;
        }
        if (streamingActive && m_clusterStreaming->HasStreamedVertices())
        {
            const uint32_t vtxStride = m_clusterStreaming->GetVertexPoolStride();
            const uint32_t vtxBase = m_clusterStreaming->GetResidentVertexBase();
            for (const ClusterPageUpload &u : m_pendingPinnedPageUploads)
            {
                if (!u.hasStreamedVertices || u.positions.empty())
                    continue;

                const size_t dstVertexIndex =
                    static_cast<size_t>(vtxBase) + static_cast<size_t>(u.physicalSlot) * vtxStride;
                cmd->CopyBufferStaged(m_clusterPositionBuffer,
                                      const_cast<ClusterPositionGPU *>(u.positions.data()),
                                      u.positions.size() * sizeof(ClusterPositionGPU),
                                      dstVertexIndex * sizeof(ClusterPositionGPU));
                cmd->CopyBufferStaged(m_clusterAttributeBuffer,
                                      const_cast<ClusterAttributeGPU *>(u.attributes.data()),
                                      u.attributes.size() * sizeof(ClusterAttributeGPU),
                                      dstVertexIndex * sizeof(ClusterAttributeGPU));
                uploadedClusterPositions = true;
                uploadedClusterAttributes = true;
            }
        }
        if (uploadedClusterPositions)
        {
            BufferBarrierInfo barrier{};
            barrier.buffer = m_clusterPositionBuffer;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_ALL_GRAPHICS;
            barrier.accessMask = PE_ACCESS_SHADER_READ;
            cmd->BufferBarrier(barrier);
        }
        if (uploadedClusterAttributes)
        {
            BufferBarrierInfo barrier{};
            barrier.buffer = m_clusterAttributeBuffer;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_ALL_GRAPHICS;
            barrier.accessMask = PE_ACCESS_SHADER_READ;
            cmd->BufferBarrier(barrier);
        }

        const bool meshletsActive = !streamingActive && m_clusterMeshletsValid && !m_clusterMeshletStore.empty();
        const size_t meshletsBytes = std::max<size_t>(
            sizeof(ClusterMeshletDescGPU),
            meshletsActive ? m_clusterMeshletStore.size() * sizeof(ClusterMeshletDescGPU) : 0u);
        const size_t meshletVertsBytes = std::max<size_t>(
            16u,
            meshletsActive ? m_clusterMeshletVertexStore.size() * sizeof(uint32_t) : 0u);
        const size_t meshletTrisBytes = std::max<size_t>(
            16u,
            meshletsActive ? m_clusterMeshletTriangleStore.size() * sizeof(uint32_t) : 0u);

        auto uploadClusterMeshletBuffer = [&](Buffer *&buf,
                                              const char *name,
                                              size_t bytes,
                                              const void *srcData,
                                              size_t srcBytes)
        {
            buf = EnsureBuffer(buf, {
                                        .size = bytes,
                                        .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                        .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                        .name = name,
                                    });
            if (meshletsActive && srcBytes > 0u)
            {
                cmd->CopyBufferStaged(buf, const_cast<void *>(srcData), srcBytes, 0);

                BufferBarrierInfo barrier{};
                barrier.buffer = buf;
                barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_ALL_GRAPHICS;
                barrier.accessMask = PE_ACCESS_SHADER_READ;
                cmd->BufferBarrier(barrier);
            }
        };

        uploadClusterMeshletBuffer(m_clusterMeshletBuffer,
                                   "ClusterMeshlets",
                                   meshletsBytes,
                                   m_clusterMeshletStore.data(),
                                   m_clusterMeshletStore.size() * sizeof(ClusterMeshletDescGPU));
        uploadClusterMeshletBuffer(m_clusterMeshletVerticesBuffer,
                                   "ClusterMeshletVertices",
                                   meshletVertsBytes,
                                   m_clusterMeshletVertexStore.data(),
                                   m_clusterMeshletVertexStore.size() * sizeof(uint32_t));
        uploadClusterMeshletBuffer(m_clusterMeshletTrianglesBuffer,
                                   "ClusterMeshletTriangles",
                                   meshletTrisBytes,
                                   m_clusterMeshletTriangleStore.data(),
                                   m_clusterMeshletTriangleStore.size() * sizeof(uint32_t));

        const std::vector<uint32_t> *pageTable =
            streamingActive ? &m_clusterStreaming->GetGpuPageTable() : nullptr;
        const size_t pageTableBytes =
            std::max<size_t>(sizeof(uint32_t), pageTable ? pageTable->size() * sizeof(uint32_t) : 0u);
        m_clusterPageTableBuffer = EnsureBuffer(m_clusterPageTableBuffer, {
                                                                              .size = pageTableBytes,
                                                                              .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                                                              .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                                                              .name = "ClusterPageTable",
                                                                          });
        if (streamingActive && pageTable && !pageTable->empty())
        {
            cmd->CopyBufferStaged(m_clusterPageTableBuffer,
                                  const_cast<uint32_t *>(pageTable->data()),
                                  pageTable->size() * sizeof(uint32_t),
                                  0);
            BufferBarrierInfo barrier{};
            barrier.buffer = m_clusterPageTableBuffer;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            cmd->BufferBarrier(barrier);
        }

        const size_t pageRefsBytes =
            std::max<size_t>(sizeof(ClusterPageRefGPU),
                             streamingActive ? m_clusterPageRefStore.size() * sizeof(ClusterPageRefGPU) : sizeof(ClusterPageRefGPU));
        m_clusterPageRefsBuffer = EnsureBuffer(m_clusterPageRefsBuffer, {
                                                                            .size = pageRefsBytes,
                                                                            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                                                            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                                                            .name = "ClusterPageRefs",
                                                                        });
        if (streamingActive && !m_clusterPageRefStore.empty())
        {
            cmd->CopyBufferStaged(m_clusterPageRefsBuffer,
                                  m_clusterPageRefStore.data(),
                                  m_clusterPageRefStore.size() * sizeof(ClusterPageRefGPU),
                                  0);
            BufferBarrierInfo barrier{};
            barrier.buffer = m_clusterPageRefsBuffer;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            cmd->BufferBarrier(barrier);
        }

        const size_t requestsBytes =
            streamingActive
                ? std::max<size_t>(sizeof(uint32_t),
                                   static_cast<size_t>(m_clusterStreaming->GetPageCount()) * sizeof(uint32_t))
                : sizeof(uint32_t);
        EnsureBufferRing(m_clusterPageRequests,
                         swapCount,
                         "ClusterPageRequests_",
                         requestsBytes,
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST,
                         PE_MEMORY_USAGE_GPU_ONLY);

        if (streamingActive)
        {
            for (Buffer *reqBuf : m_clusterPageRequests)
            {
                if (!reqBuf)
                    continue;
                cmd->FillBuffer(reqBuf, 0, reqBuf->Size(), 0u);
                BufferBarrierInfo barrier{};
                barrier.buffer = reqBuf;
                barrier.stageMask = PE_STAGE_COMPUTE_SHADER;
                barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
                cmd->BufferBarrier(barrier);
            }

            if (m_clusterPageRequestsReadback.size() != swapCount)
            {
                for (Buffer *buffer : m_clusterPageRequestsReadback)
                {
                    if (!buffer)
                        continue;
                    RHII.AddToDeletionQueue([b = buffer]()
                                            {
                                                Buffer *old = b;
                                                old->Unmap();
                                                Buffer::Destroy(old); });
                }
                m_clusterPageRequestsReadback.assign(swapCount, nullptr);
            }

            for (uint32_t i = 0; i < swapCount; ++i)
            {
                const size_t readbackSize = m_clusterPageRequests[i] ? m_clusterPageRequests[i]->Size() : requestsBytes;
                if (m_clusterPageRequestsReadback[i] && m_clusterPageRequestsReadback[i]->Size() >= readbackSize)
                {
                    if (!m_clusterPageRequestsReadback[i]->Data())
                        m_clusterPageRequestsReadback[i]->Map();
                    continue;
                }
                if (m_clusterPageRequestsReadback[i])
                {
                    RHII.AddToDeletionQueue([b = m_clusterPageRequestsReadback[i]]()
                                            {
                                                Buffer *old = b;
                                                old->Unmap();
                                                Buffer::Destroy(old); });
                }
                m_clusterPageRequestsReadback[i] = Buffer::Create({
                    .size = readbackSize,
                    .usage = PE_BUFFER_USAGE_TRANSFER_DST,
                    .memoryUsage = PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT,
                    .name = "ClusterPageRequestsReadback_" + std::to_string(i),
                });
                if (m_clusterPageRequestsReadback[i] && !m_clusterPageRequestsReadback[i]->Data())
                    m_clusterPageRequestsReadback[i]->Map();
            }

            m_clusterPageRequestsRecorded.assign(swapCount, false);
        }
        else
        {
            m_clusterPageRequestsRecorded.clear();
        }

        if (m_indicesCount > 0)
        {
            if (m_uploadedOrdinaryIndexCount > 0u)
                cmd->CopyBufferStaged(m_buffer, m_indexStore.data(), m_uploadedOrdinaryIndexCount * sizeof(uint32_t), 0);
            if (streamingActive)
            {
                for (ClusterPageUpload &u : m_pendingPinnedPageUploads)
                {
                    if (u.indices.empty())
                        continue;
                    const size_t dstByteOffset =
                        (static_cast<size_t>(m_uploadedOrdinaryIndexCount) +
                         static_cast<size_t>(u.physicalSlot) * kClusterPageIndices) *
                        sizeof(uint32_t);
                    cmd->CopyBufferStaged(m_buffer, u.indices.data(), u.indices.size() * sizeof(uint32_t), dstByteOffset);
                }
                m_pendingPinnedPageUploads.clear();
            }
            else if (!m_clusterIndexStore.empty())
            {
                cmd->CopyBufferStaged(m_buffer,
                                      m_clusterIndexStore.data(),
                                      m_clusterIndexStore.size() * sizeof(uint32_t),
                                      static_cast<size_t>(m_uploadedOrdinaryIndexCount) * sizeof(uint32_t));
            }

            BufferBarrierInfo indexBarrierInfo{};
            indexBarrierInfo.buffer = m_buffer;
            indexBarrierInfo.stageMask =
                PE_STAGE_VERTEX_INPUT | PE_STAGE_VERTEX_SHADER | PE_STAGE_COMPUTE_SHADER | PE_STAGE_ALL_GRAPHICS;
            indexBarrierInfo.accessMask = PE_ACCESS_INDEX_READ | PE_ACCESS_SHADER_READ;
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
            vertexBarrierInfo.stageMask = PE_STAGE_VERTEX_INPUT | PE_STAGE_ALL_GRAPHICS | PE_STAGE_COMPUTE_SHADER;
            vertexBarrierInfo.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ | PE_ACCESS_SHADER_READ;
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
            posVertexBarrierInfo.stageMask = PE_STAGE_VERTEX_INPUT | PE_STAGE_ALL_GRAPHICS | PE_STAGE_COMPUTE_SHADER;
            posVertexBarrierInfo.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ | PE_ACCESS_SHADER_READ;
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
        m_arenaOwnerNodeByDataOffset.clear();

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

    void Scene::EnsureStreamedMeshSafeEnds()
    {
        if (!m_meshSafeEndsDirty &&
            m_meshSafeVEnd.size() == m_meshes.size() &&
            m_meshSafeIEnd.size() == m_meshes.size())
        {
            return;
        }

        m_meshSafeVEnd.assign(m_meshes.size(), UINT64_MAX);
        m_meshSafeIEnd.assign(m_meshes.size(), UINT64_MAX);

        if (m_meshes.size() > 1u)
        {
            struct MeshSpan
            {
                uint64_t begin;
                uint64_t end;
                size_t meshIdx;
            };

            auto computeSafeEnds = [](std::vector<MeshSpan> &spans, std::vector<uint64_t> &safeEnds)
            {
                std::sort(spans.begin(), spans.end(), [](const MeshSpan &a, const MeshSpan &b)
                          { return a.begin < b.begin || (a.begin == b.begin && a.end < b.end); });

                uint64_t maxEnd = 0u;
                size_t maxEndOwner = SIZE_MAX;
                for (const MeshSpan &s : spans)
                {
                    if (s.begin < maxEnd && maxEndOwner != SIZE_MAX)
                    {
                        safeEnds[s.meshIdx] = 0u;
                        if (s.end > s.begin)
                            safeEnds[maxEndOwner] = 0u;
                    }
                    if (s.end > maxEnd)
                    {
                        maxEnd = s.end;
                        maxEndOwner = s.meshIdx;
                    }
                }

                uint64_t minNextBegin = UINT64_MAX;
                for (size_t i = spans.size(); i-- > 0u;)
                {
                    const MeshSpan &s = spans[i];
                    if (s.end > minNextBegin)
                        safeEnds[s.meshIdx] = 0u;
                    else
                        safeEnds[s.meshIdx] = std::min(safeEnds[s.meshIdx], minNextBegin);

                    if (s.end > s.begin)
                        minNextBegin = std::min(minNextBegin, s.begin);
                }
            };

            std::vector<MeshSpan> vSpans;
            std::vector<MeshSpan> iSpans;
            vSpans.reserve(m_meshes.size());
            iSpans.reserve(m_meshes.size());

            for (size_t mi = 0u; mi < m_meshes.size(); ++mi)
            {
                const Mesh &m = m_meshes[mi];
                if (!m.live)
                    continue;

                vSpans.push_back({m.vertexOffset, static_cast<uint64_t>(m.vertexOffset) + m.vertexCount, mi});
                iSpans.push_back({m.indexOffset, static_cast<uint64_t>(m.indexOffset) + m.indexCount, mi});
            }

            computeSafeEnds(vSpans, m_meshSafeVEnd);
            computeSafeEnds(iSpans, m_meshSafeIEnd);
        }

        m_meshSafeEndsDirty = false;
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
        m_meshInstanceCounts.assign(m_meshes.size(), 0u);
        const bool buildInstanceBvh = !SceneUsesWebProfile() && m_meshCount >= kInstanceBvhMinInstances;
        std::vector<InstanceBvhInput> instanceBvhInputs;
        if (buildInstanceBvh)
            instanceBvhInputs.reserve(m_meshCount);
        uint64_t drawCapacity = 0;
        uint64_t totalInstanceNodes = 0;
        uint64_t totalInstanceGroups = 0;

        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            const auto &refs = m_nodeComponentCache[i].meshRefs->meshRefs;
            m_nodeRuntime[i].meshRefIndirect.assign(refs.size(), UINT32_MAX);
            auto &maximum = m_nodeRuntime[i].gpuData.clusterDisplacementPad;
            maximum = 0.f;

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
                if (static_cast<size_t>(meshIdx) < m_meshInstanceCounts.size())
                    ++m_meshInstanceCounts[static_cast<size_t>(meshIdx)];

                PeDrawIndexedIndirectCommand indirectCommand{};
                indirectCommand.indexCount = mesh.indexCount;
                indirectCommand.instanceCount = 1;
                indirectCommand.firstIndex = mesh.indexOffset;
                indirectCommand.vertexOffset = mesh.vertexOffset;
                indirectCommand.firstInstance = indirectCount;
                indirectCommands.push_back(indirectCommand);

                AddOpenPBRSkinningDraw(indirectCount, i, mesh);

                float displacement = 0.f;
                if (m_clustersEnabled && mesh.clusterBvhRootCount != 0u)
                {
                    displacement = ClusterDisplacementPad(mesh, m_nodeRuntime[i].gpuData);
                    maximum = std::max(maximum, displacement);
                }

                if (buildInstanceBvh)
                {
                    const NodeRuntime &nodeRt = m_nodeRuntime[i];
                    auto isValidAabb = [](const AABB &box)
                    {
                        const bool finiteMin =
                            std::isfinite(box.min.x) && std::isfinite(box.min.y) && std::isfinite(box.min.z);
                        const bool finiteMax =
                            std::isfinite(box.max.x) && std::isfinite(box.max.y) && std::isfinite(box.max.z);
                        const bool ordered =
                            box.min.x <= box.max.x && box.min.y <= box.max.y && box.min.z <= box.max.z;

                        return finiteMin && finiteMax && ordered;
                    };

                    const bool useSkinBounds = mesh.skinned &&
                                               nodeRt.gpuData.skinBoundsOffset != 0u &&
                                               isValidAabb(nodeRt.worldAABB);

                    AABB worldAabb{};
                    if (useSkinBounds)
                    {
                        worldAabb = nodeRt.worldAABB;
                    }
                    else if (isValidAabb(mesh.boundingBox))
                    {
                        worldAabb = TransformAabb(mesh.boundingBox, nodeRt.gpuData.worldMatrix);
                    }
                    else
                    {
                        const vec3 origin = vec3(nodeRt.gpuData.worldMatrix[3]);
                        const bool finiteOrigin =
                            std::isfinite(origin.x) && std::isfinite(origin.y) && std::isfinite(origin.z);
                        const vec3 safeOrigin = finiteOrigin ? origin : vec3(0.0f);
                        worldAabb = {safeOrigin, safeOrigin};
                    }

                    if (!isValidAabb(worldAabb))
                        worldAabb = {vec3(0.0f), vec3(0.0f)};

                    const bool sprite = m_nodeComponentCache[i].sprite != nullptr;
                    const float worldPad = displacement + MeshWpoWorldPad(mesh, nodeRt.gpuData, sprite);
                    if (worldPad > 0.0f)
                    {
                        worldAabb.min -= vec3(worldPad);
                        worldAabb.max += vec3(worldPad);
                    }

                    instanceBvhInputs.push_back({indirectCount, worldAabb.min, worldAabb.max});
                }

                indirectCount++;
                drawCapacity += std::max(1u, mesh.clusterCount);
                totalInstanceNodes += mesh.clusterBvhNodeCount;
                totalInstanceGroups += mesh.clusterGroupCount;
            }
        }

        PE_ERROR_IF(indirectCount != m_meshCount, "Scene::UploadBuffers: Indirect count mismatch!");

        FinishOpenPBRSkinningMetadata();

        m_meshIndirectCapacity = static_cast<uint32_t>(RoundUpPow2(std::max(1u, m_meshCount)));

        const uint64_t cappedClusterDraws = std::min<uint64_t>(drawCapacity, kMaxClusterDrawCapacity);
        const uint64_t requiredClusterCap = std::max<uint64_t>(m_meshIndirectCapacity, cappedClusterDraws);
        m_indirectCapacity = static_cast<uint32_t>(RoundUpPow2(requiredClusterCap));

        // Every buffer below is kept while it still fits (EnsureBuffer), so an instance-only rebuild
        // allocates nothing in the steady state. GPU content (indirect commands, visibility seed) is
        // recorded by RecordPendingInstanceUploads: with the caller's drained cmd on the geometry path,
        // else at the front of the next frame's command buffer.
        const uint32_t swapCount = RHII.GetFrameSlotCount();
        const size_t meshIndirectBytes = static_cast<size_t>(m_meshIndirectCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        const size_t indirectBytes = static_cast<size_t>(m_indirectCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        const PeBufferUsageFlags indirectUsage =
            PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST;
        const PeBufferUsageFlags counterUsage =
            PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST;

        // TRANSFER_SRC: ReserveArenaCapacity copies the existing draws out of this buffer when it
        // regrows for arena headroom (Vulkan validates copy-source usage; DX12 does not).
        const BufferDesc indirectAllDesc{
            .size = meshIndirectBytes,
            .usage = PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_STORAGE_BUFFER |
                     PE_BUFFER_USAGE_VERTEX_BUFFER |
                     PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "indirect_Geometry_buffer_all",
        };
        m_indirectAll = EnsureBuffer(m_indirectAll, indirectAllDesc);
        m_pendingIndirectUpload = true;

        EnsureBufferRing(m_cullingCountersBuffers, swapCount, "culling_counters_",
                         18 * sizeof(uint32_t), counterUsage); // 9 buckets + instance-ID allocator + 2 HW cluster buckets + 2 DispatchMesh args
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

        const bool clusterVisBuffer = SceneUsesClusterVisBuffer();
        const bool clusterBuffersActive = clusterVisBuffer && !m_clusterBvhStore.empty();
        const size_t opaqueBucketBytes = clusterVisBuffer ? meshIndirectBytes : indirectBytes;
        const size_t clusterHwStride = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE + sizeof(uint32_t);
        const size_t clusterHwBytes = clusterBuffersActive
                                          ? static_cast<size_t>(m_indirectCapacity) * clusterHwStride
                                          : PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;

        EnsureBufferRing(m_indirectOpaqueSS, swapCount, "indirect_OpaqueSS_", opaqueBucketBytes, indirectUsage);
        EnsureBufferRing(m_indirectAlphaCutSS, swapCount, "indirect_AlphaCutSS_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectOpaqueDS, swapCount, "indirect_OpaqueDS_", opaqueBucketBytes, indirectUsage);
        EnsureBufferRing(m_indirectAlphaCutDS, swapCount, "indirect_AlphaCutDS_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectClusterHwSS, swapCount, "indirect_ClusterHwSS_", clusterHwBytes, indirectUsage);
        EnsureBufferRing(m_indirectClusterHwDS, swapCount, "indirect_ClusterHwDS_", clusterHwBytes, indirectUsage);
        EnsureBufferRing(m_indirectAlphaBlend, swapCount, "indirect_AlphaBlend_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectTransmission, swapCount, "indirect_Transmission_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectSelected, swapCount, "indirect_Selected_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectVoxels, swapCount, "indirect_Voxels_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_indirectTerrain, swapCount, "indirect_Terrain_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowIndirectRegular, swapCount, "shadow_indirect_regular_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowIndirectVoxels, swapCount, "shadow_indirect_voxels_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowIndirectMask, swapCount, "shadow_indirect_mask_", indirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowIndirectTint, swapCount, "shadow_indirect_tint_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_shadowCullCounters, swapCount, "shadow_cull_counters_", 5 * sizeof(uint32_t), counterUsage);

        const size_t sortKeyBytes = static_cast<size_t>(m_meshIndirectCapacity) * sizeof(float);
        EnsureBufferRing(m_sortKeysAlphaBlend, swapCount, "sortKeys_AlphaBlend_", sortKeyBytes,
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST);
        EnsureBufferRing(m_sortKeysTransmission, swapCount, "sortKeys_Transmission_", sortKeyBytes,
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST);

        // --- Two-phase Hi-Z occlusion (opaque-only A/B indirect sets + per-set counters + a
        // persistent per-draw visibility flag). Re-seeded on every draw-index rebuild (draw indices
        // are reassigned here, so stale bits are invalid).
        EnsureBufferRing(m_occCountersA, swapCount, "occ_countersA_", 18 * sizeof(uint32_t), counterUsage);
        EnsureBufferRing(m_occCountersB, swapCount, "occ_countersB_", 18 * sizeof(uint32_t), counterUsage);
        EnsureBufferRing(m_occOpaqueSSA, swapCount, "occ_OpaqueSSA_", opaqueBucketBytes, indirectUsage);
        EnsureBufferRing(m_occAlphaCutSSA, swapCount, "occ_AlphaCutSSA_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_occOpaqueDSA, swapCount, "occ_OpaqueDSA_", opaqueBucketBytes, indirectUsage);
        EnsureBufferRing(m_occAlphaCutDSA, swapCount, "occ_AlphaCutDSA_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_occOpaqueSSB, swapCount, "occ_OpaqueSSB_", opaqueBucketBytes, indirectUsage);
        EnsureBufferRing(m_occAlphaCutSSB, swapCount, "occ_AlphaCutSSB_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_occOpaqueDSB, swapCount, "occ_OpaqueDSB_", opaqueBucketBytes, indirectUsage);
        EnsureBufferRing(m_occAlphaCutDSB, swapCount, "occ_AlphaCutDSB_", meshIndirectBytes, indirectUsage);
        EnsureBufferRing(m_occClusterHwSSA, swapCount, "occ_ClusterHwSSA_", clusterHwBytes, indirectUsage);
        EnsureBufferRing(m_occClusterHwDSA, swapCount, "occ_ClusterHwDSA_", clusterHwBytes, indirectUsage);
        EnsureBufferRing(m_occClusterHwSSB, swapCount, "occ_ClusterHwSSB_", clusterHwBytes, indirectUsage);
        EnsureBufferRing(m_occClusterHwDSB, swapCount, "occ_ClusterHwDSB_", clusterHwBytes, indirectUsage);

        // TRANSFER_SRC: ReserveArenaCapacity copies the live visibility bits out when it regrows.
        const BufferDesc visibilityDesc{
            .size = static_cast<size_t>(m_meshIndirectCapacity) * sizeof(uint32_t),
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "occ_visibility",
        };
        m_visibility = EnsureBuffer(m_visibility, visibilityDesc);
        m_pendingVisibilitySeed = true;

        const bool clusterQueueActive = !SceneUsesWebProfile() &&
                                        Settings::Get<SceneSettings>().cluster_geometry &&
                                        !m_clusterBvhStore.empty();
        size_t workQueueBytes = 64u;
        if (clusterQueueActive)
        {
            const uint64_t requiredNodes = std::min<uint64_t>(
                RoundUpPow2(std::max<uint64_t>(1024u, totalInstanceNodes)),
                kMaxClusterNodeQueueCapacity);
            const uint64_t requiredLeaves = std::min<uint64_t>(
                RoundUpPow2(std::max<uint64_t>(1024u, totalInstanceGroups)),
                kMaxClusterLeafQueueCapacity);
            const uint64_t requiredBytes = 64ull + requiredNodes * 16ull + requiredLeaves * 8ull;
            PE_ERROR_IF(requiredNodes > UINT32_MAX || requiredLeaves > UINT32_MAX ||
                            requiredBytes > UINT32_MAX,
                        "Cluster work queue capacity exceeds uint32 byte addressing");
            m_clusterNodeQueueCapacity = static_cast<uint32_t>(requiredNodes);
            m_clusterLeafQueueCapacity = static_cast<uint32_t>(requiredLeaves);
            workQueueBytes = static_cast<size_t>(requiredBytes);
        }
        else
        {
            m_clusterNodeQueueCapacity = 0u;
            m_clusterLeafQueueCapacity = 0u;
        }

        EnsureBufferRing(m_clusterWorkQueue,
                         swapCount,
                         "cluster_work_queue_",
                         workQueueBytes,
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST,
                         PE_MEMORY_USAGE_GPU_ONLY);
        EnsureBufferRing(m_clusterIndirectArgs,
                         swapCount,
                         "cluster_indirect_args_",
                         16u,
                         PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST);

        const bool swQueueActive = clusterVisBuffer &&
                                   RHII.GetCaps().atomicInt64 &&
                                   Settings::Get<SceneSettings>().reverse_depth &&
                                   !m_clusterBvhStore.empty();
        size_t swQueueBytes = 32u;
        if (swQueueActive)
        {
            const uint32_t swCap = std::min(m_indirectCapacity, kMaxClusterSwQueueCapacity);
            const uint64_t requiredBytes = 16ull + static_cast<uint64_t>(swCap) * 16ull;
            PE_ERROR_IF(requiredBytes > UINT32_MAX, "Cluster SW queue capacity exceeds uint32 byte addressing");
            m_clusterSwQueueCapacity = swCap;
            swQueueBytes = static_cast<size_t>(requiredBytes);
        }
        else
        {
            m_clusterSwQueueCapacity = 0u;
            if (m_clusterSwVisBuffer)
            {
                RHII.AddToDeletionQueue([b = m_clusterSwVisBuffer]() mutable
                                        { Buffer::Destroy(b); });
                m_clusterSwVisBuffer = nullptr;
                m_clusterSwVisClearedFrame = UINT64_MAX;
            }
        }
        const PeBufferUsageFlags swQueueUsage =
            PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST;
        EnsureBufferRing(m_clusterSwQueue, swapCount, "cluster_sw_queue_", swQueueBytes, swQueueUsage,
                         PE_MEMORY_USAGE_GPU_ONLY);
        EnsureBufferRing(m_clusterSwQueueA, swapCount, "cluster_sw_queueA_", swQueueBytes, swQueueUsage,
                         PE_MEMORY_USAGE_GPU_ONLY);
        EnsureBufferRing(m_clusterSwQueueB, swapCount, "cluster_sw_queueB_", swQueueBytes, swQueueUsage,
                         PE_MEMORY_USAGE_GPU_ONLY);
        EnsureBufferRing(m_clusterSwIndirectArgs,
                         swapCount,
                         "cluster_sw_indirect_args_",
                         16u,
                         PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST);

        const size_t visibleInstancesBytes = static_cast<size_t>(m_meshIndirectCapacity) * sizeof(uint32_t);
        EnsureBufferRing(m_visibleInstances,
                         swapCount,
                         "visible_instances_",
                         visibleInstancesBytes,
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                         PE_MEMORY_USAGE_GPU_ONLY);
        EnsureBufferRing(m_visibleDispatchArgs,
                         swapCount,
                         "visible_dispatch_args_",
                         16u,
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                         PE_MEMORY_USAGE_GPU_ONLY);

        if (buildInstanceBvh)
        {
            m_instanceBvh.Build(instanceBvhInputs);
            if (!m_instanceBvh.IsEmpty())
            {
                const size_t nodesBytes = static_cast<size_t>(m_instanceBvh.GetNodeCount()) * sizeof(InstanceBvhNodeGPU);
                const size_t orderBytes = static_cast<size_t>(m_instanceBvh.GetInstanceCount()) * sizeof(uint32_t);
                m_instanceBvhNodesBuffer = EnsureBuffer(m_instanceBvhNodesBuffer, {
                                                                                      .size = std::max<size_t>(sizeof(InstanceBvhNodeGPU), nodesBytes),
                                                                                      .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                                                                      .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                                                                      .name = "instance_bvh_nodes",
                                                                                  });
                m_instanceBvhOrderBuffer = EnsureBuffer(m_instanceBvhOrderBuffer, {
                                                                                      .size = std::max<size_t>(sizeof(uint32_t), orderBytes),
                                                                                      .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                                                                      .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                                                                                      .name = "instance_bvh_order",
                                                                                  });
                m_pendingInstanceBvhUpload = true;
            }
            else
            {
                m_pendingInstanceBvhUpload = false;
            }
        }
        else
        {
            m_instanceBvh.Clear();
            m_pendingInstanceBvhUpload = false;
        }

        (void)cmd; // GPU copies are recorded by the caller through RecordPendingInstanceUploads
    }

    void Scene::AddOpenPBRSkinningDraw(uint32_t draw, uint32_t node, const Mesh &mesh)
    {
        const auto &gpu = m_nodeRuntime[node].gpuData;
        if (!mesh.skinned || !mesh.vertexCount || !gpu.jointCount)
            return;

        const bool raster = IsOpenPBRSkinningMesh(mesh, gpu);
        const bool transparent = mesh.renderType == RenderType::AlphaBlend || mesh.renderType == RenderType::Transmission;
        if (!raster && !(transparent && RHII.GetCaps().rayTracing))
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

        // Keep raster jobs first so mode switches need neither a draw rebuild nor transparent raster work.
        auto &metadata = m_openpbrSkinningMetadata;
        for (uint32_t first = 0; first < mesh.vertexCount; first += std::min(mesh.vertexCount - first, 64u))
        {
            size_t job = metadata.size();
            metadata.resize(job + 2u);
            if (raster)
            {
                const size_t slot = headerWords + metadata[1]++ * 2u;
                metadata[job] = metadata[slot];
                metadata[job + 1u] = metadata[slot + 1u];
                job = slot;
            }

            metadata[job] = draw;
            metadata[job + 1u] = first;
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
        // Reserved global header words: raster job count, total job count, raster byte extent.
        auto &metadata = m_openpbrSkinningMetadata;
        metadata[2] = m_openpbrSkinningJobCount;
        uint32_t offset = static_cast<uint32_t>(metadataBytes);
        const size_t jobs = GetOpenPBRSkinningJobsOffset() / sizeof(uint32_t);
        for (uint32_t job = 0; job < m_openpbrSkinningJobCount; ++job)
        {
            if (m_openpbrSkinningMetadata[jobs + job * 2u + 1u] != 0u)
                continue;

            const size_t draw = m_openpbrSkinningMetadata[jobs + job * 2u];
            const size_t header = (draw + 1u) * 4u;
            metadata[header + 2u] = offset;
            offset += metadata[header + 1u] * 80u;
            if (job < metadata[1])
                metadata[3] = offset;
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
        const bool trace = !m_openpbrSkinningMetadata.empty() && RtBuildsWanted();
        if (!m_openpbrSkinningMetadata.empty())
            m_openpbrSkinningJobCount = m_openpbrSkinningMetadata[trace ? 2 : 1];

        const bool raster = SceneUsesOpenPBR() || SceneUsesClusterVisBuffer();
        if ((!raster && !trace) || !m_openpbrSkinningJobCount)
        {
            DestroyOpenPBRSkinningBuffers();
            return;
        }

        const uint32_t count = RHII.GetFrameSlotCount();
        const uint32_t required = trace ? m_openpbrSkinningBufferBytes : m_openpbrSkinningMetadata[3];
        if (m_openpbrSkinningBuffers.size() == count && !m_openpbrSkinningBuffers.empty() &&
            m_openpbrSkinningBuffers.front()->Size() >= required)
        {
            return;
        }

        // Pow2 headroom: spawning skins regrows the ring in steps, not on every structural upload.
        const size_t bytes = std::min<size_t>(RoundUpPow2(required), UINT32_MAX);
        PeBufferUsageFlags usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST;
        if (RHII.GetCaps().rayTracing)
        {
            usage |= PE_BUFFER_USAGE_SHADER_DEVICE_ADDRESS |
                     PE_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_KHR;
        }

        EnsureBufferRing(m_openpbrSkinningBuffers, count, "OpenPBR_skinning_", bytes, usage);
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
        PE_ERROR_IF(m_meshIndirectCapacity > UINT32_MAX / 5u, "Scene instance-ID capacity overflow");
        EnsureBufferRing(m_drawInstanceIds, RHII.GetFrameSlotCount(), "draw_instance_ids_",
                         static_cast<size_t>(m_meshIndirectCapacity) * 5u * sizeof(uint32_t),
                         PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_VERTEX_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST);
        m_pendingDrawInstanceUpload = true;
    }

    HingeField *Scene::EnsureHingeField()
    {
        if (!m_hingeField)
            m_hingeField = new HingeField();
        return m_hingeField;
    }

    void Scene::ProcessClusterStreaming(CommandBuffer *cmd)
    {
        if (!cmd || !m_clusterStreaming || !m_clusterStreaming->IsActive() || !m_buffer)
            return;

        const uint64_t frameCounter = RHII.GetFrameCounter();
        if (frameCounter == m_lastClusterStreamFrame)
            return;
        m_lastClusterStreamFrame = frameCounter;

        const uint32_t frame = RHII.GetFrameIndex();
        const uint32_t swapCount = RHII.GetFrameSlotCount();

        std::span<const uint32_t> gpuRequests{};
        const uint32_t pageCount = m_clusterStreaming->GetPageCount();
        if (frame < m_clusterPageRequestsRecorded.size() &&
            m_clusterPageRequestsRecorded[frame] &&
            frame < m_clusterPageRequestsReadback.size() &&
            m_clusterPageRequestsReadback[frame] &&
            pageCount > 0u)
        {
            m_clusterPageRequestsRecorded[frame] = false;
            Buffer *readback = m_clusterPageRequestsReadback[frame];
            if (!readback->Data())
                readback->Map();
            // Note: PhasmaCore Buffer exposes Map/Unmap/Flush/Data without an Invalidate method;
            // rely on persistent random-read host mapping (PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT).
            if (readback->Data())
            {
                const size_t availCount = readback->Size() / sizeof(uint32_t);
                gpuRequests = std::span<const uint32_t>(
                    static_cast<const uint32_t *>(readback->Data()),
                    std::min<size_t>(pageCount, availCount));
            }
        }

        bool viewChanged = false;
        if (!m_cameras.empty())
        {
            if (const Camera *cam = GetActiveCamera())
            {
                const mat4 vp = cam->GetProjectionNoJitter() * cam->GetView();
                if (!m_hasClusterStreamViewProj ||
                    std::memcmp(&vp, &m_lastClusterStreamViewProj, sizeof(mat4)) != 0)
                {
                    m_lastClusterStreamViewProj = vp;
                    m_hasClusterStreamViewProj = true;
                    viewChanged = true;
                }
            }
        }

        bool pageTableDirty = false;
        const std::vector<ClusterPageUpload> uploads =
            m_clusterStreaming->Tick(frameCounter,
                                     swapCount,
                                     gpuRequests,
                                     m_clusterBvhStore,
                                     m_clusterPageRefStore,
                                     pageTableDirty,
                                     viewChanged);

        if (!uploads.empty())
        {
            BufferTrackInfo &bufTrack = m_buffer->GetTrackInfo();
            if (bufTrack.stageMask == PE_STAGE_NONE)
            {
                bufTrack.stageMask = PE_STAGE_VERTEX_INPUT | PE_STAGE_ALL_GRAPHICS | PE_STAGE_COMPUTE_SHADER;
                bufTrack.accessMask =
                    PE_ACCESS_VERTEX_ATTRIBUTE_READ | PE_ACCESS_INDEX_READ | PE_ACCESS_SHADER_READ;
            }

            BufferBarrierInfo preCopy{};
            preCopy.buffer = m_buffer;
            preCopy.stageMask = PE_STAGE_TRANSFER;
            preCopy.accessMask = PE_ACCESS_TRANSFER_WRITE;
            preCopy.offset = 0;
            preCopy.size = m_buffer->Size();
            cmd->BufferBarrier(preCopy);

            for (const ClusterPageUpload &u : uploads)
            {
                if (u.indices.empty())
                    continue;
                const size_t dstByteOffset =
                    (static_cast<size_t>(m_uploadedOrdinaryIndexCount) +
                     static_cast<size_t>(u.physicalSlot) * kClusterPageIndices) *
                    sizeof(uint32_t);
                cmd->CopyBufferStaged(m_buffer,
                                      const_cast<uint32_t *>(u.indices.data()),
                                      u.indices.size() * sizeof(uint32_t),
                                      dstByteOffset);
            }

            BufferBarrierInfo idxBarrier{};
            idxBarrier.buffer = m_buffer;
            idxBarrier.stageMask = PE_STAGE_VERTEX_INPUT | PE_STAGE_ALL_GRAPHICS | PE_STAGE_COMPUTE_SHADER;
            idxBarrier.accessMask =
                PE_ACCESS_INDEX_READ | PE_ACCESS_VERTEX_ATTRIBUTE_READ | PE_ACCESS_SHADER_READ;
            idxBarrier.offset = 0;
            idxBarrier.size = m_buffer->Size();
            cmd->BufferBarrier(idxBarrier);

            bool anyStreamedVerts = false;
            if (m_clusterStreaming->HasStreamedVertices() && m_clusterPositionBuffer && m_clusterAttributeBuffer)
            {
                for (const ClusterPageUpload &u : uploads)
                {
                    if (u.hasStreamedVertices && !u.positions.empty())
                    {
                        anyStreamedVerts = true;
                        break;
                    }
                }
            }

            if (anyStreamedVerts)
            {
                auto preClusterVertexBarrier = [&](Buffer *buf)
                {
                    BufferTrackInfo &track = buf->GetTrackInfo();
                    if (track.stageMask == PE_STAGE_NONE)
                    {
                        track.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_ALL_GRAPHICS;
                        track.accessMask = PE_ACCESS_SHADER_READ;
                    }

                    BufferBarrierInfo pre{};
                    pre.buffer = buf;
                    pre.stageMask = PE_STAGE_TRANSFER;
                    pre.accessMask = PE_ACCESS_TRANSFER_WRITE;
                    pre.offset = 0;
                    pre.size = buf->Size();
                    cmd->BufferBarrier(pre);
                };

                preClusterVertexBarrier(m_clusterPositionBuffer);
                preClusterVertexBarrier(m_clusterAttributeBuffer);

                const uint32_t vtxStride = m_clusterStreaming->GetVertexPoolStride();
                const uint32_t vtxBase = m_clusterStreaming->GetResidentVertexBase();
                for (const ClusterPageUpload &u : uploads)
                {
                    if (!u.hasStreamedVertices || u.positions.empty())
                        continue;

                    const size_t dstVertexIndex =
                        static_cast<size_t>(vtxBase) + static_cast<size_t>(u.physicalSlot) * vtxStride;
                    cmd->CopyBufferStaged(m_clusterPositionBuffer,
                                          const_cast<ClusterPositionGPU *>(u.positions.data()),
                                          u.positions.size() * sizeof(ClusterPositionGPU),
                                          dstVertexIndex * sizeof(ClusterPositionGPU));
                    cmd->CopyBufferStaged(m_clusterAttributeBuffer,
                                          const_cast<ClusterAttributeGPU *>(u.attributes.data()),
                                          u.attributes.size() * sizeof(ClusterAttributeGPU),
                                          dstVertexIndex * sizeof(ClusterAttributeGPU));
                }

                auto postClusterVertexBarrier = [&](Buffer *buf)
                {
                    BufferBarrierInfo post{};
                    post.buffer = buf;
                    post.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_ALL_GRAPHICS;
                    post.accessMask = PE_ACCESS_SHADER_READ;
                    post.offset = 0;
                    post.size = buf->Size();
                    cmd->BufferBarrier(post);
                };

                postClusterVertexBarrier(m_clusterPositionBuffer);
                postClusterVertexBarrier(m_clusterAttributeBuffer);
            }
        }

        if (pageTableDirty && m_clusterPageTableBuffer)
        {
            const std::vector<uint32_t> &table = m_clusterStreaming->GetGpuPageTable();
            if (!table.empty())
            {
                BufferBarrierInfo writeBarrier{};
                writeBarrier.buffer = m_clusterPageTableBuffer;
                writeBarrier.stageMask = PE_STAGE_TRANSFER;
                writeBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
                cmd->BufferBarrier(writeBarrier);

                cmd->CopyBufferStaged(m_clusterPageTableBuffer,
                                      const_cast<uint32_t *>(table.data()),
                                      table.size() * sizeof(uint32_t),
                                      0);

                BufferBarrierInfo tableBarrier{};
                tableBarrier.buffer = m_clusterPageTableBuffer;
                tableBarrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER;
                tableBarrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
                cmd->BufferBarrier(tableBarrier);
            }
        }

        if (frame < m_clusterPageRequests.size() && m_clusterPageRequests[frame])
        {
            Buffer *reqBuf = m_clusterPageRequests[frame];
            cmd->FillBuffer(reqBuf, 0, reqBuf->Size(), 0u);

            BufferBarrierInfo reqBarrier{};
            reqBarrier.buffer = reqBuf;
            reqBarrier.stageMask = PE_STAGE_COMPUTE_SHADER;
            reqBarrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
            cmd->BufferBarrier(reqBarrier);
        }

        const ClusterStreamingStats stats = m_clusterStreaming->GetStats();
        PE_PROFILE_COUNTER("ClusterStreaming/PagesTotal", stats.totalPages);
        PE_PROFILE_COUNTER("ClusterStreaming/PagesResident", stats.residentPages);
        PE_PROFILE_COUNTER("ClusterStreaming/PagesPinned", stats.pinnedPages);
        PE_PROFILE_COUNTER("ClusterStreaming/PagesPool", stats.poolPages);
        PE_PROFILE_COUNTER("ClusterStreaming/PendingIO", stats.pendingIo);
        PE_PROFILE_COUNTER("ClusterStreaming/UploadsTotal", stats.uploadsTotal);
        PE_PROFILE_COUNTER("ClusterStreaming/EvictionsTotal", stats.evictionsTotal);
        PE_PROFILE_COUNTER("ClusterStreaming/DiskReadsTotal", stats.diskReadsTotal);
    }

    void Scene::RecordPendingInstanceUploads(CommandBuffer *cmd)
    {
        if (m_hingeField)
            m_hingeField->RecordUploads(cmd);

        ProcessClusterStreaming(cmd);

        if (!cmd)
            return;

        uint32_t bvhDirtyMin = 0u;
        uint32_t bvhDirtyMax = 0u;
        const bool uploadFullInstanceBvh = m_pendingInstanceBvhUpload &&
                                           !m_instanceBvh.IsEmpty() &&
                                           m_instanceBvhNodesBuffer &&
                                           m_instanceBvhOrderBuffer;
        const bool uploadDirtyInstanceBvh = !uploadFullInstanceBvh &&
                                            !m_instanceBvh.IsEmpty() &&
                                            m_instanceBvhNodesBuffer &&
                                            m_instanceBvh.ConsumeDirtyNodes(bvhDirtyMin, bvhDirtyMax);

        if (!m_pendingIndirectUpload &&
            !m_pendingVisibilitySeed &&
            !m_pendingMeshConstantsMirror &&
            !m_pendingDrawInstanceUpload &&
            !uploadFullInstanceBvh &&
            !uploadDirtyInstanceBvh)
        {
            return;
        }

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

        if (uploadFullInstanceBvh)
        {
            const auto &nodes = m_instanceBvh.GetNodes();
            const auto &order = m_instanceBvh.GetInstanceOrder();
            const size_t nodesBytes = nodes.size() * sizeof(InstanceBvhNodeGPU);
            const size_t orderBytes = order.size() * sizeof(uint32_t);

            cmd->CopyBufferStaged(m_instanceBvhNodesBuffer,
                                  const_cast<InstanceBvhNodeGPU *>(nodes.data()),
                                  nodesBytes,
                                  0);
            cmd->CopyBufferStaged(m_instanceBvhOrderBuffer,
                                  const_cast<uint32_t *>(order.data()),
                                  orderBytes,
                                  0);

            BufferBarrierInfo nodesBarrier{};
            nodesBarrier.buffer = m_instanceBvhNodesBuffer;
            nodesBarrier.stageMask = PE_STAGE_COMPUTE_SHADER;
            nodesBarrier.accessMask = PE_ACCESS_SHADER_READ;
            nodesBarrier.offset = 0;
            nodesBarrier.size = nodesBytes;
            cmd->BufferBarrier(nodesBarrier);

            BufferBarrierInfo orderBarrier{};
            orderBarrier.buffer = m_instanceBvhOrderBuffer;
            orderBarrier.stageMask = PE_STAGE_COMPUTE_SHADER;
            orderBarrier.accessMask = PE_ACCESS_SHADER_READ;
            orderBarrier.offset = 0;
            orderBarrier.size = orderBytes;
            cmd->BufferBarrier(orderBarrier);

            m_pendingInstanceBvhUpload = false;
            uint32_t unusedMin = 0u;
            uint32_t unusedMax = 0u;
            m_instanceBvh.ConsumeDirtyNodes(unusedMin, unusedMax);
        }
        else if (uploadDirtyInstanceBvh)
        {
            const auto &nodes = m_instanceBvh.GetNodes();
            const size_t byteOffset = static_cast<size_t>(bvhDirtyMin) * sizeof(InstanceBvhNodeGPU);
            const size_t byteSize = static_cast<size_t>(bvhDirtyMax - bvhDirtyMin + 1u) * sizeof(InstanceBvhNodeGPU);

            cmd->CopyBufferStaged(m_instanceBvhNodesBuffer,
                                  const_cast<InstanceBvhNodeGPU *>(nodes.data() + bvhDirtyMin),
                                  byteSize,
                                  byteOffset);

            BufferBarrierInfo nodesBarrier{};
            nodesBarrier.buffer = m_instanceBvhNodesBuffer;
            nodesBarrier.stageMask = PE_STAGE_COMPUTE_SHADER;
            nodesBarrier.accessMask = PE_ACCESS_SHADER_READ;
            nodesBarrier.offset = byteOffset;
            nodesBarrier.size = byteSize;
            cmd->BufferBarrier(nodesBarrier);
        }

        if (m_pendingDrawInstanceUpload)
        {
            std::vector<uint32_t> ids(m_meshIndirectCapacity);
            for (uint32_t i = 0; i < m_meshIndirectCapacity; ++i)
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
            const size_t bytes = static_cast<size_t>(m_meshIndirectCapacity) * sizeof(uint32_t);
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
            // Publish the CPU-written constants snapshot into the GPU-only device mirror via an
            // immutable staging allocation + pre/post barriers so CPU writes to m_meshConstants
            // never race with in-flight GPU copies or shader reads on either DX12 or Vulkan.
            const size_t bytes = std::min(m_meshConstants->Size(), m_meshConstantsDevice->Size());
            const size_t begin = std::min(m_meshConstantsMirrorBegin, bytes);
            const size_t end = std::min(m_meshConstantsMirrorEnd, bytes);
            if (end > begin)
            {
                BufferTrackInfo &track = m_meshConstantsDevice->GetTrackInfo();
                if (track.stageMask == PE_STAGE_NONE)
                {
                    track.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
                    track.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
                }
                BufferBarrierInfo pre{};
                pre.buffer = m_meshConstantsDevice;
                pre.stageMask = PE_STAGE_TRANSFER;
                pre.accessMask = PE_ACCESS_TRANSFER_WRITE;
                pre.offset = 0;
                pre.size = m_meshConstantsDevice->Size();
                cmd->BufferBarrier(pre);

                m_meshConstants->Map();
                auto *src = static_cast<uint8_t *>(m_meshConstants->Data());
                cmd->CopyBufferStaged(m_meshConstantsDevice, src + begin, end - begin, begin);
                m_meshConstants->Unmap();

                BufferBarrierInfo post{};
                post.buffer = m_meshConstantsDevice;
                post.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
                post.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
                post.offset = 0;
                post.size = m_meshConstantsDevice->Size();
                cmd->BufferBarrier(post);
                m_meshConstantsDevice->GetTrackInfo() = post;
            }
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
        if (!m_ownedOpenpbrSamplers.empty())
            return;

        m_openpbrSamplers.clear();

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
                const bool visibility = MeshUsesOpenPBR(mesh);
                if (!visibility && !MeshUsesOpenPBRForward(mesh))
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
                else if (visibility && m_openpbrSamplers.empty())
                {
                    // Legacy height uses repeat/linear slot 9 even without graph textures. Bind every array element.
                    m_openpbrSamplers.assign(18, GetDefaultSampler());
                }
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

        for (uint32_t frame = 0; frame < RHII.GetFrameSlotCount(); ++frame)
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

        PE_PROFILE_SCOPE("Scene Dirty Materials");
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

            NodeRuntime &rt = m_nodeRuntime[nodeIndex];
            if (rt.publishedCutawaySubject != rt.cutawaySubject)
            {
                rt.publishedCutawaySubject = rt.cutawaySubject;
                if (rt.gpuData.renderVisible)
                {
                    if (rt.cutawaySubject)
                        ++m_visibleCutawaySubjects;
                    else
                        --m_visibleCutawaySubjects;
                }
            }

            Mesh_Constants constants = ComputeMeshConstants(nodeIndex, meshIndex);
            const size_t slotOffset = static_cast<size_t>(indirectSlot) * sizeof(Mesh_Constants);
            if (!meshConstantsMapped)
            {
                m_meshConstants->Map();
                meshConstantsMapped = true;
            }

            const auto *mapped = static_cast<const uint8_t *>(m_meshConstants->Data());
            const size_t alphaSize = offsetof(Mesh_Constants, meshDataOffset);
            const bool alphaChanged = std::memcmp(mapped + slotOffset, &constants, alphaSize) != 0;
            const size_t flagsOffset = slotOffset + offsetof(Mesh_Constants, editorFlags);
            const bool flagsChanged = std::memcmp(mapped + flagsOffset, &constants.editorFlags, sizeof(constants.editorFlags)) != 0;
            const size_t wpoFieldOffset = offsetof(Mesh_Constants, wpoAmplitude);
            const size_t wpoOffset = slotOffset + wpoFieldOffset;
            const size_t wpoSize = sizeof(Mesh_Constants) - wpoFieldOffset;
            const bool wpoChanged = std::memcmp(mapped + wpoOffset, &constants.wpoAmplitude, wpoSize) != 0;
            if (!alphaChanged && !flagsChanged && !wpoChanged)
                return;

            uint32_t prevEditorFlags = 0u;
            float prevWpoAmplitude = 0.0f;
            std::memcpy(&prevEditorFlags, mapped + flagsOffset, sizeof(prevEditorFlags));
            std::memcpy(&prevWpoAmplitude, mapped + wpoOffset, sizeof(prevWpoAmplitude));

            if (alphaChanged)
            {
                BufferRange range{};
                range.data = &constants;
                range.offset = slotOffset;
                range.size = alphaSize;
                m_meshConstants->Copy(1, &range, true);
                m_meshConstants->Flush(range.size, range.offset);
            }

            if (flagsChanged)
            {
                BufferRange range{};
                range.data = &constants.editorFlags;
                range.offset = flagsOffset;
                range.size = sizeof(constants.editorFlags);
                m_meshConstants->Copy(1, &range, true);
                m_meshConstants->Flush(range.size, range.offset);
            }

            if (wpoChanged)
            {
                BufferRange range{};
                range.data = &constants.wpoAmplitude;
                range.offset = wpoOffset;
                range.size = wpoSize;
                m_meshConstants->Copy(1, &range, true);
                m_meshConstants->Flush(range.size, range.offset);
            }

            if (m_meshConstantsDevice)
            {
                m_pendingMeshConstantsMirror = true;
                if (alphaChanged)
                {
                    m_meshConstantsMirrorBegin = std::min(m_meshConstantsMirrorBegin, slotOffset);
                    m_meshConstantsMirrorEnd = std::max(m_meshConstantsMirrorEnd, slotOffset + alphaSize);
                }
                if (flagsChanged)
                {
                    m_meshConstantsMirrorBegin = std::min(m_meshConstantsMirrorBegin, flagsOffset);
                    m_meshConstantsMirrorEnd = std::max(m_meshConstantsMirrorEnd, flagsOffset + sizeof(constants.editorFlags));
                }
                if (wpoChanged)
                {
                    m_meshConstantsMirrorBegin = std::min(m_meshConstantsMirrorBegin, wpoOffset);
                    m_meshConstantsMirrorEnd = std::max(m_meshConstantsMirrorEnd, wpoOffset + wpoSize);
                }
            }
            anyDirty = true;
            ++m_transformVersion;
            ++m_meshConstantsVersion;
            const float prevWpoPad = (prevEditorFlags & 16384u) != 0u ? std::abs(prevWpoAmplitude) : 0.0f;
            const float newWpoPad = (constants.editorFlags & 16384u) != 0u ? std::abs(constants.wpoAmplitude) : 0.0f;
            const float shadowPad = std::max(prevWpoPad, newWpoPad);

            AABB shadowBounds = m_nodeRuntime[nodeIndex].worldAABB;
            if (shadowPad > 0.0f && shadowBounds.min.x <= shadowBounds.max.x)
            {
                shadowBounds.min -= vec3(shadowPad);
                shadowBounds.max += vec3(shadowPad);
            }
            RecordDirtyShadowBounds(shadowBounds);
            if (!m_instanceBvh.IsEmpty() && (flagsChanged || wpoChanged))
            {
                const Mesh &mesh = m_meshes[meshIndex];
                if (mesh.boundingBox.min.x <= mesh.boundingBox.max.x)
                {
                    AABB bvhBounds = TransformAabb(mesh.boundingBox, m_nodeRuntime[nodeIndex].gpuData.worldMatrix);
                    if ((constants.editorFlags & 16384u) != 0u)
                    {
                        const float pad = std::abs(constants.wpoAmplitude);
                        bvhBounds.min -= vec3(pad);
                        bvhBounds.max += vec3(pad);
                    }
                    m_instanceBvh.RefitInstance(indirectSlot, bvhBounds.min, bvhBounds.max);
                }
            }
        };

        // Both node scans run on every material edit: only a node with a dirty material pays for the walk up its
        // parents.
        auto hasDirtyMaterial = [&](uint32_t nodeIndex)
        {
            for (int meshIdx : m_nodeComponentCache[nodeIndex].meshRefs->meshRefs)
            {
                if (!IsValidMeshIndex(meshIdx))
                    continue;

                const Mesh &mesh = m_meshes[meshIdx];
                const MaterialInstance *inst = mesh.materialInstance;
                const Material *parent = inst ? inst->GetParent() : mesh.material;
                if ((inst && inst->dirty) || (parent && parent->dirty))
                    return true;
            }
            return false;
        };

        for (auto &mat : m_ownedMaterials)
            updateIfDirty(mat.get());
        for (auto *model : m_models)
            for (auto &mat : model->GetOwnedMaterials())
                updateIfDirty(mat.get());

        for (uint32_t ni = 0; ni < GetNodeCount(); ni++)
        {
            const NodeRuntime &rt = m_nodeRuntime[ni];
            const bool subjectChanged = rt.cutawaySubject != rt.publishedCutawaySubject;
            if ((!subjectChanged && !hasDirtyMaterial(ni)) || !IsNodeHierarchyEnabled(m_nodeIds[ni]))
                continue;

            if (rt.gpuPending)
            {
                pendingDirty = true;
                continue;
            }

            const auto &meshRefs = m_nodeComponentCache[ni].meshRefs->meshRefs;
            bool refreshClusterBounds = false;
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
                const bool materialDirty = instanceDirty || parentDirty;
                if (!materialDirty && !subjectChanged)
                    continue;

                if (materialDirty && m_clustersEnabled && mesh.clusterBvhRootCount != 0u)
                {
                    const bool hadPad = m_nodeRuntime[ni].gpuData.clusterDisplacementPad > 0.f;
                    refreshClusterBounds |= hadPad || std::abs(MeshDisplacementScale(mesh)) > 1e-6f;
                }

                if (mesh.indexCount > 0 && IsRasterIndirectMesh(mesh))
                    uploadMeshAlpha(ni, meshIdx, GetMeshRefIndirectSlot(m_nodeIds[ni], refSlot));

                if (!materialDirty || !inst)
                    continue;

                const uint32_t materialGpuIndex = m_meshRuntimes[meshIdx].materialGpuIndex;
                if (materialGpuIndex == 0xFFFFFFFF)
                {
                    pendingDirty = true;
                    continue;
                }

                uploadMaterialGpuData(materialGpuIndex, inst->BuildGpuData());
            }

            if (refreshClusterBounds)
                RefreshClusterBounds(ni);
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

        // A record whose layout changed size since CreateMaterialTable packed it would overwrite its neighbours:
        // request the rebuild that packs it again instead of writing.
        auto fitsPackedRecord = [&](uint32_t offset, uint32_t packedSize, size_t byteSize)
        {
            const bool inBounds = offset <= m_materialByteBufferUsed &&
                                  byteSize <= m_materialByteBufferUsed - offset;
            if (byteSize == packedSize && inBounds)
                return true;

            m_texturesDirty = true;
            pendingDirty = true;
            return false;
        };

        // The table build caches the layout of every material it packs, so an invalid one here means the pass has none
        // or changed since. Without a layout there is no record to write, now or on a retry.
        auto hasByteRecord = [](Material &mat)
        {
            if (!mat.cachedLayout.valid)
                mat.cachedLayout = ReflectMaterialLayout(*mat.passInfoAsset);

            return mat.cachedLayout.valid && !mat.cachedLayout.structMembers.empty();
        };

        auto collectByteIfDirty = [&](Material *mat)
        {
            if (!mat->dirty)
                return;

            // An instance-only parent has no GPU slot of its own. Its instances were
            // refreshed above; retrying the parent would invalidate PT every frame.
            if (!mat->passInfoAsset || mat->gpuIndex == UINT32_MAX)
            {
                mat->dirty = false;
                return;
            }
            if (!hasByteRecord(*mat))
            {
                mat->dirty = false;
                return;
            }
            if (mat->gpuByteOffset == 0xFFFFFFFF)
            {
                pendingDirty = true;
                return;
            }

            std::vector<uint8_t> byteData = mat->BuildByteAddressData(
                mat->cachedLayout.structMembers, mat->cachedLayout.textureSlots, mat->cachedLayout.totalByteSize);
            if (byteData.empty())
            {
                mat->dirty = false;
                return;
            }

            if (!fitsPackedRecord(mat->gpuByteOffset, mat->gpuByteSize, byteData.size()))
                return;

            byteDirtyEntries.push_back({mat->gpuByteOffset, &mat->dirty, std::move(byteData)});
        };

        for (auto &mat : m_ownedMaterials)
            collectByteIfDirty(mat.get());
        for (auto *model : m_models)
            for (auto &mat : model->GetOwnedMaterials())
                collectByteIfDirty(mat.get());

        for (uint32_t ni = 0; ni < GetNodeCount(); ni++)
        {
            if (!hasDirtyMaterial(ni) || !IsNodeHierarchyEnabled(m_nodeIds[ni]))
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
                    if (inst->gpuOpenPBRModule != GetOpenPBRSource(*inst).module->index)
                    {
                        m_texturesDirty = true;
                        pendingDirty = true;
                        continue;
                    }
                    if (!fitsPackedRecord(inst->gpuByteOffset, inst->gpuByteSize, byteData.size()))
                        continue;

                    byteDirtyEntries.push_back({inst->gpuByteOffset, &inst->dirty, std::move(byteData)});
                    continue;
                }

                // CreateMaterialTable packs an instance with its mesh material's layout. A prefab's first instance keeps
                // the model's material as parent, which no mesh draws with, so that layout is never reflected.
                Material *packed = mesh.material ? mesh.material : parent;

                // Standard PBR instances only need the structured material table upload above.
                if (!packed->passInfoAsset)
                {
                    inst->dirty = false;
                    continue;
                }
                if (!hasByteRecord(*packed))
                {
                    inst->dirty = false;
                    continue;
                }
                if (inst->gpuByteOffset == 0xFFFFFFFF)
                {
                    pendingDirty = true;
                    continue;
                }

                std::vector<uint8_t> byteData = inst->BuildByteAddressData(
                    packed->cachedLayout.structMembers, packed->cachedLayout.textureSlots, packed->cachedLayout.totalByteSize);
                if (byteData.empty())
                {
                    inst->dirty = false;
                    continue;
                }

                if (!fitsPackedRecord(inst->gpuByteOffset, inst->gpuByteSize, byteData.size()))
                    continue;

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

    void Scene::CreateMeshConstants(CommandBuffer *cmd, bool refreshBounds)
    {
        PE_PROFILE_SCOPE("Scene Mesh Constants");
        RefreshClusterMeshShaderMode();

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
        const bool useMeshConstantsMirror =
            RHII.GetApi() == PE_GRAPHICS_API_DX12 || RHII.GetApi() == PE_GRAPHICS_API_VULKAN;
        m_meshConstants = Buffer::Create({
            .size = meshConstantsSize,
            // TRANSFER_SRC: copy source for ReserveArenaCapacity's regrow copy.
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
            // CPU shadow on DX12 and Vulkan (GPU reads the GPU-only m_meshConstantsDevice mirror,
            // updated via ordered staged GPU copies so CPU writes never race with GPU work).
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE,
            .name = "Scene_meshConstants",
        });

        if (useMeshConstantsMirror)
        {
            m_meshConstantsDevice = Buffer::Create({
                .size = meshConstantsSize,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "Scene_meshConstantsDevice",
            });
        }

        size_t offset = 0;
        m_hasTransparentMeshes = false;
        m_mayHaveAlphaCutCasters = false;
        m_shadowTintCandidates.clear();
        m_hasAlphaBlendMeshes = false;
        m_hasTransmissionMeshes = false;
        m_hasLinesMeshes = false;
        m_hasAdditiveMeshes = false;
        m_hasUnlitAlphaMeshes = false;
        m_alphaBlendMeshCount = 0;
        m_transmissionMeshCount = 0;
        m_visibleCutawaySubjects = 0;
        m_slotPublishedBounds.assign(m_meshCount, AABB{vec3(FLT_MAX), vec3(-FLT_MAX)});
        uint32_t indirectSlot = 0u;
        m_meshConstants->Map();
        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            NodeRuntime &rt = m_nodeRuntime[i];
            rt.publishedCutawaySubject = false;
            if (rt.gpuPending || !IsNodeHierarchyEnabled(m_nodeIds[i]))
                continue;

            if (refreshBounds && m_clustersEnabled)
                RefreshClusterBounds(i);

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
                    m_shadowTintCandidates.emplace_back(MakeHandle(m_nodeIds[i]), meshIdx);
                }
                else if (mesh.renderType == RenderType::Transmission)
                {
                    m_hasTransmissionMeshes = true;
                    m_transmissionMeshCount++;
                    m_shadowTintCandidates.emplace_back(MakeHandle(m_nodeIds[i]), meshIdx);
                }

                m_hasTransparentMeshes = m_hasAlphaBlendMeshes || m_hasTransmissionMeshes;

                Mesh_Constants constants = ComputeMeshConstants(i, meshIdx);
                rt.publishedCutawaySubject = rt.cutawaySubject;

                BufferRange range{};
                range.data = &constants;
                range.offset = offset;
                range.size = sizeof(Mesh_Constants);
                m_meshConstants->Copy(1, &range, true);
                if (indirectSlot < m_slotPublishedBounds.size())
                {
                    m_slotPublishedBounds[indirectSlot] = {
                        vec3(constants.aabbMinX, constants.aabbMinY, constants.aabbMinZ),
                        vec3(constants.aabbMaxX, constants.aabbMaxY, constants.aabbMaxZ),
                    };
                }

                offset += sizeof(Mesh_Constants);
                ++indirectSlot;
            }

            if (rt.publishedCutawaySubject && rt.gpuData.renderVisible)
                ++m_visibleCutawaySubjects;
        }
        m_meshConstants->Flush(offset, 0);
        m_meshConstants->Unmap();
        ++m_meshConstantsVersion;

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
        m_imageZeroAlphaVersion = Image::GetZeroAlphaVersion();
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
        m_meshSafeVEnd.clear();
        m_meshSafeIEnd.clear();
        m_meshSafeEndsDirty = true;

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
        if (m_clusterBvhBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_clusterBvhBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_clusterBvhBuffer = nullptr;
        }
        if (m_clusterPositionBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_clusterPositionBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_clusterPositionBuffer = nullptr;
        }
        if (m_clusterAttributeBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_clusterAttributeBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_clusterAttributeBuffer = nullptr;
        }
        if (m_clusterMeshletBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_clusterMeshletBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_clusterMeshletBuffer = nullptr;
        }
        if (m_clusterMeshletVerticesBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_clusterMeshletVerticesBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_clusterMeshletVerticesBuffer = nullptr;
        }
        if (m_clusterMeshletTrianglesBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_clusterMeshletTrianglesBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_clusterMeshletTrianglesBuffer = nullptr;
        }
        if (m_instanceBvhNodesBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_instanceBvhNodesBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_instanceBvhNodesBuffer = nullptr;
        }
        if (m_instanceBvhOrderBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_instanceBvhOrderBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_instanceBvhOrderBuffer = nullptr;
        }
        m_instanceBvh.Clear();
        m_pendingInstanceBvhUpload = false;
        if (m_clusterPageTableBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_clusterPageTableBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_clusterPageTableBuffer = nullptr;
        }
        if (m_clusterPageRefsBuffer)
        {
            RHII.AddToDeletionQueue([buffer = m_clusterPageRefsBuffer]() mutable
                                    { Buffer::Destroy(buffer); });
            m_clusterPageRefsBuffer = nullptr;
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
        destroyBufferVec(m_indirectClusterHwSS);
        destroyBufferVec(m_indirectClusterHwDS);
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
        destroyBufferVec(m_clusterWorkQueue);
        destroyBufferVec(m_clusterIndirectArgs);
        destroyBufferVec(m_clusterSwQueue);
        destroyBufferVec(m_clusterSwQueueA);
        destroyBufferVec(m_clusterSwQueueB);
        destroyBufferVec(m_clusterSwIndirectArgs);
        destroyBufferVec(m_visibleInstances);
        destroyBufferVec(m_visibleDispatchArgs);
        destroyBufferVec(m_clusterPageRequests);
        for (auto &buf : m_clusterPageRequestsReadback)
        {
            if (buf)
            {
                RHII.AddToDeletionQueue([b = buf]()
                                        {
                                            Buffer *fb = b;
                                            fb->Unmap();
                                            Buffer::Destroy(fb); });
                buf = nullptr;
            }
        }
        m_clusterPageRequestsRecorded.clear();
        m_lastClusterStreamFrame = UINT64_MAX;
        m_clusterNodeQueueCapacity = 0;
        m_clusterLeafQueueCapacity = 0;
        m_clusterSwQueueCapacity = 0;
        if (m_clusterSwVisBuffer)
        {
            RHII.AddToDeletionQueue([b = m_clusterSwVisBuffer]() mutable
                                    { Buffer::Destroy(b); });
            m_clusterSwVisBuffer = nullptr;
            m_clusterSwVisClearedFrame = UINT64_MAX;
        }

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
        destroyBufferVec(m_occClusterHwSSA);
        destroyBufferVec(m_occClusterHwDSA);
        destroyBufferVec(m_occClusterHwSSB);
        destroyBufferVec(m_occClusterHwDSB);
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
        m_arenaSlotCountByOwner.clear();
        m_arenaOwnerNodeByDataOffset.clear();
        m_arenaTransparentCount = 0u;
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
        m_arenaSlotCountByOwner.clear();
        m_arenaOwnerNodeByDataOffset.clear();
        m_arenaTransparentCount = 0u;
        m_arenaFreeSlots.clear();

        if (extraDrawCapacity > 0)
        {
            const uint32_t needed = m_meshCount + extraDrawCapacity;
            uint32_t newMeshCap = std::max(1u, m_meshIndirectCapacity);
            while (newMeshCap < needed)
                newMeshCap <<= 1;

            // m_indirectAll is m_meshIndirectCapacity-sized by CreateIndirectBuffers and kept across
            // instance rebuilds while it fits, so regrow it only when newMeshCap does not fit. Mesh
            // constants below are still EXACT-sized to m_meshCount and use the same size guard.
            if (!m_indirectAll ||
                static_cast<uint64_t>(m_indirectAll->Size()) < uint64_t(newMeshCap) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE)
            {
                Buffer *newIndAll = Buffer::Create({
                    .size = newMeshCap * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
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

            const uint32_t swapCount = static_cast<uint32_t>(m_indirectOpaqueSS.size());
            auto growIndirectVec = [&](std::vector<Buffer *> &vec,
                                       const std::string &name,
                                       PeBufferUsageFlags usage,
                                       size_t elementSize,
                                       uint32_t targetCap,
                                       PeMemoryUsage memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED)
            {
                for (uint32_t i = 0; i < swapCount; ++i)
                {
                    Buffer *nb = Buffer::Create({
                        .size = targetCap * elementSize,
                        .usage = usage,
                        .memoryUsage = memoryUsage,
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

            const bool clusterVisBuffer = SceneUsesClusterVisBuffer();
            const bool clusterBuffersActive = clusterVisBuffer && !m_clusterBvhStore.empty();
            auto growRingBytes = [&](std::vector<Buffer *> &vec,
                                     const std::string &name,
                                     PeBufferUsageFlags usage,
                                     size_t bytes,
                                     PeMemoryUsage memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED)
            {
                for (uint32_t i = 0; i < swapCount; ++i)
                {
                    Buffer *nb = Buffer::Create({
                        .size = bytes,
                        .usage = usage,
                        .memoryUsage = memoryUsage,
                        .name = name + std::to_string(i),
                    });
                    RHII.AddToDeletionQueue(
                        [b = vec[i]]()
                        { Buffer *buf = b; Buffer::Destroy(buf); });
                    vec[i] = nb;
                }
            };

            if (newMeshCap > m_meshIndirectCapacity)
            {
                if (clusterVisBuffer)
                {
                    growIndirectVec(m_indirectOpaqueSS, "indirect_OpaqueSS_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                    growIndirectVec(m_indirectOpaqueDS, "indirect_OpaqueDS_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                    growIndirectVec(m_occOpaqueSSA, "occ_OpaqueSSA_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                    growIndirectVec(m_occOpaqueDSA, "occ_OpaqueDSA_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                    growIndirectVec(m_occOpaqueSSB, "occ_OpaqueSSB_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                    growIndirectVec(m_occOpaqueDSB, "occ_OpaqueDSB_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                }
                growIndirectVec(m_indirectAlphaCutSS, "indirect_AlphaCutSS_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_indirectAlphaCutDS, "indirect_AlphaCutDS_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_indirectAlphaBlend, "indirect_AlphaBlend_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_indirectTransmission, "indirect_Transmission_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_indirectSelected, "indirect_Selected_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_indirectVoxels, "indirect_Voxels_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_indirectTerrain, "indirect_Terrain_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_shadowIndirectVoxels, "shadow_indirect_voxels_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_shadowIndirectTint, "shadow_indirect_tint_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_sortKeysAlphaBlend, "sortKeys_AlphaBlend_", sortFlags,
                                sizeof(float), newMeshCap);
                growIndirectVec(m_sortKeysTransmission, "sortKeys_Transmission_", sortFlags,
                                sizeof(float), newMeshCap);
                growIndirectVec(m_occAlphaCutSSA, "occ_AlphaCutSSA_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_occAlphaCutDSA, "occ_AlphaCutDSA_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_occAlphaCutSSB, "occ_AlphaCutSSB_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_occAlphaCutDSB, "occ_AlphaCutDSB_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newMeshCap);
                growIndirectVec(m_visibleInstances, "visible_instances_",
                                PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                sizeof(uint32_t), newMeshCap, PE_MEMORY_USAGE_GPU_ONLY);

                // Grow visibility buffer (copy existing bits, fill remainder with 1)
                {
                    Buffer *newVis = Buffer::Create({
                        .size = newMeshCap * sizeof(uint32_t),
                        .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_TRANSFER_SRC,
                        .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
                        .name = "occ_visibility",
                    });
                    CommandBuffer *c = q->AcquireCommandBuffer();
                    c->Begin();
                    if (m_visibility && m_meshCount > 0)
                        c->CopyBuffer(m_visibility, newVis, m_meshCount * sizeof(uint32_t), 0, 0);
                    if (newMeshCap > m_meshCount)
                        c->FillBuffer(newVis, m_meshCount * sizeof(uint32_t),
                                      (newMeshCap - m_meshCount) * sizeof(uint32_t), 1u);
                    c->End();
                    q->Submit(1, &c, nullptr, nullptr);
                    c->Wait();
                    c->Return();
                    RHII.AddToDeletionQueue(
                        [b = m_visibility]()
                        { Buffer *buf = b; Buffer::Destroy(buf); });
                    m_visibility = newVis;
                }

                m_meshIndirectCapacity = newMeshCap;
                CreateDrawInstanceBuffers();
            }

            const uint32_t newClusterCap = std::max(m_indirectCapacity, newMeshCap);
            if (newClusterCap > m_indirectCapacity)
            {
                if (!clusterVisBuffer)
                {
                    growIndirectVec(m_indirectOpaqueSS, "indirect_OpaqueSS_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newClusterCap);
                    growIndirectVec(m_indirectOpaqueDS, "indirect_OpaqueDS_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newClusterCap);
                    growIndirectVec(m_occOpaqueSSA, "occ_OpaqueSSA_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newClusterCap);
                    growIndirectVec(m_occOpaqueDSA, "occ_OpaqueDSA_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newClusterCap);
                    growIndirectVec(m_occOpaqueSSB, "occ_OpaqueSSB_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newClusterCap);
                    growIndirectVec(m_occOpaqueDSB, "occ_OpaqueDSB_", indFlags,
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newClusterCap);
                }
                if (clusterBuffersActive)
                {
                    const size_t clusterHwStride = PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE + sizeof(uint32_t);
                    growIndirectVec(m_indirectClusterHwSS, "indirect_ClusterHwSS_", indFlags,
                                    clusterHwStride, newClusterCap);
                    growIndirectVec(m_indirectClusterHwDS, "indirect_ClusterHwDS_", indFlags,
                                    clusterHwStride, newClusterCap);
                    growIndirectVec(m_occClusterHwSSA, "occ_ClusterHwSSA_", indFlags,
                                    clusterHwStride, newClusterCap);
                    growIndirectVec(m_occClusterHwDSA, "occ_ClusterHwDSA_", indFlags,
                                    clusterHwStride, newClusterCap);
                    growIndirectVec(m_occClusterHwSSB, "occ_ClusterHwSSB_", indFlags,
                                    clusterHwStride, newClusterCap);
                    growIndirectVec(m_occClusterHwDSB, "occ_ClusterHwDSB_", indFlags,
                                    clusterHwStride, newClusterCap);
                }
                if (m_clusterSwQueueCapacity > 0)
                {
                    const uint32_t newSwCap = std::min(newClusterCap, kMaxClusterSwQueueCapacity);
                    if (newSwCap > m_clusterSwQueueCapacity)
                    {
                        const uint64_t swBytes = 16ull + static_cast<uint64_t>(newSwCap) * 16ull;
                        PE_ERROR_IF(swBytes > UINT32_MAX, "Cluster SW queue capacity exceeds uint32 byte addressing");
                        const PeBufferUsageFlags swUsage =
                            PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST;
                        growRingBytes(m_clusterSwQueue, "cluster_sw_queue_", swUsage, static_cast<size_t>(swBytes),
                                      PE_MEMORY_USAGE_GPU_ONLY);
                        growRingBytes(m_clusterSwQueueA, "cluster_sw_queueA_", swUsage, static_cast<size_t>(swBytes),
                                      PE_MEMORY_USAGE_GPU_ONLY);
                        growRingBytes(m_clusterSwQueueB, "cluster_sw_queueB_", swUsage, static_cast<size_t>(swBytes),
                                      PE_MEMORY_USAGE_GPU_ONLY);
                        m_clusterSwQueueCapacity = newSwCap;
                    }
                }
                growIndirectVec(m_shadowIndirectRegular, "shadow_indirect_regular_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newClusterCap);
                growIndirectVec(m_shadowIndirectMask, "shadow_indirect_mask_", indFlags,
                                PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, newClusterCap);

                m_indirectCapacity = newClusterCap;
            }

            // Grow mesh constants (+ DX12 device mirror) to newMeshCap whenever they do not fit. They are
            // created EXACT-sized to m_meshCount by CreateMeshConstants, not m_meshIndirectCapacity-padded,
            // so an append at slot m_meshCount overruns them unless they are regrown here even when
            // newMeshCap == m_meshIndirectCapacity.
            if (m_meshConstants && static_cast<uint32_t>(m_meshConstants->Size() / sizeof(Mesh_Constants)) < newMeshCap)
            {
                const size_t newMcSize = newMeshCap * sizeof(Mesh_Constants);
                const bool useMcMirror =
                    RHII.GetApi() == PE_GRAPHICS_API_DX12 || RHII.GetApi() == PE_GRAPHICS_API_VULKAN;
                Buffer *newMc = Buffer::Create({
                    .size = newMcSize,
                    .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST |
                             PE_BUFFER_USAGE_TRANSFER_SRC,
                    .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU_PERSISTENT_DEVICE,
                    .name = "Scene_meshConstants",
                });
                if (m_meshConstants && m_meshCount > 0)
                {
                    // Copy the host-mapped CPU shadow on the CPU across all backends so non-coherent
                    // Vulkan memory never exposes stale bytes when later mapped for staged mirror uploads.
                    const size_t copyBytes = m_meshCount * sizeof(Mesh_Constants);
                    m_meshConstants->Map();
                    newMc->Map();
                    BufferRange previous{m_meshConstants->Data(), copyBytes, 0};
                    newMc->Copy(1, &previous, true);
                    newMc->Flush(copyBytes, 0);
                    newMc->Unmap();
                    m_meshConstants->Unmap();
                }
                RHII.AddToDeletionQueue(
                    [b = m_meshConstants]()
                    { Buffer *buf = b; Buffer::Destroy(buf); });
                m_meshConstants = newMc;

                if (useMcMirror)
                {
                    Buffer *newMcDev = Buffer::Create({
                        .size = newMcSize,
                        .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST |
                                 PE_BUFFER_USAGE_TRANSFER_SRC,
                        .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                        .name = "Scene_meshConstantsDevice",
                    });
                    if (m_meshConstantsDevice && m_meshCount > 0)
                    {
                        CommandBuffer *c = q->AcquireCommandBuffer();
                        c->Begin();
                        BufferBarrierInfo preSrc{};
                        preSrc.buffer = m_meshConstantsDevice;
                        preSrc.stageMask = PE_STAGE_TRANSFER;
                        preSrc.accessMask = PE_ACCESS_TRANSFER_READ;
                        preSrc.offset = 0;
                        preSrc.size = m_meshConstantsDevice->Size();
                        c->BufferBarrier(preSrc);

                        c->CopyBuffer(m_meshConstantsDevice, newMcDev,
                                      m_meshCount * sizeof(Mesh_Constants), 0, 0);

                        BufferBarrierInfo postDst{};
                        postDst.buffer = newMcDev;
                        postDst.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
                        postDst.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
                        postDst.offset = 0;
                        postDst.size = newMcDev->Size();
                        c->BufferBarrier(postDst);
                        newMcDev->GetTrackInfo() = postDst;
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
        ++m_shadowFullInvalidationVersion;
        m_dirtyShadowBounds.clear();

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

    const mat4 *Scene::FindArenaOwnerWorldMatrix(uint32_t dataOffset)
    {
        if (dataOffset == UINT32_MAX)
            return nullptr;

        auto it = m_arenaOwnerNodeByDataOffset.find(dataOffset);
        if (it != m_arenaOwnerNodeByDataOffset.end() &&
            it->second < m_nodeRuntime.size() &&
            m_nodeRuntime[it->second].dataOffset == dataOffset)
        {
            return &m_nodeRuntime[it->second].gpuData.worldMatrix;
        }

        for (uint32_t ni = 0u; ni < GetNodeCount(); ++ni)
        {
            if (m_nodeRuntime[ni].dataOffset == dataOffset)
            {
                m_arenaOwnerNodeByDataOffset[dataOffset] = ni;
                return &m_nodeRuntime[ni].gpuData.worldMatrix;
            }
        }

        if (it != m_arenaOwnerNodeByDataOffset.end())
            m_arenaOwnerNodeByDataOffset.erase(it);
        return nullptr;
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
        if (!reuseSlot && m_meshCount >= m_meshIndirectCapacity)
        {
            PE_WARN("Scene::AddArenaMesh: mesh indirect capacity exceeded (meshCount=%u cap=%u)",
                    m_meshCount, m_meshIndirectCapacity);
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

        // Write mesh constants (CPU shadow; published to m_meshConstantsDevice via immutable staging).
        const size_t mcOffset = static_cast<size_t>(idx) * sizeof(Mesh_Constants);
        Mesh_Constants mc{};
        {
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
            ++m_meshConstantsVersion;
        }

        // Publish the new entry into the GPU-only device mirror through immutable staging so CPU
        // writes to m_meshConstants never race with in-flight GPU work.
        if (m_meshConstantsDevice)
        {
            auto recordMirror = [&](CommandBuffer *cmd)
            {
                BufferTrackInfo &track = m_meshConstantsDevice->GetTrackInfo();
                if (track.stageMask != PE_STAGE_TRANSFER || track.accessMask != PE_ACCESS_TRANSFER_WRITE)
                {
                    if (track.stageMask == PE_STAGE_NONE)
                    {
                        track.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
                        track.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
                    }
                    BufferBarrierInfo pre{};
                    pre.buffer = m_meshConstantsDevice;
                    pre.stageMask = PE_STAGE_TRANSFER;
                    pre.accessMask = PE_ACCESS_TRANSFER_WRITE;
                    pre.offset = 0;
                    pre.size = m_meshConstantsDevice->Size();
                    cmd->BufferBarrier(pre);
                }

                cmd->CopyBufferStaged(m_meshConstantsDevice, &mc, sizeof(Mesh_Constants), mcOffset);
                if (inlineBarriers)
                {
                    BufferBarrierInfo barrier{};
                    barrier.buffer = m_meshConstantsDevice;
                    barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
                    barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
                    barrier.offset = 0;
                    barrier.size = m_meshConstantsDevice->Size();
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
        AABB worldBounds = localBox;
        if (const mat4 *ownerWorld = FindArenaOwnerWorldMatrix(reuseDataOffset))
            worldBounds = TransformAabb(localBox, *ownerWorld);

        ArenaSlot slot{};
        slot.indexCount = drawCmd.indexCount;
        slot.firstIndex = firstIndex;
        slot.vertexOffset = vertexOffset;
        slot.idxByteOffset = idxByteOffset;
        slot.idxBytes = idxBytes;
        slot.vertexCount = vertCount;
        slot.transparent = transparent;
        slot.localBounds = localBox;
        slot.dataOffset = reuseDataOffset;
        if (reuseSlot)
        {
            const ArenaSlot &oldSlot = m_arenaSlots[static_cast<uint32_t>(idx) - m_arenaSlotBase];
            if (oldSlot.indexCount > 0u)
            {
                if (oldSlot.transparent && m_arenaTransparentCount > 0u)
                    --m_arenaTransparentCount;
                if (oldSlot.dataOffset != UINT32_MAX)
                {
                    auto it = m_arenaSlotCountByOwner.find(oldSlot.dataOffset);
                    if (it != m_arenaSlotCountByOwner.end() && --it->second == 0u)
                        m_arenaSlotCountByOwner.erase(it);
                }
            }
            m_arenaSlots[static_cast<uint32_t>(idx) - m_arenaSlotBase] = slot;
        }
        else
        {
            m_arenaSlots.push_back(slot);
            ++m_meshCount;
        }
        if (slot.indexCount > 0u)
        {
            if (slot.transparent)
                ++m_arenaTransparentCount;
            if (slot.dataOffset != UINT32_MAX)
                ++m_arenaSlotCountByOwner[slot.dataOffset];
        }

        m_arenaVertexUsed += vertCount;
        m_arenaIdxUsed += idxBytes;
        // New mesh-constants entry published — re-point geoVersion-gated descriptor sets and invalidate overlapping VSM pages.
        m_geometryVersion++;
        RecordDirtyShadowBounds(worldBounds);
        ++m_transformVersion;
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
        AABB removedWorldBounds = removed.localBounds;
        if (const mat4 *ownerWorld = FindArenaOwnerWorldMatrix(removed.dataOffset))
            removedWorldBounds = TransformAabb(removed.localBounds, *ownerWorld);

        if (removed.indexCount > 0u)
        {
            if (removed.transparent && m_arenaTransparentCount > 0u)
                --m_arenaTransparentCount;
            if (removed.dataOffset != UINT32_MAX)
            {
                auto it = m_arenaSlotCountByOwner.find(removed.dataOffset);
                if (it != m_arenaSlotCountByOwner.end() && --it->second == 0u)
                    m_arenaSlotCountByOwner.erase(it);
            }
        }

        m_arenaVertexUsed -= removed.vertexCount;
        m_arenaIdxUsed -= removed.idxBytes;
        m_geometryVersion++;
        RecordDirtyShadowBounds(removedWorldBounds);
        ++m_transformVersion;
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

    std::vector<Scene::OpenPBRForwardDraw> Scene::GetOpenPBRForwardDraws(const Camera &camera, bool includeLegacy) const
    {
        std::vector<OpenPBRForwardDraw> draws;
        if (!includeLegacy && m_openpbrForwardModules.empty())
            return draws;

        const bool useForward = SceneUsesOpenPBR();

        const vec3 position = camera.GetPosition();
        const bool orthographic = camera.IsOrthographic();
        const vec3 forward = orthographic ? camera.GetFront() : vec3(0.f);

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
                const bool forwardMesh = useForward && MeshUsesOpenPBRForward(mesh);
                const bool blended = mesh.renderType == RenderType::AlphaBlend || mesh.renderType == RenderType::Transmission;
                if (mesh.indexCount == 0 || !blended || (!forwardMesh && !includeLegacy))
                    continue;

                // Hybrid traces Transmission meshes (SetOpenPBRForwardRaster): shaded here too, they would cover the trace,
                // so the forward pass only gives depth of field their depth.
                const bool dofOnly = m_openpbrTraceTransmission && mesh.renderType == RenderType::Transmission;

                const uint32_t module = forwardMesh ? mesh.materialInstance->gpuOpenPBRModule : UINT32_MAX;
                if (forwardMesh && module == UINT32_MAX) // not packed yet: the byte rebuild that follows the assignment packs it
                    continue;

                const vec3 localCentre = (mesh.boundingBox.min + mesh.boundingBox.max) * 0.5f;
                const vec3 centre = vec3(rt.gpuData.worldMatrix * vec4(localCentre, 1.0f));
                const vec3 offset = centre - position;
                const float distance = orthographic ? glm::dot(offset, forward) : glm::length(offset);
                draws.push_back({module,
                                 rt.meshRefIndirect[slot],
                                 mesh.indexCount,
                                 mesh.indexOffset,
                                 static_cast<int32_t>(mesh.vertexOffset),
                                 distance,
                                 mesh.renderType == RenderType::Transmission,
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

    static vec4 VoxelClipErrorScale(const mat4 &vp, const mat4 &world)
    {
        // Bound roundoff before cancellation in both VS multiplies and the clip-plane sum.
        vec4 weights;
        for (int j = 0; j < 4; ++j)
            weights[j] = glm::dot(glm::abs(vp[j]), vec4(1.f));

        constexpr float tolerance = 32.f * std::numeric_limits<float>::epsilon();
        vec4 scale;
        for (int j = 0; j < 4; ++j)
            scale[j] = tolerance * glm::dot(weights, glm::abs(world[j]));

        return scale;
    }

    static bool OutsideVoxelClip(const AABB &box, const std::array<vec4, 6> &planes, const vec4 &errorScale)
    {
        const vec3 magnitude = glm::max(glm::abs(box.min), glm::abs(box.max));
        const float margin = glm::dot(errorScale, vec4(magnitude, 1.f));

        for (const vec4 &plane : planes)
        {
            const vec3 corner(plane.x >= 0.f ? box.max.x : box.min.x,
                              plane.y >= 0.f ? box.max.y : box.min.y,
                              plane.z >= 0.f ? box.max.z : box.min.z);
            if (glm::dot(vec3(plane), corner) + plane.w < -margin)
                return true;
        }

        return false;
    }

    std::vector<Scene::VoxelTransparentDraw> Scene::GetVoxelTransparentDraws() const
    {
        // Transparent (water) arena slots are tombstoned to indexCount=0 on release and never relocate
        // while live, so the CPU shadow is the authoritative draw list — no GPU readback. slot index =
        // m_arenaSlotBase + i is the firstInstance the voxel VS reads for its origin/transform.
        std::vector<VoxelTransparentDraw> draws;
        const auto &settings = Settings::Get<SceneSettings>();
        const bool hasCamera = !m_cameras.empty() && m_cameras[0];
        const bool cull = settings.frustum_culling && !settings.freeze_frustum_culling && hasCamera;
        uint32_t owner = UINT32_MAX;
        bool visible = true;
        std::array<vec4, 6> planes{};
        vec4 errorScale{};

        for (size_t i = 0; i < m_arenaSlots.size(); ++i)
        {
            const ArenaSlot &s = m_arenaSlots[i];
            if (!s.transparent || s.indexCount == 0)
                continue;

            if (s.dataOffset != owner && s.dataOffset != UINT32_MAX)
            {
                const auto it = m_arenaOwnerNodeByDataOffset.find(s.dataOffset);
                if (it != m_arenaOwnerNodeByDataOffset.end() && it->second < m_nodeRuntime.size() &&
                    m_nodeRuntime[it->second].dataOffset == s.dataOffset)
                {
                    owner = s.dataOffset;
                    const NodeRuntime &rt = m_nodeRuntime[it->second];
                    visible = rt.gpuData.renderVisible != 0u && IsNodeHierarchyEnabled(m_nodeIds[it->second]);
                    if (visible && cull)
                    {
                        const mat4 &world = rt.gpuData.worldMatrix;
                        const mat4 &vp = m_frameData.viewProjection;
                        // Keep the jittered infinite far plane unnormalized.
                        planes = HingeField::PlanesFromMatrix(vp * world);
                        errorScale = VoxelClipErrorScale(vp, world);
                    }
                }
            }

            if (owner != UINT32_MAX && s.dataOffset == owner)
            {
                if (!visible || (cull && OutsideVoxelClip(s.localBounds, planes, errorScale)))
                    continue;
            }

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
            const PeBarrierSync mcStages =
                PE_STAGE_COMPUTE_SHADER | PE_STAGE_ALL_GRAPHICS;
            whole(m_meshConstantsDevice, mcStages, PE_ACCESS_SHADER_STORAGE_READ);
            BufferBarrierInfo bi{};
            bi.buffer = m_meshConstantsDevice;
            bi.stageMask = mcStages;
            bi.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            bi.offset = 0;
            bi.size = m_meshConstantsDevice->Size();
            m_meshConstantsDevice->GetTrackInfo() = bi;
        }
    }

    Mesh_Constants Scene::ComputeMeshConstants(uint32_t nodeIndex, int meshIndex)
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

        const bool streamedClusterVerts = IsMeshClusterVertexStreamed(meshIndex);
        const uint32_t flags = ComputeMeshEditorFlags(mesh,
                                                      m_nodeRuntime[nodeIndex],
                                                      IsSelectedInHierarchy(m_nodeIds[nodeIndex]),
                                                      m_nodeComponentCache[nodeIndex].sprite != nullptr,
                                                      streamedClusterVerts,
                                                      m_useClusterMeshShaders);
        constants.editorFlags = flags;
        constants.renderType = static_cast<uint32_t>(mesh.renderType);

        // ShadowCullCS and ClusterEmitCS counter 3. Partial updates can add candidates;
        // only a full constants rebuild can prove that the last one disappeared.
        const bool cutout = mesh.renderType == RenderType::AlphaCut || alphaCut > 0.0f;
        if (cutout || baseColorAlpha <= 0.0f || (flags & kBaseColorHasZeroAlpha))
            m_mayHaveAlphaCutCasters = true;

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
        constants.clusterBvhRootOffset = mesh.clusterBvhRootOffset;
        constants.clusterBvhRootCount = mesh.clusterBvhRootCount;
        constants.clusterVertexDelta = (!streamedClusterVerts && mesh.clusterVertexOffset != 0xFFFFFFFFu)
                                           ? static_cast<int32_t>(mesh.clusterVertexOffset) - static_cast<int32_t>(mesh.vertexOffset)
                                           : 0;
        if (mesh.materialInstance)
        {
            constants.wpoAmplitude = mesh.materialInstance->GetWpoAmplitude();
            constants.wpoFrequency = mesh.materialInstance->GetWpoFrequency();
            constants.wpoSpeed = mesh.materialInstance->GetWpoSpeed();
            constants.wpoMode = mesh.materialInstance->GetWpoMode();
        }
        else if (mesh.material)
        {
            constants.wpoAmplitude = mesh.material->wpoAmplitude;
            constants.wpoFrequency = mesh.material->wpoFrequency;
            constants.wpoSpeed = mesh.material->wpoSpeed;
            constants.wpoMode = mesh.material->wpoMode;
        }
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
        std::vector<std::pair<size_t, Mesh_Constants>> deviceUploads;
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
                    deviceUploads.push_back({offset, constants});
                firstOffset = std::min(firstOffset, offset);
                lastOffset = std::max(lastOffset, offset + sizeof(Mesh_Constants));
                RecordDirtyShadowBounds(m_nodeRuntime[nodeIndex].worldAABB);
            }
        }

        if (firstOffset != SIZE_MAX)
        {
            m_meshConstants->Flush(lastOffset - firstOffset, firstOffset);
            ++m_transformVersion;
            ++m_meshConstantsVersion;
        }
        m_meshConstants->Unmap();

        if (m_meshConstantsDevice && !deviceUploads.empty())
        {
            BufferTrackInfo &track = m_meshConstantsDevice->GetTrackInfo();
            if (track.stageMask == PE_STAGE_NONE)
            {
                track.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
                track.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            }
            BufferBarrierInfo pre{};
            pre.buffer = m_meshConstantsDevice;
            pre.stageMask = PE_STAGE_TRANSFER;
            pre.accessMask = PE_ACCESS_TRANSFER_WRITE;
            pre.offset = 0;
            pre.size = m_meshConstantsDevice->Size();
            cmd->BufferBarrier(pre);

            for (auto &[off, data] : deviceUploads)
                cmd->CopyBufferStaged(m_meshConstantsDevice, &data, sizeof(Mesh_Constants), off);

            BufferBarrierInfo barrier{};
            barrier.buffer = m_meshConstantsDevice;
            barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            barrier.offset = 0;
            barrier.size = m_meshConstantsDevice->Size();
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

        // The mesh's reserved ranges must sit inside the uploaded ordinary geometry layout —
        // never write past the uploaded ordinary index slice into the cluster streaming pool.
        if (static_cast<size_t>(mesh.vertexOffset) + vertexCopyCount > m_verticesCount ||
            static_cast<size_t>(mesh.positionsOffset) + vertexCopyCount > m_positionsCount ||
            static_cast<size_t>(mesh.indexOffset) + indexCopyCount > m_uploadedOrdinaryIndexCount ||
            mesh.aabbVertexOffset + 8 > m_aabbVerticesCount)
        {
            PE_WARN("Scene::UpdateStreamedMesh: mesh %d ranges outside the uploaded geometry buffer", meshIndex);
            return false;
        }

        EnsureStreamedMeshSafeEnds();

        // Order prior GPU vertex/index/shader reads before transfer writes into m_buffer.
        {
            BufferTrackInfo &bufTrack = m_buffer->GetTrackInfo();
            if (bufTrack.stageMask == PE_STAGE_NONE)
            {
                bufTrack.stageMask =
                    PE_STAGE_VERTEX_INPUT | PE_STAGE_VERTEX_SHADER | PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER;
                bufTrack.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ | PE_ACCESS_INDEX_READ | PE_ACCESS_SHADER_READ;
            }
            BufferBarrierInfo preGeom{};
            preGeom.buffer = m_buffer;
            preGeom.stageMask = PE_STAGE_TRANSFER;
            preGeom.accessMask = PE_ACCESS_TRANSFER_WRITE;
            preGeom.offset = 0;
            preGeom.size = m_buffer->Size();
            cmd->BufferBarrier(preGeom);
        }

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

            // Depth-prepass/shadows bind the PositionUvVertex stream at the same vertex index.
            const size_t pOff =
                m_positionsOffset + static_cast<size_t>(mesh.positionsOffset) * sizeof(PositionUvVertex);
            cmd->CopyBufferStaged(m_buffer, m_positionUvStore.data() + mesh.positionsOffset,
                                  static_cast<size_t>(vertexCopyCount) * sizeof(PositionUvVertex), pOff);
        }
        if (indexCopyCount > 0)
        {
            const size_t iOff = static_cast<size_t>(mesh.indexOffset) * sizeof(uint32_t);
            cmd->CopyBufferStaged(m_buffer, m_indexStore.data() + mesh.indexOffset,
                                  static_cast<size_t>(indexCopyCount) * sizeof(uint32_t), iOff);
        }
        // 8 AABB corner vertices (Hi-Z occluder proxy / debug AABB draw).
        const size_t aOff = m_aabbVerticesOffset + mesh.aabbVertexOffset * sizeof(AabbVertex);
        cmd->CopyBufferStaged(m_buffer, m_aabbVertexStore.data() + mesh.aabbVertexOffset,
                              8 * sizeof(AabbVertex), aOff);

        // Indirect draw template: live indexCount (the budget tail is never drawn). LOD-enabled meshes
        // get firstIndex/indexCount overridden by the cull from Mesh_Constants anyway.
        PeDrawIndexedIndirectCommand drawCmd{};
        drawCmd.indexCount = mesh.indexCount;
        drawCmd.instanceCount = 1;
        drawCmd.firstIndex = mesh.indexOffset;
        drawCmd.vertexOffset = static_cast<int32_t>(mesh.vertexOffset);
        drawCmd.firstInstance = slot;

        std::vector<std::pair<size_t, PeDrawIndexedIndirectCommand>> indirectUploads;
        indirectUploads.push_back({static_cast<size_t>(slot) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, drawCmd});

        // Precomputed ownership tells us whether this mesh's vertex/index slice overlaps any other
        // live mesh so uniquely owned terrain tiles skip full-scene scans even when other meshes are clustered.
        const uint64_t updVStart = mesh.vertexOffset;
        const uint64_t updVEnd = updVStart + std::max(mesh.vertexCount, vertexCopyCount);
        const uint64_t updIStart = mesh.indexOffset;
        const uint64_t updIEnd = updIStart + std::max(mesh.indexCount, indexCopyCount);
        auto rangesOverlap = [](uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) -> bool
        {
            return a0 < a1 && b0 < b1 && a0 < b1 && b0 < a1;
        };

        const bool isTerrainTile = mesh.material && mesh.material->terrain;
        const bool vRangeShared = updVStart < updVEnd &&
                                  (static_cast<size_t>(meshIndex) >= m_meshSafeVEnd.size() ||
                                   updVEnd > m_meshSafeVEnd[static_cast<size_t>(meshIndex)]);
        const bool iRangeShared = updIStart < updIEnd &&
                                  (static_cast<size_t>(meshIndex) >= m_meshSafeIEnd.size() ||
                                   updIEnd > m_meshSafeIEnd[static_cast<size_t>(meshIndex)]);
        const bool rangeSharedWithOtherMesh = vRangeShared || iRangeShared;
        const bool hasClusterData = !m_generatedClusters.empty() || !m_clusterBvhStore.empty();
        const bool isSharedMesh = static_cast<size_t>(meshIndex) < m_meshInstanceCounts.size() &&
                                  m_meshInstanceCounts[static_cast<size_t>(meshIndex)] > 1u;

        // Record edited range whenever this mesh is non-terrain OR shares its range with another mesh
        // (so a shared clustered sibling never resurrects stale baked clusters on a future rebuild).
        if (!isTerrainTile || rangeSharedWithOtherMesh)
        {
            const std::array<uint64_t, 4> editedRange{updVStart, updVEnd, updIStart, updIEnd};
            bool mergedRange = false;
            for (auto &existing : m_invalidatedClusterRanges)
            {
                if (existing == editedRange)
                {
                    mergedRange = true;
                    break;
                }
                const bool vHit = rangesOverlap(existing[0], existing[1], updVStart, updVEnd);
                const bool iHit = rangesOverlap(existing[2], existing[3], updIStart, updIEnd);
                if (vHit && iHit)
                {
                    existing[0] = std::min(existing[0], updVStart);
                    existing[1] = std::max(existing[1], updVEnd);
                    existing[2] = std::min(existing[2], updIStart);
                    existing[3] = std::max(existing[3], updIEnd);
                    mergedRange = true;
                    break;
                }
            }
            if (!mergedRange)
                m_invalidatedClusterRanges.push_back(editedRange);
        }

        std::vector<uint8_t> affectedMeshes;
        bool needSharedInstanceSync = isSharedMesh;
        if (rangeSharedWithOtherMesh || (!isTerrainTile && hasClusterData))
        {
            if (hasClusterData)
            {
                for (auto it = m_generatedClusters.begin(); it != m_generatedClusters.end();)
                {
                    const auto &key = it->first;
                    const bool vHit = rangesOverlap(key[0], static_cast<uint64_t>(key[0]) + key[1], updVStart, updVEnd);
                    const bool iHit = rangesOverlap(key[2], static_cast<uint64_t>(key[2]) + key[3], updIStart, updIEnd);
                    if (vHit || iHit)
                        it = m_generatedClusters.erase(it);
                    else
                        ++it;
                }
            }

            affectedMeshes.assign(m_meshes.size(), 0u);
            for (size_t mi = 0u; mi < m_meshes.size(); ++mi)
            {
                Mesh &other = m_meshes[mi];
                const bool isTarget = static_cast<int>(mi) == meshIndex;
                const bool vHit = rangesOverlap(other.vertexOffset,
                                                static_cast<uint64_t>(other.vertexOffset) + other.vertexCount,
                                                updVStart,
                                                updVEnd);
                const bool iHit = rangesOverlap(other.indexOffset,
                                                static_cast<uint64_t>(other.indexOffset) + other.indexCount,
                                                updIStart,
                                                updIEnd);
                if (!isTarget && !vHit && !iHit)
                    continue;

                affectedMeshes[mi] = 1u;
                if (!isTarget)
                {
                    if (vHit && mi < m_meshSafeVEnd.size())
                    {
                        m_meshSafeVEnd[mi] = 0u;
                        if (static_cast<size_t>(meshIndex) < m_meshSafeVEnd.size())
                            m_meshSafeVEnd[static_cast<size_t>(meshIndex)] = 0u;
                    }
                    if (iHit && mi < m_meshSafeIEnd.size())
                    {
                        m_meshSafeIEnd[mi] = 0u;
                        if (static_cast<size_t>(meshIndex) < m_meshSafeIEnd.size())
                            m_meshSafeIEnd[static_cast<size_t>(meshIndex)] = 0u;
                    }

                    needSharedInstanceSync = true;
                    if (other.skinned)
                        m_meshRuntimes[mi].skinBounds.joints.clear();
                    // Recompute the overlapping mesh's local AABB (and debug AABB corners) from live
                    // CPU stores before publishing updated constants, BVH bounds, and shadow invalidation.
                    if (other.indexOffset <= m_indexStore.size() &&
                        other.indexCount <= m_indexStore.size() - other.indexOffset &&
                        other.vertexOffset <= m_vertexStore.size())
                    {
                        AABB recomputed{vec3(FLT_MAX), vec3(-FLT_MAX)};
                        bool anyVertex = false;
                        for (uint32_t k = 0u; k < other.indexCount; ++k)
                        {
                            const size_t vi =
                                static_cast<size_t>(other.vertexOffset) + m_indexStore[other.indexOffset + k];
                            if (vi >= m_vertexStore.size())
                                continue;

                            const auto &pos = m_vertexStore[vi].position;
                            const vec3 p(pos[0], pos[1], pos[2]);
                            recomputed.min = min(recomputed.min, p);
                            recomputed.max = max(recomputed.max, p);
                            anyVertex = true;
                        }
                        if (anyVertex)
                        {
                            other.boundingBox = recomputed;
                            if (other.aabbVertexOffset != mesh.aabbVertexOffset &&
                                other.aabbVertexOffset + 8u <= m_aabbVerticesCount &&
                                other.aabbVertexOffset + 8u <= m_aabbVertexStore.size())
                            {
                                const vec3 corners[8] = {
                                    {recomputed.min.x, recomputed.min.y, recomputed.min.z},
                                    {recomputed.max.x, recomputed.min.y, recomputed.min.z},
                                    {recomputed.max.x, recomputed.max.y, recomputed.min.z},
                                    {recomputed.min.x, recomputed.max.y, recomputed.min.z},
                                    {recomputed.min.x, recomputed.min.y, recomputed.max.z},
                                    {recomputed.max.x, recomputed.min.y, recomputed.max.z},
                                    {recomputed.max.x, recomputed.max.y, recomputed.max.z},
                                    {recomputed.min.x, recomputed.max.y, recomputed.max.z},
                                };
                                for (size_t c = 0u; c < 8u; ++c)
                                {
                                    m_aabbVertexStore[other.aabbVertexOffset + c].position[0] = corners[c].x;
                                    m_aabbVertexStore[other.aabbVertexOffset + c].position[1] = corners[c].y;
                                    m_aabbVertexStore[other.aabbVertexOffset + c].position[2] = corners[c].z;
                                }
                                const size_t sibAabbOff =
                                    m_aabbVerticesOffset + static_cast<size_t>(other.aabbVertexOffset) * sizeof(AabbVertex);
                                cmd->CopyBufferStaged(m_buffer,
                                                      m_aabbVertexStore.data() + other.aabbVertexOffset,
                                                      8u * sizeof(AabbVertex),
                                                      sibAabbOff);
                            }
                        }
                    }
                }

                if (other.clusterBvhRootCount != 0u || other.clusterCount != 0u)
                {
                    other.clusterOffset = 0u;
                    other.clusterCount = 0u;
                    other.clusterBvhRootOffset = 0u;
                    other.clusterBvhRootCount = 0u;
                    other.clusterVertexOffset = 0xFFFFFFFFu;
                    other.clusterGroupCount = 0u;
                    other.clusterBvhNodeCount = 0u;
                    if (mi < m_meshClusterStreamedVertices.size())
                        m_meshClusterStreamedVertices[mi] = 0u;
                }
            }
        }

        // Single post-copy barrier for all m_buffer writes (primary vertices/indices/AABB + sibling AABBs).
        {
            BufferBarrierInfo postGeom{};
            postGeom.buffer = m_buffer;
            postGeom.stageMask = PE_STAGE_VERTEX_INPUT | PE_STAGE_ALL_GRAPHICS | PE_STAGE_COMPUTE_SHADER;
            postGeom.accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ | PE_ACCESS_INDEX_READ | PE_ACCESS_SHADER_READ;
            postGeom.offset = 0;
            postGeom.size = m_buffer->Size();
            cmd->BufferBarrier(postGeom);
        }

        auto transformValidBounds = [](const AABB &localBox, const mat4 &worldMatrix, AABB &outWorldAabb) -> bool
        {
            if (localBox.min.x > localBox.max.x ||
                localBox.min.y > localBox.max.y ||
                localBox.min.z > localBox.max.z)
            {
                return false;
            }

            outWorldAabb = {vec3(FLT_MAX), vec3(-FLT_MAX)};
            for (int corner = 0; corner < 8; ++corner)
            {
                const vec3 p(
                    (corner & 1) ? localBox.max.x : localBox.min.x,
                    (corner & 2) ? localBox.max.y : localBox.min.y,
                    (corner & 4) ? localBox.max.z : localBox.min.z);
                const vec3 wp = vec3(worldMatrix * vec4(p, 1.0f));
                outWorldAabb.min = min(outWorldAabb.min, wp);
                outWorldAabb.max = max(outWorldAabb.max, wp);
            }
            return true;
        };

        auto localBoundsFromConstants = [](const Mesh_Constants &c) -> AABB
        {
            return {
                vec3(c.aabbMinX, c.aabbMinY, c.aabbMinZ),
                vec3(c.aabbMaxX, c.aabbMaxY, c.aabbMaxZ),
            };
        };

        if (m_slotPublishedBounds.size() < m_meshCount)
            m_slotPublishedBounds.resize(m_meshCount, AABB{vec3(FLT_MAX), vec3(-FLT_MAX)});

        // Collect primary + sibling Mesh_Constants updates using CPU-tracked previous bounds
        // (no GPU readback map, immune to async copy latency and WebGPU unmap uploads), then
        // publish through ordered GPU staged copies with pre- and post-copy barriers.
        Mesh_Constants mc = ComputeMeshConstants(node->index, meshIndex);
        mc.clusterBvhRootOffset = 0u;
        mc.clusterBvhRootCount = 0u;
        const size_t mcOffset = static_cast<size_t>(slot) * sizeof(Mesh_Constants);
        const AABB prevLocalBounds = m_slotPublishedBounds[slot];
        const AABB newLocalBounds = localBoundsFromConstants(mc);
        m_slotPublishedBounds[slot] = newLocalBounds;

        std::vector<std::pair<size_t, Mesh_Constants>> constantUploads;
        constantUploads.push_back({mcOffset, mc});

        auto expandNodeWorldAabb = [&](uint32_t ni, const AABB &addedWorldAabb)
        {
            NodeRuntime &nodeRt = m_nodeRuntime[ni];
            if (nodeRt.worldAABB.min.x > nodeRt.worldAABB.max.x ||
                nodeRt.worldAABB.min.y > nodeRt.worldAABB.max.y ||
                nodeRt.worldAABB.min.z > nodeRt.worldAABB.max.z)
            {
                nodeRt.worldAABB = addedWorldAabb;
            }
            else
            {
                nodeRt.worldAABB.min = min(nodeRt.worldAABB.min, addedWorldAabb.min);
                nodeRt.worldAABB.max = max(nodeRt.worldAABB.max, addedWorldAabb.max);
            }
        };

        std::vector<uint32_t> extraUpdatedNodes;
        if (needSharedInstanceSync)
        {
            for (uint32_t ni = 0u; ni < GetNodeCount(); ++ni)
            {
                if (m_nodeRuntime[ni].gpuPending || !IsNodeHierarchyEnabled(m_nodeIds[ni]))
                    continue;

                bool nodeTouched = false;
                bool nodeHasAffectedSkinned = false;
                const auto &refs = m_nodeComponentCache[ni].meshRefs->meshRefs;
                for (uint32_t rs = 0u; rs < refs.size(); ++rs)
                {
                    const int otherMeshIdx = refs[rs];
                    if (!IsValidMeshIndex(otherMeshIdx))
                        continue;

                    const bool matchMesh = (otherMeshIdx == meshIndex) ||
                                           (static_cast<size_t>(otherMeshIdx) < affectedMeshes.size() &&
                                            affectedMeshes[static_cast<size_t>(otherMeshIdx)] != 0u);
                    if (!matchMesh)
                        continue;

                    const uint32_t otherSlot = GetMeshRefIndirectSlot(m_nodeIds[ni], rs);
                    if (otherSlot == UINT32_MAX || otherSlot >= m_meshCount)
                        continue;

                    if (otherSlot == slot)
                        continue;

                    const size_t otherOff = static_cast<size_t>(otherSlot) * sizeof(Mesh_Constants);
                    const AABB otherPrevLocal = m_slotPublishedBounds[otherSlot];
                    Mesh_Constants otherMc = ComputeMeshConstants(ni, otherMeshIdx);
                    otherMc.clusterBvhRootOffset = 0u;
                    otherMc.clusterBvhRootCount = 0u;
                    const AABB otherNewLocal = localBoundsFromConstants(otherMc);
                    m_slotPublishedBounds[otherSlot] = otherNewLocal;
                    constantUploads.push_back({otherOff, otherMc});
                    nodeTouched = true;

                    if (otherMeshIdx == meshIndex)
                    {
                        PeDrawIndexedIndirectCommand otherDrawCmd = drawCmd;
                        otherDrawCmd.firstInstance = otherSlot;
                        const size_t indOff = static_cast<size_t>(otherSlot) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
                        indirectUploads.push_back({indOff, otherDrawCmd});
                    }

                    if (m_meshes[otherMeshIdx].skinned)
                    {
                        nodeHasAffectedSkinned = true;
                        MarkNodeDirty(m_nodeIds[ni]);
                        continue;
                    }

                    const mat4 &otherWorld = m_nodeRuntime[ni].gpuData.worldMatrix;
                    AABB otherPrevWorld{};
                    if (transformValidBounds(otherPrevLocal, otherWorld, otherPrevWorld))
                        RecordDirtyShadowBounds(otherPrevWorld);
                    else
                        RecordDirtyShadowBounds(m_nodeRuntime[ni].worldAABB);

                    AABB otherNewWorld{};
                    if (transformValidBounds(otherNewLocal, otherWorld, otherNewWorld))
                    {
                        RecordDirtyShadowBounds(otherNewWorld);
                        expandNodeWorldAabb(ni, otherNewWorld);
                        if (!m_instanceBvh.IsEmpty())
                            m_instanceBvh.RefitInstance(otherSlot, otherNewWorld.min, otherNewWorld.max);
                    }
                }
                if (nodeTouched && ni != node->index && m_nodeRuntime[ni].gpuData.clusterDisplacementPad > 0.f)
                    RefreshClusterBounds(ni);

                if (nodeTouched && !nodeHasAffectedSkinned && ni != node->index)
                    extraUpdatedNodes.push_back(ni);
            }
        }

        if (!mesh.skinned)
        {
            const mat4 &worldMatrix = m_nodeRuntime[node->index].gpuData.worldMatrix;
            AABB prevWorldAabb{};
            if (transformValidBounds(prevLocalBounds, worldMatrix, prevWorldAabb))
                RecordDirtyShadowBounds(prevWorldAabb);

            AABB newWorldAabb{};
            if (transformValidBounds(newLocalBounds, worldMatrix, newWorldAabb))
            {
                RecordDirtyShadowBounds(newWorldAabb);
                expandNodeWorldAabb(node->index, newWorldAabb);
                if (!m_instanceBvh.IsEmpty())
                    m_instanceBvh.RefitInstance(slot, newWorldAabb.min, newWorldAabb.max);
            }
        }

        if (m_nodeRuntime[node->index].gpuData.clusterDisplacementPad > 0.f)
            RefreshClusterBounds(node->index);

        // Batched terrain tile uploads tighten the shared host AABB once after the batch via
        // RefreshNodeWorldAabb; non-terrain edits tighten immediately.
        if (!isTerrainTile)
        {
            RefreshNodeWorldAabb(node);
            for (uint32_t ni : extraUpdatedNodes)
                RefreshNodeWorldAabb(m_nodeIds[ni]);
        }
        ++m_transformVersion;

        // Publish primary + sibling indirect draw commands with pre- and post-copy barriers so
        // earlier in-flight indirect reads complete before transfer writes overwrite m_indirectAll.
        {
            BufferTrackInfo &indTrack = m_indirectAll->GetTrackInfo();
            if (indTrack.stageMask == PE_STAGE_NONE)
            {
                indTrack.stageMask = PE_STAGE_DRAW_INDIRECT | PE_STAGE_COMPUTE_SHADER;
                indTrack.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ;
            }
            BufferBarrierInfo preInd{};
            preInd.buffer = m_indirectAll;
            preInd.stageMask = PE_STAGE_TRANSFER;
            preInd.accessMask = PE_ACCESS_TRANSFER_WRITE;
            preInd.offset = 0;
            preInd.size = m_indirectAll->Size();
            cmd->BufferBarrier(preInd);

            for (auto &[indOff, indCmd] : indirectUploads)
                cmd->CopyBufferStaged(m_indirectAll, &indCmd, PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, indOff);

            BufferBarrierInfo postInd{};
            postInd.buffer = m_indirectAll;
            postInd.stageMask = PE_STAGE_DRAW_INDIRECT | PE_STAGE_COMPUTE_SHADER;
            postInd.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ;
            postInd.offset = 0;
            postInd.size = m_indirectAll->Size();
            cmd->BufferBarrier(postInd);
        }

        auto publishStagedConstants = [&](Buffer *gpuTarget)
        {
            BufferTrackInfo &track = gpuTarget->GetTrackInfo();
            if (track.stageMask == PE_STAGE_NONE)
            {
                track.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
                track.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            }

            BufferBarrierInfo preWrite{};
            preWrite.buffer = gpuTarget;
            preWrite.stageMask = PE_STAGE_TRANSFER;
            preWrite.accessMask = PE_ACCESS_TRANSFER_WRITE;
            preWrite.offset = 0;
            preWrite.size = gpuTarget->Size();
            cmd->BufferBarrier(preWrite);

            for (auto &[off, data] : constantUploads)
                cmd->CopyBufferStaged(gpuTarget, &data, sizeof(Mesh_Constants), off);

            BufferBarrierInfo postWrite{};
            postWrite.buffer = gpuTarget;
            postWrite.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
            postWrite.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            postWrite.offset = 0;
            postWrite.size = gpuTarget->Size();
            cmd->BufferBarrier(postWrite);
            gpuTarget->GetTrackInfo() = postWrite;
        };

        if (m_meshConstantsDevice)
        {
            // DX12: keep the CPU shadow in sync and publish ordered GPU copies to the device mirror.
            m_meshConstants->Map();
            for (auto &[off, data] : constantUploads)
            {
                BufferRange r{&data, sizeof(Mesh_Constants), off};
                m_meshConstants->Copy(1, &r, true);
                m_meshConstants->Flush(sizeof(Mesh_Constants), off);
            }
            m_meshConstants->Unmap();
            publishStagedConstants(m_meshConstantsDevice);
        }
        else if (RHII.GetApi() == PE_GRAPHICS_API_WEBGPU)
        {
            m_meshConstants->Map();
            for (auto &[off, data] : constantUploads)
            {
                BufferRange r{&data, sizeof(Mesh_Constants), off};
                m_meshConstants->Copy(1, &r, true);
                m_meshConstants->Flush(sizeof(Mesh_Constants), off);
            }
            m_meshConstants->Unmap();
        }
        else
        {
            // Vulkan: barrier prior shader reads -> transfer write, copy from immutable staging,
            // then barrier transfer write -> shader reads.
            publishStagedConstants(m_meshConstants);
        }

        if (!constantUploads.empty())
            ++m_meshConstantsVersion;
        return true;
    }

    void Scene::RefreshNodeWorldAabb(NodeId *node)
    {
        if (!IsNodeAlive(node))
            return;

        const uint32_t ni = node->index;
        NodeRuntime &nodeRt = m_nodeRuntime[ni];
        const auto &nodeRefs = m_nodeComponentCache[ni].meshRefs->meshRefs;
        for (int mIdx : nodeRefs)
        {
            if (IsValidMeshIndex(mIdx) && m_meshes[mIdx].skinned)
            {
                // Preserve skinned meshes in the aggregate box via the pose-aware matrix update.
                MarkNodeDirty(node);
                return;
            }
        }

        AABB aggregate{vec3(FLT_MAX), vec3(-FLT_MAX)};
        bool hasBounds = false;
        for (int mIdx : nodeRefs)
        {
            if (!IsValidMeshIndex(mIdx))
                continue;

            const AABB &localBox = m_meshes[mIdx].boundingBox;
            if (localBox.min.x > localBox.max.x ||
                localBox.min.y > localBox.max.y ||
                localBox.min.z > localBox.max.z)
            {
                continue;
            }

            const AABB b = TransformAabb(localBox, nodeRt.gpuData.worldMatrix);
            if (!hasBounds)
            {
                aggregate = b;
                hasBounds = true;
            }
            else
            {
                aggregate.min = min(aggregate.min, b.min);
                aggregate.max = max(aggregate.max, b.max);
            }
        }

        nodeRt.worldAABB = hasBounds ? aggregate : SkinnedBounds::Empty();
    }

} // namespace pe
