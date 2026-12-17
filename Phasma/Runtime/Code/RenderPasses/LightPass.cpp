#include "LightPass.h"
#include "GbufferPass.h"
#include "GlobalIlluminationPass.h"
#include "MaterialThinPass.h"
#include "ReflectionPass.h"
#include "ScreenProbePass.h"
#include "API/Buffer.h"
#include "Render/SceneRenderTargets.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/ImageView.h"
#include "API/Pipeline.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/RenderPass.h"
#include "API/Sampler.h"
#include "API/Shader.h"
#include "Base/FileSystem.h"
#include "Base/Process.h"
#include "Camera/Camera.h"
#include "ForwardPlusLightCullingPass.h"
#include "Project/ProjectSelection.h"
#include "Render/SceneRendererHost.h"
#include "Scene/HingeField.h"
#include "Scene/Material.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Scene/OpenPBRMaterial.h"
#include "ShadowPass.h"
#include "Skybox/Skybox.h"
#include "VirtualShadowMapPass.h"

namespace pe
{
    namespace
    {
        bool ProbeLightingActive(uint32_t frame, bool specular = false)
        {
            const auto &settings = Settings::Get<SceneSettings>();
            const bool enabled = specular ? settings.NeedsProbeTracing() : settings.global_illumination;
            if (!enabled || !RHII.GetCaps().rayTracing)
                return false;

            auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
            auto *scene = GetActiveScene();
            return gi &&
                   scene &&
                   scene->GetTLAS() &&
                   gi->GetProbeUniform(frame) &&
                   gi->GetIrradianceHistory() &&
                   gi->GetIrradianceHistory()->GetSRV() &&
                   gi->GetDistanceHistory() &&
                   gi->GetDistanceHistory()->GetSRV();
        }

        // The screen probe irradiance the opaque lighting pass reads this frame (ScreenProbePass runs whenever GI
        // does in raster), or null.
        Image *ActiveScreenIrradiance(uint32_t frame)
        {
            if (!ProbeLightingActive(frame))
                return nullptr;

            auto *screenProbes = GetGlobalComponent<ScreenProbePass>();
            Image *irradiance = screenProbes ? screenProbes->GetIrradiance() : nullptr;
            return (irradiance && irradiance->GetSRV()) ? irradiance : nullptr;
        }

        // The reflections the opaque lighting pass reads this frame (ReflectionPass runs with the screen probes unless
        // rt_reflections is off), or null: then every lighting path binds the fallback and keeps its cubemap specular.
        Image *ActiveReflections(uint32_t frame)
        {
            if (!Settings::Get<SceneSettings>().rt_reflections || !ProbeLightingActive(frame, true))
                return nullptr;

            auto *reflections = GetGlobalComponent<ReflectionPass>();
            Image *specular = reflections ? reflections->GetSpecular(frame) : nullptr;
            return (specular && specular->GetSRV()) ? specular : nullptr;
        }

        // False without a bake (the normal case) or for one this build cannot read.
        bool ReadBakedProbes(const std::filesystem::path &path,
                             GlobalIlluminationPass::BakedProbesHeader &header,
                             std::vector<uint16_t> &texels)
        {
            using Baked = GlobalIlluminationPass;
            constexpr size_t channels = size_t(Baked::kBakedWidth) * Baked::kBakedHeight * 4;

            // FileSystem serves the game pack in an exported game and loose files otherwise.
            FileSystem file(PathUtf8(path), std::ios_base::in);
            constexpr size_t texelBytes = channels * sizeof(uint16_t);
            if (!file.IsOpen() || file.Size() != sizeof(header) + texelBytes)
                return false;

            const std::vector<uint8_t> bytes = file.ReadAllBytes();
            if (file.GetReadCursor() != sizeof(header) + texelBytes)
                return false;

            texels.resize(channels);
            std::memcpy(&header, bytes.data(), sizeof(header));
            std::memcpy(texels.data(), bytes.data() + sizeof(header), texelBytes);

            const auto &volume = header.uniforms;
            const auto &origin = volume.originSpacing[0];
            const auto &spacing = volume.spacing[0];
            for (int axis = 0; axis < 3; ++axis)
            {
                if (!std::isfinite(origin[axis]) || !std::isfinite(spacing[axis]) || spacing[axis] <= 0.f)
                    return false;
            }

            const bool finiteAtlas = std::none_of(texels.begin(), texels.end(), [](uint16_t channel)
                                                  { return (channel & 0x7c00u) == 0x7c00u; });
            const bool valid = std::memcmp(header.magic, "PEGI", 4) == 0 &&
                               header.version == Baked::kBakedVersion &&
                               header.width == Baked::kBakedWidth &&
                               header.height == Baked::kBakedHeight &&
                               header.uniforms.gridSize == 8 &&
                               volume.cascadeCount == 1 &&
                               spacing.w == 0.f &&
                               origin.w == std::min({spacing.x, spacing.y, spacing.z}) &&
                               volume.intensity >= 0.f && volume.intensity <= 16.f &&
                               volume.reset == 0 && volume.tracedVisibility == 0 &&
                               finiteAtlas;
            if (!valid)
                PE_WARN("[GI] ignoring %s: not a bake this build reads", path.string().c_str());

            return valid;
        }

        Image *UploadBakedProbes(std::vector<uint16_t> &texels)
        {
            ImageDesc desc{};
            desc.width = GlobalIlluminationPass::kBakedWidth;
            desc.height = GlobalIlluminationPass::kBakedHeight;
            desc.format = PE_FORMAT_R16G16B16A16_SFLOAT;
            desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_TRANSFER_DST;
            desc.name = "GI_BakedProbes";
            Image *image = Image::Create(desc);
            image->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);

            Queue *queue = RHII.GetMainQueue();
            CommandBuffer *cmd = queue->AcquireCommandBuffer();
            cmd->Begin();
            cmd->CopyDataToImageStaged(image, texels.data(), texels.size() * sizeof(uint16_t));
            cmd->ImageBarrier({
                .image = image,
                .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                .stageFlags = PE_STAGE_FRAGMENT_SHADER | PE_STAGE_COMPUTE_SHADER,
                .accessMask = PE_ACCESS_SHADER_SAMPLED_READ,
            });
            cmd->End();
            queue->Submit(1, &cmd, nullptr, nullptr);
            cmd->Wait();
            queue->ReturnCommandBuffer(cmd);
            return image;
        }

        constexpr uint32_t kBakedVolumeBinding = 14; // ProbeVolume.hlsl's web profile block; the atlas and sampler follow

        // The web profile's probes, from the bake beside the scene. Without one, or with global_illumination off, the
        // zeroed volume adds no light.
        void BindBakedProbes(Descriptor *set, Buffer *uniform, bool force)
        {
            if (!set->HasBinding(kBakedVolumeBinding))
                return;

            auto *opaque = GetGlobalComponent<LightOpaquePass>();
            Image *baked = opaque->GetBakedProbes();
            auto *fallback = RequireActiveSceneRendererHost().GetIBL_LUT();
            ImageView *view = baked ? baked->GetSRV() : fallback->GetSRV();
            const auto holdsView = [view](const auto &info)
            {
                return info.binding == kBakedVolumeBinding + 1 && !info.views.empty() && info.views[0] == view;
            };

            const auto &bound = set->GetBoundResources();
            const bool current = std::any_of(bound.begin(), bound.end(), holdsView);
            if (current && !force)
                return;

            set->SetBuffer(kBakedVolumeBinding,
                           baked ? opaque->GetBakedUniform() : uniform,
                           baked ? 0 : RHII.AlignUniform(sizeof(LightPassUBO)),
                           GlobalIlluminationPass::kUniformBytes);
            set->SetImageView(kBakedVolumeBinding + 1, view);
            set->SetSampler(kBakedVolumeBinding + 2, fallback->GetSampler());
            set->Update();
        }

        void BindProbeLighting(PassInfo &pass, Buffer *fallbackUniform, uint32_t frame, bool force = false, Image *screen = nullptr,
                               Image *reflections = nullptr)
        {
            const auto &sets = pass.GetDescriptors(frame);
            if (sets.size() < 4)
            {
                // No set 3 is the web profile's layout. Desktop MaterialShade uses set-0 bindings 14-16 for its own data.
                if (!sets.empty() && sets[0] && (SceneUsesWebProfile() || RHII.GetApi() == PE_GRAPHICS_API_WEBGPU))
                    BindBakedProbes(sets[0], fallbackUniform, force);

                return;
            }

            auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
            const bool active = ProbeLightingActive(frame);
            auto *fallback = RequireActiveSceneRendererHost().GetIBL_LUT();
            auto *set = sets[3];
            const bool useFallback = !active && Settings::Get<SceneSettings>().global_illumination;
            auto *opaque = useFallback ? GetGlobalComponent<LightOpaquePass>() : nullptr;
            auto *baked = opaque ? opaque->GetBakedProbes() : nullptr;
            auto *uniform = active ? gi->GetProbeUniform(frame) : fallbackUniform;
            if (baked)
                uniform = opaque->GetBakedUniform();

            ImageView *atlas = baked ? baked->GetSRV() : fallback->GetSRV();
            ImageView *irradianceView = active ? gi->GetIrradianceHistory()->GetSRV() : atlas;
            ImageView *distanceView = active ? gi->GetDistanceHistory()->GetSRV() : atlas;
            ImageView *screenView = screen ? screen->GetSRV() : fallback->GetSRV();
            ImageView *reflectionView = reflections ? reflections->GetSRV() : fallback->GetSRV();
            const auto &bound = set->GetBoundResources();
            auto isBound = [&bound](uint32_t binding, auto matches)
            { return std::any_of(bound.begin(), bound.end(), [&](const auto &info)
                                 { return info.binding == binding && matches(info); }); };
            if (!force &&
                isBound(0, [uniform](const auto &info)
                        { return !info.buffers.empty() && info.buffers[0] == uniform; }) &&
                isBound(1, [irradianceView](const auto &info)
                        { return !info.views.empty() && info.views[0] == irradianceView; }) &&
                isBound(2, [distanceView](const auto &info)
                        { return !info.views.empty() && info.views[0] == distanceView; }) &&
                (!set->HasBinding(4) || isBound(4, [screenView](const auto &info)
                                                { return !info.views.empty() && info.views[0] == screenView; })) &&
                (!set->HasBinding(5) || isBound(5, [reflectionView](const auto &info)
                                                { return !info.views.empty() && info.views[0] == reflectionView; })))
                return;
            set->SetBuffer(0, uniform,
                           uniform == fallbackUniform ? RHII.AlignUniform(sizeof(LightPassUBO)) : 0,
                           active ? 0 : GlobalIlluminationPass::kUniformBytes);
            set->SetImageView(1, irradianceView);
            set->SetImageView(2, distanceView);
            set->SetSampler(3, fallback->GetSampler());
            if (set->HasBinding(4))
                set->SetImageView(4, screenView);
            if (set->HasBinding(5))
                set->SetImageView(5, reflectionView);
            set->Update();
        }

        void ReadAmbientOcclusion(RGBuilder &builder)
        {
            // Graph compilation can precede Update, so the descriptor cache may still name the previous scene's AO.
            if (Image *ao = ActiveAmbientOcclusionTarget(RequireActiveSceneRendererHost(), ActivePostProcessProfile()))
                builder.Read(ao);
        }

        void ReadProbeLighting(RGBuilder &builder)
        {
            // Graph compilation can precede Update. Resolve probe availability from live resources.
            if (!ProbeLightingActive(RHII.GetFrameIndex()))
                return;

            auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
            builder.Read(gi->GetIrradianceHistory());
            builder.Read(gi->GetDistanceHistory());
        }

        void DestroyLightShadowFallbackResources(std::vector<Buffer *> &uniforms,
                                                 Image *&texture,
                                                 Sampler *&sampler,
                                                 std::vector<ImageView *> &views)
        {
            for (auto *&uniform : uniforms)
                Buffer::Destroy(uniform);
            uniforms.clear();

            Image::Destroy(texture);
            Sampler::Destroy(sampler);
            views.clear();
        }

        void EnsureLightShadowFallbackResources(std::vector<Buffer *> &uniforms,
                                                Image *&texture,
                                                Sampler *&sampler,
                                                std::vector<ImageView *> &views,
                                                uint32_t cascadeCount,
                                                const std::string &namePrefix)
        {
            cascadeCount = std::clamp(cascadeCount, 1u, kWebMaxShadowCascades);
            const uint32_t frameCount = RHII.GetFrameSlotCount();

            if (!texture)
            {
                ImageDesc desc{};
                desc.format = RHII.GetDepthFormat();
                desc.width = 1;
                desc.height = 1;
                desc.usage = PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_TRANSFER_DST;
                desc.clearColor = vec4(Color::Depth, Color::Stencil, 0.0f, 1.0f);
                desc.name = namePrefix + "_ShadowFallback";
                texture = Image::Create(desc);
                texture->SetClearColor(desc.clearColor);
                texture->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
            }

            if (!sampler)
            {
                SamplerDesc samplerInfo = Sampler::CreateInfoInit();
                samplerInfo.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                samplerInfo.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                samplerInfo.addressModeW = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                samplerInfo.maxAnisotropy = 1.f;
                samplerInfo.borderColor = PE_SAMPLER_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
                samplerInfo.compareEnable = true;
                samplerInfo.compareOp = PE_COMPARE_OP_GREATER_OR_EQUAL;
                sampler = Sampler::Create(samplerInfo, namePrefix + "_ShadowFallbackSampler");
            }

            const size_t requiredUniformSize = RHII.AlignUniform(kWebMaxShadowCascades * sizeof(mat4));
            const bool uniformsMismatch =
                uniforms.size() != frameCount ||
                std::any_of(uniforms.begin(), uniforms.end(), [requiredUniformSize](const Buffer *uniform)
                            { return !uniform || uniform->Size() < requiredUniformSize; });

            if (uniformsMismatch)
            {
                for (auto *&uniform : uniforms)
                {
                    if (uniform)
                    {
                        RHII.AddToDeletionQueue([old = std::exchange(uniform, nullptr)]() mutable
                                                { Buffer::Destroy(old); });
                    }
                }

                uniforms.assign(frameCount, nullptr);
                for (auto *&uniform : uniforms)
                {
                    uniform = Buffer::Create({
                        .size = requiredUniformSize,
                        .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                        .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                        .name = namePrefix + "_ShadowFallbackUniform",
                    });
                    uniform->Map();
                    uniform->Zero();
                    uniform->Flush();
                }
            }

            views.assign(cascadeCount * 2, texture->GetSRV()); // Lighting.hlsl's Shadow[]: depth maps, then tint maps
        }

        Buffer *CreateZeroedStorageBuffer(size_t size, const std::string &name)
        {
            Buffer *buffer = Buffer::Create({
                .size = size,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = name,
            });
            buffer->Map();
            buffer->Zero();
            buffer->Flush();
            buffer->Unmap();
            return buffer;
        }

        void DestroyForwardPlusFallbackResources(std::vector<Buffer *> &tileData,
                                                 std::vector<Buffer *> &lightIndices)
        {
            for (auto *&buffer : tileData)
                Buffer::Destroy(buffer);
            tileData.clear();

            for (auto *&buffer : lightIndices)
                Buffer::Destroy(buffer);
            lightIndices.clear();
        }

        void EnsureForwardPlusFallbackResources(std::vector<Buffer *> &tileData,
                                                std::vector<Buffer *> &lightIndices,
                                                const std::string &namePrefix)
        {
            const uint32_t frameCount = RHII.GetFrameSlotCount();
            if (tileData.size() == frameCount && lightIndices.size() == frameCount &&
                std::all_of(tileData.begin(), tileData.end(), [](Buffer *buffer)
                            { return buffer != nullptr; }) &&
                std::all_of(lightIndices.begin(), lightIndices.end(), [](Buffer *buffer)
                            { return buffer != nullptr; }))
                return;

            DestroyForwardPlusFallbackResources(tileData, lightIndices);
            tileData.resize(frameCount);
            lightIndices.resize(frameCount);
            for (uint32_t i = 0; i < frameCount; ++i)
            {
                tileData[i] = CreateZeroedStorageBuffer(sizeof(uvec4),
                                                        namePrefix + "_ForwardPlusFallbackTileData_" +
                                                            std::to_string(i));
                lightIndices[i] = CreateZeroedStorageBuffer(sizeof(uint32_t),
                                                            namePrefix + "_ForwardPlusFallbackLightIndices_" +
                                                                std::to_string(i));
            }
        }

        bool ShadowsActive(const ShadowPass::ShadowResourceView &shadows)
        {
            return !SceneUsesVirtualShadowMaps() &&
                   Settings::Get<SceneSettings>().shadows &&
                   SceneSettingsActive() &&
                   shadows.hasLiveResources;
        }

        bool ShadowsActive(const ShadowPass &shadows)
        {
            return ShadowsActive(shadows.GetResourceView());
        }

        ShadowPass::ShadowResourceView ResolveShadowView(const ShadowPass::ShadowResourceView *stagedShadow)
        {
            if (stagedShadow)
                return *stagedShadow;

            if (const ShadowPass *shadows = GetGlobalComponent<ShadowPass>())
                return shadows->GetResourceView();

            return {};
        }

        Buffer *GetShadowUniform(const ShadowPass::ShadowResourceView &shadows, uint32_t frame)
        {
            return (shadows.uniforms && frame < shadows.uniforms->size()) ? (*shadows.uniforms)[frame] : nullptr;
        }

        bool VirtualShadowsActive(const VirtualShadowMapPass *vsm)
        {
            return vsm &&
                   SceneUsesVirtualShadowMaps() &&
                   SceneSettingsActive() &&
                   vsm->HasLiveResources();
        }

        Image *LocalShadowAtlas(uint32_t frame)
        {
            const ShadowPass *shadows = GetGlobalComponent<ShadowPass>();
            if (!shadows || !shadows->GetLocalAtlas() || !shadows->GetLocalUniform(frame))
                return nullptr;

            const auto &gs = Settings::Get<SceneSettings>();
            if (!gs.shadows || !SceneSettingsActive())
                return nullptr;

            if (SceneUsesWebProfile() || RHII.GetApi() == PE_GRAPHICS_API_WEBGPU || SceneUsesVirtualShadowMaps())
                return nullptr;

            return shadows->GetLocalAtlas();
        }

        // Local tint and per-frame uniforms can change independently, even at a recycled atlas address.
        ShadowAtlasBinding AtlasBinding(uint32_t frame, Image *atlas, const VirtualShadowMapPass *vsm)
        {
            if (!atlas)
                return {};

            const uint64_t view = atlas->GetSRV()->GetUniqueId();
            if (vsm)
                return {view, vsm->GetUniform(frame)->GetUniqueId(), 0, vsm->GetPageTableBuffer()->GetUniqueId()};

            const auto *shadows = GetGlobalComponent<ShadowPass>();
            Image *tint = shadows->GetLocalTint();
            return {view, shadows->GetLocalUniform(frame)->GetUniqueId(), tint ? tint->GetSRV()->GetUniqueId() : 0};
        }

        // Graph compilation can declare inputs before Update refreshes this frame's descriptors.
        void ReadLightingShadows(RGBuilder &builder, bool compute = false)
        {
            auto read = [&](Image *image)
            {
                if (compute)
                    builder.ReadCompute(image);
                else
                    builder.Read(image);
            };

            ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
            if (ShadowsActive(shadows))
            {
                for (auto *tex : shadows.GetTextures())
                    read(tex);
            }

            if (const auto *vsm = GetGlobalComponent<VirtualShadowMapPass>(); VirtualShadowsActive(vsm))
            {
                read(vsm->GetPhysicalAtlas());
                builder.ReadBuffer(vsm->GetPageTableBuffer());
            }
            else if (Image *atlas = LocalShadowAtlas(RHII.GetFrameIndex()))
            {
                read(atlas);
                if (Image *tint = shadows.GetLocalTint())
                    read(tint);
            }
        }

        void DestroyVsmFallbackResources(std::vector<Buffer *> &uniforms, Buffer *&pageTable)
        {
            for (Buffer *&uniform : uniforms)
                Buffer::Destroy(uniform);
            uniforms.clear();

            Buffer::Destroy(pageTable);
        }

        void EnsureVsmFallbackResources(std::vector<Buffer *> &uniforms,
                                        Buffer *&pageTable,
                                        const std::string &namePrefix)
        {
            const uint32_t frameCount = RHII.GetFrameSlotCount();
            if (uniforms.size() != frameCount)
            {
                for (Buffer *&uniform : uniforms)
                    Buffer::Destroy(uniform);
                uniforms.resize(frameCount, nullptr);

                for (uint32_t i = 0; i < frameCount; ++i)
                {
                    uniforms[i] = Buffer::Create({
                        .size = RHII.AlignUniform(sizeof(VsmUniforms)),
                        .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                        .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                        .name = namePrefix + "_VsmFallbackUniform_" + std::to_string(i),
                    });
                    uniforms[i]->Map();
                    uniforms[i]->Zero();
                    uniforms[i]->Flush();
                    uniforms[i]->Unmap();
                }
            }

            if (!pageTable)
                pageTable = CreateZeroedStorageBuffer(sizeof(uint32_t), namePrefix + "_VsmFallbackPageTable");
        }

        void BindVsmDescriptors(Descriptor *set,
                                uint32_t frame,
                                const VirtualShadowMapPass *vsm,
                                bool useVsm,
                                const std::vector<Buffer *> &fallbackUniforms,
                                Buffer *fallbackPageTable,
                                Image *fallbackAtlas)
        {
            if (!set->HasBinding(11))
                return;

            Buffer *vsmUniform = (useVsm && vsm) ? vsm->GetUniform(frame) : fallbackUniforms[frame];
            Buffer *vsmPageTable = (useVsm && vsm) ? vsm->GetPageTableBuffer() : fallbackPageTable;
            Image *vsmAtlas = (useVsm && vsm) ? vsm->GetPhysicalAtlas() : fallbackAtlas;

            Image *tint = nullptr;
            if (!useVsm)
            {
                if (Image *atlas = LocalShadowAtlas(frame))
                {
                    const auto *shadows = GetGlobalComponent<ShadowPass>();
                    vsmUniform = shadows->GetLocalUniform(frame);
                    vsmAtlas = atlas;
                    tint = shadows->GetLocalTint();
                }
            }

            set->SetBuffer(11, vsmUniform);
            if (set->HasBinding(12))
                set->SetBuffer(12, vsmPageTable);
            if (set->HasBinding(13) && vsmAtlas)
                set->SetImageView(13, vsmAtlas->GetSRV());
            if (set->HasBinding(14))
                set->SetImageView(14, (tint ? tint : fallbackAtlas)->GetSRV());
        }

        // PushConstants_Lighting::shadow_tint: ShadowPass draws the tint maps when the scene has transparent meshes.
        uint32_t ShadowTintActive(const ShadowPass &shadows)
        {
            if (ShadowsActive(shadows) && GetActiveScene()->HasTransparentMeshes())
                return 1u;

            return shadows.GetLocalTint() && LocalShadowAtlas(RHII.GetFrameIndex()) ? 1u : 0u;
        }

        std::vector<ImageView *> GetLiveShadowViews(const ShadowPass::ShadowResourceView &shadows)
        {
            return ShadowPass::GetTextureViews(shadows);
        }

