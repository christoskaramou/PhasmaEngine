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

        bool HoldsBuffer(const Descriptor *set, uint32_t binding, const Buffer *buffer)
        {
            const auto &bound = set->GetBoundResources();
            return std::any_of(bound.begin(), bound.end(), [&](const auto &info)
                               { return info.binding == binding && !info.buffers.empty() && info.buffers[0] == buffer; });
        }

        bool HoldsView(const Descriptor *set, uint32_t binding, const ImageView *view)
        {
            const auto &bound = set->GetBoundResources();
            return std::any_of(bound.begin(), bound.end(), [&](const auto &info)
                               { return info.binding == binding && !info.views.empty() && info.views[0] == view; });
        }

        // Shader variants drop the bindings they do not use, so these skip what the set does not declare.
        void BindImage(Descriptor *set, uint32_t binding, Image *image)
        {
            if (image && set->HasBinding(binding))
                set->SetImageView(binding, image->GetSRV(), image->GetSampler());
        }

        void BindView(Descriptor *set, uint32_t binding, ImageView *view)
        {
            if (view && set->HasBinding(binding))
                set->SetImageView(binding, view);
        }

        void BindBuffer(Descriptor *set, uint32_t binding, Buffer *buffer)
        {
            if (buffer && set->HasBinding(binding))
                set->SetBuffer(binding, buffer);
        }

        void BindSampler(Descriptor *set, uint32_t binding, Sampler *sampler)
        {
            if (sampler && set->HasBinding(binding))
                set->SetSampler(binding, sampler);
        }

        // Null when the shader declares nothing in that set.
        Descriptor *DescriptorSetAt(const PassInfo &passInfo, uint32_t frame, size_t index)
        {
            const std::vector<Descriptor *> &sets = passInfo.GetDescriptors(frame);
            return index < sets.size() ? sets[index] : nullptr;
        }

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
            if (!force && HoldsView(set, kBakedVolumeBinding + 1, view))
                return;

            set->SetBuffer(kBakedVolumeBinding,
                           baked ? opaque->GetBakedUniform() : uniform,
                           baked ? 0 : RHII.AlignUniform(sizeof(LightPassUBO)),
                           GlobalIlluminationPass::kUniformBytes);
            set->SetImageView(kBakedVolumeBinding + 1, view);
            set->SetSampler(kBakedVolumeBinding + 2, fallback->GetSampler());
            set->Update();
        }

        // ProbeVolume.hlsl's set 3.
        struct ProbeResources
        {
            Buffer *uniform = nullptr;
            uint64_t uniformOffset = 0;
            uint64_t uniformRange = 0;
            ImageView *irradiance = nullptr;
            ImageView *distance = nullptr;
            ImageView *screenIrradiance = nullptr;
            ImageView *reflections = nullptr;
        };

        // This frame's traced probes, else the scene's bake, else the zeroed volume behind the pass's own uniform.
        ProbeResources ResolveProbeResources(Buffer *passUniform, uint32_t frame, Image *screenIrradiance, Image *reflections)
        {
            ImageView *fallback = RequireActiveSceneRendererHost().GetIBL_LUT()->GetSRV();
            ProbeResources probes{
                .uniform = passUniform,
                .uniformOffset = RHII.AlignUniform(sizeof(LightPassUBO)),
                .uniformRange = GlobalIlluminationPass::kUniformBytes,
                .irradiance = fallback,
                .distance = fallback,
                .screenIrradiance = screenIrradiance ? screenIrradiance->GetSRV() : fallback,
                .reflections = reflections ? reflections->GetSRV() : fallback,
            };

            if (ProbeLightingActive(frame))
            {
                auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
                probes.uniform = gi->GetProbeUniform(frame);
                probes.uniformOffset = 0;
                probes.uniformRange = 0;
                probes.irradiance = gi->GetIrradianceHistory()->GetSRV();
                probes.distance = gi->GetDistanceHistory()->GetSRV();
                return probes;
            }

            if (!Settings::Get<SceneSettings>().global_illumination)
                return probes;

            auto *opaque = GetGlobalComponent<LightOpaquePass>();
            if (Image *baked = opaque ? opaque->GetBakedProbes() : nullptr)
            {
                probes.uniform = opaque->GetBakedUniform();
                probes.uniformOffset = 0;
                probes.irradiance = baked->GetSRV();
                probes.distance = baked->GetSRV();
            }

            return probes;
        }

        bool HoldsProbes(const Descriptor *set, const ProbeResources &probes)
        {
            return HoldsBuffer(set, 0, probes.uniform) &&
                   HoldsView(set, 1, probes.irradiance) &&
                   HoldsView(set, 2, probes.distance) &&
                   (!set->HasBinding(4) || HoldsView(set, 4, probes.screenIrradiance)) &&
                   (!set->HasBinding(5) || HoldsView(set, 5, probes.reflections));
        }

        void BindProbeLighting(PassInfo &pass,
                               Buffer *passUniform,
                               uint32_t frame,
                               bool force = false,
                               Image *screenIrradiance = nullptr,
                               Image *reflections = nullptr)
        {
            const auto &sets = pass.GetDescriptors(frame);
            if (sets.size() < 4)
            {
                // No set 3 is the web profile's layout. Desktop MaterialShade uses set-0 bindings 14-16 for its own data.
                if (!sets.empty() && sets[0] && (SceneUsesWebProfile() || RHII.GetApi() == PE_GRAPHICS_API_WEBGPU))
                    BindBakedProbes(sets[0], passUniform, force);

                return;
            }

            Descriptor *set = sets[3];
            const ProbeResources probes = ResolveProbeResources(passUniform, frame, screenIrradiance, reflections);
            if (!force && HoldsProbes(set, probes))
                return;

            set->SetBuffer(0, probes.uniform, probes.uniformOffset, probes.uniformRange);
            set->SetImageView(1, probes.irradiance);
            set->SetImageView(2, probes.distance);
            set->SetSampler(3, RequireActiveSceneRendererHost().GetIBL_LUT()->GetSampler());
            BindView(set, 4, probes.screenIrradiance);
            BindView(set, 5, probes.reflections);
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

        Buffer *CreateZeroedUniformBuffer(size_t size, const std::string &name)
        {
            Buffer *buffer = Buffer::Create({
                .size = size,
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = name,
            });
            buffer->Map();
            buffer->Zero();
            buffer->Flush();
            buffer->Unmap();
            return buffer;
        }

        void DestroyBuffers(std::vector<Buffer *> &buffers)
        {
            for (Buffer *&buffer : buffers)
                Buffer::Destroy(buffer);

            buffers.clear();
        }

        void RetireBuffer(Buffer *&buffer)
        {
            if (!buffer)
                return;

            RHII.AddToDeletionQueue([old = std::exchange(buffer, nullptr)]() mutable
                                    { Buffer::Destroy(old); });
        }

        Image *CreateShadowFallbackTexture(const std::string &name)
        {
            ImageDesc desc{};
            desc.format = RHII.GetDepthFormat();
            desc.width = 1;
            desc.height = 1;
            desc.usage = PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_TRANSFER_DST;
            desc.clearColor = vec4(Color::Depth, Color::Stencil, 0.0f, 1.0f);
            desc.name = name;

            Image *texture = Image::Create(desc);
            texture->SetClearColor(desc.clearColor);
            texture->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
            return texture;
        }

        Sampler *CreateShadowFallbackSampler(const std::string &name)
        {
            SamplerDesc desc = Sampler::CreateInfoInit();
            desc.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            desc.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            desc.addressModeW = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            desc.maxAnisotropy = 1.f;
            desc.borderColor = PE_SAMPLER_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
            desc.compareEnable = true;
            desc.compareOp = PE_COMPARE_OP_GREATER_OR_EQUAL;
            return Sampler::Create(desc, name);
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

        // The atlas that point and spot lights sample this frame, or null.
        Image *ActiveShadowAtlas(uint32_t frame)
        {
            const auto *vsm = GetGlobalComponent<VirtualShadowMapPass>();
            return VirtualShadowsActive(vsm) ? vsm->GetPhysicalAtlas() : LocalShadowAtlas(frame);
        }

        // Local tint and per-frame uniforms can change independently, even at a recycled atlas address.
        ShadowAtlasBinding AtlasBinding(uint32_t frame)
        {
            Image *atlas = ActiveShadowAtlas(frame);
            if (!atlas)
                return {};

            const uint64_t view = atlas->GetSRV()->GetUniqueId();
            const auto *vsm = GetGlobalComponent<VirtualShadowMapPass>();
            if (VirtualShadowsActive(vsm))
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

        void BindShadowAtlas(Descriptor *set, uint32_t frame, const LightingFallbacks &fallbacks)
        {
            if (!set->HasBinding(11))
                return;

            Buffer *uniform = fallbacks.vsmUniforms[frame];
            Buffer *pageTable = fallbacks.vsmPageTable;
            Image *atlas = fallbacks.shadowTexture;
            Image *tint = fallbacks.shadowTexture;

            if (const auto *vsm = GetGlobalComponent<VirtualShadowMapPass>(); VirtualShadowsActive(vsm))
            {
                uniform = vsm->GetUniform(frame);
                pageTable = vsm->GetPageTableBuffer();
                atlas = vsm->GetPhysicalAtlas();
            }
            else if (Image *localAtlas = LocalShadowAtlas(frame))
            {
                const auto *shadows = GetGlobalComponent<ShadowPass>();
                uniform = shadows->GetLocalUniform(frame);
                atlas = localAtlas;
                if (Image *localTint = shadows->GetLocalTint())
                    tint = localTint;
            }

            set->SetBuffer(11, uniform);
            BindBuffer(set, 12, pageTable);
            BindView(set, 13, atlas ? atlas->GetSRV() : nullptr);
            BindView(set, 14, tint->GetSRV());
        }

        // PushConstants_Lighting::shadow_tint: ShadowPass draws the tint maps when the scene has transparent meshes.
        uint32_t ShadowTintActive(const ShadowPass &shadows)
        {
            if (ShadowsActive(shadows) && GetActiveScene()->HasTransparentMeshes())
                return 1u;

            return shadows.GetLocalTint() && LocalShadowAtlas(RHII.GetFrameIndex()) ? 1u : 0u;
        }

        // `views` holds depth maps, then tint maps. A shader built for another cascade count keeps the cascades both
        // have, in the same two halves, and reads `fill` in the rest.
        std::vector<ImageView *> FitShadowViews(const std::vector<ImageView *> &views, uint32_t capacity, ImageView *fill)
        {
            std::vector<ImageView *> fitted(capacity, fill);
            const size_t cascades = views.size() / 2;
            const size_t fittedCascades = capacity / 2;

            for (size_t k = 0; k < std::min(cascades, fittedCascades); ++k)
            {
                if (views[k])
                    fitted[k] = views[k];

                if (views[cascades + k])
                    fitted[fittedCascades + k] = views[cascades + k];
            }

            return fitted;
        }

        uint32_t BindingCapacity(const Descriptor *set, uint32_t binding)
        {
            const auto &bindings = set->GetBindingInfos();
            for (size_t i = 0; i < bindings.size(); i++)
            {
                if (bindings[i].binding == binding)
                    return set->GetBindingCapacity(i);
            }

            return 0;
        }

        // Depth maps, then tint maps: one array at binding 1, or on the web (Lighting.hlsl, decision 10) each cascade's
        // depth map at binding 3 + k and its tint map at 7 + k.
        void BindShadowViews(Descriptor *set, const std::vector<ImageView *> &views, ImageView *fill)
        {
            if (set->HasBinding(1))
            {
                const uint32_t capacity = BindingCapacity(set, 1);
                if (capacity == 0)
                    return;

                if (views.size() == capacity)
                    set->SetImageViews(1, views, {});
                else
                    set->SetImageViews(1, FitShadowViews(views, capacity, fill), {});

                return;
            }

            const std::vector<ImageView *> fitted = FitShadowViews(views, kWebMaxShadowCascades * 2, fill);
            for (uint32_t k = 0; k < kWebMaxShadowCascades; ++k)
            {
                BindView(set, 3u + k, fitted[k]);
                BindView(set, 7u + k, fitted[kWebMaxShadowCascades + k]);
            }
        }

        void BindShadowSet(Descriptor *set,
                           uint32_t frame,
                           const ShadowPass::ShadowResourceView &shadows,
                           const LightingFallbacks &fallbacks,
                           const std::vector<ImageView *> &fallbackViews)
        {
            const bool live = ShadowsActive(shadows);
            BindBuffer(set, 0, live ? GetShadowUniform(shadows, frame) : fallbacks.shadowUniforms[frame]);
            BindShadowViews(set,
                            live ? ShadowPass::GetTextureViews(shadows) : fallbackViews,
                            fallbacks.shadowTexture->GetSRV());
            BindSampler(set, 2, live ? shadows.sampler : fallbacks.shadowSampler);
            BindShadowAtlas(set, frame, fallbacks);
            set->Update();
        }

        // False while Forward+ is off or not ready: the empty fallback tiles are bound and the caller retries.
        bool BindLightTiles(Descriptor *set, uint32_t frame, const LightingFallbacks &fallbacks)
        {
            Buffer *tileData = fallbacks.tileData[frame];
            Buffer *pointIndices = fallbacks.lightIndices[frame];
            Buffer *spotIndices = fallbacks.lightIndices[frame];

            auto *forwardPlus = Settings::Get<SceneSettings>().forward_plus
                                    ? GetGlobalComponent<ForwardPlusLightCullingPass>()
                                    : nullptr;
            const bool live = forwardPlus &&
                              forwardPlus->GetTileLightData(frame) &&
                              forwardPlus->GetPointLightIndices(frame) &&
                              forwardPlus->GetSpotLightIndices(frame);
            if (live)
            {
                tileData = forwardPlus->GetTileLightData(frame);
                pointIndices = forwardPlus->GetPointLightIndices(frame);
                spotIndices = forwardPlus->GetSpotLightIndices(frame);
            }

            BindBuffer(set, 11, tileData);
            BindBuffer(set, 12, pointIndices);
            BindBuffer(set, 13, spotIndices);
            return live;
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

        ShadowConfig ClampShadowConfig(uint32_t cascades, uint32_t mapSize)
        {
            return {std::clamp(cascades, 1u, kWebMaxShadowCascades), std::max(1u, mapSize)};
        }

        ShadowConfig ShadowConfigFromSettings()
        {
            const SceneSettings &settings = Settings::Get<SceneSettings>();
            return ClampShadowConfig(settings.num_cascades, settings.shadow_map_size);
        }

        // LightingPS's compile-time configuration, shared by the opaque lighting pass and material pass 2.
        std::vector<Define> LightingDefines(const ShadowConfig &config)
        {
            const float mapSize = static_cast<float>(config.mapSize);
            return {Define{"SHADOWMAP_CASCADES", std::to_string(config.cascades)},
                    Define{"SHADOWMAP_SIZE", std::to_string(mapSize)},
                    Define{"SHADOWMAP_TEXEL_SIZE", std::to_string(1.0f / mapSize)},
                    Define{"FORWARD_PLUS_TILE_SIZE", std::to_string(ForwardPlusLightCullingPass::TileSize)},
                    Define{"FORWARD_PLUS_MAX_LIGHTS_PER_TILE", std::to_string(ForwardPlusLightCullingPass::MaxLightsPerTile)}};
        }

        // The cascades a pass's shaders were built for, or what the settings ask of a pass not built yet.
        uint32_t EffectiveLightingCascades(uint32_t builtCascades)
        {
            const uint32_t cascades = builtCascades > 0u ? builtCascades : Settings::Get<SceneSettings>().num_cascades;
            return std::clamp(cascades, 1u, kWebMaxShadowCascades);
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

        // The transparent layers' extra targets; the scene may not have allocated them.
        void BindTransmission(Descriptor *set, Image *fallback)
        {
            auto &host = RequireActiveSceneRendererHost();
            const auto bindTarget = [&](uint32_t binding, const char *name)
            {
                if (!set->HasBinding(binding))
                    return;

                Image *target = host.GetRenderTarget(name);
                set->SetImageView(binding, (target ? target : fallback)->GetSRV());
            };

            bindTarget(26, "transmissionColor");
            bindTarget(27, "transmissionDepth");
            bindTarget(28, "weightedColor");
            bindTarget(29, "weightedEmission");
        }

        void BuildClusterFullscreenPassInfo(PassInfo &passInfo, ::PeFormat viewportFormat, const ShadowConfig &config)
        {
            BuildLightingPassInfo(passInfo,
                                  "cluster_vis_shade_pipeline",
                                  viewportFormat,
                                  false,
                                  LightingDefines(config),
                                  "Shaders/Gbuffer/ClusterVisShadePS.hlsl");
        }

        void BuildClusterBucketPassInfo(PassInfo &passInfo,
                                        size_t bucket,
                                        ::PeFormat viewportFormat,
                                        const ShadowConfig &config)
        {
            std::vector<Define> bucketDefines = LightingDefines(config);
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

        constexpr const char *kClassifyResetPipeline = "cluster_material_classify_reset_pipeline";
        constexpr const char *kClassifyPipeline = "cluster_material_classify_pipeline";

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

        // Fills a fresh PassInfo first, so a shader that fails to compile leaves the live one untouched.
        template <class Build>
        void RebuildPassInfo(PassInfo &live, const Build &build)
        {
            PassInfo candidate;
            build(candidate);
            live.Adopt(std::move(candidate));
        }

        void LogShadowVariantFailure(const char *passLabel, const ShadowConfig &config, const std::string &detail)
        {
            Log::Error(PeFormat("[%s] Failed to rebuild shadow variant (%u cascades, %ux%u)%s%s",
                                passLabel,
                                config.cascades,
                                config.mapSize,
                                config.mapSize,
                                detail.empty() ? "" : ": ",
                                detail.c_str()));
        }

        // `stage` fills `out` and returns null, or why it could not; then `out` is emptied and the live variant stays.
        template <class Variant, class Stage>
        bool TryStageShadowVariant(const char *passLabel, const ShadowConfig &config, Variant &out, const Stage &stage)
        {
            std::string failure;
            try
            {
                const char *reason = stage();
                if (!reason)
                    return true;

                failure = reason;
            }
            catch (const std::exception &e)
            {
                failure = e.what();
            }
            catch (...)
            {
            }

            out = {};
            LogShadowVariantFailure(passLabel, config, failure);
            return false;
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

        void CommitTarget(LightingTarget &live, LightingTarget &staged)
        {
            if (!staged.passInfo)
                return;

            const std::shared_ptr<PassInfo> old = std::move(live.passInfo);
            live = std::move(staged);
            RetireModulePassInfo(old);
        }

        void DestroyPassInfo(std::shared_ptr<PassInfo> &info)
        {
            if (!info)
                return;

            CommandBuffer::RetirePipelines(*info);
            info->DestroyShaders();
            info.reset();
        }

        uint32_t ClusterTileCount(uint32_t pixels)
        {
            constexpr uint32_t tileSize = 16u; // ClusterMaterialClassifyCS.hlsl, ClusterTileVS.hlsl
            return (std::max(1u, pixels) + tileSize - 1u) / tileSize;
        }

        void SetFullViewport(CommandBuffer *cmd, const Image *target)
        {
            cmd->SetViewport(0.f, 0.f, target->GetWidth_f(), target->GetHeight_f());
            cmd->SetScissor(0, 0, target->GetWidth(), target->GetHeight());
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
                                                     .defines = LightingDefines({cascades, size})});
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

    void LightingFallbacks::EnsureShadows(std::vector<ImageView *> &views, uint32_t cascades)
    {
        const uint32_t frameCount = RHII.GetFrameSlotCount();

        if (!shadowTexture)
            shadowTexture = CreateShadowFallbackTexture(namePrefix + "_ShadowFallback");

        if (!shadowSampler)
            shadowSampler = CreateShadowFallbackSampler(namePrefix + "_ShadowFallbackSampler");

        if (shadowUniforms.size() != frameCount)
        {
            for (Buffer *&uniform : shadowUniforms)
                RetireBuffer(uniform);

            shadowUniforms.assign(frameCount, nullptr);
            for (Buffer *&uniform : shadowUniforms)
            {
                uniform = CreateZeroedUniformBuffer(RHII.AlignUniform(kWebMaxShadowCascades * sizeof(mat4)),
                                                    namePrefix + "_ShadowFallbackUniform");
            }
        }

        if (vsmUniforms.size() != frameCount)
        {
            for (Buffer *&uniform : vsmUniforms)
                RetireBuffer(uniform);

            vsmUniforms.assign(frameCount, nullptr);
            for (Buffer *&uniform : vsmUniforms)
            {
                uniform = CreateZeroedUniformBuffer(RHII.AlignUniform(sizeof(VsmUniforms)),
                                                    namePrefix + "_VsmFallbackUniform");
            }
        }

        if (!vsmPageTable)
            vsmPageTable = CreateZeroedStorageBuffer(sizeof(uint32_t), namePrefix + "_VsmFallbackPageTable");

        const uint32_t viewCount = std::clamp(cascades, 1u, kWebMaxShadowCascades) * 2; // depth maps, then tint maps
        views.assign(viewCount, shadowTexture->GetSRV());
    }

    void LightingFallbacks::EnsureForwardPlus()
    {
        const uint32_t frameCount = RHII.GetFrameSlotCount();
        if (tileData.size() == frameCount && lightIndices.size() == frameCount)
            return;

        DestroyBuffers(tileData);
        DestroyBuffers(lightIndices);
        for (uint32_t i = 0; i < frameCount; ++i)
        {
            const std::string slot = std::to_string(i);
            tileData.push_back(CreateZeroedStorageBuffer(sizeof(uvec4),
                                                         namePrefix + "_ForwardPlusFallbackTileData_" + slot));
            lightIndices.push_back(CreateZeroedStorageBuffer(sizeof(uint32_t),
                                                             namePrefix + "_ForwardPlusFallbackLightIndices_" + slot));
        }
    }

    void LightingFallbacks::Destroy()
    {
        DestroyBuffers(shadowUniforms);
        DestroyBuffers(vsmUniforms);
        DestroyBuffers(tileData);
        DestroyBuffers(lightIndices);
        Buffer::Destroy(vsmPageTable);
        Image::Destroy(shadowTexture);
        Sampler::Destroy(shadowSampler);
    }

    void LightingBindings::Clear() noexcept
    {
        *this = {};
    }

    void LightingTarget::Reset() noexcept
    {
        RetireModulePassInfo(passInfo);
        passInfo.reset();
        bindings.Clear();
    }

    StagedLightingShadowVariant &StagedLightingShadowVariant::operator=(StagedLightingShadowVariant &&other) noexcept
    {
        if (this == &other)
            return *this;

        Reset();
        lighting = std::move(other.lighting);
        clusterFullscreen = std::move(other.clusterFullscreen);
        clusterBuckets = std::move(other.clusterBuckets);
        config = other.config;
        active = std::exchange(other.active, false);
        return *this;
    }

    void StagedLightingShadowVariant::Reset() noexcept
    {
        lighting.Reset();
        clusterFullscreen.Reset();
        for (LightingTarget &bucket : clusterBuckets)
            bucket.Reset();

        config = {};
        active = false;
    }

    // What one Update resolves once for every lighting pipeline it refreshes.
    struct LightingFrame
    {
        uint32_t slot = 0;
        ShadowPass::ShadowResourceView shadows;
        bool cascadeShadows = false;
        bool virtualShadows = false;
        ShadowAtlasBinding shadowAtlas;
        Image *screenIrradiance = nullptr;
        Image *reflections = nullptr;
    };

    GbufferLightingPass::GbufferLightingPass(const char *name, const char *pipelineName, bool transparent)
        : m_name(name),
          m_pipelineName(pipelineName),
          m_transparent(transparent),
          m_fallbacks{.namePrefix = name}
    {
    }

    void GbufferLightingPass::Init()
    {
        SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        m_srmRT = renderer.GetRenderTarget("srm"); // Specular Roughness Metallic
        m_normalRT = renderer.GetRenderTarget("normal");
        m_albedoRT = renderer.GetRenderTarget("albedo");
        m_emissiveRT = renderer.GetRenderTarget("emissive");
        m_viewportRT = renderer.GetRenderTarget("viewport");
        m_ssaoRT = ActiveAmbientOcclusionTarget(renderer, ActivePostProcessProfile());
        m_depthStencilRT = renderer.GetDepthStencilTarget("depthStencil");
        m_transparencyRT = renderer.GetRenderTarget("transparency");

        m_attachments.assign(1, {});
        m_attachments[0].image = m_viewportRT;
        m_attachments[0].loadOp = m_transparent ? PE_LOAD_OP_LOAD : PE_LOAD_OP_CLEAR;

        m_uniforms.resize(RHII.GetFrameSlotCount());
        m_bindings.shadowSetValid.clear();
        m_fallbacks.EnsureShadows(m_bindings.shadowFallbackViews, EffectiveLightingCascades(m_builtConfig.cascades));
        m_fallbacks.EnsureForwardPlus();
    }

    void GbufferLightingPass::UpdatePassInfo()
    {
        const ShadowConfig config = ShadowConfigFromSettings();
        RebuildPassInfo(*m_passInfo, [&](PassInfo &passInfo)
                        { BuildLightingPassInfo(passInfo,
                                                m_pipelineName,
                                                m_viewportRT->GetFormat(),
                                                m_transparent,
                                                LightingDefines(config)); });

        m_builtConfig = config;
        m_bindings.shadowSetValid.clear();
        m_fallbacks.EnsureShadows(m_bindings.shadowFallbackViews, config.cascades);
    }

    void GbufferLightingPass::CreateUniforms(CommandBuffer *cmd)
    {
        // The zeroed tail stands in for the probe volume (ResolveProbeResources, BindBakedProbes).
        const size_t size = RHII.AlignUniform(sizeof(LightPassUBO)) +
                            RHII.AlignUniform(GlobalIlluminationPass::kUniformBytes);
        for (Buffer *&uniform : m_uniforms)
            uniform = CreateZeroedUniformBuffer(size, "Gbuffer_uniform_buffer");

        UpdateDescriptorSets();
    }

    void GbufferLightingPass::UpdateDescriptorSets()
    {
        BindDescriptors(*m_passInfo,
                        m_bindings,
                        EffectiveLightingCascades(m_builtConfig.cascades),
                        ResolveShadowView(nullptr));
    }

    bool GbufferLightingPass::InputsReady() const
    {
        // Scene loads and pipeline edits refresh this pass even while it is released (no uniforms).
        const bool uniformsReady = !m_uniforms.empty() &&
                                   m_uniforms.size() >= RHII.GetFrameSlotCount() &&
                                   std::find(m_uniforms.begin(), m_uniforms.end(), nullptr) == m_uniforms.end();
        const bool targetsReady = m_depthStencilRT &&
                                  m_normalRT &&
                                  m_albedoRT &&
                                  m_srmRT &&
                                  m_emissiveRT &&
                                  m_transparencyRT;
        if (!uniformsReady || !targetsReady || !GetActiveScene())
            return false;

        const SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        return renderer.GetSkyBox().GetCubeMap() && renderer.GetIBL_LUT();
    }

    void GbufferLightingPass::BindDescriptors(PassInfo &passInfo,
                                              LightingBindings &bindings,
                                              uint32_t cascades,
                                              const ShadowPass::ShadowResourceView &shadows)
    {
        if (!InputsReady())
        {
            bindings.Clear();
            return;
        }

        m_fallbacks.EnsureShadows(bindings.shadowFallbackViews, cascades);
        m_fallbacks.EnsureForwardPlus();

        const uint32_t frameCount = RHII.GetFrameSlotCount();
        bindings.ambientOcclusion.assign(frameCount, m_ssaoRT ? m_ssaoRT : m_albedoRT);
        bindings.lightStorage.assign(frameCount, nullptr);
        bindings.cascadeShadows.assign(frameCount, ShadowsActive(shadows));
        bindings.virtualShadows.assign(frameCount, VirtualShadowsActive(GetGlobalComponent<VirtualShadowMapPass>()));
        bindings.shadowAtlas.assign(frameCount, {});
        bindings.shadowSetValid.assign(frameCount, true);

        bool lightTilesLive = true;
        for (uint32_t frame = 0; frame < frameCount; frame++)
        {
            bindings.lightStorage[frame] = GetActiveScene()->GetLightStorage(frame);
            bindings.shadowAtlas[frame] = AtlasBinding(frame);

            if (Descriptor *set = DescriptorSetAt(passInfo, frame, 0))
            {
                BindGbufferSet(*set, frame);
                lightTilesLive &= BindLightTiles(set, frame, m_fallbacks);
                BindProbeLighting(passInfo,
                                  m_uniforms[frame],
                                  frame,
                                  true,
                                  m_transparent ? nullptr : ActiveScreenIrradiance(frame),
                                  m_transparent ? nullptr : ActiveReflections(frame));
                set->Update();
            }

            if (Descriptor *set = DescriptorSetAt(passInfo, frame, 1))
                BindShadowSet(set, frame, shadows, m_fallbacks, bindings.shadowFallbackViews);

            if (Descriptor *set = DescriptorSetAt(passInfo, frame, 2))
            {
                BindImage(set, 0, RequireActiveSceneRendererHost().GetSkyBox().GetCubeMap());
                set->Update();
            }
        }

        bindings.forwardPlus = Settings::Get<SceneSettings>().forward_plus && lightTilesLive;
        bindings.complete = true;
    }

    void GbufferLightingPass::BindGbufferSet(Descriptor &set, uint32_t frame)
    {
        Scene &scene = *GetActiveScene();
        BindImage(&set, 0, m_depthStencilRT);
        BindImage(&set, 1, m_normalRT);
        BindImage(&set, 2, m_albedoRT);
        BindImage(&set, 3, m_srmRT);
        BindBuffer(&set, 4, scene.GetLightUniform(frame));
        BindImage(&set, 5, m_ssaoRT ? m_ssaoRT : m_albedoRT);
        BindImage(&set, 6, m_emissiveRT);
        BindBuffer(&set, 7, m_uniforms[frame]);
        BindImage(&set, 8, m_transparencyRT);
        BindImage(&set, 9, RequireActiveSceneRendererHost().GetIBL_LUT());
        BindBuffer(&set, 10, scene.GetLightStorage(frame));
        BindTransmission(&set, m_albedoRT);
    }

    LightingFrame GbufferLightingPass::ResolveFrame() const
    {
        LightingFrame frame;
        frame.slot = RHII.GetFrameIndex();
        frame.shadows = ResolveShadowView(nullptr);
        frame.cascadeShadows = ShadowsActive(frame.shadows);
        frame.virtualShadows = VirtualShadowsActive(GetGlobalComponent<VirtualShadowMapPass>());
        frame.shadowAtlas = AtlasBinding(frame.slot);
        if (!m_transparent)
        {
            frame.screenIrradiance = ActiveScreenIrradiance(frame.slot);
            frame.reflections = ActiveReflections(frame.slot);
        }

        return frame;
    }

    void GbufferLightingPass::UpdateLighting(const LightingFrame &frame)
    {
        m_ssaoRT = ActiveAmbientOcclusionTarget(RequireActiveSceneRendererHost(), ActivePostProcessProfile());

        if (NeedsFullBind(m_bindings, frame.slot))
        {
            UpdateDescriptorSets();
        }
        else
        {
            RefreshShadowSet(*m_passInfo, m_bindings, frame);

            Descriptor *set = DescriptorSetAt(*m_passInfo, frame.slot, 0);
            if (set && RefreshAmbientOcclusion(*set, m_bindings, frame.slot))
                set->Update();
        }

        WriteUniform(frame);
        BindProbeLighting(*m_passInfo,
                          m_uniforms[frame.slot],
                          frame.slot,
                          false,
                          frame.screenIrradiance,
                          frame.reflections);
    }

    bool GbufferLightingPass::NeedsFullBind(const LightingBindings &bindings, uint32_t frame) const
    {
        // A grown light buffer replaces the old one.
        const bool lightStorageMoved = frame >= bindings.lightStorage.size() ||
                                       bindings.lightStorage[frame] != GetActiveScene()->GetLightStorage(frame);
        const bool forwardPlusChanged = Settings::Get<SceneSettings>().forward_plus != bindings.forwardPlus;
        return !bindings.complete || forwardPlusChanged || lightStorageMoved;
    }

    void GbufferLightingPass::RefreshShadowSet(PassInfo &passInfo, LightingBindings &bindings, const LightingFrame &frame)
    {
        const uint32_t cascades = EffectiveLightingCascades(m_builtConfig.cascades);
        if (bindings.shadowFallbackViews.size() != cascades * 2)
            bindings.shadowSetValid.clear();

        const uint32_t frameCount = RHII.GetFrameSlotCount();
        bindings.shadowSetValid.resize(frameCount, false);
        bindings.cascadeShadows.resize(frameCount, false);
        bindings.virtualShadows.resize(frameCount, false);
        bindings.shadowAtlas.resize(frameCount);

        const uint32_t slot = frame.slot;
        const bool current = bindings.shadowSetValid[slot] &&
                             bindings.cascadeShadows[slot] == frame.cascadeShadows &&
                             bindings.virtualShadows[slot] == frame.virtualShadows &&
                             bindings.shadowAtlas[slot] == frame.shadowAtlas;
        if (current)
            return;

        m_fallbacks.EnsureShadows(bindings.shadowFallbackViews, cascades);
        if (Descriptor *set = DescriptorSetAt(passInfo, slot, 1))
        {
            BindShadowSet(set, slot, frame.shadows, m_fallbacks, bindings.shadowFallbackViews);
            bindings.shadowSetValid[slot] = true;
        }

        bindings.cascadeShadows[slot] = frame.cascadeShadows;
        bindings.virtualShadows[slot] = frame.virtualShadows;
        bindings.shadowAtlas[slot] = frame.shadowAtlas;
    }

    // True when the set changed and needs an Update.
    bool GbufferLightingPass::RefreshAmbientOcclusion(Descriptor &set, LightingBindings &bindings, uint32_t frame)
    {
        Image *ao = m_ssaoRT ? m_ssaoRT : m_albedoRT;
        bindings.ambientOcclusion.resize(RHII.GetFrameSlotCount(), nullptr);
        if (bindings.ambientOcclusion[frame] == ao)
            return false;

        BindImage(&set, 5, ao);
        bindings.ambientOcclusion[frame] = ao;
        return true;
    }

    void GbufferLightingPass::WriteUniform(const LightingFrame &frame)
    {
        const auto &settings = Settings::Get<SceneSettings>();
        const auto &pp = ActivePostProcessProfile();
        const Camera &camera = *GetActiveScene()->GetActiveCamera();

        m_ubo.invViewProj = camera.GetInvViewProjection();
        m_ubo.camPos = vec4(camera.GetPosition(), 1.0f);
        m_ubo.camForward = vec4(camera.GetFront(), m_depthStencilRT->GetClearColor().x);
        m_ubo.ssao = EncodeAmbientOcclusionFlags(pp, m_ssaoRT);
        m_ubo.ssr = pp.ssr;
        m_ubo.IBL = pp.IBL;
        // Volume blend: scale IBL by the per-effect factor (0 -> no IBL contribution) so it fades.
        m_ubo.IBL_intensity = pp.IBL_intensity * std::clamp(ActivePostProcessBlend().IBL, 0.0f, 1.0f);
        m_ubo.shadows = (frame.cascadeShadows || frame.virtualShadows) ? 1u : 0u;
        m_ubo.use_Disney_PBR = settings.use_Disney_PBR;
        m_ubo.orthographicCamera = camera.IsOrthographic() ? 1u : 0u;
        m_ubo.skyboxTanHalfFovY = tan(camera.Fovy() * 0.5f);
        m_ubo.physical_point_falloff = settings.physical_point_falloff ? 1.0f : 0.0f;
        m_ubo.forward_plus = settings.forward_plus ? 1u : 0u;
        m_ubo.fog_density = settings.fog && !settings.atmosphere ? settings.fog_density : 0.0f;
        m_ubo.fog_start = settings.fog_start;
        m_ubo.linear_color = SceneUsesLinearColor() ? 1u : 0u;
        m_ubo.screen_probes = frame.screenIrradiance ? 1u : 0u;
        m_ubo.reflections = frame.reflections ? 1u : 0u;

        BufferRange range{};
        range.data = &m_ubo;
        range.size = sizeof(m_ubo);
        m_uniforms[frame.slot]->Copy(1, &range, false);
    }

    void GbufferLightingPass::DeclareGbufferInputs(RGBuilder &builder)
    {
        builder.Read(m_depthStencilRT);
        builder.Read(m_normalRT);
        builder.Read(m_albedoRT);
        builder.Read(m_srmRT);
        builder.Read(m_emissiveRT);
    }

    bool GbufferLightingPass::NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const
    {
        return IsInitialized() && m_builtConfig != ShadowConfig{cascades, shadowMapSize};
    }

    bool GbufferLightingPass::PrepareShadowVariant(uint32_t cascades,
                                                   uint32_t shadowMapSize,
                                                   StagedLightingShadowVariant &out,
                                                   const ShadowPass::ShadowResourceView *stagedShadow)
    {
        out = {};
        if (!IsInitialized() || !m_viewportRT)
            return false;

        out.config = ClampShadowConfig(cascades, shadowMapSize);
        const ShadowConfig config = out.config;
        return TryStageShadowVariant(m_name, config, out, [&]() -> const char *
                                     {
                                         if (const char *failure = StageShadowVariant(ResolveShadowView(stagedShadow), out))
                                             return failure;

                                         out.active = true;
                                         return nullptr; });
    }

    const char *GbufferLightingPass::StageShadowVariant(const ShadowPass::ShadowResourceView &shadows,
                                                        StagedLightingShadowVariant &out)
    {
        LightingTarget &target = out.lighting;
        target.passInfo = std::make_shared<PassInfo>();
        BuildLightingPassInfo(*target.passInfo,
                              m_pipelineName,
                              m_viewportRT->GetFormat(),
                              m_transparent,
                              LightingDefines(out.config));

        BindDescriptors(*target.passInfo, target.bindings, out.config.cascades, shadows);
        if (!target.bindings.complete)
            return "descriptor binding unavailable";

        return PrecreateVariantPipeline(*target.passInfo, m_attachments) ? nullptr : "pipeline creation failed";
    }

    void GbufferLightingPass::CommitShadowVariant(StagedLightingShadowVariant &staged)
    {
        if (!staged.Ready())
            return;

        const std::shared_ptr<PassInfo> old = std::exchange(m_passInfo, std::move(staged.lighting.passInfo));
        m_bindings = std::move(staged.lighting.bindings);
        m_builtConfig = staged.config;
        staged = {};
        RetireModulePassInfo(old);
    }

    bool GbufferLightingPass::RebuildShadowVariant()
    {
        const ShadowConfig config = ShadowConfigFromSettings();
        StagedLightingShadowVariant staged;
        if (!PrepareShadowVariant(config.cascades, config.mapSize, staged))
            return false;

        CommitShadowVariant(staged);
        return true;
    }

    void GbufferLightingPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;
        Init();

        const ShadowConfig config = ShadowConfigFromSettings();
        if (NeedsShadowVariantRebuild(config.cascades, config.mapSize) && RebuildShadowVariant())
            return;

        UpdateDescriptorSets();
    }

    void GbufferLightingPass::Destroy()
    {
        DestroyBuffers(m_uniforms);
        m_fallbacks.Destroy();
        m_bindings.Clear();
        m_builtConfig = {};
    }

    void LightOpaquePass::Init()
    {
        GbufferLightingPass::Init();
        m_visibilityRT = RequireActiveSceneRendererHost().GetRenderTarget("visibility");

        m_clusterFullscreen.bindings.shadowSetValid.clear();
        for (LightingTarget &bucket : m_clusterBuckets)
            bucket.bindings.shadowSetValid.clear();

        m_clusterClassifyBound.clear();
        m_clusterTileBucketsReady = false;
        m_preparedClusterVisShade = false;
        EnsureClusterTileBuffers();
    }

    void LightOpaquePass::EnsureClusterTileBuffers()
    {
        if (SceneUsesWebProfile() || !m_viewportRT)
            return;

        if (!m_clusterTileIndirectBuffer)
        {
            m_clusterTileIndirectBuffer = Buffer::Create({
                .size = m_clusterBuckets.size() * 4u * sizeof(uint32_t), // one VkDrawIndirectCommand per bucket
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_INDIRECT_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "ClusterVisShade_TileIndirectArgs",
            });
        }

        const uint32_t tiles = ClusterTileCount(m_viewportRT->GetWidth()) * ClusterTileCount(m_viewportRT->GetHeight());
        if (m_clusterTileListBuffer && tiles <= m_clusterTileListCapacity)
            return;

        RetireBuffer(m_clusterTileListBuffer);
        m_clusterTileListCapacity = tiles;
        m_clusterTileListBuffer = Buffer::Create({
            .size = m_clusterBuckets.size() * m_clusterTileListCapacity * sizeof(uint32_t),
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = "ClusterVisShade_TileLists",
        });

        m_clusterClassifyBound.clear();
        for (LightingTarget &bucket : m_clusterBuckets)
            bucket.bindings.tileLists.clear();
    }

    std::vector<PassInfo *> LightOpaquePass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> infos{m_passInfo.get()};
        const auto addIfBuilt = [&infos](const std::shared_ptr<PassInfo> &info)
        {
            if (info)
                infos.push_back(info.get());
        };

        addIfBuilt(m_clusterFullscreen.passInfo);
        addIfBuilt(m_clusterClassifyResetPassInfo);
        addIfBuilt(m_clusterClassifyPassInfo);
        for (const LightingTarget &bucket : m_clusterBuckets)
            addIfBuilt(bucket.passInfo);

        return infos;
    }

    // Built on the first frame that shades from the visibility buffer.
    void LightOpaquePass::EnsureClusterPipelines()
    {
        if (SceneUsesWebProfile() || !m_viewportRT || !m_visibilityRT)
            return;

        const ShadowConfig config = m_builtConfig.cascades > 0u ? m_builtConfig : ShadowConfigFromSettings();
        const ::PeFormat format = m_viewportRT->GetFormat();

        if (!m_clusterFullscreen.passInfo)
        {
            auto passInfo = std::make_shared<PassInfo>();
            BuildClusterFullscreenPassInfo(*passInfo, format, config);
            m_clusterFullscreen = {.passInfo = std::move(passInfo)};
        }

        for (size_t bucket = 0; bucket < m_clusterBuckets.size(); ++bucket)
        {
            if (m_clusterBuckets[bucket].passInfo)
                continue;

            auto passInfo = std::make_shared<PassInfo>();
            BuildClusterBucketPassInfo(*passInfo, bucket, format, config);
            m_clusterBuckets[bucket] = {.passInfo = std::move(passInfo)};
        }

        if (!m_clusterClassifyResetPassInfo)
        {
            auto passInfo = std::make_shared<PassInfo>();
            BuildClusterClassifyPassInfo(*passInfo, kClassifyResetPipeline, "mainResetCS");
            m_clusterClassifyResetPassInfo = std::move(passInfo);
            m_clusterClassifyBound.clear();
        }

        if (!m_clusterClassifyPassInfo)
        {
            auto passInfo = std::make_shared<PassInfo>();
            BuildClusterClassifyPassInfo(*passInfo, kClassifyPipeline, "mainClassifyCS");
            m_clusterClassifyPassInfo = std::move(passInfo);
            m_clusterClassifyBound.clear();
        }
    }

    void LightOpaquePass::UpdatePassInfo()
    {
        static std::once_flag webEditorBake;
        std::call_once(webEditorBake, BakeWebEditorLightingVariants);

        const ShadowConfig config = ShadowConfigFromSettings();
        const ::PeFormat format = m_viewportRT->GetFormat();

        if (m_clusterFullscreen.passInfo)
        {
            RebuildPassInfo(*m_clusterFullscreen.passInfo, [&](PassInfo &passInfo)
                            { BuildClusterFullscreenPassInfo(passInfo, format, config); });
            m_clusterFullscreen.bindings.Clear();
        }

        for (size_t bucket = 0; bucket < m_clusterBuckets.size(); ++bucket)
        {
            LightingTarget &target = m_clusterBuckets[bucket];
            if (!target.passInfo)
                continue;

            RebuildPassInfo(*target.passInfo, [&](PassInfo &passInfo)
                            { BuildClusterBucketPassInfo(passInfo, bucket, format, config); });
            target.bindings.Clear();
        }

        m_clusterClassifyBound.clear();
        if (m_clusterClassifyResetPassInfo)
        {
            RebuildPassInfo(*m_clusterClassifyResetPassInfo, [](PassInfo &passInfo)
                            { BuildClusterClassifyPassInfo(passInfo, kClassifyResetPipeline, "mainResetCS"); });
        }

        if (m_clusterClassifyPassInfo)
        {
            RebuildPassInfo(*m_clusterClassifyPassInfo, [](PassInfo &passInfo)
                            { BuildClusterClassifyPassInfo(passInfo, kClassifyPipeline, "mainClassifyCS"); });
        }

        GbufferLightingPass::UpdatePassInfo();
    }

    void LightOpaquePass::UpdateDescriptorSets()
    {
        GbufferLightingPass::UpdateDescriptorSets();

        const uint32_t cascades = EffectiveLightingCascades(m_builtConfig.cascades);
        const ShadowPass::ShadowResourceView shadows = ResolveShadowView(nullptr);
        BindClusterTarget(m_clusterFullscreen, cascades, shadows);
        for (LightingTarget &bucket : m_clusterBuckets)
            BindClusterTarget(bucket, cascades, shadows);

        m_clusterClassifyBound.clear();
        if (ClusterClassifyReady())
        {
            for (uint32_t frame = 0; frame < RHII.GetFrameSlotCount(); ++frame)
                BindClusterClassify(frame);
        }
    }

    void LightOpaquePass::BindClusterTarget(LightingTarget &target,
                                            uint32_t cascades,
                                            const ShadowPass::ShadowResourceView &shadows)
    {
        if (!target.passInfo)
            return;

        if (!BindClusterInputs(target))
        {
            target.bindings.Clear();
            return;
        }

        BindDescriptors(*target.passInfo, target.bindings, cascades, shadows);
    }

    // ClusterVisShadePS's bindings beyond LightingPS's; BindDescriptors commits them.
    bool LightOpaquePass::BindClusterInputs(LightingTarget &target)
    {
        const uint32_t frameCount = RHII.GetFrameSlotCount();
        target.bindings.tileLists.assign(frameCount, m_clusterTileListBuffer);

        for (uint32_t frame = 0; frame < frameCount; ++frame)
        {
            Descriptor *set = DescriptorSetAt(*target.passInfo, frame, 0);
            if (!set)
                continue;

            if (!BindClusterGeometry(*set, frame))
                return false;

            if (set->HasBinding(24) && !m_clusterTileListBuffer)
                return false;

            BindBuffer(set, 24, m_clusterTileListBuffer);
        }

        return true;
    }

    bool LightOpaquePass::BindClusterGeometry(Descriptor &set, uint32_t frame)
    {
        if (!set.HasBinding(14))
            return true;

        Scene *scene = GetActiveScene();
        const bool geometryReady = scene &&
                                   scene->GetBuffer() &&
                                   scene->GetMeshConstants() &&
                                   scene->GetMaterialTable() &&
                                   scene->GetMaterialByteBuffer();
        if (!m_visibilityRT || !geometryReady)
            return false;

        Buffer *fallback = scene->GetBuffer(); // stands in for the buffers this scene has no use for
        const auto bindOrFallback = [&](uint32_t binding, Buffer *buffer)
        {
            BindBuffer(&set, binding, buffer ? buffer : fallback);
        };

        BindView(&set, 14, m_visibilityRT->GetSRV());
        BindBuffer(&set, 15, scene->GetBuffer());
        bindOrFallback(16, scene->GetUniforms(frame));
        BindBuffer(&set, 17, scene->GetMeshConstants());
        BindBuffer(&set, 18, scene->GetMaterialTable());
        BindBuffer(&set, 19, scene->GetMaterialByteBuffer());
        bindOrFallback(20, scene->GetClusterPositionBuffer());
        bindOrFallback(21, scene->GetClusterAttributeBuffer());
        BindSampler(&set, 22, scene->GetDefaultSampler());
        bindOrFallback(23, scene->GetOpenPBRSkinningBinding(frame));
        return true;
    }

    void LightOpaquePass::RefreshClusterTarget(LightingTarget &target, const LightingFrame &frame)
    {
        if (!target.passInfo)
            return;

        LightingBindings &bindings = target.bindings;
        if (NeedsFullBind(bindings, frame.slot))
        {
            BindClusterTarget(target, EffectiveLightingCascades(m_builtConfig.cascades), frame.shadows);
            if (!bindings.complete)
                return;
        }
        else
        {
            RefreshShadowSet(*target.passInfo, bindings, frame);

            if (Descriptor *set = DescriptorSetAt(*target.passInfo, frame.slot, 0))
            {
                RefreshAmbientOcclusion(*set, bindings, frame.slot);
                BindClusterGeometry(*set, frame.slot);

                bindings.tileLists.resize(RHII.GetFrameSlotCount(), nullptr);
                if (bindings.tileLists[frame.slot] != m_clusterTileListBuffer)
                {
                    BindBuffer(set, 24, m_clusterTileListBuffer);
                    bindings.tileLists[frame.slot] = m_clusterTileListBuffer;
                }

                set->Update();
            }
        }

        BindProbeLighting(*target.passInfo,
                          m_uniforms[frame.slot],
                          frame.slot,
                          false,
                          frame.screenIrradiance,
                          frame.reflections);
    }

    void LightOpaquePass::UpdateClusterShading(const LightingFrame &frame)
    {
        EnsureClusterTileBuffers();
        EnsureClusterPipelines();

        RefreshClusterTarget(m_clusterFullscreen, frame);
        m_preparedClusterVisShade = m_clusterFullscreen.passInfo && m_clusterFullscreen.bindings.complete;
        if (!m_preparedClusterVisShade)
            return;

        for (LightingTarget &bucket : m_clusterBuckets)
            RefreshClusterTarget(bucket, frame);

        if (!ClusterClassifyReady())
            return;

        m_clusterClassifyBound.resize(RHII.GetFrameSlotCount());
        if (m_clusterClassifyBound[frame.slot] != CurrentClassifyInputs())
            BindClusterClassify(frame.slot);

        m_clusterTileBucketsReady = std::all_of(m_clusterBuckets.begin(),
                                                m_clusterBuckets.end(),
                                                [](const LightingTarget &bucket)
                                                { return bucket.passInfo && bucket.bindings.complete; });
    }

    LightOpaquePass::ClusterClassifyInputs LightOpaquePass::CurrentClassifyInputs() const
    {
        Scene *scene = GetActiveScene();
        return {m_visibilityRT, scene ? scene->GetMeshConstants() : nullptr, m_clusterTileListBuffer};
    }

    bool LightOpaquePass::ClusterClassifyReady() const
    {
        const ClusterClassifyInputs inputs = CurrentClassifyInputs();
        return m_clusterClassifyResetPassInfo &&
               m_clusterClassifyPassInfo &&
               m_clusterTileIndirectBuffer &&
               inputs.visibility &&
               inputs.meshConstants &&
               inputs.tileList;
    }

    void LightOpaquePass::BindClusterClassify(uint32_t frame)
    {
        const ClusterClassifyInputs inputs = CurrentClassifyInputs();

        if (Descriptor *set = DescriptorSetAt(*m_clusterClassifyResetPassInfo, frame, 0))
        {
            BindBuffer(set, 2, m_clusterTileIndirectBuffer);
            set->Update();
        }

        if (Descriptor *set = DescriptorSetAt(*m_clusterClassifyPassInfo, frame, 0))
        {
            BindView(set, 0, inputs.visibility->GetSRV());
            BindBuffer(set, 1, inputs.meshConstants);
            BindBuffer(set, 2, m_clusterTileIndirectBuffer);
            BindBuffer(set, 3, inputs.tileList);
            set->Update();
        }

        m_clusterClassifyBound.resize(RHII.GetFrameSlotCount());
        m_clusterClassifyBound[frame] = inputs;
    }

    void LightOpaquePass::Update()
    {
        const LightingFrame frame = ResolveFrame();
        WarnUnshadowedLocalLights(*GetActiveScene(), ActiveShadowAtlas(frame.slot));
        UpdateLighting(frame);

        m_preparedClusterVisShade = false;
        m_clusterTileBucketsReady = false;
        if (SceneUsesClusterDirectShading())
            UpdateClusterShading(frame);
    }

    void LightOpaquePass::DeclareInputs(RGBuilder &builder)
    {
        DeclareGbufferInputs(builder);

        const uint32_t frame = RHII.GetFrameIndex();
        if (m_preparedClusterVisShade)
        {
            if (m_clusterTileBucketsReady)
            {
                builder.Barrier(m_visibilityRT,
                                PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                PE_STAGE_COMPUTE_SHADER | PE_STAGE_FRAGMENT_SHADER,
                                PE_ACCESS_SHADER_SAMPLED_READ | PE_ACCESS_SHADER_READ);
            }
            else if (m_visibilityRT)
            {
                builder.Read(m_visibilityRT);
            }

            if (Scene *scene = GetActiveScene())
                builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(frame));
        }

        ReadAmbientOcclusion(builder);
        builder.Read(m_transparencyRT);
        ReadProbeLighting(builder);
        if (Image *screenIrradiance = ActiveScreenIrradiance(frame))
            builder.Read(screenIrradiance);

        if (Image *reflections = ActiveReflections(frame))
            builder.Read(reflections);

        ReadForwardPlusTiles(builder);
        ReadLightingShadows(builder);
    }

    // True when some opaque pixel can only be lit by LightingPS from the G-buffer.
    bool LightOpaquePass::HasNonClusteredOpaqueMeshes(Scene *scene)
    {
        if (!scene || scene->GetMeshCount() == 0u)
            return true;

        if (scene->HasTerrain() || scene->HasArenaVoxels())
            return true;

        const HingeField *hinges = scene->GetHingeField();
        if (hinges && hinges->Ready())
            return true;

        RefreshMeshCoverage(*scene);
        const bool skinningUnavailable = m_meshCoverage.hasSkinnedOpaque &&
                                         !scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex());
        return m_meshCoverage.hasNonClustered || skinningUnavailable;
    }

    // Walks the meshes only when the geometry or the material model changed.
    void LightOpaquePass::RefreshMeshCoverage(Scene &scene)
    {
        const bool openPBR = SceneUsesOpenPBR();
        const bool clusterGeometry = scene.HasClusterGeometry();
        const bool current = m_meshCoverage.scene == &scene &&
                             m_meshCoverage.geometryVersion == scene.GetGeometryVersion() &&
                             m_meshCoverage.openPBR == openPBR &&
                             m_meshCoverage.clusterGeometry == clusterGeometry;
        if (current)
            return;

        m_meshCoverage = {
            .scene = &scene,
            .geometryVersion = scene.GetGeometryVersion(),
            .openPBR = openPBR,
            .clusterGeometry = clusterGeometry,
            .hasNonClustered = !clusterGeometry,
            .hasSkinnedOpaque = false,
        };
        if (!clusterGeometry)
            return;

        for (const Mesh &mesh : scene.GetMeshes())
        {
            const bool drawn = mesh.live && mesh.indexCount > 0u;
            const bool opaque = mesh.renderType == RenderType::Opaque || mesh.renderType == RenderType::AlphaCut;
            const bool terrain = mesh.material && mesh.material->terrain;
            if (!drawn || !opaque || terrain)
                continue;

            if (openPBR && MeshUsesOpenPBR(mesh))
                continue;

            if (mesh.clusterBvhRootCount == 0u)
            {
                m_meshCoverage.hasNonClustered = true;
                return;
            }

            m_meshCoverage.hasSkinnedOpaque |= mesh.skinned;
        }
    }

    // Sorts the viewport's 16x16 tiles into sky, simple and complex lists, one indirect draw each.
    void LightOpaquePass::ClassifyClusterTiles(CommandBuffer *cmd, bool skipLightingPass)
    {
        const auto wholeBuffer = [](Buffer *buffer, PeBarrierSync stage, PeBarrierAccess access)
        {
            return BufferBarrierInfo{buffer, stage, access, PE_QUEUE_FAMILY_IGNORED, 0, PE_WHOLE_SIZE};
        };

        for (Buffer *buffer : {m_clusterTileIndirectBuffer, m_clusterTileListBuffer})
        {
            BufferTrackInfo &track = buffer->GetTrackInfo();
            if (track.stageMask == PE_STAGE_NONE)
            {
                track.stageMask = PE_STAGE_COMPUTE_SHADER;
                track.accessMask = PE_ACCESS_NONE;
            }
        }

        cmd->BufferBarriers({
            wholeBuffer(m_clusterTileIndirectBuffer, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_WRITE),
            wholeBuffer(m_clusterTileListBuffer, PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_WRITE),
        });
        cmd->BindPipeline(*m_clusterClassifyResetPassInfo);
        cmd->Dispatch(1u, 1u, 1u);

        cmd->BufferBarrier(wholeBuffer(m_clusterTileIndirectBuffer,
                                       PE_STAGE_COMPUTE_SHADER,
                                       PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE));

        struct PushConstants_ClusterClassify
        {
            uint32_t width;
            uint32_t height;
            uint32_t tileCountX;
            uint32_t maxTilesPerBucket;
            uint32_t flags;
        } constants{};
        constants.width = m_viewportRT->GetWidth();
        constants.height = m_viewportRT->GetHeight();
        constants.tileCountX = ClusterTileCount(constants.width);
        constants.maxTilesPerBucket = constants.tileCountX * ClusterTileCount(constants.height);
        constants.flags = (SceneUsesOpenPBR() ? 1u : 0u) | (skipLightingPass ? 2u : 0u);

        cmd->BindPipeline(*m_clusterClassifyPassInfo);
        cmd->SetConstants(constants);
        cmd->PushConstants();
        cmd->Dispatch(constants.tileCountX, ClusterTileCount(constants.height), 1u);

        cmd->BufferBarriers({
            wholeBuffer(m_clusterTileIndirectBuffer, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ),
            wholeBuffer(m_clusterTileListBuffer, PE_STAGE_VERTEX_SHADER, PE_ACCESS_SHADER_READ),
        });
    }

    void LightOpaquePass::ShadeClusterTiles(CommandBuffer *cmd, uint32_t verticesOffset, bool skipLightingPass)
    {
        // Bucket 0 is the sky, which the G-buffer lighting draws whenever it runs.
        if (skipLightingPass)
        {
            cmd->BindPipeline(*m_clusterBuckets[0].passInfo);
            cmd->PushConstants();
            cmd->DrawIndirect(m_clusterTileIndirectBuffer, 0, 1);
        }

        cmd->SetConstantAt(21, verticesOffset);
        cmd->BindPipeline(*m_clusterBuckets[1].passInfo);
        cmd->PushConstants();
        cmd->DrawIndirect(m_clusterTileIndirectBuffer, 16, 1);

        cmd->SetConstantAt(21, verticesOffset);
        cmd->BindPipeline(*m_clusterBuckets[2].passInfo);
        cmd->PushConstants();
        cmd->DrawIndirect(m_clusterTileIndirectBuffer, 32, 1);
    }

    void LightOpaquePass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_bindings.complete)
            return;

        Scene *scene = GetActiveScene();
        const bool runClusterVisShade = m_preparedClusterVisShade &&
                                        m_clusterFullscreen.bindings.complete &&
                                        m_visibilityRT &&
                                        scene &&
                                        scene->GetMeshCount() > 0;
        const bool skipLightingPass = runClusterVisShade && !HasNonClusteredOpaqueMeshes(scene);

        const uint32_t maxTilesPerBucket =
            ClusterTileCount(m_viewportRT->GetWidth()) * ClusterTileCount(m_viewportRT->GetHeight());
        const bool useTileBuckets = runClusterVisShade &&
                                    m_clusterTileBucketsReady &&
                                    m_clusterTileListCapacity >= maxTilesPerBucket;

        AddForwardPlusReadBarriers(cmd, RHII.GetFrameIndex());
        if (useTileBuckets)
            ClassifyClusterTiles(cmd, skipLightingPass);

        SetLightingPushConstants(cmd,
                                 m_viewportRT,
                                 0u,
                                 m_builtConfig.cascades,
                                 skipLightingPass,
                                 m_preparedClusterVisShade);

        cmd->BeginPass(1, m_attachments.data(), "LightOpaquePass");
        SetFullViewport(cmd, m_viewportRT);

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
                ShadeClusterTiles(cmd, verticesOffset, skipLightingPass);
            }
            else
            {
                cmd->SetConstantAt(21, verticesOffset);
                cmd->BindPipeline(*m_clusterFullscreen.passInfo);
                cmd->PushConstants();
                cmd->Draw(3, 1, 0, 0);
            }
        }

        cmd->EndPass();
    }

    const char *LightOpaquePass::StageShadowVariant(const ShadowPass::ShadowResourceView &shadows,
                                                    StagedLightingShadowVariant &out)
    {
        if (const char *failure = GbufferLightingPass::StageShadowVariant(shadows, out))
            return failure;

        const auto stageTarget = [&](LightingTarget &target)
        {
            BindClusterTarget(target, out.config.cascades, shadows); // left incomplete, Update binds it
            return PrecreateVariantPipeline(*target.passInfo, m_attachments);
        };

        if (m_clusterFullscreen.passInfo)
        {
            out.clusterFullscreen.passInfo = std::make_shared<PassInfo>();
            BuildClusterFullscreenPassInfo(*out.clusterFullscreen.passInfo, m_viewportRT->GetFormat(), out.config);
            if (!stageTarget(out.clusterFullscreen))
                return "cluster pipeline creation failed";
        }

        for (size_t bucket = 0; bucket < m_clusterBuckets.size(); ++bucket)
        {
            if (!m_clusterBuckets[bucket].passInfo)
                continue;

            LightingTarget &target = out.clusterBuckets[bucket];
            target.passInfo = std::make_shared<PassInfo>();
            BuildClusterBucketPassInfo(*target.passInfo, bucket, m_viewportRT->GetFormat(), out.config);
            if (!stageTarget(target))
                return "cluster tile pipeline creation failed";
        }

        return nullptr;
    }

    void LightOpaquePass::CommitShadowVariant(StagedLightingShadowVariant &staged)
    {
        if (!staged.Ready())
            return;

        CommitTarget(m_clusterFullscreen, staged.clusterFullscreen);
        for (size_t bucket = 0; bucket < m_clusterBuckets.size(); ++bucket)
            CommitTarget(m_clusterBuckets[bucket], staged.clusterBuckets[bucket]);

        GbufferLightingPass::CommitShadowVariant(staged);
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
        GbufferLightingPass::Destroy();

        Image::Destroy(m_bakedProbes);
        m_bakedProbes = nullptr;
        Buffer::Destroy(m_bakedUniform);
        m_bakedUniform = nullptr;
        m_bakedScene = nullptr;
        m_bakedPath.clear();

        DestroyPassInfo(m_clusterFullscreen.passInfo);
        m_clusterFullscreen.Reset();
        for (LightingTarget &bucket : m_clusterBuckets)
        {
            DestroyPassInfo(bucket.passInfo);
            bucket.Reset();
        }

        DestroyPassInfo(m_clusterClassifyResetPassInfo);
        DestroyPassInfo(m_clusterClassifyPassInfo);
        m_clusterClassifyBound.clear();
        RetireBuffer(m_clusterTileIndirectBuffer);
        RetireBuffer(m_clusterTileListBuffer);
        m_clusterTileListCapacity = 0u;
        m_clusterTileBucketsReady = false;
        m_preparedClusterVisShade = false;
        m_visibilityRT = nullptr;
        m_meshCoverage = {};
    }

    void LightTransparentPass::Update()
    {
        UpdateLighting(ResolveFrame());
    }

    void LightTransparentPass::DeclareInputs(RGBuilder &builder)
    {
        DeclareGbufferInputs(builder);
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
        if (!m_bindings.complete)
            return;

        // Only the transparent G-buffer can populate the mask before this composite.
        Scene &scene = *GetActiveScene();
        if (!scene.HasTransparentMeshes() && !GetGlobalComponent<GbufferTransparentPass>()->WaterDrawCount())
            return;

        const bool weighted = scene.NeedsWeightedBlend() &&
                              RequireActiveSceneRendererHost().GetRenderTarget("weightedColor");
        const uint32_t mode = layer ? 4u : weighted ? 3u
                                                    : 1u;

        AddForwardPlusReadBarriers(cmd, RHII.GetFrameIndex());
        SetLightingPushConstants(cmd, m_viewportRT, mode, m_builtConfig.cascades);

        cmd->BeginPass(1, m_attachments.data(), "LightTransparentPass");
        cmd->BindPipeline(*m_passInfo);
        SetFullViewport(cmd, m_viewportRT);
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();
    }

    void MaterialShadePass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        m_viewportRT = rs->GetRenderTarget("viewport");
        m_visibility = rs->GetRenderTarget("visibility");
        m_albedoRT = rs->GetRenderTarget("albedo");
        m_boundFrames.assign(RHII.GetFrameSlotCount(), false);
    }

    std::vector<Define> MaterialShadePass::Defines(const ShadowConfig &config) const
    {
        std::vector<Define> defines = LightingDefines(config);
        defines.push_back(Define{"PE_OPENPBR_SHADE", "1"});
        if (m_viewportRT && m_viewportRT->GetFormat() == PE_FORMAT_R8G8B8A8_UNORM)
            defines.push_back(Define{"PE_VIEWPORT_RGBA8", "1"});

        return defines;
    }

    std::function<void(PassInfo &)> MaterialShadePass::PipelineBuilder(uint32_t module, const ShadowConfig &config) const
    {
        return [module,
                defines = Defines(config),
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
        return {PipelineBuilder(module, ShadowConfigFromSettings())};
    }

    void MaterialShadePass::AdoptModule(uint32_t module, const std::vector<std::shared_ptr<PassInfo>> &infos)
    {
        m_modulePassInfos.emplace(module, infos.front());
    }

    void MaterialShadePass::UpdatePassInfo()
    {
        const ShadowConfig config = ShadowConfigFromSettings();

        // Build every module before adopting any: one that fails to compile leaves them all as they were.
        std::vector<std::pair<PassInfo *, PassInfo>> staged(m_modulePassInfos.size());
        size_t next = 0;
        for (const auto &[module, live] : m_modulePassInfos)
        {
            auto &[target, candidate] = staged[next++];
            target = live.get();
            PipelineBuilder(module, config)(candidate);
        }

        for (auto &[target, candidate] : staged)
        {
            if (target)
                target->Adopt(std::move(candidate));
        }

        m_moduleGeneration++; // a module build prepared with the old defines is stale
        m_builtConfig = config;
        m_builtDefines = DefinesKey(Defines(config));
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
        BindImage(set, 2, m_albedoRT);
        BindImage(set, 3, renderer.GetRenderTarget("srm"));
        BindBuffer(set, 4, scene->GetLightUniform(frame));
        BindImage(set, 5, ao ? ao : m_albedoRT);
        BindBuffer(set, 7, opaque->m_uniforms[frame]); // PassUBO: the opaque pass's per-frame LightPassUBO
        BindImage(set, 9, renderer.GetIBL_LUT());
        BindBuffer(set, 10, scene->GetLightStorage(frame));
        if (set->HasBinding(14)) // MaterialShade only: the forward pass has no visibility target
            set->SetImageView(14, m_visibility->GetSRV());

        BindBuffer(set, 15, scene->GetBuffer());
        BindBuffer(set, 16, scene->GetUniforms(frame));
        BindBuffer(set, 17, scene->GetMeshConstants());
        BindBuffer(set, 18, scene->GetMaterialByteBuffer());
        if (set->HasBinding(19))
            set->SetImageView(19, m_viewportRT->GetUAV(0));

        BindBuffer(set, 20, scene->GetOpenPBRSkinningBinding(frame));
        BindBuffer(set, 21, GetGlobalComponent<MaterialThinPass>()->GetBins());

        Buffer *fallback = scene->GetBuffer(); // stands in for the cluster vertex buffers while clusters are off
        BindBuffer(set, 22, scene->GetClusterPositionBuffer() ? scene->GetClusterPositionBuffer() : fallback);
        BindBuffer(set, 23, scene->GetClusterAttributeBuffer() ? scene->GetClusterAttributeBuffer() : fallback);
        set->Update();
    }

    void MaterialShadePass::BindEnvironmentDescriptors(PassInfo &info,
                                                       uint32_t frame,
                                                       const ShadowPass::ShadowResourceView &shadows,
                                                       const std::vector<ImageView *> &shadowFallbackViews)
    {
        if (Descriptor *set = DescriptorSetAt(info, frame, 1))
            BindShadowSet(set, frame, shadows, m_fallbacks, shadowFallbackViews);

        // Set 2 is the RHI's shared scene texture table; the environment sits above ProbeVolume's set-3 bindings, which
        // BindProbeLighting (forced) writes and updates below.
        if (Descriptor *set = DescriptorSetAt(info, frame, 3))
        {
            const SkyBox &sky = RequireActiveSceneRendererHost().GetSkyBox();
            BindImage(set, 6, sky.GetCubeMap());
            BindSampler(set, 7, sky.GetOpenPBRRadiance()->GetSampler());
            if (set->HasBinding(8))
                set->SetSamplers(8, GetActiveScene()->GetOpenPBRSamplers());

            BindView(set, 9, sky.GetOpenPBRRadiance()->GetSRV());
            BindView(set, 10, sky.GetOpenPBRIrradiance()->GetSRV());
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
        const auto *opaque = GetGlobalComponent<LightOpaquePass>();
        Scene *scene = GetActiveScene();
        const bool uniformsReady = opaque && frame < opaque->m_uniforms.size() && opaque->m_uniforms[frame];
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
        if (frame >= m_boundFrames.size())
            return;

        m_boundFrames[frame] = false;
        if (m_definesMismatch)
            return;

        m_fallbacks.EnsureShadows(m_shadowFallbackViews, EffectiveLightingCascades(m_builtConfig.cascades));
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
        for (uint32_t frame = 0; frame < RHII.GetFrameSlotCount(); ++frame)
            BindFrame(frame);
    }

    void MaterialShadePass::Update()
    {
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

        SetLightingPushConstants(cmd, m_viewportRT, 0u, m_builtConfig.cascades);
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
        config = other.config;
        active = std::exchange(other.active, false);
        return *this;
    }

    void MaterialShadePass::StagedShadowVariant::Reset() noexcept
    {
        for (const auto &[module, info] : modulePassInfos)
            RetireModulePassInfo(info);

        modulePassInfos.clear();
        shadowFallbackViews.clear();
        boundFrames.clear();
        builtDefines.clear();
        config = {};
        active = false;
    }

    bool MaterialShadePass::NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const
    {
        if (!IsInitialized())
            return false;

        return m_definesMismatch || m_builtConfig != ShadowConfig{cascades, shadowMapSize};
    }

    bool MaterialShadePass::PrepareShadowVariant(uint32_t cascades,
                                                 uint32_t shadowMapSize,
                                                 StagedShadowVariant &out,
                                                 const ShadowPass::ShadowResourceView *stagedShadow)
    {
        out = {};
        if (!IsInitialized())
            return false;

        out.config = ClampShadowConfig(cascades, shadowMapSize);
        const ShadowConfig config = out.config;
        return TryStageShadowVariant("MaterialShadePass", config, out, [&]() -> const char *
                                     {
                                         if (const char *failure = StageShadowVariant(ResolveShadowView(stagedShadow), out))
                                             return failure;

                                         out.active = true;
                                         return nullptr; });
    }

    const char *MaterialShadePass::StageShadowVariant(const ShadowPass::ShadowResourceView &shadows,
                                                      StagedShadowVariant &out)
    {
        out.builtDefines = DefinesKey(Defines(out.config));
        for (const auto &[module, live] : m_modulePassInfos)
        {
            auto candidate = std::make_shared<PassInfo>();
            PipelineBuilder(module, out.config)(*candidate);
            out.modulePassInfos.emplace(module, std::move(candidate));
        }

        // A frame whose scene, uniforms or OpenPBR sky are not ready yet (a scene load) stays unbound: Update binds
        // it once they are, as it does every frame, and ExecutePass skips it until then.
        m_fallbacks.EnsureShadows(out.shadowFallbackViews, out.config.cascades);
        const uint32_t frameCount = RHII.GetFrameSlotCount();
        out.boundFrames.assign(frameCount, false);
        for (uint32_t frame = 0; frame < frameCount; ++frame)
            out.boundFrames[frame] = BindModulePassInfosFrame(out.modulePassInfos, frame, shadows, out.shadowFallbackViews);

        for (const auto &[module, candidate] : out.modulePassInfos)
        {
            if (!PrecreateVariantPipeline(*candidate, m_attachments))
                return "pipeline creation failed";
        }

        return nullptr;
    }

    void MaterialShadePass::CommitShadowVariant(StagedShadowVariant &staged)
    {
        if (!staged.active)
            return;

        // Swapping hands the old pipelines to `staged`, whose Reset retires them.
        std::swap(m_modulePassInfos, staged.modulePassInfos);
        m_shadowFallbackViews = std::move(staged.shadowFallbackViews);
        m_boundFrames = std::move(staged.boundFrames);
        m_builtDefines = std::move(staged.builtDefines);
        m_builtConfig = staged.config;
        m_moduleGeneration++;
        m_definesMismatch = false;
        staged.Reset();
    }

    bool MaterialShadePass::RebuildShadowVariant()
    {
        const ShadowConfig config = ShadowConfigFromSettings();
        StagedShadowVariant staged;
        if (!PrepareShadowVariant(config.cascades, config.mapSize, staged))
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
        const bool shaderCurrent = DefinesKey(Defines(ShadowConfigFromSettings())) == m_builtDefines;
        if (!shaderCurrent && RebuildShadowVariant())
            return;

        m_definesMismatch = !shaderCurrent;
        UpdateDescriptorSets();
    }

    void MaterialShadePass::Destroy()
    {
        m_fallbacks.Destroy();
        m_shadowFallbackViews.clear();

        m_moduleGeneration++;
        m_modulePassInfos.clear();

        m_viewportRT = m_visibility = m_albedoRT = nullptr;
        m_builtDefines.clear();
        m_definesMismatch = false;
        m_builtConfig = {};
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

    std::vector<Define> OpenPBRForwardPass::Defines(const ShadowConfig &config) const
    {
        std::vector<Define> defines = LightingDefines(config);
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

    std::function<void(PassInfo &)> OpenPBRForwardPass::PipelineBuilder(uint32_t module, const ShadowConfig &config) const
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
                defines = Defines(config),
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

        // Only the legacy layers drawn while a module compiles use the light tiles.
        const Scene *scene = GetActiveScene();
        if (scene && GbufferTransparentPass::OrderedLayers(*scene))
            ReadForwardPlusTiles(builder);
    }

    void OpenPBRForwardPass::DeclareOutputs(RGBuilder &builder)
    {
        IRenderPassComponent::DeclareOutputs(builder);

        const Scene *scene = GetActiveScene();
        if (scene && GbufferTransparentPass::OrderedLayers(*scene))
            GetGlobalComponent<GbufferTransparentPass>()->DeclareOutputs(builder);
    }

    void OpenPBRForwardPass::SetForwardConstants(CommandBuffer *cmd, const Scene &scene, const Camera &camera) const
    {
        SetLightingPushConstants(cmd, m_viewportRT, 1u, m_builtConfig.cascades);
        const int envSamples = EffectiveOpenPBREnvSamples(Settings::Get<SceneSettings>());
        cmd->SetConstantAt(21, static_cast<uint32_t>(envSamples));               // env_samples (PE_OPENPBR_FORWARD)
        cmd->SetConstantAt(22, static_cast<uint32_t>(scene.GetMaxJointCount())); // jointsCount
        cmd->SetConstantAt(24, camera.GetProjJitter());                          // projJitter
        cmd->SetConstantAt(26, camera.GetPrevProjJitter());                      // prevProjJitter
    }

    // The command buffer keeps the attachment pointer until EndPass, so the caller owns the list.
    void OpenPBRForwardPass::BeginDraws(CommandBuffer *cmd, const char *name, std::vector<Attachment> &attachments) const
    {
        cmd->BeginPass(static_cast<uint32_t>(attachments.size()), attachments.data(), name);
        SetFullViewport(cmd, m_viewportRT);
    }

    void OpenPBRForwardPass::BindModule(CommandBuffer *cmd, Scene &scene, uint32_t module, PassInfo &info) const
    {
        cmd->BindPipeline(info);
        cmd->BindIndexBuffer(scene.GetBuffer(), 0);
        cmd->BindVertexBuffer(scene.GetBuffer(), scene.GetVerticesOffset());
        scene.BindDrawIdBuffer(cmd);
        cmd->SetConstantAt(23, GetOpenPBRShapeSlot(GetOpenPBRModule(module))); // shape
        cmd->PushConstants();
    }

    void OpenPBRForwardPass::ExecutePass(CommandBuffer *cmd)
    {
        Scene *scene = GetActiveScene();
        Camera *camera = scene ? scene->GetActiveCamera() : nullptr;
        const uint32_t frame = RHII.GetFrameIndex();
        const bool canDraw = !m_definesMismatch && camera && frame < m_boundFrames.size() && m_boundFrames[frame];
        const bool ordered = camera && GbufferTransparentPass::OrderedLayers(*scene);
        std::vector<Scene::OpenPBRForwardDraw> draws;
        if (ordered || canDraw)
            draws = scene->GetOpenPBRForwardDraws(*camera, ordered);

        if (draws.empty())
        {
            if (m_transparentDepthRT)
                cmd->ClearColors({m_transparentDepthRT});

            return;
        }

        // These draws write depth, faint panes included, so depth of field reads the scene depth from before them.
        const bool depthOfField = ActivePostProcessProfile().dof;
        m_transparentDepthFrame = RequireActiveSceneRendererHost().GetRenderedFrames();
        if (m_opaqueDepthRT && depthOfField)
            cmd->CopyImage(m_depthStencilRT, m_opaqueDepthRT);

        SetForwardConstants(cmd, *scene, *camera);
        std::vector<Attachment> attachments = m_attachments;
        BeginDraws(cmd, "OpenPBRForwardPass", attachments);

        // Resuming after a layer or a capture keeps what the pass has already drawn.
        for (Attachment &attachment : attachments)
            attachment.loadOp = PE_LOAD_OP_LOAD;

        // PushConstants_Lighting::depth_only
        enum class DrawMode : uint32_t
        {
            Shade = 0,
            DepthOnly = 1,
            DofDepthOnly = 2,
            ShadeThroughCapture = 3,
        };
        const auto drawMesh = [cmd](const Scene::OpenPBRForwardDraw &draw, DrawMode mode)
        {
            cmd->SetConstantAt(28, static_cast<uint32_t>(mode));
            cmd->PushConstants();
            cmd->DrawIndexed(draw.indexCount, 1, draw.firstIndex, draw.vertexOffset, draw.slot);
        };

        uint32_t boundModule = UINT32_MAX;
        for (const Scene::OpenPBRForwardDraw &draw : draws)
        {
            if (draw.dofOnly && !(m_transparentDepthRT && depthOfField))
                continue;

            const auto info = canDraw ? m_modulePassInfos.find(draw.module) : m_modulePassInfos.end();
            if (info == m_modulePassInfos.end())
            {
                if (!ordered)
                    continue;

                // Use the mirrored legacy material while the forward module is compiling.
                cmd->EndPass();
                GetGlobalComponent<GbufferTransparentPass>()->DrawLayer(cmd,
                                                                        *scene,
                                                                        draw.slot,
                                                                        draw.indexCount,
                                                                        draw.firstIndex,
                                                                        draw.vertexOffset,
                                                                        draw.transmission);
                GetGlobalComponent<LightTransparentPass>()->Composite(cmd, true);
                SetForwardConstants(cmd, *scene, *camera);
                BeginDraws(cmd, "OpenPBRResume", attachments);
                boundModule = UINT32_MAX;
                continue;
            }

            bool captured = false;
            if (draw.transmission && !draw.dofOnly)
            {
                cmd->EndPass();
                captured = GbufferTransparentPass::CaptureTransmission(cmd);
                BeginDraws(cmd, "OpenPBRTransmission", attachments);
                boundModule = UINT32_MAX;
            }

            if (draw.module != boundModule)
            {
                BindModule(cmd, *scene, draw.module, *info->second);
                boundModule = draw.module;
            }

            // Traced in Hybrid: one draw that writes only the depth-of-field depth (max-blended, so order is moot).
            if (draw.dofOnly)
            {
                drawMesh(draw, DrawMode::DofDepthOnly);
                continue;
            }

            // Depth first, then shading: a thick-walled bottle's far inner wall also faces the camera, and drawn after
            // its near wall it covered it (index order); the greater-or-equal test now shades only the nearest surface.
            drawMesh(draw, DrawMode::DepthOnly);
            drawMesh(draw, captured ? DrawMode::ShadeThroughCapture : DrawMode::Shade);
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
        m_depthStencilRT = m_velocityRT = m_coverageRT = m_transparentDepthRT = m_opaqueDepthRT = nullptr;
    }
} // namespace pe
