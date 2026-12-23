#pragma once

#include "API/RHI.h"
#include "Camera/Camera.h"

namespace pe
{
    // Tells effects that reuse the previous frame whether the camera moved on from it or cut to a new view.
    class CameraContinuity
    {
    public:
        // Call once per frame the effect runs. False on its first frame, after a frame without a call and on a cut.
        bool Advance(const Camera &camera)
        {
            const uint32_t frame = RHII.GetFrameCounter();
            const vec3 position = camera.GetPosition();
            const vec3 front = camera.GetFront();
            const float step = length(position - m_position);

            const bool consecutive = frame - m_frame <= 1u;
            const bool sameCamera = &camera == m_camera;
            const bool sameProjection = camera.IsOrthographic() == m_orthographic;
            const bool turned = dot(front, m_front) < kCutCosine;
            const bool teleported = step > kTeleportDistance && step > kTeleportSpeedup * m_step;

            m_camera = &camera;
            m_frame = frame;
            m_position = position;
            m_front = front;
            m_step = sameCamera && consecutive ? step : 0.f;
            m_orthographic = camera.IsOrthographic();
            return consecutive && sameCamera && sameProjection && !turned && !teleported;
        }

    private:
        // ponytail: scripts give no cut signal, so one is inferred from a single frame's movement: a turn of more than
        // 30 degrees, or a long step that is also sudden (steady fast flight is not a cut). A shorter cut needs a signal.
        static constexpr float kCutCosine = 0.8660254f;
        static constexpr float kTeleportDistance = 10.f;
        static constexpr float kTeleportSpeedup = 4.f;

        const Camera *m_camera = nullptr;
        uint32_t m_frame = 0;
        vec3 m_position{0.f};
        vec3 m_front{0.f};
        float m_step = 0.f;
        bool m_orthographic = false;
    };
} // namespace pe
