#include "OpenPBRMask.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Render/SceneRenderTargets.h"
#include "RenderPasses/DepthPass.h"
#include "Scene/OpenPBRMaterial.h"
#include "Scene/Scene.h"
#include <cstring>

namespace pe
{
    namespace
    {
        struct PushConstants_OpenPBRMask
        {
            uint32_t jointsCount;
            uint32_t verticesOffset;
            uint32_t moduleIndex;
            uint32_t shape; // the module's slot in its shape group
            vec4 cameraPosition;
            // Shadow: lightViewProjection. Camera: three flat cutaway vectors and padding.
            alignas(16) unsigned char projection[sizeof(mat4)];
        };

        static_assert(sizeof(PushConstants_OpenPBRMask) == 96);
        static_assert(offsetof(PushConstants_OpenPBRMask, projection) == 32);
        static_assert(sizeof(CutawayConstants) == 48);
    } // namespace

    std::function<void(PassInfo &)> OpenPBRMask::Builder(uint32_t module, bool doubleSided, bool subject) const
    {
        const auto &settings = Settings::Get<SceneSettings>();
        return [module,
                doubleSided,
                subject,
                shadow = m_shadow,
                depthBias = std::array<float, 3>{settings.depth_bias[0], settings.depth_bias[1], settings.depth_bias[2]},
                depthFormat = RHII.GetDepthFormat(),
                source = GetOpenPBRPassSources(GetOpenPBRModule(module)).mask](PassInfo &info)
        {
            std::vector<Define> defines;
            if (shadow)
                defines.push_back({"PE_MASK_SHADOW", "1"});

            if (subject)
                defines.push_back({"PE_SUBJECT_DEPTH", "1"});

            info.name = "OpenPBRMask_" + std::to_string(module) + (shadow ? "_shadow" : subject ? "_subject"
                                                                                                : "_depth");
            // The old shaders are the caller's: every rebuild path destroys them through GetPassInfos() before
            // UpdatePassInfo, except hot reload, which destroys the ones it replaced afterwards.
            info.pVertShader = Shader::Create({
                .sourcePath = Path::RuntimeAssets + "Shaders/MaterialX/MaterialMaskVS.hlsl",
                .entryPoint = "mainVS",
                .stage = PE_SHADER_STAGE_VERTEX,
                .defines = defines,
            });
            info.pFragShader = Shader::Create({
                .sourcePath = source,
                .entryPoint = "mainPS",
                .stage = PE_SHADER_STAGE_FRAGMENT,
                .defines = defines,
            });
            info.cullMode = doubleSided || shadow ? PE_CULL_MODE_NONE : PE_CULL_MODE_FRONT;
            info.depthFormat = depthFormat;
            info.depthTestEnable = true;
            info.depthWriteEnable = true;
            info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            if (shadow)
            {
                info.depthBiasEnable = true;
                info.depthBiasConstantFactor = depthBias[0];
                info.depthBiasClamp = depthBias[1];
                info.depthBiasSlopeFactor = depthBias[2];
                info.dynamicStates.push_back(PE_DYNAMIC_STATE_DEPTH_BIAS);
            }
            else if (!subject)
            {
                info.colorFormats = {PE_FORMAT_R32G32B32A32_UINT};
                info.colorBlendAttachments = {BlendState(false, PE_BLEND_FACTOR_ONE, PE_BLEND_FACTOR_ZERO,
                                                         PE_BLEND_OP_ADD, PE_BLEND_FACTOR_ONE, PE_BLEND_FACTOR_ZERO,
                                                         PE_BLEND_OP_ADD, PE_COLOR_COMPONENT_RGBA)};
            }

            info.Update();
        };
    }

    std::vector<std::function<void(PassInfo &)>> OpenPBRMask::ModuleBuilders(uint32_t module) const
    {
        if (m_shadow)
            return {Builder(module, false)};

        if (m_subjects)
            return {Builder(module, false), Builder(module, true),
                    Builder(module, false, true), Builder(module, true, true)};

        return {Builder(module, false), Builder(module, true)};
    }

    void OpenPBRMask::AdoptModule(uint32_t module, const std::vector<std::shared_ptr<PassInfo>> &infos)
    {
        std::array<std::shared_ptr<PassInfo>, 4> variants;
        std::copy_n(infos.begin(), std::min(infos.size(), variants.size()), variants.begin());
        m_modules.emplace(module, std::move(variants));
    }

