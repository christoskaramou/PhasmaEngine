#include "Render/RenderPassShaderReload.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Shader.h"
#include "RenderPasses/LightPass.h"

namespace pe
{
    namespace
    {
        size_t s_shaderReloadRevision = 0;

        bool ShaderReadsFile(Shader *shader, size_t fileHash)
        {
            if (shader->GetPathID() == fileHash)
                return true;

            for (const std::string &include : shader->GetCache().GetIncludes())
            {
                if (static_cast<size_t>(StringHash(include)) == fileHash)
                    return true;
            }

            return false;
        }

        void AddUniqueShader(std::vector<Shader *> &shaders, Shader *shader)
        {
            if (!shader)
                return;

            if (std::find(shaders.begin(), shaders.end(), shader) == shaders.end())
                shaders.push_back(shader);
        }

        struct PassInfoShaderState
        {
            Shader *comp = nullptr;
            Shader *vert = nullptr;
            Shader *frag = nullptr;
            Shader *task = nullptr;
            Shader *mesh = nullptr;
            Shader *rayGen = nullptr;
            std::vector<Shader *> miss;
            std::vector<HitGroup> hitGroups;
            uint32_t maxRecursionDepth = 1;

            std::vector<Shader *> GetShaders() const
            {
                std::vector<Shader *> shaders;
                AddUniqueShader(shaders, comp);
                AddUniqueShader(shaders, vert);
                AddUniqueShader(shaders, frag);
                AddUniqueShader(shaders, task);
                AddUniqueShader(shaders, mesh);
                AddUniqueShader(shaders, rayGen);
                for (Shader *shader : miss)
                    AddUniqueShader(shaders, shader);
                for (const HitGroup &hitGroup : hitGroups)
                {
                    AddUniqueShader(shaders, hitGroup.closestHit);
                    AddUniqueShader(shaders, hitGroup.anyHit);
                    AddUniqueShader(shaders, hitGroup.intersection);
                }
                return shaders;
            }

            bool Matches(std::optional<size_t> changedShaderHash) const
            {
                if (!changedShaderHash.has_value())
                    return true;

                for (Shader *shader : GetShaders())
                    if (ShaderReadsFile(shader, changedShaderHash.value()))
                        return true;

                return false;
            }

            void Restore(PassInfo &info) const
            {
                info.pCompShader = comp;
                info.pVertShader = vert;
                info.pFragShader = frag;
                info.pTaskShader = task;
                info.pMeshShader = mesh;
                info.acceleration.rayGen = rayGen;
                info.acceleration.miss = miss;
                info.acceleration.hitGroups = hitGroups;
                info.acceleration.maxRecursionDepth = maxRecursionDepth;
            }
        };

        PassInfoShaderState CaptureShaderState(const PassInfo &info)
        {
            PassInfoShaderState state;
            state.comp = info.pCompShader;
            state.vert = info.pVertShader;
            state.frag = info.pFragShader;
            state.task = info.pTaskShader;
            state.mesh = info.pMeshShader;
            state.rayGen = info.acceleration.rayGen;
            state.miss = info.acceleration.miss;
            state.hitGroups = info.acceleration.hitGroups;
            state.maxRecursionDepth = info.acceleration.maxRecursionDepth;
            return state;
        }

        std::vector<PassInfoShaderState> CaptureShaderStates(const std::vector<PassInfo *> &passInfos)
        {
            std::vector<PassInfoShaderState> states;
            states.reserve(passInfos.size());
            for (const PassInfo *info : passInfos)
                states.push_back(CaptureShaderState(*info));
            return states;
        }

        std::vector<Shader *> CollectShaders(const std::vector<PassInfoShaderState> &states)
        {
            std::vector<Shader *> shaders;
            for (const PassInfoShaderState &state : states)
                for (Shader *shader : state.GetShaders())
                    AddUniqueShader(shaders, shader);
            return shaders;
        }

        bool ContainsShader(const std::vector<Shader *> &shaders, Shader *shader)
        {
            return std::find(shaders.begin(), shaders.end(), shader) != shaders.end();
        }

