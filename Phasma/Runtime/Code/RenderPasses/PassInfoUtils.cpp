#include "PassInfoUtils.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Pipeline.h"
#include "API/RHI.h"

namespace pe
{
    void EnsurePassInfo(std::shared_ptr<PassInfo> &info)
    {
        if (!info)
            info = std::make_shared<PassInfo>();
    }

    void RetirePassInfo(std::shared_ptr<PassInfo> &info)
    {
        if (!info)
            return;

        CommandBuffer::RetirePipelines(*info);
        info->DestroyShaders();
        RHII.AddToDeletionQueue([retired = std::move(info)] {});
        info.reset();
    }

    void RebuildComputePass(PassInfo &info,
                            const std::string &name,
                            const std::string &shader,
                            const std::vector<Define> &defines)
    {
        info.name = name;
        info.pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + shader,
                                           .entryPoint = "mainCS",
                                           .stage = PE_SHADER_STAGE_COMPUTE,
                                           .defines = defines});
        info.Update();
    }

    Descriptor *GetFrameSet(PassInfo &info, uint32_t set)
    {
        const auto &sets = info.GetDescriptors(RHII.GetFrameIndex());
        return set < sets.size() ? sets[set] : nullptr;
    }

    void SetBufferIfBound(Descriptor &set, uint32_t binding, Buffer *buffer)
    {
        if (set.HasBinding(binding))
            set.SetBuffer(binding, buffer);
    }

    void SidedPassInfos::EnsureCreated()
    {
        EnsurePassInfo(singleSided);
        EnsurePassInfo(doubleSided);
    }

    void SidedPassInfos::Retire()
    {
        RetirePassInfo(singleSided);
        RetirePassInfo(doubleSided);
    }

    void SidedPassInfos::AppendTo(std::vector<PassInfo *> &passInfos) const
    {
        for (PassInfo *info : {singleSided.get(), doubleSided.get()})
        {
            if (info)
                passInfos.push_back(info);
        }
    }
} // namespace pe
