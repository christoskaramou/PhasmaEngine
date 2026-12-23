#include "Scene/Scene.h"
#include "Scene/Material.h"
#include "Scene/ModelAsset.h"
#include "Scene/SceneRuntimeHooks.h"
#include "Render/SceneRenderTargets.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Queue.h"
#include "Camera/Camera.h"
#include "API/RHI.h"
#include "API/StagingManager.h"

namespace pe
{
    void Scene::AddComponentFlag(NodeId *node, uint32_t flag)
    {
        ValidateNodeId(node);
        auto &c = m_nodeComponentCache[node->index];
        Entity *entity = node->entity;
        if (!entity)
            return;

        if ((flag & Component_Camera) && !c.camera)
            c.camera = entity->CreateComponent<NodeCameraTag>();
        if ((flag & Component_Light) && !c.light)
            c.light = entity->CreateComponent<NodeLightTag>();
        if ((flag & Component_Physics) && !c.physics)
            c.physics = entity->CreateComponent<NodePhysicsTag>();
        if ((flag & Component_Physics2D) && !c.physics2d)
            c.physics2d = entity->CreateComponent<NodePhysics2DTag>();
        if ((flag & Component_Audio) && !c.audio)
            c.audio = entity->CreateComponent<NodeAudioTag>();
        if ((flag & Component_Skybox) && !c.skybox)
        {
            c.skybox = entity->CreateComponent<NodeSkyboxTag>();
            const auto &settings = Settings::Get<SceneSettings>();
            c.skybox->path = settings.skybox_path;
            m_skyboxNode = node;
        }
        if ((flag & Component_RuntimeUi) && !c.runtimeUi)
            c.runtimeUi = entity->CreateComponent<NodeRuntimeUiTag>();
        if ((flag & Component_Prefab) && !c.prefab)
            c.prefab = entity->CreateComponent<NodePrefabComponent>();
        if ((flag & Component_Sprite) && !c.sprite)
            c.sprite = entity->CreateComponent<NodeSpriteComponent>();
        if ((flag & Component_SceneSettings) && !c.sceneSettings)
        {
            c.sceneSettings = entity->CreateComponent<NodeSceneSettingsTag>();
            m_sceneSettingsNode = node;
        }
        if ((flag & Component_TriggerZone) && !c.triggerZone)
            c.triggerZone = entity->CreateComponent<NodeTriggerZoneTag>();
        if ((flag & Component_VoxelWorld) && !c.voxelWorld)
        {
            c.voxelWorld = entity->CreateComponent<NodeVoxelWorldTag>();
            m_voxelWorldNode = node;
        }
        if ((flag & Component_Terrain) && !c.terrain)
        {
            c.terrain = entity->CreateComponent<NodeTerrainTag>();
            m_terrainNode = node;
        }
    }

    void Scene::RemoveComponentFlag(NodeId *node, uint32_t flag)
    {
        ValidateNodeId(node);
        auto &c = m_nodeComponentCache[node->index];
        Entity *entity = node->entity;
        if (!entity)
            return;

        if ((flag & Component_Camera) && c.camera)
        {
            entity->RemoveComponent<NodeCameraTag>();
            c.camera = nullptr;
        }
        if ((flag & Component_Light) && c.light)
        {
            entity->RemoveComponent<NodeLightTag>();
            c.light = nullptr;
        }
        if ((flag & Component_Physics) && c.physics)
        {
            entity->RemoveComponent<NodePhysicsTag>();
            c.physics = nullptr;
        }
        if ((flag & Component_Physics2D) && c.physics2d)
        {
            entity->RemoveComponent<NodePhysics2DTag>();
            c.physics2d = nullptr;
        }
        if ((flag & Component_Audio) && c.audio)
        {
            entity->RemoveComponent<NodeAudioTag>();
            c.audio = nullptr;
        }
        if ((flag & Component_Skybox) && c.skybox)
        {
            entity->RemoveComponent<NodeSkyboxTag>();
            c.skybox = nullptr;
            ApplySkyboxSettingsFromNode();
        }
        if ((flag & Component_RuntimeUi) && c.runtimeUi)
        {
            entity->RemoveComponent<NodeRuntimeUiTag>();
            c.runtimeUi = nullptr;
        }
        if ((flag & Component_Prefab) && c.prefab)
        {
            entity->RemoveComponent<NodePrefabComponent>();
            c.prefab = nullptr;
        }
        if ((flag & Component_Sprite) && c.sprite)
        {
            entity->RemoveComponent<NodeSpriteComponent>();
            c.sprite = nullptr;
        }
        if ((flag & Component_SceneSettings) && c.sceneSettings)
        {
            entity->RemoveComponent<NodeSceneSettingsTag>();
            c.sceneSettings = nullptr;
        }
        if ((flag & Component_TriggerZone) && c.triggerZone)
        {
            entity->RemoveComponent<NodeTriggerZoneTag>();
            c.triggerZone = nullptr;
        }
        if ((flag & Component_VoxelWorld) && c.voxelWorld)
        {
            entity->RemoveComponent<NodeVoxelWorldTag>();
            c.voxelWorld = nullptr;
        }
        if ((flag & Component_Terrain) && c.terrain)
        {
            entity->RemoveComponent<NodeTerrainTag>();
            c.terrain = nullptr;
        }
        ForgetSingletonNode(node, flag);
    }

    void Scene::ForgetSingletonNode(const NodeId *node, uint32_t flags)
    {
        // Rare path (the singleton itself loses its tag or dies): rescan once so a duplicate tag,
        // if any, takes over — the per-frame getters stay O(1).
        auto rescan = [this, node, flags](NodeId *&slot, auto member, uint32_t componentFlag)
        {
            if (!(flags & componentFlag) || slot != node)
                return;
            slot = nullptr;
            for (uint32_t i = 0; i < static_cast<uint32_t>(m_nodeIds.size()); ++i)
            {
                if (m_nodeIds[i] != node && m_nodeComponentCache[i].*member)
                {
                    slot = m_nodeIds[i];
                    break;
                }
            }
        };
        rescan(m_skyboxNode, &NodeComponentCache::skybox, Component_Skybox);
        rescan(m_sceneSettingsNode, &NodeComponentCache::sceneSettings, Component_SceneSettings);
        rescan(m_voxelWorldNode, &NodeComponentCache::voxelWorld, Component_VoxelWorld);
        rescan(m_terrainNode, &NodeComponentCache::terrain, Component_Terrain);
    }

    NodeId *Scene::CreateNode(const std::string &name, NodeId *parent)
    {
        // Reuse a recycled NodeId or allocate a new one
        NodeId *id;
        if (!m_freeNodeIds.empty())
        {
            id = m_freeNodeIds.back();
            m_freeNodeIds.pop_back();
        }
        else
        {
            id = new NodeId();
        }

        const uint32_t index = static_cast<uint32_t>(m_nodeIds.size());
        id->index = index;
        id->revision++;

        m_nodeIds.push_back(id);

        NodeRuntime runtime{};
        runtime.dirty = true;
        m_nodeRuntime.push_back(std::move(runtime));

        Entity *entity = Context::Get()->CreateEntity();
        id->entity = entity;

        auto *nameComp = entity->CreateComponent<NodeNameComponent>();
        nameComp->name = name;

        auto *hierarchyComp = entity->CreateComponent<NodeHierarchyComponent>();
        hierarchyComp->parent = parent;
        if (parent)
        {
            m_nodeComponentCache[parent->index].hierarchy->children.push_back(id);
        }

        auto *transformComp = entity->CreateComponent<NodeTransformComponent>();
        auto *meshRefsComp = entity->CreateComponent<NodeMeshRefsComponent>();
        auto *scriptComp = entity->CreateComponent<NodeScriptComponent>();

        m_nodeComponentCache.push_back({nameComp, hierarchyComp, transformComp, meshRefsComp, scriptComp, nullptr,
                                        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr});

        m_nodesDirty = true;

        return id;
    }

