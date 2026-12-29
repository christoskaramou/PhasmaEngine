#pragma once

#ifdef PE_PHYSICS

#include "Physics/PhysicsTypes.h"

#include <optional>

// Forward-declare Jolt types to avoid header pollution
namespace JPH
{
    class PhysicsSystem;
    class TempAllocatorImpl;
    class JobSystem;
    class Body;
    class BodyID;
    class Shape;
    class TwoBodyConstraint;
} // namespace JPH

namespace pe
{
    struct NodeId;
    struct Vertex;
    class Scene;
    class TriggerContactListener;

    using PhysicsTriggerCallback = std::function<void(NodeId *trigger, NodeId *other)>;
    using PhysicsJointBreakCallback = std::function<void(NodeId *node)>;
    // A new contact between this body and a solid (non-sensor) one: speed = closing speed along the normal (m/s).
    using PhysicsContactCallback = std::function<void(NodeId *self, NodeId *other, float speed, const vec3 &point)>;

    struct PhysicsNodeState
    {
        NodeId *nodeId = nullptr;
        uint32_t nodeRevision = 0;
        PhysicsBodyDesc desc;
        std::optional<PhysicsBodyType> authoredBodyType; // desc.bodyType before SetBodyType; restored at StopSimulation
        vec3 authoredScale = vec3(1.f);          // cached at AddBody, avoids per-frame glm::length extraction
        const JPH::Shape *cachedShape = nullptr; // ref-counted manually in .cpp; reused across play toggles
        uint32_t joltBodyIdRaw = 0xFFFFFFFF;     // JPH::BodyID raw value
        bool inWorld = false;
        PhysicsTriggerCallback triggerEnterCallback;
        PhysicsTriggerCallback triggerExitCallback;
        PhysicsJointBreakCallback jointBreakCallback;
        PhysicsContactCallback contactCallback;
    };

    struct RaycastResult
    {
        NodeId *node = nullptr;
        vec3 hitPoint;
        vec3 hitNormal;
        float fraction = 1.0f;
    };

    class PhysicsSystem : public ISystem
    {
    public:
        ~PhysicsSystem() override;

        void Init(CommandBuffer *cmd) override;
        void Update() override;
        void Destroy() override;

        // Per-node body management
        void AddBody(Scene &scene, NodeId *node, const PhysicsBodyDesc &desc);
        void RemoveBody(NodeId *node);
        PhysicsBodyDesc *GetBodyDesc(NodeId *node);
        const PhysicsBodyDesc *GetBodyDesc(const NodeId *node) const;
        bool HasBody(const NodeId *node) const;
        void ClearAllBodies();
        void InvalidateShapeCache(NodeId *node);
        void NotifyScaleChanged(Scene &scene, NodeId *node);
        // Update a body's friction/restitution live (no shape re-cook); no-op if the body isn't in-world.
        void SetBodyMaterial(NodeId *node, float friction, float restitution);
        // Move a body to another SceneSettings::physics_layer_names layer, live if it is in the world.
        void SetBodyLayer(NodeId *node, uint8_t layer);

        // Raw static triangle-mesh colliders (streamed terrain tiles): not node-backed, keyed by the
        // returned Jolt body id. Verts are world-space scene vertices; indices are 0-based triples
        // into them. Returns 0xFFFFFFFF on failure. The caller owns the lifecycle (re-cook a sculpted
        // tile = remove + add); StopSimulation/Destroy tears down the Jolt world, so callers re-add on
        // the sim edge like the node path does.
        uint32_t AddStaticMeshBody(const Vertex *verts, uint32_t vertexCount, const uint32_t *indices,
                                   uint32_t indexCount, float friction, float restitution);
        void RemoveStaticMeshBody(uint32_t bodyIdRaw);
        void SetStaticMeshBodyMaterial(uint32_t bodyIdRaw, float friction, float restitution);