    // Drops modules the scene no longer uses; new ones arrive through AdoptModule (SceneRendererCore::SyncModulePipelines),
    // so a mesh whose module is still building draws no mask.
    void OpenPBRMask::Sync(Scene &scene, bool shadow)
    {
        if (m_shadow != shadow)
            Clear();
        m_shadow = shadow;

        if (!SceneUsesOpenPBR())
        {
            Clear();
            return;
        }

        m_active = true;
        const auto &modules = scene.GetOpenPBRMaskModules();
        for (auto it = m_modules.begin(); it != m_modules.end();)
        {
            if (std::find(modules.begin(), modules.end(), it->first) == modules.end())
            {
                for (const auto &info : it->second)
                    RetireModulePassInfo(info);
                it = m_modules.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    // meshConstants: a pass-owned copy (VirtualShadowMapPass masks dynamic or static casters in it), else the scene's.
    void OpenPBRMask::Update(Scene &scene, Buffer *meshConstants)
    {
        for (const auto &[module, variants] : m_modules)
        {
            for (const auto &info : variants)
            {
                if (info)
                    BindFrame(*info, scene, meshConstants);
            }
        }
    }

    // Set 1 is the RHI's shared scene texture table, written by Scene::UpdateImageViews.
    void OpenPBRMask::BindFrame(PassInfo &info, Scene &scene, Buffer *meshConstants)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        const auto &sets = info.GetDescriptors(frame);
        Descriptor *set = sets[0];
        if (set->HasBinding(0))
            set->SetBuffer(0, scene.GetUniforms(frame));
        if (set->HasBinding(1))
            set->SetBuffer(1, meshConstants ? meshConstants : scene.GetMeshConstants());
        if (set->HasBinding(2))
            set->SetBuffer(2, scene.GetIndirectAll());
        if (set->HasBinding(3))
            set->SetBuffer(3, scene.GetOpenPBRSkinningBinding(frame));
        if (set->HasBinding(4))
            set->SetBuffer(4, scene.GetBuffer());
        if (set->HasBinding(5))
            set->SetBuffer(5, scene.GetMaterialByteBuffer());
        if (set->HasBinding(6))
            set->SetSamplers(6, scene.GetOpenPBRSamplers());
        BindSubjectDepth(*set);
        set->Update();
    }

    void OpenPBRMask::Rebuild()
    {
        m_moduleGeneration++; // a module build prepared before this rebuild is stale
        if (!SceneUsesOpenPBR())
            return;

        for (const auto &[module, variants] : m_modules)
        {
            for (uint32_t side = 0; side < variants.size(); ++side)
            {
                if (variants[side])
                    Builder(module, (side & 1u) != 0u, side >= 2u)(*variants[side]);
            }
        }
    }

    void OpenPBRMask::AppendPassInfos(std::vector<PassInfo *> &infos) const
    {
        for (const auto &[module, variants] : m_modules)
        {
            for (const auto &info : variants)
            {
                if (info)
                    infos.push_back(info.get());
            }
        }
    }

    void OpenPBRMask::Prepare(CommandBuffer *cmd, Scene &scene) const
    {
        if (m_modules.empty())
            return;

        cmd->BufferBarrier({.buffer = scene.GetBuffer(),
                            .stageMask = PE_STAGE_VERTEX_INPUT | PE_STAGE_VERTEX_SHADER |
                                         PE_STAGE_FRAGMENT_SHADER | PE_STAGE_COMPUTE_SHADER,
                            .accessMask = PE_ACCESS_VERTEX_ATTRIBUTE_READ | PE_ACCESS_INDEX_READ |
                                          PE_ACCESS_SHADER_READ});
    }

    void OpenPBRMask::Draw(CommandBuffer *cmd, Scene &scene, Buffer *indirect, Buffer *counters,
                           uint32_t counter, uint32_t capacity, bool doubleSided, const mat4 *lightVP,
                           size_t indirectOffset, const CutawayConstants *cutaway, bool subject) const
    {
        if (m_modules.empty())
            return;

        PE_ERROR_IF(scene.GetVerticesOffset() > UINT32_MAX, "OpenPBR mask geometry exceeds uint32 addressing");
        PushConstants_OpenPBRMask pc{};
        pc.jointsCount = static_cast<uint32_t>(scene.GetMaxJointCount());
        pc.verticesOffset = static_cast<uint32_t>(scene.GetVerticesOffset());
        pc.cameraPosition = vec4(scene.GetActiveCamera()->GetPosition(), 1.f);

        if (m_shadow)
        {
            const mat4 projection = lightVP ? *lightVP : mat4(1.f);
            std::memcpy(pc.projection, &projection, sizeof(projection));
        }
        else if (cutaway)
        {
            std::memcpy(pc.projection, cutaway, sizeof(*cutaway));
        }

        // ponytail: replay culled lists per module; change routing only after measuring module-count cost.
        for (const auto &[module, variants] : m_modules)
        {
            // After the pipeline: DX12 takes the vertex stride from the bound one, and the caller's may pull vertices
            // (VSM cluster pull has no vertex input). Repeat binds of the same buffers are skipped.
            const unsigned side = m_shadow || !doubleSided ? 0 : 1;
            cmd->BindPipeline(*variants[subject ? side + 2 : side]);
            cmd->BindIndexBuffer(scene.GetBuffer(), 0);
            cmd->BindVertexBuffer(scene.GetBuffer(), scene.GetPositionsOffset());
            scene.BindDrawIdBuffer(cmd);
            if (m_shadow)
            {
                const auto &settings = Settings::Get<SceneSettings>();
                cmd->SetDepthBias(settings.depth_bias[0], settings.depth_bias[1], settings.depth_bias[2]);
            }

            pc.moduleIndex = module;
            pc.shape = GetOpenPBRShapeSlot(GetOpenPBRModule(module));
            cmd->SetConstants(pc);
            cmd->PushConstants();
            if (counters)
                cmd->DrawIndexedIndirectCount(indirect, indirectOffset, counters, counter * sizeof(uint32_t), capacity);
            else
                cmd->DrawIndexedIndirect(indirect, indirectOffset, capacity);
        }
    }

    void OpenPBRMask::Clear()
    {
        m_moduleGeneration++;
        m_active = false;
        for (const auto &[module, variants] : m_modules)
        {
            for (const auto &info : variants)
                RetireModulePassInfo(info);
        }

        m_modules.clear();
    }
} // namespace pe
