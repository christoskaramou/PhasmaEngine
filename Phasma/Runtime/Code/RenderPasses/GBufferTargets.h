#pragma once

namespace pe
{
    class CommandBuffer;
    class Image;

    // The render targets of the G-buffer passes, in the MRT order of Shaders/Common/Structures.hlsl.
    struct GBufferTargets
    {
        Image *normal = nullptr;
        Image *albedo = nullptr;
        Image *srm = nullptr;      // specular, roughness, metallic, transmission
        Image *velocity = nullptr; // only while a pass reads motion
        Image *emissive = nullptr;
        Image *transparency = nullptr;
        Image *visibility = nullptr; // only for the opaque pass, while clusters or MaterialX need it
        Image *depth = nullptr;

        void Acquire(bool withVisibility);

        // Color targets in MRT order, without the visibility payload.
        std::vector<Image *> GetSurfaceTargets() const;
        std::vector<::PeFormat> GetColorFormats() const;

        // Depth and visibility always load: the depth prepass wrote them.
        std::vector<Attachment> GetAttachments(PeLoadOp surfaceLoadOp) const;

        void SetFullViewport(CommandBuffer *cmd) const;
    };
} // namespace pe