        // Depth maps, then tint maps: one array at binding 1, or on the web (Lighting.hlsl, decision 10) each cascade's
        // depth map at binding 3 + k and its tint map at 7 + k.
        void BindShadowViews(Descriptor *set, const std::vector<ImageView *> &views, ImageView *fallbackView)
        {
            ImageView *fill = fallbackView ? fallbackView : (!views.empty() ? views.front() : nullptr);

            if (set->HasBinding(1))
            {
                const auto &bindings = set->GetBindingInfos();
                for (size_t i = 0; i < bindings.size(); i++)
                {
                    if (bindings[i].binding != 1)
                        continue;

                    const uint32_t capacity = set->GetBindingCapacity(i);
                    if (capacity == 0)
                        return;

                    if (views.size() == capacity)
                    {
                        set->SetImageViews(1, views, {});
                        return;
                    }

                    if (!fill)
                        return;

                    std::vector<ImageView *> fitted(capacity, fill);
                    if (capacity % 2 == 0 && views.size() % 2 == 0)
                    {
                        const size_t halfCap = capacity / 2;
                        const size_t halfViews = views.size() / 2;
                        const size_t copyCount = std::min(halfCap, halfViews);
                        for (size_t k = 0; k < copyCount; ++k)
                        {
                            if (views[k])
                                fitted[k] = views[k];

                            if (views[halfViews + k])
                                fitted[halfCap + k] = views[halfViews + k];
                        }
                    }
                    else
                    {
                        const size_t copyCount = std::min<size_t>(capacity, views.size());
                        for (size_t k = 0; k < copyCount; ++k)
                        {
                            if (views[k])
                                fitted[k] = views[k];
                        }
                    }

                    set->SetImageViews(1, fitted, {});
                    return;
                }

                return;
            }

            const size_t cascades = views.size() / 2;
            for (uint32_t k = 0; k < kWebMaxShadowCascades; ++k)
            {
                ImageView *depthView = (k < cascades && views[k]) ? views[k] : fill;
                ImageView *tintView = (k < cascades && views[cascades + k]) ? views[cascades + k] : fill;

                if (depthView && set->HasBinding(3u + k))
                    set->SetImageView(3u + k, depthView);

                if (tintView && set->HasBinding(7u + k))
                    set->SetImageView(7u + k, tintView);
            }
        }

        void UpdateShadowDescriptorSet(Descriptor *set,
                                       uint32_t frame,
                                       const ShadowPass::ShadowResourceView &shadows,
                                       bool useShadowResources,
                                       const VirtualShadowMapPass *vsm,
                                       bool useVsmResources,
                                       const std::vector<Buffer *> &shadowFallbackUniforms,
                                       const std::vector<ImageView *> &shadowFallbackViews,
                                       Sampler *shadowFallbackSampler,
                                       const std::vector<Buffer *> &vsmFallbackUniforms,
                                       Buffer *vsmFallbackPageTable,
                                       Image *vsmFallbackAtlas)
        {
            if (!set)
                return;

            const std::vector<ImageView *> shadowViews =
                useShadowResources ? GetLiveShadowViews(shadows) : shadowFallbackViews;
            Sampler *shadowSampler = useShadowResources ? shadows.sampler : shadowFallbackSampler;
            Buffer *shadowUniform = useShadowResources ? GetShadowUniform(shadows, frame) : shadowFallbackUniforms[frame];
            ImageView *fallbackView = !shadowFallbackViews.empty() ? shadowFallbackViews.front() : nullptr;

            set->SetBuffer(0, shadowUniform);
            BindShadowViews(set, shadowViews, fallbackView);
            set->SetSampler(2, shadowSampler);
            BindVsmDescriptors(set,
                               frame,
                               vsm,
                               useVsmResources,
                               vsmFallbackUniforms,
                               vsmFallbackPageTable,
                               vsmFallbackAtlas);
            set->Update();
        }

        bool SetForwardPlusDescriptors(Descriptor *set,
                                       uint32_t frame,
                                       const std::vector<Buffer *> &fallbackTileData,
                                       const std::vector<Buffer *> &fallbackLightIndices)
        {
            Buffer *tileData = frame < fallbackTileData.size() ? fallbackTileData[frame] : nullptr;
            Buffer *pointIndices = frame < fallbackLightIndices.size() ? fallbackLightIndices[frame] : nullptr;
            Buffer *spotIndices = pointIndices;
            bool boundLiveForwardPlusResources = false;

            if (Settings::Get<SceneSettings>().forward_plus)
            {
                if (ForwardPlusLightCullingPass *forwardPlus = GetGlobalComponent<ForwardPlusLightCullingPass>())
                {
                    Buffer *liveTileData = forwardPlus->GetTileLightData(frame);
                    Buffer *livePointIndices = forwardPlus->GetPointLightIndices(frame);
                    Buffer *liveSpotIndices = forwardPlus->GetSpotLightIndices(frame);
                    if (liveTileData && livePointIndices && liveSpotIndices)
                    {
                        tileData = liveTileData;
                        pointIndices = livePointIndices;
                        spotIndices = liveSpotIndices;
                        boundLiveForwardPlusResources = true;
                    }
                }
            }

            if (!set->HasBinding(11) || !set->HasBinding(12) || !set->HasBinding(13))
                return boundLiveForwardPlusResources;

            set->SetBuffer(11, tileData);
            set->SetBuffer(12, pointIndices);
            set->SetBuffer(13, spotIndices);
            return boundLiveForwardPlusResources;
        }

        void ReadForwardPlusTiles(RGBuilder &builder)
        {
            if (!Settings::Get<SceneSettings>().forward_plus)
                return;
            if (ForwardPlusLightCullingPass *forwardPlus = GetGlobalComponent<ForwardPlusLightCullingPass>())
                builder.ReadBuffer(forwardPlus->GetTileLightData(RHII.GetFrameIndex()));
        }

        void AddForwardPlusReadBarriers(CommandBuffer *cmd, uint32_t frame)
        {
            if (!Settings::Get<SceneSettings>().forward_plus)
                return;

            ForwardPlusLightCullingPass *forwardPlus = GetGlobalComponent<ForwardPlusLightCullingPass>();
            if (!forwardPlus)
                return;

            std::vector<BufferBarrierInfo> barriers;
            barriers.reserve(3);
            auto addBarrier = [&](Buffer *buffer)
            {
                if (!buffer)
                    return;

                BufferBarrierInfo barrier{};
                barrier.buffer = buffer;
                barrier.stageMask = PE_STAGE_FRAGMENT_SHADER;
                barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
                barrier.size = PE_WHOLE_SIZE;
                barriers.push_back(barrier);
            };

            addBarrier(forwardPlus->GetTileLightData(frame));
            addBarrier(forwardPlus->GetPointLightIndices(frame));
            addBarrier(forwardPlus->GetSpotLightIndices(frame));

            if (!barriers.empty())
                cmd->BufferBarriers(barriers);
        }

        // LightingPS's compile-time configuration, shared by the opaque lighting pass and material pass 2.
        std::vector<Define> LightingDefines(uint32_t cascades, uint32_t shadowMapSize)
        {
            cascades = std::clamp(cascades, 1u, kWebMaxShadowCascades);
            shadowMapSize = std::max(1u, shadowMapSize);
            return {Define{"SHADOWMAP_CASCADES", std::to_string(cascades)},
                    Define{"SHADOWMAP_SIZE", std::to_string((float)shadowMapSize)},
                    Define{"SHADOWMAP_TEXEL_SIZE", std::to_string(1.0f / (float)shadowMapSize)},
                    Define{"FORWARD_PLUS_TILE_SIZE", std::to_string(ForwardPlusLightCullingPass::TileSize)},
                    Define{"FORWARD_PLUS_MAX_LIGHTS_PER_TILE", std::to_string(ForwardPlusLightCullingPass::MaxLightsPerTile)}};
        }

        std::vector<Define> LightingDefines()
        {
            const SceneSettings &settings = Settings::Get<SceneSettings>();
            return LightingDefines(settings.num_cascades, settings.shadow_map_size);
        }

        uint32_t EffectiveLightingCascades(uint32_t builtCascades)
        {
            if (builtCascades > 0u)
                return std::clamp(builtCascades, 1u, kWebMaxShadowCascades);

            return std::clamp(Settings::Get<SceneSettings>().num_cascades, 1u, kWebMaxShadowCascades);
        }

        void BuildLightingPassInfo(PassInfo &passInfo,
                                   const char *name,
                                   ::PeFormat viewportFormat,
                                   bool transparentPass,
                                   const std::vector<Define> &definesFrag,
                                   const char *fragShaderPath = "Shaders/Gbuffer/LightingPS.hlsl",
                                   const char *vertShaderPath = "Shaders/Common/Quad.hlsl",
                                   const std::vector<Define> &definesVert = {})
        {
            passInfo.name = name;
            passInfo.pVertShader = Shader::Create({
                .sourcePath = Path::RuntimeAssets + vertShaderPath,
                .entryPoint = "mainVS",
                .stage = PE_SHADER_STAGE_VERTEX,
                .defines = definesVert,
            });
            auto pixelDefines = definesFrag;
            if (transparentPass && !SceneUsesWebProfile())
                pixelDefines.push_back(Define{"PE_LAYER_LIGHTING", "1"});

            passInfo.pFragShader = Shader::Create({
                .sourcePath = Path::RuntimeAssets + fragShaderPath,
                .entryPoint = "mainPS",
                .stage = PE_SHADER_STAGE_FRAGMENT,
                .defines = pixelDefines,
            });
            passInfo.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            passInfo.cullMode = PE_CULL_MODE_NONE;
            BlendState blend = BlendState::Default;
            if (transparentPass)
            {
                blend.srcAlphaBlendFactor = PE_BLEND_FACTOR_ONE;
                blend.dstAlphaBlendFactor = PE_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            }

            passInfo.colorBlendAttachments = {blend};
            passInfo.blendEnable = transparentPass;
            passInfo.colorFormats = {viewportFormat};
            passInfo.depthTestEnable = false;
            passInfo.depthWriteEnable = false;
            if (!transparentPass)
                passInfo.stencilTestEnable = false;

            passInfo.Update();
        }

        void BindTransmission(Descriptor *set, Image *fallback)
        {
            auto &host = RequireActiveSceneRendererHost();
            if (set->HasBinding(28))
            {
                Image *color = host.GetRenderTarget("weightedColor");
                Image *emission = host.GetRenderTarget("weightedEmission");
                set->SetImageView(28, (color ? color : fallback)->GetSRV());
                set->SetImageView(29, (emission ? emission : fallback)->GetSRV());
            }
            if (set->HasBinding(26))
            {
                Image *color = host.GetRenderTarget("transmissionColor");
                set->SetImageView(26, (color ? color : fallback)->GetSRV());
            }
            if (set->HasBinding(27))
            {
                Image *depth = host.GetRenderTarget("transmissionDepth");
                set->SetImageView(27, (depth ? depth : fallback)->GetSRV());
            }
        }

        void UpdateLightingPassInfo(PassInfo &dst,
                                    const char *name,
                                    ::PeFormat viewportFormat,
                                    bool transparentPass,
                                    const std::vector<Define> &definesFrag,
                                    const char *fragShaderPath = "Shaders/Gbuffer/LightingPS.hlsl",
                                    const char *vertShaderPath = "Shaders/Common/Quad.hlsl",
                                    const std::vector<Define> &definesVert = {})
        {
            PassInfo candidate;
            BuildLightingPassInfo(candidate, name, viewportFormat, transparentPass, definesFrag, fragShaderPath, vertShaderPath, definesVert);
            dst.Adopt(std::move(candidate));
        }

        void BuildClusterTilePassInfo(PassInfo &passInfo,
                                      uint32_t bucket,
                                      ::PeFormat viewportFormat,
                                      const std::vector<Define> &lightingDefines)
        {
            std::vector<Define> bucketDefines = lightingDefines;
            bucketDefines.push_back(Define{"CLUSTER_TILE_BUCKET", std::to_string(bucket)});
            const std::string name = "cluster_vis_shade_bucket_" + std::to_string(bucket) + "_pipeline";
            BuildLightingPassInfo(passInfo,
                                  name.c_str(),
                                  viewportFormat,
                                  false,
                                  bucketDefines,
                                  "Shaders/Gbuffer/ClusterVisShadePS.hlsl",
                                  "Shaders/Gbuffer/ClusterTileVS.hlsl",
                                  bucketDefines);
        }

        void UpdateClusterTilePassInfo(PassInfo &dst,
                                       uint32_t bucket,
                                       ::PeFormat viewportFormat,
                                       const std::vector<Define> &lightingDefines)
        {
            PassInfo candidate;
            BuildClusterTilePassInfo(candidate, bucket, viewportFormat, lightingDefines);
            dst.Adopt(std::move(candidate));
        }

        void BuildClusterClassifyPassInfo(PassInfo &passInfo, const char *name, const char *entryPoint)
        {
            passInfo.name = name;
            passInfo.pCompShader = Shader::Create({
                .sourcePath = Path::RuntimeAssets + "Shaders/Compute/ClusterMaterialClassifyCS.hlsl",
                .entryPoint = entryPoint,
                .stage = PE_SHADER_STAGE_COMPUTE,
                .defines = std::vector<Define>{},
            });
            passInfo.Update();
        }

        void UpdateClusterClassifyPassInfo(PassInfo &dst, const char *name, const char *entryPoint)
        {
            PassInfo candidate;
            BuildClusterClassifyPassInfo(candidate, name, entryPoint);
            dst.Adopt(std::move(candidate));
        }

        void RetireClusterBuffer(Buffer *&buffer)
        {
            if (buffer)
            {
                RHII.AddToDeletionQueue([old = std::exchange(buffer, nullptr)]() mutable
                                        { Buffer::Destroy(old); });
            }
        }

        void LogShadowVariantFailure(const char *passLabel,
                                     uint32_t cascades,
                                     uint32_t shadowMapSize,
                                     const char *detail)
        {
            if (detail && detail[0] != '\0')
            {
                Log::Error(PeFormat("[%s] Failed to rebuild shadow variant (%u cascades, %ux%u): %s",
                                    passLabel,
                                    cascades,
                                    shadowMapSize,
                                    shadowMapSize,
                                    detail));
                return;
            }

            Log::Error(PeFormat("[%s] Failed to rebuild shadow variant (%u cascades, %ux%u)",
                                passLabel,
                                cascades,
                                shadowMapSize,
                                shadowMapSize));
        }

        struct LightingBindResources
        {
            const char *namePrefix = nullptr;
            bool bindScreenProbesAndReflections = false;
            const std::vector<Buffer *> &uniforms;
            Image *depthStencilRT = nullptr;
            Image *normalRT = nullptr;
            Image *albedoRT = nullptr;
            Image *srmRT = nullptr;
            Image *emissiveRT = nullptr;
            Image *ssaoRT = nullptr;
            Image *transparencyRT = nullptr;
            Image *visibilityRT = nullptr;
            Buffer *clusterTileListBuffer = nullptr;
            std::vector<Buffer *> &shadowFallbackUniforms;
            Image *&shadowFallbackTexture;
            Sampler *&shadowFallbackSampler;
            std::vector<Buffer *> &vsmFallbackUniforms;
            Buffer *&vsmFallbackPageTable;
            std::vector<Buffer *> &forwardPlusFallbackTileData;
            std::vector<Buffer *> &forwardPlusFallbackLightIndices;
        };

        struct LightingBindTracking
        {
            std::vector<ImageView *> &shadowFallbackViews;
            std::vector<Image *> &boundAO;
            std::vector<Buffer *> &boundLightStorage;
            std::vector<bool> &boundShadowsAvailable;
            std::vector<bool> &boundVsmAvailable;
            std::vector<ShadowAtlasBinding> &boundVsmAtlas;
            std::vector<uint8_t> &shadowSetValid;
            bool &boundForwardPlusEnabled;
            std::vector<Buffer *> *boundTileLists = nullptr;
        };

        bool BindLightingDescriptorSets(PassInfo &passInfo,
                                        uint32_t cascades,
                                        const ShadowPass::ShadowResourceView &shadows,
                                        const LightingBindResources &res,
                                        LightingBindTracking &track)
        {
            // Scene loads and pipeline edits refresh this pass even while it is released (no uniforms).
            if (res.uniforms.empty())
                return false;

            EnsureLightShadowFallbackResources(res.shadowFallbackUniforms,
                                               res.shadowFallbackTexture,
                                               res.shadowFallbackSampler,
                                               track.shadowFallbackViews,
                                               cascades,
                                               res.namePrefix);
            EnsureVsmFallbackResources(res.vsmFallbackUniforms, res.vsmFallbackPageTable, res.namePrefix);
            EnsureForwardPlusFallbackResources(res.forwardPlusFallbackTileData,
                                               res.forwardPlusFallbackLightIndices,
                                               res.namePrefix);

            const uint32_t swapCount = RHII.GetFrameSlotCount();
            if (res.uniforms.size() < swapCount ||
                std::any_of(res.uniforms.begin(), res.uniforms.end(), [](const Buffer *uniform)
                            { return !uniform; }))
            {
                return false;
            }

            if (!res.depthStencilRT ||
                !res.normalRT ||
                !res.albedoRT ||
                !res.srmRT ||
                !res.emissiveRT ||
                !res.transparencyRT)
            {
                return false;
            }

            Scene *scene = GetActiveScene();
            SceneRendererHost &renderer = RequireActiveSceneRendererHost();
            const SkyBox &skybox = renderer.GetSkyBox();
            Image *ibl_brdf_lut = renderer.GetIBL_LUT();
            if (!scene || !skybox.GetCubeMap() || !ibl_brdf_lut)
                return false;

            const VirtualShadowMapPass *vsm = GetGlobalComponent<VirtualShadowMapPass>();
            const bool useShadowResources = ShadowsActive(shadows);
            const bool useVsmResources = VirtualShadowsActive(vsm);
            const bool forwardPlusEnabled = Settings::Get<SceneSettings>().forward_plus;
            bool boundForwardPlusResources = true;

            track.shadowSetValid.clear();
            track.boundAO.resize(swapCount, nullptr);
            track.boundLightStorage.resize(swapCount, nullptr);
            if (track.boundTileLists)
                track.boundTileLists->assign(swapCount, nullptr);
            track.boundShadowsAvailable.assign(swapCount, useShadowResources);
            track.boundVsmAvailable.assign(swapCount, useVsmResources);
            track.boundVsmAtlas.resize(swapCount);

            auto bindClusterVisBindings = [&](Descriptor *DSet, uint32_t frame) -> bool
            {
                // Set 0 binding 14 is the baked probe uniform on Web, not cluster visibility.
                if (SceneUsesWebProfile() || !DSet->HasBinding(14))
                    return true;

                const bool hasClusterBuffers = scene->GetBuffer() &&
                                               scene->GetMeshConstants() &&
                                               scene->GetMaterialTable() &&
                                               scene->GetMaterialByteBuffer();
                if (!res.visibilityRT || !hasClusterBuffers)
                    return false;

                Buffer *fallback = scene->GetBuffer();
                auto bindBuf = [&](uint32_t binding, Buffer *buffer)
                {
                    if (DSet->HasBinding(binding))
                        DSet->SetBuffer(binding, buffer ? buffer : fallback);
                };

                DSet->SetImageView(14, res.visibilityRT->GetSRV());
                bindBuf(15, scene->GetBuffer());
                bindBuf(16, scene->GetUniforms(frame));
                bindBuf(17, scene->GetMeshConstants());
                bindBuf(18, scene->GetMaterialTable());
                bindBuf(19, scene->GetMaterialByteBuffer());
                bindBuf(20, scene->GetClusterPositionBuffer());
                bindBuf(21, scene->GetClusterAttributeBuffer());
                if (DSet->HasBinding(22) && scene->GetDefaultSampler())
                    DSet->SetSampler(22, scene->GetDefaultSampler());
                bindBuf(23, scene->GetOpenPBRSkinningBinding(frame));

                return true;
            };

            for (uint32_t i = 0; i < swapCount; i++)
            {
                auto &sets = passInfo.GetDescriptors(i);
                if (!sets.empty() && sets[0])
                {
                    auto *DSet = sets[0];
                    Image *ssaoRT = res.ssaoRT ? res.ssaoRT : res.albedoRT;
                    BindTransmission(DSet, res.albedoRT);
                    if (DSet->HasBinding(0))
                        DSet->SetImageView(0, res.depthStencilRT->GetSRV(), res.depthStencilRT->GetSampler());
                    if (DSet->HasBinding(1))
                        DSet->SetImageView(1, res.normalRT->GetSRV(), res.normalRT->GetSampler());
                    if (DSet->HasBinding(2))
                        DSet->SetImageView(2, res.albedoRT->GetSRV(), res.albedoRT->GetSampler());
                    if (DSet->HasBinding(3))
                        DSet->SetImageView(3, res.srmRT->GetSRV(), res.srmRT->GetSampler());
                    if (DSet->HasBinding(4))
                        DSet->SetBuffer(4, scene->GetLightUniform(i));
                    if (DSet->HasBinding(5))
                        DSet->SetImageView(5, ssaoRT->GetSRV(), ssaoRT->GetSampler());
                    if (DSet->HasBinding(6))
                        DSet->SetImageView(6, res.emissiveRT->GetSRV(), res.emissiveRT->GetSampler());
                    if (DSet->HasBinding(7))
                        DSet->SetBuffer(7, res.uniforms[i]);
                    if (DSet->HasBinding(8))
                        DSet->SetImageView(8, res.transparencyRT->GetSRV(), res.transparencyRT->GetSampler());
                    if (DSet->HasBinding(9))
                        DSet->SetImageView(9, ibl_brdf_lut->GetSRV(), ibl_brdf_lut->GetSampler());
                    if (DSet->HasBinding(10))
                        DSet->SetBuffer(10, scene->GetLightStorage(i));
                    if (!bindClusterVisBindings(DSet, i))
                        return false;

                    if (DSet->HasBinding(24))
                    {
                        if (!res.clusterTileListBuffer)
                            return false;

                        DSet->SetBuffer(24, res.clusterTileListBuffer);
                        if (track.boundTileLists)
                            (*track.boundTileLists)[i] = res.clusterTileListBuffer;
                    }

                    track.boundAO[i] = ssaoRT;
                    track.boundLightStorage[i] = scene->GetLightStorage(i);
                    const bool frameBoundForwardPlusResources =
                        SetForwardPlusDescriptors(DSet,
                                                  i,
                                                  res.forwardPlusFallbackTileData,
                                                  res.forwardPlusFallbackLightIndices);
                    boundForwardPlusResources = boundForwardPlusResources && frameBoundForwardPlusResources;

                    Image *screenIrradiance = res.bindScreenProbesAndReflections ? ActiveScreenIrradiance(i) : nullptr;
                    Image *reflections = res.bindScreenProbesAndReflections ? ActiveReflections(i) : nullptr;
                    BindProbeLighting(passInfo, res.uniforms[i], i, true, screenIrradiance, reflections);
                    DSet->Update();
                }

                Image *atlas = useVsmResources ? vsm->GetPhysicalAtlas() : LocalShadowAtlas(i);
                track.boundVsmAtlas[i] = AtlasBinding(i, atlas, useVsmResources ? vsm : nullptr);

                // Set 1 is null when the shader declares no shadow bindings.
                if (sets.size() > 1 && sets[1])
                {
                    UpdateShadowDescriptorSet(sets[1],
                                              i,
                                              shadows,
                                              useShadowResources,
                                              vsm,
                                              useVsmResources,
                                              res.shadowFallbackUniforms,
                                              track.shadowFallbackViews,
                                              res.shadowFallbackSampler,
                                              res.vsmFallbackUniforms,
                                              res.vsmFallbackPageTable,
                                              res.shadowFallbackTexture);
                }

                if (sets.size() > 2 && sets[2])
                {
                    auto *DSetSkybox = sets[2];
                    DSetSkybox->SetImageView(0, skybox.GetCubeMap()->GetSRV(), skybox.GetCubeMap()->GetSampler());
                    DSetSkybox->Update();
                }
            }

            track.boundForwardPlusEnabled = forwardPlusEnabled && boundForwardPlusResources;
            track.shadowSetValid.assign(swapCount, 1u);
            return true;
        }

