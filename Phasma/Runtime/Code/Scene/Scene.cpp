#include "Scene/Scene.h"
#include <meshoptimizer.h> // meshopt_simplify for mesh LOD generation
#include "Scene/HingeField.h"
#include "Scene/Material.h"
#include "Scene/ModelAsset.h"
#include "Scene/MeshLod.h"
#include "Scene/OpenPBRMaterial.h"
#include "Scene/SceneRuntimeHooks.h"
#include "Render/SceneRenderTargets.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneSky.h"
#include "Script/ScriptRuntimeHooks.h"
#include "Camera/Camera.h"
#include "API/AccelerationStructure.h"
#include "API/Buffer.h"
#include "API/Pipeline.h"
#include "API/Descriptor.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "Camera/Camera.h"
#include "Particles/ParticleManager.h"
#ifdef PE_PHYSICS2D
#include "Systems/Physics2DSystem.h" // Physics2DBodyDesc/enums for the zone 2D physics path
#endif

namespace pe
{
    bool Scene::CanSharePrimitiveGeometry(const ModelAsset *model)
    {
        if (!model || !model->IsPrimitive())
            return false;

        // The geometry key omits point coordinates and the ribbon normal.
        const auto &type = model->GetPrimitiveType();
        if (type == "polyline" || type == "polyline_ribbon")
            return false;

        const bool singleMesh = model->GetNodeCount() == 1 && model->GetMeshInfoCount() == 1 && model->GetNodeMesh(0) == 0;
        return singleMesh && !model->HasSkeleton() && !model->HasAnimations();
    }

    std::string Scene::PrimitiveGeometryKey(const ModelAsset &model)
    {
        std::ostringstream key;
        key << model.GetPrimitiveType() << ':' << model.GetPrimitiveParamCount();
        const vec4 &p = model.GetPrimitiveParams();
        key << std::setprecision(9) << ':' << p.x << ':' << p.y << ':' << p.z << ':' << p.w;
        return key.str();
    }

    std::vector<uint32_t> Scene::s_aabbIndices = {
        0, 1, 1, 2, 2, 3, 3, 0,
        4, 5, 5, 6, 6, 7, 7, 4,
        0, 4, 1, 5, 2, 6, 3, 7};

    ModelAsset *Scene::GetModelForNode(const NodeId *node) const
    {
        if (!IsNodeAlive(node))
            return nullptr;

        const auto &refs = m_nodeComponentCache[node->index].meshRefs->meshRefs;
        if (refs.empty())
            return nullptr;

        ModelAsset *firstModel = nullptr;
        for (int meshIdx : refs)
        {
            if (meshIdx < 0 || meshIdx >= (int)m_meshSourceInfos.size())
                continue;

            int srcIdx = m_meshSourceInfos[meshIdx].sourceIndex;
            if (srcIdx < 0 || srcIdx >= (int)m_sources.size())
                continue;

            auto it = m_models.find(m_sources[srcIdx].modelId);
            if (it == m_models.end())
                continue;

            ModelAsset *model = *it;
            if (!firstModel)
                firstModel = model;
            if (model && model->HasSkeleton())
                return model;
        }

        return firstModel;
    }

    ModelAsset *Scene::FindSkeletonModel() const
    {
        if (m_skeletonModel && m_skeletonModel->HasSkeleton())
            return m_skeletonModel;

        for (auto *model : m_models)
        {
            if (model->HasSkeleton())
            {
                m_skeletonModel = model;
                return model;
            }
        }
        ResetSkeletonCache();
        return nullptr;
    }

    const Skeleton &Scene::GetSkeleton() const
    {
        static const Skeleton empty;
        ModelAsset *model = FindSkeletonModel();
        if (!model)
            return empty;

        return model->GetSkeleton();
    }

    const std::vector<AnimationClip> &Scene::GetAnimationClips() const
    {
        static const std::vector<AnimationClip> empty;
        ModelAsset *model = FindSkeletonModel();
        return (model && model->HasAnimations()) ? model->GetAnimations() : empty;
    }

    void Scene::ResetSkeletonCache() const
    {
        m_skeletonModel = nullptr;
        m_maxJointCount = -1;
    }

    const Skeleton &Scene::GetSkeletonForNode(const NodeId *node) const
    {
        static const Skeleton empty;
        ModelAsset *model = GetModelForNode(node);
        return (model && model->HasSkeleton()) ? model->GetSkeleton() : empty;
    }

    const std::vector<AnimationClip> &Scene::GetAnimationClipsForNode(const NodeId *node) const
    {
        static const std::vector<AnimationClip> empty;
        ModelAsset *model = GetModelForNode(node);
        return (model && model->HasAnimations()) ? model->GetAnimations() : empty;
    }

    int Scene::GetJointCountForNode(const NodeId *node) const
    {
        return GetSkeletonForNode(node).GetBoneCount();
    }

    int Scene::GetMaxJointCount() const
    {
        if (m_maxJointCount >= 0)
            return m_maxJointCount;

        int maxJointCount = 0;
        for (auto *model : m_models)
        {
            if (model && model->HasSkeleton())
                maxJointCount = std::max(maxJointCount, model->GetSkeleton().GetBoneCount());
        }
        m_maxJointCount = maxJointCount;
        return m_maxJointCount;
    }

    bool Scene::NodeHasSkinnedMesh(const NodeId *node) const
    {
        ValidateNodeId(node);

        const auto &refs = m_nodeComponentCache[node->index].meshRefs->meshRefs;
        for (int meshRef : refs)
        {
            if (meshRef >= 0 && meshRef < static_cast<int>(m_meshes.size()) && m_meshes[meshRef].skinned)
                return true;
        }
        return false;
    }