    void Scene::DeleteNode(NodeId *node)
    {
        if (!node)
            return;

        // Recursively delete children first (collect to avoid modifying while iterating)
        // Use node->index live — it may change during child deletions due to swap-and-pop
        std::vector<NodeId *> childrenCopy = m_nodeComponentCache[node->index].hierarchy->children;
        for (NodeId *child : childrenCopy)
            DeleteNode(child);

        // Re-read index after child deletions (swap-and-pop may have moved this node)
        const uint32_t idx = node->index;
        const auto &cache = m_nodeComponentCache[idx];
        const bool hasMeshRefs = !cache.meshRefs->meshRefs.empty();

        // Null out material pointers on meshes so stale entries in m_meshes
        // don't dereference freed Materials after the owning model is deleted.
        // Only null if no other node still references each mesh (Mesh::refCount).
        for (int meshRef : cache.meshRefs->meshRefs)
        {
            if (meshRef < 0 || meshRef >= static_cast<int>(m_meshes.size()))
                continue;

            Mesh &mesh = m_meshes[meshRef];
            if (mesh.refCount > 0)
                mesh.refCount--;
            if (mesh.refCount == 0)
            {
                DestroyMaterialInstance(mesh);

                Material *material = mesh.material;
                const bool materialUsedElsewhere = material && std::any_of(
                                                                   m_meshes.begin(), m_meshes.end(), [&](const Mesh &candidate)
                                                                   { return &candidate != &mesh && candidate.live && candidate.material == material; });
                if (material && !materialUsedElsewhere)
                {
                    auto materialIt = std::find_if(m_ownedMaterials.begin(), m_ownedMaterials.end(),
                                                   [&](const std::unique_ptr<Material> &owned)
                                                   { return owned.get() == material; });
                    if (materialIt != m_ownedMaterials.end())
                    {
                        std::swap(*materialIt, m_ownedMaterials.back());
                        m_ownedMaterials.pop_back();
                    }
                }

                for (auto cacheIt = m_primitiveGeometryCache.begin(); cacheIt != m_primitiveGeometryCache.end();)
                {
                    if (cacheIt->second.meshIndex != meshRef)
                    {
                        ++cacheIt;
                        continue;
                    }

                    int replacement = -1;
                    for (int i = 0; i < static_cast<int>(m_meshes.size()); ++i)
                    {
                        if (i != meshRef && m_meshes[i].live &&
                            i < static_cast<int>(m_meshSourceInfos.size()) &&
                            m_meshSourceInfos[i].sourceIndex == cacheIt->second.sourceIndex)
                        {
                            replacement = i;
                            break;
                        }
                    }
                    if (replacement >= 0)
                    {
                        cacheIt->second.meshIndex = replacement;
                        ++cacheIt;
                    }
                    else
                    {
                        cacheIt = m_primitiveGeometryCache.erase(cacheIt);
                    }
                }

                m_pendingUvUploads.erase(
                    std::remove(m_pendingUvUploads.begin(), m_pendingUvUploads.end(), meshRef),
                    m_pendingUvUploads.end());
                if (meshRef < static_cast<int>(m_meshSourceInfos.size()))
                    m_meshSourceInfos[meshRef] = {};
                mesh.material = nullptr;
                mesh.live = false;
                m_meshSafeEndsDirty = true;
            }
        }

        // Remove component entries so they don't persist with dangling nodeIds
        if (cache.light)
        {
            auto [lt, lightIdx] = GetLightForNode(node);
            if (lightIdx >= 0)
            {
                switch (lt)
                {
                case LightType::Directional:
                    m_directionalLights.erase(m_directionalLights.begin() + lightIdx);
                    break;
                case LightType::Point:
                    m_pointLights.erase(m_pointLights.begin() + lightIdx);
                    break;
                case LightType::Spot:
                    m_spotLights.erase(m_spotLights.begin() + lightIdx);
                    break;
                case LightType::Area:
                    m_areaLights.erase(m_areaLights.begin() + lightIdx);
                    break;
                }
            }
        }
        if (cache.camera)
        {
            Camera *cam = cache.camera->camera;
            if (cam)
            {
                auto it = std::find(m_cameras.begin(), m_cameras.end(), cam);
                if (it != m_cameras.end())
                {
                    delete *it;
                    m_cameras.erase(it);
                }
            }
        }
        if (cache.physics)
            RemoveScenePhysicsBody(node);
#ifdef PE_PHYSICS2D
        if (cache.physics2d)
            RemoveScenePhysics2DBody(node);
#endif
        if (cache.audio)
            RemoveSceneAudioSource(node);
        if (cache.skybox)
        {
            auto &settings = Settings::Get<SceneSettings>();
            settings.skybox_path.clear();
            RefreshSceneSky();
        }
        ForgetSingletonNode(node);
        if (!cache.script->path.empty())
            ++m_scriptAttachGeneration; // ScriptSystem drops the instance on its next reconcile
        RemoveSceneAnimation(node);

        for (auto modelRootIt = m_modelRootNodes.begin(); modelRootIt != m_modelRootNodes.end();)
        {
            auto &roots = modelRootIt->second;
            roots.erase(std::remove(roots.begin(), roots.end(), node), roots.end());
            if (!roots.empty())
            {
                ++modelRootIt;
                continue;
            }

            const size_t modelId = modelRootIt->first;
            modelRootIt = m_modelRootNodes.erase(modelRootIt);
            auto modelIt = m_models.find(modelId);
            if (modelIt != m_models.end())
            {
                ModelAsset *model = *modelIt;
                m_models.erase(modelId);
                ResetSkeletonCache();
                delete model;
            }
        }

        NodeId *parent = cache.hierarchy->parent;
        if (parent)
        {
            auto &siblings = m_nodeComponentCache[parent->index].hierarchy->children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), node), siblings.end());
        }

        if (node->entity)
        {
            Context::Get()->RemoveEntity(node->entity->GetID());
            node->entity = nullptr;
        }

        m_nodesMoved.erase(std::remove(m_nodesMoved.begin(), m_nodesMoved.end(), node), m_nodesMoved.end());

        SwapAndPopNode(idx);
        node->revision++; // Invalidate all old IDs pointing to this deleted node
        node->index = UINT32_MAX;
        m_freeNodeIds.push_back(node);

        m_nodesDirty = true;
        if (hasMeshRefs)
        {
            m_instancesDirty = true;
            m_tlasDirty = true;
            ++m_transformVersion;
            ++m_shadowFullInvalidationVersion;
            m_dirtyShadowBounds.clear();
        }
        m_dirty = true;
    }

    void Scene::SwapAndPopNode(uint32_t index)
    {
        const uint32_t last = static_cast<uint32_t>(m_nodeIds.size()) - 1;

        if (index != last)
        {
            std::swap(m_nodeIds[index], m_nodeIds[last]);
            std::swap(m_nodeComponentCache[index], m_nodeComponentCache[last]);
            std::swap(m_nodeRuntime[index], m_nodeRuntime[last]);

            // The relocated node keeps its identity — only its array slot changes, so update index
            // in place and DO NOT bump revision (per the NodeId contract in SceneNode.h). Bumping it
            // here would silently orphan every cached (nodeId, revision) pair for a still-live node —
            // physics/physics2d/animation/script state and Lua handles — whenever a sibling is deleted.
            m_nodeIds[index]->index = index;
        }

        m_nodeIds.pop_back();
        m_nodeComponentCache.pop_back();
        const NodeRuntime &removed = m_nodeRuntime.back();
        if (removed.publishedCutawaySubject && removed.gpuData.renderVisible)
            --m_visibleCutawaySubjects;
        m_nodeRuntime.pop_back();
    }

    void Scene::ReparentNode(NodeId *node, NodeId *newParent)
    {
        if (!node || node == newParent)
            return;

        // Prevent reparenting to own descendant
        for (NodeId *p = newParent; p; p = m_nodeComponentCache[p->index].hierarchy->parent)
        {
            if (p == node)
                return;
        }

        const uint32_t idx = node->index;

        // Remove from old parent's children
        NodeId *oldParent = m_nodeComponentCache[idx].hierarchy->parent;
        if (oldParent)
        {
            auto &siblings = m_nodeComponentCache[oldParent->index].hierarchy->children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), node), siblings.end());
        }

        // Set new parent
        m_nodeComponentCache[idx].hierarchy->parent = newParent;

        // Add to new parent's children
        if (newParent)
            m_nodeComponentCache[newParent->index].hierarchy->children.push_back(node);

        MarkNodeDirty(node);
    }

    void Scene::SetLocalMatrix(NodeId *node, const mat4 &m, bool markDirty)
    {
        mat4 &localMatrix = m_nodeComponentCache[node->index].transform->localMatrix;
        // Transform early-out: a redundant write (same matrix) must not re-dirty the node or
        // recurse the subtree. set_position/set_rotation/set_scale all round-trip through here,
        // so per-frame drivers that re-assert an unchanged transform (pooled props, HUD nodes,
        // idle units) cost nothing. Material edits dirty via their own MarkNodeDirty path, so
        // skipping here only elides redundant transform work.
        if (localMatrix == m)
            return;

        localMatrix = m;
        if (markDirty)
            MarkNodeDirty(node);
    }

    void Scene::SetNodeEnabled(NodeId *node, bool enabled)
    {
        if (!IsNodeAlive(node))
            return;

        NodeHierarchyComponent *hierarchy = m_nodeComponentCache[node->index].hierarchy;
        if (!hierarchy || hierarchy->enabled == enabled)
            return;

        hierarchy->enabled = enabled;
        // Only a node whose subtree contains renderable geometry changes the raster instance set
        // or the RT TLAS. Toggling a geometry-less node (UI widget, empty group, light/camera) must
        // not force UpdateRasterInstances + RebuildTLASOnly every flip — those gathers are mesh-only
        // (SceneBuffers.cpp), and lights re-gather per frame, so m_dirty alone covers them. This is
        // the cheap-visibility guard for frequent enable/disable; mesh-bearing pools still rebuild
        // (see the per-instance render-active path TODO).
        if (SubtreeHasMeshRefs(node))
        {
            m_instancesDirty = true;
            m_tlasDirty = true;
            ++m_transformVersion;
            ++m_shadowFullInvalidationVersion;
            m_dirtyShadowBounds.clear();
        }
        m_dirty = true;
        if (GetSkyboxNode())
            ApplySkyboxSettingsFromNode();
    }

    bool Scene::SubtreeHasMeshRefs(const NodeId *node) const
    {
        if (!node || node->index == UINT32_MAX)
            return false;

        const uint32_t idx = node->index;
        if (const NodeMeshRefsComponent *refs = m_nodeComponentCache[idx].meshRefs;
            refs && !refs->meshRefs.empty())
            return true;

        for (const NodeId *child : m_nodeComponentCache[idx].hierarchy->children)
            if (SubtreeHasMeshRefs(child))
                return true;

        return false;
    }

    void Scene::SetNodeRenderVisible(NodeId *node, bool visible)
    {
        if (!IsNodeAlive(node))
            return;

        NodeRuntime &rt = m_nodeRuntime[node->index];
        if (rt.hidden == !visible)
            return;

        // Flip the per-instance cull flag and re-upload this node's NodeGpuData through the
        // existing per-frame dirtyUniforms path. CullingCS skips the draw when 0 — no
        // RebuildRasterInstances and no TLAS rebuild, unlike SetNodeEnabled.
        rt.hidden = !visible;
        UpdateRenderVisible(rt);
    }

    void Scene::UpdateRenderVisible(NodeRuntime &rt)
    {
        const uint32_t nextVisible = !rt.hidden && !rt.viewCulled ? 1u : 0u;
        if (rt.gpuData.renderVisible != nextVisible)
        {
            ++m_transformVersion;
            RecordDirtyShadowBounds(rt.worldAABB);
            if (rt.publishedCutawaySubject)
            {
                if (nextVisible)
                    ++m_visibleCutawaySubjects;
                else
                    --m_visibleCutawaySubjects;
            }

            const bool hidMesh = !nextVisible && rt.hasUniformData && rt.worldMatrixInitialized;
            if (hidMesh && HasArenaVoxels())
                m_pendingVoxelDamage.Add(rt.worldAABB);

            if (NodeOwnsArenaSlots(rt.dataOffset))
            {
                m_pendingVoxelDamage.full |= !nextVisible;
                ++m_shadowFullInvalidationVersion;
                m_dirtyShadowBounds.clear();
            }
        }

        rt.gpuData.renderVisible = nextVisible;
        rt.dirtyUniforms = 0xFF;

        // Rays still reach the node's TLAS instances: WriteRTInstances masks hidden ones out on the next refit.
        const bool ownsRtInstances = std::any_of(rt.rtInstanceIndices.begin(),
                                                 rt.rtInstanceIndices.end(),
                                                 [](int index)
                                                 { return index >= 0; });
        if (ownsRtInstances)
            m_tlasMasksDirty = true;
    }

    bool Scene::IsNodeRenderVisible(const NodeId *node) const
    {
        if (!IsNodeAlive(node))
            return false;
        return !m_nodeRuntime[node->index].hidden;
    }

    void Scene::SetNodeViewCulled(NodeId *node, bool culled)
    {
        if (!IsNodeAlive(node))
            return;
        NodeRuntime &rt = m_nodeRuntime[node->index];
        if (rt.viewCulled == culled)
            return;
        // CullingCS and ShadowCullCS both skip a node whose renderVisible is 0.
        rt.viewCulled = culled;
        UpdateRenderVisible(rt);
    }

    bool Scene::IsNodeViewCulled(const NodeId *node) const
    {
        return IsNodeAlive(node) && m_nodeRuntime[node->index].viewCulled;
    }

    bool Scene::IsNodeEnabled(const NodeId *node) const
    {
        if (!IsNodeAlive(node))
            return false;

        const NodeHierarchyComponent *hierarchy = m_nodeComponentCache[node->index].hierarchy;
        return !hierarchy || hierarchy->enabled;
    }

    bool Scene::IsNodeHierarchyEnabled(const NodeId *node) const
    {
        for (const NodeId *current = node; current;)
        {
            if (!IsNodeAlive(current))
                return false;

            const NodeHierarchyComponent *hierarchy = m_nodeComponentCache[current->index].hierarchy;
            if (hierarchy && !hierarchy->enabled)
                return false;
            current = hierarchy ? hierarchy->parent : nullptr;
        }
        return true;
    }

    bool Scene::IsValidMeshIndex(int meshIndex) const
    {
        return meshIndex >= 0 && meshIndex < static_cast<int>(m_meshes.size()) && m_meshes[meshIndex].live;
    }

    NodeId *Scene::CreateSkyboxNode(NodeId *parent, bool markDirty)
    {
        if (NodeId *existing = GetSkyboxNode())
            return existing;

        NodeId *node = CreateNode("Skybox", parent);
        AddComponentFlag(node, Component_Skybox);

        const auto &settings = Settings::Get<SceneSettings>();
        SetSkyboxPath(node, settings.skybox_path, markDirty);
        return node;
    }

    NodeId *Scene::GetSkyboxNode() const
    {
        return m_skyboxNode;
    }

    NodeSkyboxTag *Scene::GetSkyboxForNode(const NodeId *node) const
    {
        if (!IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].skybox;
    }

    void Scene::SetSkyboxPath(NodeId *node, std::string path, bool markDirty)
    {
        if (!IsNodeAlive(node))
            return;

        if (!m_nodeComponentCache[node->index].skybox)
            AddComponentFlag(node, Component_Skybox);

        NodeSkyboxTag *skybox = m_nodeComponentCache[node->index].skybox;
        if (!skybox)
            return;

        const bool changed = skybox->path != path;
        skybox->path = std::move(path);
        ApplySkyboxSettingsFromNode(node);

        if (changed && markDirty)
            MarkDirty();
    }

    void Scene::ApplySkyboxSettingsFromNode(NodeId *node)
    {
        NodeId *skyboxNode = node ? node : GetSkyboxNode();
        std::string path;

        if (skyboxNode && IsNodeAlive(skyboxNode) && IsNodeHierarchyEnabled(skyboxNode))
        {
            if (NodeSkyboxTag *skybox = m_nodeComponentCache[skyboxNode->index].skybox)
                path = skybox->path;
        }

        auto &settings = Settings::Get<SceneSettings>();
        if (settings.skybox_path == path)
            return;

        settings.skybox_path = std::move(path);
        RefreshSceneSky();
    }

    void Scene::EnsureSkyboxNodeFromSettings(bool markDirty)
    {
        if (GetSkyboxNode())
            return;

        const auto &settings = Settings::Get<SceneSettings>();
        if (settings.skybox_path.empty())
            return;

        CreateSkyboxNode(nullptr, markDirty);
    }

    float Scene::VolumeDistanceOutside(const NodeId *node, const vec3 &p, bool global) const
    {
        if (global)
            return 0.0f; // unbounded -> always inside
        // AABB from world translation +/- (world basis length * 0.5).
        // ponytail: ignores rotation; upgrade to OBB (inverse-world transform) if rotated volumes are needed.
        const mat4 &w = GetWorldMatrix(node);
        const vec3 center(w[3].x, w[3].y, w[3].z);
        const vec3 he(length(vec3(w[0].x, w[0].y, w[0].z)) * 0.5f,
                      length(vec3(w[1].x, w[1].y, w[1].z)) * 0.5f,
                      length(vec3(w[2].x, w[2].y, w[2].z)) * 0.5f);
        const NodeTriggerZoneTag *z = GetTriggerZoneForNode(node);
        if (z && z->shape == ZoneShape::Sphere)
        {
            // Sphere radius = largest half-extent so it encloses the same scale (matches the physics
            // sphere, whose radius = 0.5 local * max world scale).
            const float radius = std::max({he.x, he.y, he.z});
            return std::max(0.0f, length(p - center) - radius);
        }
        const vec3 q = abs(p - center) - he;
        return length(glm::max(q, vec3(0.0f))); // 0 inside, world-unit distance to surface outside
    }

    NodeId *Scene::CreateTriggerZoneNode(NodeId *parent, bool markDirty)
    {
        NodeId *node = CreateNode("Trigger Zone", parent);
        AddComponentFlag(node, Component_TriggerZone);
        if (markDirty)
            MarkDirty();
        return node;
    }

    NodeTriggerZoneTag *Scene::GetTriggerZoneForNode(const NodeId *node) const
    {
        if (!IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].triggerZone;
    }

    NodeId *Scene::CreateVoxelWorldNode(NodeId *parent, bool markDirty)
    {
        if (NodeId *existing = GetVoxelWorldNode())
            return existing; // one voxel world per scene (VoxelSystem holds a single world)
        NodeId *node = CreateNode("Voxel World", parent);
        AddComponentFlag(node, Component_VoxelWorld);
        if (markDirty)
            MarkDirty();
        return node;
    }

    NodeId *Scene::GetVoxelWorldNode() const
    {
        return m_voxelWorldNode;
    }

    NodeVoxelWorldTag *Scene::GetVoxelWorldForNode(const NodeId *node) const
    {
        if (!IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].voxelWorld;
    }

    NodeId *Scene::CreateTerrainNode(NodeId *parent, bool markDirty)
    {
        if (NodeId *existing = GetTerrainNode())
            return existing; // one terrain per scene (TerrainSystem holds a single world)
        NodeId *node = CreateNode("Terrain", parent);
        AddComponentFlag(node, Component_Terrain);
        if (markDirty)
            MarkDirty();
        return node;
    }

    NodeId *Scene::GetTerrainNode() const
    {
        return m_terrainNode;
    }

    NodeTerrainTag *Scene::GetTerrainForNode(const NodeId *node) const
    {
        if (!IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].terrain;
    }

    static void BlendAutoExposure(PostProcessProfile &dst, const PostProcessProfile &src, float t)
    {
        if (!src.auto_exposure)
            return;

        if (!dst.auto_exposure)
        {
            dst.auto_exposure_quality = src.auto_exposure_quality;
            dst.auto_exposure_stride = src.auto_exposure_stride;
            dst.auto_exposure_low_percent = src.auto_exposure_low_percent;
            dst.auto_exposure_high_percent = src.auto_exposure_high_percent;
            dst.auto_exposure_min_ev = src.auto_exposure_min_ev;
            dst.auto_exposure_max_ev = src.auto_exposure_max_ev;
            dst.auto_exposure_brighten = src.auto_exposure_brighten;
            dst.auto_exposure_darken = src.auto_exposure_darken;
            return;
        }

        const auto a = EffectiveAutoExposure(dst);
        const auto b = EffectiveAutoExposure(src);
        const int custom = static_cast<int>(QualityTier::Custom);
        if (dst.auto_exposure_quality == custom && src.auto_exposure_quality == custom)
        {
            const float stride = std::lerp(float(a.stride), float(b.stride), t);
            dst.auto_exposure_stride = static_cast<int>(std::lround(stride));
        }
        else if (t >= 0.5f)
        {
            dst.auto_exposure_quality = src.auto_exposure_quality;
            dst.auto_exposure_stride = src.auto_exposure_stride;
        }

        dst.auto_exposure_low_percent = std::lerp(a.lowPercent, b.lowPercent, t);
        dst.auto_exposure_high_percent = std::lerp(a.highPercent, b.highPercent, t);
        dst.auto_exposure_min_ev = std::lerp(a.minEV, b.minEV, t);
        dst.auto_exposure_max_ev = std::lerp(a.maxEV, b.maxEV, t);
        dst.auto_exposure_brighten = std::lerp(a.brighten, b.brighten, t);
        dst.auto_exposure_darken = std::lerp(a.darken, b.darken, t);
    }

    static bool UseVolumeOptions(bool from, bool to, float t)
    {
        return from == to ? t >= 0.5f : to;
    }

    // Follow the enabled side through a fade. Never interpolate a tier or mix in a preset's hidden Custom values.
    static void BlendPostProcessQuality(PostProcessProfile &dst, const PostProcessProfile &src, float t)
    {
        const auto quality = [t](bool from, bool to, int &tier, int targetTier)
        {
            if (from && to && tier == targetTier && tier == static_cast<int>(QualityTier::Custom))
                return t;
            if (!UseVolumeOptions(from, to, t))
                return 0.f;

            tier = targetTier;
            return 1.f;
        };
        const auto count = [](int from, int to, float weight)
        {
            return static_cast<int>(std::lround(std::lerp(double(from), double(to), double(weight))));
        };

        const float ssao = quality(dst.ssao, src.ssao, dst.ssao_quality, src.ssao_quality);
        const float gtao = quality(dst.gtao, src.gtao, dst.gtao_quality, src.gtao_quality);
        const float dof = quality(dst.dof, src.dof, dst.dof_quality, src.dof_quality);
        const float bloom = quality(dst.bloom, src.bloom, dst.bloom_quality, src.bloom_quality);
        const float blur = quality(dst.motion_blur, src.motion_blur, dst.motion_blur_quality, src.motion_blur_quality);
        const float fxaa = quality(dst.fxaa, src.fxaa, dst.fxaa_quality, src.fxaa_quality);

        dst.ssao_samples = count(dst.ssao_samples, src.ssao_samples, ssao);
        dst.gtao_slices = count(dst.gtao_slices, src.gtao_slices, gtao);
        dst.gtao_steps = count(dst.gtao_steps, src.gtao_steps, gtao);
        dst.dof_samples = count(dst.dof_samples, src.dof_samples, dof);
        dst.bloom_levels = count(dst.bloom_levels, src.bloom_levels, bloom);
        dst.motion_blur_samples = count(dst.motion_blur_samples, src.motion_blur_samples, blur);
        dst.fxaa_search_steps = count(dst.fxaa_search_steps, src.fxaa_search_steps, fxaa);
        dst.fxaa_subpixel = std::lerp(dst.fxaa_subpixel, src.fxaa_subpixel, fxaa);

        const float ssr = quality(dst.ssr, src.ssr, dst.ssr_quality, src.ssr_quality);
        dst.ssr_max_steps = count(dst.ssr_max_steps, src.ssr_max_steps, ssr);
        const float thicknessWeight = dst.ssr && src.ssr ? t : ssr;
        dst.ssr_thickness = std::lerp(EffectiveSSRThickness(dst), EffectiveSSRThickness(src), thicknessWeight);

        if (UseVolumeOptions(dst.taa, src.taa, t))
        {
            dst.taa_quality = src.taa_quality;
            dst.taa_full_neighborhood = src.taa_full_neighborhood;
            dst.taa_bicubic_history = src.taa_bicubic_history;
            dst.taa_variance_clip = src.taa_variance_clip;
            dst.taa_filtered_current = src.taa_filtered_current;
        }

        if (UseVolumeOptions(!dst.taa, !src.taa, t))
        {
            dst.upsample_quality = src.upsample_quality;
            dst.upsample_filter = src.upsample_filter;
        }
    }

    // Blend src into dst by weight t (0..1). Keep field lists in sync with PostProcessProfile.
    static void BlendPostProcessInto(PostProcessProfile &dst, const PostProcessProfile &src, float t)
    {
        if (t <= 0.0f)
            return;
        if (t >= 1.0f)
        {
            dst = src;
            return;
        }
        static constexpr float PostProcessProfile::*kF[] = {
            &PostProcessProfile::ssao_radius, &PostProcessProfile::ssao_bias,
            &PostProcessProfile::ssao_intensity, &PostProcessProfile::ssao_power,
            &PostProcessProfile::gtao_radius, &PostProcessProfile::gtao_falloff,
            &PostProcessProfile::gtao_intensity, &PostProcessProfile::gtao_power,
            &PostProcessProfile::cas_sharpness, &PostProcessProfile::exposure_ev, &PostProcessProfile::color_grading_lift_r,
            &PostProcessProfile::color_grading_lift_g, &PostProcessProfile::color_grading_lift_b,
            &PostProcessProfile::color_grading_gamma_r, &PostProcessProfile::color_grading_gamma_g,
            &PostProcessProfile::color_grading_gamma_b, &PostProcessProfile::color_grading_gain_r,
            &PostProcessProfile::color_grading_gain_g, &PostProcessProfile::color_grading_gain_b,
            &PostProcessProfile::color_grading_saturation, &PostProcessProfile::color_grading_contrast,
            &PostProcessProfile::color_grading_intensity,
            &PostProcessProfile::dof_blur_range,
            &PostProcessProfile::bloom_strength,
            &PostProcessProfile::bloom_range, &PostProcessProfile::motion_blur_strength,
            &PostProcessProfile::IBL_intensity};
        for (auto m : kF)
            dst.*m = dst.*m + (src.*m - dst.*m) * t;

        BlendPostProcessQuality(dst, src, t);
        BlendAutoExposure(dst, src, t);

        // Bools mid-blend: ON if EITHER side wants it (the t>=1 early-return already snapped to the
        // target). So an effect off->on turns on at the START of the blend (and its params ramp in),
        // while on->off stays on through the blend and only cuts off once fully blended (at the end).
        // Exception: when both profiles have AO enabled (SSAO <-> GTAO handoff), switch algorithm at
        // the midpoint (t >= 0.5) so contact shading stays continuous instead of dropping out.
        const bool dstHadGtao = dst.gtao;
        const bool srcHasGtao = src.gtao;
        const bool dstAO = dst.ssao || dstHadGtao;
        const bool srcAO = src.ssao || srcHasGtao;
        if (dstAO && srcAO)
        {
            if (t >= 0.5f)
            {
                dst.ssao = src.ssao;
                dst.gtao = srcHasGtao;
            }
        }
        else
        {
            dst.ssao = dst.ssao || src.ssao;
            dst.gtao = dstHadGtao || srcHasGtao;
        }

        if (UseVolumeOptions(dstHadGtao, srcHasGtao, t))
        {
            dst.gtao_multi_bounce = src.gtao_multi_bounce;
            dst.gtao_bent_normals = src.gtao_bent_normals;
        }

        static constexpr bool PostProcessProfile::*kB[] = {
            &PostProcessProfile::fxaa,
            &PostProcessProfile::taa, &PostProcessProfile::cas_sharpening,
            &PostProcessProfile::ssr, &PostProcessProfile::tonemapping,
            &PostProcessProfile::auto_exposure,
            &PostProcessProfile::color_grading, &PostProcessProfile::dof,
            &PostProcessProfile::bloom, &PostProcessProfile::motion_blur,
            &PostProcessProfile::IBL};
        for (auto m : kB)
            dst.*m = dst.*m || src.*m;
        // Paths can't lerp: a volume with a mask overrides the base for the whole blend (mirrors
        // the bool either-side-wants-it rule above).
        if (!src.color_grading_mask.empty())
            dst.color_grading_mask = src.color_grading_mask;
    }

    static void BlendGradingLuts(PostProcessProfile &dst, PostProcessBlend &blend,
                                 const PostProcessProfile &src, float t)
    {
        // Condition on grading being visible: the shader applies the whole-effect fade once.
        const float previous = blend.color_grading * (1.0f - t);
        const float incoming = src.color_grading ? t : 0.0f;
        if (previous == 0.0f)
        {
            dst.color_grading_lut.clear();
            blend.secondaryLut.clear();
            blend.secondaryLutBlend = 0.0f;
        }

        if (incoming == 0.0f)
            return;

        const float total = previous + incoming;
        auto &path = dst.color_grading_lut;
        auto &weight = dst.color_grading_lut_blend;
        weight = path.empty() ? 0.0f : std::clamp(weight, 0.0f, 1.0f) * previous / total;
        blend.secondaryLutBlend *= previous / total;

        if (src.color_grading_lut.empty())
            return;

        const float add = std::clamp(src.color_grading_lut_blend, 0.0f, 1.0f) * incoming / total;
        if (src.color_grading_lut == path)
            weight += add;
        else if (src.color_grading_lut == blend.secondaryLut)
            blend.secondaryLutBlend += add;
        else if (add > std::min(weight, blend.secondaryLutBlend))
        {
            // Keep the two strongest contributions; omitted weight stays identity.
            if (weight <= blend.secondaryLutBlend)
            {
                path = src.color_grading_lut;
                weight = add;
            }
            else
            {
                blend.secondaryLut = src.color_grading_lut;
                blend.secondaryLutBlend = add;
            }
        }
    }

    // Per-effect blend factor (0..1): how visible each effect is this frame. Seeded from the base
    // profile's on/off, then lerped toward each volume's on/off by its weight — so off->on fades in
    // from 0 and on->off fades out to 0 (passes pass this to their shaders to avoid the on/off snap).
    static void SeedBlendFactors(PostProcessBlend &b, const PostProcessProfile &p)
    {
        const float ao = (p.ssao || p.gtao) ? 1.0f : 0.0f;
        b.ssao = ao;
        b.gtao = ao;
        b.fxaa = p.fxaa ? 1.0f : 0.0f;
        b.taa = p.taa ? 1.0f : 0.0f;
        b.cas_sharpening = p.cas_sharpening ? 1.0f : 0.0f;
        b.ssr = p.ssr ? 1.0f : 0.0f;
        b.tonemapping = p.tonemapping ? 1.0f : 0.0f;
        b.color_grading = p.color_grading ? 1.0f : 0.0f;
        b.dof = p.dof ? 1.0f : 0.0f;
        b.bloom = p.bloom ? 1.0f : 0.0f;
        b.motion_blur = p.motion_blur ? 1.0f : 0.0f;
        b.IBL = p.IBL ? 1.0f : 0.0f;
    }

    static void BlendFactorsToward(PostProcessBlend &b, const PostProcessProfile &target, float t)
    {
        auto L = [t](float &f, bool on)
        { f += ((on ? 1.0f : 0.0f) - f) * t; };
        const bool aoTarget = target.ssao || target.gtao;
        L(b.ssao, aoTarget);
        L(b.gtao, aoTarget);
        L(b.fxaa, target.fxaa);
        L(b.taa, target.taa);
        L(b.cas_sharpening, target.cas_sharpening);
        L(b.ssr, target.ssr);
        L(b.tonemapping, target.tonemapping);
        L(b.color_grading, target.color_grading);
        L(b.dof, target.dof);
        L(b.bloom, target.bloom);
        L(b.motion_blur, target.motion_blur);
        L(b.IBL, target.IBL);
    }

    PostProcessProfile *Scene::ResolvePostProcessProfile(const vec3 &cameraPos)
    {
        // Gather applicable volumes with a blend weight, then composite low->high priority over the
        // scene default. Returns null when nothing applies (caller falls back to the scene default).
        struct Layer
        {
            float priority;
            float weight;
            const PostProcessProfile *profile;
        };
        std::vector<Layer> layers; // ponytail: a handful of zones per scene; plain vector is fine
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_nodeIds.size()); ++i)
        {
            NodeTriggerZoneTag *z = m_nodeComponentCache[i].triggerZone;
            if (!z || !z->postProcessEnabled)
                continue;
            NodeId *node = m_nodeIds[i];
            if (!IsNodeAlive(node) || !IsNodeHierarchyEnabled(node))
                continue;
            float weight = std::clamp(z->blend, 0.0f, 1.0f);
            // Real world-unit distance from the camera to the box surface: 0 inside, >0 outside.
            const float distOutside = VolumeDistanceOutside(node, cameraPos, false);
            if (z->blend_distance > 0.0f)
            {
                // Full effect everywhere inside the box; fade to 0 over blend_distance WORLD UNITS
                // outside the surface — so blend_distance is a real metres-from-the-zone distance
                // and the effect reaches full exactly at the box wall.
                if (distOutside >= z->blend_distance)
                    continue; // beyond the fade band
                weight *= 1.0f - distOutside / z->blend_distance;
            }
            else if (distOutside > 0.0f)
            {
                continue; // hard edge: only inside the box
            }
            if (weight <= 0.0f)
                continue;
            layers.push_back({z->priority, weight, &z->postProcess});
        }
        if (layers.empty())
        {
            // No volume in effect: passes run per their own bools and show full strength.
            SetActivePostProcessBlend(PostProcessBlend{});
            return nullptr;
        }

        std::stable_sort(layers.begin(), layers.end(),
                         [](const Layer &a, const Layer &b)
                         { return a.priority < b.priority; });
        // Base to blend over: the scene default when the Scene Settings node is active, otherwise the
        // all-off profile — so a volume turns its own effects ON even with no/disabled Scene Settings.
        m_resolvedPostProcessProfile = SceneSettingsActive()
                                           ? static_cast<const PostProcessProfile &>(Settings::Get<SceneSettings>())
                                           : DisabledPostProcessProfile();
        PostProcessBlend blend;
        SeedBlendFactors(blend, m_resolvedPostProcessProfile);
        for (const Layer &l : layers)
        {
            BlendGradingLuts(m_resolvedPostProcessProfile, blend, *l.profile, l.weight);
            BlendFactorsToward(blend, *l.profile, l.weight);
            BlendPostProcessInto(m_resolvedPostProcessProfile, *l.profile, l.weight);
        }
        SetActivePostProcessBlend(blend);
        return &m_resolvedPostProcessProfile;
    }

    NodeId *Scene::GetSceneSettingsNode() const
    {
        return m_sceneSettingsNode;
    }

    void Scene::EnsureSceneSettingsNodeFromSettings(bool markDirty)
    {
        if (GetSceneSettingsNode())
            return;

        NodeId *node = CreateNode("Scene Settings");
        AddComponentFlag(node, Component_SceneSettings);
        if (markDirty)
            MarkDirty();
    }

    void Scene::SetMeshRef(NodeId *node, int meshIndex)
    {
        auto &refs = m_nodeComponentCache[node->index].meshRefs->meshRefs;
        bool changed = !refs.empty() || meshIndex >= 0;
        for (int mr : refs)
            if (mr >= 0 && mr < static_cast<int>(m_meshes.size()) && m_meshes[mr].refCount > 0)
                m_meshes[mr].refCount--;
        refs.clear();
        if (IsValidMeshIndex(meshIndex))
        {
            refs.push_back(meshIndex);
            m_meshes[meshIndex].refCount++;
        }
        m_nodeRuntime[node->index].hasUniformData =
            IsValidMeshIndex(meshIndex) && m_meshes[meshIndex].indexCount > 0;
        if (changed)
        {
            m_instancesDirty = true;
            m_tlasDirty = true;
            MarkNodeDirty(node);
        }
    }

    void Scene::AddMeshRef(NodeId *node, int meshIndex)
    {
        if (!IsValidMeshIndex(meshIndex))
            return;
        m_nodeComponentCache[node->index].meshRefs->meshRefs.push_back(meshIndex);
        m_meshes[meshIndex].refCount++;
        if (m_meshes[meshIndex].indexCount > 0)
            m_nodeRuntime[node->index].hasUniformData = true;
        m_instancesDirty = true;
        m_tlasDirty = true;
        MarkNodeDirty(node);
    }

    void Scene::RemoveMeshRef(NodeId *node, int meshIndex)
    {
        auto &refs = m_nodeComponentCache[node->index].meshRefs->meshRefs;
        auto it = std::remove(refs.begin(), refs.end(), meshIndex);
        if (it != refs.end())
        {
            const uint32_t removed = static_cast<uint32_t>(refs.end() - it);
            refs.erase(it, refs.end());
            if (meshIndex >= 0 && meshIndex < static_cast<int>(m_meshes.size()))
            {
                Mesh &mesh = m_meshes[meshIndex];
                mesh.refCount = mesh.refCount > removed ? mesh.refCount - removed : 0;
            }
            // Recompute drawable flag after removal
            bool hasDrawable = false;
            for (int mr : refs)
                if (mr >= 0 && m_meshes[mr].indexCount > 0)
                {
                    hasDrawable = true;
                    break;
                }
            m_nodeRuntime[node->index].hasUniformData = hasDrawable;
            m_instancesDirty = true;
            m_tlasDirty = true;
            MarkNodeDirty(node);
        }
    }

    static std::string NormalizeNodeScriptPath(const std::string &path)
    {
        if (path.empty())
            return path;

        std::filesystem::path p(path);
        if (p.is_relative())
            return p.generic_string(); // already relative; just normalize separators

        std::filesystem::path projectRoot(Path::Root);
        if (!Path::Assets.empty())
        {
            std::filesystem::path assets = std::filesystem::path(Path::Assets).lexically_normal();
            if (assets.filename().empty()) // trailing slash leaves an empty leaf component
                assets = assets.parent_path();
            if (assets.has_parent_path())
                projectRoot = assets.parent_path();
        }

        const std::string rel =
            p.lexically_normal().lexically_relative(projectRoot.lexically_normal()).generic_string();
        if (rel.empty() || rel.compare(0, 2, "..") == 0)
            return p.lexically_normal().generic_string(); // outside the project: keep absolute
        return rel;
    }

    void Scene::SetNodeScript(NodeId *node, const std::string &path)
    {
        if (!node || node->index >= (int)m_nodeComponentCache.size())
        {
            PE_WARN("[Scene] SetNodeScript: invalid node index %d", node ? node->index : -1);
            return;
        }
        auto &cache = m_nodeComponentCache[node->index];
        if (!cache.script)
        {
            PE_WARN("[Scene] SetNodeScript: node %d has no script component", node->index);
            return;
        }
        const std::string normalized = NormalizeNodeScriptPath(path);
        if (cache.script->path == normalized)
            return;
        cache.script->path = normalized;
        ++m_scriptAttachGeneration;
    }

    void Scene::SetNodePrefabPath(NodeId *node, const std::string &path, bool markDirty)
    {
        if (!IsNodeAlive(node))
            return;

        if (path.empty())
        {
            ClearNodePrefab(node);
            return;
        }

        const std::string normalizedPath = std::filesystem::path(path).generic_string();
        AddComponentFlag(node, Component_Prefab);
        if (NodePrefabComponent *prefab = m_nodeComponentCache[node->index].prefab)
        {
            if (prefab->path == normalizedPath)
                return;

            prefab->path = normalizedPath;
            if (markDirty)
                m_dirty = true;
        }
    }

    void Scene::ClearNodePrefab(NodeId *node)
    {
        if (!IsNodeAlive(node))
            return;

        if (m_nodeComponentCache[node->index].prefab)
        {
            RemoveComponentFlag(node, Component_Prefab);
            m_dirty = true;
        }
    }

    const std::string &Scene::GetNodePrefabPath(const NodeId *node) const
    {
        static const std::string empty;
        if (!IsNodeAlive(node))
            return empty;

        const NodePrefabComponent *prefab = m_nodeComponentCache[node->index].prefab;
        return prefab ? prefab->path : empty;
    }

    NodeRuntimeUiTag *Scene::GetRuntimeUiComponent(NodeId *node)
    {
        if (!node || !IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].runtimeUi;
    }

    const NodeRuntimeUiTag *Scene::GetRuntimeUiComponent(const NodeId *node) const
    {
        if (!node || !IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].runtimeUi;
    }

    NodeRuntimeUiTag &Scene::GetOrCreateRuntimeUiComponent(NodeId *node)
    {
        ValidateNodeId(node);
        PE_ERROR_IF(!node->entity, "Scene::GetOrCreateRuntimeUiComponent requires a node entity");
        NodeRuntimeUiTag *&runtimeUi = m_nodeComponentCache[node->index].runtimeUi;
        if (!runtimeUi)
        {
            AddComponentFlag(node, Component_RuntimeUi);
            runtimeUi = m_nodeComponentCache[node->index].runtimeUi;
        }
        return *runtimeUi;
    }

    void Scene::ClearRuntimeUiComponent(NodeId *node)
    {
        if (!node || !IsNodeAlive(node))
            return;
        RemoveComponentFlag(node, Component_RuntimeUi);
        m_dirty = true;
    }

    NodeSpriteComponent *Scene::GetSpriteComponent(NodeId *node)
    {
        if (!node || !IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].sprite;
    }

    const NodeSpriteComponent *Scene::GetSpriteComponent(const NodeId *node) const
    {
        if (!node || !IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].sprite;
    }

    NodeSpriteComponent &Scene::GetOrCreateSpriteComponent(NodeId *node)
    {
        ValidateNodeId(node);
        PE_ERROR_IF(!node->entity, "Scene::GetOrCreateSpriteComponent requires a node entity");
        NodeSpriteComponent *&sprite = m_nodeComponentCache[node->index].sprite;
        if (!sprite)
        {
            AddComponentFlag(node, Component_Sprite);
            sprite = m_nodeComponentCache[node->index].sprite;
        }
        return *sprite;
    }

    void Scene::ClearSpriteComponent(NodeId *node)
    {
        if (!node || !IsNodeAlive(node))
            return;
        RemoveComponentFlag(node, Component_Sprite);
        m_dirty = true;
    }

    NodeSkinnedStrip2DComponent *Scene::GetSkinnedStrip2DState(NodeId *node)
    {
        if (!node || !IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].skinnedStrip2D;
    }

    const NodeSkinnedStrip2DComponent *Scene::GetSkinnedStrip2DState(const NodeId *node) const
    {
        if (!node || !IsNodeAlive(node))
            return nullptr;
        return m_nodeComponentCache[node->index].skinnedStrip2D;
    }

    NodeSkinnedStrip2DComponent &Scene::GetOrCreateSkinnedStrip2DState(NodeId *node)
    {
        ValidateNodeId(node);
        PE_ERROR_IF(!node->entity, "Scene::GetOrCreateSkinnedStrip2DState requires a node entity");
        NodeSkinnedStrip2DComponent *&state = m_nodeComponentCache[node->index].skinnedStrip2D;
        if (!state)
            state = node->entity->CreateComponent<NodeSkinnedStrip2DComponent>();
        return *state;
    }

    void Scene::ClearSkinnedStrip2DState(NodeId *node)
    {
        if (!node || !IsNodeAlive(node))
            return;

        NodeSkinnedStrip2DComponent *&state = m_nodeComponentCache[node->index].skinnedStrip2D;
        if (!state || !node->entity)
            return;

        node->entity->RemoveComponent<NodeSkinnedStrip2DComponent>();
        state = nullptr;
        m_dirty = true;
    }

    void Scene::AttachPrimitiveToNode(NodeId *node, ModelAsset *primitiveModel, bool shareGeometry)
    {
        const bool keepModel = primitiveModel->HasSkeleton() || primitiveModel->HasAnimations();

        // Plain primitives share one copy of their geometry across every node attaching the same
        // shape+params (same cache AddPrimitiveDeferred uses): a new Mesh entry with its own material
        // over the cached vertex/index ranges, so a spawn dirties the raster instances only. Anything
        // that appends real geometry owns the geometry-dirty flag here, not in the callers.
        int meshIndex = -1;
        const std::string cacheKey =
            shareGeometry && CanSharePrimitiveGeometry(primitiveModel) ? PrimitiveGeometryKey(*primitiveModel) : std::string();
        auto cacheIt = cacheKey.empty() ? m_primitiveGeometryCache.end() : m_primitiveGeometryCache.find(cacheKey);
        if (cacheIt != m_primitiveGeometryCache.end() && IsValidMeshIndex(cacheIt->second.meshIndex) &&
            cacheIt->second.sourceIndex >= 0 && cacheIt->second.sourceIndex < static_cast<int>(m_sources.size()))
        {
            const MeshInfo *sourceMesh = primitiveModel->GetMeshInfo(0);
            const int sourceMeshIndex = cacheIt->second.meshIndex;
            Mesh mesh = m_meshes[sourceMeshIndex];
            mesh.renderType = sourceMesh->renderType;
            mesh.material = sourceMesh->material;
            mesh.materialInstance = nullptr;
            mesh.skinned = false;
            mesh.boundingBox = sourceMesh->boundingBox;
            mesh.aabbColor = sourceMesh->aabbColor;
            mesh.refCount = 0;
            meshIndex = AddMesh(std::move(mesh));
            if (static_cast<int>(m_meshSourceInfos.size()) <= meshIndex)
                m_meshSourceInfos.resize(meshIndex + 1);
            m_meshSourceInfos[meshIndex] = {cacheIt->second.sourceIndex, 0};
            AliasOrDirtyBlas(meshIndex, sourceMeshIndex);
        }
        else
        {
            int sourceIndex = static_cast<int>(m_sources.size());
            SceneSource source;
            source.filePath = primitiveModel->GetFilePath();
            source.primitiveType = primitiveModel->GetPrimitiveType();
            source.primitiveParams = primitiveModel->GetPrimitiveParams();
            source.primitiveParamCount = primitiveModel->GetPrimitiveParamCount();
            if (keepModel)
                source.modelId = primitiveModel->GetId();
            m_sources.push_back(std::move(source));

            std::vector<int> meshMap = AddModelGeometry(primitiveModel, sourceIndex);
            if (!meshMap.empty())
                meshIndex = meshMap[0];
            if (!cacheKey.empty() && meshIndex >= 0)
                m_primitiveGeometryCache[cacheKey] = {meshIndex, sourceIndex};
            m_geometryDirty = true;
        }
        if (meshIndex >= 0)
            AddMeshRef(node, meshIndex);

        if (keepModel)
        {
            m_models.insert(primitiveModel->GetId(), primitiveModel);
            m_modelRootNodes[primitiveModel->GetId()].push_back(node);
            ResetSkeletonCache();
        }
        else
        {
            // Transfer material ownership from the temporary ModelAsset to the scene
            // before deleting it — mesh.material holds a raw pointer into these.
            for (auto &mat : primitiveModel->GetOwnedMaterials())
                m_ownedMaterials.push_back(std::move(mat));
            delete primitiveModel;
        }

        MarkNodeDirty(node);
    }

    bool Scene::ApplyMeshUvRect(int meshIndex, const vec4 &uvRect, bool markGeometryDirty, bool uploadGpu)
    {
        if (!IsValidMeshIndex(meshIndex))
            return false;

        Mesh &mesh = m_meshes[meshIndex];
        if (mesh.vertexCount == 0)
            return false;

        if (mesh.vertexOffset + mesh.vertexCount > m_vertexStore.size() ||
            mesh.positionsOffset + mesh.vertexCount > m_positionUvStore.size())
            return false;

        if (mesh.vertexCount != 4)
            return false;

        const vec2 uvs[4] = {
            vec2(uvRect.x, uvRect.y),
            vec2(uvRect.x, uvRect.w),
            vec2(uvRect.z, uvRect.w),
            vec2(uvRect.z, uvRect.y),
        };

        for (uint32_t i = 0; i < 4; i++)
        {
            Vertex &vertex = m_vertexStore[mesh.vertexOffset + i];
            PositionUvVertex &positionUv = m_positionUvStore[mesh.positionsOffset + i];
            FillVertexUV(vertex, uvs[i].x, uvs[i].y);
            FillVertexUV(positionUv, uvs[i].x, uvs[i].y);
        }

        if (uploadGpu && m_buffer && !m_geometryDirty)
        {
            // Defer to one batched upload in FlushPendingGpuWork — a Submit+Wait here
            // is a full GPU sync per animated sprite frame-advance.
            m_pendingUvUploads.push_back(meshIndex);
            return true;
        }

        if (markGeometryDirty || uploadGpu)
            m_geometryDirty = true;
        return true;
    }

    void Scene::RecordPendingUvUploads(CommandBuffer *cmd)
    {
        if (!cmd || m_pendingUvUploads.empty())
            return;

        // A pending full geometry upload re-writes every vertex from the CPU stores anyway.
        if (m_geometryDirty || !m_buffer)
        {
            m_pendingUvUploads.clear();
            return;
        }

        std::sort(m_pendingUvUploads.begin(), m_pendingUvUploads.end());
        m_pendingUvUploads.erase(std::unique(m_pendingUvUploads.begin(), m_pendingUvUploads.end()),
                                 m_pendingUvUploads.end());

        struct PendingCopy
        {
            Buffer *dstBuffer;
            const void *data;
            size_t size;
            size_t dstOffset;
        };
        std::vector<PendingCopy> copies;
        copies.reserve(m_pendingUvUploads.size() * 4);
        size_t stagingBytes = 0;
        bool wroteMainBuffer = false;
        bool wroteClusterPosBuffer = false;
        bool wroteClusterAttrBuffer = false;
        std::vector<ClusterPositionGPU> packedPositions;
        std::vector<ClusterAttributeGPU> packedAttributes;

        std::vector<std::pair<uint64_t, uint64_t>> editedVertexRanges;
        if (!m_clusterPositionStore.empty() && m_clusterPositionBuffer && m_clusterAttributeBuffer)
            editedVertexRanges.reserve(m_pendingUvUploads.size());

        for (int meshIndex : m_pendingUvUploads)
        {
            if (!IsValidMeshIndex(meshIndex))
                continue;

            const Mesh &mesh = m_meshes[meshIndex];
            if (mesh.vertexCount == 0 || mesh.vertexOffset + mesh.vertexCount > m_vertexStore.size() ||
                mesh.positionsOffset + mesh.vertexCount > m_positionUvStore.size())
                continue;

            const size_t vertexBytes = mesh.vertexCount * sizeof(Vertex);
            const size_t positionUvBytes = mesh.vertexCount * sizeof(PositionUvVertex);
            const size_t vertexDstOffset = m_verticesOffset + mesh.vertexOffset * sizeof(Vertex);
            const size_t positionUvDstOffset = m_positionsOffset + mesh.positionsOffset * sizeof(PositionUvVertex);
            if (vertexDstOffset + vertexBytes > m_buffer->Size() ||
                positionUvDstOffset + positionUvBytes > m_buffer->Size())
                continue;

            copies.push_back({m_buffer, &m_vertexStore[mesh.vertexOffset], vertexBytes, vertexDstOffset});
            copies.push_back({m_buffer, &m_positionUvStore[mesh.positionsOffset], positionUvBytes, positionUvDstOffset});
            stagingBytes += vertexBytes + positionUvBytes;
            wroteMainBuffer = true;

            if (!m_clusterPositionStore.empty() && m_clusterPositionBuffer && m_clusterAttributeBuffer)
                editedVertexRanges.push_back({mesh.vertexOffset, static_cast<uint64_t>(mesh.vertexOffset) + mesh.vertexCount});
        }

        // Refresh every distinct packed cluster stream whose source vertex range overlaps any edited
        // mesh (covers both the edited mesh and sibling meshes sharing source vertices with distinct
        // index slices / packed cluster streams).
        if (!editedVertexRanges.empty())
        {
            std::unordered_set<uint32_t> refreshedClusterStreams;
            for (const Mesh &other : m_meshes)
            {
                if (!other.live || other.clusterVertexOffset == 0xFFFFFFFFu || other.vertexCount == 0u)
                    continue;
                if (other.vertexOffset + other.vertexCount > m_vertexStore.size() ||
                    static_cast<size_t>(other.clusterVertexOffset) + other.vertexCount > m_clusterPositionStore.size() ||
                    static_cast<size_t>(other.clusterVertexOffset) + other.vertexCount > m_clusterAttributeStore.size())
                {
                    continue;
                }

                const uint64_t otherBegin = other.vertexOffset;
                const uint64_t otherEnd = otherBegin + other.vertexCount;
                bool overlapsEdit = false;
                for (const auto &[editBegin, editEnd] : editedVertexRanges)
                {
                    if (otherBegin < editEnd && editBegin < otherEnd)
                    {
                        overlapsEdit = true;
                        break;
                    }
                }
                if (!overlapsEdit || !refreshedClusterStreams.insert(other.clusterVertexOffset).second)
                    continue;

                const float aabbMin[3] = {other.boundingBox.min.x, other.boundingBox.min.y, other.boundingBox.min.z};
                const float aabbMax[3] = {other.boundingBox.max.x, other.boundingBox.max.y, other.boundingBox.max.z};
                PackClusterVertices({&m_vertexStore[other.vertexOffset], other.vertexCount},
                                    aabbMin,
                                    aabbMax,
                                    packedPositions,
                                    packedAttributes);

                std::copy(packedPositions.begin(),
                          packedPositions.end(),
                          m_clusterPositionStore.begin() + other.clusterVertexOffset);
                std::copy(packedAttributes.begin(),
                          packedAttributes.end(),
                          m_clusterAttributeStore.begin() + other.clusterVertexOffset);

                const size_t clusterPosBytes = other.vertexCount * sizeof(ClusterPositionGPU);
                const size_t clusterAttrBytes = other.vertexCount * sizeof(ClusterAttributeGPU);
                const size_t clusterPosOff = static_cast<size_t>(other.clusterVertexOffset) * sizeof(ClusterPositionGPU);
                const size_t clusterAttrOff = static_cast<size_t>(other.clusterVertexOffset) * sizeof(ClusterAttributeGPU);

                if (clusterPosOff + clusterPosBytes <= m_clusterPositionBuffer->Size())
                {
                    copies.push_back({m_clusterPositionBuffer,
                                      &m_clusterPositionStore[other.clusterVertexOffset],
                                      clusterPosBytes,
                                      clusterPosOff});
                    stagingBytes += clusterPosBytes;
                    wroteClusterPosBuffer = true;
                }
                if (clusterAttrOff + clusterAttrBytes <= m_clusterAttributeBuffer->Size())
                {
                    copies.push_back({m_clusterAttributeBuffer,
                                      &m_clusterAttributeStore[other.clusterVertexOffset],
                                      clusterAttrBytes,
                                      clusterAttrOff});
                    stagingBytes += clusterAttrBytes;
                    wroteClusterAttrBuffer = true;
                }
            }
        }

        if (!copies.empty())
        {
            PE_PROFILE_SCOPE("UV Mesh Uploads");
            PE_PROFILE_COUNTER("UV Mesh Upload Count", m_pendingUvUploads.size());

            auto preCopyBarrier = [&](Buffer *buf, PeBarrierSync defaultStages, PeAccessFlags defaultAccess)
            {
                BufferTrackInfo &track = buf->GetTrackInfo();
                if (track.stageMask == PE_STAGE_NONE)
                {
                    track.stageMask = defaultStages;
                    track.accessMask = defaultAccess;
                }
                BufferBarrierInfo pre{};
                pre.buffer = buf;
                pre.stageMask = PE_STAGE_TRANSFER;
                pre.accessMask = PE_ACCESS_TRANSFER_WRITE;
                pre.offset = 0;
                pre.size = buf->Size();
                cmd->BufferBarrier(pre);
            };

            PeBarrierSync mainReadStages = PE_STAGE_VERTEX_INPUT;
            PeAccessFlags mainReadAccess = PE_ACCESS_VERTEX_ATTRIBUTE_READ;
            if (SceneUsesVisibilityBuffer())
            {
                mainReadStages |= PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER;
                mainReadAccess |= PE_ACCESS_SHADER_READ;
            }

            if (wroteMainBuffer)
                preCopyBarrier(m_buffer, mainReadStages, mainReadAccess);
            if (wroteClusterPosBuffer)
                preCopyBarrier(m_clusterPositionBuffer,
                               PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER,
                               PE_ACCESS_SHADER_READ);
            if (wroteClusterAttrBuffer)
                preCopyBarrier(m_clusterAttributeBuffer,
                               PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER,
                               PE_ACCESS_SHADER_READ);

            StagingAllocation staging = RHII.GetStagingManager()->Allocate(stagingBytes);
            size_t srcOffset = 0;
            for (const PendingCopy &copy : copies)
            {
                std::memcpy(static_cast<uint8_t *>(staging.data) + srcOffset, copy.data, copy.size);
                cmd->CopyBuffer(staging.buffer, copy.dstBuffer, copy.size, srcOffset, copy.dstOffset);
                srcOffset += copy.size;
            }
            staging.buffer->Flush(stagingBytes, 0);
            cmd->AddAfterWaitCallback([staging = std::move(staging)]()
                                      { RHII.GetStagingManager()->SetUnused(staging); });

            auto postCopyBarrier = [&](Buffer *buf, PeBarrierSync readStages, PeAccessFlags readAccess)
            {
                BufferBarrierInfo barrier{};
                barrier.buffer = buf;
                barrier.stageMask = readStages;
                barrier.accessMask = readAccess;
                barrier.offset = 0;
                barrier.size = buf->Size();
                cmd->BufferBarrier(barrier);
            };

            if (wroteMainBuffer)
                postCopyBarrier(m_buffer, mainReadStages, mainReadAccess);
            if (wroteClusterPosBuffer)
                postCopyBarrier(m_clusterPositionBuffer,
                                PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER,
                                PE_ACCESS_SHADER_READ);
            if (wroteClusterAttrBuffer)
                postCopyBarrier(m_clusterAttributeBuffer,
                                PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER,
                                PE_ACCESS_SHADER_READ);
        }
        m_pendingUvUploads.clear();
    }

    bool Scene::SetMeshUvRect(int meshIndex, const vec4 &uvRect)
    {
        return ApplyMeshUvRect(meshIndex, uvRect, true, false);
    }

    bool Scene::SetMeshUvRectTransient(int meshIndex, const vec4 &uvRect)
    {
        return ApplyMeshUvRect(meshIndex, uvRect, false, true);
    }

    bool Scene::SetMeshSpriteFrameBlendTransient(int meshIndex, const vec4 &nextUvRect, float blend)
    {
        if (!IsValidMeshIndex(meshIndex))
            return false;

        const Mesh &mesh = m_meshes[meshIndex];
        if (mesh.vertexCount != 4 ||
            mesh.vertexOffset + mesh.vertexCount > m_vertexStore.size() ||
            mesh.positionsOffset + mesh.vertexCount > m_positionUvStore.size())
            return false;

        constexpr uint32_t kSpriteFrameBlendMarker = 0x53505254u; // "SPRT"
        const float safeBlend = std::isfinite(blend) ? std::clamp(blend, 0.0f, 1.0f) : 0.0f;
        const vec2 nextUvs[4] = {
            vec2(nextUvRect.x, nextUvRect.y),
            vec2(nextUvRect.x, nextUvRect.w),
            vec2(nextUvRect.z, nextUvRect.w),
            vec2(nextUvRect.z, nextUvRect.y),
        };

        bool changed = false;
        const uint32_t blendBits = std::bit_cast<uint32_t>(safeBlend);
        for (uint32_t i = 0; i < 4; ++i)
        {
            const uint32_t uBits = std::bit_cast<uint32_t>(nextUvs[i].x);
            const uint32_t vBits = std::bit_cast<uint32_t>(nextUvs[i].y);
            Vertex &vertex = m_vertexStore[mesh.vertexOffset + i];
            PositionUvVertex &positionUv = m_positionUvStore[mesh.positionsOffset + i];

            changed |= vertex.joints[0] != uBits || vertex.joints[1] != vBits ||
                       vertex.joints[2] != blendBits || vertex.joints[3] != kSpriteFrameBlendMarker;
            vertex.joints[0] = positionUv.joints[0] = uBits;
            vertex.joints[1] = positionUv.joints[1] = vBits;
            vertex.joints[2] = positionUv.joints[2] = blendBits;
            vertex.joints[3] = positionUv.joints[3] = kSpriteFrameBlendMarker;
        }

        if (changed)
            m_pendingUvUploads.push_back(meshIndex);
        return true;
    }

    int Scene::AddMesh(Mesh &&mesh)
    {
        m_meshSafeEndsDirty = true;
        for (int index = 0; index < static_cast<int>(m_meshes.size()); ++index)
        {
            if (m_meshes[index].live)
                continue;

            m_meshes[index] = std::move(mesh);
            m_meshRuntimes[index] = {};
            if (index < static_cast<int>(m_meshSourceInfos.size()))
                m_meshSourceInfos[index] = {};
            return index;
        }

        const int index = static_cast<int>(m_meshes.size());
        m_meshes.push_back(std::move(mesh));
        m_meshRuntimes.emplace_back();
        return index;
    }

    void Scene::MarkNodeDirty(NodeId *node)
    {
        if (!node)
            return;

        const uint32_t idx = node->index;
        NodeRuntime &rt = m_nodeRuntime[idx];

        // Always mark uniforms dirty so material changes are caught even
        // if the node was already dirty (e.g., material edit on a moved node).
        rt.dirtyUniforms = 0xFF;

        if (rt.dirty)
            return;

        rt.dirty = true;
        m_nodesDirty = true;

        // Mark all children dirty recursively
        for (NodeId *child : m_nodeComponentCache[idx].hierarchy->children)
            MarkNodeDirty(child);
    }

    namespace
    {
        // A skinned mesh's world bounds, deferred from UpdateNodeMatrix to UpdateNodeMatrices.
        struct SkinPose
        {
            uint32_t node;
            int mesh;
            mat4 basis;
        };
        thread_local std::vector<SkinPose> s_skinPoses;
    } // namespace

    void Scene::UpdateNodeMatrix(NodeId *node)
    {
        const uint32_t idx = node->index;
        NodeRuntime &rt = m_nodeRuntime[idx];

        if (!rt.dirty)
            return;

        NodeId *parent = m_nodeComponentCache[idx].hierarchy->parent;
        const mat4 &localMatrix = m_nodeComponentCache[idx].transform->localMatrix;
        const bool wasWorldInitialized = rt.worldMatrixInitialized;
        if (parent)
            rt.gpuData.worldMatrix = m_nodeRuntime[parent->index].gpuData.worldMatrix * localMatrix;
        else
            rt.gpuData.worldMatrix = localMatrix;
        rt.worldMatrixInitialized = true;

        // On first compute, seed previousWorldMatrix so shaders see zero motion on spawn
        if (!wasWorldInitialized && rt.gpuData.previousWorldMatrix == mat4(1.f))
            rt.gpuData.previousWorldMatrix = rt.gpuData.worldMatrix;

        // Update world AABB from the same root-corrected joint matrices uploaded to the vertex shaders.
        const AABB prevAabb = rt.worldAABB;
        const bool hadPrevAabb = wasWorldInitialized &&
                                 prevAabb.min.x <= prevAabb.max.x &&
                                 prevAabb.min.y <= prevAabb.max.y &&
                                 prevAabb.min.z <= prevAabb.max.z;
        const auto &refs = m_nodeComponentCache[idx].meshRefs->meshRefs;
        // With a BVH, accumulate the radius during the post-pose refit instead.
        const bool computePad = m_clustersEnabled && m_instanceBvh.IsEmpty();
        rt.gpuData.clusterDisplacementPad = 0.f;
        const Skeleton *skeleton = rt.jointMatrices.empty() ? nullptr : &GetSkeletonForNode(node);
        const bool posed = skeleton && skeleton->bones.size() == rt.jointMatrices.size();
        const mat4 skinBasis = posed ? rt.gpuData.worldMatrix * skeleton->InverseRootTransform() : rt.gpuData.worldMatrix;
        bool aabbInit = false;
        for (int meshIdx : refs)
        {
            if (meshIdx < 0)
                continue;

            if (computePad && m_meshes[meshIdx].clusterBvhRootCount != 0u)
            {
                const float pad = ClusterDisplacementPad(m_meshes[meshIdx], rt.gpuData);
                rt.gpuData.clusterDisplacementPad = std::max(rt.gpuData.clusterDisplacementPad, pad);
            }

            if (posed && m_meshes[meshIdx].skinned)
            {
                const Mesh &mesh = m_meshes[meshIdx];
                SkinnedBounds &bounds = m_meshRuntimes[meshIdx].skinBounds;
                if (bounds.joints.size() != rt.jointMatrices.size())
                    bounds.Build(std::span<const Vertex>(m_vertexStore).subspan(mesh.vertexOffset, mesh.vertexCount), rt.jointMatrices.size());
                // Posed after the walk, in parallel (UpdateNodeMatrices); the empty box keeps the union exact.
                s_skinPoses.push_back({idx, meshIdx, skinBasis});
                if (!aabbInit)
                {
                    rt.worldAABB = SkinnedBounds::Empty();
                    aabbInit = true;
                }
                continue;
            }
            const AABB meshAABB = TransformAabb(m_meshes[meshIdx].boundingBox, rt.gpuData.worldMatrix);
            if (!aabbInit)
            {
                rt.worldAABB = meshAABB;
                aabbInit = true;
            }
            else
            {
                rt.worldAABB.min = min(rt.worldAABB.min, meshAABB.min);
                rt.worldAABB.max = max(rt.worldAABB.max, meshAABB.max);
            }
        }

        const bool wasDrawable = hadPrevAabb && rt.hasUniformData && rt.gpuData.renderVisible;
        if (wasDrawable && HasArenaVoxels())
        {
            if (posed || rt.gpuData.previousWorldMatrix != rt.gpuData.worldMatrix)
                m_pendingVoxelDamage.Add(prevAabb);
        }

        if (aabbInit)
        {
            rt.skinBoundsGpu[0] = vec4(rt.worldAABB.min, 0.f);
            rt.skinBoundsGpu[1] = vec4(rt.worldAABB.max, 0.f);
            ++m_transformVersion;
            if (hadPrevAabb)
                RecordDirtyShadowBounds(prevAabb);

            // Queued poses still grow this box; UpdateNodeMatrices records it once it is whole.
            const bool posesQueued = !s_skinPoses.empty() && s_skinPoses.back().node == idx;
            if (!posesQueued)
                RecordDirtyShadowBounds(rt.worldAABB);
        }
        else if (hadPrevAabb)
        {
            rt.worldAABB = SkinnedBounds::Empty();
            ++m_transformVersion;
            RecordDirtyShadowBounds(prevAabb);
        }

        if (NodeOwnsArenaSlots(rt.dataOffset))
        {
            ++m_shadowFullInvalidationVersion;
            m_dirtyShadowBounds.clear();

            // Arena sections are not in the host mesh AABB.
            if (wasWorldInitialized && rt.gpuData.previousWorldMatrix != rt.gpuData.worldMatrix)
                m_pendingVoxelDamage.full = true;
        }

        rt.dirty = false;

        // Mark uniforms dirty for all frames
        rt.dirtyUniforms = 0xFF;

        m_nodesMoved.push_back(node);

        // Recurse into children
        for (NodeId *child : m_nodeComponentCache[idx].hierarchy->children)
            UpdateNodeMatrix(child);
    }

    void Scene::UpdateNodeMatrices()
    {
        if (!m_nodesDirty)
            return;
        s_skinPoses.clear(); // a walk that threw last time must not leave its queue behind
        const size_t movedBegin = m_nodesMoved.size();

        // Update from the shallowest dirty ancestor in each dirty subtree.
        // A node is an entry point if it is dirty and its parent is either absent (root)
        // or clean (parent world matrix is already current).
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_nodeIds.size()); i++)
        {
            if (!m_nodeRuntime[i].dirty)
                continue;
            NodeId *parent = m_nodeComponentCache[i].hierarchy->parent;
            if (parent && m_nodeRuntime[parent->index].dirty)
                continue; // parent will recurse here
            UpdateNodeMatrix(m_nodeIds[i]);
        }

        if (!s_skinPoses.empty())
        {
            // Pose only reads the joint matrices and the per-mesh joint boxes (built during the walk above).
            static thread_local std::vector<AABB> posed;
            posed.resize(s_skinPoses.size());
            // Spans, not the thread_locals: a worker naming them would see its own empty copies.
            auto pose = [this, jobs = std::span<const SkinPose>(s_skinPoses), out = std::span<AABB>(posed)](size_t begin, size_t end)
            {
                for (size_t i = begin; i < end; ++i)
                {
                    const NodeRuntime &rt = m_nodeRuntime[jobs[i].node];
                    out[i] = m_meshRuntimes[jobs[i].mesh].skinBounds.Pose(rt.jointMatrices, jobs[i].basis, rt.gpuData.worldMatrix);
                }
            };
            ThreadPool::Update.ParallelFor(s_skinPoses.size(), 64, 8, pose);
            for (size_t i = 0; i < s_skinPoses.size(); ++i)
            {
                NodeRuntime &rt = m_nodeRuntime[s_skinPoses[i].node];
                rt.worldAABB.min = min(rt.worldAABB.min, posed[i].min);
                rt.worldAABB.max = max(rt.worldAABB.max, posed[i].max);
                rt.skinBoundsGpu[0] = vec4(rt.worldAABB.min, 0.f);
                rt.skinBoundsGpu[1] = vec4(rt.worldAABB.max, 0.f);

                // A node's poses are consecutive. A partial box would match no caster and redraw static shadow pages.
                const bool lastPose = i + 1 == s_skinPoses.size() || s_skinPoses[i + 1].node != s_skinPoses[i].node;
                if (lastPose)
                    RecordDirtyShadowBounds(rt.worldAABB);
            }
            s_skinPoses.clear();
        }

        if (!m_instanceBvh.IsEmpty() && m_nodesMoved.size() > movedBegin)
        {
            for (size_t mi = movedBegin; mi < m_nodesMoved.size(); ++mi)
            {
                NodeId *node = m_nodesMoved[mi];
                if (!IsNodeAlive(node))
                    continue;

                const uint32_t nodeIdx = node->index;
                NodeRuntime &rt = m_nodeRuntime[nodeIdx];
                const auto &refs = m_nodeComponentCache[nodeIdx].meshRefs->meshRefs;
                for (size_t refSlot = 0; refSlot < refs.size() && refSlot < rt.meshRefIndirect.size(); ++refSlot)
                {
                    const uint32_t indirectSlot = rt.meshRefIndirect[refSlot];
                    if (indirectSlot == UINT32_MAX)
                        continue;

                    const int meshIdx = refs[refSlot];
                    if (!IsValidMeshIndex(meshIdx))
                        continue;

                    const Mesh &mesh = m_meshes[meshIdx];
                    const bool useSkinBounds = mesh.skinned &&
                                               rt.gpuData.skinBoundsOffset != 0u &&
                                               rt.worldAABB.min.x <= rt.worldAABB.max.x;
                    AABB worldAabb{};
                    if (useSkinBounds)
                    {
                        worldAabb = rt.worldAABB;
                    }
                    else
                    {
                        const vec3 &bMin = mesh.boundingBox.min;
                        const vec3 &bMax = mesh.boundingBox.max;
                        worldAabb = {vec3(FLT_MAX), vec3(-FLT_MAX)};
                        for (int corner = 0; corner < 8; ++corner)
                        {
                            const vec3 p(
                                (corner & 1) ? bMax.x : bMin.x,
                                (corner & 2) ? bMax.y : bMin.y,
                                (corner & 4) ? bMax.z : bMin.z);
                            const vec3 wp = vec3(rt.gpuData.worldMatrix * vec4(p, 1.0f));
                            worldAabb.min = min(worldAabb.min, wp);
                            worldAabb.max = max(worldAabb.max, wp);
                        }
                    }

                    if (m_clustersEnabled && mesh.clusterBvhRootCount != 0u)
                    {
                        const float pad = ClusterDisplacementPad(mesh, rt.gpuData);
                        rt.gpuData.clusterDisplacementPad = std::max(rt.gpuData.clusterDisplacementPad, pad);
                        worldAabb.min -= vec3(pad);
                        worldAabb.max += vec3(pad);
                    }

                    if (m_nodeComponentCache[nodeIdx].sprite == nullptr)
                    {
                        const uint32_t wpoMode = mesh.materialInstance
                                                     ? mesh.materialInstance->GetWpoMode()
                                                     : (mesh.material ? mesh.material->wpoMode : 0u);
                        const float wpoAmp = mesh.materialInstance
                                                 ? mesh.materialInstance->GetWpoAmplitude()
                                                 : (mesh.material ? mesh.material->wpoAmplitude : 0.0f);
                        if (wpoMode != 0u && std::abs(wpoAmp) > 1e-6f)
                        {
                            const float pad = std::abs(wpoAmp);
                            worldAabb.min -= vec3(pad);
                            worldAabb.max += vec3(pad);
                        }
                    }
                    m_instanceBvh.RefitInstance(indirectSlot, worldAabb.min, worldAabb.max);
                }
            }
        }

        m_nodesDirty = false;
    }

    void Scene::DestroyAllNodeEntities()
    {
        m_skyboxNode = m_sceneSettingsNode = m_voxelWorldNode = m_terrainNode = nullptr;
        Context *ctx = Context::Get();
        for (NodeId *id : m_nodeIds)
        {
            if (id && id->entity)
            {
                ctx->RemoveEntity(id->entity->GetID());
                id->entity = nullptr;
            }
        }
        for (NodeId *id : m_freeNodeIds)
        {
            if (id)
                id->entity = nullptr;
        }
        m_nodeComponentCache.clear();
    }

    void Scene::RetireAllNodeIds()
    {
        auto retire = [this](NodeId *id)
        {
            if (!id)
                return;
            id->entity = nullptr;
            id->index = UINT32_MAX;
            id->revision++;
            m_retiredNodeIds.push_back(id);
        };

        for (NodeId *id : m_nodeIds)
            retire(id);
        for (NodeId *id : m_freeNodeIds)
            retire(id);

        m_nodeIds.clear();
        m_freeNodeIds.clear();
    }
} // namespace pe
