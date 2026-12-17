#pragma once

#include <array>
#include <map>
#include <memory>
#include <vector>

#include "RenderPasses/ModulePipelines.h"

namespace pe
{
    class Buffer;
    class CommandBuffer;
    class PassInfo;
    class Scene;
    struct CutawayConstants;

    // Each raster pass owns its pipelines/descriptors; pass Update() runs concurrently.
    class OpenPBRMask : public ModulePipelines
    {
    public:
        explicit OpenPBRMask(bool subjects = false) : m_subjects(subjects) {}

        void Sync(Scene &scene, bool shadow = false);
        bool IsActive() const { return m_active; } // synced for the scene's mask modules since the last Clear
        std::vector<std::function<void(PassInfo &)>> ModuleBuilders(uint32_t module) const override;
        void AdoptModule(uint32_t module, const std::vector<std::shared_ptr<PassInfo>> &infos) override;
        bool HasModule(uint32_t module) const override { return m_modules.contains(module); }
        size_t GetModuleCount() const { return m_modules.size(); }
        void Update(Scene &scene, Buffer *meshConstants = nullptr);
        void Rebuild();
        void AppendPassInfos(std::vector<PassInfo *> &infos) const;
        void Prepare(CommandBuffer *cmd, Scene &scene) const;
        void Draw(CommandBuffer *cmd, Scene &scene, Buffer *indirect, Buffer *counters,
                  uint32_t counter, uint32_t capacity, bool doubleSided, const mat4 *lightVP = nullptr,
                  size_t indirectOffset = 0, const CutawayConstants *cutaway = nullptr, bool subject = false) const;
        void Clear();

    private:
        std::function<void(PassInfo &)> Builder(uint32_t module, bool doubleSided, bool subject = false) const;
        void BindFrame(PassInfo &info, Scene &scene, Buffer *meshConstants);

        bool m_subjects;
        bool m_shadow = false;
        bool m_active = false;
        std::map<uint32_t, std::array<std::shared_ptr<PassInfo>, 4>> m_modules;
    };
} // namespace pe