    std::vector<int> Scene::BuildDrawIndexToNodeIndex() const
    {
        std::vector<int> result(m_meshCount, -1);
        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            const auto &drawSlots = m_nodeRuntime[i].meshRefIndirect;
            for (uint32_t slot = 0; slot < static_cast<uint32_t>(drawSlots.size()); slot++)
            {
                const uint32_t drawIndex = drawSlots[slot];
                if (drawIndex != std::numeric_limits<uint32_t>::max() && drawIndex < static_cast<uint32_t>(m_meshCount))
                    result[drawIndex] = static_cast<int>(i);
            }
        }
        return result;
    }

    bool Scene::NodeUsesSkinnedStrip2D(const NodeId *node) const
    {
        ModelAsset *model = GetModelForNode(node);
        return model && model->GetPrimitiveType() == "skinned_strip_2d";
    }

    Scene::Scene()
    {
        m_defaultSampler = Sampler::Create(Sampler::CreateInfoInit(), "defaultSampler");

        Camera *camera = new Camera();
        camera->SetName("Camera_" + std::to_string(ID::NextID()));
        NodeId *camNode = CreateNode(camera->GetName());
        AddComponentFlag(camNode, Component_Camera);
        m_nodeComponentCache[camNode->index].camera->camera = camera;
        camera->SetNodeId(camNode);
        m_cameras.push_back(camera);
        AttachDefaultCameraScript(camNode);
        EnsureSkyboxNodeFromSettings(false);

        uint32_t frameSlotCount = RHII.GetFrameSlotCount();
        m_storages.resize(frameSlotCount, nullptr);
        m_storagesDevice.resize(frameSlotCount, nullptr);

        m_particleManager = new ParticleManager();
        m_particleManager->Init(); // disable until it is done

        m_clusterStreaming = std::make_unique<ClusterStreamingManager>();

        InitLightBuffers();
    }

    Sampler *Scene::GetDefaultSampler() const
    {
        return m_defaultSampler;
    }

    Buffer *Scene::GetUniforms(uint32_t frame)
    {
        return RHII.GetApi() == PE_GRAPHICS_API_DX12 ? m_storagesDevice[frame] : m_storages[frame];
    }

    Buffer *Scene::GetMeshConstants()
    {
        // Both DX12 and Vulkan read from the GPU-only device mirror (populated via ordered staged
        // GPU copies from the CPU-side m_meshConstants shadow, eliminating CPU-map vs async GPU-copy
        // races and uncached PCIe reads). Falls back to m_meshConstants on WebGPU or before creation.
        return m_meshConstantsDevice ? m_meshConstantsDevice : m_meshConstants;
    }

    Scene::~Scene()
    {
        DestroyAllNodeEntities();
        DestroyMaterialSets();

        // Free all NodeId allocations
        for (NodeId *id : m_nodeIds)
            delete id;
        m_nodeIds.clear();
        for (NodeId *id : m_freeNodeIds)
            delete id;
        m_freeNodeIds.clear();
        for (NodeId *id : m_retiredNodeIds)
            delete id;
        m_retiredNodeIds.clear();

        for (auto *model : m_models)
            delete model;
        m_models.clear();

        for (auto *camera : m_cameras)
            delete camera;
        m_cameras.clear();

        DestroyBuffers();
        DestroyLightBuffers();

        m_clusterStreaming.reset();

        delete m_hingeField;
        m_hingeField = nullptr;

        if (m_particleManager)
        {
            delete m_particleManager;
            m_particleManager = nullptr;
        }

        if (m_defaultSampler)
        {
            RHII.AddToDeletionQueue([s = m_defaultSampler]()
                                    { Sampler* sampler = s; Sampler::Destroy(sampler); });
        }

        RetireSkinBlases();
        for (auto *blas : m_blases)
            RHII.AddToDeletionQueue([blas]()
                                    { AccelerationStructure* b = blas; AccelerationStructure::Destroy(b); });
        m_blases.clear();
        m_blasByMesh.clear();
        m_blasTransparent.clear();

        RHII.AddToDeletionQueue([t = m_tlas]()
                                { AccelerationStructure* as = t; AccelerationStructure::Destroy(as); });
        RHII.AddToDeletionQueue([b = m_instanceBuffer]()
                                { Buffer* buf = b; Buffer::Destroy(buf); });
        RetireTLASUpdateInstanceBuffers();
        RHII.AddToDeletionQueue([b = m_blasMergedBuffer]()
                                { Buffer* buf = b; Buffer::Destroy(buf); });
        RHII.AddToDeletionQueue([b = m_scratchBuffer]()
                                { Buffer* buf = b; Buffer::Destroy(buf); });
        RHII.AddToDeletionQueue([b = m_meshInfoBuffer]()
                                { Buffer* buf = b; Buffer::Destroy(buf); });
        RHII.AddToDeletionQueue([b = m_meshConstants]()
                                { Buffer* buf = b; Buffer::Destroy(buf); });
        RHII.AddToDeletionQueue([b = m_meshConstantsDevice]()
                                { Buffer *buf = b; Buffer::Destroy(buf); });
    }

    Camera *Scene::GetCameraForNode(const NodeId *node) const
    {
        if (!node || node->index >= m_nodeComponentCache.size())
            return nullptr;
        const auto *tag = m_nodeComponentCache[node->index].camera;
        return tag ? tag->camera : nullptr;
    }

    void Scene::UpdateActiveSceneSettings()
    {
        // Resolve BEFORE cameras update their projection: Camera::UpdateProjection() reads
        // ActivePostProcessProfile().taa to decide jitter. Volume containment uses the camera's
        // pre-update position; one frame of lag there is sub-pixel and invisible.
        NodeId *settingsNode = GetSceneSettingsNode();
        SetSceneSettingsActive(settingsNode && IsNodeHierarchyEnabled(settingsNode));
        Camera *cam = GetActiveCamera();
        SetActivePostProcessProfile(cam ? ResolvePostProcessProfile(cam->GetPosition()) : nullptr);

        // Mask the resolved profile, never the saved scene or volume settings.
        if (GetTLAS() && IsPathTracing(Settings::Get<SceneSettings>().render_mode) &&
            &ActivePostProcessProfile() != &DisabledPostProcessProfile())
        {
            m_resolvedPostProcessProfile = ActivePostProcessProfile();
            m_resolvedPostProcessProfile.taa = false;
            m_resolvedPostProcessProfile.motion_blur = false;
            m_resolvedPostProcessProfile.ssr = false;
            SetActivePostProcessProfile(&m_resolvedPostProcessProfile);
        }
    }

    void Scene::UpdateCameras(bool markDocumentDirty)
    {
        UpdateActiveSceneSettings();
        for (auto *camera : m_cameras)
        {
            camera->Update();

            // Sync camera transform to its scene node so gizmos and hierarchy reflect it
            NodeId *camNode = camera->GetNodeId();
            if (camNode)
            {
                const vec3 &pos = camera->GetPosition();
                const vec3 &euler = camera->GetEuler();
                mat4 localMat = glm::translate(mat4(1.f), pos) * mat4_cast(quat(euler));
                const bool transformChanged = GetLocalMatrix(camNode) != localMat;
                SetLocalMatrix(camNode, localMat, markDocumentDirty);
                if (!markDocumentDirty && transformChanged)
                    MarkNodeDirty(camNode);
            }
        }
    }

    void Scene::UpdateCameraRenderState()
    {
        {
            PE_PROFILE_SCOPE("Camera Update Late");
            UpdateCameras();
        }

        {
            PE_PROFILE_SCOPE("Update Node Matrices Late");
            UpdateNodeMatrices();
        }

        {
            PE_PROFILE_SCOPE("Update Uniforms Late");
            UpdateUniformData();
        }
    }

    void Scene::UpdateTriggerZones()
    {
        // Script section: runMode decides where On Enter/On Exit fire: Editor (while editing), Player
        // (play mode / standalone player), or Both. Node script instances exist in edit mode — the
        // chunk runs on creation, defining the functions; only init() is deferred to play. Disable a
        // zone node (uncheck it) to stop it firing.
        Camera *cam = GetActiveCamera();
        if (!cam)
            return;
        const bool playing = IsScriptPlayMode();
        const vec3 camPos = cam->GetPosition();
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_nodeIds.size()); ++i)
        {
            NodeTriggerZoneTag *z = m_nodeComponentCache[i].triggerZone;
            // Every camera-triggered section (Script / Spawn / Streaming / Camera) shares one enter/exit
            // edge; skip the zone only if none of them are on.
            if (!z || !(z->scriptEnabled || z->spawnEnabled || z->streamEnabled || z->cameraEnabled))
                continue;
            NodeId *node = m_nodeIds[i];
            const bool alive = IsNodeAlive(node);
            bool inside;
            if (!alive || !IsNodeHierarchyEnabled(node))
            {
                inside = false; // disabled/destroyed -> treat as outside so exit cleanup runs once
            }
            else
            {
                const bool runHere = z->runMode == TriggerRunMode::Both ||
                                     (z->runMode == TriggerRunMode::Player && playing) ||
                                     (z->runMode == TriggerRunMode::Editor && !playing);
                if (!runHere)
                    continue; // not the active context for this zone; leave wasInside so it re-fires on switch
                inside = z->fireForCamera && VolumeDistanceOutside(node, camPos, false) <= 0.0f;
            }
            if (inside == z->wasInside)
                continue;
            z->wasInside = inside;
            if (z->scriptEnabled && alive)
                InvokeSceneNodeScriptFunction(node, inside ? z->onEnter.c_str() : z->onExit.c_str());
            if (z->spawnEnabled)
                ApplyZoneSpawn(node, *z, inside);
            if (z->streamEnabled)
                ApplyZoneStream(*z, inside);
            if (z->cameraEnabled)
                ApplyZoneCamera(*z, inside);
        }
    }

    NodeId *Scene::FindNodeByName(const std::string &name) const
    {
        if (name.empty())
            return nullptr;
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_nodeIds.size()); ++i)
        {
            NodeId *n = m_nodeIds[i];
            if (n && IsNodeAlive(n) && GetNodeName(n) == name)
                return n;
        }
        return nullptr;
    }

    void Scene::ApplyZoneSpawn(NodeId *zoneNode, NodeTriggerZoneTag &z, bool inside)
    {
        if (inside)
        {
            if (z.spawnPrefabPath.empty() || (z.spawnedNode && IsNodeAlive(z.spawnedNode)))
                return; // nothing to spawn, or a previous instance is still live (no duplicates)
            std::filesystem::path resolved = z.spawnPrefabPath;
            if (!AssetFileExists(resolved))
                resolved = Path::ResolveAsset(z.spawnPrefabPath);
            // Spawn at the world root (not parented under the zone, whose box scale would distort it),
            // then place it at the zone's world position.
            SceneNodeHandle h = InstantiatePrefab(resolved, nullptr);
            if (h.nodeId)
            {
                const vec3 pos(GetWorldMatrix(zoneNode)[3]);
                SetLocalMatrix(h.nodeId, glm::translate(mat4(1.0f), pos));
            }
            z.spawnedNode = h.nodeId;
        }
        else
        {
            if (z.spawnDespawnOnExit && z.spawnedNode && IsNodeAlive(z.spawnedNode))
                DeleteNode(z.spawnedNode);
            z.spawnedNode = nullptr;
        }
    }

    void Scene::ApplyZoneStream(NodeTriggerZoneTag &z, bool inside)
    {
        if (NodeId *target = FindNodeByName(z.streamTargetName))
            SetNodeEnabled(target, inside);
    }

    void Scene::ApplyZoneCamera(NodeTriggerZoneTag &z, bool inside)
    {
        if (inside)
        {
            Camera *active = GetActiveCamera();
            z.cameraPrev = active;
            z.cameraPrevFovDeg = active ? glm::degrees(active->Fovx()) : 0.0f;
            if (NodeId *camNode = FindNodeByName(z.cameraTargetName))
            {
                if (Camera *target = GetCameraForNode(camNode))
                    SetActiveCamera(target);
            }
            if (z.cameraFovDeg > 0.0f)
            {
                if (Camera *now = GetActiveCamera())
                    now->SetFovx(glm::radians(z.cameraFovDeg));
            }
        }
        else
        {
            if (z.cameraPrev)
            {
                SetActiveCamera(z.cameraPrev);
                if (z.cameraPrevFovDeg > 0.0f)
                    z.cameraPrev->SetFovx(glm::radians(z.cameraPrevFovDeg));
                z.cameraPrev = nullptr;
            }
        }
    }

    void Scene::UpdateAudioZones()
    {
        // Audio section: each audio-enabled zone drives its OWN node audio source. Outside the band the
        // source is stopped; entering it plays and blends volume 0 -> blend over blend_distance world
        // units (full blend inside the box). Source pitch/loop/spatial stay exactly as authored.
        Camera *cam = GetActiveCamera();
        const vec3 camPos = cam ? cam->GetPosition() : vec3(0.0f);
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_nodeIds.size()); ++i)
        {
            NodeTriggerZoneTag *z = m_nodeComponentCache[i].triggerZone;
            if (!z || (!z->audioEnabled && z->audioSource.filePath.empty()))
                continue; // no zone, or one that has never used audio
            NodeId *node = m_nodeIds[i];
            float gain = 0.0f;
            if (z->audioEnabled && cam && IsNodeAlive(node) && IsNodeHierarchyEnabled(node))
            {
                const float distOutside = VolumeDistanceOutside(node, camPos, false);
                const float full = std::clamp(z->blend, 0.0f, 1.0f);
                if (z->blend_distance > 0.0f)
                {
                    if (distOutside < z->blend_distance)
                        gain = full * (1.0f - distOutside / z->blend_distance);
                }
                else if (distOutside <= 0.0f)
                {
                    gain = full;
                }
            }
            // gain == 0 (outside, or audio disabled) stops the zone sound.
            ApplySceneAudioZoneSource(node, z->audioSource, gain);
        }
    }

    void Scene::UpdatePhysicsZones(bool applyForces)
    {
        // Physics section: only meaningful while simulating (Jolt bodies are live in play). Each enabled
        // zone registers one body shaped to the common `shape` — half-extents/radius = 0.5 local, which
        // CreateJoltBody multiplies by world scale, exactly matching VolumeDistanceOutside. Sensor mode is
        // a pass-through trigger that fires the Physics-section script; Solid mode is a collider. We only
        // ever add/remove the body WE created (physicsBodyActive) and never touch a node that already has
        // its own physics body.
        const bool simulating = IsScenePhysicsSimulating();
        const bool playing = IsScriptPlayMode();
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_nodeIds.size()); ++i)
        {
            NodeTriggerZoneTag *z = m_nodeComponentCache[i].triggerZone;
            if (!z)
                continue;
            NodeId *node = m_nodeIds[i];
            const bool runHere = z->runMode == TriggerRunMode::Both ||
                                 (z->runMode == TriggerRunMode::Player && playing) ||
                                 (z->runMode == TriggerRunMode::Editor && !playing);
#ifdef PE_PHYSICS2D
            const bool is2D = z->physicsEngine == ZonePhysicsEngine::Physics2D;
#else
            const bool is2D = false;
#endif
            // 3D physics is live only while the Jolt sim runs (StartSimulation); 2D (Box2D) steps whenever
            // playing, so gate it on play mode.
            const bool worldActive = is2D ? playing : simulating;
            const bool want = z->physicsEnabled && worldActive && runHere && IsNodeAlive(node) &&
                              IsNodeHierarchyEnabled(node);
            if (want && !z->physicsBodyActive)
            {
#ifdef PE_PHYSICS2D
                if (is2D)
                {
                    if (HasScenePhysics2DBody(node))
                        continue; // node already owns a 2D body; leave it to the plain physics2d path
                    // 2D applies no world scale to shapes, so pass the actual world dimensions (XY).
                    const mat4 &w = GetWorldMatrix(node);
                    const vec3 size(length(vec3(w[0])), length(vec3(w[1])), length(vec3(w[2])));
                    Physics2DBodyDesc d;
                    d.bodyType = z->physicsBodyType == PhysicsBodyType::Dynamic     ? Physics2DBodyType::Dynamic
                                 : z->physicsBodyType == PhysicsBodyType::Kinematic ? Physics2DBodyType::Kinematic
                                                                                    : Physics2DBodyType::Static;
                    d.shapeType = (z->shape == ZoneShape::Sphere) ? Physics2DShapeType::Circle : Physics2DShapeType::Box;
                    d.isSensor = z->physicsMode == ZonePhysicsMode::Sensor;
                    d.width = size.x;
                    d.height = size.y;
                    d.radius = std::max(size.x, size.y) * 0.5f;
                    d.density = z->physicsMass; // "Mass" field reused as density for 2D
                    d.friction = z->physicsFriction;
                    d.restitution = z->physicsRestitution;
                    AddScenePhysics2DBody(*this, node, d);
                    if (d.isSensor)
                        SetSceneZonePhysics2DScriptTrigger(node, z->physicsScriptPath.c_str(), z->physicsOnEnter.c_str(),
                                                           z->physicsOnExit.c_str(), z->physicsFilterTag.c_str());
                    z->physicsBodyActive = true;
                    continue;
                }
#endif
                if (HasScenePhysicsBody(node))
                    continue; // node already owns a physics body; leave it to the plain physics path
                PhysicsBodyDesc d;
                d.bodyType = z->physicsBodyType;
                d.shapeType = (z->shape == ZoneShape::Sphere) ? PhysicsShapeType::Sphere : PhysicsShapeType::Box;
                d.isTrigger = z->physicsMode == ZonePhysicsMode::Sensor;
                d.autoFitShape = false; // zones have no mesh; size from the transform, not mesh AABBs
                d.boxHalfExtents = vec3(0.5f);
                d.sphereRadius = 0.5f;
                d.mass = z->physicsMass;
                d.friction = z->physicsFriction;
                d.restitution = z->physicsRestitution;
                AddScenePhysicsBody(*this, node, d);
                if (d.isTrigger)
                    SetSceneZonePhysicsScriptTrigger(node, z->physicsScriptPath.c_str(), z->physicsOnEnter.c_str(),
                                                     z->physicsOnExit.c_str(), z->physicsFilterTag.c_str());
                z->physicsBodyActive = true;
            }
            else if (!want && z->physicsBodyActive)
            {
#ifdef PE_PHYSICS2D
                if (is2D)
                    RemoveScenePhysics2DBody(node);
                else
#endif
                    RemoveScenePhysicsBody(node);
                z->physicsBodyActive = false;
                z->physicsBodiesInside.clear();
            }

            // Force field: push every body currently overlapping the sensor by physicsForce each frame.
            // The inside-set is maintained by the sensor enter/exit callbacks (SetSceneZonePhysics*Trigger).
            const bool forceField = z->physicsBodyActive &&
                                    z->physicsForceField &&
                                    z->physicsMode == ZonePhysicsMode::Sensor;
            if (applyForces && forceField)
            {
                auto &inside = z->physicsBodiesInside;
                for (size_t k = 0; k < inside.size();)
                {
                    NodeId *b = inside[k];
                    if (!b || !IsNodeAlive(b))
                    {
                        inside[k] = inside.back();
                        inside.pop_back();
                        continue;
                    }
#ifdef PE_PHYSICS2D
                    if (is2D)
                        ApplyScenePhysics2DForce(b, z->physicsForce);
                    else
#endif
                        ApplyScenePhysicsForce(b, z->physicsForce);
                    ++k;
                }
            }
        }
    }

    void Scene::Update()
    {
        // The editor's late catch-up runs Scene::Update twice in a frame: time-driven state advances once.
        const uint32_t frameCounter = RHII.GetFrameCounter();
        const bool advanceTime = frameCounter != m_timeAdvanceFrame;
        m_timeAdvanceFrame = frameCounter;
        ApplyWebProfileSettings(); // before this frame's readers see a GUI or Lua change

        {
            PE_PROFILE_SCOPE("Camera Update");
            UpdateCameras();
        }

        UpdateTriggerZones();
        UpdateAudioZones();
        UpdatePhysicsZones(advanceTime);

        if (advanceTime)
        {
            const float rawDt = static_cast<float>(FrameTimer::Instance().GetDelta());
            const float clampedDt = std::clamp(rawDt, 0.0f, 0.1f);
            const float scaledDt = clampedDt * std::max(0.0f, Settings::Get<SceneSettings>().time_scale);
            m_wpoPrevTime = m_wpoTime;
            m_wpoTime += scaledDt;
        }

        UpdateSpriteAnimations(std::max(0.0f, static_cast<float>(FrameTimer::Instance().GetDelta()) *
                                                  Settings::Get<SceneSettings>().time_scale),
                               advanceTime);

        if (const bool linear = Settings::Get<SceneSettings>().linear_color; linear != m_linearColorViews)
        {
            m_linearColorViews = linear;
            m_texturesDirty = true; // colour slots switch between the UNORM and sRGB views
            if (SceneSkyIsFallback())
                RefreshSceneSky(); // the solid fallback sky colour is authored in sRGB
        }

        UpdateGeometry();
        const uint64_t alphaVersion = Image::GetZeroAlphaVersion();
        const bool alphaChanged = alphaVersion != m_imageZeroAlphaVersion;
        if (alphaChanged)
        {
            m_imageZeroAlphaVersion = alphaVersion;
            m_meshSelectionClean = false;
            m_meshSelectionMirrorSignature = ~0ull;
        }

        const bool modeChanged = RefreshClusterMeshShaderMode();
        const bool refreshFlags = alphaChanged || modeChanged;
        if (Settings::Get<SceneSettings>().selection_outline || refreshFlags)
            UpdateMeshSelectionFlags(refreshFlags);

        UpdateLights();
        if (m_particleManager && advanceTime)
            m_particleManager->Update();
    }

    bool Scene::RtBuildsWanted() const
    {
        // Retain dirty flags until a render mode or GI needs acceleration structures.
        const auto &settings = Settings::Get<SceneSettings>();
        return RHII.GetCaps().rayTracing && (settings.render_mode != RenderMode::Raster || settings.NeedsProbeTracing());
    }

    bool Scene::HasPendingRenderUpdate() const
    {
        const bool rtDirty = RtBuildsWanted() && (m_blasDirty || m_tlasDirty);
        const bool alphaDirty = Image::GetZeroAlphaVersion() != m_imageZeroAlphaVersion;
        return m_nodesDirty || IsGeometryDirty() || m_instancesDirty || m_materialDirty ||
               m_texturesDirty || rtDirty || alphaDirty;
    }

    bool Scene::HasDirtyCameras() const
    {
        return std::any_of(m_cameras.begin(),
                           m_cameras.end(),
                           [](const Camera *camera)
                           { return camera && camera->IsDirty(); });
    }

    void Scene::UpdateGeometryBuffers()
    {
        CommandBuffer *cmd = RHII.GetMainQueue()->AcquireCommandBuffer();
        cmd->Begin();
        UploadBuffers(cmd);
        cmd->End();
        RHII.GetMainQueue()->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        cmd->Return();
        // m_blasDirty is set inside UploadBuffers() when rtSupport is true
    }

    void Scene::UpdateTextures()
    {
        Queue *queue = RHII.GetMainQueue();
        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        ModelAsset::GetDefaultResources(cmd);
        UpdateImageViews();
        CreateMaterialTable();
        CreateMeshConstants(cmd, true);
        cmd->End();
        queue->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        queue->ReturnCommandBuffer(cmd);
    }

    MaterialInstance *Scene::CreateMaterialInstance(Mesh &mesh)
    {
        if (!mesh.material)
            return nullptr;

        if (mesh.materialInstance)
            return mesh.materialInstance;

        auto inst = std::make_unique<MaterialInstance>(mesh.material);
        MaterialInstance *ptr = inst.get();
        mesh.materialInstance = ptr;
        m_ownedMaterialInstances.push_back(std::move(inst));
        m_texturesDirty = true;
        m_materialDirty = true;
        return ptr;
    }

    void Scene::DestroyMaterialInstance(Mesh &mesh)
    {
        if (!mesh.materialInstance)
            return;

        auto it = std::find_if(m_ownedMaterialInstances.begin(), m_ownedMaterialInstances.end(),
                               [&](const std::unique_ptr<MaterialInstance> &p)
                               { return p.get() == mesh.materialInstance; });

        if (it != m_ownedMaterialInstances.end())
        {
            // Swap-and-pop for O(1) removal
            std::swap(*it, m_ownedMaterialInstances.back());
            m_ownedMaterialInstances.pop_back();
        }

        mesh.materialInstance = nullptr;
    }

    std::vector<int> Scene::AddModelGeometry(ModelAsset *model, int sourceIndex)
    {
        const uint32_t vertexBase = static_cast<uint32_t>(m_vertexStore.size());
        const uint32_t indexBase = static_cast<uint32_t>(m_indexStore.size());
        const uint32_t posUvBase = static_cast<uint32_t>(m_positionUvStore.size());
        const size_t aabbBase = m_aabbVertexStore.size();

        // Bulk copy geometry data
        const auto &srcVerts = model->GetVertices();
        const auto &srcPosUvs = model->GetPositionUvs();
        const auto &srcAabbs = model->GetAabbVertices();
        const auto &srcIndices = model->GetIndices();

        m_vertexStore.insert(m_vertexStore.end(), srcVerts.begin(), srcVerts.end());
        m_positionUvStore.insert(m_positionUvStore.end(), srcPosUvs.begin(), srcPosUvs.end());
        m_aabbVertexStore.insert(m_aabbVertexStore.end(), srcAabbs.begin(), srcAabbs.end());
        m_indexStore.insert(m_indexStore.end(), srcIndices.begin(), srcIndices.end());

        for (const auto &img : model->GetImages())
            m_imageStore.push_back(img);
        for (auto *samp : model->GetSamplers())
            m_samplerStore.push_back(samp);

        // Create scene meshes from ModelAsset meshes
        std::vector<int> meshMap(model->GetMeshInfoCount(), -1);
        for (int i = 0; i < model->GetMeshInfoCount(); i++)
        {
            const MeshInfo *mi = model->GetMeshInfo(i);
            if (!mi)
                continue;

            Mesh mesh{};
            mesh.vertexOffset = mi->vertexOffset + vertexBase;
            mesh.vertexCount = mi->verticesCount;
            mesh.indexOffset = mi->indexOffset + indexBase;
            mesh.indexCount = mi->indicesCount;
            mesh.positionsOffset = mi->vertexOffset + posUvBase;
            mesh.aabbVertexOffset = mi->aabbVertexOffset + aabbBase;
            mesh.aabbColor = mi->aabbColor;
            mesh.boundingBox = mi->boundingBox;
            mesh.renderType = mi->renderType;
            mesh.material = mi->material;
            mesh.skinned = mi->skinned;
            mesh.lodEnabled = !mesh.skinned; // Skinned assets opt in after validating their animated silhouettes.

            if (mesh.material && mesh.material->openpbrSource)
            {
                CreateMaterialInstance(mesh)->SetOpenPBRMaterialSource(mesh.material->openpbrSource);
                SelectOpenPBRRenderType(mesh);
            }

            // Build discrete LODs: meshopt_simplify yields reduced index sets that index the SAME
            // vertices (subset), so every level shares mesh.vertexOffset; we append each to the shared
            // index store and record its range. Skinned levels retain the original weights and use a
            // dense skin-weight metric to protect deformation boundaries. Main/shadow culling picks LOD.
            mesh.lodIndexOffset[0] = mesh.indexOffset;
            mesh.lodIndexCount[0] = mesh.indexCount;
            mesh.lodCount = 1;
            const uint32_t wantLods = std::clamp(Settings::Get<SceneSettings>().lod_count, 1u, Mesh::kMaxLods);
            const uint32_t baseIdxCount = mesh.indexCount;
            if (wantLods > 1 && baseIdxCount >= 256 && mi->verticesCount > 0)
            {
                const uint32_t *baseIndices = srcIndices.data() + mi->indexOffset; // 0-based within this mesh
                const float *positions = reinterpret_cast<const float *>(srcVerts.data() + mi->vertexOffset);
                const size_t vtxCount = mi->verticesCount;
                std::vector<float> skinAttributes, skinWeights;
                const bool canSimplify = !mesh.skinned ||
                                         BuildSkinningLodAttributes({srcVerts.data() + mi->vertexOffset, vtxCount},
                                                                    model->GetJointCount(), skinAttributes, skinWeights);
                static constexpr float kRatios[Mesh::kMaxLods] = {1.0f, 0.5f, 0.25f, 0.12f};
                std::vector<uint32_t> simplified(baseIdxCount);
                uint32_t prevCount = baseIdxCount;
                for (uint32_t lod = 1; canSimplify && lod < wantLods; ++lod)
                {
                    size_t target = (static_cast<size_t>(baseIdxCount * kRatios[lod]) / 3) * 3; // whole tris
                    if (target < 12)
                        break;
                    float err = 0.0f;
                    size_t resCount = mesh.skinned
                                          ? meshopt_simplifyWithAttributes(simplified.data(), baseIndices, baseIdxCount,
                                                                           positions, vtxCount, sizeof(Vertex),
                                                                           skinAttributes.data(), skinWeights.size() * sizeof(float),
                                                                           skinWeights.data(), skinWeights.size(), nullptr,
                                                                           target, 0.01f, 0, &err)
                                          : meshopt_simplify(simplified.data(), baseIndices, baseIdxCount, positions,
                                                             vtxCount, sizeof(Vertex), target, 0.1f, 0, &err);
                    if (resCount == 0 || resCount >= static_cast<size_t>(prevCount * 0.95f))
                        break; // no meaningful reduction past this level
                    uint32_t off = static_cast<uint32_t>(m_indexStore.size());
                    m_indexStore.insert(m_indexStore.end(), simplified.begin(), simplified.begin() + resCount);
                    mesh.lodIndexOffset[lod] = off;
                    mesh.lodIndexCount[lod] = static_cast<uint32_t>(resCount);
                    mesh.lodError[lod] = err;
                    mesh.lodCount = lod + 1;
                    prevCount = static_cast<uint32_t>(resCount);
                }
            }

            int sceneMeshIdx = AddMesh(std::move(mesh));
            meshMap[i] = sceneMeshIdx;

            // Track source for save/load
            if (sceneMeshIdx >= 0)
            {
                if (static_cast<int>(m_meshSourceInfos.size()) <= sceneMeshIdx)
                    m_meshSourceInfos.resize(sceneMeshIdx + 1);
                m_meshSourceInfos[sceneMeshIdx] = {sourceIndex, i};
            }
        }

        return meshMap;
    }

    void Scene::AddModel(ModelAsset *model)
    {
        m_models.insert(model->GetId(), model);
        ResetSkeletonCache();

        int sourceIndex = static_cast<int>(m_sources.size());
        SceneSource source;
        source.filePath = model->GetFilePath();
        source.primitiveType = model->GetPrimitiveType();
        source.primitiveParams = model->GetPrimitiveParams();
        source.primitiveParamCount = model->GetPrimitiveParamCount();
        source.modelId = model->GetId();
        m_sources.push_back(std::move(source));

        // Copy geometry and create meshes
        std::vector<int> meshMap = AddModelGeometry(model, sourceIndex);

        // Create nodes matching ModelAsset's node hierarchy — two-pass to handle
        // out-of-order parent indices (parent index > child index is valid in Assimp output).
        const mat4 &modelMatrix = model->GetMatrix();
        std::vector<NodeId *> nodeMap(model->GetNodeCount(), nullptr);

        // Pass 1 — create all nodes as roots with local matrices and mesh refs
        for (int i = 0; i < model->GetNodeCount(); i++)
        {
            const NodeInfo *ni = model->GetNodeInfo(i);
            if (!ni)
                continue;

            NodeId *node = CreateNode(ni->name, nullptr);
            SetLocalMatrix(node, ni->localMatrix, false);

            int meshIdx = model->GetNodeMesh(i);
            if (meshIdx >= 0 && meshIdx < static_cast<int>(meshMap.size()) && meshMap[meshIdx] >= 0)
                SetMeshRef(node, meshMap[meshIdx]);

            nodeMap[i] = node;
        }

        // Pass 2 — wire up parent–child relationships; bake model matrix into true roots
        std::vector<NodeId *> roots;
        for (int i = 0; i < model->GetNodeCount(); i++)
        {
            if (!nodeMap[i])
                continue;
            const NodeInfo *ni = model->GetNodeInfo(i);
            if (ni->parent >= 0 && ni->parent < static_cast<int>(nodeMap.size()) && nodeMap[ni->parent])
            {
                ReparentNode(nodeMap[i], nodeMap[ni->parent]);
            }
            else
            {
                // True root — bake model matrix into local transform
                SetLocalMatrix(nodeMap[i], modelMatrix * ni->localMatrix, false);
                roots.push_back(nodeMap[i]);
            }
        }
        m_modelRootNodes[model->GetId()] = std::move(roots);

        // Mark all new nodes dirty for initial transform computation
        for (NodeId *node : nodeMap)
        {
            if (node)
                MarkNodeDirty(node);
        }

        UpdateNodeMatrices();

        if (m_autoplayAnimations && model->HasAnimations())
        {
            for (NodeId *node : nodeMap)
            {
                if (node && NodeHasSkinnedMesh(node))
                    PlaySceneAnimation(*this, node, 0, true);
            }
        }
    }

    SceneNodeHandle Scene::AddPrimitiveDeferred(ModelAsset *model)
    {
        if (!model)
            return {};

        const std::string key = PrimitiveGeometryKey(*model);
        const MeshInfo *sourceMesh = model->GetMeshInfo(0);
        if (!sourceMesh)
        {
            delete model;
            return {};
        }

        int meshIndex = -1;
        int sourceIndex = -1;
        auto cacheIt = m_primitiveGeometryCache.find(key);
        if (cacheIt != m_primitiveGeometryCache.end() && IsValidMeshIndex(cacheIt->second.meshIndex) &&
            cacheIt->second.sourceIndex >= 0 && cacheIt->second.sourceIndex < static_cast<int>(m_sources.size()))
        {
            sourceIndex = cacheIt->second.sourceIndex;
            Mesh mesh = m_meshes[cacheIt->second.meshIndex];
            mesh.renderType = sourceMesh->renderType;
            mesh.material = sourceMesh->material;
            mesh.materialInstance = nullptr;
            mesh.skinned = false;
            mesh.boundingBox = sourceMesh->boundingBox;
            mesh.aabbColor = sourceMesh->aabbColor;
            mesh.refCount = 0;
            meshIndex = AddMesh(std::move(mesh));
            AliasOrDirtyBlas(meshIndex, cacheIt->second.meshIndex);
        }
        else
        {
            sourceIndex = static_cast<int>(m_sources.size());
            SceneSource source;
            source.filePath = model->GetFilePath();
            source.primitiveType = model->GetPrimitiveType();
            source.primitiveParams = model->GetPrimitiveParams();
            source.primitiveParamCount = model->GetPrimitiveParamCount();
            m_sources.push_back(std::move(source));

            std::vector<int> meshMap = AddModelGeometry(model, sourceIndex);
            if (!meshMap.empty())
                meshIndex = meshMap[0];
            if (meshIndex >= 0)
                m_primitiveGeometryCache[key] = {meshIndex, sourceIndex};
            m_geometryDirty = true;
        }

        if (meshIndex >= 0)
        {
            if (static_cast<int>(m_meshSourceInfos.size()) <= meshIndex)
                m_meshSourceInfos.resize(meshIndex + 1);
            m_meshSourceInfos[meshIndex] = {sourceIndex, 0};
        }

        const NodeInfo *nodeInfo = model->GetNodeInfo(0);
        NodeId *node = CreateNode(nodeInfo ? nodeInfo->name : model->GetLabel(), nullptr);
        if (nodeInfo)
            SetLocalMatrix(node, model->GetMatrix() * nodeInfo->localMatrix, false);
        if (meshIndex >= 0)
            SetMeshRef(node, meshIndex);
        m_nodeRuntime[node->index].gpuPending = true;
        MarkNodeDirty(node);
        UpdateNodeMatrices();

        for (auto &mat : model->GetOwnedMaterials())
            m_ownedMaterials.push_back(std::move(mat));
        delete model;

        return MakeHandle(node);
    }

    SceneNodeHandle Scene::AddModelDeferred(ModelAsset *model)
    {
        if (CanSharePrimitiveGeometry(model))
            return AddPrimitiveDeferred(model);

        m_models.insert(model->GetId(), model);
        ResetSkeletonCache();

        int sourceIndex = static_cast<int>(m_sources.size());
        SceneSource source;
        source.filePath = model->GetFilePath();
        source.primitiveType = model->GetPrimitiveType();
        source.primitiveParams = model->GetPrimitiveParams();
        source.primitiveParamCount = model->GetPrimitiveParamCount();
        source.modelId = model->GetId();
        m_sources.push_back(std::move(source));

        std::vector<int> meshMap = AddModelGeometry(model, sourceIndex);

        const mat4 &modelMatrix = model->GetMatrix();
        std::vector<NodeId *> nodeMap(model->GetNodeCount(), nullptr);

        for (int i = 0; i < model->GetNodeCount(); i++)
        {
            const NodeInfo *ni = model->GetNodeInfo(i);
            if (!ni)
                continue;
            NodeId *node = CreateNode(ni->name, nullptr);
            SetLocalMatrix(node, ni->localMatrix, false);
            int meshIdx = model->GetNodeMesh(i);
            if (meshIdx >= 0 && meshIdx < static_cast<int>(meshMap.size()) && meshMap[meshIdx] >= 0)
                SetMeshRef(node, meshMap[meshIdx]);
            m_nodeRuntime[node->index].gpuPending = true;
            nodeMap[i] = node;
        }

        std::vector<NodeId *> roots;
        for (int i = 0; i < model->GetNodeCount(); i++)
        {
            if (!nodeMap[i])
                continue;
            const NodeInfo *ni = model->GetNodeInfo(i);
            if (ni->parent >= 0 && ni->parent < static_cast<int>(nodeMap.size()) && nodeMap[ni->parent])
                ReparentNode(nodeMap[i], nodeMap[ni->parent]);
            else
            {
                SetLocalMatrix(nodeMap[i], modelMatrix * ni->localMatrix, false);
                roots.push_back(nodeMap[i]);
            }
        }
        m_modelRootNodes[model->GetId()] = std::move(roots);

        for (NodeId *node : nodeMap)
            if (node)
                MarkNodeDirty(node);
        UpdateNodeMatrices();

        m_geometryDirty = true;

        // Return handle to first root, or wrap multi-root in synthetic parent
        const auto &finalRoots = m_modelRootNodes[model->GetId()];
        if (finalRoots.size() == 1)
            return MakeHandle(finalRoots[0]);

        // Multi-root: create synthetic parent
        NodeId *synth = CreateNode(model->GetLabel().empty() ? "Model" : model->GetLabel());
        m_nodeRuntime[synth->index].gpuPending = true;
        for (NodeId *root : finalRoots)
            ReparentNode(root, synth);
        return MakeHandle(synth);
    }

    const std::vector<NodeId *> &Scene::GetModelRootNodes(ModelAsset *model) const
    {
        auto it = m_modelRootNodes.find(model->GetId());
        if (it != m_modelRootNodes.end())
            return it->second;
        return EmptyRootNodes();
    }

    const std::vector<NodeId *> &Scene::EmptyRootNodes()
    {
        static const std::vector<NodeId *> empty;
        return empty;
    }

    void Scene::RemoveModel(ModelAsset *model)
    {
        size_t modelId = model->GetId();

        auto rootIt = m_modelRootNodes.find(modelId);
        if (rootIt != m_modelRootNodes.end())
        {
            std::vector<NodeId *> roots = rootIt->second;
            for (NodeId *root : roots)
            {
                if (IsNodeAlive(root))
                    DeleteNode(root);
            }
            if (m_modelRootNodes.find(modelId) == m_modelRootNodes.end())
                return;
            m_modelRootNodes.erase(modelId);
        }
        else
        {
            // Scene loads register geometry without root nodes: drop every node still drawing this model,
            // or the next tick dereferences the deleted asset through them.
            std::vector<NodeId *> users;
            for (uint32_t i = 0; i < GetNodeCount(); i++)
                if (GetModelForNode(GetNodeId(i)) == model)
                    users.push_back(GetNodeId(i));
            for (NodeId *node : users) // collected first: DeleteNode swap-and-pops the slots
                if (IsNodeAlive(node))
                    DeleteNode(node);
        }

        if (m_models.erase(modelId))
        {
            ResetSkeletonCache();
            delete model;
        }
    }

    void Scene::RemoveModels(std::vector<ModelAsset *> models)
    {
        for (ModelAsset *model : models)
            RemoveModel(model);
    }

    Camera *Scene::AddCamera(NodeId *parent)
    {
        Camera *camera = new Camera();
        camera->SetName("Camera_" + std::to_string(ID::NextID()));
        NodeId *camNode = CreateNode(camera->GetName(), parent);
        AddComponentFlag(camNode, Component_Camera);
        m_nodeComponentCache[camNode->index].camera->camera = camera;
        camera->SetNodeId(camNode);
        m_cameras.push_back(camera);
        AttachDefaultCameraScript(camNode);
        return camera;
    }

    // Fresh cameras get the free-fly script for EDITOR viewport navigation only.
    // Play/player sessions must not steal WASD/Space — games own their own camera.
    void Scene::AttachDefaultCameraScript(NodeId *camNode)
    {
        if (!camNode)
            return;
        SetNodeScript(camNode, "Assets/Scripts/fly_camera_play.lua");
        if (auto *s = m_nodeComponentCache[camNode->index].script)
            s->runMode = ScriptRunMode::Editor;
    }

    void Scene::RemoveCamera(Camera *camera)
    {
        if (m_cameras.size() <= 1)
            return;

        auto it = std::find(m_cameras.begin(), m_cameras.end(), camera);
        if (it != m_cameras.end())
        {
            ClearSceneSelection();

            // DeleteNode handles camera vector cleanup (delete + erase) via Component_Camera check
            NodeId *camNode = camera->GetNodeId();
            if (camNode)
                DeleteNode(camNode);
        }
    }

    void Scene::SetActiveCamera(Camera *camera)
    {
        if (!camera)
            return;

        auto it = std::find(m_cameras.begin(), m_cameras.end(), camera);
        if (it != m_cameras.end())
        {
            // Swap to index 0 to make it active
            std::swap(m_cameras[0], *it);
        }
    }

    void Scene::SetWindDirection(const vec2 &dir)
    {
        const float len2 = glm::dot(dir, dir);
        m_windDir = (len2 > 1e-6f) ? (dir * glm::inversesqrt(len2)) : vec2(0.8f, 0.6f);
    }

    void Scene::VoxelDamage::Add(const AABB &box)
    {
        if (box.min.x > box.max.x || box.min.y > box.max.y || box.min.z > box.max.z)
            return;

        if (count < std::size(bounds))
        {
            bounds[count++] = box;
            return;
        }

        // Overflow widens coverage, never drops an occluder.
        AABB &tail = bounds[count - 1];
        tail.min = glm::min(tail.min, box.min);
        tail.max = glm::max(tail.max, box.max);
    }

    void Scene::UpdateUniformData()
    {
        uint32_t frame = RHII.GetFrameIndex();

        if (!m_cameras.empty())
        {
            m_frameData.viewProjection = m_cameras[0]->GetViewProjection();
            m_frameData.previousViewProjection = m_cameras[0]->GetPreviousViewProjection();
            m_frameData.invView = m_cameras[0]->GetInvView();
            m_frameData.invProjection = m_cameras[0]->GetInvProjection();
        }

        if (HasArenaVoxels())
        {
            // Late catch-up can upload twice before the same draw. Keep both sets of old bounds.
            const uint32_t counter = RHII.GetFrameCounter();
            if (m_voxelDamageFrame != counter)
            {
                m_voxelDamageFrame = counter;
                m_uploadedVoxelDamage.count = 0;
                m_uploadedVoxelDamage.full = false;
            }

            m_uploadedVoxelDamage.full |= m_pendingVoxelDamage.full;
            for (uint32_t i = 0; i < m_pendingVoxelDamage.count; ++i)
                m_uploadedVoxelDamage.Add(m_pendingVoxelDamage.bounds[i]);

            m_pendingVoxelDamage.count = 0;
            m_pendingVoxelDamage.full = false;
        }

        m_frameData.wpoTime = vec4(m_wpoTime, m_wpoPrevTime, m_windDir.x, m_windDir.y);

        BufferRange range{};
        range.data = &m_frameData;
        range.size = sizeof(PerFrameData);
        range.offset = 0;
        m_storages[frame]->Copy(1, &range, true);

        // Batch node data copies; joint palettes write directly to this frame's mapped buffer.
        static thread_local std::vector<BufferRange> nodeRanges;
        // One skinned node's palettes: the current pose at offset, the previous one right after it.
        struct SkinJob
        {
            NodeRuntime *rt;
            mat4 invRoot;
            size_t offset, count;
            bool roll; // the node's first upload this frame: its shown pose becomes the previous one
        };
        static thread_local std::vector<SkinJob> skins;
        nodeRanges.clear();
        skins.clear();

        const int maxJointCount = GetMaxJointCount();

        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            NodeRuntime &rt = m_nodeRuntime[i];
            if (!(rt.dirtyUniforms & (1u << frame)))
                continue;

            // Skip nodes pending GPU upload — their storage offsets aren't assigned yet
            if (rt.gpuPending)
                continue;

            rt.dirtyUniforms &= ~(1u << frame);

            if (!rt.hasUniformData)
                continue;

            BufferRange r{};
            r.data = &rt.gpuData;
            r.size = sizeof(NodeGpuData);
            r.offset = rt.dataOffset;
            nodeRanges.push_back(r);
            if (rt.gpuData.skinBoundsOffset)
            {
                BufferRange bounds{};
                bounds.data = rt.skinBoundsGpu;
                bounds.size = sizeof(rt.skinBoundsGpu);
                bounds.offset = rt.gpuData.skinBoundsOffset;
                nodeRanges.push_back(bounds);
            }

            const bool skinned = NodeHasSkinnedMesh(m_nodeIds[i]);
            int jointCount = skinned ? GetJointCountForNode(m_nodeIds[i]) : 0;
            if (jointCount <= 0 && skinned)
                jointCount = maxJointCount;
            // A view-culled rig is drawn nowhere, so its palette waits; un-culling poses and re-dirties it.
            if (jointCount > 0 && !rt.viewCulled)
            {
                const Skeleton &skeleton = GetSkeletonForNode(m_nodeIds[i]);
                const mat4 invRoot = skeleton.GetBoneCount() == jointCount ? skeleton.InverseRootTransform() : mat4(1.f);
                const size_t offset = rt.dataOffset + sizeof(NodeGpuData);
                const size_t size = static_cast<size_t>(jointCount) * sizeof(mat4);
                PE_ERROR_IF(offset > m_storages[frame]->Size() || 2 * size > m_storages[frame]->Size() - offset,
                            "Scene joint palette exceeds its frame buffer");
                // The previous frame's pose after the current one, for the G-buffer's motion vectors: rolled on
                // the node's first upload of a frame (the late script catch-up uploads again in the same frame).
                const uint32_t frameCounter = RHII.GetFrameCounter();
                const bool roll = rt.jointRollFrame != frameCounter;
                rt.jointRollFrame = frameCounter;
                skins.push_back({&rt, invRoot, offset, static_cast<size_t>(jointCount), roll});
            }
        }

        if (!skins.empty())
        {
            PE_PROFILE_SCOPE("Joint Palette Preparation");
            if (!m_skinBlases.empty())
                ++m_giInputVersion;

            // Strip the skeleton's baked root transform before the shader applies worldMatrix.
            // The frame's GPU fence was waited before reuse. Each job owns one node (its pose
            // vectors and mapped range), so workers neither share data nor need a palette copy.
            auto *mapped = static_cast<uint8_t *>(m_storages[frame]->Data());
            PE_ERROR_IF(!mapped, "Scene joint palette buffer is not mapped");
            auto prepare = [jobs = std::span<const SkinJob>(skins), mapped](size_t begin, size_t end)
            {
                auto write = [mapped](size_t offset, const std::vector<mat4> *pose, const mat4 &invRoot, size_t count)
                {
                    for (size_t j = 0; j < count; ++j)
                    {
                        const mat4 matrix = pose ? invRoot * (*pose)[j] : mat4(1.f);
                        std::memcpy(mapped + offset + j * sizeof(mat4), &matrix, sizeof(matrix));
                    }
                };
                for (size_t i = begin; i < end; ++i)
                {
                    const SkinJob &job = jobs[i];
                    NodeRuntime &rt = *job.rt;
                    const bool posed = rt.jointMatrices.size() == job.count;
                    if (job.roll) // the shown pose becomes the previous one: a swap, not a copy
                    {
                        if (rt.shownJointMatrices.size() == rt.jointMatrices.size())
                            std::swap(rt.prevJointMatrices, rt.shownJointMatrices);
                        else
                            rt.prevJointMatrices = rt.jointMatrices;
                    }
                    rt.shownJointMatrices = rt.jointMatrices;
                    const bool prevPosed = posed && rt.prevJointMatrices.size() == rt.jointMatrices.size();
                    write(job.offset, posed ? &rt.jointMatrices : nullptr, job.invRoot, job.count);
                    write(job.offset + job.count * sizeof(mat4),
                          prevPosed ? &rt.prevJointMatrices : (posed ? &rt.jointMatrices : nullptr), job.invRoot, job.count);
                    // A moving pose uploads again next frame even if nothing re-dirties it, so the frame after
                    // it stops sees previous == current instead of keeping its last motion.
                    if (prevPosed && rt.prevJointMatrices != rt.jointMatrices)
                        rt.dirtyUniforms = 0xFF;
                }
            };
            ThreadPool::Update.ParallelFor(skins.size(), 64, 8, prepare);
        }

        if (!nodeRanges.empty())
            m_storages[frame]->Copy(static_cast<uint32_t>(nodeRanges.size()), nodeRanges.data(), true);
    }

    void Scene::UploadDynamicUniforms(CommandBuffer *cmd)
    {
        if (RHII.GetApi() != PE_GRAPHICS_API_DX12)
            return;

        if (!cmd || m_storages.empty() || m_storagesDevice.empty())
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        if (frame >= m_storages.size() || frame >= m_storagesDevice.size())
            return;

        Buffer *src = m_storages[frame];
        Buffer *dst = m_storagesDevice[frame];
        if (!src || !dst)
            return;

        PE_ERROR_IF(src->Size() != dst->Size(), "Scene::UploadDynamicUniforms: storage mirror size mismatch");
        const size_t copySize = src->Size();
        if (!copySize)
            return;

        cmd->CopyBuffer(src, dst, copySize, 0, 0);

        BufferBarrierInfo barrier{};
        barrier.buffer = dst;
        barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
        barrier.offset = 0;
        barrier.size = copySize;
        cmd->BufferBarrier(barrier);

        dst->GetTrackInfo() = barrier;
    }

    Buffer *Scene::UpdateLodUniforms(uint32_t frame)
    {
        if (m_lodUniforms.empty() || frame >= m_lodUniforms.size())
            return nullptr;

        const auto &s = Settings::Get<SceneSettings>();
        LodUBOData ubo{};
        ubo.enabled = s.lod_enabled ? 1u : 0u;
        ubo.drawCapacity = m_meshIndirectCapacity;
        ubo.skinnedInstancing = s.skinned_instancing ? 1u : 0u;
        ubo.clustersEnabled =
            (!SceneUsesWebProfile() && s.cluster_geometry && !m_clusterBvhStore.empty() && m_clusterNodeQueueCapacity > 0)
                ? 1u
                : 0u;
        ubo.clusterErrorPixels = std::isfinite(s.cluster_error_pixels)
                                     ? std::clamp(s.cluster_error_pixels, 0.1f, 64.f)
                                     : 1.f;
        if (const Camera *camera = GetActiveCamera())
        {
            ubo.projectionScale =
                std::abs(camera->GetProjectionNoJitter()[1][1]) * RHII.GetHeightf() * s.render_scale * 0.5f;
            ubo.orthographic = camera->IsOrthographic() ? 1u : 0u;
        }
        ubo.bias = s.lod_bias > 0.0f ? s.lod_bias : 1.0f;
        ubo.distances[0] = s.lod_distances[0];
        ubo.distances[1] = s.lod_distances[1];
        ubo.distances[2] = s.lod_distances[2];
        ubo.clusterNodeQueueCapacity = m_clusterNodeQueueCapacity;
        const auto getClusterTargetExtent = [&]() -> std::pair<uint32_t, uint32_t>
        {
            if (SceneRendererHost *host = GetActiveSceneRendererHost())
            {
                if (Image *depth = host->GetDepthStencilTarget("depthStencil"))
                {
                    if (depth->GetWidth() > 0u && depth->GetHeight() > 0u)
                        return {depth->GetWidth(), depth->GetHeight()};
                }
            }
            return {
                ScaledRenderDimension(RHII.GetWidthf(), s.render_scale),
                ScaledRenderDimension(RHII.GetHeightf(), s.render_scale),
            };
        };
        const auto [clusterW, clusterH] = getClusterTargetExtent();

        ubo.clusterLeafQueueCapacity = m_clusterLeafQueueCapacity;
        ubo.clusterDrawCapacity = m_indirectCapacity;
        ubo.clusterSwQueueCapacity = IsClusterSwRasterAvailable() ? m_clusterSwQueueCapacity : 0u;
        ubo.clusterViewportWidth = clusterW;
        ubo.clusterViewportHeight = clusterH;
        ubo.clusterVisBufferEnabled = SceneUsesClusterVisBuffer() ? 1u : 0u;
        ubo.clusterStreamingEnabled = (m_clusterStreaming && m_clusterStreaming->IsActive()) ? 1u : 0u;
        ubo.clusterPageCount = ubo.clusterStreamingEnabled ? m_clusterStreaming->GetPageCount() : 0u;
        ubo.clusterPagePoolIndexBase = GetClusterPagePoolIndexBase();
        ubo.clusterPad1 = static_cast<uint32_t>(m_positionsOffset);
        ubo.clusterPad2 = 0u;

        BufferRange range{};
        range.data = &ubo;
        range.size = sizeof(ubo);
        range.offset = 0;
        m_lodUniforms[frame]->Copy(1, &range, false);
        return m_lodUniforms[frame];
    }

    static bool ClusterSwVisBufferFits(uint32_t width, uint32_t height)
    {
        const uint64_t pixelCount =
            static_cast<uint64_t>(std::max(1u, width)) * static_cast<uint64_t>(std::max(1u, height));
        if (pixelCount > UINT64_MAX / sizeof(uint64_t))
            return false;

        const uint64_t requiredBytes = pixelCount * sizeof(uint64_t);
        const uint64_t maxBytes = RHII.GetMaxStorageBufferSize();
        if (requiredBytes > maxBytes)
            return false;

        return RHII.AlignStorage(static_cast<size_t>(requiredBytes)) <= maxBytes;
    }

    bool Scene::IsClusterSwRasterAvailable() const
    {
        const auto &s = Settings::Get<SceneSettings>();
        if (!SceneUsesClusterVisBuffer() ||
            !RHII.GetCaps().atomicInt64 ||
            !s.reverse_depth ||
            m_clusterBvhStore.empty() ||
            m_clusterSwQueueCapacity == 0u)
        {
            return false;
        }

        uint32_t targetW = ScaledRenderDimension(RHII.GetWidthf(), s.render_scale);
        uint32_t targetH = ScaledRenderDimension(RHII.GetHeightf(), s.render_scale);
        if (SceneRendererHost *host = GetActiveSceneRendererHost())
        {
            if (Image *depth = host->GetDepthStencilTarget("depthStencil"))
            {
                if (depth->GetWidth() > 0u && depth->GetHeight() > 0u)
                {
                    targetW = depth->GetWidth();
                    targetH = depth->GetHeight();
                }
            }
        }
        return ClusterSwVisBufferFits(targetW, targetH);
    }

    Buffer *Scene::EnsureClusterSwVisBuffer(uint32_t width, uint32_t height)
    {
        if (!ClusterSwVisBufferFits(width, height))
            return nullptr;

        const uint64_t pixelCount =
            static_cast<uint64_t>(std::max(1u, width)) * static_cast<uint64_t>(std::max(1u, height));
        const size_t requiredBytes = static_cast<size_t>(pixelCount * sizeof(uint64_t));
        const size_t alignedBytes = RHII.AlignStorage(requiredBytes);
        if (m_clusterSwVisBuffer && m_clusterSwVisBuffer->Size() == alignedBytes)
            return m_clusterSwVisBuffer;

        if (m_clusterSwVisBuffer)
        {
            RHII.AddToDeletionQueue([b = m_clusterSwVisBuffer]() mutable
                                    { Buffer::Destroy(b); });
            m_clusterSwVisClearedFrame = UINT64_MAX;
        }

        m_clusterSwVisBuffer = Buffer::Create({
            .size = requiredBytes,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY_DEDICATED,
            .name = "cluster_sw_vis_buffer",
        });
        return m_clusterSwVisBuffer;
    }

    bool Scene::IsClusterTraversalActive(uint32_t frame, const ClusterCullPipelines &clusterPipelines) const
    {
        return !SceneUsesWebProfile() &&
               Settings::Get<SceneSettings>().cluster_geometry &&
               !m_clusterBvhStore.empty() &&
               m_clusterNodeQueueCapacity > 0 &&
               clusterPipelines.traverse &&
               clusterPipelines.emit &&
               clusterPipelines.traverse->pCompShader &&
               clusterPipelines.emit->pCompShader &&
               frame < m_clusterWorkQueue.size() &&
               frame < m_clusterIndirectArgs.size() &&
               m_clusterWorkQueue[frame] &&
               m_clusterIndirectArgs[frame] &&
               m_clusterBvhBuffer;
    }

    void Scene::PrepareClusterWorkQueue(CommandBuffer *cmd, uint32_t frame)
    {
        Buffer *workQueue = m_clusterWorkQueue[frame];

        BufferBarrierInfo barrier{};
        barrier.buffer = workQueue;
        barrier.stageMask = PE_STAGE_CLEAR;
        barrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
        barrier.offset = 0;
        barrier.size = workQueue->Size();
        cmd->BufferBarrier(barrier);

        cmd->FillBuffer(workQueue, 0, 64, 0);
    }

    void Scene::PrepareClusterSwQueue(CommandBuffer *cmd, Buffer *swQueue)
    {
        BufferBarrierInfo barrier{};
        barrier.buffer = swQueue;
        barrier.stageMask = PE_STAGE_CLEAR;
        barrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
        barrier.offset = 0;
        barrier.size = swQueue->Size();
        cmd->BufferBarrier(barrier);

        cmd->FillBuffer(swQueue, 0, 16, 0);
    }

    Scene::PushConstants_ClusterCull Scene::MakeCameraClusterPushConstants(const Camera *camera,
                                                                           uint32_t enableFrustumCulling,
                                                                           const vec4 frustumPlanes[6]) const
    {
        const auto &settings = Settings::Get<SceneSettings>();
        PushConstants_ClusterCull pc{};
        pc.enableFrustumCulling = enableFrustumCulling;
        pc.clusterErrorPixels = std::isfinite(settings.cluster_error_pixels)
                                    ? std::clamp(settings.cluster_error_pixels, 0.1f, 64.f)
                                    : 1.f;
        pc.clusterProjectionScale =
            camera
                ? std::abs(camera->GetProjectionNoJitter()[1][1]) * RHII.GetHeightf() * settings.render_scale * 0.5f
                : 1.0f;
        if (camera)
        {
            const vec3 camPos = camera->GetPosition();
            pc.cameraPositionX = camPos.x;
            pc.cameraPositionY = camPos.y;
            pc.cameraPositionZ = camPos.z;
            pc.clusterOrthographic = camera->IsOrthographic() ? 1u : 0u;
        }
        for (int i = 0; i < 6; ++i)
            pc.frustumPlanes[i] = frustumPlanes[i];
        return pc;
    }

    bool Scene::DispatchInstanceBvhCull(CommandBuffer *cmd,
                                        uint32_t frame,
                                        PassInfo *instanceBvhPassInfo,
                                        const vec4 frustumPlanes[6],
                                        bool enableFrustumCulling)
    {
        if (!cmd || !instanceBvhPassInfo || !instanceBvhPassInfo->pCompShader)
            return false;

        if (m_instanceBvh.IsEmpty() || HasArenaVoxels() || m_meshCount == 0u)
            return false;

        if (!m_instanceBvhNodesBuffer || !m_instanceBvhOrderBuffer || !enableFrustumCulling)
            return false;

        if (frame >= m_visibleInstances.size() || !m_visibleInstances[frame] ||
            frame >= m_visibleDispatchArgs.size() || !m_visibleDispatchArgs[frame])
        {
            return false;
        }

        Buffer *visibleInstances = m_visibleInstances[frame];
        Buffer *visibleDispatchArgs = m_visibleDispatchArgs[frame];

        auto makeBufferBarrier = [](Buffer *buffer,
                                    PeBarrierSync stageMask,
                                    PeBarrierAccess accessMask,
                                    uint64_t size)
        {
            BufferBarrierInfo barrier{};
            barrier.buffer = buffer;
            barrier.stageMask = stageMask;
            barrier.accessMask = accessMask;
            barrier.size = size;
            barrier.offset = 0;
            return barrier;
        };

        cmd->BufferBarrier(makeBufferBarrier(visibleDispatchArgs,
                                             PE_STAGE_CLEAR,
                                             PE_ACCESS_TRANSFER_WRITE,
                                             visibleDispatchArgs->Size()));
        cmd->FillBuffer(visibleDispatchArgs, 0, 16, 0);

        const PeBarrierAccess rw = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE;
        cmd->BufferBarriers({
            makeBufferBarrier(visibleDispatchArgs, PE_STAGE_COMPUTE_SHADER, rw, visibleDispatchArgs->Size()),
            makeBufferBarrier(visibleInstances, PE_STAGE_COMPUTE_SHADER, rw, visibleInstances->Size()),
            makeBufferBarrier(m_instanceBvhNodesBuffer, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_READ, m_instanceBvhNodesBuffer->Size()),
            makeBufferBarrier(m_instanceBvhOrderBuffer, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_READ, m_instanceBvhOrderBuffer->Size()),
        });

        const auto &sets = instanceBvhPassInfo->GetDescriptors(frame);
        Descriptor *set = sets[0];
        set->SetBuffer(0, m_instanceBvhNodesBuffer);
        set->SetBuffer(1, m_instanceBvhOrderBuffer);
        set->SetBuffer(2, visibleInstances);
        set->SetBuffer(3, visibleDispatchArgs);
        set->Update();

        struct PushConstants_InstanceBvhCull
        {
            uint32_t nodeCount = 0u;
            uint32_t maxVisibleInstances = 0u;
            uint32_t enableFrustumCulling = 0u;
            uint32_t unused = 0u;
            alignas(16) vec4 frustumPlanes[6]{};
        } bvhPc{};
        static_assert(sizeof(PushConstants_InstanceBvhCull) == 112,
                      "PushConstants_InstanceBvhCull must match InstanceBvhCullCS.hlsl");

        bvhPc.nodeCount = m_instanceBvh.GetNodeCount();
        bvhPc.maxVisibleInstances = m_meshIndirectCapacity;
        bvhPc.enableFrustumCulling = 1u;
        for (int i = 0; i < 6; ++i)
            bvhPc.frustumPlanes[i] = frustumPlanes[i];

        cmd->BindPipeline(*instanceBvhPassInfo);
        cmd->BindDescriptors(1, &set);
        cmd->SetConstants(bvhPc);
        cmd->PushConstants();
        cmd->Dispatch(64, 1, 1);

        auto recordComputeWrite = [](Buffer *buffer)
        {
            BufferTrackInfo &ti = buffer->GetTrackInfo();
            ti.stageMask = PE_STAGE_COMPUTE_SHADER;
            ti.accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;
        };
        recordComputeWrite(visibleInstances);
        recordComputeWrite(visibleDispatchArgs);

        cmd->BufferBarriers({
            makeBufferBarrier(visibleDispatchArgs,
                              PE_STAGE_DRAW_INDIRECT | PE_STAGE_COMPUTE_SHADER,
                              PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ,
                              visibleDispatchArgs->Size()),
            makeBufferBarrier(visibleInstances,
                              PE_STAGE_COMPUTE_SHADER,
                              PE_ACCESS_SHADER_READ,
                              visibleInstances->Size()),
        });

        return true;
    }

    void Scene::DispatchClusterBvhTraversal(CommandBuffer *cmd,
                                            uint32_t frame,
                                            const ClusterCullPipelines &clusterPipelines,
                                            Buffer *counters,
                                            Buffer *indirectOut0,
                                            Buffer *indirectOut1,
                                            Buffer *lodUbo,
                                            Image *hiZPyramid,
                                            Buffer *occlusionData,
                                            const PushConstants_ClusterCull &basePushConstants,
                                            Buffer *swQueue,
                                            Image *prevHiZPyramid,
                                            Buffer *prevOcclusionData,
                                            Buffer *meshConstantsOverride)
    {
        Buffer *meshConstants = meshConstantsOverride ? meshConstantsOverride : GetMeshConstants();
        Buffer *workQueue = m_clusterWorkQueue[frame];
        Buffer *indirectArgs = m_clusterIndirectArgs[frame];
        const uint64_t workQueueSize = workQueue->Size();
        const uint64_t indirectArgsSize = indirectArgs->Size();

        auto makeBufferBarrier = [](Buffer *buffer,
                                    PeBarrierSync stageMask,
                                    PeBarrierAccess accessMask,
                                    uint64_t size)
        {
            BufferBarrierInfo barrier{};
            barrier.buffer = buffer;
            barrier.stageMask = stageMask;
            barrier.accessMask = accessMask;
            barrier.size = size;
            barrier.offset = 0;
            return barrier;
        };

        auto recordComputeWrite = [](Buffer *buffer)
        {
            BufferTrackInfo &ti = buffer->GetTrackInfo();
            ti.stageMask = PE_STAGE_COMPUTE_SHADER;
            ti.accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;
        };

        // 1) Record Pass 0's compute write to workQueue.
        recordComputeWrite(workQueue);

        // 2) Breadth-first BVH level traversal.
        if (m_clusterBvhMaxDepth > 0)
        {
            const auto &traverseSets = clusterPipelines.traverse->GetDescriptors(frame);
            Descriptor *traverseSet = traverseSets[0];
            traverseSet->SetBuffer(0, meshConstants);
            traverseSet->SetBuffer(1, GetUniforms(frame));
            traverseSet->SetBuffer(2, m_clusterBvhBuffer);
            traverseSet->SetBuffer(3, workQueue);
            traverseSet->SetBuffer(4, lodUbo);
            if (hiZPyramid && traverseSet->HasBinding(5))
                traverseSet->SetImageView(5, hiZPyramid->GetSRV());
            if (occlusionData && traverseSet->HasBinding(6))
                traverseSet->SetBuffer(6, occlusionData);
            if (m_clusterPageTableBuffer && traverseSet->HasBinding(7))
                traverseSet->SetBuffer(7, m_clusterPageTableBuffer);
            if (traverseSet->HasBinding(8))
                traverseSet->SetBuffer(8, m_materialTable ? m_materialTable : m_buffer);
            if (traverseSet->HasBinding(9))
                traverseSet->SetBuffer(9, m_materialByteBuffer ? m_materialByteBuffer : m_buffer);
            traverseSet->Update();

            PushConstants_ClusterCull traversePc = basePushConstants;
            // ClusterBvhTraverseCS expands <= 64 input nodes and <= 512 level-1 nodes in LDS per pass,
            // guaranteeing >= 2 BVH levels of worst-case progress per indirect dispatch.
            const uint32_t maxPasses = (m_clusterBvhMaxDepth + 1u) / 2u;
            for (uint32_t level = 0; level < maxPasses; ++level)
            {
                const uint32_t pingPong = level & 1u;
                const uint32_t srcCtrlOffset = pingPong ? 16u : 0u;
                const uint32_t srcArgsOffset = srcCtrlOffset + 4u;

                cmd->BufferBarriers({
                    makeBufferBarrier(workQueue, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_READ, workQueueSize),
                    makeBufferBarrier(indirectArgs, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_WRITE, indirectArgsSize),
                });

                cmd->CopyBuffer(workQueue, indirectArgs, 12, srcArgsOffset, 0);

                cmd->BufferBarriers({
                    makeBufferBarrier(indirectArgs,
                                      PE_STAGE_DRAW_INDIRECT,
                                      PE_ACCESS_INDIRECT_COMMAND_READ,
                                      indirectArgsSize),
                    makeBufferBarrier(workQueue,
                                      PE_STAGE_COMPUTE_SHADER,
                                      PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                      workQueueSize),
                });

                cmd->BindPipeline(*clusterPipelines.traverse);
                cmd->BindDescriptors(1, &traverseSet);
                traversePc.pingPong = pingPong;
                cmd->SetConstants(traversePc);
                cmd->PushConstants();
                cmd->DispatchIndirect(indirectArgs, 0);

                recordComputeWrite(workQueue);

                if (level + 1u < maxPasses)
                {
                    // Synchronize the full workQueue before FillBuffer updates trackInfo on Vulkan.
                    cmd->BufferBarrier(makeBufferBarrier(workQueue,
                                                         PE_STAGE_CLEAR,
                                                         PE_ACCESS_TRANSFER_WRITE,
                                                         workQueueSize));
                    cmd->FillBuffer(workQueue, srcCtrlOffset, 16, 0);
                }
            }
        }

        // 3) Leaf cluster selection and indirect draw emission.
        cmd->BufferBarriers({
            makeBufferBarrier(workQueue, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_READ, workQueueSize),
            makeBufferBarrier(indirectArgs, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_WRITE, indirectArgsSize),
        });

        cmd->CopyBuffer(workQueue, indirectArgs, 12, 36, 0);

        const auto &emitSets = clusterPipelines.emit->GetDescriptors(frame);
        Descriptor *emitSet = emitSets[0];
        const PeBarrierAccess rw = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE;
        const bool trackPageRequests = m_clusterStreaming &&
                                       m_clusterStreaming->IsActive() &&
                                       frame < m_clusterPageRequests.size() &&
                                       m_clusterPageRequests[frame] &&
                                       emitSet->HasBinding(15);

        std::vector<BufferBarrierInfo> emitBarriers;
        emitBarriers.reserve(5 + (indirectOut1 ? 1 : 0) + (swQueue ? 1 : 0) + (trackPageRequests ? 1 : 0));
        emitBarriers.push_back(makeBufferBarrier(indirectArgs,
                                                 PE_STAGE_DRAW_INDIRECT,
                                                 PE_ACCESS_INDIRECT_COMMAND_READ,
                                                 indirectArgsSize));
        emitBarriers.push_back(makeBufferBarrier(workQueue, PE_STAGE_COMPUTE_SHADER, rw, workQueueSize));
        emitBarriers.push_back(makeBufferBarrier(counters, PE_STAGE_COMPUTE_SHADER, rw, counters->Size()));
        emitBarriers.push_back(makeBufferBarrier(indirectOut0, PE_STAGE_COMPUTE_SHADER, rw, indirectOut0->Size()));
        if (indirectOut1)
            emitBarriers.push_back(makeBufferBarrier(indirectOut1, PE_STAGE_COMPUTE_SHADER, rw, indirectOut1->Size()));
        if (swQueue)
            emitBarriers.push_back(makeBufferBarrier(swQueue, PE_STAGE_COMPUTE_SHADER, rw, swQueue->Size()));
        if (trackPageRequests)
        {
            emitBarriers.push_back(makeBufferBarrier(m_clusterPageRequests[frame],
                                                     PE_STAGE_COMPUTE_SHADER,
                                                     rw,
                                                     m_clusterPageRequests[frame]->Size()));
        }
        cmd->BufferBarriers(emitBarriers);

        emitSet->SetBuffer(0, m_indirectAll);
        emitSet->SetBuffer(1, meshConstants);
        emitSet->SetBuffer(2, GetUniforms(frame));
        emitSet->SetBuffer(3, m_clusterBvhBuffer);
        emitSet->SetBuffer(4, m_clusterBuffer);
        emitSet->SetBuffer(5, workQueue);
        emitSet->SetBuffer(6, lodUbo);
        emitSet->SetBuffer(7, counters);
        emitSet->SetBuffer(8, indirectOut0);
        if (indirectOut1 && emitSet->HasBinding(9))
            emitSet->SetBuffer(9, indirectOut1);
        if (hiZPyramid && emitSet->HasBinding(10))
            emitSet->SetImageView(10, hiZPyramid->GetSRV());
        if (occlusionData && emitSet->HasBinding(11))
            emitSet->SetBuffer(11, occlusionData);
        if (swQueue && emitSet->HasBinding(12))
            emitSet->SetBuffer(12, swQueue);
        if (m_clusterPageTableBuffer && emitSet->HasBinding(13))
            emitSet->SetBuffer(13, m_clusterPageTableBuffer);
        if (m_clusterPageRefsBuffer && emitSet->HasBinding(14))
            emitSet->SetBuffer(14, m_clusterPageRefsBuffer);
        if (frame < m_clusterPageRequests.size() && m_clusterPageRequests[frame] && emitSet->HasBinding(15))
            emitSet->SetBuffer(15, m_clusterPageRequests[frame]);
        if (prevHiZPyramid && emitSet->HasBinding(16))
            emitSet->SetImageView(16, prevHiZPyramid->GetSRV());
        if (prevOcclusionData && emitSet->HasBinding(17))
            emitSet->SetBuffer(17, prevOcclusionData);
        if (emitSet->HasBinding(18))
            emitSet->SetBuffer(18, m_materialTable ? m_materialTable : m_buffer);
        if (emitSet->HasBinding(19))
            emitSet->SetBuffer(19, m_materialByteBuffer ? m_materialByteBuffer : m_buffer);
        emitSet->Update();

        cmd->BindPipeline(*clusterPipelines.emit);
        cmd->BindDescriptors(1, &emitSet);

        PushConstants_ClusterCull emitPc = basePushConstants;
        emitPc.pingPong = 0u;
        cmd->SetConstants(emitPc);
        cmd->PushConstants();
        cmd->DispatchIndirect(indirectArgs, 0);

        recordComputeWrite(counters);
        recordComputeWrite(indirectOut0);
        if (indirectOut1)
            recordComputeWrite(indirectOut1);
        if (swQueue)
            recordComputeWrite(swQueue);
        recordComputeWrite(workQueue);

        if (trackPageRequests)
        {
            recordComputeWrite(m_clusterPageRequests[frame]);
            m_clusterPageRequestsDirty = true;
        }
    }

    void Scene::CopyClusterPageRequestsReadback(CommandBuffer *cmd)
    {
        if (!cmd || !m_clusterPageRequestsDirty || !m_clusterStreaming || !m_clusterStreaming->IsActive())
            return;

        m_clusterPageRequestsDirty = false;
        const uint32_t frame = RHII.GetFrameIndex();
        if (frame >= m_clusterPageRequests.size() || !m_clusterPageRequests[frame] ||
            frame >= m_clusterPageRequestsReadback.size() || !m_clusterPageRequestsReadback[frame])
        {
            return;
        }

        Buffer *reqBuf = m_clusterPageRequests[frame];
        Buffer *readbackBuf = m_clusterPageRequestsReadback[frame];
        const uint64_t copySize = std::min(reqBuf->Size(), readbackBuf->Size());

        BufferBarrierInfo srcRead{};
        srcRead.buffer = reqBuf;
        srcRead.stageMask = PE_STAGE_TRANSFER;
        srcRead.accessMask = PE_ACCESS_TRANSFER_READ;
        srcRead.size = reqBuf->Size();
        cmd->BufferBarrier(srcRead);

        cmd->CopyBuffer(reqBuf, readbackBuf, copySize, 0, 0);

        readbackBuf->GetTrackInfo().stageMask = PE_STAGE_TRANSFER;
        readbackBuf->GetTrackInfo().accessMask = PE_ACCESS_TRANSFER_WRITE;
        BufferBarrierInfo hostRead{};
        hostRead.buffer = readbackBuf;
        hostRead.stageMask = PE_STAGE_HOST;
        hostRead.accessMask = PE_ACCESS_MEMORY_READ;
        hostRead.size = copySize;
        hostRead.queueFamilyIndex = readbackBuf->GetTrackInfo().queueFamilyIndex;
        cmd->BufferBarrier(hostRead);

        BufferBarrierInfo reqResume{};
        reqResume.buffer = reqBuf;
        reqResume.stageMask = PE_STAGE_COMPUTE_SHADER;
        reqResume.accessMask = PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
        reqResume.size = reqBuf->Size();
        cmd->BufferBarrier(reqResume);

        if (frame < m_clusterPageRequestsRecorded.size())
            m_clusterPageRequestsRecorded[frame] = true;
    }

    void Scene::DispatchClusterSwRaster(CommandBuffer *cmd,
                                        PassInfo *swRasterPassInfo,
                                        PassInfo *swResolvePassInfo,
                                        Image *depthStencil,
                                        Image *visibility,
                                        Buffer *swQueue,
                                        bool clearSwVis,
                                        uint32_t phaseBit)
    {
        if (!cmd || !IsClusterSwRasterActive() || !swRasterPassInfo || !swResolvePassInfo ||
            !swQueue || !depthStencil || !visibility || !m_buffer)
        {
            return;
        }

        if (!swRasterPassInfo->pCompShader || !swResolvePassInfo->pFragShader)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        if (frame >= m_clusterSwIndirectArgs.size() || !m_clusterSwIndirectArgs[frame])
            return;

        const uint32_t width = depthStencil->GetWidth();
        const uint32_t height = depthStencil->GetHeight();
        if (width == 0 || height == 0)
            return;

        Buffer *prevSwVisBuffer = m_clusterSwVisBuffer;
        Buffer *swVisBuffer = EnsureClusterSwVisBuffer(width, height);
        if (!swVisBuffer)
            return;
        const bool swVisRecreated = swVisBuffer != prevSwVisBuffer;
        const size_t swVisBytes = swVisBuffer->Size();
        Buffer *indirectArgs = m_clusterSwIndirectArgs[frame];
        const uint64_t swQueueSize = swQueue->Size();
        const uint64_t indirectArgsSize = indirectArgs->Size();

        auto makeBufferBarrier = [](Buffer *buffer,
                                    PeBarrierSync stageMask,
                                    PeBarrierAccess accessMask,
                                    uint64_t size)
        {
            BufferBarrierInfo barrier{};
            barrier.buffer = buffer;
            barrier.stageMask = stageMask;
            barrier.accessMask = accessMask;
            barrier.size = size;
            barrier.offset = 0;
            return barrier;
        };

        // Step A: clear the 64-bit software visibility buffer at most once per frame (or on recreate) and barrier for compute UAV access.
        const uint64_t frameCounter = RHII.GetFrameCounter();
        const bool needClear = swVisRecreated || (clearSwVis && m_clusterSwVisClearedFrame != frameCounter);
        if (needClear)
        {
            cmd->FillBuffer(swVisBuffer, 0, swVisBytes, 0);
            m_clusterSwVisClearedFrame = frameCounter;
        }

        cmd->BufferBarrier(makeBufferBarrier(swVisBuffer,
                                             PE_STAGE_COMPUTE_SHADER,
                                             PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                             swVisBytes));

        // Step B: copy indirect dispatch args from swQueue[1..3] (byte offset 4) and transition buffers.
        cmd->BufferBarriers({
            makeBufferBarrier(swQueue, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_READ, swQueueSize),
            makeBufferBarrier(indirectArgs, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_WRITE, indirectArgsSize),
        });
        cmd->CopyBuffer(swQueue, indirectArgs, 12, 4, 0);
        std::vector<BufferBarrierInfo> swBarriers;
        swBarriers.reserve(6);
        swBarriers.push_back(makeBufferBarrier(indirectArgs, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, indirectArgsSize));
        swBarriers.push_back(makeBufferBarrier(swQueue, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_READ, swQueueSize));
        swBarriers.push_back(makeBufferBarrier(m_buffer, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_READ, m_buffer->Size()));
        if (m_clusterPositionBuffer)
            swBarriers.push_back(makeBufferBarrier(m_clusterPositionBuffer, PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER, PE_ACCESS_SHADER_READ, m_clusterPositionBuffer->Size()));
        if (m_clusterAttributeBuffer)
            swBarriers.push_back(makeBufferBarrier(m_clusterAttributeBuffer, PE_STAGE_COMPUTE_SHADER | PE_STAGE_ALL_GRAPHICS, PE_ACCESS_SHADER_READ, m_clusterAttributeBuffer->Size()));
        if (Buffer *deformed = GetOpenPBRSkinningBuffer(frame))
            swBarriers.push_back(makeBufferBarrier(deformed, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_READ, deformed->Size()));
        cmd->BufferBarriers(swBarriers);

        // Step C: software rasterize micro-triangles into the 64-bit visbuffer.
        const auto &rasterSets = swRasterPassInfo->GetDescriptors(frame);
        Descriptor *rasterSet = rasterSets[0];
        rasterSet->SetBuffer(0, m_buffer);
        rasterSet->SetBuffer(1, GetUniforms(frame));
        rasterSet->SetBuffer(2, GetMeshConstants());
        rasterSet->SetBuffer(3, swQueue);
        rasterSet->SetBuffer(4, swVisBuffer);
        if (rasterSet->HasBinding(5))
            rasterSet->SetBuffer(5, m_clusterPositionBuffer ? m_clusterPositionBuffer : m_buffer);
        if (rasterSet->HasBinding(6))
            rasterSet->SetBuffer(6, GetOpenPBRSkinningBinding(frame));
        if (rasterSet->HasBinding(7))
            rasterSet->SetBuffer(7, m_clusterAttributeBuffer ? m_clusterAttributeBuffer : m_buffer);
        if (rasterSet->HasBinding(8))
            rasterSet->SetBuffer(8, m_materialTable ? m_materialTable : m_buffer);
        if (rasterSet->HasBinding(9))
            rasterSet->SetBuffer(9, m_materialByteBuffer ? m_materialByteBuffer : m_buffer);
        if (rasterSet->HasBinding(10) && GetDefaultSampler())
            rasterSet->SetSampler(10, GetDefaultSampler());
        rasterSet->Update();

        struct SwRasterPushConstants
        {
            uint32_t positionsOffset;
            uint32_t viewportWidth;
            uint32_t viewportHeight;
            uint32_t queueCapacity;
            uint32_t phaseBit;
            uint32_t verticesOffset;
        } rasterPc{
            static_cast<uint32_t>(m_positionsOffset),
            width,
            height,
            m_clusterSwQueueCapacity,
            phaseBit,
            static_cast<uint32_t>(m_verticesOffset),
        };
        static_assert(sizeof(SwRasterPushConstants) == 24);

        cmd->BindPipeline(*swRasterPassInfo);
        cmd->BindDescriptors(static_cast<uint32_t>(rasterSets.size()), rasterSets.data());
        cmd->SetConstants(rasterPc);
        cmd->PushConstants();
        cmd->DispatchIndirect(indirectArgs, 0);

        {
            BufferTrackInfo &ti = swVisBuffer->GetTrackInfo();
            ti.stageMask = PE_STAGE_COMPUTE_SHADER;
            ti.accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;
        }

        // Step D: transition visbuffer, swQueue, and geometry buffer for SW resolve (VS reads swQueue[0], PS reads all).
        cmd->BufferBarriers({
            makeBufferBarrier(swVisBuffer, PE_STAGE_FRAGMENT_SHADER, PE_ACCESS_SHADER_READ, swVisBytes),
            makeBufferBarrier(swQueue,
                              PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER,
                              PE_ACCESS_SHADER_READ,
                              swQueueSize),
            makeBufferBarrier(m_buffer, PE_STAGE_FRAGMENT_SHADER, PE_ACCESS_SHADER_READ, m_buffer->Size()),
        });

        // Step E: resolve winning SW visbuffer pixels into visibility + depthStencil.
        const auto &resolveSets = swResolvePassInfo->GetDescriptors(frame);
        Descriptor *resolveSet = resolveSets[0];
        resolveSet->SetBuffer(0, m_buffer);
        resolveSet->SetBuffer(1, swQueue);
        resolveSet->SetBuffer(2, swVisBuffer);
        resolveSet->Update();

        Attachment attachments[2]{};
        attachments[0].image = visibility;
        attachments[0].loadOp = PE_LOAD_OP_LOAD;
        attachments[0].storeOp = PE_STORE_OP_STORE;
        attachments[1].image = depthStencil;
        attachments[1].loadOp = PE_LOAD_OP_LOAD;
        attachments[1].storeOp = PE_STORE_OP_STORE;

        struct SwResolvePushConstants
        {
            uint32_t width;
            uint32_t height;
            uint32_t queueCapacity;
            uint32_t phaseBit;
        } resolvePc{
            width,
            height,
            m_clusterSwQueueCapacity,
            phaseBit,
        };
        static_assert(sizeof(SwResolvePushConstants) == 16);

        cmd->BeginPass(2, attachments, "ClusterSwResolve");
        cmd->SetViewport(0.0f, 0.0f, depthStencil->GetWidth_f(), depthStencil->GetHeight_f());
        cmd->SetScissor(0, 0, width, height);
        cmd->BindPipeline(*swResolvePassInfo);
        cmd->SetConstants(resolvePc);
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();
    }

    void Scene::DispatchCulling(CommandBuffer *cmd, PassInfo *passInfo, PassInfo *sortPassInfo,
                                Image *hiZPyramid, Buffer *occlusionData,
                                const ClusterCullPipelines &clusterPipelines)
    {
        uint32_t frame = RHII.GetFrameIndex();
        const bool hasAlphaBlendMeshes = m_hasAlphaBlendMeshes;
        const bool mergeTransparent = hasAlphaBlendMeshes && m_hasTransmissionMeshes;
        const bool hasTransmissionMeshes = m_hasTransmissionMeshes && !mergeTransparent;
        const bool hasTransparentMeshes = hasAlphaBlendMeshes || hasTransmissionMeshes;
        const bool needsIndirectCountFallback = !RHII.GetCaps().indirectCount;
        const bool clusterActive = !Settings::Get<SceneSettings>().occlusion_culling &&
                                   IsClusterTraversalActive(frame, clusterPipelines);

        auto nextPow2 = [](uint32_t value)
        {
            uint32_t result = 1;
            while (result < value)
                result <<= 1;
            return result;
        };

        uint64_t indirectSize = static_cast<uint64_t>(m_indirectCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        uint64_t meshIndirectSize = static_cast<uint64_t>(m_meshIndirectCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        const bool clusterVisBuffer = SceneUsesClusterVisBuffer();
        const uint64_t opaqueSize = clusterVisBuffer ? meshIndirectSize : indirectSize;
        Buffer *hwSS = clusterVisBuffer ? m_indirectClusterHwSS[frame] : m_indirectOpaqueSS[frame];
        Buffer *hwDS = clusterVisBuffer ? m_indirectClusterHwDS[frame] : m_indirectOpaqueDS[frame];
        Buffer *swQueue = (frame < m_clusterSwQueue.size()) ? m_clusterSwQueue[frame] : nullptr;
        const uint32_t bucket2Count = m_alphaBlendMeshCount + (mergeTransparent ? m_transmissionMeshCount : 0u);
        const uint32_t alphaBlendSortCapacity = nextPow2(bucket2Count);
        const uint32_t transmissionSortCapacity = hasTransmissionMeshes ? nextPow2(m_transmissionMeshCount) : 0u;
        uint64_t indirectAllSize = m_indirectAll ? static_cast<uint64_t>(m_indirectAll->Size()) : 0ull;
        uint64_t alphaBlendIndirectSize = static_cast<uint64_t>(alphaBlendSortCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        uint64_t alphaBlendSortKeySize = static_cast<uint64_t>(alphaBlendSortCapacity) * sizeof(float);
        uint64_t transmissionIndirectSize = static_cast<uint64_t>(transmissionSortCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        uint64_t transmissionSortKeySize = static_cast<uint64_t>(transmissionSortCapacity) * sizeof(float);
        uint64_t alphaBlendIndirectAccessSize = needsIndirectCountFallback ? meshIndirectSize : alphaBlendIndirectSize;
        uint64_t transmissionIndirectAccessSize = needsIndirectCountFallback ? meshIndirectSize : transmissionIndirectSize;
        PE_PROFILE_COUNTER("Culling AlphaBlend Mesh Count", m_alphaBlendMeshCount);
        PE_PROFILE_COUNTER("Culling Transmission Mesh Count", m_transmissionMeshCount);
        PE_PROFILE_COUNTER("Culling AlphaBlend Sort Capacity", alphaBlendSortCapacity);
        PE_PROFILE_COUNTER("Culling Transmission Sort Capacity", transmissionSortCapacity);

        const uint64_t countersSize = 18 * sizeof(uint32_t);
        {
            PE_PROFILE_SCOPE("Culling Fill Buffers");
            cmd->FillBuffer(m_cullingCountersBuffers[frame], 0, countersSize, 0);
            if (clusterActive)
                PrepareClusterWorkQueue(cmd, frame);
            if (swQueue)
                PrepareClusterSwQueue(cmd, swQueue);
            if (needsIndirectCountFallback)
            {
                cmd->FillBuffer(m_indirectOpaqueSS[frame], 0, opaqueSize, 0);
                cmd->FillBuffer(m_indirectAlphaCutSS[frame], 0, meshIndirectSize, 0);
                cmd->FillBuffer(m_indirectOpaqueDS[frame], 0, opaqueSize, 0);
                cmd->FillBuffer(m_indirectAlphaCutDS[frame], 0, meshIndirectSize, 0);
                if (clusterVisBuffer && clusterActive)
                {
                    cmd->FillBuffer(hwSS, 0, hwSS->Size(), 0);
                    cmd->FillBuffer(hwDS, 0, hwDS->Size(), 0);
                }
                cmd->FillBuffer(m_indirectSelected[frame], 0, meshIndirectSize, 0);
                cmd->FillBuffer(m_indirectVoxels[frame], 0, meshIndirectSize, 0);
                cmd->FillBuffer(m_indirectTerrain[frame], 0, meshIndirectSize, 0);
            }
            if (hasAlphaBlendMeshes)
            {
                cmd->FillBuffer(m_indirectAlphaBlend[frame], 0, alphaBlendIndirectAccessSize, 0);
                cmd->FillBuffer(m_sortKeysAlphaBlend[frame], 0, alphaBlendSortKeySize, 0x7F7FFFFF);
            }
            if (hasTransmissionMeshes)
            {
                cmd->FillBuffer(m_indirectTransmission[frame], 0, transmissionIndirectAccessSize, 0);
                cmd->FillBuffer(m_sortKeysTransmission[frame], 0, transmissionSortKeySize, 0x7F7FFFFF);
            }
        }

        auto makeBufferBarrier = [](Buffer *buffer,
                                    PeBarrierSync stageMask,
                                    PeBarrierAccess accessMask,
                                    uint64_t size)
        {
            BufferBarrierInfo barrier{};
            barrier.buffer = buffer;
            barrier.stageMask = stageMask;
            barrier.accessMask = accessMask;
            barrier.size = size;
            barrier.offset = 0;
            return barrier;
        };

        {
            PE_PROFILE_SCOPE("Culling Compute Access Barriers");
            std::vector<BufferBarrierInfo> computeAccessBarriers;
            computeAccessBarriers.reserve(hasTransparentMeshes ? 15 : 11);
            if (m_indirectAll && indirectAllSize > 0)
            {
                computeAccessBarriers.push_back(makeBufferBarrier(m_indirectAll,
                                                                  PE_STAGE_COMPUTE_SHADER,
                                                                  PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ,
                                                                  indirectAllSize));
            }
            computeAccessBarriers.push_back(makeBufferBarrier(m_drawInstanceIds[frame],
                                                              PE_STAGE_COMPUTE_SHADER,
                                                              PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                              m_drawInstanceIds[frame]->Size()));
            computeAccessBarriers.push_back(makeBufferBarrier(m_cullingCountersBuffers[frame],
                                                              PE_STAGE_COMPUTE_SHADER,
                                                              PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                              countersSize));
            computeAccessBarriers.push_back(makeBufferBarrier(m_indirectOpaqueSS[frame],
                                                              PE_STAGE_COMPUTE_SHADER,
                                                              PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                              opaqueSize));
            computeAccessBarriers.push_back(makeBufferBarrier(m_indirectAlphaCutSS[frame],
                                                              PE_STAGE_COMPUTE_SHADER,
                                                              PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                              meshIndirectSize));
            computeAccessBarriers.push_back(makeBufferBarrier(m_indirectOpaqueDS[frame],
                                                              PE_STAGE_COMPUTE_SHADER,
                                                              PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                              opaqueSize));
            computeAccessBarriers.push_back(makeBufferBarrier(m_indirectAlphaCutDS[frame],
                                                              PE_STAGE_COMPUTE_SHADER,
                                                              PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                              meshIndirectSize));
            computeAccessBarriers.push_back(makeBufferBarrier(m_indirectSelected[frame],
                                                              PE_STAGE_COMPUTE_SHADER,
                                                              PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                              meshIndirectSize));
            computeAccessBarriers.push_back(makeBufferBarrier(m_indirectVoxels[frame],
                                                              PE_STAGE_COMPUTE_SHADER,
                                                              PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                              meshIndirectSize));
            computeAccessBarriers.push_back(makeBufferBarrier(m_indirectTerrain[frame],
                                                              PE_STAGE_COMPUTE_SHADER,
                                                              PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                              meshIndirectSize));
            if (clusterActive)
            {
                computeAccessBarriers.push_back(makeBufferBarrier(m_clusterWorkQueue[frame],
                                                                  PE_STAGE_COMPUTE_SHADER,
                                                                  PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                                  m_clusterWorkQueue[frame]->Size()));
                if (swQueue)
                {
                    computeAccessBarriers.push_back(makeBufferBarrier(swQueue,
                                                                      PE_STAGE_COMPUTE_SHADER,
                                                                      PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                                      swQueue->Size()));
                }
            }
            if (hasAlphaBlendMeshes)
            {
                computeAccessBarriers.push_back(makeBufferBarrier(m_indirectAlphaBlend[frame],
                                                                  PE_STAGE_COMPUTE_SHADER,
                                                                  PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                                  alphaBlendIndirectAccessSize));
                computeAccessBarriers.push_back(makeBufferBarrier(m_sortKeysAlphaBlend[frame],
                                                                  PE_STAGE_COMPUTE_SHADER,
                                                                  PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                                  alphaBlendSortKeySize));
            }
            if (hasTransmissionMeshes)
            {
                computeAccessBarriers.push_back(makeBufferBarrier(m_indirectTransmission[frame],
                                                                  PE_STAGE_COMPUTE_SHADER,
                                                                  PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                                  transmissionIndirectAccessSize));
                computeAccessBarriers.push_back(makeBufferBarrier(m_sortKeysTransmission[frame],
                                                                  PE_STAGE_COMPUTE_SHADER,
                                                                  PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE,
                                                                  transmissionSortKeySize));
            }
            cmd->BufferBarriers(computeAccessBarriers);
        }

        Camera *camera = m_cameras.empty() ? nullptr : m_cameras[0];
        const auto &settings = Settings::Get<SceneSettings>();
        const bool frustumCulling = settings.frustum_culling && camera;
        vec4 frustumPlanes[6]{};
        if (camera)
        {
            const auto &planes = camera->GetFrustumPlanes();
            for (int i = 0; i < 6; i++)
                frustumPlanes[i] = vec4(planes[i].normal[0], planes[i].normal[1], planes[i].normal[2], planes[i].d);
        }

        const bool useInstanceBvh = DispatchInstanceBvhCull(cmd,
                                                            frame,
                                                            clusterPipelines.instanceBvhCull,
                                                            frustumPlanes,
                                                            frustumCulling);

        {
            PE_PROFILE_SCOPE("Culling Bind Pipeline");
            cmd->BindPipeline(*passInfo);
        }

        Buffer *lodUbo = UpdateLodUniforms(frame);
        Descriptor *set = nullptr;
        {
            PE_PROFILE_SCOPE("Culling Descriptor Update");
            const auto &sets = passInfo->GetDescriptors(frame);
            set = sets[0];
            set->SetBuffer(0, m_indirectAll);
            set->SetBuffer(1, GetMeshConstants());
            set->SetBuffer(3, m_indirectOpaqueSS[frame]);
            set->SetBuffer(12, GetUniforms(frame));
            if (!SceneUsesWebProfile()) // the web variant writes every draw to binding 3 (spec decision 9)
            {
                set->SetBuffer(2, m_cullingCountersBuffers[frame]);
                set->SetBuffer(4, m_indirectAlphaCutSS[frame]);
                set->SetBuffer(5, m_indirectAlphaBlend[frame]);
                set->SetBuffer(6, m_indirectTransmission[frame]);
                set->SetBuffer(7, m_indirectSelected[frame]);
                set->SetBuffer(8, m_indirectOpaqueDS[frame]);
                set->SetBuffer(9, m_indirectAlphaCutDS[frame]);
                set->SetBuffer(10, m_sortKeysAlphaBlend[frame]);
                set->SetBuffer(11, m_sortKeysTransmission[frame]);
                set->SetBuffer(19, m_drawInstanceIds[frame]);
                if (set->HasBinding(20))
                    set->SetBuffer(20, m_clusterBvhBuffer);
                if (set->HasBinding(21) && frame < m_clusterWorkQueue.size() && m_clusterWorkQueue[frame])
                    set->SetBuffer(21, m_clusterWorkQueue[frame]);
                if (set->HasBinding(22))
                    set->SetBuffer(22, (frame < m_visibleInstances.size() && m_visibleInstances[frame]) ? m_visibleInstances[frame] : m_indirectAll);
                if (set->HasBinding(23))
                    set->SetBuffer(23, (frame < m_visibleDispatchArgs.size() && m_visibleDispatchArgs[frame]) ? m_visibleDispatchArgs[frame] : m_indirectAll);
            }

            if (set->HasBinding(17))
                set->SetBuffer(17, m_indirectVoxels[frame]);
            if (set->HasBinding(18))
                set->SetBuffer(18, m_indirectTerrain[frame]);
            // Occlusion variant (OcclusionCullingPass) binds the Hi-Z pyramid + params.
            // The frustum-only variant's shader has no such bindings, so this is skipped.
            if (hiZPyramid && occlusionData)
            {
                set->SetImageView(13, hiZPyramid->GetSRV());
                set->SetBuffer(14, occlusionData);
            }
            // LOD params (binding 16, present in every cull variant). Picks per-mesh LOD by camera distance.
            if (lodUbo && set->HasBinding(16))
                set->SetBuffer(16, lodUbo);
            set->Update();
        }

        {
            PE_PROFILE_SCOPE("Culling Bind Descriptors");
            cmd->BindDescriptors(1, &set);
        }

        struct PushConstants
        {
            uint32_t maxDrawCount;
            uint32_t enableFrustumCulling;
            float cameraPositionX;
            float cameraPositionY;
            float cameraPositionZ;
            uint32_t cullFlags; // Bits 0-3: voxel Hi-Z, cluster BVH, instance BVH, merged blend/transmission.
            alignas(16) vec4 frustumPlanes[6];
        } constants{};
        static_assert(offsetof(PushConstants, frustumPlanes) == 32, "PushConstants frustum planes must match std430 layout");
        static_assert(sizeof(PushConstants) == 128, "PushConstants must fill the Vulkan guaranteed push-constant budget");
        {
            PE_PROFILE_SCOPE("Culling Build Constants");
            constants.maxDrawCount = m_meshCount;

            constants.enableFrustumCulling = frustumCulling ? 1u : 0u;
            // bit 0 (VOXEL_HIZ): occlusion-test voxel emits against last frame's voxel pyramid.
            // bit 1: enable cluster BVH root enqueue only when this dispatch also runs traversal.
            // bit 2: read compacted frustum-visible slots from VisibleInstances.
            constants.cullFlags = ((hiZPyramid && occlusionData) ? 1u : 0u) |
                                  (clusterActive ? 2u : 0u) |
                                  (useInstanceBvh ? 4u : 0u) |
                                  (mergeTransparent ? 8u : 0u);
            if (camera)
            {
                vec3 camPos = camera->GetPosition();
                constants.cameraPositionX = camPos.x;
                constants.cameraPositionY = camPos.y;
                constants.cameraPositionZ = camPos.z;
                for (int i = 0; i < 6; i++)
                    constants.frustumPlanes[i] = frustumPlanes[i];
            }
        }

        {
            PE_PROFILE_SCOPE("Culling Push Constants");
            cmd->SetConstants(constants);
            cmd->PushConstants();
        }

        {
            PE_PROFILE_SCOPE("Culling Dispatch");
            if (useInstanceBvh)
            {
                cmd->DispatchIndirect(m_visibleDispatchArgs[frame], 4);
            }
            else
            {
                uint32_t groupCount = (m_meshCount + 63) / 64;
                cmd->Dispatch(std::min(groupCount, 65535u), (groupCount + 65534u) / 65535u, 1);
            }
        }

        // Record the compute writes so subsequent Buffer::Barrier calls emit
        // srcStage=Compute, srcAccess=ShaderWrite. Without this, the next barrier
        // inherits whatever trackInfo was left from the prior frame (or {None,None}
        // on first use) and the dispatch write is not in the src scope — readers
        // at DrawIndirect stage race with the cull shader.
        {
            PE_PROFILE_SCOPE("Culling Record Compute Writes");
            auto recordComputeWrite = [](Buffer *buffer)
            {
                BufferTrackInfo &ti = buffer->GetTrackInfo();
                ti.stageMask = PE_STAGE_COMPUTE_SHADER;
                ti.accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;
            };
            recordComputeWrite(m_drawInstanceIds[frame]);
            recordComputeWrite(m_cullingCountersBuffers[frame]);
            recordComputeWrite(m_indirectOpaqueSS[frame]);
            recordComputeWrite(m_indirectAlphaCutSS[frame]);
            recordComputeWrite(m_indirectOpaqueDS[frame]);
            recordComputeWrite(m_indirectAlphaCutDS[frame]);
            recordComputeWrite(m_indirectSelected[frame]);
            recordComputeWrite(m_indirectVoxels[frame]);
            recordComputeWrite(m_indirectTerrain[frame]);
            if (hasAlphaBlendMeshes)
            {
                recordComputeWrite(m_indirectAlphaBlend[frame]);
                recordComputeWrite(m_sortKeysAlphaBlend[frame]);
            }
            if (hasTransmissionMeshes)
            {
                recordComputeWrite(m_indirectTransmission[frame]);
                recordComputeWrite(m_sortKeysTransmission[frame]);
            }
        }

        if (clusterActive)
        {
            const PushConstants_ClusterCull clusterPc = MakeCameraClusterPushConstants(
                camera,
                constants.enableFrustumCulling,
                constants.frustumPlanes);
            DispatchClusterBvhTraversal(cmd,
                                        frame,
                                        clusterPipelines,
                                        m_cullingCountersBuffers[frame],
                                        hwSS,
                                        hwDS,
                                        lodUbo,
                                        nullptr,
                                        nullptr,
                                        clusterPc,
                                        swQueue);
        }

        auto makeComputeBarrier = [&](Buffer *buffer, uint64_t size)
        {
            return makeBufferBarrier(buffer,
                                     PE_STAGE_COMPUTE_SHADER,
                                     PE_ACCESS_SHADER_WRITE | PE_ACCESS_SHADER_READ,
                                     size);
        };

        // The web profile sorts transparent meshes on the CPU (BuildWebDraws): no compacted lists to sort.
        if (hasTransparentMeshes && sortPassInfo && !SceneUsesWebProfile())
        {
            {
                PE_PROFILE_SCOPE("Culling Sort Prep Barriers");
                std::vector<BufferBarrierInfo> sortPrepBarriers;
                sortPrepBarriers.reserve(4);
                if (hasAlphaBlendMeshes)
                {
                    sortPrepBarriers.push_back(makeComputeBarrier(m_indirectAlphaBlend[frame], alphaBlendIndirectAccessSize));
                    sortPrepBarriers.push_back(makeComputeBarrier(m_sortKeysAlphaBlend[frame], alphaBlendSortKeySize));
                }
                if (hasTransmissionMeshes)
                {
                    sortPrepBarriers.push_back(makeComputeBarrier(m_indirectTransmission[frame], transmissionIndirectAccessSize));
                    sortPrepBarriers.push_back(makeComputeBarrier(m_sortKeysTransmission[frame], transmissionSortKeySize));
                }
                if (!sortPrepBarriers.empty())
                    cmd->BufferBarriers(sortPrepBarriers);
            }

            auto dispatchBitonicSort = [&](Buffer *indirectBuffer,
                                           Buffer *sortKeyBuffer,
                                           uint32_t n,
                                           uint64_t indirectBarrierSize,
                                           uint64_t sortKeyBarrierSize)
            {
                if (m_meshCount < 2 || n < 2)
                    return;

                {
                    PE_PROFILE_SCOPE("Culling Sort Bind Pipeline");
                    cmd->BindPipeline(*sortPassInfo);
                }

                Descriptor *sortSet = nullptr;
                {
                    PE_PROFILE_SCOPE("Culling Sort Descriptor Update");
                    const auto &sortSets = sortPassInfo->GetDescriptors(frame);
                    sortSet = sortSets[0];
                    sortSet->SetBuffer(0, sortKeyBuffer);
                    sortSet->SetBuffer(1, indirectBuffer);
                    sortSet->Update();
                }
                {
                    PE_PROFILE_SCOPE("Culling Sort Bind Descriptors");
                    cmd->BindDescriptors(1, &sortSet);
                }

                struct SortPushConstants
                {
                    uint32_t count;
                    uint32_t blockSize;
                    uint32_t subBlockSize;
                } sortConstants{};
                sortConstants.count = n;

                uint32_t numGroups = (n / 2 + 63) / 64;
                std::vector<BufferBarrierInfo> dispatchBarriers;
                dispatchBarriers.reserve(2);
                for (uint32_t blockSize = 2; blockSize <= n; blockSize <<= 1)
                {
                    for (uint32_t subBlockSize = blockSize; subBlockSize >= 2; subBlockSize >>= 1)
                    {
                        sortConstants.blockSize = blockSize;
                        sortConstants.subBlockSize = subBlockSize;
                        {
                            PE_PROFILE_SCOPE("Culling Sort Dispatch Step");
                            cmd->SetConstants(sortConstants);
                            cmd->PushConstants();
                            cmd->Dispatch(numGroups, 1, 1);
                        }

                        {
                            PE_PROFILE_SCOPE("Culling Sort Step Barriers");
                            dispatchBarriers.clear();
                            dispatchBarriers.push_back(makeComputeBarrier(sortKeyBuffer, sortKeyBarrierSize));
                            dispatchBarriers.push_back(makeComputeBarrier(indirectBuffer, indirectBarrierSize));
                            cmd->BufferBarriers(dispatchBarriers);
                        }
                    }
                }
            };

            if (hasAlphaBlendMeshes)
            {
                PE_PROFILE_SCOPE("Culling Sort AlphaBlend");
                dispatchBitonicSort(m_indirectAlphaBlend[frame],
                                    m_sortKeysAlphaBlend[frame],
                                    alphaBlendSortCapacity,
                                    alphaBlendIndirectAccessSize,
                                    alphaBlendSortKeySize);
            }
            if (hasTransmissionMeshes)
            {
                PE_PROFILE_SCOPE("Culling Sort Transmission");
                dispatchBitonicSort(m_indirectTransmission[frame],
                                    m_sortKeysTransmission[frame],
                                    transmissionSortCapacity,
                                    transmissionIndirectAccessSize,
                                    transmissionSortKeySize);
            }
        }

        {
            PE_PROFILE_SCOPE("Culling Final Indirect Barriers");
            std::vector<BufferBarrierInfo> indirectBarriers;
            indirectBarriers.reserve((hasTransparentMeshes ? 9 : 7) + ((clusterVisBuffer && clusterActive) ? 2 : 0));
            auto addIndirectBarrier = [&](Buffer *buffer, uint64_t size)
            {
                indirectBarriers.push_back(makeBufferBarrier(buffer,
                                                             PE_STAGE_DRAW_INDIRECT,
                                                             PE_ACCESS_INDIRECT_COMMAND_READ,
                                                             size));
            };
            addIndirectBarrier(m_indirectOpaqueSS[frame], opaqueSize);
            addIndirectBarrier(m_indirectAlphaCutSS[frame], meshIndirectSize);
            addIndirectBarrier(m_indirectOpaqueDS[frame], opaqueSize);
            addIndirectBarrier(m_indirectAlphaCutDS[frame], meshIndirectSize);
            if (clusterVisBuffer && clusterActive)
            {
                const PeBarrierSync hwClusterStage = PE_STAGE_DRAW_INDIRECT | PE_STAGE_ALL_GRAPHICS;
                const PeAccessFlags hwClusterAccess = PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ;
                indirectBarriers.push_back(makeBufferBarrier(hwSS, hwClusterStage, hwClusterAccess, hwSS->Size()));
                indirectBarriers.push_back(makeBufferBarrier(hwDS, hwClusterStage, hwClusterAccess, hwDS->Size()));
            }
            if (hasAlphaBlendMeshes)
                addIndirectBarrier(m_indirectAlphaBlend[frame], meshIndirectSize);
            if (hasTransmissionMeshes)
                addIndirectBarrier(m_indirectTransmission[frame], meshIndirectSize);
            addIndirectBarrier(m_indirectSelected[frame], meshIndirectSize);
            addIndirectBarrier(m_indirectVoxels[frame], meshIndirectSize);
            addIndirectBarrier(m_indirectTerrain[frame], meshIndirectSize);
            indirectBarriers.push_back(makeBufferBarrier(m_cullingCountersBuffers[frame],
                                                         PE_STAGE_DRAW_INDIRECT | PE_STAGE_ALL_GRAPHICS,
                                                         PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ,
                                                         countersSize));
            cmd->BufferBarriers(indirectBarriers);
        }
        cmd->BufferBarrier(makeBufferBarrier(m_drawInstanceIds[frame],
                                             PE_STAGE_VERTEX_INPUT,
                                             PE_ACCESS_VERTEX_ATTRIBUTE_READ,
                                             m_drawInstanceIds[frame]->Size()));
    }

    // The bucket (counter index) CullingCS gives a standard mesh, or UINT32_MAX for meshes other draws own.
    static uint32_t WebDrawBucket(const Mesh &mesh)
    {
        const bool doubleSided = mesh.material && mesh.material->doubleSided;
        if (mesh.material && mesh.material->terrain)
            return UINT32_MAX;

        switch (mesh.renderType)
        {
        case RenderType::Opaque:
            return doubleSided ? 5u : 0u;
        case RenderType::AlphaCut:
            return doubleSided ? 6u : 1u;
        case RenderType::AlphaBlend:
            return 2u;
        case RenderType::Transmission:
            return 3u;
        default:
            return UINT32_MAX;
        }
    }

    void Scene::BuildWebDraws()
    {
        const uint32_t frame = RHII.GetFrameCounter();
        if (frame == m_webDrawsFrame)
            return;

        m_webDrawsFrame = frame;
        for (size_t bucket = 0; bucket < m_webDraws.size(); bucket++)
        {
            if (bucket != 4) // UpdateMeshSelectionFlags owns the selection mask list.
                m_webDraws[bucket].clear();
        }

        // ponytail: terrain has its own pipeline and cull bucket, which the web profile does not draw yet; per-mesh
        // draws for it, like DrawWebVoxels, are the upgrade.
        static bool warned = false;
        if (!warned && HasTerrain())
            PE_WARN("[Scene] the web profile does not draw terrain yet");
        warned = warned || HasTerrain();

        const Camera *camera = m_cameras.empty() ? nullptr : GetActiveCamera();
        const vec3 position = camera ? camera->GetPosition() : vec3(0.f);
        const bool orthographic = camera && camera->IsOrthographic();
        const vec3 forward = orthographic ? camera->GetFront() : vec3(0.f);

        for (uint32_t i = 0; i < GetNodeCount(); i++)
        {
            const NodeRuntime &node = m_nodeRuntime[i];
            if (node.gpuData.renderVisible == 0u) // hidden nodes, such as pooled ones, cost no draw
                continue;

            const auto &refs = m_nodeComponentCache[i].meshRefs->meshRefs;
            const size_t count = std::min(refs.size(), node.meshRefIndirect.size());
            for (size_t ref = 0; ref < count; ref++)
            {
                const uint32_t slot = node.meshRefIndirect[ref];
                if (slot == UINT32_MAX)
                    continue;

                const Mesh &mesh = m_meshes[refs[ref]];
                const uint32_t bucket = WebDrawBucket(mesh);
                if (bucket == UINT32_MAX)
                    continue;

                const AABB box = TransformAabb(mesh.boundingBox, node.gpuData.worldMatrix);
                const vec3 offset = (box.min + box.max) * 0.5f - position;
                const float distance = orthographic ? glm::dot(offset, forward) : glm::length(offset);
                m_webDraws[bucket].push_back({slot, m_meshRuntimes[refs[ref]].materialSet, distance});
            }
        }

        // Back to front, as the GPU sort keys ordered them.
        for (const uint32_t bucket : {2u, 3u})
        {
            auto farther = [](const WebDraw &a, const WebDraw &b)
            {
                return a.distance > b.distance;
            };
            std::sort(m_webDraws[bucket].begin(), m_webDraws[bucket].end(), farther);
        }
    }

    void Scene::DrawBucket(CommandBuffer *cmd, Buffer *indirect, Buffer *counters, uint32_t bucket, uint32_t maxDrawCount)
    {
        if (!SceneUsesWebProfile())
        {
            cmd->DrawIndexedIndirectCount(indirect, 0, counters, bucket * sizeof(uint32_t), maxDrawCount);
            return;
        }

        // CullingCS wrote each mesh's draw at its slot; a culled mesh's draw has zero instances.
        BuildWebDraws();
        Buffer *draws = m_indirectOpaqueSS[RHII.GetFrameIndex()];
        auto submit = [&](const WebDraw &draw)
        {
            if (bucket != 4) // The selection mask has no material descriptor set.
            {
                Descriptor *sets[3] = {nullptr, nullptr, draw.materialSet};
                cmd->BindDescriptors(3, sets);
            }
            cmd->DrawIndexedIndirect(draws, static_cast<size_t>(draw.slot) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, 1);
        };

        // Keep transmission separate for tinted shadows; merge only at GBuffer submission.
        const auto &primary = m_webDraws[bucket];
        if (bucket == 2 && m_hasTransmissionMeshes)
        {
            const auto &glass = m_webDraws[3];
            auto next = glass.begin();
            for (const WebDraw &draw : primary)
            {
                while (next != glass.end() && next->distance > draw.distance)
                    submit(*next++);

                submit(draw);
            }

            while (next != glass.end())
                submit(*next++);

            return;
        }

        for (const WebDraw &draw : primary)
            submit(draw);
    }

    void Scene::DrawWebShadowCasters(CommandBuffer *cmd, bool tints)
    {
        // Submit alpha blends to both passes; PeCastsTint selects exactly one in the vertex shader.
        static constexpr uint32_t kCasterBuckets[] = {0u, 1u, 2u, 5u, 6u};
        static constexpr uint32_t kTintBuckets[] = {2u, 3u};

        BuildWebDraws();
        Buffer *draws = m_shadowIndirectRegular[RHII.GetFrameIndex()];
        const std::span<const uint32_t> buckets = tints ? std::span<const uint32_t>(kTintBuckets)
                                                        : std::span<const uint32_t>(kCasterBuckets);
        for (const uint32_t bucket : buckets)
        {
            for (const WebDraw &draw : m_webDraws[bucket])
                cmd->DrawIndexedIndirect(draws, static_cast<size_t>(draw.slot) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, 1);
        }
    }

    void Scene::DrawWebVoxels(CommandBuffer *cmd, Buffer *slotDraws)
    {
        // The cull wrote every slot's draw, voxel sections included; a culled section's draw has zero instances.
        // Water sections are left to the transparent pass.
        // ponytail: one draw call per section; merge neighbouring slots into multi-draws if a world's count hurts.
        for (size_t i = 0; i < m_arenaSlots.size(); ++i)
        {
            const ArenaSlot &section = m_arenaSlots[i];
            if (section.indexCount == 0 || section.transparent)
                continue;

            cmd->DrawIndexedIndirect(slotDraws, (m_arenaSlotBase + i) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE, 1);
        }
    }

    void Scene::DispatchCullingPhase(CommandBuffer *cmd, PassInfo *passInfo, CullPhase phase,
                                     Image *hiZPyramid, Buffer *occlusionData,
                                     const ClusterCullPipelines &clusterPipelines,
                                     Image *prevHiZPyramid, Buffer *prevOcclusionData)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        const bool phase1 = (phase == CullPhase::Phase1);
        const bool needsIndirectCountFallback = !RHII.GetCaps().indirectCount;
        const bool clusterActive = IsClusterTraversalActive(frame, clusterPipelines);
        const uint64_t indirectSize = static_cast<uint64_t>(m_indirectCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        const uint64_t meshIndirectSize = static_cast<uint64_t>(m_meshIndirectCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        const bool clusterVisBuffer = SceneUsesClusterVisBuffer();
        const uint64_t opaqueSize = clusterVisBuffer ? meshIndirectSize : indirectSize;
        const uint64_t indirectAllSize = m_indirectAll ? static_cast<uint64_t>(m_indirectAll->Size()) : 0ull;
        const uint64_t countersSize = 18 * sizeof(uint32_t);
        const uint64_t visibilitySize = static_cast<uint64_t>(m_meshIndirectCapacity) * sizeof(uint32_t);

        // Output set: phase 1 -> A (last-frame-visible), phase 2 -> B (newly-disoccluded). Opaque only.
        Buffer *counters = phase1 ? m_occCountersA[frame] : m_occCountersB[frame];
        Buffer *opaqueSS = phase1 ? m_occOpaqueSSA[frame] : m_occOpaqueSSB[frame];
        Buffer *alphaCutSS = phase1 ? m_occAlphaCutSSA[frame] : m_occAlphaCutSSB[frame];
        Buffer *opaqueDS = phase1 ? m_occOpaqueDSA[frame] : m_occOpaqueDSB[frame];
        Buffer *alphaCutDS = phase1 ? m_occAlphaCutDSA[frame] : m_occAlphaCutDSB[frame];
        Buffer *hwSS = clusterVisBuffer ? (phase1 ? m_occClusterHwSSA[frame] : m_occClusterHwSSB[frame]) : opaqueSS;
        Buffer *hwDS = clusterVisBuffer ? (phase1 ? m_occClusterHwDSA[frame] : m_occClusterHwDSB[frame]) : opaqueDS;
        Buffer *swQueue = phase1
                              ? ((frame < m_clusterSwQueueA.size()) ? m_clusterSwQueueA[frame] : nullptr)
                              : ((frame < m_clusterSwQueueB.size()) ? m_clusterSwQueueB[frame] : nullptr);

        auto makeBufferBarrier = [](Buffer *buffer, PeBarrierSync stageMask, PeBarrierAccess accessMask, uint64_t size)
        {
            BufferBarrierInfo b{};
            b.buffer = buffer;
            b.stageMask = stageMask;
            b.accessMask = accessMask;
            b.size = size;
            b.offset = 0;
            return b;
        };

        {
            PE_PROFILE_SCOPE("OccCull Fill Buffers");
            cmd->FillBuffer(counters, 0, countersSize, 0);
            if (clusterActive)
                PrepareClusterWorkQueue(cmd, frame);
            if (swQueue)
                PrepareClusterSwQueue(cmd, swQueue);
            if (needsIndirectCountFallback)
            {
                cmd->FillBuffer(opaqueSS, 0, opaqueSize, 0);
                cmd->FillBuffer(alphaCutSS, 0, meshIndirectSize, 0);
                cmd->FillBuffer(opaqueDS, 0, opaqueSize, 0);
                cmd->FillBuffer(alphaCutDS, 0, meshIndirectSize, 0);
                if (clusterVisBuffer && clusterActive)
                {
                    cmd->FillBuffer(hwSS, 0, hwSS->Size(), 0);
                    cmd->FillBuffer(hwDS, 0, hwDS->Size(), 0);
                }
            }
        }

        {
            PE_PROFILE_SCOPE("OccCull Compute Access Barriers");
            const PeBarrierAccess rw = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE;
            std::vector<BufferBarrierInfo> barriers;
            barriers.reserve(10);
            if (m_indirectAll && indirectAllSize > 0)
            {
                barriers.push_back(makeBufferBarrier(m_indirectAll,
                                                     PE_STAGE_COMPUTE_SHADER,
                                                     PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ,
                                                     indirectAllSize));
            }
            barriers.push_back(makeBufferBarrier(m_drawInstanceIds[frame], PE_STAGE_COMPUTE_SHADER, rw, m_drawInstanceIds[frame]->Size()));
            barriers.push_back(makeBufferBarrier(counters, PE_STAGE_COMPUTE_SHADER, rw, countersSize));
            barriers.push_back(makeBufferBarrier(opaqueSS, PE_STAGE_COMPUTE_SHADER, rw, opaqueSize));
            barriers.push_back(makeBufferBarrier(alphaCutSS, PE_STAGE_COMPUTE_SHADER, rw, meshIndirectSize));
            barriers.push_back(makeBufferBarrier(opaqueDS, PE_STAGE_COMPUTE_SHADER, rw, opaqueSize));
            barriers.push_back(makeBufferBarrier(alphaCutDS, PE_STAGE_COMPUTE_SHADER, rw, meshIndirectSize));
            barriers.push_back(makeBufferBarrier(m_visibility, PE_STAGE_COMPUTE_SHADER, rw, visibilitySize));
            if (clusterActive)
            {
                barriers.push_back(makeBufferBarrier(m_clusterWorkQueue[frame], PE_STAGE_COMPUTE_SHADER, rw, m_clusterWorkQueue[frame]->Size()));
                if (swQueue)
                    barriers.push_back(makeBufferBarrier(swQueue, PE_STAGE_COMPUTE_SHADER, rw, swQueue->Size()));
            }
            cmd->BufferBarriers(barriers);
        }

        Camera *camera = m_cameras.empty() ? nullptr : m_cameras[0];
        const auto &settings = Settings::Get<SceneSettings>();
        const bool frustumCulling = settings.frustum_culling && camera;
        vec4 frustumPlanes[6]{};
        if (camera)
        {
            const auto &planes = camera->GetFrustumPlanes();
            for (int i = 0; i < 6; i++)
                frustumPlanes[i] = vec4(planes[i].normal[0], planes[i].normal[1], planes[i].normal[2], planes[i].d);
        }

        const bool useInstanceBvh = DispatchInstanceBvhCull(cmd,
                                                            frame,
                                                            clusterPipelines.instanceBvhCull,
                                                            frustumPlanes,
                                                            frustumCulling);

        {
            PE_PROFILE_SCOPE("OccCull Bind Pipeline");
            cmd->BindPipeline(*passInfo);
        }

        Buffer *lodUbo = UpdateLodUniforms(frame);
        Descriptor *set = nullptr;
        {
            PE_PROFILE_SCOPE("OccCull Descriptor Update");
            const auto &sets = passInfo->GetDescriptors(frame);
            set = sets[0];
            // The PHASE1/PHASE2 cull variants never touch the transparent/selected/sort-key buffers,
            // so reflection strips those bindings from the variant's layout (DXIL does on DX12; SPIR-V
            // may keep them). Bind only declared slots: SetBuffer on a missing binding logs a per-frame
            // "[Descriptor] Binding N not found" warning (GetBindingIndex), which on DX12 spammed the log
            // and made the frame CPU-bound. HasBinding does not warn.
            auto bind = [&](uint32_t b, Buffer *buf)
            {
                if (set->HasBinding(b))
                    set->SetBuffer(b, buf);
            };
            bind(0, m_indirectAll);
            bind(20, m_clusterBvhBuffer);
            if (frame < m_clusterWorkQueue.size() && m_clusterWorkQueue[frame])
                bind(21, m_clusterWorkQueue[frame]);
            bind(22, (frame < m_visibleInstances.size() && m_visibleInstances[frame]) ? m_visibleInstances[frame] : m_indirectAll);
            bind(23, (frame < m_visibleDispatchArgs.size() && m_visibleDispatchArgs[frame]) ? m_visibleDispatchArgs[frame] : m_indirectAll);
            bind(1, GetMeshConstants());
            bind(2, counters);
            bind(3, opaqueSS);
            bind(4, alphaCutSS);
            bind(5, m_indirectAlphaBlend[frame]);
            bind(6, m_indirectTransmission[frame]);
            bind(7, m_indirectSelected[frame]);
            bind(8, opaqueDS);
            bind(9, alphaCutDS);
            bind(10, m_sortKeysAlphaBlend[frame]);
            bind(11, m_sortKeysTransmission[frame]);
            bind(12, GetUniforms(frame));
            bind(19, m_drawInstanceIds[frame]);
            if (hiZPyramid && occlusionData) // phase 2 (HIZ_OCCLUSION variant)
            {
                if (set->HasBinding(13))
                    set->SetImageView(13, hiZPyramid->GetSRV());
                bind(14, occlusionData);
            }
            bind(15, m_visibility);
            bind(16, lodUbo); // LOD params (present in every cull variant)
            set->Update();
        }

        {
            PE_PROFILE_SCOPE("OccCull Bind Descriptors");
            cmd->BindDescriptors(1, &set);
        }

        struct PushConstants
        {
            uint32_t maxDrawCount;
            uint32_t enableFrustumCulling;
            float cameraPositionX;
            float cameraPositionY;
            float cameraPositionZ;
            uint32_t cullFlags; // bit 0: VOXEL_HIZ (unused in PHASE1/2); bit 1: cluster BVH traversal active; bit 2: instance BVH visible list
            alignas(16) vec4 frustumPlanes[6];
        } constants{};
        static_assert(sizeof(PushConstants) == 128, "PushConstants must match CullingCS.hlsl");
        {
            PE_PROFILE_SCOPE("OccCull Build Constants");
            constants.maxDrawCount = m_meshCount;
            constants.enableFrustumCulling = frustumCulling ? 1u : 0u;
            // bit 0 unused by PHASE1/2; bit 1 gates cluster BVH root enqueue on this dispatch's pipelines;
            // bit 2 reads compacted frustum-visible slots from VisibleInstances.
            constants.cullFlags = ((hiZPyramid && occlusionData) ? 1u : 0u) |
                                  (clusterActive ? 2u : 0u) |
                                  (useInstanceBvh ? 4u : 0u);
            if (camera)
            {
                vec3 camPos = camera->GetPosition();
                constants.cameraPositionX = camPos.x;
                constants.cameraPositionY = camPos.y;
                constants.cameraPositionZ = camPos.z;
                for (int i = 0; i < 6; i++)
                    constants.frustumPlanes[i] = frustumPlanes[i];
            }
        }

        {
            PE_PROFILE_SCOPE("OccCull Push Constants");
            cmd->SetConstants(constants);
            cmd->PushConstants();
        }

        {
            PE_PROFILE_SCOPE("OccCull Dispatch");
            if (useInstanceBvh)
            {
                cmd->DispatchIndirect(m_visibleDispatchArgs[frame], 4);
            }
            else
            {
                const uint32_t groups = (m_meshCount + 63) / 64;
                cmd->Dispatch(std::min(groups, 65535u), (groups + 65534u) / 65535u, 1);
            }
        }

        {
            PE_PROFILE_SCOPE("OccCull Record Compute Writes");
            auto recordComputeWrite = [](Buffer *buffer)
            {
                BufferTrackInfo &ti = buffer->GetTrackInfo();
                ti.stageMask = PE_STAGE_COMPUTE_SHADER;
                ti.accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;
            };
            recordComputeWrite(m_drawInstanceIds[frame]);
            recordComputeWrite(counters);
            recordComputeWrite(opaqueSS);
            recordComputeWrite(alphaCutSS);
            recordComputeWrite(opaqueDS);
            recordComputeWrite(alphaCutDS);
            if (!phase1) // phase 2 rewrote the visibility flags for next frame's phase 1
                recordComputeWrite(m_visibility);
        }

        if (clusterActive)
        {
            const PushConstants_ClusterCull clusterPc = MakeCameraClusterPushConstants(
                camera,
                constants.enableFrustumCulling,
                constants.frustumPlanes);
            DispatchClusterBvhTraversal(cmd,
                                        frame,
                                        clusterPipelines,
                                        counters,
                                        hwSS,
                                        hwDS,
                                        lodUbo,
                                        hiZPyramid,
                                        occlusionData,
                                        clusterPc,
                                        swQueue,
                                        phase1 ? nullptr : prevHiZPyramid,
                                        phase1 ? nullptr : prevOcclusionData);
        }

        {
            PE_PROFILE_SCOPE("OccCull Final Indirect Barriers");
            std::vector<BufferBarrierInfo> barriers;
            barriers.reserve((clusterVisBuffer && clusterActive) ? 8 : 6);
            barriers.push_back(makeBufferBarrier(m_drawInstanceIds[frame],
                                                 PE_STAGE_VERTEX_INPUT,
                                                 PE_ACCESS_VERTEX_ATTRIBUTE_READ,
                                                 m_drawInstanceIds[frame]->Size()));
            auto addDrawBarrier = [&](Buffer *b, uint64_t size)
            {
                barriers.push_back(makeBufferBarrier(b, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, size));
            };
            addDrawBarrier(opaqueSS, opaqueSize);
            addDrawBarrier(alphaCutSS, meshIndirectSize);
            addDrawBarrier(opaqueDS, opaqueSize);
            addDrawBarrier(alphaCutDS, meshIndirectSize);
            if (clusterVisBuffer && clusterActive)
            {
                const PeBarrierSync hwClusterStage = PE_STAGE_DRAW_INDIRECT | PE_STAGE_ALL_GRAPHICS;
                const PeAccessFlags hwClusterAccess = PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ;
                barriers.push_back(makeBufferBarrier(hwSS, hwClusterStage, hwClusterAccess, hwSS->Size()));
                barriers.push_back(makeBufferBarrier(hwDS, hwClusterStage, hwClusterAccess, hwDS->Size()));
            }
            barriers.push_back(makeBufferBarrier(counters,
                                                 PE_STAGE_DRAW_INDIRECT | PE_STAGE_ALL_GRAPHICS,
                                                 PE_ACCESS_INDIRECT_COMMAND_READ | PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ,
                                                 countersSize));
            cmd->BufferBarriers(barriers);
        }
    }

    void Scene::DispatchShadowCull(CommandBuffer *cmd, PassInfo *passInfo, const vec4 frustumPlanes[6], bool generatedMasks,
                                   float texelSizeWorld, const ClusterCullPipelines &clusterPipelines,
                                   bool cameraIndependentLod, Buffer *meshConstantsOverride)
    {
        if (!passInfo || !m_indirectAll || m_meshCount == 0)
            return;

        Buffer *meshConstants = meshConstantsOverride ? meshConstantsOverride : GetMeshConstants();

        const uint32_t frame = RHII.GetFrameIndex();
        const bool needsIndirectCountFallback = !RHII.GetCaps().indirectCount;
        const auto &settings = Settings::Get<SceneSettings>();
        const float shadowLodBias = settings.shadow_lod_bias;
        const bool clusterActive = IsClusterTraversalActive(frame, clusterPipelines) &&
                                   texelSizeWorld > 0.f &&
                                   shadowLodBias > 0.f;
        const uint64_t indirectSize = static_cast<uint64_t>(m_indirectCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        const uint64_t meshIndirectSize = static_cast<uint64_t>(m_meshIndirectCapacity) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        const uint64_t indirectAllSize = static_cast<uint64_t>(m_indirectAll->Size());
        const uint64_t countersSize = 5 * sizeof(uint32_t); // ShadowCullCS's Counters

        auto makeBufferBarrier = [](Buffer *buffer, PeBarrierSync stageMask, PeBarrierAccess accessMask, uint64_t size)
        {
            BufferBarrierInfo barrier{};
            barrier.buffer = buffer;
            barrier.stageMask = stageMask;
            barrier.accessMask = accessMask;
            barrier.size = size;
            barrier.offset = 0;
            return barrier;
        };

        {
            PE_PROFILE_SCOPE("ShadowCull Fill Buffers");
            cmd->FillBuffer(m_shadowCullCounters[frame], 0, countersSize, 0);
            if (clusterActive)
                PrepareClusterWorkQueue(cmd, frame);
            if (needsIndirectCountFallback)
            {
                cmd->FillBuffer(m_shadowIndirectRegular[frame], 0, indirectSize, 0);
                cmd->FillBuffer(m_shadowIndirectVoxels[frame], 0, meshIndirectSize, 0);
                cmd->FillBuffer(m_shadowIndirectMask[frame], 0, indirectSize, 0);
                cmd->FillBuffer(m_shadowIndirectTint[frame], 0, meshIndirectSize, 0);
            }
        }

        {
            PE_PROFILE_SCOPE("ShadowCull Compute Access Barriers");
            std::vector<BufferBarrierInfo> barriers;
            barriers.reserve(8);
            if (indirectAllSize > 0)
            {
                barriers.push_back(makeBufferBarrier(m_indirectAll,
                                                     PE_STAGE_COMPUTE_SHADER,
                                                     PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ,
                                                     indirectAllSize));
            }
            const PeBarrierAccess rw = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE;
            barriers.push_back(makeBufferBarrier(m_drawInstanceIds[frame], PE_STAGE_COMPUTE_SHADER, rw, m_drawInstanceIds[frame]->Size()));
            barriers.push_back(makeBufferBarrier(m_shadowCullCounters[frame], PE_STAGE_COMPUTE_SHADER, rw, countersSize));
            // Whole buffers: the cull shader binds them whole, and they are larger than the capacity (storage sizes are
            // aligned up; ring buffers are kept when they still fit), so a capacity-sized range leaves the tail
            // unsynchronised between the per-cascade dispatches.
            barriers.push_back(makeBufferBarrier(m_shadowIndirectRegular[frame], PE_STAGE_COMPUTE_SHADER, rw, m_shadowIndirectRegular[frame]->Size()));
            barriers.push_back(makeBufferBarrier(m_shadowIndirectVoxels[frame], PE_STAGE_COMPUTE_SHADER, rw, m_shadowIndirectVoxels[frame]->Size()));
            barriers.push_back(makeBufferBarrier(m_shadowIndirectMask[frame], PE_STAGE_COMPUTE_SHADER, rw, m_shadowIndirectMask[frame]->Size()));
            barriers.push_back(makeBufferBarrier(m_shadowIndirectTint[frame], PE_STAGE_COMPUTE_SHADER, rw, m_shadowIndirectTint[frame]->Size()));
            if (clusterActive)
                barriers.push_back(makeBufferBarrier(m_clusterWorkQueue[frame], PE_STAGE_COMPUTE_SHADER, rw, m_clusterWorkQueue[frame]->Size()));
            cmd->BufferBarriers(barriers);
        }

        cmd->BindPipeline(*passInfo);

        Buffer *lodUbo = UpdateLodUniforms(frame);
        Descriptor *set = nullptr;
        {
            PE_PROFILE_SCOPE("ShadowCull Descriptor Update");
            const auto &sets = passInfo->GetDescriptors(frame);
            set = sets[0];
            set->SetBuffer(0, m_indirectAll);
            set->SetBuffer(1, meshConstants);
            set->SetBuffer(3, m_shadowIndirectRegular[frame]);
            // The web variant has one output, written per slot (WebGPU RHI spec decision 9).
            if (set->HasBinding(2))
            {
                set->SetBuffer(2, m_shadowCullCounters[frame]);
                set->SetBuffer(4, m_shadowIndirectVoxels[frame]);
                set->SetBuffer(5, m_shadowIndirectMask[frame]);
                set->SetBuffer(6, m_shadowIndirectTint[frame]);
            }

            set->SetBuffer(12, GetUniforms(frame));
            if (set->HasBinding(19)) // instance batching, off on the web
                set->SetBuffer(19, m_drawInstanceIds[frame]);
            if (set->HasBinding(20))
                set->SetBuffer(20, m_clusterBvhBuffer);
            if (set->HasBinding(21) && frame < m_clusterWorkQueue.size() && m_clusterWorkQueue[frame])
                set->SetBuffer(21, m_clusterWorkQueue[frame]);
            // LOD params (binding 16) so shadow casters pick the same distance-based LOD as the main pass.
            if (lodUbo && set->HasBinding(16))
                set->SetBuffer(16, lodUbo);
            set->Update();
        }

        cmd->BindDescriptors(1, &set);

        const float shadowClusterProjScale =
            ((clusterActive || cameraIndependentLod) && texelSizeWorld > 0.f && shadowLodBias > 0.f)
                ? (1.f / (texelSizeWorld * shadowLodBias))
                : 0.f;

        struct PushConstants
        {
            uint32_t maxDrawCount;
            uint32_t arenaSlotBase;
            uint32_t generatedMasks;
            float shadowClusterProjScale;
            alignas(16) vec4 planes[6];
            float cameraPos[3];
            float shadowLodBias;
        } constants{};
        static_assert(sizeof(PushConstants) == 128, "ShadowCull push constants must match ShadowCullCS.hlsl");
        constants.maxDrawCount = m_meshCount;
        // No arena: m_arenaSlotBase stays 0 — treat all draws as regular (idx >= meshCount is never true).
        constants.arenaSlotBase = HasArenaVoxels() ? m_arenaSlotBase : m_meshCount;
        constants.generatedMasks = (generatedMasks ? 1u : 0u) |
                                   (cameraIndependentLod ? 2u : 0u) |
                                   (clusterActive ? 4u : 0u);
        constants.shadowClusterProjScale = shadowClusterProjScale;
        for (int i = 0; i < 6; ++i)
            constants.planes[i] = frustumPlanes[i];
        Camera *camera = m_cameras.empty() ? nullptr : m_cameras[0];
        if (camera)
        {
            vec3 camPos = camera->GetPosition();
            constants.cameraPos[0] = camPos.x;
            constants.cameraPos[1] = camPos.y;
            constants.cameraPos[2] = camPos.z;
        }
        constants.shadowLodBias = shadowLodBias;

        cmd->SetConstants(constants);
        cmd->PushConstants();
        cmd->Dispatch((m_meshCount + 63) / 64, 1, 1);

        {
            PE_PROFILE_SCOPE("ShadowCull Record Compute Writes");
            auto recordComputeWrite = [](Buffer *buffer)
            {
                BufferTrackInfo &ti = buffer->GetTrackInfo();
                ti.stageMask = PE_STAGE_COMPUTE_SHADER;
                ti.accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;
            };
            recordComputeWrite(m_drawInstanceIds[frame]);
            recordComputeWrite(m_shadowCullCounters[frame]);
            recordComputeWrite(m_shadowIndirectRegular[frame]);
            recordComputeWrite(m_shadowIndirectVoxels[frame]);
            recordComputeWrite(m_shadowIndirectMask[frame]);
            recordComputeWrite(m_shadowIndirectTint[frame]);
        }

        if (clusterActive)
        {
            PushConstants_ClusterCull clusterPc{};
            clusterPc.enableFrustumCulling = 1u;
            clusterPc.clusterErrorPixels = std::isfinite(settings.cluster_error_pixels)
                                               ? std::clamp(settings.cluster_error_pixels, 0.1f, 64.f)
                                               : 1.f;
            clusterPc.clusterProjectionScale = shadowClusterProjScale;
            clusterPc.cameraPositionX = constants.cameraPos[0];
            clusterPc.cameraPositionY = constants.cameraPos[1];
            clusterPc.cameraPositionZ = constants.cameraPos[2];
            clusterPc.clusterOrthographic = 1u;
            for (int i = 0; i < 6; ++i)
                clusterPc.frustumPlanes[i] = frustumPlanes[i];

            DispatchClusterBvhTraversal(cmd,
                                        frame,
                                        clusterPipelines,
                                        m_shadowCullCounters[frame],
                                        m_shadowIndirectRegular[frame],
                                        m_shadowIndirectMask[frame],
                                        lodUbo,
                                        nullptr,
                                        nullptr,
                                        clusterPc,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        meshConstants);
        }

        {
            PE_PROFILE_SCOPE("ShadowCull Final Indirect Barriers");
            std::vector<BufferBarrierInfo> barriers;
            barriers.reserve(5);
            barriers.push_back(makeBufferBarrier(m_drawInstanceIds[frame],
                                                 PE_STAGE_VERTEX_INPUT,
                                                 PE_ACCESS_VERTEX_ATTRIBUTE_READ,
                                                 m_drawInstanceIds[frame]->Size()));
            barriers.push_back(makeBufferBarrier(m_shadowIndirectRegular[frame],
                                                 PE_STAGE_DRAW_INDIRECT,
                                                 PE_ACCESS_INDIRECT_COMMAND_READ,
                                                 m_shadowIndirectRegular[frame]->Size()));
            barriers.push_back(makeBufferBarrier(m_shadowIndirectVoxels[frame],
                                                 PE_STAGE_DRAW_INDIRECT,
                                                 PE_ACCESS_INDIRECT_COMMAND_READ,
                                                 m_shadowIndirectVoxels[frame]->Size()));
            barriers.push_back(makeBufferBarrier(m_shadowIndirectMask[frame],
                                                 PE_STAGE_DRAW_INDIRECT,
                                                 PE_ACCESS_INDIRECT_COMMAND_READ,
                                                 m_shadowIndirectMask[frame]->Size()));
            barriers.push_back(makeBufferBarrier(m_shadowIndirectTint[frame],
                                                 PE_STAGE_DRAW_INDIRECT,
                                                 PE_ACCESS_INDIRECT_COMMAND_READ,
                                                 m_shadowIndirectTint[frame]->Size()));
            barriers.push_back(makeBufferBarrier(m_shadowCullCounters[frame],
                                                 PE_STAGE_DRAW_INDIRECT,
                                                 PE_ACCESS_INDIRECT_COMMAND_READ,
                                                 countersSize));
            cmd->BufferBarriers(barriers);
        }
    }

    void Scene::UpdateGeometry()
    {
        // Catch up previousWorldMatrix for motion vectors (runs every frame,
        // matching old ModelAsset::UpdateNodeMatrix behaviour).
        // Must happen BEFORE UpdateNodeMatrices so that prev holds last frame's
        // world matrix while world gets updated to the current frame's value.
        //
        // ONCE PER FRAME. Scene::Update() runs a second time in frames where a script or
        // animation dirties a node after the renderer's own update (RendererSystem::
        // LateCatchUpForScriptMutations). m_nodesMoved then holds THIS frame's nodes, so a
        // second roll sets previous == current and zeroes their motion vectors. Because it
        // only fires on frames that took the late path, moving objects lose motion vectors
        // intermittently and TAA snaps their history back and forth — read as jitter.
        const uint32_t frameCounter = RHII.GetFrameCounter();
        if (frameCounter != m_motionRollFrame)
        {
            m_motionRollFrame = frameCounter;
            for (NodeId *node : m_nodesMoved)
            {
                if (node->index >= m_nodeIds.size() || m_nodeIds[node->index] != node)
                    continue; // Safety check for deleted/recycled nodes

                NodeRuntime &rt = m_nodeRuntime[node->index];
                if (rt.gpuData.previousWorldMatrix != rt.gpuData.worldMatrix)
                {
                    rt.gpuData.previousWorldMatrix = rt.gpuData.worldMatrix;
                    rt.dirtyUniforms = 0xFF;
                }
            }

            // Clear the list of last frame's moved nodes now that we've caught them up.
            // This gives us a clean slate for the current frame's UpdateNodeMatrices() calls.
            m_nodesMoved.clear();
        }

        {
            PE_PROFILE_SCOPE("Update Node Matrices");
            UpdateNodeMatrices();
        }

        {
            PE_PROFILE_SCOPE("Update Uniforms");
            UpdateUniformData();
        }
    }

    size_t Scene::GetNodeDataOffset(const NodeId *node) const
    {
        if (!IsNodeAlive(node))
            return static_cast<size_t>(-1);
        return m_nodeRuntime[node->index].dataOffset;
    }

    ClusterStreamingStats Scene::GetClusterStreamingStats() const
    {
        if (m_clusterStreaming)
            return m_clusterStreaming->GetStats();
        return {};
    }

    bool Scene::IsGeometryDirty() const
    {
        const auto &s = Settings::Get<SceneSettings>();
        const bool wantClusters = s.cluster_geometry && !SceneUsesWebProfile();
        const uint32_t clampedPoolMb = std::clamp(s.cluster_page_pool_mb, 1u, 1024u);
        const bool wantStreaming = wantClusters && s.cluster_streaming;
        return m_geometryDirty ||
               m_clustersEnabled != wantClusters ||
               m_clusterStreamingEnabled != wantStreaming ||
               (wantStreaming && m_clusterPagePoolMb != clampedPoolMb);
    }

    namespace
    {
        struct MeshletScratch
        {
            static constexpr uint32_t kMaxVerts = 128u;
            static constexpr uint32_t kMaxTris = 128u;
            static constexpr uint32_t kHashSize = 512u;

            std::array<uint32_t, kHashSize> hashKeys{};
            std::array<uint32_t, kHashSize> hashStamp{};
            std::array<uint8_t, kHashSize> hashVals{};
            std::array<uint32_t, kMaxVerts> localVerts{};
            std::array<uint32_t, kMaxTris> localTris{};
            uint32_t stamp = 0u;
        };

        bool CompactClusterMeshlet(const uint32_t *src,
                                   uint32_t triCount,
                                   MeshletScratch &scratch,
                                   uint32_t &outVertCount)
        {
            ++scratch.stamp;
            if (scratch.stamp == 0u)
            {
                scratch.hashStamp.fill(0u);
                scratch.stamp = 1u;
            }

            uint32_t vertCount = 0u;

            for (uint32_t t = 0u; t < triCount; ++t)
            {
                uint32_t triLocal[3]{};

                for (uint32_t c = 0u; c < 3u; ++c)
                {
                    const uint32_t g = src[t * 3u + c];
                    uint32_t h = (g * 2654435761u) & (MeshletScratch::kHashSize - 1u);

                    while (scratch.hashStamp[h] == scratch.stamp && scratch.hashKeys[h] != g)
                        h = (h + 1u) & (MeshletScratch::kHashSize - 1u);

                    if (scratch.hashStamp[h] != scratch.stamp)
                    {
                        if (vertCount >= MeshletScratch::kMaxVerts)
                            return false;

                        scratch.hashStamp[h] = scratch.stamp;
                        scratch.hashKeys[h] = g;
                        scratch.hashVals[h] = static_cast<uint8_t>(vertCount);
                        scratch.localVerts[vertCount] = g;
                        ++vertCount;
                    }

                    triLocal[c] = scratch.hashVals[h];
                }

                scratch.localTris[t] = triLocal[0] | (triLocal[1] << 8u) | (triLocal[2] << 16u);
            }

            outVertCount = vertCount;
            return vertCount > 0u;
        }
    } // namespace

    bool Scene::BuildClusterMeshlets()
    {
        m_clusterMeshletStore.clear();
        m_clusterMeshletVertexStore.clear();
        m_clusterMeshletTriangleStore.clear();

        if (m_clusterStore.empty() || m_clusterIndexStore.empty())
            return false;

        m_clusterMeshletStore.reserve(m_clusterStore.size());
        m_clusterMeshletTriangleStore.reserve(m_clusterIndexStore.size() / 3u);
        m_clusterMeshletVertexStore.reserve(m_clusterIndexStore.size() / 2u);

        MeshletScratch scratch{};
        bool allValid = true;

        for (const GeometryClusterGPU &cluster : m_clusterStore)
        {
            const uint32_t triCount = cluster.indexCount / 3u;
            const bool validRange = (cluster.indexCount >= 3u) &&
                                    ((cluster.indexCount % 3u) == 0u) &&
                                    (triCount <= MeshletScratch::kMaxTris) &&
                                    (cluster.firstIndex <= m_clusterIndexStore.size()) &&
                                    (cluster.indexCount <= m_clusterIndexStore.size() - cluster.firstIndex);
            uint32_t vertCount = 0u;
            const uint32_t *src = validRange ? (m_clusterIndexStore.data() + cluster.firstIndex) : nullptr;
            if (!validRange || !CompactClusterMeshlet(src, triCount, scratch, vertCount))
            {
                m_clusterMeshletStore.push_back({});
                allValid = false;
                continue;
            }

            const uint32_t vertOffset = static_cast<uint32_t>(m_clusterMeshletVertexStore.size());
            const uint32_t triOffset = static_cast<uint32_t>(m_clusterMeshletTriangleStore.size());

            m_clusterMeshletVertexStore.insert(m_clusterMeshletVertexStore.end(),
                                               scratch.localVerts.begin(),
                                               scratch.localVerts.begin() + vertCount);
            m_clusterMeshletTriangleStore.insert(m_clusterMeshletTriangleStore.end(),
                                                 scratch.localTris.begin(),
                                                 scratch.localTris.begin() + triCount);
            m_clusterMeshletStore.push_back({vertOffset, triOffset, vertCount, triCount});
        }

        return allValid;
    }

    void Scene::UpdateClusterGeometry()
    {
        const auto &settings = Settings::Get<SceneSettings>();
        const bool enabled = settings.cluster_geometry && !SceneUsesWebProfile();
        const bool streaming = enabled && settings.cluster_streaming;
        m_clustersEnabled = enabled;
        m_clusterStreamingEnabled = streaming;
        m_clusterPagePoolMb = std::clamp(settings.cluster_page_pool_mb, 1u, 1024u);

        if (m_clusterStreaming)
            m_clusterStreaming->Reset();
        m_clusterPageRefStore.clear();
        m_pendingPinnedPageUploads.clear();
        m_clusterPageRequestsRecorded.clear();
        m_clusterPageRequestsDirty = false;
        m_lastClusterStreamFrame = UINT64_MAX;

        // Rebuilt on every full geometry upload, so deleted meshes drop out and meshes sharing a geometry range
        // (instances) share one uploaded hierarchy.
        m_clusterStore.clear();
        m_clusterIndexStore.clear();
        m_clusterBvhStore.clear();
        m_clusterPositionStore.clear();
        m_clusterAttributeStore.clear();
        m_clusterMeshletStore.clear();
        m_clusterMeshletVertexStore.clear();
        m_clusterMeshletTriangleStore.clear();
        m_clusterMeshletsValid = false;
        m_clusterBvhMaxDepth = 0;
        m_meshClusterStreamedVertices.assign(m_meshes.size(), 0u);
        m_residentClusterVertexCount = 0u;
        for (Mesh &mesh : m_meshes)
        {
            mesh.clusterOffset = 0;
            mesh.clusterCount = 0;
            mesh.clusterBvhRootOffset = 0;
            mesh.clusterBvhRootCount = 0;
            mesh.clusterVertexOffset = 0xFFFFFFFFu;
            mesh.clusterGroupCount = 0;
            mesh.clusterBvhNodeCount = 0;
        }
        if (!enabled)
        {
            m_clusterStore.shrink_to_fit();
            m_clusterIndexStore.shrink_to_fit();
            m_clusterBvhStore.shrink_to_fit();
            m_clusterPositionStore.shrink_to_fit();
            m_clusterAttributeStore.shrink_to_fit();
            m_clusterMeshletStore.shrink_to_fit();
            m_clusterMeshletVertexStore.shrink_to_fit();
            m_clusterMeshletTriangleStore.shrink_to_fit();
            m_clusterPageRefStore.shrink_to_fit();
            m_generatedClusters.clear();
            if (m_clusterSwVisBuffer)
            {
                RHII.AddToDeletionQueue([b = m_clusterSwVisBuffer]() mutable
                                        { Buffer::Destroy(b); });
                m_clusterSwVisBuffer = nullptr;
                m_clusterSwVisClearedFrame = UINT64_MAX;
            }
            return;
        }
        PE_PROFILE_SCOPE("Cluster Geometry");
        decltype(m_generatedClusters) generatedInUse;
        struct UploadedClusterRange
        {
            uint32_t clusterOffset;
            uint32_t clusterCount;
            uint32_t bvhRootOffset;
            uint32_t bvhRootCount;
            uint32_t clusterVertexOffset;
            uint32_t groupCount;
            uint32_t bvhNodeCount;
            bool streamedVertices;
        };
        std::map<std::array<uint32_t, 5>, UploadedClusterRange> uploaded;
        const bool useClusterVis = SceneUsesClusterVisBuffer();
        std::vector<ClusterPositionGPU> packedPositions;
        std::vector<ClusterAttributeGPU> packedAttributes;
        for (size_t i = 0; i < m_meshes.size(); ++i)
        {
            Mesh &mesh = m_meshes[i];
            const bool clusterRenderType = mesh.renderType == RenderType::Opaque ||
                                           (mesh.renderType == RenderType::AlphaCut && !MeshUsesOpenPBR(mesh));

            if (!mesh.live ||
                !clusterRenderType ||
                (mesh.material && mesh.material->terrain) ||
                !mesh.indexCount)
            {
                continue;
            }
            if (mesh.vertexOffset > m_vertexStore.size() || mesh.vertexCount > m_vertexStore.size() - mesh.vertexOffset ||
                mesh.indexOffset > m_indexStore.size() || mesh.indexCount > m_indexStore.size() - mesh.indexOffset)
                continue;
            const bool allowStreamedVertices = useClusterVis && !mesh.skinned;
            const std::array<uint32_t, 5> cacheKey{mesh.vertexOffset,
                                                   mesh.vertexCount,
                                                   mesh.indexOffset,
                                                   mesh.indexCount,
                                                   mesh.skinned ? 1u : 0u};
            if (auto shared = uploaded.find(cacheKey); shared != uploaded.end())
            {
                mesh.clusterOffset = shared->second.clusterOffset;
                mesh.clusterCount = shared->second.clusterCount;
                mesh.clusterBvhRootOffset = shared->second.bvhRootOffset;
                mesh.clusterBvhRootCount = shared->second.bvhRootCount;
                mesh.clusterVertexOffset = shared->second.clusterVertexOffset;
                mesh.clusterGroupCount = shared->second.groupCount;
                mesh.clusterBvhNodeCount = shared->second.bvhNodeCount;
                m_meshClusterStreamedVertices[i] = shared->second.streamedVertices ? 1u : 0u;
                continue;
            }
            const std::array<uint32_t, 4> range{mesh.vertexOffset, mesh.vertexCount, mesh.indexOffset, mesh.indexCount};
            const ClusterGeometry *geometry = nullptr;
            bool bakedClustersValid = true;
            if (!m_invalidatedClusterRanges.empty())
            {
                const uint64_t v0 = mesh.vertexOffset;
                const uint64_t v1 = v0 + mesh.vertexCount;
                const uint64_t i0 = mesh.indexOffset;
                const uint64_t i1 = i0 + mesh.indexCount;
                for (const auto &inv : m_invalidatedClusterRanges)
                {
                    const bool vHit = v0 < v1 && inv[0] < inv[1] && v0 < inv[1] && inv[0] < v1;
                    const bool iHit = i0 < i1 && inv[2] < inv[3] && i0 < inv[3] && inv[2] < i1;
                    if (vHit || iHit)
                    {
                        bakedClustersValid = false;
                        break;
                    }
                }
            }
            if (bakedClustersValid && i < m_meshSourceInfos.size())
            {
                const auto &source = m_meshSourceInfos[i];
                if (source.sourceIndex >= 0 && source.sourceIndex < static_cast<int>(m_sources.size()))
                {
                    auto model = m_models.find(m_sources[source.sourceIndex].modelId);
                    if (model != m_models.end())
                    {
                        const MeshInfo *info = (*model)->GetMeshInfo(source.sourceMeshIndex);
                        if (info)
                            geometry = info->clusters.get();
                    }
                }
            }
            if (!geometry)
            {
                auto &cached = generatedInUse[range];
                if (auto found = m_generatedClusters.find(range); found != m_generatedClusters.end())
                    cached = found->second;
                else
                    cached = std::make_shared<const ClusterGeometry>(
                        BuildClusterGeometry({m_vertexStore.data() + mesh.vertexOffset, mesh.vertexCount},
                                             {m_indexStore.data() + mesh.indexOffset, mesh.indexCount}));
                geometry = cached.get();
            }

            const ClusterBvhBuildResult bvh = BuildClusterBvh(*geometry);

            PE_ERROR_IF((!streaming && m_clusterIndexStore.size() + geometry->indices.size() > UINT32_MAX) ||
                            m_clusterStore.size() + bvh.clusterOrder.size() > UINT32_MAX ||
                            m_clusterBvhStore.size() + bvh.nodes.size() > UINT32_MAX ||
                            (useClusterVis && !mesh.skinned && m_clusterPositionStore.size() + mesh.vertexCount > UINT32_MAX),
                        "Cluster geometry capacity overflow");

            const uint32_t clusterBase = static_cast<uint32_t>(m_clusterStore.size());
            const uint32_t nodeBase = static_cast<uint32_t>(m_clusterBvhStore.size());
            uint32_t basePosIndex = 0xFFFFFFFFu;
            bool meshStreamedVertices = false;

            if (streaming)
            {
                if (!m_clusterStreaming)
                    m_clusterStreaming = std::make_unique<ClusterStreamingManager>();
                const ClusterMeshPageRange pageRange =
                    m_clusterStreaming->RegisterMesh(*geometry,
                                                     bvh,
                                                     clusterBase,
                                                     nodeBase,
                                                     m_clusterStore,
                                                     m_clusterPageRefStore,
                                                     allowStreamedVertices);
                meshStreamedVertices = pageRange.streamedVertices;
            }
            else
            {
                const uint32_t indexBase = static_cast<uint32_t>(m_clusterIndexStore.size());
                m_clusterIndexStore.insert(m_clusterIndexStore.end(), geometry->indices.begin(), geometry->indices.end());

                for (const uint32_t clusterIdx : bvh.clusterOrder)
                {
                    const GeometryCluster &cluster = geometry->clusters[clusterIdx];
                    const ClusterGroup &coarser = geometry->groups[cluster.group];
                    const ClusterGroup finer = cluster.refinedGroup >= 0 ? geometry->groups[cluster.refinedGroup] : ClusterGroup{};
                    m_clusterStore.push_back({{cluster.center[0], cluster.center[1], cluster.center[2], cluster.radius},
                                              {coarser.center[0], coarser.center[1], coarser.center[2], coarser.radius},
                                              {finer.center[0], finer.center[1], finer.center[2], finer.radius},
                                              coarser.error,
                                              finer.error,
                                              indexBase + cluster.indexOffset,
                                              cluster.indexCount});
                }
            }

            if (useClusterVis && !mesh.skinned && !meshStreamedVertices)
            {
                PE_ERROR_IF(m_clusterPositionStore.size() + mesh.vertexCount > UINT32_MAX,
                            "Cluster vertex capacity overflow");
                basePosIndex = static_cast<uint32_t>(m_clusterPositionStore.size());
                const float aabbMin[3] = {mesh.boundingBox.min.x, mesh.boundingBox.min.y, mesh.boundingBox.min.z};
                const float aabbMax[3] = {mesh.boundingBox.max.x, mesh.boundingBox.max.y, mesh.boundingBox.max.z};
                PackClusterVertices({m_vertexStore.data() + mesh.vertexOffset, mesh.vertexCount},
                                    aabbMin,
                                    aabbMax,
                                    packedPositions,
                                    packedAttributes);
                m_clusterPositionStore.insert(m_clusterPositionStore.end(), packedPositions.begin(), packedPositions.end());
                m_clusterAttributeStore.insert(m_clusterAttributeStore.end(), packedAttributes.begin(), packedAttributes.end());
            }

            mesh.clusterOffset = clusterBase;
            mesh.clusterCount = static_cast<uint32_t>(bvh.clusterOrder.size());
            mesh.clusterBvhRootOffset = bvh.rootCount > 0 ? nodeBase : 0u;
            mesh.clusterBvhRootCount = bvh.rootCount;
            mesh.clusterVertexOffset = basePosIndex;
            mesh.clusterGroupCount = static_cast<uint32_t>(geometry->groups.size());
            mesh.clusterBvhNodeCount = static_cast<uint32_t>(bvh.nodes.size());
            m_meshClusterStreamedVertices[i] = meshStreamedVertices ? 1u : 0u;

            uploaded[cacheKey] = {mesh.clusterOffset,
                                  mesh.clusterCount,
                                  mesh.clusterBvhRootOffset,
                                  mesh.clusterBvhRootCount,
                                  mesh.clusterVertexOffset,
                                  mesh.clusterGroupCount,
                                  mesh.clusterBvhNodeCount,
                                  meshStreamedVertices};

            for (ClusterBvhNodeGPU node : bvh.nodes)
            {
                if (node.childCount & kClusterBvhLeafBit)
                    node.childOffset += clusterBase;
                else
                    node.childOffset += nodeBase;
                m_clusterBvhStore.push_back(node);
            }

            m_clusterBvhMaxDepth = std::max(m_clusterBvhMaxDepth, bvh.maxDepth);
        }
        m_generatedClusters = std::move(generatedInUse);

        const auto clearAllClustersForFallback = [&]()
        {
            for (Mesh &mesh : m_meshes)
            {
                mesh.clusterOffset = 0u;
                mesh.clusterCount = 0u;
                mesh.clusterBvhRootOffset = 0u;
                mesh.clusterBvhRootCount = 0u;
                mesh.clusterVertexOffset = 0xFFFFFFFFu;
                mesh.clusterGroupCount = 0u;
                mesh.clusterBvhNodeCount = 0u;
            }
            m_clusterStore.clear();
            m_clusterIndexStore.clear();
            m_clusterBvhStore.clear();
            m_clusterPositionStore.clear();
            m_clusterAttributeStore.clear();
            m_clusterMeshletStore.clear();
            m_clusterMeshletVertexStore.clear();
            m_clusterMeshletTriangleStore.clear();
            m_clusterMeshletsValid = false;
            m_clusterPageRefStore.clear();
            m_pendingPinnedPageUploads.clear();
            m_clusterBvhMaxDepth = 0u;
            m_meshClusterStreamedVertices.assign(m_meshes.size(), 0u);
            m_residentClusterVertexCount = 0u;
            if (m_clusterStreaming)
                m_clusterStreaming->Reset();
        };

        m_residentClusterVertexCount = static_cast<uint32_t>(m_clusterPositionStore.size());

        // Compute remaining storage-buffer byte budget after ordinary geometry and alignment so
        // cluster index pools never push the combined geometry buffer over GetMaxStorageBufferSize().
        const uint64_t ordinaryGeomBytes =
            static_cast<uint64_t>(m_indexStore.size()) * sizeof(uint32_t) +
            static_cast<uint64_t>(s_aabbIndices.size()) * sizeof(uint32_t) +
            static_cast<uint64_t>(m_vertexStore.size()) * sizeof(Vertex) +
            static_cast<uint64_t>(m_positionUvStore.size()) * sizeof(PositionUvVertex) +
            static_cast<uint64_t>(m_aabbVertexStore.size()) * sizeof(AabbVertex);
        const uint64_t maxStorageBytes = RHII.GetMaxStorageBufferSize();
        const uint64_t storageAlign = std::max<uint64_t>(1u, RHII.AlignStorage(1u));
        const uint64_t maxAlignedStorageBytes = (maxStorageBytes / storageAlign) * storageAlign;
        const uint64_t remainingByteBudget =
            (ordinaryGeomBytes < maxAlignedStorageBytes) ? (maxAlignedStorageBytes - ordinaryGeomBytes) : 0ull;
        const uint64_t remainingIndexSlots =
            (m_indexStore.size() < UINT32_MAX) ? (static_cast<uint64_t>(UINT32_MAX) - m_indexStore.size()) : 0ull;
        const uint64_t maxClusterIndexBytes =
            std::min(remainingByteBudget, remainingIndexSlots * sizeof(uint32_t));

        if (streaming && m_clusterStreaming && !m_clusterBvhStore.empty())
        {
            m_clusterIndexStore.clear();
            m_clusterIndexStore.shrink_to_fit();
            m_clusterMeshletStore.shrink_to_fit();
            m_clusterMeshletVertexStore.shrink_to_fit();
            m_clusterMeshletTriangleStore.shrink_to_fit();
            m_clusterMeshletsValid = false;
            const uint64_t residentAttrBytes =
                static_cast<uint64_t>(m_residentClusterVertexCount) * sizeof(ClusterAttributeGPU);
            const uint64_t maxAttrPoolBytes =
                (residentAttrBytes < maxAlignedStorageBytes) ? (maxAlignedStorageBytes - residentAttrBytes) : 0ull;
            m_pendingPinnedPageUploads =
                m_clusterStreaming->FinalizeAndPinRoots(m_clusterPagePoolMb,
                                                        maxClusterIndexBytes,
                                                        RHII.GetFrameSlotCount(),
                                                        m_clusterBvhStore,
                                                        m_clusterPageRefStore,
                                                        m_residentClusterVertexCount,
                                                        maxAttrPoolBytes);
            if (!m_clusterStreaming->IsActive())
            {
                clearAllClustersForFallback();
            }
            else
            {
                m_clusterPageRequestsRecorded.assign(RHII.GetFrameSlotCount(), false);
            }
        }
        else if (!streaming && !m_clusterIndexStore.empty())
        {
            const uint64_t neededClusterIndexBytes =
                static_cast<uint64_t>(m_clusterIndexStore.size()) * sizeof(uint32_t);
            if (neededClusterIndexBytes > maxClusterIndexBytes)
            {
                PE_WARN("[ClusterGeometry] Cluster index data (%llu B) exceeds remaining storage buffer headroom "
                        "(%llu B); falling back to ordinary mesh draws",
                        static_cast<unsigned long long>(neededClusterIndexBytes),
                        static_cast<unsigned long long>(maxClusterIndexBytes));
                clearAllClustersForFallback();
            }
            else if (!m_clusterStore.empty())
            {
                PE_PROFILE_SCOPE("Cluster Meshlets");
                m_clusterMeshletsValid = BuildClusterMeshlets();
            }
        }
    }

    void Scene::FlushPendingGpuWork()
    {
        if (IsGeometryDirty())
            m_geometryDirty = true;
        if (!RHII.GetCaps().rayTracing)
        {
            m_blasDirty = false;
            m_tlasDirty = false;
        }
        const bool rtSupport = RtBuildsWanted();

        // A rejected MaterialX module (maybe on a worker) repacks like an OpenPBR toggle: its meshes go legacy.
        if (const uint32_t rejections = OpenPBRRejectionCount(); rejections != m_openpbrRejections)
        {
            m_openpbrRejections = rejections;
            m_texturesDirty = true;
            m_materialDirty = true;
        }

        const bool anyDirty = m_geometryDirty || m_instancesDirty || m_materialDirty ||
                              m_texturesDirty || (rtSupport && (m_blasDirty || m_tlasDirty));
        if (!anyDirty)
            return;

        if (m_geometryDirty)
        {
            PE_PROFILE_SCOPE("Scene Geometry Upload");
            // Clear GpuPending flag BEFORE upload so these nodes are included
            for (uint32_t i = 0; i < GetNodeCount(); i++)
                m_nodeRuntime[i].gpuPending = false;

            UpdateGeometryBuffers();

            m_geometryDirty = false;
            m_instancesDirty = false;
            // Geometry rebuild includes material table and image views
            m_materialDirty = false;
            m_texturesDirty = false;
            // m_blasDirty is set inside UpdateGeometryBuffers() when rtSupport is true
        }
        else if (m_instancesDirty)
        {
            PE_PROFILE_SCOPE("Scene Instance Rebuild");
            // Mesh refs changed but geometry data is unchanged — rebuild raster instance data only.
            // No command buffer: the GPU copies land at the front of the next frame's cmd
            // (RecordPendingInstanceUploads), so this never waits on the queue.
            for (uint32_t i = 0; i < GetNodeCount(); i++)
                m_nodeRuntime[i].gpuPending = false;

            RebuildRasterInstances(nullptr);

            m_instancesDirty = false;
            // Instance rebuild already refreshed image views, material tables and mesh constants.
            m_texturesDirty = false;
            if (m_materialDirty)
            {
                m_materialDirty = UpdateDirtyMaterials();
            }
        }
        else
        {
            if (m_texturesDirty)
            {
                UpdateTextures();
                m_texturesDirty = false;
            }
            if (m_materialDirty)
            {
                m_materialDirty = UpdateDirtyMaterials();
            }
        }

        // RT flush — independent of raster path
        if (rtSupport)
        {
            PE_PROFILE_SCOPE("Scene RT Rebuild");
            if (m_blasDirty || (m_tlasDirty && BlasOpacityStale()))
            {
                // Full BLAS + TLAS rebuild (geometry buffer changed, or a mesh changed opacity class)
                CommandBuffer *cmd = RHII.GetMainQueue()->AcquireCommandBuffer();
                cmd->Begin();
                BuildAccelerationStructures(cmd);
                cmd->End();
                RHII.GetMainQueue()->Submit(1, &cmd, nullptr, nullptr);
                cmd->Wait();
                cmd->Return();
                m_blasDirty = false;
                m_tlasDirty = false;
            }
            else if (m_tlasDirty)
            {
                // Instance set changed — rebuild TLAS only, reuse existing BLAS handles
                RebuildTLASOnly();
                m_tlasDirty = false;
            }
        }
    }

    // Build a spatial digest of the active scene: every mesh-bearing node's world
    // AABB plus the aggregate play-area bounds and pairwise overlaps. Shared by the
    // MCP get_scene_digest tool and the Lua scene.digest() binding so the two stay
    // in lockstep. Cheap: reads the already-cached per-node worldAABB, no GPU work.
    SceneDigest ComputeSceneDigest(Scene &scene)
    {
        // Floors / decals are flat in Y; excluding them from overlaps avoids
        // "ground intersects everything" noise. Tuned for authoring-scale scenes.
        constexpr float kFlatY = 0.05f;

        SceneDigest digest;
        digest.totalNodeCount = scene.GetNodeCount();

        Camera *cam = scene.GetCameras().empty() ? nullptr : scene.GetActiveCamera();

        // Pass 1: gather every mesh-bearing node + the enabled&visible center heights.
        std::vector<float> liveYs;
        for (uint32_t i = 0; i < scene.GetNodeCount(); i++)
        {
            NodeId *node = scene.GetNodeId(i);
            if (!(scene.GetComponentFlags(node) & Component_Mesh))
                continue;

            SceneDigestNode dn;
            dn.id = "node:" + std::to_string(node->index) + ":" + std::to_string(node->revision);
            dn.name = scene.GetNodeName(node);
            dn.aabb = scene.GetWorldAABB(node);
            dn.enabled = scene.IsNodeHierarchyEnabled(node);
            dn.visible = scene.IsNodeRenderVisible(node);
            dn.inFrustum = cam ? cam->AABBInFrustum(dn.aabb) : true;
            if (NodeId *parent = scene.GetParent(node))
            {
                dn.parentIndex = static_cast<int>(parent->index);
                dn.parentName = scene.GetNodeName(parent);
            }
            if (dn.enabled && dn.visible)
                liveYs.push_back(dn.aabb.GetCenter().y);
            digest.nodes.push_back(std::move(dn));
        }
        digest.meshNodeCount = static_cast<uint32_t>(digest.nodes.size());

        // Robust vertical band. Pools are parked offscreen by two conventions —
        // hierarchy-disable (enabled=false) and the render-visible cull-flag
        // (visible=false, avoids TLAS churn, e.g. Warbound's members at y=-2080) — both
        // already excluded above. But a scene viewed BEFORE play can still have a pool
        // authored at y=-1000 while enabled+visible; a far vertical outlier like that
        // would stretch world_bounds to ~1000 units tall and drag ground_y to -1000.
        // Reject such outliers from bounds/ground/overlaps with a median+MAD band over
        // live node centers (generous floor: anything within kBandFloor of the median
        // Y is always kept), only when there are enough live nodes to estimate from.
        float bandLo = -std::numeric_limits<float>::infinity();
        float bandHi = std::numeric_limits<float>::infinity();
        if (liveYs.size() >= 8)
        {
            std::vector<float> tmp = liveYs;
            std::sort(tmp.begin(), tmp.end());
            const float median = tmp[tmp.size() / 2];
            for (float &v : tmp)
                v = std::abs(v - median);
            std::sort(tmp.begin(), tmp.end());
            const float mad = tmp[tmp.size() / 2];
            constexpr float kBandFloor = 50.0f; // never reject within 50 units of the median
            const float halfWidth = std::max(kBandFloor, 6.0f * 1.4826f * mad);
            bandLo = median - halfWidth;
            bandHi = median + halfWidth;
        }

        // Pass 2: flag far vertical outliers; build bounds/ground from in-band live nodes.
        for (SceneDigestNode &dn : digest.nodes)
        {
            if (!dn.enabled || !dn.visible)
                continue;
            const float cy = dn.aabb.GetCenter().y;
            if (cy < bandLo || cy > bandHi)
            {
                dn.groundOutlier = true;
                continue;
            }
            if (!digest.hasBounds)
            {
                digest.worldBounds = dn.aabb;
                digest.hasBounds = true;
            }
            else
            {
                digest.worldBounds.min = glm::min(digest.worldBounds.min, dn.aabb.min);
                digest.worldBounds.max = glm::max(digest.worldBounds.max, dn.aabb.max);
            }
        }
        if (digest.hasBounds)
            digest.groundY = digest.worldBounds.min.y;

        // Pairwise AABB overlaps among in-band, enabled, visible, non-flat nodes.
        // Sweep-and-prune on X: collect the participating nodes, sort by aabb.min.x, then
        // for each only test the window of later nodes whose min.x still falls inside its
        // [min.x, max.x] span (sorted order lets us break as soon as it doesn't). That
        // window already overlaps on X, so only Y/Z need testing. Near-linear for the
        // scattered AABBs of a real authoring scene — the old plain O(n^2) had to bail out
        // entirely above kOverlapNodeCap mesh nodes, which silently returned zero overlaps
        // (and so neutered spatial.lua resolve_overlaps) on every scene that mattered.
        // A high *pair* cap, not a low *node* cap, guards the pathological all-overlapping case.
        constexpr size_t kMaxOverlapPairs = 4096;
        std::vector<size_t> cand;
        cand.reserve(digest.nodes.size());
        for (size_t i = 0; i < digest.nodes.size(); i++)
        {
            const SceneDigestNode &n = digest.nodes[i];
            if (n.enabled && n.visible && !n.groundOutlier && n.aabb.GetSize().y >= kFlatY)
                cand.push_back(i);
        }
        std::sort(cand.begin(), cand.end(),
                  [&](size_t l, size_t r)
                  { return digest.nodes[l].aabb.min.x < digest.nodes[r].aabb.min.x; });
        // True when i RESTS ON / is supported by o: o's XZ footprint contains i's AND i sits at
        // or just above o's top surface. That is genuine support (a prop on a thick ground slab,
        // a cup on a table) — not a collision to resolve, and it floods a real scene, so such
        // pairs are dropped below. A footprint-contained prop that is EMBEDDED (its bottom well
        // below o's top) is a real interpenetration and is kept; two co-located props (neither
        // sits atop the other) likewise still report.
        auto restsOn = [](const AABB &o, const AABB &i)
        {
            constexpr float kXzEps = 1e-3f;   // footprint containment slack
            constexpr float kRestEps = 1e-2f; // vertical contact slack — tolerates authoring snap penetration
            const bool xzContained = o.min.x <= i.min.x + kXzEps && o.max.x >= i.max.x - kXzEps &&
                                     o.min.z <= i.min.z + kXzEps && o.max.z >= i.max.z - kXzEps;
            return xzContained && i.min.y >= o.max.y - kRestEps;
        };
        for (size_t ai = 0; ai < cand.size() && !digest.overlapsTruncated; ai++)
        {
            const SceneDigestNode &na = digest.nodes[cand[ai]];
            for (size_t bi = ai + 1; bi < cand.size(); bi++)
            {
                const SceneDigestNode &nb = digest.nodes[cand[bi]];
                if (nb.aabb.min.x > na.aabb.max.x)
                    break; // sorted by min.x: no later candidate can reach back to overlap na on X
                const bool overlapYZ = na.aabb.min.y <= nb.aabb.max.y && na.aabb.max.y >= nb.aabb.min.y &&
                                       na.aabb.min.z <= nb.aabb.max.z && na.aabb.max.z >= nb.aabb.min.z;
                if (overlapYZ)
                {
                    // Drop siblings of one composite object: nodes sharing an immediate parent
                    // are parts of the same authored assembly (a creature's Body/Head/Legs, a
                    // tree's Trunk/Canopy) that are MEANT to interpenetrate — not a collision to
                    // resolve. Two distinct objects each live under their own parent node, so a
                    // genuine inter-object overlap has differing parents and still reports.
                    if (na.parentIndex >= 0 && na.parentIndex == nb.parentIndex)
                        continue;
                    // Drop resting/supported pairs (prop-on-ground floods the list and can't
                    // be separated by a horizontal nudge). The flat-Y skip only catches THIN
                    // floors; a thick ground/terrain slab is caught here by the footprint+rest
                    // test. Embedded or co-located pairs fall through and are reported.
                    if (restsOn(na.aabb, nb.aabb) || restsOn(nb.aabb, na.aabb))
                        continue;
                    const size_t ia = cand[ai], ib = cand[bi];
                    digest.overlaps.emplace_back(static_cast<int>(std::min(ia, ib)),
                                                 static_cast<int>(std::max(ia, ib)));
                    if (digest.overlaps.size() >= kMaxOverlapPairs)
                    {
                        digest.overlapsTruncated = true;
                        break;
                    }
                }
            }
        }

        return digest;
    }
} // namespace pe