        // Runtime API (during simulation)
        void SetLinearVelocity(NodeId *node, const vec3 &vel);
        vec3 GetLinearVelocity(NodeId *node) const;
        void SetAngularVelocity(NodeId *node, const vec3 &vel);
        vec3 GetAngularVelocity(NodeId *node) const;
        void ApplyForce(NodeId *node, const vec3 &force);
        void ApplyImpulse(NodeId *node, const vec3 &impulse);
        void ApplyTorque(NodeId *node, const vec3 &torque);

        // Raycast
        // layerMask: bit i = hit bodies on layer i (SceneSettings::physics_layer_names); all set by default.
        bool Raycast(const vec3 &origin, const vec3 &direction, float maxDistance, RaycastResult &outResult,
                     uint32_t layerMask = 0xFFFFFFFFu) const;

        // Joints (desc.joint): created at StartSimulation once every body is in the world, or at once while
        // simulating when both bodies are in it. Setting a joint replaces the node's previous one.
        void SetJoint(Scene &scene, NodeId *node, const PhysicsJointDesc &joint);
        void RemoveJoint(NodeId *node);
        void SetJointMotor(NodeId *node, bool enabled, float speed, float maxForce);
        // Hinge angle (deg) / slider position (m) from the pose at creation, distance length (m); nullopt without
        // a live joint.
        std::optional<float> GetJointValue(const Scene &scene, NodeId *node) const;
        // Called on the main thread when the joint's force exceeds its breakForce; the joint is gone by then.
        void SetJointBreakCallback(NodeId *node, PhysicsJointBreakCallback callback);

        // Trigger callbacks are invoked on the main thread after the physics step.
        void SetTriggerEnterCallback(NodeId *node, PhysicsTriggerCallback callback);
        void SetTriggerExitCallback(NodeId *node, PhysicsTriggerCallback callback);
        void ClearTriggerCallbacks(NodeId *node);
        void ClearAllTriggerCallbacks();

        // Solid-contact callback (main thread, after the step); nullptr clears it. Cleared with the trigger ones.
        void SetContactCallback(NodeId *node, PhysicsContactCallback callback);
        // Switch a body between Dynamic and Kinematic, live if it is in the world (frozen piece -> falling piece).
        // Static bodies cannot switch; returns false then.
        bool SetBodyType(NodeId *node, PhysicsBodyType type);
        // Drive a kinematic body to this world pose over the next physics step (Jolt MoveKinematic), so it pushes
        // dynamic bodies it sweeps through. The pose holds for every step until the next call.
        void MoveKinematic(NodeId *node, const vec3 &pos, const quat &rot);
        // Teleport the node and its body to this world pose, at rest and awake. SetLocalMatrix alone leaves a
        // simulated body where it was, and the next sync puts the node back on it.
        void SetTransform(Scene &scene, NodeId *node, const vec3 &pos, const quat &rot);
        // World gravity (m/s^2); games at a toy or giant scale set their own.
        void SetGravity(const vec3 &g);

        // Simulation control
        void StartSimulation(Scene &scene);
        void StopSimulation();
        void SetPaused(bool paused) { m_paused = paused; }
        void SetTimeScale(float scale) { m_timeScale = scale; }
        bool IsSimulating() const { return m_simulating; }

    private:
        void PruneInvalidBodies(const Scene &scene);
        void CreateJoltBody(PhysicsNodeState &state, Scene &scene);
        void DestroyJoltBody(PhysicsNodeState &state, bool releaseShape = true);
        void CreateJoint(PhysicsNodeState &state, Scene &scene);
        void RemoveJointsTouching(uint32_t bodyRaw); // owned by, or connected to, this body
        void RemoveJointOf(const NodeId *owner);
        void RemoveAllJoints();
        void CheckJointBreaks(float step);
        void SyncTransformsFromJolt(Scene &scene);
        void QueueTriggerContact(uint32_t body1Raw, uint32_t body2Raw, bool added);
        void DrainTriggerContacts(Scene &scene);
        void ClearTriggerContactState();
        void ClearTriggerContactStateForBody(uint32_t bodyRaw);
        void QueueSolidContact(uint32_t body1Raw, uint32_t body2Raw, float speed, const vec3 &point);
        void DrainSolidContacts(Scene &scene);
        void ApplyKinematicTargets(float step);