        bool MatchesShaderHash(const std::vector<PassInfoShaderState> &states,
                               std::optional<size_t> changedShaderHash)
        {
            for (const PassInfoShaderState &state : states)
                if (state.Matches(changedShaderHash))
                    return true;
            return false;
        }

        void DestroyShadersNotIn(const std::vector<Shader *> &candidates, const std::vector<Shader *> &keep)
        {
            std::vector<Shader *> destroyed;
            for (Shader *shader : candidates)
            {
                if (!shader || ContainsShader(keep, shader) || ContainsShader(destroyed, shader))
                    continue;

                destroyed.push_back(shader);
                Shader *doomed = shader;
                Shader::Destroy(doomed);
            }
        }

        void RestoreShaderStates(const std::vector<PassInfo *> &passInfos,
                                 const std::vector<PassInfoShaderState> &states)
        {
            for (size_t i = 0; i < passInfos.size() && i < states.size(); ++i)
                states[i].Restore(*passInfos[i]);
        }

        std::vector<size_t> CaptureHashes(const std::vector<PassInfo *> &passInfos)
        {
            std::vector<size_t> hashes;
            hashes.reserve(passInfos.size());
            for (const PassInfo *info : passInfos)
                hashes.push_back(info->GetHash());
            return hashes;
        }

        std::vector<uint64_t> CaptureDescriptorGenerations(const std::vector<PassInfo *> &passInfos)
        {
            std::vector<uint64_t> generations;
            generations.reserve(passInfos.size());
            for (const PassInfo *info : passInfos)
                generations.push_back(info->GetDescriptorsGeneration());

            return generations;
        }

        void DestroyDescriptorSets(std::vector<std::vector<Descriptor *>> &descriptorsPF)
        {
            for (auto &descriptors : descriptorsPF)
            {
                for (auto &descriptor : descriptors)
                    Descriptor::Destroy(descriptor);
            }

            descriptorsPF.clear();
        }

        struct StashedPassDescriptors
        {
            std::vector<std::vector<std::vector<Descriptor *>>> byPass;

            explicit StashedPassDescriptors(const std::vector<PassInfo *> &passInfos)
            {
                byPass.reserve(passInfos.size());
                for (PassInfo *info : passInfos)
                    byPass.push_back(info->TakeDescriptors());
            }

            ~StashedPassDescriptors()
            {
                for (auto &descriptorsPF : byPass)
                    DestroyDescriptorSets(descriptorsPF);
            }
        };

        // The pipeline cache is keyed by PassInfo::GetHash (shader contents, cached descriptor layouts, fixed-function
        // state), so a pass whose hash survived the reload keeps its pipelines. Rebuilding them all took 18 s per
        // reload on Vulkan with a MaterialX RT hit group: the driver never caches RT pipelines with descriptor heaps.
        void RetireChangedPipelines(const std::vector<PassInfo *> &passInfos, const std::vector<size_t> &oldHashes)
        {
            for (size_t i = 0; i < passInfos.size(); ++i)
            {
                if (static_cast<size_t>(passInfos[i]->GetHash()) != oldHashes[i])
                    CommandBuffer::RetirePipelines(*passInfos[i]);
            }
        }

        void CommitReloadDescriptors(const std::vector<PassInfo *> &passInfos,
                                     StashedPassDescriptors &oldDescriptors,
                                     const std::vector<uint64_t> &oldGenerations)
        {
            for (size_t i = 0; i < passInfos.size(); ++i)
            {
                if (passInfos[i]->GetDescriptorsGeneration() == oldGenerations[i])
                    passInfos[i]->RestoreDescriptors(std::move(oldDescriptors.byPass[i]));
                else
                {
                    // A live variant switch replaces every frame's sets while earlier frames can still use them.
                    RHII.AddToDeletionQueue([retired = std::move(oldDescriptors.byPass[i])]() mutable
                                            { DestroyDescriptorSets(retired); });
                }
            }
        }