        bool PrecreateVariantPipeline(PassInfo &info, const std::vector<Attachment> &attachments)
        {
            RenderPass *renderPass = nullptr;
            if (!info.pCompShader && !info.acceleration.rayGen)
            {
                const bool useDynamicPass =
                    RHII.GetApi() == PE_GRAPHICS_API_DX12 ||
                    RHII.GetApi() == PE_GRAPHICS_API_WEBGPU ||
                    (RHII.GetCaps().dynamicRendering && Settings::Get<SceneSettings>().dynamic_rendering);
                if (!useDynamicPass)
                {
                    if (attachments.empty())
                        return false;

                    renderPass = CommandBuffer::GetRenderPass(static_cast<uint32_t>(attachments.size()),
                                                              const_cast<Attachment *>(attachments.data()));
                    if (!renderPass)
                        return false;
                }
            }

            return CommandBuffer::GetPipeline(renderPass, info) != nullptr;
        }

        bool PrepareLightingShadowVariant(const char *passLabel,
                                          const char *pipelineName,
                                          bool transparentPass,
                                          const Image *viewportRT,
                                          const std::vector<Attachment> &attachments,
                                          uint32_t cascades,
                                          uint32_t shadowMapSize,
                                          const ShadowPass::ShadowResourceView *stagedShadow,
                                          const LightingBindResources &bindResources,
                                          StagedLightingShadowVariant &out)
        {
            out = {};
            if (!viewportRT)
                return false;

            const uint32_t clampedCascades = std::clamp(cascades, 1u, kWebMaxShadowCascades);
            const uint32_t clampedMapSize = std::max(1u, shadowMapSize);
            const std::vector<Define> definesFrag = LightingDefines(clampedCascades, clampedMapSize);

            try
            {
                auto candidate = std::make_shared<PassInfo>();
                BuildLightingPassInfo(*candidate,
                                      pipelineName,
                                      viewportRT->GetFormat(),
                                      transparentPass,
                                      definesFrag);

                const ShadowPass::ShadowResourceView targetShadow = ResolveShadowView(stagedShadow);
                LightingBindTracking track{
                    .shadowFallbackViews = out.shadowFallbackViews,
                    .boundAO = out.boundAO,
                    .boundLightStorage = out.boundLightStorage,
                    .boundShadowsAvailable = out.boundShadowsAvailable,
                    .boundVsmAvailable = out.boundVsmAvailable,
                    .boundVsmAtlas = out.boundVsmAtlas,
                    .shadowSetValid = out.shadowSetValid,
                    .boundForwardPlusEnabled = out.boundForwardPlusEnabled,
                };
                if (!BindLightingDescriptorSets(*candidate, clampedCascades, targetShadow, bindResources, track))
                {
                    out = {};
                    LogShadowVariantFailure(passLabel,
                                            clampedCascades,
                                            clampedMapSize,
                                            "descriptor binding unavailable");
                    return false;
                }

                if (!PrecreateVariantPipeline(*candidate, attachments))
                {
                    out = {};
                    LogShadowVariantFailure(passLabel,
                                            clampedCascades,
                                            clampedMapSize,
                                            "pipeline creation failed");
                    return false;
                }

                out.descriptorsBound = true;
                out.passInfo = std::move(candidate);
                out.cascades = clampedCascades;
                out.mapSize = clampedMapSize;
                out.active = true;
                return true;
            }
            catch (const std::exception &e)
            {
                out = {};
                LogShadowVariantFailure(passLabel, clampedCascades, clampedMapSize, e.what());
                return false;
            }
            catch (...)
            {
                out = {};
                LogShadowVariantFailure(passLabel, clampedCascades, clampedMapSize, nullptr);
                return false;
            }
        }

        void CommitLightingShadowVariant(StagedLightingShadowVariant &staged,
                                         std::shared_ptr<PassInfo> &passInfo,
                                         std::vector<ImageView *> &shadowFallbackViews,
                                         std::vector<Image *> &boundAO,
                                         std::vector<Buffer *> &boundLightStorage,
                                         std::vector<bool> &boundShadowsAvailable,
                                         std::vector<bool> &boundVsmAvailable,
                                         std::vector<ShadowAtlasBinding> &boundVsmAtlas,
                                         std::vector<uint8_t> &shadowSetValid,
                                         bool &boundForwardPlusEnabled,
                                         uint32_t &builtShadowCascades,
                                         uint32_t &builtShadowMapSize)
        {
            if (!staged.active || !staged.passInfo || !staged.descriptorsBound)
                return;

            std::shared_ptr<PassInfo> oldPassInfo = std::move(passInfo);
            passInfo = std::move(staged.passInfo);
            builtShadowCascades = staged.cascades;
            builtShadowMapSize = staged.mapSize;
            if (!staged.shadowFallbackViews.empty())
                shadowFallbackViews = std::move(staged.shadowFallbackViews);

            boundAO = std::move(staged.boundAO);
            boundLightStorage = std::move(staged.boundLightStorage);
            boundShadowsAvailable = std::move(staged.boundShadowsAvailable);
            boundVsmAvailable = std::move(staged.boundVsmAvailable);
            boundVsmAtlas = std::move(staged.boundVsmAtlas);
            shadowSetValid = std::move(staged.shadowSetValid);
            boundForwardPlusEnabled = staged.boundForwardPlusEnabled;

            staged = {};
            RetireModulePassInfo(oldPassInfo);
        }

