#include "GBufferTargets.h"
#include "API/Command.h"
#include "API/Image.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"

namespace pe
{
    namespace
    {
        Attachment MakeAttachment(Image *image, PeLoadOp loadOp)
        {
            Attachment attachment{};
            attachment.image = image;
            attachment.loadOp = loadOp;
            attachment.storeOp = PE_STORE_OP_STORE;
            return attachment;
        }
    } // namespace

    void GBufferTargets::Acquire(bool withVisibility)
    {
        SceneRendererHost &host = RequireActiveSceneRendererHost();
        normal = host.GetRenderTarget("normal");
        albedo = host.GetRenderTarget("albedo");
        srm = host.GetRenderTarget("srm");
        velocity = host.GetRenderTarget("velocity");
        emissive = host.GetRenderTarget("emissive");
        transparency = host.GetRenderTarget("transparency");
        visibility = withVisibility ? host.GetRenderTarget("visibility") : nullptr;
        depth = host.GetDepthStencilTarget("depthStencil");
    }

    std::vector<Image *> GBufferTargets::GetSurfaceTargets() const
    {
        std::vector<Image *> targets{normal, albedo, srm};
        if (velocity)
            targets.push_back(velocity);

        targets.push_back(emissive);
        targets.push_back(transparency);
        return targets;
    }

    std::vector<::PeFormat> GBufferTargets::GetColorFormats() const
    {
        std::vector<::PeFormat> formats;
        for (const Image *target : GetSurfaceTargets())
            formats.push_back(target->GetFormat());

        if (visibility)
            formats.push_back(visibility->GetFormat());

        return formats;
    }

    std::vector<Attachment> GBufferTargets::GetAttachments(PeLoadOp surfaceLoadOp) const
    {
        std::vector<Attachment> attachments;
        for (Image *target : GetSurfaceTargets())
            attachments.push_back(MakeAttachment(target, surfaceLoadOp));

        if (visibility)
            attachments.push_back(MakeAttachment(visibility, PE_LOAD_OP_LOAD));

        attachments.push_back(MakeAttachment(depth, PE_LOAD_OP_LOAD));
        return attachments;
    }

    void GBufferTargets::SetFullViewport(CommandBuffer *cmd) const
    {
        cmd->SetViewport(0.f, 0.f, depth->GetWidth_f(), depth->GetHeight_f());
        cmd->SetScissor(0, 0, depth->GetWidth(), depth->GetHeight());
    }
} // namespace pe