        void RestoreReloadDescriptors(const std::vector<PassInfo *> &passInfos,
                                      StashedPassDescriptors &oldDescriptors)
        {
            for (size_t i = 0; i < passInfos.size(); ++i)
                passInfos[i]->RestoreDescriptors(std::move(oldDescriptors.byPass[i]));
        }

        bool CaptureLightingDescriptorsBound(const IRenderPassComponent &renderPass)
        {
            if (const auto *opaque = dynamic_cast<const LightOpaquePass *>(&renderPass))
                return opaque->AreDescriptorsBound();

            if (const auto *transparent = dynamic_cast<const LightTransparentPass *>(&renderPass))
                return transparent->AreDescriptorsBound();

            return true;
        }

        void RestoreLightingDescriptorsBound(IRenderPassComponent &renderPass, bool bound)
        {
            if (auto *opaque = dynamic_cast<LightOpaquePass *>(&renderPass))
                opaque->SetDescriptorsBound(bound);
            else if (auto *transparent = dynamic_cast<LightTransparentPass *>(&renderPass))
                transparent->SetDescriptorsBound(bound);
        }
    } // namespace

    size_t ShaderReloadRevision()
    {
        return s_shaderReloadRevision;
    }

    bool ReloadRenderPassShaders(IRenderPassComponent &renderPass, std::optional<size_t> changedShaderHash)
    {
        std::vector<PassInfo *> passInfos;
        for (PassInfo *info : renderPass.GetPassInfos())
        {
            if (info && std::find(passInfos.begin(), passInfos.end(), info) == passInfos.end())
                passInfos.push_back(info);
        }

        if (passInfos.empty())
            return false;

        const std::vector<PassInfoShaderState> oldStates = CaptureShaderStates(passInfos);
        const std::vector<Shader *> oldShaders = CollectShaders(oldStates);
        if (oldShaders.empty())
            return false;

        if (!MatchesShaderHash(oldStates, changedShaderHash))
            return false;

        const std::vector<size_t> oldHashes = CaptureHashes(passInfos);
        const std::vector<uint64_t> oldGenerations = CaptureDescriptorGenerations(passInfos);
        const bool hadBoundLightingDescriptors = CaptureLightingDescriptorsBound(renderPass);
        StashedPassDescriptors oldDescriptors(passInfos);
        std::vector<Shader *> newShaders;

        try
        {
            renderPass.UpdatePassInfo();
            renderPass.UpdateDescriptorSets();

            if (hadBoundLightingDescriptors && !CaptureLightingDescriptorsBound(renderPass))
                throw std::runtime_error("Lighting descriptors unavailable during shader reload");

            const std::vector<PassInfoShaderState> newStates = CaptureShaderStates(passInfos);
            newShaders = CollectShaders(newStates);
        }
        catch (const std::exception &)
        {
            const std::vector<PassInfoShaderState> currentStates = CaptureShaderStates(passInfos);
            DestroyShadersNotIn(CollectShaders(currentStates), oldShaders);
            RestoreShaderStates(passInfos, oldStates);
            RestoreReloadDescriptors(passInfos, oldDescriptors);
            RestoreLightingDescriptorsBound(renderPass, hadBoundLightingDescriptors);
            RetireChangedPipelines(passInfos, oldHashes);
            return false;
        }

        // All fallible reload work has succeeded; commit ownership without entering rollback.
        CommitReloadDescriptors(passInfos, oldDescriptors, oldGenerations);
        DestroyShadersNotIn(oldShaders, newShaders);
        RetireChangedPipelines(passInfos, oldHashes);
        return true;
    }

    void ReloadRenderPassShaders(const OrderedMap<size_t, IRenderPassComponent *> &renderPassComponents,
                                 std::optional<size_t> changedShaderHash)
    {
        RHII.WaitDeviceIdle();

        // A failed variant can depend on includes absent from the working shader.
        ++s_shaderReloadRevision;

        for (auto &renderPassComponent : renderPassComponents)
        {
            if (renderPassComponent)
                ReloadRenderPassShaders(*renderPassComponent, changedShaderHash);
        }
    }
} // namespace pe