        // The web editor can switch to any shadow size and cascade count the web profile allows, and the browser
        // cannot compile LightingPS for a new pair, so the editor bake compiles every pair once.
        void BakeWebEditorLightingVariants()
        {
            if (!ReadRuntimeBakeWebEditorShaders())
                return;

            for (uint32_t cascades = 1; cascades <= kWebMaxShadowCascades; cascades++)
            {
                for (uint32_t size : kWebShadowMapSizes)
                {
                    Shader *shader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Gbuffer/LightingPS.hlsl",
                                                     .entryPoint = "mainPS",
                                                     .stage = PE_SHADER_STAGE_FRAGMENT,
                                                     .defines = LightingDefines(cascades, size)});
                    Shader::Destroy(shader);
                }
            }
        }

        // PushConstants_Lighting by dword index (Structures.hlsl), shared by the opaque lighting pass and pass 2.
        void SetLightingPushConstants(CommandBuffer *cmd,
                                      Image *viewport,
                                      uint32_t passType,
                                      uint32_t builtCascades,
                                      bool clusterShadeSkybox = false,
                                      bool clusterDirectShading = false)
        {
            const auto &gSettings = Settings::Get<SceneSettings>();
            ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
            const bool shadowsAvailable = ShadowsActive(shadows);
            const uint32_t shaderCascades = EffectiveLightingCascades(builtCascades);
            const uint32_t shadowmapCascades =
                shadowsAvailable ? std::min(shadows.GetCascadeCount(), shaderCascades) : shaderCascades;
            Scene &scene = *GetActiveScene();

            cmd->SetConstantAt(0, (uint32_t)scene.GetPointLights().size()); // num point lights
            cmd->SetConstantAt(1, (uint32_t)scene.GetSpotLights().size());  // num spot lights
            cmd->SetConstantAt(2, (uint32_t)scene.GetAreaLights().size());  // num area lights
            cmd->SetConstantAt(3, ShadowTintActive(shadows));               // shadow tint maps drawn
            cmd->SetConstantAt(4, viewport->GetWidth_f());                  // framebuffer width
            cmd->SetConstantAt(5, viewport->GetHeight_f());                 // framebuffer height
            cmd->SetConstantAt(6, passType);                                // is transparent pass

            for (uint32_t i = 0; i < 4u; i++)
            {
                const bool active = shadowsAvailable && i < shadowmapCascades;
                // shadowmap cascade distances
                cmd->SetConstantAt(i + 8, active ? shadows.GetCascadeViewZ(i) : 0.0f);
                // cascade world-space texel sizes
                cmd->SetConstantAt(i + 12, active ? shadows.GetCascadeTexelSizeWorld(i) : 0.0f);
            }

            // Fixed bounds cover the same world wherever the camera goes: no fade with its distance (0 = off).
            const bool fixedShadows = gSettings.shadow_fixed_bounds && gSettings.shadow_bounds_radius > 0.0f;
            const float shadowFade = std::clamp(gSettings.shadow_fade_fraction, 0.0f, 1.0f);
            cmd->SetConstantAt(16, gSettings.shadow_distance);
            cmd->SetConstantAt(17, fixedShadows ? 0.0f : gSettings.shadow_distance * shadowFade);
            cmd->SetConstantAt(18, gSettings.shadow_normal_bias);
            cmd->SetConstantAt(19, gSettings.shadow_filter_radius);
            const uint32_t shadowDebugAndFlags =
                static_cast<uint32_t>(std::clamp(gSettings.shadow_debug_mode, 0, 3)) |
                ((SceneUsesClusterVisBuffer() && gSettings.cluster_debug_mode > 0) ? 0x100u : 0u) |
                (clusterDirectShading ? 0x200u : 0u) |
                (SceneUsesOpenPBR() ? 0x400u : 0u) |
                (clusterShadeSkybox ? 0x800u : 0u);
            cmd->SetConstantAt(20, shadowDebugAndFlags);
        }

        std::string DefinesKey(const std::vector<Define> &defines)
        {
            std::string key;
            for (const Define &define : defines)
                key += define.name + "=" + define.value + ";";

            return key;
        }

        void WarnUnshadowedLocalLights(Scene &scene, Image *atlas)
        {
            static const char *s_warnedReason = nullptr;

            const bool hasLocalLights = !scene.GetPointLights().empty() || !scene.GetSpotLights().empty();
            if (!Settings::Get<SceneSettings>().shadows || !hasLocalLights || !SceneSettingsActive())
                return;

            if (atlas)
            {
                s_warnedReason = nullptr;
                return;
            }

            const char *reason = "local shadow atlas unavailable";
            if (SceneUsesWebProfile() || RHII.GetApi() == PE_GRAPHICS_API_WEBGPU)
                reason = "local shadow atlas unsupported on web";
            else if (SceneUsesVirtualShadowMaps())
                reason = "virtual shadow map resources unavailable";
            else if (const auto *shadows = GetGlobalComponent<ShadowPass>();
                     shadows && shadows->HasLiveResources() && !shadows->HasLocalViews())
            {
                // Disabled and zero-intensity lights do not request an atlas.
                return;
            }

            if (reason == s_warnedReason)
                return;

            s_warnedReason = reason;
            PE_WARN("[Shadows] point and spot lights cast no shadows (%s)", reason);
        }
    } // namespace

    Image *ActiveAmbientOcclusionTarget(SceneRendererHost &renderer, const PostProcessProfile &pp)
    {
#if defined(PE_ANDROID)
        if (pp.ssao || pp.gtao)
            return renderer.GetRenderTarget("ssao");
#else
        if (pp.gtao)
            return renderer.GetRenderTarget("gtao");

        if (pp.ssao)
            return renderer.GetRenderTarget("ssao");
#endif

        return nullptr;
    }

    uint32_t EncodeAmbientOcclusionFlags(const PostProcessProfile &pp, const Image *aoRT)
    {
#if defined(PE_ANDROID)
        return aoRT && (pp.ssao || pp.gtao) ? 1u : 0u;
#else
        if (!aoRT)
            return 0u;

        if (pp.gtao)
        {
            uint32_t flags = 1u | 2u;
            if (pp.gtao_multi_bounce)
                flags |= 4u;
            if (pp.gtao_bent_normals)
                flags |= 8u;
            return flags;
        }

        return pp.ssao ? 1u : 0u;
#endif
    }

    void ClusterVisShadeTarget::Reset() noexcept
    {
        if (passInfo)
        {
            RetireModulePassInfo(passInfo);
            passInfo.reset();
        }

        shadowFallbackViews.clear();
        boundAO.clear();
        boundLightStorage.clear();
        boundTileLists.clear();
        boundShadowsAvailable.clear();
        boundVsmAvailable.clear();
        boundVsmAtlas.clear();
        shadowSetValid.clear();
        boundForwardPlusEnabled = true;
        descriptorsBound = false;
    }

    StagedLightingShadowVariant::StagedLightingShadowVariant(StagedLightingShadowVariant &&other) noexcept
        : passInfo(std::move(other.passInfo)),
          shadowFallbackViews(std::move(other.shadowFallbackViews)),
          boundAO(std::move(other.boundAO)),
          boundLightStorage(std::move(other.boundLightStorage)),
          boundShadowsAvailable(std::move(other.boundShadowsAvailable)),
          boundVsmAvailable(std::move(other.boundVsmAvailable)),
          boundVsmAtlas(std::move(other.boundVsmAtlas)),
          shadowSetValid(std::move(other.shadowSetValid)),
          boundForwardPlusEnabled(std::exchange(other.boundForwardPlusEnabled, true)),
          descriptorsBound(std::exchange(other.descriptorsBound, false)),
          cascades(std::exchange(other.cascades, 0u)),
          mapSize(std::exchange(other.mapSize, 0u)),
          active(std::exchange(other.active, false)),
          clusterVisShadePassInfo(std::move(other.clusterVisShadePassInfo)),
          clusterVisShadeShadowFallbackViews(std::move(other.clusterVisShadeShadowFallbackViews)),
          clusterVisShadeBoundAO(std::move(other.clusterVisShadeBoundAO)),
          clusterVisShadeBoundLightStorage(std::move(other.clusterVisShadeBoundLightStorage)),
          clusterVisShadeBoundShadowsAvailable(std::move(other.clusterVisShadeBoundShadowsAvailable)),
          clusterVisShadeBoundVsmAvailable(std::move(other.clusterVisShadeBoundVsmAvailable)),
          clusterVisShadeBoundVsmAtlas(std::move(other.clusterVisShadeBoundVsmAtlas)),
          clusterVisShadeShadowSetValid(std::move(other.clusterVisShadeShadowSetValid)),
          clusterVisShadeBoundForwardPlusEnabled(std::exchange(other.clusterVisShadeBoundForwardPlusEnabled, true)),
          clusterVisShadeDescriptorsBound(std::exchange(other.clusterVisShadeDescriptorsBound, false)),
          clusterVisShadeBuckets(std::move(other.clusterVisShadeBuckets))
    {
    }

    StagedLightingShadowVariant &StagedLightingShadowVariant::operator=(StagedLightingShadowVariant &&other) noexcept
    {
        if (this == &other)
            return *this;

        Reset();
        passInfo = std::move(other.passInfo);
        shadowFallbackViews = std::move(other.shadowFallbackViews);
        boundAO = std::move(other.boundAO);
        boundLightStorage = std::move(other.boundLightStorage);
        boundShadowsAvailable = std::move(other.boundShadowsAvailable);
        boundVsmAvailable = std::move(other.boundVsmAvailable);
        boundVsmAtlas = std::move(other.boundVsmAtlas);
        shadowSetValid = std::move(other.shadowSetValid);
        boundForwardPlusEnabled = std::exchange(other.boundForwardPlusEnabled, true);
        descriptorsBound = std::exchange(other.descriptorsBound, false);
        cascades = std::exchange(other.cascades, 0u);
        mapSize = std::exchange(other.mapSize, 0u);
        active = std::exchange(other.active, false);
        clusterVisShadePassInfo = std::move(other.clusterVisShadePassInfo);
        clusterVisShadeShadowFallbackViews = std::move(other.clusterVisShadeShadowFallbackViews);
        clusterVisShadeBoundAO = std::move(other.clusterVisShadeBoundAO);
        clusterVisShadeBoundLightStorage = std::move(other.clusterVisShadeBoundLightStorage);
        clusterVisShadeBoundShadowsAvailable = std::move(other.clusterVisShadeBoundShadowsAvailable);
        clusterVisShadeBoundVsmAvailable = std::move(other.clusterVisShadeBoundVsmAvailable);
        clusterVisShadeBoundVsmAtlas = std::move(other.clusterVisShadeBoundVsmAtlas);
        clusterVisShadeShadowSetValid = std::move(other.clusterVisShadeShadowSetValid);
        clusterVisShadeBoundForwardPlusEnabled = std::exchange(other.clusterVisShadeBoundForwardPlusEnabled, true);
        clusterVisShadeDescriptorsBound = std::exchange(other.clusterVisShadeDescriptorsBound, false);
        clusterVisShadeBuckets = std::move(other.clusterVisShadeBuckets);
        return *this;
    }

    StagedLightingShadowVariant::~StagedLightingShadowVariant()
    {
        Reset();
    }

    void StagedLightingShadowVariant::Reset() noexcept
    {
        if (passInfo)
        {
            RetireModulePassInfo(passInfo);
            passInfo.reset();
        }

        if (clusterVisShadePassInfo)
        {
            RetireModulePassInfo(clusterVisShadePassInfo);
            clusterVisShadePassInfo.reset();
        }

        for (ClusterVisShadeTarget &bucket : clusterVisShadeBuckets)
            bucket.Reset();

        shadowFallbackViews.clear();
        boundAO.clear();
        boundLightStorage.clear();
        boundShadowsAvailable.clear();
        boundVsmAvailable.clear();
        boundVsmAtlas.clear();
        shadowSetValid.clear();
        boundForwardPlusEnabled = true;
        descriptorsBound = false;
        cascades = 0;
        mapSize = 0;
        active = false;
        clusterVisShadeShadowFallbackViews.clear();
        clusterVisShadeBoundAO.clear();
        clusterVisShadeBoundLightStorage.clear();
        clusterVisShadeBoundShadowsAvailable.clear();
        clusterVisShadeBoundVsmAvailable.clear();
        clusterVisShadeBoundVsmAtlas.clear();
        clusterVisShadeShadowSetValid.clear();
        clusterVisShadeBoundForwardPlusEnabled = true;
        clusterVisShadeDescriptorsBound = false;
    }

    void LightOpaquePass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_srmRT = rs->GetRenderTarget("srm"); // Specular Roughness Metallic
        m_normalRT = rs->GetRenderTarget("normal");
        m_albedoRT = rs->GetRenderTarget("albedo");
        m_emissiveRT = rs->GetRenderTarget("emissive");
        m_viewportRT = rs->GetRenderTarget("viewport");
        m_ssaoRT = ActiveAmbientOcclusionTarget(*rs, ActivePostProcessProfile());
        m_depthStencilRT = rs->GetDepthStencilTarget("depthStencil");
        m_transparencyRT = rs->GetRenderTarget("transparency");
        m_visibilityRT = rs->GetRenderTarget("visibility");

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_viewportRT;
        m_attachments[0].loadOp = PE_LOAD_OP_CLEAR;

        m_uniforms.resize(RHII.GetFrameSlotCount());
        m_shadowSetValid.clear();
        m_clusterVisShadeShadowSetValid.clear();
        for (ClusterVisShadeTarget &bucket : m_clusterVisShadeBuckets)
            bucket.shadowSetValid.clear();
        m_clusterClassifyDescriptorsBound = false;
        m_clusterTileBucketsReady = false;
        m_preparedClusterVisShade = false;
        EnsureClusterTileBuffers();
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           EffectiveLightingCascades(m_builtShadowCascades),
                                           "LightOpaque");
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "LightOpaque");
        EnsureForwardPlusFallbackResources(m_forwardPlusFallbackTileData,
                                           m_forwardPlusFallbackLightIndices,
                                           "LightOpaque");
    }

    void LightOpaquePass::EnsureClusterTileBuffers()
    {
        if (SceneUsesWebProfile() || !m_viewportRT)
            return;

        if (!m_clusterTileIndirectBuffer)
        {
            m_clusterTileIndirectBuffer = Buffer::Create({
                .size = 3u * sizeof(uint32_t) * 4u,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_INDIRECT_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "ClusterVisShade_TileIndirectArgs",
            });
        }

        const uint32_t tilesX = (std::max(1u, m_viewportRT->GetWidth()) + 15u) >> 4u;
        const uint32_t tilesY = (std::max(1u, m_viewportRT->GetHeight()) + 15u) >> 4u;
        const uint32_t maxTiles = tilesX * tilesY;

        if (!m_clusterTileListBuffer || maxTiles > m_clusterTileListCapacity)
        {
            RetireClusterBuffer(m_clusterTileListBuffer);
            m_clusterTileListCapacity = maxTiles;
            m_clusterTileListBuffer = Buffer::Create({
                .size = 3u * static_cast<size_t>(m_clusterTileListCapacity) * sizeof(uint32_t),
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "ClusterVisShade_TileLists",
            });
            m_clusterClassifyBoundTileList.clear();
            for (ClusterVisShadeTarget &bucket : m_clusterVisShadeBuckets)
                bucket.boundTileLists.clear();
        }
    }

    std::vector<PassInfo *> LightOpaquePass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> infos{m_passInfo.get()};
        if (m_clusterVisShadePassInfo)
            infos.push_back(m_clusterVisShadePassInfo.get());
        if (m_clusterClassifyResetPassInfo)
            infos.push_back(m_clusterClassifyResetPassInfo.get());
        if (m_clusterClassifyPassInfo)
            infos.push_back(m_clusterClassifyPassInfo.get());

        for (const ClusterVisShadeTarget &bucket : m_clusterVisShadeBuckets)
        {
            if (bucket.passInfo)
                infos.push_back(bucket.passInfo.get());
        }

        return infos;
    }

    void LightOpaquePass::EnsureClusterVisShadePassInfo()
    {
        if (m_clusterVisShadePassInfo || SceneUsesWebProfile() || !m_viewportRT || !m_visibilityRT)
            return;

        const uint32_t cascades = EffectiveLightingCascades(m_builtShadowCascades);
        const uint32_t shadowMapSize = m_builtShadowMapSize > 0u
                                           ? m_builtShadowMapSize
                                           : std::max(1u, Settings::Get<SceneSettings>().shadow_map_size);

        m_clusterVisShadePassInfo = std::make_shared<PassInfo>();
        UpdateLightingPassInfo(*m_clusterVisShadePassInfo,
                               "cluster_vis_shade_pipeline",
                               m_viewportRT->GetFormat(),
                               false,
                               LightingDefines(cascades, shadowMapSize),
                               "Shaders/Gbuffer/ClusterVisShadePS.hlsl");
        m_clusterVisShadeShadowSetValid.clear();
        m_clusterVisShadeDescriptorsBound = false;
    }

    void LightOpaquePass::EnsureClusterClassifyPassInfos()
    {
        if (SceneUsesWebProfile() || !m_viewportRT || !m_visibilityRT)
            return;

        if (!m_clusterClassifyResetPassInfo)
        {
            m_clusterClassifyResetPassInfo = std::make_shared<PassInfo>();
            BuildClusterClassifyPassInfo(*m_clusterClassifyResetPassInfo,
                                         "cluster_material_classify_reset_pipeline",
                                         "mainResetCS");
            m_clusterClassifyDescriptorsBound = false;
        }

        if (!m_clusterClassifyPassInfo)
        {
            m_clusterClassifyPassInfo = std::make_shared<PassInfo>();
            BuildClusterClassifyPassInfo(*m_clusterClassifyPassInfo,
                                         "cluster_material_classify_pipeline",
                                         "mainClassifyCS");
            m_clusterClassifyDescriptorsBound = false;
        }
    }

    void LightOpaquePass::EnsureClusterTileBucketPassInfos()
    {
        if (SceneUsesWebProfile() || !m_viewportRT || !m_visibilityRT)
            return;

        const uint32_t cascades = EffectiveLightingCascades(m_builtShadowCascades);
        const uint32_t shadowMapSize = m_builtShadowMapSize > 0u
                                           ? m_builtShadowMapSize
                                           : std::max(1u, Settings::Get<SceneSettings>().shadow_map_size);
        const std::vector<Define> lightingDefines = LightingDefines(cascades, shadowMapSize);

        for (uint32_t bucket = 0u; bucket < static_cast<uint32_t>(m_clusterVisShadeBuckets.size()); ++bucket)
        {
            ClusterVisShadeTarget &target = m_clusterVisShadeBuckets[bucket];
            if (target.passInfo)
                continue;

            target.passInfo = std::make_shared<PassInfo>();
            UpdateClusterTilePassInfo(*target.passInfo, bucket, m_viewportRT->GetFormat(), lightingDefines);
            target.shadowSetValid.clear();
            target.descriptorsBound = false;
        }
    }

    void LightOpaquePass::UpdatePassInfo()
    {
        static std::once_flag webEditorBake;
        std::call_once(webEditorBake, BakeWebEditorLightingVariants);

        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const uint32_t cascades = std::clamp(settings.num_cascades, 1u, kWebMaxShadowCascades);
        const uint32_t shadowMapSize = std::max(1u, settings.shadow_map_size);
        const std::vector<Define> definesFrag = LightingDefines(cascades, shadowMapSize);

        UpdateLightingPassInfo(*m_passInfo,
                               "lighting_opaque_pipeline",
                               m_viewportRT->GetFormat(),
                               false,
                               definesFrag);

        if (m_clusterVisShadePassInfo)
        {
            UpdateLightingPassInfo(*m_clusterVisShadePassInfo,
                                   "cluster_vis_shade_pipeline",
                                   m_viewportRT->GetFormat(),
                                   false,
                                   definesFrag,
                                   "Shaders/Gbuffer/ClusterVisShadePS.hlsl");
            m_clusterVisShadeShadowSetValid.clear();
            m_clusterVisShadeDescriptorsBound = false;
        }

        if (m_clusterClassifyResetPassInfo)
        {
            UpdateClusterClassifyPassInfo(*m_clusterClassifyResetPassInfo,
                                          "cluster_material_classify_reset_pipeline",
                                          "mainResetCS");
            m_clusterClassifyDescriptorsBound = false;
        }

        if (m_clusterClassifyPassInfo)
        {
            UpdateClusterClassifyPassInfo(*m_clusterClassifyPassInfo,
                                          "cluster_material_classify_pipeline",
                                          "mainClassifyCS");
            m_clusterClassifyDescriptorsBound = false;
        }

        for (uint32_t bucket = 0u; bucket < static_cast<uint32_t>(m_clusterVisShadeBuckets.size()); ++bucket)
        {
            ClusterVisShadeTarget &target = m_clusterVisShadeBuckets[bucket];
            if (!target.passInfo)
                continue;

            UpdateClusterTilePassInfo(*target.passInfo, bucket, m_viewportRT->GetFormat(), definesFrag);
            target.shadowSetValid.clear();
            target.descriptorsBound = false;
        }

        m_builtShadowCascades = cascades;
        m_builtShadowMapSize = shadowMapSize;
        m_shadowSetValid.clear();
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           m_builtShadowCascades,
                                           "LightOpaque");
    }

    void LightOpaquePass::CreateUniforms(CommandBuffer *cmd)
    {

        for (auto &uniform : m_uniforms)
        {
            uniform = Buffer::Create({
                .size = RHII.AlignUniform(sizeof(LightPassUBO)) + RHII.AlignUniform(GlobalIlluminationPass::kUniformBytes),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "Gbuffer_uniform_buffer",
            });
            uniform->Map();
            uniform->Zero();
            uniform->Flush();
            uniform->Unmap();
        }

        UpdateDescriptorSets();
    }

    void LightOpaquePass::UpdateDescriptorSets()
    {
        UpdateDescriptorSetsForCascades(EffectiveLightingCascades(m_builtShadowCascades));
    }

    void LightOpaquePass::UpdateDescriptorSetsForCascades(uint32_t cascades)
    {
        LightingBindResources bindResources{
            .namePrefix = "LightOpaque",
            .bindScreenProbesAndReflections = true,
            .uniforms = m_uniforms,
            .depthStencilRT = m_depthStencilRT,
            .normalRT = m_normalRT,
            .albedoRT = m_albedoRT,
            .srmRT = m_srmRT,
            .emissiveRT = m_emissiveRT,
            .ssaoRT = m_ssaoRT,
            .transparencyRT = m_transparencyRT,
            .shadowFallbackUniforms = m_shadowFallbackUniforms,
            .shadowFallbackTexture = m_shadowFallbackTexture,
            .shadowFallbackSampler = m_shadowFallbackSampler,
            .vsmFallbackUniforms = m_vsmFallbackUniforms,
            .vsmFallbackPageTable = m_vsmFallbackPageTable,
            .forwardPlusFallbackTileData = m_forwardPlusFallbackTileData,
            .forwardPlusFallbackLightIndices = m_forwardPlusFallbackLightIndices,
        };
        LightingBindTracking track{
            .shadowFallbackViews = m_shadowFallbackViews,
            .boundAO = m_boundAO,
            .boundLightStorage = m_boundLightStorage,
            .boundShadowsAvailable = m_boundShadowsAvailable,
            .boundVsmAvailable = m_boundVsmAvailable,
            .boundVsmAtlas = m_boundVsmAtlas,
            .shadowSetValid = m_shadowSetValid,
            .boundForwardPlusEnabled = m_boundForwardPlusEnabled,
        };
        m_descriptorsBound =
            BindLightingDescriptorSets(*m_passInfo, cascades, ResolveShadowView(nullptr), bindResources, track);
        if (!m_descriptorsBound)
        {
            m_boundShadowsAvailable.clear();
            m_shadowSetValid.clear();
            m_boundVsmAvailable.clear();
            m_boundVsmAtlas.clear();
            m_boundAO.clear();
            m_boundLightStorage.clear();
        }

        if (m_clusterVisShadePassInfo)
            BindClusterVisShadeDescriptorSets(cascades);

        if (m_clusterClassifyResetPassInfo || m_clusterClassifyPassInfo)
            BindClusterClassifyDescriptorSets();

        for (uint32_t bucket = 0u; bucket < static_cast<uint32_t>(m_clusterVisShadeBuckets.size()); ++bucket)
        {
            if (!m_clusterVisShadeBuckets[bucket].passInfo)
                continue;

            const std::string prefix = "ClusterVisShadeBucket" + std::to_string(bucket);
            BindClusterVisShadeTarget(m_clusterVisShadeBuckets[bucket], cascades, prefix.c_str());
        }
    }

    void LightOpaquePass::BindClusterClassifyDescriptorSets()
    {
        m_clusterClassifyDescriptorsBound = false;

        Scene *scene = GetActiveScene();
        if (!scene ||
            !m_visibilityRT ||
            !scene->GetMeshConstants() ||
            !m_clusterTileIndirectBuffer ||
            !m_clusterTileListBuffer ||
            !m_clusterClassifyResetPassInfo ||
            !m_clusterClassifyPassInfo)
        {
            return;
        }

        const uint32_t swapCount = RHII.GetFrameSlotCount();
        m_clusterClassifyBoundVisibility.assign(swapCount, m_visibilityRT);
        m_clusterClassifyBoundMeshConstants.assign(swapCount, scene->GetMeshConstants());
        m_clusterClassifyBoundTileList.assign(swapCount, m_clusterTileListBuffer);

        for (uint32_t i = 0u; i < swapCount; ++i)
        {
            auto &resetSets = m_clusterClassifyResetPassInfo->GetDescriptors(i);
            if (!resetSets.empty() && resetSets[0])
            {
                Descriptor *resetSet = resetSets[0];
                if (resetSet->HasBinding(2))
                    resetSet->SetBuffer(2, m_clusterTileIndirectBuffer);
                resetSet->Update();
            }

            auto &classifySets = m_clusterClassifyPassInfo->GetDescriptors(i);
            if (!classifySets.empty() && classifySets[0])
            {
                Descriptor *classifySet = classifySets[0];
                if (classifySet->HasBinding(0))
                    classifySet->SetImageView(0, m_visibilityRT->GetSRV());
                if (classifySet->HasBinding(1))
                    classifySet->SetBuffer(1, scene->GetMeshConstants());
                if (classifySet->HasBinding(2))
                    classifySet->SetBuffer(2, m_clusterTileIndirectBuffer);
                if (classifySet->HasBinding(3))
                    classifySet->SetBuffer(3, m_clusterTileListBuffer);
                classifySet->Update();
            }
        }

        m_clusterClassifyDescriptorsBound = true;
    }

    void LightOpaquePass::UpdateClusterClassifyFrame(uint32_t frame, uint32_t swapCount, Scene *scene)
    {
        if (!m_clusterClassifyResetPassInfo ||
            !m_clusterClassifyPassInfo ||
            !m_visibilityRT ||
            !scene ||
            !scene->GetMeshConstants() ||
            !m_clusterTileIndirectBuffer ||
            !m_clusterTileListBuffer)
        {
            m_clusterClassifyDescriptorsBound = false;
            return;
        }

        if (!m_clusterClassifyDescriptorsBound)
        {
            BindClusterClassifyDescriptorSets();
            return;
        }

        Buffer *meshConstants = scene->GetMeshConstants();
        const bool needsUpdate = frame >= m_clusterClassifyBoundVisibility.size() ||
                                 frame >= m_clusterClassifyBoundMeshConstants.size() ||
                                 frame >= m_clusterClassifyBoundTileList.size() ||
                                 m_clusterClassifyBoundVisibility[frame] != m_visibilityRT ||
                                 m_clusterClassifyBoundMeshConstants[frame] != meshConstants ||
                                 m_clusterClassifyBoundTileList[frame] != m_clusterTileListBuffer;
        if (!needsUpdate)
            return;

        m_clusterClassifyBoundVisibility.resize(swapCount, nullptr);
        m_clusterClassifyBoundMeshConstants.resize(swapCount, nullptr);
        m_clusterClassifyBoundTileList.resize(swapCount, nullptr);

        auto &classifySets = m_clusterClassifyPassInfo->GetDescriptors(frame);
        if (!classifySets.empty() && classifySets[0])
        {
            Descriptor *classifySet = classifySets[0];
            if (classifySet->HasBinding(0))
                classifySet->SetImageView(0, m_visibilityRT->GetSRV());
            if (classifySet->HasBinding(1))
                classifySet->SetBuffer(1, meshConstants);
            if (classifySet->HasBinding(2))
                classifySet->SetBuffer(2, m_clusterTileIndirectBuffer);
            if (classifySet->HasBinding(3))
                classifySet->SetBuffer(3, m_clusterTileListBuffer);
            classifySet->Update();
        }

        m_clusterClassifyBoundVisibility[frame] = m_visibilityRT;
        m_clusterClassifyBoundMeshConstants[frame] = meshConstants;
        m_clusterClassifyBoundTileList[frame] = m_clusterTileListBuffer;
    }

    void LightOpaquePass::BindClusterVisShadeTarget(ClusterVisShadeTarget &target, uint32_t cascades, const char *namePrefix)
    {
        if (!target.passInfo)
            return;

        LightingBindResources bindResources{
            .namePrefix = namePrefix,
            .bindScreenProbesAndReflections = true,
            .uniforms = m_uniforms,
            .depthStencilRT = m_depthStencilRT,
            .normalRT = m_normalRT,
            .albedoRT = m_albedoRT,
            .srmRT = m_srmRT,
            .emissiveRT = m_emissiveRT,
            .ssaoRT = m_ssaoRT,
            .transparencyRT = m_transparencyRT,
            .visibilityRT = m_visibilityRT,
            .clusterTileListBuffer = m_clusterTileListBuffer,
            .shadowFallbackUniforms = m_shadowFallbackUniforms,
            .shadowFallbackTexture = m_shadowFallbackTexture,
            .shadowFallbackSampler = m_shadowFallbackSampler,
            .vsmFallbackUniforms = m_vsmFallbackUniforms,
            .vsmFallbackPageTable = m_vsmFallbackPageTable,
            .forwardPlusFallbackTileData = m_forwardPlusFallbackTileData,
            .forwardPlusFallbackLightIndices = m_forwardPlusFallbackLightIndices,
        };
        LightingBindTracking track{
            .shadowFallbackViews = target.shadowFallbackViews,
            .boundAO = target.boundAO,
            .boundLightStorage = target.boundLightStorage,
            .boundShadowsAvailable = target.boundShadowsAvailable,
            .boundVsmAvailable = target.boundVsmAvailable,
            .boundVsmAtlas = target.boundVsmAtlas,
            .shadowSetValid = target.shadowSetValid,
            .boundForwardPlusEnabled = target.boundForwardPlusEnabled,
            .boundTileLists = &target.boundTileLists,
        };
        target.descriptorsBound = BindLightingDescriptorSets(
            *target.passInfo, cascades, ResolveShadowView(nullptr), bindResources, track);
        if (!target.descriptorsBound)
        {
            target.boundShadowsAvailable.clear();
            target.shadowSetValid.clear();
            target.boundVsmAvailable.clear();
            target.boundVsmAtlas.clear();
            target.boundAO.clear();
            target.boundLightStorage.clear();
            target.boundTileLists.clear();
        }
    }

    void LightOpaquePass::UpdateClusterVisShadeTargetShadowSet(ClusterVisShadeTarget &target,
                                                               uint32_t frame,
                                                               uint32_t swapCount,
                                                               uint32_t cascadeCount,
                                                               const ShadowPass &shadows,
                                                               bool shadowsAvailable,
                                                               const VirtualShadowMapPass *vsm,
                                                               bool vsmAvailable,
                                                               Image *vsmAtlas,
                                                               const char *namePrefix)
    {
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           target.shadowFallbackViews,
                                           cascadeCount,
                                           namePrefix);
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, namePrefix);
        target.shadowSetValid.resize(swapCount, 0u);
        target.boundShadowsAvailable.resize(swapCount, false);
        target.boundVsmAvailable.resize(swapCount, false);
        target.boundVsmAtlas.resize(swapCount);

        auto &sets = target.passInfo->GetDescriptors(frame);
        if (sets.size() > 1 && sets[1])
        {
            UpdateShadowDescriptorSet(sets[1],
                                      frame,
                                      shadows.GetResourceView(),
                                      shadowsAvailable,
                                      vsm,
                                      vsmAvailable,
                                      m_shadowFallbackUniforms,
                                      target.shadowFallbackViews,
                                      m_shadowFallbackSampler,
                                      m_vsmFallbackUniforms,
                                      m_vsmFallbackPageTable,
                                      m_shadowFallbackTexture);
            target.shadowSetValid[frame] = 1u;
        }

        target.boundShadowsAvailable[frame] = shadowsAvailable;
        target.boundVsmAvailable[frame] = vsmAvailable;
        target.boundVsmAtlas[frame] = AtlasBinding(frame, vsmAtlas, vsmAvailable ? vsm : nullptr);
    }

    void LightOpaquePass::UpdateClusterVisShadeTargetSceneSet(ClusterVisShadeTarget &target,
                                                              uint32_t frame,
                                                              uint32_t swapCount,
                                                              Image *aoRT,
                                                              Scene *scene)
    {
        auto &sets = target.passInfo->GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return;

        Descriptor *set = sets[0];
        Image *boundAO = aoRT ? aoRT : m_albedoRT;
        if (boundAO && (frame >= target.boundAO.size() || target.boundAO[frame] != boundAO))
        {
            target.boundAO.resize(swapCount, nullptr);
            if (set->HasBinding(5))
                set->SetImageView(5, boundAO->GetSRV(), boundAO->GetSampler());

            target.boundAO[frame] = boundAO;
        }

        if (set->HasBinding(24) &&
            m_clusterTileListBuffer &&
            (frame >= target.boundTileLists.size() || target.boundTileLists[frame] != m_clusterTileListBuffer))
        {
            target.boundTileLists.resize(swapCount, nullptr);
            set->SetBuffer(24, m_clusterTileListBuffer);
            target.boundTileLists[frame] = m_clusterTileListBuffer;
        }

        const bool hasClusterBuffers = scene->GetBuffer() &&
                                       scene->GetMeshConstants() &&
                                       scene->GetMaterialTable() &&
                                       scene->GetMaterialByteBuffer();
        if (m_visibilityRT && hasClusterBuffers && set->HasBinding(14))
        {
            Buffer *fallback = scene->GetBuffer();
            auto bindBuf = [&](uint32_t binding, Buffer *buffer)
            {
                if (set->HasBinding(binding))
                    set->SetBuffer(binding, buffer ? buffer : fallback);
            };

            set->SetImageView(14, m_visibilityRT->GetSRV());
            bindBuf(15, scene->GetBuffer());
            bindBuf(16, scene->GetUniforms(frame));
            bindBuf(17, scene->GetMeshConstants());
            bindBuf(18, scene->GetMaterialTable());
            bindBuf(19, scene->GetMaterialByteBuffer());
            bindBuf(20, scene->GetClusterPositionBuffer());
            bindBuf(21, scene->GetClusterAttributeBuffer());
            if (set->HasBinding(22) && scene->GetDefaultSampler())
                set->SetSampler(22, scene->GetDefaultSampler());
            bindBuf(23, scene->GetOpenPBRSkinningBinding(frame));
        }

        set->Update();
    }

    void LightOpaquePass::UpdateClusterVisShadeTargetFrame(ClusterVisShadeTarget &target,
                                                           uint32_t frame,
                                                           uint32_t swapCount,
                                                           uint32_t cascadeCount,
                                                           const ShadowPass &shadows,
                                                           bool shadowsAvailable,
                                                           const VirtualShadowMapPass *vsm,
                                                           bool vsmAvailable,
                                                           Image *vsmAtlas,
                                                           Image *aoRT,
                                                           bool forwardPlusEnabled,
                                                           bool lightStorageMoved,
                                                           Image *screenIrradiance,
                                                           Image *reflections,
                                                           Scene *scene,
                                                           const char *namePrefix)
    {
        if (!target.passInfo || !scene)
            return;

        const bool targetLightStorageMoved =
            frame >= target.boundLightStorage.size() ||
            target.boundLightStorage[frame] != scene->GetLightStorage(frame);
        if (target.shadowFallbackViews.size() != cascadeCount * 2)
        {
            target.boundShadowsAvailable.clear();
            target.shadowSetValid.clear();
        }

        const bool shadowBindingsChanged = frame >= target.shadowSetValid.size() ||
                                           !target.shadowSetValid[frame] ||
                                           frame >= target.boundShadowsAvailable.size() ||
                                           frame >= target.boundVsmAvailable.size() ||
                                           frame >= target.boundVsmAtlas.size() ||
                                           shadowsAvailable != target.boundShadowsAvailable[frame] ||
                                           vsmAvailable != target.boundVsmAvailable[frame] ||
                                           target.boundVsmAtlas[frame] !=
                                               AtlasBinding(frame, vsmAtlas, vsmAvailable ? vsm : nullptr);
        if (!target.descriptorsBound ||
            forwardPlusEnabled != target.boundForwardPlusEnabled ||
            lightStorageMoved ||
            targetLightStorageMoved)
        {
            BindClusterVisShadeTarget(target, cascadeCount, namePrefix);
            if (!target.descriptorsBound)
                return;
        }
        else
        {
            if (shadowBindingsChanged)
            {
                UpdateClusterVisShadeTargetShadowSet(target,
                                                     frame,
                                                     swapCount,
                                                     cascadeCount,
                                                     shadows,
                                                     shadowsAvailable,
                                                     vsm,
                                                     vsmAvailable,
                                                     vsmAtlas,
                                                     namePrefix);
            }

            UpdateClusterVisShadeTargetSceneSet(target, frame, swapCount, aoRT, scene);
        }

        if (target.descriptorsBound)
        {
            BindProbeLighting(*target.passInfo,
                              m_uniforms[frame],
                              frame,
                              false,
                              screenIrradiance,
                              reflections);
        }
    }

    void LightOpaquePass::BindClusterVisShadeDescriptorSets(uint32_t cascades)
    {
        if (!m_clusterVisShadePassInfo)
            return;

        LightingBindResources bindResources{
            .namePrefix = "ClusterVisShade",
            .bindScreenProbesAndReflections = true,
            .uniforms = m_uniforms,
            .depthStencilRT = m_depthStencilRT,
            .normalRT = m_normalRT,
            .albedoRT = m_albedoRT,
            .srmRT = m_srmRT,
            .emissiveRT = m_emissiveRT,
            .ssaoRT = m_ssaoRT,
            .transparencyRT = m_transparencyRT,
            .visibilityRT = m_visibilityRT,
            .shadowFallbackUniforms = m_shadowFallbackUniforms,
            .shadowFallbackTexture = m_shadowFallbackTexture,
            .shadowFallbackSampler = m_shadowFallbackSampler,
            .vsmFallbackUniforms = m_vsmFallbackUniforms,
            .vsmFallbackPageTable = m_vsmFallbackPageTable,
            .forwardPlusFallbackTileData = m_forwardPlusFallbackTileData,
            .forwardPlusFallbackLightIndices = m_forwardPlusFallbackLightIndices,
        };
        LightingBindTracking track{
            .shadowFallbackViews = m_clusterVisShadeShadowFallbackViews,
            .boundAO = m_clusterVisShadeBoundAO,
            .boundLightStorage = m_clusterVisShadeBoundLightStorage,
            .boundShadowsAvailable = m_clusterVisShadeBoundShadowsAvailable,
            .boundVsmAvailable = m_clusterVisShadeBoundVsmAvailable,
            .boundVsmAtlas = m_clusterVisShadeBoundVsmAtlas,
            .shadowSetValid = m_clusterVisShadeShadowSetValid,
            .boundForwardPlusEnabled = m_clusterVisShadeBoundForwardPlusEnabled,
        };
        m_clusterVisShadeDescriptorsBound = BindLightingDescriptorSets(
            *m_clusterVisShadePassInfo, cascades, ResolveShadowView(nullptr), bindResources, track);
        if (!m_clusterVisShadeDescriptorsBound)
        {
            m_clusterVisShadeBoundShadowsAvailable.clear();
            m_clusterVisShadeShadowSetValid.clear();
            m_clusterVisShadeBoundVsmAvailable.clear();
            m_clusterVisShadeBoundVsmAtlas.clear();
            m_clusterVisShadeBoundAO.clear();
            m_clusterVisShadeBoundLightStorage.clear();
        }
    }

    void LightOpaquePass::UpdateClusterVisShadeShadowSet(uint32_t frame,
                                                         uint32_t swapCount,
                                                         uint32_t cascadeCount,
                                                         const ShadowPass &shadows,
                                                         bool shadowsAvailable,
                                                         const VirtualShadowMapPass *vsm,
                                                         bool vsmAvailable,
                                                         Image *vsmAtlas)
    {
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_clusterVisShadeShadowFallbackViews,
                                           cascadeCount,
                                           "ClusterVisShade");
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "ClusterVisShade");
        m_clusterVisShadeShadowSetValid.resize(swapCount, 0u);
        m_clusterVisShadeBoundShadowsAvailable.resize(swapCount, false);
        m_clusterVisShadeBoundVsmAvailable.resize(swapCount, false);
        m_clusterVisShadeBoundVsmAtlas.resize(swapCount);

        auto &sets = m_clusterVisShadePassInfo->GetDescriptors(frame);
        if (sets.size() > 1 && sets[1])
        {
            UpdateShadowDescriptorSet(sets[1],
                                      frame,
                                      shadows.GetResourceView(),
                                      shadowsAvailable,
                                      vsm,
                                      vsmAvailable,
                                      m_shadowFallbackUniforms,
                                      m_clusterVisShadeShadowFallbackViews,
                                      m_shadowFallbackSampler,
                                      m_vsmFallbackUniforms,
                                      m_vsmFallbackPageTable,
                                      m_shadowFallbackTexture);
            m_clusterVisShadeShadowSetValid[frame] = 1u;
        }

        m_clusterVisShadeBoundShadowsAvailable[frame] = shadowsAvailable;
        m_clusterVisShadeBoundVsmAvailable[frame] = vsmAvailable;
        m_clusterVisShadeBoundVsmAtlas[frame] = AtlasBinding(frame, vsmAtlas, vsmAvailable ? vsm : nullptr);
    }

    void LightOpaquePass::UpdateClusterVisShadeSceneSet(uint32_t frame, uint32_t swapCount, Image *aoRT, Scene *scene)
    {
        auto &sets = m_clusterVisShadePassInfo->GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return;

        Descriptor *set = sets[0];
        Image *boundAO = aoRT ? aoRT : m_albedoRT;
        if (boundAO && (frame >= m_clusterVisShadeBoundAO.size() || m_clusterVisShadeBoundAO[frame] != boundAO))
        {
            m_clusterVisShadeBoundAO.resize(swapCount, nullptr);
            if (set->HasBinding(5))
                set->SetImageView(5, boundAO->GetSRV(), boundAO->GetSampler());

            m_clusterVisShadeBoundAO[frame] = boundAO;
        }

        const bool hasClusterBuffers = scene->GetBuffer() &&
                                       scene->GetMeshConstants() &&
                                       scene->GetMaterialTable() &&
                                       scene->GetMaterialByteBuffer();
        if (m_visibilityRT && hasClusterBuffers)
        {
            Buffer *fallback = scene->GetBuffer();
            auto bindBuf = [&](uint32_t binding, Buffer *buffer)
            {
                if (set->HasBinding(binding))
                    set->SetBuffer(binding, buffer ? buffer : fallback);
            };

            if (set->HasBinding(14))
                set->SetImageView(14, m_visibilityRT->GetSRV());

            bindBuf(15, scene->GetBuffer());
            bindBuf(16, scene->GetUniforms(frame));
            bindBuf(17, scene->GetMeshConstants());
            bindBuf(18, scene->GetMaterialTable());
            bindBuf(19, scene->GetMaterialByteBuffer());
            bindBuf(20, scene->GetClusterPositionBuffer());
            bindBuf(21, scene->GetClusterAttributeBuffer());
            if (set->HasBinding(22) && scene->GetDefaultSampler())
                set->SetSampler(22, scene->GetDefaultSampler());
            bindBuf(23, scene->GetOpenPBRSkinningBinding(frame));
        }

        set->Update();
    }

    void LightOpaquePass::UpdateClusterVisShadeFrame(uint32_t frame,
                                                     uint32_t swapCount,
                                                     uint32_t cascadeCount,
                                                     const ShadowPass &shadows,
                                                     bool shadowsAvailable,
                                                     const VirtualShadowMapPass *vsm,
                                                     bool vsmAvailable,
                                                     Image *vsmAtlas,
                                                     Image *aoRT,
                                                     bool forwardPlusEnabled,
                                                     bool lightStorageMoved,
                                                     Image *screenIrradiance,
                                                     Image *reflections)
    {
        EnsureClusterVisShadePassInfo();
        if (!m_clusterVisShadePassInfo)
            return;

        Scene *scene = GetActiveScene();
        if (!scene)
            return;

        const bool clusterLightStorageMoved =
            frame >= m_clusterVisShadeBoundLightStorage.size() ||
            m_clusterVisShadeBoundLightStorage[frame] != scene->GetLightStorage(frame);
        if (m_clusterVisShadeShadowFallbackViews.size() != cascadeCount * 2)
        {
            m_clusterVisShadeBoundShadowsAvailable.clear();
            m_clusterVisShadeShadowSetValid.clear();
        }

        const bool shadowBindingsChanged = frame >= m_clusterVisShadeShadowSetValid.size() ||
                                           !m_clusterVisShadeShadowSetValid[frame] ||
                                           frame >= m_clusterVisShadeBoundShadowsAvailable.size() ||
                                           frame >= m_clusterVisShadeBoundVsmAvailable.size() ||
                                           frame >= m_clusterVisShadeBoundVsmAtlas.size() ||
                                           shadowsAvailable != m_clusterVisShadeBoundShadowsAvailable[frame] ||
                                           vsmAvailable != m_clusterVisShadeBoundVsmAvailable[frame] ||
                                           m_clusterVisShadeBoundVsmAtlas[frame] !=
                                               AtlasBinding(frame, vsmAtlas, vsmAvailable ? vsm : nullptr);
        if (!m_clusterVisShadeDescriptorsBound ||
            forwardPlusEnabled != m_clusterVisShadeBoundForwardPlusEnabled ||
            lightStorageMoved ||
            clusterLightStorageMoved)
        {
            BindClusterVisShadeDescriptorSets(cascadeCount);
            if (!m_clusterVisShadeDescriptorsBound)
                return;
        }
        else
        {
            if (shadowBindingsChanged)
            {
                UpdateClusterVisShadeShadowSet(
                    frame, swapCount, cascadeCount, shadows, shadowsAvailable, vsm, vsmAvailable, vsmAtlas);
            }

            UpdateClusterVisShadeSceneSet(frame, swapCount, aoRT, scene);
        }

        if (m_clusterVisShadeDescriptorsBound)
        {
            BindProbeLighting(*m_clusterVisShadePassInfo,
                              m_uniforms[frame],
                              frame,
                              false,
                              screenIrradiance,
                              reflections);
        }

        EnsureClusterClassifyPassInfos();
        EnsureClusterTileBucketPassInfos();
        UpdateClusterClassifyFrame(frame, swapCount, scene);

        for (uint32_t bucket = 0u; bucket < static_cast<uint32_t>(m_clusterVisShadeBuckets.size()); ++bucket)
        {
            const std::string prefix = "ClusterVisShadeBucket" + std::to_string(bucket);
            UpdateClusterVisShadeTargetFrame(m_clusterVisShadeBuckets[bucket],
                                             frame,
                                             swapCount,
                                             cascadeCount,
                                             shadows,
                                             shadowsAvailable,
                                             vsm,
                                             vsmAvailable,
                                             vsmAtlas,
                                             aoRT,
                                             forwardPlusEnabled,
                                             lightStorageMoved,
                                             screenIrradiance,
                                             reflections,
                                             scene,
                                             prefix.c_str());
        }

        m_clusterTileBucketsReady =
            m_clusterTileIndirectBuffer &&
            m_clusterTileListBuffer &&
            m_clusterClassifyResetPassInfo &&
            m_clusterClassifyPassInfo &&
            m_clusterClassifyDescriptorsBound &&
            std::all_of(m_clusterVisShadeBuckets.begin(),
                        m_clusterVisShadeBuckets.end(),
                        [](const ClusterVisShadeTarget &target)
                        { return target.passInfo && target.descriptorsBound; });
    }

    void LightOpaquePass::Update()
    {
        const auto &gSettings = Settings::Get<SceneSettings>();
        const auto &pp = ActivePostProcessProfile();
        SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        const VirtualShadowMapPass *vsm = GetGlobalComponent<VirtualShadowMapPass>();
        const bool shadowsAvailable = ShadowsActive(shadows);
        const bool vsmAvailable = VirtualShadowsActive(vsm);
        Image *vsmAtlas = vsmAvailable ? vsm->GetPhysicalAtlas() : LocalShadowAtlas(RHII.GetFrameIndex());
        const bool forwardPlusEnabled = gSettings.forward_plus;
        const uint32_t frame = RHII.GetFrameIndex();
        const uint32_t swapCount = RHII.GetFrameSlotCount();
        const bool lightStorageMoved =
            frame >= m_boundLightStorage.size() || m_boundLightStorage[frame] != GetActiveScene()->GetLightStorage(frame);
        Image *aoRT = ActiveAmbientOcclusionTarget(renderer, pp);
        m_ssaoRT = aoRT;

        WarnUnshadowedLocalLights(*GetActiveScene(), vsmAtlas);

        const uint32_t cascadeCount = EffectiveLightingCascades(m_builtShadowCascades);
        const bool cascadeCountChanged = m_shadowFallbackViews.size() != cascadeCount * 2;
        if (cascadeCountChanged)
        {
            m_boundShadowsAvailable.clear();
            m_shadowSetValid.clear();
        }

        const bool shadowBindingsChanged = frame >= m_shadowSetValid.size() ||
                                           !m_shadowSetValid[frame] ||
                                           frame >= m_boundShadowsAvailable.size() ||
                                           frame >= m_boundVsmAvailable.size() ||
                                           frame >= m_boundVsmAtlas.size() ||
                                           shadowsAvailable != m_boundShadowsAvailable[frame] ||
                                           vsmAvailable != m_boundVsmAvailable[frame] ||
                                           m_boundVsmAtlas[frame] !=
                                               AtlasBinding(frame, vsmAtlas, vsmAvailable ? vsm : nullptr);
        if (!m_descriptorsBound || forwardPlusEnabled != m_boundForwardPlusEnabled || lightStorageMoved)
        {
            UpdateDescriptorSets();
        }
        else
        {
            if (shadowBindingsChanged)
            {
                EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                                   m_shadowFallbackTexture,
                                                   m_shadowFallbackSampler,
                                                   m_shadowFallbackViews,
                                                   cascadeCount,
                                                   "LightOpaque");
                EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "LightOpaque");
                m_shadowSetValid.resize(swapCount, 0u);
                m_boundShadowsAvailable.resize(swapCount, false);
                m_boundVsmAvailable.resize(swapCount, false);
                m_boundVsmAtlas.resize(swapCount);

                auto &sets = m_passInfo->GetDescriptors(frame);
                if (sets.size() > 1 && sets[1])
                {
                    UpdateShadowDescriptorSet(sets[1],
                                              frame,
                                              shadows.GetResourceView(),
                                              shadowsAvailable,
                                              vsm,
                                              vsmAvailable,
                                              m_shadowFallbackUniforms,
                                              m_shadowFallbackViews,
                                              m_shadowFallbackSampler,
                                              m_vsmFallbackUniforms,
                                              m_vsmFallbackPageTable,
                                              m_shadowFallbackTexture);
                    m_shadowSetValid[frame] = 1u;
                }

                m_boundShadowsAvailable[frame] = shadowsAvailable;
                m_boundVsmAvailable[frame] = vsmAvailable;
                m_boundVsmAtlas[frame] = AtlasBinding(frame, vsmAtlas, vsmAvailable ? vsm : nullptr);
            }

            Image *boundAO = aoRT ? aoRT : m_albedoRT;
            if (boundAO && (frame >= m_boundAO.size() || m_boundAO[frame] != boundAO))
            {
                m_boundAO.resize(swapCount, nullptr);
                auto &sets = m_passInfo->GetDescriptors(frame);
                if (!sets.empty() && sets[0])
                {
                    sets[0]->SetImageView(5, boundAO->GetSRV(), boundAO->GetSampler());
                    sets[0]->Update();
                    m_boundAO[frame] = boundAO;
                }
            }
        }

        Camera *camera = GetActiveScene()->GetActiveCamera();

        m_ubo.invViewProj = camera->GetInvViewProjection();
        m_ubo.camPos = vec4(camera->GetPosition(), 1.0f);
        m_ubo.camForward = vec4(camera->GetFront(), m_depthStencilRT->GetClearColor().x);
        m_ubo.ssao = EncodeAmbientOcclusionFlags(pp, m_ssaoRT);
        m_ubo.ssr = pp.ssr;
        m_ubo.IBL = pp.IBL;
        // Volume blend: scale IBL by the per-effect factor (0 -> no IBL contribution) so it fades.
        m_ubo.IBL_intensity = pp.IBL_intensity * std::clamp(ActivePostProcessBlend().IBL, 0.0f, 1.0f);
        m_ubo.shadows = (shadowsAvailable || vsmAvailable) ? 1u : 0u;
        m_ubo.use_Disney_PBR = gSettings.use_Disney_PBR;
        m_ubo.orthographicCamera = camera->IsOrthographic() ? 1u : 0u;
        m_ubo.skyboxTanHalfFovY = tan(camera->Fovy() * 0.5f);
        m_ubo.physical_point_falloff = gSettings.physical_point_falloff ? 1.0f : 0.0f;
        m_ubo.forward_plus = forwardPlusEnabled ? 1u : 0u;
        m_ubo.fog_density = gSettings.fog && !gSettings.atmosphere ? gSettings.fog_density : 0.0f;
        m_ubo.fog_start = gSettings.fog_start;
        m_ubo.linear_color = SceneUsesLinearColor() ? 1u : 0u;
        Image *screenIrradiance = ActiveScreenIrradiance(RHII.GetFrameIndex());
        m_ubo.screen_probes = screenIrradiance ? 1u : 0u;
        Image *reflections = ActiveReflections(RHII.GetFrameIndex());
        m_ubo.reflections = reflections ? 1u : 0u;

        BufferRange range{};
        range.data = &m_ubo;
        range.size = sizeof(m_ubo);
        range.offset = 0;
        m_uniforms[RHII.GetFrameIndex()]->Copy(1, &range, false);
        BindProbeLighting(*m_passInfo, m_uniforms[RHII.GetFrameIndex()], RHII.GetFrameIndex(), false, screenIrradiance, reflections);

        m_preparedClusterVisShade = false;
        m_clusterTileBucketsReady = false;

        if (SceneUsesClusterDirectShading())
        {
            EnsureClusterTileBuffers();
            UpdateClusterVisShadeFrame(frame,
                                       swapCount,
                                       cascadeCount,
                                       shadows,
                                       shadowsAvailable,
                                       vsm,
                                       vsmAvailable,
                                       vsmAtlas,
                                       aoRT,
                                       forwardPlusEnabled,
                                       lightStorageMoved,
                                       screenIrradiance,
                                       reflections);
            m_preparedClusterVisShade = m_clusterVisShadePassInfo && m_clusterVisShadeDescriptorsBound;
        }
    }

    void LightOpaquePass::DeclareInputs(RGBuilder &builder)
    {
        builder.Read(m_depthStencilRT);
        builder.Read(m_normalRT);
        builder.Read(m_albedoRT);
        builder.Read(m_srmRT);
        builder.Read(m_emissiveRT);
        if (m_preparedClusterVisShade)
        {
            if (m_visibilityRT)
            {
                if (m_clusterTileBucketsReady)
                {
                    builder.Barrier(m_visibilityRT,
                                    PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER,
                                    PE_ACCESS_SHADER_SAMPLED_READ | PE_ACCESS_SHADER_READ);
                }
                else
                {
                    builder.Read(m_visibilityRT);
                }
            }
            if (Scene *scene = GetActiveScene())
                builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()));
        }

        ReadAmbientOcclusion(builder);
        builder.Read(m_transparencyRT);
        ReadProbeLighting(builder);
        if (Image *screen = ActiveScreenIrradiance(RHII.GetFrameIndex()))
            builder.Read(screen);
        if (Image *reflections = ActiveReflections(RHII.GetFrameIndex()))
            builder.Read(reflections);
        ReadForwardPlusTiles(builder);

        ReadLightingShadows(builder);
    }

    bool LightOpaquePass::HasNonClusteredOpaqueMeshes(Scene *scene)
    {
        if (!scene || scene->GetMeshCount() == 0u)
            return true;

        if (scene->HasTerrain() || scene->HasArenaVoxels())
            return true;

        const HingeField *hinges = scene->GetHingeField();
        if (hinges && hinges->Ready())
            return true;

        const bool openpbrActive = SceneUsesOpenPBR();
        const uint64_t geomVersion = scene->GetGeometryVersion();
        const bool hasClusterGeometry = scene->HasClusterGeometry();
        if (m_cachedClusterScene != scene ||
            m_cachedClusterGeomVersion != geomVersion ||
            m_cachedClusterOpenPBR != openpbrActive ||
            m_cachedHasClusterGeometry != hasClusterGeometry)
        {
            m_cachedClusterScene = scene;
            m_cachedClusterGeomVersion = geomVersion;
            m_cachedClusterOpenPBR = openpbrActive;
            m_cachedHasClusterGeometry = hasClusterGeometry;
            m_cachedHasNonClusteredMesh = false;
            m_cachedHasSkinnedOpaqueMesh = false;

            if (!hasClusterGeometry)
            {
                m_cachedHasNonClusteredMesh = true;
            }
            else
            {
                for (const Mesh &mesh : scene->GetMeshes())
                {
                    if (!mesh.live || mesh.indexCount == 0u)
                        continue;

                    if (mesh.renderType != RenderType::Opaque && mesh.renderType != RenderType::AlphaCut)
                        continue;

                    if (mesh.material && mesh.material->terrain)
                        continue;

                    if (openpbrActive && MeshUsesOpenPBR(mesh))
                        continue;

                    if (mesh.clusterBvhRootCount == 0u)
                    {
                        m_cachedHasNonClusteredMesh = true;
                        break;
                    }

                    if (mesh.skinned)
                        m_cachedHasSkinnedOpaqueMesh = true;
                }
            }
        }

        if (m_cachedHasNonClusteredMesh)
            return true;

        if (m_cachedHasSkinnedOpaqueMesh && !scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()))
            return true;

        return false;
    }

    void LightOpaquePass::ExecuteClusterMaterialClassify(CommandBuffer *cmd,
                                                         uint32_t width,
                                                         uint32_t height,
                                                         uint32_t tilesX,
                                                         uint32_t maxTilesPerBucket,
                                                         bool skipLightingPass)
    {
        auto ensureComputeTrackInit = [](Buffer *buf)
        {
            BufferTrackInfo &track = buf->GetTrackInfo();
            if (track.stageMask == PE_STAGE_NONE)
            {
                track.stageMask = PE_STAGE_COMPUTE_SHADER;
                track.accessMask = PE_ACCESS_NONE;
            }
        };
        ensureComputeTrackInit(m_clusterTileIndirectBuffer);
        ensureComputeTrackInit(m_clusterTileListBuffer);

        std::vector<BufferBarrierInfo> preClassifyBarriers{
            {m_clusterTileIndirectBuffer,
             PE_STAGE_COMPUTE_SHADER,
             PE_ACCESS_SHADER_WRITE,
             PE_QUEUE_FAMILY_IGNORED,
             0,
             PE_WHOLE_SIZE},
            {m_clusterTileListBuffer,
             PE_STAGE_COMPUTE_SHADER,
             PE_ACCESS_SHADER_WRITE,
             PE_QUEUE_FAMILY_IGNORED,
             0,
             PE_WHOLE_SIZE},
        };
        cmd->BufferBarriers(preClassifyBarriers);

        cmd->BindPipeline(*m_clusterClassifyResetPassInfo);
        cmd->Dispatch(1u, 1u, 1u);

        BufferBarrierInfo resetToClassifyBarrier{};
        resetToClassifyBarrier.buffer = m_clusterTileIndirectBuffer;
        resetToClassifyBarrier.stageMask = PE_STAGE_COMPUTE_SHADER;
        resetToClassifyBarrier.accessMask = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE;
        cmd->BufferBarrier(resetToClassifyBarrier);

        struct PushConstants_ClusterClassify
        {
            uint32_t width;
            uint32_t height;
            uint32_t tileCountX;
            uint32_t maxTilesPerBucket;
            uint32_t flags;
        } classifyPc{};
        classifyPc.width = width;
        classifyPc.height = height;
        classifyPc.tileCountX = tilesX;
        classifyPc.maxTilesPerBucket = maxTilesPerBucket;
        classifyPc.flags = (SceneUsesOpenPBR() ? 1u : 0u) | (skipLightingPass ? 2u : 0u);

        cmd->BindPipeline(*m_clusterClassifyPassInfo);
        cmd->SetConstants(classifyPc);
        cmd->PushConstants();
        cmd->Dispatch(tilesX, (std::max(1u, height) + 15u) >> 4u, 1u);

        std::vector<BufferBarrierInfo> postClassifyBarriers{
            {m_clusterTileIndirectBuffer,
             PE_STAGE_DRAW_INDIRECT,
             PE_ACCESS_INDIRECT_COMMAND_READ,
             PE_QUEUE_FAMILY_IGNORED,
             0,
             PE_WHOLE_SIZE},
            {m_clusterTileListBuffer,
             PE_STAGE_VERTEX_SHADER,
             PE_ACCESS_SHADER_READ,
             PE_QUEUE_FAMILY_IGNORED,
             0,
             PE_WHOLE_SIZE},
        };
        cmd->BufferBarriers(postClassifyBarriers);
    }

    void LightOpaquePass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_descriptorsBound)
            return;

        Scene *scene = GetActiveScene();
        const bool runClusterVisShade = m_preparedClusterVisShade &&
                                        m_clusterVisShadePassInfo &&
                                        m_clusterVisShadeDescriptorsBound &&
                                        m_visibilityRT &&
                                        scene &&
                                        scene->GetMeshCount() > 0;
        const bool skipLightingPass = runClusterVisShade && !HasNonClusteredOpaqueMeshes(scene);

        const uint32_t width = m_viewportRT->GetWidth();
        const uint32_t height = m_viewportRT->GetHeight();
        const uint32_t tilesX = (std::max(1u, width) + 15u) >> 4u;
        const uint32_t tilesY = (std::max(1u, height) + 15u) >> 4u;
        const uint32_t maxTilesPerBucket = tilesX * tilesY;
        const bool useTileBuckets = runClusterVisShade &&
                                    m_clusterTileBucketsReady &&
                                    m_clusterTileIndirectBuffer &&
                                    m_clusterTileListBuffer &&
                                    m_clusterTileListCapacity >= maxTilesPerBucket;

        const uint32_t frame = RHII.GetFrameIndex();
        AddForwardPlusReadBarriers(cmd, frame);

        if (useTileBuckets)
            ExecuteClusterMaterialClassify(cmd, width, height, tilesX, maxTilesPerBucket, skipLightingPass);

        SetLightingPushConstants(cmd, m_viewportRT, 0u, m_builtShadowCascades, skipLightingPass, m_preparedClusterVisShade);

        cmd->BeginPass(1, m_attachments.data(), "LightOpaquePass");
        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());

        if (!skipLightingPass)
        {
            cmd->BindPipeline(*m_passInfo);
            cmd->PushConstants();
            cmd->Draw(3, 1, 0, 0);
        }

        if (runClusterVisShade)
        {
            const uint32_t verticesOffset = static_cast<uint32_t>(scene->GetVerticesOffset());
            if (useTileBuckets)
            {
                if (skipLightingPass)
                {
                    cmd->BindPipeline(*m_clusterVisShadeBuckets[0].passInfo);
                    cmd->PushConstants();
                    cmd->DrawIndirect(m_clusterTileIndirectBuffer, 0, 1);
                }

                cmd->SetConstantAt(21, verticesOffset);
                cmd->BindPipeline(*m_clusterVisShadeBuckets[1].passInfo);
                cmd->PushConstants();
                cmd->DrawIndirect(m_clusterTileIndirectBuffer, 16, 1);

                cmd->SetConstantAt(21, verticesOffset);
                cmd->BindPipeline(*m_clusterVisShadeBuckets[2].passInfo);
                cmd->PushConstants();
                cmd->DrawIndirect(m_clusterTileIndirectBuffer, 32, 1);
            }
            else
            {
                cmd->SetConstantAt(21, verticesOffset);
                cmd->BindPipeline(*m_clusterVisShadePassInfo);
                cmd->PushConstants();
                cmd->Draw(3, 1, 0, 0);
            }
        }

        cmd->EndPass();
    }

    bool LightOpaquePass::NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const
    {
        if (!IsInitialized())
            return false;

        return m_builtShadowCascades != cascades || m_builtShadowMapSize != shadowMapSize;
    }

    bool LightOpaquePass::PrepareShadowVariant(uint32_t cascades,
                                               uint32_t shadowMapSize,
                                               StagedLightingShadowVariant &out,
                                               const ShadowPass::ShadowResourceView *stagedShadow)
    {
        if (!IsInitialized())
            return false;

        LightingBindResources bindResources{
            .namePrefix = "LightOpaque",
            .bindScreenProbesAndReflections = true,
            .uniforms = m_uniforms,
            .depthStencilRT = m_depthStencilRT,
            .normalRT = m_normalRT,
            .albedoRT = m_albedoRT,
            .srmRT = m_srmRT,
            .emissiveRT = m_emissiveRT,
            .ssaoRT = m_ssaoRT,
            .transparencyRT = m_transparencyRT,
            .shadowFallbackUniforms = m_shadowFallbackUniforms,
            .shadowFallbackTexture = m_shadowFallbackTexture,
            .shadowFallbackSampler = m_shadowFallbackSampler,
            .vsmFallbackUniforms = m_vsmFallbackUniforms,
            .vsmFallbackPageTable = m_vsmFallbackPageTable,
            .forwardPlusFallbackTileData = m_forwardPlusFallbackTileData,
            .forwardPlusFallbackLightIndices = m_forwardPlusFallbackLightIndices,
        };
        if (!PrepareLightingShadowVariant("LightOpaquePass",
                                          "lighting_opaque_pipeline",
                                          false,
                                          m_viewportRT,
                                          m_attachments,
                                          cascades,
                                          shadowMapSize,
                                          stagedShadow,
                                          bindResources,
                                          out))
        {
            return false;
        }

        if (m_clusterVisShadePassInfo)
        {
            const uint32_t clampedCascades = std::clamp(cascades, 1u, kWebMaxShadowCascades);
            const uint32_t clampedMapSize = std::max(1u, shadowMapSize);
            const std::vector<Define> definesFrag = LightingDefines(clampedCascades, clampedMapSize);
            try
            {
                auto candidate = std::make_shared<PassInfo>();
                BuildLightingPassInfo(*candidate,
                                      "cluster_vis_shade_pipeline",
                                      m_viewportRT->GetFormat(),
                                      false,
                                      definesFrag,
                                      "Shaders/Gbuffer/ClusterVisShadePS.hlsl");

                LightingBindResources clusterBindResources{
                    .namePrefix = "ClusterVisShade",
                    .bindScreenProbesAndReflections = true,
                    .uniforms = m_uniforms,
                    .depthStencilRT = m_depthStencilRT,
                    .normalRT = m_normalRT,
                    .albedoRT = m_albedoRT,
                    .srmRT = m_srmRT,
                    .emissiveRT = m_emissiveRT,
                    .ssaoRT = m_ssaoRT,
                    .transparencyRT = m_transparencyRT,
                    .visibilityRT = m_visibilityRT,
                    .shadowFallbackUniforms = m_shadowFallbackUniforms,
                    .shadowFallbackTexture = m_shadowFallbackTexture,
                    .shadowFallbackSampler = m_shadowFallbackSampler,
                    .vsmFallbackUniforms = m_vsmFallbackUniforms,
                    .vsmFallbackPageTable = m_vsmFallbackPageTable,
                    .forwardPlusFallbackTileData = m_forwardPlusFallbackTileData,
                    .forwardPlusFallbackLightIndices = m_forwardPlusFallbackLightIndices,
                };
                LightingBindTracking clusterTrack{
                    .shadowFallbackViews = out.clusterVisShadeShadowFallbackViews,
                    .boundAO = out.clusterVisShadeBoundAO,
                    .boundLightStorage = out.clusterVisShadeBoundLightStorage,
                    .boundShadowsAvailable = out.clusterVisShadeBoundShadowsAvailable,
                    .boundVsmAvailable = out.clusterVisShadeBoundVsmAvailable,
                    .boundVsmAtlas = out.clusterVisShadeBoundVsmAtlas,
                    .shadowSetValid = out.clusterVisShadeShadowSetValid,
                    .boundForwardPlusEnabled = out.clusterVisShadeBoundForwardPlusEnabled,
                };
                out.clusterVisShadeDescriptorsBound = BindLightingDescriptorSets(*candidate,
                                                                                 clampedCascades,
                                                                                 ResolveShadowView(stagedShadow),
                                                                                 clusterBindResources,
                                                                                 clusterTrack);
                if (!PrecreateVariantPipeline(*candidate, m_attachments))
                {
                    out = {};
                    LogShadowVariantFailure("ClusterVisShadePass",
                                            clampedCascades,
                                            clampedMapSize,
                                            "pipeline creation failed");
                    return false;
                }

                out.clusterVisShadePassInfo = std::move(candidate);
            }
            catch (const std::exception &e)
            {
                out = {};
                LogShadowVariantFailure("ClusterVisShadePass", clampedCascades, clampedMapSize, e.what());
                return false;
            }
            catch (...)
            {
                out = {};
                LogShadowVariantFailure("ClusterVisShadePass", clampedCascades, clampedMapSize, nullptr);
                return false;
            }
        }

        for (uint32_t bucket = 0u; bucket < static_cast<uint32_t>(m_clusterVisShadeBuckets.size()); ++bucket)
        {
            if (!m_clusterVisShadeBuckets[bucket].passInfo)
                continue;

            const uint32_t clampedCascades = std::clamp(cascades, 1u, kWebMaxShadowCascades);
            const uint32_t clampedMapSize = std::max(1u, shadowMapSize);
            const std::vector<Define> lightingDefines = LightingDefines(clampedCascades, clampedMapSize);
            const std::string prefix = "ClusterVisShadeBucket" + std::to_string(bucket);

            try
            {
                auto candidate = std::make_shared<PassInfo>();
                BuildClusterTilePassInfo(*candidate, bucket, m_viewportRT->GetFormat(), lightingDefines);

                ClusterVisShadeTarget &stagedBucket = out.clusterVisShadeBuckets[bucket];
                LightingBindResources clusterBindResources{
                    .namePrefix = prefix.c_str(),
                    .bindScreenProbesAndReflections = true,
                    .uniforms = m_uniforms,
                    .depthStencilRT = m_depthStencilRT,
                    .normalRT = m_normalRT,
                    .albedoRT = m_albedoRT,
                    .srmRT = m_srmRT,
                    .emissiveRT = m_emissiveRT,
                    .ssaoRT = m_ssaoRT,
                    .transparencyRT = m_transparencyRT,
                    .visibilityRT = m_visibilityRT,
                    .clusterTileListBuffer = m_clusterTileListBuffer,
                    .shadowFallbackUniforms = m_shadowFallbackUniforms,
                    .shadowFallbackTexture = m_shadowFallbackTexture,
                    .shadowFallbackSampler = m_shadowFallbackSampler,
                    .vsmFallbackUniforms = m_vsmFallbackUniforms,
                    .vsmFallbackPageTable = m_vsmFallbackPageTable,
                    .forwardPlusFallbackTileData = m_forwardPlusFallbackTileData,
                    .forwardPlusFallbackLightIndices = m_forwardPlusFallbackLightIndices,
                };
                LightingBindTracking clusterTrack{
                    .shadowFallbackViews = stagedBucket.shadowFallbackViews,
                    .boundAO = stagedBucket.boundAO,
                    .boundLightStorage = stagedBucket.boundLightStorage,
                    .boundShadowsAvailable = stagedBucket.boundShadowsAvailable,
                    .boundVsmAvailable = stagedBucket.boundVsmAvailable,
                    .boundVsmAtlas = stagedBucket.boundVsmAtlas,
                    .shadowSetValid = stagedBucket.shadowSetValid,
                    .boundForwardPlusEnabled = stagedBucket.boundForwardPlusEnabled,
                    .boundTileLists = &stagedBucket.boundTileLists,
                };
                stagedBucket.descriptorsBound = BindLightingDescriptorSets(*candidate,
                                                                           clampedCascades,
                                                                           ResolveShadowView(stagedShadow),
                                                                           clusterBindResources,
                                                                           clusterTrack);
                if (!PrecreateVariantPipeline(*candidate, m_attachments))
                {
                    out = {};
                    LogShadowVariantFailure(prefix.c_str(),
                                            clampedCascades,
                                            clampedMapSize,
                                            "pipeline creation failed");
                    return false;
                }

                stagedBucket.passInfo = std::move(candidate);
            }
            catch (const std::exception &e)
            {
                out = {};
                LogShadowVariantFailure(prefix.c_str(), clampedCascades, clampedMapSize, e.what());
                return false;
            }
            catch (...)
            {
                out = {};
                LogShadowVariantFailure(prefix.c_str(), clampedCascades, clampedMapSize, nullptr);
                return false;
            }
        }

        return true;
    }

    void LightOpaquePass::CommitShadowVariant(StagedLightingShadowVariant &staged)
    {
        const bool committing = staged.active && staged.passInfo && staged.descriptorsBound;
        if (committing && staged.clusterVisShadePassInfo)
        {
            std::shared_ptr<PassInfo> oldClusterPassInfo = std::move(m_clusterVisShadePassInfo);
            m_clusterVisShadePassInfo = std::move(staged.clusterVisShadePassInfo);
            if (!staged.clusterVisShadeShadowFallbackViews.empty())
                m_clusterVisShadeShadowFallbackViews = std::move(staged.clusterVisShadeShadowFallbackViews);

            m_clusterVisShadeBoundAO = std::move(staged.clusterVisShadeBoundAO);
            m_clusterVisShadeBoundLightStorage = std::move(staged.clusterVisShadeBoundLightStorage);
            m_clusterVisShadeBoundShadowsAvailable = std::move(staged.clusterVisShadeBoundShadowsAvailable);
            m_clusterVisShadeBoundVsmAvailable = std::move(staged.clusterVisShadeBoundVsmAvailable);
            m_clusterVisShadeBoundVsmAtlas = std::move(staged.clusterVisShadeBoundVsmAtlas);
            m_clusterVisShadeShadowSetValid = std::move(staged.clusterVisShadeShadowSetValid);
            m_clusterVisShadeBoundForwardPlusEnabled = staged.clusterVisShadeBoundForwardPlusEnabled;
            m_clusterVisShadeDescriptorsBound = staged.clusterVisShadeDescriptorsBound;
            RetireModulePassInfo(oldClusterPassInfo);
        }

        if (committing)
        {
            for (uint32_t bucket = 0u; bucket < static_cast<uint32_t>(m_clusterVisShadeBuckets.size()); ++bucket)
            {
                if (!staged.clusterVisShadeBuckets[bucket].passInfo)
                    continue;

                std::shared_ptr<PassInfo> oldBucketPassInfo = std::move(m_clusterVisShadeBuckets[bucket].passInfo);
                m_clusterVisShadeBuckets[bucket] = std::move(staged.clusterVisShadeBuckets[bucket]);
                RetireModulePassInfo(oldBucketPassInfo);
            }
        }

        CommitLightingShadowVariant(staged,
                                    m_passInfo,
                                    m_shadowFallbackViews,
                                    m_boundAO,
                                    m_boundLightStorage,
                                    m_boundShadowsAvailable,
                                    m_boundVsmAvailable,
                                    m_boundVsmAtlas,
                                    m_shadowSetValid,
                                    m_boundForwardPlusEnabled,
                                    m_builtShadowCascades,
                                    m_builtShadowMapSize);
        if (committing)
            m_descriptorsBound = true;
    }

    bool LightOpaquePass::RebuildShadowVariant()
    {
        if (!IsInitialized())
            return false;

        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const uint32_t cascades = std::clamp(settings.num_cascades, 1u, kWebMaxShadowCascades);
        const uint32_t shadowMapSize = std::max(1u, settings.shadow_map_size);

        StagedLightingShadowVariant staged;
        if (!PrepareShadowVariant(cascades, shadowMapSize, staged))
            return false;

        CommitShadowVariant(staged);
        return true;
    }

    void LightOpaquePass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;
        Init();

        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const uint32_t cascades = std::clamp(settings.num_cascades, 1u, kWebMaxShadowCascades);
        const uint32_t shadowMapSize = std::max(1u, settings.shadow_map_size);
        if (NeedsShadowVariantRebuild(cascades, shadowMapSize) && RebuildShadowVariant())
            return;

        UpdateDescriptorSets();
    }

    void LightOpaquePass::SyncBakedProbes()
    {
        Scene *scene = Settings::Get<SceneSettings>().global_illumination ? GetActiveScene() : nullptr;
        if (scene && !SceneUsesWebProfile() && ProbeLightingActive(RHII.GetFrameIndex()))
            scene = nullptr;

        if (scene == m_bakedScene && (!scene || (scene->GetGeneration() == m_bakedGeneration &&
                                                 scene->GetScenePath() == m_bakedPath)))
        {
            return;
        }

        m_bakedScene = scene;
        m_bakedGeneration = scene ? scene->GetGeneration() : 0;
        m_bakedPath = scene ? scene->GetScenePath() : std::filesystem::path{};
        if (m_bakedProbes)
        {
            RHII.AddToDeletionQueue([image = std::exchange(m_bakedProbes, nullptr),
                                     uniform = std::exchange(m_bakedUniform, nullptr)]() mutable
                                    {
                Image::Destroy(image);
                Buffer::Destroy(uniform); });
        }

        if (m_bakedPath.empty())
            return;

        auto path = m_bakedPath;
        path.replace_extension(".pegi");
        GlobalIlluminationPass::BakedProbesHeader header{};
        std::vector<uint16_t> texels;
        if (!ReadBakedProbes(path, header, texels))
            return;

        m_bakedProbes = UploadBakedProbes(texels);
        m_bakedUniform = Buffer::Create({
            .size = RHII.AlignUniform(GlobalIlluminationPass::kUniformBytes),
            .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
            .name = "GI_BakedVolume",
        });
        header.uniforms.rayCount = 0; // ProbeVolume.hlsl: packed distance band, no live rays.
        BufferRange range{};
        range.data = &header.uniforms;
        range.size = sizeof(header.uniforms);
        m_bakedUniform->Copy(1, &range, false);
        PE_INFO("[GI] loaded baked probes %s", path.string().c_str());
    }

    void LightOpaquePass::Destroy()
    {
        Image::Destroy(m_bakedProbes);
        m_bakedProbes = nullptr;
        Buffer::Destroy(m_bakedUniform);
        m_bakedUniform = nullptr;
        m_bakedScene = nullptr;
        m_bakedPath.clear();

        for (auto &uniform : m_uniforms)
            Buffer::Destroy(uniform);
        m_uniforms.clear();
        DestroyLightShadowFallbackResources(m_shadowFallbackUniforms,
                                            m_shadowFallbackTexture,
                                            m_shadowFallbackSampler,
                                            m_shadowFallbackViews);
        DestroyVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable);
        DestroyForwardPlusFallbackResources(m_forwardPlusFallbackTileData, m_forwardPlusFallbackLightIndices);
        m_boundShadowsAvailable.clear();
        m_shadowSetValid.clear();
        m_boundVsmAvailable.clear();
        m_boundVsmAtlas.clear();
        m_boundAO.clear();
        m_boundLightStorage.clear();
        m_descriptorsBound = false;
        m_builtShadowCascades = 0;
        m_builtShadowMapSize = 0;

        if (m_clusterVisShadePassInfo)
        {
            CommandBuffer::RetirePipelines(*m_clusterVisShadePassInfo);
            m_clusterVisShadePassInfo->DestroyShaders();
            m_clusterVisShadePassInfo.reset();
        }

        auto destroySecondaryPassInfo = [](std::shared_ptr<PassInfo> &info)
        {
            if (!info)
                return;

            CommandBuffer::RetirePipelines(*info);
            info->DestroyShaders();
            info.reset();
        };

        destroySecondaryPassInfo(m_clusterClassifyResetPassInfo);
        destroySecondaryPassInfo(m_clusterClassifyPassInfo);
        for (ClusterVisShadeTarget &bucket : m_clusterVisShadeBuckets)
        {
            destroySecondaryPassInfo(bucket.passInfo);
            bucket.Reset();
        }

        RetireClusterBuffer(m_clusterTileIndirectBuffer);
        RetireClusterBuffer(m_clusterTileListBuffer);
        m_clusterTileListCapacity = 0u;
        m_clusterClassifyBoundVisibility.clear();
        m_clusterClassifyBoundMeshConstants.clear();
        m_clusterClassifyBoundTileList.clear();
        m_clusterClassifyDescriptorsBound = false;
        m_clusterTileBucketsReady = false;

        m_clusterVisShadeShadowFallbackViews.clear();
        m_clusterVisShadeBoundShadowsAvailable.clear();
        m_clusterVisShadeShadowSetValid.clear();
        m_clusterVisShadeBoundVsmAvailable.clear();
        m_clusterVisShadeBoundVsmAtlas.clear();
        m_clusterVisShadeBoundAO.clear();
        m_clusterVisShadeBoundLightStorage.clear();
        m_clusterVisShadeDescriptorsBound = false;
        m_preparedClusterVisShade = false;
        m_visibilityRT = nullptr;
        m_cachedClusterScene = nullptr;
        m_cachedClusterGeomVersion = ~0ull;
        m_cachedClusterOpenPBR = false;
        m_cachedHasClusterGeometry = false;
        m_cachedHasNonClusteredMesh = true;
        m_cachedHasSkinnedOpaqueMesh = false;
    }

    void LightTransparentPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_srmRT = rs->GetRenderTarget("srm"); // Specular Roughness Metallic
        m_normalRT = rs->GetRenderTarget("normal");
        m_albedoRT = rs->GetRenderTarget("albedo");
        m_emissiveRT = rs->GetRenderTarget("emissive");
        m_viewportRT = rs->GetRenderTarget("viewport");
        m_ssaoRT = ActiveAmbientOcclusionTarget(*rs, ActivePostProcessProfile());
        m_depthStencilRT = rs->GetDepthStencilTarget("depthStencil");
        m_transparencyRT = rs->GetRenderTarget("transparency");

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_viewportRT;
        m_attachments[0].loadOp = PE_LOAD_OP_LOAD;

        m_uniforms.resize(RHII.GetFrameSlotCount());
        m_shadowSetValid.clear();
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           EffectiveLightingCascades(m_builtShadowCascades),
                                           "LightTransparent");
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "LightTransparent");
        EnsureForwardPlusFallbackResources(m_forwardPlusFallbackTileData,
                                           m_forwardPlusFallbackLightIndices,
                                           "LightTransparent");
    }

    void LightTransparentPass::UpdatePassInfo()
    {
        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const uint32_t cascades = std::clamp(settings.num_cascades, 1u, kWebMaxShadowCascades);
        const uint32_t shadowMapSize = std::max(1u, settings.shadow_map_size);

        UpdateLightingPassInfo(*m_passInfo,
                               "lighting_transparent_pipeline",
                               m_viewportRT->GetFormat(),
                               true,
                               LightingDefines());

        m_builtShadowCascades = cascades;
        m_builtShadowMapSize = shadowMapSize;
        m_shadowSetValid.clear();
        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           m_builtShadowCascades,
                                           "LightTransparent");
    }

    void LightTransparentPass::CreateUniforms(CommandBuffer *cmd)
    {
        for (auto &uniform : m_uniforms)
        {
            uniform = Buffer::Create({
                .size = RHII.AlignUniform(sizeof(LightPassUBO)) + RHII.AlignUniform(GlobalIlluminationPass::kUniformBytes),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "Gbuffer_uniform_buffer",
            });
            uniform->Map();
            uniform->Zero();
            uniform->Flush();
            uniform->Unmap();
        }

        UpdateDescriptorSets();
    }

    void LightTransparentPass::UpdateDescriptorSets()
    {
        UpdateDescriptorSetsForCascades(EffectiveLightingCascades(m_builtShadowCascades));
    }

    void LightTransparentPass::UpdateDescriptorSetsForCascades(uint32_t cascades)
    {
        LightingBindResources bindResources{
            .namePrefix = "LightTransparent",
            .bindScreenProbesAndReflections = false,
            .uniforms = m_uniforms,
            .depthStencilRT = m_depthStencilRT,
            .normalRT = m_normalRT,
            .albedoRT = m_albedoRT,
            .srmRT = m_srmRT,
            .emissiveRT = m_emissiveRT,
            .ssaoRT = m_ssaoRT,
            .transparencyRT = m_transparencyRT,
            .shadowFallbackUniforms = m_shadowFallbackUniforms,
            .shadowFallbackTexture = m_shadowFallbackTexture,
            .shadowFallbackSampler = m_shadowFallbackSampler,
            .vsmFallbackUniforms = m_vsmFallbackUniforms,
            .vsmFallbackPageTable = m_vsmFallbackPageTable,
            .forwardPlusFallbackTileData = m_forwardPlusFallbackTileData,
            .forwardPlusFallbackLightIndices = m_forwardPlusFallbackLightIndices,
        };
        LightingBindTracking track{
            .shadowFallbackViews = m_shadowFallbackViews,
            .boundAO = m_boundAO,
            .boundLightStorage = m_boundLightStorage,
            .boundShadowsAvailable = m_boundShadowsAvailable,
            .boundVsmAvailable = m_boundVsmAvailable,
            .boundVsmAtlas = m_boundVsmAtlas,
            .shadowSetValid = m_shadowSetValid,
            .boundForwardPlusEnabled = m_boundForwardPlusEnabled,
        };
        m_descriptorsBound =
            BindLightingDescriptorSets(*m_passInfo, cascades, ResolveShadowView(nullptr), bindResources, track);
        if (!m_descriptorsBound)
        {
            m_boundShadowsAvailable.clear();
            m_shadowSetValid.clear();
            m_boundVsmAvailable.clear();
            m_boundVsmAtlas.clear();
            m_boundAO.clear();
            m_boundLightStorage.clear();
        }
    }

    void LightTransparentPass::Update()
    {
        const auto &gSettings = Settings::Get<SceneSettings>();
        const auto &pp = ActivePostProcessProfile();
        SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        const VirtualShadowMapPass *vsm = GetGlobalComponent<VirtualShadowMapPass>();
        const bool shadowsAvailable = ShadowsActive(shadows);
        const bool vsmAvailable = VirtualShadowsActive(vsm);
        Image *vsmAtlas = vsmAvailable ? vsm->GetPhysicalAtlas() : LocalShadowAtlas(RHII.GetFrameIndex());
        const bool forwardPlusEnabled = gSettings.forward_plus;
        const uint32_t frame = RHII.GetFrameIndex();
        const uint32_t swapCount = RHII.GetFrameSlotCount();
        const bool lightStorageMoved =
            frame >= m_boundLightStorage.size() || m_boundLightStorage[frame] != GetActiveScene()->GetLightStorage(frame);
        Image *aoRT = ActiveAmbientOcclusionTarget(renderer, pp);
        m_ssaoRT = aoRT;

        const uint32_t cascadeCount = EffectiveLightingCascades(m_builtShadowCascades);
        const bool cascadeCountChanged = m_shadowFallbackViews.size() != cascadeCount * 2;
        if (cascadeCountChanged)
        {
            m_boundShadowsAvailable.clear();
            m_shadowSetValid.clear();
        }

        const bool shadowBindingsChanged = frame >= m_shadowSetValid.size() ||
                                           !m_shadowSetValid[frame] ||
                                           frame >= m_boundShadowsAvailable.size() ||
                                           frame >= m_boundVsmAvailable.size() ||
                                           frame >= m_boundVsmAtlas.size() ||
                                           shadowsAvailable != m_boundShadowsAvailable[frame] ||
                                           vsmAvailable != m_boundVsmAvailable[frame] ||
                                           m_boundVsmAtlas[frame] !=
                                               AtlasBinding(frame, vsmAtlas, vsmAvailable ? vsm : nullptr);
        if (!m_descriptorsBound || forwardPlusEnabled != m_boundForwardPlusEnabled || lightStorageMoved)
        {
            UpdateDescriptorSets();
        }
        else
        {
            if (shadowBindingsChanged)
            {
                EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                                   m_shadowFallbackTexture,
                                                   m_shadowFallbackSampler,
                                                   m_shadowFallbackViews,
                                                   cascadeCount,
                                                   "LightTransparent");
                EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "LightTransparent");
                m_shadowSetValid.resize(swapCount, 0u);
                m_boundShadowsAvailable.resize(swapCount, false);
                m_boundVsmAvailable.resize(swapCount, false);
                m_boundVsmAtlas.resize(swapCount);

                auto &sets = m_passInfo->GetDescriptors(frame);
                if (sets.size() > 1 && sets[1])
                {
                    UpdateShadowDescriptorSet(sets[1],
                                              frame,
                                              shadows.GetResourceView(),
                                              shadowsAvailable,
                                              vsm,
                                              vsmAvailable,
                                              m_shadowFallbackUniforms,
                                              m_shadowFallbackViews,
                                              m_shadowFallbackSampler,
                                              m_vsmFallbackUniforms,
                                              m_vsmFallbackPageTable,
                                              m_shadowFallbackTexture);
                    m_shadowSetValid[frame] = 1u;
                }

                m_boundShadowsAvailable[frame] = shadowsAvailable;
                m_boundVsmAvailable[frame] = vsmAvailable;
                m_boundVsmAtlas[frame] = AtlasBinding(frame, vsmAtlas, vsmAvailable ? vsm : nullptr);
            }

            Image *boundAO = aoRT ? aoRT : m_albedoRT;
            if (boundAO && (frame >= m_boundAO.size() || m_boundAO[frame] != boundAO))
            {
                m_boundAO.resize(swapCount, nullptr);
                auto &sets = m_passInfo->GetDescriptors(frame);
                if (!sets.empty() && sets[0])
                {
                    sets[0]->SetImageView(5, boundAO->GetSRV(), boundAO->GetSampler());
                    sets[0]->Update();
                    m_boundAO[frame] = boundAO;
                }
            }
        }

        Camera *camera = GetActiveScene()->GetActiveCamera();

        m_ubo.invViewProj = camera->GetInvViewProjection();
        m_ubo.camPos = vec4(camera->GetPosition(), 1.0f);
        m_ubo.camForward = vec4(camera->GetFront(), m_depthStencilRT->GetClearColor().x);
        m_ubo.ssao = EncodeAmbientOcclusionFlags(pp, m_ssaoRT);
        m_ubo.ssr = pp.ssr;
        m_ubo.IBL = pp.IBL;
        // Volume blend: scale IBL by the per-effect factor (0 -> no IBL contribution) so it fades.
        m_ubo.IBL_intensity = pp.IBL_intensity * std::clamp(ActivePostProcessBlend().IBL, 0.0f, 1.0f);
        m_ubo.shadows = (shadowsAvailable || vsmAvailable) ? 1u : 0u;
        m_ubo.use_Disney_PBR = gSettings.use_Disney_PBR;
        m_ubo.orthographicCamera = camera->IsOrthographic() ? 1u : 0u;
        m_ubo.skyboxTanHalfFovY = tan(camera->Fovy() * 0.5f);
        m_ubo.physical_point_falloff = gSettings.physical_point_falloff ? 1.0f : 0.0f;
        m_ubo.forward_plus = forwardPlusEnabled ? 1u : 0u;
        m_ubo.fog_density = gSettings.fog && !gSettings.atmosphere ? gSettings.fog_density : 0.0f;
        m_ubo.fog_start = gSettings.fog_start;
        m_ubo.linear_color = SceneUsesLinearColor() ? 1u : 0u;

        BufferRange range{};
        range.data = &m_ubo;
        range.size = sizeof(m_ubo);
        range.offset = 0;
        m_uniforms[RHII.GetFrameIndex()]->Copy(1, &range, false);
        BindProbeLighting(*m_passInfo, m_uniforms[RHII.GetFrameIndex()], RHII.GetFrameIndex());
    }

    void LightTransparentPass::DeclareInputs(RGBuilder &builder)
    {
        builder.Read(m_depthStencilRT);
        builder.Read(m_normalRT);
        builder.Read(m_albedoRT);
        builder.Read(m_srmRT);
        builder.Read(m_emissiveRT);

        ReadAmbientOcclusion(builder);
        builder.Read(m_transparencyRT);
        ReadProbeLighting(builder);
        ReadForwardPlusTiles(builder);

        ReadLightingShadows(builder);
    }

    void LightTransparentPass::ExecutePass(CommandBuffer *cmd)
    {
        Scene &scene = *GetActiveScene();
        if (!GbufferTransparentPass::OrderedLayers(scene))
        {
            Composite(cmd, false);
            return;
        }

        // Mixed scenes use the same list in OpenPBRForward, after the opaque resolves.
        if (SceneUsesOpenPBR() && !scene.GetOpenPBRForwardModules().empty())
            return;

        auto *gbuffer = GetGlobalComponent<GbufferTransparentPass>();
        for (const auto &draw : scene.GetOpenPBRForwardDraws(*scene.GetActiveCamera(), true))
        {
            gbuffer->DrawLayer(cmd, scene, draw.slot, draw.indexCount,
                               draw.firstIndex, draw.vertexOffset, draw.transmission);
            Composite(cmd, true);
        }
    }

    void LightTransparentPass::Composite(CommandBuffer *cmd, bool layer)
    {
        if (!m_descriptorsBound)
            return;

        // Only the transparent G-buffer can populate the mask before this composite.
        Scene &scene = *GetActiveScene();
        if (!scene.HasTransparentMeshes() && !GetGlobalComponent<GbufferTransparentPass>()->WaterDrawCount())
            return;

        const auto &gSettings = Settings::Get<SceneSettings>();
        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        const bool shadowsAvailable = ShadowsActive(shadows);
        const uint32_t shaderCascades = EffectiveLightingCascades(m_builtShadowCascades);
        const uint32_t shadowmapCascades =
            shadowsAvailable ? std::min(shadows.GetCascadeCount(), shaderCascades) : shaderCascades;

        const uint32_t frame = RHII.GetFrameIndex();
        AddForwardPlusReadBarriers(cmd, frame);

        cmd->SetConstantAt(0, (uint32_t)scene.GetPointLights().size()); // num point lights
        cmd->SetConstantAt(1, (uint32_t)scene.GetSpotLights().size());  // num spot lights
        cmd->SetConstantAt(2, (uint32_t)scene.GetAreaLights().size());  // num area lights
        cmd->SetConstantAt(3, ShadowTintActive(shadows));               // shadow tint maps drawn
        cmd->SetConstantAt(4, m_viewportRT->GetWidth_f());              // framebuffer width
        cmd->SetConstantAt(5, m_viewportRT->GetHeight_f());             // framebuffer height
        const bool weighted = scene.NeedsWeightedBlend() &&
                              RequireActiveSceneRendererHost().GetRenderTarget("weightedColor");
        const uint32_t mode = layer ? 4u : weighted ? 3u
                                                    : 1u;
        cmd->SetConstantAt(6, mode);
        for (uint32_t i = 0; i < 4u; i++)
        {
            const bool active = shadowsAvailable && i < shadowmapCascades;
            cmd->SetConstantAt(i + 8, active ? shadows.GetCascadeViewZ(i) : 0.0f);           // shadowmap cascade distances
            cmd->SetConstantAt(i + 12, active ? shadows.GetCascadeTexelSizeWorld(i) : 0.0f); // cascade world-space texel sizes
        }
        // Fixed bounds cover the same world wherever the camera goes: no fade with its distance (0 = off).
        const bool fixedShadows = gSettings.shadow_fixed_bounds && gSettings.shadow_bounds_radius > 0.0f;
        const float shadowFade = std::clamp(gSettings.shadow_fade_fraction, 0.0f, 1.0f);
        cmd->SetConstantAt(16, gSettings.shadow_distance);
        cmd->SetConstantAt(17, fixedShadows ? 0.0f : gSettings.shadow_distance * shadowFade);
        cmd->SetConstantAt(18, gSettings.shadow_normal_bias);
        cmd->SetConstantAt(19, gSettings.shadow_filter_radius);
        cmd->SetConstantAt(20, static_cast<uint32_t>(std::clamp(gSettings.shadow_debug_mode, 0, 3)));

        cmd->BeginPass(1, m_attachments.data(), "LightTransparentPass");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();
    }

    bool LightTransparentPass::NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const
    {
        if (!IsInitialized())
            return false;

        return m_builtShadowCascades != cascades || m_builtShadowMapSize != shadowMapSize;
    }

    bool LightTransparentPass::PrepareShadowVariant(uint32_t cascades,
                                                    uint32_t shadowMapSize,
                                                    StagedLightingShadowVariant &out,
                                                    const ShadowPass::ShadowResourceView *stagedShadow)
    {
        if (!IsInitialized())
            return false;

        LightingBindResources bindResources{
            .namePrefix = "LightTransparent",
            .bindScreenProbesAndReflections = false,
            .uniforms = m_uniforms,
            .depthStencilRT = m_depthStencilRT,
            .normalRT = m_normalRT,
            .albedoRT = m_albedoRT,
            .srmRT = m_srmRT,
            .emissiveRT = m_emissiveRT,
            .ssaoRT = m_ssaoRT,
            .transparencyRT = m_transparencyRT,
            .shadowFallbackUniforms = m_shadowFallbackUniforms,
            .shadowFallbackTexture = m_shadowFallbackTexture,
            .shadowFallbackSampler = m_shadowFallbackSampler,
            .vsmFallbackUniforms = m_vsmFallbackUniforms,
            .vsmFallbackPageTable = m_vsmFallbackPageTable,
            .forwardPlusFallbackTileData = m_forwardPlusFallbackTileData,
            .forwardPlusFallbackLightIndices = m_forwardPlusFallbackLightIndices,
        };
        return PrepareLightingShadowVariant("LightTransparentPass",
                                            "lighting_transparent_pipeline",
                                            true,
                                            m_viewportRT,
                                            m_attachments,
                                            cascades,
                                            shadowMapSize,
                                            stagedShadow,
                                            bindResources,
                                            out);
    }

    void LightTransparentPass::CommitShadowVariant(StagedLightingShadowVariant &staged)
    {
        const bool committing = staged.active && staged.passInfo && staged.descriptorsBound;
        CommitLightingShadowVariant(staged,
                                    m_passInfo,
                                    m_shadowFallbackViews,
                                    m_boundAO,
                                    m_boundLightStorage,
                                    m_boundShadowsAvailable,
                                    m_boundVsmAvailable,
                                    m_boundVsmAtlas,
                                    m_shadowSetValid,
                                    m_boundForwardPlusEnabled,
                                    m_builtShadowCascades,
                                    m_builtShadowMapSize);
        if (committing)
            m_descriptorsBound = true;
    }

    bool LightTransparentPass::RebuildShadowVariant()
    {
        if (!IsInitialized())
            return false;

        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const uint32_t cascades = std::clamp(settings.num_cascades, 1u, kWebMaxShadowCascades);
        const uint32_t shadowMapSize = std::max(1u, settings.shadow_map_size);

        StagedLightingShadowVariant staged;
        if (!PrepareShadowVariant(cascades, shadowMapSize, staged))
            return false;

        CommitShadowVariant(staged);
        return true;
    }

    void LightTransparentPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;
        Init();

        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const uint32_t cascades = std::clamp(settings.num_cascades, 1u, kWebMaxShadowCascades);
        const uint32_t shadowMapSize = std::max(1u, settings.shadow_map_size);
        if (NeedsShadowVariantRebuild(cascades, shadowMapSize) && RebuildShadowVariant())
            return;

        UpdateDescriptorSets();
    }

    void LightTransparentPass::Destroy()
    {
        for (auto &uniform : m_uniforms)
            Buffer::Destroy(uniform);
        m_uniforms.clear();
        DestroyLightShadowFallbackResources(m_shadowFallbackUniforms,
                                            m_shadowFallbackTexture,
                                            m_shadowFallbackSampler,
                                            m_shadowFallbackViews);
        DestroyVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable);
        DestroyForwardPlusFallbackResources(m_forwardPlusFallbackTileData, m_forwardPlusFallbackLightIndices);
        m_boundShadowsAvailable.clear();
        m_shadowSetValid.clear();
        m_boundVsmAvailable.clear();
        m_boundVsmAtlas.clear();
        m_boundAO.clear();
        m_boundLightStorage.clear();
        m_descriptorsBound = false;
        m_builtShadowCascades = 0;
        m_builtShadowMapSize = 0;
    }

    namespace
    {
        void BindMaterialImage(Descriptor *set, uint32_t binding, Image *image)
        {
            if (image && set->HasBinding(binding))
                set->SetImageView(binding, image->GetSRV(), image->GetSampler());
        }

        void BindMaterialBuffer(Descriptor *set, uint32_t binding, Buffer *buffer)
        {
            if (buffer && set->HasBinding(binding))
                set->SetBuffer(binding, buffer);
        }
    } // namespace

    void MaterialShadePass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        m_viewportRT = rs->GetRenderTarget("viewport");
        m_visibility = rs->GetRenderTarget("visibility");
        m_albedoRT = rs->GetRenderTarget("albedo");
        m_boundFrames.assign(RHII.GetFrameSlotCount(), false);
    }

    std::vector<Define> MaterialShadePass::Defines(uint32_t cascades, uint32_t shadowMapSize) const
    {
        std::vector<Define> defines = LightingDefines(cascades, shadowMapSize);
        defines.push_back(Define{"PE_OPENPBR_SHADE", "1"});
        if (m_viewportRT && m_viewportRT->GetFormat() == PE_FORMAT_R8G8B8A8_UNORM)
            defines.push_back(Define{"PE_VIEWPORT_RGBA8", "1"});

        return defines;
    }

    std::vector<Define> MaterialShadePass::Defines() const
    {
        const SceneSettings &settings = Settings::Get<SceneSettings>();
        return Defines(settings.num_cascades, settings.shadow_map_size);
    }

    std::function<void(PassInfo &)> MaterialShadePass::PipelineBuilder(uint32_t module,
                                                                       uint32_t cascades,
                                                                       uint32_t shadowMapSize) const
    {
        return [module,
                defines = Defines(cascades, shadowMapSize),
                source = GetOpenPBRPassSources(GetOpenPBRModule(module)).shade](PassInfo &info)
        {
            info.name = "MaterialShade_pipeline_" + std::to_string(module);
            info.pCompShader = Shader::Create({.sourcePath = source,
                                               .entryPoint = "mainCS",
                                               .stage = PE_SHADER_STAGE_COMPUTE,
                                               .defines = defines});
            info.Update();
        };
    }

    std::vector<std::function<void(PassInfo &)>> MaterialShadePass::ModuleBuilders(uint32_t module) const
    {
        const SceneSettings &settings = Settings::Get<SceneSettings>();
        return {PipelineBuilder(module, settings.num_cascades, settings.shadow_map_size)};
    }

    void MaterialShadePass::AdoptModule(uint32_t module, const std::vector<std::shared_ptr<PassInfo>> &infos)
    {
        m_modulePassInfos.emplace(module, infos.front());
    }

    void MaterialShadePass::UpdatePassInfo()
    {
        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const uint32_t cascades = std::clamp(settings.num_cascades, 1u, kWebMaxShadowCascades);
        const uint32_t shadowMapSize = std::max(1u, settings.shadow_map_size);
        const std::string builtDefines = DefinesKey(Defines(cascades, shadowMapSize));

        std::vector<std::pair<uint32_t, std::shared_ptr<PassInfo>>> staged;
        staged.reserve(m_modulePassInfos.size());

        for (const auto &[module, existing] : m_modulePassInfos)
        {
            (void)existing;
            auto candidate = std::make_shared<PassInfo>();
            PipelineBuilder(module, cascades, shadowMapSize)(*candidate);
            staged.emplace_back(module, std::move(candidate));
        }

        for (auto &[module, candidate] : staged)
        {
            const auto it = m_modulePassInfos.find(module);
            if (it != m_modulePassInfos.end() && it->second)
                it->second->Adopt(std::move(*candidate));
        }

        m_moduleGeneration++; // a module build prepared with the old defines is stale
        m_builtShadowCascades = cascades;
        m_builtShadowMapSize = shadowMapSize;
        m_builtDefines = builtDefines;
        m_definesMismatch = false;
    }

    // Drops modules the scene no longer uses; new ones arrive through AdoptModule (SceneRendererCore::SyncModulePipelines).
    void MaterialShadePass::SyncModules(const std::vector<uint32_t> &modules)
    {
        for (auto it = m_modulePassInfos.begin(); it != m_modulePassInfos.end();)
        {
            if (std::find(modules.begin(), modules.end(), it->first) != modules.end())
            {
                ++it;
                continue;
            }

            RetireModulePassInfo(it->second);
            it = m_modulePassInfos.erase(it);
        }
    }

    std::vector<PassInfo *> MaterialShadePass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> infos;
        for (const auto &[module, info] : m_modulePassInfos)
            infos.push_back(info.get());

        return infos;
    }

    void MaterialShadePass::BindSceneDescriptors(PassInfo &info, uint32_t frame)
    {
        SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        Scene *scene = GetActiveScene();
        auto *opaque = GetGlobalComponent<LightOpaquePass>();
        Image *ao = ActiveAmbientOcclusionTarget(renderer, ActivePostProcessProfile());
        Descriptor *set = info.GetDescriptors(frame)[0];

        BindTransmission(set, m_albedoRT);
        BindMaterialImage(set, 2, m_albedoRT);
        BindMaterialImage(set, 3, renderer.GetRenderTarget("srm"));
        BindMaterialBuffer(set, 4, scene->GetLightUniform(frame));
        BindMaterialImage(set, 5, ao ? ao : m_albedoRT);
        BindMaterialBuffer(set, 7, opaque->m_uniforms[frame]); // PassUBO: the opaque pass's per-frame LightPassUBO
        BindMaterialImage(set, 9, renderer.GetIBL_LUT());
        BindMaterialBuffer(set, 10, scene->GetLightStorage(frame));

        if (set->HasBinding(14))
            set->SetImageView(14, m_visibility->GetSRV());

        BindMaterialBuffer(set, 15, scene->GetBuffer());
        BindMaterialBuffer(set, 16, scene->GetUniforms(frame));
        BindMaterialBuffer(set, 17, scene->GetMeshConstants());
        BindMaterialBuffer(set, 18, scene->GetMaterialByteBuffer());
        BindMaterialBuffer(set, 20, scene->GetOpenPBRSkinningBinding(frame));
        BindMaterialBuffer(set, 21, GetGlobalComponent<MaterialThinPass>()->GetBins());

        Buffer *fallback = scene->GetBuffer(); // stands in for the cluster vertex buffers while clusters are off
        BindMaterialBuffer(set, 22, scene->GetClusterPositionBuffer() ? scene->GetClusterPositionBuffer() : fallback);
        BindMaterialBuffer(set, 23, scene->GetClusterAttributeBuffer() ? scene->GetClusterAttributeBuffer() : fallback);

        if (set->HasBinding(19))
            set->SetImageView(19, m_viewportRT->GetUAV(0));

        set->Update();
    }

    void MaterialShadePass::BindEnvironmentDescriptors(PassInfo &info,
                                                       uint32_t frame,
                                                       const ShadowPass::ShadowResourceView &shadows,
                                                       const std::vector<ImageView *> &shadowFallbackViews)
    {
        SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        const bool useShadows = ShadowsActive(shadows);
        const auto &sets = info.GetDescriptors(frame);
        if (sets.size() > 1 && sets[1]) // set 1 is null when the shader declares no shadow bindings
        {
            Descriptor *set = sets[1];
            ImageView *fallbackView = !shadowFallbackViews.empty()
                                          ? shadowFallbackViews.front()
                                          : (m_shadowFallbackTexture ? m_shadowFallbackTexture->GetSRV() : nullptr);
            BindMaterialBuffer(set, 0, useShadows ? GetShadowUniform(shadows, frame) : m_shadowFallbackUniforms[frame]);
            BindShadowViews(set, useShadows ? GetLiveShadowViews(shadows) : shadowFallbackViews, fallbackView);

            if (set->HasBinding(2))
                set->SetSampler(2, useShadows ? shadows.sampler : m_shadowFallbackSampler);

            VirtualShadowMapPass *vsm = GetGlobalComponent<VirtualShadowMapPass>();
            const bool useVsm = VirtualShadowsActive(vsm);
            BindVsmDescriptors(set,
                               frame,
                               vsm,
                               useVsm,
                               m_vsmFallbackUniforms,
                               m_vsmFallbackPageTable,
                               m_shadowFallbackTexture);

            set->Update();
        }

        // Set 2 is the RHI's shared scene texture table; the environment sits above ProbeVolume's set-3 bindings, which
        // BindProbeLighting (forced) writes and updates below.
        if (sets.size() > 3)
        {
            Descriptor *set = sets[3];
            Image *radiance = renderer.GetSkyBox().GetOpenPBRRadiance();
            BindMaterialImage(set, 6, renderer.GetSkyBox().GetCubeMap());
            if (set->HasBinding(7))
                set->SetSampler(7, radiance->GetSampler());

            if (set->HasBinding(8))
                set->SetSamplers(8, GetActiveScene()->GetOpenPBRSamplers());

            if (set->HasBinding(9))
                set->SetImageView(9, radiance->GetSRV());

            if (set->HasBinding(10))
                set->SetImageView(10, renderer.GetSkyBox().GetOpenPBRIrradiance()->GetSRV());
        }

        auto *opaque = GetGlobalComponent<LightOpaquePass>();
        BindProbeLighting(info,
                          opaque->m_uniforms[frame],
                          frame,
                          true,
                          ActiveScreenIrradiance(frame),
                          ActiveReflections(frame));
    }

    bool MaterialShadePass::BindModulePassInfosFrame(const std::map<uint32_t, std::shared_ptr<PassInfo>> &passInfos,
                                                     uint32_t frame,
                                                     const ShadowPass::ShadowResourceView &shadows,
                                                     const std::vector<ImageView *> &shadowFallbackViews)
    {
        auto *opaque = GetGlobalComponent<LightOpaquePass>();
        Scene *scene = GetActiveScene();
        const bool frameReady = opaque &&
                                frame < opaque->m_uniforms.size() &&
                                frame < m_shadowFallbackUniforms.size();
        const bool uniformsReady = frameReady && opaque->m_uniforms[frame];
        const bool sceneReady = scene && scene->GetBuffer() && scene->GetMaterialByteBuffer();
        if (!uniformsReady || !sceneReady || !TargetsReady())
            return false;

        const SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        const auto &sky = renderer.GetSkyBox();
        if (!sky.GetOpenPBRRadiance() || !sky.GetOpenPBRIrradiance() || !renderer.GetIBL_LUT())
            return false;

        for (const auto &[module, info] : passInfos)
        {
            (void)module;
            BindSceneDescriptors(*info, frame);
            BindEnvironmentDescriptors(*info, frame, shadows, shadowFallbackViews);
        }

        return !passInfos.empty();
    }

    void MaterialShadePass::BindFrame(uint32_t frame)
    {
        BindFrameForCascades(frame, EffectiveLightingCascades(m_builtShadowCascades));
    }

    void MaterialShadePass::BindFrameForCascades(uint32_t frame, uint32_t cascades)
    {
        if (frame >= m_boundFrames.size())
            return;

        m_boundFrames[frame] = false;
        if (m_definesMismatch)
            return;

        EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                           m_shadowFallbackTexture,
                                           m_shadowFallbackSampler,
                                           m_shadowFallbackViews,
                                           cascades,
                                           "MaterialShade");
        EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "MaterialShade");

        m_boundFrames[frame] = BindModulePassInfosFrame(m_modulePassInfos,
                                                        frame,
                                                        ResolveShadowView(nullptr),
                                                        m_shadowFallbackViews);
    }

    bool MaterialShadePass::TargetsReady() const
    {
        const auto *thin = GetGlobalComponent<MaterialThinPass>();
        return m_visibility && m_viewportRT && thin && thin->GetBins();
    }

    void MaterialShadePass::UpdateDescriptorSets()
    {
        UpdateDescriptorSetsForCascades(EffectiveLightingCascades(m_builtShadowCascades));
    }

    void MaterialShadePass::UpdateDescriptorSetsForCascades(uint32_t cascades)
    {
        if (m_definesMismatch)
        {
            std::fill(m_boundFrames.begin(), m_boundFrames.end(), false);
            return;
        }

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); ++i)
            BindFrameForCascades(i, cascades);
    }

    void MaterialShadePass::Update()
    {
        if (m_definesMismatch)
        {
            std::fill(m_boundFrames.begin(), m_boundFrames.end(), false);
            return;
        }

        // Every frame, as the light storage, shadow and GI resources it shares with LightOpaque can be replaced.
        BindFrame(RHII.GetFrameIndex());
    }

    void MaterialShadePass::DeclareInputs(RGBuilder &builder)
    {
        if (!m_visibility || !m_viewportRT)
            return;

        builder.ReadCompute(m_visibility);
        builder.ReadCompute(RequireActiveSceneRendererHost().GetRenderTarget("srm"));

        const auto &pp = ActivePostProcessProfile();
        if (m_albedoRT && pp.gtao && pp.gtao_multi_bounce)
            builder.ReadCompute(m_albedoRT);

        if (Image *ao = ActiveAmbientOcclusionTarget(RequireActiveSceneRendererHost(), pp))
            builder.ReadCompute(ao);

        ReadLightingShadows(builder, true);

        auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
        Scene *scene = GetActiveScene();
        if (scene)
            builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()));

        if (Settings::Get<SceneSettings>().global_illumination &&
            gi &&
            scene &&
            scene->GetTLAS() &&
            gi->GetIrradianceHistory())
        {
            builder.ReadCompute(gi->GetIrradianceHistory());
            builder.ReadCompute(gi->GetDistanceHistory());
        }

        if (Image *screen = ActiveScreenIrradiance(RHII.GetFrameIndex()))
            builder.ReadCompute(screen);
        if (Image *reflections = ActiveReflections(RHII.GetFrameIndex()))
            builder.ReadCompute(reflections);

        builder.ReadBuffer(GetGlobalComponent<MaterialThinPass>()->GetBins());
        builder.WriteCompute(m_viewportRT); // keeps LightOpaque's result: only MaterialX pixels are written
    }

    void MaterialShadePass::DeclareOutputs(RGBuilder &builder)
    {
        if (m_viewportRT && m_visibility)
            builder.OutputCustom(m_viewportRT, PE_IMAGE_LAYOUT_GENERAL, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_WRITE);
    }

    void MaterialShadePass::ExecutePass(CommandBuffer *cmd)
    {
        Scene *scene = GetActiveScene();
        const uint32_t frame = RHII.GetFrameIndex();
        if (m_definesMismatch ||
            !scene ||
            !m_visibility ||
            !m_viewportRT ||
            frame >= m_boundFrames.size() ||
            !m_boundFrames[frame])
        {
            return;
        }

        // MaterialThin binned this frame's tiles per module.
        const auto *thin = GetGlobalComponent<MaterialThinPass>();
        if (!thin->BinsReady())
            return;

        SetLightingPushConstants(cmd, m_viewportRT, 0u, m_builtShadowCascades);
        cmd->SetConstantAt(21, static_cast<uint32_t>(scene->GetVerticesOffset())); // vertices_offset (PE_OPENPBR_SHADE)
        const int envSamples = EffectiveOpenPBREnvSamples(Settings::Get<SceneSettings>());
        cmd->SetConstantAt(22, static_cast<uint32_t>(envSamples));

        cmd->BeginDebugRegion("MaterialShadePass");
        for (const auto &[module, info] : m_modulePassInfos)
        {
            const uint32_t slot = thin->BinSlot(module);
            if (slot == UINT32_MAX)
                continue;

            cmd->SetConstantAt(23, module);                                        // module_index (PE_OPENPBR_SHADE)
            cmd->SetConstantAt(24, thin->BinThinArgsOffset(slot) + 12u);           // bins_count
            cmd->SetConstantAt(25, thin->BinTilesOffset(slot));                    // bins_tiles
            cmd->SetConstantAt(26, GetOpenPBRShapeSlot(GetOpenPBRModule(module))); // shape
            cmd->BindPipeline(*info);
            cmd->PushConstants();
            cmd->DispatchIndirect(thin->GetBins(), thin->BinShadeArgsOffset(slot));
        }

        cmd->EndDebugRegion();
    }

    MaterialShadePass::StagedShadowVariant::StagedShadowVariant(StagedShadowVariant &&other) noexcept
        : modulePassInfos(std::move(other.modulePassInfos)),
          shadowFallbackViews(std::move(other.shadowFallbackViews)),
          boundFrames(std::move(other.boundFrames)),
          builtDefines(std::move(other.builtDefines)),
          cascades(std::exchange(other.cascades, 0u)),
          mapSize(std::exchange(other.mapSize, 0u)),
          active(std::exchange(other.active, false))
    {
    }

    MaterialShadePass::StagedShadowVariant &MaterialShadePass::StagedShadowVariant::operator=(
        StagedShadowVariant &&other) noexcept
    {
        if (this == &other)
            return *this;

        Reset();
        modulePassInfos = std::move(other.modulePassInfos);
        shadowFallbackViews = std::move(other.shadowFallbackViews);
        boundFrames = std::move(other.boundFrames);
        builtDefines = std::move(other.builtDefines);
        cascades = std::exchange(other.cascades, 0u);
        mapSize = std::exchange(other.mapSize, 0u);
        active = std::exchange(other.active, false);
        return *this;
    }

    MaterialShadePass::StagedShadowVariant::~StagedShadowVariant()
    {
        Reset();
    }

    void MaterialShadePass::StagedShadowVariant::Reset() noexcept
    {
        for (const auto &[module, info] : modulePassInfos)
        {
            (void)module;
            RetireModulePassInfo(info);
        }

        modulePassInfos.clear();
        shadowFallbackViews.clear();
        boundFrames.clear();
        builtDefines.clear();
        cascades = 0;
        mapSize = 0;
        active = false;
    }

    bool MaterialShadePass::NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const
    {
        if (!IsInitialized())
            return false;

        return m_definesMismatch || m_builtShadowCascades != cascades || m_builtShadowMapSize != shadowMapSize;
    }

    bool MaterialShadePass::PrepareShadowVariant(uint32_t cascades,
                                                 uint32_t shadowMapSize,
                                                 StagedShadowVariant &out,
                                                 const ShadowPass::ShadowResourceView *stagedShadow)
    {
        out = {};
        if (!IsInitialized())
            return false;

        const uint32_t clampedCascades = std::clamp(cascades, 1u, kWebMaxShadowCascades);
        const uint32_t clampedMapSize = std::max(1u, shadowMapSize);
        const std::string builtDefines = DefinesKey(Defines(clampedCascades, clampedMapSize));

        try
        {
            for (const auto &[module, existing] : m_modulePassInfos)
            {
                (void)existing;
                auto candidate = std::make_shared<PassInfo>();
                PipelineBuilder(module, clampedCascades, clampedMapSize)(*candidate);
                out.modulePassInfos.emplace(module, std::move(candidate));
            }

            EnsureLightShadowFallbackResources(m_shadowFallbackUniforms,
                                               m_shadowFallbackTexture,
                                               m_shadowFallbackSampler,
                                               out.shadowFallbackViews,
                                               clampedCascades,
                                               "MaterialShade");
            EnsureVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable, "MaterialShade");

            const ShadowPass::ShadowResourceView targetShadow = ResolveShadowView(stagedShadow);
            const uint32_t swapCount = RHII.GetFrameSlotCount();
            out.boundFrames.assign(swapCount, false);
            if (!out.modulePassInfos.empty())
            {
                // A frame whose scene, uniforms or OpenPBR sky are not ready yet (a scene load) stays unbound: Update binds
                // it once they are, as it does every frame, and ExecutePass skips it until then.
                for (uint32_t frame = 0; frame < swapCount; ++frame)
                    out.boundFrames[frame] = BindModulePassInfosFrame(out.modulePassInfos,
                                                                      frame,
                                                                      targetShadow,
                                                                      out.shadowFallbackViews);

                const std::vector<Attachment> &attachments = TargetAttachments();
                for (const auto &[module, candidate] : out.modulePassInfos)
                {
                    (void)module;
                    if (!PrecreateVariantPipeline(*candidate, attachments))
                    {
                        out = {};
                        LogShadowVariantFailure("MaterialShadePass",
                                                clampedCascades,
                                                clampedMapSize,
                                                "pipeline creation failed");
                        return false;
                    }
                }
            }

            out.builtDefines = builtDefines;
            out.cascades = clampedCascades;
            out.mapSize = clampedMapSize;
            out.active = true;
            return true;
        }
        catch (const std::exception &e)
        {
            out = {};
            LogShadowVariantFailure("MaterialShadePass", clampedCascades, clampedMapSize, e.what());
            return false;
        }
        catch (...)
        {
            out = {};
            LogShadowVariantFailure("MaterialShadePass", clampedCascades, clampedMapSize, nullptr);
            return false;
        }
    }

    void MaterialShadePass::CommitShadowVariant(StagedShadowVariant &staged)
    {
        if (!staged.active)
            return;

        std::map<uint32_t, std::shared_ptr<PassInfo>> oldPassInfos = std::move(m_modulePassInfos);
        m_modulePassInfos = std::move(staged.modulePassInfos);
        m_moduleGeneration++;
        m_builtShadowCascades = staged.cascades;
        m_builtShadowMapSize = staged.mapSize;
        m_builtDefines = std::move(staged.builtDefines);
        m_definesMismatch = false;
        if (!staged.shadowFallbackViews.empty())
            m_shadowFallbackViews = std::move(staged.shadowFallbackViews);
        if (!staged.boundFrames.empty())
            m_boundFrames = std::move(staged.boundFrames);
        staged = {};

        for (const auto &[module, oldInfo] : oldPassInfos)
        {
            (void)module;
            RetireModulePassInfo(oldInfo);
        }
    }

    bool MaterialShadePass::RebuildShadowVariant()
    {
        if (!IsInitialized())
            return false;

        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const uint32_t cascades = std::clamp(settings.num_cascades, 1u, kWebMaxShadowCascades);
        const uint32_t shadowMapSize = std::max(1u, settings.shadow_map_size);

        StagedShadowVariant staged;
        if (!PrepareShadowVariant(cascades, shadowMapSize, staged))
            return false;

        CommitShadowVariant(staged);
        return true;
    }

    void MaterialShadePass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;
        Init();

        // HDR (viewport format) and the shadow settings change the shader: rebuild (only graphics passes are rebuilt for us).
        if (DefinesKey(Defines()) != m_builtDefines)
        {
            if (RebuildShadowVariant())
            {
                m_definesMismatch = false;
                return;
            }

            m_definesMismatch = true;
            std::fill(m_boundFrames.begin(), m_boundFrames.end(), false);
            return;
        }

        m_definesMismatch = false;
        UpdateDescriptorSets();
    }

    void MaterialShadePass::Destroy()
    {
        DestroyLightShadowFallbackResources(m_shadowFallbackUniforms,
                                            m_shadowFallbackTexture,
                                            m_shadowFallbackSampler,
                                            m_shadowFallbackViews);
        DestroyVsmFallbackResources(m_vsmFallbackUniforms, m_vsmFallbackPageTable);

        m_moduleGeneration++;
        m_modulePassInfos.clear();

        m_viewportRT = m_visibility = m_albedoRT = nullptr;
        m_builtDefines.clear();
        m_definesMismatch = false;
        m_builtShadowCascades = 0;
        m_builtShadowMapSize = 0;
        m_boundFrames.clear();
    }

    void OpenPBRForwardPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        m_viewportRT = rs->GetRenderTarget("viewport");
        m_albedoRT = rs->GetRenderTarget("albedo");
        m_depthStencilRT = rs->GetDepthStencilTarget("depthStencil");
        m_velocityRT = rs->GetRenderTarget("velocity");
        m_coverageRT = m_velocityRT ? rs->GetRenderTarget("transparency") : nullptr;
        m_transparentDepthRT = rs->GetRenderTarget("transparentDepth");
        m_opaqueDepthRT = rs->GetRenderTarget("opaqueDepth");
        m_boundFrames.assign(RHII.GetFrameSlotCount(), false);

        // Colours first (viewport, optional velocity, DoF depth and TAA coverage), depth last.
        m_attachments.clear();
        for (Image *image : {m_viewportRT, m_velocityRT, m_transparentDepthRT, m_coverageRT, m_depthStencilRT})
        {
            if (!image)
                continue;

            Attachment &attachment = m_attachments.emplace_back();
            attachment.image = image;
            attachment.loadOp = image == m_transparentDepthRT ? PE_LOAD_OP_CLEAR : PE_LOAD_OP_LOAD;
        }
    }

    std::vector<Define> OpenPBRForwardPass::Defines(uint32_t cascades, uint32_t shadowMapSize) const
    {
        std::vector<Define> defines = LightingDefines(cascades, shadowMapSize);
        defines.push_back(Define{"PE_OPENPBR_FORWARD", "1"});

        // The format as the value: a velocity_format change alters the key, so Resize rebuilds the pipelines' formats.
        if (m_velocityRT)
            defines.push_back(Define{"PE_FORWARD_VELOCITY", std::to_string(static_cast<int>(m_velocityRT->GetFormat()))});

        if (m_transparentDepthRT)
            defines.push_back(Define{"PE_FORWARD_DOF_DEPTH", "1"});

        // Unused by the shaders: a viewport format change alters the key, so Resize rebuilds the pipelines' formats.
        if (m_viewportRT && m_viewportRT->GetFormat() == PE_FORMAT_R8G8B8A8_UNORM)
            defines.push_back(Define{"PE_VIEWPORT_RGBA8", "1"});

        return defines;
    }

    std::function<void(PassInfo &)> OpenPBRForwardPass::PipelineBuilder(uint32_t module,
                                                                        uint32_t cascades,
                                                                        uint32_t shadowMapSize) const
    {
        // The shader's velocity alpha is 1 (overwrite) or 0 (keep what is behind), so the same blend selects.
        std::vector<::PeFormat> colorFormats = {m_viewportRT->GetFormat()};
        if (m_velocityRT)
            colorFormats.push_back(m_velocityRT->GetFormat());

        // The nearest surface wins: reverse-Z depth is larger nearer, and 0 (the clear) means none.
        std::vector<BlendState> blendStates(colorFormats.size(), BlendState::Default);
        blendStates[0].srcAlphaBlendFactor = PE_BLEND_FACTOR_ONE;
        blendStates[0].dstAlphaBlendFactor = PE_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        if (m_transparentDepthRT)
        {
            colorFormats.push_back(m_transparentDepthRT->GetFormat());
            blendStates.push_back(BlendState(true, PE_BLEND_FACTOR_ONE, PE_BLEND_FACTOR_ONE, PE_BLEND_OP_MAX, PE_BLEND_FACTOR_ONE,
                                             PE_BLEND_FACTOR_ONE, PE_BLEND_OP_MAX, PE_COLOR_COMPONENT_R));
        }

        // Accumulate opacity over the loaded G-buffer mask: a + (1 - a) * previous.
        if (m_coverageRT)
        {
            colorFormats.push_back(m_coverageRT->GetFormat());
            blendStates.emplace_back(true,
                                     PE_BLEND_FACTOR_ONE, PE_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, PE_BLEND_OP_ADD,
                                     PE_BLEND_FACTOR_ONE, PE_BLEND_FACTOR_ZERO, PE_BLEND_OP_ADD,
                                     PE_COLOR_COMPONENT_R);
        }

        return [module,
                defines = Defines(cascades, shadowMapSize),
                source = GetOpenPBRPassSources(GetOpenPBRModule(module)).forward,
                reverseDepth = Settings::Get<SceneSettings>().reverse_depth,
                colorFormats,
                blendStates,
                depthFormat = RHII.GetDepthFormat()](PassInfo &info)
        {
            info.name = "OpenPBRForward_pipeline_" + std::to_string(module);
            info.pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Gbuffer/GBufferVS.hlsl",
                                               .entryPoint = "mainVS",
                                               .stage = PE_SHADER_STAGE_VERTEX,
                                               .defines = defines});
            info.pFragShader = Shader::Create({.sourcePath = source,
                                               .entryPoint = "mainPS",
                                               .stage = PE_SHADER_STAGE_FRAGMENT,
                                               .defines = defines});
            info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};

            // standard_pbr.pass "transparent" raster state, and MaterialX's own blend over a colour that already
            // carries its opacity (GlslRenderer; plan Decision 2 = A). Depth writes let ExecutePass's depth draw keep
            // each mesh's nearest surface, as the legacy transparent G-buffer writes depth.
            info.cullMode = PE_CULL_MODE_FRONT;
            info.depthTestEnable = true;
            info.depthWriteEnable = true;
            info.depthCompareOp = reverseDepth ? PE_COMPARE_OP_GREATER_OR_EQUAL : PE_COMPARE_OP_LESS_OR_EQUAL;
            info.blendEnable = true;
            info.colorBlendAttachments = blendStates;
            info.colorFormats = colorFormats;
            info.depthFormat = depthFormat;
            info.Update();
        };
    }

    bool OpenPBRForwardPass::TargetsReady() const
    {
        return m_viewportRT && m_depthStencilRT && (!m_velocityRT || m_coverageRT);
    }

    void OpenPBRForwardPass::DeclareInputs(RGBuilder &builder)
    {
        ReadLightingShadows(builder);

        ReadProbeLighting(builder);
    }

    void OpenPBRForwardPass::DeclareOutputs(RGBuilder &builder)
    {
        builder.OutputColor(m_coverageRT, true);
    }

    void OpenPBRForwardPass::ExecutePass(CommandBuffer *cmd)
    {
        Scene *scene = GetActiveScene();
        Camera *camera = scene ? scene->GetActiveCamera() : nullptr;
        const uint32_t frame = RHII.GetFrameIndex();
        const bool canDraw = !m_definesMismatch && camera && frame < m_boundFrames.size() && m_boundFrames[frame];
        std::vector<Scene::OpenPBRForwardDraw> draws;
        const bool ordered = camera && GbufferTransparentPass::OrderedLayers(*scene);
        if (ordered || canDraw)
            draws = scene->GetOpenPBRForwardDraws(*camera, ordered);

        if (draws.empty())
        {
            if (m_transparentDepthRT)
                cmd->ClearColors({m_transparentDepthRT});
            return;
        }

        // These draws write depth, faint panes included, so depth of field reads the scene depth from before them.
        m_transparentDepthFrame = RequireActiveSceneRendererHost().GetRenderedFrames();
        if (m_opaqueDepthRT && ActivePostProcessProfile().dof)
            cmd->CopyImage(m_depthStencilRT, m_opaqueDepthRT);

        auto setForwardConstants = [&]()
        {
            SetLightingPushConstants(cmd, m_viewportRT, 1u, m_builtShadowCascades);
            const int envSamples = EffectiveOpenPBREnvSamples(Settings::Get<SceneSettings>());
            cmd->SetConstantAt(21, static_cast<uint32_t>(envSamples));                // env_samples (PE_OPENPBR_FORWARD)
            cmd->SetConstantAt(22, static_cast<uint32_t>(scene->GetMaxJointCount())); // jointsCount
            cmd->SetConstantAt(24, camera->GetProjJitter());                          // projJitter
            cmd->SetConstantAt(26, camera->GetPrevProjJitter());                      // prevProjJitter
        };
        setForwardConstants();
        auto attachments = m_attachments;
        cmd->BeginPass(static_cast<uint32_t>(attachments.size()), attachments.data(), "OpenPBRForwardPass");
        for (auto &attachment : attachments)
            attachment.loadOp = PE_LOAD_OP_LOAD;

        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());

        const bool dofDepth = m_transparentDepthRT && ActivePostProcessProfile().dof;
        uint32_t boundModule = UINT32_MAX;
        for (const Scene::OpenPBRForwardDraw &draw : draws)
        {
            if (draw.dofOnly && !dofDepth)
                continue;

            const auto info = canDraw ? m_modulePassInfos.find(draw.module) : m_modulePassInfos.end();
            if (info == m_modulePassInfos.end())
            {
                if (!ordered)
                    continue;

                // Use the mirrored legacy material while the forward module is compiling.
                cmd->EndPass();
                auto *gbuffer = GetGlobalComponent<GbufferTransparentPass>();
                gbuffer->DrawLayer(cmd, *scene, draw.slot, draw.indexCount,
                                   draw.firstIndex, draw.vertexOffset, draw.transmission);
                GetGlobalComponent<LightTransparentPass>()->Composite(cmd, true);
                setForwardConstants();
                cmd->BeginPass(static_cast<uint32_t>(attachments.size()), attachments.data(), "OpenPBRResume");
                cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
                cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());
                boundModule = UINT32_MAX;
                continue;
            }

            bool captured = false;
            if (draw.transmission && !draw.dofOnly)
            {
                cmd->EndPass();
                captured = GbufferTransparentPass::CaptureTransmission(cmd);
                cmd->BeginPass(static_cast<uint32_t>(attachments.size()), attachments.data(), "OpenPBRTransmission");
                cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
                cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());
                boundModule = UINT32_MAX;
            }

            if (draw.module != boundModule)
            {
                cmd->BindPipeline(*info->second);
                cmd->BindIndexBuffer(scene->GetBuffer(), 0);
                cmd->BindVertexBuffer(scene->GetBuffer(), scene->GetVerticesOffset());
                scene->BindDrawIdBuffer(cmd);
                cmd->SetConstantAt(23, GetOpenPBRShapeSlot(GetOpenPBRModule(draw.module))); // shape
                cmd->PushConstants();
                boundModule = draw.module;
            }

            // Traced in Hybrid: one draw that writes only the depth-of-field depth (max-blended, so order is moot).
            if (draw.dofOnly)
            {
                cmd->SetConstantAt(28, 2u); // depth_only: depth of field only
                cmd->PushConstants();
                cmd->DrawIndexed(draw.indexCount, 1, draw.firstIndex, draw.vertexOffset, draw.slot);
                continue;
            }

            // Depth first, then shading: a thick-walled bottle's far inner wall also faces the camera, and drawn after
            // its near wall it covered it (index order); the greater-or-equal test now shades only the nearest surface.
            cmd->SetConstantAt(28, 1u); // depth_only
            cmd->PushConstants();
            cmd->DrawIndexed(draw.indexCount, 1, draw.firstIndex, draw.vertexOffset, draw.slot);

            cmd->SetConstantAt(28, captured ? 3u : 0u);
            cmd->PushConstants();
            cmd->DrawIndexed(draw.indexCount, 1, draw.firstIndex, draw.vertexOffset, draw.slot);
        }

        cmd->EndPass();
    }

    Image *OpenPBRForwardPass::GetTransparentDepth() const
    {
        const bool written = m_transparentDepthFrame == RequireActiveSceneRendererHost().GetRenderedFrames();
        return written ? m_transparentDepthRT : nullptr;
    }

    void OpenPBRForwardPass::Destroy()
    {
        MaterialShadePass::Destroy();
        m_attachments.clear();
        m_depthStencilRT = m_coverageRT = m_transparentDepthRT = m_opaqueDepthRT = nullptr;
    }
} // namespace pe
