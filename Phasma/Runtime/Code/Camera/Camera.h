#pragma once

namespace pe
{
    struct NodeId;

    struct CameraRuntimeCallbacks
    {
        float (*getAspect)() = nullptr;
        bool (*updateProjectionJitter)(vec2 &jitter) = nullptr;
    };

    [[nodiscard]] CameraRuntimeCallbacks CreateDefaultCameraRuntimeCallbacks();
    void SetCameraRuntimeCallbacks(CameraRuntimeCallbacks callbacks);

    enum class CameraProjectionMode
    {
        Perspective,
        Orthographic
    };

    class Camera : public IComponent
    {
    public:
        struct Plane
        {
            float normal[3];
            float d;
        };

        Camera();

        void Update();
        void UpdateProjection(bool rollPrevious = true);
        inline float FovyToFovx(float fovy) const { return 2.0f * atan(tan(fovy * 0.5f) * GetAspect()); } // In radians
        inline float FovxToFovy(float fovx) const { return 2.0f * atan(tan(fovx * 0.5f) / GetAspect()); } // In radians
        inline float Fovy() const { return 2.0f * atan(tan(m_fovx * 0.5f) / GetAspect()); }
        inline float Fovx() const { return m_fovx; }
        float GetAspect() const;
        void UpdateView(bool rollPrevious = true);
        vec3 WorldFront() const;
        vec3 WorldRight() const;
        vec3 WorldUp() const;
        void Move(CameraDirection direction, float speed);
        void Rotate(float xoffset, float yoffset);
        void ExtractFrustum() const;
        bool PointInFrustum(const vec3 &point, float radius) const;
        bool AABBInFrustum(const AABB &aabb) const;
        const std::array<Plane, 6> &GetFrustumPlanes() const
        {
            EnsureDerivedCurrent();
            return m_frustum;
        }
        void Destroy() override;
        inline mat4 GetView() const
        {
            EnsureDerivedCurrent();
            return m_view;
        }
        inline mat4 GetPreviousView() const { return m_previousView; }
        inline mat4 GetProjection() const
        {
            EnsureDerivedCurrent();
            return m_projection;
        }
        inline mat4 GetProjectionNoJitter() const
        {
            EnsureDerivedCurrent();
            return m_projectionNoJitter;
        }
        inline mat4 GetViewProjection() const
        {
            EnsureDerivedCurrent();
            return m_viewProjection;
        }
        inline mat4 GetPreviousViewProjection() const { return m_previousViewProjection; }
        // Current NDC -> previous NDC for the infinitely distant sky, which writes no velocity.
        mat4 GetSkyReprojection() const;
        inline mat4 GetInvView() const
        {
            EnsureDerivedCurrent();
            return m_invView;
        }
        inline mat4 GetInvProjection() const
        {
            EnsureDerivedCurrent();
            return m_invProjection;
        }
        inline mat4 GetInvViewProjection() const
        {
            EnsureDerivedCurrent();
            return m_invViewProjection;
        }
        // Reverse-Z: ndc in [-1,1], near z = 1, far z = 0.
        bool BuildWorldRayFromNdc(float ndcX, float ndcY, vec3 &origin, vec3 &dir) const;
        inline vec3 GetPosition() const { return m_position; }
        inline vec3 GetFront() const
        {
            EnsureDerivedCurrent();
            return m_front;
        }
        inline vec3 GetRight() const
        {
            EnsureDerivedCurrent();
            return m_right;
        }
        inline vec3 GetUp() const
        {
            EnsureDerivedCurrent();
            return m_up;
        }
        inline float GetNearPlane() const { return m_nearPlane; }
        // Perspective is infinite reverse-Z; far plane is used by orthographic projection.
        inline float GetFarPlane() const { return m_farPlane; }
        inline float GetRotationSpeed() const { return m_rotationSpeed; }
        inline float GetSpeed() const { return m_speed; }
        inline vec3 GetEuler() const { return m_euler; }
        inline CameraProjectionMode GetProjectionMode() const { return m_projectionMode; }
        inline bool IsOrthographic() const { return m_projectionMode == CameraProjectionMode::Orthographic; }
        inline float GetOrthographicSize() const { return m_orthographicSize; }
        // Lens, for depth of field: the focal length follows from the vertical field of view and the sensor height.
        inline float GetFStop() const { return m_fStop; }
        inline float GetFocusDistance() const { return m_focusDistance; } // metres; 0 focuses on the screen centre
        inline float GetSensorHeight() const { return m_sensorHeight; }   // millimetres
        inline void SetFStop(float fStop) { m_fStop = std::max(0.5f, fStop); }
        inline void SetFocusDistance(float distance) { m_focusDistance = std::max(0.0f, distance); }
        inline void SetSensorHeight(float millimetres) { m_sensorHeight = std::max(1.0f, millimetres); }
        inline bool IsDirty() const { return m_dirty; }
        inline void SetPosition(const vec3 &position)
        {
            m_position = position;
            m_dirty = true;
            m_derivedDirty = true;
        }
        inline void SetEuler(const vec3 &euler)
        {
            m_euler = euler;
            m_orientation = quat(m_euler);
            m_dirty = true;
            m_derivedDirty = true;
        }
        inline void SetRotationSpeed(float speed) { m_rotationSpeed = speed; }
        inline void SetSpeed(float speed) { m_speed = speed; }
        inline void SetNearPlane(float nearPlane)
        {
            m_nearPlane = nearPlane;
            m_dirty = true;
            m_derivedDirty = true;
        }
        inline void SetFarPlane(float farPlane)
        {
            m_farPlane = farPlane;
            m_dirty = true;
            m_derivedDirty = true;
        }
        inline void SetFovx(float fovx)
        {
            m_fovx = fovx;
            m_dirty = true;
            m_derivedDirty = true;
        }
        inline void SetProjectionMode(CameraProjectionMode mode)
        {
            m_projectionMode = mode;
            m_dirty = true;
            m_derivedDirty = true;
        }
        inline void SetOrthographic(bool enabled)
        {
            m_projectionMode = enabled ? CameraProjectionMode::Orthographic : CameraProjectionMode::Perspective;
            m_dirty = true;
            m_derivedDirty = true;
        }
        inline void SetOrthographicSize(float size)
        {
            m_orthographicSize = std::max(0.001f, size);
            m_dirty = true;
            m_derivedDirty = true;
        }
        inline void SetProjJitter(const vec2 &jitter)
        {
            m_projJitter = jitter;
            m_dirty = true;
            m_derivedDirty = true;
        }
        inline void SetPrevProjJitter(const vec2 &prevJitter)
        {
            m_prevProjJitter = prevJitter;
            m_dirty = true;
        }

