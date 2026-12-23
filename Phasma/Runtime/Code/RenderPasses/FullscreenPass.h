#pragma once

#include "API/Command.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/Shader.h"

namespace pe
{
    // The state every fullscreen post pass shares: one triangle, no depth, one colour target.
    inline void ConfigureFullscreenPass(PassInfo &info,
                                        const char *name,
                                        Shader *fragment,
                                        ::PeFormat format,
                                        const BlendState &blend = BlendState::Default)
    {
        info.name = name;
        info.pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl",
                                           .entryPoint = "mainVS",
                                           .stage = PE_SHADER_STAGE_VERTEX});
        info.pFragShader = fragment;
        info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        info.cullMode = PE_CULL_MODE_NONE;
        info.colorBlendAttachments = {blend};
        info.colorFormats = {format};
        info.depthTestEnable = false;
        info.depthWriteEnable = false;
        info.stencilTestEnable = false;
        info.Update();
    }

    // Draws the bound fullscreen pipeline over the whole target; push its constants first.
    inline void DrawFullscreen(CommandBuffer *cmd, const Image &target)
    {
        cmd->SetViewport(0.f, 0.f, target.GetWidth_f(), target.GetHeight_f());
        cmd->SetScissor(0, 0, target.GetWidth(), target.GetHeight());
        cmd->Draw(3, 1, 0, 0);
    }

    inline void MakeSampleable(CommandBuffer *cmd, Image *image, PeBarrierSync stages)
    {
        ImageBarrierInfo barrier{};
        barrier.image = image;
        barrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.stageFlags = stages;
        barrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
        cmd->ImageBarrier(barrier);
    }

    // For passes that read the target they write.
    inline void CopyForSampling(CommandBuffer *cmd, Image *source, Image *copy)
    {
        cmd->CopyImage(source, copy);
        MakeSampleable(cmd, copy, PE_STAGE_FRAGMENT_SHADER);
    }
} // namespace pe
