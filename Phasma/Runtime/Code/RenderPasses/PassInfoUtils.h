#pragma once

#include "API/Shader.h"

namespace pe
{
    class Buffer;
    class Descriptor;
    class PassInfo;

    void EnsurePassInfo(std::shared_ptr<PassInfo> &info);

    // Drops a pass info that in-flight frames may still use: its pipelines and descriptor sets go with the last frame.
    void RetirePassInfo(std::shared_ptr<PassInfo> &info);

    // Rebuilds a compute pass in place. ReloadRenderPassShaders puts the running shader back when the source fails.
    void RebuildComputePass(PassInfo &info,
                            const std::string &name,
                            const std::string &shader,
                            const std::vector<Define> &defines);

    // The descriptor set of this frame slot, or null while the shaders have none.
    Descriptor *GetFrameSet(PassInfo &info, uint32_t set = 0);

    // Shader variants keep a binding only when they read it.
    void SetBufferIfBound(Descriptor &set, uint32_t binding, Buffer *buffer);

    // The two cull modes of one mesh pipeline.
    struct SidedPassInfos
    {
        std::shared_ptr<PassInfo> singleSided;
        std::shared_ptr<PassInfo> doubleSided;

        void EnsureCreated();
        void Retire();
        void AppendTo(std::vector<PassInfo *> &passInfos) const;
        PassInfo &For(bool wantDoubleSided) const { return wantDoubleSided ? *doubleSided : *singleSided; }
    };
} // namespace pe