        inline vec2 GetProjJitter() const { return m_projJitter; }
        inline vec2 GetPrevProjJitter() const { return m_prevProjJitter; }

        inline const std::string &GetName() const { return m_name; }
        inline void SetName(const std::string &name) { m_name = name; }

        inline NodeId *GetNodeId() const { return m_nodeId; }
        inline void SetNodeId(NodeId *node) { m_nodeId = node; }

    private:
        void ComputeProjectionNoJitter() const;
        void EnsureDerivedCurrent() const;

        std::string m_name;
        NodeId *m_nodeId = nullptr;
        mutable mat4 m_view;
        mat4 m_previousView;
        mat4 m_committedView;
        mutable mat4 m_projection;
        mat4 m_previousProjection;
        mat4 m_committedProjection;
        mutable mat4 m_projectionNoJitter;
        mutable mat4 m_viewProjection;
        mat4 m_previousViewProjection;
        mat4 m_committedViewProjection;
        mutable mat4 m_invView;
        mutable mat4 m_invProjection;
        mutable mat4 m_invViewProjection;
        quat m_orientation;
        vec3 m_position, m_euler, m_worldOrientation;
        mutable vec3 m_front, m_right, m_up;
        float m_nearPlane, m_farPlane, m_fovx, m_rotationSpeed, m_speed;
        CameraProjectionMode m_projectionMode = CameraProjectionMode::Perspective;
        float m_orthographicSize = 10.0f;
        float m_fStop = 2.8f;
        float m_focusDistance = 0.0f;
        float m_sensorHeight = 24.0f; // full-frame 35 mm
        mutable std::array<Plane, 6> m_frustum{};
        vec2 m_projJitter;
        vec2 m_prevProjJitter;
        vec2 m_committedProjJitter;
        uint32_t m_matrixRollFrame = UINT32_MAX; // Frame the previous-matrix roll last ran on
        bool m_dirty = true;
        mutable bool m_derivedDirty = true;
    };

    bool ProjectWorldToViewportRect(const vec3 &world, const mat4 &viewProj, float minX, float minY, float width,
                                    float height, float &screenX, float &screenY);
} // namespace pe
