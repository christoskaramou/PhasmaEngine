// Bound only in the camera pass, never while rasterizing the subjects themselves.
[[vk::binding(13, 0)]] Texture2D<float> subjectDepth : register(t13, space0);

bool PeSubjectHole(float3 position, float direction)
{
    // +/-1 is capsule only; +/-2 also enables the subject image. Keep the sign for the capsule.
    if (abs(direction) < 2.0f)
        return false;

    const float subject = subjectDepth.Load(int3(int2(position.xy), 0));
    const float farDepth = direction > 0.0f ? 0.0f : 1.0f;
    return subject != farDepth && (position.z - subject) * direction > 0.0f;
}