        friend class TriggerContactListener;

        struct QueuedTriggerContact
        {
            uint32_t body1Raw = 0xFFFFFFFF;
            uint32_t body2Raw = 0xFFFFFFFF;
            bool added = false;
        };

        struct TriggerPairKey
        {
            uint32_t triggerBodyRaw = 0xFFFFFFFF;
            uint32_t otherBodyRaw = 0xFFFFFFFF;

            bool operator==(const TriggerPairKey &other) const
            {
                return triggerBodyRaw == other.triggerBodyRaw && otherBodyRaw == other.otherBodyRaw;
            }
        };

        struct TriggerPairKeyHash
        {
            size_t operator()(const TriggerPairKey &key) const
            {
                const uint64_t packed = (static_cast<uint64_t>(key.triggerBodyRaw) << 32u) |
                                        static_cast<uint64_t>(key.otherBodyRaw);
                return std::hash<uint64_t>{}(packed);
            }
        };

        std::unordered_map<const NodeId *, size_t> m_nodeToIndex;
        std::unordered_map<uint32_t, size_t> m_bodyIdToIndex;
        std::vector<PhysicsNodeState> m_bodies;
        std::unordered_set<uint32_t> m_staticMeshBodies; // raw (non-node) static colliders, by Jolt body id

        struct LiveJoint
        {
            NodeId *owner = nullptr;
            uint32_t bodyA = 0xFFFFFFFF;                    // owner's body
            uint32_t bodyB = 0xFFFFFFFF;                    // connected body; 0xFFFFFFFF = the world
            JPH::TwoBodyConstraint *constraint = nullptr;   // one reference held here, released on removal
            PhysicsJointType type = PhysicsJointType::None; // at creation; the desc may be edited mid-play
            bool settled = false;                           // the first step after creation may carry a settling impulse: no break check
        };
        std::vector<LiveJoint> m_joints;

        // Persistent scratch — reused every frame to avoid per-frame heap alloc/dealloc
        std::unordered_map<const NodeId *, mat4> m_syncWorldMats;
        std::unordered_map<const NodeId *, mat4> m_syncParentInv;
        std::vector<NodeId *> m_syncChanged;
        std::unordered_set<const NodeId *> m_syncChangedSet;

        // Jolt subsystems (raw pointers — created in Init, destroyed in Destroy)
        JPH::TempAllocatorImpl *m_tempAllocator = nullptr;
        JPH::JobSystem *m_jobSystem = nullptr; // a thread pool, or single-threaded in the browser build
        JPH::PhysicsSystem *m_joltSystem = nullptr;
        TriggerContactListener *m_contactListener = nullptr;

        std::mutex m_triggerContactMutex;
        std::vector<QueuedTriggerContact> m_queuedTriggerContacts;
        std::unordered_set<TriggerPairKey, TriggerPairKeyHash> m_activeTriggerPairs;

        struct QueuedSolidContact
        {
            uint32_t body1Raw = 0xFFFFFFFF;
            uint32_t body2Raw = 0xFFFFFFFF;
            float speed = 0.f;
            vec3 point = vec3(0.f);
        };
        std::vector<QueuedSolidContact> m_queuedSolidContacts; // under m_triggerContactMutex
        // Bodies with a contact callback, by Jolt id: written on the main thread only, read by the contact
        // listener during the step (no writes then).
        std::unordered_set<uint32_t> m_contactBodies;
        struct KinematicTarget
        {
            vec3 pos;
            quat rot;
        };
        std::unordered_map<uint32_t, KinematicTarget> m_kinematicTargets; // by Jolt id

        bool m_simulating = false;
        bool m_paused = false;
        float m_accumulator = 0.0f;
        float m_timeScale = 1.0f;

        // A long frame catches up at most this much physics time (2 steps at the default 30 Hz); the rest is dropped.
        static constexpr float MAX_CATCHUP_SECONDS = 2.0f / 30.0f;
    };
} // namespace pe

#endif // PE_PHYSICS
